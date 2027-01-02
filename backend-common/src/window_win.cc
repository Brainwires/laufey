// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Windows window state, size constraints, screens, display-change watching
// and the DWM backdrop on an HWND, shared by the WebView2 and CEF backends.
// See laufey_window.h.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <dwmapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <string>

#include "laufey_accessibility.h"
#include "laufey_backdrop_options.h"
#include "laufey_backend_common.h"
#include "laufey_window.h"

// Newer than some SDKs.
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
// Windows 11 21H2 (22000) only, undocumented: Mica on / off.
#define LAUFEY_DWMWA_MICA_EFFECT 1029

namespace laufey_common {

namespace {

// DWM_SYSTEMBACKDROP_TYPE values (22621+).
constexpr int kDwmsbtAuto = 0;
constexpr int kDwmsbtMainWindow = 2;       // Mica
constexpr int kDwmsbtTransientWindow = 3;  // Acrylic
constexpr int kDwmsbtTabbedWindow = 4;     // Mica Alt

struct FullscreenSave {
  LONG_PTR style = 0;
  LONG_PTR ex_style = 0;
  WINDOWPLACEMENT placement = {};
};

std::mutex g_fs_mutex;
std::map<uint32_t, FullscreenSave> g_fullscreen;

HWND g_display_watcher = nullptr;

struct Subclass {
  WNDPROC original = nullptr;
  uint32_t window_id = 0;
  void (*on_change)(uint32_t) = nullptr;
};
std::mutex g_subclass_mutex;
std::map<HWND, Subclass> g_subclasses;

LRESULT CALLBACK StateSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  Subclass sc;
  {
    std::lock_guard<std::mutex> lock(g_subclass_mutex);
    auto it = g_subclasses.find(hwnd);
    if (it == g_subclasses.end())
      return DefWindowProcW(hwnd, msg, wp, lp);
    sc = it->second;
  }
  LRESULT result = CallWindowProcW(sc.original, hwnd, msg, wp, lp);
  if (msg == WM_SIZE && sc.on_change)
    sc.on_change(sc.window_id);
  if (msg == WM_NCDESTROY) {
    std::lock_guard<std::mutex> lock(g_subclass_mutex);
    g_subclasses.erase(hwnd);
  }
  return result;
}

LRESULT CALLBACK DisplayWatcherProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_DISPLAYCHANGE:
      NotifyDisplayChanged();
      return 0;
    case WM_SETTINGCHANGE:
      // The work area changed (taskbar moved / resized / auto-hide).
      if (wp == SPI_SETWORKAREA)
        NotifyDisplayChanged();
      WinNotifyAccessibilityMaybeChanged();
      return 0;
    case WM_DPICHANGED:
      NotifyDisplayChanged();
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

BOOL CALLBACK CollectMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
  auto* out = reinterpret_cast<std::vector<laufey_screen_t>*>(data);
  MONITORINFOEXW mi = {};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(monitor, &mi))
    return TRUE;
  laufey_screen_t s = {};
  std::string name = WideToUtf8(mi.szDevice);
  s.id = HashDisplayName(name.data(), name.size());
  s.x = mi.rcMonitor.left;
  s.y = mi.rcMonitor.top;
  s.width = mi.rcMonitor.right - mi.rcMonitor.left;
  s.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
  s.work_x = mi.rcWork.left;
  s.work_y = mi.rcWork.top;
  s.work_width = mi.rcWork.right - mi.rcWork.left;
  s.work_height = mi.rcWork.bottom - mi.rcWork.top;
  UINT dpi_x = 96, dpi_y = 96;
  if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y)))
    dpi_x = 96;
  s.scale_factor = dpi_x / 96.0;
  s.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  out->push_back(s);
  return TRUE;
}

}  // namespace

void WinSetWindowState(void* hwnd_ptr, uint32_t window_id, int action) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd))
    return;
  bool fullscreen = WinIsFullscreen(window_id);
  switch (action) {
    case LAUFEY_WINDOW_ACTION_MAXIMIZE:
      if (!fullscreen)
        ShowWindow(hwnd, SW_MAXIMIZE);
      break;
    case LAUFEY_WINDOW_ACTION_UNMAXIMIZE:
      if (!fullscreen && IsZoomed(hwnd))
        ShowWindow(hwnd, SW_RESTORE);
      break;
    case LAUFEY_WINDOW_ACTION_MINIMIZE:
      if (!IsIconic(hwnd))
        ShowWindow(hwnd, SW_MINIMIZE);
      break;
    case LAUFEY_WINDOW_ACTION_RESTORE:
      if (IsIconic(hwnd))
        ShowWindow(hwnd, SW_RESTORE);
      break;
    case LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN: {
      if (fullscreen)
        break;
      if (IsIconic(hwnd))
        ShowWindow(hwnd, SW_RESTORE);
      FullscreenSave save;
      save.style = GetWindowLongPtrW(hwnd, GWL_STYLE);
      save.ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
      save.placement.length = sizeof(save.placement);
      GetWindowPlacement(hwnd, &save.placement);
      MONITORINFO mi = {};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                           &mi))
        break;
      {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        g_fullscreen[window_id] = save;
      }
      // Borderless and covering the whole monitor, taskbar included. The
      // flag is recorded first so the WM_SIZE this causes reports it.
      SetWindowLongPtrW(hwnd, GWL_STYLE,
                        save.style & ~(WS_CAPTION | WS_THICKFRAME));
      SetWindowLongPtrW(
          hwnd, GWL_EXSTYLE,
          save.ex_style & ~(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE |
                            WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
      SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                   mi.rcMonitor.right - mi.rcMonitor.left,
                   mi.rcMonitor.bottom - mi.rcMonitor.top,
                   SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
      break;
    }
    case LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN: {
      FullscreenSave save;
      {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        auto it = g_fullscreen.find(window_id);
        if (it == g_fullscreen.end())
          break;
        save = it->second;
        g_fullscreen.erase(it);
      }
      SetWindowLongPtrW(hwnd, GWL_STYLE, save.style);
      SetWindowLongPtrW(hwnd, GWL_EXSTYLE, save.ex_style);
      SetWindowPlacement(hwnd, &save.placement);
      SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                       SWP_FRAMECHANGED);
      break;
    }
    default:
      return;
  }
  // Report even when the OS sent no WM_SIZE (a hidden window, a no-op).
  ReportWindowState(window_id, WinGetWindowState(hwnd, window_id));
}

uint32_t WinGetWindowState(void* hwnd_ptr, uint32_t window_id) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd))
    return 0;
  uint32_t state = 0;
  if (WinIsFullscreen(window_id))
    state |= LAUFEY_WINDOW_STATE_FULLSCREEN;
  else if (IsZoomed(hwnd))
    state |= LAUFEY_WINDOW_STATE_MAXIMIZED;
  if (IsIconic(hwnd))
    state |= LAUFEY_WINDOW_STATE_MINIMIZED;
  return state;
}

bool WinIsFullscreen(uint32_t window_id) {
  std::lock_guard<std::mutex> lock(g_fs_mutex);
  return g_fullscreen.count(window_id) > 0;
}

bool WinApplyMinMaxInfo(void* minmaxinfo, const SizeConstraints& c,
                        double units_to_pixels, int chrome_width,
                        int chrome_height) {
  auto* mmi = static_cast<MINMAXINFO*>(minmaxinfo);
  if (!mmi)
    return false;
  bool applied = false;
  auto px = [&](int v) { return static_cast<LONG>(v * units_to_pixels + 0.5); };
  if (c.min_width > 0) {
    mmi->ptMinTrackSize.x = px(c.min_width) + chrome_width;
    applied = true;
  }
  if (c.min_height > 0) {
    mmi->ptMinTrackSize.y = px(c.min_height) + chrome_height;
    applied = true;
  }
  if (c.max_width > 0) {
    mmi->ptMaxTrackSize.x = px(c.max_width) + chrome_width;
    applied = true;
  }
  if (c.max_height > 0) {
    mmi->ptMaxTrackSize.y = px(c.max_height) + chrome_height;
    applied = true;
  }
  return applied;
}

bool WinGetNormalRect(void* hwnd_ptr, uint32_t window_id, int* x, int* y,
                      int* width, int* height) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd))
    return false;
  WINDOWPLACEMENT wp = {};
  wp.length = sizeof(wp);
  bool have = false;
  {
    std::lock_guard<std::mutex> lock(g_fs_mutex);
    auto it = g_fullscreen.find(window_id);
    if (it != g_fullscreen.end()) {
      wp = it->second.placement;
      have = true;
    }
  }
  if (!have && !GetWindowPlacement(hwnd, &wp))
    return false;
  RECT r = wp.rcNormalPosition;
  // rcNormalPosition is in workspace coordinates (relative to the work area
  // of the monitor); screen coordinates differ by the taskbar when it is on
  // the top or left.
  MONITORINFO mi = {};
  mi.cbSize = sizeof(mi);
  if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) {
    LONG dx = mi.rcWork.left - mi.rcMonitor.left;
    LONG dy = mi.rcWork.top - mi.rcMonitor.top;
    OffsetRect(&r, dx, dy);
  }
  if (x)
    *x = r.left;
  if (y)
    *y = r.top;
  if (width)
    *width = r.right - r.left;
  if (height)
    *height = r.bottom - r.top;
  return true;
}

std::vector<laufey_screen_t> WinGetScreens() {
  std::vector<laufey_screen_t> screens;
  EnumDisplayMonitors(nullptr, nullptr, CollectMonitor,
                      reinterpret_cast<LPARAM>(&screens));
  std::stable_partition(screens.begin(), screens.end(),
                        [](const laufey_screen_t& s) { return s.is_primary; });
  return screens;
}

int64_t WinScreenForWindow(void* hwnd_ptr) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd))
    return 0;
  MONITORINFOEXW mi = {};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi))
    return 0;
  std::string name = WideToUtf8(mi.szDevice);
  return HashDisplayName(name.data(), name.size());
}

void WinInstallDisplayWatcher() {
  if (g_display_watcher)
    return;
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = DisplayWatcherProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"LaufeyDisplayWatcher";
  RegisterClassExW(&wc);
  // A top-level window (never shown): WM_DISPLAYCHANGE and WM_SETTINGCHANGE
  // are broadcast to top-level windows only, so a message-only window would
  // miss them.
  g_display_watcher =
      CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0,
                      0, 0, nullptr, nullptr, wc.hInstance, nullptr);
}

uint32_t WinBuildNumber() {
  using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
  static uint32_t build = [] {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll)
      return 0u;
    auto fn = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(ntdll, "RtlGetVersion"));
    if (!fn)
      return 0u;
    RTL_OSVERSIONINFOW info = {};
    info.dwOSVersionInfoSize = sizeof(info);
    if (fn(&info) != 0)
      return 0u;
    return static_cast<uint32_t>(info.dwBuildNumber);
  }();
  return build;
}

namespace {

// Windows D4 (API 74): SetWindowCompositionAttribute dynamically resolved from
// user32.dll (no new link library). Keeps Acrylic blurred even when a window
// is inactive/unfocused (unlike DWMWA_SYSTEMBACKDROP_TYPE, which flattens to
// a solid fill on focus loss).
enum LaufeyAccentState : DWORD {
  kAccentDisabled = 0,
  kAccentEnableAcrylicBlurBehind = 4,
};

struct LaufeyAccentPolicy {
  DWORD accent_state;
  DWORD accent_flags;
  DWORD gradient_color;  // ABGR; alpha > 0 required for Acrylic
  DWORD animation_id;
};

struct LaufeyWindowCompositionAttribData {
  DWORD attrib;
  PVOID pv_data;
  SIZE_T cb_data;
};

constexpr DWORD kWcaAccentPolicy = 19;
constexpr DWORD kAccentFlagDrawGradient = 2;
constexpr DWORD kAcrylicActiveNeutralTint = 0x01000000;
using SetWindowCompositionAttributeFn =
    BOOL(WINAPI*)(HWND, LaufeyWindowCompositionAttribData*);

SetWindowCompositionAttributeFn WindowCompositionAttribFn() {
  static SetWindowCompositionAttributeFn fn = [] {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    return user32 ? reinterpret_cast<SetWindowCompositionAttributeFn>(
                        GetProcAddress(user32, "SetWindowCompositionAttribute"))
                  : nullptr;
  }();
  return fn;
}

bool WinApplyCompositionAccent(HWND hwnd, DWORD accent_state, DWORD flags,
                               DWORD gradient_color) {
  SetWindowCompositionAttributeFn fn = WindowCompositionAttribFn();
  if (!fn)
    return false;
  LaufeyAccentPolicy policy = {accent_state, flags, gradient_color, 0};
  LaufeyWindowCompositionAttribData data = {kWcaAccentPolicy, &policy,
                                            sizeof(policy)};
  return fn(hwnd, &data) != FALSE;
}

void WinResetCompositionAccent(HWND hwnd) {
  WinApplyCompositionAccent(hwnd, kAccentDisabled, 0, 0);
}

std::mutex g_win_app_active_mutex;
laufey_app_activation_fn g_win_app_active_handler = nullptr;
void* g_win_app_active_user_data = nullptr;
int g_win_app_active_last = -1;

}  // namespace

uint32_t WinBackdropCapabilities() {
  uint32_t build = WinBuildNumber();
  if (build >= 22621) {
    uint32_t caps = LAUFEY_WINDOW_CAP_BACKDROP_MICA |
                    LAUFEY_WINDOW_CAP_BACKDROP_ACRYLIC |
                    LAUFEY_WINDOW_CAP_BACKDROP_MICA_ALT;
    if (WindowCompositionAttribFn() != nullptr)
      caps |= LAUFEY_WINDOW_CAP_VIBRANCY_STATE;
    return caps;
  }
  if (build >= 22000)
    return LAUFEY_WINDOW_CAP_BACKDROP_MICA;
  return 0;
}

bool WinSetBackdropEx(void* hwnd_ptr, int backdrop, int vibrancy_state) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd))
    return false;
  uint32_t caps = WinBackdropCapabilities();
  uint32_t build = WinBuildNumber();

  // Windows D4 (API 74): Acrylic with VIBRANCY_STATE_ACTIVE uses
  // SetWindowCompositionAttribute(ACCENT_ENABLE_ACRYLICBLURBEHIND) so Acrylic
  // remains blurred even while the window is inactive / unfocused.
  if (WinShouldUseActiveAcrylicComposition(backdrop, vibrancy_state)) {
    if (!(caps & LAUFEY_WINDOW_CAP_BACKDROP_ACRYLIC))
      return false;
    if (WindowCompositionAttribFn() != nullptr) {
      if (build >= 22621) {
        int auto_type = kDwmsbtAuto;
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &auto_type,
                              sizeof(auto_type));
      }
      MARGINS margins = {-1, -1, -1, -1};
      DwmExtendFrameIntoClientArea(hwnd, &margins);
      if (WinApplyCompositionAccent(hwnd, kAccentEnableAcrylicBlurBehind,
                                    kAccentFlagDrawGradient,
                                    kAcrylicActiveNeutralTint)) {
        InvalidateRect(hwnd, nullptr, TRUE);
        return true;
      }
    }
    // Fall through to standard DWM Acrylic if SetWindowCompositionAttribute
    // is unavailable or declined.
  }

  int type = kDwmsbtAuto;
  switch (backdrop) {
    case LAUFEY_BACKDROP_NONE:
      break;
    case LAUFEY_BACKDROP_MICA:
      if (!(caps & LAUFEY_WINDOW_CAP_BACKDROP_MICA))
        return false;
      type = kDwmsbtMainWindow;
      break;
    case LAUFEY_BACKDROP_ACRYLIC:
      if (!(caps & LAUFEY_WINDOW_CAP_BACKDROP_ACRYLIC))
        return false;
      type = kDwmsbtTransientWindow;
      break;
    case LAUFEY_BACKDROP_MICA_ALT:
      if (!(caps & LAUFEY_WINDOW_CAP_BACKDROP_MICA_ALT))
        return false;
      type = kDwmsbtTabbedWindow;
      break;
    default:
      return false;
  }
  if (backdrop != LAUFEY_BACKDROP_NONE && caps == 0)
    return false;
  // Cleanly clear any active Acrylic composition attribute before applying
  // NONE or DWMWA_SYSTEMBACKDROP_TYPE (FOLLOWS_WINDOW / Mica / etc.).
  WinResetCompositionAccent(hwnd);
  // The backdrop shows through the client area only where the frame is
  // extended into it and nothing opaque is painted on top.
  MARGINS margins = {0, 0, 0, 0};
  if (backdrop != LAUFEY_BACKDROP_NONE)
    margins = {-1, -1, -1, -1};
  HRESULT hr = S_OK;
  if (build >= 22621) {
    hr = DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &type,
                               sizeof(type));
  } else if (build >= 22000) {
    BOOL on = backdrop == LAUFEY_BACKDROP_MICA ? TRUE : FALSE;
    hr = DwmSetWindowAttribute(hwnd, LAUFEY_DWMWA_MICA_EFFECT, &on, sizeof(on));
  } else if (backdrop == LAUFEY_BACKDROP_NONE) {
    return true;
  }
  if (FAILED(hr))
    return false;
  DwmExtendFrameIntoClientArea(hwnd, &margins);
  InvalidateRect(hwnd, nullptr, TRUE);
  return true;
}

bool WinSetBackdrop(void* hwnd_ptr, int backdrop) {
  return WinSetBackdropEx(hwnd_ptr, backdrop,
                          LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW);
}

bool WinIsAppActive() {
  HWND fg = GetForegroundWindow();
  if (!fg)
    return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  return pid != 0 && pid == GetCurrentProcessId();
}

void WinSetAppActivationHandler(laufey_app_activation_fn handler,
                                void* user_data) {
  std::lock_guard<std::mutex> lock(g_win_app_active_mutex);
  g_win_app_active_handler = handler;
  g_win_app_active_user_data = handler ? user_data : nullptr;
  g_win_app_active_last = handler ? (WinIsAppActive() ? 1 : 0) : -1;
}

void WinNotifyAppActivation(bool active) {
  laufey_app_activation_fn handler = nullptr;
  void* user_data = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_win_app_active_mutex);
    if (!g_win_app_active_handler)
      return;
    int state = active ? 1 : 0;
    if (g_win_app_active_last == state)
      return;
    g_win_app_active_last = state;
    handler = g_win_app_active_handler;
    user_data = g_win_app_active_user_data;
  }
  handler(active, user_data);
}

bool WinSetCornerPreference(void* hwnd_ptr, double corner_radius) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd) || WinBuildNumber() < 22000)
    return false;
  // DWM_WINDOW_CORNER_PREFERENCE, an enum DWM reads as a 32-bit int.
  int preference = WinCornerPreferenceForRadius(corner_radius);
  return SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE,
                                         &preference, sizeof(preference)));
}

namespace {

// uxtheme's SetWindowThemeAttribute, resolved once (uxtheme.dll is on every
// supported Windows; loaded here so backend-common needs no uxtheme.lib).
// WTA_OPTIONS and the WTNCA_* bits are spelled out so no SDK header is
// needed either.
struct LaufeyWtaOptions {
  DWORD flags;
  DWORD mask;
};
constexpr int kWtaNonClient = 1;            // WTA_NONCLIENT
constexpr DWORD kWtncaNoDrawCaption = 0x1;  // WTNCA_NODRAWCAPTION
constexpr DWORD kWtncaNoDrawIcon = 0x2;     // WTNCA_NODRAWICON
using SetWindowThemeAttributeFn = HRESULT(WINAPI*)(HWND, int, PVOID, DWORD);

SetWindowThemeAttributeFn ThemeAttributeFn() {
  static SetWindowThemeAttributeFn fn = [] {
    HMODULE uxtheme =
        LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return uxtheme ? reinterpret_cast<SetWindowThemeAttributeFn>(
                         GetProcAddress(uxtheme, "SetWindowThemeAttribute"))
                   : nullptr;
  }();
  return fn;
}

}  // namespace

bool WinTitleVisibilityAvailable() {
  return ThemeAttributeFn() != nullptr;
}

bool WinSetTitleVisibility(void* hwnd_ptr, int visibility) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd))
    return false;
  if (visibility != LAUFEY_TITLE_VISIBLE && visibility != LAUFEY_TITLE_HIDDEN)
    return false;
  // A window without a caption (frameless, WS_POPUP) has no title to hide.
  if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
    return false;
  SetWindowThemeAttributeFn fn = ThemeAttributeFn();
  if (!fn)
    return false;
  // The caption text and the icon go, the caption buttons and the drag area
  // stay; the window's text is unchanged, so the taskbar, alt-tab and the
  // task switcher still show it.
  LaufeyWtaOptions options;
  options.mask = kWtncaNoDrawCaption | kWtncaNoDrawIcon;
  options.flags = visibility == LAUFEY_TITLE_HIDDEN ? options.mask : 0;
  if (FAILED(fn(hwnd, kWtaNonClient, &options, sizeof(options))))
    return false;
  // Repaint the non-client area now.
  SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
               SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                   SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  RedrawWindow(hwnd, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
  return true;
}

void WinSubclassForStateChanges(void* hwnd_ptr, uint32_t window_id,
                                void (*on_change)(uint32_t window_id)) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !on_change)
    return;
  std::lock_guard<std::mutex> lock(g_subclass_mutex);
  if (g_subclasses.count(hwnd))
    return;
  Subclass sc;
  sc.window_id = window_id;
  sc.on_change = on_change;
  sc.original = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
      hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(StateSubclassProc)));
  if (sc.original)
    g_subclasses[hwnd] = sc;
}

void WinUnsubclassForStateChanges(void* hwnd_ptr) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  std::lock_guard<std::mutex> lock(g_subclass_mutex);
  auto it = g_subclasses.find(hwnd);
  if (it == g_subclasses.end())
    return;
  // Only put the original back if nobody subclassed on top of us since.
  if (IsWindow(hwnd) && GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
                            reinterpret_cast<LONG_PTR>(StateSubclassProc)) {
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(it->second.original));
  }
  g_subclasses.erase(it);
}

// --- Window stacking and the pointer (API 60) -------------------------------

namespace {

// On screen: shown, not minimized, and not cloaked (DWM cloaks the windows
// of the other virtual desktops, which stay "visible").
bool WinOnScreen(HWND hwnd) {
  if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
    return false;
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                      sizeof(cloaked))) &&
      cloaked != 0)
    return false;
  return true;
}

BOOL CALLBACK CollectStacking(HWND hwnd, LPARAM param) {
  auto* stacking = reinterpret_cast<std::vector<uintptr_t>*>(param);
  if (WinOnScreen(hwnd))
    stacking->push_back(reinterpret_cast<uintptr_t>(hwnd));
  return TRUE;
}

bool WinButtonDown(int vk) {
  return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

}  // namespace

std::vector<uint32_t> WinWindowZOrder(
    const std::vector<NativeWindow>& windows) {
  // EnumWindows walks the top-level windows from the top of the z-order down.
  std::vector<uintptr_t> stacking;
  EnumWindows(CollectStacking, reinterpret_cast<LPARAM>(&stacking));
  return StackedWindowIds(stacking, windows);
}

void WinPointerState(const std::vector<NativeWindow>& windows,
                     laufey_pointer_state_t* out) {
  POINT pt = {};
  GetCursorPos(&pt);
  out->x = pt.x;
  out->y = pt.y;
  // GetAsyncKeyState reports the physical buttons: with the buttons swapped
  // the right one is the primary.
  bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
  bool left = WinButtonDown(VK_LBUTTON);
  bool right = WinButtonDown(VK_RBUTTON);
  out->buttons = 0;
  if (swapped ? right : left)
    out->buttons |= LAUFEY_POINTER_BUTTON_PRIMARY;
  if (swapped ? left : right)
    out->buttons |= LAUFEY_POINTER_BUTTON_SECONDARY;
  if (WinButtonDown(VK_MBUTTON))
    out->buttons |= LAUFEY_POINTER_BUTTON_AUXILIARY;
  // The window under the point (of any process; a click-through window is
  // skipped by the OS), then its top-level window.
  out->window_id = 0;
  HWND under = WindowFromPoint(pt);
  HWND root = under ? GetAncestor(under, GA_ROOT) : nullptr;
  if (root && WinOnScreen(root))
    out->window_id =
        WindowIdForHandle(windows, reinterpret_cast<uintptr_t>(root));
}

}  // namespace laufey_common
