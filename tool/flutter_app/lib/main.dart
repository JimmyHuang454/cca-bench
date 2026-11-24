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
  final _datasetCtrl = TextEditingController(text: 'field_mobile');
  final _scenarioCtrl = TextEditingController(text: '5g_sa_outdoor');
  final _durationSecCtrl = TextEditingController(text: '60');
  final _maxRateMbpsCtrl = TextEditingController(text: '100');
  final _customNoteCtrl = TextEditingController();

  bool _obscurePassword = true;
  bool _appliedLoadedPrefs = false;
  TraceRustBridge? _bridge;
  String _bridgeInitError = '';
  List<MapEntry<String, String>> _interfaces = [];
  String _selectedBindIp = '';
  String _selectedPresetTag = '5G_SA_outdoor';
  String _lastRadioKpi = '';

  Timer? _pollTimer;
  Timer? _saveDebounce;
  LiveTelemetryModel _telemetry = const LiveTelemetryModel();
  final List<double> _upRateHistory = [];
  final List<double> _downRateHistory = [];
  final List<double> _rttHistory = [];
  final List<double> _baseRttHistory = [];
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
    ]) {
      ctrl.addListener(_schedulePersistFormPrefs);
    }
    _refreshNetworkInterfaces();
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
    _selectedBindIp = p.bindIp;
    _selectedPresetTag = p.presetTag;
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
      ),
    );
  }

  @override
  void dispose() {
    _pollTimer?.cancel();
    _saveDebounce?.cancel();
    _serverCtrl.dispose();
    _passwordCtrl.dispose();
    _datasetCtrl.dispose();
    _scenarioCtrl.dispose();
    _durationSecCtrl.dispose();
    _maxRateMbpsCtrl.dispose();
    _customNoteCtrl.dispose();
    super.dispose();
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

  Future<void> _pollAndroidRadioKpi() async {
    if (!Platform.isAndroid) return;
    try {
      final kpi = await _platformKpiChannel.invokeMethod<String>('getRadioKpi');
      if (kpi != null && kpi.isNotEmpty && kpi != _lastRadioKpi) {
        _lastRadioKpi = kpi;
        _bridge?.pushNote(kpi);
        _appendEventLog('RADIO', kpi);
      }
    } catch (_) {}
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

  void _startCapture() {
    final bridge = _bridge;
    if (bridge == null) return;
    _persistFormNow();

    final durSec = int.tryParse(_durationSecCtrl.text.trim()) ?? 60;
    final maxRate = int.tryParse(_maxRateMbpsCtrl.text.trim()) ?? 100;
    final platformName = Platform.operatingSystem.toUpperCase();
    final initNote =
        '$platformName | preset=$_selectedPresetTag | bind=${_selectedBindIp.isEmpty ? "auto" : _selectedBindIp}';

    setState(() {
      _upRateHistory.clear();
      _downRateHistory.clear();
      _rttHistory.clear();
      _baseRttHistory.clear();
      _eventLogs.clear();
      _selectedTabIndex = 0; // Switch to Live Telemetry tab automatically
    });
    _appendEventLog('START', initNote);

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
              if (_upRateHistory.length > 100) _upRateHistory.removeAt(0);
              if (_downRateHistory.length > 100) _downRateHistory.removeAt(0);
              if (_rttHistory.length > 100) _rttHistory.removeAt(0);
              if (_baseRttHistory.length > 100) _baseRttHistory.removeAt(0);
            }
          });
        }
        if (snap.finished) {
          _pollTimer?.cancel();
          if (snap.savedServerPath.isNotEmpty) {
            _appendEventLog('SAVED', snap.savedServerPath);
          } else if (snap.error.isNotEmpty) {
            _appendEventLog('ERROR', snap.error);
          }
        }
      });
    }
  }

  void _stopCapture() {
    _bridge?.stopCapture();
    _appendEventLog(
      'STOP',
      i18n.t('用户提前终止采集并请求服务端合成', 'User requested early stop & synthesis'),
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
    final hasNewResult = _telemetry.savedServerPath.isNotEmpty;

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
    final hasNewResult = _telemetry.savedServerPath.isNotEmpty;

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
    return AnimatedSwitcher(
      duration: const Duration(milliseconds: 180),
      child: SingleChildScrollView(
        key: ValueKey(_selectedTabIndex),
        padding: const EdgeInsets.all(20),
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
    final statusColor = isRunning
        ? const Color(0xFF10B981)
        : (_telemetry.error.isNotEmpty
            ? const Color(0xFFEF4444)
            : scheme.primary);

    final statusLabel = isRunning
        ? i18n.t('脉冲探测采集中', 'PROBING LIVE')
        : (_telemetry.savedServerPath.isNotEmpty
            ? i18n.t('已落盘 Server', 'SAVED TO SERVER')
            : i18n.t('就绪', 'READY'));

    return Padding(
      padding: const EdgeInsets.symmetric(horizontal: 20, vertical: 12),
      child: Wrap(
        alignment: WrapAlignment.spaceBetween,
        crossAxisAlignment: WrapCrossAlignment.center,
        spacing: 12,
        runSpacing: 10,
        children: [
          Row(
            mainAxisSize: MainAxisSize.min,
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
              Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  Row(
                    children: [
                      Text(
                        i18n.t('链路轨迹工作台', 'Trace Studio'),
                        style: const TextStyle(
                          fontSize: 17.5,
                          fontWeight: FontWeight.w800,
                          letterSpacing: -0.3,
                        ),
                      ),
                      const SizedBox(width: 10),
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
                    'Server: ${_serverCtrl.text.trim()}  •  datasets/lines_v2/${_datasetCtrl.text.trim()}/${_scenarioCtrl.text.trim()}.csv',
                    style: TextStyle(
                      fontSize: 11.5,
                      fontFamily: 'monospace',
                      color: scheme.onSurface.withValues(alpha: 0.6),
                    ),
                  ),
                ],
              ),
            ],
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

  Widget _buildTab0LiveTelemetry(double progress) {
    final scheme = Theme.of(context).colorScheme;
    final upPktsMs = _telemetry.upRateMbps / 12.0;
    final downPktsMs = _telemetry.downRateMbps / 12.0;
    final qdelayEst = math.max(0.0, _telemetry.rttMs - _telemetry.baseRttMs);
    final phaseInCycle = _telemetry.elapsedMs % 2000;
    final inDrainSlot = _telemetry.running && phaseInCycle >= 1850;

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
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
                Row(
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    Icon(Icons.folder_special_rounded,
                        size: 18, color: scheme.primary),
                    const SizedBox(width: 8),
                    Text(
                      '${_datasetCtrl.text.trim()} / ${_scenarioCtrl.text.trim()}.csv',
                      style: const TextStyle(
                        fontWeight: FontWeight.w700,
                        fontSize: 13.5,
                      ),
                    ),
                    const SizedBox(width: 10),
                    Container(
                      padding: const EdgeInsets.symmetric(
                          horizontal: 8, vertical: 2),
                      decoration: BoxDecoration(
                        color: scheme.surfaceContainerHighest
                            .withValues(alpha: 0.6),
                        borderRadius: BorderRadius.circular(6),
                      ),
                      child: Text(
                        '${_durationSecCtrl.text.trim()}s • Max ${_maxRateMbpsCtrl.text.trim()} Mbps',
                        style: const TextStyle(fontSize: 11.5),
                      ),
                    ),
                  ],
                ),
                Row(
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    TextButton.icon(
                      onPressed: () => setState(() => _selectedTabIndex = 2),
                      icon: const Icon(Icons.settings_outlined, size: 17),
                      label: Text(i18n.t('前往设置', 'Open Settings')),
                    ),
                    if (_telemetry.savedServerPath.isNotEmpty)
                      FilledButton.tonalIcon(
                        onPressed: () => setState(() => _selectedTabIndex = 1),
                        icon: const Icon(Icons.table_view_rounded, size: 16),
                        label: Text(i18n.t('查看已落盘 CSV', 'View Saved CSV')),
                      ),
                  ],
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 14),

        // Main Telemetry Card
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: [
                Row(
                  mainAxisAlignment: MainAxisAlignment.spaceBetween,
                  children: [
                    Expanded(
                      child: _sectionHeader(
                        icon: Icons.insights_rounded,
                        color: const Color(0xFF8B5CF6),
                        title: i18n.t(
                          '实时双工脉冲探测遥测台',
                          'Live Duplex Pulsed-Saturation Telemetry',
                        ),
                        subtitle: i18n.t(
                          '1850ms 闭环饱和测容量与队列  +  150ms 微排空槽锚定无拥塞基础延迟',
                          '1850ms closed-loop saturation  +  150ms micro-drain slot for base delay',
                        ),
                      ),
                    ),
                    Container(
                      padding: const EdgeInsets.symmetric(
                          horizontal: 10, vertical: 6),
                      decoration: BoxDecoration(
                        color: inDrainSlot
                            ? const Color(0xFFF59E0B).withValues(alpha: 0.16)
                            : scheme.primary.withValues(alpha: 0.12),
                        borderRadius: BorderRadius.circular(10),
                      ),
                      child: Text(
                        _telemetry.running
                            ? (inDrainSlot
                                ? i18n.t('排空测延迟槽 (150ms)', 'DRAIN SLOT (150ms)')
                                : i18n.t(
                                    '饱和探测期 (1850ms)', 'SATURATION (1850ms)'))
                            : '${(_telemetry.elapsedMs / 1000.0).toStringAsFixed(1)}s / ${(_telemetry.durationMs / 1000.0).toStringAsFixed(0)}s',
                        style: TextStyle(
                          fontSize: 12,
                          fontWeight: FontWeight.w700,
                          color: inDrainSlot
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

                // 4 KPI Cards
                LayoutBuilder(
                  builder: (context, box) {
                    final narrow = box.maxWidth < 540;
                    final cards = [
                      _kpiCard(
                        title: i18n.t('上行容量 (up_cap)', 'Uplink Capacity'),
                        value:
                            '${_telemetry.upRateMbps.toStringAsFixed(1)} Mbps',
                        sub:
                            '${upPktsMs.toStringAsFixed(2)} ${i18n.t("包/ms", "pkts/ms")} • ${_telemetry.upPkts} pkts',
                        accent: const Color(0xFF14B8A6),
                        icon: Icons.north_east_rounded,
                      ),
                      _kpiCard(
                        title: i18n.t('下行容量 (down_cap)', 'Downlink Capacity'),
                        value:
                            '${_telemetry.downRateMbps.toStringAsFixed(1)} Mbps',
                        sub:
                            '${downPktsMs.toStringAsFixed(2)} ${i18n.t("包/ms", "pkts/ms")} • ${_telemetry.downPkts} pkts',
                        accent: const Color(0xFF3B82F6),
                        icon: Icons.south_west_rounded,
                      ),
                      _kpiCard(
                        title: i18n.t('实时 RTT / 排队', 'Live RTT / Queueing'),
                        value: '${_telemetry.rttMs.toStringAsFixed(1)} ms',
                        sub:
                            '${i18n.t("排队增量", "Queueing")} +${qdelayEst.toStringAsFixed(1)} ms',
                        accent: const Color(0xFFF59E0B),
                        icon: Icons.timelapse_rounded,
                      ),
                      _kpiCard(
                        title: i18n.t('空载基础 RTT', 'Unloaded Base RTT'),
                        value: '${_telemetry.baseRttMs.toStringAsFixed(1)} ms',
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

                // Waveform Chart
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
                            i18n.t(
                              '实时吞吐与 RTT 波形 (最近 10 秒)',
                              'Real-time Throughput & RTT Waveform (Last 10s)',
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
                            children: [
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
                          painter: _TelemetryWaveformPainter(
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
                  ],
                ),
                const SizedBox(height: 18),

                // Primary Start / Stop Action Buttons
                Row(
                  children: [
                    Expanded(
                      flex: 3,
                      child: SizedBox(
                        height: 48,
                        child: FilledButton.icon(
                          onPressed: _telemetry.running ? null : _startCapture,
                          style: FilledButton.styleFrom(
                            backgroundColor: const Color(0xFF0D9488),
                            foregroundColor: Colors.white,
                            shape: RoundedRectangleBorder(
                              borderRadius: BorderRadius.circular(12),
                            ),
                          ),
                          icon: const Icon(Icons.play_arrow_rounded, size: 22),
                          label: Text(
                            i18n.t(
                              '开始采集并自动保存到 Server',
                              'Start Capture & Auto-Save to Server',
                            ),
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
                          onPressed: _telemetry.running ? _stopCapture : null,
                          style: OutlinedButton.styleFrom(
                            shape: RoundedRectangleBorder(
                              borderRadius: BorderRadius.circular(12),
                            ),
                          ),
                          icon: const Icon(Icons.stop_circle_outlined, size: 20),
                          label: Text(
                            i18n.t('提前结束并合成', 'Stop & Synthesize'),
                            style: const TextStyle(fontWeight: FontWeight.w600),
                          ),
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
        'tag': '5G_SA_outdoor',
        'dataset': 'field_mobile',
        'icon': Icons.cell_tower_rounded,
        'zh': '5G 室外移动',
        'en': '5G Outdoor',
        'desc_zh': '室外步行/驾车，捕捉 5G TDD 时隙突发与多普勒抖动',
        'desc_en': 'Outdoor walking/driving, captures 5G TDD bursts & jitter',
      },
      {
        'tag': '5G_subway_handover',
        'dataset': 'field_mobile',
        'icon': Icons.directions_subway_rounded,
        'zh': '地铁/高铁切换',
        'en': 'Subway Handover',
        'desc_zh': '频繁基站切换 (PCI 跳变)、RLC Hold 缓存突发释放与延迟阶跃',
        'desc_en': 'Frequent cell handovers, RLC hold-and-release & RTT jumps',
      },
      {
        'tag': 'elevator_outage',
        'dataset': 'field_mobile',
        'icon': Icons.sensors_off_rounded,
        'zh': '进出电梯断流',
        'en': 'Elevator Outage',
        'desc_zh': '进出电梯/地下车库，捕捉硬断流 (queue=0) 与 5G->4G 回落',
        'desc_en': 'Elevator/garage coverage hole, hard outage & 4G fallback',
      },
      {
        'tag': 'WiFi6_cafe_congested',
        'dataset': 'field_wifi',
        'icon': Icons.wifi_rounded,
        'zh': '拥挤公共 Wi-Fi',
        'en': 'Congested Wi-Fi',
        'desc_zh': 'CSMA/CA 空口退避引起的 10-30ms 抖动与反向 ACK 压缩',
        'desc_en': 'CSMA/CA contention jitter & reverse ACK compression',
      },
      {
        'tag': 'Wired_Ethernet_1GbE',
        'dataset': 'field_wired',
        'icon': Icons.settings_ethernet_rounded,
        'zh': 'PC/Mac 千兆有线',
        'en': 'Desktop Wired',
        'desc_zh': '校园网/家庭光猫/企业有线网，实测光猫真实队列深度与跨流挤压',
        'desc_en': 'Desktop Ethernet, measures ONU/router buffer & cross-traffic',
      },
      {
        'tag': 'TypeC_USB_Ethernet',
        'dataset': 'field_wired',
        'icon': Icons.usb_rounded,
        'zh': '手机 Type-C 有线',
        'en': 'USB-C Ethernet',
        'desc_zh': '手机外接 Type-C 转 RJ45 千兆网口实地便携采集有线接入网',
        'desc_en': 'Mobile phone with USB-C RJ45 adapter for portable wired tests',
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
                Row(
                  mainAxisAlignment: MainAxisAlignment.spaceBetween,
                  children: [
                    Expanded(
                      child: _sectionHeader(
                        icon: Icons.router_rounded,
                        color: const Color(0xFF14B8A6),
                        title: i18n.t(
                            '物理网卡绑定 (NIC Binding)', 'Physical NIC Binding'),
                        subtitle: i18n.t(
                          '在多网卡并存时强制指定走有线网口、Wi-Fi 或 5G 蜂窝网卡',
                          'Pin UDP probe sockets to a specific Ethernet, Wi-Fi, or Cellular NIC',
                        ),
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
                Row(
                  children: [
                    Expanded(
                      child: TextField(
                        controller: _datasetCtrl,
                        enabled: !_telemetry.running,
                        decoration: InputDecoration(
                          labelText: i18n.t('数据集子目录', 'Dataset Folder'),
                          helperText: 'datasets/lines_v2/<dir>',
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
                          helperText: '<name>.csv',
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
                          helperText: i18n.t('限制峰值探测速率以防蜂窝流量超标',
                              'Caps probe rate to prevent cellular data overuse'),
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
    final hasCsv = _telemetry.csvPreview.trim().isNotEmpty;
    const sampleCsv =
        'time,up_cap,down_cap,up_delay,down_delay,up_queue,down_queue,comment\n'
        '0,2,8,20,12,400,800,5G_SA_outdoor PCI=301\n'
        '1,2,8,20,,,,1ms: first 2 pkts @ 20ms\n'
        '1,1,,30,,,,1ms: 3rd pkt HARQ retx @ 30ms\n'
        '1,1,,-1,,,,1ms: 4th pkt wireless channel drop (delay=-1)\n'
        '2,3,8,,,,,2ms: empty delay continues 30ms\n'
        '500,0,,,,,,soft handover 80ms: RLC hold (queue=400)\n'
        '580,16,,,,,,RLC burst release 16 pkts in 1ms\n'
        '581,3,,,,,,back to steady 3 pkts/ms\n'
        '1200,0,0,-1,-1,0,0,elevator hard outage: queue=0 flushes buffer\n'
        '1400,2,6,24,15,250,600,reconnect on 4G LTE PCI=104\n'
        '2000,0,0,,,,,end';
    final activeCsv = hasCsv ? _telemetry.csvPreview : sampleCsv;

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        Card(
          child: Padding(
            padding: const EdgeInsets.all(20),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  mainAxisAlignment: MainAxisAlignment.spaceBetween,
                  children: [
                    Expanded(
                      child: _sectionHeader(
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
                if (_telemetry.savedServerPath.isNotEmpty)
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
                            '${i18n.t("已自动保存至服务端", "Auto-saved on Server")}: ${_telemetry.savedServerPath}',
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
                SegmentedButton<LangPref>(
                  segments: [
                    ButtonSegment(
                      value: LangPref.system,
                      icon: const Icon(Icons.settings_suggest_rounded, size: 18),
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
                const SizedBox(height: 18),
                Text(
                  i18n.t('主题模式 (Theme Mode)', 'Theme Mode'),
                  style: const TextStyle(
                      fontSize: 13, fontWeight: FontWeight.w600),
                ),
                const SizedBox(height: 8),
                SegmentedButton<ThemeMode>(
                  segments: [
                    ButtonSegment(
                      value: ThemeMode.system,
                      icon: const Icon(Icons.brightness_auto_rounded, size: 18),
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
                  onSelectionChanged: (set) => widget.onSetThemeMode(set.first),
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
          Text(
            value,
            style: TextStyle(
              fontSize: 18,
              fontWeight: FontWeight.w800,
              color: accent,
              letterSpacing: -0.3,
            ),
          ),
          const SizedBox(height: 3),
          Text(
            sub,
            overflow: TextOverflow.ellipsis,
            style: TextStyle(
              fontSize: 11,
              color: Theme.of(context)
                  .colorScheme
                  .onSurface
                  .withValues(alpha: 0.55),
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
        Expanded(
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
