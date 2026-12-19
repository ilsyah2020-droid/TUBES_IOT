import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:flutter/material.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:permission_handler/permission_handler.dart';

const _serviceId = '4fafc201-1fb5-459e-8fcc-c5c9c331914b';
const _configId = 'beb5483e-36e1-4688-b7f5-ea07361b26a8';
const _statusId = 'd4b2a302-36e1-4688-b7f5-ea07361b26aa';

// UUID Command mengikuti spesifikasi SSIES (36 karakter standar).
const _commandUuid = 'c3a1f201-36e1-4688-b7f5-ea07361b26a9';

const _classNames = [
  'Latar / tidak ada',
  'Klakson',
  'Sirene',
  'Teriakan',
  'Tangisan bayi',
];

void main() => runApp(const DengarAmanApp());

class DengarAmanApp extends StatelessWidget {
  const DengarAmanApp({super.key});

  @override
  Widget build(BuildContext context) => MaterialApp(
        title: 'DengarAman',
        debugShowCheckedModeBanner: false,
        theme: ThemeData(
          colorScheme: ColorScheme.fromSeed(seedColor: const Color(0xFF146C66)),
          scaffoldBackgroundColor: const Color(0xFFF4F7F6),
          useMaterial3: true,
        ),
        home: const HomePage(),
      );
}

class HomePage extends StatefulWidget {
  const HomePage({super.key});

  @override
  State<HomePage> createState() => _HomePageState();
}

class _HomePageState extends State<HomePage> {
  int _minRms = 150;
  double _minScore = 0.85;
  int _globalStrength = 100;
  final List<int> _classStrengths = [0, 100, 100, 100, 100];
  final List<int> _pulseCounts = [0, 1, 2, 3, 255];
  int _pulseMs = 150;
  int _gapMs = 120;
  int _safePauseMs = 5000;
  bool _scanStarting = false;
  bool _connecting = false;
  bool _connected = false;
  String _deviceName = 'Belum terhubung';
  String _message = 'Pindai untuk mencari SSIES-ESP32.';
  String _lastClass = 'Belum ada data';
  String _direction = '—';
  double? _score;
  bool? _motorActive;
  int? _mtu;
  bool _safeRecentlySent = false;

  BluetoothDevice? _device;
  BluetoothCharacteristic? _configCharacteristic;
  BluetoothCharacteristic? _commandCharacteristic;
  BluetoothCharacteristic? _statusCharacteristic;
  StreamSubscription<List<int>>? _statusSubscription;
  StreamSubscription<BluetoothConnectionState>? _connectionSubscription;
  Timer? _safeTimer;

  @override
  void dispose() {
    _safeTimer?.cancel();
    _statusSubscription?.cancel();
    _connectionSubscription?.cancel();
    super.dispose();
  }

  void _toast(String text) {
    if (!mounted) return;
    ScaffoldMessenger.of(context)
      ..hideCurrentSnackBar()
      ..showSnackBar(SnackBar(content: Text(text)));
  }

  Future<bool> _requestBlePermission() async {
    if (!Platform.isAndroid) return true; // iOS meminta izin dari CoreBluetooth.
    final result = await [
      Permission.bluetoothScan,
      Permission.bluetoothConnect,
    ].request();
    final allowed = result.values.every((status) => status.isGranted);
    if (!allowed) _toast('Izinkan akses Bluetooth agar aplikasi bisa memindai alat.');
    return allowed;
  }

  Future<void> _startScan() async {
    if (_scanStarting || _connected) return;
    if (!await _requestBlePermission()) return;
    setState(() {
      _scanStarting = true;
      _message = 'Memindai perangkat…';
    });
    try {
      if (!await FlutterBluePlus.isSupported) {
        throw Exception('Ponsel ini tidak mendukung Bluetooth LE.');
      }
      final adapterState = await FlutterBluePlus.adapterState.first;
      if (adapterState != BluetoothAdapterState.on) {
        const msg = 'Bluetooth belum aktif. Nyalakan Bluetooth di ponsel Anda terlebih dahulu, lalu coba lagi.';
        if (mounted) setState(() => _message = msg);
        _toast(msg);
        return;
      }
      await FlutterBluePlus.startScan(
        withNames: const ['SSIES-ESP32'],
        timeout: const Duration(seconds: 10),
      );
      if (mounted) setState(() => _message = 'Pindai selesai. Pilih SSIES-ESP32 untuk menyambungkan.');
    } catch (error) {
      final errText = error.toString().toLowerCase();
      final msg = errText.contains('bluetooth must be turned on')
          ? 'Bluetooth belum aktif. Nyalakan Bluetooth di ponsel Anda terlebih dahulu, lalu coba lagi.'
          : 'Pemindaian gagal: $error';
      if (mounted) setState(() => _message = msg);
    } finally {
      if (mounted) setState(() => _scanStarting = false);
    }
  }

  Future<void> _connect(BluetoothDevice device, String name) async {
    if (_connecting) return;
    setState(() {
      _connecting = true;
      _message = 'Menyambungkan ke $name…';
    });
    try {
      await FlutterBluePlus.stopScan();
      await device.connect(
        license: License.nonprofit,
        timeout: const Duration(seconds: 15),
        mtu: 247,
      );
      _device = device;
      _connectionSubscription?.cancel();
      _connectionSubscription = device.connectionState.listen((state) {
        if (state == BluetoothConnectionState.disconnected && mounted) {
          _statusSubscription?.cancel();
          setState(() {
            _connected = false;
            _deviceName = 'Terputus';
            _configCharacteristic = null;
            _commandCharacteristic = null;
            _statusCharacteristic = null;
            _mtu = null;
            _message = 'ESP32 terputus. Deteksi pada ESP32 tetap berjalan mandiri.';
          });
        }
      });
      if (Platform.isAndroid) {
        try {
          await device.requestMtu(247);
        } catch (_) {
          // Beberapa ponsel menolak permintaan MTU; tampilkan MTU aktual.
        }
      }
      final services = await device.discoverServices();
      final serviceMatches = services.where((item) => item.uuid == Guid(_serviceId));
      final service = serviceMatches.isEmpty ? null : serviceMatches.first;
      if (service == null) throw Exception('Service SSIES tidak ditemukan. Periksa UUID firmware.');
      BluetoothCharacteristic findCharacteristic(String id) {
        return service.characteristics.firstWhere(
          (item) => item.uuid == Guid(id),
          orElse: () => throw Exception('Karakteristik $id tidak ditemukan.'),
        );
      }

      _configCharacteristic = findCharacteristic(_configId);
      final commandMatches = service.characteristics.where(
        (item) => item.uuid.toString().toLowerCase() == _commandUuid,
      );
      if (commandMatches.isNotEmpty) {
        _commandCharacteristic = commandMatches.first;
      } else {
        // Fallback: command adalah karakteristik WRITE tunggal selain Config.
        final configGuid = Guid(_configId);
        final writeCandidates = service.characteristics
            .where((item) => item.properties.write && item.uuid != configGuid)
            .toList();
        if (writeCandidates.length != 1) {
          throw Exception('Karakteristik Command tidak bisa diidentifikasi. Periksa UUID di firmware.');
        }
        _commandCharacteristic = writeCandidates.single;
      }
      _statusCharacteristic = findCharacteristic(_statusId);
      await _statusCharacteristic!.setNotifyValue(true);
      await _statusSubscription?.cancel();
      _statusSubscription = _statusCharacteristic!.onValueReceived.listen(_parseStatus);
      try {
        _parseStatus(await _statusCharacteristic!.read());
      } catch (_) {
        // Status notify remains available even when the peripheral disallows reads.
      }
      setState(() {
        _connected = true;
        _deviceName = name;
        _mtu = device.mtuNow;
        _message = 'Terhubung. Membaca konfigurasi ESP32…';
      });
      await _readConfig();
      if (mounted) {
        setState(() => _message = _mtu != null && _mtu! < 247
            ? 'Terhubung, tetapi MTU $_mtu byte. Perangkat/ponsel menegosiasikan MTU di bawah 247.'
            : 'Terhubung dan menerima status real-time.');
      }
    } catch (error) {
      try {
        await device.disconnect();
      } catch (_) {}
      if (mounted) setState(() => _message = 'Koneksi gagal: $error');
    } finally {
      if (mounted) setState(() => _connecting = false);
    }
  }

  Future<void> _disconnect() async {
    final device = _device;
    if (device == null) return;
    try {
      await device.disconnect();
    } catch (error) {
      _toast('Gagal memutuskan koneksi: $error');
    }
  }

  Future<void> _readConfig() async {
    final characteristic = _configCharacteristic;
    if (characteristic == null) return;
    try {
      final bytes = await characteristic.read();
      final decoded = utf8.decode(bytes).trim().replaceAll('\u0000', '');
      if (decoded.isEmpty) return;
      _applyConfig(Map<String, dynamic>.from(jsonDecode(decoded) as Map));
    } catch (error) {
      if (mounted) setState(() => _message = 'Terhubung, tetapi config gagal dibaca: $error');
    }
  }

  void _applyConfig(Map<String, dynamic> config) {
    int intValue(String key, int fallback) => (config[key] as num?)?.round() ?? fallback;
    final strengths = (config['kekuatan_kelas'] as List?)?.map((v) => (v as num).round()).toList();
    final counts = (config['jumlah_getar_kelas'] as List?)?.map((v) => (v as num).round()).toList();
    setState(() {
      _minRms = intValue('min_rms', _minRms).clamp(50, 500).toInt();
      _minScore = ((config['min_skor'] as num?)?.toDouble() ?? _minScore).clamp(0.60, 0.95).toDouble();
      _globalStrength = intValue('kekuatan_global', _globalStrength).clamp(0, 100).toInt();
      _pulseMs = intValue('pulsa_ms', _pulseMs).clamp(50, 2000).toInt();
      _gapMs = intValue('jeda_pulsa_ms', _gapMs).clamp(0, 2000).toInt();
      _safePauseMs = intValue('jeda_aman_ms', _safePauseMs).clamp(0, 60000).toInt();
      if (strengths != null && strengths.length == 5) {
        for (var i = 0; i < 5; i++) {
          _classStrengths[i] = strengths[i].clamp(0, 100).toInt();
        }
      }
      if (counts != null && counts.length == 5) {
        for (var i = 0; i < 5; i++) {
          _pulseCounts[i] = counts[i] == 255 ? 255 : counts[i].clamp(0, 10).toInt();
        }
      }
    });
  }

  Map<String, dynamic> _configJson() => {
        'min_rms': _minRms,
        'min_skor': double.parse(_minScore.toStringAsFixed(2)),
        'kekuatan_global': _globalStrength,
        'kekuatan_kelas': _classStrengths,
        'jumlah_getar_kelas': _pulseCounts,
        'pulsa_ms': _pulseMs,
        'jeda_pulsa_ms': _gapMs,
        'jeda_aman_ms': _safePauseMs,
      };

  Future<void> _sendConfig({bool quiet = false}) async {
    final characteristic = _configCharacteristic;
    if (characteristic == null || !_connected) {
      if (!quiet) _toast('Hubungkan ke ESP32 untuk mengirim pengaturan.');
      return;
    }
    try {
      final bytes = utf8.encode(jsonEncode(_configJson()));
      await characteristic.write(bytes, withoutResponse: false);
      if (!quiet) _toast('Pengaturan dikirim ke ESP32 dan disimpan oleh firmware.');
    } catch (error) {
      if (mounted) setState(() => _message = 'Pengiriman config gagal: $error');
      if (!quiet) _toast('Gagal mengirim pengaturan. Periksa koneksi dan firmware.');
    }
  }

  Future<void> _sendSafe() async {
    final characteristic = _commandCharacteristic;
    if (characteristic == null || !_connected) {
      _toast('Hubungkan ke SSIES-ESP32 agar perintah Aman bisa dikirim.');
      return;
    }
    try {
      await characteristic.write(utf8.encode(jsonEncode({'aksi': 'aman'})), withoutResponse: false);
      _safeTimer?.cancel();
      setState(() => _safeRecentlySent = true);
      _safeTimer = Timer(Duration(milliseconds: _safePauseMs), () {
        if (mounted) setState(() => _safeRecentlySent = false);
      });
      _toast('Perintah Aman terkirim. ESP32 diminta senyap selama ${_safePauseMs} ms.');
    } catch (error) {
      _toast('Perintah Aman gagal dikirim: $error');
    }
  }

  void _parseStatus(List<int> bytes) {
    try {
      final json = Map<String, dynamic>.from(jsonDecode(utf8.decode(bytes).trim()) as Map);
      final classIndex = (json['kelas'] as num?)?.toInt();
      final name = json['nama']?.toString() ??
          (classIndex != null && classIndex >= 0 && classIndex < _classNames.length
              ? _classNames[classIndex]
              : 'Suara tidak dikenal');
    final rawScore = (json['skor'] as num?)?.toDouble();
    final score = rawScore != null && rawScore > 1 ? rawScore / 100 : rawScore;
      setState(() {
        _lastClass = name;
        _score = score;
        _direction = json['arah']?.toString() ?? '—';
        _motorActive = json['motor_aktif'] as bool?;
      });
    } catch (_) {
      if (mounted) setState(() => _message = 'Data Status diterima, tetapi format JSON tidak valid.');
    }
  }

  @override
  Widget build(BuildContext context) => Scaffold(
        appBar: AppBar(
          title: const Text('DengarAman', style: TextStyle(fontWeight: FontWeight.bold)),
          backgroundColor: Colors.transparent,
          actions: [
            if (_connected)
              IconButton(
                tooltip: 'Putuskan koneksi',
                onPressed: _disconnect,
                icon: const Icon(Icons.link_off),
              ),
          ],
        ),
        body: SafeArea(
          child: ListView(
            padding: const EdgeInsets.fromLTRB(16, 4, 16, 28),
            children: [
              _connectionCard(),
              const SizedBox(height: 12),
              _liveStatusCard(),
              const SizedBox(height: 12),
              _safeCard(),
              const SizedBox(height: 12),
              _sensitivityCard(),
              const SizedBox(height: 12),
              _vibrationCard(),
            ],
          ),
        ),
      );

  Widget _connectionCard() => _card(
        child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
          Row(children: [
            CircleAvatar(
              backgroundColor: _connected ? const Color(0xFFE5F2EF) : const Color(0xFFF0F1F1),
              child: Icon(Icons.bluetooth, color: _connected ? _teal : Colors.grey),
            ),
            const SizedBox(width: 12),
            Expanded(
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                Text(_connected ? _deviceName : 'SSIES-ESP32',
                    style: const TextStyle(fontWeight: FontWeight.bold, fontSize: 16)),
                Text(_connected ? 'Terhubung • Bluetooth • MTU ${_mtu ?? '…'}' : 'Bluetooth • $_deviceName'),
              ]),
            ),
            Icon(Icons.circle, size: 12, color: _connected ? Colors.green : Colors.grey),
          ]),
          const SizedBox(height: 12),
          Text(_message, style: const TextStyle(fontSize: 12)),
          if (!_connected) ...[
            const SizedBox(height: 10),
            SizedBox(
              width: double.infinity,
              child: FilledButton.icon(
                onPressed: _scanStarting ? null : _startScan,
                icon: _scanStarting
                    ? const SizedBox(width: 16, height: 16, child: CircularProgressIndicator(strokeWidth: 2))
                    : const Icon(Icons.bluetooth_searching),
                label: Text(_scanStarting ? 'Memindai…' : 'Cari Perangkat'),
              ),
            ),
            StreamBuilder<List<ScanResult>>(
              stream: FlutterBluePlus.scanResults,
              builder: (context, snapshot) {
                final results = snapshot.data ?? const <ScanResult>[];
                final devices = <String, ScanResult>{};
                for (final result in results) {
                  final name = result.advertisementData.advName.isNotEmpty
                      ? result.advertisementData.advName
                      : result.device.platformName;
                  if (name == 'SSIES-ESP32') devices[result.device.remoteId.str] = result;
                }
                if (devices.isEmpty) return const SizedBox.shrink();
                return Column(
                  children: devices.values
                      .map((result) => ListTile(
                            contentPadding: EdgeInsets.zero,
                            leading: const Icon(Icons.headphones),
                            title: const Text('SSIES-ESP32'),
                            subtitle: Text('ID ${result.device.remoteId.str} • RSSI ${result.rssi} dBm'),
                            trailing: _connecting
                                ? const SizedBox(width: 20, height: 20, child: CircularProgressIndicator(strokeWidth: 2))
                                : const Icon(Icons.chevron_right),
                            onTap: _connecting ? null : () => _connect(result.device, 'SSIES-ESP32'),
                          ))
                      .toList(),
                );
              },
            ),
          ],
        ]),
      );

  Widget _liveStatusCard() => _card(
        child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
          const _SectionTitle(icon: Icons.graphic_eq, title: 'Status real-time'),
          const SizedBox(height: 14),
          Text(_lastClass,
              style: const TextStyle(fontSize: 23, fontWeight: FontWeight.bold)),
          const SizedBox(height: 10),
          Row(children: [
            Expanded(child: _statTile('Skor AI', _score == null ? '—' : '${(_score! * 100).round()}%')),
            const SizedBox(width: 8),
            Expanded(child: _statTile('Arah', _direction)),
            const SizedBox(width: 8),
            Expanded(child: _statTile('Motor', _motorActive == null ? '—' : _motorActive! ? 'Aktif' : 'Mati')),
          ]),
        ]),
      );

  Widget _safeCard() => Card(
        elevation: 0,
        color: _safeRecentlySent ? const Color(0xFFE6F4EA) : Colors.white,
        shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(20)),
        child: Padding(
          padding: const EdgeInsets.all(18),
          child: Column(children: [
            Icon(_safeRecentlySent ? Icons.verified_user : Icons.health_and_safety,
                size: 38, color: _teal),
            const SizedBox(height: 6),
            Text(_safeRecentlySent ? 'Perintah senyap dikirim' : 'Butuh jeda sejenak?',
                textAlign: TextAlign.center,
                style: const TextStyle(fontSize: 17, fontWeight: FontWeight.bold)),
            const SizedBox(height: 6),
            Text(
              _safeRecentlySent
                  ? 'Perangkat diminta menghentikan motor dan menahan getaran selama $_safePauseMs ms.'
                  : 'Akan menghentikan getaran dan meminta jeda senyap.',
              textAlign: TextAlign.center,
            ),
            const SizedBox(height: 12),
            SizedBox(
              width: double.infinity,
              height: 52,
              child: FilledButton.icon(
                onPressed: _sendSafe,
                icon: const Icon(Icons.check_circle_outline),
                label: const Text('Saya Aman', style: TextStyle(fontSize: 17, fontWeight: FontWeight.bold)),
                style: FilledButton.styleFrom(backgroundColor: _teal),
              ),
            ),
          ]),
        ),
      );

  Widget _sensitivityCard() => _card(
        child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
          const _SectionTitle(icon: Icons.tune, title: 'Sensitivitas deteksi'),
          const SizedBox(height: 12),
          _sliderRow(
            title: 'Kepekaan Suara (Mic Sensitivity)',
            valueLabel: '$_minRms',
            helper: 'Lebih kecil = lebih peka / dapat menangkap suara lebih jauh.',
            child: Slider(
              value: _minRms.toDouble(), min: 50, max: 500, divisions: 45,
              label: '$_minRms',
              onChanged: (value) => setState(() => _minRms = value.round()),
              onChangeEnd: (_) => _sendConfig(quiet: true),
            ),
          ),
          _sliderRow(
            title: 'Tingkat Keyakinan AI (Confidence)',
            valueLabel: '${(_minScore * 100).round()}%',
            helper: 'Skor lebih tinggi mengurangi deteksi yang kurang yakin.',
            child: Slider(
              value: _minScore, min: 0.60, max: 0.95, divisions: 35,
              label: '${(_minScore * 100).round()}%',
              onChanged: (value) => setState(() => _minScore = value),
              onChangeEnd: (_) => _sendConfig(quiet: true),
            ),
          ),
        ]),
      );

  Widget _vibrationCard() => _card(
        child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
          const _SectionTitle(icon: Icons.vibration, title: 'Pengaturan getaran'),
          const SizedBox(height: 10),
          _sliderRow(
            title: 'Kekuatan getaran', valueLabel: '$_globalStrength%',
            helper: 'Motor biasanya mulai berputar pada sekitar 45–50%.',
            child: Slider(
              value: _globalStrength.toDouble(), min: 0, max: 100, divisions: 20,
              label: '$_globalStrength%',
              onChanged: (value) => setState(() => _globalStrength = value.round()),
              onChangeEnd: (_) => _sendConfig(quiet: true),
            ),
          ),
          const Divider(height: 24),
          const Text('Kekuatan getaran per kelas', style: TextStyle(fontWeight: FontWeight.w700)),
          for (var i = 0; i < 5; i++)
            _sliderRow(
              title: _classNames[i],
              valueLabel: '${_classStrengths[i]}%',
              child: Slider(
                value: _classStrengths[i].toDouble(), min: 0, max: 100, divisions: 20,
                label: '${_classStrengths[i]}%',
                onChanged: (value) => setState(() => _classStrengths[i] = value.round()),
                onChangeEnd: (_) => _sendConfig(quiet: true),
              ),
            ),
          const Divider(height: 24),
          const Text('Jumlah getaran per kelas', style: TextStyle(fontWeight: FontWeight.w700)),
          const SizedBox(height: 6),
          for (var i = 0; i < 5; i++)
            Padding(
              padding: const EdgeInsets.symmetric(vertical: 3),
              child: Row(children: [
                Expanded(child: Text(_classNames[i])),
                DropdownButton<int>(
                  value: _pulseCounts[i],
                  items: [
                    for (var value = 0; value <= 10; value++)
                      DropdownMenuItem(value: value, child: Text(value == 0 ? 'Mati (0)' : '$value kali')),
                    const DropdownMenuItem(value: 255, child: Text('Kontinu')),
                  ],
                  onChanged: (value) {
                    if (value == null) return;
                    setState(() => _pulseCounts[i] = value);
                    _sendConfig(quiet: true);
                  },
                ),
              ]),
            ),
          const Divider(height: 24),
          _durationControl(
            'Durasi getaran', _pulseMs, 50, 2000,
            (value) => setState(() => _pulseMs = value),
          ),
          _durationControl(
            'Jeda antar getaran', _gapMs, 0, 2000,
            (value) => setState(() => _gapMs = value),
          ),
          _durationControl(
            'Jeda senyap tombol Aman', _safePauseMs, 0, 60000,
            (value) => setState(() => _safePauseMs = value),
          ),
          const SizedBox(height: 8),
          SizedBox(
            width: double.infinity,
            child: OutlinedButton.icon(
              onPressed: _connected ? () => _sendConfig() : null,
              icon: const Icon(Icons.save_outlined),
              label: const Text('Kirim & Simpan Pengaturan'),
            ),
          ),
        ]),
      );

  Widget _durationControl(String title, int value, int min, int max, void Function(int) setValue) =>
      _sliderRow(
        title: title,
        valueLabel: '${value} ms',
        child: Slider(
          value: value.toDouble(), min: min.toDouble(), max: max.toDouble(), divisions: max == 60000 ? 60 : (max - min) ~/ 50,
          label: '$value ms',
          onChanged: (next) => setValue(next.round()),
          onChangeEnd: (_) => _sendConfig(quiet: true),
        ),
      );

  Widget _sliderRow({required String title, required String valueLabel, String? helper, required Widget child}) =>
      Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
        Row(children: [
          Expanded(child: Text(title, style: const TextStyle(fontWeight: FontWeight.w600))),
          Text(valueLabel, style: const TextStyle(fontWeight: FontWeight.bold, color: _teal)),
        ]),
        if (helper != null) Text(helper, style: const TextStyle(fontSize: 12, color: Colors.black54)),
        child,
      ]);

  Widget _statTile(String label, String value) => Container(
        padding: const EdgeInsets.all(10),
        decoration: BoxDecoration(color: const Color(0xFFF3F6F5), borderRadius: BorderRadius.circular(12)),
        child: Column(children: [
          Text(label, style: const TextStyle(fontSize: 11, color: Colors.black54)),
          const SizedBox(height: 3),
          Text(value, textAlign: TextAlign.center, style: const TextStyle(fontWeight: FontWeight.bold)),
        ]),
      );

  Widget _card({required Widget child}) => Card(
        elevation: 0,
        color: Colors.white,
        shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(20)),
        child: Padding(padding: const EdgeInsets.all(18), child: child),
      );
}

const _teal = Color(0xFF146C66);

class _SectionTitle extends StatelessWidget {
  const _SectionTitle({required this.icon, required this.title});
  final IconData icon;
  final String title;

  @override
  Widget build(BuildContext context) => Row(children: [
        Icon(icon, color: _teal),
        const SizedBox(width: 9),
        Text(title, style: const TextStyle(fontSize: 17, fontWeight: FontWeight.bold)),
      ]);
}
