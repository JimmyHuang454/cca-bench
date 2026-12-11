import 'dart:async';
import 'dart:io';
import 'dart:math' as math;
import 'dart:ui' as ui;
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'app_prefs.dart';
import 'csv_visualizer.dart';
import 'rust_ffi.dart';

void main() {
  WidgetsFlutterBinding.ensureInitialized();
  runApp(const TraceCollectorApp());
}

enum AppLang { zh, en }

enum LangPref { system, zh, en }

class I18n {
  final AppLang lang;
  const I18n(this.lang);

  bool get isZh => lang == AppLang.zh;

  String t(String zh, String en) => isZh ? zh : en;
}

class TraceCollectorApp extends StatefulWidget {
  const TraceCollectorApp({super.key});

  @override
  State<TraceCollectorApp> createState() => _TraceCollectorAppState();
}

class _TraceCollectorAppState extends State<TraceCollectorApp>
    with WidgetsBindingObserver {
  ThemeMode _themeMode = ThemeMode.system;
  LangPref _langPref = LangPref.system;
  AppPreferencesData _prefs = const AppPreferencesData();
  bool _prefsLoaded = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    _loadInitialPrefs();
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    super.dispose();
  }

  @override
  void didChangeLocales(List<Locale>? locales) {
    if (_langPref == LangPref.system && mounted) {
      setState(() {});
    }
  }

  @override
  void didChangePlatformBrightness() {
    if (_themeMode == ThemeMode.system && mounted) {
      setState(() {});
    }
  }

  Future<void> _loadInitialPrefs() async {
    final loaded = await AppPreferencesStore.load();
    if (!mounted) return;
    setState(() {
      _prefs = loaded;
      _themeMode = _parseThemeMode(loaded.themeMode);
      _langPref = _parseLangPref(loaded.language);
      _prefsLoaded = true;
    });
  }

  static ThemeMode _parseThemeMode(String raw) {
    switch (raw) {
      case 'dark':
        return ThemeMode.dark;
      case 'light':
        return ThemeMode.light;
      default:
        return ThemeMode.system;
    }
  }

  static String _themeModeToString(ThemeMode mode) {
    switch (mode) {
      case ThemeMode.dark:
        return 'dark';
      case ThemeMode.light:
        return 'light';
      case ThemeMode.system:
        return 'system';
    }
  }

  static LangPref _parseLangPref(String raw) {
    switch (raw) {
      case 'zh':
        return LangPref.zh;
      case 'en':
        return LangPref.en;
      default:
        return LangPref.system;
    }
  }

  static String _langPrefToString(LangPref pref) {
    switch (pref) {
      case LangPref.zh:
        return 'zh';
      case LangPref.en:
        return 'en';
      case LangPref.system:
        return 'system';
    }
  }

  AppLang _resolveEffectiveLang() {
    if (_langPref == LangPref.zh) return AppLang.zh;
    if (_langPref == LangPref.en) return AppLang.en;
    final sysLocale = ui.PlatformDispatcher.instance.locale;
    return sysLocale.languageCode.toLowerCase().startsWith('zh')
        ? AppLang.zh
        : AppLang.en;
  }

  void _setThemeMode(ThemeMode mode) {
    setState(() {
      _themeMode = mode;
      _prefs = _prefs.copyWith(themeMode: _themeModeToString(mode));
    });
    AppPreferencesStore.save(_prefs);
  }

  void _setLangPref(LangPref pref) {
    setState(() {
      _langPref = pref;
      _prefs = _prefs.copyWith(language: _langPrefToString(pref));
    });
    AppPreferencesStore.save(_prefs);
  }

  void _updateFormPrefs(AppPreferencesData updated) {
    _prefs = updated.copyWith(
      themeMode: _themeModeToString(_themeMode),
      language: _langPrefToString(_langPref),
    );
    AppPreferencesStore.save(_prefs);
  }

  ThemeData _buildTheme(Brightness brightness) {
    final isDark = brightness == Brightness.dark;
    final seed = isDark ? const Color(0xFF14B8A6) : const Color(0xFF0D9488);
    final scheme = ColorScheme.fromSeed(
      seedColor: seed,
      brightness: brightness,
      surface: isDark ? const Color(0xFF0F172A) : const Color(0xFFF8FAFC),
    );

    return ThemeData(
      useMaterial3: true,
      brightness: brightness,
      colorScheme: scheme,
      scaffoldBackgroundColor:
          isDark ? const Color(0xFF090D16) : const Color(0xFFF1F5F9),
      cardTheme: CardThemeData(
        elevation: 0,
        color: isDark ? const Color(0xFF111827) : Colors.white,
        shape: RoundedRectangleBorder(
          borderRadius: BorderRadius.circular(16),
          side: BorderSide(
            color: isDark
                ? Colors.white.withValues(alpha: 0.08)
                : const Color(0xFFE2E8F0),
            width: 1,
          ),
        ),
      ),
      inputDecorationTheme: InputDecorationTheme(
        filled: true,
        fillColor: isDark
            ? Colors.white.withValues(alpha: 0.04)
            : const Color(0xFFF8FAFC),
        contentPadding:
            const EdgeInsets.symmetric(horizontal: 14, vertical: 12),
        border: OutlineInputBorder(
          borderRadius: BorderRadius.circular(12),
          borderSide: BorderSide(
            color: isDark
                ? Colors.white.withValues(alpha: 0.12)
                : const Color(0xFFCBD5E1),
          ),
        ),
        enabledBorder: OutlineInputBorder(
          borderRadius: BorderRadius.circular(12),
          borderSide: BorderSide(
            color: isDark
                ? Colors.white.withValues(alpha: 0.12)
                : const Color(0xFFCBD5E1),
          ),
        ),
        focusedBorder: OutlineInputBorder(
          borderRadius: BorderRadius.circular(12),
          borderSide: BorderSide(color: seed, width: 1.6),
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final effectiveLang = _resolveEffectiveLang();
    return MaterialApp(
      title: 'Trace Studio',
      debugShowCheckedModeBanner: false,
      themeMode: _themeMode,
      theme: _buildTheme(Brightness.light),
      darkTheme: _buildTheme(Brightness.dark),
      home: TraceCollectorHomePage(
        themeMode: _themeMode,
        langPref: _langPref,
        effectiveLang: effectiveLang,
        initialPrefs: _prefs,
        prefsLoaded: _prefsLoaded,
        onSetThemeMode: _setThemeMode,
        onSetLangPref: _setLangPref,
        onSaveFormPrefs: _updateFormPrefs,
      ),
    );
  }
}

class TraceCollectorHomePage extends StatefulWidget {
  final ThemeMode themeMode;
  final LangPref langPref;
  final AppLang effectiveLang;
  final AppPreferencesData initialPrefs;
  final bool prefsLoaded;
  final ValueChanged<ThemeMode> onSetThemeMode;
  final ValueChanged<LangPref> onSetLangPref;
  final ValueChanged<AppPreferencesData> onSaveFormPrefs;

  const TraceCollectorHomePage({
    super.key,
    required this.themeMode,
    required this.langPref,
    required this.effectiveLang,
    required this.initialPrefs,
    required this.prefsLoaded,
    required this.onSetThemeMode,
    required this.onSetLangPref,
    required this.onSaveFormPrefs,
  });

  @override
  State<TraceCollectorHomePage> createState() => _TraceCollectorHomePageState();
}

class _TraceCollectorHomePageState extends State<TraceCollectorHomePage> {
  static const _platformKpiChannel =
      MethodChannel('com.copadelta.trace/network_kpi');

  int _selectedTabIndex = 0;

  final _serverCtrl = TextEditingController(text: '127.0.0.1:9527');
  final _passwordCtrl = TextEditingController(text: 'copa-trace-secret');
  final _datasetCtrl = TextEditingController(text: 'field_wifi');
  final _scenarioCtrl = TextEditingController(text: 'room_walk');
  final _durationSecCtrl = TextEditingController(text: '60');
  final _maxRateMbpsCtrl = TextEditingController(text: '100');
  final _ntpServerCtrl = TextEditingController(text: 'ntp.aliyun.com:123');
  final _customNoteCtrl = TextEditingController();

  bool _obscurePassword = true;
  bool _appliedLoadedPrefs = false;
  TraceRustBridge? _bridge;
  String _bridgeInitError = '';
  List<MapEntry<String, String>> _interfaces = [];
  String _selectedBindIp = '';
  String _selectedPresetTag = 'WiFi_room_walk';
  /// 'wireless' (datasets/wireless/.../*.hd.csv) | 'wired' (datasets/wired/.../*.fd.csv)
  String _selectedCaptureMode = 'wireless';
  String _lastRadioKpi = '';

  // Stage 0 Clock Calibration & Wireless Collection Options (plan.md)
  bool _clockSyncQuickMode = false;
  bool _autoTriggerTdd = true;
  bool _enableGwProbe = true;
  bool _enableRootIw = false;
  ClockSyncStatusModel _clockStatus = const ClockSyncStatusModel();
  Timer? _clockPollTimer;

  // Android native permission & device health state
  bool _androidAllPermsGranted = true;
  bool _androidPermChecked = false;
  String _androidGatewayIp = '';

  // Live parsed wireless radio telemetry (used when _selectedCaptureMode == 'wireless')
  bool _hasLiveRadioSample = false;
  String _liveTech = '--';
  String _liveSsid = '';
  String _liveApId = '--';
  int _liveFreqMhz = 0;
  int _liveBwMhz = 0;
  double _liveRssiDbm = -65.0;
  double _liveRsrqDb = -3.0;
  double _liveSinrDb = 25.0;
  double _liveTxPhyMbps = 0.0;
  double _liveRxPhyMbps = 0.0;
  int _liveObssCount = 0;
  int _liveQbssUtilPct = -1;
  int _liveStaCnt = -1;
  int _liveCcaPct = -1;
  double _liveGwRttMs = -1.0;
  double _liveGwP10Ms = -1.0;
  double _liveGwP90Ms = -1.0;
  int _liveCqi = -1;
  int _liveHandoverCount = 0;

  // Event-triggered TDD anchor tracking (plan.md: AP/tech/bw switch or |dRSSI|>=10 or |dBusy|>=25%)
  int _lastAutoTddMs = -10000;
  double _tddAnchorRssi = -65.0;
  double _tddAnchorBusyPct = 0.0;
  bool _hasTddAnchor = false;

  Timer? _pollTimer;
  Timer? _saveDebounce;
  LiveTelemetryModel _telemetry = const LiveTelemetryModel();
  String _pendingCsvText = '';
  String _pendingCategory = 'wireless';
  String _uploadedServerPath = '';
  String _uploadError = '';
  bool _isUploading = false;
  final List<double> _upRateHistory = [];
  final List<double> _downRateHistory = [];
  final List<double> _rttHistory = [];
  final List<double> _baseRttHistory = [];
  final List<double> _rssiHistory = [];
  final List<double> _phyMbpsHistory = [];
  final List<double> _busyLoadHistory = [];
  final List<String> _eventLogs = [];

  I18n get i18n => I18n(widget.effectiveLang);
  bool get isDark => Theme.of(context).brightness == Brightness.dark;

  @override
  void initState() {
    super.initState();
    try {
      _bridge = TraceRustBridge();
    } catch (e) {
      _bridgeInitError = e.toString();
    }
    if (widget.prefsLoaded) {
      _applyPrefsToControllers(widget.initialPrefs);
      _appliedLoadedPrefs = true;
    }
    for (final ctrl in [
      _serverCtrl,
      _passwordCtrl,
      _datasetCtrl,
      _scenarioCtrl,
      _durationSecCtrl,
      _maxRateMbpsCtrl,
      _ntpServerCtrl,
    ]) {
      ctrl.addListener(_schedulePersistFormPrefs);
    }
    _refreshNetworkInterfaces();
    _startClockStatusPolling();
    if (Platform.isAndroid) {
      _checkAndroidPermissions();
    }
  }

  @override
  void didUpdateWidget(covariant TraceCollectorHomePage oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (widget.prefsLoaded && !_appliedLoadedPrefs) {
      _appliedLoadedPrefs = true;
      _applyPrefsToControllers(widget.initialPrefs);
    }
  }

  void _applyPrefsToControllers(AppPreferencesData p) {
    _serverCtrl.text = p.serverAddr;
    _passwordCtrl.text = p.password;
    _datasetCtrl.text = p.dataset;
    _scenarioCtrl.text = p.scenario;
    _durationSecCtrl.text = p.durationSec;
    _maxRateMbpsCtrl.text = p.maxRateMbps;
    _ntpServerCtrl.text = p.ntpServer;
    _selectedBindIp = p.bindIp;
    _selectedPresetTag = p.presetTag;
    _selectedCaptureMode = p.captureMode == 'wired' ? 'wired' : 'wireless';
    _clockSyncQuickMode = p.clockSyncQuickMode;
    _autoTriggerTdd = p.autoTriggerTdd;
    _enableGwProbe = p.enableGwProbe;
    _enableRootIw = p.enableRootIw;
  }

  void _schedulePersistFormPrefs() {
    if (!_appliedLoadedPrefs) return;
    _saveDebounce?.cancel();
    _saveDebounce = Timer(const Duration(milliseconds: 250), _persistFormNow);
  }

  void _persistFormNow() {
    if (!_appliedLoadedPrefs) return;
    widget.onSaveFormPrefs(
      AppPreferencesData(
        serverAddr: _serverCtrl.text.trim(),
        password: _passwordCtrl.text,
        dataset: _datasetCtrl.text.trim(),
        scenario: _scenarioCtrl.text.trim(),
        durationSec: _durationSecCtrl.text.trim(),
        maxRateMbps: _maxRateMbpsCtrl.text.trim(),
        bindIp: _selectedBindIp,
        presetTag: _selectedPresetTag,
        captureMode: _selectedCaptureMode,
        ntpServer: _ntpServerCtrl.text.trim(),
        clockSyncQuickMode: _clockSyncQuickMode,
        autoTriggerTdd: _autoTriggerTdd,
        enableGwProbe: _enableGwProbe,
        enableRootIw: _enableRootIw,
      ),
    );
  }

  @override
  void dispose() {
    _pollTimer?.cancel();
    _clockPollTimer?.cancel();
    _saveDebounce?.cancel();
    if (Platform.isAndroid) {
      _platformKpiChannel.invokeMethod('stopGwProbe').catchError((_) {});
    }
    _serverCtrl.dispose();
    _passwordCtrl.dispose();
    _datasetCtrl.dispose();
    _scenarioCtrl.dispose();
    _durationSecCtrl.dispose();
    _maxRateMbpsCtrl.dispose();
    _ntpServerCtrl.dispose();
    _customNoteCtrl.dispose();
    super.dispose();
  }

  String _traceExtForMode(String mode) => mode == 'wireless' ? '.hd.csv' : '.fd.csv';

  void _startClockStatusPolling() {
    _clockPollTimer?.cancel();
    _clockPollTimer = Timer.periodic(const Duration(milliseconds: 600), (_) {
      final b = _bridge;
      if (b == null || !b.supportsClockSync || !mounted) return;
      final st = b.pollClockSync();
      if (st.running ||
          st.level != _clockStatus.level ||
          st.enabled != _clockStatus.enabled ||
          st.expired != _clockStatus.expired ||
          st.roundsDone != _clockStatus.roundsDone ||
          st.error != _clockStatus.error ||
          (st.isCalibrated && (st.ageSec - _clockStatus.ageSec).abs() >= 10.0)) {
        setState(() => _clockStatus = st);
      }
    });
  }

  void _startClockCalibration() {
    final b = _bridge;
    if (b == null || !b.supportsClockSync) return;
    _persistFormNow();
    final rc = b.startClockSync(
      ntpServer: _ntpServerCtrl.text.trim(),
      quickMode: _clockSyncQuickMode,
    );
    if (rc == 0) {
      setState(() => _clockStatus = b.pollClockSync());
      _appendEventLog(
        'NTP',
        _clockSyncQuickMode
            ? i18n.t('开始快速仅校偏移 (10s)', 'Started quick offset-only sync (10s)')
            : i18n.t('开始标准联合校时 (180s 偏移+晶振频偏)',
                'Started standard joint offset+skew sync (180s)'),
      );
    }
  }

  void _cancelClockCalibration() {
    _bridge?.cancelClockSync();
    if (_bridge != null) {
      setState(() => _clockStatus = _bridge!.pollClockSync());
    }
  }

  void _toggleClockSyncEnabled(bool enabled) {
    _bridge?.setClockSyncEnabled(enabled);
    if (_bridge != null) {
      setState(() => _clockStatus = _bridge!.pollClockSync());
    }
  }

  Future<void> _checkAndroidPermissions() async {
    if (!Platform.isAndroid) return;
    try {
      final res =
          await _platformKpiChannel.invokeMethod<Map>('checkPermissions');
      if (res != null && mounted) {
        setState(() {
          _androidPermChecked = true;
          _androidAllPermsGranted = res['allGranted'] == true;
          _androidGatewayIp = (res['gatewayIp'] as String?) ?? '';
        });
      }
    } catch (_) {}
  }

  Future<void> _requestAndroidPermissions() async {
    if (!Platform.isAndroid) return;
    try {
      final res =
          await _platformKpiChannel.invokeMethod<Map>('requestPermissions');
      if (res != null && mounted) {
        setState(() {
          _androidPermChecked = true;
          _androidAllPermsGranted = res['allGranted'] == true;
          _androidGatewayIp = (res['gatewayIp'] as String?) ?? '';
        });
      }
    } catch (_) {}
  }

  Future<void> _openAndroidDeveloperSettings() async {
    if (!Platform.isAndroid) return;
    try {
      await _platformKpiChannel.invokeMethod('openDeveloperSettings');
    } catch (_) {}
  }

  Future<void> _refreshNetworkInterfaces() async {
    final items = <MapEntry<String, String>>[];
    try {
      final list = await NetworkInterface.list(
        includeLoopback: false,
        type: InternetAddressType.IPv4,
      );
      for (final iface in list) {
        for (final addr in iface.addresses) {
          items.add(MapEntry('${iface.name}  •  ${addr.address}', addr.address));
        }
      }
    } catch (_) {}
    if (mounted) {
      setState(() {
        _interfaces = items;
        if (_selectedBindIp.isNotEmpty &&
            !_interfaces.any((e) => e.value == _selectedBindIp)) {
          _selectedBindIp = '';
        }
      });
    }
  }

  void _parseRadioSampleIntoState(String kpi) {
    final kv = <String, String>{};
    for (final token in kpi.split(RegExp(r'\s+'))) {
      final eq = token.indexOf('=');
      if (eq > 0 && eq < token.length - 1) {
        kv[token.substring(0, eq)] = token.substring(eq + 1);
      }
    }
    if (kv.isEmpty) return;

    final newTech = kv['tech'] ?? _liveTech;
    final newSsid = kv['ssid'] ?? '';
    final newApId = kv['id'] ?? _liveApId;
    final newFreq = int.tryParse(kv['freq'] ?? '') ?? _liveFreqMhz;
    final newBw = int.tryParse(kv['bw'] ?? '') ?? _liveBwMhz;
    final newRssi = double.tryParse(kv['rssi'] ?? '') ?? _liveRssiDbm;
    final newRsrq = double.tryParse(kv['rsrq'] ?? '') ?? _liveRsrqDb;
    final newSinr = double.tryParse(kv['sinr'] ?? '') ?? _liveSinrDb;
    final newTx = double.tryParse(kv['tx_mbps'] ?? '') ?? _liveTxPhyMbps;
    final newRx = double.tryParse(kv['rx_mbps'] ?? '') ?? _liveRxPhyMbps;
    final newObss = int.tryParse(kv['obss'] ?? '') ?? 0;
    final newQbss = int.tryParse(kv['qbss'] ?? '') ?? -1;
    final newStaCnt = int.tryParse(kv['sta_cnt'] ?? '') ?? -1;
    final newCca = int.tryParse(kv['cca'] ?? '') ?? -1;
    final newGwRtt = double.tryParse(kv['gw_rtt'] ?? '') ?? -1.0;
    final newGwP10 = double.tryParse(kv['gw_p10'] ?? '') ?? -1.0;
    final newGwP90 = double.tryParse(kv['gw_p90'] ?? '') ?? -1.0;
    final newCqi = int.tryParse(kv['cqi'] ?? '') ?? -1;

    final switched = _hasLiveRadioSample &&
        ((newApId != _liveApId && newApId.isNotEmpty) ||
            (newTech != _liveTech && newTech.isNotEmpty) ||
            (newBw > 0 && _liveBwMhz > 0 && newBw != _liveBwMhz));

    _hasLiveRadioSample = true;
    _liveTech = newTech;
    _liveSsid = newSsid;
    _liveApId = newApId;
    _liveFreqMhz = newFreq;
    _liveBwMhz = newBw;
    _liveRssiDbm = newRssi;
    _liveRsrqDb = newRsrq;
    _liveSinrDb = newSinr;
    _liveTxPhyMbps = newTx;
    _liveRxPhyMbps = newRx;
    _liveObssCount = newObss;
    _liveQbssUtilPct = newQbss;
    _liveStaCnt = newStaCnt;
    _liveCcaPct = newCca;
    _liveGwRttMs = newGwRtt;
    _liveGwP10Ms = newGwP10;
    _liveGwP90Ms = newGwP90;
    _liveCqi = newCqi;
    if (switched) {
      _liveHandoverCount++;
    }

    // Event-triggered TDD micro-calibration (plan.md lines 436-440):
    // Trigger on ap_id/tech/bw switch, |dRSSI| >= 10 dB, or |dBusy| >= 25% (8 s cooldown)
    if (_telemetry.running &&
        _selectedCaptureMode == 'wireless' &&
        _autoTriggerTdd) {
      final qdEst = math.max(0.0, _telemetry.rttMs - _telemetry.baseRttMs);
      final curBusyPct = _estimateLiveBusyLoadPct(qdEst);
      if (!_hasTddAnchor) {
        _hasTddAnchor = true;
        _tddAnchorRssi = newRssi;
        _tddAnchorBusyPct = curBusyPct;
        _lastAutoTddMs = 0;
      } else if (_telemetry.elapsedMs >= 3000 &&
          _telemetry.elapsedMs >= _lastAutoTddMs + 8000) {
        final rssiJump = (newRssi - _tddAnchorRssi).abs() >= 10.0;
        final busyJump = (curBusyPct - _tddAnchorBusyPct).abs() >= 25.0;
        if (switched || rssiJump || busyJump) {
          _lastAutoTddMs = _telemetry.elapsedMs;
          _tddAnchorRssi = newRssi;
          _tddAnchorBusyPct = curBusyPct;
          _bridge?.pushNote('TRIGGER_TDD');
          final reason = switched
              ? 'AP/Tech/BW switch'
              : (rssiJump ? 'RSSI jump >=10dB' : 'Busy jump >=25%');
          _appendEventLog('AUTO_TDD', 'Triggered 2s TDD micro-cal ($reason)');
        }
      }
    }
  }

  Future<void> _pollAndroidRadioKpi() async {
    if (!Platform.isAndroid) return;
    try {
      final kpi = await _platformKpiChannel.invokeMethod<String>(
        'getRadioKpi',
        {
          'enableRootIw': _enableRootIw,
          'enableGwProbe': _enableGwProbe && _selectedCaptureMode == 'wireless',
        },
      );
      if (kpi != null && kpi.isNotEmpty) {
        final isWirelessMode = _selectedCaptureMode == 'wireless';
        final changed = kpi != _lastRadioKpi;
        _parseRadioSampleIntoState(kpi);
        if (isWirelessMode || changed) {
          _bridge?.pushNote(kpi);
        }
        if (changed) {
          _lastRadioKpi = kpi;
          _appendEventLog('RADIO', kpi);
        }
      }
    } catch (_) {}
  }

  void _triggerManualTdd() {
    if (!_telemetry.running || _selectedCaptureMode != 'wireless') return;
    _lastAutoTddMs = _telemetry.elapsedMs;
    _bridge?.pushNote('TRIGGER_TDD');
    _appendEventLog(
      'TDD',
      i18n.t('手动触发 2s 时分交替微标定 (Mode B)',
          'Manual 2s TDD micro-calibration triggered'),
    );
  }

  void _appendEventLog(String kind, String msg) {
    final sec = (_telemetry.elapsedMs / 1000.0).toStringAsFixed(2);
    setState(() {
      _eventLogs.insert(0, '[${sec}s] [$kind] $msg');
      if (_eventLogs.length > 40) {
        _eventLogs.removeLast();
      }
    });
  }

  static String _fmtMsCompact(double v) {
    final rounded = (v * 10.0).round() / 10.0;
    if ((rounded - rounded.roundToDouble()).abs() < 1e-6) {
      return rounded.round().toString();
    }
    return rounded.toStringAsFixed(1);
  }

  static String _fmtRttBreakdown(double baseMs, double totalMs) {
    final b = (baseMs.clamp(0.0, 9999.0) * 10.0).round() / 10.0;
    final t = (math.max(totalMs, baseMs).clamp(0.0, 9999.0) * 10.0).round() / 10.0;
    final j = ((t - b).clamp(0.0, 9999.0) * 10.0).round() / 10.0;
    return '${_fmtMsCompact(b)}+${_fmtMsCompact(j)}=${_fmtMsCompact(b + j)}ms';
  }

  double _estimateLiveBusyLoadPct(double jitterMs) {
    final jitterLoad = (jitterMs / 25.0).clamp(0.0, 0.85);
    double busy;
    if (_liveTech.startsWith('LTE') || _liveTech.startsWith('NR')) {
      final rsrqLoad =
          ((_liveRsrqDb.abs() - 4.0).clamp(0.0, 16.0) / 16.0).clamp(0.0, 0.85);
      busy = 0.5 * rsrqLoad + 0.5 * jitterLoad;
    } else {
      final obssFloor = (math.min(_liveObssCount, 12) * 0.025).clamp(0.0, 0.30);
      final gwSpread = (_liveGwP90Ms > 0 && _liveGwP10Ms >= 0)
          ? math.max(0.0, _liveGwP90Ms - _liveGwP10Ms)
          : 0.0;
      if (_liveCcaPct >= 0) {
        busy = (_liveCcaPct / 100.0).clamp(0.02, 0.95);
      } else if (_liveQbssUtilPct >= 0) {
        final qbssLoad = (_liveQbssUtilPct / 100.0).clamp(0.0, 0.92);
        final aux = gwSpread > 0 ? (gwSpread / 18.0).clamp(0.0, 0.85) : jitterLoad;
        busy = math.max(0.65 * qbssLoad + 0.35 * aux, obssFloor);
      } else if (_liveGwRttMs > 0 || gwSpread > 0) {
        final gwLoad = math.max(
          ((_liveGwRttMs - 2.0) / 20.0).clamp(0.0, 0.85),
          (gwSpread / 18.0).clamp(0.0, 0.85),
        );
        busy = math.max(gwLoad, obssFloor);
      } else {
        busy = math.max(jitterLoad, obssFloor);
      }
    }
    return busy.clamp(0.02, 0.95) * 100.0;
  }

  void _startCapture() {
    final bridge = _bridge;
    if (bridge == null) return;
    _persistFormNow();

    final durSec = int.tryParse(_durationSecCtrl.text.trim()) ?? 60;
    final maxRate = int.tryParse(_maxRateMbpsCtrl.text.trim()) ?? 100;
    final platformName = Platform.operatingSystem.toUpperCase();
    final initNote =
        '$platformName | preset=$_selectedPresetTag | mode=$_selectedCaptureMode | save=manual | bind=${_selectedBindIp.isEmpty ? "auto" : _selectedBindIp}';

    setState(() {
      _upRateHistory.clear();
      _downRateHistory.clear();
      _rttHistory.clear();
      _baseRttHistory.clear();
      _rssiHistory.clear();
      _phyMbpsHistory.clear();
      _busyLoadHistory.clear();
      _eventLogs.clear();
      _lastRadioKpi = '';
      _hasLiveRadioSample = false;
      _liveHandoverCount = 0;
      _hasTddAnchor = false;
      _lastAutoTddMs = -10000;
      _pendingCsvText = '';
      _pendingCategory = _selectedCaptureMode;
      _uploadedServerPath = '';
      _uploadError = '';
      _isUploading = false;
      _selectedTabIndex = 0;
    });
    _appendEventLog('START', initNote);

    if (Platform.isAndroid &&
        _selectedCaptureMode == 'wireless' &&
        _enableGwProbe) {
      _platformKpiChannel.invokeMethod('startGwProbe').catchError((_) {});
    }

    final rc = bridge.startCapture(
      serverAddr: _serverCtrl.text.trim(),
      password: _passwordCtrl.text,
      dataset: _datasetCtrl.text.trim(),
      scenario: _scenarioCtrl.text.trim(),
      durationMs: durSec * 1000,
      maxRateMbps: maxRate,
      bindIp: _selectedBindIp,
      initialNote: initNote,
    );

    if (rc == 0) {
      _pollTimer?.cancel();
      _pollTimer = Timer.periodic(const Duration(milliseconds: 100), (_) {
        _pollAndroidRadioKpi();
        final snap = bridge.pollTelemetry();
        if (mounted) {
          setState(() {
            _telemetry = snap;
            if (snap.running) {
              _upRateHistory.add(snap.upRateMbps);
              _downRateHistory.add(snap.downRateMbps);
              _rttHistory.add(snap.rttMs);
              _baseRttHistory.add(snap.baseRttMs);
              final jitterMs = math.max(0.0, snap.rttMs - snap.baseRttMs);
              _rssiHistory.add(_hasLiveRadioSample ? _liveRssiDbm : -65.0);
              _phyMbpsHistory
                  .add(math.max(_liveTxPhyMbps, _liveRxPhyMbps));
              _busyLoadHistory.add(_estimateLiveBusyLoadPct(jitterMs));
              if (_upRateHistory.length > 100) _upRateHistory.removeAt(0);
              if (_downRateHistory.length > 100) _downRateHistory.removeAt(0);
              if (_rttHistory.length > 100) _rttHistory.removeAt(0);
              if (_baseRttHistory.length > 100) _baseRttHistory.removeAt(0);
              if (_rssiHistory.length > 100) _rssiHistory.removeAt(0);
              if (_phyMbpsHistory.length > 100) _phyMbpsHistory.removeAt(0);
              if (_busyLoadHistory.length > 100) _busyLoadHistory.removeAt(0);
            }
          });
        }
        if (snap.finished) {
          _pollTimer?.cancel();
          if (Platform.isAndroid) {
            _platformKpiChannel.invokeMethod('stopGwProbe').catchError((_) {});
          }
          if (snap.error.isNotEmpty) {
            _appendEventLog('ERROR', snap.error);
          } else if (snap.csvPreview.trim().isNotEmpty) {
            setState(() {
              _pendingCsvText = snap.csvPreview;
              _pendingCategory = _selectedCaptureMode;
              _uploadedServerPath = snap.savedServerPath;
              _uploadError = '';
              _selectedTabIndex = 1;
            });
            if (snap.savedServerPath.isNotEmpty) {
              _appendEventLog('SAVED', snap.savedServerPath);
            } else {
              _appendEventLog(
                'PREVIEW',
                i18n.t(
                  '采集完成，已载入本地预览，请核对后手动上传至 Server',
                  'Capture ready for local review before uploading to Server',
                ),
              );
            }
          }
        }
      });
    }
  }

  void _stopCapture() {
    _bridge?.stopCapture();
    _appendEventLog(
      'STOP',
      i18n.t('用户提前终止采集并生成本地预览', 'User requested early stop & local preview'),
    );
  }

  Future<void> _uploadPendingCsvToServer() async {
    final bridge = _bridge;
    if (bridge == null || _pendingCsvText.trim().isEmpty || _isUploading) {
      return;
    }
    _persistFormNow();
    setState(() {
      _isUploading = true;
      _uploadError = '';
    });
    // Yield one frame so the loading spinner renders cleanly
    await Future<void>.delayed(const Duration(milliseconds: 30));

    final resp = bridge.uploadCsv(
      serverAddr: _serverCtrl.text.trim(),
      password: _passwordCtrl.text,
      category: _pendingCategory,
      dataset: _datasetCtrl.text.trim(),
      scenario: _scenarioCtrl.text.trim(),
      csvText: _pendingCsvText,
    );

    if (!mounted) return;
    if (resp.startsWith('OK ')) {
      final savedPath = resp.substring(3).trim();
      setState(() {
        _isUploading = false;
        _uploadedServerPath = savedPath;
        _uploadError = '';
      });
      _appendEventLog('UPLOAD', savedPath);
      ScaffoldMessenger.of(context).showSnackBar(
        SnackBar(
          behavior: SnackBarBehavior.floating,
          content: Text(
            i18n.t('已上传保存至 Server', 'Uploaded & saved to Server'),
          ),
        ),
      );
    } else {
      final errMsg = resp.startsWith('ERR ') ? resp.substring(4).trim() : resp;
      setState(() {
        _isUploading = false;
        _uploadError = errMsg;
      });
      _appendEventLog('UPLOAD_ERR', errMsg);
    }
  }

  void _discardPendingCsv() {
    setState(() {
      _pendingCsvText = '';
      _uploadedServerPath = '';
      _uploadError = '';
    });
    _appendEventLog(
      'DISCARD',
      i18n.t('用户丢弃本次本地预览轨迹', 'Discarded local preview trace'),
    );
  }

  void _pushEventTag(String tag) {
    if (tag.trim().isEmpty) return;
    _bridge?.pushNote(tag.trim());
    _appendEventLog('TAG', tag.trim());
    ScaffoldMessenger.of(context).showSnackBar(
      SnackBar(
        behavior: SnackBarBehavior.floating,
        shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(10)),
        content: Text(
          i18n.t('已写入当前毫秒 comment 列: $tag', 'Annotated current ms row: $tag'),
        ),
        duration: const Duration(milliseconds: 1200),
      ),
    );
  }

  // ---------------------------------------------------------------------------
  // Main Tabbed Scaffold (Adaptive NavigationRail on Desktop / NavigationBar on Mobile)
  // ---------------------------------------------------------------------------

  @override
  Widget build(BuildContext context) {
    final progress = _telemetry.durationMs > 0
        ? (_telemetry.elapsedMs / _telemetry.durationMs).clamp(0.0, 1.0)
        : 0.0;

    return LayoutBuilder(
      builder: (context, constraints) {
        final isDesktop = constraints.maxWidth >= 820;

        return Scaffold(
          body: SafeArea(
            child: Column(
              children: [
                _buildTopHeaderBar(),
                const Divider(height: 1, thickness: 1),
                if (_bridgeInitError.isNotEmpty)
                  Padding(
                    padding: const EdgeInsets.fromLTRB(20, 10, 20, 0),
                    child: _buildErrorBanner(_bridgeInitError),
                  ),
                Expanded(
                  child: isDesktop
                      ? Row(
                          crossAxisAlignment: CrossAxisAlignment.stretch,
                          children: [
                            _buildDesktopNavigationRail(),
                            const VerticalDivider(width: 1, thickness: 1),
                            Expanded(
                              child: _buildActiveTabView(progress),
                            ),
                          ],
                        )
                      : _buildActiveTabView(progress),
                ),
              ],
            ),
          ),
          bottomNavigationBar: isDesktop ? null : _buildMobileNavigationBar(),
        );
      },
    );
  }

  Widget _buildDesktopNavigationRail() {
    final scheme = Theme.of(context).colorScheme;
    final hasNewResult = _pendingCsvText.isNotEmpty;

    return NavigationRail(
      selectedIndex: _selectedTabIndex,
      onDestinationSelected: (idx) => setState(() => _selectedTabIndex = idx),
      extended: true,
      minExtendedWidth: 210,
      backgroundColor:
          isDark ? const Color(0xFF0C1220) : const Color(0xFFF8FAFC),
      indicatorColor: scheme.primary.withValues(alpha: 0.16),
      destinations: [
        NavigationRailDestination(
          icon: const Icon(Icons.insights_outlined),
          selectedIcon: Icon(Icons.insights_rounded, color: scheme.primary),
          label: Text(
            i18n.t('实时采集遥测', 'Live Telemetry'),
            style: const TextStyle(fontWeight: FontWeight.w600),
          ),
        ),
        NavigationRailDestination(
          icon: Badge(
            isLabelVisible: hasNewResult,
            backgroundColor: const Color(0xFF10B981),
            child: const Icon(Icons.table_chart_outlined),
          ),
          selectedIcon: Badge(
            isLabelVisible: hasNewResult,
            backgroundColor: const Color(0xFF10B981),
            child: Icon(Icons.table_chart_rounded, color: scheme.primary),
          ),
          label: Text(
            i18n.t('合成预览与日志', 'Trace & Logs'),
            style: const TextStyle(fontWeight: FontWeight.w600),
          ),
        ),
        NavigationRailDestination(
          icon: const Icon(Icons.settings_outlined),
          selectedIcon: Icon(Icons.settings_rounded, color: scheme.primary),
          label: Text(
            i18n.t('设置', 'Settings'),
            style: const TextStyle(fontWeight: FontWeight.w600),
          ),
        ),
      ],
    );
  }

  Widget _buildMobileNavigationBar() {
    final hasNewResult = _pendingCsvText.isNotEmpty;

    return NavigationBar(
      selectedIndex: _selectedTabIndex,
      onDestinationSelected: (idx) => setState(() => _selectedTabIndex = idx),
      destinations: [
        NavigationDestination(
          icon: const Icon(Icons.insights_outlined),
          selectedIcon: const Icon(Icons.insights_rounded),
          label: i18n.t('实时遥测', 'Telemetry'),
        ),
        NavigationDestination(
          icon: Badge(
            isLabelVisible: hasNewResult,
            backgroundColor: const Color(0xFF10B981),
            child: const Icon(Icons.table_chart_outlined),
          ),
          selectedIcon: Badge(
            isLabelVisible: hasNewResult,
            backgroundColor: const Color(0xFF10B981),
            child: const Icon(Icons.table_chart_rounded),
          ),
          label: i18n.t('合成结果', 'Lines'),
        ),
        NavigationDestination(
          icon: const Icon(Icons.settings_outlined),
          selectedIcon: const Icon(Icons.settings_rounded),
          label: i18n.t('设置', 'Settings'),
        ),
      ],
    );
  }

  Widget _buildActiveTabView(double progress) {
    final screenW = MediaQuery.sizeOf(context).width;
    final outerPad = screenW < 600 ? 12.0 : 20.0;
    return AnimatedSwitcher(
      duration: const Duration(milliseconds: 180),
      child: SingleChildScrollView(
        key: ValueKey(_selectedTabIndex),
        padding: EdgeInsets.all(outerPad),
        child: Center(
          child: ConstrainedBox(
            constraints: const BoxConstraints(maxWidth: 960),
            child: _buildTabContent(progress),
          ),
        ),
      ),
    );
  }

  Widget _buildTabContent(double progress) {
    switch (_selectedTabIndex) {
      case 0:
        return _buildTab0LiveTelemetry(progress);
      case 1:
        return _buildTab2ResultAndLogs();
      case 2:
        return _buildUnifiedSettingsTab();
      default:
        return _buildTab0LiveTelemetry(progress);
    }
  }

  // ---------------------------------------------------------------------------
  // Top App Header Bar (Always visible across tabs)
  // ---------------------------------------------------------------------------

  Widget _buildTopHeaderBar() {
    final scheme = Theme.of(context).colorScheme;
    final isRunning = _telemetry.running;
    final hasPendingUpload =
        _pendingCsvText.isNotEmpty && _uploadedServerPath.isEmpty;
    final statusColor = isRunning
        ? const Color(0xFF10B981)
        : (_telemetry.error.isNotEmpty || _uploadError.isNotEmpty
            ? const Color(0xFFEF4444)
            : (hasPendingUpload
                ? const Color(0xFFF59E0B)
                : (_uploadedServerPath.isNotEmpty
                    ? const Color(0xFF10B981)
                    : scheme.primary)));

    final statusLabel = isRunning
        ? (_selectedCaptureMode == 'wireless'
            ? i18n.t('无线轨迹采集中', 'WIRELESS SAMPLING')
            : i18n.t('有线全双工探测中', 'WIRED PROBING'))
        : (hasPendingUpload
            ? i18n.t('待核对上传', 'READY TO UPLOAD')
            : (_uploadedServerPath.isNotEmpty
                ? i18n.t('已上传 Server', 'UPLOADED')
                : i18n.t('就绪', 'READY')));

    return Padding(
      padding: const EdgeInsets.symmetric(horizontal: 20, vertical: 12),
      child: Row(
        children: [
          Container(
            width: 38,
            height: 38,
            decoration: BoxDecoration(
              gradient: const LinearGradient(
                colors: [Color(0xFF0D9488), Color(0xFF2563EB)],
                begin: Alignment.topLeft,
                end: Alignment.bottomRight,
              ),
              borderRadius: BorderRadius.circular(10),
            ),
            child: const Icon(
              Icons.radar_rounded,
              color: Colors.white,
              size: 22,
            ),
          ),
          const SizedBox(width: 12),
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Wrap(
                  crossAxisAlignment: WrapCrossAlignment.center,
                  spacing: 10,
                  runSpacing: 4,
                  children: [
                    Text(
                      i18n.t('链路轨迹工作台', 'Trace Studio'),
                      style: const TextStyle(
                        fontSize: 17.5,
                        fontWeight: FontWeight.w800,
                        letterSpacing: -0.3,
                      ),
                    ),
                    Container(
                      padding: const EdgeInsets.symmetric(
                          horizontal: 8, vertical: 2.5),
                      decoration: BoxDecoration(
                        color: statusColor.withValues(alpha: 0.14),
                        borderRadius: BorderRadius.circular(999),
                        border: Border.all(
                          color: statusColor.withValues(alpha: 0.4),
                        ),
                      ),
                      child: Row(
                        mainAxisSize: MainAxisSize.min,
                        children: [
                          Container(
                            width: 6.5,
                            height: 6.5,
                            decoration: BoxDecoration(
                              color: statusColor,
                              shape: BoxShape.circle,
                            ),
                          ),
                          const SizedBox(width: 5),
                          Text(
                            statusLabel,
                            style: TextStyle(
                              fontSize: 11,
                              fontWeight: FontWeight.w700,
                              color: statusColor,
                            ),
                          ),
                        ],
                      ),
                    ),
                  ],
                ),
                const SizedBox(height: 2),
                Text(
                  'Server: ${_serverCtrl.text.trim()}  •  datasets/$_selectedCaptureMode/${_datasetCtrl.text.trim()}/${_scenarioCtrl.text.trim()}${_traceExtForMode(_selectedCaptureMode)}',
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11.5,
                    fontFamily: 'monospace',
                    color: scheme.onSurface.withValues(alpha: 0.6),
                  ),
                ),
              ],
            ),
          ),
        ],
      ),
    );
  }

  Widget _buildErrorBanner(String msg) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
      decoration: BoxDecoration(
        color: const Color(0xFFEF4444).withValues(alpha: 0.12),
        borderRadius: BorderRadius.circular(12),
        border:
            Border.all(color: const Color(0xFFEF4444).withValues(alpha: 0.4)),
      ),
      child: Row(
        children: [
          const Icon(Icons.warning_amber_rounded,
              color: Color(0xFFEF4444), size: 20),
          const SizedBox(width: 10),
          Expanded(
            child: Text(
              '${i18n.t("提示", "Notice")}: $msg',
              style: const TextStyle(fontSize: 12.5, color: Color(0xFFEF4444)),
            ),
          ),
        ],
      ),
    );
  }

  // ---------------------------------------------------------------------------
  // TAB 0: Live Telemetry & Capture Control
  // ---------------------------------------------------------------------------

  String _formatLivePhaseLabel(bool isWirelessMode) {
    if (!_telemetry.running) {
      return '${(_telemetry.elapsedMs / 1000.0).toStringAsFixed(1)}s / ${(_telemetry.durationMs / 1000.0).toStringAsFixed(0)}s';
    }
    final p = _telemetry.phaseLabel;
    if (isWirelessMode) {
      switch (p) {
        case 'TDD_P1_DL':
          return i18n.t('模式B 相1: 下行独占饱和', 'Mode B P1: DL-Only Sat');
        case 'TDD_P2_DRAIN':
          return i18n.t('模式B 相2: 自适应微排空', 'Mode B P2: Micro-Drain');
        case 'TDD_P2_TRAIN':
          return i18n.t('模式B 相2: 唤醒轻突发包列', 'Mode B P2: Wake Train');
        case 'TDD_P3_UL':
          return i18n.t('模式B 相3: 上行独占饱和', 'Mode B P3: UL-Only Sat');
        case 'TDD_P4_DRAIN':
          return i18n.t('模式B 相4: 上行排空', 'Mode B P4: UL Drain');
        case 'TDD_P4_CONC':
          return i18n.t('模式B 相4: 150ms 并发校验 η_hd', 'Mode B P4: Concurrent η_hd');
        default:
          return i18n.t(
            '模式A: 零干扰移动采集 (TDD ×${_telemetry.tddCount})',
            'Mode A: Zero-Interference (TDD ×${_telemetry.tddCount})',
          );
      }
    } else {
      final pmtuTag = _telemetry.pmtuBytes > 0 ? ' • PMTU ${_telemetry.pmtuBytes}B' : '';
      switch (p) {
        case 'FLOOR_PROBE':
          return '${i18n.t("200ms 零载探底", "200ms Floor Probe")}$pmtuTag';
        case 'MICRO_DRAIN':
          return '${i18n.t("同步自适应微排空", "Sync Adaptive Drain")}$pmtuTag';
        default:
          return '${i18n.t("50ms 两段追速饱和", "50ms Adaptive Sat")}$pmtuTag';
      }
    }
  }

  Widget _buildAndroidPermissionBanner() {
    if (!Platform.isAndroid || !_androidPermChecked || _androidAllPermsGranted) {
      return const SizedBox.shrink();
    }
    return Container(
      margin: const EdgeInsets.only(bottom: 12),
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 12),
      decoration: BoxDecoration(
        color: const Color(0xFFF59E0B).withValues(alpha: 0.12),
        borderRadius: BorderRadius.circular(14),
        border: Border.all(
          color: const Color(0xFFF59E0B).withValues(alpha: 0.45),
        ),
      ),
      child: Wrap(
        alignment: WrapAlignment.spaceBetween,
        crossAxisAlignment: WrapCrossAlignment.center,
        spacing: 12,
        runSpacing: 8,
        children: [
          Row(
            mainAxisSize: MainAxisSize.min,
            children: [
              const Icon(Icons.location_on_outlined,
                  color: Color(0xFFF59E0B), size: 20),
              const SizedBox(width: 8),
              Flexible(
                child: Text(
                  i18n.t(
                    '需要授予位置与电话权限以读取 Wi-Fi BSSID / 频宽 / QBSS 与 4G/5G 基站 PCI / RSRP / RSRQ',
                    'Grant Location & Phone permissions to read Wi-Fi BSSID/BW/QBSS & 4G/5G PCI/RSRP/RSRQ',
                  ),
                  style: const TextStyle(
                    fontSize: 12,
                    fontWeight: FontWeight.w600,
                    color: Color(0xFFD97706),
                  ),
                ),
              ),
            ],
          ),
          FilledButton.tonalIcon(
            onPressed: _requestAndroidPermissions,
            icon: const Icon(Icons.verified_user_outlined, size: 16),
            label: Text(i18n.t('授予无线权限', 'Grant Permissions')),
          ),
        ],
      ),
    );
  }

  Widget _buildClockCalibrationCard() {
    final scheme = Theme.of(context).colorScheme;
    final st = _clockStatus;
    final hasSelfCheckWarn =
        !_telemetry.running && _telemetry.clockCheckDiffMs > 5.0;
    final bool isAlert = st.expired ||
        st.warning.isNotEmpty ||
        st.error.isNotEmpty ||
        hasSelfCheckWarn;
    final Color accent;
    final String statusText;

    if (st.running) {
      accent = const Color(0xFF3B82F6);
      final skewStr = st.roundsDone >= 2 && !st.quickMode
          ? ' • ${st.skewPpm >= 0 ? "+" : ""}${st.skewPpm.toStringAsFixed(1)} ppm'
          : '';
      statusText = i18n.t(
        '校时中 · 第 ${st.roundsDone}/${st.totalRounds} 轮 · RTT ${st.minRttMs.toStringAsFixed(1)} ms$skewStr',
        'Calibrating · Round ${st.roundsDone}/${st.totalRounds} · RTT ${st.minRttMs.toStringAsFixed(1)} ms$skewStr',
      );
    } else if (st.error.isNotEmpty) {
      accent = const Color(0xFFEF4444);
      statusText = i18n.t('校时失败: ${st.error}', 'Sync error: ${st.error}');
    } else if (st.isCalibrated && isAlert) {
      accent = const Color(0xFFF59E0B);
      if (hasSelfCheckWarn) {
        statusText = i18n.t(
          'RTT_min 自检偏差 ${_telemetry.clockCheckDiffMs.toStringAsFixed(1)} ms 偏大，建议重校',
          'RTT_min self-check diff ${_telemetry.clockCheckDiffMs.toStringAsFixed(1)} ms — recalibrate',
        );
      } else if (st.expired) {
        statusText = i18n.t(
          '校时已超 30 分钟 (${(st.ageSec / 60).floor()} 分钟前)，建议重校',
          'Calibration > 30 min old (${(st.ageSec / 60).floor()}m ago) — recalibrate',
        );
      } else {
        statusText = st.warning;
      }
    } else if (st.isCalibrated && st.enabled) {
      accent = const Color(0xFF10B981);
      final mins = (st.ageSec / 60.0).floor();
      final skewPart = st.level == 'offset_and_skew'
          ? '${st.skewPpm >= 0 ? "+" : ""}${st.skewPpm.toStringAsFixed(1)} ppm'
          : i18n.t('仅偏移', 'offset-only');
      statusText = i18n.t(
        '已校时 · 距今 $mins 分钟 · $skewPart · 预计误差 < ${st.estErrorMs.toStringAsFixed(2)} ms',
        'Synced · ${mins}m ago · $skewPart · est err < ${st.estErrorMs.toStringAsFixed(2)} ms',
      );
    } else {
      accent = scheme.onSurface.withValues(alpha: 0.55);
      statusText = i18n.t(
        '未校时（对称回显模式，按 RTT_min/2 拆分；带宽/队列/Policer/-1 仍零误差）',
        'Unsynced (symmetric RTT_min/2 mode; bw/queue/Policer/-1 unaffected)',
      );
    }

    return Card(
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 16, vertical: 12),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: [
            Wrap(
              alignment: WrapAlignment.spaceBetween,
              crossAxisAlignment: WrapCrossAlignment.center,
              spacing: 10,
              runSpacing: 8,
              children: [
                Row(
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    Container(
                      width: 8,
                      height: 8,
                      decoration: BoxDecoration(
                        color: accent,
                        shape: BoxShape.circle,
                      ),
                    ),
                    const SizedBox(width: 8),
                    Flexible(
                      child: Text(
                        statusText,
                        style: TextStyle(
                          fontSize: 12,
                          fontWeight: FontWeight.w700,
                          color: accent,
                        ),
                      ),
                    ),
                  ],
                ),
                Wrap(
                  spacing: 8,
                  runSpacing: 6,
                  crossAxisAlignment: WrapCrossAlignment.center,
                  children: [
                    ChoiceChip(
                      label: Text(
                        _clockSyncQuickMode
                            ? i18n.t('快速 10s', 'Quick 10s')
                            : i18n.t('标准 180s', 'Std 180s'),
                        style: const TextStyle(fontSize: 11.5),
                      ),
                      selected: !_clockSyncQuickMode,
                      visualDensity: VisualDensity.compact,
                      onSelected: st.running
                          ? null
                          : (_) {
                              setState(() =>
                                  _clockSyncQuickMode = !_clockSyncQuickMode);
                              _persistFormNow();
                            },
                    ),
                    if (st.isCalibrated && !st.running)
                      Row(
                        mainAxisSize: MainAxisSize.min,
                        children: [
                          Text(
                            i18n.t('启用', 'Use'),
                            style: const TextStyle(fontSize: 11.5),
                          ),
                          Switch.adaptive(
                            value: st.enabled,
                            onChanged: _telemetry.running
                                ? null
                                : _toggleClockSyncEnabled,
                          ),
                        ],
                      ),
                    if (st.running)
                      OutlinedButton.icon(
                        onPressed: _cancelClockCalibration,
                        icon: const Icon(Icons.close_rounded, size: 15),
                        label: Text(i18n.t('取消', 'Cancel')),
                      )
                    else
                      FilledButton.tonalIcon(
                        onPressed: (_bridge?.supportsClockSync == true &&
                                !_telemetry.running)
                            ? _startClockCalibration
                            : null,
                        icon: const Icon(Icons.schedule_rounded, size: 16),
                        label: Text(
                          st.isCalibrated
                              ? i18n.t('重新校时', 'Recalibrate')
                              : i18n.t('校对时间', 'Sync Clock'),
                        ),
                      ),
                  ],
                ),
              ],
            ),
            if (st.running && st.totalRounds > 0) ...[
              const SizedBox(height: 8),
              ClipRRect(
                borderRadius: BorderRadius.circular(999),
                child: LinearProgressIndicator(
                  value: (st.roundsDone / st.totalRounds).clamp(0.05, 1.0),
                  minHeight: 5,
                ),
              ),
            ],
          ],
        ),
      ),
    );
  }

  Widget _buildTab0LiveTelemetry(double progress) {
    final scheme = Theme.of(context).colorScheme;
    final upPktsMs = _telemetry.upRateMbps / 12.0;
    final downPktsMs = _telemetry.downRateMbps / 12.0;
    final qdelayEst = math.max(0.0, _telemetry.rttMs - _telemetry.baseRttMs);
    final isWirelessMode = _selectedCaptureMode == 'wireless';
    final inSpecialPhase = _telemetry.running &&
        (_telemetry.phaseLabel.startsWith('TDD_') ||
            _telemetry.phaseLabel == 'MICRO_DRAIN' ||
            _telemetry.phaseLabel == 'FLOOR_PROBE');
    final phaseLabel = _formatLivePhaseLabel(isWirelessMode);
    final modeTagText = isWirelessMode
        ? i18n.t('半双工无线 (*.hd.csv)', 'Half-Duplex Wireless (*.hd.csv)')
        : i18n.t('全双工有线 (*.fd.csv)', 'Full-Duplex Wired (*.fd.csv)');

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        _buildAndroidPermissionBanner(),
        // Quick Target Summary Strip
        Card(
          child: Padding(
            padding: const EdgeInsets.symmetric(horizontal: 16, vertical: 12),
            child: Wrap(
              alignment: WrapAlignment.spaceBetween,
              crossAxisAlignment: WrapCrossAlignment.center,
              spacing: 12,
              runSpacing: 8,
              children: [
                Wrap(
                  crossAxisAlignment: WrapCrossAlignment.center,
                  spacing: 8,
                  runSpacing: 6,
                  children: [
                    Icon(Icons.folder_special_rounded,
                        size: 18, color: scheme.primary),
                    Text(
                      '${_datasetCtrl.text.trim()} / ${_scenarioCtrl.text.trim()}${_traceExtForMode(_selectedCaptureMode)}',
                      style: const TextStyle(
                        fontWeight: FontWeight.w700,
                        fontSize: 13.5,
                      ),
                    ),
                    Container(
                      padding: const EdgeInsets.symmetric(
                          horizontal: 8, vertical: 2),
                      decoration: BoxDecoration(
                        color: scheme.surfaceContainerHighest
                            .withValues(alpha: 0.6),
                        borderRadius: BorderRadius.circular(6),
                      ),
                      child: Text(
                        '${_durationSecCtrl.text.trim()}s • Max ${_maxRateMbpsCtrl.text.trim()} Mbps • $modeTagText',
                        style: const TextStyle(fontSize: 11.5),
                      ),
                    ),
                  ],
                ),
                Wrap(
                  spacing: 8,
                  runSpacing: 6,
                  children: [
                    TextButton.icon(
                      onPressed: () => setState(() => _selectedTabIndex = 2),
                      icon: const Icon(Icons.settings_outlined, size: 17),
                      label: Text(i18n.t('前往设置', 'Open Settings')),
                    ),
                    if (_pendingCsvText.isNotEmpty)
                      FilledButton.tonalIcon(
                        onPressed: () => setState(() => _selectedTabIndex = 1),
                        icon: Icon(
                          _uploadedServerPath.isEmpty
                              ? Icons.cloud_upload_outlined
                              : Icons.table_view_rounded,
                          size: 16,
                        ),
                        label: Text(
                          _uploadedServerPath.isEmpty
                              ? i18n.t('查看预览并上传', 'Review & Upload')
                              : i18n.t('查看已上传 CSV', 'View Uploaded CSV'),
                        ),
                      ),
                  ],
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // Stage 0 Optional NTP + Oscillator Skew Calibration Card (plan.md)
        _buildClockCalibrationCard(),
        const SizedBox(height: 12),

        // Main Telemetry Card
        Card(
          child: Padding(
            padding: EdgeInsets.all(
                MediaQuery.sizeOf(context).width < 600 ? 14 : 20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: [
                Wrap(
                  alignment: WrapAlignment.spaceBetween,
                  crossAxisAlignment: WrapCrossAlignment.center,
                  spacing: 12,
                  runSpacing: 10,
                  children: [
                    _sectionHeader(
                      icon: Icons.insights_rounded,
                      color: const Color(0xFF8B5CF6),
                      title: i18n.t(
                        isWirelessMode
                            ? '第一跳：半双工无线轨迹采集台 (*.hd.csv)'
                            : '第二跳：全双工有线链路采集台 (*.fd.csv)',
                        isWirelessMode
                            ? 'Hop 1: Half-Duplex Wireless Studio (*.hd.csv)'
                            : 'Hop 2: Full-Duplex Wired Studio (*.fd.csv)',
                      ),
                      subtitle: i18n.t(
                        isWirelessMode
                            ? '模式 B 2s 时分交替标定队列与 η_hd + 模式 A 零干扰 OS 遥测/第一跳网关探针，自动输出 17 列 *.hd.csv'
                            : '200ms 零载探底 + 50ms 两段追速饱和 + 同步自适应早停微排空，自动解混叠输出 6 列 *.fd.csv',
                        isWirelessMode
                            ? 'Mode B 2s TDD-Probing + Mode A zero-interference OS/gateway telemetry -> 17-col *.hd.csv'
                            : '200ms floor + 50ms adaptive saturation + early-stop micro-drain -> 6-col *.fd.csv',
                      ),
                    ),
                    Container(
                      padding: const EdgeInsets.symmetric(
                          horizontal: 10, vertical: 6),
                      decoration: BoxDecoration(
                        color: inSpecialPhase
                            ? const Color(0xFFF59E0B).withValues(alpha: 0.16)
                            : scheme.primary.withValues(alpha: 0.12),
                        borderRadius: BorderRadius.circular(10),
                      ),
                      child: Text(
                        phaseLabel,
                        style: TextStyle(
                          fontSize: 12,
                          fontWeight: FontWeight.w700,
                          color: inSpecialPhase
                              ? const Color(0xFFF59E0B)
                              : scheme.primary,
                        ),
                      ),
                    ),
                  ],
                ),
                const SizedBox(height: 14),
                ClipRRect(
                  borderRadius: BorderRadius.circular(999),
                  child: LinearProgressIndicator(
                    value: progress,
                    minHeight: 7,
                    backgroundColor:
                        scheme.surfaceContainerHighest.withValues(alpha: 0.5),
                  ),
                ),
                const SizedBox(height: 16),

                // 4 KPI Cards (Wireless Radio Telemetry vs. Wired Full-Duplex Telemetry)
                LayoutBuilder(
                  builder: (context, box) {
                    final narrow = box.maxWidth < 540;
                    final cards = isWirelessMode
                        ? [
                            _kpiCard(
                              title: i18n.t('信号强度', 'Signal Strength'),
                              value: _hasLiveRadioSample
                                  ? '${_liveRssiDbm.toStringAsFixed(0)} dBm'
                                  : '-- dBm',
                              sub: _hasLiveRadioSample
                                  ? 'SINR ${_liveSinrDb.toStringAsFixed(0)} • RSRQ ${_liveRsrqDb.toStringAsFixed(0)} dB${_liveCqi >= 0 ? " • CQI $_liveCqi" : ""}'
                                  : i18n.t(
                                      Platform.isAndroid
                                          ? '等待射频采样...'
                                          : '桌面端仅测抖动',
                                      Platform.isAndroid
                                          ? 'Waiting for radio...'
                                          : 'Desktop: jitter only',
                                    ),
                              accent: const Color(0xFF10B981),
                              icon: Icons.signal_cellular_alt_rounded,
                            ),
                            _kpiCard(
                              title: i18n.t('空口制式与频宽', 'Air Tech & BW'),
                              value: _hasLiveRadioSample
                                  ? ((_liveTxPhyMbps > 0 || _liveRxPhyMbps > 0)
                                      ? '↑${_liveTxPhyMbps.toStringAsFixed(0)} ↓${_liveRxPhyMbps.toStringAsFixed(0)} Mbps'
                                      : '$_liveTech ${_liveBwMhz > 0 ? "${_liveBwMhz}MHz" : ""}')
                                  : '-- Mbps',
                              sub: _hasLiveRadioSample
                                  ? '$_liveTech • ${_liveFreqMhz > 0 ? "${_liveFreqMhz}M" : "Auto"}${_liveBwMhz > 0 ? " / ${_liveBwMhz}MHz" : ""}'
                                  : i18n.t('空口协商速率与频宽', 'Air PHY rate & BW'),
                              accent: const Color(0xFF3B82F6),
                              icon: Icons.wifi_tethering_rounded,
                            ),
                            _kpiCard(
                              title: i18n.t('接入点 / 基站', 'AP / Cell'),
                              value: _hasLiveRadioSample ? _liveApId : '--',
                              sub: _hasLiveRadioSample
                                  ? '${_liveSsid.isNotEmpty ? "$_liveSsid • " : ""}${i18n.t("切", "Ho")}$_liveHandoverCount${_liveStaCnt >= 0 ? " • ${_liveStaCnt}STA" : ""}${_liveObssCount > 0 ? " • OBSS $_liveObssCount" : ""}'
                                  : i18n.t('监测 BSSID / PCI', 'Tracking BSSID / PCI'),
                              accent: const Color(0xFF8B5CF6),
                              icon: Icons.cell_tower_rounded,
                            ),
                            _kpiCard(
                              title: i18n.t(
                                  '空口忙占率 (busy)', 'Air Busy Load'),
                              value:
                                  '${_estimateLiveBusyLoadPct(qdelayEst).toStringAsFixed(0)} %',
                              sub: _liveCcaPct >= 0
                                  ? 'CCA $_liveCcaPct%${_liveGwRttMs > 0 ? " • GW ${_liveGwRttMs.toStringAsFixed(1)}ms" : ""}'
                                  : (_liveQbssUtilPct >= 0
                                      ? 'QBSS $_liveQbssUtilPct%${_liveGwRttMs > 0 ? " • GW ${_liveGwRttMs.toStringAsFixed(1)}ms" : ""}'
                                      : (_liveGwRttMs > 0
                                          ? 'GW ${_liveGwRttMs.toStringAsFixed(1)}ms (P10-90 ${_liveGwP10Ms.toStringAsFixed(1)}~${_liveGwP90Ms.toStringAsFixed(1)})'
                                          : 'RTT ${_fmtRttBreakdown(_telemetry.baseRttMs, _telemetry.rttMs)}')),
                              accent: _estimateLiveBusyLoadPct(qdelayEst) >= 55
                                  ? const Color(0xFFEF4444)
                                  : (_estimateLiveBusyLoadPct(qdelayEst) >= 25
                                      ? const Color(0xFFF59E0B)
                                      : const Color(0xFF10B981)),
                              icon: Icons.groups_rounded,
                            ),
                          ]
                        : [
                            _kpiCard(
                              title: i18n.t('上行容量', 'Uplink Cap'),
                              value:
                                  '${_telemetry.upRateMbps.toStringAsFixed(1)} Mbps',
                              sub:
                                  '${upPktsMs.toStringAsFixed(2)} ${i18n.t("包/ms", "pkts/ms")} • ${_telemetry.upPkts}',
                              accent: const Color(0xFF14B8A6),
                              icon: Icons.north_east_rounded,
                            ),
                            _kpiCard(
                              title: i18n.t('下行容量', 'Downlink Cap'),
                              value:
                                  '${_telemetry.downRateMbps.toStringAsFixed(1)} Mbps',
                              sub:
                                  '${downPktsMs.toStringAsFixed(2)} ${i18n.t("包/ms", "pkts/ms")} • ${_telemetry.downPkts}',
                              accent: const Color(0xFF3B82F6),
                              icon: Icons.south_west_rounded,
                            ),
                            _kpiCard(
                              title: i18n.t('实时 RTT', 'Live RTT'),
                              value: '${_telemetry.rttMs.toStringAsFixed(1)} ms',
                              sub: _fmtRttBreakdown(
                                  _telemetry.baseRttMs, _telemetry.rttMs),
                              accent: const Color(0xFFF59E0B),
                              icon: Icons.timelapse_rounded,
                            ),
                            _kpiCard(
                              title: i18n.t('基础 RTT', 'Base RTT'),
                              value:
                                  '${_telemetry.baseRttMs.toStringAsFixed(1)} ms',
                              sub: i18n.t(
                                '单向约 ${(_telemetry.baseRttMs / 2).toStringAsFixed(1)} ms',
                                '~${(_telemetry.baseRttMs / 2).toStringAsFixed(1)} ms one-way',
                              ),
                              accent: const Color(0xFF8B5CF6),
                              icon: Icons.anchor_rounded,
                            ),
                          ];
                    if (narrow) {
                      return Column(
                        children: [
                          Row(children: [
                            Expanded(child: cards[0]),
                            const SizedBox(width: 10),
                            Expanded(child: cards[1]),
                          ]),
                          const SizedBox(height: 10),
                          Row(children: [
                            Expanded(child: cards[2]),
                            const SizedBox(width: 10),
                            Expanded(child: cards[3]),
                          ]),
                        ],
                      );
                    }
                    return Row(
                      children: [
                        Expanded(child: cards[0]),
                        const SizedBox(width: 10),
                        Expanded(child: cards[1]),
                        const SizedBox(width: 10),
                        Expanded(child: cards[2]),
                        const SizedBox(width: 10),
                        Expanded(child: cards[3]),
                      ],
                    );
                  },
                ),
                const SizedBox(height: 16),

                // Waveform Chart (Wireless Radio Signal vs. Wired Capacity)
                Container(
                  height: 215,
                  padding: const EdgeInsets.fromLTRB(16, 12, 16, 12),
                  decoration: BoxDecoration(
                    color: isDark
                        ? const Color(0xFF0B1120)
                        : const Color(0xFFF8FAFC),
                    borderRadius: BorderRadius.circular(14),
                    border: Border.all(
                      color: isDark
                          ? Colors.white.withValues(alpha: 0.07)
                          : const Color(0xFFE2E8F0),
                    ),
                  ),
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.stretch,
                    children: [
                      Wrap(
                        alignment: WrapAlignment.spaceBetween,
                        crossAxisAlignment: WrapCrossAlignment.center,
                        spacing: 10,
                        runSpacing: 6,
                        children: [
                          Text(
                            isWirelessMode
                                ? i18n.t(
                                    '实时信号与空口忙占率 (10s)',
                                    'Radio Signal & Busy Load (10s)',
                                  )
                                : i18n.t(
                                    '实时吞吐与 RTT (10s)',
                                    'Throughput & RTT (10s)',
                                  ),
                            style: TextStyle(
                              fontSize: 12,
                              fontWeight: FontWeight.w600,
                              color: scheme.onSurface.withValues(alpha: 0.65),
                            ),
                          ),
                          Wrap(
                            spacing: 14,
                            runSpacing: 4,
                            children: isWirelessMode
                                ? [
                                    _legendDot(const Color(0xFF10B981),
                                        i18n.t('RSSI/RSRP dBm', 'RSSI/RSRP')),
                                    _legendDot(const Color(0xFF3B82F6),
                                        i18n.t('PHY Mbps', 'PHY Mbps')),
                                    _legendDot(const Color(0xFFF59E0B),
                                        i18n.t('忙占率 busy_load %', 'Busy Load %')),
                                  ]
                                : [
                                    _legendDot(const Color(0xFF14B8A6),
                                        i18n.t('上行 Mbps', 'Up Mbps')),
                                    _legendDot(const Color(0xFF3B82F6),
                                        i18n.t('下行 Mbps', 'Down Mbps')),
                                    _legendDot(const Color(0xFFF59E0B),
                                        i18n.t('RTT ms', 'RTT ms')),
                                  ],
                          ),
                        ],
                      ),
                      const SizedBox(height: 10),
                      Expanded(
                        child: CustomPaint(
                          painter: isWirelessMode
                              ? _WirelessWaveformPainter(
                                  rssiSeries: _rssiHistory,
                                  phyMbpsSeries: _phyMbpsHistory,
                                  busyLoadSeries: _busyLoadHistory,
                                  isDark: isDark,
                                )
                              : _TelemetryWaveformPainter(
                                  upSeries: _upRateHistory,
                                  downSeries: _downRateHistory,
                                  rttSeries: _rttHistory,
                                  isDark: isDark,
                                ),
                        ),
                      ),
                    ],
                  ),
                ),
                const SizedBox(height: 16),

                // Live Event Tagging Bar
                Row(
                  children: [
                    Expanded(
                      child: TextField(
                        controller: _customNoteCtrl,
                        decoration: InputDecoration(
                          hintText: i18n.t(
                            '输入物理事件打标到当前毫秒 comment 列 (如: 进地铁隧道 / 切换Wi-Fi)...',
                            'Add live annotation to current ms comment column (e.g. enter_tunnel)...',
                          ),
                          isDense: true,
                          prefixIcon: const Icon(Icons.bookmark_add_outlined,
                              size: 18),
                        ),
                        onSubmitted: (v) {
                          _pushEventTag(v);
                          _customNoteCtrl.clear();
                        },
                      ),
                    ),
                    const SizedBox(width: 8),
                    FilledButton.tonalIcon(
                      onPressed: () {
                        _pushEventTag(_customNoteCtrl.text);
                        _customNoteCtrl.clear();
                      },
                      icon: const Icon(Icons.add_comment_rounded, size: 16),
                      label: Text(i18n.t('打标', 'Tag')),
                    ),
                  ],
                ),
                const SizedBox(height: 10),
                Wrap(
                  spacing: 8,
                  runSpacing: 6,
                  children: [
                    _quickTagChip(
                      Icons.cell_tower_rounded,
                      i18n.t('基站/AP 切换', 'Handover'),
                      'handover_event',
                    ),
                    _quickTagChip(
                      Icons.signal_cellular_nodata_rounded,
                      i18n.t('进电梯/盲区断流', 'Coverage Hole'),
                      'enter_blind_spot_outage',
                    ),
                    _quickTagChip(
                      Icons.directions_car_rounded,
                      i18n.t('高速移动段', 'High-Speed Mobility'),
                      'high_speed_segment',
                    ),
                    _quickTagChip(
                      Icons.people_alt_rounded,
                      i18n.t('晚高峰共享拥塞', 'Peak Cross-Traffic'),
                      'peak_hour_cross_traffic',
                    ),
                    if (isWirelessMode && _telemetry.running)
                      ActionChip(
                        avatar: const Icon(Icons.radar_rounded,
                            size: 15, color: Color(0xFF0D9488)),
                        label: Text(
                          i18n.t('立即 2s TDD 微标定', 'Trigger 2s TDD Cal'),
                          style: const TextStyle(
                            fontSize: 12,
                            fontWeight: FontWeight.w700,
                            color: Color(0xFF0D9488),
                          ),
                        ),
                        visualDensity: VisualDensity.compact,
                        onPressed: _triggerManualTdd,
                      ),
                  ],
                ),
                const SizedBox(height: 18),

                // Primary Start / Stop Action Buttons
                LayoutBuilder(
                  builder: (context, btnBox) {
                    if (btnBox.maxWidth < 460) {
                      return Column(
                        crossAxisAlignment: CrossAxisAlignment.stretch,
                        children: [
                          SizedBox(
                            height: 46,
                            child: FilledButton.icon(
                              onPressed:
                                  _telemetry.running ? null : _startCapture,
                              style: FilledButton.styleFrom(
                                backgroundColor: const Color(0xFF0D9488),
                                foregroundColor: Colors.white,
                                shape: RoundedRectangleBorder(
                                  borderRadius: BorderRadius.circular(12),
                                ),
                              ),
                              icon: const Icon(Icons.play_arrow_rounded,
                                  size: 20),
                              label: Text(
                                i18n.t(
                                  '开始采集 (先本地预览)',
                                  'Start Capture (Preview First)',
                                ),
                                overflow: TextOverflow.ellipsis,
                                style: const TextStyle(
                                  fontSize: 14,
                                  fontWeight: FontWeight.w700,
                                ),
                              ),
                            ),
                          ),
                          const SizedBox(height: 10),
                          SizedBox(
                            height: 44,
                            child: OutlinedButton.icon(
                              onPressed:
                                  _telemetry.running ? _stopCapture : null,
                              style: OutlinedButton.styleFrom(
                                shape: RoundedRectangleBorder(
                                  borderRadius: BorderRadius.circular(12),
                                ),
                              ),
                              icon: const Icon(Icons.stop_circle_outlined,
                                  size: 19),
                              label: Text(
                                i18n.t('提前结束并合成', 'Stop & Synthesize'),
                                overflow: TextOverflow.ellipsis,
                                style: const TextStyle(
                                    fontWeight: FontWeight.w600),
                              ),
                            ),
                          ),
                        ],
                      );
                    }
                    return Row(
                      children: [
                        Expanded(
                          flex: 3,
                          child: SizedBox(
                            height: 48,
                            child: FilledButton.icon(
                              onPressed:
                                  _telemetry.running ? null : _startCapture,
                              style: FilledButton.styleFrom(
                                backgroundColor: const Color(0xFF0D9488),
                                foregroundColor: Colors.white,
                                shape: RoundedRectangleBorder(
                                  borderRadius: BorderRadius.circular(12),
                                ),
                              ),
                              icon: const Icon(Icons.play_arrow_rounded,
                                  size: 22),
                              label: Text(
                                i18n.t(
                                  '开始采集 (先本地预览)',
                                  'Start Capture (Preview First)',
                                ),
                                overflow: TextOverflow.ellipsis,
                                style: const TextStyle(
                                  fontSize: 15,
                                  fontWeight: FontWeight.w700,
                                ),
                              ),
                            ),
                          ),
                        ),
                        const SizedBox(width: 12),
                        Expanded(
                          flex: 2,
                          child: SizedBox(
                            height: 48,
                            child: OutlinedButton.icon(
                              onPressed:
                                  _telemetry.running ? _stopCapture : null,
                              style: OutlinedButton.styleFrom(
                                shape: RoundedRectangleBorder(
                                  borderRadius: BorderRadius.circular(12),
                                ),
                              ),
                              icon: const Icon(Icons.stop_circle_outlined,
                                  size: 20),
                              label: Text(
                                i18n.t('提前结束并合成', 'Stop & Synthesize'),
                                overflow: TextOverflow.ellipsis,
                                style: const TextStyle(
                                    fontWeight: FontWeight.w600),
                              ),
                            ),
                          ),
                        ),
                      ],
                    );
                  },
                ),
              ],
            ),
          ),
        ),
      ],
    );
  }

  // ---------------------------------------------------------------------------
  // TAB 1: Scenario Presets, Physical NIC Binding & Probe Parameters
  // ---------------------------------------------------------------------------

  Widget _buildTab1ScenarioAndNic() {
    final defaultItem = MapEntry(
      i18n.t('系统默认路由 (自动选择网卡)', 'System Default Route (Auto NIC)'),
      '',
    );
    final allIfaces = [defaultItem, ..._interfaces];

    final presets = <Map<String, dynamic>>[
      {
        'tag': 'WiFi_room_walk',
        'dataset': 'field_wifi',
        'mode': 'wireless',
        'icon': Icons.directions_walk_rounded,
        'zh': '房间 Wi-Fi 走动/进出 (无线轨迹)',
        'en': 'Room Wi-Fi Walk (Wireless)',
        'desc_zh': '零流量采集进出房间/隔墙 RSSI、双频漫游与独立 AP 队列 -> datasets/wireless',
        'desc_en': 'Zero-traffic RSSI, dual-band roam & AP queue -> datasets/wireless',
      },
      {
        'tag': 'WiFi_cafe_multi_user',
        'dataset': 'field_wifi',
        'mode': 'wireless',
        'icon': Icons.groups_rounded,
        'zh': '多人共用 Wi-Fi / 会议室 (无线争用)',
        'en': 'Multi-User Shared Wi-Fi (Wireless)',
        'desc_zh': '采集 RSSI 与背景空口忙占率 (busy_load)，在 ns-3 驱动多 STA 竞争 -> datasets/wireless',
        'desc_en': 'Captures RSSI & shared busy load for ns-3 multi-STA contention -> datasets/wireless',
      },
      {
        'tag': 'Mobile_highspeed_handover',
        'dataset': 'field_mobile',
        'mode': 'wireless',
        'icon': Icons.directions_transit_rounded,
        'zh': '高铁/高速/地铁切基站 (无线移动)',
        'en': 'High-Speed Rail / Highway (Wireless)',
        'desc_zh': '实时记录 PCI/BSSID 切换、RSRP/RSRQ/SINR 与软/硬切换 -> datasets/wireless',
        'desc_en': 'Logs PCI/BSSID handovers & RSRP/RSRQ/SINR -> datasets/wireless',
      },
      {
        'tag': 'Wired_home_fiber',
        'dataset': 'field_wired',
        'mode': 'wired',
        'icon': Icons.home_outlined,
        'zh': '家庭光猫/宽带有线 (全双工)',
        'en': 'Home Fiber / ONU (Wired)',
        'desc_zh': '全双工实测家庭宽带真实带宽、基础延迟与光猫缓冲区 -> datasets/wired',
        'desc_en': 'Full-duplex probe of home broadband capacity, delay & ONU buffer -> datasets/wired',
      },
      {
        'tag': 'Wired_Ethernet_1GbE',
        'dataset': 'field_wired',
        'mode': 'wired',
        'icon': Icons.settings_ethernet_rounded,
        'zh': 'PC/Mac 千兆校园/企业有线 (全双工)',
        'en': 'Desktop Ethernet 1GbE (Wired)',
        'desc_zh': '上下行物理隔离全双工实测，可与任意无线移动轨迹自由组合 -> datasets/wired',
        'desc_en': 'Full-duplex wired trace, composable with any wireless trace -> datasets/wired',
      },
      {
        'tag': 'TypeC_USB_Ethernet',
        'dataset': 'field_wired',
        'mode': 'wired',
        'icon': Icons.usb_rounded,
        'zh': '手机 Type-C 有线网口 (全双工)',
        'en': 'USB-C Ethernet (Wired)',
        'desc_zh': '手机外接 Type-C 转 RJ45 千兆网口实地便携全双工采集 -> datasets/wired',
        'desc_en': 'Mobile phone with USB-C RJ45 adapter for full-duplex wired capture',
      },
    ];

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Wrap(
                  alignment: WrapAlignment.spaceBetween,
                  crossAxisAlignment: WrapCrossAlignment.center,
                  spacing: 12,
                  runSpacing: 10,
                  children: [
                    _sectionHeader(
                      icon: Icons.router_rounded,
                      color: const Color(0xFF14B8A6),
                      title: i18n.t(
                          '物理网卡绑定 (NIC Binding)', 'Physical NIC Binding'),
                      subtitle: i18n.t(
                        '在多网卡并存时强制指定走有线网口、Wi-Fi 或 5G 蜂窝网卡',
                        'Pin UDP probe sockets to a specific Ethernet, Wi-Fi, or Cellular NIC',
                      ),
                    ),
                    FilledButton.tonalIcon(
                      onPressed: _refreshNetworkInterfaces,
                      icon: const Icon(Icons.sync_rounded, size: 16),
                      label: Text(i18n.t('刷新网卡', 'Refresh NICs')),
                    ),
                  ],
                ),
                const SizedBox(height: 16),
                DropdownButtonFormField<String>(
                  key: ValueKey(_selectedBindIp),
                  isExpanded: true,
                  initialValue: allIfaces.any((e) => e.value == _selectedBindIp)
                      ? _selectedBindIp
                      : '',
                  decoration: InputDecoration(
                    labelText: i18n.t(
                      '选择绑定网卡 (自动记忆)',
                      'Select Bound Interface (Auto-saved)',
                    ),
                    prefixIcon: const Icon(Icons.lan_outlined, size: 18),
                  ),
                  items: allIfaces
                      .map(
                        (e) => DropdownMenuItem(
                          value: e.value,
                          child: Text(
                            e.key,
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: const TextStyle(fontSize: 13.5),
                          ),
                        ),
                      )
                      .toList(),
                  onChanged: _telemetry.running
                      ? null
                      : (v) {
                          setState(() => _selectedBindIp = v ?? '');
                          _persistFormNow();
                        },
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 16),
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                _sectionHeader(
                  icon: Icons.grid_view_rounded,
                  color: const Color(0xFF3B82F6),
                  title: i18n.t('场景模板与落盘参数 (自动记忆)',
                      'Scenario Presets & Output Parameters'),
                  subtitle: i18n.t(
                    '选择典型场景模板将自动填充推荐的数据集子目录与场景文件名',
                    'Selecting a preset populates the recommended dataset directory and filename',
                  ),
                ),
                const SizedBox(height: 16),
                Wrap(
                  spacing: 10,
                  runSpacing: 10,
                  children: presets.map((p) {
                    final tag = p['tag'] as String;
                    final selected = _selectedPresetTag == tag;
                    final scheme = Theme.of(context).colorScheme;
                    return InkWell(
                      borderRadius: BorderRadius.circular(12),
                      onTap: _telemetry.running
                          ? null
                          : () {
                              setState(() {
                                _selectedPresetTag = tag;
                                _datasetCtrl.text = p['dataset'] as String;
                                _scenarioCtrl.text = tag.toLowerCase();
                                _selectedCaptureMode =
                                    (p['mode'] as String?) ?? 'wireless';
                              });
                              _persistFormNow();
                            },
                      child: AnimatedContainer(
                        duration: const Duration(milliseconds: 160),
                        width: 280,
                        padding: const EdgeInsets.all(12),
                        decoration: BoxDecoration(
                          color: selected
                              ? scheme.primary.withValues(alpha: 0.14)
                              : scheme.surfaceContainerHighest
                                  .withValues(alpha: 0.35),
                          borderRadius: BorderRadius.circular(12),
                          border: Border.all(
                            color: selected
                                ? scheme.primary
                                : scheme.outline.withValues(alpha: 0.15),
                            width: selected ? 1.5 : 1,
                          ),
                        ),
                        child: Column(
                          crossAxisAlignment: CrossAxisAlignment.start,
                          children: [
                            Row(
                              children: [
                                Icon(
                                  p['icon'] as IconData,
                                  size: 18,
                                  color: selected
                                      ? scheme.primary
                                      : scheme.onSurface.withValues(alpha: 0.8),
                                ),
                                const SizedBox(width: 8),
                                Expanded(
                                  child: Text(
                                    i18n.t(
                                        p['zh'] as String, p['en'] as String),
                                    style: TextStyle(
                                      fontSize: 13.5,
                                      fontWeight: FontWeight.w700,
                                      color: selected
                                          ? scheme.primary
                                          : scheme.onSurface,
                                    ),
                                  ),
                                ),
                                if (selected)
                                  Icon(Icons.check_circle_rounded,
                                      size: 16, color: scheme.primary),
                              ],
                            ),
                            const SizedBox(height: 6),
                            Text(
                              i18n.t(p['desc_zh'] as String,
                                  p['desc_en'] as String),
                              style: TextStyle(
                                fontSize: 11.5,
                                color: scheme.onSurface.withValues(alpha: 0.6),
                              ),
                            ),
                          ],
                        ),
                      ),
                    );
                  }).toList(),
                ),
                const SizedBox(height: 20),
                Text(
                  i18n.t(
                    '探测类型：第一跳无线移动 vs. 第二跳全双工有线 (自动记忆)',
                    'Capture Type: Hop-1 Wireless vs. Hop-2 Wired (Auto-saved)',
                  ),
                  style: const TextStyle(
                    fontSize: 13,
                    fontWeight: FontWeight.w700,
                  ),
                ),
                const SizedBox(height: 4),
                Text(
                  i18n.t(
                    '• 无线移动轨迹 (datasets/wireless/): 零流量采集 RSSI/RSRP/RSRQ/SINR/AP漫游与队列，仿真时可自由接入任意有线网线轨迹。\n'
                    '• 全双工有线轨迹 (datasets/wired/): 上下行同时饱和实测网线/光猫/公网回程的逐毫秒容量、延迟、丢包与队列。',
                    '• Wireless Mobility (datasets/wireless/): Zero-traffic RSSI/RSRP/busy/roam trace, freely composable with any wired trace in ns-3.\n'
                    '• Full-Duplex Wired (datasets/wired/): Simultaneous saturation for Ethernet/WAN backhaul.',
                  ),
                  style: TextStyle(
                    fontSize: 11.5,
                    height: 1.4,
                    color: Theme.of(context)
                        .colorScheme
                        .onSurface
                        .withValues(alpha: 0.65),
                  ),
                ),
                const SizedBox(height: 10),
                SingleChildScrollView(
                  scrollDirection: Axis.horizontal,
                  child: SegmentedButton<String>(
                    segments: [
                      ButtonSegment(
                        value: 'wireless',
                        icon: const Icon(Icons.sensors_rounded, size: 17),
                        label: Text(
                          i18n.t(
                            '无线移动轨迹 (datasets/wireless)',
                            'Wireless Mobility (datasets/wireless)',
                          ),
                          style: const TextStyle(fontSize: 12.5),
                        ),
                      ),
                      ButtonSegment(
                        value: 'wired',
                        icon: const Icon(Icons.settings_ethernet_rounded, size: 17),
                        label: Text(
                          i18n.t(
                            '全双工有线轨迹 (datasets/wired)',
                            'Full-Duplex Wired (datasets/wired)',
                          ),
                          style: const TextStyle(fontSize: 12.5),
                        ),
                      ),
                    ],
                    selected: {_selectedCaptureMode},
                    onSelectionChanged: _telemetry.running
                        ? null
                        : (set) {
                            setState(() => _selectedCaptureMode = set.first);
                            _persistFormNow();
                          },
                  ),
                ),
                const SizedBox(height: 20),
                Row(
                  children: [
                    Expanded(
                      child: TextField(
                        controller: _datasetCtrl,
                        enabled: !_telemetry.running,
                        decoration: InputDecoration(
                          labelText: i18n.t('数据集子目录', 'Dataset Folder'),
                          helperText: 'datasets/$_selectedCaptureMode/<dir>',
                          prefixIcon:
                              const Icon(Icons.folder_outlined, size: 18),
                        ),
                      ),
                    ),
                    const SizedBox(width: 14),
                    Expanded(
                      child: TextField(
                        controller: _scenarioCtrl,
                        enabled: !_telemetry.running,
                        decoration: InputDecoration(
                          labelText: i18n.t('场景文件名', 'Scenario Name'),
                          helperText:
                              '<name>${_traceExtForMode(_selectedCaptureMode)}',
                          prefixIcon:
                              const Icon(Icons.description_outlined, size: 18),
                        ),
                      ),
                    ),
                  ],
                ),
                const SizedBox(height: 14),
                Row(
                  children: [
                    Expanded(
                      child: TextField(
                        controller: _durationSecCtrl,
                        enabled: !_telemetry.running,
                        keyboardType: TextInputType.number,
                        decoration: InputDecoration(
                          labelText: i18n.t('采集时长 (秒)', 'Duration (sec)'),
                          helperText:
                              i18n.t('推荐 30s - 120s', 'Recommended 30s - 120s'),
                          prefixIcon:
                              const Icon(Icons.timer_outlined, size: 18),
                        ),
                      ),
                    ),
                    const SizedBox(width: 14),
                    Expanded(
                      child: TextField(
                        controller: _maxRateMbpsCtrl,
                        enabled: !_telemetry.running,
                        keyboardType: TextInputType.number,
                        decoration: InputDecoration(
                          labelText: i18n.t(
                              '最高探测速率封顶 (Mbps)', 'Max Probe Rate Cap (Mbps)'),
                          helperText: _selectedCaptureMode == 'wireless'
                              ? i18n.t('用于模式 B 2s TDD 标定窗口速率上限',
                                  'Caps Mode B 2s TDD calibration window rate')
                              : i18n.t('限制有线饱和探测峰值速率',
                                  'Caps wired full-duplex saturation rate'),
                          prefixIcon: const Icon(Icons.speed_rounded, size: 18),
                        ),
                      ),
                    ),
                  ],
                ),
              ],
            ),
          ),
        ),
      ],
    );
  }

  // ---------------------------------------------------------------------------
  // TAB 2: Synthesized Lines v2 CSV Preview & Physical Event Timeline
  // ---------------------------------------------------------------------------

  Widget _buildTab2ResultAndLogs() {
    final scheme = Theme.of(context).colorScheme;
    final hasCsv = _pendingCsvText.trim().isNotEmpty;
    const sampleWirelessCsv =
        'time_ms,tech,ssid,ap_id,freq_mhz,bw_mhz,rssi_dbm,sinr_db,busy_load,bg_users,bg_mode,ap_qdisc,tdd_ul_ratio,ap_queue_pkts,sta_queue_pkts,event,comment\n'
        '0,WIFI6,HomeMesh,AP1_5G,5180,80,-48,34,0.04,0,ELASTIC,FIFO,,520,240,,房间内独享 5GHz (src=QBSS; eta_hd=0.86; dl_ref=410M; ul_ref=330M)\n'
        '3000,,,,,,,,0.78,1,ELASTIC,,,,,,室友开启 TCP 大流下载，空口共享博弈\n'
        '6000,,,,,,-76,14,0.25,1,,,,,,,走出房间隔墙衰减\n'
        '7500,WIFI5,,AP2_24G,2412,20,-61,20,0.42,2,BURSTY,,,160,120,ROAM_HOLD_35MS,漫游至走廊 2.4GHz，35ms 暂存且队列缩容\n'
        '11000,NR_TDD,CELL,PCI_308,3500,100,-82,18,0.30,4,ELASTIC,FQ,0.20,960,420,HARD_HO_FLUSH,出楼门 Wi-Fi 清队硬切 5G TDD (4 竞争 UE)\n'
        '15000,,,,,,,,,,,,,,,END,end';
    const sampleWiredCsv =
        'time_ms,dir,speed,delay_ms,queue_capability,comment\n'
        '0,U,4,12,300,上行初始: 48 Mbps / 12 ms / 300 包队列\n'
        '0,D,8,10,400,下行初始: 96 Mbps / 10 ms / 400 包队列\n'
        '1,U,1,-1,,低队列物理随机丢包槽位 (-1 绝不延续)\n'
        '1,U,3,12,,正常到达恢复 12 ms\n'
        '2000,U,2,15,200,晚高峰仅上行受挤，下行完全独立\n'
        '3500,U,4,12,300,上行恢复稳态\n'
        '5000,B,0,,,end';
    final activeCsv = hasCsv
        ? _pendingCsvText
        : (_selectedCaptureMode == 'wireless'
            ? sampleWirelessCsv
            : sampleWiredCsv);

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Wrap(
                  alignment: WrapAlignment.spaceBetween,
                  crossAxisAlignment: WrapCrossAlignment.center,
                  spacing: 12,
                  runSpacing: 10,
                  children: [
                    _sectionHeader(
                      icon: Icons.analytics_rounded,
                      color: const Color(0xFF10B981),
                      title: i18n.t(
                        hasCsv
                            ? '轨迹物理体检报告与槽位明细'
                            : '轨迹物理体检报告 (示例预览)',
                        hasCsv
                            ? 'Channel Scorecard & Slot Inspector'
                            : 'Channel Scorecard (Sample Preview)',
                      ),
                      subtitle: i18n.t(
                        '自动补全空单元格延续状态 • 高亮同毫秒多批次与 delay=-1 丢包槽位 • 支持一键筛选',
                        'Auto-resolves empty cell carry-forward • Highlights multi-batch & delay=-1 drops',
                      ),
                    ),
                    FilledButton.tonalIcon(
                      onPressed: () {
                        Clipboard.setData(ClipboardData(text: activeCsv));
                        ScaffoldMessenger.of(context).showSnackBar(
                          SnackBar(
                            content: Text(
                              i18n.t('已复制 CSV 到剪贴板', 'Copied CSV to clipboard'),
                            ),
                            duration: const Duration(seconds: 1),
                          ),
                        );
                      },
                      icon: const Icon(Icons.copy_rounded, size: 16),
                      label: Text(i18n.t('复制原始 CSV', 'Copy Raw CSV')),
                    ),
                  ],
                ),
                const SizedBox(height: 16),
                if (_telemetry.error.isNotEmpty)
                  Padding(
                    padding: const EdgeInsets.only(bottom: 12),
                    child: _buildErrorBanner(_telemetry.error),
                  ),
                if (_uploadError.isNotEmpty)
                  Padding(
                    padding: const EdgeInsets.only(bottom: 12),
                    child: _buildErrorBanner(_uploadError),
                  ),
                if (hasCsv && _uploadedServerPath.isEmpty)
                  Container(
                    margin: const EdgeInsets.only(bottom: 14),
                    padding: const EdgeInsets.all(14),
                    decoration: BoxDecoration(
                      color: const Color(0xFFF59E0B).withValues(alpha: 0.12),
                      borderRadius: BorderRadius.circular(12),
                      border: Border.all(
                        color: const Color(0xFFF59E0B).withValues(alpha: 0.45),
                      ),
                    ),
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: [
                        Row(
                          children: [
                            const Icon(Icons.pending_actions_rounded,
                                color: Color(0xFFF59E0B), size: 20),
                            const SizedBox(width: 8),
                            Expanded(
                              child: Text(
                                i18n.t(
                                  '采集已完成（尚未上传到 Server）',
                                  'Capture Ready (Not Yet Uploaded to Server)',
                                ),
                                style: const TextStyle(
                                  fontSize: 13.5,
                                  fontWeight: FontWeight.w700,
                                  color: Color(0xFFF59E0B),
                                ),
                              ),
                            ),
                          ],
                        ),
                        const SizedBox(height: 6),
                        Text(
                          i18n.t(
                            '请先核对下方数据，确认无误后点击上传至 datasets/$_pendingCategory/${_datasetCtrl.text.trim()}/${_scenarioCtrl.text.trim()}${_traceExtForMode(_pendingCategory)}',
                            'Review the trace below, then upload to datasets/$_pendingCategory/${_datasetCtrl.text.trim()}/${_scenarioCtrl.text.trim()}${_traceExtForMode(_pendingCategory)}',
                          ),
                          style: TextStyle(
                            fontSize: 12,
                            color: scheme.onSurface.withValues(alpha: 0.72),
                          ),
                        ),
                        const SizedBox(height: 12),
                        Wrap(
                          spacing: 10,
                          runSpacing: 8,
                          children: [
                            FilledButton.icon(
                              onPressed: _isUploading
                                  ? null
                                  : _uploadPendingCsvToServer,
                              style: FilledButton.styleFrom(
                                backgroundColor: const Color(0xFF0D9488),
                                foregroundColor: Colors.white,
                              ),
                              icon: _isUploading
                                  ? const SizedBox(
                                      width: 15,
                                      height: 15,
                                      child: CircularProgressIndicator(
                                        strokeWidth: 2,
                                        color: Colors.white,
                                      ),
                                    )
                                  : const Icon(Icons.cloud_upload_rounded,
                                      size: 18),
                              label: Text(
                                _isUploading
                                    ? i18n.t('正在上传...', 'Uploading...')
                                    : i18n.t(
                                        '上传保存到 Server', 'Upload to Server'),
                              ),
                            ),
                            OutlinedButton.icon(
                              onPressed:
                                  _isUploading ? null : _discardPendingCsv,
                              icon: const Icon(Icons.delete_outline_rounded,
                                  size: 17),
                              label: Text(i18n.t('丢弃本次结果', 'Discard')),
                            ),
                          ],
                        ),
                      ],
                    ),
                  ),
                if (_uploadedServerPath.isNotEmpty)
                  Container(
                    margin: const EdgeInsets.only(bottom: 14),
                    padding: const EdgeInsets.symmetric(
                        horizontal: 14, vertical: 12),
                    decoration: BoxDecoration(
                      color: const Color(0xFF10B981).withValues(alpha: 0.12),
                      borderRadius: BorderRadius.circular(12),
                      border: Border.all(
                        color: const Color(0xFF10B981).withValues(alpha: 0.4),
                      ),
                    ),
                    child: Row(
                      children: [
                        const Icon(Icons.check_circle_rounded,
                            color: Color(0xFF10B981), size: 22),
                        const SizedBox(width: 10),
                        Expanded(
                          child: SelectableText(
                            '${i18n.t("已上传保存至服务端", "Uploaded & Saved on Server")}: $_uploadedServerPath',
                            style: const TextStyle(
                              fontSize: 13,
                              fontWeight: FontWeight.w700,
                              color: Color(0xFF10B981),
                            ),
                          ),
                        ),
                      ],
                    ),
                  ),
                LinesV2VisualInspector(
                  csvText: activeCsv,
                  isZh: i18n.isZh,
                  isDark: isDark,
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 16),
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                _sectionHeader(
                  icon: Icons.history_rounded,
                  color: const Color(0xFFF59E0B),
                  title: i18n.t(
                      '物理事件与打标时间线', 'Physical Event & Annotation Timeline'),
                  subtitle: i18n.t(
                    '记录基站切换、RSRP 变化与手动打标事件，合成时自动写入对应毫秒 comment 列',
                    'Records cell handovers, RSRP changes, and manual tags into the CSV comment column',
                  ),
                ),
                const SizedBox(height: 14),
                Container(
                  width: double.infinity,
                  constraints:
                      const BoxConstraints(minHeight: 110, maxHeight: 220),
                  padding:
                      const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
                  decoration: BoxDecoration(
                    color: scheme.surfaceContainerHighest.withValues(alpha: 0.3),
                    borderRadius: BorderRadius.circular(12),
                  ),
                  child: _eventLogs.isEmpty
                      ? Center(
                          child: Text(
                            i18n.t('暂无事件记录', 'No events recorded yet'),
                            style: TextStyle(
                              fontSize: 12.5,
                              color: scheme.onSurface.withValues(alpha: 0.45),
                            ),
                          ),
                        )
                      : ListView.builder(
                          shrinkWrap: true,
                          itemCount: _eventLogs.length,
                          itemBuilder: (context, idx) => Padding(
                            padding: const EdgeInsets.symmetric(vertical: 3),
                            child: Text(
                              _eventLogs[idx],
                              style: const TextStyle(
                                fontFamily: 'monospace',
                                fontSize: 12,
                              ),
                            ),
                          ),
                        ),
                ),
              ],
            ),
          ),
        ),
      ],
    );
  }

  // ---------------------------------------------------------------------------
  // TAB 3: Server Authentication & Persistent Appearance Preferences
  // ---------------------------------------------------------------------------

  Widget _buildTab3ServerAndPreferences() {
    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                _sectionHeader(
                  icon: Icons.dns_rounded,
                  color: const Color(0xFF3B82F6),
                  title: i18n.t('自建探测服务端连接与密码鉴权 (自动保存)',
                      'Self-Hosted Trace Server & Password Auth (Auto-saved)'),
                  subtitle: i18n.t(
                    '修改后自动记忆到本地配置文件，下次启动自动填充；采用 HMAC-SHA256 挑战响应防重放',
                    'Persisted locally on edit and restored on next launch; uses HMAC-SHA256 challenge auth',
                  ),
                ),
                const SizedBox(height: 18),
                TextField(
                  controller: _serverCtrl,
                  enabled: !_telemetry.running,
                  decoration: InputDecoration(
                    labelText:
                        i18n.t('Server 地址 (IP:Port)', 'Server Address (IP:Port)'),
                    hintText: '203.0.113.10:9527',
                    helperText: i18n.t(
                        '服务端启动命令: trace-server --listen 0.0.0.0:9527 --password <密码>',
                        'Server command: trace-server --listen 0.0.0.0:9527 --password <pwd>'),
                    prefixIcon: const Icon(Icons.lan_outlined, size: 18),
                  ),
                ),
                const SizedBox(height: 16),
                TextField(
                  controller: _passwordCtrl,
                  enabled: !_telemetry.running,
                  obscureText: _obscurePassword,
                  decoration: InputDecoration(
                    labelText:
                        i18n.t('连接鉴权密码 (Password)', 'Authentication Password'),
                    prefixIcon: const Icon(Icons.key_rounded, size: 18),
                    suffixIcon: IconButton(
                      icon: Icon(
                        _obscurePassword
                            ? Icons.visibility_off_outlined
                            : Icons.visibility_outlined,
                        size: 18,
                      ),
                      onPressed: () =>
                          setState(() => _obscurePassword = !_obscurePassword),
                    ),
                  ),
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 16),
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                _sectionHeader(
                  icon: Icons.tune_rounded,
                  color: const Color(0xFF0D9488),
                  title: i18n.t('无线半双工采集与 NTP 校时高级选项',
                      'Wireless Half-Duplex & NTP Sync Options'),
                  subtitle: i18n.t(
                    '按 plan.md 配置第一跳网关探针、事件触发 TDD 微标定、可选 Root 硬件 CCA 及 SNTP 校时服务器',
                    'Configure first-hop gateway probe, event-triggered TDD micro-cal, optional Root CCA & NTP server',
                  ),
                ),
                const SizedBox(height: 14),
                TextField(
                  controller: _ntpServerCtrl,
                  enabled: !_clockStatus.running,
                  decoration: InputDecoration(
                    labelText: i18n.t(
                        'SNTP 预校时服务器 (Host:123)', 'SNTP Server (Host:123)'),
                    hintText: 'ntp.aliyun.com:123',
                    helperText: i18n.t(
                      '支持 ntp.aliyun.com:123 / time.cloudflare.com:123 / pool.ntp.org:123',
                      'e.g. ntp.aliyun.com:123 / time.cloudflare.com:123 / pool.ntp.org:123',
                    ),
                    prefixIcon: const Icon(Icons.schedule_rounded, size: 18),
                  ),
                ),
                const SizedBox(height: 10),
                SwitchListTile.adaptive(
                  contentPadding: EdgeInsets.zero,
                  title: Text(
                    i18n.t('事件触发自动 TDD 微标定 (漫游 / RSSI≥10dB / 忙占≥25%)',
                        'Event-Triggered Auto TDD Re-Calibration'),
                    style: const TextStyle(
                        fontSize: 13.5, fontWeight: FontWeight.w600),
                  ),
                  subtitle: Text(
                    i18n.t(
                      '除 t=0 标定外，检测到切换 AP/制式或信号剧变时自动补打 2s 模式 B 实测新队列深度',
                      'Automatically runs 2s Mode B calibration on AP/RAT switch or large RSSI/busy shifts',
                    ),
                    style: const TextStyle(fontSize: 11.5),
                  ),
                  value: _autoTriggerTdd,
                  onChanged: _telemetry.running
                      ? null
                      : (v) {
                          setState(() => _autoTriggerTdd = v);
                          _persistFormNow();
                        },
                ),
                SwitchListTile.adaptive(
                  contentPadding: EdgeInsets.zero,
                  title: Text(
                    i18n.t(
                      '启用 Wi-Fi 第一跳默认网关轻量探针${_androidGatewayIp.isNotEmpty ? " ($_androidGatewayIp)" : ""}',
                      'Enable Wi-Fi First-Hop Gateway Probe${_androidGatewayIp.isNotEmpty ? " ($_androidGatewayIp)" : ""}',
                    ),
                    style: const TextStyle(
                        fontSize: 13.5, fontWeight: FontWeight.w600),
                  ),
                  subtitle: Text(
                    i18n.t(
                      '免 Root 每 45ms 测纯 STA↔AP 空口 RTT (P10/P50/P90)，彻底剥离 WAN 抖动并识别 AP FIFO/FQ',
                      'Non-root 45ms 1-hop STA<->AP RTT probe to isolate Wi-Fi jitter from WAN & detect FIFO/FQ',
                    ),
                    style: const TextStyle(fontSize: 11.5),
                  ),
                  value: _enableGwProbe,
                  onChanged: _telemetry.running
                      ? null
                      : (v) {
                          setState(() => _enableGwProbe = v);
                          _persistFormNow();
                        },
                ),
                SwitchListTile.adaptive(
                  contentPadding: EdgeInsets.zero,
                  title: Text(
                    i18n.t('可选 Root 硬件 CCA 增强 (iw dev wlan0 survey dump)',
                        'Optional Root Hardware CCA (iw survey dump)'),
                    style: const TextStyle(
                        fontSize: 13.5, fontWeight: FontWeight.w600),
                  ),
                  subtitle: Text(
                    i18n.t(
                      '仅 Root 测试机有效；未 Root 设备自动无感降级至 802.11e QBSS + 网关探针',
                      'Only on rooted devices; non-root gracefully uses 802.11e QBSS + gateway probe',
                    ),
                    style: const TextStyle(fontSize: 11.5),
                  ),
                  value: _enableRootIw,
                  onChanged: _telemetry.running
                      ? null
                      : (v) {
                          setState(() => _enableRootIw = v);
                          _persistFormNow();
                        },
                ),
                if (Platform.isAndroid) ...[
                  const SizedBox(height: 8),
                  Wrap(
                    spacing: 10,
                    runSpacing: 8,
                    children: [
                      OutlinedButton.icon(
                        onPressed: _requestAndroidPermissions,
                        icon: const Icon(Icons.security_rounded, size: 16),
                        label: Text(
                          _androidAllPermsGranted
                              ? i18n.t('无线定位/基站权限已就绪', 'Radio Permissions Ready')
                              : i18n.t('授予位置与基站权限', 'Grant Radio Permissions'),
                        ),
                      ),
                      OutlinedButton.icon(
                        onPressed: _openAndroidDeveloperSettings,
                        icon: const Icon(Icons.developer_mode_rounded, size: 16),
                        label: Text(
                          i18n.t('开发者选项（关闭 WLAN 扫描限制）',
                              'Dev Options (Disable Wi-Fi Scan Throttle)'),
                        ),
                      ),
                    ],
                  ),
                ],
              ],
            ),
          ),
        ),
        const SizedBox(height: 16),
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                _sectionHeader(
                  icon: Icons.palette_outlined,
                  color: const Color(0xFF8B5CF6),
                  title: i18n.t('界面语言与主题外观 (默认跟随系统)',
                      'Language & Theme Appearance (Default: Follow System)'),
                  subtitle: i18n.t(
                    '手动选择后自动持久化记忆，也可随时恢复跟随操作系统设置',
                    'Manual selections are persisted across restarts, or set to follow OS defaults',
                  ),
                ),
                const SizedBox(height: 18),
                Text(
                  i18n.t('界面语言 (Language)', 'Interface Language'),
                  style: const TextStyle(
                      fontSize: 13, fontWeight: FontWeight.w600),
                ),
                const SizedBox(height: 8),
                SingleChildScrollView(
                  scrollDirection: Axis.horizontal,
                  child: SegmentedButton<LangPref>(
                    segments: [
                      ButtonSegment(
                        value: LangPref.system,
                        icon: const Icon(Icons.settings_suggest_rounded,
                            size: 18),
                        label: Text(i18n.t('跟随系统', 'Follow System')),
                      ),
                      const ButtonSegment(
                        value: LangPref.zh,
                        icon: Icon(Icons.translate_rounded, size: 18),
                        label: Text('简体中文'),
                      ),
                      const ButtonSegment(
                        value: LangPref.en,
                        icon: Icon(Icons.language_rounded, size: 18),
                        label: Text('English'),
                      ),
                    ],
                    selected: {widget.langPref},
                    onSelectionChanged: (set) => widget.onSetLangPref(set.first),
                  ),
                ),
                const SizedBox(height: 18),
                Text(
                  i18n.t('主题模式 (Theme Mode)', 'Theme Mode'),
                  style: const TextStyle(
                      fontSize: 13, fontWeight: FontWeight.w600),
                ),
                const SizedBox(height: 8),
                SingleChildScrollView(
                  scrollDirection: Axis.horizontal,
                  child: SegmentedButton<ThemeMode>(
                    segments: [
                      ButtonSegment(
                        value: ThemeMode.system,
                        icon: const Icon(Icons.brightness_auto_rounded,
                            size: 18),
                        label: Text(i18n.t('跟随系统', 'Follow System')),
                      ),
                      ButtonSegment(
                        value: ThemeMode.light,
                        icon: const Icon(Icons.light_mode_rounded, size: 18),
                        label: Text(i18n.t('日间模式', 'Light')),
                      ),
                      ButtonSegment(
                        value: ThemeMode.dark,
                        icon: const Icon(Icons.dark_mode_rounded, size: 18),
                        label: Text(i18n.t('夜间模式', 'Dark')),
                      ),
                    ],
                    selected: {widget.themeMode},
                    onSelectionChanged: (set) =>
                        widget.onSetThemeMode(set.first),
                  ),
                ),
              ],
            ),
          ),
        ),
      ],
    );
  }

  // ---------------------------------------------------------------------------
  // TAB 2: Unified Settings (Server Auth, Physical NIC, Scenario Presets & Appearance)
  // ---------------------------------------------------------------------------

  Widget _buildUnifiedSettingsTab() {
    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        _buildTab3ServerAndPreferences(),
        const SizedBox(height: 16),
        _buildTab1ScenarioAndNic(),
      ],
    );
  }

  // ---------------------------------------------------------------------------
  // Shared UI Components
  // ---------------------------------------------------------------------------

  Widget _quickTagChip(IconData icon, String label, String tagValue) {
    return ActionChip(
      avatar: Icon(icon, size: 15),
      label: Text(label, style: const TextStyle(fontSize: 12)),
      visualDensity: VisualDensity.compact,
      onPressed: () => _pushEventTag(tagValue),
    );
  }

  Widget _kpiCard({
    required String title,
    required String value,
    required String sub,
    required Color accent,
    required IconData icon,
  }) {
    return Container(
      padding: const EdgeInsets.all(12),
      decoration: BoxDecoration(
        color: accent.withValues(alpha: isDark ? 0.10 : 0.07),
        borderRadius: BorderRadius.circular(13),
        border: Border.all(
          color: accent.withValues(alpha: isDark ? 0.28 : 0.22),
        ),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(
            children: [
              Icon(icon, size: 14, color: accent),
              const SizedBox(width: 5),
              Expanded(
                child: Text(
                  title,
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w600,
                    color: Theme.of(context)
                        .colorScheme
                        .onSurface
                        .withValues(alpha: 0.7),
                  ),
                ),
              ),
            ],
          ),
          const SizedBox(height: 6),
          SizedBox(
            height: 24,
            child: Align(
              alignment: Alignment.centerLeft,
              child: FittedBox(
                fit: BoxFit.scaleDown,
                alignment: Alignment.centerLeft,
                child: Text(
                  value,
                  maxLines: 1,
                  style: TextStyle(
                    fontSize: 17,
                    fontWeight: FontWeight.w800,
                    color: accent,
                    letterSpacing: -0.3,
                    fontFeatures: const [ui.FontFeature.tabularFigures()],
                  ),
                ),
              ),
            ),
          ),
          const SizedBox(height: 4),
          SizedBox(
            height: 28,
            child: Align(
              alignment: Alignment.topLeft,
              child: Text(
                sub,
                maxLines: 2,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 11,
                  height: 1.25,
                  fontFeatures: const [ui.FontFeature.tabularFigures()],
                  color: Theme.of(context)
                      .colorScheme
                      .onSurface
                      .withValues(alpha: 0.58),
                ),
              ),
            ),
          ),
        ],
      ),
    );
  }

  Widget _legendDot(Color color, String label) {
    return Row(
      mainAxisSize: MainAxisSize.min,
      children: [
        Container(
          width: 8,
          height: 8,
          decoration: BoxDecoration(color: color, shape: BoxShape.circle),
        ),
        const SizedBox(width: 4),
        Text(label, style: const TextStyle(fontSize: 11)),
      ],
    );
  }

  Widget _sectionHeader({
    required IconData icon,
    required Color color,
    required String title,
    required String subtitle,
  }) {
    return Row(
      mainAxisSize: MainAxisSize.min,
      crossAxisAlignment: CrossAxisAlignment.start,
      children: [
        Container(
          padding: const EdgeInsets.all(8),
          decoration: BoxDecoration(
            color: color.withValues(alpha: 0.14),
            borderRadius: BorderRadius.circular(10),
          ),
          child: Icon(icon, size: 19, color: color),
        ),
        const SizedBox(width: 11),
        Flexible(
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              Text(
                title,
                style: const TextStyle(
                  fontSize: 15.5,
                  fontWeight: FontWeight.w700,
                ),
              ),
              const SizedBox(height: 2),
              Text(
                subtitle,
                style: TextStyle(
                  fontSize: 12,
                  color: Theme.of(context)
                      .colorScheme
                      .onSurface
                      .withValues(alpha: 0.58),
                ),
              ),
            ],
          ),
        ),
      ],
    );
  }
}

// -----------------------------------------------------------------------------
// Custom Real-Time Waveform Painter (Up Mbps, Down Mbps, and RTT overlay)
// -----------------------------------------------------------------------------

class _TelemetryWaveformPainter extends CustomPainter {
  final List<double> upSeries;
  final List<double> downSeries;
  final List<double> rttSeries;
  final bool isDark;

  _TelemetryWaveformPainter({
    required this.upSeries,
    required this.downSeries,
    required this.rttSeries,
    required this.isDark,
  });

  @override
  void paint(Canvas canvas, Size size) {
    final gridPaint = Paint()
      ..color = isDark
          ? Colors.white.withValues(alpha: 0.06)
          : Colors.black.withValues(alpha: 0.06)
      ..strokeWidth = 1;

    for (var i = 1; i <= 3; i++) {
      final y = size.height * i / 4;
      canvas.drawLine(Offset(0, y), Offset(size.width, y), gridPaint);
    }

    double maxRate = 10.0;
    for (final v in upSeries) {
      if (v > maxRate) maxRate = v;
    }
    for (final v in downSeries) {
      if (v > maxRate) maxRate = v;
    }
    maxRate *= 1.15;

    double maxRtt = 40.0;
    for (final v in rttSeries) {
      if (v > maxRtt) maxRtt = v;
    }
    maxRtt *= 1.2;

    _drawSeries(
      canvas,
      size,
      downSeries,
      maxRate,
      const Color(0xFF3B82F6),
      fillAlpha: 0.14,
    );
    _drawSeries(
      canvas,
      size,
      upSeries,
      maxRate,
      const Color(0xFF14B8A6),
      fillAlpha: 0.18,
    );
    _drawSeries(
      canvas,
      size,
      rttSeries,
      maxRtt,
      const Color(0xFFF59E0B),
      fillAlpha: 0.0,
      strokeWidth: 1.8,
    );
  }

  void _drawSeries(
    Canvas canvas,
    Size size,
    List<double> values,
    double maxY,
    Color color, {
    double fillAlpha = 0.15,
    double strokeWidth = 2.2,
  }) {
    if (values.length < 2 || maxY <= 0) return;

    final path = Path();
    final fillPath = Path();
    final n = values.length;

    for (var i = 0; i < n; i++) {
      final x = size.width * i / math.max(n - 1, 1);
      final norm = (values[i] / maxY).clamp(0.0, 1.0);
      final y = size.height * (1.0 - norm * 0.92);
      if (i == 0) {
        path.moveTo(x, y);
        fillPath.moveTo(x, size.height);
        fillPath.lineTo(x, y);
      } else {
        path.lineTo(x, y);
        fillPath.lineTo(x, y);
      }
    }

    if (fillAlpha > 0) {
      fillPath.lineTo(size.width, size.height);
      fillPath.close();
      final fillPaint = Paint()
        ..shader = LinearGradient(
          begin: Alignment.topCenter,
          end: Alignment.bottomCenter,
          colors: [
            color.withValues(alpha: fillAlpha),
            color.withValues(alpha: 0.0),
          ],
        ).createShader(Rect.fromLTWH(0, 0, size.width, size.height));
      canvas.drawPath(fillPath, fillPaint);
    }

    final linePaint = Paint()
      ..color = color
      ..style = PaintingStyle.stroke
      ..strokeWidth = strokeWidth
      ..strokeCap = StrokeCap.round
      ..strokeJoin = StrokeJoin.round;
    canvas.drawPath(path, linePaint);
  }

  @override
  bool shouldRepaint(covariant _TelemetryWaveformPainter oldDelegate) => true;
}

// -----------------------------------------------------------------------------
// Custom Wireless Radio Waveform Painter (RSSI/RSRP dBm, PHY Mbps, Jitter ms)
// -----------------------------------------------------------------------------

class _WirelessWaveformPainter extends CustomPainter {
  final List<double> rssiSeries;
  final List<double> phyMbpsSeries;
  final List<double> busyLoadSeries;
  final bool isDark;

  _WirelessWaveformPainter({
    required this.rssiSeries,
    required this.phyMbpsSeries,
    required this.busyLoadSeries,
    required this.isDark,
  });

  @override
  void paint(Canvas canvas, Size size) {
    final gridPaint = Paint()
      ..color = isDark
          ? Colors.white.withValues(alpha: 0.06)
          : Colors.black.withValues(alpha: 0.06)
      ..strokeWidth = 1;

    for (var i = 1; i <= 3; i++) {
      final y = size.height * i / 4;
      canvas.drawLine(Offset(0, y), Offset(size.width, y), gridPaint);
    }

    // Normalize RSSI/RSRP from [-115 dBm .. -35 dBm] -> [0.0 .. 1.0]
    final rssiNorm = rssiSeries
        .map((v) => ((v - (-115.0)) / 80.0).clamp(0.05, 1.0))
        .toList();

    double maxPhy = 100.0;
    for (final v in phyMbpsSeries) {
      if (v > maxPhy) maxPhy = v;
    }
    maxPhy *= 1.15;
    final phyNorm = phyMbpsSeries
        .map((v) => (v / maxPhy).clamp(0.0, 1.0))
        .toList();

    // Busy load is 0..100 %
    final busyNorm = busyLoadSeries
        .map((v) => (v / 100.0).clamp(0.0, 1.0))
        .toList();

    _drawNormalized(canvas, size, phyNorm, const Color(0xFF3B82F6),
        fillAlpha: 0.10, strokeWidth: 1.8);
    _drawNormalized(canvas, size, rssiNorm, const Color(0xFF10B981),
        fillAlpha: 0.18, strokeWidth: 2.2);
    _drawNormalized(canvas, size, busyNorm, const Color(0xFFF59E0B),
        fillAlpha: 0.14, strokeWidth: 2.2);
  }

  void _drawNormalized(
    Canvas canvas,
    Size size,
    List<double> normValues,
    Color color, {
    double fillAlpha = 0.15,
    double strokeWidth = 2.0,
  }) {
    if (normValues.length < 2) return;
    final path = Path();
    final fillPath = Path();
    final n = normValues.length;
    for (var i = 0; i < n; i++) {
      final x = size.width * i / math.max(n - 1, 1);
      final y = size.height * (1.0 - normValues[i] * 0.92);
      if (i == 0) {
        path.moveTo(x, y);
        fillPath.moveTo(x, size.height);
        fillPath.lineTo(x, y);
      } else {
        path.lineTo(x, y);
        fillPath.lineTo(x, y);
      }
    }
    if (fillAlpha > 0) {
      fillPath.lineTo(size.width, size.height);
      fillPath.close();
      final fillPaint = Paint()
        ..shader = LinearGradient(
          begin: Alignment.topCenter,
          end: Alignment.bottomCenter,
          colors: [
            color.withValues(alpha: fillAlpha),
            color.withValues(alpha: 0.0),
          ],
        ).createShader(Rect.fromLTWH(0, 0, size.width, size.height));
      canvas.drawPath(fillPath, fillPaint);
    }
    final linePaint = Paint()
      ..color = color
      ..style = PaintingStyle.stroke
      ..strokeWidth = strokeWidth
      ..strokeCap = StrokeCap.round
      ..strokeJoin = StrokeJoin.round;
    canvas.drawPath(path, linePaint);
  }

  @override
  bool shouldRepaint(covariant _WirelessWaveformPainter oldDelegate) => true;
}
