import 'dart:async';
import 'dart:io';

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_localizations/flutter_localizations.dart';

import 'data_source.dart';
import 'l10n/app_localizations_extensions.dart';
import 'l10n/generated/app_localizations.dart';
import 'utils/prefs.dart';

const _supportedLocales = [Locale('en'), Locale('zh')];
const _languagePreferenceKey = 'locale';

void main() {
  Prefs.load();
  runZonedGuarded(
    () => runApp(const AudioShareApp()),
    (error, stack) {
      debugPrint('Uncaught error: $error\n$stack');
    },
  );
  FlutterError.onError = (details) {
    FlutterError.presentError(details);
  };
}

class AudioShareApp extends StatefulWidget {
  const AudioShareApp({super.key});

  @override
  State<AudioShareApp> createState() => _AudioShareAppState();
}

class _AudioShareAppState extends State<AudioShareApp> {
  Locale? _locale;

  @override
  void initState() {
    super.initState();
    final savedLanguage = Prefs.getString(_languagePreferenceKey);
    if (_supportedLocales.any((locale) => locale.languageCode == savedLanguage)) {
      _locale = Locale(savedLanguage);
    }
  }

  void _setLocale(Locale locale) {
    Prefs.setString(_languagePreferenceKey, locale.languageCode);
    setState(() => _locale = locale);
  }

  Locale _resolveLocale(Locale? deviceLocale, Iterable<Locale> supportedLocales) {
    final languageCode = deviceLocale?.languageCode;
    return supportedLocales.firstWhere(
      (locale) => locale.languageCode == languageCode,
      orElse: () => const Locale('en'),
    );
  }

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'AudioShare',
      debugShowCheckedModeBanner: false,
      locale: _locale,
      supportedLocales: _supportedLocales,
      localizationsDelegates: const [
        AppLocalizations.delegate,
        GlobalMaterialLocalizations.delegate,
        GlobalWidgetsLocalizations.delegate,
        GlobalCupertinoLocalizations.delegate,
      ],
      localeResolutionCallback: _resolveLocale,
      home: AudioShareHomePage(onLocaleChanged: _setLocale),
    );
  }
}

class AudioShareHomePage extends StatefulWidget {
  const AudioShareHomePage({super.key, required this.onLocaleChanged});

  final ValueChanged<Locale> onLocaleChanged;

  @override
  State<AudioShareHomePage> createState() => _AudioShareHomePageState();
}

class _AudioShareHomePageState extends State<AudioShareHomePage>
    with WidgetsBindingObserver {
  late final DataSource _dataSource;
  bool _dataSourceDisposed = false;
  bool _showingError = false;
  static const _startupChannel = MethodChannel('audioshare/startup');
  bool _launchAtLogin = false;
  bool _changingStartup = true;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    _dataSource = DataSource();
    _dataSource.addListener(_onDataSourceChanged);
    if (Platform.isWindows) unawaited(_loadStartup());
  }

  Future<void> _loadStartup() async {
    try {
      _launchAtLogin = await _startupChannel.invokeMethod<bool>('isEnabled') ?? false;
    } on PlatformException {
      // A change can be retried from the checkbox if the registry is unavailable.
    } on MissingPluginException {
      return;
    } finally {
      if (mounted) setState(() => _changingStartup = false);
    }
  }

  Future<void> _setStartup(bool enabled) async {
    setState(() => _changingStartup = true);
    try {
      await _startupChannel.invokeMethod<void>('setEnabled', enabled);
      _launchAtLogin = enabled;
    } on PlatformException {
      if (mounted) _showStartupError();
    } on MissingPluginException {
      if (mounted) _showStartupError();
    } finally {
      if (mounted) setState(() => _changingStartup = false);
    }
  }

  void _showStartupError() {
    ScaffoldMessenger.of(context).showSnackBar(
      SnackBar(content: Text(AppLocalizations.of(context).startupChangeFailed)),
    );
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state == AppLifecycleState.detached) _cleanupDataSource();
  }

  void _cleanupDataSource() {
    if (_dataSourceDisposed) return;
    _dataSourceDisposed = true;
    _dataSource.removeListener(_onDataSourceChanged);
    _dataSource.dispose();
  }

  void _onDataSourceChanged() {
    if (!mounted) return;
    setState(() {});
    WidgetsBinding.instance.addPostFrameCallback((_) => _showPendingError());
  }

  String _errorDescription(AppLocalizations l10n, UiError error) {
    final description = switch (error.type) {
      UiErrorType.recordingPermissionRequired => l10n.recordingPermissionDescription,
      UiErrorType.captureInitializationFailed => l10n.captureInitializationFailed,
      UiErrorType.captureStopped => l10n.captureStopped,
      UiErrorType.captureStartFailed => l10n.captureStartFailed,
      UiErrorType.listenerStartFailed => l10n.listenerStartFailed,
      UiErrorType.noAvailablePort => l10n.noAvailablePort,
      UiErrorType.connectAndroidDeviceFailed => l10n.connectAndroidDeviceFailed,
      UiErrorType.connectDeviceFailed => l10n.connectDeviceFailed,
    };
    if (error.nativeError case final nativeError?) {
      final nativeDetails =
          '${l10n.nativeErrorDescription(nativeError.code)}\n\n${l10n.nativeErrorDetailsFormatted(nativeError.code)}';
      if (error.type == UiErrorType.recordingPermissionRequired) {
        return '$description\n\n$nativeDetails';
      }
      return nativeDetails;
    }
    if (error.exception case final exception?) {
      return '$description\n\n${l10n.exceptionDetails(exception.toString())}';
    }
    return description;
  }

  Future<void> _openScreenRecordingSettings() async {
    if (!Platform.isMacOS) return;
    const screenRecordingSettings =
        'x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture';
    const privacySettings =
        'x-apple.systempreferences:com.apple.preference.security';
    final result =
        await Process.run('/usr/bin/open', [screenRecordingSettings]);
    if (result.exitCode != 0) {
      await Process.run('/usr/bin/open', [privacySettings]);
    }
  }

  Future<void> _showPendingError() async {
    if (!mounted || _showingError) return;
    _showingError = true;
    try {
      while (mounted) {
        final error = _dataSource.takePendingError();
        if (error == null) break;
        if (!mounted) break;
        final l10n = AppLocalizations.of(context);
        await showDialog<void>(
          context: context,
          builder: (context) => AlertDialog(
            title: Text(error.type == UiErrorType.recordingPermissionRequired
                ? l10n.recordingPermissionTitle
                : l10n.connectionFailedTitle),
            content: SelectableText(_errorDescription(l10n, error)),
            actions: [
              if (error.type == UiErrorType.recordingPermissionRequired)
                TextButton(
                  onPressed: () {
                    Navigator.of(context).pop();
                    unawaited(_openScreenRecordingSettings());
                  },
                  child: Text(l10n.openSystemSettings),
                ),
              TextButton(
                onPressed: () => Navigator.of(context).pop(),
                child: Text(l10n.ok),
              ),
            ],
          ),
        );
      }
    } finally {
      _showingError = false;
    }
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    _cleanupDataSource();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final l10n = AppLocalizations.of(context);
    final bufferMs = _dataSource.playbackBufferMs;
    return Scaffold(
      appBar: AppBar(
        title: Text(l10n.appTitle),
        actions: [
          PopupMenuButton<Locale>(
            tooltip: l10n.language,
            icon: const Icon(Icons.language),
            onSelected: widget.onLocaleChanged,
            itemBuilder: (context) => [
              PopupMenuItem(value: const Locale('en'), child: Text(l10n.languageEnglish)),
              PopupMenuItem(value: const Locale('zh'), child: Text(l10n.languageChinese)),
            ],
          ),
        ],
      ),
      body: SizedBox(
        width: double.infinity,
        child: Column(children: [
          Expanded(child: _buildContent(l10n)),
          ListTile(
            dense: true,
            title: Text(l10n.playbackBuffer),
            trailing: Text(bufferMs == null ? l10n.bufferRecommended : l10n.bufferDuration(bufferMs)),
            onTap: _editPlaybackBuffer,
          ),
          _buildCheckBox(
            l10n.autoConnectLastDevice,
            _dataSource.lastCheck,
            (value) => _dataSource.lastCheck = value ?? false,
          ),
          if (Platform.isWindows)
            _buildCheckBox(
              l10n.launchAtLogin,
              _launchAtLogin,
              _changingStartup ? null : (value) => _setStartup(value ?? false),
            ),
        ]),
      ),
    );
  }

  Future<void> _editPlaybackBuffer() async {
    final form = GlobalKey<FormState>();
    var input = _dataSource.playbackBufferMs?.toString() ?? '';
    final result = await showDialog<int>(
      context: context,
      builder: (dialogContext) {
        final l10n = AppLocalizations.of(dialogContext);
        void save() {
          if (form.currentState!.validate()) {
            Navigator.pop(dialogContext, DataSource.parseBufferMs(input));
          }
        }

        return AlertDialog(
          scrollable: true,
          title: Text(l10n.playbackBuffer),
          content: Form(
            key: form,
            child: Column(
              mainAxisSize: MainAxisSize.min,
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                TextFormField(
                  autofocus: true,
                  initialValue: input,
                  decoration: InputDecoration(
                    labelText: l10n.bufferDurationInput,
                    hintText: '${DataSource.minBufferMs}–${DataSource.maxBufferMs}',
                    errorMaxLines: 2,
                  ),
                  keyboardType: TextInputType.number,
                  onChanged: (value) => input = value,
                  onEditingComplete: () {},
                  onFieldSubmitted: (_) => save(),
                  validator: (value) => DataSource.parseBufferMs(value ?? '') == null
                      ? l10n.bufferDurationRange(DataSource.minBufferMs, DataSource.maxBufferMs)
                      : null,
                ),
                const SizedBox(height: 12),
                Text(l10n.smallerBufferHint),
                const SizedBox(height: 6),
                Text(l10n.largerBufferHint),
                const SizedBox(height: 12),
                Text(l10n.bufferDurationHint),
              ],
            ),
          ),
          actions: [
            TextButton(onPressed: () => Navigator.pop(dialogContext, 0), child: Text(l10n.bufferRecommended)),
            TextButton(
              onPressed: () => Navigator.pop(dialogContext),
              child: Text(MaterialLocalizations.of(dialogContext).cancelButtonLabel),
            ),
            FilledButton(onPressed: save, child: Text(l10n.ok)),
          ],
        );
      },
    );
    if (!mounted || result == null) return;
    _dataSource.playbackBufferMs = result == 0 ? null : result;
  }

  Widget _buildContent(AppLocalizations l10n) {
    switch (_dataSource.deviceState) {
      case 0:
        return const Center(child: CircularProgressIndicator());
      case 1:
        return Center(child: Text(l10n.noDevices));
      case 2:
        return ListView.separated(
          itemCount: _dataSource.devices.length,
          separatorBuilder: (_, __) => const Divider(height: 1),
          itemBuilder: (context, index) {
            final device = _dataSource.devices[index];
            final connectState = _dataSource.getConnectState(device.deviceId);
            final connectEnable = _dataSource.getConnectEnable(device.deviceId);
            final apiLevel = int.tryParse(device.apiLevel) ?? 0;
            final connectionLabel = switch (connectState) {
              0 => l10n.connect,
              1 => l10n.connecting,
              2 => l10n.disconnect,
              _ => l10n.connect,
            };
            return Padding(
              padding: const EdgeInsets.symmetric(vertical: 10),
              child: Row(children: [
                Padding(
                  padding: const EdgeInsets.only(left: 10),
                  child: Icon(device.usb ? Icons.usb : Icons.wifi, size: 24),
                ),
                Expanded(
                  child: Padding(
                    padding: const EdgeInsets.symmetric(horizontal: 10),
                    child: Column(
                      mainAxisAlignment: MainAxisAlignment.center,
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: [
                        Text('${device.manufacturer} ${device.model}', style: const TextStyle(fontSize: 14), overflow: TextOverflow.ellipsis),
                        const SizedBox(height: 6),
                        Text(
                          l10n.deviceAndroidVersionFormatted(device.androidVersion, apiLevel),
                          style: const TextStyle(fontSize: 12),
                          overflow: TextOverflow.ellipsis,
                        ),
                        if (!device.usb)
                          Text('${device.ip}:${device.port}', style: const TextStyle(fontSize: 12)),
                      ],
                    ),
                  ),
                ),
                if (connectState == 2) Padding(
                  padding: const EdgeInsets.only(right: 10),
                  child: OutlinedButton(
                    onPressed: connectEnable
                        ? () => _dataSource.connectDevice(device.deviceId, userInitiated: true)
                        : null,
                    child: Text(l10n.reconnectDevice),
                  ),
                ),
                Padding(
                  padding: const EdgeInsets.only(right: 10),
                  child: ElevatedButton(
                    onPressed: connectEnable
                        ? () {
                            if (connectState == 0) {
                              _dataSource.connectDevice(device.deviceId, userInitiated: true);
                            } else if (connectState == 2) {
                              _dataSource.disconnectDevice(device.deviceId);
                            }
                          }
                        : null,
                    child: Text(connectionLabel),
                  ),
                ),
              ]),
            );
          },
        );
      default:
        return const SizedBox.shrink();
    }
  }

  Widget _buildCheckBox(String label, bool checked, ValueChanged<bool?>? onChanged) {
    return Padding(
      padding: const EdgeInsets.only(left: 10, bottom: 10),
      child: Row(children: [
        Checkbox(value: checked, onChanged: onChanged),
        Expanded(child: Text(label)),
      ]),
    );
  }
}
