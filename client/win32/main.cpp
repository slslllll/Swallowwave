#include "controller.h"
#include "resource.h"

#include <commctrl.h>
#include <dbt.h>
#include <windowsx.h>
#include <shellapi.h>

#include <algorithm>
#include <cwchar>
#include <map>
#include <memory>

namespace {
constexpr wchar_t kMainClass[] = L"AudioShareNative";
constexpr wchar_t kDeviceClass[] = L"AudioShareDevicePanel";
constexpr int kAutomatic = 101, kStartup = 102, kLanguage = 103;
constexpr int kBackend = 104;
constexpr int kRemoteConnect = 105;
constexpr int kRefreshDevices = 106;
constexpr int kIndependentVolume = 107;
constexpr int kDebug = 108, kWirelessFailover = 109, kOpenLog = 110;
constexpr int kAdvanced = 111;
constexpr int kDivider = 112;
constexpr int kMinimizeToTray = 113;
constexpr int kDeviceFirst = 1000;
constexpr int kDeviceCommands = 3;
constexpr int kSettingsControlWidth = 206;
constexpr int kDeviceButtonGap = 8;
constexpr int kTransportWidth = 104;
constexpr UINT_PTR kLatencyTimer = 1;
constexpr UINT_PTR kRefreshTimer = 2;
constexpr UINT_PTR kSoundTimer = 3;
constexpr UINT kRefreshFrameMs = 90;
constexpr UINT kTrayCallback = WM_APP + 2;

struct Row {
  HWND kind, title, version, address, connect, reconnect, activity, separator;
  HWND unavailable;
};

bool SameDevice(const Device& left, const Device& right) {
  return left.id == right.id || (!left.bootId.empty() && left.bootId == right.bootId);
}

std::wstring DeviceKey(const Device& device) {
  return device.bootId.empty() ? L"transport:" + device.id : L"boot:" + device.bootId;
}

class Window {
 public:
  explicit Window(HINSTANCE instance) : instance_(instance), settings_(ReadSettings()) {}

  bool Open(int show) {
    WNDCLASSW cls{};
    cls.hInstance = instance_;
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    cls.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    cls.lpfnWndProc = &Window::WindowProcedure;
    cls.lpszClassName = kMainClass;
    cls.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APP));
    if (!RegisterClassW(&cls)) return false;
    cls.lpfnWndProc = &Window::DeviceProcedure;
    cls.lpszClassName = kDeviceClass;
    cls.hIcon = nullptr;
    if (!RegisterClassW(&cls)) return false;

    const UINT dpi = GetDpiForSystem();
    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX) | WS_CLIPCHILDREN;
    RECT bounds{0, 0, MulDiv(552, dpi, 96), MulDiv(620, dpi, 96)};
    AdjustWindowRectExForDpi(&bounds, style, FALSE, 0, dpi);
    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    HWND created = CreateWindowW(kMainClass, Text(L"音燕", L"Swallowwave"), style,
        area.left + (area.right - area.left - width) / 2,
        area.top + (area.bottom - area.top - height) / 2, width, height,
        nullptr, nullptr, instance_, this);
    if (!created) return false;
    ShowWindow(created, show);
    return true;
  }

  HWND Handle() const { return hwnd_; }
  bool ConnectOnEnter(const MSG& message) {
    if (message.hwnd != remoteAddress_ || message.message != WM_KEYDOWN || message.wParam != VK_RETURN) return false;
    if (!(message.lParam & (1L << 30))) Command(kRemoteConnect);
    return true;
  }

 private:
  const wchar_t* Text(const wchar_t* chinese, const wchar_t* english) const {
    return settings_.chinese ? chinese : english;
  }

  int Scaled(int pixels) const { return MulDiv(pixels, dpi_, 96); }

  HWND Control(HWND parent, const wchar_t* kind, DWORD style, int id = 0) {
    HWND control = CreateWindowW(kind, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | style,
        0, 0, 0, 0, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        instance_, nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    return control;
  }

  HFONT MakeFont(int points, int weight) const {
    return CreateFontW(-MulDiv(points, dpi_, 72), 0, 0, 0, weight,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  }

  void UpdateFont() {
    HFONT next = MakeFont(10, FW_NORMAL);
    if (!next) return;
    auto apply = [&](HWND control) {
      SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(next), TRUE);
    };
    for (HWND c : {refreshDevices_, remoteLabel_, remoteAddress_, remoteConnect_,
                   languageLabel_, language_, empty_, backendLabel_, backend_,
                   latency_, independentVolume_, automatic_, startup_, debug_, failover_,
                   minimizeToTray_, openLog_,
                   advanced_, deviceInfoHeading_, transportHeading_, tableSeparator_}) {
      if (c) apply(c);
    }
    for (const auto& row : rows_) {
      for (HWND c : {row.kind, row.title, row.version, row.address, row.connect, row.reconnect, row.activity,
                     row.unavailable}) {
        if (c) apply(c);
      }
    }
    if (font_) DeleteObject(font_);
    font_ = next;
    if (HFONT heading = MakeFont(13, FW_BOLD)) {
      for (HWND c : {devicesHeading_, settingsHeading_}) {
        if (c) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(heading), TRUE);
      }
      if (headingFont_) DeleteObject(headingFont_);
      headingFont_ = heading;
    }
  }

  void Initialize() {
    dpi_ = GetDpiForWindow(hwnd_);
    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    devicesHeading_ = Control(hwnd_, L"STATIC", SS_LEFT);
    refreshDevices_ = Control(hwnd_, L"BUTTON", BS_PUSHBUTTON | WS_TABSTOP, kRefreshDevices);
    latency_ = Control(hwnd_, L"STATIC", SS_RIGHT);
    devicesSeparator_ = Control(hwnd_, L"STATIC", SS_OWNERDRAW, kDivider);
    deviceInfoHeading_ = Control(hwnd_, L"STATIC", SS_LEFT | SS_CENTERIMAGE);
    transportHeading_ = Control(hwnd_, L"STATIC", SS_LEFT | SS_CENTERIMAGE);
    tableSeparator_ = Control(hwnd_, L"STATIC", SS_OWNERDRAW, kDivider);
    devicePanel_ = CreateWindowExW(WS_EX_CONTROLPARENT, kDeviceClass, L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 0, 0, hwnd_, nullptr,
        instance_, this);
    empty_ = Control(devicePanel_, L"STATIC", SS_LEFT);
    remoteSeparator_ = Control(hwnd_, L"STATIC", SS_OWNERDRAW, kDivider);
    remoteLabel_ = Control(hwnd_, L"STATIC", SS_LEFT | SS_CENTERIMAGE);
    remoteAddress_ = Control(hwnd_, L"EDIT", ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
    remoteConnect_ = Control(hwnd_, L"BUTTON", BS_PUSHBUTTON | WS_TABSTOP, kRemoteConnect);
    SendMessageW(remoteAddress_, EM_SETLIMITTEXT, 63, 0);
    settingsSeparator_ = Control(hwnd_, L"STATIC", SS_OWNERDRAW, kDivider);
    settingsHeading_ = Control(hwnd_, L"STATIC", SS_LEFT);
    const DWORD checkboxStyle = BS_AUTOCHECKBOX | BS_LEFTTEXT | BS_LEFT | WS_TABSTOP;
    automatic_ = Control(hwnd_, L"BUTTON", checkboxStyle, kAutomatic);
    startup_ = Control(hwnd_, L"BUTTON", checkboxStyle, kStartup);
    languageLabel_ = Control(hwnd_, L"STATIC", SS_LEFT | SS_CENTERIMAGE);
    language_ = Control(hwnd_, L"COMBOBOX", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, kLanguage);
    advanced_ = Control(hwnd_, L"BUTTON", BS_OWNERDRAW | WS_TABSTOP, kAdvanced);
    backendLabel_ = Control(hwnd_, L"STATIC", SS_LEFT | SS_CENTERIMAGE | SS_NOTIFY);
    backend_ = Control(hwnd_, L"BUTTON", BS_PUSHBUTTON | WS_TABSTOP, kBackend);
    independentVolume_ = Control(hwnd_, L"BUTTON", checkboxStyle, kIndependentVolume);
    failover_ = Control(hwnd_, L"BUTTON", checkboxStyle, kWirelessFailover);
    minimizeToTray_ = Control(hwnd_, L"BUTTON", checkboxStyle, kMinimizeToTray);
    settingsTooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT, hwnd_, nullptr, instance_, nullptr);
    TOOLINFOW tip{};
    tip.cbSize = sizeof(tip);
    tip.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    tip.hwnd = hwnd_;
    tip.lpszText = const_cast<wchar_t*>(L"");
    for (auto control : {independentVolume_, backendLabel_, failover_, minimizeToTray_}) {
      tip.uId = reinterpret_cast<UINT_PTR>(control);
      SendMessageW(settingsTooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tip));
    }
    SendMessageW(settingsTooltip_, TTM_SETMAXTIPWIDTH, 0, Scaled(330));
    openLog_ = Control(hwnd_, L"BUTTON", BS_PUSHBUTTON | WS_TABSTOP, kOpenLog);
    debug_ = Control(hwnd_, L"BUTTON", checkboxStyle, kDebug);
    SendMessageW(language_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"English"));
    SendMessageW(language_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"简体中文"));
    SendMessageW(language_, CB_SETCURSEL, settings_.chinese ? 1 : 0, 0);
    UpdateFont();
    SendMessageW(startup_, BM_SETCHECK, StartupEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    controller_ = std::make_unique<Controller>(hwnd_, settings_);
    Render();
    RenderLatency();
    Layout();
  }

  void Render() {
    SetWindowTextW(hwnd_, Text(L"音燕", L"Swallowwave"));
    SetWindowTextW(devicesHeading_, Text(L"设备", L"Devices"));
    SetWindowTextW(deviceInfoHeading_, Text(L"设备信息", L"Device information"));
    SetWindowTextW(transportHeading_, Text(L"连接方式", L"Connection"));
    SetWindowTextW(refreshDevices_, Text(L"刷新", L"Refresh"));
    SetWindowTextW(settingsHeading_, Text(L"设置", L"Settings"));
    SetWindowTextW(languageLabel_, Text(L"语言", L"Language"));
    SetWindowTextW(remoteLabel_, Text(L"连接无线ADB", L"Wireless ADB"));
    SendMessageW(remoteAddress_, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(Text(L"IP[:端口]，默认 5555", L"IP[:port], default 5555")));
    SetWindowTextW(remoteConnect_, state_.connectingRemote ? Text(L"连接中…", L"Connecting…")
                                                            : Text(L"连接", L"Connect"));
    EnableWindow(remoteConnect_, !state_.connectingRemote);
    SetWindowTextW(empty_, state_.scanned ? Text(L"未找到设备", L"No devices found")
                                          : Text(L"正在查找 ADB 设备…", L"Looking for ADB devices…"));
    ShowWindow(empty_, rows_.empty() ? SW_SHOW : SW_HIDE);
    SetWindowTextW(independentVolume_, Text(L"传输音量独立于电脑音量", L"Independent of PC volume"));
    SendMessageW(independentVolume_, BM_SETCHECK, settings_.independentVolume ? BST_CHECKED : BST_UNCHECKED, 0);
    EnableWindow(independentVolume_, state_.status != Status::connecting);
    TOOLINFOW tip{};
    tip.cbSize = sizeof(tip);
    tip.uFlags = TTF_IDISHWND;
    tip.hwnd = hwnd_;
    tip.uId = reinterpret_cast<UINT_PTR>(independentVolume_);
    tip.lpszText = const_cast<wchar_t*>(Text(L"音量始终以最大音量传输", L"Always transmit at full volume"));
    SendMessageW(settingsTooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tip));
    tip.uId = reinterpret_cast<UINT_PTR>(backendLabel_);
    tip.lpszText = const_cast<wchar_t*>(Text(
        L"AudioTrack：安卓自带的播放方式，兼容性广。\r\nOboe：按设备使用 AAudio 或 OpenSL ES，部分设备延时更低。实际表现取决于设备与输出路线。",
        L"AudioTrack: Android's built-in playback path with broad compatibility.\r\nOboe: selects AAudio or OpenSL ES and may reduce delay on some devices. Results depend on the device and output route."));
    SendMessageW(settingsTooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tip));
    SetWindowTextW(backendLabel_, Text(L"播放方式", L"Playback backend"));
    RenderBackend();
    SetWindowTextW(automatic_, Text(L"自动连接上次使用的设备", L"Automatically connect to the last used device"));
    SendMessageW(automatic_, BM_SETCHECK, settings_.automatic ? BST_CHECKED : BST_UNCHECKED, 0);
    SetWindowTextW(startup_, Text(L"登录 Windows 时启动", L"Start when I sign in to Windows"));
    SetWindowTextW(debug_, Text(L"Debug 日志", L"Debug logging"));
    SetWindowTextW(failover_, Text(L"USB 掉线时自动切换到 Wi-Fi", L"Use Wi-Fi on the same device if USB disconnects"));
    tip.uId = reinterpret_cast<UINT_PTR>(failover_);
    tip.lpszText = const_cast<wchar_t*>(Text(
        L"启用后，音燕会提前尝试连接同一设备的无线 ADB。USB 掉线时，如果无线 ADB 可用就自动切换；USB 恢复后自动切回。",
        L"When enabled, Swallowwave tries to connect to wireless ADB on the same device after connecting via USB. "
        L"If USB drops, it switches when wireless ADB is available, then switches back when USB returns."));
    SendMessageW(settingsTooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tip));
    SetWindowTextW(minimizeToTray_, Text(L"最小化到系统托盘", L"Minimize to the system tray"));
    tip.uId = reinterpret_cast<UINT_PTR>(minimizeToTray_);
    tip.lpszText = const_cast<wchar_t*>(Text(
        L"启用后，点击标题栏的最小化按钮会收进系统托盘。通过任务栏或快捷键最小化时仍留在任务栏。",
        L"When enabled, clicking the title bar's Minimize button sends the window to the system tray. "
        L"Other ways of minimizing keep it on the taskbar."));
    SendMessageW(settingsTooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tip));
    SetWindowTextW(advanced_, Text(L"高级", L"Advanced"));
    for (auto control : {backendLabel_, backend_, independentVolume_, failover_,
                         minimizeToTray_, debug_, openLog_}) {
      ShowWindow(control, advancedExpanded_ ? SW_SHOW : SW_HIDE);
    }
    SetWindowTextW(openLog_, Text(L"打开日志", L"Open log"));
    SendMessageW(debug_, BM_SETCHECK, settings_.debug ? BST_CHECKED : BST_UNCHECKED, 0);
    EnableWindow(debug_, state_.status != Status::connecting);
    SendMessageW(failover_, BM_SETCHECK, settings_.wirelessFailover ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(minimizeToTray_, BM_SETCHECK, settings_.minimizeToTray ? BST_CHECKED : BST_UNCHECKED, 0);
    for (size_t begin = 0; begin < rows_.size();) {
      const auto& device = state_.devices[begin];
      const size_t end = GroupEnd(begin);
      const auto choice = SelectedTransport(begin, end);
      const Row& row = rows_[begin];
      SetWindowTextW(row.title, device.model.c_str());
      std::wstring platform = L"Android";
      if (!device.version.empty()) platform += L" " + device.version;
      if (!device.api.empty()) platform += L" (API " + device.api + L")";
      SetWindowTextW(row.version, platform.c_str());
      const auto first = state_.devices.begin() + begin;
      const auto last = state_.devices.begin() + end;
      const auto wifi = std::find_if(first, last, [](const Device& member) { return member.wireless; });
      const auto& current = state_.devices[choice];
      SetWindowTextW(row.address, current.wireless ? current.id.c_str() : wifi != last ? wifi->id.c_str() : L"");
      const bool active = current.id == state_.active;
      const bool connected = active && state_.status == Status::connected;
      SetWindowTextW(row.reconnect, Text(L"重新连接", L"Reconnect"));
      SetWindowTextW(row.connect, connected ? Text(L"断开", L"Disconnect") :
          active && state_.status == Status::connecting ? Text(L"连接中…", L"Connecting…")
                                                        : Text(L"连接", L"Connect"));
      ShowWindow(row.reconnect, connected ? SW_SHOW : SW_HIDE);
      EnableWindow(row.connect, state_.status != Status::connecting);
      for (size_t i = begin; i < end; ++i) {
        const auto& controls = rows_[i];
        const auto& transport = state_.devices[i];
        SetWindowTextW(controls.kind, transport.wireless ? L"Wi-Fi" : L"USB");
        SendMessageW(controls.kind, BM_SETCHECK, i == choice ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(controls.kind, state_.status != Status::connecting);
      }
      begin = end;
    }
    RenderActivity();
  }

  size_t GroupEnd(size_t begin) const {
    size_t end = begin + 1;
    while (end < state_.devices.size() && SameDevice(state_.devices[begin], state_.devices[end])) ++end;
    return end;
  }

  size_t SelectedTransport(size_t begin, size_t end) const {
    auto selected = choices_.find(DeviceKey(state_.devices[begin]));
    size_t preferred = begin;
    for (size_t i = begin; i < end; ++i) {
      const auto& id = state_.devices[i].id;
      if (id == state_.active) return i;
      if ((selected != choices_.end() && selected->second == id) ||
          (selected == choices_.end() && settings_.lastDevice == id)) preferred = i;
    }
    return preferred;
  }

  void RenderActivity() {
    bool anySending = false;
    for (size_t i = 0; i < rows_.size(); ++i) {
      const bool sending = state_.sendingAudio && state_.status == Status::connected &&
          state_.devices[i].id == state_.active;
      ShowWindow(rows_[i].activity, sending ? SW_SHOW : SW_HIDE);
      anySending |= sending;
    }
    if (uiActive_ && anySending) SetTimer(hwnd_, kSoundTimer, 115, nullptr);
    else KillTimer(hwnd_, kSoundTimer);
  }

  void DrawActivity(const DRAWITEMSTRUCT& draw) const {
    FillRect(draw.hDC, &draw.rcItem, GetSysColorBrush(COLOR_WINDOW));
    constexpr int heights[] = {5, 9, 14, 11, 6, 10, 13, 7};
    const int phase = static_cast<int>(GetTickCount64() / 115 % 8);
    for (int i = 0; i < 4; ++i) {
      const int x = draw.rcItem.left + Scaled(2 + i * 5);
      const int h = Scaled(heights[(phase + i * 2) % 8]);
      const int top = (draw.rcItem.bottom + draw.rcItem.top - h) / 2;
      RECT bar{x, top, x + Scaled(3), top + h};
      FillRect(draw.hDC, &bar, GetSysColorBrush(COLOR_HIGHLIGHT));
    }
  }

  static void DrawDivider(const DRAWITEMSTRUCT& draw) {
    FillRect(draw.hDC, &draw.rcItem, GetSysColorBrush(COLOR_3DSHADOW));
  }

  void DrawAdvanced(const DRAWITEMSTRUCT& draw) const {
    const auto& area = draw.rcItem;
    const auto dc = draw.hDC;
    FillRect(dc, &area, GetSysColorBrush(COLOR_WINDOW));
    const int saved = SaveDC(dc);
    SelectObject(dc, font_);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    const auto* label = Text(L"高级", L"Advanced");
    const int length = lstrlenW(label);
    SIZE size{};
    GetTextExtentPoint32W(dc, label, length, &size);
    RECT title{area.left + Scaled(20), area.top, area.right, area.bottom};
    DrawTextW(dc, label, length, &title, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    SelectObject(dc, GetStockObject(DC_PEN));
    SetDCPenColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    const int x = area.left + Scaled(6);
    const int y = (area.top + area.bottom) / 2;
    const int arm = Scaled(3);
    if (advancedExpanded_) {
      MoveToEx(dc, x - arm, y - arm / 2, nullptr);
      LineTo(dc, x, y + arm);
      LineTo(dc, x + arm + 1, y - arm / 2 - 1);
    } else {
      MoveToEx(dc, x - arm / 2, y - arm, nullptr);
      LineTo(dc, x + arm, y);
      LineTo(dc, x - arm / 2 - 1, y + arm + 1);
    }
    SetDCPenColor(dc, GetSysColor(COLOR_3DFACE));
    MoveToEx(dc, title.left + size.cx + Scaled(12), y, nullptr);
    LineTo(dc, area.right, y);
    if ((draw.itemState & ODS_FOCUS) && !(draw.itemState & ODS_NOFOCUSRECT)) {
      RECT focus{area.left, y - size.cy / 2 - Scaled(2),
                 title.left + size.cx + Scaled(4), y + size.cy / 2 + Scaled(3)};
      DrawFocusRect(dc, &focus);
    }
    RestoreDC(dc, saved);
  }

  void RenderLatency() {
    const auto duration = [](int ms) -> std::wstring {
      return ms < 0 ? L"—" : std::to_wstring(ms) + L" ms";
    };
    std::wstring value = Text(L"总延时估计 ", L"Total estimated delay ") + duration(state_.totalDelayMs);
    SetWindowTextW(latency_, value.c_str());
  }

  void UpdateRefreshAnimation() {
    if (uiActive_ && state_.refreshingDevices) SetTimer(hwnd_, kRefreshTimer, kRefreshFrameMs, nullptr);
    else KillTimer(hwnd_, kRefreshTimer);
    if (uiActive_) InvalidateRect(refreshDevices_, nullptr, FALSE);
  }

  void SetUiActive(bool active) {
    if (uiActive_ == active) return;
    uiActive_ = active;
    if (active) {
      RenderLatency();
      SetTimer(hwnd_, kLatencyTimer, 1000, nullptr);
      RenderActivity();
      UpdateRefreshAnimation();
    } else {
      for (auto timer : {kLatencyTimer, kSoundTimer, kRefreshTimer}) KillTimer(hwnd_, timer);
    }
  }

  LRESULT DrawRefreshAnimation(const NMCUSTOMDRAW& draw) const {
    if (!state_.refreshingDevices) return CDRF_DODEFAULT;
    if (draw.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYPOSTPAINT;
    if (draw.dwDrawStage != CDDS_POSTPAINT) return CDRF_DODEFAULT;
    const int x = draw.rc.right - Scaled(12);
    const int y = (draw.rc.top + draw.rc.bottom) / 2;
    const int dot = std::max(1, Scaled(2));
    const int frame = static_cast<int>((GetTickCount64() / kRefreshFrameMs) % 8);
    constexpr POINT offsets[] = {{0, -5}, {4, -4}, {5, 0}, {4, 4}, {0, 5}, {-4, 4}, {-5, 0}, {-4, -4}};
    for (int i = 0; i < 8; ++i) {
      const int left = x + Scaled(offsets[i].x) - dot / 2;
      const int top = y + Scaled(offsets[i].y) - dot / 2;
      RECT point{left, top, left + dot, top + dot};
      FillRect(draw.hdc, &point, GetSysColorBrush(i == frame ? COLOR_BTNTEXT : COLOR_BTNSHADOW));
    }
    return CDRF_DODEFAULT;
  }

  void RenderBackend() {
    const wchar_t* label = settings_.oboe ? L"Oboe" : L"AudioTrack";
    if (state_.status == Status::connected) {
      switch (state_.backend) {
        case Backend::oboeOpenSl: label = L"Oboe (OpenSL ES)"; break;
        case Backend::oboeAAudio: label = L"Oboe (AAudio)"; break;
        case Backend::audioTrackFallback:
          label = Text(L"Oboe（已回退到 AudioTrack）", L"Oboe (using AudioTrack)");
          break;
        case Backend::audioTrack: label = L"AudioTrack"; break;
        case Backend::unknown: break;
      }
    }
    SetWindowTextW(backend_, label);
    EnableWindow(backend_, state_.status != Status::connecting);
  }

  void RebuildRows() {
    for (const auto& row : rows_) {
      for (HWND c : {row.kind, row.title, row.version, row.address, row.connect, row.reconnect,
                     row.activity, row.separator, row.unavailable}) {
        if (c) DestroyWindow(c);
      }
    }
    rows_.clear();
    for (int i = 0; i < static_cast<int>(state_.devices.size()); ++i) {
      const bool first = i == 0 || !SameDevice(state_.devices[i - 1], state_.devices[i]);
      HWND unavailable = nullptr;
      if (first) {
        const bool wireless = state_.devices[i].wireless;
        const auto begin = state_.devices.begin() + i;
        const auto end = state_.devices.begin() + GroupEnd(i);
        if (std::none_of(begin, end, [wireless](const Device& device) {
              return device.wireless != wireless;
            })) {
          unavailable = Control(devicePanel_, L"BUTTON", BS_RADIOBUTTON | WS_DISABLED);
          SetWindowTextW(unavailable, wireless ? L"USB" : L"Wi-Fi");
        }
      }
      const int id = kDeviceFirst + i * kDeviceCommands;
      rows_.push_back({
          Control(devicePanel_, L"BUTTON", BS_RADIOBUTTON | WS_TABSTOP, id),
          first ? Control(devicePanel_, L"STATIC", SS_LEFT | SS_ENDELLIPSIS) : nullptr,
          first ? Control(devicePanel_, L"STATIC", SS_LEFT | SS_ENDELLIPSIS) : nullptr,
          first ? Control(devicePanel_, L"STATIC", SS_LEFT | SS_ENDELLIPSIS) : nullptr,
          first ? Control(devicePanel_, L"BUTTON", BS_PUSHBUTTON | WS_TABSTOP, id + 1) : nullptr,
          first ? Control(devicePanel_, L"BUTTON", BS_PUSHBUTTON | WS_TABSTOP, id + 2) : nullptr,
          Control(devicePanel_, L"STATIC", SS_OWNERDRAW),
          first ? Control(devicePanel_, L"STATIC", SS_OWNERDRAW, kDivider) : nullptr,
          unavailable,
      });
    }
  }

  void Place(HWND control, int x, int y, int width, int height) {
    SetWindowPos(control, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
  }

  void Repaint(HWND window) {
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
  }

  int GroupHeight(size_t begin, size_t end) const {
    const size_t count = end - begin + (rows_[begin].unavailable ? 1 : 0);
    return Scaled(std::max(80, 15 + 31 * static_cast<int>(count)));
  }

  int DeviceListHeight() const {
    int total = 0;
    for (size_t begin = 0; begin < rows_.size();) {
      const size_t end = GroupEnd(begin);
      total += GroupHeight(begin, end);
      begin = end;
    }
    return total;
  }

  int TransportColumn(int width) const {
    return std::max(Scaled(132), width - Scaled(kSettingsControlWidth) - Scaled(kTransportWidth));
  }

  int DeviceButtonWidth(int width) const {
    const int available = width - TransportColumn(width) - Scaled(kTransportWidth);
    return (std::min(Scaled(kSettingsControlWidth), available) - Scaled(kDeviceButtonGap)) / 2;
  }

  int LayoutRows() {
    RECT area{};
    GetClientRect(devicePanel_, &area);
    const int total = DeviceListHeight();
    const int maxScroll = std::max(0, total - static_cast<int>(area.bottom));
    scroll_ = std::clamp(scroll_, 0, maxScroll);
    SCROLLINFO info{sizeof(SCROLLINFO), SIF_RANGE | SIF_PAGE | SIF_POS, 0,
                    std::max(0, total - 1), static_cast<UINT>(area.bottom), scroll_, 0};
    SetScrollInfo(devicePanel_, SB_VERT, &info, TRUE);
    GetClientRect(devicePanel_, &area);
    const int width = area.right;
    Place(empty_, Scaled(2), Scaled(10), width - Scaled(6), Scaled(24));
    const int transportLeft = TransportColumn(width);
    const int activityWidth = Scaled(24);
    const int buttonWidth = DeviceButtonWidth(width);
    const int dividerHeight = Scaled(1);
    int y = -scroll_;
    for (size_t begin = 0; begin < rows_.size();) {
      const size_t end = GroupEnd(begin);
      const auto& infoRow = rows_[begin];
      const int height = GroupHeight(begin, end);
      const int infoWidth = std::max(0, transportLeft - Scaled(12));
      Place(infoRow.title, Scaled(4), y + Scaled(8), infoWidth, Scaled(20));
      Place(infoRow.version, Scaled(4), y + Scaled(29), infoWidth, Scaled(18));
      Place(infoRow.address, Scaled(4), y + Scaled(49), infoWidth, Scaled(18));
      Place(infoRow.separator, 0, y + height - dividerHeight, width, dividerHeight);
      const int buttonHeight = Scaled(28);
      const int buttonTop = y + (height - dividerHeight - buttonHeight) / 2;
      Place(infoRow.connect, width - buttonWidth, buttonTop, buttonWidth, buttonHeight);
      Place(infoRow.reconnect, width - 2 * buttonWidth - Scaled(kDeviceButtonGap), buttonTop,
            buttonWidth, buttonHeight);
      const bool missingUsb = infoRow.unavailable && state_.devices[begin].wireless;
      if (infoRow.unavailable) {
        const int slot = missingUsb ? 0 : static_cast<int>(end - begin);
        Place(infoRow.unavailable, transportLeft, y + Scaled(7 + 31 * slot), Scaled(59), Scaled(28));
      }
      for (size_t i = begin; i < end; ++i) {
        const auto& row = rows_[i];
        const int slot = static_cast<int>(i - begin) + (missingUsb ? 1 : 0);
        const int top = y + Scaled(7 + 31 * slot);
        const int radioWidth = Scaled(state_.devices[i].wireless ? 53 : 47);
        Place(row.kind, transportLeft, top, radioWidth, Scaled(28));
        Place(row.activity, transportLeft + radioWidth, top + Scaled(4), activityWidth, Scaled(20));
      }
      y += height;
      begin = end;
    }
    return width;
  }

  void Layout() {
    if (!devicePanel_) return;
    RECT area{};
    GetClientRect(hwnd_, &area);
    const int margin = Scaled(18);
    const int width = area.right - margin * 2;
    const int bottom = area.bottom - margin;
    const int headingWidth = Scaled(settings_.chinese ? 47 : 76);
    const int refreshWidth = Scaled(settings_.chinese ? 72 : 90);
    const int latencyWidth = std::max(0, width - headingWidth - refreshWidth - Scaled(8));
    const int devicesTop = Scaled(79);
    const int settingsTop = bottom - Scaled(188 + (advancedExpanded_ ? 190 : 0));
    const int listHeight = std::max(Scaled(36), DeviceListHeight());
    const int remoteSeparator = settingsTop - Scaled(49);
    const int separatorHeight = Scaled(1);
    const int remoteCenter = (remoteSeparator + separatorHeight + settingsTop) / 2;
    const int panelHeight = std::min(listHeight, std::max(1, remoteSeparator - devicesTop - Scaled(3)));
    Place(devicesHeading_, margin, Scaled(16), headingWidth, Scaled(28));
    Place(refreshDevices_, margin + headingWidth, Scaled(16), refreshWidth, Scaled(25));
    Place(latency_, margin + width - latencyWidth, Scaled(21), latencyWidth, Scaled(22));
    Place(devicesSeparator_, margin, Scaled(48), width, separatorHeight);
    Place(devicePanel_, margin, devicesTop, width, panelHeight);
    const int settingsWidth = LayoutRows();
    const int transportLeft = TransportColumn(settingsWidth);
    Place(deviceInfoHeading_, margin + Scaled(4), Scaled(52), transportLeft - Scaled(8), Scaled(22));
    Place(transportHeading_, margin + transportLeft, Scaled(52), std::max(0, settingsWidth - transportLeft), Scaled(22));
    Place(tableSeparator_, margin, devicesTop - Scaled(3), width, separatorHeight);
    const int remoteRight = margin + settingsWidth;
    const int remoteButtonWidth = DeviceButtonWidth(settingsWidth);
    const int remoteButton = remoteRight - remoteButtonWidth;
    const int addressLeft = margin + transportLeft;
    const int remoteTop = remoteCenter - Scaled(28) / 2;
    Place(remoteSeparator_, margin, remoteSeparator, width, separatorHeight);
    Place(remoteLabel_, margin, remoteTop, transportLeft - Scaled(8), Scaled(28));
    Place(remoteAddress_, addressLeft, remoteCenter - Scaled(24) / 2,
          remoteButton - addressLeft - Scaled(kDeviceButtonGap), Scaled(24));
    Place(remoteConnect_, remoteButton, remoteTop, remoteButtonWidth, Scaled(28));
    Place(settingsSeparator_, margin, settingsTop, width, separatorHeight);
    Place(settingsHeading_, margin, settingsTop + Scaled(9), width, Scaled(28));
    const int controlWidth = Scaled(kSettingsControlWidth);
    const int rowHeight = Scaled(30);
    const int rowPitch = Scaled(38);
    const int firstRow = settingsTop + Scaled(44);
    const int controlLeft = margin + settingsWidth - controlWidth;
    const int labelWidth = settingsWidth - controlWidth - Scaled(12);
    Place(automatic_, margin, firstRow, settingsWidth, rowHeight);
    Place(startup_, margin, firstRow + rowPitch, settingsWidth, rowHeight);
    const int languageRow = firstRow + 2 * rowPitch;
    RECT combo{};
    GetWindowRect(language_, &combo);
    const int comboHeight = combo.bottom - combo.top;
    const int comboTop = languageRow + std::max(0, (rowHeight - comboHeight) / 2);
    Place(languageLabel_, margin, languageRow, labelWidth, rowHeight);
    Place(language_, controlLeft, comboTop, controlWidth, Scaled(124));
    Place(advanced_, margin, firstRow + 3 * rowPitch, settingsWidth, rowHeight);
    if (advancedExpanded_) {
      const int inset = Scaled(12);
      Place(backendLabel_, margin + inset, firstRow + 4 * rowPitch, labelWidth - inset, rowHeight);
      Place(backend_, controlLeft, firstRow + 4 * rowPitch, controlWidth, rowHeight);
      Place(independentVolume_, margin + inset, firstRow + 5 * rowPitch, settingsWidth - inset, rowHeight);
      Place(failover_, margin + inset, firstRow + 6 * rowPitch, settingsWidth - inset, rowHeight);
      Place(minimizeToTray_, margin + inset, firstRow + 7 * rowPitch, settingsWidth - inset, rowHeight);
      const int debugTop = firstRow + 8 * rowPitch;
      const int debugLabelWidth = Scaled(settings_.chinese ? 74 : 97);
      // The log button sits over the blank space between the native checkbox label and glyph.
      Place(debug_, margin + inset, debugTop, settingsWidth - inset, rowHeight);
      Place(openLog_, margin + inset + debugLabelWidth, debugTop, Scaled(88), rowHeight);
    }
    Repaint(hwnd_);
  }

  void Update() {
    auto next = controller_->GetSnapshot();
    const bool rowsChanged = next.devices != state_.devices;
    const bool layoutChanged = rowsChanged || next.active != state_.active ||
                               next.status != state_.status || next.scanned != state_.scanned ||
                               next.connectingRemote != state_.connectingRemote;
    const bool backendChanged = next.backend != state_.backend;
    const bool activityChanged = next.sendingAudio != state_.sendingAudio;
    const bool refreshChanged = next.refreshingDevices != state_.refreshingDevices;
    state_ = std::move(next);
    if (refreshChanged) UpdateRefreshAnimation();
    if (activityChanged && !state_.sendingAudio) RenderLatency();
    if (state_.status == Status::connected) settings_.lastDevice = state_.active;
    if (rowsChanged) RebuildRows();
    if (layoutChanged) {
      Render();
      Layout();
    } else {
      if (backendChanged) RenderBackend();
      if (activityChanged) RenderActivity();
    }
    if (!state_.error.empty()) {
      const auto error = state_.error;
      state_.error.clear();
      MessageBoxW(hwnd_, error.c_str(), Text(L"音燕连接错误", L"Swallowwave connection error"), MB_ICONERROR);
    }
  }

  void Connect(const Device& device) {
    state_.active = device.id;
    state_.status = Status::connecting;
    state_.backend = Backend::unknown;
    state_.totalDelayMs = -1;
    state_.sendingAudio = false;
    Render();
    LayoutRows();
    Repaint(devicePanel_);
    controller_->Connect(device);
  }

  void ApplyPlaybackSettings(bool reconnect) {
    controller_->Configure(settings_);
    const auto device = std::find_if(state_.devices.begin(), state_.devices.end(),
        [&](const Device& item) { return item.id == state_.active; });
    if (reconnect && state_.status != Status::idle && device != state_.devices.end()) Connect(*device);
    else Render();
  }

  void Command(int id) {
    if (id >= kDeviceFirst) {
      const size_t index = (id - kDeviceFirst) / kDeviceCommands;
      if (index >= state_.devices.size() || state_.status == Status::connecting) return;
      const int action = (id - kDeviceFirst) % kDeviceCommands;
      const auto device = state_.devices[action == 0 ? index : SelectedTransport(index, GroupEnd(index))];
      choices_[DeviceKey(device)] = device.id;
      if (action == 0) {
        const auto current = std::find_if(state_.devices.begin(), state_.devices.end(),
            [&](const Device& transport) { return transport.id == state_.active; });
        if (state_.status == Status::connected && current != state_.devices.end() &&
            current->id != device.id && SameDevice(*current, device)) {
          Connect(device);
        } else {
          Render();
          Repaint(devicePanel_);
        }
      } else if (action == 1 && state_.active == device.id &&
          state_.status == Status::connected) {
        controller_->Disconnect();
      } else {
        Connect(device);
      }
    } else if (id == kRefreshDevices) {
      if (state_.refreshingDevices) return;
      controller_->RefreshDevices();
      state_.refreshingDevices = true;
      UpdateRefreshAnimation();
    } else if (id == kRemoteConnect) {
      if (state_.connectingRemote) return;
      wchar_t endpoint[64]{};
      GetWindowTextW(remoteAddress_, endpoint, ARRAYSIZE(endpoint));
      auto address = RemoteAdbAddress(endpoint);
      if (address.empty()) {
        MessageBoxW(hwnd_, Text(L"请输入 IP 或 IP:端口。省略端口时用 5555。IPv6 指定端口时请用 [地址]:端口。",
                                L"Enter an IP or IP:port. The default port is 5555. Use [IPv6]:port to specify an IPv6 port."),
                    Text(L"连接 ADB", L"Connect ADB"), MB_ICONINFORMATION);
        return;
      }
      state_.connectingRemote = true;
      Render();
      controller_->ConnectRemote(std::move(address));
    } else if (id == kAdvanced) {
      advancedExpanded_ = !advancedExpanded_;
      Render();
      Layout();
    } else if (id == kBackend) {
      if (state_.status == Status::connecting) return;
      settings_.oboe = !settings_.oboe;
      ApplyPlaybackSettings(true);
    } else if (id == kIndependentVolume) {
      if (state_.status == Status::connecting) return;
      settings_.independentVolume = SendMessageW(independentVolume_, BM_GETCHECK, 0, 0) == BST_CHECKED;
      ApplyPlaybackSettings(true);
    } else if (id == kAutomatic) {
      settings_.automatic = SendMessageW(automatic_, BM_GETCHECK, 0, 0) == BST_CHECKED;
      controller_->Configure(settings_);
    } else if (id == kDebug) {
      settings_.debug = SendMessageW(debug_, BM_GETCHECK, 0, 0) == BST_CHECKED;
      ApplyPlaybackSettings(true);
    } else if (id == kWirelessFailover) {
      settings_.wirelessFailover = SendMessageW(failover_, BM_GETCHECK, 0, 0) == BST_CHECKED;
      controller_->Configure(settings_);
    } else if (id == kMinimizeToTray) {
      settings_.minimizeToTray = SendMessageW(minimizeToTray_, BM_GETCHECK, 0, 0) == BST_CHECKED;
      controller_->Configure(settings_);
    } else if (id == kOpenLog) {
      const auto path = ExecutablePath().parent_path() / L"AudioShare-debug.log";
      std::error_code error;
      if (!std::filesystem::is_regular_file(path, error) ||
          reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
        MessageBoxW(hwnd_, path.c_str(), Text(L"日志文件位置", L"Debug log location"), MB_ICONINFORMATION);
      }
    } else if (id == kStartup) {
      const bool enabled = SendMessageW(startup_, BM_GETCHECK, 0, 0) == BST_CHECKED;
      if (!SetStartup(enabled)) {
        SendMessageW(startup_, BM_SETCHECK, enabled ? BST_UNCHECKED : BST_CHECKED, 0);
        MessageBoxW(hwnd_, Text(L"无法更改 Windows 开机启动设置。", L"Windows startup setting could not be changed."),
                    Text(L"音燕", L"Swallowwave"), MB_ICONERROR);
      }
    } else if (id == kLanguage) {
      const LRESULT selection = SendMessageW(language_, CB_GETCURSEL, 0, 0);
      if (selection == 0 || selection == 1) {
        settings_.chinese = selection == 1;
        controller_->Configure(settings_);
        Render();
        Layout();
      }
    }
  }

  NOTIFYICONDATAW TrayIcon() const {
    NOTIFYICONDATAW icon{};
    icon.cbSize = sizeof(icon);
    icon.hWnd = hwnd_;
    icon.uID = 1;
    return icon;
  }

  bool AddTrayIcon() const {
    auto icon = TrayIcon();
    icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    icon.uCallbackMessage = kTrayCallback;
    icon.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APP));
    lstrcpynW(icon.szTip, Text(L"音燕", L"Swallowwave"), ARRAYSIZE(icon.szTip));
    if (!icon.hIcon || !Shell_NotifyIconW(NIM_ADD, &icon)) return false;
    icon.uVersion = NOTIFYICON_VERSION_4;
    if (Shell_NotifyIconW(NIM_SETVERSION, &icon)) return true;
    Shell_NotifyIconW(NIM_DELETE, &icon);
    return false;
  }

  void RemoveTrayIcon() const {
    auto icon = TrayIcon();
    Shell_NotifyIconW(NIM_DELETE, &icon);
  }

  bool MinimizeToTray() {
    if (hiddenInTray_) return true;
    if (!settings_.minimizeToTray || !AddTrayIcon()) return false;
    hiddenInTray_ = true;
    ShowWindow(hwnd_, SW_HIDE);
    return true;
  }

  void RestoreFromTray() {
    if (!hiddenInTray_) return;
    hiddenInTray_ = false;
    RemoveTrayIcon();
    ShowWindow(hwnd_, SW_RESTORE);
    SetForegroundWindow(hwnd_);
  }

  void TrayEvent(WPARAM point, LPARAM event) {
    if (!hiddenInTray_) return;
    switch (LOWORD(event)) {
      case WM_LBUTTONUP:
      case NIN_SELECT:
      case NIN_KEYSELECT:
        RestoreFromTray();
        return;
      case WM_CONTEXTMENU:
        break;
      default:
        return;
    }

    const HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kRestore = 1, kExit = 2;
    AppendMenuW(menu, MF_STRING, kRestore, Text(L"打开音燕", L"Open Swallowwave"));
    AppendMenuW(menu, MF_STRING, kExit, Text(L"退出", L"Exit"));
    SetMenuDefaultItem(menu, kRestore, FALSE);
    POINT anchor{GET_X_LPARAM(point), GET_Y_LPARAM(point)};
    if (anchor.x == -1 && anchor.y == -1) GetCursorPos(&anchor);
    SetForegroundWindow(hwnd_);
    const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                        anchor.x, anchor.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    if (selected == kRestore) {
      RestoreFromTray();
    } else if (selected == kExit) {
      DestroyWindow(hwnd_);
    } else {
      auto icon = TrayIcon();
      Shell_NotifyIconW(NIM_SETFOCUS, &icon);
    }
  }

  void Scroll(int command, int wheel = 0) {
    SCROLLINFO info{sizeof(SCROLLINFO), SIF_TRACKPOS};
    GetScrollInfo(devicePanel_, SB_VERT, &info);
    RECT area{};
    GetClientRect(devicePanel_, &area);
    switch (command) {
      case SB_LINEUP: scroll_ -= Scaled(24); break;
      case SB_LINEDOWN: scroll_ += Scaled(24); break;
      case SB_PAGEUP: scroll_ -= area.bottom; break;
      case SB_PAGEDOWN: scroll_ += area.bottom; break;
      case SB_THUMBTRACK: scroll_ = info.nTrackPos; break;
      default: scroll_ -= wheel * Scaled(48) / WHEEL_DELTA; break;
    }
    LayoutRows();
    Repaint(devicePanel_);
  }

  static Window* FromHandle(HWND window, UINT message, LPARAM lparam) {
    if (message == WM_NCCREATE) {
      auto* self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
      SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
      return self;
    }
    return reinterpret_cast<Window*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  }

  static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    const auto self = FromHandle(window, message, lparam);
    if (!self) return DefWindowProcW(window, message, wparam, lparam);
    if (self->taskbarCreated_ && message == self->taskbarCreated_) {
      if (self->hiddenInTray_ && !self->AddTrayIcon()) self->RestoreFromTray();
      return 0;
    }
    switch (message) {
      case WM_NCCREATE: self->hwnd_ = window; break;
      case WM_CREATE: self->Initialize(); return 0;
      case WM_SIZE:
        if (wparam == SIZE_MINIMIZED) {
          self->SetUiActive(false);
        } else {
          self->SetUiActive(IsWindowVisible(window));
          self->Layout();
        }
        return 0;
      case WM_SHOWWINDOW:
        self->SetUiActive(wparam && !IsIconic(window));
        break;
      case kTrayCallback:
        self->TrayEvent(wparam, lparam);
        return 0;
      case WM_NCLBUTTONDOWN:
        if (wparam == HTMINBUTTON) {
          self->trackingMinimizeButton_ = true;
          const auto result = DefWindowProcW(window, message, wparam, lparam);
          self->trackingMinimizeButton_ = false;
          return result;
        }
        break;
      case WM_SYSCOMMAND:
        if ((wparam & 0xfff0) == SC_MAXIMIZE) return 0;
        if ((wparam & 0xfff0) == SC_MINIMIZE) {
          const bool captionClick = self->trackingMinimizeButton_ ||
              (lparam != 0 && lparam != -1 &&
               DefWindowProcW(window, WM_NCHITTEST, 0, lparam) == HTMINBUTTON);
          if (captionClick && self->MinimizeToTray()) return 0;
        }
        break;
      case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        info->ptMinTrackSize = {self->Scaled(480), self->Scaled(603)};
        return 0;
      }
      case WM_DPICHANGED: {
        const auto* bounds = reinterpret_cast<RECT*>(lparam);
        self->dpi_ = HIWORD(wparam);
        self->UpdateFont();
        SetWindowPos(window, nullptr, bounds->left, bounds->top, bounds->right - bounds->left,
                     bounds->bottom - bounds->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
      }
      case WM_COMMAND: {
        const int id = LOWORD(wparam);
        const int notification = HIWORD(wparam);
        if (id == kLanguage ? notification == CBN_SELCHANGE : notification == BN_CLICKED) {
          self->Command(id);
        }
        return 0;
      }
      case WM_NOTIFY: {
        const auto* header = reinterpret_cast<const NMHDR*>(lparam);
        if (header->hwndFrom == self->refreshDevices_ && header->code == NM_CUSTOMDRAW) {
          return self->DrawRefreshAnimation(*reinterpret_cast<const NMCUSTOMDRAW*>(lparam));
        }
        break;
      }
      case WM_DRAWITEM: {
        const auto& draw = *reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
        if (draw.CtlID == kDivider) {
          DrawDivider(draw);
          return TRUE;
        }
        if (draw.hwndItem == self->advanced_) {
          self->DrawAdvanced(draw);
          return TRUE;
        }
        break;
      }
      case WM_MOUSEWHEEL: self->Scroll(-1, GET_WHEEL_DELTA_WPARAM(wparam)); return 0;
      case WM_DEVICECHANGE:
        if (wparam == DBT_DEVNODES_CHANGED && self->controller_) self->controller_->DevicesChanged();
        break;
      case WM_CTLCOLORSTATIC:
      case WM_CTLCOLORBTN:
        SetTextColor(reinterpret_cast<HDC>(wparam), GetSysColor(COLOR_WINDOWTEXT));
        SetBkColor(reinterpret_cast<HDC>(wparam), GetSysColor(COLOR_WINDOW));
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
      case kControllerUpdate:
        if (self->controller_) self->Update();
        return 0;
      case WM_TIMER:
        if (!self->uiActive_) return 0;
        if (wparam == kLatencyTimer) self->RenderLatency();
        if (wparam == kRefreshTimer) InvalidateRect(self->refreshDevices_, nullptr, FALSE);
        if (wparam == kSoundTimer) {
          for (const auto& row : self->rows_) {
            if (IsWindowVisible(row.activity)) InvalidateRect(row.activity, nullptr, FALSE);
          }
        }
        return 0;
      case WM_DESTROY:
        if (self->hiddenInTray_) self->RemoveTrayIcon();
        KillTimer(window, kLatencyTimer);
        KillTimer(window, kRefreshTimer);
        KillTimer(window, kSoundTimer);
        self->controller_.reset();
        if (self->font_) DeleteObject(self->font_);
        if (self->headingFont_) DeleteObject(self->headingFont_);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
  }

  static LRESULT CALLBACK DeviceProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    const auto self = FromHandle(window, message, lparam);
    if (!self) return DefWindowProcW(window, message, wparam, lparam);
    if (message == WM_COMMAND) return SendMessageW(self->hwnd_, message, wparam, lparam);
    if (message == WM_DRAWITEM) {
      const auto& draw = *reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
      if (draw.CtlID == kDivider) {
        DrawDivider(draw);
        return TRUE;
      }
      for (const auto& row : self->rows_) {
        if (draw.hwndItem == row.activity) {
          self->DrawActivity(draw);
          return TRUE;
        }
      }
    }
    if (message == WM_CTLCOLORSTATIC || message == WM_CTLCOLORBTN) {
      return SendMessageW(self->hwnd_, message, wparam, lparam);
    }
    if (message == WM_VSCROLL) {
      self->Scroll(LOWORD(wparam));
      return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
  }

  HINSTANCE instance_;
  HWND hwnd_ = nullptr, devicePanel_ = nullptr, empty_ = nullptr;
  HWND remoteLabel_ = nullptr, remoteAddress_ = nullptr, remoteConnect_ = nullptr;
  HWND remoteSeparator_ = nullptr;
  HWND devicesHeading_ = nullptr, refreshDevices_ = nullptr, settingsHeading_ = nullptr;
  HWND languageLabel_ = nullptr, language_ = nullptr;
  HWND latency_ = nullptr, automatic_ = nullptr, startup_ = nullptr;
  HWND backendLabel_ = nullptr, backend_ = nullptr;
  HWND independentVolume_ = nullptr, settingsTooltip_ = nullptr;
  HWND debug_ = nullptr, failover_ = nullptr, minimizeToTray_ = nullptr, openLog_ = nullptr;
  HWND advanced_ = nullptr, deviceInfoHeading_ = nullptr, transportHeading_ = nullptr, tableSeparator_ = nullptr;
  bool advancedExpanded_ = false;
  bool hiddenInTray_ = false;
  bool trackingMinimizeButton_ = false;
  bool uiActive_ = false;
  UINT taskbarCreated_ = 0;
  std::map<std::wstring, std::wstring> choices_;
  HWND devicesSeparator_ = nullptr, settingsSeparator_ = nullptr;
  UINT dpi_ = 96;
  HFONT font_ = nullptr, headingFont_ = nullptr;
  int scroll_ = 0;
  Settings settings_;
  Snapshot state_;
  std::vector<Row> rows_;
  std::unique_ptr<Controller> controller_;
};
}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t*, int show) {
  INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&controls);
  Window window(instance);
  if (!window.Open(show)) return 1;
  MSG message;
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    if (window.ConnectOnEnter(message)) continue;
    if (!IsDialogMessageW(window.Handle(), &message)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  }
  return 0;
}
