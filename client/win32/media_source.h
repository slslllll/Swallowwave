#pragma once

#include <appmodel.h>
#include <asyncinfo.h>
#include <roapi.h>
#include <winstring.h>
#include <cstring>
#include <memory>
#include <string>

namespace {
// The initial slots of the WinRT media-session interfaces, as defined in Windows metadata.
struct MediaAsync : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE PutCompleted(IUnknown*) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetCompleted(IUnknown**) = 0;
  virtual HRESULT STDMETHODCALLTYPE Result(void**) = 0;
};
struct MediaSession : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE SourceId(HSTRING*) = 0;
  virtual HRESULT STDMETHODCALLTYPE Properties(MediaAsync**) = 0;
  virtual HRESULT STDMETHODCALLTYPE Timeline(IInspectable**) = 0;
  virtual HRESULT STDMETHODCALLTYPE Playback(IInspectable**) = 0;
};
struct MediaManager : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Current(MediaSession**) = 0;
};
struct MediaFactory : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Request(MediaAsync**) = 0;
};
struct MediaPlayback : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Controls(IInspectable**) = 0;
  virtual HRESULT STDMETHODCALLTYPE State(INT32*) = 0;
};
struct MediaProperties : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Title(HSTRING*) = 0;
  virtual HRESULT STDMETHODCALLTYPE Subtitle(HSTRING*) = 0;
  virtual HRESULT STDMETHODCALLTYPE AlbumArtist(HSTRING*) = 0;
  virtual HRESULT STDMETHODCALLTYPE Artist(HSTRING*) = 0;
  virtual HRESULT STDMETHODCALLTYPE Album(HSTRING*) = 0;
  virtual HRESULT STDMETHODCALLTYPE Track(INT32*) = 0;
};
struct MediaTimeline : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Start(INT64*) = 0;
  virtual HRESULT STDMETHODCALLTYPE End(INT64*) = 0;
  virtual HRESULT STDMETHODCALLTYPE MinSeek(INT64*) = 0;
  virtual HRESULT STDMETHODCALLTYPE MaxSeek(INT64*) = 0;
  virtual HRESULT STDMETHODCALLTYPE Position(INT64*) = 0;
};
struct ReleaseInterface {
  void operator()(IUnknown* object) const { object->Release(); }
};
template<typename T> using MediaPtr = std::unique_ptr<T, ReleaseInterface>;

class MediaSource {
 public:
  struct State {
    bool paused = false;
    bool playing = false;
    bool changed = false;
  };

  ~MediaSource() {
    propertyRequest_.reset();
    managerRequest_.reset();
    manager_.reset();
    if (initialized_) uninitialize_();
  }

  State Sample(DWORD pid) {
    if (!attempted_) Initialize();
    if (managerRequest_) Collect(managerRequest_, manager_);
    if (!manager_ || !pid) return {};
    MediaSession* current = nullptr;
    if (FAILED(manager_->Current(&current)) || !current) return {};
    MediaPtr<MediaSession> session(current);
    HSTRING identity = nullptr;
    if (FAILED(session->SourceId(&identity))) return {};
    auto id = ReadString(identity);
    if (pid != pid_ || id != id_) {
      pid_ = pid;
      id_ = id;
      matches_ = Matches(pid, id);
      propertyRequest_.reset();
      track_.clear();
      nextProperties_ = 0;
    }
    if (!matches_) return {};
    IInspectable* playback = nullptr;
    INT32 status = -1;
    if (SUCCEEDED(session->Playback(&playback)) && playback) {
      MediaPtr<MediaPlayback> info(static_cast<MediaPlayback*>(playback));
      info->State(&status);
    }
    State result{status == 3 || status == 5, status == 4, false};
    MediaPtr<MediaProperties> properties;
    if (propertyRequest_) Collect(propertyRequest_, properties);
    if (properties) {
      HSTRING title = nullptr, artist = nullptr, album = nullptr;
      INT32 number = 0;
      properties->Title(&title);
      properties->Artist(&artist);
      properties->Album(&album);
      properties->Track(&number);
      auto name = ReadString(title);
      auto performer = ReadString(artist);
      auto release = ReadString(album);
      if (!name.empty() && (!performer.empty() || !release.empty() || number > 0)) {
        const auto key = name + L"\n" + performer + L"\n" + release + L"\n" + std::to_wstring(number);
        INT64 position = -1;
        IInspectable* timeline = nullptr;
        if (SUCCEEDED(session->Timeline(&timeline)) && timeline) {
          MediaPtr<MediaTimeline> timing(static_cast<MediaTimeline*>(timeline));
          timing->Position(&position);
        }
        result.changed = result.playing && !track_.empty() && key != track_
            && position >= 0 && position <= 40000000;
        track_ = key;
      }
    }
    const auto now = GetTickCount64();
    if (!propertyRequest_ && now >= nextProperties_) {
      MediaAsync* request = nullptr;
      if (SUCCEEDED(session->Properties(&request))) propertyRequest_.reset(request);
      nextProperties_ = now + 800;
    }
    return result;
  }

 private:
  template<typename T>
  static void Collect(MediaPtr<MediaAsync>& request, MediaPtr<T>& value) {
    IAsyncInfo* info = nullptr;
    if (FAILED(request->QueryInterface(IID_PPV_ARGS(&info)))) {
      request.reset();
      return;
    }
    MediaPtr<IAsyncInfo> holder(info);
    AsyncStatus status;
    if (FAILED(info->get_Status(&status)) || status == AsyncStatus::Started) return;
    T* result = nullptr;
    if (status == AsyncStatus::Completed &&
        SUCCEEDED(request->Result(reinterpret_cast<void**>(&result)))) value.reset(result);
    request.reset();
  }

  template<typename T>
  static void Load(HMODULE module, T& function, const char* name) {
    const auto symbol = GetProcAddress(module, name);
    static_assert(sizeof(symbol) == sizeof(function));
    memcpy(&function, &symbol, sizeof(function));
  }

  void Initialize() {
    attempted_ = true;
    const auto module = GetModuleHandleW(L"combase.dll");
    if (!module) return;
    decltype(&RoInitialize) initialize = nullptr;
    decltype(&RoGetActivationFactory) factory = nullptr;
    decltype(&WindowsCreateStringReference) reference = nullptr;
    Load(module, initialize, "RoInitialize");
    Load(module, uninitialize_, "RoUninitialize");
    Load(module, factory, "RoGetActivationFactory");
    Load(module, reference, "WindowsCreateStringReference");
    Load(module, raw_, "WindowsGetStringRawBuffer");
    Load(module, delete_, "WindowsDeleteString");
    if (!initialize || !uninitialize_ || !factory || !reference || !raw_ || !delete_) return;
    initialized_ = SUCCEEDED(initialize(RO_INIT_MULTITHREADED));
    if (!initialized_) return;
    constexpr wchar_t name[] = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";
    constexpr GUID iid{0x2050c4ee, 0x11a0, 0x57de, {0xae, 0xd7, 0xc9, 0x7c, 0x70, 0x33, 0x82, 0x45}};
    HSTRING_HEADER header{};
    HSTRING type = nullptr;
    MediaFactory* activation = nullptr;
    if (FAILED(reference(name, ARRAYSIZE(name) - 1, &header, &type)) ||
        FAILED(factory(type, iid, reinterpret_cast<void**>(&activation)))) return;
    MediaPtr<MediaFactory> holder(activation);
    MediaAsync* request = nullptr;
    if (SUCCEEDED(activation->Request(&request))) managerRequest_.reset(request);
  }

  std::wstring ReadString(HSTRING text) const {
    if (!text) return {};
    UINT32 length = 0;
    const auto data = raw_(text, &length);
    std::wstring result(data, length);
    delete_(text);
    return result;
  }

  static bool Matches(DWORD pid, const std::wstring& id) {
    if (id.empty()) return false;
    const auto close = [](void* handle) { CloseHandle(handle); };
    std::unique_ptr<void, decltype(close)> process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid), close);
    if (!process) return false;
    wchar_t model[1024];
    UINT32 size = ARRAYSIZE(model);
    if (GetApplicationUserModelId(process.get(), &size, model) == ERROR_SUCCESS &&
        CompareStringOrdinal(model, -1, id.c_str(), -1, TRUE) == CSTR_EQUAL) return true;
    DWORD length = ARRAYSIZE(model);
    return QueryFullProcessImageNameW(process.get(), 0, model, &length) &&
        CompareStringOrdinal(model, static_cast<int>(length), id.c_str(), -1, TRUE) == CSTR_EQUAL;
  }

  bool attempted_ = false, initialized_ = false, matches_ = false;
  DWORD pid_ = 0;
  std::wstring id_, track_;
  ULONGLONG nextProperties_ = 0;
  decltype(&RoUninitialize) uninitialize_ = nullptr;
  decltype(&WindowsGetStringRawBuffer) raw_ = nullptr;
  decltype(&WindowsDeleteString) delete_ = nullptr;
  MediaPtr<MediaAsync> managerRequest_, propertyRequest_;
  MediaPtr<MediaManager> manager_;
};
}
