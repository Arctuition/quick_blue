class BlueConnectionState {
  static const disconnected = BlueConnectionState._('disconnected');
  static const connected = BlueConnectionState._('connected');

  final String value;

  const BlueConnectionState._(this.value);

  static BlueConnectionState parse(String value) {
    if (value == disconnected.value) {
      return disconnected;
    } else if (value == connected.value) {
      return connected;
    }
    throw ArgumentError.value(value);
  }
}

/// What a request to pair a device ended with.
class BluePairingResult {
  /// Whether the device is paired now, newly or from before.
  final bool paired;

  /// The platform's own result code, kept for logs; on Windows a DevicePairingResultStatus value (0 Paired, 3 AlreadyPaired, 19 Failed).
  final int status;

  BluePairingResult.fromMap(map)
      : paired = map['paired'],
        status = map['status'];
}

/// A device the system itself holds connected.
class BlueSystemDevice {
  /// The system's name for the device, which can be empty.
  final String name;

  /// The id a scan result carries for the same device.
  final String deviceId;

  BlueSystemDevice.fromMap(map)
      : name = map['name'],
        deviceId = map['deviceId'];
}

class BleInputProperty {
  static const disabled = BleInputProperty._('disabled');
  static const notification = BleInputProperty._('notification');
  static const indication = BleInputProperty._('indication');

  final String value;

  const BleInputProperty._(this.value);
}

class BleOutputProperty {
  static const withResponse = BleOutputProperty._('withResponse');
  static const withoutResponse = BleOutputProperty._('withoutResponse');

  final String value;

  const BleOutputProperty._(this.value);
}