#pragma once

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

constexpr UINT kControllerUpdate = WM_APP + 1;
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"ysbing.AudioShare";

struct Device {
  std::wstring id, model, version, api, bootId;
  bool wireless = false;
  bool operator==(const Device& other) const;
};

bool IsWirelessAdbDevice(std::wstring_view id);
std::wstring RemoteAdbAddress(std::wstring_view endpoint);

enum class Status { idle, connecting, connected };
enum class Backend { unknown, audioTrack, oboeOpenSl, oboeAAudio, audioTrackFallback };

struct Snapshot {
  std::vector<Device> devices;
  std::wstring active, error;
  Status status = Status::idle;
  bool scanned = false;
  bool refreshingDevices = false;
  bool connectingRemote = false;
  int totalDelayMs = -1;
  bool sendingAudio = false;
  Backend backend = Backend::unknown;
};

struct Settings {
  bool automatic = true;
  std::wstring lastDevice;
  bool chinese = false;
  bool oboe = false;
  bool independentVolume = true;
  bool debug = false;
  bool wirelessFailover = false;
  bool minimizeToTray = true;
};


std::filesystem::path ExecutablePath();
Settings ReadSettings();
void SaveSettings(const Settings& settings);
bool StartupEnabled();
bool SetStartup(bool enabled);

class Controller {
 public:
  Controller(HWND window, Settings settings);
  ~Controller();

  Snapshot GetSnapshot();
  void Connect(Device device);
  void ConnectRemote(std::wstring address);
  void RefreshDevices();
  void DevicesChanged();
  void Disconnect();
  void Configure(const Settings& settings);

 private:
  void Run(Settings settings);

  HWND window_;
  std::mutex mutex_;
  Snapshot snapshot_;
  std::optional<Device> connect_;
  bool disconnect_ = false;
  bool devicesChanged_ = false;
  bool refreshRequested_ = false;
  std::wstring remoteAddress_;
  std::optional<Settings> settings_;
  std::atomic<bool> stopping_ = false;
  HANDLE wake_;
  std::thread worker_;
};
