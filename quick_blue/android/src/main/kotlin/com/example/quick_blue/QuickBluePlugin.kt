package com.example.quick_blue

import android.annotation.SuppressLint
import android.bluetooth.*
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanResult
import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.annotation.NonNull
import io.flutter.embedding.engine.plugins.FlutterPlugin
import io.flutter.plugin.common.*
import io.flutter.plugin.common.MethodChannel.MethodCallHandler
import io.flutter.plugin.common.MethodChannel.Result
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.*

private const val TAG = "QuickBluePlugin"

/** QuickBluePlugin */
@SuppressLint("MissingPermission")
class QuickBluePlugin: FlutterPlugin, MethodCallHandler, EventChannel.StreamHandler {
  /// The MethodChannel that will the communication between Flutter and native Android
  ///
  /// This local reference serves to register the plugin with the Flutter Engine and unregister it
  /// when the Flutter Engine is detached from the Activity
  private lateinit var method : MethodChannel
  private lateinit var eventScanResult : EventChannel
  private lateinit var messageConnector: BasicMessageChannel<Any>

  override fun onAttachedToEngine(@NonNull flutterPluginBinding: FlutterPlugin.FlutterPluginBinding) {
    method = MethodChannel(flutterPluginBinding.binaryMessenger, "quick_blue/method")
    eventScanResult = EventChannel(flutterPluginBinding.binaryMessenger, "quick_blue/event.scanResult")
    messageConnector = BasicMessageChannel(flutterPluginBinding.binaryMessenger, "quick_blue/message.connector", StandardMessageCodec.INSTANCE)

    method.setMethodCallHandler(this)
    eventScanResult.setStreamHandler(this)

    context = flutterPluginBinding.applicationContext
    mainThreadHandler = Handler(Looper.getMainLooper())
    bluetoothManager = flutterPluginBinding.applicationContext.getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager
  }

  override fun onDetachedFromEngine(@NonNull binding: FlutterPlugin.FlutterPluginBinding) {
    bluetoothManager.adapter.bluetoothLeScanner?.stopScan(scanCallback)

    eventScanResult.setStreamHandler(null)
    method.setMethodCallHandler(null)
  }

  private lateinit var context: Context
  private lateinit var mainThreadHandler: Handler
  private lateinit var bluetoothManager: BluetoothManager

  private val knownGatts = mutableListOf<BluetoothGatt>()

  // Android runs one GATT operation at a time per connection; a second
  // writeDescriptor issued before the first one completes returns false and is
  // lost. Descriptor writes are queued and sent one by one. Each write answers
  // its setNotifiable call when it completes, fails or times out.
  //
  // A write that times out still holds its place until its late
  // onDescriptorWrite arrives (Android holds a CCCD write while the pairing
  // dialog is up), so that callback can never be taken for a later write to
  // the same descriptor object.
  private class DescriptorWrite(
    val descriptor: BluetoothGattDescriptor,
    val value: ByteArray,
    val result: Result,
    var retried: Boolean = false,
    var answered: Boolean = false
  )
  private val pendingDescriptorWrites = mutableMapOf<String, java.util.ArrayDeque<DescriptorWrite>>()
  private val descriptorWriteInFlight = mutableMapOf<String, DescriptorWrite>()
  // Addresses whose first write is waiting out the retry delay; nothing else
  // may start on them in that time.
  private val descriptorWriteRetrying = mutableSetOf<String>()

  private fun sendMessage(messageChannel: BasicMessageChannel<Any>, message: Map<String, Any>) {
    mainThreadHandler.post { messageChannel.send(message) }
  }

  override fun onMethodCall(@NonNull call: MethodCall, @NonNull result: Result) {
    when (call.method) {
      "isBluetoothAvailable" -> {
        result.success(bluetoothManager.adapter.isEnabled)
      }
      "startScan" -> {
        val adapter = bluetoothManager.adapter
        val scanner = if (adapter?.isEnabled == true) adapter.bluetoothLeScanner else null
        if (scanner == null) {
          // Same error as on Windows, so Dart can tell a scan that never started.
          return result.error("BluetoothOff", "Bluetooth is turned off", null)
        }
        scanner.startScan(scanCallback)
        result.success(null)
      }
      "stopScan" -> {
        bluetoothManager.adapter.bluetoothLeScanner?.stopScan(scanCallback)
        result.success(null)
      }
      "connect" -> {
        val deviceId = call.argument<String>("deviceId")!!
        if (knownGatts.find { it.device.address == deviceId } != null) {
          return result.success(null)
        }
        val remoteDevice = bluetoothManager.adapter.getRemoteDevice(deviceId)
        val gatt = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
          remoteDevice.connectGatt(context, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
        } else {
          remoteDevice.connectGatt(context, false, gattCallback)
        }
        knownGatts.add(gatt)
        result.success(null)
        // TODO connecting
      }
      "disconnect" -> {
        val deviceId = call.argument<String>("deviceId")!!
        val gatt = knownGatts.find { it.device.address == deviceId }
                ?: return result.error("IllegalArgument", "Unknown deviceId: $deviceId", null)
        // close() unregisters the callback, so no STATE_DISCONNECTED arrives
        // afterwards; the disconnected message is sent here instead.
        cleanConnection(gatt)
        sendMessage(messageConnector, mapOf(
          "deviceId" to deviceId,
          "ConnectionState" to "disconnected"
        ))
        result.success(null)
      }
      "discoverServices" -> {
        val deviceId = call.argument<String>("deviceId")!!
        val gatt = knownGatts.find { it.device.address == deviceId }
                ?: return result.error("IllegalArgument", "Unknown deviceId: $deviceId", null)
        gatt.discoverServices()
        result.success(null)
      }
      "setNotifiable" -> {
        val deviceId = call.argument<String>("deviceId")!!
        val service = call.argument<String>("service")!!
        val characteristic = call.argument<String>("characteristic")!!
        val bleInputProperty = call.argument<String>("bleInputProperty")!!
        val gatt = knownGatts.find { it.device.address == deviceId }
                ?: return result.error("IllegalArgument", "Unknown deviceId: $deviceId", null)
        val (descriptor, value) = gatt.prepareNotifiable(service to characteristic, bleInputProperty)
                ?: return result.error("Characteristic unavailable", "$service/$characteristic", null)
        // Answered once the meter has taken the subscription (or refused it).
        enqueueDescriptorWrite(gatt, DescriptorWrite(descriptor, value, result))
      }
      "requestMtu" -> {
        val deviceId = call.argument<String>("deviceId")!!
        val expectedMtu = call.argument<Int>("expectedMtu")!!
        val gatt = knownGatts.find { it.device.address == deviceId }
                ?: return result.error("IllegalArgument", "Unknown deviceId: $deviceId", null)
        gatt.requestMtu(expectedMtu)
        result.success(null)
      }
      "readValue" -> {
        val deviceId = call.argument<String>("deviceId")!!
        val service = call.argument<String>("service")!!
        val characteristic = call.argument<String>("characteristic")!!
        val gatt = knownGatts.find { it.device.address == deviceId }
                ?: return result.error("IllegalArgument", "Unknown deviceId: $deviceId", null)
        val readResult = gatt.getCharacteristic(service to characteristic)?.let {
          gatt.readCharacteristic(it)
        }
        if (readResult == true)
          result.success(null)
        else
          result.error("Characteristic unavailable", null, null)
      }
      "writeValue" -> {
        val deviceId = call.argument<String>("deviceId")!!
        val service = call.argument<String>("service")!!
        val characteristic = call.argument<String>("characteristic")!!
        val value = call.argument<ByteArray>("value")!!
        val gatt = knownGatts.find { it.device.address == deviceId }
                ?: return result.error("IllegalArgument", "Unknown deviceId: $deviceId", null)
        val writeResult = gatt.getCharacteristic(service to characteristic)?.let {
          it.value = value
          gatt.writeCharacteristic(it)
        }
        if (writeResult == true)
          result.success(null)
        else
          result.error("Characteristic unavailable", null, null)
      }
      else -> {
        result.notImplemented()
      }
    }
  }

  // Every BluetoothGatt has to be closed, or its client stays registered with
  // the Bluetooth stack. Leftover clients break later connections to the same
  // device (seen as status 22, GATT_CONN_TERMINATE_LOCAL_HOST).
  private fun cleanConnection(gatt: BluetoothGatt) {
    knownGatts.remove(gatt)
    val address = gatt.device.address
    val unanswered = (pendingDescriptorWrites.remove(address) ?: java.util.ArrayDeque()).toMutableList()
    descriptorWriteInFlight.remove(address)?.let { unanswered.add(0, it) }
    descriptorWriteRetrying.remove(address)
    unanswered.filterNot { it.answered }
      .forEach { it.result.error("Disconnected", "Device disconnected: $address", null) }
    try {
      gatt.disconnect()
    } finally {
      gatt.close()
    }
  }

  private fun enqueueDescriptorWrite(gatt: BluetoothGatt, write: DescriptorWrite) {
    val address = gatt.device.address
    pendingDescriptorWrites.getOrPut(address) { java.util.ArrayDeque() }.addLast(write)
    if (address !in descriptorWriteInFlight && address !in descriptorWriteRetrying) writeNextDescriptor(gatt)
  }

  private fun writeNextDescriptor(gatt: BluetoothGatt) {
    val address = gatt.device.address
    if (address in descriptorWriteInFlight || address in descriptorWriteRetrying) return
    val write = pendingDescriptorWrites[address]?.pollFirst() ?: return
    // The value is set only now: two writes to the same descriptor share one
    // object, so setting it when queued would send the last value twice.
    write.descriptor.value = write.value
    if (gatt.writeDescriptor(write.descriptor)) {
      descriptorWriteInFlight[address] = write
      // Dart hears of a slow write after a while, but the write keeps its
      // place until onDescriptorWrite comes, or for good after a longer wait,
      // so the queue cannot stall if the callback never comes.
      mainThreadHandler.postDelayed({
        if (descriptorWriteInFlight[address] === write && !write.answered) {
          Log.w(TAG, "onDescriptorWrite slow for ${write.descriptor.characteristic.uuid}")
          write.answered = true
          write.result.error("Timeout", "No answer from the device", null)
        }
      }, DESCRIPTOR_WRITE_TIMEOUT_MS)
      mainThreadHandler.postDelayed({
        if (descriptorWriteInFlight[address] === write) {
          Log.w(TAG, "onDescriptorWrite never came for ${write.descriptor.characteristic.uuid}")
          finishDescriptorWrite(gatt, write, "Timeout", "No answer from the device")
        }
      }, DESCRIPTOR_WRITE_ABANDON_MS)
      return
    }
    if (!write.retried) {
      // Usually another GATT operation is still running; try once more shortly.
      write.retried = true
      pendingDescriptorWrites.getOrPut(address) { java.util.ArrayDeque() }.addFirst(write)
      descriptorWriteRetrying.add(address)
      mainThreadHandler.postDelayed({
        // An old connection's retry leaves a newer connection's flag alone.
        if (knownGatts.contains(gatt) && descriptorWriteRetrying.remove(address)) writeNextDescriptor(gatt)
      }, DESCRIPTOR_WRITE_RETRY_MS)
      return
    }
    Log.w(TAG, "writeDescriptor failed for ${write.descriptor.characteristic.uuid}")
    write.result.error("DescriptorWriteFailed", "writeDescriptor returned false", null)
    writeNextDescriptor(gatt)
  }

  /// Answers the write in flight and moves on to the next one. Main thread only.
  private fun finishDescriptorWrite(gatt: BluetoothGatt, write: DescriptorWrite, errorCode: String?, errorMessage: String?) {
    val address = gatt.device.address
    if (descriptorWriteInFlight[address] !== write) return
    descriptorWriteInFlight.remove(address)
    if (!write.answered) {
      write.answered = true
      if (errorCode == null) write.result.success(null)
      else write.result.error(errorCode, errorMessage, null)
    }
    if (knownGatts.contains(gatt)) writeNextDescriptor(gatt)
  }

  private val scanCallback = object : ScanCallback() {
    override fun onScanFailed(errorCode: Int) {
      Log.w(TAG, "onScanFailed: $errorCode")
      // The start call has already answered, so the failure goes to the scan stream.
      mainThreadHandler.post {
        scanResultSink?.error("ScanFailed", "Scan failed with code $errorCode", errorCode)
      }
    }

    override fun onScanResult(callbackType: Int, result: ScanResult) {
      Log.v(TAG, "onScanResult: $callbackType + $result")
      // device.name is the name cached by the system and is often null for a
      // device that has never been paired; the advertised name is read first.
      val name = result.scanRecord?.deviceName ?: result.device.name ?: ""
      scanResultSink?.success(mapOf<String, Any>(
              "name" to name,
              "deviceId" to result.device.address,
              "manufacturerDataHead" to (result.manufacturerDataHead ?: byteArrayOf()),
//              "rawScanRecord" to (result.scanRecord ?: byteArrayOf()),
              "rssi" to result.rssi
      ))
    }

    override fun onBatchScanResults(results: MutableList<ScanResult>?) {
      Log.v(TAG, "onBatchScanResults: $results")
    }
  }

  private var scanResultSink: EventChannel.EventSink? = null

  override fun onListen(args: Any?, eventSink: EventChannel.EventSink?) {
    val map = args as? Map<String, Any> ?: return
    when (map["name"]) {
      "scanResult" -> scanResultSink = eventSink
    }
  }

  override fun onCancel(args: Any?) {
    val map = args as? Map<String, Any> ?: return
    when (map["name"]) {
      "scanResult" -> scanResultSink = null
    }
  }

  private val gattCallback = object : BluetoothGattCallback() {
    override fun onConnectionStateChange(gatt: BluetoothGatt, status: Int, newState: Int) {
      Log.v(TAG, "onConnectionStateChange: device(${gatt.device.address}) status($status), newState($newState)")
      if (newState == BluetoothGatt.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
        sendMessage(messageConnector, mapOf(
          "deviceId" to gatt.device.address,
          "ConnectionState" to "connected"
        ))
      } else {
        // GATT callbacks arrive on a binder thread; the connection state is kept on the main thread.
        mainThreadHandler.post {
          if (!knownGatts.contains(gatt)) {
            // Already cleaned up (for example by `disconnect`); only make sure it is closed.
            gatt.close()
            return@post
          }
          cleanConnection(gatt)
          messageConnector.send(mapOf(
            "deviceId" to gatt.device.address,
            "ConnectionState" to "disconnected"
          ))
        }
      }
    }

    override fun onServicesDiscovered(gatt: BluetoothGatt, status: Int) {
      Log.v(TAG, "onServicesDiscovered ${gatt.device.address} $status")
      if (status != BluetoothGatt.GATT_SUCCESS) return

      gatt.services?.forEach { service ->
        Log.v(TAG, "Service " + service.uuid)
        service.characteristics.forEach { characteristic ->
          Log.v(TAG, "    Characteristic ${characteristic.uuid}")
          characteristic.descriptors.forEach {
            Log.v(TAG, "        Descriptor ${it.uuid}")
          }
        }

        sendMessage(messageConnector, mapOf(
          "deviceId" to gatt.device.address,
          "ServiceState" to "discovered",
          "service" to service.uuid.toString(),
          "characteristics" to service.characteristics.map { it.uuid.toString() }
        ))
      }
    }

    override fun onDescriptorWrite(gatt: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int) {
      Log.v(TAG, "onDescriptorWrite ${descriptor.characteristic.uuid} $status")
      // GATT callbacks arrive on a binder thread; the queue is used from the main thread.
      mainThreadHandler.post {
        val write = descriptorWriteInFlight[gatt.device.address]
        if (write == null || write.descriptor !== descriptor) return@post
        if (status == BluetoothGatt.GATT_SUCCESS) finishDescriptorWrite(gatt, write, null, null)
        // An unpaired DISTO refuses with an authentication status; Dart sees it.
        else finishDescriptorWrite(gatt, write, "DescriptorWriteFailed", "GATT status $status")
      }
    }

    override fun onMtuChanged(gatt: BluetoothGatt?, mtu: Int, status: Int) {
      if (status == BluetoothGatt.GATT_SUCCESS) {
        sendMessage(messageConnector, mapOf(
          "mtuConfig" to mtu
        ))
      }
    }

    override fun onCharacteristicRead(gatt: BluetoothGatt, characteristic: BluetoothGattCharacteristic, status: Int) {
      Log.v(TAG, "onCharacteristicRead ${characteristic.uuid}, ${characteristic.value.contentToString()}")
      sendMessage(messageConnector, mapOf(
        "deviceId" to gatt.device.address,
        "characteristicValue" to mapOf(
          "characteristic" to characteristic.uuid.toString(),
          "value" to characteristic.value
        )
      ))
    }

    override fun onCharacteristicWrite(gatt: BluetoothGatt?, characteristic: BluetoothGattCharacteristic, status: Int) {
      Log.v(TAG, "onCharacteristicWrite ${characteristic.uuid}, ${characteristic.value.contentToString()} $status")
    }

    override fun onCharacteristicChanged(gatt: BluetoothGatt, characteristic: BluetoothGattCharacteristic) {
      Log.v(TAG, "onCharacteristicChanged ${characteristic.uuid}, ${characteristic.value.contentToString()}")
      sendMessage(messageConnector, mapOf(
        "deviceId" to gatt.device.address,
        "characteristicValue" to mapOf(
          "characteristic" to characteristic.uuid.toString(),
          "value" to characteristic.value
        )
      ))
    }
  }
}

val ScanResult.manufacturerDataHead: ByteArray?
  get() {
    val sparseArray = scanRecord?.manufacturerSpecificData ?: return null
    if (sparseArray.size() == 0) return null

    return sparseArray.keyAt(0).toShort().toByteArray() + sparseArray.valueAt(0)
  }

fun Short.toByteArray(byteOrder: ByteOrder = ByteOrder.LITTLE_ENDIAN): ByteArray =
        ByteBuffer.allocate(2 /*Short.SIZE_BYTES*/).order(byteOrder).putShort(this).array()

fun BluetoothGatt.getCharacteristic(serviceCharacteristic: Pair<String, String>) =
        getService(UUID.fromString(serviceCharacteristic.first))?.getCharacteristic(UUID.fromString(serviceCharacteristic.second))

private const val DESCRIPTOR_WRITE_TIMEOUT_MS = 5_000L
private const val DESCRIPTOR_WRITE_RETRY_MS = 200L
// Longer than the app gives the pairing dialog (60 s).
private const val DESCRIPTOR_WRITE_ABANDON_MS = 75_000L

private val DESC__CLIENT_CHAR_CONFIGURATION = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

/// Enables local notifications and returns the CCCD descriptor with the value
/// to write. Returns null when the characteristic or its CCCD is missing.
fun BluetoothGatt.prepareNotifiable(serviceCharacteristic: Pair<String, String>, bleInputProperty: String): Pair<BluetoothGattDescriptor, ByteArray>? {
  val characteristic = getService(UUID.fromString(serviceCharacteristic.first))
          ?.getCharacteristic(UUID.fromString(serviceCharacteristic.second)) ?: return null
  val descriptor = characteristic.getDescriptor(DESC__CLIENT_CHAR_CONFIGURATION) ?: return null
  val (value, enable) = when (bleInputProperty) {
    "notification" -> BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE to true
    "indication" -> BluetoothGattDescriptor.ENABLE_INDICATION_VALUE to true
    else -> BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE to false
  }
  if (!setCharacteristicNotification(characteristic, enable)) return null
  return descriptor to value
}
