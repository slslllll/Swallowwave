# Native Windows client

Build from the repository root with the Android SDK, CMake and a Windows C++ toolchain. With Visual Studio:

    .\gradlew.bat :server:assembleRelease
    cmake -S client/win32 -B build/win32 -A x64
    cmake --build build/win32 --config Release
    cmake --install build/win32 --config Release --prefix dist/AudioShare

The native client links the shared WASAPI capture implementation and uses the same ADB tools and Android playback server as the Flutter client. The Flutter client remains available for macOS. Keep the files in the installed directory together when moving the portable Windows package.
