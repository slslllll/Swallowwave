cmake_minimum_required(VERSION 3.20)
project(AudioShareNative LANGUAGES CXX RC)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "AudioShare Native requires a 64-bit Windows target.")
endif()

add_executable(audioshare WIN32 main.cpp controller.cpp resources.rc ../native/audio_capture.cpp)
target_compile_features(audioshare PRIVATE cxx_std_17)
target_compile_definitions(audioshare PRIVATE UNICODE _UNICODE NOMINMAX WINVER=0x0A00 _WIN32_WINNT=0x0A00)
target_include_directories(audioshare PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(audioshare PRIVATE advapi32 avrt comctl32 gdi32 ole32 shell32 user32 ws2_32)
if(MSVC)
  target_compile_options(audioshare PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
  target_link_options(audioshare PRIVATE /MANIFEST:NO)
  set_property(TARGET audioshare PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
  target_link_options(audioshare PRIVATE -municode -static -s)
endif()

install(TARGETS audioshare RUNTIME DESTINATION .)
install(FILES ../assets/adb.exe ../assets/AdbWinApi.dll ../assets/AdbWinUsbApi.dll ../assets/server ../../LICENSE
        DESTINATION .)
