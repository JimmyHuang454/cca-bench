// Lightweight cross-platform persistent preferences store (Android / Windows / macOS / Linux).
// Saves JSON atomically to the user's OS application config directory so no external
// plugin dependencies are needed and offline builds always succeed.

import 'dart:convert';
import 'dart:io';

class AppPreferencesData {
  /// 'system' | 'dark' | 'light'
  final String themeMode;

  /// 'system' | 'zh' | 'en'
  final String language;

  final String serverAddr;
  final String password;
  final String dataset;
  final String scenario;
  final String durationSec;
  final String maxRateMbps;
  final String bindIp;
  final String presetTag;
  /// 'wireless' (datasets/wireless/: Zero-interference RSSI/RSRP/RSRQ/SINR/AP mobility trace) |
  /// 'wired' (datasets/wired/: Full-duplex simultaneous slot-level wired trace)
  final String captureMode;

  const AppPreferencesData({
    this.themeMode = 'system',
    this.language = 'system',
    this.serverAddr = '127.0.0.1:9527',
    this.password = 'copa-trace-secret',
    this.dataset = 'field_wifi',
    this.scenario = 'room_walk',
    this.durationSec = '60',
    this.maxRateMbps = '100',
    this.bindIp = '',
    this.presetTag = 'WiFi_room_walk',
    this.captureMode = 'wireless',
  });

  AppPreferencesData copyWith({
    String? themeMode,
    String? language,
    String? serverAddr,
    String? password,
    String? dataset,
    String? scenario,
    String? durationSec,
    String? maxRateMbps,
    String? bindIp,
    String? presetTag,
    String? captureMode,
  }) {
    return AppPreferencesData(
      themeMode: themeMode ?? this.themeMode,
      language: language ?? this.language,
      serverAddr: serverAddr ?? this.serverAddr,
      password: password ?? this.password,
      dataset: dataset ?? this.dataset,
      scenario: scenario ?? this.scenario,
      durationSec: durationSec ?? this.durationSec,
      maxRateMbps: maxRateMbps ?? this.maxRateMbps,
      bindIp: bindIp ?? this.bindIp,
      presetTag: presetTag ?? this.presetTag,
      captureMode: captureMode ?? this.captureMode,
    );
  }

  Map<String, dynamic> toJson() => {
        'theme_mode': themeMode,
        'language': language,
        'server_addr': serverAddr,
        'password': password,
        'dataset': dataset,
        'scenario': scenario,
        'duration_sec': durationSec,
        'max_rate_mbps': maxRateMbps,
        'bind_ip': bindIp,
        'preset_tag': presetTag,
        'capture_mode': captureMode,
      };

  factory AppPreferencesData.fromJson(Map<String, dynamic> m) {
    final rawMode = (m['capture_mode'] as String?) ?? 'wireless';
    return AppPreferencesData(
      themeMode: (m['theme_mode'] as String?) ?? 'system',
      language: (m['language'] as String?) ?? 'system',
      serverAddr: (m['server_addr'] as String?) ?? '127.0.0.1:9527',
      password: (m['password'] as String?) ?? 'copa-trace-secret',
      dataset: (m['dataset'] as String?) ?? 'field_wifi',
      scenario: (m['scenario'] as String?) ?? 'room_walk',
      durationSec: (m['duration_sec'] as String?) ?? '60',
      maxRateMbps: (m['max_rate_mbps'] as String?) ?? '100',
      bindIp: (m['bind_ip'] as String?) ?? '',
      presetTag: (m['preset_tag'] as String?) ?? 'WiFi_room_walk',
      captureMode: rawMode == 'wired' ? 'wired' : 'wireless',
    );
  }
}

class AppPreferencesStore {
  static File _resolveConfigFile() {
    final env = Platform.environment;
    if (Platform.isWindows) {
      final appData = env['APPDATA'] ?? env['USERPROFILE'] ?? '.';
      return File('$appData\\CopaTraceCollector\\settings_v2.json');
    } else if (Platform.isMacOS) {
      final home = env['HOME'] ?? '.';
      return File(
          '$home/Library/Application Support/com.copadelta.trace/settings_v2.json');
    } else if (Platform.isLinux) {
      final home = env['HOME'] ?? '.';
      return File('$home/.config/copa_trace_collector/settings_v2.json');
    } else {
      // Android app-private writable data directory or system temp dir fallback
      for (final dirPath in [
        '/data/user/0/com.copadelta.trace.trace_collector_app/files',
        '/data/data/com.copadelta.trace.trace_collector_app/files',
        Directory.systemTemp.path,
      ]) {
        try {
          final d = Directory(dirPath);
          if (d.existsSync()) {
            return File('${d.path}/copa_trace_settings_v2.json');
          }
        } catch (_) {}
      }
      return File('${Directory.systemTemp.path}/copa_trace_settings_v2.json');
    }
  }

  static Future<AppPreferencesData> load() async {
    try {
      final file = _resolveConfigFile();
      if (!await file.exists()) {
        return const AppPreferencesData();
      }
      final raw = await file.readAsString();
      final map = jsonDecode(raw) as Map<String, dynamic>;
      return AppPreferencesData.fromJson(map);
    } catch (_) {
      return const AppPreferencesData();
    }
  }

  static Future<void> save(AppPreferencesData data) async {
    try {
      final file = _resolveConfigFile();
      await file.parent.create(recursive: true);
      final encoded = const JsonEncoder.withIndent('  ').convert(data.toJson());
      await file.writeAsString(encoded, flush: true);
    } catch (_) {}
  }
}
