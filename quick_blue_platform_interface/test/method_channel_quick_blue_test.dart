import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:quick_blue_platform_interface/quick_blue_platform_interface.dart';

// Stands for a platform class published before isPaired, pair and getSystemDevices existed.
class _EarlierPlatform extends QuickBluePlatform {
  @override
  dynamic noSuchMethod(Invocation invocation) => super.noSuchMethod(invocation);
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  const channel = MethodChannel('quick_blue/method');
  final messenger =
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
  final platform = MethodChannelQuickBlue();
  final calls = <MethodCall>[];

  void answerWith(Object? Function() answer) {
    messenger.setMockMethodCallHandler(channel, (call) async {
      calls.add(call);
      return answer();
    });
  }

  setUp(calls.clear);

  tearDown(() => messenger.setMockMethodCallHandler(channel, null));

  group('isPaired', () {
    test('asks the native side about the device', () async {
      answerWith(() => true);

      await platform.isPaired('115258164344355');

      expect(calls.single.method, 'isPaired');
      expect(calls.single.arguments, {'deviceId': '115258164344355'});
    });

    test('returns the native answer', () async {
      answerWith(() => true);
      expect(await platform.isPaired('1'), isTrue);

      answerWith(() => false);
      expect(await platform.isPaired('1'), isFalse);
    });
  });

  group('pair', () {
    test('asks the native side to pair the device', () async {
      answerWith(() => {'status': 0, 'paired': true});

      await platform.pair('115258164344355');

      expect(calls.single.method, 'pair');
      expect(calls.single.arguments, {'deviceId': '115258164344355'});
    });

    test('reports a new pairing', () async {
      answerWith(() => {'status': 0, 'paired': true});

      final result = await platform.pair('1');

      expect(result.paired, isTrue);
      expect(result.status, 0);
    });

    test('reports a device that was paired before', () async {
      answerWith(() => {'status': 3, 'paired': true});

      final result = await platform.pair('1');

      expect(result.paired, isTrue);
      expect(result.status, 3);
    });

    test('reports a refusal with the status the system gave', () async {
      answerWith(() => {'status': 19, 'paired': false});

      final result = await platform.pair('1');

      expect(result.paired, isFalse);
      expect(result.status, 19);
    });
  });

  group('getSystemDevices', () {
    test('asks the native side without arguments', () async {
      answerWith(() => []);

      await platform.getSystemDevices();

      expect(calls.single.method, 'getSystemDevices');
      expect(calls.single.arguments, isNull);
    });

    test('lists every device with its id and name', () async {
      answerWith(() => [
            {'deviceId': '115258164344355', 'name': 'DISTO D2G 772972'},
            {'deviceId': '2', 'name': ''},
          ]);

      final devices = await platform.getSystemDevices();

      expect(
          devices.map((device) => device.deviceId), ['115258164344355', '2']);
      expect(devices.map((device) => device.name), ['DISTO D2G 772972', '']);
    });

    test('returns an empty list when the system holds no device', () async {
      answerWith(() => []);

      expect(await platform.getSystemDevices(), isEmpty);
    });
  });

  group('a native error reaches the caller', () {
    final isNativeError = throwsA(isA<PlatformException>()
        .having((error) => error.code, 'code', 'WinRTError'));

    setUp(() => answerWith(() => throw PlatformException(code: 'WinRTError')));

    test('from isPaired', () {
      expect(platform.isPaired('1'), isNativeError);
    });

    test('from pair', () {
      expect(platform.pair('1'), isNativeError);
    });

    test('from getSystemDevices', () {
      expect(platform.getSystemDevices(), isNativeError);
    });
  });

  group('a native side without the method fails the call', () {
    final isMissing = throwsA(isA<MissingPluginException>());

    test('isPaired', () {
      expect(platform.isPaired('1'), isMissing);
    });

    test('pair', () {
      expect(platform.pair('1'), isMissing);
    });

    test('getSystemDevices', () {
      expect(platform.getSystemDevices(), isMissing);
    });
  });

  group('a platform class that does not implement the method throws', () {
    final earlier = _EarlierPlatform();

    test('isPaired', () {
      expect(() => earlier.isPaired('1'), throwsUnimplementedError);
    });

    test('pair', () {
      expect(() => earlier.pair('1'), throwsUnimplementedError);
    });

    test('getSystemDevices', () {
      expect(() => earlier.getSystemDevices(), throwsUnimplementedError);
    });
  });
}
