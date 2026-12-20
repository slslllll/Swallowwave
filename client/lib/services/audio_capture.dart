import 'dart:convert';
import 'dart:ffi';
import 'dart:io';

// Connect callback: void (*)(const char* connectCode)
typedef ConnectCallbackNative = Void Function(Pointer<Int8> connectCode);
typedef ConnectCallbackDart = void Function(Pointer<Int8> connectCode);

typedef AudioCaptureInitializeNative = Int32 Function();
typedef AudioCaptureInitializeDart = int Function();

typedef AudioCaptureListenNative = Int32 Function(
    Int32 port, Pointer<NativeFunction<ConnectCallbackNative>> callback);
typedef AudioCaptureListenDart = int Function(
    int port, Pointer<NativeFunction<ConnectCallbackNative>> callback);

typedef AudioCaptureStartNative = Int32 Function();
typedef AudioCaptureStartDart = int Function();

typedef AudioCaptureStopNative = Void Function();
typedef AudioCaptureStopDart = void Function();

typedef AudioCaptureCleanupNative = Void Function();
typedef AudioCaptureCleanupDart = void Function();

typedef AudioCaptureBoolNative = Int32 Function();
typedef AudioCaptureBoolDart = int Function();

typedef AudioCaptureGetErrorMessageNative = Pointer<Int8> Function();
typedef AudioCaptureGetErrorMessageDart = Pointer<Int8> Function();

class AudioCaptureError {
  const AudioCaptureError(this.code, this.message);

  final int code;
  final String message;
}

class AudioCaptureService {
  DynamicLibrary? _lib;
  AudioCaptureInitializeDart? _initialize;
  AudioCaptureListenDart? _listen;
  AudioCaptureStartDart? _start;
  AudioCaptureStopDart? _stop;
  AudioCaptureCleanupDart? _cleanup;
  AudioCaptureBoolDart? _hasPermission;
  AudioCaptureBoolDart? _requestPermission;
  AudioCaptureBoolDart? _getLastErrorCode;
  AudioCaptureGetErrorMessageDart? _getLastErrorMessage;
  AudioCaptureCleanupDart? _clearLastError;

  bool _initialized = false;
  String? _libraryLoadError;
  bool _listening = false;

  NativeCallable<ConnectCallbackNative>? _connectCallback;

  AudioCaptureService() {
    _loadLibrary();
  }

  void _loadLibrary() {
    try {
      final exeDir = File(Platform.resolvedExecutable).parent.path;
      final libName =
          Platform.isMacOS ? 'audio_capture.dylib' : 'audio_capture.dll';
      final dllPath = '$exeDir${Platform.pathSeparator}$libName';
      _lib = DynamicLibrary.open(dllPath);
      _initialize = _lib!.lookupFunction<AudioCaptureInitializeNative,
          AudioCaptureInitializeDart>('AudioCapture_Initialize');
      _listen = _lib!
          .lookupFunction<AudioCaptureListenNative, AudioCaptureListenDart>(
              'AudioCapture_Listen');
      _start = _lib!
          .lookupFunction<AudioCaptureStartNative, AudioCaptureStartDart>(
              'AudioCapture_Start');
      _stop = _lib!
          .lookupFunction<AudioCaptureStopNative, AudioCaptureStopDart>(
              'AudioCapture_Stop');
      _cleanup = _lib!
          .lookupFunction<AudioCaptureCleanupNative, AudioCaptureCleanupDart>(
              'AudioCapture_Cleanup');
      if (Platform.isMacOS) {
        _hasPermission = _lib!
            .lookupFunction<AudioCaptureBoolNative, AudioCaptureBoolDart>(
                'AudioCapture_HasPermission');
        _requestPermission = _lib!
            .lookupFunction<AudioCaptureBoolNative, AudioCaptureBoolDart>(
                'AudioCapture_RequestPermission');
        _getLastErrorCode = _lib!
            .lookupFunction<AudioCaptureBoolNative, AudioCaptureBoolDart>(
                'AudioCapture_GetLastErrorCode');
        _getLastErrorMessage = _lib!.lookupFunction<
            AudioCaptureGetErrorMessageNative, AudioCaptureGetErrorMessageDart>(
          'AudioCapture_GetLastErrorMessage',
        );
        _clearLastError = _lib!
            .lookupFunction<AudioCaptureCleanupNative, AudioCaptureCleanupDart>(
                'AudioCapture_ClearLastError');
      }
    } catch (error) {
      _libraryLoadError = error.toString();
    }
  }

  bool get hasScreenCapturePermission {
    if (!Platform.isMacOS) return true;
    return _hasPermission?.call() != 0;
  }

  bool requestScreenCapturePermission() {
    if (!Platform.isMacOS) return true;
    return _requestPermission?.call() != 0;
  }

  /// Initialize system audio capture (WASAPI on Windows, ScreenCaptureKit on macOS).
  bool initialize() {
    if (_initialized) return true;
    if (_initialize == null) return false;
    _initialized = _initialize!() != 0;
    return _initialized;
  }

  /// Start listening for Android connection on given port.
  /// [onConnect] is called with the device connectCode when Android connects.
  bool listenOnPort(int port, void Function(String connectCode) onConnect) {
    if (!_initialized || _listen == null) return false;
    final previousCallback = _connectCallback;
    late final NativeCallable<ConnectCallbackNative> callback;
    callback = NativeCallable<ConnectCallbackNative>.listener((Pointer<Int8> connectCodePtr) {
      if (!_listening || !identical(_connectCallback, callback)) return;
      final bytes = <int>[];
      for (var i = 0; i < 256; i++) {
        final byte = (connectCodePtr + i).value;
        if (byte == 0) break;
        bytes.add(byte & 0xff);
      }
      onConnect(utf8.decode(bytes, allowMalformed: true));
    });
    _listening = false;
    if (_listen!(port, callback.nativeFunction) == 0) {
      callback.close();
      return false;
    }
    _connectCallback = callback;
    _listening = true;
    previousCallback?.close();
    return true;
  }

  /// Start audio capture stream (call after listenOnPort callback fires)
  bool start() {
    if (!_initialized || _start == null) return false;
    return _start!() != 0;
  }

  AudioCaptureError? takeLastError({
    int fallbackCode = -1,
    String fallbackMessage = 'Unknown audio capture error',
  }) {
    if (_libraryLoadError != null) {
      final message = _libraryLoadError!;
      _libraryLoadError = null;
      return AudioCaptureError(-1000, message);
    }

    final code = _getLastErrorCode?.call() ?? 0;
    var message = '';
    final messagePtr = _getLastErrorMessage?.call();
    if (messagePtr != null && messagePtr.address != 0) {
      final bytes = <int>[];
      for (var i = 0; i < 4096; i++) {
        final byte = (messagePtr + i).value;
        if (byte == 0) break;
        bytes.add(byte & 0xff);
      }
      message = utf8.decode(bytes, allowMalformed: true);
    }
    _clearLastError?.call();

    if (code == 0 && message.isEmpty) {
      return AudioCaptureError(fallbackCode, fallbackMessage);
    }
    return AudioCaptureError(
      code == 0 ? fallbackCode : code,
      message.isEmpty ? fallbackMessage : message,
    );
  }

  AudioCaptureError? pollLastError() {
    if ((_getLastErrorCode?.call() ?? 0) == 0) return null;
    return takeLastError();
  }

  void stop() {
    _listening = false;
    if (!_initialized || _stop == null) return;
    _stop!();
  }

  void cleanup() {
    _listening = false;
    if (!_initialized || _cleanup == null) return;
    _cleanup!();
    _connectCallback?.close();
    _connectCallback = null;
    _initialized = false;
  }

  void dispose() {
    cleanup();
  }
}
