// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#include "runtime_loader.h"
#include "laufey_backend_common.h"
#include "laufey_dock_badge.h"
#include "laufey_dock_progress.h"
#include "laufey_controller_retry.h"
#include "laufey_devtools_windows.h"
#include "laufey_quit_request.h"
#include "laufey_media_capture.h"
#include "laufey_will_navigate.h"
#include "laufey_io.h"
#include "laufey_jump_list.h"
#include "laufey_message_dialog.h"
#include "laufey_platform_features.h"
#include "laufey_launch_args.h"
#include "laufey_launch_config.h"
#include "laufey_system.h"
#include "laufey_single_instance.h"
#include "laufey_bridge_origin.h"
#include "laufey_downloads.h"
#include "scheme_download.h"
#include "laufey_navigation_guard.h"
#include "laufey_json.h"
#include "laufey_passkey.h"
#include "laufey_scheme_registry.h"
#include "laufey_ui_tasks.h"
#include "laufey_window.h"
#include "laufey_accessibility.h"
#include "laufey_speech_recognition.h"
#include "init_script.h"
#include "wv2_scheme_stream.h"
#include <win32_menu.h>
#include "laufey_menu_snapshot.h"
#include "laufey_notifications.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <wrl.h>

// windows.h defines CreateWindow as a macro which conflicts with
// LaufeyBackend::CreateWindow
#undef CreateWindow

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "windowscodecs.lib")

// WebView2 headers
#include "WebView2.h"
#include "WebView2EnvironmentOptions.h"
#include "child_webview_win.h"
#include "webauthn_bridge_win.h"

#include <shlwapi.h>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <deque>
#include <map>
#include <mutex>
#include <chrono>
#include <condition_variable>
#include <future>
#include <vector>
#include <functional>
#include <memory>
#include <thread>
#include <algorithm>
#include <cmath>

using namespace Microsoft::WRL;

namespace keyboard {

// VK → W3C key/code mapping lives in backend-common
// (laufey_common::VkToKey / VkToCode). These thin wrappers extract
// the Windows-only state (GetKeyState / lParam scancode) and forward.
inline std::string VirtualKeyToKey(WPARAM vk, LPARAM /*lParam*/) {
  bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  bool caps = (GetKeyState(VK_CAPITAL) & 0x0001) != 0;
  return laufey_common::VkToKey(static_cast<int>(vk), 0, shift, caps);
}

inline std::string VirtualKeyToCode(WPARAM vk, LPARAM lParam) {
  bool is_extended = (lParam & (1 << 24)) != 0;
  uint32_t scancode = static_cast<uint32_t>((lParam >> 16) & 0xFF);
  return laufey_common::VkToCode(static_cast<int>(vk), is_extended, scancode);
}

inline uint32_t GetLaufeyModifiers() {
  uint32_t modifiers = 0;
  if (GetKeyState(VK_SHIFT) & 0x8000)
    modifiers |= LAUFEY_MOD_SHIFT;
  if (GetKeyState(VK_CONTROL) & 0x8000)
    modifiers |= LAUFEY_MOD_CONTROL;
  if (GetKeyState(VK_MENU) & 0x8000)
    modifiers |= LAUFEY_MOD_ALT;
  if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000)
    modifiers |= LAUFEY_MOD_META;
  return modifiers;
}

}  // namespace keyboard

using laufey_common::Utf8ToWide;
using laufey_common::WideToUtf8;

// HWND → laufey_id mapping
static std::map<HWND, uint32_t> g_hwnd_to_laufey_id;
static std::recursive_mutex g_hwnd_mutex;

static uint32_t LaufeyIdForHwnd(HWND hwnd) {
  if (!hwnd)
    return 0;
  std::lock_guard<std::recursive_mutex> lock(g_hwnd_mutex);
  auto it = g_hwnd_to_laufey_id.find(hwnd);
  return it != g_hwnd_to_laufey_id.end() ? it->second : 0;
}

// Per-window state
struct WinWindowState {
  uint32_t window_id;
  HWND hwnd;
  ComPtr<ICoreWebView2Controller> controller;
  ComPtr<ICoreWebView2> webview;
  // The environment the controller was created from; child web views
  // (API 58) create theirs from it.
  ComPtr<ICoreWebView2Environment> environment;
  bool webview_ready = false;
  // The web view will never be ready: its environment or controller failed,
  // or kWebViewReadyTimeoutMs passed since the window was created.
  bool webview_failed = false;
  // Calls that need the web view (print_to_pdf, execute_js, open_devtools)
  // made before it was ready. Each runs once with a null error when it is
  // ready, or with an error when it never will be (kWebViewNotReady) or the
  // window closes ("window not found"). UI thread, under windows_mutex_.
  std::vector<std::function<void(const char* error)>> ready_waiters;
  // The thread timer that ends the wait (SetTimer with no window); 0 once
  // the web view is ready or has failed.
  UINT_PTR ready_timer = 0;
  std::wstring pending_url;
  std::wstring pending_title;
  // LAUFEY_BACKDROP_* behind the page (API 38); not NONE means the client
  // area is left unpainted and the web view background is transparent.
  int backdrop = LAUFEY_BACKDROP_NONE;
  // LAUFEY_WINDOW_FLAG_TRANSPARENT (API 50 on WebView2): per-pixel alpha
  // through DWM, the client area left unpainted and the web view's default
  // background transparent.
  bool transparent = false;
  // LAUFEY_WINDOW_FLAG_NO_ACTIVATE: Show() uses SW_SHOWNOACTIVATE.
  bool no_activate = false;
  // OS-attached owner window ID (API 70, 0 = top-level unowned).
  uint32_t parent_window_id = 0;
  // DevTools (API 40). WebView2 opens them in a top-level window of its
  // browser process and has no API to close them or ask whether they are
  // open, so the window open_devtools brought up is tracked.
  UINT32 browser_pid = 0;
  HWND devtools_hwnd = nullptr;
  // open_devtools calls whose DevTools window hasn't been found yet (it
  // appears asynchronously), and whether a close_devtools came meanwhile:
  // that window is closed as soon as it is found, and the DevTools read as
  // closed until then. UI thread / the finder threads, under windows_mutex_.
  int devtools_opening = 0;
  bool devtools_close_pending = false;
  // An open_devtools whose DevTools window hasn't been found yet, and the
  // DevTools windows of the browser process when it was called: one not
  // among them is this view's whenever it turns up, even after the finder
  // thread has given up (DevTools can take many seconds to show on a loaded
  // machine). Cleared once found, or by close_devtools.
  bool devtools_awaiting = false;
  std::vector<laufey_common::DevToolsWindowSeen> devtools_before;
  // The DevTools window this view last asked to close, until it is gone. A
  // WM_CLOSE that reaches a DevTools window the moment it shows can be
  // dropped, and the window then stays open while the view reads its
  // DevTools as closed; the close is asked again until it takes
  // (CloseDevToolsWindow), and an open_devtools meanwhile adopts that window
  // instead of waiting for a new one.
  HWND devtools_closing = nullptr;
  // Whether devtools_hwnd has been seen shown since it was adopted: the
  // window is adopted when the engine creates it, hidden; once shown, hidden
  // again means it is closing (Chromium hides a DevTools window, then
  // destroys it).
  bool devtools_seen_visible = false;
  // An open_devtools waiting for another view of the same browser process to
  // find its DevTools window first (devtools_open_owner_).
  bool devtools_queued = false;
  // An open_devtools waiting for the view's previous DevTools window to be
  // destroyed (devtools_closing): the close watcher starts it.
  bool devtools_open_after_close = false;
  // CreateCoreWebView2Controller failures so far, and when the first was
  // (GetTickCount64), for the retry budget (RetryControllerCreation).
  int controller_failures = 0;
  ULONGLONG first_controller_failure = 0;
  // LAUFEY_TRACE_NETWORK=1: the DevTools event receivers, held for the
  // window's life.
  std::vector<ComPtr<ICoreWebView2DevToolsProtocolEventReceiver>>
      trace_receivers;
  // The entries the window's app menu was last built from
  // (set_application_menu): menu_snapshot's ids and roles. Under
  // windows_mutex_.
  std::shared_ptr<const std::vector<laufey_common::MenuEntry>> app_menu;
};

// Custom window message for UI tasks
#define WM_UI_TASK (WM_USER + 1)

// How long a window's web view may take to become ready, from the window's
// creation, before calls waiting for it are answered with kWebViewNotReady.
// WebView2 creates its environment and controller asynchronously; on a busy
// machine the first environment has taken over 30 s. Shorter than the capi
// layer's 60 s print_to_pdf watchdog, so a PDF asked for at creation gets
// this error rather than the watchdog's timeout.
constexpr UINT kWebViewReadyTimeoutMs = 45000;
// The error a call that needs the web view answers when it never became
// ready (distinct from "window not found", which means no such window).
constexpr char kWebViewNotReady[] =
    "web view not ready (its WebView2 controller was not created)";
// A window's failed CreateCoreWebView2Controller is retried. WebView2's
// contract (ICoreWebView2Environment::CreateCoreWebView2Controller): the app
// retries a failed creation, starting again from a new environment, unless
// the error is ERROR_INVALID_STATE (a running instance with other
// environment options) or the parent window is gone (E_ABORT). Without the
// retry a window whose one creation failed (seen on CI right after another
// launch of the same app) never gets a web view: no page, no DevTools. When
// and for how long: laufey_controller_retry.h.
// How long the DevTools finder thread looks for the window an
// open_devtools brought up; past it FindDevToolsWindow still adopts it.
constexpr ULONGLONG kDevToolsFindMs = 30000;
// How long a DevTools window this view closed is watched until it is gone,
// and how often its close is asked again.
constexpr ULONGLONG kDevToolsCloseWatchMs = 10000;
constexpr DWORD kDevToolsCloseRetryMs = 500;

// LAUFEY_TRACE_PERMISSIONS=1: one stderr line per permission request the
// engine raises for a window (its kind, raw too, the URI, whether a user
// gesture started it, and the state the handlers left), and per renderer or
// browser process failure and certificate error. Off by default: no handler
// is added then.
static bool TracePermissionsEnabled() {
  static const bool enabled = [] {
    const char* v = std::getenv("LAUFEY_TRACE_PERMISSIONS");
    return v && std::string(v) == "1";
  }();
  return enabled;
}

// LAUFEY_TRACE_NETWORK=1: the engine's own account of the page's requests,
// from the DevTools protocol (Network.requestWillBeSent for loopback and
// private addresses, Network.loadingFailed with its blockedReason /
// corsErrorStatus, Log.entryAdded, Runtime.consoleAPICalled and
// Runtime.exceptionThrown), one stderr line each. Off by default: nothing is
// enabled or subscribed then.
static bool TraceNetworkEnabled() {
  static const bool enabled = [] {
    const char* v = std::getenv("LAUFEY_TRACE_NETWORK");
    return v && std::string(v) == "1";
  }();
  return enabled;
}

static const char* PermissionKindName(COREWEBVIEW2_PERMISSION_KIND kind) {
  switch (kind) {
    case COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION:
      return "unknown";
    case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE:
      return "microphone";
    case COREWEBVIEW2_PERMISSION_KIND_CAMERA:
      return "camera";
    case COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION:
      return "geolocation";
    case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS:
      return "notifications";
    case COREWEBVIEW2_PERMISSION_KIND_OTHER_SENSORS:
      return "other-sensors";
    case COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ:
      return "clipboard-read";
    case COREWEBVIEW2_PERMISSION_KIND_MULTIPLE_AUTOMATIC_DOWNLOADS:
      return "multiple-automatic-downloads";
    case COREWEBVIEW2_PERMISSION_KIND_FILE_READ_WRITE:
      return "file-read-write";
    case COREWEBVIEW2_PERMISSION_KIND_AUTOPLAY:
      return "autoplay";
    case COREWEBVIEW2_PERMISSION_KIND_LOCAL_FONTS:
      return "local-fonts";
    case COREWEBVIEW2_PERMISSION_KIND_MIDI_SYSTEM_EXCLUSIVE_MESSAGES:
      return "midi-sysex";
    case COREWEBVIEW2_PERMISSION_KIND_WINDOW_MANAGEMENT:
      return "window-management";
    default:
      return "other";
  }
}

static const char* PermissionStateName(COREWEBVIEW2_PERMISSION_STATE state) {
  switch (state) {
    case COREWEBVIEW2_PERMISSION_STATE_DEFAULT:
      return "default";
    case COREWEBVIEW2_PERMISSION_STATE_ALLOW:
      return "allow";
    case COREWEBVIEW2_PERMISSION_STATE_DENY:
      return "deny";
    default:
      return "?";
  }
}

// Test hook (LAUFEY_TEST_WV2_CONTROLLER_FAILURES=<n>): the process's first n
// successful CreateCoreWebView2Controller completions are treated as
// failures (E_FAIL; the controller is closed), so the documented retry runs
// on demand. Off (0) by default. UI thread.
static bool TestFailController() {
  static int left = [] {
    char buf[16] = {};
    DWORD n = GetEnvironmentVariableA("LAUFEY_TEST_WV2_CONTROLLER_FAILURES",
                                      buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf))
      return 0;
    return static_cast<int>(strtoul(buf, nullptr, 10));
  }();
  if (left <= 0)
    return false;
  left--;
  return true;
}

struct UiTaskData {
  void (*task)(void*);
  void* data;
};

// ============================================================================
// Window geometry units
// ============================================================================
//
// Sizes, positions and size constraints cross the C ABI in DIP (CSS pixels at
// the page's zoom 1), as on the other backends, and a window's size is its
// client (page) area; get_outer_size is the whole frame. HWNDs work in
// physical pixels (the process is per-monitor DPI aware), so a window's
// geometry converts with its own DPI and a screen's with its monitor's.

namespace {

double WinWindowScale(HWND hwnd) {
  UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;
  return dpi ? dpi / 96.0 : 1.0;
}

double WinMonitorScale(HMONITOR monitor) {
  UINT dpi_x = 96, dpi_y = 96;
  if (!monitor ||
      FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y)) ||
      dpi_x == 0)
    return 1.0;
  return dpi_x / 96.0;
}

int WinToDip(LONG px, double scale) {
  return static_cast<int>(std::lround(px / scale));
}

LONG WinToPx(int dip, double scale) {
  return static_cast<LONG>(std::lround(dip * scale));
}

// The frame's physical size around a client area of `width` x `height`
// physical pixels: the window's current frame (title bar, borders, a menu
// bar however many rows it wraps to), or the style's frame while there is
// no client area to measure (minimized).
SIZE WinFrameForClient(HWND hwnd, LONG width, LONG height) {
  RECT window_rect, client;
  if (!IsIconic(hwnd) && GetWindowRect(hwnd, &window_rect) &&
      GetClientRect(hwnd, &client) && client.right > 0 && client.bottom > 0) {
    return {width + (window_rect.right - window_rect.left) - client.right,
            height + (window_rect.bottom - window_rect.top) - client.bottom};
  }
  RECT r = {0, 0, width, height};
  AdjustWindowRectExForDpi(
      &r, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
      GetMenu(hwnd) != nullptr,
      static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)),
      GetDpiForWindow(hwnd));
  return {r.right - r.left, r.bottom - r.top};
}

// Resizes `hwnd` so its client area is `width` x `height` DIP.
void WinSetClientSize(HWND hwnd, int width, int height, UINT extra_flags) {
  double scale = WinWindowScale(hwnd);
  LONG cw = WinToPx(width, scale), ch = WinToPx(height, scale);
  SIZE frame = WinFrameForClient(hwnd, cw, ch);
  SetWindowPos(hwnd, nullptr, 0, 0, frame.cx, frame.cy,
               SWP_NOMOVE | SWP_NOZORDER | extra_flags);
  // A menu bar can wrap to another row at the new width; correct once.
  RECT client;
  if (!IsIconic(hwnd) && GetClientRect(hwnd, &client) &&
      (client.right != cw || client.bottom != ch)) {
    frame = WinFrameForClient(hwnd, cw, ch);
    SetWindowPos(hwnd, nullptr, 0, 0, frame.cx, frame.cy,
                 SWP_NOMOVE | SWP_NOZORDER | extra_flags);
  }
}

// The frame (physical) around the client area while the window was last in
// the normal state, for normal bounds of a maximized / fullscreen window.
// Noted and forgotten on the UI thread, read from the runtime's thread
// (get_window_normal_bounds): every access holds WinNormalFramesMutex().
std::map<HWND, SIZE>& WinNormalFrames() {
  static std::map<HWND, SIZE> frames;
  return frames;
}

std::mutex& WinNormalFramesMutex() {
  static std::mutex mutex;
  return mutex;
}

void WinNoteNormalFrame(HWND hwnd) {
  RECT window_rect, client;
  if (GetWindowRect(hwnd, &window_rect) && GetClientRect(hwnd, &client) &&
      client.right > 0 && client.bottom > 0) {
    std::lock_guard<std::mutex> lock(WinNormalFramesMutex());
    WinNormalFrames()[hwnd] = {
        (window_rect.right - window_rect.left) - client.right,
        (window_rect.bottom - window_rect.top) - client.bottom};
  }
}

void WinForgetNormalFrame(HWND hwnd) {
  std::lock_guard<std::mutex> lock(WinNormalFramesMutex());
  WinNormalFrames().erase(hwnd);
}

// The noted normal frame of `hwnd`, if any.
bool WinNormalFrame(HWND hwnd, SIZE* frame) {
  std::lock_guard<std::mutex> lock(WinNormalFramesMutex());
  auto it = WinNormalFrames().find(hwnd);
  if (it == WinNormalFrames().end())
    return false;
  *frame = it->second;
  return true;
}

// A screen rectangle in its monitor's DIP.
void WinScreenRectToDip(int* x, int* y, int* width, int* height) {
  RECT r = {*x, *y, *x + *width, *y + *height};
  double scale = WinMonitorScale(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST));
  *x = WinToDip(r.left, scale);
  *y = WinToDip(r.top, scale);
  *width = WinToDip(r.right - r.left, scale);
  *height = WinToDip(r.bottom - r.top, scale);
}

}  // namespace

// ============================================================================
// Custom URL scheme handling (in-process transport)
// ============================================================================
//
// Serves "app" and every scheme the embedder registered through
// register_scheme_handler. WebView2 learns custom schemes from
// CoreWebView2CustomSchemeRegistration entries on the *environment options*,
// so the set is fixed when the first window's environment is created (see
// SchemesForEnvironment); each is TreatAsSecure (secure context,
// `<scheme>://<host>` origin, per-origin storage) with an authority component.

namespace {

std::wstring SchemeUtf8ToWide(const std::string& s) {
  if (s.empty())
    return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                              nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0],
                      n);
  return w;
}

// The exchange itself (buffered, or streamed through the page shim) lives in
// wv2_scheme_stream.cc.

// WebView2 reads a few environment variables of its own when an environment
// is created: extra Chromium switches, another browser binary, another
// profile, a script debugger. A packaged app with DevTools off clears them
// from its process environment first, once, so whoever starts it can't reopen
// what it closed (laufey_common::WebView2EnvironmentOverridesToClear).
void ClearWebView2EnvironmentOverrides() {
  static const bool done = [] {
    const bool packaged =
        laufey_common::IsPackagedLaunch(!LaufeyFindColocatedRuntime().empty());
    for (const std::string& name :
         laufey_common::WebView2EnvironmentOverridesToClear(
             packaged, laufey_common::LaunchInspectable())) {
      std::wstring wname = SchemeUtf8ToWide(name);
      if (GetEnvironmentVariableW(wname.c_str(), nullptr, 0) == 0)
        continue;  // not set
      std::cerr << "laufey: ignoring " << name
                << " (a packaged app with DevTools off)" << std::endl;
      SetEnvironmentVariableW(wname.c_str(), nullptr);
    }
    return true;
  }();
  (void)done;
}

}  // namespace

// ============================================================================
// WebView2 Backend
// ============================================================================

class WebView2Backend;
static WebView2Backend* g_win_backend = nullptr;
// Web view readiness timers (SetTimer ids) → window id. UI thread only.
static std::map<UINT_PTR, uint32_t> g_ready_timers;

class WebView2Backend : public LaufeyBackend {
 public:
  WebView2Backend();
  ~WebView2Backend() override;

  void CreateWindow(uint32_t window_id, int width, int height) override;
  void CreateWindowEx(uint32_t window_id, int width, int height,
                      uint32_t flags) override;
  bool CreateChildWindow(uint32_t window_id, uint32_t parent_window_id,
                         int width, int height, uint32_t flags) override;
  void CloseWindow(uint32_t window_id) override;

  void Navigate(uint32_t window_id, const std::string& url) override;
  // Record a scheme the embedder registered so the WebView2 environment
  // registers it as a secure custom scheme, next to "app". Must be called
  // before the first window: WebView2 fixes the set per environment.
  void RegisterSchemeHandler(const std::string& scheme) override;
  void OpenExternalURL(const std::string& url) override;
  void SetTitle(uint32_t window_id, const std::string& title) override;
  void ExecuteJs(uint32_t window_id, const std::string& script,
                 laufey_js_result_fn callback, void* callback_data) override;
  void Quit() override;
  void WatchSessionEnd() override;
  void SetWindowSize(uint32_t window_id, int width, int height) override;
  void GetWindowSize(uint32_t window_id, int* width, int* height) override;
  void GetWindowOuterSize(uint32_t window_id, int* width, int* height) override;
  double GetWindowScaleFactor(uint32_t window_id) override;
  void SetWindowPosition(uint32_t window_id, int x, int y) override;
  void GetWindowPosition(uint32_t window_id, int* x, int* y) override;
  void GetWindowInnerPosition(uint32_t window_id, int* x, int* y) override;
  void SetResizable(uint32_t window_id, bool resizable) override;
  bool IsResizable(uint32_t window_id) override;
  void SetAlwaysOnTop(uint32_t window_id, bool always_on_top) override;
  bool IsAlwaysOnTop(uint32_t window_id) override;
  void SetWindowOpacity(uint32_t window_id, double opacity) override;
  double GetWindowOpacity(uint32_t window_id) override;
  void SetClickPassthrough(uint32_t window_id, bool enabled) override;
  bool IsClickPassthrough(uint32_t window_id) override;
  uint32_t OverlayCapabilities() override;
  void SetInputRegion(uint32_t window_id,
                      const laufey_common::InputRegion& region) override;
  bool SetSkipTaskbar(uint32_t window_id, bool skip) override;
  bool SetWindowLevel(uint32_t window_id, int32_t level) override;
  void SetTrayEventHandler(uint32_t tray_id, laufey_tray_event_fn handler,
                           void* user_data) override {
    laufey_common::SetTrayEventHandlerWin(tray_id, handler, user_data);
  }
  uint32_t TrayCapabilities() override {
    return laufey_common::TrayCapabilitiesWin();
  }
  bool PopUpTrayMenu(uint32_t tray_id) override {
    return laufey_common::PopUpTrayMenuWin(tray_id);
  }
  bool IsVisible(uint32_t window_id) override;
  void Show(uint32_t window_id) override;
  void Hide(uint32_t window_id) override;
  void Focus(uint32_t window_id) override;

  // Window state, constraints, screens and backdrop (API >= 38).
  uint32_t WindowCapabilities() override;
  void SetWindowState(uint32_t window_id, int action) override;
  uint32_t GetWindowState(uint32_t window_id) override;
  void SetWindowStateHandler(laufey_window_state_fn handler,
                             void* user_data) override {
    laufey_common::SetWindowStateHandler(handler, user_data);
  }
  void SetWindowSizeConstraints(uint32_t window_id, int min_width,
                                int min_height, int max_width,
                                int max_height) override;
  void GetWindowSizeConstraints(uint32_t window_id, int* min_width,
                                int* min_height, int* max_width,
                                int* max_height) override;
  size_t GetScreens(laufey_screen_t* out, size_t capacity) override {
    // In each monitor's DIP (see "Window geometry units").
    std::vector<laufey_screen_t> screens = laufey_common::WinGetScreens();
    for (auto& s : screens) {
      double k = s.scale_factor > 0 ? s.scale_factor : 1.0;
      s.x = WinToDip(s.x, k);
      s.y = WinToDip(s.y, k);
      s.width = WinToDip(s.width, k);
      s.height = WinToDip(s.height, k);
      s.work_x = WinToDip(s.work_x, k);
      s.work_y = WinToDip(s.work_y, k);
      s.work_width = WinToDip(s.work_width, k);
      s.work_height = WinToDip(s.work_height, k);
    }
    return laufey_common::CopyScreens(screens, out, capacity);
  }
  int64_t GetWindowScreen(uint32_t window_id) override;
  size_t GetWindowZOrder(uint32_t* out, size_t capacity) override;
  bool GetPointerState(laufey_pointer_state_t* out) override;
  // Every window as laufey_common::NativeWindow. Any thread.
  std::vector<laufey_common::NativeWindow> NativeWindows();
  void SetDisplayChangedHandler(laufey_display_changed_fn handler,
                                void* user_data) override;
  bool SetWindowTitleVisibility(uint32_t window_id, int visibility) override;
  // Child web views (API 58): child_webview_win.cc, on the UI thread.
  uint32_t WebViewCapabilities() override {
    return laufey_child_webview_win::Capabilities();
  }
  uint32_t CreateWebView(uint32_t window_id, const std::string& options_json,
                         laufey_webview_event_fn on_event, void* user_data,
                         int32_t* status_out) override;
  bool WebViewSetBounds(uint32_t webview_id, double x, double y, double width,
                        double height) override;
  bool WebViewSetVisible(uint32_t webview_id, bool visible) override;
  int32_t WebViewNavigate(uint32_t webview_id, const std::string& url) override;
  bool WebViewCommand(uint32_t webview_id, int32_t command) override;
  std::string WebViewState(uint32_t webview_id) override;
  void WebViewEvaluate(uint32_t webview_id, const std::string& script,
                       laufey_webview_eval_fn callback,
                       void* user_data) override;
  void WebViewCapture(uint32_t webview_id, int32_t format, int32_t quality,
                      double scale, laufey_webview_capture_fn callback,
                      void* user_data) override;
  bool WebViewClose(uint32_t webview_id) override;
  bool WebViewSetForwardKeys(uint32_t webview_id,
                             const std::vector<std::string>& keys) override;
  int32_t WebViewDownloadControl(uint32_t webview_id, uint32_t download_id,
                                 int32_t action,
                                 const std::string& path) override;
  int32_t WebViewPermissionRespond(uint32_t webview_id, uint32_t request_id,
                                   bool allow) override;
  void WebViewClearData(const laufey_common::WebViewClearRequest& request,
                        laufey_webview_clear_data_fn done,
                        void* user_data) override;
  uint32_t WebViewContentRuleActions() override {
    return laufey_child_webview_win::ContentRuleActions();
  }
  // API 66: laufey's matcher (WebView2 has no content blocker). The list is
  // installed and the views' filters set on the UI thread, then answered.
  void WebViewContentRulesInstall(
      const std::string& identifier,
      std::shared_ptr<const laufey_common::ContentRuleList> list,
      const std::string& /*json*/,
      std::shared_ptr<laufey_common::ContentRulesAnswer> answer) override {
    std::string id = identifier;
    RunOnUiThread([id, list, answer] {
      laufey_common::FinishContentRulesAdd(
          id, list, laufey_child_webview_win::ContentRuleActions(), answer,
          [] { laufey_child_webview_win::ApplyContentRules(); });
    });
  }
  void WebViewContentRulesRemove(
      const std::string& /*identifier*/,
      std::shared_ptr<laufey_common::ContentRulesAnswer> answer) override {
    RunOnUiThread([answer] {
      laufey_child_webview_win::ApplyContentRules();
      answer->Ok();
    });
  }
  void WebViewContentRulesApply() override {
    RunOnUiThread([] { laufey_child_webview_win::ApplyContentRules(); });
  }
  std::string MenuSnapshot(int32_t kind, uint32_t id) override;
  bool WebViewRestack(uint32_t window_id,
                      const std::vector<uint32_t>& bottom_to_top) override;
  int32_t WebViewOpenDevTools(uint32_t webview_id) override;
  bool WebViewPrint(uint32_t webview_id) override;
  uint32_t WebViewCapabilitiesEx() override {
    return laufey_child_webview_win::CapabilitiesEx();
  }
  int32_t WebViewLoadFile(uint32_t webview_id, const std::string& file_url,
                          const std::string& read_access_url) override;
  int32_t WebViewGetSecurityInfo(uint32_t webview_id,
                                 laufey_webview_eval_fn callback,
                                 void* user_data) override;
  int32_t WebViewCertErrorRespond(uint32_t webview_id, uint64_t request_id,
                                  bool allow) override;
  int32_t WebViewTerminateProcess(uint32_t webview_id) override;
  int32_t WebViewGetProcessInfo(uint32_t webview_id,
                                laufey_webview_eval_fn callback,
                                void* user_data) override;
  int32_t WebViewSetPrivacyPolicy(
      const std::string& partition,
      const laufey_common::WebViewPrivacyPolicy& policy,
      laufey_webview_eval_fn callback, void* user_data) override;
  int32_t WebViewSetInspectable(uint32_t webview_id, bool inspectable) override;
  int32_t WebViewIsInspectable(uint32_t webview_id) override;
  int32_t WebViewPrintToPdf(uint32_t webview_id,
                            const laufey_common::WebViewPdfOptions& opts,
                            laufey_webview_capture_fn callback,
                            void* user_data) override;
  int32_t WebViewSetMuted(uint32_t webview_id, bool muted) override;
  int32_t WebViewIsMuted(uint32_t webview_id) override;
  int32_t WebViewTogglePip(uint32_t webview_id, laufey_webview_eval_fn callback,
                           void* user_data) override;
  int32_t WebViewGetMediaState(uint32_t webview_id,
                               laufey_webview_eval_fn callback,
                               void* user_data) override;
  int32_t WebViewCdpSend(uint32_t webview_id, const std::string& method,
                         const std::string& params_json,
                         laufey_webview_eval_fn callback,
                         void* user_data) override;
  int32_t WebViewCdpSubscribe(uint32_t webview_id,
                              const std::string& event_name) override;
  int32_t WebViewCdpUnsubscribe(uint32_t webview_id,
                                const std::string& event_name) override;
  int32_t WebViewExtensionLoad(const std::string& partition,
                               const std::string& path,
                               laufey_webview_eval_fn callback,
                               void* user_data) override;
  int32_t WebViewExtensionList(const std::string& partition,
                               laufey_webview_eval_fn callback,
                               void* user_data) override;
  int32_t WebViewExtensionSetEnabled(const std::string& partition,
                                     const std::string& extension_id,
                                     bool enabled,
                                     laufey_webview_eval_fn callback,
                                     void* user_data) override;
  int32_t WebViewExtensionRemove(const std::string& partition,
                                 const std::string& extension_id,
                                 laufey_webview_eval_fn callback,
                                 void* user_data) override;
  int32_t WebViewSetSuspended(uint32_t webview_id, bool suspended,
                              laufey_webview_eval_fn callback,
                              void* user_data) override;
  int32_t WebViewIsSuspended(uint32_t webview_id) override;
  int32_t WebViewCaptureEx(uint32_t webview_id,
                           const laufey_common::WebViewCaptureOptions& opts,
                           laufey_webview_capture_fn callback,
                           void* user_data) override;
  int32_t WebViewListCookies(const std::string& partition,
                             const std::string& domain,
                             laufey_webview_eval_fn callback,
                             void* user_data) override;
  int32_t WebViewDeleteCookie(
      const std::string& partition,
      const laufey_common::WebViewDeleteCookieRequest& req,
      laufey_webview_eval_fn callback, void* user_data) override;
  int32_t WebViewSetNowPlaying(
      uint32_t webview_id,
      const laufey_common::WebViewNowPlayingFields& meta) override;
  void ShowWindowInactive(uint32_t window_id) override;
  bool IsAppActive() override;
  void SetAppActivationHandler(laufey_app_activation_fn handler,
                               void* user_data) override;
  int32_t WindowDownloadUrl(uint32_t window_id, const std::string& url,
                            const std::string& options_json) override;
  int32_t WebViewDownloadUrl(uint32_t webview_id, const std::string& url,
                             const std::string& options_json) override;
  bool GetAccessibilitySettings(char** json_out) override;
  void SetAccessibilityHandler(laufey_accessibility_fn handler,
                               void* user_data) override;
  // Extended backdrop (API 62 corners + API 74 Windows D4 active Acrylic).
  bool SetWindowBackdropEx(uint32_t window_id, int backdrop, int material,
                           int vibrancy_state, double corner_radius) override;
  bool SetWindowBackdrop(uint32_t window_id, int backdrop,
                         int material) override;
  bool GetWindowNormalBounds(uint32_t window_id, int* x, int* y, int* width,
                             int* height) override;
  void SetQuitOnLastWindowClosed(bool quit) override {
    laufey_common::SetQuitOnLastWindowClosed(quit);
  }
  bool PostUiTask(void (*task)(void*), void* data) override;
  void SetSecondInstanceHandler(laufey_second_instance_fn handler,
                                void* user_data) override {
    laufey_common::SetSecondInstanceHandler(handler, user_data);
  }

  void InvokeJsCallback(uint32_t window_id, uint64_t callback_id,
                        laufey::ValuePtr args) override;
  void ReleaseJsCallback(uint32_t window_id, uint64_t callback_id) override;
  void RespondToJsCall(uint32_t window_id, uint64_t call_id,
                       laufey::ValuePtr result,
                       laufey::ValuePtr error) override;

  void Run() override;

  void SetApplicationMenu(uint32_t window_id, laufey_value_t* menu_template,
                          const laufey_backend_api_t* api,
                          laufey_menu_click_fn on_click,
                          void* on_click_data) override;

  void ShowContextMenu(uint32_t window_id, int x, int y,
                       laufey_value_t* menu_template,
                       const laufey_backend_api_t* api,
                       laufey_menu_click_fn on_click,
                       void* on_click_data) override;

  void OpenDevTools(uint32_t window_id) override;

  void PrintToPdf(uint32_t window_id, laufey_pdf_result_fn callback,
                  void* callback_data) override;

  uint32_t PasskeyCapabilities() override {
    return laufey_common::PasskeyCapabilitiesWin();
  }
  // The page WebAuthn provider hook (API 63; webauthn_bridge_win.h).
  void SetWebAuthnProvider(laufey_webauthn_provider_fn handler, void* user_data,
                           uint32_t flags) override {
    laufey_webauthn_win::SetProvider(handler, user_data, flags);
  }
  int32_t WebAuthnProviderRespond(uint64_t id, const char* json) override {
    return laufey_webauthn_win::Respond(id, json);
  }
  void Share(uint32_t window_id, const laufey_common::ShareRequest& request,
             laufey_share_fn callback, void* user_data) override;
  void PasskeyRequest(uint32_t window_id, uint32_t kind,
                      const char* options_json,
                      laufey_passkey_result_fn callback,
                      void* user_data) override;
  // Windows Hello's dialog owner for the platform authenticator (API 64).
  bool UserVerificationWindow(uint32_t window_id, void** native) override {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    WinWindowState* state = GetWindow(window_id);
    *native = state ? state->hwnd : nullptr;
    return *native != nullptr;
  }

  int ShowDialog(uint32_t window_id, int dialog_type, const std::string& title,
                 const std::string& message, const std::string& default_value,
                 char** out_input_value) override;

  char* ReadClipboardText() override {
    return laufey_common::ClipboardReadTextWin();
  }
  void WriteClipboardText(const std::string& text) override {
    laufey_common::ClipboardWriteTextWin(text);
  }

  // Drag and drop, file dialogs, rich clipboard (API >= 39).
  void SetFileDropHandler(laufey_file_drop_fn handler,
                          void* user_data) override {
    laufey_common::SetFileDropHandler(handler, user_data);
  }
  bool TestTriggerFileDrop(uint32_t window_id, int phase, double x, double y,
                           const char* const* paths, size_t count) override {
    // The page's drop messages are dispatched on the UI thread; so is this.
    bool delivered = false;
    RunOnUiThreadSync([&] {
      delivered = laufey_common::TestTriggerFileDrop(window_id, phase, x, y,
                                                     paths, count);
    });
    return delivered;
  }
  void StartFileDrag(uint32_t window_id, const char* const* paths, size_t count,
                     const uint8_t* icon_png, size_t icon_len,
                     laufey_drag_result_fn callback, void* user_data) override;
  uint32_t ShowFileDialog(uint32_t window_id,
                          const laufey_file_dialog_options_t* options,
                          laufey_file_dialog_result_fn callback,
                          void* user_data) override;
  uint32_t ShowMessageDialog(uint32_t window_id,
                             const laufey_message_dialog_options_t* options,
                             laufey_message_dialog_result_fn callback,
                             void* user_data) override;
  bool CancelFileDialog(uint32_t dialog_id) override {
    return laufey_common::CancelFileDialogWin(dialog_id);
  }
  bool TestFileDialogRespond(int action, const char* path) override {
    return laufey_common::TestFileDialogRespondWin(action, path);
  }
  uint32_t ClipboardCapabilities() override {
    return laufey_common::ClipboardCapabilitiesWin();
  }
  char* ReadClipboardHtml() override {
    return laufey_common::ClipboardReadHtmlWin();
  }
  bool WriteClipboardHtml(const std::string& html,
                          const char* text_or_null) override {
    return laufey_common::ClipboardWriteHtmlWin(html, text_or_null);
  }
  uint8_t* ReadClipboardImage(size_t* len_out) override {
    return laufey_common::ClipboardReadImageWin(len_out);
  }
  bool WriteClipboardImage(const uint8_t* png, size_t len) override {
    return laufey_common::ClipboardWriteImageWin(png, len);
  }
  char* ReadClipboardFormats() override {
    return laufey_common::ClipboardReadFormatsWin();
  }
  void SetClipboardChangeHandler(laufey_clipboard_change_fn handler,
                                 void* user_data) override {
    laufey_common::SetClipboardChangeHandler(handler, user_data);
  }

  // Global shortcuts, launch at login, DevTools (API >= 40). RegisterHotKey
  // runs on the UI thread (its hidden window lives there); the platform is
  // installed on first use.
  void EnsureShortcuts() {
    std::call_once(shortcuts_once_, [this] {
      laufey_common::InstallShortcutPlatform(
          laufey_common::CreateShortcutPlatformWin(
              [this](std::function<void()> task) {
                RunOnUiThread(std::move(task));
              }));
    });
  }
  uint32_t SystemCapabilities() override {
    EnsureShortcuts();
    uint32_t caps =
        laufey_common::ShortcutCapabilities() | LAUFEY_SYSTEM_CAP_DEVTOOLS;
    if (laufey_common::GetLaunchAtLogin() != LAUFEY_LOGIN_ITEM_NOT_SUPPORTED)
      caps |= LAUFEY_SYSTEM_CAP_LAUNCH_AT_LOGIN;
    return caps;
  }
  void SetShortcutHandler(laufey_shortcut_fn handler,
                          void* user_data) override {
    laufey_common::SetShortcutHandler(handler, user_data);
  }
  void RegisterShortcut(const char* accelerator,
                        laufey_shortcut_result_fn callback,
                        void* user_data) override {
    EnsureShortcuts();
    laufey_common::RegisterShortcut(accelerator, callback, user_data);
  }
  bool UnregisterShortcut(const char* accelerator) override {
    return laufey_common::UnregisterShortcut(accelerator);
  }
  void UnregisterAllShortcuts() override {
    laufey_common::UnregisterAllShortcuts();
  }
  char* ListShortcuts() override {
    return laufey_common::ListShortcuts();
  }
  char* PlatformFeatures() override {
    return laufey_common::PlatformFeaturesJsonForAbi();
  }
  char* CanonicalizeAccelerator(const char* accelerator) override {
    return laufey_common::CanonicalizeAccelerator(accelerator);
  }
  bool TestTriggerShortcut(const char* accelerator) override {
    return laufey_common::TestTriggerShortcut(accelerator);
  }
  int GetLaunchAtLogin() override {
    return laufey_common::GetLaunchAtLogin();
  }
  int SetLaunchAtLogin(bool enabled, std::string* error) override {
    return laufey_common::SetLaunchAtLogin(enabled, error);
  }
  void CloseDevTools(uint32_t window_id) override;
  bool IsDevToolsOpen(uint32_t window_id) override;
  bool IsDevToolsEnabled(uint32_t window_id) override;

  void BounceDock(int type) override;
  void SetDockBadge(const char* badge_or_null) override;
  // ITaskbarList3 on every window's taskbar button (TrackTaskbarProgressWin
  // in CreateWindowEx follows each one).
  void SetDockProgress(double progress, int state) override {
    laufey_common::SetDockProgress(progress, state);
  }
  // The jump list's Tasks (laufey_jump_list.h); parsed here, written on a
  // worker thread of its own.
  void SetDockMenu(laufey_value_t* menu_template,
                   const laufey_backend_api_t* api,
                   laufey_menu_click_fn on_click,
                   void* on_click_data) override {
    laufey_common::SetDockMenuWin(menu_template, api, on_click, on_click_data);
  }

  uint32_t CreateTrayIcon() override;
  void DestroyTrayIcon(uint32_t tray_id) override;
  void SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                   size_t len) override;
  void SetTrayTooltip(uint32_t tray_id, const char* tooltip_or_null) override;
  void SetTrayMenu(uint32_t tray_id, laufey_value_t* menu_template,
                   const laufey_backend_api_t* api,
                   laufey_menu_click_fn on_click, void* on_click_data) override;
  void SetTrayClickHandler(uint32_t tray_id, laufey_tray_click_fn handler,
                           void* user_data) override;
  void SetTrayDoubleClickHandler(uint32_t tray_id, laufey_tray_click_fn handler,
                                 void* user_data) override;
  void SetTrayIconDark(uint32_t tray_id, const void* png_bytes,
                       size_t len) override;
  bool GetTrayIconBounds(uint32_t tray_id, int* x, int* y, int* width,
                         int* height) override;

  uint32_t ShowNotification(laufey_value_t* options,
                            const laufey_backend_api_t* api,
                            laufey_notification_event_fn on_event,
                            void* user_data) override;
  void CloseNotification(uint32_t notification_id) override;

  // Toasts: the user's notification setting for the app (no prompt).
  void QueryPermission(int kind, laufey_permission_callback_fn cb,
                       void* user_data) override {
    laufey_common::QueryNotificationPermission(kind, cb, user_data);
  }
  void RequestPermission(int kind, laufey_permission_callback_fn cb,
                         void* user_data) override {
    laufey_common::RequestNotificationPermission(kind, cb, user_data);
  }

  // Notifications and menus (API >= 41): backend-common.
  uint32_t NotificationCapabilities() override {
    return laufey_common::NotificationCapabilities();
  }
  void SetNotificationResponseHandler(laufey_notification_response_fn handler,
                                      void* user_data) override {
    laufey_common::SetNotificationResponseHandler(handler, user_data);
  }
  void ListScheduledNotifications(laufey_notification_list_fn cb,
                                  void* user_data) override {
    laufey_common::ListScheduledNotifications(cb, user_data);
  }
  void CancelNotification(const char* tag) override {
    laufey_common::CancelNotification(tag);
  }
  bool TestNotificationRespond(const char* tag,
                               const char* action_id) override {
    return laufey_common::TestNotificationRespond(tag, action_id);
  }
  uint32_t MenuCapabilities() override {
    return LAUFEY_MENU_CAP_APP_MENU | LAUFEY_MENU_CAP_ACCELERATORS |
           LAUFEY_MENU_CAP_CONTEXT_MENU | LAUFEY_MENU_CAP_CONTEXT_CLOSED |
           LAUFEY_MENU_CAP_ICONS | LAUFEY_MENU_CAP_SNAPSHOT |
           LAUFEY_MENU_CAP_DOCK_MENU | LAUFEY_MENU_CAP_JUMP_LIST;
  }
  void ShowContextMenuEx(uint32_t window_id, int x, int y,
                         laufey_value_t* menu_template,
                         const laufey_backend_api_t* api,
                         laufey_menu_click_fn on_click, void* on_click_data,
                         laufey_menu_closed_fn on_closed,
                         void* on_closed_data) override;
  bool TestDismissContextMenu() override {
    return laufey_common::DismissOpenContextMenu();
  }
  bool TestTriggerMenuAccelerator(uint32_t window_id,
                                  const char* accelerator) override;

  void HandleJsMessage(uint32_t window_id, const std::wstring& json,
                       const std::string& origin);
  // A message from the injected file-drop observer (see
  // BuildFileDropScript): true if `message` was one (handled or refused),
  // false if it is for the JS bridge.
  bool HandleFileDropMessage(uint32_t window_id, const wchar_t* message,
                             ICoreWebView2WebMessageReceivedEventArgs* args);

  // Drops the state of a window that is being destroyed (WM_DESTROY): the
  // user closed it, or CloseWindow() destroyed it (which erases the entry
  // itself as well). UI thread.
  void ForgetDestroyedWindow(uint32_t window_id);

 private:
  WinWindowState* GetWindow(uint32_t window_id);
  // Whether `state`'s web view can be used now. When it is still being
  // created, `then` is queued to run once it is ready (null error) or never
  // will be (an error), and false is returned with `*error` null: the caller
  // returns and answers from `then`. When it never will be, false with
  // `*error` set. UI thread, windows_mutex_ held.
  bool WebViewReadyOrQueue(WinWindowState* state,
                           std::function<void(const char* error)> then,
                           const char** error);
  // Ends `window_id`'s wait for its web view: marks it ready (error null) or
  // failed, stops the timer and runs the queued calls with `error`. UI
  // thread; takes windows_mutex_ and runs the calls after releasing it.
  void SettleWebViewWaiters(uint32_t window_id, const char* error);
  // Removes a closing window's queued calls, to be run with "window not
  // found" once its state is gone. UI thread, windows_mutex_ held.
  static std::vector<std::function<void(const char*)>> TakeWaiters(
      WinWindowState* state);
  static void CALLBACK OnWebViewReadyTimeout(HWND hwnd, UINT msg,
                                             UINT_PTR timer, DWORD time);
  void InitializeWebViewForWindow(uint32_t window_id, HWND hwnd);
  // The custom schemes to register on a WebView2 environment. Every
  // environment this process creates shares one user data folder, and
  // WebView2 requires identical custom-scheme registrations across them
  // (creation fails otherwise), so the registered-scheme set is frozen on the
  // first call and reused for every later window. A RegisterSchemeHandler
  // after that point is logged and has no effect — hence the contract to
  // register schemes before the first window.
  std::vector<std::string> SchemesForEnvironment();
  // Creates the WebView2 environment for a window, registering `schemes`
  // ("app" plus the embedder's) as secure custom schemes. If that makes
  // environment creation fail it retries once with no custom schemes so the
  // window still opens (only the in-process scheme transport is lost).
  void CreateEnvironmentForWindow(uint32_t window_id, HWND hwnd,
                                  std::vector<std::string> schemes);
  // Wires up the controller, init script, message + scheme handlers once the
  // environment is ready. `schemes` are the custom schemes actually
  // registered on the environment (empty after the fallback retry).
  void OnEnvironmentReady(uint32_t window_id, HWND hwnd,
                          ICoreWebView2Environment* env,
                          std::vector<std::string> schemes);
  // A failed CreateCoreWebView2Controller (`hr`): logs it and, when
  // WebView2's contract and the retry budget allow (laufey_controller_retry.h),
  // starts the window's web view again from a new environment after a pause.
  // False when it gives up (the caller then settles the window's waiters as
  // failed).
  // UI thread.
  bool RetryControllerCreation(uint32_t window_id, HWND hwnd, HRESULT hr,
                               const std::vector<std::string>& schemes);
  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam,
                                     LPARAM lParam);

  // Marshal `task` onto the UI thread — the one that ran CoInitializeEx and
  // pumps the message loop in Run(). WebView2 is single-threaded-apartment:
  // every CreateCoreWebView2* call and every webview/controller method MUST
  // run there, and its async completion callbacks are only delivered while
  // that thread pumps messages. The runtime (and thus the C-ABI calls that
  // reach this backend) runs on a separate thread, so without this the
  // WebView2 environment fails to initialize (CO_E_NOTINITIALIZED) or its
  // controller callback never fires and the window stays blank. Runs `task`
  // inline when already on the UI thread.
  void RunOnUiThread(std::function<void()> task);
  bool CreateWindowOnUiThread(uint32_t window_id, uint32_t parent_window_id,
                              int width, int height, uint32_t flags);

  // A page-triggered download in `window_id` (DownloadStarting; UI thread).
  // See laufey_downloads.h.
  HRESULT OnDownloadStarting(uint32_t window_id,
                             ICoreWebView2DownloadStartingEventArgs* args);

  // Like RunOnUiThread, but blocks until the task has run. For calls whose
  // arguments only outlive the call itself (e.g. a caller-owned
  // laufey_value_t*). Callers must not hold locks that UI-thread message
  // handlers also take. False when the task did not run because the loop
  // had ended (the caller answers with its defaults).
  bool RunOnUiThreadSync(std::function<void()> task);

  std::map<uint32_t, WinWindowState> windows_;
  std::once_flag shortcuts_once_;
  // The window's DevTools window (tracked or, with one window per browser
  // process, found by title), or null. Any thread.
  HWND FindDevToolsWindow(uint32_t window_id);
  // Makes `found` the view's DevTools window (closing it instead when a
  // close_devtools came while it was opening). windows_mutex_ held.
  void AdoptDevToolsWindow(uint32_t window_id, WinWindowState* state,
                           HWND found);
  // Closes the view's DevTools window `hwnd` as its close button does, and
  // asks again until it is gone (devtools_closing). windows_mutex_ held.
  void CloseDevToolsWindow(uint32_t window_id, WinWindowState* state,
                           HWND hwnd);
  // One open_devtools in flight per browser process. A DevTools window is
  // told apart from the process's others only as the one that appeared after
  // the open (WebView2 gives no handle to it), so two views of one process
  // opening at once could each adopt the other's. The view whose open is in
  // flight, by browser process, and the views waiting their turn: a later
  // open waits until the earlier one has found its window, given up, been
  // closed, or its window is gone. windows_mutex_ held.
  std::map<DWORD, uint32_t> devtools_open_owner_;
  std::map<DWORD, std::deque<uint32_t>> devtools_open_queue_;
  // Ends `window_id`'s turn on browser process `pid` (if it holds it) and
  // starts the next queued open. windows_mutex_ held.
  void ReleaseDevToolsOpen(DWORD pid, uint32_t window_id);
  // The DevTools windows other views of browser process `pid` have adopted
  // or are closing: never new for `window_id`. windows_mutex_ held.
  std::vector<uintptr_t> OtherViewsDevToolsWindows(uint32_t window_id,
                                                   DWORD pid);
  // Starts the next queued open on browser process `pid` when none is in
  // flight. windows_mutex_ held.
  void StartNextDevToolsOpen(DWORD pid);
  std::recursive_mutex windows_mutex_;
  bool class_registered_ = false;
  // See SchemesForEnvironment.
  std::mutex schemes_mutex_;
  bool schemes_frozen_ = false;
  std::vector<std::string> frozen_schemes_;
  // Thread that constructs the backend (== WinMain / the message-loop thread).
  DWORD ui_thread_id_ = 0;
  // Message-only window owned by the UI thread used to receive marshaled
  // tasks even before the first real window exists.
  HWND dispatcher_hwnd_ = nullptr;
  // Random per process; the file-drop observer script carries it in its
  // closure and the host drops observer-shaped messages without it.
  std::string file_drop_token_;
};

LRESULT CALLBACK WebView2Backend::WindowProc(HWND hwnd, UINT msg, WPARAM wParam,
                                             LPARAM lParam) {
  uint32_t wid = LaufeyIdForHwnd(hwnd);

  switch (msg) {
    case WM_SIZE: {
      if (g_win_backend && wid > 0) {
        std::lock_guard<std::recursive_mutex> lock(
            g_win_backend->windows_mutex_);
        auto* state = g_win_backend->GetWindow(wid);
        if (state && state->controller) {
          RECT bounds;
          GetClientRect(hwnd, &bounds);
          state->controller->put_Bounds(bounds);
        }
      }
      if (wid > 0) {
        // Child web views keep their CSS-pixel place over the page.
        laufey_child_webview_win::RelayoutForWindow(wid);
        if (wParam == SIZE_RESTORED && !laufey_common::WinIsFullscreen(wid))
          WinNoteNormalFrame(hwnd);
        RECT rect;
        GetClientRect(hwnd, &rect);
        double scale = WinWindowScale(hwnd);
        RuntimeLoader::GetInstance()->DispatchResizeEvent(
            wid, WinToDip(rect.right - rect.left, scale),
            WinToDip(rect.bottom - rect.top, scale));
        // SIZE_MAXIMIZED / SIZE_MINIMIZED / SIZE_RESTORED: one source of the
        // window-state events (API 38); duplicates are dropped there.
        laufey_common::ReportWindowState(
            wid, laufey_common::WinGetWindowState(hwnd, wid));
      }
      return 0;
    }
    case WM_GETMINMAXINFO:
      // Size constraints (API 38) are client sizes in DIP, like
      // set_window_size; Windows tracks the frame in physical pixels.
      if (wid > 0) {
        SIZE frame = WinFrameForClient(hwnd, 0, 0);
        if (laufey_common::WinApplyMinMaxInfo(
                reinterpret_cast<void*>(lParam),
                laufey_common::GetSizeConstraints(wid), WinWindowScale(hwnd),
                frame.cx, frame.cy)) {
          return 0;
        }
      }
      break;
    case WM_DPICHANGED: {
      // Moved to a monitor with another scale: take the size Windows
      // suggests, which keeps the window's DIP size.
      const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
      if (suggested) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
      }
      return 0;
    }
    case WM_ERASEBKGND:
      // With a backdrop the client area must stay unpainted (black is
      // transparent over an extended DWM frame) for it to show through.
      if (g_win_backend && wid > 0) {
        std::lock_guard<std::recursive_mutex> lock(
            g_win_backend->windows_mutex_);
        auto* state = g_win_backend->GetWindow(wid);
        if (state &&
            (state->backdrop != LAUFEY_BACKDROP_NONE || state->transparent)) {
          RECT rect;
          GetClientRect(hwnd, &rect);
          FillRect(reinterpret_cast<HDC>(wParam), &rect,
                   static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
          return 1;
        }
      }
      break;
    case WM_MOVE:
      if (wid > 0) {
        double scale = WinWindowScale(hwnd);
        RuntimeLoader::GetInstance()->DispatchMoveEvent(
            wid, WinToDip((short)LOWORD(lParam), scale),
            WinToDip((short)HIWORD(lParam), scale));
      }
      return 0;
    case WM_ACTIVATE:
      // focus / blur follow the window's activation, not the keyboard focus:
      // a click in the page moves the focus from this window to WebView2's
      // child HWND (a WM_KILLFOCUS here) while the window stays the active
      // one, which is no blur (a tray panel that hides on blur would hide
      // before the click reached the page). Another app taking the
      // foreground deactivates this window wherever its focus was.
      if (wid > 0) {
        RuntimeLoader::GetInstance()->DispatchFocusedEvent(
            wid, LOWORD(wParam) != WA_INACTIVE ? 1 : 0);
      }
      break;  // DefWindowProc gives the activated window the focus
    case WM_ACTIVATEAPP:
      laufey_common::WinNotifyAppActivation(wParam != FALSE);
      break;
    case WM_SETTINGCHANGE:
      laufey_common::WinNotifyAccessibilityMaybeChanged();
      break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
      return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP: {
      if (wid == 0)
        break;
      int state = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                   msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN)
                      ? LAUFEY_MOUSE_PRESSED
                      : LAUFEY_MOUSE_RELEASED;
      int button;
      switch (msg) {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
          button = LAUFEY_MOUSE_BUTTON_LEFT;
          break;
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
          button = LAUFEY_MOUSE_BUTTON_RIGHT;
          break;
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
          button = LAUFEY_MOUSE_BUTTON_MIDDLE;
          break;
        default:
          button = (GET_XBUTTON_WPARAM(wParam) == XBUTTON1)
                       ? LAUFEY_MOUSE_BUTTON_BACK
                       : LAUFEY_MOUSE_BUTTON_FORWARD;
          break;
      }
      double scale = WinWindowScale(hwnd);
      double x = GET_X_LPARAM(lParam) / scale;
      double y = GET_Y_LPARAM(lParam) / scale;
      uint32_t modifiers = keyboard::GetLaufeyModifiers();
      RuntimeLoader::GetInstance()->DispatchMouseClickEvent(wid, state, button,
                                                            x, y, modifiers, 1);
      break;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      if (wid == 0)
        break;
      std::string key = keyboard::VirtualKeyToKey(wParam, lParam);
      std::string code = keyboard::VirtualKeyToCode(wParam, lParam);
      uint32_t modifiers = keyboard::GetLaufeyModifiers();
      bool repeat = (lParam & (1 << 30)) != 0;
      RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
          wid, LAUFEY_KEY_PRESSED, key.c_str(), code.c_str(), modifiers,
          repeat);
      break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
      if (wid == 0)
        break;
      std::string key = keyboard::VirtualKeyToKey(wParam, lParam);
      std::string code = keyboard::VirtualKeyToCode(wParam, lParam);
      uint32_t modifiers = keyboard::GetLaufeyModifiers();
      RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
          wid, LAUFEY_KEY_RELEASED, key.c_str(), code.c_str(), modifiers,
          false);
      break;
    }
    case WM_CLOSE: {
      bool proceed = true;
      if (wid > 0) {
        proceed =
            RuntimeLoader::GetInstance()->DispatchCloseRequestedEvent(wid);
      }
      if (!proceed) {
        // A close-requested handler deferred the close: leave the window open.
        // Not calling DestroyWindow is the standard Win32 idiom for this.
        return 0;
      }
      // A passkey request anchored here ends `cancelled` before any of the
      // teardown below: DestroyWindow destroys the window's owned windows
      // (the WebAuthn dialog) before WM_DESTROY, and the OS call that ends
      // with them would otherwise answer first, with its own error.
      laufey_common::PasskeyWindowClosing(hwnd);
      // Unregistration and the last-window quit check live in WM_DESTROY,
      // which every destroy path hits (this one, and CloseWindow's direct
      // DestroyWindow when a deferred close is later resolved).
      DestroyWindow(hwnd);
      return 0;
    }
    case WM_COMMAND:
      if (win32_menu::HandleMenuCommand(hwnd, wParam))
        return 0;
      break;
    case WM_DESTROY: {
      // A passkey dialog owned by this window ends with it (`cancelled`).
      // Before the lock below: the result callback may re-enter the backend.
      laufey_common::PasskeyWindowClosing(hwnd);
      laufey_common::WinForgetOverlayWindow(hwnd);
      // Single exit point for window teardown: fires for WM_CLOSE-initiated
      // closes and for CloseWindow()'s direct DestroyWindow alike, so a
      // deferred close resolved via close_window still quits the message
      // loop when the last window goes away.
      if (wid > 0) {
        // A WebAuthn ceremony of its page ends (webauthn_bridge_win.h).
        laufey_webauthn_win::Detach(wid, 0);
        // Its child web views close with it (each fires CLOSED), while
        // their parent still exists.
        laufey_child_webview_win::CloseAllForWindow(wid);
        // A window the user closed (WM_CLOSE -> DestroyWindow) still has its
        // entry: drop it, or every later call naming the id would reach the
        // destroyed HWND and its web view. Lock order windows_mutex_ ->
        // g_hwnd_mutex, as in ~WebView2Backend.
        if (g_win_backend)
          g_win_backend->ForgetDestroyedWindow(wid);
        laufey_common::ForgetWindow(wid);
        laufey_wv2::CancelStreamsForWindow(wid);
        // A microphone / camera request it waits on is refused.
        laufey_common::MediaCaptureRequests::Instance().ForgetWindow(wid);
        laufey_common::WillNavigateRequests::Instance().ForgetWindow(wid);
      }
      WinForgetNormalFrame(hwnd);
      win32_menu::ForgetWindow(hwnd);
      std::lock_guard<std::recursive_mutex> lock(g_hwnd_mutex);
      // A tray app can keep running with no window
      // (set_quit_on_last_window_closed(false)); quit() ends it anyway.
      if (g_hwnd_to_laufey_id.erase(hwnd) > 0 && g_hwnd_to_laufey_id.empty() &&
          laufey_common::ShouldEndLoopAfterLastWindow()) {
        PostQuitMessage(0);
      }
      return 0;
    }
    case WM_UI_TASK: {
      UiTaskData* taskData = reinterpret_cast<UiTaskData*>(lParam);
      if (taskData) {
        taskData->task(taskData->data);
        delete taskData;
      }
      return 0;
    }
  }

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// The executable's own icon (its first icon group, the one Explorer shows):
// the window class's big and small icons, so the title bar, Alt+Tab and the
// taskbar show the app's icon (`deno desktop` stamps it into the launcher)
// instead of the generic one. Both null when the executable has none.
static void LoadExecutableIcons(HINSTANCE instance, HICON* big_icon,
                                HICON* small_icon) {
  *big_icon = nullptr;
  *small_icon = nullptr;
  std::wstring name;
  WORD id = 0;
  struct Found {
    std::wstring* name;
    WORD* id;
  } found{&name, &id};
  EnumResourceNamesW(
      instance, MAKEINTRESOURCEW(14),  // RT_GROUP_ICON (wide)
      [](HMODULE, LPCWSTR, LPWSTR res, LONG_PTR param) -> BOOL {
        auto* f = reinterpret_cast<Found*>(param);
        if (IS_INTRESOURCE(res))
          *f->id = static_cast<WORD>(reinterpret_cast<ULONG_PTR>(res));
        else
          *f->name = res;
        return FALSE;  // the first group only
      },
      reinterpret_cast<LONG_PTR>(&found));
  LPCWSTR res =
      id ? MAKEINTRESOURCEW(id) : (name.empty() ? nullptr : name.c_str());
  if (!res)
    return;
  *big_icon = static_cast<HICON>(LoadImageW(instance, res, IMAGE_ICON,
                                            GetSystemMetrics(SM_CXICON),
                                            GetSystemMetrics(SM_CYICON), 0));
  *small_icon = static_cast<HICON>(
      LoadImageW(instance, res, IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                 GetSystemMetrics(SM_CYSMICON), 0));
}

WebView2Backend::WebView2Backend() {
  g_win_backend = this;
  // "allowPopups": "window": a popup's view finds its new window's HWND.
  laufey_child_webview_win::SetWindowLookup([this](uint32_t window_id) -> HWND {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    WinWindowState* state = GetWindow(window_id);
    return state ? state->hwnd : nullptr;
  });

  // The backend is constructed on the UI thread (WinMain, before the runtime
  // thread is spawned). Remember it: all WebView2 work is marshaled here.
  ui_thread_id_ = GetCurrentThreadId();

  // Register window class
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(WNDCLASSEXW);
  wc.lpfnWndProc = WindowProc;
  wc.hInstance = GetModuleHandle(nullptr);
  wc.lpszClassName = L"LaufeyWebView2";
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
  LoadExecutableIcons(wc.hInstance, &wc.hIcon, &wc.hIconSm);
  RegisterClassExW(&wc);
  class_registered_ = true;

  // A message-only window lets RunOnUiThread deliver work to this thread even
  // before the first real window is created (the bootstrapping create_window
  // call itself is marshaled through here). It shares the class above, so its
  // WM_UI_TASK messages are handled by WindowProc.
  dispatcher_hwnd_ =
      CreateWindowExW(0, L"LaufeyWebView2", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                      nullptr, GetModuleHandle(nullptr), nullptr);

  laufey_wv2::StreamHooks stream_hooks;
  stream_hooks.run_on_ui = [this](std::function<void()> task) {
    RunOnUiThread(std::move(task));
  };
  stream_hooks.post_json = [this](uint32_t window_id,
                                  const std::wstring& json) {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    return state && state->webview &&
           SUCCEEDED(state->webview->PostWebMessageAsJson(json.c_str()));
  };
  laufey_wv2::InitSchemeStreams(std::move(stream_hooks));
  // The WebAuthn bridge's tasks go through the same queue, never inline.
  laufey_webauthn_win::Init([this](std::function<void()> task) {
    auto* boxed = new std::function<void()>(std::move(task));
    if (!PostUiTask(
            [](void* p) {
              std::unique_ptr<std::function<void()>> fn(
                  static_cast<std::function<void()>*>(p));
              (*fn)();
            },
            boxed)) {
      delete boxed;
    }
  });

  // backend-common's I/O thread (drag-out, message dialogs, clipboard
  // change events; its own STA thread, see laufey_io.h). File dialogs run on
  // a second thread of the same shape, started on the first dialog.
  laufey_common::WinIoInit();

  // 256 random bits from two v4 GUIDs (CoCreateGuid draws them from the
  // system RNG).
  for (int i = 0; i < 2; i++) {
    GUID g = {};
    CoCreateGuid(&g);
    const unsigned char* b = reinterpret_cast<const unsigned char*>(&g);
    static const char kHex[] = "0123456789abcdef";
    for (size_t k = 0; k < sizeof(g); k++) {
      file_drop_token_ += kHex[b[k] >> 4];
      file_drop_token_ += kHex[b[k] & 15];
    }
  }
}

void WebView2Backend::RunOnUiThread(std::function<void()> task) {
  if (GetCurrentThreadId() == ui_thread_id_) {
    task();
    return;
  }
  // Heap-box the closure and a trampoline that invokes then frees it; the
  // existing WM_UI_TASK handler in WindowProc runs `task(data)` and deletes
  // the UiTaskData.
  auto* boxed = new std::function<void()>(std::move(task));
  auto* td = new UiTaskData{[](void* p) {
                              auto* fn = static_cast<std::function<void()>*>(p);
                              (*fn)();
                              delete fn;
                            },
                            boxed};
  if (!PostMessageW(dispatcher_hwnd_, WM_UI_TASK, 0,
                    reinterpret_cast<LPARAM>(td))) {
    // Posting failed (no dispatcher / queue full): don't leak, run inline as a
    // last resort even though we're off the UI thread.
    td->task(td->data);
    delete td;
  }
}

bool WebView2Backend::RunOnUiThreadSync(std::function<void()> task) {
  if (GetCurrentThreadId() == ui_thread_id_) {
    task();
    return true;
  }
  // Through the UI task dispatcher (the same WM_UI_TASK queue), so the wait
  // ends with the loop instead of outliving it.
  return laufey_common::RunOnUiThreadAndWait(task);
}

WebView2Backend::~WebView2Backend() {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  std::vector<std::function<void(const char*)>> waiters;
  for (auto& [wid, state] : windows_) {
    for (auto& waiter : TakeWaiters(&state))
      waiters.push_back(std::move(waiter));
    if (state.controller)
      state.controller->Close();
    {
      std::lock_guard<std::recursive_mutex> hlock(g_hwnd_mutex);
      g_hwnd_to_laufey_id.erase(state.hwnd);
    }
  }
  windows_.clear();
  g_win_backend = nullptr;
  // Each queued call is answered exactly once, teardown included.
  for (auto& waiter : waiters)
    waiter("window not found");
}

void WebView2Backend::ForgetDestroyedWindow(uint32_t window_id) {
  std::vector<std::function<void(const char*)>> waiters;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    waiters = TakeWaiters(state);
    // WM_DESTROY reaches the parent before its children are destroyed: the
    // controller can still close cleanly here.
    if (state->controller)
      state->controller->Close();
    windows_.erase(window_id);
  }
  for (auto& waiter : waiters)
    waiter("window not found");
}

WinWindowState* WebView2Backend::GetWindow(uint32_t window_id) {
  auto it = windows_.find(window_id);
  return it != windows_.end() ? &it->second : nullptr;
}

bool WebView2Backend::WebViewReadyOrQueue(
    WinWindowState* state, std::function<void(const char* error)> then,
    const char** error) {
  *error = nullptr;
  if (state->webview_ready && state->webview)
    return true;
  if (state->webview_failed) {
    *error = kWebViewNotReady;
    return false;
  }
  state->ready_waiters.push_back(std::move(then));
  return false;
}

std::vector<std::function<void(const char*)>> WebView2Backend::TakeWaiters(
    WinWindowState* state) {
  if (state->ready_timer) {
    KillTimer(nullptr, state->ready_timer);
    g_ready_timers.erase(state->ready_timer);
    state->ready_timer = 0;
  }
  std::vector<std::function<void(const char*)>> waiters;
  waiters.swap(state->ready_waiters);
  return waiters;
}

void WebView2Backend::SettleWebViewWaiters(uint32_t window_id,
                                           const char* error) {
  std::vector<std::function<void(const char*)>> waiters;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    // A web view that turns up after the deadline still serves later calls.
    state->webview_failed = error != nullptr;
    waiters = TakeWaiters(state);
  }
  // A waiter that the web view is ready for re-enters its call, which finds
  // it ready (windows_mutex_ is recursive, should a caller still hold it).
  for (auto& waiter : waiters)
    waiter(error);
}

void CALLBACK WebView2Backend::OnWebViewReadyTimeout(HWND /*hwnd*/,
                                                     UINT /*msg*/,
                                                     UINT_PTR timer,
                                                     DWORD /*time*/) {
  KillTimer(nullptr, timer);
  auto it = g_ready_timers.find(timer);
  if (it == g_ready_timers.end())
    return;
  uint32_t window_id = it->second;
  g_ready_timers.erase(it);
  if (!g_win_backend)
    return;
  {
    std::lock_guard<std::recursive_mutex> lock(g_win_backend->windows_mutex_);
    auto* state = g_win_backend->GetWindow(window_id);
    if (!state || state->webview_ready)
      return;
    state->ready_timer = 0;
  }
  std::cerr << "laufey: window " << window_id << "'s web view was not ready "
            << kWebViewReadyTimeoutMs / 1000
            << " s after the window was created; calls waiting for it fail"
            << std::endl;
  g_win_backend->SettleWebViewWaiters(window_id, kWebViewNotReady);
}

void WebView2Backend::CreateWindow(uint32_t window_id, int width, int height) {
  CreateWindowEx(window_id, width, height, 0);
}

void WebView2Backend::CreateWindowEx(uint32_t window_id, int width, int height,
                                     uint32_t flags) {
  // Window + WebView2 creation must happen on the UI thread. This is called
  // from the runtime thread, so marshal it (the window_id is already allocated
  // by the caller, so nothing here needs to return synchronously).
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, width, height, flags] {
      CreateWindowOnUiThread(window_id, 0, width, height, flags);
    });
    return;
  }
  CreateWindowOnUiThread(window_id, 0, width, height, flags);
}

bool WebView2Backend::CreateChildWindow(uint32_t window_id,
                                        uint32_t parent_window_id, int width,
                                        int height, uint32_t flags) {
  if (parent_window_id == 0 || parent_window_id == window_id)
    return false;
  bool ok = false;
  if (GetCurrentThreadId() == ui_thread_id_) {
    ok = CreateWindowOnUiThread(window_id, parent_window_id, width, height,
                                flags);
  } else {
    bool ran = RunOnUiThreadSync([&] {
      ok = CreateWindowOnUiThread(window_id, parent_window_id, width, height,
                                  flags);
    });
    if (!ran)
      return false;
  }
  return ok;
}

bool WebView2Backend::CreateWindowOnUiThread(uint32_t window_id,
                                             uint32_t parent_window_id,
                                             int width, int height,
                                             uint32_t flags) {
  HWND parent_hwnd = nullptr;
  if (parent_window_id != 0) {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* parent = GetWindow(parent_window_id);
    if (!parent || !parent->hwnd || !IsWindow(parent->hwnd))
      return false;
    parent_hwnd = parent->hwnd;
  }

  DWORD style = WS_OVERLAPPEDWINDOW;
  DWORD ex_style = 0;
  if (flags & LAUFEY_WINDOW_FLAG_FRAMELESS) {
    // Borderless popup: no caption / sizing frame.
    style = WS_POPUP;
  }
  if (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) {
    // Don't steal foreground/focus; keep out of the taskbar and Alt-Tab.
    ex_style |= WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
  }

  // Passing a top-level `parent_hwnd` (without WS_CHILD) creates a Win32 owned
  // window: stays immediately above its owner (and its WebView2 child HWNDs),
  // occluded by other apps covering the owner, follows minimize/restore, and
  // is destroyed automatically when the owner is destroyed.
  HWND hwnd = CreateWindowExW(
      ex_style, L"LaufeyWebView2", L"", style, CW_USEDEFAULT, CW_USEDEFAULT,
      width, height, parent_hwnd, nullptr, GetModuleHandle(nullptr), nullptr);
  if (!hwnd)
    return false;

  {
    std::lock_guard<std::recursive_mutex> lock(g_hwnd_mutex);
    g_hwnd_to_laufey_id[hwnd] = window_id;
  }

  WinWindowState state;
  state.window_id = window_id;
  state.hwnd = hwnd;
  state.no_activate = (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) != 0;
  state.parent_window_id = parent_window_id;
  if (flags & LAUFEY_WINDOW_FLAG_TRANSPARENT) {
    laufey_common::WinMakeWindowTransparent(hwnd);
    state.transparent = true;
  }

  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    windows_[window_id] = state;
  }
  // The dock progress bar on its taskbar button, from when the shell makes
  // the button.
  laufey_common::TrackTaskbarProgressWin(hwnd);

  InitializeWebViewForWindow(window_id, hwnd);

  // A hidden window is created but not shown; the embedder reveals it later
  // (typically from a page-load handler) so the empty initial frame is never
  // seen. WebView2 still loads and fires NavigationCompleted while hidden.
  if (!(flags & LAUFEY_WINDOW_FLAG_HIDDEN)) {
    // Showing a non-activating panel must not take foreground from the user's
    // active window.
    ShowWindow(hwnd, state.no_activate ? SW_SHOWNOACTIVATE : SW_SHOW);
    UpdateWindow(hwnd);
  }
  return true;
}

void WebView2Backend::RegisterSchemeHandler(const std::string& scheme) {
  // Any thread (the runtime registers from its own thread).
  if (!laufey_common::IsValidSchemeName(scheme)) {
    std::cerr << "laufey: ignoring invalid URL scheme name \"" << scheme
              << "\" passed to register_scheme_handler" << std::endl;
    return;
  }
  bool added = laufey_common::SchemeRegistry::GetInstance()->Add(scheme);
  std::lock_guard<std::mutex> lock(schemes_mutex_);
  if (added && schemes_frozen_) {
    std::cerr << "laufey: scheme \"" << scheme
              << "\" was registered after the first window was created; "
                 "WebView2 fixes custom schemes when the environment is "
                 "created, so it will not be served (register schemes "
                 "before the first window)"
              << std::endl;
  }
}

std::vector<std::string> WebView2Backend::SchemesForEnvironment() {
  std::lock_guard<std::mutex> lock(schemes_mutex_);
  if (!schemes_frozen_) {
    frozen_schemes_ = laufey_common::SchemeRegistry::GetInstance()->Snapshot();
    schemes_frozen_ = true;
  }
  return frozen_schemes_;
}

void WebView2Backend::InitializeWebViewForWindow(uint32_t window_id,
                                                 HWND hwnd) {
  // Try with the in-process custom schemes ("app" plus any the embedder
  // registered) first. If registering them makes environment creation fail,
  // CreateEnvironmentForWindow retries without them so the window still opens
  // for ordinary http(s)/TCP navigations.
  {
    // Calls made before the web view is ready wait for it, for
    // kWebViewReadyTimeoutMs from here at most.
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && !state->ready_timer) {
      UINT_PTR timer = SetTimer(nullptr, 0, kWebViewReadyTimeoutMs,
                                &WebView2Backend::OnWebViewReadyTimeout);
      if (timer) {
        state->ready_timer = timer;
        g_ready_timers[timer] = window_id;
      }
    }
  }
  CreateEnvironmentForWindow(window_id, hwnd, SchemesForEnvironment());
}

void WebView2Backend::CreateEnvironmentForWindow(
    uint32_t window_id, HWND hwnd, std::vector<std::string> schemes) {
  ComPtr<ICoreWebView2EnvironmentOptions> options;
  // Keep the registration objects alive until the options have consumed
  // them; SetCustomSchemeRegistrations takes an array of raw pointers.
  std::vector<ComPtr<CoreWebView2CustomSchemeRegistration>> registrations;
  if (!schemes.empty()) {
    // Register each scheme as a secure custom scheme with an authority
    // component so the in-process scheme handler can serve top-level
    // navigations to <scheme>://<host>/ like a normal https origin:
    // TreatAsSecure gives isSecureContext / crypto.subtle / per-origin
    // storage, HasAuthorityComponent makes `<scheme>://<host>` the origin.
    // AllowedOrigins is left empty: no other origin may fetch the custom
    // scheme (pages served over it fetching http(s) origins are governed by
    // those origins' CORS headers, as with any secure origin).
    auto opts = Make<CoreWebView2EnvironmentOptions>();
    ComPtr<ICoreWebView2EnvironmentOptions4> options4;
    if (SUCCEEDED(opts.As(&options4)) && options4) {
      std::vector<ICoreWebView2CustomSchemeRegistration*> raw;
      for (const std::string& scheme : schemes) {
        std::wstring name = SchemeUtf8ToWide(scheme);
        auto registration =
            Make<CoreWebView2CustomSchemeRegistration>(name.c_str());
        registration->put_TreatAsSecure(TRUE);
        registration->put_HasAuthorityComponent(TRUE);
        raw.push_back(registration.Get());
        registrations.push_back(registration);
      }
      options4->SetCustomSchemeRegistrations(static_cast<UINT32>(raw.size()),
                                             raw.data());
    }
    options = opts;
  }
  // Test hook (laufey_media_capture.h): Chromium's stand-in microphone and
  // camera, so the e2e battery's getUserMedia reaches the permission request
  // on a machine without devices (without one Chromium answers NotFoundError
  // before it asks).
  if (laufey_common::MockCaptureDevicesForTests()) {
    if (!options)
      options = Make<CoreWebView2EnvironmentOptions>();
    options->put_AdditionalBrowserArguments(
        L"--use-fake-device-for-media-stream");
  }
  // Wave 4 (API 71): enable WebView2 profile browser extensions.
  if (!options)
    options = Make<CoreWebView2EnvironmentOptions>();
  {
    ComPtr<ICoreWebView2EnvironmentOptions6> options6;
    if (SUCCEEDED(options.As(&options6)) && options6) {
      options6->put_AreBrowserExtensionsEnabled(TRUE);
    }
  }

  // Per-app user data folder (LAUFEY_DATA_DIR / LAUFEY_APP_ID). Without one,
  // pass nullptr to keep WebView2's default "<exe>.WebView2" next to the exe.
  // Every window's environment must use the same folder.
  static const std::wstring user_data_folder =
      laufey_common::Utf8ToWide(laufey_common::AppDataSubdir("WebView2"));

  ClearWebView2EnvironmentOverrides();
  HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, user_data_folder.empty() ? nullptr : user_data_folder.c_str(),
      options.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this, window_id, hwnd, schemes](
              HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(result) || !env) {
              if (!schemes.empty()) {
                // Registering custom schemes can make environment creation
                // fail outright — e.g. when the (shared, exe-derived) user
                // data folder was previously initialized with a different set
                // of custom schemes, WebView2 returns an error instead of
                // opening. Retry once without them so the window still
                // appears; only the in-process scheme transport is lost.
                std::cerr << "WebView2 environment creation failed with the "
                             "custom schemes (hr=0x"
                          << std::hex << result << std::dec
                          << "), retrying without them" << std::endl;
                CreateEnvironmentForWindow(window_id, hwnd, {});
                return S_OK;
              }
              std::cerr << "Failed to create WebView2 environment (hr=0x"
                        << std::hex << result << std::dec << ")" << std::endl;
              SettleWebViewWaiters(window_id, kWebViewNotReady);
              return result;
            }
            OnEnvironmentReady(window_id, hwnd, env, schemes);
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    std::cerr << "CreateCoreWebView2EnvironmentWithOptions failed to start "
                 "(hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
    SettleWebViewWaiters(window_id, kWebViewNotReady);
  }
}

void WebView2Backend::OnEnvironmentReady(uint32_t window_id, HWND hwnd,
                                         ICoreWebView2Environment* env,
                                         std::vector<std::string> schemes) {
  env->CreateCoreWebView2Controller(
      hwnd,
      Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
          [this, window_id, hwnd, env, schemes](
              HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
            if (SUCCEEDED(result) && controller && TestFailController()) {
              controller->Close();
              controller = nullptr;
              result = E_FAIL;
            }
            if (FAILED(result) || !controller) {
              if (RetryControllerCreation(window_id, hwnd, result, schemes))
                return S_OK;
              SettleWebViewWaiters(window_id, kWebViewNotReady);
              return result;
            }

            std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
            auto* state = GetWindow(window_id);
            if (!state) {
              // The window closed while the web view was being created.
              controller->Close();
              return S_OK;
            }

            state->controller = controller;
            state->environment = env;
            laufey_child_webview_win::NoteEnvironment(env);
            if (state->transparent) {
              ComPtr<ICoreWebView2Controller2> controller2;
              if (SUCCEEDED(state->controller.As(&controller2)) && controller2)
                controller2->put_DefaultBackgroundColor({0, 0, 0, 0});
            }
            controller->get_CoreWebView2(&state->webview);
            if (state->webview) {
              state->webview->get_BrowserProcessId(&state->browser_pid);
              // DevTools (API 40): F12, the context menu's Inspect and
              // OpenDevToolsWindow all follow AreDevToolsEnabled, which
              // follows LAUFEY_INSPECTABLE / "inspectable" (default on).
              ComPtr<ICoreWebView2Settings> settings;
              if (SUCCEEDED(state->webview->get_Settings(&settings)) &&
                  settings) {
                settings->put_AreDevToolsEnabled(
                    laufey_common::LaunchInspectable() ? TRUE : FALSE);
              }
            }

            RECT bounds;
            GetClientRect(hwnd, &bounds);
            controller->put_Bounds(bounds);
            controller->put_IsVisible(TRUE);

            // App menu accelerators while the page has the focus: its keys
            // go to the browser process, never through Run()'s message loop,
            // so the menu's accelerator table is matched here (API 41).
            controller->add_AcceleratorKeyPressed(
                Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
                    [hwnd](ICoreWebView2Controller*,
                           ICoreWebView2AcceleratorKeyPressedEventArgs* args)
                        -> HRESULT {
                      COREWEBVIEW2_KEY_EVENT_KIND kind;
                      UINT key = 0;
                      if (FAILED(args->get_KeyEventKind(&kind)) ||
                          FAILED(args->get_VirtualKey(&key)))
                        return S_OK;
                      if (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN &&
                          kind != COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN)
                        return S_OK;
                      if (win32_menu::HandleAcceleratorKey(hwnd, key))
                        args->put_Handled(TRUE);
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            std::string initScript = BuildInitScript(
                RuntimeLoader::GetInstance()->GetJsNamespace(),
                "window.chrome.webview.postMessage(JSON.stringify({\n"
                "            callId: callId,\n"
                "            method: path.join('.'),\n"
                "            args: processedArgs\n"
                "          }));",
                "", RuntimeLoader::GetInstance()->BridgeGuardJs());
            std::wstring wInitScript(initScript.begin(), initScript.end());
            state->webview->AddScriptToExecuteOnDocumentCreated(
                wInitScript.c_str(), nullptr);

            // A download link to the app's own scheme (scheme_download.h):
            // WebView2's own download of it never starts.
            std::string linkScript =
                laufey_webview::BuildSchemeDownloadLinkScript(
                    RuntimeLoader::GetInstance()->GetJsNamespace());
            std::wstring wLinkScript(linkScript.begin(), linkScript.end());
            state->webview->AddScriptToExecuteOnDocumentCreated(
                wLinkScript.c_str(), nullptr);

            // The file-drop observer (API 39): reports file drags over the
            // page to the host, the drop with its File objects, whose native
            // paths WebView2 reveals to the host only (ICoreWebView2File).
            // Its `send` posts with a per-process token kept in the closure,
            // through intrinsics bound before any page script runs.
            std::string dropScript =
                laufey_common::BuildWebView2FileDropScript(file_drop_token_);
            std::wstring wDropScript(dropScript.begin(), dropScript.end());
            state->webview->AddScriptToExecuteOnDocumentCreated(
                wDropScript.c_str(), nullptr);

            // WebAuthn through the app's provider (API 63;
            // webauthn_bridge_win.h): its own message and navigation
            // handlers, its script once a provider is registered.
            laufey_webauthn_win::Attach(state->webview.Get(), hwnd, window_id,
                                        0, false);

            uint32_t wid = window_id;
            state->webview->add_WebMessageReceived(
                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                    [this, wid](ICoreWebView2* sender,
                                ICoreWebView2WebMessageReceivedEventArgs* args)
                        -> HRESULT {
                      // A message the page wrote must never end the app: a
                      // handler that throws on it is logged and the message
                      // dropped. The engine's strings are held so they are
                      // freed on that path too.
                      using CoTaskString =
                          std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)>;
                      try {
                        // The injected bridge script runs in every frame
                        // (AddScriptToExecuteOnDocumentCreated cannot be scoped
                        // to the main frame), so validate the message source
                        // here: only accept messages whose document URI matches
                        // the top-level document. This stops cross-origin/sub
                        // frames from invoking bindings that run with the host
                        // process's permissions.
                        LPWSTR msgSource = nullptr;
                        LPWSTR topSource = nullptr;
                        args->get_Source(&msgSource);
                        CoTaskString msg_source(msgSource, CoTaskMemFree);
                        sender->get_Source(&topSource);
                        CoTaskString top_source(topSource, CoTaskMemFree);
                        bool from_main_frame =
                            msgSource && topSource &&
                            wcscmp(msgSource, topSource) == 0;
                        // API 44: the calling document's origin.
                        std::string origin = msgSource
                                                 ? laufey_common::OriginOfUrl(
                                                       WideToUtf8(msgSource))
                                                 : laufey_common::kOpaqueOrigin;
                        if (!from_main_frame) {
                          return S_OK;
                        }

                        LPWSTR messageRaw = nullptr;
                        args->TryGetWebMessageAsString(&messageRaw);
                        CoTaskString message(messageRaw, CoTaskMemFree);
                        // The WebAuthn bridge's messages are its own
                        // handler's (webauthn_bridge_win.h).
                        if (messageRaw &&
                            !laufey_webauthn_win::IsBridgeMessage(messageRaw)) {
                          LPWSTR sourceRaw = nullptr;
                          args->get_Source(&sourceRaw);
                          CoTaskString source(sourceRaw, CoTaskMemFree);
                          if (!laufey_wv2::HandleStreamMessage(wid, messageRaw,
                                                               sourceRaw) &&
                              !HandleFileDropMessage(wid, messageRaw, args))
                            HandleJsMessage(wid, messageRaw, origin);
                        }
                      } catch (const std::exception& e) {
                        std::cerr << "laufey: dropped a web message the "
                                     "bridge could not handle: "
                                  << e.what() << std::endl;
                      } catch (...) {
                        std::cerr << "laufey: dropped a web message the "
                                     "bridge could not handle"
                                  << std::endl;
                      }
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // `target="_blank"` / `window.open()` request a new window, which
            // the Navigation API interceptor never sees. WebView2 would spawn a
            // popup webview; instead route http(s) destinations to the OS
            // browser when a user action started the request
            // (laufey_external_links.h), and mark the request handled so no
            // popup is created.
            state->webview->add_NewWindowRequested(
                Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                    [this](ICoreWebView2* sender,
                           ICoreWebView2NewWindowRequestedEventArgs* args)
                        -> HRESULT {
                      LPWSTR uriRaw = nullptr;
                      args->get_Uri(&uriRaw);
                      BOOL userInitiated = FALSE;
                      if (FAILED(args->get_IsUserInitiated(&userInitiated)))
                        userInitiated = FALSE;
                      if (uriRaw) {
                        std::string url = laufey_common::WideToUtf8(uriRaw);
                        CoTaskMemFree(uriRaw);
                        switch (
                            DecideLaufeyPopup(url, userInitiated != FALSE)) {
                          case LaufeyPopupDecision::kOpenInBrowser:
                            OpenExternalURL(url);
                            break;
                          case LaufeyPopupDecision::kBlockedNoGesture:
                            std::cerr << "laufey: not opening " << url
                                      << " in the browser: the page asked "
                                         "without a user gesture"
                                      << std::endl;
                            break;
                          case LaufeyPopupDecision::kIgnored:
                            break;
                        }
                      }
                      args->put_Handled(TRUE);
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // getUserMedia (API 53, laufey_media_capture.h). WebView2 raises
            // one PermissionRequested per kind. Its Uri is no proof of who
            // asks: a sub-frame the top-level document delegates a device to
            // (`<iframe allow="microphone">`) is reported with the top-level
            // document's origin. So every sub-frame's request is caught at
            // the frame (FrameCreated, ICoreWebView2Frame3's
            // PermissionRequested, handled there so the web view's event
            // never sees it) and decided with the frame's own committed
            // origin (SubFrameOrigin); a frame whose requests can't be caught
            // makes the window refuse every request. The answer is never
            // saved in the profile, so every request meets the policy. Other
            // permissions keep WebView2's default handling.
            //
            // `requesting`: the asking document's origin, or empty for the
            // event's Uri (the main frame). Returns whether it was a
            // microphone / camera request (then decided).
            auto media_unguarded = std::make_shared<bool>(false);
            auto decide_media =
                [this, wid](ICoreWebView2PermissionRequestedEventArgs* args,
                            std::string requesting) -> bool {
              COREWEBVIEW2_PERMISSION_KIND kind;
              if (FAILED(args->get_PermissionKind(&kind)))
                return false;
              uint32_t kinds = 0;
              if (kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE)
                kinds = LAUFEY_MEDIA_CAPTURE_MICROPHONE;
              else if (kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA)
                kinds = LAUFEY_MEDIA_CAPTURE_CAMERA;
              else
                return false;
              ComPtr<ICoreWebView2PermissionRequestedEventArgs3> args3;
              if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args3))))
                args3->put_SavesInProfile(FALSE);
              // Refused unless decided otherwise below.
              args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
              ComPtr<ICoreWebView2> view;
              {
                std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
                if (auto* s = GetWindow(wid))
                  view = s->webview;
              }
              if (requesting.empty()) {
                requesting = laufey_common::kOpaqueOrigin;
                LPWSTR uriRaw = nullptr;
                if (SUCCEEDED(args->get_Uri(&uriRaw)) && uriRaw)
                  requesting = laufey_common::OriginOfUrl(
                      laufey_common::WideToUtf8(uriRaw));
                if (uriRaw)
                  CoTaskMemFree(uriRaw);
              }
              std::string top = laufey_common::kOpaqueOrigin;
              LPWSTR topRaw = nullptr;
              if (view && SUCCEEDED(view->get_Source(&topRaw)) && topRaw)
                top = laufey_common::OriginOfUrl(
                    laufey_common::WideToUtf8(topRaw));
              if (topRaw)
                CoTaskMemFree(topRaw);
              ComPtr<ICoreWebView2Deferral> deferral;
              if (FAILED(args->GetDeferral(&deferral)))
                deferral.Reset();
              ComPtr<ICoreWebView2PermissionRequestedEventArgs> held(args);
              laufey_common::MediaCaptureRequests::Instance().Request(
                  wid, top, requesting, kinds,
                  [this, held, deferral, view, top](bool allow) {
                    // On the UI thread; inline when already there. A grant
                    // stands only while the web view's top-level document is
                    // still of the origin the request was made for.
                    RunOnUiThread([held, deferral, view, top, allow] {
                      std::string current = laufey_common::kOpaqueOrigin;
                      LPWSTR nowRaw = nullptr;
                      if (allow && view &&
                          SUCCEEDED(view->get_Source(&nowRaw)) && nowRaw)
                        current = laufey_common::OriginOfUrl(
                            laufey_common::WideToUtf8(nowRaw));
                      if (nowRaw)
                        CoTaskMemFree(nowRaw);
                      bool grant = laufey_common::MediaCaptureGrantStands(
                          allow, top, current);
                      held->put_State(grant
                                          ? COREWEBVIEW2_PERMISSION_STATE_ALLOW
                                          : COREWEBVIEW2_PERMISSION_STATE_DENY);
                      if (deferral)
                        deferral->Complete();
                    });
                  });
              return true;
            };
            state->webview->add_PermissionRequested(
                Callback<ICoreWebView2PermissionRequestedEventHandler>(
                    [decide_media, media_unguarded](
                        ICoreWebView2*,
                        ICoreWebView2PermissionRequestedEventArgs* args)
                        -> HRESULT {
                      // A sub-frame no frame-level handler catches could be
                      // behind any request: refuse them all.
                      decide_media(
                          args, *media_unguarded
                                    ? std::string(laufey_common::kOpaqueOrigin)
                                    : std::string());
                      return S_OK;
                    })
                    .Get(),
                nullptr);
            // Every frame: its own navigations give its origin; a child frame
            // makes its requests unattributable (WebView2 raises a
            // descendant's request on it); its microphone / camera requests
            // are decided and handled at the frame.
            auto guard_frame = [decide_media, media_unguarded](
                                   ComPtr<ICoreWebView2Frame> frame) {
              ComPtr<ICoreWebView2Frame3> frame3;
              if (!frame || FAILED(frame.As(&frame3))) {
                *media_unguarded = true;
                return;
              }
              auto origin = std::make_shared<laufey_common::SubFrameOrigin>();
              frame3->add_NavigationStarting(
                  Callback<ICoreWebView2FrameNavigationStartingEventHandler>(
                      [origin](ICoreWebView2Frame*,
                               ICoreWebView2NavigationStartingEventArgs* args)
                          -> HRESULT {
                        UINT64 nav = 0;
                        args->get_NavigationId(&nav);
                        LPWSTR uriRaw = nullptr;
                        std::string o = laufey_common::kOpaqueOrigin;
                        if (SUCCEEDED(args->get_Uri(&uriRaw)) && uriRaw)
                          o = laufey_common::OriginOfUrl(
                              laufey_common::WideToUtf8(uriRaw));
                        if (uriRaw)
                          CoTaskMemFree(uriRaw);
                        origin->NavigationStarting(nav, o);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
              frame3->add_ContentLoading(
                  Callback<ICoreWebView2FrameContentLoadingEventHandler>(
                      [origin](ICoreWebView2Frame*,
                               ICoreWebView2ContentLoadingEventArgs* args)
                          -> HRESULT {
                        UINT64 nav = 0;
                        args->get_NavigationId(&nav);
                        origin->Committed(nav);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
              ComPtr<ICoreWebView2Frame7> frame7;
              if (SUCCEEDED(frame.As(&frame7))) {
                frame7->add_FrameCreated(
                    Callback<ICoreWebView2FrameChildFrameCreatedEventHandler>(
                        [origin](
                            ICoreWebView2Frame*,
                            ICoreWebView2FrameCreatedEventArgs*) -> HRESULT {
                          origin->ChildFrameCreated();
                          return S_OK;
                        })
                        .Get(),
                    nullptr);
              } else {
                // No way to see its child frames.
                origin->ChildFrameCreated();
              }
              frame3->add_PermissionRequested(
                  Callback<ICoreWebView2FramePermissionRequestedEventHandler>(
                      [decide_media, origin](
                          ICoreWebView2Frame*,
                          ICoreWebView2PermissionRequestedEventArgs2* args)
                          -> HRESULT {
                        if (decide_media(args, origin->RequestingOrigin()))
                          args->put_Handled(TRUE);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
            };
            ComPtr<ICoreWebView2_4> media_webview4;
            if (SUCCEEDED(state->webview.As(&media_webview4))) {
              media_webview4->add_FrameCreated(
                  Callback<ICoreWebView2FrameCreatedEventHandler>(
                      [guard_frame](
                          ICoreWebView2*,
                          ICoreWebView2FrameCreatedEventArgs* args) -> HRESULT {
                        ComPtr<ICoreWebView2Frame> frame;
                        if (FAILED(args->get_Frame(&frame)))
                          frame.Reset();
                        guard_frame(frame);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
            } else {
              *media_unguarded = true;
            }
            // The main frame committed another document (ContentLoading isn't
            // raised for a same-document navigation): a microphone / camera
            // request the old document waits on is refused, so a late answer
            // never reaches the new one; the same goes for a bridge call it
            // made.
            state->webview->add_ContentLoading(
                Callback<ICoreWebView2ContentLoadingEventHandler>(
                    [wid](ICoreWebView2*,
                          ICoreWebView2ContentLoadingEventArgs*) -> HRESULT {
                      laufey_common::MediaCaptureRequests::Instance()
                          .ForgetDocument(wid);
                      RuntimeLoader::GetInstance()->ForgetJsCallsOfDocument(
                          wid);
                      return S_OK;
                    })
                    .Get(),
                nullptr);
            // Screen, window and tab capture (getDisplayMedia) is never
            // granted (laufey_media_capture.h). WebView2 doesn't raise
            // PermissionRequested for it: it shows its own source picker, so
            // without this any document in the window (another origin's
            // top-level page, a sub-frame the page delegates
            // `display-capture` to) could capture the screen once the user
            // picks a source. ScreenCaptureStarting is raised before the
            // picker for the main frame and every sub-frame (no frame-level
            // handler takes it first); cancelling it refuses the request
            // (NotAllowedError). A runtime without the event (older than
            // 1.0.2903) keeps WebView2's picker.
            ComPtr<ICoreWebView2_27> media_webview27;
            if (SUCCEEDED(state->webview.As(&media_webview27))) {
              media_webview27->add_ScreenCaptureStarting(
                  Callback<ICoreWebView2ScreenCaptureStartingEventHandler>(
                      [](ICoreWebView2*,
                         ICoreWebView2ScreenCaptureStartingEventArgs* args)
                          -> HRESULT {
                        args->put_Cancel(TRUE);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
            }

            // The navigation guard (API 48, laufey_navigation_guard.h).
            // NavigationStarting fires for the main frame only (sub-frames
            // raise FrameNavigationStarting, left to the page's CSP), and
            // again for each server redirect: a navigation to an origin the
            // window may not load is cancelled before its request is sent,
            // and an http(s) destination opens in the OS browser.
            state->webview->add_NavigationStarting(
                Callback<ICoreWebView2NavigationStartingEventHandler>(
                    [this, wid](ICoreWebView2* sender,
                                ICoreWebView2NavigationStartingEventArgs* args)
                        -> HRESULT {
                      LPWSTR uriRaw = nullptr;
                      if (FAILED(args->get_Uri(&uriRaw)) || !uriRaw)
                        return S_OK;
                      std::string url = laufey_common::WideToUtf8(uriRaw);
                      CoTaskMemFree(uriRaw);
                      // Will-navigate (API 56): the embedder sees it first.
                      // NavigationStarting cannot be deferred, so it is
                      // cancelled and, once decided, started again as a GET
                      // of the URL (the re-issue token lets that through).
                      auto& will =
                          laufey_common::WillNavigateRequests::Instance();
                      BOOL redirected = FALSE, user = FALSE;
                      args->get_IsRedirected(&redirected);
                      args->get_IsUserInitiated(&user);
                      // The request's header names: WebView2 reports no
                      // method, so a non-GET is read from them, and a
                      // page's link click carries a Referer the
                      // re-issue (Navigate()) does not.
                      std::vector<std::string> header_names;
                      ComPtr<ICoreWebView2HttpRequestHeaders> req_headers;
                      if (SUCCEEDED(args->get_RequestHeaders(&req_headers)) &&
                          req_headers) {
                        ComPtr<ICoreWebView2HttpHeadersCollectionIterator> it;
                        if (SUCCEEDED(req_headers->GetIterator(&it)) && it) {
                          BOOL has_current = FALSE;
                          while (SUCCEEDED(
                                     it->get_HasCurrentHeader(&has_current)) &&
                                 has_current) {
                            LPWSTR name = nullptr;
                            LPWSTR value = nullptr;
                            if (SUCCEEDED(
                                    it->GetCurrentHeader(&name, &value))) {
                              if (name) {
                                header_names.push_back(
                                    laufey_common::WideToUtf8(name));
                                CoTaskMemFree(name);
                              }
                              if (value)
                                CoTaskMemFree(value);
                            }
                            BOOL has_next = FALSE;
                            if (FAILED(it->MoveNext(&has_next)) || !has_next)
                              break;
                          }
                        }
                      }
                      bool has_referer = laufey_common::HeaderNamesContain(
                          header_names, "referer");
                      // The re-issue token is bound to the load the
                      // re-issue below starts: an API navigation (which
                      // WebView2 reports as user-initiated), not a
                      // redirect, with no Referer, as a page's own
                      // navigation never is.
                      if (will.TakeReissue(wid, url,
                                           user && !redirected && !has_referer))
                        return S_OK;
                      bool embedder = will.TakeEmbedderNavigation(wid, url);
                      bool history = false;
                      ComPtr<ICoreWebView2NavigationStartingEventArgs3> args3;
                      if (SUCCEEDED(
                              args->QueryInterface(IID_PPV_ARGS(&args3)))) {
                        COREWEBVIEW2_NAVIGATION_KIND nav_kind;
                        if (SUCCEEDED(args3->get_NavigationKind(&nav_kind)))
                          history = nav_kind !=
                                    COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT;
                      }
                      // A non-GET navigation (a form POST) is never held:
                      // it could only be started again as a GET, without
                      // its body, and on the window's authority whatever
                      // frame submitted it. It is not reported; the guard
                      // decides it now.
                      if (!embedder && !history && will.HandlerSet() &&
                          laufey_common::WillNavigateReported(url) &&
                          !laufey_common::NavigationHeadersMarkNonGet(
                              header_names)) {
                        uint32_t kind = redirected
                                            ? LAUFEY_NAVIGATION_KIND_REDIRECT
                                        : user ? LAUFEY_NAVIGATION_KIND_LINK
                                               : LAUFEY_NAVIGATION_KIND_SCRIPT;
                        std::string initiator;
                        LPWSTR sourceRaw = nullptr;
                        if (sender &&
                            SUCCEEDED(sender->get_Source(&sourceRaw)) &&
                            sourceRaw) {
                          initiator = laufey_common::WideToUtf8(sourceRaw);
                          CoTaskMemFree(sourceRaw);
                        }
                        auto start = will.Ask(
                            wid, url, initiator, kind,
                            [this, wid, url](uint32_t answer) {
                              RunOnUiThread([this, wid, url, answer] {
                                if (answer == LAUFEY_NAVIGATION_REFUSE)
                                  return;
                                if (answer == LAUFEY_NAVIGATION_DEFAULT) {
                                  laufey_common::NavigationDecision d =
                                      laufey_common::NavigationGuard::Instance()
                                          .Decide(wid, url);
                                  if (d != laufey_common::NavigationDecision::
                                               kAllow) {
                                    laufey_common::LogGuardedNavigation(url, d);
                                    if (d == laufey_common::NavigationDecision::
                                                 kOpenInBrowser)
                                      OpenExternalURL(url);
                                    return;
                                  }
                                }
                                laufey_common::WillNavigateRequests::Instance()
                                    .ExpectReissue(wid, url);
                                Navigate(wid, url);
                              });
                            });
                        if (start == laufey_common::WillNavigateStart::kAsked) {
                          args->put_Cancel(TRUE);
                          return S_OK;
                        }
                      }
                      laufey_common::NavigationDecision decision =
                          laufey_common::NavigationGuard::Instance().Decide(
                              wid, url);
                      if (decision == laufey_common::NavigationDecision::kAllow)
                        return S_OK;
                      laufey_common::LogGuardedNavigation(url, decision);
                      args->put_Cancel(TRUE);
                      if (decision ==
                          laufey_common::NavigationDecision::kOpenInBrowser)
                        OpenExternalURL(url);
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // In-process custom schemes: intercept requests for each
            // registered scheme and bridge them to the runtime's memory
            // transport (one handler; the runtime dispatches on the URL).
            // Only wired up for schemes actually registered on the
            // environment — otherwise the filter would never fire and the
            // handler is dead weight.
            if (!schemes.empty()) {
              // Streams fetch / EventSource / XHR responses on these schemes
              // to the page; see wv2_scheme_stream.h.
              std::wstring shim = SchemeUtf8ToWide(
                  laufey_wv2::BuildSchemeStreamShimScript(schemes));
              state->webview->AddScriptToExecuteOnDocumentCreated(shim.c_str(),
                                                                  nullptr);
              ComPtr<ICoreWebView2Environment> envPtr = env;
              for (const std::string& scheme : schemes) {
                std::wstring filter = SchemeUtf8ToWide(scheme) + L"://*";
                state->webview->AddWebResourceRequestedFilter(
                    filter.c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
              }
              EventRegistrationToken schemeToken;
              state->webview->add_WebResourceRequested(
                  Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                      [envPtr, wid](ICoreWebView2* sender,
                                    ICoreWebView2WebResourceRequestedEventArgs*
                                        args) -> HRESULT {
                        return laufey_wv2::HandleSchemeRequest(envPtr.Get(),
                                                               args, wid);
                      })
                      .Get(),
                  &schemeToken);
              // The streams of a document end with it: at the commit of the
              // main-frame navigation that replaces it, or with its renderer.
              state->webview->add_NavigationStarting(
                  Callback<ICoreWebView2NavigationStartingEventHandler>(
                      [wid](ICoreWebView2*,
                            ICoreWebView2NavigationStartingEventArgs* args)
                          -> HRESULT {
                        UINT64 nav = 0;
                        args->get_NavigationId(&nav);
                        laufey_wv2::OnNavigationStarting(wid, nav);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
              state->webview->add_ContentLoading(
                  Callback<ICoreWebView2ContentLoadingEventHandler>(
                      [wid](ICoreWebView2*,
                            ICoreWebView2ContentLoadingEventArgs* args)
                          -> HRESULT {
                        UINT64 nav = 0;
                        args->get_NavigationId(&nav);
                        laufey_wv2::OnNavigationCommitted(wid, nav);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
              state->webview->add_ProcessFailed(
                  Callback<ICoreWebView2ProcessFailedEventHandler>(
                      [wid](ICoreWebView2*,
                            ICoreWebView2ProcessFailedEventArgs*) -> HRESULT {
                        laufey_wv2::CancelStreamsForWindow(wid);
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
            }

            state->webview->add_ScriptDialogOpening(
                Callback<ICoreWebView2ScriptDialogOpeningEventHandler>(
                    [hwnd](ICoreWebView2* sender,
                           ICoreWebView2ScriptDialogOpeningEventArgs* args)
                        -> HRESULT {
                      COREWEBVIEW2_SCRIPT_DIALOG_KIND kind;
                      args->get_Kind(&kind);

                      LPWSTR messageRaw = nullptr;
                      args->get_Message(&messageRaw);
                      std::wstring message = messageRaw ? messageRaw : L"";
                      if (messageRaw)
                        CoTaskMemFree(messageRaw);

                      // The page's text is shown as text (ShowDialogWin
                      // never hands it to a shell), modal to this window.
                      std::string msg = laufey_common::WideToUtf8(message);
                      if (kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT) {
                        laufey_common::ShowDialogWin(LAUFEY_DIALOG_ALERT,
                                                     "Alert", msg, "", nullptr,
                                                     hwnd);
                        args->Accept();
                      } else if (kind ==
                                 COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM) {
                        if (laufey_common::ShowDialogWin(LAUFEY_DIALOG_CONFIRM,
                                                         "Confirm", msg, "",
                                                         nullptr, hwnd)) {
                          args->Accept();
                        }
                      } else if (kind ==
                                 COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT) {
                        LPWSTR defaultTextRaw = nullptr;
                        args->get_DefaultText(&defaultTextRaw);
                        std::wstring defaultText =
                            defaultTextRaw ? defaultTextRaw : L"";
                        if (defaultTextRaw)
                          CoTaskMemFree(defaultTextRaw);
                        char* input = nullptr;
                        if (laufey_common::ShowDialogWin(
                                LAUFEY_DIALOG_PROMPT, "Prompt", msg,
                                laufey_common::WideToUtf8(defaultText), &input,
                                hwnd)) {
                          std::wstring result =
                              laufey_common::Utf8ToWide(input ? input : "");
                          free(input);
                          args->put_ResultText(result.c_str());
                          args->Accept();
                        }
                      } else if (kind ==
                                 COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD) {
                        args->Accept();
                      }

                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // Reveal-on-load signal: fired when a navigation finishes. Used to
            // show a window created with LAUFEY_WINDOW_FLAG_HIDDEN only once it
            // has real content, so the empty initial frame is never seen.
            state->webview->add_NavigationCompleted(
                Callback<ICoreWebView2NavigationCompletedEventHandler>(
                    [wid](ICoreWebView2* sender,
                          ICoreWebView2NavigationCompletedEventArgs* args)
                        -> HRESULT {
                      RuntimeLoader::GetInstance()->DispatchPageLoadEvent(wid);
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // Downloads (docs/downloads.md, laufey_downloads.h): WebView2's
            // default handling shows its in-app download UI; a desktop app
            // asks with the OS's own save dialog instead. DownloadStarting
            // (ICoreWebView2_4) suppresses the default UI; the download
            // policy decides whether to ask at all (the app's origins only,
            // a few prompts a window at a time); the backend's save dialog
            // (one file dialog at a time, on laufey's dialog thread) decides
            // where, the event held open by a deferral meanwhile. Dismissing
            // the dialog cancels the download. On older WebView2 runtimes
            // the QueryInterface fails and the default handling stays.
            ComPtr<ICoreWebView2_4> webview4;
            if (SUCCEEDED(state->webview.As(&webview4))) {
              webview4->add_DownloadStarting(
                  Callback<ICoreWebView2DownloadStartingEventHandler>(
                      [this, wid](ICoreWebView2* /*sender*/,
                                  ICoreWebView2DownloadStartingEventArgs* args)
                          -> HRESULT { return OnDownloadStarting(wid, args); })
                      .Get(),
                  nullptr);
            }
            // Chromium's "download multiple files" permission (asked after a
            // page's first download without a click) would show WebView2's
            // own prompt. The download policy gates each download instead, so
            // the app's origins get it and any other origin doesn't; every
            // other permission keeps the default handling.
            state->webview->add_PermissionRequested(
                Callback<ICoreWebView2PermissionRequestedEventHandler>(
                    [wid](ICoreWebView2* /*sender*/,
                          ICoreWebView2PermissionRequestedEventArgs* args)
                        -> HRESULT {
                      COREWEBVIEW2_PERMISSION_KIND kind;
                      if (FAILED(args->get_PermissionKind(&kind)) ||
                          kind !=
                              COREWEBVIEW2_PERMISSION_KIND_MULTIPLE_AUTOMATIC_DOWNLOADS)
                        return S_OK;
                      std::string url;
                      LPWSTR uri = nullptr;
                      if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
                        url = WideToUtf8(uri);
                        CoTaskMemFree(uri);
                      }
                      bool ok = !url.empty() &&
                                laufey_common::DownloadPolicy::Instance()
                                    .OriginAllowed(wid, url, "");
                      args->put_State(ok ? COREWEBVIEW2_PERMISSION_STATE_ALLOW
                                         : COREWEBVIEW2_PERMISSION_STATE_DENY);
                      return S_OK;
                    })
                    .Get(),
                nullptr);

            // LAUFEY_TRACE_PERMISSIONS=1 (diagnostics): added last, so it
            // sees the state the handlers above left (a handler that took a
            // deferral answers later; that shows as "default" here).
            if (TracePermissionsEnabled()) {
              std::cerr << "laufey: permission-trace enabled for window " << wid
                        << std::endl;
              state->webview->add_PermissionRequested(
                  Callback<ICoreWebView2PermissionRequestedEventHandler>(
                      [wid](ICoreWebView2*,
                            ICoreWebView2PermissionRequestedEventArgs* args)
                          -> HRESULT {
                        COREWEBVIEW2_PERMISSION_KIND kind =
                            COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                        args->get_PermissionKind(&kind);
                        LPWSTR uri = nullptr;
                        std::string url;
                        if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
                          url = WideToUtf8(uri);
                          CoTaskMemFree(uri);
                        }
                        BOOL user = FALSE;
                        args->get_IsUserInitiated(&user);
                        COREWEBVIEW2_PERMISSION_STATE answer =
                            COREWEBVIEW2_PERMISSION_STATE_DEFAULT;
                        args->get_State(&answer);
                        std::cerr << "laufey: permission-trace window " << wid
                                  << " kind=" << PermissionKindName(kind)
                                  << " (" << static_cast<int>(kind)
                                  << ") uri=" << url
                                  << " user_initiated=" << (user ? 1 : 0)
                                  << " state=" << PermissionStateName(answer)
                                  << std::endl;
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
              state->webview->add_ProcessFailed(
                  Callback<ICoreWebView2ProcessFailedEventHandler>(
                      [wid](ICoreWebView2*,
                            ICoreWebView2ProcessFailedEventArgs* args)
                          -> HRESULT {
                        COREWEBVIEW2_PROCESS_FAILED_KIND kind =
                            COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
                        args->get_ProcessFailedKind(&kind);
                        std::cerr << "laufey: permission-trace window " << wid
                                  << " process failed, kind "
                                  << static_cast<int>(kind) << std::endl;
                        return S_OK;
                      })
                      .Get(),
                  nullptr);
              ComPtr<ICoreWebView2_14> webview14;
              if (SUCCEEDED(state->webview.As(&webview14)) && webview14) {
                webview14->add_ServerCertificateErrorDetected(
                    Callback<
                        ICoreWebView2ServerCertificateErrorDetectedEventHandler>(
                        [wid](
                            ICoreWebView2*,
                            ICoreWebView2ServerCertificateErrorDetectedEventArgs*
                                args) -> HRESULT {
                          LPWSTR uri = nullptr;
                          std::string url;
                          if (SUCCEEDED(args->get_RequestUri(&uri)) && uri) {
                            url = WideToUtf8(uri);
                            CoTaskMemFree(uri);
                          }
                          COREWEBVIEW2_WEB_ERROR_STATUS status =
                              COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                          args->get_ErrorStatus(&status);
                          std::cerr << "laufey: permission-trace window " << wid
                                    << " certificate error "
                                    << static_cast<int>(status) << " for "
                                    << url << std::endl;
                          return S_OK;
                        })
                        .Get(),
                    nullptr);
              }
            }

            // LAUFEY_TRACE_NETWORK=1 (diagnostics).
            if (TraceNetworkEnabled()) {
              std::cerr << "laufey: network-trace enabled for window " << wid
                        << std::endl;
              for (const wchar_t* domain :
                   {L"Network.enable", L"Log.enable", L"Runtime.enable"}) {
                state->webview->CallDevToolsProtocolMethod(domain, L"{}",
                                                           nullptr);
              }
              for (const wchar_t* event :
                   {L"Network.requestWillBeSent", L"Network.loadingFailed",
                    L"Log.entryAdded", L"Runtime.consoleAPICalled",
                    L"Runtime.exceptionThrown"}) {
                ComPtr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
                if (FAILED(state->webview->GetDevToolsProtocolEventReceiver(
                        event, &receiver)) ||
                    !receiver)
                  continue;
                std::string name = WideToUtf8(event);
                receiver->add_DevToolsProtocolEventReceived(
                    Callback<
                        ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
                        [wid, name](
                            ICoreWebView2*,
                            ICoreWebView2DevToolsProtocolEventReceivedEventArgs*
                                args) -> HRESULT {
                          LPWSTR raw = nullptr;
                          if (FAILED(args->get_ParameterObjectAsJson(&raw)) ||
                              !raw)
                            return S_OK;
                          std::string params = WideToUtf8(raw);
                          CoTaskMemFree(raw);
                          // Only the requests that reach for this machine or
                          // its network (the ones Local Network Access and
                          // the private-network rules govern).
                          if (name == "Network.requestWillBeSent" &&
                              params.find("127.0.0.1") == std::string::npos &&
                              params.find("localhost") == std::string::npos)
                            return S_OK;
                          if (params.size() > 2000)
                            params.resize(2000);
                          std::cerr << "laufey: network-trace window " << wid
                                    << " " << name << " " << params
                                    << std::endl;
                          return S_OK;
                        })
                        .Get(),
                    nullptr);
                state->trace_receivers.push_back(receiver);
              }
            }

            state->webview_ready = true;

            if (!state->pending_url.empty()) {
              state->webview->Navigate(state->pending_url.c_str());
              state->pending_url.clear();
            }
            if (!state->pending_title.empty()) {
              SetWindowTextW(hwnd, state->pending_title.c_str());
              state->pending_title.clear();
            }

            // The calls made while the web view was being created.
            SettleWebViewWaiters(window_id,
                                 state->webview ? nullptr : kWebViewNotReady);
            return S_OK;
          })
          .Get());
}

bool WebView2Backend::RetryControllerCreation(
    uint32_t window_id, HWND hwnd, HRESULT hr,
    const std::vector<std::string>& schemes) {
  int failures = 0;
  ULONGLONG elapsed_ms = 0;
  bool alive = false;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && state->hwnd == hwnd && IsWindow(hwnd)) {
      alive = true;
      failures = ++state->controller_failures;
      if (failures == 1)
        state->first_controller_failure = GetTickCount64();
      elapsed_ms = GetTickCount64() - state->first_controller_failure;
    }
  }
  // E_ABORT with the window gone is the documented outcome of closing a
  // window while its web view was being created: nothing to retry.
  if (!alive) {
    std::cerr << "WebView2 controller for window " << window_id
              << " not created: the window closed first (hr=0x" << std::hex
              << static_cast<uint32_t>(hr) << std::dec << ")" << std::endl;
    return false;
  }
  // From a new environment, as WebView2's documentation asks, after a pause
  // that lets a browser process holding the user data folder finish exiting
  // (laufey_controller_retry.h: a backoff within a budget of time).
  DWORD delay_ms = laufey_common::ControllerRetryDelayMs(
      static_cast<uint32_t>(failures),
      static_cast<uint32_t>(elapsed_ms > 0xFFFFFFFFull ? 0xFFFFFFFFull
                                                       : elapsed_ms),
      hr == HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
  std::cerr << "Failed to create WebView2 controller for window " << window_id
            << " (hr=0x" << std::hex << static_cast<uint32_t>(hr) << std::dec
            << ", attempt " << failures << ", " << elapsed_ms
            << " ms after the first failure)" << std::endl;
  if (delay_ms == 0) {
    std::cerr << "laufey: window " << window_id
              << " has no web view: WebView2 could not create its controller"
              << std::endl;
    return false;
  }
  std::thread([this, window_id, hwnd, schemes, delay_ms] {
    Sleep(delay_ms);
    RunOnUiThread([this, window_id, hwnd, schemes] {
      {
        std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        if (!state || state->hwnd != hwnd || !IsWindow(hwnd))
          return;
      }
      CreateEnvironmentForWindow(window_id, hwnd, schemes);
    });
  }).detach();
  return true;
}

void WebView2Backend::CloseWindow(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { CloseWindow(window_id); });
    return;
  }
  // A passkey request anchored here ends `cancelled` before the teardown
  // (as in WM_CLOSE): DestroyWindow destroys the window's owned windows (the
  // WebAuthn dialog) before WM_DESTROY, and the OS call that ends with them
  // would otherwise answer first, with its own error. Outside the lock, as in
  // WM_DESTROY: the result callback may re-enter the backend.
  HWND closing = nullptr;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      closing = state->hwnd;
  }
  if (closing)
    laufey_common::PasskeyWindowClosing(closing);
  std::vector<std::function<void(const char*)>> waiters;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      waiters = TakeWaiters(state);
      laufey_webauthn_win::Detach(window_id, 0);
      if (state->controller) {
        state->controller->Close();
        state->controller.Reset();
      }
      // Deliberately not erased from g_hwnd_to_laufey_id here: WM_DESTROY
      // (sent synchronously by DestroyWindow) owns unregistration and the
      // last-window quit check, for this path and the WM_CLOSE path alike.
      DestroyWindow(state->hwnd);
      windows_.erase(window_id);
    }
  }
  for (auto& waiter : waiters)
    waiter("window not found");
}

void WebView2Backend::Navigate(uint32_t window_id, const std::string& url) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, url] { Navigate(window_id, url); });
    return;
  }
  std::wstring wurl = Utf8ToWide(url);
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  if (state->webview_ready && state->webview) {
    state->webview->Navigate(wurl.c_str());
  } else {
    state->pending_url = wurl;
  }
}

void WebView2Backend::OpenExternalURL(const std::string& url) {
  if (laufey_common::ExternalOpenCapture::Instance().Capture(url))
    return;
  std::wstring wurl = Utf8ToWide(url);
  ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr,
                SW_SHOWNORMAL);
}

void WebView2Backend::SetTitle(uint32_t window_id, const std::string& title) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, title] { SetTitle(window_id, title); });
    return;
  }
  std::wstring wtitle = Utf8ToWide(title);
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  if (state->webview_ready) {
    SetWindowTextW(state->hwnd, wtitle.c_str());
  } else {
    state->pending_title = wtitle;
  }
}

void WebView2Backend::ExecuteJs(uint32_t window_id, const std::string& script,
                                laufey_js_result_fn callback,
                                void* callback_data) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, script, callback, callback_data] {
      ExecuteJs(window_id, script, callback, callback_data);
    });
    return;
  }
  std::wstring wscript = Utf8ToWide(script);
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state) {
    if (callback)
      callback(nullptr, nullptr, callback_data);
    return;
  }
  // A window whose web view is still being created runs the script once it
  // is ready, as the other backends (whose engine exists with the window) do.
  const char* not_ready = nullptr;
  if (!WebViewReadyOrQueue(
          state,
          [this, window_id, script, callback,
           callback_data](const char* error) {
            if (!error) {
              ExecuteJs(window_id, script, callback, callback_data);
            } else if (callback) {
              auto err_val = laufey::Value::String(error);
              laufey_value err(err_val);
              callback(nullptr, &err, callback_data);
            }
          },
          &not_ready)) {
    if (not_ready && callback) {
      auto err_val = laufey::Value::String(not_ready);
      laufey_value err(err_val);
      callback(nullptr, &err, callback_data);
    }
    return;
  }
  if (!callback) {
    state->webview->ExecuteScript(wscript.c_str(), nullptr);
  } else {
    state->webview->ExecuteScript(
        wscript.c_str(),
        Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
            [callback, callback_data](HRESULT hr,
                                      LPCWSTR resultJson) -> HRESULT {
              if (FAILED(hr)) {
                auto errVal = laufey::Value::String("ExecuteScript failed");
                laufey_value errLaufey(errVal);
                callback(nullptr, &errLaufey, callback_data);
                return S_OK;
              }
              if (!resultJson) {
                callback(nullptr, nullptr, callback_data);
                return S_OK;
              }
              // WebView2 returns the result as JSON in UTF-16. Convert it
              // properly (a surrogate pair is one code point, an unpaired
              // surrogate U+FFFD); it used to be narrowed code unit by code
              // unit, which garbled every non-ASCII character.
              std::string result = laufey_common::WideToUtf8(resultJson);
              auto val = json::ParseJson(result);
              if (!val)
                val = laufey::Value::Null();
              laufey_value laufey(val);
              callback(&laufey, nullptr, callback_data);
              return S_OK;
            })
            .Get());
  }
}

void WebView2Backend::WatchSessionEnd() {
  RunOnUiThreadSync([] {
    laufey_common::InstallSessionEndWatcherWin([] {
      if (g_win_backend)
        g_win_backend->Quit();
    });
  });
}

void WebView2Backend::Quit() {
  laufey_common::MarkQuitting();
  // A passkey dialog still open ends with the app (`cancelled`): the OS
  // operation is cancelled before the windows go, so its dialog doesn't
  // outlive the app.
  laufey_common::PasskeyAppQuitting();
  // quit() settles a session end the OS is waiting on: it may go ahead.
  laufey_common::AnswerQuitRequest(true);
  // PostQuitMessage posts to the CALLING thread's queue; the loop to end is
  // the UI thread's.
  if (GetCurrentThreadId() != ui_thread_id_) {
    PostThreadMessageW(ui_thread_id_, WM_QUIT, 0, 0);
    return;
  }
  PostQuitMessage(0);
}

// Window-state mutators run on the UI thread. Win32 setters like SetWindowPos
// and ShowWindow deliver messages (WM_SIZE, WM_SHOWWINDOW, ...) to the owning
// thread SYNCHRONOUSLY, and WindowProc's handlers take windows_mutex_ -- so
// calling them from another thread while holding that mutex deadlocks: the
// caller waits for the UI thread to process the sent message, the UI thread
// waits for the caller's mutex. On the UI thread the recursive_mutex makes the
// WindowProc re-entry safe.
void WebView2Backend::SetWindowSize(uint32_t window_id, int width, int height) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, width, height] {
      SetWindowSize(window_id, width, height);
    });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    // SetWindowPos ignores WM_GETMINMAXINFO; clamp to the constraints here.
    laufey_common::ClampSizeForWindow(window_id, &width, &height);
    WinSetClientSize(state->hwnd, width, height, 0);
  }
}

double WebView2Backend::GetWindowScaleFactor(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return 1.0;
  UINT dpi = GetDpiForWindow(state->hwnd);
  return dpi > 0 ? dpi / 96.0 : 1.0;
}

void WebView2Backend::GetWindowSize(uint32_t window_id, int* width,
                                    int* height) {
  // Answered on the UI thread, after the calls queued there before it. The
  // window's creation and its geometry setters are queued there from other
  // threads, so a direct read could land between them: Window::new queues
  // the HWND's creation at a default size and then the resize to the size
  // asked for, and the first window's creation holds the UI thread for
  // seconds while WebView2 creates its environment, so a get_size right
  // after the constructor read the default's client area (784x561).
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThreadSync([&] { GetWindowSize(window_id, width, height); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    RECT rect;
    if (GetClientRect(state->hwnd, &rect)) {
      double scale = WinWindowScale(state->hwnd);
      if (width)
        *width = WinToDip(rect.right, scale);
      if (height)
        *height = WinToDip(rect.bottom, scale);
    }
  }
}

void WebView2Backend::GetWindowOuterSize(uint32_t window_id, int* width,
                                         int* height) {
  // On the UI thread, ordered after the calls queued there (GetWindowSize).
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThreadSync([&] { GetWindowOuterSize(window_id, width, height); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    RECT rect;
    if (GetWindowRect(state->hwnd, &rect)) {
      double scale = WinWindowScale(state->hwnd);
      if (width)
        *width = WinToDip(rect.right - rect.left, scale);
      if (height)
        *height = WinToDip(rect.bottom - rect.top, scale);
    }
  }
}

void WebView2Backend::SetWindowPosition(uint32_t window_id, int x, int y) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread(
        [this, window_id, x, y] { SetWindowPosition(window_id, x, y); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    double scale = WinWindowScale(state->hwnd);
    SetWindowPos(state->hwnd, nullptr, WinToPx(x, scale), WinToPx(y, scale), 0,
                 0, SWP_NOSIZE | SWP_NOZORDER);
  }
}

void WebView2Backend::GetWindowInnerPosition(uint32_t window_id, int* x,
                                             int* y) {
  // On the UI thread, ordered after the calls queued there (GetWindowSize).
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThreadSync([&] { GetWindowInnerPosition(window_id, x, y); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  POINT pt = {0, 0};
  if (ClientToScreen(state->hwnd, &pt)) {
    double scale = WinWindowScale(state->hwnd);
    if (x)
      *x = WinToDip(pt.x, scale);
    if (y)
      *y = WinToDip(pt.y, scale);
  }
}

void WebView2Backend::GetWindowPosition(uint32_t window_id, int* x, int* y) {
  // On the UI thread, ordered after the calls queued there (GetWindowSize).
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThreadSync([&] { GetWindowPosition(window_id, x, y); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    RECT rect;
    if (GetWindowRect(state->hwnd, &rect)) {
      double scale = WinWindowScale(state->hwnd);
      if (x)
        *x = WinToDip(rect.left, scale);
      if (y)
        *y = WinToDip(rect.top, scale);
    }
  }
}

void WebView2Backend::SetResizable(uint32_t window_id, bool resizable) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread(
        [this, window_id, resizable] { SetResizable(window_id, resizable); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    LONG style = GetWindowLong(state->hwnd, GWL_STYLE);
    if (resizable) {
      style |= WS_THICKFRAME | WS_MAXIMIZEBOX;
    } else {
      style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    }
    SetWindowLong(state->hwnd, GWL_STYLE, style);
  }
}

bool WebView2Backend::IsResizable(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? (GetWindowLong(state->hwnd, GWL_STYLE) & WS_THICKFRAME) != 0
               : false;
}

void WebView2Backend::SetAlwaysOnTop(uint32_t window_id, bool always_on_top) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, always_on_top] {
      SetAlwaysOnTop(window_id, always_on_top);
    });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    SetWindowPos(state->hwnd, always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST, 0,
                 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
  }
}

bool WebView2Backend::IsAlwaysOnTop(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? (GetWindowLong(state->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0
               : false;
}

void WebView2Backend::SetWindowOpacity(uint32_t window_id, double opacity) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread(
        [this, window_id, opacity] { SetWindowOpacity(window_id, opacity); });
    return;
  }
  if (opacity < 0.0)
    opacity = 0.0;
  if (opacity > 1.0)
    opacity = 1.0;
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  LONG ex = GetWindowLong(state->hwnd, GWL_EXSTYLE);
  if (opacity >= 1.0) {
    // Fully opaque: drop the layered style so the window renders on the normal
    // (non-redirected) path with no per-window alpha overhead. Exception:
    // click passthrough (WS_EX_TRANSPARENT) only works on a layered window,
    // so keep the style and just reset the alpha while it's active.
    if (ex & WS_EX_LAYERED) {
      if (ex & WS_EX_TRANSPARENT) {
        SetLayeredWindowAttributes(state->hwnd, 0, 255, LWA_ALPHA);
      } else {
        SetWindowLong(state->hwnd, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
        RedrawWindow(state->hwnd, nullptr, nullptr,
                     RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
      }
    }
    return;
  }
  if (!(ex & WS_EX_LAYERED)) {
    SetWindowLong(state->hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
  }
  SetLayeredWindowAttributes(state->hwnd, 0, (BYTE)(opacity * 255.0 + 0.5),
                             LWA_ALPHA);
}

double WebView2Backend::GetWindowOpacity(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return 1.0;
  if (!(GetWindowLong(state->hwnd, GWL_EXSTYLE) & WS_EX_LAYERED))
    return 1.0;
  BYTE alpha = 255;
  DWORD flags = 0;
  if (GetLayeredWindowAttributes(state->hwnd, nullptr, &alpha, &flags) &&
      (flags & LWA_ALPHA)) {
    return alpha / 255.0;
  }
  return 1.0;
}

void WebView2Backend::SetClickPassthrough(uint32_t window_id, bool enabled) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, enabled] {
      SetClickPassthrough(window_id, enabled);
    });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  // WS_EX_TRANSPARENT | WS_EX_LAYERED, recorded apart from an input
  // region's own toggling (API 50; overlay_win.cc).
  laufey_common::WinSetClickPassthrough(state->hwnd, enabled);
}

bool WebView2Backend::IsClickPassthrough(uint32_t window_id) {
  bool result = false;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    result = state && laufey_common::WinIsClickPassthrough(state->hwnd);
  });
  return result;
}

// --- Overlay windows (API 50) ---

uint32_t WebView2Backend::OverlayCapabilities() {
  // No all-workspaces call (no public API); transparent through DWM.
  return LAUFEY_OVERLAY_CAP_CLICK_PASSTHROUGH |
         LAUFEY_OVERLAY_CAP_INPUT_REGION | LAUFEY_OVERLAY_CAP_SKIP_TASKBAR |
         LAUFEY_OVERLAY_CAP_WINDOW_LEVELS | LAUFEY_OVERLAY_CAP_TRANSPARENT |
         LAUFEY_OVERLAY_CAP_NON_ACTIVATING;
}

void WebView2Backend::SetInputRegion(uint32_t window_id,
                                     const laufey_common::InputRegion& region) {
  RunOnUiThread([this, window_id, region] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      laufey_common::WinSetInputRegion(state->hwnd, region);
  });
}

bool WebView2Backend::SetSkipTaskbar(uint32_t window_id, bool skip) {
  bool ok = false;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      ok = laufey_common::WinSetSkipTaskbar(state->hwnd, skip);
  });
  return ok;
}

bool WebView2Backend::SetWindowLevel(uint32_t window_id, int32_t level) {
  bool ok = false;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      ok = laufey_common::WinSetWindowLevel(state->hwnd, level);
  });
  return ok;
}

bool WebView2Backend::IsVisible(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? IsWindowVisible(state->hwnd) != FALSE : false;
}

void WebView2Backend::Show(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { Show(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state)
    ShowWindow(state->hwnd, state->no_activate ? SW_SHOWNOACTIVATE : SW_SHOW);
}

void WebView2Backend::ShowWindowInactive(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { ShowWindowInactive(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state)
    ShowWindow(state->hwnd, SW_SHOWNOACTIVATE);
}

bool WebView2Backend::IsAppActive() {
  return laufey_common::WinIsAppActive();
}

void WebView2Backend::SetAppActivationHandler(laufey_app_activation_fn handler,
                                              void* user_data) {
  laufey_common::WinSetAppActivationHandler(handler, user_data);
}

int32_t WebView2Backend::WindowDownloadUrl(
    uint32_t window_id, const std::string& url,
    const std::string& /*options_json*/) {
  int32_t status = LAUFEY_WEBVIEW_NO_WINDOW;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    if (!state->webview) {
      status = LAUFEY_WEBVIEW_FAILED;
      return;
    }
    laufey_common::DownloadPolicy::Instance().NoteEmbedderDownload(window_id,
                                                                   url);
    std::wstring script =
        Utf8ToWide(laufey_common::BuildWebViewDownloadScript(url));
    if (FAILED(state->webview->ExecuteScript(script.c_str(), nullptr))) {
      status = LAUFEY_WEBVIEW_FAILED;
      return;
    }
    status = LAUFEY_WEBVIEW_OK;
  });
  return status;
}

int32_t WebView2Backend::WebViewDownloadUrl(uint32_t webview_id,
                                            const std::string& url,
                                            const std::string& options_json) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status =
        laufey_child_webview_win::DownloadUrl(webview_id, url, options_json);
  });
  return status;
}

bool WebView2Backend::GetAccessibilitySettings(char** json_out) {
  return laufey_common::WinGetAccessibilitySettingsJson(json_out);
}

void WebView2Backend::SetAccessibilityHandler(laufey_accessibility_fn handler,
                                              void* user_data) {
  laufey_common::WinSetAccessibilityHandler(handler, user_data);
  if (handler)
    RunOnUiThread([] { laufey_common::WinInstallDisplayWatcher(); });
}

void WebView2Backend::Hide(uint32_t window_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { Hide(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state)
    ShowWindow(state->hwnd, SW_HIDE);
}

void WebView2Backend::Focus(uint32_t window_id) {
  // Also needs the UI thread for correctness, not just deadlock avoidance:
  // SetFocus only works on windows owned by the calling thread.
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { Focus(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state) {
    ShowWindow(state->hwnd, SW_SHOW);
    SetForegroundWindow(state->hwnd);
    SetFocus(state->hwnd);
  }
}

// --- Window state, constraints, screens and backdrop (API >= 38) ---
//
// The HWND work is laufey_common's (window_win.cc, shared with CEF). Sizes
// and positions here are this backend's: outer window pixels.

uint32_t WebView2Backend::WindowCapabilities() {
  return LAUFEY_WINDOW_CAP_STATE | LAUFEY_WINDOW_CAP_STATE_EVENTS |
         LAUFEY_WINDOW_CAP_SIZE_CONSTRAINTS | LAUFEY_WINDOW_CAP_SCREENS |
         LAUFEY_WINDOW_CAP_DISPLAY_EVENTS | LAUFEY_WINDOW_CAP_NORMAL_BOUNDS |
         LAUFEY_WINDOW_CAP_KEEP_ALIVE | LAUFEY_WINDOW_CAP_SET_POSITION |
         laufey_common::WinBackdropCapabilities() |
         // API 39. WebView2 shows the host the dropped files' paths only on
         // the drop (ICoreWebView2File), so ENTER / OVER carry the count.
         LAUFEY_WINDOW_CAP_FILE_DROP | LAUFEY_WINDOW_CAP_FILE_DRAG_OUT |
         LAUFEY_WINDOW_CAP_FILE_DIALOGS | LAUFEY_WINDOW_CAP_FILE_DIALOG_MODAL |
         // API 54: TaskDialogIndirect, owned by the window or app-modal.
         LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS |
         // API 60: EnumWindows is the z-order; GetCursorPos and
         // WindowFromPoint answer anywhere on the desktop.
         LAUFEY_WINDOW_CAP_Z_ORDER | LAUFEY_WINDOW_CAP_POINTER_STATE |
         // API 57: SetWindowThemeAttribute hides the caption text.
         (laufey_common::WinTitleVisibilityAvailable()
              ? LAUFEY_WINDOW_CAP_TITLE_HIDDEN
              : 0u) |
         // API 70: Win32 owned windows (CreateWindowExW hWndParent).
         LAUFEY_WINDOW_CAP_CHILD_WINDOW |
         // API 71: WinRT SpeechRecognizer.
         (laufey_common::SpeechRecognitionSupported()
              ? LAUFEY_WINDOW_CAP_SPEECH_RECOGNITION
              : 0u) |
         // API 74: ShowWindow(hwnd, SW_SHOWNOACTIVATE).
         LAUFEY_WINDOW_CAP_SHOW_INACTIVE;
}

// ---------------------------------------------------------------------------
// Drag and drop, file dialogs (API >= 39)
// ---------------------------------------------------------------------------

namespace {

// Reads `"key":<number>` from the observer's message (which the script
// builds itself, so the shape is fixed).
bool ReadNumberField(const wchar_t* msg, const wchar_t* key, double* out) {
  const wchar_t* at = wcsstr(msg, key);
  if (!at)
    return false;
  at += wcslen(key);
  wchar_t* end = nullptr;
  double v = wcstod(at, &end);
  if (end == at)
    return false;
  *out = v;
  return true;
}

}  // namespace

bool WebView2Backend::HandleFileDropMessage(
    uint32_t window_id, const wchar_t* message,
    ICoreWebView2WebMessageReceivedEventArgs* args) {
  static const wchar_t kPrefix[] = L"{\"__laufeyFileDrop\":\"";
  size_t prefix_len = wcslen(kPrefix);
  if (wcsncmp(message, kPrefix, prefix_len) != 0)
    return false;
  // Refuse (but swallow) anything without this process's token: page script
  // can post observer-shaped messages, but can't read the token.
  std::wstring token(file_drop_token_.begin(), file_drop_token_.end());
  const wchar_t* t = message + prefix_len;
  if (wcsncmp(t, token.c_str(), token.size()) != 0 || t[token.size()] != L'"')
    return true;
  double phase = -1, x = 0, y = 0, n = 0;
  if (!ReadNumberField(message, L"\"p\":", &phase) ||
      !ReadNumberField(message, L"\"x\":", &x) ||
      !ReadNumberField(message, L"\"y\":", &y) ||
      !ReadNumberField(message, L"\"n\":", &n))
    return true;
  int p = static_cast<int>(phase);
  if (p < LAUFEY_DRAG_ENTER || p > LAUFEY_DRAG_DROP || n < 0)
    return true;
  std::vector<std::string> paths;
  if (p == LAUFEY_DRAG_DROP) {
    // The dropped File objects, as WebView2 hands them to the host with their
    // native paths.
    ComPtr<ICoreWebView2WebMessageReceivedEventArgs2> args2;
    ComPtr<ICoreWebView2ObjectCollectionView> objects;
    if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2))) &&
        SUCCEEDED(args2->get_AdditionalObjects(&objects)) && objects) {
      UINT32 count = 0;
      objects->get_Count(&count);
      for (UINT32 i = 0; i < count && paths.size() < LAUFEY_MAX_DROP_PATHS;
           i++) {
        ComPtr<IUnknown> item;
        ComPtr<ICoreWebView2File> file;
        if (FAILED(objects->GetValueAtIndex(i, &item)) || !item ||
            FAILED(item.As(&file)))
          continue;
        LPWSTR path = nullptr;
        if (SUCCEEDED(file->get_Path(&path)) && path) {
          if (path[0])
            paths.push_back(laufey_common::WideToUtf8(path));
          CoTaskMemFree(path);
        }
      }
    }
  }
  laufey_common::DispatchFileDrop(window_id, p, x, y, paths,
                                  static_cast<size_t>(n));
  return true;
}

void WebView2Backend::StartFileDrag(uint32_t window_id,
                                    const char* const* paths, size_t count,
                                    const uint8_t* icon_png, size_t icon_len,
                                    laufey_drag_result_fn callback,
                                    void* user_data) {
  auto* req = new laufey_common::DragOutRequest();
  req->callback = callback;
  req->user_data = user_data;
  HWND hwnd = nullptr;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      hwnd = state->hwnd;
  }
  if (!hwnd || !laufey_common::ValidateDragPaths(paths, count, &req->paths)) {
    req->Finish(LAUFEY_DRAG_RESULT_FAILED);
    delete req;
    return;
  }
  if (icon_png && icon_len > 0)
    req->icon_png.assign(icon_png, icon_png + icon_len);
  // RunDrag re-checks the HWND (IsWindow) on the UI thread.
  laufey_common::StartFileDragWin(hwnd, req);
}

HRESULT WebView2Backend::OnDownloadStarting(
    uint32_t window_id, ICoreWebView2DownloadStartingEventArgs* args) {
  // WebView2's own download UI never shows: this handler decides.
  args->put_Handled(TRUE);

  std::string url;
  ComPtr<ICoreWebView2DownloadOperation> operation;
  if (SUCCEEDED(args->get_DownloadOperation(&operation)) && operation) {
    LPWSTR uri = nullptr;
    if (SUCCEEDED(operation->get_Uri(&uri)) && uri) {
      url = WideToUtf8(uri);
      CoTaskMemFree(uri);
    }
  }
  laufey_common::DownloadDecision decision =
      url.empty() ? laufey_common::DownloadDecision::kForeignOrigin
                  : laufey_common::DownloadPolicy::Instance().Decide(window_id,
                                                                     url, "");
  if (decision != laufey_common::DownloadDecision::kAsk) {
    laufey_common::LogRefusedDownload(url, decision);
    args->put_Cancel(TRUE);
    return S_OK;
  }

  // ResultFilePath is pre-populated with the suggested file name in the
  // default download folder; only the name is proposed.
  std::string suggested;
  LPWSTR default_path = nullptr;
  if (SUCCEEDED(args->get_ResultFilePath(&default_path)) && default_path) {
    suggested = WideToUtf8(PathFindFileNameW(default_path));
    CoTaskMemFree(default_path);
  }

  ComPtr<ICoreWebView2Deferral> deferral;
  if (FAILED(args->GetDeferral(&deferral)) || !deferral) {
    args->put_Cancel(TRUE);
    return S_OK;
  }
  ComPtr<ICoreWebView2DownloadStartingEventArgs> held(args);
  laufey_common::AskDownloadDestination(
      suggested,
      [this, window_id](const laufey_file_dialog_options_t* options,
                        laufey_file_dialog_result_fn callback,
                        void* user_data) {
        return ShowFileDialog(window_id, options, callback, user_data);
      },
      [this, held, deferral](std::string path) {
        // The dialog answers on its own thread; WebView2's objects belong
        // to the UI thread.
        RunOnUiThread([held, deferral, path] {
          if (path.empty())
            held->put_Cancel(TRUE);
          else
            held->put_ResultFilePath(Utf8ToWide(path).c_str());
          deferral->Complete();
        });
      });
  return S_OK;
}

uint32_t WebView2Backend::ShowMessageDialog(
    uint32_t window_id, const laufey_message_dialog_options_t* options,
    laufey_message_dialog_result_fn callback, void* user_data) {
  laufey_common::ParentResolver parent;
  if (window_id != 0) {
    parent = [this, window_id]() -> void* {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      return state ? state->hwnd : nullptr;
    };
  }
  return laufey_common::ShowMessageDialogWin(std::move(parent), options,
                                             callback, user_data);
}

uint32_t WebView2Backend::ShowFileDialog(
    uint32_t window_id, const laufey_file_dialog_options_t* options,
    laufey_file_dialog_result_fn callback, void* user_data) {
  laufey_common::ParentResolver parent;
  if (window_id != 0) {
    parent = [this, window_id]() -> void* {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      return state ? state->hwnd : nullptr;
    };
  }
  return laufey_common::ShowFileDialogWin(std::move(parent), options, callback,
                                          user_data);
}

void WebView2Backend::SetWindowState(uint32_t window_id, int action) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread(
        [this, window_id, action] { SetWindowState(window_id, action); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state)
    laufey_common::WinSetWindowState(state->hwnd, window_id, action);
}

uint32_t WebView2Backend::GetWindowState(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? laufey_common::WinGetWindowState(state->hwnd, window_id) : 0;
}

void WebView2Backend::SetWindowSizeConstraints(uint32_t window_id,
                                               int min_width, int min_height,
                                               int max_width, int max_height) {
  laufey_common::SetSizeConstraints(window_id, min_width, min_height, max_width,
                                    max_height);
  RunOnUiThread([this, window_id] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || IsZoomed(state->hwnd) || IsIconic(state->hwnd) ||
        laufey_common::WinIsFullscreen(window_id))
      return;
    RECT rect;
    if (!GetClientRect(state->hwnd, &rect))
      return;
    double scale = WinWindowScale(state->hwnd);
    int w = WinToDip(rect.right, scale);
    int h = WinToDip(rect.bottom, scale);
    // A window outside its new range is brought into it.
    if (laufey_common::ClampSizeForWindow(window_id, &w, &h))
      WinSetClientSize(state->hwnd, w, h, SWP_NOACTIVATE);
  });
}

void WebView2Backend::GetWindowSizeConstraints(uint32_t window_id,
                                               int* min_width, int* min_height,
                                               int* max_width,
                                               int* max_height) {
  laufey_common::SizeConstraints c =
      laufey_common::GetSizeConstraints(window_id);
  if (min_width)
    *min_width = c.min_width;
  if (min_height)
    *min_height = c.min_height;
  if (max_width)
    *max_width = c.max_width;
  if (max_height)
    *max_height = c.max_height;
}

int64_t WebView2Backend::GetWindowScreen(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? laufey_common::WinScreenForWindow(state->hwnd) : 0;
}

std::vector<laufey_common::NativeWindow> WebView2Backend::NativeWindows() {
  std::vector<laufey_common::NativeWindow> windows;
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  for (auto& entry : windows_) {
    laufey_common::NativeWindow w;
    w.id = entry.first;
    w.handle = reinterpret_cast<uintptr_t>(entry.second.hwnd);
    windows.push_back(w);
  }
  return windows;
}

size_t WebView2Backend::GetWindowZOrder(uint32_t* out, size_t capacity) {
  return laufey_common::CopyWindowIds(
      laufey_common::WinWindowZOrder(NativeWindows()), out, capacity);
}

bool WebView2Backend::GetPointerState(laufey_pointer_state_t* out) {
  laufey_pointer_state_t state = {};
  laufey_common::WinPointerState(NativeWindows(), &state);
  // Physical pixels to the DIP of the monitor the pointer is on, as
  // get_window_position reports a window there.
  POINT pt = {state.x, state.y};
  double scale =
      WinMonitorScale(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST));
  state.x = WinToDip(pt.x, scale);
  state.y = WinToDip(pt.y, scale);
  *out = state;
  return true;
}

void WebView2Backend::SetDisplayChangedHandler(
    laufey_display_changed_fn handler, void* user_data) {
  laufey_common::SetDisplayChangedHandler(handler, user_data);
  if (handler)
    RunOnUiThread([] { laufey_common::WinInstallDisplayWatcher(); });
}

bool WebView2Backend::SetWindowTitleVisibility(uint32_t window_id,
                                               int visibility) {
  bool ok = false;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state)
      ok = laufey_common::WinSetTitleVisibility(state->hwnd, visibility);
  });
  return ok;
}

bool WebView2Backend::SetWindowBackdrop(uint32_t window_id, int backdrop,
                                        int /*material*/) {
  bool ok = false;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !laufey_common::WinSetBackdrop(state->hwnd, backdrop))
      return;
    state->backdrop = backdrop;
    // The web view paints white by default; a transparent default lets a
    // page with a transparent background show the backdrop.
    ComPtr<ICoreWebView2Controller2> controller2;
    if (state->controller && SUCCEEDED(state->controller.As(&controller2)) &&
        controller2) {
      COREWEBVIEW2_COLOR color = {255, 255, 255, 255};
      if (backdrop != LAUFEY_BACKDROP_NONE || state->transparent)
        color = {0, 0, 0, 0};
      controller2->put_DefaultBackgroundColor(color);
    }
    ok = true;
  });
  return ok;
}

bool WebView2Backend::SetWindowBackdropEx(uint32_t window_id, int backdrop,
                                          int /*material*/, int vibrancy_state,
                                          double corner_radius) {
  bool ok = false;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state ||
        !laufey_common::WinSetBackdropEx(state->hwnd, backdrop, vibrancy_state))
      return;
    state->backdrop = backdrop;
    // The web view paints white by default; a transparent default lets a
    // page with a transparent background show the backdrop.
    ComPtr<ICoreWebView2Controller2> controller2;
    if (state->controller && SUCCEEDED(state->controller.As(&controller2)) &&
        controller2) {
      COREWEBVIEW2_COLOR color = {255, 255, 255, 255};
      if (backdrop != LAUFEY_BACKDROP_NONE || state->transparent)
        color = {0, 0, 0, 0};
      controller2->put_DefaultBackgroundColor(color);
    }
    laufey_common::WinSetCornerPreference(state->hwnd, corner_radius);
    ok = true;
  });
  return ok;
}

bool WebView2Backend::GetWindowNormalBounds(uint32_t window_id, int* x, int* y,
                                            int* width, int* height) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  int px = 0, py = 0, pw = 0, ph = 0;
  if (!state || !laufey_common::WinGetNormalRect(state->hwnd, window_id, &px,
                                                 &py, &pw, &ph))
    return false;
  // The frame's origin (get_position) and the client size inside it
  // (get_size), the frame being the one the window had while normal.
  SIZE frame;
  if (!WinNormalFrame(state->hwnd, &frame)) {
    RECT r = {0, 0, 0, 0};
    AdjustWindowRectExForDpi(
        &r, static_cast<DWORD>(GetWindowLongPtrW(state->hwnd, GWL_STYLE)),
        GetMenu(state->hwnd) != nullptr,
        static_cast<DWORD>(GetWindowLongPtrW(state->hwnd, GWL_EXSTYLE)),
        GetDpiForWindow(state->hwnd));
    frame = {r.right - r.left, r.bottom - r.top};
  }
  double scale = WinWindowScale(state->hwnd);
  if (x)
    *x = WinToDip(px, scale);
  if (y)
    *y = WinToDip(py, scale);
  if (width)
    *width = WinToDip((std::max)(0L, pw - frame.cx), scale);
  if (height)
    *height = WinToDip((std::max)(0L, ph - frame.cy), scale);
  return true;
}

// --- Child web views (API 58) ---

uint32_t WebView2Backend::CreateWebView(uint32_t window_id,
                                        const std::string& options_json,
                                        laufey_webview_event_fn on_event,
                                        void* user_data, int32_t* status_out) {
  laufey_common::WebViewOptions options;
  std::string error;
  int32_t status =
      laufey_common::ParseWebViewOptions(options_json, &options, &error);
  // "downloads": "app" / "permissions": "app" (API 59) are refused where the
  // engine can't hand them to the app.
  if (status == LAUFEY_WEBVIEW_OK) {
    status = laufey_common::CheckWebViewOptionsSupported(
        options, WebViewCapabilities(), &error);
  }
  if (status != LAUFEY_WEBVIEW_OK) {
    *status_out = status;
    return 0;
  }
  uint32_t id = 0;
  int32_t result = LAUFEY_WEBVIEW_NO_WINDOW;
  bool ran = RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !IsWindow(state->hwnd)) {
      result = LAUFEY_WEBVIEW_NO_WINDOW;
      return;
    }
    if (state->environment && !laufey_child_webview_win::SupportsEnvironment(
                                  state->environment.Get())) {
      result = LAUFEY_WEBVIEW_UNSUPPORTED;
      return;
    }
    id = laufey_child_webview_win::Create(window_id, state->hwnd, options,
                                          on_event, user_data, &result);
    if (!id)
      return;
    // The view's controller comes from the window's environment, so it is
    // created once the window's own web view is ready (now, or from the
    // queue); a failure after this call returns is a LOAD "failed" event
    // and CLOSED.
    const char* not_ready = nullptr;
    if (!WebViewReadyOrQueue(
            state,
            [this, window_id, id](const char* wait_error) {
              if (wait_error) {
                laufey_child_webview_win::Fail(id, wait_error);
                return;
              }
              ComPtr<ICoreWebView2Environment> env;
              ComPtr<ICoreWebView2Controller> page;
              {
                std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
                if (auto* s = GetWindow(window_id)) {
                  env = s->environment;
                  page = s->controller;
                }
              }
              if (!env || !page) {
                laufey_child_webview_win::Fail(id, kWebViewNotReady);
                return;
              }
              if (!laufey_child_webview_win::SupportsEnvironment(env.Get())) {
                laufey_child_webview_win::Fail(
                    id,
                    "this WebView2 runtime has no profiles "
                    "(ICoreWebView2Environment10)");
                return;
              }
              HRESULT hr =
                  laufey_child_webview_win::Start(id, env.Get(), page.Get());
              if (FAILED(hr)) {
                char message[96];
                snprintf(message, sizeof(message),
                         "the web view could not be created (hr=0x%08lx)",
                         static_cast<unsigned long>(hr));
                laufey_child_webview_win::Fail(id, message);
              }
            },
            &not_ready)) {
      if (not_ready) {
        // The window's web view never became ready.
        laufey_child_webview_win::Abandon(id);
        id = 0;
        result = LAUFEY_WEBVIEW_FAILED;
      }
      return;
    }
    HRESULT hr = laufey_child_webview_win::Start(id, state->environment.Get(),
                                                 state->controller.Get());
    if (FAILED(hr)) {
      laufey_child_webview_win::Abandon(id);
      id = 0;
      result = hr == E_NOINTERFACE ? LAUFEY_WEBVIEW_UNSUPPORTED
                                   : LAUFEY_WEBVIEW_FAILED;
    }
  });
  *status_out = ran ? result : LAUFEY_WEBVIEW_FAILED;
  return ran ? id : 0;
}

bool WebView2Backend::WebViewSetBounds(uint32_t webview_id, double x, double y,
                                       double width, double height) {
  bool ok = false;
  RunOnUiThreadSync([&] {
    ok = laufey_child_webview_win::SetBounds(webview_id, x, y, width, height);
  });
  return ok;
}

bool WebView2Backend::WebViewSetVisible(uint32_t webview_id, bool visible) {
  bool ok = false;
  RunOnUiThreadSync(
      [&] { ok = laufey_child_webview_win::SetVisible(webview_id, visible); });
  return ok;
}

int32_t WebView2Backend::WebViewNavigate(uint32_t webview_id,
                                         const std::string& url) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync(
      [&] { status = laufey_child_webview_win::Navigate(webview_id, url); });
  return status;
}

bool WebView2Backend::WebViewCommand(uint32_t webview_id, int32_t command) {
  bool ok = false;
  RunOnUiThreadSync(
      [&] { ok = laufey_child_webview_win::Command(webview_id, command); });
  return ok;
}

std::string WebView2Backend::WebViewState(uint32_t webview_id) {
  std::string state;
  RunOnUiThreadSync(
      [&] { state = laufey_child_webview_win::State(webview_id); });
  return state;
}

void WebView2Backend::WebViewEvaluate(uint32_t webview_id,
                                      const std::string& script,
                                      laufey_webview_eval_fn callback,
                                      void* user_data) {
  RunOnUiThread([webview_id, script, callback, user_data] {
    laufey_child_webview_win::Evaluate(webview_id, script, callback, user_data);
  });
}

void WebView2Backend::WebViewCapture(uint32_t webview_id, int32_t format,
                                     int32_t quality, double scale,
                                     laufey_webview_capture_fn callback,
                                     void* user_data) {
  RunOnUiThread([webview_id, format, quality, scale, callback, user_data] {
    laufey_child_webview_win::Capture(webview_id, format, quality, scale,
                                      callback, user_data);
  });
}

bool WebView2Backend::WebViewClose(uint32_t webview_id) {
  bool ok = false;
  RunOnUiThreadSync([&] { ok = laufey_child_webview_win::Close(webview_id); });
  return ok;
}

bool WebView2Backend::WebViewSetForwardKeys(
    uint32_t webview_id, const std::vector<std::string>& keys) {
  bool ok = false;
  RunOnUiThreadSync(
      [&] { ok = laufey_child_webview_win::SetForwardKeys(webview_id, keys); });
  return ok;
}

int32_t WebView2Backend::WebViewDownloadControl(uint32_t webview_id,
                                                uint32_t download_id,
                                                int32_t action,
                                                const std::string& path) {
  // SAVE_AS: the save dialog of the window's own "ask" downloads, whose
  // answer comes back to the UI thread.
  laufey_child_webview_win::SaveDialogShow show =
      [this](uint32_t window_id, const laufey_file_dialog_options_t* options,
             laufey_file_dialog_result_fn callback, void* user_data) {
        return ShowFileDialog(window_id, options, callback, user_data);
      };
  laufey_child_webview_win::UiPost post = [this](std::function<void()> task) {
    RunOnUiThread(std::move(task));
  };
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::DownloadControl(
        webview_id, download_id, action, path, show, post);
  });
  return status;
}

int32_t WebView2Backend::WebViewPermissionRespond(uint32_t webview_id,
                                                  uint32_t request_id,
                                                  bool allow) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::PermissionRespond(webview_id, request_id,
                                                         allow);
  });
  return status;
}

void WebView2Backend::WebViewClearData(
    const laufey_common::WebViewClearRequest& request,
    laufey_webview_clear_data_fn done, void* user_data) {
  RunOnUiThread([this, request, done, user_data] {
    // A partition with no live view is opened from any window's
    // environment (they share one user data folder).
    ComPtr<ICoreWebView2Environment> env;
    {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      for (auto& [wid, state] : windows_) {
        if (state.environment) {
          env = state.environment;
          break;
        }
      }
    }
    laufey_child_webview_win::ClearData(request, env.Get(), done, user_data);
  });
}

bool WebView2Backend::WebViewRestack(
    uint32_t /*window_id*/, const std::vector<uint32_t>& bottom_to_top) {
  bool ok = false;
  RunOnUiThreadSync(
      [&] { ok = laufey_child_webview_win::Restack(bottom_to_top); });
  return ok;
}

int32_t WebView2Backend::WebViewOpenDevTools(uint32_t webview_id) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync(
      [&] { status = laufey_child_webview_win::OpenDevTools(webview_id); });
  return status;
}

bool WebView2Backend::WebViewPrint(uint32_t webview_id) {
  bool ok = false;
  RunOnUiThreadSync([&] { ok = laufey_child_webview_win::Print(webview_id); });
  return ok;
}

int32_t WebView2Backend::WebViewLoadFile(uint32_t webview_id,
                                         const std::string& file_url,
                                         const std::string& read_access_url) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::LoadFile(webview_id, file_url,
                                                read_access_url);
  });
  return status;
}

int32_t WebView2Backend::WebViewGetSecurityInfo(uint32_t webview_id,
                                                laufey_webview_eval_fn callback,
                                                void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::GetSecurityInfo(webview_id, callback,
                                                       user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewCertErrorRespond(uint32_t webview_id,
                                                 uint64_t request_id,
                                                 bool allow) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::CertErrorRespond(webview_id, request_id,
                                                        allow);
  });
  return status;
}

int32_t WebView2Backend::WebViewTerminateProcess(uint32_t webview_id) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync(
      [&] { status = laufey_child_webview_win::TerminateProcess(webview_id); });
  return status;
}

int32_t WebView2Backend::WebViewGetProcessInfo(uint32_t webview_id,
                                               laufey_webview_eval_fn callback,
                                               void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::GetProcessInfo(webview_id, callback,
                                                      user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewSetPrivacyPolicy(
    const std::string& partition,
    const laufey_common::WebViewPrivacyPolicy& policy,
    laufey_webview_eval_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_FAILED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::SetPrivacyPolicy(partition, policy,
                                                        callback, user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewSetInspectable(uint32_t webview_id,
                                               bool inspectable) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::SetInspectable(webview_id, inspectable);
  });
  return status;
}

int32_t WebView2Backend::WebViewIsInspectable(uint32_t webview_id) {
  int32_t res = -1;
  RunOnUiThreadSync(
      [&] { res = laufey_child_webview_win::IsInspectable(webview_id); });
  return res;
}

int32_t WebView2Backend::WebViewPrintToPdf(
    uint32_t webview_id, const laufey_common::WebViewPdfOptions& opts,
    laufey_webview_capture_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::PrintToPdf(webview_id, opts, callback,
                                                  user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewSetMuted(uint32_t webview_id, bool muted) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync(
      [&] { status = laufey_child_webview_win::SetMuted(webview_id, muted); });
  return status;
}

int32_t WebView2Backend::WebViewIsMuted(uint32_t webview_id) {
  int32_t res = -1;
  RunOnUiThreadSync(
      [&] { res = laufey_child_webview_win::IsMuted(webview_id); });
  return res;
}

int32_t WebView2Backend::WebViewTogglePip(uint32_t webview_id,
                                          laufey_webview_eval_fn callback,
                                          void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status =
        laufey_child_webview_win::TogglePip(webview_id, callback, user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewGetMediaState(uint32_t webview_id,
                                              laufey_webview_eval_fn callback,
                                              void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::GetMediaState(webview_id, callback,
                                                     user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewCdpSend(uint32_t webview_id,
                                        const std::string& method,
                                        const std::string& params_json,
                                        laufey_webview_eval_fn callback,
                                        void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::CdpSend(webview_id, method, params_json,
                                               callback, user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewCdpSubscribe(uint32_t webview_id,
                                             const std::string& event_name) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::CdpSubscribe(webview_id, event_name);
  });
  return status;
}

int32_t WebView2Backend::WebViewCdpUnsubscribe(uint32_t webview_id,
                                               const std::string& event_name) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::CdpUnsubscribe(webview_id, event_name);
  });
  return status;
}

int32_t WebView2Backend::WebViewExtensionLoad(const std::string& partition,
                                              const std::string& path,
                                              laufey_webview_eval_fn callback,
                                              void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::ExtensionLoad(partition, path, callback,
                                                     user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewExtensionList(const std::string& partition,
                                              laufey_webview_eval_fn callback,
                                              void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  RunOnUiThreadSync([&] {
    status =
        laufey_child_webview_win::ExtensionList(partition, callback, user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewExtensionSetEnabled(
    const std::string& partition, const std::string& extension_id, bool enabled,
    laufey_webview_eval_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::ExtensionSetEnabled(
        partition, extension_id, enabled, callback, user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewExtensionRemove(const std::string& partition,
                                                const std::string& extension_id,
                                                laufey_webview_eval_fn callback,
                                                void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::ExtensionRemove(partition, extension_id,
                                                       callback, user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewSetSuspended(uint32_t webview_id,
                                             bool suspended,
                                             laufey_webview_eval_fn callback,
                                             void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::SetSuspended(webview_id, suspended,
                                                    callback, user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewIsSuspended(uint32_t webview_id) {
  int32_t res = -1;
  RunOnUiThreadSync(
      [&] { res = laufey_child_webview_win::IsSuspended(webview_id); });
  return res;
}

int32_t WebView2Backend::WebViewCaptureEx(
    uint32_t webview_id, const laufey_common::WebViewCaptureOptions& opts,
    laufey_webview_capture_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::CaptureEx(webview_id, opts, callback,
                                                 user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewListCookies(const std::string& partition,
                                            const std::string& domain,
                                            laufey_webview_eval_fn callback,
                                            void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::ListCookies(partition, domain, callback,
                                                   user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewDeleteCookie(
    const std::string& partition,
    const laufey_common::WebViewDeleteCookieRequest& req,
    laufey_webview_eval_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::DeleteCookie(partition, req, callback,
                                                    user_data);
  });
  return status;
}

int32_t WebView2Backend::WebViewSetNowPlaying(
    uint32_t webview_id, const laufey_common::WebViewNowPlayingFields& meta) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  RunOnUiThreadSync([&] {
    status = laufey_child_webview_win::SetNowPlaying(webview_id, meta);
  });
  return status;
}

void WebView2Backend::Share(uint32_t window_id,
                            const laufey_common::ShareRequest& request,
                            laufey_share_fn callback, void* user_data) {
  RunOnUiThread([this, window_id, request, callback, user_data] {
    HWND hwnd = nullptr;
    if (window_id != 0) {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        hwnd = state->hwnd;
      if (!hwnd) {
        laufey_common::ShareReport(
            callback, user_data, LAUFEY_SHARE_FAILED,
            "window " + std::to_string(window_id) + " not found");
        return;
      }
    }
    laufey_common::ShareShowWin(hwnd, request, callback, user_data);
  });
}

void WebView2Backend::PasskeyRequest(uint32_t window_id, uint32_t kind,
                                     const char* options_json,
                                     laufey_passkey_result_fn callback,
                                     void* user_data) {
  // Any thread. Refusals (no webauthn.dll, invalid options, busy) answer
  // here, synchronously; a started ceremony resolves its window on the UI
  // thread and then runs on its own worker thread (PasskeyStartWin).
  if (laufey_common::PasskeyCapabilitiesWin() == 0) {
    laufey_common::PasskeyReportNotSupported(callback, user_data);
    return;
  }
  std::shared_ptr<laufey_common::PasskeyCeremony> ceremony =
      laufey_common::PasskeyBegin(kind, options_json, callback, user_data);
  if (!ceremony)
    return;
  RunOnUiThread([this, window_id, ceremony] {
    HWND hwnd = nullptr;
    bool found = window_id == 0;
    if (window_id != 0) {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id)) {
        hwnd = state->hwnd;
        found = hwnd != nullptr;
      }
    }
    if (!found) {
      ceremony->Finish(laufey_common::PasskeyErrorEnvelope(
          laufey_common::kPasskeyUnknown,
          "window " + std::to_string(window_id) + " not found"));
      return;
    }
    // nullptr: the foreground window when it is ours, else our first visible
    // window (see PasskeyStartWin).
    laufey_common::PasskeyStartWin(ceremony, hwnd);
  });
}

bool WebView2Backend::PostUiTask(void (*task)(void*), void* data) {
  // Deliverable from construction on: the message-only dispatcher window
  // exists by then, so this works even before the first real window is
  // created (the old "post to the first window" path silently dropped the
  // task then). Fails once the window is gone or the queue is full.
  auto* td = new UiTaskData{task, data};
  if (!PostMessageW(dispatcher_hwnd_, WM_UI_TASK, 0,
                    reinterpret_cast<LPARAM>(td))) {
    delete td;
    return false;
  }
  return true;
}

void WebView2Backend::InvokeJsCallback(uint32_t window_id, uint64_t callback_id,
                                       laufey::ValuePtr args) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, callback_id, args] {
      InvokeJsCallback(window_id, callback_id, args);
    });
    return;
  }
  std::string argsJson = json::Serialize(args);
  std::wstring wscript =
      Utf8ToWide(BuildInvokeCallbackScript(callback_id, argsJson));
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  if (window_id == 0) {
    for (auto& [wid, state] : windows_) {
      if (state.webview_ready && state.webview) {
        state.webview->ExecuteScript(wscript.c_str(), nullptr);
      }
    }
  } else {
    auto* state = GetWindow(window_id);
    if (state && state->webview_ready && state->webview) {
      state->webview->ExecuteScript(wscript.c_str(), nullptr);
    }
  }
}

void WebView2Backend::ReleaseJsCallback(uint32_t window_id,
                                        uint64_t callback_id) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, callback_id] {
      ReleaseJsCallback(window_id, callback_id);
    });
    return;
  }
  std::wstring wscript = Utf8ToWide(BuildReleaseCallbackScript(callback_id));
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  if (window_id == 0) {
    for (auto& [wid, state] : windows_) {
      if (state.webview_ready && state.webview) {
        state.webview->ExecuteScript(wscript.c_str(), nullptr);
      }
    }
  } else {
    auto* state = GetWindow(window_id);
    if (state && state->webview_ready && state->webview) {
      state->webview->ExecuteScript(wscript.c_str(), nullptr);
    }
  }
}

void WebView2Backend::RespondToJsCall(uint32_t window_id, uint64_t call_id,
                                      laufey::ValuePtr result,
                                      laufey::ValuePtr error) {
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, call_id, result, error] {
      RespondToJsCall(window_id, call_id, result, error);
    });
    return;
  }
  std::string resultJson = json::Serialize(result);
  std::string errorJson = error ? json::Serialize(error) : "null";
  std::wstring wscript = Utf8ToWide(BuildRespondScript(
      call_id, resultJson, errorJson, static_cast<bool>(error)));
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state && state->webview_ready && state->webview) {
    state->webview->ExecuteScript(wscript.c_str(), nullptr);
  }
}

void WebView2Backend::Run() {
  MSG msg;
  while (GetMessage(&msg, nullptr, 0, 0)) {
    // App menu accelerators while a host window (not the page) has the
    // focus; the page's keys arrive through AcceleratorKeyPressed.
    if (win32_menu::TranslateWindowAccelerator(&msg))
      continue;
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }
}

void WebView2Backend::HandleJsMessage(uint32_t window_id,
                                      const std::wstring& json,
                                      const std::string& origin) {
  std::string jsonStr = WideToUtf8(json);
  laufey::ValuePtr msg = json::ParseJson(jsonStr);
  if (!msg || !msg->IsDict())
    return;

  const auto& dict = msg->GetDict();

  auto callIdIt = dict.find("callId");
  auto methodIt = dict.find("method");
  auto argsIt = dict.find("args");

  if (callIdIt == dict.end() || methodIt == dict.end())
    return;

  // The page's own number for the call, echoed back with the answer. A
  // number the bridge script can't have made (negative, fractional, past
  // 2^53) is not a call.
  uint64_t call_id = 0;
  if (callIdIt->second->IsInt() && callIdIt->second->GetInt() >= 0) {
    call_id = static_cast<uint64_t>(callIdIt->second->GetInt());
  } else if (callIdIt->second->IsDouble()) {
    double d = callIdIt->second->GetDouble();
    if (!(d >= 0 && d <= 9007199254740992.0) ||
        d != static_cast<double>(static_cast<uint64_t>(d)))
      return;
    call_id = static_cast<uint64_t>(d);
  } else {
    return;
  }

  std::string method =
      methodIt->second->IsString() ? methodIt->second->GetString() : "";
  laufey::ValuePtr args =
      (argsIt != dict.end()) ? argsIt->second : laufey::Value::List();

  RuntimeLoader::GetInstance()->OnJsCall(window_id, call_id, method, args,
                                         origin);
}

// ============================================================================
// Application Menu
// ============================================================================

void WebView2Backend::SetApplicationMenu(uint32_t window_id,
                                         laufey_value_t* menu_template,
                                         const laufey_backend_api_t* api,
                                         laufey_menu_click_fn on_click,
                                         void* on_click_data) {
  if (!menu_template)
    return;
  // Parsed here: `menu_template` is caller-owned and only guaranteed to
  // outlive this call. SetMenu/DrawMenuBar message the window's owning (UI)
  // thread synchronously (deadlock if called here while holding
  // windows_mutex_ — see the window-state mutators above).
  auto entries = std::make_shared<std::vector<laufey_common::MenuEntry>>(
      laufey_common::ParseMenuTemplate(menu_template, api, false));
  RunOnUiThreadSync([&] {
    HWND hwnd = nullptr;
    {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state) {
        hwnd = state->hwnd;
        state->app_menu = entries;
      }
    }
    if (hwnd) {
      win32_menu::SetApplicationMenu(hwnd, *entries, on_click, on_click_data,
                                     window_id);
    }
  });
}

namespace {

// What menu_snapshot reports of an app menu item beyond the HMENU: the
// template's id, or the role it was built from.
struct MenuItemTag {
  std::string id;
  std::string role;
};

// The command ids win32_menu::BuildMenuFromEntries gave `entries`' items, in
// the order it allocates them (depth first; a role it doesn't know adds no
// item), checked against the window's command table: `*consistent` turns
// false when they don't line up (the ids and roles are then left out).
void TagMenuCommands(const std::vector<laufey_common::MenuEntry>& entries,
                     const std::map<UINT, std::string>& commands, UINT* next,
                     std::map<UINT, MenuItemTag>* tags, bool* consistent) {
  using laufey_common::MenuEntry;
  for (const MenuEntry& e : entries) {
    switch (e.kind) {
      case MenuEntry::Kind::kSeparator:
        break;
      case MenuEntry::Kind::kSubmenu:
        TagMenuCommands(e.children, commands, next, tags, consistent);
        break;
      case MenuEntry::Kind::kRole: {
        auto it = commands.find(*next);
        if (it != commands.end() && it->second == e.role) {
          (*tags)[*next] = MenuItemTag{std::string(), e.role};
          ++*next;
        }
        break;
      }
      case MenuEntry::Kind::kItem: {
        auto it = commands.find(*next);
        if (it == commands.end() || it->second != e.ClickKey())
          *consistent = false;
        // Only a template id: an item without one clicks as its label.
        (*tags)[*next] = MenuItemTag{e.id, std::string()};
        ++*next;
        break;
      }
    }
  }
}

// A menu item's text as menu_snapshot's label: the "&" mnemonic marks
// removed ("&&" is a literal "&").
std::string StripMnemonics(const std::wstring& text) {
  std::wstring out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == L'&') {
      if (i + 1 < text.size() && text[i + 1] == L'&') {
        out.push_back(L'&');
        ++i;
      }
      continue;
    }
    out.push_back(text[i]);
  }
  return WideToUtf8(out);
}

// Reads `menu` (a menu bar or popup) as it is now. UI thread.
void ReadMenu(HMENU menu, const std::map<UINT, MenuItemTag>& tags, int depth,
              std::vector<laufey_common::MenuSnapshotItem>* out) {
  using laufey_common::MenuSnapshotItem;
  int count = GetMenuItemCount(menu);
  if (count <= 0 || depth > 16)
    return;
  for (int i = 0; i < count; ++i) {
    MENUITEMINFOW mii = {};
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU | MIIM_STRING;
    if (!GetMenuItemInfoW(menu, static_cast<UINT>(i), TRUE, &mii))
      continue;
    UINT type = mii.fType;
    UINT state = mii.fState;
    UINT command = mii.wID;
    HMENU submenu = mii.hSubMenu;
    MenuSnapshotItem item;
    if (type & MFT_SEPARATOR) {
      item.type = MenuSnapshotItem::Type::kSeparator;
      out->push_back(std::move(item));
      continue;
    }
    std::wstring text;
    if (mii.cch > 0) {
      std::vector<wchar_t> buf(mii.cch + 1, L'\0');
      MENUITEMINFOW str = {};
      str.cbSize = sizeof(str);
      str.fMask = MIIM_STRING;
      str.dwTypeData = buf.data();
      str.cch = static_cast<UINT>(buf.size());
      if (GetMenuItemInfoW(menu, static_cast<UINT>(i), TRUE, &str))
        text.assign(buf.data(), str.cch);
    }
    // The builder appends "\t<accelerator>" (AcceleratorDisplayText, which
    // writes the Windows key "Win+" where the canonical form has "Super+").
    size_t tab = text.find(L'\t');
    if (tab != std::wstring::npos) {
      std::string accel = WideToUtf8(text.substr(tab + 1));
      size_t win = accel.find("Win+");
      if (win != std::string::npos)
        accel.replace(win, 4, "Super+");
      item.accelerator = accel;
      text.resize(tab);
    }
    item.label = StripMnemonics(text);
    item.enabled = (state & (MFS_DISABLED | MFS_GRAYED)) == 0;
    item.checked = (state & MFS_CHECKED) != 0;
    if (submenu) {
      item.type = MenuSnapshotItem::Type::kSubmenu;
      ReadMenu(submenu, tags, depth + 1, &item.children);
    } else {
      auto it = tags.find(command);
      if (it != tags.end()) {
        item.id = it->second.id;
        item.role = it->second.role;
      }
    }
    out->push_back(std::move(item));
  }
}

}  // namespace

std::string WebView2Backend::MenuSnapshot(int32_t kind, uint32_t id) {
  if (kind != LAUFEY_MENU_KIND_APPLICATION)
    return std::string();
  std::string json;
  RunOnUiThreadSync([&] {
    HWND hwnd = nullptr;
    std::shared_ptr<const std::vector<laufey_common::MenuEntry>> entries;
    {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* state = GetWindow(id);
      if (state) {
        hwnd = state->hwnd;
        entries = state->app_menu;
      }
    }
    HMENU menu = hwnd && IsWindow(hwnd) ? GetMenu(hwnd) : nullptr;
    if (!menu)
      return;
    std::map<UINT, std::string> commands;
    {
      std::lock_guard<std::recursive_mutex> lock(win32_menu::MenuStatesMutex());
      auto it = win32_menu::GetMenuStates().find(hwnd);
      if (it != win32_menu::GetMenuStates().end())
        commands = it->second.command_to_id;
    }
    std::map<UINT, MenuItemTag> tags;
    if (entries) {
      UINT next = win32_menu::MenuState().next_command_id;
      bool consistent = true;
      TagMenuCommands(*entries, commands, &next, &tags, &consistent);
      if (!consistent)
        tags.clear();
    }
    std::vector<laufey_common::MenuSnapshotItem> items;
    ReadMenu(menu, tags, 0, &items);
    json = laufey_common::MenuSnapshotJson(items);
  });
  return json;
}

// ============================================================================
// Context Menu
// ============================================================================

void WebView2Backend::ShowContextMenu(uint32_t window_id, int x, int y,
                                      laufey_value_t* menu_template,
                                      const laufey_backend_api_t* api,
                                      laufey_menu_click_fn on_click,
                                      void* on_click_data) {
  if (!menu_template)
    return;
  ShowContextMenuEx(window_id, x, y, menu_template, api, on_click,
                    on_click_data, nullptr, nullptr);
}

void WebView2Backend::ShowContextMenuEx(uint32_t window_id, int x, int y,
                                        laufey_value_t* menu_template,
                                        const laufey_backend_api_t* api,
                                        laufey_menu_click_fn on_click,
                                        void* on_click_data,
                                        laufey_menu_closed_fn on_closed,
                                        void* on_closed_data) {
  // Parsed here (the template is the caller's only for this call), shown on
  // the UI thread: TrackPopupMenu runs a modal loop there until the menu
  // closes, which this call doesn't wait for.
  auto entries = std::make_shared<std::vector<laufey_common::MenuEntry>>(
      laufey_common::ParseMenuTemplate(menu_template, api, false));
  RunOnUiThread([this, window_id, x, y, entries, on_click, on_click_data,
                 on_closed, on_closed_data] {
    HWND hwnd = nullptr;
    {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state)
        hwnd = state->hwnd;
    }
    // (x, y) is in window (client) DIP; the menu takes client pixels.
    double scale = hwnd ? WinWindowScale(hwnd) : 1.0;
    win32_menu::ShowContextMenu(hwnd, WinToPx(x, scale), WinToPx(y, scale),
                                *entries, on_click, on_click_data, window_id,
                                on_closed, on_closed_data);
  });
}

bool WebView2Backend::TestTriggerMenuAccelerator(uint32_t window_id,
                                                 const char* accelerator) {
  bool fired = false;
  RunOnUiThreadSync([&] {
    HWND hwnd = nullptr;
    {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state)
        hwnd = state->hwnd;
    }
    fired = win32_menu::TestTriggerAccelerator(hwnd, accelerator);
  });
  return fired;
}

// ============================================================================
// DevTools
// ============================================================================

namespace {

// Whether `hwnd`, a top-level window of the browser process, is a DevTools
// window: Chromium's frame class, no owner, and a caption (or the "DevTools"
// title). Told apart this way, not by the title alone, because Chromium
// creates the window hidden and untitled, shows it, and titles it last (on a
// loaded machine seconds later): a window found by its title was found late,
// and every step that waited for it raced the engine.
bool IsDevToolsFrame(HWND hwnd) {
  wchar_t cls[32] = {};
  if (!GetClassNameW(hwnd, cls, 32) || wcscmp(cls, L"Chrome_WidgetWin_1") != 0)
    return false;
  if (::GetWindow(hwnd, GW_OWNER))
    return false;  // a popup of a page (a select list, an autofill box)
  LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  if ((style & WS_CAPTION) == WS_CAPTION)
    return true;
  wchar_t title[16] = {};
  int n = GetWindowTextW(hwnd, title, 16);
  return n >= 8 && wcsncmp(title, L"DevTools", 8) == 0;
}

// The DevTools windows of browser process `pid`, shown or not (a window
// that is still being set up, or closing, is hidden).
std::vector<HWND> DevToolsWindowsOf(DWORD pid) {
  struct Scan {
    DWORD pid;
    std::vector<HWND> found;
  } scan{pid, {}};
  if (!pid)
    return scan.found;
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* sc = reinterpret_cast<Scan*>(lp);
        DWORD owner = 0;
        GetWindowThreadProcessId(hwnd, &owner);
        if (owner == sc->pid && IsDevToolsFrame(hwnd))
          sc->found.push_back(hwnd);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&scan));
  return scan.found;
}

// Whether `hwnd` still exists as a DevTools window of `pid`, shown or not.
bool IsDevToolsWindowOf(HWND hwnd, DWORD pid) {
  if (!hwnd || !IsWindow(hwnd))
    return false;
  DWORD owner = 0;
  GetWindowThreadProcessId(hwnd, &owner);
  return owner == pid && IsDevToolsFrame(hwnd);
}

uintptr_t HandleOf(HWND hwnd) {
  return reinterpret_cast<uintptr_t>(hwnd);
}

HWND HwndOf(uintptr_t handle) {
  return reinterpret_cast<HWND>(handle);
}

// The DevTools windows of `pid` with whether each is shown, for the baseline
// and new-window rules of laufey_devtools_windows.h.
std::vector<laufey_common::DevToolsWindowSeen> SeenDevToolsWindowsOf(
    DWORD pid) {
  std::vector<laufey_common::DevToolsWindowSeen> seen;
  for (HWND h : DevToolsWindowsOf(pid))
    seen.push_back({HandleOf(h), IsWindowVisible(h) != FALSE});
  return seen;
}

// The browser process's top-level windows (visibility and title), for the
// log line of a DevTools window that is slow to show.
std::string DescribeTopLevelWindowsOf(DWORD pid) {
  struct Scan {
    DWORD pid;
    std::string out;
    int n = 0;
  } scan{pid, {}, 0};
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* sc = reinterpret_cast<Scan*>(lp);
        DWORD owner = 0;
        GetWindowThreadProcessId(hwnd, &owner);
        if (owner != sc->pid)
          return TRUE;
        wchar_t title[64] = {};
        GetWindowTextW(hwnd, title, 64);
        if (sc->n++)
          sc->out += ", ";
        sc->out += IsWindowVisible(hwnd) ? "visible \"" : "hidden \"";
        sc->out += laufey_common::WideToUtf8(title);
        sc->out += "\"";
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&scan));
  return scan.n ? scan.out : "none";
}

// LAUFEY_TRACE_DEVTOOLS=1: one stderr line per DevTools step with the
// view's tracking state and every top-level window of its browser process
// (handle, class, title, owner, visibility), for diagnosing which window an
// open / close found. Off by default: nothing is enumerated then.
bool TraceDevToolsEnabled() {
  static const bool enabled = [] {
    const char* v = std::getenv("LAUFEY_TRACE_DEVTOOLS");
    return v && std::string(v) == "1";
  }();
  return enabled;
}

std::string HwndText(HWND hwnd) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%p", static_cast<void*>(hwnd));
  return buf;
}

void TraceDevTools(const char* step, uint32_t window_id, DWORD pid,
                   const std::string& state) {
  if (!TraceDevToolsEnabled())
    return;
  struct Scan {
    DWORD pid;
    std::string out;
  } scan{pid, {}};
  if (pid) {
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
          auto* sc = reinterpret_cast<Scan*>(lp);
          DWORD owner_pid = 0;
          GetWindowThreadProcessId(hwnd, &owner_pid);
          if (owner_pid != sc->pid)
            return TRUE;
          wchar_t title[64] = {};
          wchar_t cls[64] = {};
          GetWindowTextW(hwnd, title, 64);
          GetClassNameW(hwnd, cls, 64);
          sc->out += " [" + HwndText(hwnd) + " class=\"" +
                     laufey_common::WideToUtf8(cls) + "\" title=\"" +
                     laufey_common::WideToUtf8(title) +
                     "\" owner=" + HwndText(::GetWindow(hwnd, GW_OWNER)) +
                     (IsDevToolsFrame(hwnd) ? " devtools" : "") +
                     (IsWindowVisible(hwnd) ? " visible]" : " hidden]");
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&scan));
  }
  std::cerr << "laufey: devtools-trace t=" << GetTickCount64() << " window "
            << window_id << " " << step << " pid=" << pid << " " << state
            << " windows:" << (scan.out.empty() ? " none" : scan.out)
            << std::endl;
}

std::string DevToolsStateText(const WinWindowState* st) {
  if (!st)
    return "(no window)";
  std::string before;
  for (const auto& w : st->devtools_before)
    before += (before.empty() ? "" : ",") + HwndText(HwndOf(w.handle)) +
              (w.visible ? ":v" : ":h");
  return "hwnd=" + HwndText(st->devtools_hwnd) +
         " awaiting=" + (st->devtools_awaiting ? "1" : "0") +
         " opening=" + std::to_string(st->devtools_opening) +
         " close_pending=" + (st->devtools_close_pending ? "1" : "0") +
         " closing=" + HwndText(st->devtools_closing) + " before={" + before +
         "}";
}

}  // namespace

void WebView2Backend::OpenDevTools(uint32_t window_id) {
  if (!laufey_common::LaunchInspectable())
    return;
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { OpenDevTools(window_id); });
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state)
    return;
  // Asked for before the web view is ready: opened once it is.
  const char* not_ready = nullptr;
  if (!WebViewReadyOrQueue(
          state,
          [this, window_id](const char* error) {
            if (!error)
              OpenDevTools(window_id);
          },
          &not_ready))
    return;
  DWORD pid = static_cast<DWORD>(state->browser_pid);
  // The view's previous DevTools window is still closing (a WM_CLOSE posted,
  // the window not destroyed yet). What the engine does with an open then
  // depends on how far that close has got: a new window once it is under
  // way, the old one back if it was dropped (runners showed both, the
  // old one still visible either way), so the window the open brings up
  // can't be told apart. The open waits until the old window is destroyed
  // (the close watcher starts it then), or adopts the old one if it never
  // goes (CloseDevToolsWindow).
  if (HWND closing = state->devtools_closing;
      closing && IsDevToolsWindowOf(closing, pid)) {
    state->devtools_open_after_close = true;
    TraceDevTools("open: waits for the closing window to go", window_id, pid,
                  DevToolsStateText(state));
    return;
  }
  state->devtools_open_after_close = false;
  // Another view of this browser process is still finding its DevTools
  // window: this open waits its turn (ReleaseDevToolsOpen starts it).
  auto in_flight = devtools_open_owner_.find(pid);
  if (in_flight != devtools_open_owner_.end() &&
      in_flight->second != window_id && GetWindow(in_flight->second)) {
    auto& queue = devtools_open_queue_[pid];
    if (std::find(queue.begin(), queue.end(), window_id) == queue.end())
      queue.push_back(window_id);
    state->devtools_queued = true;
    TraceDevTools("open: queued behind another view's open", window_id, pid,
                  "in_flight=" + std::to_string(in_flight->second) + " " +
                      DevToolsStateText(state));
    return;
  }
  devtools_open_owner_[pid] = window_id;
  state->devtools_queued = false;
  // The baseline (laufey_devtools_windows.h): the process's DevTools
  // windows now, less this view's open one where shown (the engine brings
  // that one to the front). No window of the view is closing here (the open
  // waited above). A repeated open while the first one's window hasn't shown
  // keeps the first one's baseline, less the view's open one if shown.
  std::vector<uintptr_t> own = {HandleOf(state->devtools_hwnd), 0};
  if (!state->devtools_awaiting) {
    state->devtools_before =
        laufey_common::DevToolsOpenBaseline(SeenDevToolsWindowsOf(pid), own);
    state->devtools_awaiting = true;
  } else {
    std::vector<laufey_common::DevToolsWindowSeen> kept;
    for (const auto& w : state->devtools_before) {
      bool is_own = w.handle && (w.handle == own[0] || w.handle == own[1]);
      if (!(is_own && IsWindowVisible(HwndOf(w.handle))))
        kept.push_back(w);
    }
    state->devtools_before = kept;
  }
  state->devtools_closing = nullptr;
  std::vector<laufey_common::DevToolsWindowSeen> before =
      state->devtools_before;
  state->devtools_opening++;
  state->devtools_close_pending = false;
  state->webview->OpenDevToolsWindow();
  TraceDevTools("open: asked the engine", window_id, pid,
                DevToolsStateText(state));
  // The window appears asynchronously (or, when this view's DevTools are
  // already open, the existing one comes to the front): find it and remember
  // it, for close_devtools / is_devtools_open. Past kDevToolsFindMs the
  // thread stops, but FindDevToolsWindow still adopts the window from
  // devtools_before whenever it shows.
  std::thread([this, window_id, pid, before] {
    HWND found = nullptr;
    ULONGLONG start = GetTickCount64();
    bool reported = false;
    while (!found) {
      Sleep(50);
      {
        std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
        auto* st = GetWindow(window_id);
        // Gone, or found / closed through FindDevToolsWindow meanwhile.
        if (!st || !st->devtools_awaiting)
          break;
      }
      // Other views' windows are left out under the lock below.
      found = HwndOf(laufey_common::NewDevToolsWindow(
          SeenDevToolsWindowsOf(pid), before, {}));
      ULONGLONG elapsed = GetTickCount64() - start;
      if (!found && !reported && elapsed >= 5000) {
        reported = true;
        std::cerr << "laufey: window " << window_id
                  << "'s DevTools window has not appeared 5 s after "
                     "open_devtools; the browser process's windows: "
                  << DescribeTopLevelWindowsOf(pid) << std::endl;
      }
      if (!found && elapsed >= kDevToolsFindMs)
        break;
    }
    if (found && reported) {
      std::cerr << "laufey: window " << window_id << "'s DevTools showed "
                << (GetTickCount64() - start) << " ms after open_devtools"
                << std::endl;
    }
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* st = GetWindow(window_id);
    if (!st) {
      ReleaseDevToolsOpen(pid, window_id);
      return;
    }
    st->devtools_opening--;
    // The scan ran without the lock: the open may have been settled meanwhile
    // (its window adopted through FindDevToolsWindow, then closed by a
    // close_devtools). Adopting the scan's result then would bring back the
    // window that close just closed, so only an open still waiting adopts.
    // The same for a window the current open's baseline holds (this thread
    // may serve an earlier open, with an older baseline).
    if (found &&
        (!st->devtools_awaiting ||
         !laufey_common::IsNewDevToolsWindow(
             {HandleOf(found), IsWindowVisible(found) != FALSE},
             st->devtools_before, OtherViewsDevToolsWindows(window_id, pid)))) {
      TraceDevTools("open: finder found, open already settled", window_id, pid,
                    "found=" + HwndText(found) + " " + DevToolsStateText(st));
      found = nullptr;
    } else {
      TraceDevTools(found ? "open: finder found" : "open: finder stopped",
                    window_id, pid,
                    "found=" + HwndText(found) + " " + DevToolsStateText(st));
    }
    if (found)
      AdoptDevToolsWindow(window_id, st, found);
    else if (!st->devtools_awaiting || st->devtools_opening == 0)
      // The turn ends with the view's last finder (or a settled open), never
      // under a newer open of the same view that is still looking.
      ReleaseDevToolsOpen(pid, window_id);
  }).detach();
}

std::vector<uintptr_t> WebView2Backend::OtherViewsDevToolsWindows(
    uint32_t window_id, DWORD pid) {
  std::vector<uintptr_t> others;
  for (auto& [wid, other] : windows_) {
    if (wid == window_id || static_cast<DWORD>(other.browser_pid) != pid)
      continue;
    for (HWND h : {other.devtools_hwnd, other.devtools_closing}) {
      if (h)
        others.push_back(HandleOf(h));
    }
  }
  return others;
}

void WebView2Backend::ReleaseDevToolsOpen(DWORD pid, uint32_t window_id) {
  auto owner = devtools_open_owner_.find(pid);
  if (owner == devtools_open_owner_.end() || owner->second != window_id)
    return;
  devtools_open_owner_.erase(owner);
  StartNextDevToolsOpen(pid);
}

void WebView2Backend::StartNextDevToolsOpen(DWORD pid) {
  if (devtools_open_owner_.count(pid))
    return;  // an open is in flight; it starts the next one when it ends
  auto queued = devtools_open_queue_.find(pid);
  if (queued == devtools_open_queue_.end())
    return;
  while (!queued->second.empty()) {
    uint32_t next = queued->second.front();
    queued->second.pop_front();
    auto* st = GetWindow(next);
    if (!st || !st->devtools_queued)
      continue;
    // Always posted (never run inline from inside the caller, which holds
    // another view's DevTools state), so it runs ahead of any open asked for
    // later. The view stays marked queued until the task runs: a
    // close_devtools meanwhile clears the mark, and the task then starts the
    // next view instead of opening DevTools the caller has closed.
    struct Start {
      WebView2Backend* self;
      uint32_t window_id;
      DWORD pid;
    };
    auto* start = new Start{this, next, pid};
    if (PostUiTask(
            [](void* p) {
              auto* s = static_cast<Start*>(p);
              WebView2Backend* self = s->self;
              uint32_t id = s->window_id;
              DWORD from = s->pid;
              delete s;
              std::lock_guard<std::recursive_mutex> lock(self->windows_mutex_);
              auto* view = self->GetWindow(id);
              if (view && view->devtools_queued) {
                view->devtools_queued = false;
                self->OpenDevTools(id);
              } else {
                self->StartNextDevToolsOpen(from);
              }
            },
            start)) {
      break;
    }
    delete start;
    st->devtools_queued = false;
  }
  if (queued->second.empty())
    devtools_open_queue_.erase(queued);
}

void WebView2Backend::AdoptDevToolsWindow(uint32_t window_id,
                                          WinWindowState* state, HWND found) {
  TraceDevTools("adopt", window_id, static_cast<DWORD>(state->browser_pid),
                "found=" + HwndText(found) + " " + DevToolsStateText(state));
  state->devtools_awaiting = false;
  state->devtools_before.clear();
  ReleaseDevToolsOpen(static_cast<DWORD>(state->browser_pid), window_id);
  if (state->devtools_close_pending) {
    // Closed while still opening: close what has now opened.
    state->devtools_close_pending = false;
    state->devtools_hwnd = nullptr;
    CloseDevToolsWindow(window_id, state, found);
    return;
  }
  state->devtools_hwnd = found;
  state->devtools_seen_visible = IsWindowVisible(found) != FALSE;
}

void WebView2Backend::CloseDevToolsWindow(uint32_t window_id,
                                          WinWindowState* state, HWND hwnd) {
  // The DevTools window belongs to the browser process; closing it is what
  // its own close button does.
  PostMessageW(hwnd, WM_CLOSE, 0, 0);
  state->devtools_closing = hwnd;
  DWORD pid = static_cast<DWORD>(state->browser_pid);
  TraceDevTools("close: posted WM_CLOSE", window_id, pid,
                "target=" + HwndText(hwnd) + " " + DevToolsStateText(state));
  std::thread([this, window_id, pid, hwnd] {
    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < kDevToolsCloseWatchMs) {
      Sleep(kDevToolsCloseRetryMs);
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* st = GetWindow(window_id);
      // Gone, opened again (adopted), or closed through another call.
      if (!st || st->devtools_closing != hwnd)
        return;
      // Closed once the window is destroyed, not when it hides: Chromium
      // hides it first, and a close that reached it while it was being set
      // up is dropped (it then shows anyway). An open that waited for it
      // starts now.
      if (!IsDevToolsWindowOf(hwnd, pid)) {
        st->devtools_closing = nullptr;
        if (st->devtools_open_after_close) {
          st->devtools_open_after_close = false;
          TraceDevTools("close: window gone, starting the open that waited",
                        window_id, pid, DevToolsStateText(st));
          RunOnUiThread([this, window_id] { OpenDevTools(window_id); });
        }
        return;
      }
      if (!IsWindowVisible(hwnd))
        continue;  // hidden: closing, or not shown yet
      // Showing although it was closed: the close was dropped. Ask again.
      TraceDevTools("close: still showing, asked again", window_id, pid,
                    "target=" + HwndText(hwnd) + " " + DevToolsStateText(st));
      PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* st = GetWindow(window_id);
    if (st && st->devtools_closing == hwnd) {
      std::cerr << "laufey: window " << window_id
                << "'s DevTools window did not close "
                << kDevToolsCloseWatchMs / 1000 << " s after close_devtools"
                << std::endl;
      st->devtools_closing = nullptr;
      // An open waited for it: the window that stayed is the view's DevTools
      // (the engine brings it back for the open), so it is the open one.
      if (st->devtools_open_after_close && IsDevToolsWindowOf(hwnd, pid)) {
        st->devtools_open_after_close = false;
        st->devtools_hwnd = hwnd;
        st->devtools_seen_visible = IsWindowVisible(hwnd) != FALSE;
        TraceDevTools("close: window stayed, adopted for the open that waited",
                      window_id, pid, DevToolsStateText(st));
      }
    }
  }).detach();
}

HWND WebView2Backend::FindDevToolsWindow(uint32_t window_id) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (!state || !state->browser_pid)
    return nullptr;
  DWORD pid = static_cast<DWORD>(state->browser_pid);
  if (HWND own = state->devtools_hwnd; IsDevToolsWindowOf(own, pid)) {
    if (IsWindowVisible(own)) {
      state->devtools_seen_visible = true;
      return own;
    }
    // Not shown yet: still opening, and open as far as the view knows.
    if (!state->devtools_seen_visible)
      return own;
    // Shown, then hidden: closed (its own close button), being destroyed.
  }
  state->devtools_hwnd = nullptr;
  std::vector<HWND> all = DevToolsWindowsOf(pid);
  if (state->devtools_awaiting) {
    // The window an open_devtools brought up, however late it showed.
    if (HWND late = HwndOf(laufey_common::NewDevToolsWindow(
            SeenDevToolsWindowsOf(pid), state->devtools_before,
            OtherViewsDevToolsWindows(window_id, pid)))) {
      AdoptDevToolsWindow(window_id, state, late);
      return state->devtools_hwnd;
    }
  }
  // Opened some other way (F12, the context menu): attributable to this
  // view only when no other window shares its browser process.
  int sharing = 0;
  for (auto& [wid, other] : windows_) {
    if (other.browser_pid == state->browser_pid)
      sharing++;
  }
  if (sharing != 1)
    return nullptr;
  // A shown one, not the one this view is closing (its close may take a
  // moment).
  for (HWND h : all) {
    if (h != state->devtools_closing && IsWindowVisible(h))
      return h;
  }
  return nullptr;
}

void WebView2Backend::CloseDevTools(uint32_t window_id) {
  // After an open_devtools queued before it.
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id] { CloseDevTools(window_id); });
    return;
  }
  HWND hwnd = FindDevToolsWindow(window_id);
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  if (state && state->devtools_open_after_close) {
    // An open still waiting for the previous window to go: dropped.
    state->devtools_open_after_close = false;
  }
  if (state && state->devtools_queued) {
    // Not started yet: the open is dropped from the queue.
    state->devtools_queued = false;
    auto queued =
        devtools_open_queue_.find(static_cast<DWORD>(state->browser_pid));
    if (queued != devtools_open_queue_.end()) {
      auto& q = queued->second;
      q.erase(std::remove(q.begin(), q.end(), window_id), q.end());
    }
  }
  if (!hwnd) {
    TraceDevTools("close: no window found", window_id,
                  state ? static_cast<DWORD>(state->browser_pid) : 0,
                  DevToolsStateText(state));
    // Still opening: the window doesn't exist yet and would open after this
    // close. Close it once it has been found.
    if (state && (state->devtools_opening > 0 || state->devtools_awaiting))
      state->devtools_close_pending = true;
    return;
  }
  if (state) {
    CloseDevToolsWindow(window_id, state, hwnd);
    state->devtools_hwnd = nullptr;
    // A repeated open of DevTools already open found nothing new to wait for.
    state->devtools_awaiting = false;
    state->devtools_before.clear();
    ReleaseDevToolsOpen(static_cast<DWORD>(state->browser_pid), window_id);
  }
}

bool WebView2Backend::IsDevToolsOpen(uint32_t window_id) {
  bool open = false;
  // After the open / close calls queued before it.
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    HWND found = FindDevToolsWindow(window_id);
    open = found != nullptr && !(state && state->devtools_close_pending);
    // Traced when the answer (or the window it names) changes, not on every
    // poll of a caller waiting for it.
    static std::map<uint32_t, std::pair<bool, HWND>> last_answer;
    auto answer = std::make_pair(open, found);
    auto seen = last_answer.find(window_id);
    if (seen == last_answer.end() || seen->second != answer) {
      last_answer[window_id] = answer;
      TraceDevTools(
          open ? "is_open: yes" : "is_open: no", window_id,
          state ? static_cast<DWORD>(state->browser_pid) : 0,
          "found=" + HwndText(found) + " " + DevToolsStateText(state));
    }
  });
  return open;
}

bool WebView2Backend::IsDevToolsEnabled(uint32_t window_id) {
  if (window_id == 0)
    return laufey_common::LaunchInspectable();
  // The setting is the engine's, which a window's web view has only once it
  // is created (asynchronously; seconds on a loaded machine). Asked off the
  // UI thread while it is still being created, this waits for it (at most
  // the web view's ready timeout) instead of answering false for a web view
  // that will have it on. A web view that never comes answers false.
  if (GetCurrentThreadId() != ui_thread_id_) {
    auto ready = std::make_shared<std::promise<void>>();
    std::future<void> settled = ready->get_future();
    bool queued = false;
    RunOnUiThreadSync([&] {
      std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (!state)
        return;
      const char* not_ready = nullptr;
      if (!WebViewReadyOrQueue(
              state, [ready](const char*) { ready->set_value(); }, &not_ready))
        queued = not_ready == nullptr;
    });
    if (queued)
      settled.wait_for(
          std::chrono::milliseconds(kWebViewReadyTimeoutMs + 1000));
  }
  BOOL enabled = FALSE;
  RunOnUiThreadSync([&] {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !state->webview)
      return;
    ComPtr<ICoreWebView2Settings> settings;
    if (SUCCEEDED(state->webview->get_Settings(&settings)) && settings)
      settings->get_AreDevToolsEnabled(&enabled);
  });
  return enabled != FALSE;
}

void WebView2Backend::PrintToPdf(uint32_t window_id,
                                 laufey_pdf_result_fn callback,
                                 void* callback_data) {
  if (!callback)
    return;
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, window_id, callback, callback_data] {
      PrintToPdf(window_id, callback, callback_data);
    });
    return;
  }
  ComPtr<ICoreWebView2> webview;
  {
    std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state) {
      callback(nullptr, 0, "window not found", callback_data);
      return;
    }
    // A window whose web view is still being created (WebView2 makes its
    // environment and controller asynchronously) renders once it is ready,
    // or answers kWebViewNotReady if it never becomes ready.
    const char* not_ready = nullptr;
    if (!WebViewReadyOrQueue(
            state,
            [this, window_id, callback, callback_data](const char* error) {
              if (error)
                callback(nullptr, 0, error, callback_data);
              else
                PrintToPdf(window_id, callback, callback_data);
            },
            &not_ready)) {
      if (not_ready)
        callback(nullptr, 0, not_ready, callback_data);
      return;
    }
    webview = state->webview;
  }
  ComPtr<ICoreWebView2_16> webview16;
  if (FAILED(webview.As(&webview16)) || !webview16) {
    callback(nullptr, 0,
             "print_to_pdf requires a newer WebView2 runtime "
             "(ICoreWebView2_16)",
             callback_data);
    return;
  }
  HRESULT hr = webview16->PrintToPdfStream(
      nullptr,
      Callback<ICoreWebView2PrintToPdfStreamCompletedHandler>(
          [callback, callback_data](HRESULT errorCode,
                                    IStream* pdfStream) -> HRESULT {
            if (FAILED(errorCode) || !pdfStream) {
              callback(nullptr, 0, "failed to create PDF", callback_data);
              return S_OK;
            }
            std::vector<uint8_t> buffer;
            uint8_t chunk[65536];
            ULONG bytesRead = 0;
            for (;;) {
              HRESULT rhr = pdfStream->Read(chunk, sizeof(chunk), &bytesRead);
              if (FAILED(rhr)) {
                callback(nullptr, 0, "failed to read PDF stream",
                         callback_data);
                return S_OK;
              }
              if (bytesRead == 0)
                break;
              buffer.insert(buffer.end(), chunk, chunk + bytesRead);
            }
            callback(buffer.empty() ? nullptr : buffer.data(), buffer.size(),
                     nullptr, callback_data);
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    callback(nullptr, 0, "failed to start PDF print", callback_data);
  }
}

// ============================================================================
// Dialog
// ============================================================================

int WebView2Backend::ShowDialog(uint32_t /*window_id*/, int dialog_type,
                                const std::string& title,
                                const std::string& message,
                                const std::string& default_value,
                                char** out_input_value) {
  return laufey_common::ShowDialogWin(dialog_type, title, message,
                                      default_value, out_input_value);
}

// ============================================================================
// Dock / taskbar (Windows)
// ============================================================================

void WebView2Backend::BounceDock(int type) {
  std::lock_guard<std::recursive_mutex> lock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    if (!state.hwnd)
      continue;
    FLASHWINFO fi = {sizeof(FLASHWINFO), state.hwnd, 0, 0, 0};
    if (type == LAUFEY_DOCK_BOUNCE_CRITICAL) {
      fi.dwFlags = FLASHW_ALL | FLASHW_TIMER;
      fi.uCount = 0;
    } else {
      fi.dwFlags = FLASHW_TIMERNOFG;
      fi.uCount = 3;
    }
    FlashWindowEx(&fi);
  }
}

// Badge: the taskbar button's overlay icon (laufey_common::SetDockBadgeWin,
// applied by every window TrackTaskbarProgressWin follows), else a title
// prefix. Saved-titles map lives in laufey_common::ApplyTitlePrefixBadge.
// Win32 titles are UTF-16 natively but ApplyTitlePrefixBadge works in
// UTF-8 — we round-trip through Utf8ToWide / WideToUtf8 here.
void WebView2Backend::SetDockBadge(const char* badge_or_null) {
  std::string requested =
      (badge_or_null && *badge_or_null) ? std::string(badge_or_null) : "";
  // GetWindowTextW/SetWindowTextW send WM_GETTEXT/WM_SETTEXT to the owning
  // (UI) thread synchronously; marshal like the window-state mutators above.
  // An empty badge means "clear", so re-passing requested.c_str() is
  // lossless.
  if (GetCurrentThreadId() != ui_thread_id_) {
    RunOnUiThread([this, requested] { SetDockBadge(requested.c_str()); });
    return;
  }
  // "" when the overlay shows it: any prefix from before comes off.
  std::string badge = laufey_common::SetDockBadgeWin(requested);
  std::lock_guard<std::recursive_mutex> wlock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    if (!state.hwnd)
      continue;
    wchar_t buf[512];
    int n = GetWindowTextW(state.hwnd, buf, 512);
    std::wstring current_w(buf, n);
    // UTF-16 → UTF-8 for ApplyTitlePrefixBadge.
    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, current_w.c_str(), n,
                                       nullptr, 0, nullptr, nullptr);
    std::string current_u8(utf8_len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, current_w.c_str(), n, current_u8.data(),
                        utf8_len, nullptr, nullptr);
    std::string next_u8 =
        laufey_common::ApplyTitlePrefixBadge(wid, current_u8, badge);
    std::wstring next_w = Utf8ToWide(next_u8);
    SetWindowTextW(state.hwnd, next_w.c_str());
  }
}

// ============================================================================
// Tray / status bar (Windows)
// ============================================================================
//
// Thin trampolines over backend-common/src/tray_win.cc.

uint32_t WebView2Backend::CreateTrayIcon() {
  // A tray menu's quit role is this backend's quit (as quit() from the
  // runtime).
  laufey_common::SetTrayQuitHandlerWin([] {
    if (g_win_backend)
      g_win_backend->Quit();
  });
  uint32_t tray_id = laufey_common::CreateTrayIconWin();
  // The tray's hidden window must belong to the thread that pumps
  // messages (this backend's UI thread): created on the caller's thread --
  // the runtime's, which never pumps -- it received no clicks or menu
  // requests at all, which is what made a tray-only app (no visible window)
  // unusable (denoland/deno#36778). CEF already finalizes on its UI thread.
  RunOnUiThreadSync([tray_id] { laufey_common::FinalizeTrayIconWin(tray_id); });
  return tray_id;
}
void WebView2Backend::DestroyTrayIcon(uint32_t tray_id) {
  laufey_common::DestroyTrayIconWin(tray_id);
}
void WebView2Backend::SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                                  size_t len) {
  laufey_common::SetTrayIconWin(tray_id, png_bytes, len);
}
void WebView2Backend::SetTrayIconDark(uint32_t tray_id, const void* png_bytes,
                                      size_t len) {
  laufey_common::SetTrayIconDarkWin(tray_id, png_bytes, len);
}

bool WebView2Backend::GetTrayIconBounds(uint32_t tray_id, int* x, int* y,
                                        int* width, int* height) {
  int px = 0, py = 0, pw = 0, ph = 0;
  if (!laufey_common::GetTrayIconBoundsWin(tray_id, &px, &py, &pw, &ph))
    return false;
  WinScreenRectToDip(&px, &py, &pw, &ph);
  if (x)
    *x = px;
  if (y)
    *y = py;
  if (width)
    *width = pw;
  if (height)
    *height = ph;
  return true;
}
void WebView2Backend::SetTrayDoubleClickHandler(uint32_t tray_id,
                                                laufey_tray_click_fn handler,
                                                void* user_data) {
  laufey_common::SetTrayDoubleClickHandlerWin(tray_id, handler, user_data);
}
void WebView2Backend::SetTrayTooltip(uint32_t tray_id,
                                     const char* tooltip_or_null) {
  laufey_common::SetTrayTooltipWin(tray_id, tooltip_or_null);
}
void WebView2Backend::SetTrayMenu(uint32_t tray_id,
                                  laufey_value_t* menu_template,
                                  const laufey_backend_api_t* api,
                                  laufey_menu_click_fn on_click,
                                  void* on_click_data) {
  laufey_common::SetTrayMenuWin(tray_id, menu_template, api, on_click,
                                on_click_data);
}
void WebView2Backend::SetTrayClickHandler(uint32_t tray_id,
                                          laufey_tray_click_fn handler,
                                          void* user_data) {
  laufey_common::SetTrayClickHandlerWin(tray_id, handler, user_data);
}
// ============================================================================
// Notifications (WebView2 Windows)
// ============================================================================
//
// Thin trampolines over backend-common (laufey_notifications.h: toasts).

uint32_t WebView2Backend::ShowNotification(
    laufey_value_t* options, const laufey_backend_api_t* api,
    laufey_notification_event_fn on_event, void* user_data) {
  laufey_common::NotificationOptions opts =
      laufey_common::ParseNotificationOptions(options, api);
  return laufey_common::ShowNotification(opts, on_event, user_data);
}

void WebView2Backend::CloseNotification(uint32_t notification_id) {
  laufey_common::CloseNotification(notification_id);
}

// ============================================================================
// Factory Function
// ============================================================================

LaufeyBackend* CreateLaufeyBackend() {
  return new WebView2Backend();
}
