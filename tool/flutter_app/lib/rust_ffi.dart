// Zero-dependency Dart FFI bridge to `libtrace_core` (`trace_core.dll` on Windows,
// `libtrace_core.so` on Android/Linux, `libtrace_core.dylib` on macOS).

import 'dart:convert';
import 'dart:ffi' as ffi;
import 'dart:io';

typedef _StartNative = ffi.Int32 Function(
  ffi.Pointer<ffi.Char> serverAddr,
  ffi.Pointer<ffi.Char> password,
  ffi.Pointer<ffi.Char> dataset,
  ffi.Pointer<ffi.Char> scenario,
  ffi.Uint64 durationMs,
  ffi.Uint32 maxRateMbps,
  ffi.Pointer<ffi.Char> bindIp,
  ffi.Pointer<ffi.Char> initialNote,
);
typedef _StartDart = int Function(
  ffi.Pointer<ffi.Char> serverAddr,
  ffi.Pointer<ffi.Char> password,
  ffi.Pointer<ffi.Char> dataset,
  ffi.Pointer<ffi.Char> scenario,
  int durationMs,
  int maxRateMbps,
  ffi.Pointer<ffi.Char> bindIp,
  ffi.Pointer<ffi.Char> initialNote,
);

typedef _PushNoteNative = ffi.Int32 Function(ffi.Pointer<ffi.Char> note);
typedef _PushNoteDart = int Function(ffi.Pointer<ffi.Char> note);

typedef _StopNative = ffi.Int32 Function();
typedef _StopDart = int Function();

typedef _PollJsonNative = ffi.Pointer<ffi.Char> Function();
typedef _PollJsonDart = ffi.Pointer<ffi.Char> Function();

typedef _FreeStringNative = ffi.Void Function(ffi.Pointer<ffi.Char> ptr);
typedef _FreeStringDart = void Function(ffi.Pointer<ffi.Char> ptr);

typedef _UploadCsvNative = ffi.Pointer<ffi.Char> Function(
  ffi.Pointer<ffi.Char> serverAddr,
  ffi.Pointer<ffi.Char> password,
  ffi.Pointer<ffi.Char> category,
  ffi.Pointer<ffi.Char> dataset,
  ffi.Pointer<ffi.Char> scenario,
  ffi.Pointer<ffi.Char> csvText,
);
typedef _UploadCsvDart = ffi.Pointer<ffi.Char> Function(
  ffi.Pointer<ffi.Char> serverAddr,
  ffi.Pointer<ffi.Char> password,
  ffi.Pointer<ffi.Char> category,
  ffi.Pointer<ffi.Char> dataset,
  ffi.Pointer<ffi.Char> scenario,
  ffi.Pointer<ffi.Char> csvText,
);

typedef _ClockSyncStartNative = ffi.Int32 Function(
  ffi.Pointer<ffi.Char> ntpServer,
  ffi.Int32 quickMode,
);
typedef _ClockSyncStartDart = int Function(
  ffi.Pointer<ffi.Char> ntpServer,
  int quickMode,
);

typedef _ClockSyncCancelNative = ffi.Int32 Function();
typedef _ClockSyncCancelDart = int Function();

typedef _ClockSyncSetEnabledNative = ffi.Int32 Function(ffi.Int32 enabled);
typedef _ClockSyncSetEnabledDart = int Function(int enabled);

typedef _ClockSyncPollJsonNative = ffi.Pointer<ffi.Char> Function();
typedef _ClockSyncPollJsonDart = ffi.Pointer<ffi.Char> Function();

// Minimal pure-Dart UTF-8 CString allocator using DynamicLibrary.process() / stdlib malloc/free
typedef _MallocNative = ffi.Pointer<ffi.Void> Function(ffi.IntPtr size);
typedef _MallocDart = ffi.Pointer<ffi.Void> Function(int size);
typedef _FreeNative = ffi.Void Function(ffi.Pointer<ffi.Void> ptr);
typedef _FreeDart = void Function(ffi.Pointer<ffi.Void> ptr);

class ClockSyncStatusModel {
  final String level; // none | offset_only | offset_and_skew
  final String effectiveLevel;
  final bool enabled;
  final bool running;
  final bool quickMode;
  final String ntpServer;
  final double skewPpm;
  final double minRttMs;
  final double residualMs;
  final double ageSec;
  final double estErrorMs;
  final bool expired;
  final int roundsDone;
  final int totalRounds;
  final String warning;
  final String error;

  const ClockSyncStatusModel({
    this.level = 'none',
    this.effectiveLevel = 'none',
    this.enabled = true,
    this.running = false,
    this.quickMode = false,
    this.ntpServer = 'ntp.aliyun.com:123',
    this.skewPpm = 0.0,
    this.minRttMs = 0.0,
    this.residualMs = 0.0,
    this.ageSec = 0.0,
    this.estErrorMs = 0.0,
    this.expired = false,
    this.roundsDone = 0,
    this.totalRounds = 7,
    this.warning = '',
    this.error = '',
  });

  bool get isCalibrated => level != 'none';

  factory ClockSyncStatusModel.fromJson(Map<String, dynamic> m) {
    return ClockSyncStatusModel(
      level: (m['level'] as String?) ?? 'none',
      effectiveLevel: (m['effective_level'] as String?) ?? 'none',
      enabled: m['enabled'] != false,
      running: m['running'] == true,
      quickMode: m['quick_mode'] == true,
      ntpServer: (m['ntp_server'] as String?) ?? 'ntp.aliyun.com:123',
      skewPpm: (m['skew_ppm'] as num?)?.toDouble() ?? 0.0,
      minRttMs: (m['min_rtt_ms'] as num?)?.toDouble() ?? 0.0,
      residualMs: (m['residual_ms'] as num?)?.toDouble() ?? 0.0,
      ageSec: (m['age_sec'] as num?)?.toDouble() ?? 0.0,
      estErrorMs: (m['est_error_ms'] as num?)?.toDouble() ?? 0.0,
      expired: m['expired'] == true,
      roundsDone: (m['rounds_done'] as num?)?.toInt() ?? 0,
      totalRounds: (m['total_rounds'] as num?)?.toInt() ?? 7,
      warning: (m['warning'] as String?) ?? '',
      error: (m['error'] as String?) ?? '',
    );
  }
}

class LiveTelemetryModel {
  final bool running;
  final bool finished;
  final int elapsedMs;
  final int durationMs;
  final double upRateMbps;
  final double downRateMbps;
  final double rttMs;
  final double baseRttMs;
  final double baseUpDelayMs;
  final double baseDownDelayMs;
  final int upPkts;
  final int downPkts;
  final int pmtuBytes;
  final String phaseLabel;
  final String clockSyncMode;
  final double clockCheckDiffMs;
  final int tddCount;
  final String savedServerPath;
  final String csvPreview;
  final String error;

  const LiveTelemetryModel({
    this.running = false,
    this.finished = false,
    this.elapsedMs = 0,
    this.durationMs = 60000,
    this.upRateMbps = 0.0,
    this.downRateMbps = 0.0,
    this.rttMs = 0.0,
    this.baseRttMs = 20.0,
    this.baseUpDelayMs = 0.0,
    this.baseDownDelayMs = 0.0,
    this.upPkts = 0,
    this.downPkts = 0,
    this.pmtuBytes = 1472,
    this.phaseLabel = '',
    this.clockSyncMode = 'none',
    this.clockCheckDiffMs = 0.0,
    this.tddCount = 0,
    this.savedServerPath = '',
    this.csvPreview = '',
    this.error = '',
  });

  factory LiveTelemetryModel.fromJson(Map<String, dynamic> m) {
    return LiveTelemetryModel(
      running: m['running'] == true,
      finished: m['finished'] == true,
      elapsedMs: (m['elapsed_ms'] as num?)?.toInt() ?? 0,
      durationMs: (m['duration_ms'] as num?)?.toInt() ?? 60000,
      upRateMbps: (m['up_rate_mbps'] as num?)?.toDouble() ?? 0.0,
      downRateMbps: (m['down_rate_mbps'] as num?)?.toDouble() ?? 0.0,
      rttMs: (m['rtt_ms'] as num?)?.toDouble() ?? 0.0,
      baseRttMs: (m['base_rtt_ms'] as num?)?.toDouble() ?? 20.0,
      baseUpDelayMs: (m['base_up_delay_ms'] as num?)?.toDouble() ?? 0.0,
      baseDownDelayMs: (m['base_down_delay_ms'] as num?)?.toDouble() ?? 0.0,
      upPkts: (m['up_pkts'] as num?)?.toInt() ?? 0,
      downPkts: (m['down_pkts'] as num?)?.toInt() ?? 0,
      pmtuBytes: (m['pmtu_bytes'] as num?)?.toInt() ?? 1472,
      phaseLabel: (m['phase_label'] as String?) ?? '',
      clockSyncMode: (m['clock_sync_mode'] as String?) ?? 'none',
      clockCheckDiffMs: (m['clock_check_diff_ms'] as num?)?.toDouble() ?? 0.0,
      tddCount: (m['tdd_count'] as num?)?.toInt() ?? 0,
      savedServerPath: (m['saved_server_path'] as String?) ?? '',
      csvPreview: (m['csv_preview'] as String?) ?? '',
      error: (m['error'] as String?) ?? '',
    );
  }
}

class TraceRustBridge {
  late final ffi.DynamicLibrary _lib;
  late final ffi.DynamicLibrary _stdlib;
  late final _StartDart _start;
  late final _PushNoteDart _pushNote;
  late final _StopDart _stop;
  late final _PollJsonDart _pollJson;
  late final _UploadCsvDart? _uploadCsv;
  late final _ClockSyncStartDart? _clockSyncStart;
  late final _ClockSyncCancelDart? _clockSyncCancel;
  late final _ClockSyncSetEnabledDart? _clockSyncSetEnabled;
  late final _ClockSyncPollJsonDart? _clockSyncPollJson;
  late final _FreeStringDart _freeRustString;
  late final _MallocDart _malloc;
  late final _FreeDart _free;

  TraceRustBridge() {
    _lib = _openTraceCoreLibrary();
    _stdlib = Platform.isWindows
        ? ffi.DynamicLibrary.open('msvcrt.dll')
        : ffi.DynamicLibrary.process();

    _start = _lib.lookupFunction<_StartNative, _StartDart>('trace_client_start');
    _pushNote = _lib
        .lookupFunction<_PushNoteNative, _PushNoteDart>('trace_client_push_note');
    _stop = _lib.lookupFunction<_StopNative, _StopDart>('trace_client_stop');
    _pollJson = _lib
        .lookupFunction<_PollJsonNative, _PollJsonDart>('trace_client_poll_json');
    _uploadCsv = _hasSymbol(_lib, 'trace_client_upload_csv')
        ? _lib.lookupFunction<_UploadCsvNative, _UploadCsvDart>(
            'trace_client_upload_csv')
        : null;
    _clockSyncStart = _hasSymbol(_lib, 'trace_clock_sync_start')
        ? _lib.lookupFunction<_ClockSyncStartNative, _ClockSyncStartDart>(
            'trace_clock_sync_start')
        : null;
    _clockSyncCancel = _hasSymbol(_lib, 'trace_clock_sync_cancel')
        ? _lib.lookupFunction<_ClockSyncCancelNative, _ClockSyncCancelDart>(
            'trace_clock_sync_cancel')
        : null;
    _clockSyncSetEnabled = _hasSymbol(_lib, 'trace_clock_sync_set_enabled')
        ? _lib.lookupFunction<_ClockSyncSetEnabledNative,
            _ClockSyncSetEnabledDart>('trace_clock_sync_set_enabled')
        : null;
    _clockSyncPollJson = _hasSymbol(_lib, 'trace_clock_sync_poll_json')
        ? _lib.lookupFunction<_ClockSyncPollJsonNative, _ClockSyncPollJsonDart>(
            'trace_clock_sync_poll_json')
        : null;
    _freeRustString = _lib
        .lookupFunction<_FreeStringNative, _FreeStringDart>('trace_string_free');
    _malloc = _stdlib.lookupFunction<_MallocNative, _MallocDart>('malloc');
    _free = _stdlib.lookupFunction<_FreeNative, _FreeDart>('free');
  }

  bool get supportsClockSync => _clockSyncStart != null && _clockSyncPollJson != null;

  static bool _hasSymbol(ffi.DynamicLibrary lib, String symbol) {
    try {
      lib.lookup<ffi.NativeType>(symbol);
      return true;
    } catch (_) {
      return false;
    }
  }

  static ffi.DynamicLibrary _openTraceCoreLibrary() {
    final proc = ffi.DynamicLibrary.process();
    if (_hasSymbol(proc, 'trace_client_start')) {
      return proc;
    }

    final exeDir = File(Platform.resolvedExecutable).parent.path;
    final cwd = Directory.current.path;
    final errors = <String>[];

    List<String> candidates;
    if (Platform.isWindows) {
      candidates = [
        '$exeDir\\trace_core.dll',
        '$cwd\\..\\rust_core\\target\\release\\trace_core.dll',
        '$cwd\\rust_core\\target\\release\\trace_core.dll',
        'trace_core.dll',
      ];
    } else if (Platform.isMacOS) {
      final contentsDir = File(Platform.resolvedExecutable).parent.parent.path;
      candidates = [
        '$contentsDir/Frameworks/libtrace_core.dylib',
        '$exeDir/libtrace_core.dylib',
        '$cwd/../rust_core/target/release/libtrace_core.dylib',
        '$cwd/rust_core/target/release/libtrace_core.dylib',
        '/Users/qwe/Desktop/my/project/copa-delta-repro/tool/rust_core/target/release/libtrace_core.dylib',
        'libtrace_core.dylib',
      ];
    } else {
      candidates = [
        'libtrace_core.so',
        '$exeDir/lib/libtrace_core.so',
        '$exeDir/libtrace_core.so',
        '$cwd/../rust_core/target/release/libtrace_core.so',
        '$cwd/rust_core/target/release/libtrace_core.so',
      ];
    }

    for (final candidate in candidates) {
      try {
        final lib = ffi.DynamicLibrary.open(candidate);
        if (_hasSymbol(lib, 'trace_client_start')) {
          return lib;
        }
      } catch (e) {
        errors.add('$candidate: $e');
      }
    }
    throw StateError(
      'Unable to load trace_core native library (${errors.isEmpty ? "no candidates" : errors.first})',
    );
  }

  ffi.Pointer<ffi.Char> _toCString(String s) {
    final bytes = utf8.encode(s);
    final ptr = _malloc(bytes.length + 1).cast<ffi.Uint8>();
    for (var i = 0; i < bytes.length; i++) {
      ptr[i] = bytes[i];
    }
    ptr[bytes.length] = 0;
    return ptr.cast<ffi.Char>();
  }

  void _freeCString(ffi.Pointer<ffi.Char> ptr) {
    if (ptr != ffi.nullptr) {
      _free(ptr.cast<ffi.Void>());
    }
  }

  String _fromCString(ffi.Pointer<ffi.Char> ptr) {
    if (ptr == ffi.nullptr) return '';
    final u8 = ptr.cast<ffi.Uint8>();
    var len = 0;
    while (u8[len] != 0) {
      len++;
    }
    final bytes = <int>[for (var i = 0; i < len; i++) u8[i]];
    return utf8.decode(bytes, allowMalformed: true);
  }

  int startClockSync({required String ntpServer, required bool quickMode}) {
    final fn = _clockSyncStart;
    if (fn == null) return -2;
    final cSrv = _toCString(ntpServer);
    try {
      return fn(cSrv, quickMode ? 1 : 0);
    } finally {
      _freeCString(cSrv);
    }
  }

  void cancelClockSync() {
    _clockSyncCancel?.call();
  }

  void setClockSyncEnabled(bool enabled) {
    _clockSyncSetEnabled?.call(enabled ? 1 : 0);
  }

  ClockSyncStatusModel pollClockSync() {
    final fn = _clockSyncPollJson;
    if (fn == null) return const ClockSyncStatusModel();
    final ptr = fn();
    if (ptr == ffi.nullptr) return const ClockSyncStatusModel();
    try {
      final jsonStr = _fromCString(ptr);
      final decoded = jsonDecode(jsonStr) as Map<String, dynamic>;
      return ClockSyncStatusModel.fromJson(decoded);
    } catch (_) {
      return const ClockSyncStatusModel();
    } finally {
      _freeRustString(ptr);
    }
  }

  int startCapture({
    required String serverAddr,
    required String password,
    required String dataset,
    required String scenario,
    required int durationMs,
    required int maxRateMbps,
    required String bindIp,
    required String initialNote,
  }) {
    final cServer = _toCString(serverAddr);
    final cPass = _toCString(password);
    final cDataset = _toCString(dataset);
    final cScenario = _toCString(scenario);
    final cBind = _toCString(bindIp);
    final cNote = _toCString(initialNote);
    try {
      return _start(
        cServer,
        cPass,
        cDataset,
        cScenario,
        durationMs,
        maxRateMbps,
        cBind,
        cNote,
      );
    } finally {
      _freeCString(cServer);
      _freeCString(cPass);
      _freeCString(cDataset);
      _freeCString(cScenario);
      _freeCString(cBind);
      _freeCString(cNote);
    }
  }

  void pushNote(String note) {
    final cNote = _toCString(note);
    try {
      _pushNote(cNote);
    } finally {
      _freeCString(cNote);
    }
  }

  void stopCapture() {
    _stop();
  }

  LiveTelemetryModel pollTelemetry() {
    final ptr = _pollJson();
    if (ptr == ffi.nullptr) {
      return const LiveTelemetryModel();
    }
    try {
      final jsonStr = _fromCString(ptr);
      final decoded = jsonDecode(jsonStr) as Map<String, dynamic>;
      return LiveTelemetryModel.fromJson(decoded);
    } catch (_) {
      return const LiveTelemetryModel();
    } finally {
      _freeRustString(ptr);
    }
  }

  /// Upload a reviewed CSV string to the Trace Server manually.
  /// Returns `OK <saved_path>` or `ERR <message>`.
  String uploadCsv({
    required String serverAddr,
    required String password,
    required String category,
    required String dataset,
    required String scenario,
    required String csvText,
  }) {
    final fn = _uploadCsv;
    if (fn == null) {
      return 'ERR native library missing trace_client_upload_csv (please rebuild app)';
    }
    final cServer = _toCString(serverAddr);
    final cPass = _toCString(password);
    final cCat = _toCString(category);
    final cDataset = _toCString(dataset);
    final cScenario = _toCString(scenario);
    final cCsv = _toCString(csvText);
    ffi.Pointer<ffi.Char> resPtr = ffi.nullptr;
    try {
      resPtr = fn(cServer, cPass, cCat, cDataset, cScenario, cCsv);
      if (resPtr == ffi.nullptr) {
        return 'ERR empty response from native upload';
      }
      return _fromCString(resPtr);
    } finally {
      if (resPtr != ffi.nullptr) {
        _freeRustString(resPtr);
      }
      _freeCString(cServer);
      _freeCString(cPass);
      _freeCString(cCat);
      _freeCString(cDataset);
      _freeCString(cScenario);
      _freeCString(cCsv);
    }
  }
}
