import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:math';
import '../models/device_model.dart';

class AdbService {
  // Android 5.1 ART requires an extension on the device-side class path.
  static const _remoteServerPath = '/data/local/tmp/audioshare.apk';
  static const _discoveryTimeout = Duration(seconds: 3);
  static const _setupTimeout = Duration(seconds: 8);
  static const _pushTimeout = Duration(seconds: 25);

  String _adbPath = '';
  Process? _launchProcess;
  (String, int)? _forward;
  Socket? _forwardedAudio;
  Socket? _localAudio;

  AdbService() {
    _initAdbPath();
  }

  void _initAdbPath() {
    final sep = Platform.pathSeparator;
    final exeDir = File(Platform.resolvedExecutable).parent.path;

    if (Platform.isWindows) {
      // Windows: copy adb.exe + Win32 DLLs to temp so the daemon persists
      // across restarts (the bundle dir may be read-only when installed).
      final tempDir = '${Directory.systemTemp.path}${sep}ysbing${sep}AudioShare${sep}adb';
      final tempAdb = '$tempDir${sep}adb.exe';
      try {
        Directory(tempDir).createSync(recursive: true);
        for (final name in ['adb.exe', 'AdbWinApi.dll', 'AdbWinUsbApi.dll']) {
          final src = File('$exeDir$sep$name');
          if (src.existsSync()) {
            try { src.copySync('$tempDir$sep$name'); } catch (_) {}
          }
        }
        if (File(tempAdb).existsSync()) {
          _adbPath = tempAdb;
          return;
        }
      } catch (_) {}
      _adbPath = '$exeDir${sep}adb.exe';
      return;
    }

    // macOS / Linux: adb is bundled next to the executable by the build phase.
    _adbPath = '$exeDir${sep}adb';
  }

  Future<ProcessResult> _run(List<String> arguments, Duration timeout) async {
    final process = await Process.start(_adbPath, arguments);
    final (exitCode, stdout, stderr) = await (
      process.exitCode,
      process.stdout.transform(systemEncoding.decoder).join(),
      process.stderr.transform(systemEncoding.decoder).join(),
    ).wait.timeout(timeout, onTimeout: () {
      process.kill();
      throw ProcessException(
        _adbPath, arguments, 'ADB command timed out after ${timeout.inSeconds}s.',
      );
    });
    return ProcessResult(process.pid, exitCode, stdout, stderr);
  }

  Future<String> _exec(List<String> arguments) async {
    try {
      final result = await _run(arguments, _discoveryTimeout);
      final stdout = result.stdout as String;
      final stderr = result.stderr as String;
      if (stdout.isNotEmpty) return stdout;
      if (stderr.isNotEmpty) return stderr;
      return '';
    } catch (_) {
      return '';
    }
  }

  /// Runs adb and throws a [ProcessException] when the process exits non-zero
  /// or fails to launch. Used for operations whose failure must reach the UI
  /// (e.g. pushing the Android server bundle) instead of being silently
  /// swallowed by [_exec].
  Future<String> _execOrThrow(
    List<String> arguments, {
    Duration timeout = _setupTimeout,
  }) async {
    ProcessResult result;
    try {
      result = await _run(arguments, timeout);
    } on ProcessException catch (e, stackTrace) {
      // Keep the OS error (e.g. "Access is denied") instead of replacing it, so
      // an unrelated launch failure is not always reported as a missing bundle.
      // The hint is appended because a package without the bundled adb is the
      // common cause of a failed push (issue #8).
      const hint = 'Make sure the bundled adb executable is present next to the app.';
      Error.throwWithStackTrace(
        ProcessException(
          _adbPath,
          arguments,
          e.message.isEmpty ? hint : '${e.message} $hint',
          e.errorCode,
        ),
        stackTrace,
      );
    }
    if (result.exitCode != 0) {
      final stderr = (result.stderr as String).trim();
      final stdout = (result.stdout as String).trim();
      final detail = stderr.isNotEmpty ? stderr : stdout;
      throw ProcessException(
        _adbPath,
        arguments,
        detail.isNotEmpty ? detail : 'adb exited with code ${result.exitCode}',
        result.exitCode,
      );
    }
    return (result.stdout as String).trim();
  }

  // Cache device properties: they never change while connected.
  final Map<String, DeviceModel> _deviceCache = {};
  final Map<String, String> _reverseSockets = {};

  Future<List<DeviceModel>> devices() async {
    var output = await _exec(['devices']);
    if (!output.contains('\tdevice')) {
      await Future.delayed(const Duration(milliseconds: 800));
      output = await _exec(['devices']);
    }
    final lines = LineSplitter().convert(output);
    final devices = <DeviceModel>[];

    for (int i = 1; i < lines.length; i++) {
      final line = lines[i].trim();
      if (line.isEmpty) continue;
      final parts = line.split(RegExp(r'\s+'));
      if (parts.length >= 2 && parts[1] == 'device') {
        final deviceId = parts[0];
        if (_deviceCache.containsKey(deviceId)) {
          devices.add(_deviceCache[deviceId]!);
          continue;
        }
        // Batch all getprop into one shell invocation with labeled output so
        // parsing is order-independent and robust against ADB daemon messages
        // or stray empty lines that would otherwise shift indices.
        final propsOut = await _exec([
          '-s', deviceId, 'shell',
          'echo "sn:\$(getprop ro.serialno)"; '
          'echo "mo:\$(getprop ro.product.model)"; '
          'echo "mf:\$(getprop ro.product.manufacturer)"; '
          'echo "av:\$(getprop ro.build.version.release)"; '
          'echo "al:\$(getprop ro.build.version.sdk)"',
        ]);
        String tag(String t) {
          for (final raw in LineSplitter().convert(propsOut)) {
            final line = raw.trim();
            if (line.startsWith('$t:')) return line.substring(t.length + 1);
          }
          return '';
        }
        final ipPort = _getIpPort(deviceId);
        final model = DeviceModel(
          deviceId: deviceId,
          usb: ipPort.$1.isEmpty || ipPort.$2.isEmpty,
          serialNumber:   tag('sn'),
          model:          tag('mo'),
          manufacturer:   tag('mf'),
          androidVersion: tag('av'),
          apiLevel:       tag('al'),
          ip: ipPort.$1,
          port: ipPort.$2,
        );
        _deviceCache[deviceId] = model;
        devices.add(model);
      }
    }
    // Evict cache entries for devices no longer present.
    _deviceCache.removeWhere((id, _) => !devices.any((d) => d.deviceId == id));
    return devices;
  }

  (String, String) _getIpPort(String deviceId) {
    final regex = RegExp(r'(\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}):(\d{1,5})');
    final match = regex.firstMatch(deviceId);
    if (match != null) {
      return (match.group(1)!, match.group(2)!);
    }
    return ('', '');
  }

  Future<bool> tryReverse(String deviceId, String socketName, int port) async {
    try {
      await _execOrThrow([
        '-s', deviceId, 'reverse', 'localabstract:$socketName', 'tcp:$port',
      ]);
    } on ProcessException catch (error) {
      // Older adbd can select the wrong transport when creating a reverse tunnel.
      if (!error.message.contains('more than one device/emulator')) rethrow;
      return false;
    }
    final previousSocket = _reverseSockets[deviceId];
    _reverseSockets[deviceId] = socketName;
    if (previousSocket != null && previousSocket != socketName) {
      await _exec(['-s', deviceId, 'reverse', '--remove', 'localabstract:$previousSocket']);
    }
    return true;
  }

  Future<void> pushServer(String deviceId) async {
    final exeDir = File(Platform.resolvedExecutable).parent.path;
    // macOS: server APK lives in Contents/Resources/ to avoid codesign failures.
    // Windows: server is placed next to the exe by CMakeLists.txt.
    final serverPath = Platform.isMacOS
        ? '$exeDir/../Resources/server'
        : '$exeDir${Platform.pathSeparator}server';
    final serverFile = File(serverPath);
    if (!serverFile.existsSync()) {
      // Reached when a release archive was packaged without the bundled
      // server asset (e.g. issue #8). Failing fast surfaces the problem
      // instead of letting the connection silently stall on Connecting.
      throw FileSystemException(
        'AudioShare server bundle not found alongside the executable.',
        serverPath,
      );
    }
    // adb runs as a separate process, so it cannot read a file that only exists
    // in a virtual file system (single-file exe built with Enigma Virtual Box,
    // issue #8). Push a real copy from the temp directory, the same way
    // _initAdbPath() handles adb itself.
    final tempDir = '${Directory.systemTemp.path}${Platform.pathSeparator}'
        'ysbing${Platform.pathSeparator}AudioShare';
    Directory(tempDir).createSync(recursive: true);
    final pushPath = '$tempDir${Platform.pathSeparator}server';
    serverFile.copySync(pushPath);
    await _execOrThrow(
      ['-s', deviceId, 'push', pushPath, _remoteServerPath],
      timeout: _pushTimeout,
    );
  }

  Future<void> launchServer(
    String deviceId,
    String socketName,
    void Function() onExit, {
    int? forwardToPort,
    int? bufferMs,
  }) async {
    stopServer();
    // A stale reverse listener can still own the ordinary socket name on old adbd.
    final serverSocketName = forwardToPort == null
        ? socketName
        : '${socketName}_fwd_${Random.secure().nextInt(1 << 32).toRadixString(16)}';
    final process = await Process.start(_adbPath, [
      '-s', deviceId, 'shell', 'CLASSPATH=$_remoteServerPath', 'app_process',
      '/data/local/tmp',
      'com.ysbing.audioshare.Main',
      'socketName=$serverSocketName',
      'connectCode=$deviceId',
      if (forwardToPort != null) 'listen=true',
      if (_deviceCache[deviceId]?.usb == false) 'wireless=true',
      if (bufferMs != null) 'bufferMs=$bufferMs',
      if (Platform.environment['AUDIOSHARE_DIAGNOSTICS'] == '1')
        'diagnostics=true',
    ]);
    _launchProcess = process;
    final listening = Completer<void>();
    final startupOutput = StringBuffer();
    const decoder = Utf8Decoder(allowMalformed: true);
    void recordStartupOutput(String chunk) {
      if (!listening.isCompleted && startupOutput.length < 1024) {
        startupOutput.write(chunk);
      }
    }
    process.stdout.transform(decoder).transform(const LineSplitter()).listen((line) {
      if (line == 'AUDIOSHARE_LISTENING' && !listening.isCompleted) {
        listening.complete();
      } else if (forwardToPort != null) {
        recordStartupOutput('$line\n');
      }
    });
    process.stderr.transform(decoder).listen(recordStartupOutput);
    unawaited(process.exitCode.then((_) {
      if (!listening.isCompleted) listening.complete();
      if (_launchProcess != process) return;
      _launchProcess = null;
      _closeForward();
      onExit();
    }));

    if (forwardToPort != null) {
      await listening.future.timeout(_setupTimeout);
      if (_launchProcess != process) {
        final detail = startupOutput.toString().trim();
        throw StateError(detail.isEmpty
            ? 'Android playback server exited before opening its socket.'
            : detail);
      }
      await _openForward(process, deviceId, serverSocketName, forwardToPort);
    }
  }

  Future<void> _openForward(
    Process process, String deviceId, String socketName, int localPort,
  ) async {
    final stdout = await _execOrThrow([
      '-s', deviceId, 'forward', 'tcp:0', 'localabstract:$socketName',
    ]);
    final port = int.tryParse(stdout);
    if (port == null || port < 1 || port > 65535) {
      throw FormatException('ADB did not return a valid forwarded port.', stdout);
    }
    if (_launchProcess != process) {
      await _removeForward(deviceId, port);
      throw StateError('Android playback server exited while opening the tunnel.');
    }
    _forward = (deviceId, port);
    final forwarded = await Socket.connect(InternetAddress.loopbackIPv4, port, timeout: _setupTimeout);
    if (_launchProcess != process) {
      forwarded.destroy();
      throw StateError('Android playback server exited while connecting its socket.');
    }
    _forwardedAudio = forwarded;
    final local = await Socket.connect(InternetAddress.loopbackIPv4, localPort, timeout: _setupTimeout);
    if (_launchProcess != process) {
      local.destroy();
      throw StateError('Android playback server exited while connecting the local listener.');
    }
    _localAudio = local;
    local.setOption(SocketOption.tcpNoDelay, true);
    forwarded.setOption(SocketOption.tcpNoDelay, true);
    unawaited(_relay(process, local, forwarded));
  }

  Future<void> _relay(Process process, Socket local, Socket forwarded) async {
    try {
      await Future.any([local.addStream(forwarded), forwarded.addStream(local)]);
    } on IOException {
      // Closing the ADB shell below runs the ordinary audio disconnect path.
    } on StateError {
      // Closing the ADB shell below runs the ordinary audio disconnect path.
    } finally {
      if (_launchProcess == process) process.kill();
    }
  }

  Future<void> _removeForward(String deviceId, int port) async {
    await _exec(['-s', deviceId, 'forward', '--remove', 'tcp:$port']);
  }

  // An accepted ADB stream stays open when its temporary listener is removed.
  void releaseForwardListener() {
    final forward = _forward;
    _forward = null;
    if (forward != null) unawaited(_removeForward(forward.$1, forward.$2));
  }

  void _closeForward() {
    _forwardedAudio?.destroy();
    _localAudio?.destroy();
    _forwardedAudio = null;
    _localAudio = null;
    releaseForwardListener();
  }

  void stopServer() {
    _closeForward();
    if (_launchProcess != null) {
      _launchProcess!.kill(ProcessSignal.sigkill);
      _launchProcess = null;
    }
  }

  void dispose() {
    stopServer();
    // ADB daemon runs from temp dir and intentionally persists between restarts.
    // No kill-server needed.
  }
}
