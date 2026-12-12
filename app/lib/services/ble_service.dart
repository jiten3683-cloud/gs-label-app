import 'dart:async';
import 'dart:convert';
import 'dart:typed_data';

import 'package:flutter/foundation.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:permission_handler/permission_handler.dart';

class BleService extends ChangeNotifier {
  static const String _defaultDeviceName = 'GS-LABEL-BRIDGE';
  static final Guid _svc      = Guid('6f0a0001-7b9a-4e9f-9b46-1d7b3a2c0001');
  static final Guid _chWeight = Guid('6f0a0002-7b9a-4e9f-9b46-1d7b3a2c0001');
  static final Guid _chCmd    = Guid('6f0a0003-7b9a-4e9f-9b46-1d7b3a2c0001');
  static final Guid _chStatus = Guid('6f0a0004-7b9a-4e9f-9b46-1d7b3a2c0001');

  String deviceName = _defaultDeviceName;

  BluetoothDevice?         _device;
  BluetoothCharacteristic? _weight;
  BluetoothCharacteristic? _command;
  BluetoothCharacteristic? _status;

  StreamSubscription<List<int>>?             _weightSub;
  StreamSubscription<List<int>>?             _statusSub;
  StreamSubscription<BluetoothConnectionState>? _connSub;
  StreamSubscription<BluetoothAdapterState>? _adapterSub;
  Timer?                                     _reconnectTimer;

  bool   isScanning  = false;
  bool   isConnected = false;
  bool   isReconnecting = false;
  String lastStatus  = '';

  List<ScanResult> nearbyDevices = [];
  // Bridges the OS already holds a connection to (not advertising, so not in
  // nearbyDevices). Filled by startGeneralScan.
  List<BluetoothDevice> linkedDevices = [];

  // Raw scale readings — the numbers exactly as the scale sent them. The ESP32
  // does not unit-convert, so these are in `scaleUnit`, whatever that happens to
  // be. Never rescale them; the unit is carried alongside, not folded in.
  double grossG = 0.0;
  double tareG  = 0.0;
  double netG   = 0.0;
  bool   stable = false;
  String scaleUnit     = '';   // unit token from the scale ('' if it sends none)
  int    scaleDecimals = 3;    // digits after the decimal point in the raw string
  DateTime? lastSeen;

  // Auto-print state the ESP32 reported in its last sync reply; null until a
  // reply arrives (not synced yet, or firmware too old to support auto print).
  bool? deviceAutoOn;

  // JSON messages from the ESP32 that carry data rather than a status line:
  // 'rec' (a label the button/auto print produced) and 'sync' (reply to sync).
  final _deviceEvents = StreamController<Map<String, dynamic>>.broadcast();
  Stream<Map<String, dynamic>> get deviceEvents => _deviceEvents.stream;

  BleService() {
    // Auto-connect when Bluetooth adapter turns on (e.g. user enables BT after opening app)
    _adapterSub = FlutterBluePlus.adapterState.listen((state) {
      if (state == BluetoothAdapterState.on &&
          !isConnected && !isScanning && !isReconnecting) {
        Future.delayed(const Duration(seconds: 2), () {
          if (!isConnected && !isScanning && !isReconnecting) {
            scanAndConnect();
          }
        });
      }
    });
  }

  @override
  void dispose() {
    _adapterSub?.cancel();
    _deviceEvents.close();
    super.dispose();
  }

  Future<void> requestPermissions() async {
    await [
      Permission.bluetoothScan,
      Permission.bluetoothConnect,
      Permission.locationWhenInUse,
    ].request();
  }

  Future<void> startGeneralScan(
      {Duration timeout = const Duration(seconds: 8)}) async {
    await requestPermissions();
    if (!(await FlutterBluePlus.isSupported)) return;
    nearbyDevices = [];
    isScanning = true;
    linkedDevices = await systemBridges();
    notifyListeners();

    final sub = FlutterBluePlus.scanResults.listen((results) {
      bool changed = false;
      for (final r in results) {
        final id = r.device.remoteId.str;
        if (!nearbyDevices.any((d) => d.device.remoteId.str == id)) {
          nearbyDevices.add(r);
          changed = true;
        }
      }
      if (changed) notifyListeners();
    });

    await FlutterBluePlus.startScan(timeout: timeout);
    await Future<void>.delayed(timeout);
    await sub.cancel();
    await FlutterBluePlus.stopScan();

    isScanning = false;
    notifyListeners();
  }

  Future<void> scanAndConnect(
      {Duration timeout = const Duration(seconds: 10)}) async {
    await requestPermissions();
    if (!(await FlutterBluePlus.isSupported)) return;

    isScanning = true;
    notifyListeners();

    // The bridge stops advertising once anything connects to it (its BT LED
    // lights). If that "anything" is this phone/iPad at OS level, a scan can
    // never find it — so take an already-connected bridge first.
    BluetoothDevice? found = (await systemBridges()).firstOrNull;

    if (found == null) {
      final completer = Completer<BluetoothDevice?>();
      late StreamSubscription sub;
      sub = FlutterBluePlus.scanResults.listen((results) {
        for (final r in results) {
          if (isBridge(r) && !completer.isCompleted) completer.complete(r.device);
        }
      });
      // Filter on the service UUID: iOS reports a cached GAP name in
      // platformName, so matching names alone misses the bridge there.
      await FlutterBluePlus.startScan(timeout: timeout, withServices: [_svc]);
      found = await completer.future.timeout(timeout, onTimeout: () => null);
      await sub.cancel();
      await FlutterBluePlus.stopScan();
    }
    isScanning = false;

    if (found == null) {
      lastStatus = 'Bridge not found – if its BT LED is on, another phone may be '
          'connected to it';
      notifyListeners();
      return;
    }
    await connectToDevice(found);
  }

  /// Bridges already connected to this phone/iPad by the OS. They do not
  /// advertise, so they never appear in scan results.
  Future<List<BluetoothDevice>> systemBridges() async {
    try {
      final sys = await FlutterBluePlus.systemDevices([_svc]);
      final ids = sys.map((d) => d.remoteId).toSet();
      return [
        ...sys,
        ...FlutterBluePlus.connectedDevices.where((d) => !ids.contains(d.remoteId)),
      ];
    } catch (_) {
      return [];
    }
  }

  bool isBridge(ScanResult r) =>
      r.advertisementData.serviceUuids.contains(_svc) ||
      r.advertisementData.advName == deviceName ||
      r.device.platformName == deviceName;

  Future<void> connectToDevice(BluetoothDevice d) async {
    try {
      await _connectTo(d);
    } catch (e) {
      // Drop a half-made link, or the bridge stays held and stops advertising.
      try { await d.disconnect(); } catch (_) {}
      lastStatus = 'Connect failed: $e';
      notifyListeners();
    }
  }

  Future<void> _connectTo(BluetoothDevice d) async {
    _reconnectTimer?.cancel();
    _device = d;
    await d.connect(autoConnect: false, timeout: const Duration(seconds: 8));
    // requestMtu throws "android-only" on iOS, which negotiates MTU itself.
    if (defaultTargetPlatform == TargetPlatform.android) {
      try { await d.requestMtu(247); } catch (_) {}
    }

    _connSub?.cancel();
    _connSub = d.connectionState.listen((state) {
      if (state == BluetoothConnectionState.disconnected && isConnected) {
        isConnected = false;
        deviceAutoOn = null;
        lastStatus  = 'Disconnected – reconnecting…';
        notifyListeners();
        _scheduleReconnect();
      }
    });

    final services = await d.discoverServices();
    for (final svc in services) {
      if (svc.uuid != _svc) continue;
      for (final c in svc.characteristics) {
        if (c.uuid == _chWeight) _weight  = c;
        if (c.uuid == _chCmd)    _command = c;
        if (c.uuid == _chStatus) _status  = c;
      }
    }
    if (_weight != null) {
      await _weight!.setNotifyValue(true);
      _weightSub?.cancel();
      _weightSub = _weight!.lastValueStream.listen(_onWeight);
    }
    if (_status != null) {
      await _status!.setNotifyValue(true);
      _statusSub?.cancel();
      _statusSub = _status!.lastValueStream.listen(_onStatus);
    }
    isConnected   = true;
    isReconnecting = false;
    lastStatus    = 'Connected to ${d.platformName.isNotEmpty ? d.platformName : d.remoteId.str}';
    notifyListeners();
  }

  void _scheduleReconnect() {
    _reconnectTimer?.cancel();
    isReconnecting = true;
    notifyListeners();
    _reconnectTimer = Timer.periodic(const Duration(seconds: 8), (_) async {
      if (isConnected) { _reconnectTimer?.cancel(); isReconnecting = false; return; }
      if (_device == null) { _reconnectTimer?.cancel(); isReconnecting = false; return; }
      try {
        await _connectTo(_device!);
        _reconnectTimer?.cancel();
      } catch (_) {}
    });
  }

  Future<void> disconnect() async {
    _reconnectTimer?.cancel();
    _connSub?.cancel();
    await _weightSub?.cancel();
    await _statusSub?.cancel();
    await _device?.disconnect();
    _device       = null;
    isConnected   = false;
    deviceAutoOn  = null;
    bridgeLogoKeys = const [];   // the bridge may restart while away
    isReconnecting = false;
    lastStatus    = '';
    notifyListeners();
  }

  void _onWeight(List<int> data) {
    try {
      final json = jsonDecode(utf8.decode(data)) as Map<String, dynamic>;
      grossG  = (json['g'] as num).toDouble();
      tareG   = (json['t'] as num).toDouble();
      netG    = (json['n'] as num).toDouble();
      stable  = (json['s'] as num) == 1;
      // 'u'/'d' are absent on pre-passthrough firmware — keep the old defaults.
      scaleUnit     = (json['u'] as String?) ?? scaleUnit;
      scaleDecimals = (json['d'] as num?)?.toInt() ?? scaleDecimals;
      lastSeen = DateTime.now();
      notifyListeners();
    } catch (_) {}
  }

  /// Printer baud the bridge uses (sync 'pb'); 0 = firmware before 2026-12-12.
  int bridgeBaud = 0;
  /// Logo keys ('lk') the bridge has stored in the printer this power-on, by
  /// slot. A logo whose key is listed is sent without its bitmap.
  List<int> bridgeLogoKeys = const [];

  void _onStatus(List<int> data) {
    try {
      final j = jsonDecode(utf8.decode(data)) as Map<String, dynamic>;
      final st = j['status'];
      List<int> keys(Object? v) =>
          v is List ? v.map((e) => (e as num).toInt()).toList() : const [];
      if (st == 'sync') {
        bridgeBaud = (j['pb'] as num?)?.toInt() ?? 0;
        bridgeLogoKeys = keys(j['lk']);
      }
      if (st == 'lk') { bridgeLogoKeys = keys(j['k']); return; }
      if (st == 'rec' || st == 'sync') {
        if (st == 'sync') deviceAutoOn = j['auto'] == 1;
        _deviceEvents.add(j);
        notifyListeners();
        return;
      }
      lastStatus = '${j['status']}: ${j['msg']}';
      notifyListeners();
    } catch (_) {}
  }

  Future<void> _send(Map<String, dynamic> payload) async {
    if (_command == null) throw Exception('Not connected');
    final bytes = Uint8List.fromList(utf8.encode(jsonEncode(payload)));
    // flutter_blue_plus throws PlatformException if a single write > 244 bytes.
    // Manually chunk into ≤200-byte pieces (smaller if the negotiated MTU is,
    // e.g. on iOS); ESP32 bleBuffer reassembles them.
    final chunkSize = ((_device?.mtuNow ?? 203) - 3).clamp(20, 200);
    for (var i = 0; i < bytes.length; i += chunkSize) {
      final chunk = bytes.sublist(i, (i + chunkSize).clamp(0, bytes.length));
      await _command!.write(chunk, withoutResponse: false);
      if (i + chunkSize < bytes.length) {
        await Future.delayed(const Duration(milliseconds: 30));
      }
    }
  }

  Future<void> tare()  => _send({'cmd': 'tare'});
  Future<void> sync(Map<String, dynamic> p) => _send({'cmd': 'sync', ...p});
  Future<void> zero()  => _send({'cmd': 'zero'});
  Future<void> feed([int mm = 5]) => _send({'cmd': 'feed', 'mm': mm});
  /// Printer UART speed. [setPrinter]: the bridge first sends TSPL
  /// "SET COM1" so printer and bridge change together; false = bridge only
  /// (printer already set with its own tool). A test label follows.
  Future<void> printerBaud(int baud, {required bool setPrinter}) =>
      _send({'cmd': 'pbaud', 'b': baud, 'set': setPrinter ? 1 : 0});

  Future<bool> sendPrintJob(Map<String, dynamic> job) async {
    if (!isConnected || _command == null) return false;
    await _send(_slimForBridge(_fixBitmaps(job)));
    return true;
  }

  /// FNV-1a (32 bit) — stable across app runs, unlike String.hashCode.
  static int _fnv(String s) {
    var h = 0x811C9DC5;
    for (final c in utf8.encode(s)) { h ^= c; h = (h * 0x01000193) & 0xFFFFFFFF; }
    return h == 0 ? 1 : h;
  }

  /// Leaves out of the BLE job the bitmaps the bridge does not need (firmware
  /// from 2026-12-12, which reports 'pb'):
  ///  * QRs with Tab/Enter ('qr': 1) — the bridge draws them from 'data';
  ///  * logos it already stored in the printer ('lc' jobs): each logo gets
  ///    'lk' (key of bitmap + dpi + direction) and its bitmap is dropped when
  ///    the bridge reports that key for its slot.
  /// The saved job (records, queue, reprint) keeps every bitmap.
  Map<String, dynamic> _slimForBridge(Map<String, dynamic> job) {
    if (bridgeBaud == 0) return job;
    final els = job['elements'];
    if (els is! List) return job;
    final label = job['label'] is Map ? job['label'] as Map : const {};
    final cache = job['lc'] == 1;
    final copy = Map<String, dynamic>.from(job);
    var slot = 0;
    copy['elements'] = [
      for (final e in els)
        if (e is Map && e['type'] == 'logo') () {
          final m = Map<String, dynamic>.from(e);
          final bmp = m['bmp'];
          if (m['qr'] == 1) {
            m.remove('bmp');
          } else if (cache) {
            final s = slot++;
            if (bmp is String && bmp.isNotEmpty) {
              final key = _fnv('$bmp|${label['dpi']}|${label['dir']}');
              m['lk'] = key;
              if (s < bridgeLogoKeys.length && bridgeLogoKeys[s] == key) m.remove('bmp');
            }
          }
          return m;
        }()
        else e,
    ];
    return copy;
  }

  /// Bitmaps (logos, and QRs holding Tab/Enter) are stored 1 = black, MSB
  /// first. Matched against photos of printed labels (2026-09-30), the TSC
  /// reads BITMAP bytes MSB first with bit 0 = BLACK, and the ESP32
  /// bit-reverses every byte (on dir 1 it also reverses byte order, which
  /// together is an exact mirror). Sent as stored, a QR came out unreadable
  /// and a logo's unused edge dots printed as a solid line. So every bitmap
  /// goes inverted, and on dir 0 pre-reversed too, which works with every
  /// firmware version (the firmware's own QR drawing already matches).
  static Map<String, dynamic> _fixBitmaps(Map<String, dynamic> job) {
    final label = job['label'];
    final els = job['elements'];
    if (label is! Map || els is! List) return job;
    if (!els.any((e) => e is Map && e['bmp'] is String)) return job;
    final flip = label['dir'] != 1;
    final copy = jsonDecode(jsonEncode(job)) as Map<String, dynamic>;
    for (final e in (copy['elements'] as List).whereType<Map>()) {
      if (e['bmp'] is! String) continue;
      final hex = e['bmp'] as String, sb = StringBuffer();
      for (var i = 0; i + 1 < hex.length; i += 2) {
        var b = ~int.parse(hex.substring(i, i + 2), radix: 16) & 0xFF, r = b;
        if (flip) { r = 0; for (var k = 0; k < 8; k++) { r = (r << 1) | (b & 1); b >>= 1; } }
        sb.write(r.toRadixString(16).padLeft(2, '0').toUpperCase());
      }
      e['bmp'] = sb.toString();
    }
    return copy;
  }
}