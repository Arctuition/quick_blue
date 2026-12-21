#include "include/quick_blue_windows/quick_blue_windows_plugin.h"

// This must be included before many other Windows headers.
#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Enumeration.h>

#include <flutter/method_channel.h>
#include <flutter/basic_message_channel.h>
#include <flutter/event_channel.h>
#include <flutter/event_stream_handler_functions.h>
#include <flutter/plugin_registrar_windows.h>
#include <flutter/standard_method_codec.h>
#include <flutter/standard_message_codec.h>

#include <map>
#include <memory>
#include <sstream>
#include <algorithm>
#include <iomanip>
#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#define GUID_FORMAT "%08x-%04hx-%04hx-%02hhx%02hhx-%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx"
#define GUID_ARG(guid) guid.Data1, guid.Data2, guid.Data3, guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3], guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]

namespace {

using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Foundation::Collections;
using namespace winrt::Windows::Storage::Streams;
using namespace winrt::Windows::Devices::Radios;
using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::Advertisement;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace winrt::Windows::Devices::Enumeration;

using flutter::EncodableValue;
using flutter::EncodableMap;
using flutter::EncodableList;

union uint16_t_union {
  uint16_t uint16;
  byte bytes[sizeof(uint16_t)];
};

std::vector<uint8_t> to_bytevc(IBuffer buffer) {
  auto reader = DataReader::FromBuffer(buffer);
  auto result = std::vector<uint8_t>(reader.UnconsumedBufferLength());
  reader.ReadBytes(result);
  return result;
}

IBuffer from_bytevc(std::vector<uint8_t> bytes) {
  auto writer = DataWriter();
  writer.WriteBytes(bytes);
  return writer.DetachBuffer();
}

std::string to_hexstring(std::vector<uint8_t> bytes) {
  auto ss = std::stringstream();
  for (auto b : bytes)
      ss << std::setw(2) << std::setfill('0') << std::hex << static_cast<int>(b);
  return ss.str();
}

std::string to_uuidstr(winrt::guid guid) {
  char chars[36 + 1];
  sprintf_s(chars, GUID_FORMAT, GUID_ARG(guid));
  return std::string{ chars };
}

// "xx:xx:xx:xx:xx:xx", the form Windows writes a Bluetooth address in.
constexpr size_t kBluetoothAddressLength = 17;

// That text as the number BluetoothLEDevice::BluetoothAddress gives, so the id equals a scan result's; 0 when it is not an address.
uint64_t ParseBluetoothAddress(std::string const& text) {
  if (text.size() != kBluetoothAddressLength) return 0;
  uint64_t address = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    auto c = text[i];
    if (i % 3 == 2) {
      if (c != ':') return 0;
      continue;
    }
    uint64_t digit = 0;
    if (c >= '0' && c <= '9') digit = static_cast<uint64_t>(c - '0');
    else if (c >= 'a' && c <= 'f') digit = static_cast<uint64_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') digit = static_cast<uint64_t>(c - 'A' + 10);
    else return 0;
    address = (address << 4) | digit;
  }
  return address;
}

struct BluetoothDeviceAgent {
  BluetoothLEDevice device;
  winrt::event_token connnectionStatusChangedToken;
  // Every service object this connection holds. CleanConnection closes them,
  // so nothing outside the agent keeps a service open.
  std::vector<GattDeviceService> openServices;
  std::map<std::string, GattCharacteristic> gattCharacteristics;
  std::map<std::string, winrt::event_token> valueChangedTokens;

  BluetoothDeviceAgent(BluetoothLEDevice device, winrt::event_token connnectionStatusChangedToken)
      : device(device),
        connnectionStatusChangedToken(connnectionStatusChangedToken) {}

  ~BluetoothDeviceAgent() {
    device = nullptr;
  }
};

void CloseService(GattDeviceService const& service) {
  try {
    if (service) service.Close();
  } catch (...) {}
}

// Close can wait for the Bluetooth stack while the stack waits for the platform thread, so a connect attempt's device is closed on the thread pool.
winrt::fire_and_forget CloseDeviceInBackground(BluetoothLEDevice device) {
  try {
    co_await winrt::resume_background();
    device.Close();
  } catch (...) {}
}

// Looks the characteristic up on the device, for a call that found none in
// the agent's cache. It holds no reference to a BluetoothDeviceAgent, because
// the agent can be removed while this awaits. Every service it does not
// return is closed here; the caller keeps or closes the returned one's.
IAsyncOperation<GattCharacteristic> FindCharacteristicAsync(BluetoothLEDevice device, std::string service, std::string characteristic) {
  auto serviceResult = co_await device.GetGattServicesAsync();
  if (serviceResult.Status() != GattCommunicationStatus::Success)
    co_return nullptr;

  GattCharacteristic found{ nullptr };
  for (auto s : serviceResult.Services()) {
    if (!found && to_uuidstr(s.Uuid()) == service) {
      try {
        auto characteristicResult = co_await s.GetCharacteristicsAsync();
        if (characteristicResult.Status() == GattCommunicationStatus::Success) {
          for (auto c : characteristicResult.Characteristics()) {
            if (to_uuidstr(c.Uuid()) == characteristic) {
              found = c;
              break;
            }
          }
        }
      } catch (winrt::hresult_error const&) {}
      if (found) continue;
    }
    CloseService(s);
  }
  co_return found;
}

void LogHresult(const wchar_t* where, winrt::hresult_error const& e) {
  std::wstringstream ss;
  ss << where << L" failed: 0x" << std::hex << static_cast<uint32_t>(e.code().value) << L" " << std::wstring(e.message()) << L"\n";
  OutputDebugString(ss.str().c_str());
}

std::string HresultCode(winrt::hresult_error const& e) {
  std::stringstream code;
  code << "0x" << std::hex << static_cast<uint32_t>(e.code().value);
  return code.str();
}

std::vector<uint8_t> parseManufacturerDataHead(BluetoothLEAdvertisement advertisement)
{
  if (advertisement.ManufacturerData().Size() == 0)
    return std::vector<uint8_t>();

  auto manufacturerData = advertisement.ManufacturerData().GetAt(0);
  // FIXME Compat with REG_DWORD_BIG_ENDIAN
  uint8_t* prefix = uint16_t_union{ manufacturerData.CompanyId() }.bytes;
  auto result = std::vector<uint8_t>{ prefix, prefix + sizeof(uint16_t_union) };

  auto data = to_bytevc(manufacturerData.Data());
  result.insert(result.end(), data.begin(), data.end());
  return result;
}

// Flutter channels and the plugin's maps may only be used on the platform
// thread, but WinRT callbacks and coroutines resume on thread pool threads.
// Those post their work here. The dispatcher is shared, so a coroutine or a
// callback that outlives the plugin still holds a valid object: once the
// plugin is destroyed it is closed, drops new tasks and never runs queued
// ones, so no task ever touches a destroyed plugin.
struct PlatformDispatcher {
  std::mutex mutex;
  bool alive = true;
  HWND window = nullptr;
  UINT message = 0;
  std::deque<std::function<void()>> tasks;

  void Post(std::function<void()> task) {
    HWND target = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!alive) return;
      tasks.push_back(std::move(task));
      target = window;
    }
    if (target == nullptr || !PostMessage(target, message, 0, 0)) {
      OutputDebugString(L"QuickBlueWindowsPlugin: no window to post to, task waits for the next one\n");
    }
  }

  void SetWindow(HWND hwnd) {
    std::lock_guard<std::mutex> lock(mutex);
    if (alive) window = hwnd;
  }

  std::deque<std::function<void()>> Take() {
    std::deque<std::function<void()>> taken;
    std::lock_guard<std::mutex> lock(mutex);
    taken.swap(tasks);
    return taken;
  }

  // Returns the tasks that never ran, so they are destroyed outside the lock.
  std::deque<std::function<void()>> Close() {
    std::deque<std::function<void()>> dropped;
    std::lock_guard<std::mutex> lock(mutex);
    alive = false;
    window = nullptr;
    dropped.swap(tasks);
    return dropped;
  }
};

using DispatcherPtr = std::shared_ptr<PlatformDispatcher>;
using SharedResult = std::shared_ptr<flutter::MethodResult<EncodableValue>>;

// The ATT minimum. Sent when the MTU cannot be read, so that a Dart caller
// waiting on requestMtu is answered instead of waiting for ever.
constexpr int64_t kDefaultMtu = 23;
// Names learned from scans are dropped once there are this many.
constexpr size_t kMaxDeviceNames = 512;
// The DeviceInformation property holding a device's Bluetooth address; an enumeration returns it only when asked for.
constexpr wchar_t kDeviceAddressProperty[] = L"System.Devices.Aep.DeviceAddress";

class QuickBlueWindowsPlugin : public flutter::Plugin, public flutter::StreamHandler<EncodableValue> {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarWindows *registrar);

  QuickBlueWindowsPlugin(flutter::PluginRegistrarWindows *registrar);

  virtual ~QuickBlueWindowsPlugin();

 private:
  winrt::fire_and_forget InitializeAsync();

  // Called when a method is called on this plugin's channel from Dart.
  void HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue> &method_call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleMethodCallInternal(
      const flutter::MethodCall<flutter::EncodableValue> &method_call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> &result);

  std::unique_ptr<flutter::StreamHandlerError<>> OnListenInternal(
      const EncodableValue* arguments,
      std::unique_ptr<flutter::EventSink<>>&& events) override;
  std::unique_ptr<flutter::StreamHandlerError<>> OnCancelInternal(
      const EncodableValue* arguments) override;

  flutter::PluginRegistrarWindows *registrar_ = nullptr;
  int window_proc_id_ = -1;
  DispatcherPtr dispatcher_ = std::make_shared<PlatformDispatcher>();
  void RefreshWindow();
  void RunPendingTasks();
  std::optional<LRESULT> HandleWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

  std::unique_ptr<flutter::BasicMessageChannel<EncodableValue>> message_connector_;
  // Platform thread only.
  void SendToDart(EncodableMap message);
  void SendConnectionState(uint64_t bluetoothAddress, std::string state);
  // Any thread. Coroutines pass the dispatcher they copied before their first
  // co_await, because the plugin may be gone when they resume.
  static void PostToDart(DispatcherPtr const& dispatcher, QuickBlueWindowsPlugin* plugin, EncodableMap message);

  std::unique_ptr<flutter::EventSink<EncodableValue>> scan_result_sink_;

  Radio bluetoothRadio{ nullptr };

  BluetoothLEAdvertisementWatcher bluetoothLEWatcher{ nullptr };
  winrt::event_token bluetoothLEWatcherReceivedToken;
  void StartWatcher();
  void StopWatcher();
  void HandleScanResult(uint64_t address, std::string localName, std::vector<uint8_t> manufacturerDataHead, int32_t rssi);
  // Names learned from advertisements or from a one-time device lookup, by address.
  std::map<uint64_t, std::string> deviceNames{};
  std::set<uint64_t> deviceNameLookups{};
  winrt::fire_and_forget LookupDeviceNameAsync(uint64_t bluetoothAddress);

  std::map<uint64_t, std::unique_ptr<BluetoothDeviceAgent>> connectedDevices{};
  // The connect attempt still wanted for each address. A disconnect, or a
  // newer connect, makes an attempt in flight stale, and a stale attempt
  // closes its device instead of reporting connected.
  std::map<uint64_t, uint64_t> pendingConnects{};
  uint64_t nextConnectId = 0;

  winrt::fire_and_forget ConnectAsync(uint64_t bluetoothAddress, uint64_t connectId);
  void FinishConnect(uint64_t bluetoothAddress, uint64_t connectId, BluetoothLEDevice device);
  void FailConnect(uint64_t bluetoothAddress, uint64_t connectId);
  void HandleDeviceDisconnected(uint64_t bluetoothAddress, BluetoothLEDevice sender);
  void CleanConnection(uint64_t bluetoothAddress);
  winrt::fire_and_forget DiscoverServicesAsync(BluetoothLEDevice device);
  winrt::fire_and_forget SetNotifiableAsync(BluetoothLEDevice device, std::string service, std::string characteristic, GattCharacteristic cached, std::string bleInputProperty, SharedResult result);
  winrt::fire_and_forget RequestMtuAsync(BluetoothLEDevice device, uint64_t expectedMtu);
  winrt::fire_and_forget ReadValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic, GattCharacteristic cached);
  winrt::fire_and_forget WriteValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic, GattCharacteristic cached, std::vector<uint8_t> value, std::string bleOutputProperty);
  winrt::fire_and_forget PairAsync(DeviceInformationCustomPairing custom, SharedResult result);
  winrt::fire_and_forget GetSystemDevicesAsync(SharedResult result);
  void KeepServices(uint64_t bluetoothAddress, BluetoothLEDevice device, std::vector<GattDeviceService> services);
  void KeepCharacteristic(uint64_t bluetoothAddress, BluetoothLEDevice device, std::string characteristic, GattCharacteristic gattCharacteristic);
  static GattCharacteristic CachedCharacteristic(BluetoothDeviceAgent const& agent, std::string const& characteristic);
  static TypedEventHandler<GattCharacteristic, GattValueChangedEventArgs> ValueChangedHandler(DispatcherPtr dispatcher, QuickBlueWindowsPlugin* plugin);
};

// static
void QuickBlueWindowsPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarWindows *registrar) {
  auto method =
      std::make_unique<flutter::MethodChannel<EncodableValue>>(
          registrar->messenger(), "quick_blue/method",
          &flutter::StandardMethodCodec::GetInstance());
  auto event_scan_result =
      std::make_unique<flutter::EventChannel<EncodableValue>>(
          registrar->messenger(), "quick_blue/event.scanResult",
          &flutter::StandardMethodCodec::GetInstance());
  auto message_connector_ =
      std::make_unique<flutter::BasicMessageChannel<EncodableValue>>(
          registrar->messenger(), "quick_blue/message.connector",
          &flutter::StandardMessageCodec::GetInstance());

  auto plugin = std::make_unique<QuickBlueWindowsPlugin>(registrar);

  method->SetMethodCallHandler(
      [plugin_pointer = plugin.get()](const auto &call, auto result) {
        plugin_pointer->HandleMethodCall(call, std::move(result));
      });

  auto handler = std::make_unique<
      flutter::StreamHandlerFunctions<>>(
      [plugin_pointer = plugin.get()](
          const EncodableValue* arguments,
          std::unique_ptr<flutter::EventSink<>>&& events)
          -> std::unique_ptr<flutter::StreamHandlerError<>> {
        return plugin_pointer->OnListen(arguments, std::move(events));
      },
      [plugin_pointer = plugin.get()](const EncodableValue* arguments)
          -> std::unique_ptr<flutter::StreamHandlerError<>> {
        return plugin_pointer->OnCancel(arguments);
      });
  event_scan_result->SetStreamHandler(std::move(handler));

  plugin->message_connector_ = std::move(message_connector_);

  registrar->AddPlugin(std::move(plugin));
}

QuickBlueWindowsPlugin::QuickBlueWindowsPlugin(flutter::PluginRegistrarWindows *registrar)
    : registrar_(registrar) {
  dispatcher_->message = RegisterWindowMessage(L"QuickBlueWindowsPlugin.RunOnPlatformThread");
  window_proc_id_ = registrar_->RegisterTopLevelWindowProcDelegate(
      [this](HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        return HandleWindowProc(hwnd, message, wparam, lparam);
      });
  RefreshWindow();
  InitializeAsync();
}

QuickBlueWindowsPlugin::~QuickBlueWindowsPlugin() {
  // From here on nothing posted by a callback or a coroutine runs.
  auto dropped = dispatcher_->Close();
  if (registrar_ && window_proc_id_ != -1) {
    registrar_->UnregisterTopLevelWindowProcDelegate(window_proc_id_);
  }
  try {
    StopWatcher();
  } catch (...) {}
  // Unregisters every device and characteristic handler and closes the links.
  std::vector<uint64_t> addresses;
  for (auto const& entry : connectedDevices) addresses.push_back(entry.first);
  for (auto address : addresses) CleanConnection(address);
  pendingConnects.clear();
}

void QuickBlueWindowsPlugin::RefreshWindow() {
  if (registrar_ && registrar_->GetView()) {
    auto root = GetAncestor(registrar_->GetView()->GetNativeWindow(), GA_ROOT);
    if (root != nullptr) dispatcher_->SetWindow(root);
  }
}

void QuickBlueWindowsPlugin::RunPendingTasks() {
  auto tasks = dispatcher_->Take();
  for (auto &task : tasks) {
    try {
      task();
    } catch (winrt::hresult_error const& e) {
      LogHresult(L"Platform thread task", e);
    } catch (std::exception const& e) {
      OutputDebugStringA((std::string("Platform thread task failed: ") + e.what() + "\n").c_str());
    } catch (...) {
      OutputDebugString(L"Platform thread task failed\n");
    }
  }
}

std::optional<LRESULT> QuickBlueWindowsPlugin::HandleWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == dispatcher_->message) {
    RunPendingTasks();
    return 0;
  }
  return std::nullopt;
}

void QuickBlueWindowsPlugin::SendToDart(EncodableMap message) {
  if (message_connector_) message_connector_->Send(message);
}

void QuickBlueWindowsPlugin::SendConnectionState(uint64_t bluetoothAddress, std::string state) {
  SendToDart(EncodableMap{
    {"deviceId", std::to_string(bluetoothAddress)},
    {"ConnectionState", state},
  });
}

// static
void QuickBlueWindowsPlugin::PostToDart(DispatcherPtr const& dispatcher, QuickBlueWindowsPlugin* plugin, EncodableMap message) {
  dispatcher->Post([plugin, message = std::move(message)]() {
    plugin->SendToDart(message);
  });
}

winrt::fire_and_forget QuickBlueWindowsPlugin::InitializeAsync() {
  auto dispatcher = dispatcher_;
  auto self = this;
  try {
    auto radios = co_await Radio::GetRadiosAsync();
    Radio found{ nullptr };
    for (auto &&radio : radios) {
      if (radio.Kind() == RadioKind::Bluetooth) {
        found = radio;
        break;
      }
    }
    if (!found) {
      OutputDebugString(L"Bluetooth is not available on this device.");
      co_return;
    }
    dispatcher->Post([self, found]() { self->bluetoothRadio = found; });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"InitializeAsync", e);
  }
}

void QuickBlueWindowsPlugin::HandleMethodCall(
    const flutter::MethodCall<flutter::EncodableValue> &method_call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  // Any exception that leaves this handler terminates the app (0xE06D7363),
  // so every failure is turned into an error result for Dart.
  try {
    HandleMethodCallInternal(method_call, result);
  } catch (winrt::hresult_error const& e) {
    LogHresult((L"HandleMethodCall " + winrt::to_hstring(method_call.method_name())).c_str(), e);
    if (result) result->Error("WinRTError", winrt::to_string(e.message()), EncodableValue(HresultCode(e)));
  } catch (std::exception const& e) {
    if (result) result->Error("NativeError", e.what());
  } catch (...) {
    if (result) result->Error("NativeError", "Unknown native error");
  }
}

void QuickBlueWindowsPlugin::StartWatcher() {
  // A watcher that was running when the radio went off ends up Aborted and
  // cannot be started again, so it is rebuilt.
  if (bluetoothLEWatcher && bluetoothLEWatcher.Status() == BluetoothLEAdvertisementWatcherStatus::Aborted) {
    StopWatcher();
  }
  if (!bluetoothLEWatcher) {
    bluetoothLEWatcher = BluetoothLEAdvertisementWatcher();
    // Active scanning also returns scan responses, which often carry the device name.
    bluetoothLEWatcher.ScanningMode(BluetoothLEScanningMode::Active);
    // Runs on a thread pool thread and reads the advertisement only; the rest
    // happens on the platform thread.
    bluetoothLEWatcherReceivedToken = bluetoothLEWatcher.Received(
        [dispatcher = dispatcher_, self = this](BluetoothLEAdvertisementWatcher const&, BluetoothLEAdvertisementReceivedEventArgs const& args) {
          try {
            auto address = args.BluetoothAddress();
            auto localName = winrt::to_string(args.Advertisement().LocalName());
            auto manufacturerDataHead = parseManufacturerDataHead(args.Advertisement());
            auto rssi = static_cast<int32_t>(args.RawSignalStrengthInDBm());
            dispatcher->Post([self, address, localName, manufacturerDataHead, rssi]() {
              self->HandleScanResult(address, localName, manufacturerDataHead, rssi);
            });
          } catch (winrt::hresult_error const& e) {
            LogHresult(L"BluetoothLEWatcher Received", e);
          } catch (...) {
            OutputDebugString(L"BluetoothLEWatcher Received failed\n");
          }
        });
  }
  bluetoothLEWatcher.Start();
}

void QuickBlueWindowsPlugin::StopWatcher() {
  if (bluetoothLEWatcher) {
    try {
      bluetoothLEWatcher.Stop();
    } catch (winrt::hresult_error const& e) {
      LogHresult(L"BluetoothLEAdvertisementWatcher.Stop", e);
    }
    bluetoothLEWatcher.Received(bluetoothLEWatcherReceivedToken);
  }
  bluetoothLEWatcher = nullptr;
}

void QuickBlueWindowsPlugin::HandleMethodCallInternal(
    const flutter::MethodCall<flutter::EncodableValue> &method_call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> &result) {
  // Already on the platform thread: run anything a missed window message left queued.
  RefreshWindow();
  RunPendingTasks();
  auto method_name = method_call.method_name();
  OutputDebugString((L"HandleMethodCall " + winrt::to_hstring(method_name) + L"\n").c_str());
  if (method_name.compare("isBluetoothAvailable") == 0) {
    if(!bluetoothRadio) {
      result->Error("Bluetooth unavailable","Bluetooth Radio not available on this device");
    } else {
      result->Success(EncodableValue(bluetoothRadio && bluetoothRadio.State() == RadioState::On));
      result.reset();
    }
  } else if (method_name.compare("startScan") == 0) {
    if (bluetoothRadio && bluetoothRadio.State() != RadioState::On) {
      result->Error("BluetoothOff", "Bluetooth is turned off");
      return;
    }
    try {
      StartWatcher();
    } catch (winrt::hresult_error const& e) {
      // Right after the radio is switched on, Start can fail. Rebuild the watcher and try once more.
      LogHresult(L"BluetoothLEAdvertisementWatcher.Start", e);
      StopWatcher();
      StartWatcher();
    }
    result->Success(nullptr);
    result.reset();
  } else if (method_name.compare("stopScan") == 0) {
    StopWatcher();
    result->Success(nullptr);
    result.reset();
  } else if (method_name.compare("connect") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto address = std::stoull(deviceId);
    // Answered before the work below, so the result is dropped straight
    // away: HandleMethodCall must not answer it again if that work throws.
    result->Success(nullptr);
    result.reset();
    if (connectedDevices.count(address) != 0) {
      SendConnectionState(address, "connected");
      return;
    }
    auto connectId = ++nextConnectId;
    pendingConnects[address] = connectId;
    ConnectAsync(address, connectId);
  } else if (method_name.compare("disconnect") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto address = std::stoull(deviceId);
    // A connect still in flight is called off; it closes its device when it returns.
    pendingConnects.erase(address);
    CleanConnection(address);
    // CleanConnection drops the status handler, so no other disconnected message follows.
    SendConnectionState(address, "disconnected");
    result->Success(nullptr);
    result.reset();
  } else if (method_name.compare("discoverServices") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto it = connectedDevices.find(std::stoull(deviceId));
    if (it == connectedDevices.end()) {
      result->Error("IllegalArgument", "Unknown devicesId:" + deviceId);
      return;
    }
    DiscoverServicesAsync(it->second->device);
    result->Success(nullptr);
    result.reset();
  } else if (method_name.compare("setNotifiable") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto service = std::get<std::string>(args[EncodableValue("service")]);
    auto characteristic = std::get<std::string>(args[EncodableValue("characteristic")]);
    auto bleInputProperty = std::get<std::string>(args[EncodableValue("bleInputProperty")]);
    auto it = connectedDevices.find(std::stoull(deviceId));
    if (it == connectedDevices.end()) {
      result->Error("IllegalArgument", "Unknown devicesId:" + deviceId);
      return;
    }
    // Answered once the descriptor write has completed or failed.
    SharedResult shared = std::move(result);
    SetNotifiableAsync(it->second->device, service, characteristic, CachedCharacteristic(*it->second, characteristic), bleInputProperty, shared);
  } else if (method_name.compare("requestMtu") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto expectedMtu = std::get<int32_t>(args[EncodableValue("expectedMtu")]);
    auto it = connectedDevices.find(std::stoull(deviceId));
    if (it == connectedDevices.end()) {
      result->Error("IllegalArgument", "Unknown devicesId:" + deviceId);
      return;
    }

    RequestMtuAsync(it->second->device, expectedMtu);
    result->Success(nullptr);
    result.reset();
  } else if (method_name.compare("readValue") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto service = std::get<std::string>(args[EncodableValue("service")]);
    auto characteristic = std::get<std::string>(args[EncodableValue("characteristic")]);
    auto it = connectedDevices.find(std::stoull(deviceId));
    if (it == connectedDevices.end()) {
      result->Error("IllegalArgument", "Unknown devicesId:" + deviceId);
      return;
    }

    ReadValueAsync(it->second->device, service, characteristic, CachedCharacteristic(*it->second, characteristic));
    result->Success(nullptr);
    result.reset();
  } else if (method_name.compare("writeValue") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto service = std::get<std::string>(args[EncodableValue("service")]);
    auto characteristic = std::get<std::string>(args[EncodableValue("characteristic")]);
    auto value = std::get<std::vector<uint8_t>>(args[EncodableValue("value")]);
    auto bleOutputProperty = std::get<std::string>(args[EncodableValue("bleOutputProperty")]);
    auto it = connectedDevices.find(std::stoull(deviceId));
    if (it == connectedDevices.end()) {
      result->Error("IllegalArgument", "Unknown devicesId:" + deviceId);
      return;
    }

    WriteValueAsync(it->second->device, service, characteristic, CachedCharacteristic(*it->second, characteristic), value, bleOutputProperty);
    result->Success(nullptr);
    result.reset();
  } else if (method_name.compare("isPaired") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto it = connectedDevices.find(std::stoull(deviceId));
    if (it == connectedDevices.end()) {
      result->Error("IllegalArgument", "Unknown devicesId:" + deviceId);
      return;
    }
    // Windows does not update a device object after a pairing, so this is the state at connect; pair answers for itself.
    result->Success(EncodableValue(it->second->device.DeviceInformation().Pairing().IsPaired()));
    result.reset();
  } else if (method_name.compare("pair") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto it = connectedDevices.find(std::stoull(deviceId));
    if (it == connectedDevices.end()) {
      result->Error("IllegalArgument", "Unknown devicesId:" + deviceId);
      return;
    }
    // Read while HandleMethodCall still owns the result, so a failure here is answered.
    auto custom = it->second->device.DeviceInformation().Pairing().Custom();
    // Answered once Windows has paired or refused.
    SharedResult shared = std::move(result);
    PairAsync(custom, shared);
  } else if (method_name.compare("getSystemDevices") == 0) {
    // Answered once Windows has listed the devices it holds.
    SharedResult shared = std::move(result);
    GetSystemDevicesAsync(shared);
  } else {
    result->NotImplemented();
  }
}

// Platform thread.
void QuickBlueWindowsPlugin::HandleScanResult(uint64_t address, std::string localName, std::vector<uint8_t> manufacturerDataHead, int32_t rssi) {
  if (deviceNames.size() >= kMaxDeviceNames) {
    deviceNames.clear();
    deviceNameLookups.clear();
  }
  auto name = localName;
  if (!name.empty()) {
    deviceNames[address] = name;
  } else {
    auto known = deviceNames.find(address);
    if (known != deviceNames.end()) {
      name = known->second;
    } else if (deviceNameLookups.insert(address).second) {
      // One lookup per address, for devices whose advertisement has no name.
      LookupDeviceNameAsync(address);
    }
  }
  if (scan_result_sink_) {
    scan_result_sink_->Success(EncodableMap{
      {"name", name},
      {"deviceId", std::to_string(address)},
      {"manufacturerDataHead", manufacturerDataHead},
      {"rssi", rssi},
    });
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::LookupDeviceNameAsync(uint64_t bluetoothAddress) {
  auto dispatcher = dispatcher_;
  auto self = this;
  try {
    auto device = co_await BluetoothLEDevice::FromBluetoothAddressAsync(bluetoothAddress);
    if (!device) co_return;
    auto name = winrt::to_string(device.Name());
    device.Close();
    if (name.empty()) co_return;
    dispatcher->Post([self, bluetoothAddress, name]() {
      if (self->deviceNames.count(bluetoothAddress) == 0) self->deviceNames[bluetoothAddress] = name;
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"LookupDeviceNameAsync", e);
  } catch (...) {}
}

std::unique_ptr<flutter::StreamHandlerError<EncodableValue>> QuickBlueWindowsPlugin::OnListenInternal(
    const EncodableValue* arguments, std::unique_ptr<flutter::EventSink<EncodableValue>>&& events)
{
  if (arguments == nullptr) {
    return nullptr;
  }
  auto args = std::get<EncodableMap>(*arguments);
  auto name = std::get<std::string>(args[EncodableValue("name")]);
  if (name.compare("scanResult") == 0) {
    scan_result_sink_ = std::move(events);
  }
  return nullptr;
}

std::unique_ptr<flutter::StreamHandlerError<EncodableValue>> QuickBlueWindowsPlugin::OnCancelInternal(
    const EncodableValue* arguments)
{
  if (arguments == nullptr) {
    return nullptr;
  }
  auto args = std::get<EncodableMap>(*arguments);
  auto name = std::get<std::string>(args[EncodableValue("name")]);
  if (name.compare("scanResult") == 0) {
      scan_result_sink_ = nullptr;
  }
  return nullptr;
}

winrt::fire_and_forget QuickBlueWindowsPlugin::ConnectAsync(uint64_t bluetoothAddress, uint64_t connectId) {
  auto dispatcher = dispatcher_;
  auto self = this;
  BluetoothLEDevice device{ nullptr };
  try {
    device = co_await BluetoothLEDevice::FromBluetoothAddressAsync(bluetoothAddress);
    if (!device) {
      OutputDebugString(L"ConnectAsync: device not found\n");
      dispatcher->Post([self, bluetoothAddress, connectId]() { self->FailConnect(bluetoothAddress, connectId); });
      co_return;
    }
    // Uncached, so the query has to reach the device: a paired meter that is off or taken fails here instead of answering from the system cache.
    auto queried = std::chrono::steady_clock::now();
    auto servicesResult = co_await device.GetGattServicesAsync(BluetoothCacheMode::Uncached);
    // Right after a link comes up the query can fail at once; an absent meter takes seconds to fail, so only a quick failure is asked again.
    if (servicesResult.Status() == GattCommunicationStatus::Unreachable && std::chrono::steady_clock::now() - queried < std::chrono::seconds(2)) {
      co_await winrt::resume_after(std::chrono::milliseconds(500));
      servicesResult = co_await device.GetGattServicesAsync(BluetoothCacheMode::Uncached);
    }
    if (servicesResult.Status() != GattCommunicationStatus::Success) {
      OutputDebugString((L"GetGattServicesAsync error: " + winrt::to_hstring((int32_t)servicesResult.Status()) + L"\n").c_str());
      CloseDeviceInBackground(device);
      dispatcher->Post([self, bluetoothAddress, connectId]() { self->FailConnect(bluetoothAddress, connectId); });
      co_return;
    }
    dispatcher->Post([self, bluetoothAddress, connectId, device]() {
      self->FinishConnect(bluetoothAddress, connectId, device);
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"ConnectAsync", e);
    if (device) CloseDeviceInBackground(device);
    dispatcher->Post([self, bluetoothAddress, connectId]() { self->FailConnect(bluetoothAddress, connectId); });
  }
}

// Platform thread.
void QuickBlueWindowsPlugin::FinishConnect(uint64_t bluetoothAddress, uint64_t connectId, BluetoothLEDevice device) {
  auto pending = pendingConnects.find(bluetoothAddress);
  if (pending == pendingConnects.end() || pending->second != connectId) {
    // Disconnected, or connected again, while this attempt was in flight.
    // Keeping it would hold the link open with nobody using it, and the
    // meter stops advertising while it is connected.
    try { device.Close(); } catch (...) {}
    return;
  }
  pendingConnects.erase(pending);
  if (connectedDevices.count(bluetoothAddress) != 0) {
    try { device.Close(); } catch (...) {}
    SendConnectionState(bluetoothAddress, "connected");
    return;
  }
  auto token = device.ConnectionStatusChanged(
      [dispatcher = dispatcher_, self = this](BluetoothLEDevice const& sender, IInspectable const&) {
        try {
          if (sender.ConnectionStatus() != BluetoothConnectionStatus::Disconnected) return;
          auto address = sender.BluetoothAddress();
          dispatcher->Post([self, address, sender]() { self->HandleDeviceDisconnected(address, sender); });
        } catch (winrt::hresult_error const& e) {
          LogHresult(L"BluetoothLEDevice ConnectionStatusChanged", e);
        }
      });
  connectedDevices.insert(std::make_pair(bluetoothAddress, std::make_unique<BluetoothDeviceAgent>(device, token)));
  // The uncached service query in ConnectAsync opened the link, so this reports a live one; the handler above reports a later drop.
  SendConnectionState(bluetoothAddress, "connected");
}

// Platform thread.
void QuickBlueWindowsPlugin::FailConnect(uint64_t bluetoothAddress, uint64_t connectId) {
  auto pending = pendingConnects.find(bluetoothAddress);
  // A stale attempt says nothing: the disconnect, or the newer attempt, reports the state.
  if (pending == pendingConnects.end() || pending->second != connectId) return;
  pendingConnects.erase(pending);
  SendConnectionState(bluetoothAddress, "disconnected");
}

// Platform thread.
void QuickBlueWindowsPlugin::HandleDeviceDisconnected(uint64_t bluetoothAddress, BluetoothLEDevice sender) {
  auto it = connectedDevices.find(bluetoothAddress);
  // Already cleaned up (a manual disconnect has reported it), or the event is
  // from an earlier connection to the same address.
  if (it == connectedDevices.end() || it->second->device != sender) return;
  CleanConnection(bluetoothAddress);
  SendConnectionState(bluetoothAddress, "disconnected");
}

// Runs on the platform thread. Closing the services and the device lets
// Windows drop the link once nothing else holds it.
void QuickBlueWindowsPlugin::CleanConnection(uint64_t bluetoothAddress) {
  auto node = connectedDevices.extract(bluetoothAddress);
  if (node.empty()) return;
  auto deviceAgent = std::move(node.mapped());
  try {
    deviceAgent->device.ConnectionStatusChanged(deviceAgent->connnectionStatusChangedToken);
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"CleanConnection ConnectionStatusChanged", e);
  }
  for (auto& tokenPair : deviceAgent->valueChangedTokens) {
    auto characteristic = deviceAgent->gattCharacteristics.find(tokenPair.first);
    if (characteristic == deviceAgent->gattCharacteristics.end()) continue;
    try {
      characteristic->second.ValueChanged(tokenPair.second);
    } catch (winrt::hresult_error const& e) {
      LogHresult(L"CleanConnection ValueChanged", e);
    }
  }
  for (auto& service : deviceAgent->openServices) {
    try {
      service.Close();
    } catch (winrt::hresult_error const& e) {
      LogHresult(L"CleanConnection GattDeviceService.Close", e);
    }
  }
  try {
    deviceAgent->device.Close();
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"CleanConnection BluetoothLEDevice.Close", e);
  }
}

// static, platform thread.
GattCharacteristic QuickBlueWindowsPlugin::CachedCharacteristic(BluetoothDeviceAgent const& agent, std::string const& characteristic) {
  auto it = agent.gattCharacteristics.find(characteristic);
  return it == agent.gattCharacteristics.end() ? GattCharacteristic{ nullptr } : it->second;
}

// Platform thread. Hands services to the connection's agent, which closes
// them on disconnect. With no agent for this device they are closed now.
void QuickBlueWindowsPlugin::KeepServices(uint64_t bluetoothAddress, BluetoothLEDevice device, std::vector<GattDeviceService> services) {
  auto it = connectedDevices.find(bluetoothAddress);
  if (it == connectedDevices.end() || it->second->device != device) {
    for (auto& service : services) CloseService(service);
    return;
  }
  auto& open = it->second->openServices;
  open.insert(open.end(), services.begin(), services.end());
}

// Platform thread. Caches a characteristic that a lookup found, so later calls
// reuse it. Its service goes to the agent; if the device is gone, or another
// lookup cached this characteristic first, the service is closed instead.
void QuickBlueWindowsPlugin::KeepCharacteristic(uint64_t bluetoothAddress, BluetoothLEDevice device, std::string characteristic, GattCharacteristic gattCharacteristic) {
  auto service = gattCharacteristic.Service();
  auto it = connectedDevices.find(bluetoothAddress);
  if (it == connectedDevices.end() || it->second->device != device ||
      it->second->gattCharacteristics.count(characteristic) != 0) {
    CloseService(service);
    return;
  }
  it->second->gattCharacteristics.insert_or_assign(characteristic, gattCharacteristic);
  it->second->openServices.push_back(service);
}

winrt::fire_and_forget QuickBlueWindowsPlugin::DiscoverServicesAsync(BluetoothLEDevice device) {
  auto dispatcher = dispatcher_;
  auto self = this;
  try {
    auto deviceId = std::to_string(device.BluetoothAddress());
    auto serviceResult = co_await device.GetGattServicesAsync();
    if (serviceResult.Status() != GattCommunicationStatus::Success) {
      // A message without a service would make Dart throw, so nothing is sent.
      OutputDebugString((L"DiscoverServicesAsync GetGattServicesAsync " + winrt::to_hstring((int32_t)serviceResult.Status()) + L"\n").c_str());
      co_return;
    }

    std::vector<GattDeviceService> services;
    for (auto s : serviceResult.Services()) {
      services.push_back(s);
      EncodableList characteristics;
      try {
        auto characteristicResult = co_await s.GetCharacteristicsAsync();
        if (characteristicResult.Status() == GattCommunicationStatus::Success) {
          for (auto c : characteristicResult.Characteristics()) {
            characteristics.push_back(to_uuidstr(c.Uuid()));
          }
        } else {
          OutputDebugString((L"DiscoverServicesAsync GetCharacteristicsAsync " + winrt::to_hstring((int32_t)characteristicResult.Status()) + L"\n").c_str());
        }
      } catch (winrt::hresult_error const& e) {
        LogHresult(L"DiscoverServicesAsync GetCharacteristicsAsync", e);
      }
      // Dart reads characteristics as a list, so it is always sent, empty if need be.
      PostToDart(dispatcher, self, EncodableMap{
        {"deviceId", deviceId},
        {"ServiceState", "discovered"},
        {"service", to_uuidstr(s.Uuid())},
        {"characteristics", characteristics},
      });
    }
    auto address = device.BluetoothAddress();
    dispatcher->Post([self, address, device, services]() { self->KeepServices(address, device, services); });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"DiscoverServicesAsync", e);
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::RequestMtuAsync(BluetoothLEDevice device, uint64_t expectedMtu) {
  auto dispatcher = dispatcher_;
  auto self = this;
  OutputDebugString(L"RequestMtuAsync expectedMtu\n");
  // Dart waits for an mtuConfig message after every requestMtu, so one is
  // always sent, with the ATT minimum when the session cannot be read.
  int64_t mtu = kDefaultMtu;
  try {
    auto gattSession = co_await GattSession::FromDeviceIdAsync(device.BluetoothDeviceId());
    if (gattSession) {
      mtu = (int64_t)gattSession.MaxPduSize();
      // An open GattSession keeps the link up, so it is closed straight away.
      gattSession.Close();
    } else {
      OutputDebugString(L"RequestMtuAsync: no GattSession\n");
    }
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"RequestMtuAsync", e);
  }
  PostToDart(dispatcher, self, EncodableMap{
    {"mtuConfig", mtu},
  });
}

// static
TypedEventHandler<GattCharacteristic, GattValueChangedEventArgs> QuickBlueWindowsPlugin::ValueChangedHandler(DispatcherPtr dispatcher, QuickBlueWindowsPlugin* plugin) {
  return [dispatcher, plugin](GattCharacteristic const& sender, GattValueChangedEventArgs const& args) {
    try {
      auto uuid = to_uuidstr(sender.Uuid());
      auto bytes = to_bytevc(args.CharacteristicValue());
      auto deviceId = std::to_string(sender.Service().Device().BluetoothAddress());
      OutputDebugString((L"GattCharacteristic ValueChanged " + winrt::to_hstring(uuid) + L", " + winrt::to_hstring(to_hexstring(bytes)) + L"\n").c_str());
      PostToDart(dispatcher, plugin, EncodableMap{
        {"deviceId", deviceId},
        {"characteristicValue", EncodableMap{
          {"characteristic", uuid},
          {"value", bytes},
        }},
      });
    } catch (winrt::hresult_error const& e) {
      LogHresult(L"GattCharacteristic ValueChanged", e);
    }
  };
}

winrt::fire_and_forget QuickBlueWindowsPlugin::SetNotifiableAsync(BluetoothLEDevice device, std::string service, std::string characteristic, GattCharacteristic cached, std::string bleInputProperty, SharedResult result) {
  auto dispatcher = dispatcher_;
  auto self = this;
  auto fail = [dispatcher, result](std::string code, std::string message) {
    dispatcher->Post([result, code, message]() { result->Error(code, message); });
  };
  try {
    auto address = device.BluetoothAddress();
    auto gattCharacteristic = cached;
    auto foundNow = !cached;
    if (foundNow) gattCharacteristic = co_await FindCharacteristicAsync(device, service, characteristic);
    if (!gattCharacteristic) {
      OutputDebugString((L"SetNotifiableAsync: characteristic not found " + winrt::to_hstring(characteristic) + L"\n").c_str());
      fail("Characteristic unavailable", service + "/" + characteristic);
      co_return;
    }
    auto descriptorValue = bleInputProperty == "notification" ? GattClientCharacteristicConfigurationDescriptorValue::Notify
      : bleInputProperty == "indication" ? GattClientCharacteristicConfigurationDescriptorValue::Indicate
      : GattClientCharacteristicConfigurationDescriptorValue::None;
    auto subscribe = descriptorValue != GattClientCharacteristicConfigurationDescriptorValue::None;
    // The handler goes in before the descriptor is written, so a value the
    // device pushes right after the write is not missed.
    winrt::event_token token{};
    if (subscribe) token = gattCharacteristic.ValueChanged(ValueChangedHandler(dispatcher, self));
    auto writeStatus = GattCommunicationStatus::Unreachable;
    try {
      writeStatus = co_await gattCharacteristic.WriteClientCharacteristicConfigurationDescriptorAsync(descriptorValue);
    } catch (winrt::hresult_error const& e) {
      LogHresult(L"WriteClientCharacteristicConfigurationDescriptorAsync", e);
    }
    auto written = writeStatus == GattCommunicationStatus::Success;
    if (!written)
      OutputDebugString((L"WriteClientCharacteristicConfigurationDescriptorAsync " + winrt::to_hstring((int32_t)writeStatus) + L"\n").c_str());

    dispatcher->Post([self, address, device, characteristic, subscribe, written, writeStatus, token, gattCharacteristic, foundNow, result]() {
      auto it = self->connectedDevices.find(address);
      if (it != self->connectedDevices.end() && it->second->device != device) it = self->connectedDevices.end();
      if (!written || it == self->connectedDevices.end()) {
        if (subscribe) {
          try { gattCharacteristic.ValueChanged(token); } catch (...) {}
        }
        // A characteristic this call looked up is kept for the next call while
        // the device is connected, and its service closed otherwise.
        if (foundNow) self->KeepCharacteristic(address, device, characteristic, gattCharacteristic);
        if (!written) {
          result->Error("DescriptorWriteFailed", "GATT status " + std::to_string((int32_t)writeStatus));
        } else {
          result->Error("Disconnected", "Device disconnected: " + std::to_string(address));
        }
        return;
      }
      auto &agent = *it->second;
      // Drop an earlier subscription on this characteristic before keeping the new one.
      auto earlier = agent.valueChangedTokens.find(characteristic);
      auto known = agent.gattCharacteristics.find(characteristic);
      if (earlier != agent.valueChangedTokens.end()) {
        if (known != agent.gattCharacteristics.end()) {
          try { known->second.ValueChanged(earlier->second); } catch (...) {}
        }
        agent.valueChangedTokens.erase(earlier);
      }
      if (foundNow) {
        // The subscription lives on this object, so it replaces any cached
        // one; the older object's service stays open until disconnect.
        agent.gattCharacteristics.insert_or_assign(characteristic, gattCharacteristic);
        agent.openServices.push_back(gattCharacteristic.Service());
      }
      if (subscribe) agent.valueChangedTokens[characteristic] = token;
      result->Success(nullptr);
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"SetNotifiableAsync", e);
    fail("WinRTError", winrt::to_string(e.message()));
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::ReadValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic, GattCharacteristic cached) {
  auto dispatcher = dispatcher_;
  auto self = this;
  uint64_t address = 0;
  GattCharacteristic found{ nullptr };
  try {
    address = device.BluetoothAddress();
    auto deviceId = std::to_string(address);
    auto gattCharacteristic = cached;
    if (!gattCharacteristic) {
      found = co_await FindCharacteristicAsync(device, service, characteristic);
      gattCharacteristic = found;
    }
    if (!gattCharacteristic) {
      OutputDebugString((L"ReadValueAsync: characteristic not found " + winrt::to_hstring(characteristic) + L"\n").c_str());
    } else {
      auto readValueResult = co_await gattCharacteristic.ReadValueAsync();
      if (readValueResult.Status() != GattCommunicationStatus::Success || !readValueResult.Value()) {
        OutputDebugString((L"ReadValueAsync " + winrt::to_hstring((int32_t)readValueResult.Status()) + L"\n").c_str());
      } else {
        auto bytes = to_bytevc(readValueResult.Value());
        OutputDebugString((L"ReadValueAsync " + winrt::to_hstring(characteristic) + L", " + winrt::to_hstring(to_hexstring(bytes)) + L"\n").c_str());
        PostToDart(dispatcher, self, EncodableMap{
          {"deviceId", deviceId},
          {"characteristicValue", EncodableMap{
            {"characteristic", characteristic},
            {"value", bytes},
          }},
        });
      }
    }
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"ReadValueAsync", e);
  }
  // A characteristic looked up here is cached once the read is over, and
  // its service closed then if the device has gone in the meantime.
  if (found) {
    dispatcher->Post([self, address, device, characteristic, found]() {
      self->KeepCharacteristic(address, device, characteristic, found);
    });
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::WriteValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic, GattCharacteristic cached, std::vector<uint8_t> value, std::string bleOutputProperty) {
  auto dispatcher = dispatcher_;
  auto self = this;
  uint64_t address = 0;
  GattCharacteristic found{ nullptr };
  try {
    address = device.BluetoothAddress();
    auto gattCharacteristic = cached;
    if (!gattCharacteristic) {
      found = co_await FindCharacteristicAsync(device, service, characteristic);
      gattCharacteristic = found;
    }
    if (!gattCharacteristic) {
      OutputDebugString((L"WriteValueAsync: characteristic not found " + winrt::to_hstring(characteristic) + L"\n").c_str());
    } else {
      auto writeOption = bleOutputProperty.compare("withoutResponse") == 0 ? GattWriteOption::WriteWithoutResponse : GattWriteOption::WriteWithResponse;
      auto writeValueStatus = co_await gattCharacteristic.WriteValueAsync(from_bytevc(value), writeOption);
      OutputDebugString((L"WriteValueAsync " + winrt::to_hstring(characteristic) + L", " + winrt::to_hstring(to_hexstring(value)) + L", " + winrt::to_hstring((int32_t)writeValueStatus) + L"\n").c_str());
    }
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"WriteValueAsync", e);
  }
  // As for a read: cached, or its service closed, once the write is over.
  if (found) {
    dispatcher->Post([self, address, device, characteristic, found]() {
      self->KeepCharacteristic(address, device, characteristic, found);
    });
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::PairAsync(DeviceInformationCustomPairing custom, SharedResult result) {
  auto dispatcher = dispatcher_;
  winrt::event_token token{};
  try {
    // Runs on a WinRT thread. The meter pairs with Just Works, so there is nothing to show or to compare.
    token = custom.PairingRequested([](DeviceInformationCustomPairing const&, DevicePairingRequestedEventArgs const& args) {
      try {
        if (args.PairingKind() == DevicePairingKinds::ConfirmOnly) args.Accept();
      } catch (winrt::hresult_error const& e) {
        LogHresult(L"PairingRequested", e);
      }
    });
    // Called before the first suspension, so on the platform thread: Windows shows its pairing prompt only for a request made on a UI thread.
    auto pairingResult = co_await custom.PairAsync(DevicePairingKinds::ConfirmOnly, DevicePairingProtectionLevel::Encryption);
    auto status = pairingResult.Status();
    auto paired = status == DevicePairingResultStatus::Paired || status == DevicePairingResultStatus::AlreadyPaired;
    OutputDebugString((L"PairAsync status " + winrt::to_hstring(static_cast<int32_t>(status)) + L"\n").c_str());
    dispatcher->Post([result, status, paired]() {
      result->Success(EncodableValue(EncodableMap{
        {EncodableValue("status"), EncodableValue(static_cast<int32_t>(status))},
        {EncodableValue("paired"), EncodableValue(paired)},
      }));
    });
  } catch (winrt::hresult_error const& e) {
    // Windows can throw instead of returning a status; Dart gets an error then and has to read it as not paired.
    LogHresult(L"PairAsync", e);
    auto message = winrt::to_string(e.message());
    auto code = HresultCode(e);
    dispatcher->Post([result, message, code]() { result->Error("WinRTError", message, EncodableValue(code)); });
  }
  // The answer is already posted, so a failure to unregister cannot change it.
  if (token) {
    try { custom.PairingRequested(token); } catch (...) {}
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::GetSystemDevicesAsync(SharedResult result) {
  auto dispatcher = dispatcher_;
  try {
    auto selector = BluetoothLEDevice::GetDeviceSelectorFromConnectionStatus(BluetoothConnectionStatus::Connected);
    auto connected = co_await DeviceInformation::FindAllAsync(selector, { kDeviceAddressProperty });
    EncodableList devices;
    for (auto&& info : connected) {
      try {
        auto address = ParseBluetoothAddress(winrt::to_string(winrt::unbox_value_or<winrt::hstring>(info.Properties().TryLookup(kDeviceAddressProperty), L"")));
        if (address == 0) {
          // The id ends with the address. Opening the device to ask for it would add one more holder of its link.
          auto id = winrt::to_string(info.Id());
          if (id.size() >= kBluetoothAddressLength) address = ParseBluetoothAddress(id.substr(id.size() - kBluetoothAddressLength));
        }
        if (address == 0) continue;
        devices.push_back(EncodableValue(EncodableMap{
          {EncodableValue("deviceId"), EncodableValue(std::to_string(address))},
          {EncodableValue("name"), EncodableValue(winrt::to_string(info.Name()))},
        }));
      } catch (winrt::hresult_error const& e) {
        LogHresult(L"GetSystemDevicesAsync device", e);
      }
    }
    dispatcher->Post([result, devices]() { result->Success(EncodableValue(devices)); });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"GetSystemDevicesAsync", e);
    auto message = winrt::to_string(e.message());
    auto code = HresultCode(e);
    dispatcher->Post([result, message, code]() { result->Error("WinRTError", message, EncodableValue(code)); });
  }
}

}  // namespace

void QuickBlueWindowsPluginRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar) {
  QuickBlueWindowsPlugin::RegisterWithRegistrar(
      flutter::PluginRegistrarManager::GetInstance()
          ->GetRegistrar<flutter::PluginRegistrarWindows>(registrar));
}
