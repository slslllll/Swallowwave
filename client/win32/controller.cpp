#include <winsock2.h>
#include <ws2tcpip.h>
#include "controller.h"

#include <objbase.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <future>
#include <regex>
#include <sstream>
#include <stdexcept>
#include "media_source.h"

extern "C" int AudioCapture_InitializeIndependent();
extern "C" int AudioCapture_InitializeWithPcVolume();
extern "C" int AudioCapture_Listen(int, void (*)(const char*));
extern "C" int AudioCapture_Start();
extern "C" bool AudioCapture_SendFormat();
extern "C" unsigned AudioCapture_TakeDiscontinuities();
extern "C" unsigned AudioCapture_TakeQueueWaitUs();
extern "C" int AudioCapture_IsConnected(char*, int);
extern "C" void AudioCapture_Cleanup();
extern "C" UINT64 AudioCapture_Clock100ns();
extern "C" int AudioCapture_PlaybackDelayMs(UINT64 consumedFrames, UINT64 playedAt100ns);
extern "C" void AudioCapture_EnableTimedPcm(bool enable);
extern "C" bool AudioCapture_IsSendingAudio();
extern "C" UINT64 AudioCapture_SentFrames();
extern "C" int AudioCapture_SourceState(DWORD* soleProcess, void* monitor, bool* systemSound);
extern "C" void* AudioCapture_CreateSourceMonitor();
extern "C" void AudioCapture_DestroySourceMonitor(void* monitor);
extern "C" bool AudioCapture_SourceChanged(void* monitor);
extern "C" UINT64 AudioCapture_DefaultRoute();

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr wchar_t kRemoteServer[] = L"/data/local/tmp/audioshare.apk";

std::wstring Wide(const std::string& text) {
  if (text.empty()) return {};
  UINT codepage = CP_UTF8;
  int length = MultiByteToWideChar(codepage, MB_ERR_INVALID_CHARS, text.data(),
                                  static_cast<int>(text.size()), nullptr, 0);
  if (!length) {
    codepage = CP_ACP;
    length = MultiByteToWideChar(codepage, 0, text.data(),
                                 static_cast<int>(text.size()), nullptr, 0);
  }
  std::wstring output(length, L'\0');
  MultiByteToWideChar(codepage, 0, text.data(), static_cast<int>(text.size()),
                      output.data(), length);
  return output;
}

std::filesystem::path PreferencesFile() {
  return ExecutablePath().parent_path() / L"AudioShare.ini";
}

class DebugLog {
 public:
  void Add(const std::string& message) {
    if (pending_.empty()) deadline_ = Clock::now() + 1s;
    std::string_view line(message);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    pending_ += std::to_string(GetTickCount64()) + ' ';
    pending_.append(line);
    pending_ += '\n';
    if (pending_.size() >= 16384) Flush();
  }

  void FlushIfDue() {
    if (!pending_.empty() && Clock::now() >= deadline_) Flush();
  }

  void Flush() {
    if (pending_.empty()) return;
    const auto path = ExecutablePath().parent_path() / L"AudioShare-debug.log";
    std::error_code error;
    const auto length = std::filesystem::file_size(path, error);
    if (!error && length >= 4 * 1024 * 1024) {
      std::ofstream(path, std::ios::trunc) << "AudioShare debug log rotated\n";
    }
    std::ofstream(path, std::ios::app) << pending_;
    pending_.clear();
  }

 private:
  std::string pending_;
  Clock::time_point deadline_{};
};

thread_local DebugLog debugLog;

void DebugLine(bool enabled, const std::string& message) {
  if (enabled) debugLog.Add(message);
}

std::wstring StartupProfileKey(const Device& device, bool oboe) {
  uint64_t serialHash = 14695981039346656037ULL;
  for (wchar_t c : device.id) serialHash = (serialHash ^ c) * 1099511628211ULL;
  return (device.wireless ? L"wifi-" : L"usb-") + std::to_wstring(serialHash)
      + (oboe ? L"-oboe" : L"-track");
}

std::wstring WinQuote(const std::wstring& value) {
  std::wstring quoted = L"\"";
  size_t backslashes = 0;
  for (wchar_t c : value) {
    if (c == L'\\') {
      ++backslashes;
      continue;
    }
    quoted.append(backslashes * (c == L'"' ? 2 : 1) + (c == L'"'), L'\\');
    quoted += c;
    backslashes = 0;
  }
  quoted.append(backslashes * 2, L'\\');
  return quoted + L'"';
}

std::wstring ShellQuote(const std::wstring& value) {
  std::wstring quoted = L"'";
  for (auto c : value) {
    if (c == L'\'') quoted += L"'\\''";
    else quoted += c;
  }
  return quoted + L"'";
}

std::string Trim(std::string value) {
  const auto end = value.find_last_not_of(" \r\n\t");
  if (end == std::string::npos) return {};
  return value.substr(value.find_first_not_of(" \r\n\t"), end + 1);
}

struct CloseNativeHandle {
  void operator()(void* handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseNativeHandle>;

class Process {
 public:
  Process(const std::filesystem::path& exe, const std::vector<std::wstring>& args, bool pipeInput = false) {
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE reader, writer;
    if (!CreatePipe(&reader, &writer, &inheritable, 0)) {
      throw std::runtime_error("Could not create an ADB output pipe.");
    }
    pipe_.reset(reader);
    Handle output(writer);
    if (!SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0)) {
      throw std::runtime_error("Could not configure the ADB output pipe.");
    }
    Handle input;
    if (pipeInput) {
      if (!CreatePipe(&reader, &writer, &inheritable, 0)) {
        throw std::runtime_error("Could not create an ADB input pipe.");
      }
      input.reset(reader);
      input_.reset(writer);
      if (!SetHandleInformation(writer, HANDLE_FLAG_INHERIT, 0)) {
        throw std::runtime_error("Could not configure the ADB input pipe.");
      }
    } else {
      input.reset(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (input.get() == INVALID_HANDLE_VALUE) {
        input.release();
        throw std::runtime_error("Could not open the ADB input handle.");
      }
    }
    STARTUPINFOW startup{sizeof(STARTUPINFOW)};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input.get();
    startup.hStdOutput = output.get();
    startup.hStdError = output.get();
    PROCESS_INFORMATION info{};
    std::wstring command = WinQuote(exe.wstring());
    for (const auto& arg : args) command += L" " + WinQuote(arg);
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info)) {
      throw std::runtime_error("Could not launch adb.exe (Windows error " +
                               std::to_string(GetLastError()) + ").");
    }
    process_.reset(info.hProcess);
    CloseHandle(info.hThread);
  }

  ~Process() {
    if (!Done()) {
      TerminateProcess(process_.get(), 1);
      WaitForSingleObject(process_.get(), 1000);
    }
  }

  bool Done() const { return WaitForSingleObject(process_.get(), 0) == WAIT_OBJECT_0; }
  void Wait(DWORD milliseconds) { WaitForSingleObject(process_.get(), milliseconds); }
  DWORD ExitCode() const {
    DWORD code = 1;
    GetExitCodeProcess(process_.get(), &code);
    return code;
  }
  void Read(std::string& output) {
    DWORD available, read;
    std::array<char, 8192> data{};
    while (PeekNamedPipe(pipe_.get(), nullptr, 0, nullptr, &available, nullptr) &&
           available > 0 &&
           ReadFile(pipe_.get(), data.data(),
                    std::min(available, static_cast<DWORD>(data.size())), &read, nullptr) &&
           read > 0) {
      output.append(data.data(), read);
      if (output.size() > 262144) output.erase(0, output.size() - 262144);
    }
  }

  bool Write(std::string_view text) {
    DWORD written = 0;
    return input_ && WriteFile(input_.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr)
        && written == text.size();
  }

 private:
  Handle process_, pipe_, input_;
};

std::filesystem::path StageAdb(const std::filesystem::path& directory) {
  wchar_t temp[32768];
  const DWORD size = GetTempPathW(ARRAYSIZE(temp), temp);
  if (!size || size >= ARRAYSIZE(temp)) return directory / L"adb.exe";
  const auto path = std::filesystem::path(temp) / L"ysbing" / L"AudioShare" / L"adb";
  std::error_code error;
  std::filesystem::create_directories(path, error);
  for (const auto* name : {L"AdbWinApi.dll", L"AdbWinUsbApi.dll", L"adb.exe"}) {
    std::error_code copyError;
    std::filesystem::copy_file(directory / name, path / name,
                               std::filesystem::copy_options::update_existing, copyError);
    if (!std::filesystem::is_regular_file(path / name, error)) return directory / L"adb.exe";
  }
  return path / L"adb.exe";
}

struct Result {
  DWORD code;
  std::string output;
};

class AdbSocket {
 public:
  ~AdbSocket() { Reset(); }
  AdbSocket() = default;
  AdbSocket(const AdbSocket&) = delete;
  AdbSocket& operator=(const AdbSocket&) = delete;
  SOCKET Get() const { return socket_; }
  explicit operator bool() const { return socket_ != INVALID_SOCKET; }
  void Reset(SOCKET replacement = INVALID_SOCKET) {
    if (*this) closesocket(socket_);
    socket_ = replacement;
  }
  bool Read(char* output, size_t count) const {
    while (count) {
      const int size = recv(socket_, output, static_cast<int>(count), 0);
      if (size <= 0) return false;
      output += size;
      count -= size;
    }
    return true;
  }
  bool Request(std::string_view request, std::string* error = nullptr) const {
    if (request.size() > 65535) return false;
    char length[5];
    std::snprintf(length, sizeof(length), "%04x", static_cast<unsigned>(request.size()));
    std::string data = std::string(length) + std::string(request);
    size_t offset = 0;
    while (offset < data.size()) {
      const int sent = send(socket_, data.data() + offset, static_cast<int>(data.size() - offset), 0);
      if (sent <= 0) return false;
      offset += sent;
    }
    char code[4];
    if (!Read(code, sizeof(code))) return false;
    if (std::string_view(code, sizeof(code)) == "OKAY") return true;
    if (error && std::string_view(code, sizeof(code)) == "FAIL") {
      if (auto reply = Message()) *error = std::move(*reply);
    }
    return false;
  }
  static int Length(std::string_view header) {
    int size = 0;
    for (char digit : header) {
      size *= 16;
      if (digit >= '0' && digit <= '9') size += digit - '0';
      else if (digit >= 'a' && digit <= 'f') size += digit - 'a' + 10;
      else if (digit >= 'A' && digit <= 'F') size += digit - 'A' + 10;
      else return -1;
    }
    return size;
  }
  std::optional<std::string> Message() const {
    char header[4];
    if (!Read(header, sizeof(header))) return std::nullopt;
    const int size = Length(std::string_view(header, sizeof(header)));
    if (size < 0) return std::nullopt;
    std::string output(size, '\0');
    if (!Read(output.data(), output.size())) return std::nullopt;
    return output;
  }
 private:
  SOCKET socket_ = INVALID_SOCKET;
};

std::string AdbEnvironment(const char* name) {
  const DWORD size = GetEnvironmentVariableA(name, nullptr, 0);
  if (!size) return {};
  std::string value(size, '\0');
  const DWORD received = GetEnvironmentVariableA(name, value.data(), size);
  if (!received || received >= size) return {};
  value.resize(received);
  return value;
}

class Adb {
 public:
  Adb(std::filesystem::path directory, const std::atomic<bool>& stopping)
      : directory_(std::move(directory)), exe_(StageAdb(directory_)), stopping_(stopping) {}

  SOCKET OpenServer(DWORD timeout = 1500) const {
    auto host = AdbEnvironment("ANDROID_ADB_SERVER_ADDRESS");
    auto port = AdbEnvironment("ANDROID_ADB_SERVER_PORT");
    const auto server = AdbEnvironment("ADB_SERVER_SOCKET");
    if (!server.empty()) {
      if (server.rfind("tcp:", 0) != 0) return INVALID_SOCKET;
      const auto address = server.substr(4);
      const auto colon = address.rfind(':');
      host = colon == std::string::npos ? "" : address.substr(0, colon);
      port = colon == std::string::npos ? address : address.substr(colon + 1);
      if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
      }
    }
    if (host.empty()) host = "localhost";
    if (port.empty()) port = "5037";
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* addresses = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &addresses) != 0) return INVALID_SOCKET;
    SOCKET result = INVALID_SOCKET;
    for (auto* address = addresses; address; address = address->ai_next) {
      const SOCKET socket = ::socket(address->ai_family, SOCK_STREAM, IPPROTO_TCP);
      if (socket == INVALID_SOCKET) continue;
      u_long nonblocking = 1;
      if (ioctlsocket(socket, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        closesocket(socket);
        continue;
      }
      int connected = connect(socket, address->ai_addr, static_cast<int>(address->ai_addrlen));
      if (connected == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set writable;
        FD_ZERO(&writable);
        FD_SET(socket, &writable);
        timeval wait{0, 75000};
        int error = 0, errorSize = sizeof(error);
        if (select(0, nullptr, &writable, nullptr, &wait) > 0
            && getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &errorSize) == 0
            && error == 0) connected = 0;
      }
      nonblocking = 0;
      if (connected == 0 && ioctlsocket(socket, FIONBIO, &nonblocking) == 0) {
        setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        result = socket;
        break;
      }
      closesocket(socket);
    }
    freeaddrinfo(addresses);
    return result;
  }

  bool ServerAvailable() const {
    AdbSocket socket;
    socket.Reset(OpenServer(250));
    return socket && socket.Request("host:version") && socket.Message().has_value();
  }

  bool EnsureServer() {
    if (ServerAvailable()) return true;
    if (usesEnvironmentServer_) return false;
    if (ownedServer_ && !ownedServer_->Done()) return false;
    ownedServer_ = std::make_unique<Process>(exe_, std::vector<std::wstring>{L"server", L"nodaemon"});
    const auto deadline = Clock::now() + 3s;
    while (!stopping_ && !ownedServer_->Done() && Clock::now() < deadline) {
      DrainServerOutput();
      if (ServerAvailable()) return true;
      ownedServer_->Wait(30);
    }
    const bool available = ServerAvailable();
    if (!available || ownedServer_->Done()) ownedServer_.reset();
    return available;
  }

  void DrainServerOutput() {
    if (ownedServer_) {
      std::string output;
      ownedServer_->Read(output);
    }
  }

  void ResetWatch() {
    watch_.Reset();
    watchBytes_.clear();
  }

  bool StartWatch() {
    ResetWatch();
    watch_.Reset(OpenServer());
    u_long nonblocking = 1;
    if (!watch_ || !watch_.Request("host:track-devices")
        || ioctlsocket(watch_.Get(), FIONBIO, &nonblocking) != 0) {
      ResetWatch();
      return false;
    }
    return true;
  }

  bool Watching() const { return static_cast<bool>(watch_); }

  std::optional<std::string> DeviceChanges() {
    if (!watch_) return std::nullopt;
    std::array<char, 8192> buffer;
    std::optional<std::string> latest;
    while (true) {
      const int size = recv(watch_.Get(), buffer.data(), static_cast<int>(buffer.size()), 0);
      if (size == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) return latest;
      if (size <= 0) break;
      watchBytes_.append(buffer.data(), size);
      while (watchBytes_.size() >= 4) {
        const int length = AdbSocket::Length(std::string_view(watchBytes_).substr(0, 4));
        if (length < 0) {
          ResetWatch();
          return std::nullopt;
        }
        if (watchBytes_.size() < static_cast<size_t>(length + 4)) break;
        latest = watchBytes_.substr(4, length);
        watchBytes_.erase(0, length + 4);
      }
    }
    ResetWatch();
    return latest;
  }

  Result ConnectRemote(const std::wstring& address, DWORD timeout = 5000) const {
    AdbSocket socket;
    socket.Reset(OpenServer(timeout));
    std::string error;
    if (socket && socket.Request("host:connect:" + std::string(address.begin(), address.end()), &error)) {
      if (auto reply = socket.Message()) return {0, Trim(std::move(*reply))};
    }
    return {1, std::move(error)};
  }

  std::string Properties(const std::string& serial) const {
    return ShellText(serial,
        "echo mo:$(getprop ro.product.model); echo mf:$(getprop ro.product.manufacturer); "
        "echo av:$(getprop ro.build.version.release); echo al:$(getprop ro.build.version.sdk); "
        "echo bi:$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)");
  }

  std::string ShellText(const std::string& serial, const std::string& command) const {
    AdbSocket socket;
    socket.Reset(OpenServer(1000));
    if (!socket || !socket.Request("host:transport:" + serial) ||
        !socket.Request("shell:" + command)) return {};
    std::string result;
    std::array<char, 1024> data;
    while (result.size() < 4096 && !stopping_) {
      const int received = recv(socket.Get(), data.data(), static_cast<int>(data.size()), 0);
      if (received <= 0) break;
      result.append(data.data(), received);
    }
    return result;
  }

  std::string MdnsServices() const {
    AdbSocket socket;
    socket.Reset(OpenServer(600));
    if (!socket || !socket.Request("host:mdns:services")) return {};
    return socket.Message().value_or("");
  }

  void DisconnectRemote(const std::string& endpoint) const {
    AdbSocket socket;
    socket.Reset(OpenServer(600));
    if (socket && socket.Request("host:disconnect:" + endpoint)) socket.Message();
  }

  Result Run(std::vector<std::wstring> args,
             std::chrono::milliseconds timeout = 8s, bool cleanup = false) const {
    Process process(exe_, args);
    const auto deadline = Clock::now() + timeout;
    std::string output;
    while (!process.Done()) {
      process.Read(output);
      if ((!cleanup && stopping_) || Clock::now() >= deadline) {
        return {1, "ADB command timed out or was canceled."};
      }
      process.Wait(20);
    }
    process.Read(output);
    return {process.ExitCode(), Trim(std::move(output))};
  }

  Result On(const Device& device, std::vector<std::wstring> args,
            std::chrono::milliseconds timeout = 8s, bool cleanup = false) const {
    args.insert(args.begin(), {L"-s", device.id});
    return Run(std::move(args), timeout, cleanup);
  }

  std::unique_ptr<Process> Launch(const Device& device, const std::wstring& socketName,
                                  bool forward, const Settings& settings, int startupMs) const {
    auto command = std::wstring(L"CLASSPATH=") + kRemoteServer +
        L" app_process /data/local/tmp com.ysbing.audioshare.Main " +
        ShellQuote(L"socketName=" + socketName) + L" " + ShellQuote(L"connectCode=" + device.id);
    if (forward) command += L" listen=true";
    if (device.wireless) command += L" wireless=true";
    command += L" adaptive=true clockSync=true";
    if (settings.oboe) command += L" output=oboe";
    command += L" autoDelay=true timedPcm=true prepareOutput=true";
    if (startupMs > 0) command += L" learnedRecoveryMs=" + std::to_wstring(startupMs);
    wchar_t enabled[2]{};
    if (settings.debug || (GetEnvironmentVariableW(L"AUDIOSHARE_DIAGNOSTICS", enabled, 2) == 1 && enabled[0] == L'1')) {
      command += L" diagnostics=true";
    }
    return std::make_unique<Process>(exe_,
        std::vector<std::wstring>{L"-s", device.id, L"shell", L"-T", std::move(command)}, true);
  }

  void Push(const Device& device) const {
    const auto server = directory_ / L"server";
    if (!std::filesystem::is_regular_file(server)) throw std::runtime_error("The server file is missing.");
    Check(On(device, {L"push", server.wstring(), kRemoteServer}, 25s));
  }

  static std::string Check(Result result) {
    if (result.code != 0) {
      throw std::runtime_error(result.output.empty() ? "ADB command failed." : result.output);
    }
    return result.output;
  }

 private:
  std::filesystem::path directory_, exe_;
  const std::atomic<bool>& stopping_;
  const bool usesEnvironmentServer_ =
      GetEnvironmentVariableW(L"ADB_SERVER_SOCKET", nullptr, 0) != 0 ||
      GetEnvironmentVariableW(L"ANDROID_ADB_SERVER_PORT", nullptr, 0) != 0 ||
      GetEnvironmentVariableW(L"ANDROID_ADB_SERVER_ADDRESS", nullptr, 0) != 0;
  std::unique_ptr<Process> ownedServer_;
  AdbSocket watch_;
  std::string watchBytes_;
};

enum class BackupProbe { ready, retry, unavailable };
enum class UsbFailover { inactive, waitingForList, ready };

BackupProbe PrepareWirelessBackup(const Adb& adb, const Device& usb) {
  constexpr auto bootIdCommand = "cat /proc/sys/kernel/random/boot_id 2>/dev/null";
  const std::string serial(usb.id.begin(), usb.id.end());
  const auto bootId = Trim(adb.ShellText(serial, bootIdCommand));
  if (bootId.empty()) return BackupProbe::retry;
  if (Wide(bootId) != usb.bootId) return BackupProbe::unavailable;

  std::vector<std::string> addresses;
  std::istringstream ipInfo(adb.ShellText(serial, "ip -o -4 addr show scope global"));
  for (std::string line; std::getline(ipInfo, line);) {
    std::istringstream fields(line);
    std::string index, interfaceName, family, address;
    if (!(fields >> index >> interfaceName >> family >> address) || family != "inet") continue;
    const bool wifi = interfaceName.rfind("wlan", 0) == 0 || interfaceName.rfind("wifi", 0) == 0;
    if (!wifi && interfaceName.rfind("eth", 0) != 0) continue;
    address.resize(address.find('/') == std::string::npos ? address.size() : address.find('/'));
    if (RemoteAdbAddress(Wide(address)).empty()) continue;
    addresses.insert(wifi ? addresses.begin() : addresses.end(), address);
  }
  if (addresses.empty()) return BackupProbe::retry;

  std::wstring endpoint;
  std::istringstream services(adb.MdnsServices());
  for (std::string line; std::getline(services, line);) {
    std::istringstream fields(line);
    std::string instance, service, address;
    if (!(fields >> instance >> service >> address) || service.rfind("_adb-tls-connect._tcp", 0) != 0) continue;
    const auto ip = address.substr(0, address.find(':'));
    if (std::find(addresses.begin(), addresses.end(), ip) == addresses.end()) continue;
    endpoint = RemoteAdbAddress(Wide(address));
    if (!endpoint.empty()) break;
  }
  if (endpoint.empty() && usb.api.size() == 2 && usb.api < L"30") {
    endpoint = RemoteAdbAddress(Wide(addresses.front()));
  }
  if (endpoint.empty()) return BackupProbe::retry;

  const auto result = adb.ConnectRemote(endpoint, 1500);
  const bool added = result.output.rfind("connected to ", 0) == 0;
  if (!added && result.output.rfind("already connected to ", 0) != 0) {
    return result.output.find("authenticat") != std::string::npos ||
           result.output.find("pair") != std::string::npos ? BackupProbe::unavailable : BackupProbe::retry;
  }
  const std::string remote(endpoint.begin(), endpoint.end());
  const auto remoteBootId = Trim(adb.ShellText(remote, bootIdCommand));
  if (remoteBootId == bootId) return BackupProbe::ready;
  if (added) adb.DisconnectRemote(remote);
  return remoteBootId.empty() ? BackupProbe::retry : BackupProbe::unavailable;
}

std::vector<Device> Discover(const Adb& adb, const std::string& listing, const std::vector<Device>& previous) {
  std::vector<Device> devices;
  std::istringstream lines(listing);
  std::string line;
  while (std::getline(lines, line)) {
    std::istringstream entry(line);
    std::string serial, state;
    if (!(entry >> serial >> state) || state != "device") continue;
    Device device;
    device.id = Wide(serial);
    const auto saved = std::find_if(previous.begin(), previous.end(),
        [&](const Device& item) { return item.id == device.id && !item.api.empty(); });
    device.wireless = IsWirelessAdbDevice(device.id);
    std::istringstream properties(adb.Properties(serial));
    std::wstring manufacturer, model;
    while (std::getline(properties, line)) {
      if (line.size() < 3 || line[2] != ':') continue;
      auto value = Wide(Trim(line.substr(3)));
      if (line.compare(0, 2, "mo") == 0) model = value;
      if (line.compare(0, 2, "mf") == 0) manufacturer = value;
      if (line.compare(0, 2, "av") == 0) device.version = value;
      if (line.compare(0, 2, "al") == 0) device.api = value;
      if (line.compare(0, 2, "bi") == 0 && std::regex_match(value,
          std::wregex(L"[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}"))) device.bootId = value;
    }
    device.model = manufacturer.empty() ? model : manufacturer + L" " + model;
    if (device.model.empty()) device.model = device.id;
    if (device.api.empty() && saved != previous.end()) {
      device.model = saved->model;
      device.version = saved->version;
      device.api = saved->api;
    }
    devices.push_back(std::move(device));
  }
  auto ordered = std::vector<Device>();
  for (const auto& device : devices) {
    if (std::any_of(ordered.begin(), ordered.end(), [&](const Device& entry) { return entry.id == device.id; })) continue;
    const auto groupStart = ordered.size();
    ordered.push_back(device);
    if (!device.bootId.empty()) {
      for (const auto& peer : devices) {
        if (peer.id != device.id && peer.bootId == device.bootId) ordered.push_back(peer);
      }
      std::stable_partition(ordered.begin() + groupStart, ordered.end(),
                            [](const Device& member) { return !member.wireless; });
    }
  }
  return ordered;
}

SOCKET ConnectLoopback(int port) {
  const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket == INVALID_SOCKET) throw std::runtime_error("Could not open a local relay socket.");
  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  endpoint.sin_port = htons(static_cast<u_short>(port));
  if (connect(socket, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) == SOCKET_ERROR) {
    closesocket(socket);
    throw std::runtime_error("Could not connect the local ADB relay.");
  }
  const BOOL noDelay = TRUE;
  const DWORD timeout = 500;
  setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
  setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
  return socket;
}

bool Transfer(SOCKET from, SOCKET to) {
  std::array<char, 8192> buffer;
  const int received = recv(from, buffer.data(), static_cast<int>(buffer.size()), 0);
  if (received <= 0) return false;
  int offset = 0;
  while (offset < received) {
    const int sent = send(to, buffer.data() + offset, received - offset, 0);
    if (sent <= 0) return false;
    offset += sent;
  }
  return true;
}

class Relay {
 public:
  ~Relay() {
    if (android_ != INVALID_SOCKET) shutdown(android_, SD_BOTH);
    if (desktop_ != INVALID_SOCKET) shutdown(desktop_, SD_BOTH);
    if (worker_.joinable()) worker_.join();
    if (android_ != INVALID_SOCKET) closesocket(android_);
    if (desktop_ != INVALID_SOCKET) closesocket(desktop_);
  }

  void Start(int forwarded, int local) {
    android_ = ConnectLoopback(forwarded);
    desktop_ = ConnectLoopback(local);
    worker_ = std::thread([this] {
      while (true) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(android_, &readable);
        FD_SET(desktop_, &readable);
        if (select(0, &readable, nullptr, nullptr, nullptr) <= 0) break;
        if (FD_ISSET(android_, &readable) && !Transfer(android_, desktop_)) break;
        if (FD_ISSET(desktop_, &readable) && !Transfer(desktop_, android_)) break;
      }
      shutdown(android_, SD_BOTH);
      shutdown(desktop_, SD_BOTH);
      stopped_ = true;
    });
  }
  bool Stopped() const { return stopped_; }

 private:
  SOCKET android_ = INVALID_SOCKET, desktop_ = INVALID_SOCKET;
  std::atomic<bool> stopped_ = false;
  std::thread worker_;
};

class WirelessHeartbeat {
 public:
  // Android already echoes CLOCK IDs as signed 64-bit values. Keep heartbeat IDs
  // above the 32-bit clock sequence so the existing APK can answer both.
  static constexpr uint64_t kFirstId = uint64_t{1} << 32;

  void ObserveSource(int state, Clock::time_point now) {
    if (state == 0) {
      deadline_ = {};
    } else if (state == 1 && deadline_ == Clock::time_point{}) {
      lastReply_ = sequence_;
      nextProbe_ = now;
      deadline_ = now + kTimeout;
    }
  }

  uint64_t NextProbe(Clock::time_point now) {
    if (deadline_ == Clock::time_point{} || now < nextProbe_ || Expired(now)) return 0;
    if (now >= deadline_) deadline_ = now + kTimeout;
    nextProbe_ += 250ms;
    if (nextProbe_ <= now) nextProbe_ = now + 250ms;
    return ++sequence_;
  }

  void Reply(uint64_t id, Clock::time_point now) {
    if (deadline_ == Clock::time_point{} || id <= lastReply_ || id > sequence_) return;
    lastReply_ = id;
    deadline_ = now + kTimeout;
  }

  bool Expired(Clock::time_point now) const {
    return deadline_ != Clock::time_point{} && lastReply_ != sequence_ && now >= deadline_;
  }

 private:
  static constexpr auto kTimeout = 750ms;
  uint64_t sequence_ = kFirstId - 1, lastReply_ = kFirstId - 1;
  Clock::time_point nextProbe_{}, deadline_{};
};

class PlaybackClock {
 public:
  void Probe(Process& shell) {
    const auto now = Clock::now();
    if (pending_ && now < deadline_) return;
    if (pending_) Finish(now);
    if (now < nextProbe_) return;
    const auto request = "CLOCK " + std::to_string(++sequence_) + "\n";
    sent100ns_ = AudioCapture_Clock100ns();
    pending_ = sent100ns_ != 0 && shell.Write(request);
    if (pending_) deadline_ = now + 350ms;
    else Finish(now);
  }

  void Reply(uint64_t id, std::istringstream& fields, Process& shell) {
    const auto received100ns = static_cast<int64_t>(AudioCapture_Clock100ns());
    int64_t remoteReceiveNs, remoteSendNs;
    if (!pending_ || id != sequence_ || !(fields >> remoteReceiveNs >> remoteSendNs)) return;
    const auto received = Clock::now();
    if (remoteReceiveNs > 0 && remoteSendNs >= remoteReceiveNs) {
      const auto lower = remoteSendNs / 100 - received100ns;
      const auto upper = remoteReceiveNs / 100 - sent100ns_;
      const auto roundTrip = upper - lower;
      if (roundTrip >= 0 && roundTrip <= 600000 && roundTrip < bestRoundTrip_) {
        bestRoundTrip_ = roundTrip;
        calibrationRtt_ = roundTrip;
        offset100ns_ = lower + roundTrip / 2;
        lastCalibration_ = received;
        shell.Write("CLOCK_OFFSET " + std::to_string(offset100ns_) + " "
                    + std::to_string((roundTrip + 1) / 2) + "\n");
      }
    }
    Finish(received);
  }

  UINT64 WindowsTime(int64_t androidNs) const {
    if (androidNs <= 0 || calibrationRtt_ > 400000 || lastCalibration_ == Clock::time_point{}
        || Clock::now() - lastCalibration_ > 2min) return 0;
    const auto mapped = androidNs / 100 - offset100ns_;
    return mapped > 0 ? static_cast<UINT64>(mapped) : 0;
  }

  bool Waiting() const { return pending_; }
  bool Calibrated() const { return lastCalibration_ != Clock::time_point{}; }

 private:
  void Finish(Clock::time_point now) {
    pending_ = false;
    if (++samples_ < 6) {
      nextProbe_ = now + 50ms;
    } else {
      samples_ = 0;
      bestRoundTrip_ = INT64_MAX;
      nextProbe_ = now + 30s;
    }
  }

  unsigned sequence_ = 0, samples_ = 0;
  bool pending_ = false;
  int64_t calibrationRtt_ = INT64_MAX;
  int64_t sent100ns_ = 0, offset100ns_ = 0, bestRoundTrip_ = INT64_MAX;
  Clock::time_point deadline_{}, nextProbe_{}, lastCalibration_{};
};

class Playback {
 public:
  Playback(const Adb& adb, Device device)
      : adb_(adb), device_(std::move(device)) {}

  ~Playback() {
    relay_.reset();
    shell_.reset();
    if (capture_) AudioCapture_Cleanup();
    try {
      if ((!forward_ && !reverse_) || !adb_.ServerAvailable()) return;
      RemoveForward();
      if (reverse_) {
        adb_.On(device_, {L"reverse", L"--remove", L"localabstract:" + name_}, 1s, true);
      }
    } catch (const std::exception&) {
      // A disconnected transport may already have removed its own tunnels.
    }
  }

  void Start(const Settings& settings, const std::atomic<bool>& stopping, Snapshot& state) {
    debug_ = settings.debug;
    pcRoute_ = AudioCapture_DefaultRoute();
    nextRouteCheck_ = Clock::now() + 1s;
    DebugLine(debug_, device_.wireless ? "AudioShare 2.2.2 connect wireless" : "AudioShare 2.2.2 connect USB");
    if (settings.independentVolume) {
      if (!AudioCapture_InitializeIndependent()) {
        throw std::runtime_error("Independent volume capture is unavailable. Turn it off to use device loopback.");
      }
    } else if (!AudioCapture_InitializeWithPcVolume()) {
      throw std::runtime_error("WASAPI initialization failed.");
    }
    capture_ = true;
    int localPort = 11794;
    while (localPort < 12050 && !AudioCapture_Listen(localPort, nullptr)) ++localPort;
    if (localPort == 12050) throw std::runtime_error("Could not open the local audio listener.");
    name_ = L"audioshare_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
            std::to_wstring(GetTickCount64());
    auto result = adb_.On(device_, {L"reverse", L"localabstract:" + name_,
                                   L"tcp:" + std::to_wstring(localPort)});
    if (!result.code) reverse_ = true;
    else if (result.output.find("more than one device/emulator") == std::string::npos) {
      Adb::Check(std::move(result));
    }
    adb_.Push(device_);
    startupKey_ = StartupProfileKey(device_, settings.oboe);
    startupKey_ += L"-" + std::to_wstring(pcRoute_);
    const unsigned saved = GetPrivateProfileIntW(L"StartupBuffer", startupKey_.c_str(), 0, PreferencesFile().c_str());
    startupMs_ = saved >= 10 && saved <= (device_.wireless ? 150U : 100U) ? static_cast<int>(saved) : 0;
    androidRoute_ = static_cast<int>(GetPrivateProfileIntW(L"StartupRoute", startupKey_.c_str(), 0, PreferencesFile().c_str()));
    shell_ = adb_.Launch(device_, name_, !reverse_, settings, startupMs_);
    if (!reverse_) {
      Await([&] { return output_.find("AUDIOSHARE_LISTENING") != std::string::npos; }, stopping);
      const auto port = Adb::Check(adb_.On(device_, {L"forward", L"tcp:0", L"localabstract:" + name_}));
      if (!std::regex_match(port, std::regex("[0-9]{1,5}"))) {
        throw std::runtime_error("ADB did not assign a valid forwarding port.");
      }
      forward_ = std::stoi(port);
      if (!forward_ || forward_ > 65535) throw std::runtime_error("Invalid ADB forwarding port.");
      relay_ = std::make_unique<Relay>();
      relay_->Start(forward_, localPort);
    }
    Await([] { return AudioCapture_IsConnected(nullptr, 0) != 0; }, stopping);
    AudioCapture_EnableTimedPcm(true);
    if (!AudioCapture_SendFormat()) throw std::runtime_error("Could not send the audio format.");
    Clock::time_point calibrationDeadline{};
    Await([&] {
      ReadStatus(state, true);
      if (!outputPrepared_) return false;
      if (calibrationDeadline == Clock::time_point{}) calibrationDeadline = Clock::now() + 120ms;
      return clock_.Calibrated() || Clock::now() >= calibrationDeadline;
    }, stopping);
    DebugLine(debug_, clock_.Calibrated() ? "startup output ready; clock calibrated" :
        "startup output ready; clock still calibrating");
    PublishSource(true);
    if (!AudioCapture_Start()) throw std::runtime_error("Could not start WASAPI audio capture.");
    RemoveForward();
  }

  bool Alive() {
    shell_->Read(output_);
    return !shell_->Done() && (!relay_ || !relay_->Stopped()) &&
           AudioCapture_IsConnected(nullptr, 0) != 0;
  }

  const Device& DeviceInfo() const { return device_; }
  bool RouteChanged() {
    if (androidRouteChanged_) return true;
    if (Clock::now() < nextRouteCheck_) return false;
    nextRouteCheck_ = Clock::now() + 1s;
    const auto route = AudioCapture_DefaultRoute();
    if (!pcRoute_) pcRoute_ = route;
    return route && pcRoute_ && route != pcRoute_;
  }

  const char* FailureReason() const {
    if (wirelessHeartbeatFailed_) return "wireless heartbeat timed out";
    if (shell_->Done()) return "Android playback process exited";
    if (relay_ && relay_->Stopped()) return "ADB relay lost";
    return "Windows capture disconnected";
  }

  bool ReadStatus(Snapshot& state, bool preparing = false) {
    const int oldDelay = state.totalDelayMs;
    const bool wasSending = state.sendingAudio;
    if (!preparing) state.sendingAudio = AudioCapture_IsSendingAudio();
    const auto oldBackend = state.backend;
    const auto end = output_.find_last_of('\n');
    if (end != std::string::npos) {
      std::istringstream messages(output_.substr(0, end + 1));
      std::string message;
      while (std::getline(messages, message)) {
        std::istringstream fields(message);
        std::string marker;
        fields >> marker;
        if (debug_ && marker.rfind("AUDIOSHARE_", 0) == 0 && marker != "AUDIOSHARE_CLOCK") DebugLine(true, message);
        if (marker == "AUDIOSHARE_CLOCK") {
          uint64_t id;
          if (fields >> id) {
            if (id >= WirelessHeartbeat::kFirstId) heartbeat_.Reply(id, Clock::now());
            else clock_.Reply(id, fields, *shell_);
          }
        } else if (marker == "AUDIOSHARE_READY") {
          outputPrepared_ = true;
        } else if (marker == "AUDIOSHARE_OUTPUT") {
          std::string backend;
          fields >> backend;
          if (backend == "audiotrack") state.backend = Backend::audioTrack;
          else if (backend == "oboe-opensl") state.backend = Backend::oboeOpenSl;
          else if (backend == "oboe-aaudio") state.backend = Backend::oboeAAudio;
          else if (backend == "audiotrack-fallback") state.backend = Backend::audioTrackFallback;
        } else if (marker == "AUDIOSHARE_ROUTE") {
          int route;
          if (fields >> route && route) {
            if (androidRoute_ && androidRoute_ != route) {
              androidRouteChanged_ = true;
              WritePrivateProfileStringW(L"StartupBuffer", startupKey_.c_str(), nullptr, PreferencesFile().c_str());
            }
            androidRoute_ = route;
            WritePrivateProfileStringW(L"StartupRoute", startupKey_.c_str(), std::to_wstring(route).c_str(),
                                       PreferencesFile().c_str());
          }
        } else if (marker == "AUDIOSHARE_START_PROFILE") {
          int learned;
          if (fields >> learned && learned >= 10 && learned <= (device_.wireless ? 150 : 100)
              && learned != startupMs_ && state.backend != Backend::unknown
              && state.backend != Backend::audioTrackFallback
              && WritePrivateProfileStringW(L"StartupBuffer", startupKey_.c_str(),
                                            std::to_wstring(learned).c_str(), PreferencesFile().c_str())) {
            startupMs_ = learned;
          }
        } else if (marker == "AUDIOSHARE_STATUS") {
          int queued, target, buffering;
          if (fields >> queued >> target >> buffering && queued >= 0 && target >= 10 && target <= 1000) {
            UINT64 frames;
            int trackMs, receiveMs;
            if (fields >> trackMs >> receiveMs >> frames && frames > lastReportedFrames_) {
              lastReportedFrames_ = frames;
              int64_t playedNs = 0;
              if (state.sendingAudio && fields >> playedNs) {
                const auto playedAt = !buffering && playedNs > lastPlayedNs_ ? clock_.WindowsTime(playedNs) : 0;
                if (playedAt) {
                  lastPlayedNs_ = playedNs;
                  lastPlaybackProgress_ = Clock::now();
                }
                const int delay = AudioCapture_PlaybackDelayMs(frames, playedAt);
                state.totalDelayMs = delay > 0 ? delay : -1;
                if (debug_) DebugLine(true, "delay_ms=" + std::to_string(state.totalDelayMs)
                    + " windows_sent=" + std::to_string(AudioCapture_SentFrames())
                    + " android_played=" + std::to_string(frames));
              }
            }
          }
        }
      }
      output_.erase(0, end + 1);
    }
    if (preparing) {
      clock_.Probe(*shell_);
      return false;
    }
    if (const auto wait = AudioCapture_TakeQueueWaitUs(); debug_ && wait) {
      DebugLine(true, "sender_queue_full wait_us=" + std::to_string(wait)
          + " windows_sent=" + std::to_string(AudioCapture_SentFrames()));
    }
    if (const auto gaps = AudioCapture_TakeDiscontinuities(); debug_ && gaps != 0) {
      DebugLine(true, "WASAPI capture discontinuity packets=" + std::to_string(gaps) +
          " windows_sent=" + std::to_string(AudioCapture_SentFrames()));
    }
    PublishSource();
    const auto now = Clock::now();
    wirelessHeartbeatFailed_ = heartbeat_.Expired(now);
    if (const auto id = heartbeat_.NextProbe(now)) {
      wirelessHeartbeatFailed_ = !shell_->Write("CLOCK " + std::to_string(id) + "\n");
    }
    if (!wirelessHeartbeatFailed_) clock_.Probe(*shell_);
    if (!state.sendingAudio || Clock::now() - lastPlaybackProgress_ > 1500ms
        || !clock_.WindowsTime(lastPlayedNs_)) state.totalDelayMs = -1;
    return oldDelay != state.totalDelayMs || wasSending != state.sendingAudio || oldBackend != state.backend;
  }

  bool CalibratingClock() const { return clock_.Waiting(); }
  bool WirelessHeartbeatFailed() const { return wirelessHeartbeatFailed_; }

 private:
  void PublishSource(bool preparing = false) {
    const auto now = Clock::now();
    const bool sending = !preparing && AudioCapture_IsSendingAudio();
    const bool sessionChanged = AudioCapture_SourceChanged(sourceMonitor_.get());
    const bool activityChanged = sending != sourceWasSending_;
    if (now < nextSourceCheck_ && !sessionChanged && !activityChanged) return;
    nextSourceCheck_ = now + 200ms;
    sourceWasSending_ = sending;
    if (sessionChanged || activityChanged || now >= nextSessionScan_) {
      DWORD owner = 0;
      const bool refreshSubscriptions = sessionChanged || now >= nextSessionWatchRefresh_;
      bool systemSound = false;
      captureSourceState_ = AudioCapture_SourceState(&owner, refreshSubscriptions ? sourceMonitor_.get() : nullptr,
                                                 &systemSound);
      if (systemSound != systemSound_) {
        systemSound_ = systemSound;
        shell_->Write(systemSound ? "SYSTEM_SOUND 1\n" : "SYSTEM_SOUND 0\n");
        if (debug_) DebugLine(true, std::string("system_sound=") + (systemSound ? "1" : "0")
            + " windows_sent=" + std::to_string(AudioCapture_SentFrames()));
      }
      if (refreshSubscriptions) nextSessionWatchRefresh_ = now + 2s;
      if (captureSourceState_ == 1) mediaOwner_ = owner;
      nextSessionScan_ = now + (sourceMonitor_ && captureSourceState_ >= 0 ? 500ms : 200ms);
    }
    int state = captureSourceState_;
    const auto media = media_.Sample(mediaOwner_);
    if (!preparing && media.changed && state == 1) {
      DebugLine(debug_, "source changed");
      shell_->Write("SOURCE changed " + std::to_string(AudioCapture_SentFrames()) + "\n");
    }
    if (media.paused && !sending) state = 0;
    else if (state == 0 && media.playing) state = 1;
    else if (state < 0 && sending) state = 1;
    if (state != 0) idleSince_ = {};
    else if (idleSince_ == Clock::time_point{}) idleSince_ = now;
    const int confirmed = state == 0 && now - idleSince_ < 500ms ? sourceState_ : state;
    if (!preparing && device_.wireless) heartbeat_.ObserveSource(confirmed, now);
    if (confirmed == sourceState_) return;
    const char* signal = confirmed == 1 ? "running" : confirmed == 0 ? "stopped" : "unknown";
    const auto frame = preparing ? 0 : AudioCapture_SentFrames();
    if (shell_->Write(std::string("SOURCE ") + signal + " " + std::to_string(frame) + "\n")) {
      sourceState_ = confirmed;
      DebugLine(debug_, std::string("source ") + signal);
    }
  }

  template <typename Ready>
  void Await(Ready ready, const std::atomic<bool>& stopping) {
    const auto deadline = Clock::now() + 8s;
    while (true) {
      shell_->Read(output_);
      if (shell_->Done() || stopping || (relay_ && relay_->Stopped())) {
        throw std::runtime_error(output_.empty() ? "Android playback service exited." : output_);
      }
      if (ready()) return;
      if (Clock::now() >= deadline) throw std::runtime_error("Android playback handshake timed out.");
      shell_->Wait(20);
    }
  }

  void RemoveForward() {
    if (forward_ > 0 && forward_ <= 65535) {
      const auto result = adb_.On(device_, {L"forward", L"--remove", L"tcp:" + std::to_wstring(forward_)},
                                  1s, true);
      if (!result.code) forward_ = 0;
    }
  }

  const Adb& adb_;
  Device device_;
  std::wstring name_, startupKey_;
  std::string output_;
  bool capture_ = false, reverse_ = false;
  int forward_ = 0;
  int startupMs_ = 0;
  std::unique_ptr<Process> shell_;
  std::unique_ptr<Relay> relay_;
  Clock::time_point lastPlaybackProgress_{};
  UINT64 lastReportedFrames_ = 0;
  UINT64 pcRoute_ = 0;
  int64_t lastPlayedNs_ = 0;
  int androidRoute_ = 0;
  bool debug_ = false, androidRouteChanged_ = false;
  Clock::time_point nextRouteCheck_{};
  PlaybackClock clock_;
  bool outputPrepared_ = false;
  WirelessHeartbeat heartbeat_;
  bool wirelessHeartbeatFailed_ = false;
  int sourceState_ = -1;
  DWORD mediaOwner_ = 0;
  MediaSource media_;
  std::unique_ptr<void, decltype(&AudioCapture_DestroySourceMonitor)> sourceMonitor_{
      AudioCapture_CreateSourceMonitor(), AudioCapture_DestroySourceMonitor};
  bool systemSound_ = false;
  int captureSourceState_ = -1;
  bool sourceWasSending_ = false;
  Clock::time_point nextSourceCheck_{}, nextSessionScan_{}, nextSessionWatchRefresh_{}, idleSince_{};
};
}  // namespace

bool IsWirelessAdbDevice(std::wstring_view id) {
  const auto colon = id.rfind(L':');
  return (colon != std::wstring_view::npos && colon + 1 < id.size() &&
      id.find_first_not_of(L"0123456789", colon + 1) == std::wstring_view::npos) ||
      id.find(L"._adb-tls-connect._tcp") != std::wstring_view::npos;
}

std::wstring RemoteAdbAddress(std::wstring_view endpoint) {
  const auto first = endpoint.find_first_not_of(L" \t");
  if (first == std::wstring_view::npos) return {};
  endpoint = endpoint.substr(first, endpoint.find_last_not_of(L" \t") - first + 1);
  IN6_ADDR v6{};
  wchar_t normalized[46]{};
  const auto formatV6 = [&](unsigned port) -> std::wstring {
    if (!InetNtopW(AF_INET6, &v6, normalized, ARRAYSIZE(normalized))) return {};
    return std::wstring(L"[") + normalized + L"]:" + std::to_wstring(port);
  };
  constexpr unsigned defaultPort = 5555;
  if (InetPtonW(AF_INET6, std::wstring(endpoint).c_str(), &v6) == 1) return formatV6(defaultPort);

  const bool bracketed = endpoint.front() == L'[';
  const auto close = bracketed ? endpoint.find(L']') : std::wstring_view::npos;
  if (bracketed && close == std::wstring_view::npos) return {};
  const auto split = bracketed ? close + 1 : endpoint.find(L':');
  unsigned portNumber = defaultPort;
  if (split < endpoint.size()) {
    if (endpoint[split] != L':') return {};
    const auto port = endpoint.substr(split + 1);
    if (port.empty() || port.size() > 5 || port.find_first_not_of(L"0123456789") != std::wstring_view::npos) return {};
    portNumber = 0;
    for (wchar_t digit : port) portNumber = portNumber * 10 + digit - L'0';
    if (portNumber == 0 || portNumber > 65535) return {};
  }
  if (bracketed) {
    const std::wstring ip(endpoint.substr(1, close - 1));
    if (InetPtonW(AF_INET6, ip.c_str(), &v6) == 1) return formatV6(portNumber);
    return {};
  }
  const std::wstring ip(endpoint.substr(0, split));
  IN_ADDR v4{};
  if (InetPtonW(AF_INET, ip.c_str(), &v4) == 1) return ip + L":" + std::to_wstring(portNumber);
  return {};
}

bool Device::operator==(const Device& other) const {
  return id == other.id && model == other.model && version == other.version &&
         api == other.api && wireless == other.wireless && bootId == other.bootId;
}

std::filesystem::path ExecutablePath() {
  std::wstring path(32768, L'\0');
  const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (!length || length >= path.size()) return {};
  path.resize(length);
  return path;
}

Settings ReadSettings() {
  Settings settings;
  settings.chinese = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
  const auto config = PreferencesFile();
  std::error_code error;
  if (std::filesystem::is_regular_file(config, error)) {
    wchar_t device[512]{};
    GetPrivateProfileStringW(L"AudioShare", L"LastDevice", L"", device, ARRAYSIZE(device), config.c_str());
    settings.lastDevice = device;
    settings.automatic = GetPrivateProfileIntW(L"AudioShare", L"AutoConnect", 1, config.c_str()) != 0;
    settings.chinese = GetPrivateProfileIntW(L"AudioShare", L"Chinese", settings.chinese, config.c_str()) != 0;
    settings.oboe = GetPrivateProfileIntW(L"AudioShare", L"Oboe", 0, config.c_str()) != 0;
    settings.independentVolume = GetPrivateProfileIntW(L"AudioShare", L"IndependentVolume", 1, config.c_str()) != 0;
    settings.debug = GetPrivateProfileIntW(L"AudioShare", L"Debug", 0, config.c_str()) != 0;
    settings.wirelessFailover = GetPrivateProfileIntW(L"AudioShare", L"WirelessFailover", 0, config.c_str()) != 0;
    settings.minimizeToTray = GetPrivateProfileIntW(L"AudioShare", L"MinimizeToTray", 1, config.c_str()) != 0;
  } else if (!std::filesystem::exists(config, error) && !error) {
    SaveSettings(settings);
  }
  return settings;
}

void SaveSettings(const Settings& settings) {
  const auto file = PreferencesFile();
  WritePrivateProfileStringW(L"AudioShare", L"LastDevice", settings.lastDevice.c_str(), file.c_str());
  WritePrivateProfileStringW(L"AudioShare", L"AutoConnect", settings.automatic ? L"1" : L"0", file.c_str());
  WritePrivateProfileStringW(L"AudioShare", L"Chinese", settings.chinese ? L"1" : L"0", file.c_str());
  WritePrivateProfileStringW(L"AudioShare", L"Oboe", settings.oboe ? L"1" : L"0", file.c_str());
  WritePrivateProfileStringW(L"AudioShare", L"IndependentVolume", settings.independentVolume ? L"1" : L"0", file.c_str());
  WritePrivateProfileStringW(L"AudioShare", L"Debug", settings.debug ? L"1" : L"0", file.c_str());
  WritePrivateProfileStringW(L"AudioShare", L"WirelessFailover", settings.wirelessFailover ? L"1" : L"0", file.c_str());
  WritePrivateProfileStringW(L"AudioShare", L"MinimizeToTray", settings.minimizeToTray ? L"1" : L"0", file.c_str());
}

bool StartupEnabled() {
  wchar_t command[32768]{};
  DWORD bytes = sizeof(command);
  if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ,
                   nullptr, command, &bytes) != ERROR_SUCCESS) return false;
  const auto executable = WinQuote(ExecutablePath().wstring());
  return CompareStringOrdinal(command, -1, executable.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool SetStartup(bool enabled) {
  if (!enabled) {
    if (!StartupEnabled()) return true;
    const auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue);
    return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND;
  }
  const auto executable = ExecutablePath();
  if (executable.empty()) return false;
  const auto command = WinQuote(executable.wstring());
  HKEY key;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE,
                      nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
  const auto status = RegSetValueExW(key, kRunValue, 0, REG_SZ,
      reinterpret_cast<const BYTE*>(command.c_str()),
      static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
  return status == ERROR_SUCCESS;
}

Controller::Controller(HWND window, Settings settings) : window_(window),
    wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
    worker_([this, settings] { Run(settings); }) {}

Controller::~Controller() {
  stopping_ = true;
  SetEvent(wake_);
  worker_.join();
  CloseHandle(wake_);
}

Snapshot Controller::GetSnapshot() {
  std::lock_guard<std::mutex> lock(mutex_);
  Snapshot snapshot = snapshot_;
  snapshot_.error.clear();
  return snapshot;
}

void Controller::Connect(Device device) {
  std::lock_guard<std::mutex> lock(mutex_);
  connect_ = std::move(device);
  disconnect_ = false;
  SetEvent(wake_);
}

void Controller::ConnectRemote(std::wstring address) {
  std::lock_guard<std::mutex> lock(mutex_);
  remoteAddress_ = std::move(address);
  SetEvent(wake_);
}

void Controller::DevicesChanged() {
  std::lock_guard<std::mutex> lock(mutex_);
  devicesChanged_ = true;
  SetEvent(wake_);
}

void Controller::RefreshDevices() {
  std::lock_guard<std::mutex> lock(mutex_);
  refreshRequested_ = true;
  snapshot_.refreshingDevices = true;
  SetEvent(wake_);
}

void Controller::Disconnect() {
  std::lock_guard<std::mutex> lock(mutex_);
  disconnect_ = true;
  connect_.reset();
  SetEvent(wake_);
}

void Controller::Configure(const Settings& settings) {
  std::lock_guard<std::mutex> lock(mutex_);
  settings_ = settings;
  SetEvent(wake_);
}

void Controller::Run(Settings settings) {
  Snapshot state;
  auto publish = [&] {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (state.error.empty()) state.error = snapshot_.error;
      snapshot_ = state;
      if (refreshRequested_) snapshot_.refreshingDevices = true;
      state.error.clear();
    }
    PostMessageW(window_, kControllerUpdate, 0, 0);
  };
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  WSADATA winsock;
  const bool sockets = WSAStartup(MAKEWORD(2, 2), &winsock) == 0;
  try {
    Adb adb(ExecutablePath().parent_path(), stopping_);
    DebugLine(settings.debug, "AudioShare 2.2.2 debug session started");
    std::unique_ptr<Playback> playback;
    Clock::time_point nextWatch{}, listDeadline{};
    Clock::time_point retryAt{}, connectedAt{};
    std::optional<Device> retry;
    UsbFailover usbFailover = UsbFailover::inactive;
    Clock::time_point wirelessRetryAt{};
    std::optional<Device> returnUsb;
    bool triedUsbReturn = false;
    unsigned failures = 0;
    bool attempted = false;
    bool transportOffline = false;
    std::future<BackupProbe> backupProbe;
    unsigned backupAttempts = 0, backupGeneration = 0, probeGeneration = 0;
    Clock::time_point backupAt{};
    bool hadBackupRoute = false;
    const auto resetBackup = [&] {
      ++backupGeneration;
      backupAttempts = 0;
      backupAt = {};
    };
    while (!stopping_) {
      std::optional<Device> requested;
      std::optional<Device> fallbackUsb;
      std::wstring remote;
      bool manual = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (settings_) {
          settings.automatic = settings_->automatic;
          settings.chinese = settings_->chinese;
          settings.oboe = settings_->oboe;
          settings.independentVolume = settings_->independentVolume;
          if (settings_->debug && !settings.debug) DebugLine(true, "AudioShare 2.2.2 debug enabled");
          settings.debug = settings_->debug;
          if (settings.wirelessFailover != settings_->wirelessFailover) resetBackup();
          settings.wirelessFailover = settings_->wirelessFailover;
          if (!settings.wirelessFailover) {
            returnUsb.reset();
            if (usbFailover != UsbFailover::inactive && !settings.automatic) retry.reset();
            usbFailover = UsbFailover::inactive;
          }
          settings.minimizeToTray = settings_->minimizeToTray;
          if (!settings.automatic) settings.lastDevice.clear();
          settings_.reset();
          SaveSettings(settings);
        }
        if (disconnect_) {
          disconnect_ = false;
          retry.reset();
          usbFailover = UsbFailover::inactive;
          returnUsb.reset();
          failures = 0;
          settings.lastDevice.clear();
          SaveSettings(settings);
          state.status = Status::idle;
          state.active.clear();
        }
        requested.swap(connect_);
        remote.swap(remoteAddress_);
        if (devicesChanged_) {
          devicesChanged_ = false;
          if (!adb.Watching()) nextWatch = Clock::now();
        }
        if (refreshRequested_) {
          refreshRequested_ = false;
          state.refreshingDevices = true;
          adb.ResetWatch();
          nextWatch = Clock::now();
          resetBackup();
        }
        manual = requested.has_value();
      }
      if (manual) {
        retry.reset();
        usbFailover = UsbFailover::inactive;
        if (!playback || requested->id != playback->DeviceInfo().id) returnUsb.reset();
        failures = 0;
      }
      bool alive = playback && !transportOffline && playback->Alive();
      const bool routeChanged = alive && playback->RouteChanged();
      if (alive && !routeChanged && !requested && state.status == Status::connected) {
        const bool changed = playback->ReadStatus(state);
        alive = !playback->WirelessHeartbeatFailed();
        if (alive && changed) publish();
      }
      if (playback && (requested || state.status == Status::idle || !alive || routeChanged)) {
        const bool interrupted = !requested && state.status == Status::connected && (!alive || routeChanged);
        const auto device = playback->DeviceInfo();
        if (interrupted) {
          if (settings.automatic || routeChanged || (!device.wireless && settings.wirelessFailover)) {
            retry = device;
            usbFailover = UsbFailover::inactive;
            if (!routeChanged && !device.wireless && settings.wirelessFailover && !device.bootId.empty()) {
              usbFailover = transportOffline ? UsbFailover::ready : UsbFailover::waitingForList;
              wirelessRetryAt = {};
            }
            if (Clock::now() - connectedAt >= 30s) failures = 0;
            retryAt = Clock::now() + (routeChanged ? 500ms : 1000ms * (1 << std::min(failures++, 4U)));
            adb.ResetWatch();
            nextWatch = Clock::now();
          }
        }
        state.status = Status::idle;
        state.active.clear();
        attempted = false;
        state.totalDelayMs = -1;
        state.sendingAudio = false;
        state.backend = Backend::unknown;
        publish();
        if (interrupted && settings.debug) {
          const bool offline = transportOffline ||
              (usbFailover == UsbFailover::inactive && !routeChanged && !playback->WirelessHeartbeatFailed() && !stopping_ &&
               adb.On(device, {L"get-state"}, 900ms).output != "device");
          DebugLine(true, routeChanged ? "output route changed"
              : (device.wireless ? "wireless playback lost: " : "USB playback lost: ")
                  + std::string(offline ? "ADB transport offline" : playback->FailureReason()));
        }
        playback.reset();
        transportOffline = false;
        hadBackupRoute = false;
        resetBackup();
      }
      adb.DrainServerOutput();
      if (!remote.empty()) {
        state.connectingRemote = true;
        publish();
        if (adb.EnsureServer()) {
          const auto result = adb.ConnectRemote(remote);
          if (result.code != 0 || (result.output.find("connected to ") != 0 &&
                                  result.output.find("already connected to ") != 0)) {
            state.error = Wide(result.output.empty() ? "Remote ADB connection failed." : result.output);
          }
        } else {
          state.error = L"Could not start the local ADB server.";
        }
        state.connectingRemote = false;
        if (!adb.Watching()) nextWatch = Clock::now();
        publish();
      }
      if (!requested) {
        if (!adb.Watching() && Clock::now() >= nextWatch) {
          if (adb.EnsureServer() && adb.StartWatch()) {
            listDeadline = Clock::now() + 2s;
          } else {
            listDeadline = {};
            nextWatch = Clock::now() + 1s;
            if (!state.scanned || state.refreshingDevices || !state.devices.empty()) {
              state.scanned = true;
              state.refreshingDevices = false;
              state.devices.clear();
              publish();
            }
          }
        }
        if (auto listing = adb.DeviceChanges()) {
          listDeadline = {};
          auto devices = Discover(adb, *listing, state.devices);
          transportOffline = playback && std::none_of(devices.begin(), devices.end(), [&](const Device& device) {
            return device.id == state.active;
          });
          const bool changed = !state.scanned || state.refreshingDevices || devices != state.devices;
          state.devices = std::move(devices);
          state.refreshingDevices = false;
          state.scanned = true;
          if (usbFailover == UsbFailover::waitingForList) usbFailover = UsbFailover::ready;
          const auto previous = std::find_if(state.devices.begin(), state.devices.end(),
              [&](const Device& device) { return device.id == settings.lastDevice; });
          if (previous == state.devices.end()) attempted = false;
          else if (settings.automatic && !attempted && !playback && !retry) requested = *previous;
          if (changed) publish();
        } else if (listDeadline != Clock::time_point{} && Clock::now() >= listDeadline) {
          adb.ResetWatch();
          listDeadline = {};
          nextWatch = Clock::now() + 1s;
          state.scanned = true;
          state.refreshingDevices = false;
          publish();
        }
      }
      if (!requested && !playback && retry && usbFailover != UsbFailover::waitingForList) {
        const auto matches = [&](const Device& device) {
          return retry->bootId.empty() || (!device.bootId.empty() && retry->bootId == device.bootId);
        };
        auto candidate = std::find_if(state.devices.begin(), state.devices.end(),
            [&](const Device& device) { return device.id == retry->id; });
        const auto now = Clock::now();
        if (candidate == state.devices.end() && usbFailover == UsbFailover::ready) {
          const auto wireless = std::find_if(state.devices.begin(), state.devices.end(),
              [&](const Device& device) { return device.wireless && matches(device); });
          if (wireless == state.devices.end()) {
            wirelessRetryAt = {};
          } else if (now >= wirelessRetryAt) {
            fallbackUsb = *retry;
            requested = *wireless;
          }
        } else if (now >= retryAt) {
          if (candidate != state.devices.end()) {
            // A fixed USB serial may be rediscovered after a reboot.
            if (!candidate->wireless || matches(*candidate)) requested = *candidate;
          } else if (retry->wireless && settings.automatic && adb.EnsureServer()) {
            adb.ConnectRemote(retry->id);
          }
          retryAt = Clock::now() + 1000ms * (1 << std::min(failures++, 4U));
        }
      }
      if (!requested && playback && !transportOffline && returnUsb && settings.wirelessFailover &&
          state.status == Status::connected && playback->DeviceInfo().wireless &&
          playback->DeviceInfo().bootId == returnUsb->bootId) {
        const auto recovered = std::find_if(state.devices.begin(), state.devices.end(), [&](const Device& device) {
          return !device.wireless && device.id == returnUsb->id && device.bootId == returnUsb->bootId;
        });
        if (recovered == state.devices.end()) {
          triedUsbReturn = false;
        } else if (!triedUsbReturn) {
          triedUsbReturn = true;
          requested = *recovered;
          retry = playback->DeviceInfo();
          usbFailover = UsbFailover::inactive;
          retryAt = Clock::now() + 1s;
          DebugLine(settings.debug, "USB recovered; switching back from wireless");
        }
      }
      if (requested && !stopping_) {
        attempted = true;
        state.active = requested->id;
        state.status = Status::connecting;
        state.backend = Backend::unknown;
        state.totalDelayMs = -1;
        state.sendingAudio = false;
        publish();
        try {
          if (!sockets || FAILED(com)) throw std::runtime_error("Could not initialize Windows audio and sockets.");
          playback.reset();
          playback = std::make_unique<Playback>(adb, *requested);
          playback->Start(settings, stopping_, state);
          settings.lastDevice = requested->id;
          SaveSettings(settings);
          state.status = Status::connected;
          connectedAt = Clock::now();
          retry.reset();
          usbFailover = UsbFailover::inactive;
          if (fallbackUsb) {
            returnUsb = std::move(fallbackUsb);
            triedUsbReturn = false;
          } else if (!requested->wireless) {
            returnUsb.reset();
          }
          resetBackup();
        } catch (const std::exception& error) {
          playback.reset();
          state.active.clear();
          state.status = Status::idle;
          DebugLine(settings.debug, "playback connection failed");
          if (fallbackUsb) wirelessRetryAt = Clock::now() + 1s;
          if (!manual && !retry && settings.automatic) {
            retry = *requested;
            retryAt = Clock::now() + 2s;
          }
          if (manual && !stopping_) state.error = Wide(error.what());
        }
        publish();
      }
      if (backupProbe.valid() && backupProbe.wait_for(0ms) == std::future_status::ready) {
        const auto result = backupProbe.get();
        if (probeGeneration == backupGeneration) {
          if (result == BackupProbe::retry) {
            backupAt = Clock::now() + (backupAttempts == 1 ? 5s : 20s);
          } else {
            backupAttempts = 3;
          }
          DebugLine(settings.debug, result == BackupProbe::ready ? "wireless backup verified" :
              result == BackupProbe::unavailable ? "wireless backup rejected" : "wireless backup unavailable");
        }
      }
      if (playback && state.status == Status::connected && settings.wirelessFailover) {
        const auto& usb = playback->DeviceInfo();
        if (!usb.wireless && !usb.bootId.empty()) {
          const bool hasBackup = std::any_of(state.devices.begin(), state.devices.end(), [&](const Device& device) {
            return device.wireless && device.bootId == usb.bootId;
          });
          if (hadBackupRoute && !hasBackup) resetBackup();
          hadBackupRoute = hasBackup;
          if (!hasBackup && !backupProbe.valid() && backupAttempts < 3 && Clock::now() >= backupAt) {
            ++backupAttempts;
            probeGeneration = backupGeneration;
            backupProbe = std::async(std::launch::async, [&adb, usb] { return PrepareWirelessBackup(adb, usb); });
          }
        }
      } else {
        hadBackupRoute = false;
      }
      debugLog.FlushIfDue();
      if (!transportOffline) {
        WaitForSingleObject(wake_, playback ? (playback->CalibratingClock() ? 2 : 50) : 150);
      }
    }
  } catch (const std::exception& error) {
    state.scanned = true;
    state.refreshingDevices = false;
    state.error = Wide(error.what());
    publish();
  }
  debugLog.Flush();
  if (sockets) WSACleanup();
  if (SUCCEEDED(com)) CoUninitialize();
}
