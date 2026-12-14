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

struct BluetoothDeviceAgent {
  BluetoothLEDevice device;
  winrt::event_token connnectionStatusChangedToken;
  std::map<std::string, GattDeviceService> gattServices;
  std::map<std::string, GattCharacteristic> gattCharacteristics;
  std::map<std::string, winrt::event_token> valueChangedTokens;

  BluetoothDeviceAgent(BluetoothLEDevice device, winrt::event_token connnectionStatusChangedToken)
      : device(device),
        connnectionStatusChangedToken(connnectionStatusChangedToken) {}

  ~BluetoothDeviceAgent() {
    device = nullptr;
  }
};

// Looks the characteristic up on the device each time. It holds no reference to
// a BluetoothDeviceAgent, because the agent can be removed while this awaits.
IAsyncOperation<GattCharacteristic> FindCharacteristicAsync(BluetoothLEDevice device, std::string service, std::string characteristic) {
  auto serviceResult = co_await device.GetGattServicesAsync();
  if (serviceResult.Status() != GattCommunicationStatus::Success)
    co_return nullptr;

  for (auto s : serviceResult.Services()) {
    if (to_uuidstr(s.Uuid()) != service)
      continue;
    auto characteristicResult = co_await s.GetCharacteristicsAsync();
    if (characteristicResult.Status() != GattCommunicationStatus::Success)
      co_return nullptr;
    for (auto c : characteristicResult.Characteristics())
      if (to_uuidstr(c.Uuid()) == characteristic)
        co_return c;
  }
  co_return nullptr;
}

void LogHresult(const wchar_t* where, winrt::hresult_error const& e) {
  std::wstringstream ss;
  ss << where << L" failed: 0x" << std::hex << static_cast<uint32_t>(e.code().value) << L" " << std::wstring(e.message()) << L"\n";
  OutputDebugString(ss.str().c_str());
}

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

  // Flutter channels may only be used on the platform thread, but WinRT
  // callbacks and coroutines resume on thread pool threads. Everything that
  // touches a channel or the plugin's maps goes through RunOnPlatformThread.
  flutter::PluginRegistrarWindows *registrar_ = nullptr;
  int window_proc_id_ = -1;
  UINT run_on_platform_thread_message_ = 0;
  std::mutex pending_tasks_mutex_;
  std::deque<std::function<void()>> pending_tasks_;
  void RunOnPlatformThread(std::function<void()> task);
  void RunPendingTasks();
  std::optional<LRESULT> HandleWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

  std::unique_ptr<flutter::BasicMessageChannel<EncodableValue>> message_connector_;
  void SendMessageOnPlatformThread(EncodableMap message);
  void SendConnectionState(uint64_t bluetoothAddress, std::string state);

  std::unique_ptr<flutter::EventSink<EncodableValue>> scan_result_sink_;

  Radio bluetoothRadio{ nullptr };

  BluetoothLEAdvertisementWatcher bluetoothLEWatcher{ nullptr };
  winrt::event_token bluetoothLEWatcherReceivedToken;
  void StartWatcher();
  void StopWatcher();
  void BluetoothLEWatcher_Received(BluetoothLEAdvertisementWatcher sender, BluetoothLEAdvertisementReceivedEventArgs args);
  // Names learned from advertisements or from a one-time device lookup, by address.
  std::map<uint64_t, std::string> deviceNames{};
  std::set<uint64_t> deviceNameLookups{};
  winrt::fire_and_forget LookupDeviceNameAsync(uint64_t bluetoothAddress);

  std::map<uint64_t, std::unique_ptr<BluetoothDeviceAgent>> connectedDevices{};

  winrt::fire_and_forget ConnectAsync(uint64_t bluetoothAddress);
  void BluetoothLEDevice_ConnectionStatusChanged(BluetoothLEDevice sender, IInspectable args);
  void CleanConnection(uint64_t bluetoothAddress);
  winrt::fire_and_forget DiscoverServicesAsync(BluetoothLEDevice device);
  winrt::fire_and_forget SetNotifiableAsync(BluetoothLEDevice device, std::string service, std::string characteristic, std::string bleInputProperty);
  winrt::fire_and_forget RequestMtuAsync(BluetoothLEDevice device, uint64_t expectedMtu);
  winrt::fire_and_forget ReadValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic);
  winrt::fire_and_forget WriteValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic, std::vector<uint8_t> value, std::string bleOutputProperty);
  void GattCharacteristic_ValueChanged(GattCharacteristic sender, GattValueChangedEventArgs args);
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
  run_on_platform_thread_message_ = RegisterWindowMessage(L"QuickBlueWindowsPlugin.RunOnPlatformThread");
  window_proc_id_ = registrar_->RegisterTopLevelWindowProcDelegate(
      [this](HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        return HandleWindowProc(hwnd, message, wparam, lparam);
      });
  InitializeAsync();
}

QuickBlueWindowsPlugin::~QuickBlueWindowsPlugin() {
  if (registrar_ && window_proc_id_ != -1) {
    registrar_->UnregisterTopLevelWindowProcDelegate(window_proc_id_);
  }
  try {
    StopWatcher();
  } catch (...) {}
}

void QuickBlueWindowsPlugin::RunOnPlatformThread(std::function<void()> task) {
  HWND window = nullptr;
  if (registrar_ && registrar_->GetView()) {
    window = GetAncestor(registrar_->GetView()->GetNativeWindow(), GA_ROOT);
  }
  {
    std::lock_guard<std::mutex> lock(pending_tasks_mutex_);
    pending_tasks_.push_back(std::move(task));
  }
  if (window == nullptr || !PostMessage(window, run_on_platform_thread_message_, 0, 0)) {
    OutputDebugString(L"QuickBlueWindowsPlugin: no window to post to, task waits for the next one\n");
  }
}

void QuickBlueWindowsPlugin::RunPendingTasks() {
  std::deque<std::function<void()>> tasks;
  {
    std::lock_guard<std::mutex> lock(pending_tasks_mutex_);
    tasks.swap(pending_tasks_);
  }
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
  if (message == run_on_platform_thread_message_) {
    RunPendingTasks();
    return 0;
  }
  return std::nullopt;
}

void QuickBlueWindowsPlugin::SendMessageOnPlatformThread(EncodableMap message) {
  RunOnPlatformThread([this, message = std::move(message)]() {
    if (message_connector_) message_connector_->Send(message);
  });
}

void QuickBlueWindowsPlugin::SendConnectionState(uint64_t bluetoothAddress, std::string state) {
  SendMessageOnPlatformThread(EncodableMap{
    {"deviceId", std::to_string(bluetoothAddress)},
    {"ConnectionState", state},
  });
}

winrt::fire_and_forget QuickBlueWindowsPlugin::InitializeAsync() {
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
    RunOnPlatformThread([this, found]() { bluetoothRadio = found; });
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
    if (result) {
      std::stringstream code;
      code << "0x" << std::hex << static_cast<uint32_t>(e.code().value);
      result->Error("WinRTError", winrt::to_string(e.message()), EncodableValue(code.str()));
    }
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
    bluetoothLEWatcherReceivedToken = bluetoothLEWatcher.Received({ this, &QuickBlueWindowsPlugin::BluetoothLEWatcher_Received });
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
  RunPendingTasks();
  auto method_name = method_call.method_name();
  OutputDebugString((L"HandleMethodCall " + winrt::to_hstring(method_name) + L"\n").c_str());
  if (method_name.compare("isBluetoothAvailable") == 0) {
    if(!bluetoothRadio) {
      result->Error("Bluetooth unavailable","Bluetooth Radio not available on this device");
    } else {
      result->Success(EncodableValue(bluetoothRadio && bluetoothRadio.State() == RadioState::On));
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
  } else if (method_name.compare("stopScan") == 0) {
    StopWatcher();
    result->Success(nullptr);
  } else if (method_name.compare("connect") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    ConnectAsync(std::stoull(deviceId));
    result->Success(nullptr);
  } else if (method_name.compare("disconnect") == 0) {
    auto args = std::get<EncodableMap>(*method_call.arguments());
    auto deviceId = std::get<std::string>(args[EncodableValue("deviceId")]);
    auto address = std::stoull(deviceId);
    CleanConnection(address);
    // CleanConnection drops the status handler, so no other disconnected message follows.
    SendConnectionState(address, "disconnected");
    result->Success(nullptr);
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

    SetNotifiableAsync(it->second->device, service, characteristic, bleInputProperty);
    result->Success(nullptr);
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

    ReadValueAsync(it->second->device, service, characteristic);
    result->Success(nullptr);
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

    WriteValueAsync(it->second->device, service, characteristic, value, bleOutputProperty);
    result->Success(nullptr);
  } else {
    result->NotImplemented();
  }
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

void QuickBlueWindowsPlugin::BluetoothLEWatcher_Received(
    BluetoothLEAdvertisementWatcher sender,
    BluetoothLEAdvertisementReceivedEventArgs args) {
  // Runs on a thread pool thread. It used to open a BluetoothLEDevice for
  // every advertisement; those lookups outlived stopScan and their
  // exceptions ended the app (0xC000027B). Now it reads the advertisement only.
  try {
    auto address = args.BluetoothAddress();
    auto localName = winrt::to_string(args.Advertisement().LocalName());
    auto manufacturerDataHead = parseManufacturerDataHead(args.Advertisement());
    auto rssi = static_cast<int32_t>(args.RawSignalStrengthInDBm());
    RunOnPlatformThread([this, address, localName, manufacturerDataHead, rssi]() {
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
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"BluetoothLEWatcher_Received", e);
  } catch (...) {
    OutputDebugString(L"BluetoothLEWatcher_Received failed\n");
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::LookupDeviceNameAsync(uint64_t bluetoothAddress) {
  try {
    auto device = co_await BluetoothLEDevice::FromBluetoothAddressAsync(bluetoothAddress);
    if (!device) co_return;
    auto name = winrt::to_string(device.Name());
    device.Close();
    if (name.empty()) co_return;
    RunOnPlatformThread([this, bluetoothAddress, name]() {
      if (deviceNames.count(bluetoothAddress) == 0) deviceNames[bluetoothAddress] = name;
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

winrt::fire_and_forget QuickBlueWindowsPlugin::ConnectAsync(uint64_t bluetoothAddress) {
  try {
    auto device = co_await BluetoothLEDevice::FromBluetoothAddressAsync(bluetoothAddress);
    if (!device) {
      OutputDebugString(L"ConnectAsync: device not found\n");
      SendConnectionState(bluetoothAddress, "disconnected");
      co_return;
    }
    auto servicesResult = co_await device.GetGattServicesAsync();
    if (servicesResult.Status() != GattCommunicationStatus::Success) {
      OutputDebugString((L"GetGattServicesAsync error: " + winrt::to_hstring((int32_t)servicesResult.Status()) + L"\n").c_str());
      device.Close();
      SendConnectionState(bluetoothAddress, "disconnected");
      co_return;
    }
    RunOnPlatformThread([this, bluetoothAddress, device]() {
      if (connectedDevices.count(bluetoothAddress) != 0) {
        // Already connected by an earlier call; keep that one.
        device.Close();
      } else {
        auto connnectionStatusChangedToken = device.ConnectionStatusChanged({ this, &QuickBlueWindowsPlugin::BluetoothLEDevice_ConnectionStatusChanged });
        connectedDevices.insert(std::make_pair(bluetoothAddress, std::make_unique<BluetoothDeviceAgent>(device, connnectionStatusChangedToken)));
      }
      message_connector_->Send(EncodableMap{
        {"deviceId", std::to_string(bluetoothAddress)},
        {"ConnectionState", "connected"},
      });
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"ConnectAsync", e);
    SendConnectionState(bluetoothAddress, "disconnected");
  }
}

void QuickBlueWindowsPlugin::BluetoothLEDevice_ConnectionStatusChanged(BluetoothLEDevice sender, IInspectable args) {
  try {
    auto address = sender.BluetoothAddress();
    auto status = sender.ConnectionStatus();
    OutputDebugString((L"ConnectionStatusChanged " + winrt::to_hstring((int32_t)status) + L"\n").c_str());
    if (status == BluetoothConnectionStatus::Disconnected) {
      RunOnPlatformThread([this, address]() {
        CleanConnection(address);
        message_connector_->Send(EncodableMap{
          {"deviceId", std::to_string(address)},
          {"ConnectionState", "disconnected"},
        });
      });
    }
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"BluetoothLEDevice_ConnectionStatusChanged", e);
  }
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
  for (auto& servicePair : deviceAgent->gattServices) {
    try {
      servicePair.second.Close();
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

winrt::fire_and_forget QuickBlueWindowsPlugin::DiscoverServicesAsync(BluetoothLEDevice device) {
  try {
    auto deviceId = std::to_string(device.BluetoothAddress());
    auto serviceResult = co_await device.GetGattServicesAsync();
    if (serviceResult.Status() != GattCommunicationStatus::Success) {
      SendMessageOnPlatformThread(EncodableMap{
        {"deviceId", deviceId},
        {"ServiceState", "discovered"}
      });
      co_return;
    }

    for (auto s : serviceResult.Services()) {
      auto characteristicResult = co_await s.GetCharacteristicsAsync();
      auto msg = EncodableMap{
        {"deviceId", deviceId},
        {"ServiceState", "discovered"},
        {"service", to_uuidstr(s.Uuid())}
      };
      if (characteristicResult.Status() == GattCommunicationStatus::Success) {
        EncodableList characteristics;
        for (auto c : characteristicResult.Characteristics()) {
          characteristics.push_back(to_uuidstr(c.Uuid()));
        }
        msg.insert({"characteristics", characteristics});
      }
      SendMessageOnPlatformThread(msg);
    }
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"DiscoverServicesAsync", e);
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::RequestMtuAsync(BluetoothLEDevice device, uint64_t expectedMtu) {
  OutputDebugString(L"RequestMtuAsync expectedMtu");
  try {
    auto gattSession = co_await GattSession::FromDeviceIdAsync(device.BluetoothDeviceId());
    if (!gattSession) co_return;
    auto mtu = (int64_t)gattSession.MaxPduSize();
    // An open GattSession keeps the link up, so it is closed straight away.
    gattSession.Close();
    SendMessageOnPlatformThread(EncodableMap{
      {"mtuConfig", mtu},
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"RequestMtuAsync", e);
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::SetNotifiableAsync(BluetoothLEDevice device, std::string service, std::string characteristic, std::string bleInputProperty) {
  try {
    auto address = device.BluetoothAddress();
    auto gattCharacteristic = co_await FindCharacteristicAsync(device, service, characteristic);
    if (!gattCharacteristic) {
      OutputDebugString((L"SetNotifiableAsync: characteristic not found " + winrt::to_hstring(characteristic) + L"\n").c_str());
      co_return;
    }
    auto descriptorValue = bleInputProperty == "notification" ? GattClientCharacteristicConfigurationDescriptorValue::Notify
      : bleInputProperty == "indication" ? GattClientCharacteristicConfigurationDescriptorValue::Indicate
      : GattClientCharacteristicConfigurationDescriptorValue::None;
    auto writeDescriptorStatus = co_await gattCharacteristic.WriteClientCharacteristicConfigurationDescriptorAsync(descriptorValue);
    if (writeDescriptorStatus != GattCommunicationStatus::Success)
      OutputDebugString((L"WriteClientCharacteristicConfigurationDescriptorAsync " + winrt::to_hstring((int32_t)writeDescriptorStatus) + L"\n").c_str());

    RunOnPlatformThread([this, address, service, characteristic, bleInputProperty, gattCharacteristic]() {
      auto it = connectedDevices.find(address);
      if (it == connectedDevices.end()) return;  // Disconnected meanwhile.
      auto &agent = *it->second;
      // Drop an earlier subscription on this characteristic before adding a new one.
      auto token = agent.valueChangedTokens.find(characteristic);
      auto known = agent.gattCharacteristics.find(characteristic);
      if (token != agent.valueChangedTokens.end()) {
        if (known != agent.gattCharacteristics.end()) known->second.ValueChanged(token->second);
        agent.valueChangedTokens.erase(token);
      }
      agent.gattCharacteristics.insert_or_assign(characteristic, gattCharacteristic);
      agent.gattServices.insert_or_assign(service, gattCharacteristic.Service());
      if (bleInputProperty != "disabled") {
        agent.valueChangedTokens[characteristic] = gattCharacteristic.ValueChanged({ this, &QuickBlueWindowsPlugin::GattCharacteristic_ValueChanged });
      }
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"SetNotifiableAsync", e);
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::ReadValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic) {
  try {
    auto deviceId = std::to_string(device.BluetoothAddress());
    auto gattCharacteristic = co_await FindCharacteristicAsync(device, service, characteristic);
    if (!gattCharacteristic) co_return;
    auto readValueResult = co_await gattCharacteristic.ReadValueAsync();
    if (readValueResult.Status() != GattCommunicationStatus::Success || !readValueResult.Value()) co_return;
    auto bytes = to_bytevc(readValueResult.Value());
    OutputDebugString((L"ReadValueAsync " + winrt::to_hstring(characteristic) + L", " + winrt::to_hstring(to_hexstring(bytes)) + L"\n").c_str());
    SendMessageOnPlatformThread(EncodableMap{
      {"deviceId", deviceId},
      {"characteristicValue", EncodableMap{
        {"characteristic", characteristic},
        {"value", bytes},
      }},
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"ReadValueAsync", e);
  }
}

winrt::fire_and_forget QuickBlueWindowsPlugin::WriteValueAsync(BluetoothLEDevice device, std::string service, std::string characteristic, std::vector<uint8_t> value, std::string bleOutputProperty) {
  try {
    auto gattCharacteristic = co_await FindCharacteristicAsync(device, service, characteristic);
    if (!gattCharacteristic) co_return;
    auto writeOption = bleOutputProperty.compare("withoutResponse") == 0 ? GattWriteOption::WriteWithoutResponse : GattWriteOption::WriteWithResponse;
    auto writeValueStatus = co_await gattCharacteristic.WriteValueAsync(from_bytevc(value), writeOption);
    OutputDebugString((L"WriteValueAsync " + winrt::to_hstring(characteristic) + L", " + winrt::to_hstring(to_hexstring(value)) + L", " + winrt::to_hstring((int32_t)writeValueStatus) + L"\n").c_str());
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"WriteValueAsync", e);
  }
}

void QuickBlueWindowsPlugin::GattCharacteristic_ValueChanged(GattCharacteristic sender, GattValueChangedEventArgs args) {
  try {
    auto uuid = to_uuidstr(sender.Uuid());
    auto bytes = to_bytevc(args.CharacteristicValue());
    auto deviceId = std::to_string(sender.Service().Device().BluetoothAddress());
    OutputDebugString((L"GattCharacteristic_ValueChanged " + winrt::to_hstring(uuid) + L", " + winrt::to_hstring(to_hexstring(bytes)) + L"\n").c_str());
    SendMessageOnPlatformThread(EncodableMap{
      {"deviceId", deviceId},
      {"characteristicValue", EncodableMap{
        {"characteristic", uuid},
        {"value", bytes},
      }},
    });
  } catch (winrt::hresult_error const& e) {
    LogHresult(L"GattCharacteristic_ValueChanged", e);
  }
}

}  // namespace

void QuickBlueWindowsPluginRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar) {
  QuickBlueWindowsPlugin::RegisterWithRegistrar(
      flutter::PluginRegistrarManager::GetInstance()
          ->GetRegistrar<flutter::PluginRegistrarWindows>(registrar));
}
