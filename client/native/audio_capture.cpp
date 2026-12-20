#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

static IMMDeviceEnumerator* g_pEnumerator = NULL;
static IAudioClient* g_pAudioClient = NULL;
static IAudioCaptureClient* g_pCaptureClient = NULL;
static HANDLE g_hCaptureThread = NULL;
static HANDLE g_hListenThread = NULL;
static HANDLE g_hCaptureEvent = NULL;
static std::atomic<bool> g_bRunning{false};
static std::atomic<bool> g_bListening{false};
static int g_nChannels = 2;
static BOOL g_bPcmOutput = FALSE;
static bool g_captureStarted = false;
static bool g_timedPcm = false;
static bool g_formatSent = false;

extern "C" void AudioCapture_EnableTimedPcm(bool enable) {
    g_timedPcm = enable;
}
static bool g_applyPcVolume = false;
static UINT32 g_nSampleRate = 48000;
struct CaptureAnchor {
    UINT64 firstFrame;
    UINT32 frames;
    UINT32 sampleRate;
    UINT64 qpc100ns;
};
static std::array<CaptureAnchor, 1024> g_anchors{};
static size_t g_anchorNext = 0;
static size_t g_anchorCount = 0;
static std::mutex g_anchorMutex;
static std::atomic<ULONGLONG> g_lastAudibleSend{0};
static std::atomic<UINT64> g_sourceFramesSent{0};
static std::atomic<unsigned> g_queueWaitUs{0};

extern "C" unsigned AudioCapture_TakeQueueWaitUs() {
    return g_queueWaitUs.exchange(0, std::memory_order_relaxed);
}

static std::atomic<unsigned> g_captureDiscontinuities{0};

extern "C" unsigned AudioCapture_TakeDiscontinuities() {
    return g_captureDiscontinuities.exchange(0, std::memory_order_relaxed);
}

extern "C" UINT64 AudioCapture_SentFrames() {
    return g_sourceFramesSent.load(std::memory_order_relaxed);
}

extern "C" UINT64 AudioCapture_DefaultRoute() {
    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                 IID_PPV_ARGS(&enumerator)))) return 0;
    IMMDevice* output = nullptr;
    const HRESULT found = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &output);
    enumerator->Release();
    if (FAILED(found)) return 0;
    LPWSTR id = nullptr;
    const HRESULT result = output->GetId(&id);
    output->Release();
    if (FAILED(result) || !id) return 0;
    UINT64 fingerprint = 14695981039346656037ULL;
    for (const wchar_t* item = id; *item; ++item) fingerprint = (fingerprint ^ *item) * 1099511628211ULL;
    CoTaskMemFree(id);
    return fingerprint;
}

class SourceEvents final : public IAudioSessionEvents, public IAudioSessionNotification {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** result) override {
        if (id == __uuidof(IUnknown) || id == __uuidof(IAudioSessionEvents))
            *result = static_cast<IAudioSessionEvents*>(this);
        else if (id == __uuidof(IAudioSessionNotification))
            *result = static_cast<IAudioSessionNotification*>(this);
        else {
            *result = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override { return Changed(); }
    HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason) override { return Changed(); }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl*) override { return Changed(); }
    HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float, BOOL, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float[], DWORD, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }

    std::atomic<bool> changed{true};
private:
    HRESULT Changed() {
        changed.store(true);
        return S_OK;
    }
    std::atomic<ULONG> references_{1};
};

struct SourceMonitor {
    SourceEvents* events = new (std::nothrow) SourceEvents;
    std::vector<IAudioSessionManager2*> managers;
    std::vector<IAudioSessionControl*> controls;

    void Clear() {
        for (auto* control : controls) {
            control->UnregisterAudioSessionNotification(events);
            control->Release();
        }
        for (auto* manager : managers) {
            manager->UnregisterSessionNotification(events);
            manager->Release();
        }
        controls.clear();
        managers.clear();
    }
    ~SourceMonitor() {
        Clear();
        if (events) events->Release();
    }
};

extern "C" void* AudioCapture_CreateSourceMonitor() {
    return new (std::nothrow) SourceMonitor;
}

extern "C" void AudioCapture_DestroySourceMonitor(void* monitor) {
    delete static_cast<SourceMonitor*>(monitor);
}

extern "C" bool AudioCapture_SourceChanged(void* monitor) {
    auto* source = static_cast<SourceMonitor*>(monitor);
    return source && source->events && source->events->changed.exchange(false);
}

// Active audio sessions can be rendering a deliberate stretch of silence.
extern "C" int AudioCapture_SourceState(DWORD* soleProcess, void* monitor = nullptr, bool* systemSound = nullptr) {
    auto* source = static_cast<SourceMonitor*>(monitor);
    if (source && !source->events) source = nullptr;
    if (source) source->Clear();
    *soleProcess = 0;
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDeviceCollection* devices = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator)))) return -1;
    const HRESULT result = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices);
    enumerator->Release();
    if (FAILED(result)) return -1;
    UINT count = 0;
    bool known = SUCCEEDED(devices->GetCount(&count));
    bool running = false;
    DWORD owner = 0;
    bool exclusive = true;
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* device = nullptr;
        IAudioSessionManager2* manager = nullptr;
        IAudioSessionEnumerator* sessions = nullptr;
        int sessionCount = 0;
        if (FAILED(devices->Item(i, &device)) ||
            FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(&manager)))) {
            known = false;
        } else {
            if (source && SUCCEEDED(manager->RegisterSessionNotification(source->events))) {
                source->managers.push_back(manager);
                manager->AddRef();
            }
            if (FAILED(manager->GetSessionEnumerator(&sessions)) || FAILED(sessions->GetCount(&sessionCount))) known = false;
        }
        for (int j = 0; j < sessionCount; ++j) {
            IAudioSessionControl* control = nullptr;
            AudioSessionState state;
            if (SUCCEEDED(sessions->GetSession(j, &control)) && source &&
                SUCCEEDED(control->RegisterAudioSessionNotification(source->events))) {
                source->controls.push_back(control);
                control->AddRef();
            }
            if (!control || FAILED(control->GetState(&state))) known = false;
            else if (state == AudioSessionStateActive) {
                running = true;
                IAudioSessionControl2* identified = nullptr;
                DWORD pid = 0;
                if (SUCCEEDED(control->QueryInterface(IID_PPV_ARGS(&identified)))) {
                    if (identified->GetProcessId(&pid) != S_OK) pid = 0;
                    const bool system = identified->IsSystemSoundsSession() == S_OK;
                    identified->Release();
                    if (system) {
                        if (systemSound) *systemSound = true;
                        control->Release();
                        continue;
                    }
                }
                if (!pid || (owner && owner != pid)) exclusive = false;
                if (pid) owner = pid;
            }
            if (control) control->Release();
        }
        if (sessions) sessions->Release();
        if (manager) manager->Release();
        if (device) device->Release();
    }
    devices->Release();
    if (known && exclusive) *soleProcess = owner;
    return running ? 1 : known ? 0 : -1;
}

extern "C" UINT64 AudioCapture_Clock100ns() {
    LARGE_INTEGER counter{}, frequency{};
    if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&frequency)) return 0;
    return counter.QuadPart / frequency.QuadPart * 10000000ULL +
           counter.QuadPart % frequency.QuadPart * 10000000ULL / frequency.QuadPart;
}

extern "C" int AudioCapture_PlaybackDelayMs(UINT64 consumedFrames, UINT64 playedAt100ns) {
    if (consumedFrames == 0 || playedAt100ns == 0) return -1;
    const auto frame = consumedFrames - 1;
    std::lock_guard<std::mutex> lock(g_anchorMutex);
    for (size_t i = 0; i < g_anchorCount; ++i) {
        const auto& anchor = g_anchors[(g_anchorNext + g_anchors.size() - 1 - i) % g_anchors.size()];
        if (frame >= anchor.firstFrame + anchor.frames) break;
        if (frame < anchor.firstFrame) continue;
        const auto captured = anchor.qpc100ns + (frame - anchor.firstFrame) * 10000000ULL / anchor.sampleRate;
        if (playedAt100ns < captured) return captured - playedAt100ns <= 100000ULL ? 0 : -1;
        return static_cast<int>((playedAt100ns - captured) / 10000ULL);
    }
    return -1;
}

extern "C" bool AudioCapture_IsSendingAudio() {
    const auto last = g_lastAudibleSend.load(std::memory_order_relaxed);
    return last != 0 && GetTickCount64() - last < 750;
}

static std::atomic<SOCKET> g_listenSocket{INVALID_SOCKET};
static std::atomic<SOCKET> g_clientSocket{INVALID_SOCKET};
static BOOL g_bWsaInitialized = FALSE;
static std::atomic<bool> g_bConnected{false};
static char g_connectCodeBuf[256] = {0};

// 8 KiB holds around 43 ms of stereo PCM16 at 48 kHz.
static const int kSocketAudioBufferBytes = 8 * 1024;
static const DWORD kSendTimeoutMs = 250;
static const DWORD kHandshakeTimeoutMs = 5000;
// Event-driven on current Windows. Poll as a fallback if an older endpoint does not signal.
static const DWORD kCaptureFallbackPollMs = 20;

class PcVolume {
public:
    explicit PcVolume(bool enabled) : enabled_(enabled) {
        if (!enabled_) return;
        initialized_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        if (initialized_) CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            IID_PPV_ARGS(&devices_));
    }
    ~PcVolume() {
        if (endpoint_) endpoint_->Release();
        if (devices_) devices_->Release();
        if (initialized_) CoUninitialize();
    }

    float Gain() {
        if (!enabled_) return 1.0f;
        const auto now = GetTickCount64();
        if (now < nextRead_) return gain_;
        nextRead_ = now + 50;
        if (devices_ && now >= nextEndpoint_) {
            nextEndpoint_ = now + 500;
            IMMDevice* device = nullptr;
            LPWSTR id = nullptr;
            devices_->GetDefaultAudioEndpoint(eRender, eConsole, &device);
            if (device) device->GetId(&id);
            if (!id || !endpoint_ || endpointId_ != id) {
                if (endpoint_) endpoint_->Release();
                endpoint_ = nullptr;
                endpointId_ = id ? id : L"";
                if (id) device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(&endpoint_));
            }
            CoTaskMemFree(id);
            if (device) device->Release();
        }
        BOOL muted = FALSE;
        float scalar = 0.0f, decibels = 0.0f;
        gain_ = endpoint_ && SUCCEEDED(endpoint_->GetMute(&muted)) && !muted &&
                SUCCEEDED(endpoint_->GetMasterVolumeLevelScalar(&scalar)) && scalar > 0.0f &&
                SUCCEEDED(endpoint_->GetMasterVolumeLevel(&decibels))
            ? std::min(1.0f, std::pow(10.0f, decibels / 20.0f)) : 0.0f;
        return gain_;
    }
private:
    bool enabled_, initialized_ = false;
    IMMDeviceEnumerator* devices_ = nullptr;
    IAudioEndpointVolume* endpoint_ = nullptr;
    std::wstring endpointId_;
    ULONGLONG nextRead_ = 0, nextEndpoint_ = 0;
    float gain_ = 0.0f;
};

// Callback to notify Dart that a client connected (passes connectCode)
typedef void (*ConnectCallback)(const char* connectCode);
static ConnectCallback g_connectCallback = NULL;

const CLSID CLSID_MMDeviceEnumerator_Local = __uuidof(MMDeviceEnumerator);
const IID IID_IMMDeviceEnumerator_Local = __uuidof(IMMDeviceEnumerator);
const IID IID_IAudioClient_Local = __uuidof(IAudioClient);
const IID IID_IAudioCaptureClient_Local = __uuidof(IAudioCaptureClient);
static constexpr GUID kPcmSubtype = {STATIC_KSDATAFORMAT_SUBTYPE_PCM};
static constexpr GUID kFloatSubtype = {STATIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT};

static bool SendAll(SOCKET socket, const char* data, int len) {
    const ULONGLONG started = GetTickCount64();
    while (len > 0) {
        int sent = send(socket, data, len, 0);
        if (sent <= 0) return false;
        data += sent;
        len -= sent;
        if (len > 0 && GetTickCount64() - started >= kSendTimeoutMs) return false;
    }
    return true;
}

extern "C" bool AudioCapture_SendFormat() {
    if (g_formatSent) return true;
    const SOCKET client = g_clientSocket;
    if (!g_bConnected || client == INVALID_SOCKET) return false;
    // [uint32 sampleRate LE][uint16 channels LE][uint16 bitsPerSample LE]
    BYTE header[8] = {0, 0, 0, 0, 2, 0, 16, 0};
    memcpy(header, &g_nSampleRate, sizeof(g_nSampleRate));
    g_formatSent = SendAll(client, reinterpret_cast<const char*>(header), sizeof(header));
    return g_formatSent;
}

// The timed transport keeps at most 240 ms in user space and preserves frame order.
// When the queue fills, downstream catch-up can still discard late frames using their timestamps.
class TimedSender {
public:
    TimedSender(SOCKET socket, int rate)
        : socket_(socket), rate_(rate), batchFrames_(std::max(1, rate / 100)), diagnostics_(DiagnosticsEnabled()) {
        for (auto& packet : queue_) packet.bytes.resize(kHeaderBytes + batchFrames_ * 4);
        worker_ = std::thread([this] { Run(); });
    }

    ~TimedSender() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            running_ = false;
        }
        changed_.notify_all();
        shutdown(socket_, SD_BOTH);
        worker_.join();
    }

    bool Send(const short* pcm, int frames, UINT64 first, UINT64 captured, bool audible) {
        for (int offset = 0; offset < frames;) {
            const auto count = static_cast<UINT32>(std::min(batchFrames_, frames - offset));
            const UINT64 sequence = first + offset;
            const UINT64 stamp = captured ? captured + offset * 10000000ULL / rate_ : 0;
            std::unique_lock<std::mutex> lock(mutex_);
            if (pending_ == queue_.size()) {
                const auto begin = AudioCapture_Clock100ns();
                changed_.wait(lock, [this] { return !running_ || pending_ < queue_.size(); });
                const auto elapsed = AudioCapture_Clock100ns() - begin;
                g_queueWaitUs.fetch_add(static_cast<unsigned>(elapsed / 10), std::memory_order_relaxed);
            }
            if (!running_) return false;
            auto& packet = queue_[(head_ + pending_) % queue_.size()];
            memcpy(packet.bytes.data(), &count, sizeof(count));
            memcpy(packet.bytes.data() + 4, &sequence, sizeof(sequence));
            memcpy(packet.bytes.data() + 12, &stamp, sizeof(stamp));
            memcpy(packet.bytes.data() + kHeaderBytes, pcm + offset * 2, count * 4);
            packet.length = kHeaderBytes + count * 4;
            packet.nextFrame = sequence + count;
            packet.audible = audible;
            packet.queuedAt = diagnostics_ ? GetTickCount64() : 0;
            ++pending_;
            offset += count;
            lock.unlock();
            changed_.notify_all();
        }
        return true;
    }

private:
    static constexpr int kHeaderBytes = 20;
    struct Packet {
        std::vector<char> bytes;
        int length = 0;
        UINT64 nextFrame = 0;
        ULONGLONG queuedAt = 0;
        bool audible = false;
    };

    static bool DiagnosticsEnabled() {
        wchar_t enabled[2]{};
        return GetEnvironmentVariableW(L"AUDIOSHARE_DIAGNOSTICS", enabled, 2) == 1 && enabled[0] == L'1';
    }

    void Run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (running_) {
            changed_.wait(lock, [this] { return !running_ || pending_ != 0; });
            if (!running_) break;
            const auto& packet = queue_[head_];
            lock.unlock();
            if (diagnostics_) {
                const auto now = GetTickCount64();
                if (now - packet.queuedAt >= 100 && now - lastWarning_ >= 1000) {
                    lastWarning_ = now;
                    const auto message = L"AudioShare: captured PCM waited " +
                        std::to_wstring(now - packet.queuedAt) + L" ms before send\n";
                    OutputDebugStringW(message.c_str());
                }
            }
            const bool sent = SendAll(socket_, packet.bytes.data(), packet.length);
            if (sent) {
                g_sourceFramesSent.store(packet.nextFrame, std::memory_order_relaxed);
                if (packet.audible) g_lastAudibleSend.store(GetTickCount64(), std::memory_order_relaxed);
            }
            lock.lock();
            head_ = (head_ + 1) % queue_.size();
            --pending_;
            if (!sent) {
                running_ = false;
                g_bConnected = false;
                shutdown(socket_, SD_BOTH);
            }
            changed_.notify_all();
        }
    }

    const SOCKET socket_;
    const int rate_, batchFrames_;
    const bool diagnostics_;
    ULONGLONG lastWarning_ = 0;
    std::array<Packet, 24> queue_;
    std::mutex mutex_;
    std::condition_variable changed_;
    size_t head_ = 0, pending_ = 0;
    bool running_ = true;
    std::thread worker_;
};

// ---- Listen thread: accepts incoming connection from Android via ADB tunnel ----
static DWORD WINAPI ListenThread(LPVOID) {
    if (!g_bListening) return 0;
    SOCKET client = accept(g_listenSocket, NULL, NULL);
    if (client == INVALID_SOCKET) return 1;
    g_clientSocket = client;
    if (!g_bListening) return 0;

    const int noDelay = 1;
    setsockopt(client, SOL_SOCKET, SO_SNDBUF, (const char*)&kSocketAudioBufferBytes,
        sizeof(kSocketAudioBufferBytes));
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
    if (setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&kSendTimeoutMs,
            sizeof(kSendTimeoutMs)) == SOCKET_ERROR ||
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&kHandshakeTimeoutMs,
            sizeof(kHandshakeTimeoutMs)) == SOCKET_ERROR) {
        shutdown(client, SD_BOTH);
        return 1;
    }

    char buf[256] = {};
    int n = recv(client, buf, sizeof(buf) - 1, 0);
    if (n <= 0 || !g_bListening) {
        shutdown(client, SD_BOTH);
        return 1;
    }
    memcpy(g_connectCodeBuf, buf, n + 1);
    g_bConnected = true;
    if (g_connectCallback) g_connectCallback(g_connectCodeBuf);
    return 0;
}

// ---- Capture thread: reads WASAPI audio, converts to stereo PCM16, sends via socket -----
static DWORD WINAPI CaptureThread(LPVOID) {
    PcVolume pcVolume(g_applyPcVolume);
    const bool sourceCom = g_timedPcm && !g_applyPcVolume
        && SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    HRESULT hr;
    UINT32 packetLength = 0;
    BYTE* pData;
    UINT32 numFramesAvailable;
    DWORD flags;
    DWORD taskIndex = 0;
    HANDLE capturePriority = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);

    // Pre-allocate output buffer: stereo PCM16, max 1 second
    const int kMaxFrames = 48000;
    short* outBuf = new short[kMaxFrames * 2];
    const SOCKET client = g_clientSocket;
    UINT64 streamFrame = 0;
    g_sourceFramesSent.store(0, std::memory_order_relaxed);
    g_queueWaitUs.store(0, std::memory_order_relaxed);
    g_captureDiscontinuities.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_anchorMutex);
        g_anchorNext = g_anchorCount = 0;
    }
    g_lastAudibleSend.store(0, std::memory_order_relaxed);

    bool connected = AudioCapture_SendFormat();
    bool awaitingFirstSource = g_timedPcm;
    bool firstPacket = true;

    std::unique_ptr<TimedSender> timedSender;
    if (connected && g_timedPcm) {
        try {
            timedSender = std::make_unique<TimedSender>(client, g_nSampleRate);
        } catch (const std::exception&) {
            connected = false;
        }
    }
    while (connected && g_bRunning) {
        DWORD signal = WaitForSingleObject(g_hCaptureEvent, kCaptureFallbackPollMs);
        if (!g_bRunning || (signal != WAIT_OBJECT_0 && signal != WAIT_TIMEOUT)) break;

        hr = g_pCaptureClient->GetNextPacketSize(&packetLength);
        if (FAILED(hr)) break;

        while (packetLength != 0 && g_bRunning) {
            UINT64 captureTime = 0;
            hr = g_pCaptureClient->GetBuffer(&pData, &numFramesAvailable, &flags, NULL, &captureTime);
            if (FAILED(hr)) break;
            if (!firstPacket && (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)) {
                g_captureDiscontinuities.fetch_add(1, std::memory_order_relaxed);
            }
            firstPacket = false;

            int nFrames = (int)numFramesAvailable;
            if (nFrames > kMaxFrames) nFrames = kMaxFrames;

            bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || pData == NULL;

            if (isSilent) {
                memset(outBuf, 0, nFrames * 2 * sizeof(short));
            } else if (g_bPcmOutput) {
                // WASAPI delivered PCM16 — extract first 2 channels if surround
                const short* src = (const short*)pData;
                if (g_nChannels == 2) {
                    memcpy(outBuf, src, nFrames * 2 * sizeof(short));
                } else {
                    for (int i = 0; i < nFrames; i++) {
                        outBuf[i * 2 + 0] = src[i * g_nChannels + 0]; // L
                        outBuf[i * 2 + 1] = src[i * g_nChannels + (g_nChannels > 1 ? 1 : 0)]; // R
                    }
                }
            } else {
                // WASAPI delivered float32 — convert to PCM16, downmix if surround
                const float* src = (const float*)pData;
                if (g_nChannels == 2) {
                    for (int i = 0; i < nFrames * 2; i++) {
                        float s = src[i];
                        if (s > 1.0f) s = 1.0f;
                        else if (s < -1.0f) s = -1.0f;
                        outBuf[i] = (short)(s * 32767.0f);
                    }
                } else {
                    for (int i = 0; i < nFrames; i++) {
                        float l = src[i * g_nChannels + 0];
                        float r = src[i * g_nChannels + (g_nChannels > 1 ? 1 : 0)];
                        if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                        if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                        outBuf[i * 2 + 0] = (short)(l * 32767.0f);
                        outBuf[i * 2 + 1] = (short)(r * 32767.0f);
                    }
                }
            }

            // Release WASAPI buffer immediately so the engine can continue capturing
            // while we do the network send (avoids DATA_DISCONTINUITY under load).
            hr = g_pCaptureClient->ReleaseBuffer(numFramesAvailable);
            if (FAILED(hr)) break;

            if (awaitingFirstSource && nFrames > 0) {
                // Elide only leading zero PCM while WASAPI confirms that no render session is active.
                // Once an active or unknown source is seen, preserve its original PCM timeline.
                const bool zero = isSilent || std::all_of(outBuf, outBuf + nFrames * 2,
                                                          [](short sample) { return sample == 0; });
                DWORD owner = 0;
                if (zero && AudioCapture_SourceState(&owner) == 0) {
                    hr = g_pCaptureClient->GetNextPacketSize(&packetLength);
                    if (FAILED(hr)) break;
                    continue;
                }
                awaitingFirstSource = false;
            }

            bool audible = false;
            if (!isSilent && nFrames > 0) {
                const float gain = pcVolume.Gain();
                const int samples = nFrames * 2;
                if (gain == 0.0f) {
                    memset(outBuf, 0, samples * sizeof(short));
                } else {
                    // An idle loopback stream can contain low-level quantization noise.
                    constexpr int kActivityRms = 16;
                    uint64_t energy = 0;
                    bool nonzero = false;
                    for (int i = 0; i < samples; ++i) {
                        const int sample = outBuf[i];
                        energy += sample * sample;
                        if (gain != 1.0f) outBuf[i] = static_cast<short>(sample * gain);
                        nonzero |= outBuf[i] != 0;
                    }
                    audible = nonzero && energy >= static_cast<uint64_t>(samples) * kActivityRms * kActivityRms;
                }
            }
            if (nFrames > 0 && captureTime != 0 && !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) {
                std::lock_guard<std::mutex> lock(g_anchorMutex);
                g_anchors[g_anchorNext] = {streamFrame, static_cast<UINT32>(nFrames), g_nSampleRate, captureTime};
                g_anchorNext = (g_anchorNext + 1) % g_anchors.size();
                g_anchorCount = std::min(g_anchorCount + 1, g_anchors.size());
            }
            if (timedSender) {
                const UINT64 stamp = flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR ? 0 : captureTime;
                connected = timedSender->Send(outBuf, nFrames, streamFrame, stamp, audible);
            } else {
                g_sourceFramesSent.store(streamFrame + nFrames, std::memory_order_relaxed);
                connected = SendAll(client, (const char*)outBuf, nFrames * 2 * (int)sizeof(short));
                if (audible) g_lastAudibleSend.store(GetTickCount64(), std::memory_order_relaxed);
            }
            streamFrame += nFrames;
            if (!connected) break;

            hr = g_pCaptureClient->GetNextPacketSize(&packetLength);
            if (FAILED(hr)) break;
        }
        if (FAILED(hr)) break;
    }

    if (client != INVALID_SOCKET) shutdown(client, SD_BOTH);
    g_bConnected = false;
    if (capturePriority) AvRevertMmThreadCharacteristics(capturePriority);
    delete[] outBuf;
    if (sourceCom) CoUninitialize();
    return 0;
}

extern "C" __declspec(dllexport) void AudioCapture_Cleanup();

namespace {
class LoopbackActivation final : public IActivateAudioInterfaceCompletionHandler {
public:
    LoopbackActivation() : ready_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~LoopbackActivation() {
        if (client_) client_->Release();
        if (ready_) CloseHandle(ready_);
    }
    HANDLE ready() const { return ready_; }
    IAudioClient* TakeClient() {
        auto* result = client_;
        client_ = nullptr;
        return result;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IActivateAudioInterfaceCompletionHandler) &&
                iid != __uuidof(IAgileObject)) return E_NOINTERFACE;
        *result = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (remaining == 0) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT result = E_FAIL;
        IUnknown* activated = nullptr;
        if (SUCCEEDED(operation->GetActivateResult(&result, &activated)) && SUCCEEDED(result) && activated) {
            activated->QueryInterface(IID_IAudioClient_Local, reinterpret_cast<void**>(&client_));
        }
        if (activated) activated->Release();
        SetEvent(ready_);
        return S_OK;
    }
private:
    const HANDLE ready_;
    std::atomic<ULONG> references_{1};
    IAudioClient* client_ = nullptr;
};

IAudioClient* ActivateProcessLoopback() {
    static const HMODULE module = LoadLibraryExW(L"mmdevapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto address = module ? GetProcAddress(module, "ActivateAudioInterfaceAsync") : nullptr;
    if (!address) return nullptr;
    decltype(&ActivateAudioInterfaceAsync) activate;
    static_assert(sizeof(activate) == sizeof(address));
    memcpy(&activate, &address, sizeof(activate));

    auto* completion = new (std::nothrow) LoopbackActivation;
    if (!completion) return nullptr;
    // ABI of AUDIOCLIENT_ACTIVATION_PARAMS, available since Windows build 20348.
    // Select process loopback and exclude this process tree from the system mix.
    struct {
        DWORD activationType;
        DWORD processId;
        DWORD loopbackMode;
    } settings{1, GetCurrentProcessId(), 1};
    PROPVARIANT params{};
    params.vt = VT_BLOB;
    params.blob.cbSize = sizeof(settings);
    params.blob.pBlobData = reinterpret_cast<BYTE*>(&settings);
    IActivateAudioInterfaceAsyncOperation* operation = nullptr;
    IAudioClient* client = nullptr;
    if (completion->ready() && SUCCEEDED(activate(L"VAD\\Process_Loopback", IID_IAudioClient_Local,
            &params, completion, &operation))) {
        if (WaitForSingleObject(completion->ready(), 5000) == WAIT_OBJECT_0) client = completion->TakeClient();
        operation->Release();
    }
    completion->Release();
    return client;
}

int FinishCaptureInitialization() {
    g_hCaptureEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_hCaptureEvent || FAILED(g_pAudioClient->SetEventHandle(g_hCaptureEvent)) ||
            FAILED(g_pAudioClient->GetService(IID_IAudioCaptureClient_Local, (void**)&g_pCaptureClient))) {
        AudioCapture_Cleanup();
        return 0;
    }
    return 1;
}
}

extern "C" int AudioCapture_InitializeIndependent() {
    g_pAudioClient = ActivateProcessLoopback();
    if (!g_pAudioClient) return 0;
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = 48000;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 4;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (FAILED(g_pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &format, nullptr))) {
        AudioCapture_Cleanup();
        return 0;
    }
    g_nChannels = format.nChannels;
    g_nSampleRate = format.nSamplesPerSec;
    g_bPcmOutput = TRUE;
    return FinishCaptureInitialization();
}

static bool IsMixFormat(const WAVEFORMATEX* format, WORD tag, const GUID& subtype,
                        WORD bitsPerSample) {
    if (format->nChannels == 0 || format->wBitsPerSample != bitsPerSample ||
        format->nBlockAlign != format->nChannels * (bitsPerSample / 8)) return false;
    if (format->wFormatTag == tag) return true;
    return format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) &&
        IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format)->SubFormat, subtype);
}

static int InitializeEndpointLoopback(bool followPcVolume) {
    g_nChannels = 2;
    g_bPcmOutput = FALSE;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return 0;
    if (hr == S_FALSE) CoUninitialize();

    hr = CoCreateInstance(CLSID_MMDeviceEnumerator_Local, NULL, CLSCTX_ALL,
        IID_IMMDeviceEnumerator_Local, (void**)&g_pEnumerator);
    if (FAILED(hr)) return 0;

    IMMDevice* pDevice = NULL;
    hr = g_pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice);
    if (FAILED(hr)) { g_pEnumerator->Release(); g_pEnumerator = NULL; return 0; }

    hr = pDevice->Activate(IID_IAudioClient_Local, CLSCTX_ALL, NULL, (void**)&g_pAudioClient);
    if (FAILED(hr)) { pDevice->Release(); AudioCapture_Cleanup(); return 0; }

    if (followPcVolume) {
        IAudioClient2* client = nullptr;
        if (SUCCEEDED(g_pAudioClient->QueryInterface(IID_PPV_ARGS(&client)))) {
            AudioClientProperties properties{};
            properties.cbSize = sizeof(properties);
            properties.eCategory = AudioCategory_Other;
            // AUDCLNT_STREAMOPTIONS_POST_VOLUME_LOOPBACK is absent from some SDK headers.
            properties.Options = static_cast<AUDCLNT_STREAMOPTIONS>(0x8);
            client->SetClientProperties(&properties);
            client->Release();
        }
    }

    WAVEFORMATEX* pwfx = NULL;
    hr = g_pAudioClient->GetMixFormat(&pwfx);
    if (FAILED(hr)) { pDevice->Release(); AudioCapture_Cleanup(); return 0; }

    // First attempt: request exactly what Android needs — stereo PCM16 at 48kHz.
    // WASAPI shared mode will resample/downmix from the device's native format.
    // This avoids sample-rate drift (e.g. 44.1kHz source -> 48kHz playback) that
    // causes periodic buffer underruns every ~2 seconds.
    WAVEFORMATEXTENSIBLE targetFmt = {};
    targetFmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    targetFmt.Format.nChannels = 2;
    targetFmt.Format.nSamplesPerSec = 48000;
    targetFmt.Format.wBitsPerSample = 16;
    targetFmt.Format.nBlockAlign = 2 * 2;
    targetFmt.Format.nAvgBytesPerSec = 48000 * 2 * 2;
    targetFmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    targetFmt.SubFormat = kPcmSubtype;
    targetFmt.Samples.wValidBitsPerSample = 16;
    targetFmt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

    const DWORD streamFlags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    hr = g_pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags,
        0, 0, (WAVEFORMATEX*)&targetFmt, NULL);
    if (SUCCEEDED(hr)) {
        g_nChannels = 2;
        g_nSampleRate = 48000;
        g_bPcmOutput = TRUE;
    } else {
        // Fallback: use the device's native mix format and do software conversion.
        g_nChannels = pwfx->nChannels;
        g_nSampleRate = pwfx->nSamplesPerSec;
        g_bPcmOutput = IsMixFormat(pwfx, WAVE_FORMAT_PCM, kPcmSubtype, 16);
        if (g_bPcmOutput || IsMixFormat(pwfx, WAVE_FORMAT_IEEE_FLOAT, kFloatSubtype, 32)) {
            hr = g_pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags,
                0, 0, pwfx, NULL);
        }
    }

    CoTaskMemFree(pwfx);
    pDevice->Release();

    if (FAILED(hr)) {
        AudioCapture_Cleanup();
        return 0;
    }

    return FinishCaptureInitialization();
}

extern "C" __declspec(dllexport) int AudioCapture_Initialize() {
    return InitializeEndpointLoopback(false);
}

extern "C" int AudioCapture_InitializeWithPcVolume() {
    if (!AudioCapture_InitializeIndependent()) return InitializeEndpointLoopback(true);
    g_applyPcVolume = true;
    return 1;
}

extern "C" __declspec(dllexport) void AudioCapture_Stop();

static bool JoinWorker(HANDLE& thread, DWORD timeout) {
    if (!thread) return true;
    if (WaitForSingleObject(thread, timeout) != WAIT_OBJECT_0) return false;
    CloseHandle(thread);
    thread = NULL;
    return true;
}

static void CloseClientSocket() {
    const SOCKET client = g_clientSocket.exchange(INVALID_SOCKET);
    if (client != INVALID_SOCKET) closesocket(client);
}

// Bind synchronously so a successful return means ADB can connect immediately.
extern "C" __declspec(dllexport) int AudioCapture_Listen(int port, ConnectCallback callback) {
    AudioCapture_Stop();
    if (!JoinWorker(g_hListenThread, 500) || !JoinWorker(g_hCaptureThread, 500)) return 0;
    CloseClientSocket();
    g_formatSent = false;

    if (!g_bWsaInitialized) {
        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) return 0;
        g_bWsaInitialized = TRUE;
    }

    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return 0;
    const int exclusive = 1;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&exclusive, sizeof(exclusive));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(listener, 1) == SOCKET_ERROR) {
        closesocket(listener);
        return 0;
    }

    g_listenSocket = listener;
    g_connectCallback = callback;
    g_bListening = true;
    g_hListenThread = CreateThread(NULL, 0, ListenThread, NULL, 0, NULL);
    if (!g_hListenThread) {
        AudioCapture_Stop();
        return 0;
    }
    return 1;
}

// Start audio capture (call after Listen accepted connection)
extern "C" __declspec(dllexport) int AudioCapture_Start() {
    if (!g_pAudioClient || !g_bConnected || g_hCaptureThread) return 0;

    if (g_captureStarted && FAILED(g_pAudioClient->Reset())) return 0;
    ResetEvent(g_hCaptureEvent);
    HRESULT hr = g_pAudioClient->Start();
    if (FAILED(hr)) return 0;
    g_captureStarted = true;

    g_bRunning = true;
    g_hCaptureThread = CreateThread(NULL, 0, CaptureThread, NULL, 0, NULL);
    if (!g_hCaptureThread) {
        g_bRunning = false;
        g_pAudioClient->Stop();
        return 0;
    }

    return 1;
}

extern "C" __declspec(dllexport) void AudioCapture_Stop() {
    g_bRunning = false;
    g_bListening = false;
    g_bConnected = false;
    const SOCKET listener = g_listenSocket.exchange(INVALID_SOCKET);
    if (listener != INVALID_SOCKET) closesocket(listener);
    const SOCKET client = g_clientSocket;
    if (client != INVALID_SOCKET) shutdown(client, SD_BOTH);
    if (g_hCaptureEvent) SetEvent(g_hCaptureEvent);
    if (g_pAudioClient && g_captureStarted) g_pAudioClient->Stop();
}

extern "C" __declspec(dllexport) void AudioCapture_Cleanup() {
    AudioCapture_Stop();

    JoinWorker(g_hListenThread, INFINITE);
    JoinWorker(g_hCaptureThread, INFINITE);
    CloseClientSocket();
    if (g_bWsaInitialized) {
        WSACleanup();
        g_bWsaInitialized = FALSE;
    }

    if (g_pCaptureClient) {
        g_pCaptureClient->Release();
        g_pCaptureClient = NULL;
    }
    if (g_pAudioClient) {
        g_pAudioClient->Release();
        g_pAudioClient = NULL;
    }
    g_captureStarted = false;
    g_formatSent = false;
    g_applyPcVolume = false;
    if (g_hCaptureEvent) {
        CloseHandle(g_hCaptureEvent);
        g_hCaptureEvent = NULL;
    }
    if (g_pEnumerator) {
        g_pEnumerator->Release();
        g_pEnumerator = NULL;
    }

    g_connectCallback = NULL;
    g_bConnected = false;
    g_connectCodeBuf[0] = '\0';
}

// Poll: returns 1 if a client has connected and provides the connect code
extern "C" __declspec(dllexport) int AudioCapture_IsConnected(char* outBuf, int bufSize) {
    if (!g_bConnected) return 0;
    if (outBuf && bufSize > 0) {
        int len = (int)strlen(g_connectCodeBuf);
        if (len >= bufSize) len = bufSize - 1;
        memcpy(outBuf, g_connectCodeBuf, len);
        outBuf[len] = '\0';
    }
    return 1;
}
