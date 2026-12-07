// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#include "app.h"
#include "child_webview.h"
#include "custom_schemes.h"
#include "runtime_loader.h"
#include "laufey_backend_common.h"
#include "laufey_dock_progress.h"
#include "laufey_bridge_origin.h"
#include "laufey_cef_commit_gate.h"
#include "laufey_cef_profile_lock.h"
#include "laufey_cef_window_drain.h"
#include "laufey_timing.h"
#include "laufey_cef_network_quiet.h"
#include "laufey_io.h"
#include "laufey_launch_args.h"
#include "laufey_launch_config.h"
#include "laufey_media_capture.h"
#include "laufey_will_navigate.h"
#include "laufey_menu.h"
#include "laufey_external_links.h"
#include "laufey_downloads.h"
#include "laufey_navigation_guard.h"
#include "laufey_passkey.h"
#include "laufey_scheme_registry.h"
#include "laufey_auth_session.h"
#include "laufey_single_instance.h"
#include "laufey_window.h"
#include "scheme_handler.h"
#if defined(_WIN32) || defined(__linux__)
#include "views_menu.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#include <gtk/gtk.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>

#include "include/cef_preference.h"
#include "include/cef_request_context.h"
#endif

#ifdef __APPLE__
// Defined in runtime_loader_mac.mm
struct NativeDialogResult {
  bool confirmed;
  std::string text;
};
NativeDialogResult ShowNativeJSDialog_Mac(int type, const std::string& message,
                                          const std::string& default_text);
#endif

#include "include/base/cef_callback.h"
#include "include/cef_browser.h"
#include "include/cef_command_ids.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_panel.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

std::string g_runtime_path;
std::string g_app_id;
std::queue<uint32_t> g_pending_laufey_ids;

namespace {
LaufeyHandler* g_handler = nullptr;

// Windows created hidden and not shown since, each mapped to whether it is a
// non-activating panel. UI thread only.
std::map<uint32_t, bool> g_unrevealed_hidden_windows;

#if defined(__APPLE__)
// show() of a non-activating panel (LAUFEY_WINDOW_FLAG_NO_ACTIVATE):
// Chromium's Show() makes the window key and activates the app, so the panel
// is ordered in through AppKit instead (Chromium's window class follows its
// own ordering), and the keyboard stays where it was. False for any other
// window.
bool ShowNonActivatingCefWindowMac(CefRefPtr<CefWindow> window) {
  CefWindowHandle handle = window->GetWindowHandle();
  void* nswindow = handle ? NSWindowForCefHandle(handle) : nullptr;
  if (!nswindow || !laufey_common::MacIsNonActivatingWindow(nswindow))
    return false;
  laufey_common::MacShowWithoutActivating(nswindow);
  return true;
}
#endif

// A window's first show: Chromium's show, then on macOS the launch reveal.
void RevealCefWindow(CefRefPtr<CefWindow> window, bool no_activate) {
#if defined(__APPLE__)
  if (ShowNonActivatingCefWindowMac(window))
    return;
#endif
  window->Show();
#if defined(__APPLE__)
  // Chromium's show activates the app, which macOS 14+ may decline for an
  // app started from a terminal or a background agent; the first window
  // must still come in front of the active app's, or Chromium reads it as
  // occluded and the page as hidden (no requestAnimationFrame).
  CefWindowHandle handle = window->GetWindowHandle();
  if (!no_activate && handle) {
    if (void* nswindow = NSWindowForCefHandle(handle))
      laufey_common::MacRevealWindowAtLaunch(nswindow);
  }
#else
  (void)no_activate;
#endif
}

// The app's windows: OnWindowCreated adds one, OnWindowDestroyed takes it
// back (LaufeyLiveWindowCount, LaufeyBrowserViewForId, the shutdown drain).
// UI thread only.
struct LiveCefWindow {
  CefRefPtr<CefWindow> window;
  CefRefPtr<CefBrowserView> browser_view;
};
laufey_common::LiveWindowTable<LiveCefWindow> g_live_windows;

// Asks each live window to close, with no close-requested negotiation (as
// quit() does): its Browser when it has one, else the window itself (a
// creation the loop's end overtook). With `even_closing` false a window whose
// close is under way is left to finish. Returns how many it asked.
int CloseLiveWindowsForShutdown(bool even_closing) {
  auto* loader = RuntimeLoader::GetInstance();
  int asked = 0;
  for (const auto& entry : g_live_windows.All()) {
    const LiveCefWindow& live = entry.second;
    if (!even_closing && live.window->IsClosed())
      continue;
    if (entry.first > 0) {
      loader->MarkCloseAllowed(entry.first);
      // Its child web views' browsers close too (API 58): none may outlive
      // the loop, or CefShutdown waits on it.
      laufey_cef_child_webview::CloseAllForWindow(entry.first);
    }
    CefRefPtr<CefBrowser> browser =
        live.browser_view ? live.browser_view->GetBrowser() : nullptr;
    if (browser)
      browser->GetHost()->CloseBrowser(true);
    else
      live.window->Close();
    ++asked;
  }
  return asked;
}
}  // namespace

void LaufeyShowCefWindow(CefRefPtr<CefWindow> window, uint32_t laufey_id) {
  auto it = g_unrevealed_hidden_windows.find(laufey_id);
  if (it == g_unrevealed_hidden_windows.end()) {
#if defined(__APPLE__)
    if (ShowNonActivatingCefWindowMac(window))
      return;
#endif
    window->Show();
    return;
  }
  bool no_activate = it->second;
  g_unrevealed_hidden_windows.erase(it);
  RevealCefWindow(window, no_activate);
}

int LaufeyLiveWindowCount() {
  return g_live_windows.size();
}

CefRefPtr<CefBrowserView> LaufeyBrowserViewForId(uint32_t laufey_id) {
  LiveCefWindow live;
  if (!g_live_windows.Find(laufey_id, &live))
    return nullptr;
  return live.browser_view;
}

#if defined(__APPLE__)
void LaufeyDrainClosedWindowsBeforeShutdown(const std::function<void()>& pump) {
  // No window opens from here on (Backend_CreateWindowImpl).
  laufey_common::MarkUiLoopEnding();
  laufey_common::WindowDrainHooks hooks;
  hooks.live_windows = [] { return g_live_windows.size(); };
  hooks.pump = pump;
  hooks.close_live_windows = CloseLiveWindowsForShutdown;
  laufey_common::WindowDrainResult result =
      laufey_common::DrainWindowsBeforeShutdown(hooks);
  if (result.closed_at_start > 0) {
    std::cerr << "laufey: closed " << result.closed_at_start
              << " window(s) still open when the loop ended" << std::endl;
  }
  if (result.closed_at_deadline > 0) {
    std::cerr << "laufey: " << result.closed_at_deadline
              << " window(s) still not destroyed 2 s after the loop ended; "
                 "closed them again"
              << std::endl;
  }
  if (result.left > 0) {
    std::cerr << "laufey: " << result.left
              << " window(s) still not destroyed before CefShutdown"
              << std::endl;
  }
}
#endif

// LaufeyWindowDelegate implementation

void LaufeyWindowDelegate::OnWindowCreated(CefRefPtr<CefWindow> window) {
  g_live_windows.Add(this, laufey_id_, LiveCefWindow{window, browser_view_});
  window->AddChildView(browser_view_);

  // Register native window for event routing. Non-activating panels
  // (LAUFEY_WINDOW_FLAG_NO_ACTIVATE) are reconfigured before the first Show()
  // so they float without stealing focus from the foreground app.
  bool no_activate = (flags_ & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) != 0;
  CefWindowHandle handle = window->GetWindowHandle();
  if (handle && laufey_id_ > 0) {
#if defined(__APPLE__)
    if (no_activate) {
      ConfigureNSWindowAsPanelForCefHandle(handle);
    }
    if ((flags_ & LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR) != 0) {
      ConfigureNSWindowTransparentTitlebarForCefHandle(handle);
    }
    RegisterNSWindowForCefHandle(handle, laufey_id_);
    laufey_common::MacObserveWindowStateChanges(NSWindowForCefHandle(handle),
                                                laufey_id_,
                                                CefScheduleWindowStateRecheck);
#elif defined(_WIN32)
    if (no_activate) {
      ConfigureWin32WindowAsPanel((void*)handle);
    }
    RuntimeLoader::GetInstance()->RegisterNativeHandle((void*)(uintptr_t)handle,
                                                       laufey_id_);
    // WM_SIZE is the one signal for a minimize / restore on Windows.
    laufey_common::WinSubclassForStateChanges(reinterpret_cast<void*>(handle),
                                              laufey_id_,
                                              CefScheduleWindowStateRecheck);
    // The dock progress bar on its taskbar button.
    laufey_common::TrackTaskbarProgressWin(reinterpret_cast<void*>(handle));
#elif defined(__linux__)
    if (no_activate) {
      ConfigureLinuxWindowAsPanel(handle);
    }
    RuntimeLoader::GetInstance()->RegisterNativeHandle((void*)(uintptr_t)handle,
                                                       laufey_id_);
    MonitorLinuxWindowEvents(handle);
#endif
  }

  // A window created hidden stays hidden until show() (LaufeyShowCefWindow),
  // as on the WebView backends: the embedder reveals it, typically once its
  // page has loaded, so its empty first frame is never seen. On Linux the
  // capi also creates a window the app wants shown hidden, sizes it, then
  // shows it: a Wayland window's first size is the one it maps at, and a size
  // set after it maps races the compositor's first configure.
  // A headless launch (LAUFEY_HEADLESS, an embedder's self-tests) creates
  // every window hidden, the host's first one included, and a later show()
  // never activates the app.
  const bool headless = laufey_common::LaunchHeadless();
  if ((flags_ & LAUFEY_WINDOW_FLAG_HIDDEN) == 0 && !headless) {
    RevealCefWindow(window, no_activate);
  } else if (laufey_id_ > 0) {
    g_unrevealed_hidden_windows[laufey_id_] = no_activate || headless;
  }
  InstallNativeMouseMonitor();
  if (laufey_id_ > 0)
    CefScheduleWindowStateRecheck(laufey_id_);
}

// The constraints are page (client) sizes, like set_window_size, which is
// what Chromium applies the delegate's minimum / maximum to.
CefSize LaufeyWindowDelegate::GetMinimumSize(CefRefPtr<CefView> view) {
  laufey_common::SizeConstraints c =
      laufey_common::GetSizeConstraints(laufey_id_);
  if (c.min_width == 0 && c.min_height == 0)
    return CefSize();
  return CefSize(c.min_width, c.min_height);
}

CefSize LaufeyWindowDelegate::GetMaximumSize(CefRefPtr<CefView> view) {
  laufey_common::SizeConstraints c =
      laufey_common::GetSizeConstraints(laufey_id_);
  // CefSize() (0x0) means "no maximum"; an unbounded axis next to a bounded
  // one gets a size nothing reaches.
  if (c.max_width == 0 && c.max_height == 0)
    return CefSize();
  return CefSize(c.max_width > 0 ? c.max_width : 1 << 24,
                 c.max_height > 0 ? c.max_height : 1 << 24);
}

void LaufeyWindowDelegate::OnWindowBoundsChanged(CefRefPtr<CefWindow> window,
                                                 const CefRect& new_bounds) {
  if (laufey_id_ == 0)
    return;
#if defined(__linux__)
  // Nothing else tells us of a state the window manager changed: no fullscreen
  // transition callback runs, and a new size can arrive before Chromium's
  // window state flips, so a check now alone would read the old state.
  CefScheduleWindowStateRecheck(laufey_id_);
#else
  CefRecheckWindowState(laufey_id_);
#endif
  // Its child web views follow the page's new place once the window has laid
  // it out (OnLayoutChanged too, where CEF reports the window's layout).
  CefPostTask(TID_UI, base::BindOnce(
                          [](uint32_t id) {
                            laufey_cef_child_webview::RelayoutForWindow(id);
                          },
                          laufey_id_));
}

void LaufeyWindowDelegate::OnLayoutChanged(CefRefPtr<CefView> view,
                                           const CefRect& new_bounds) {
  if (laufey_id_ > 0)
    laufey_cef_child_webview::RelayoutForWindow(laufey_id_);
}

void LaufeyWindowDelegate::OnWindowFullscreenTransition(
    CefRefPtr<CefWindow> window, bool is_completed) {
  if (laufey_id_ > 0 && is_completed)
    CefScheduleWindowStateRecheck(laufey_id_);
}

bool LaufeyWindowDelegate::IsFrameless(CefRefPtr<CefWindow> window) {
  return (flags_ & LAUFEY_WINDOW_FLAG_FRAMELESS) != 0;
}

cef_state_t LaufeyWindowDelegate::AcceptsFirstMouse(
    CefRefPtr<CefWindow> window) {
  return (flags_ & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) ? STATE_ENABLED
                                                   : STATE_DEFAULT;
}

#if defined(__linux__)
void LaufeyWindowDelegate::OnWindowActivationChanged(
    CefRefPtr<CefWindow> window, bool active) {
  if (laufey_id_ > 0) {
    RuntimeLoader::GetInstance()->DispatchFocusedEvent(laufey_id_, active);
    // A window manager iconifies / restores through activation changes too.
    CefScheduleWindowStateRecheck(laufey_id_);
  }
}

bool LaufeyWindowDelegate::GetLinuxWindowProperties(
    CefRefPtr<CefWindow> window, CefLinuxWindowProperties& properties) {
  if (g_app_id.empty()) {
    return false;
  }
  // Same id for Wayland's app_id and X11's WM_CLASS (both class and name) so
  // the window matches the installed `<g_app_id>.desktop` under either backend.
  CefString(&properties.wayland_app_id) = g_app_id;
  CefString(&properties.wm_class_class) = g_app_id;
  CefString(&properties.wm_class_name) = g_app_id;
  return true;
}
#endif

void LaufeyWindowDelegate::OnWindowClosing(CefRefPtr<CefWindow> window) {
  if (laufey_id_ > 0)
    laufey_cef_child_webview::CloseAllForWindow(laufey_id_);
}

void LaufeyWindowDelegate::OnWindowDestroyed(CefRefPtr<CefWindow> window) {
  // Normally done in OnWindowClosing; a window destroyed without closing
  // (shutdown) must not leave views behind.
  if (laufey_id_ > 0)
    laufey_cef_child_webview::CloseAllForWindow(laufey_id_);
  g_live_windows.Remove(this);
  // Unregister native window
  CefWindowHandle handle = window->GetWindowHandle();
  if (handle) {
    // A passkey sheet / dialog anchored to this window ends with it
    // (`cancelled`).
#if defined(__APPLE__)
    // By now the content view may be detached from its NSWindow: prefer the
    // NSWindow registered for this laufey window.
    void* nswindow =
        laufey_id_ > 0
            ? RuntimeLoader::GetInstance()->GetNSWindowForLaufeyId(laufey_id_)
            : nullptr;
    if (!nswindow)
      nswindow = NSWindowForCefHandle(handle);
    laufey_common::PasskeyWindowClosing(nswindow);
    // So does an auth session sheet.
    laufey_common::AuthSessionWindowClosing(nswindow);
#elif defined(_WIN32)
    laufey_common::PasskeyWindowClosing(reinterpret_cast<void*>(handle));
#else
    laufey_common::PasskeyWindowClosing(
        reinterpret_cast<const void*>(static_cast<uintptr_t>(handle)));
#endif
#ifdef __APPLE__
    laufey_common::MacUnwatchWindowState(NSWindowForCefHandle(handle));
    UnregisterNSWindowForCefHandle(handle);
#else
#if defined(_WIN32)
    laufey_common::WinUnsubclassForStateChanges(
        reinterpret_cast<void*>(handle));
#endif
    RuntimeLoader::GetInstance()->UnregisterNativeHandle(
        (void*)(uintptr_t)handle);
#endif
  }
  if (laufey_id_ > 0) {
    g_unrevealed_hidden_windows.erase(laufey_id_);
    RuntimeLoader::GetInstance()->UnregisterBrowser(laufey_id_);
    laufey_common::ForgetWindow(laufey_id_);
    // A microphone / camera request it waits on is refused.
    laufey_common::MediaCaptureRequests::Instance().ForgetWindow(laufey_id_);
    laufey_common::WillNavigateRequests::Instance().ForgetWindow(laufey_id_);
#if defined(_WIN32) || defined(__linux__)
    laufey_cef_menu::ForgetWindow(laufey_id_);
#endif
  }
  RemoveNativeMouseMonitor();
  browser_view_ = nullptr;
}

#if defined(_WIN32) || defined(__linux__)
bool LaufeyWindowDelegate::OnAccelerator(CefRefPtr<CefWindow> /*window*/,
                                         int command_id) {
  // An app menu item's accelerator (views_menu.cc).
  return laufey_id_ > 0 &&
         laufey_cef_menu::OnAccelerator(laufey_id_, command_id);
}
#endif

bool LaufeyWindowDelegate::CanClose(CefRefPtr<CefWindow> window) {
  // The close-requested negotiation lives here, not in DoClose: laufey's
  // Views-hosted browsers run the default Chrome runtime style, and CEF
  // only calls CefLifeSpanHandler::DoClose for Alloy-style browsers (see
  // include/cef_life_span_handler.h) — a DoClose-based dispatch would
  // simply never fire. CanClose runs for every close attempt on the
  // CefWindow, user- and code-initiated alike; programmatic closes
  // (close_window(), app quit) mark themselves close-allowed first so they
  // skip the negotiation instead of re-deferring forever.
  auto* loader = RuntimeLoader::GetInstance();
  if (laufey_id_ > 0 && !loader->IsCloseAllowed(laufey_id_) &&
      !loader->DispatchCloseRequestedEvent(laufey_id_)) {
    // A registered handler defers the close: the app decides later, out of
    // band, by calling close_window().
    return false;
  }
  // Child web views' browsers close before the page's (API 58); the window
  // is closed again once the last one has, without a second negotiation.
  if (laufey_id_ > 0 &&
      laufey_cef_child_webview::CloseBeforeWindow(laufey_id_, window)) {
    // The close is decided: the second attempt skips the negotiation.
    loader->MarkCloseAllowed(laufey_id_);
    return false;
  }
  CefRefPtr<CefBrowser> browser = browser_view_->GetBrowser();
  return browser ? browser->GetHost()->TryCloseBrowser() : true;
}

CefSize LaufeyWindowDelegate::GetPreferredSize(CefRefPtr<CefView> view) {
  return CefSize(800, 600);
}

LaufeyHandler::LaufeyHandler() {
  g_handler = this;
}

LaufeyHandler::~LaufeyHandler() {
  g_handler = nullptr;
}

LaufeyHandler* LaufeyHandler::GetInstance() {
  return g_handler;
}

void LaufeyHandler::OnAfterCreated(CefRefPtr<CefBrowser> browser) {
  CEF_REQUIRE_UI_THREAD();
  browser_list_.push_back(browser);

  auto* loader = RuntimeLoader::GetInstance();
  if (!g_pending_laufey_ids.empty()) {
    uint32_t laufey_id = g_pending_laufey_ids.front();
    g_pending_laufey_ids.pop();
    loader->RegisterBrowser(laufey_id, browser);
  }
#if defined(_WIN32)
  // External file drops: see LaufeyNativeDragFilePaths.
  if (auto view = CefBrowserView::GetForBrowser(browser)) {
    if (auto window = view->GetWindow())
      LaufeyHookWindowDropTarget(window->GetWindowHandle());
  }
#endif
}

bool LaufeyHandler::OnBeforePopup(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int popup_id,
    const CefString& target_url, const CefString& target_frame_name,
    CefLifeSpanHandler::WindowOpenDisposition target_disposition,
    bool user_gesture, const CefPopupFeatures& popupFeatures,
    CefWindowInfo& windowInfo, CefRefPtr<CefClient>& client,
    CefBrowserSettings& settings, CefRefPtr<CefDictionaryValue>& extra_info,
    bool* no_javascript_access) {
  CEF_REQUIRE_UI_THREAD();
  // `target="_blank"` / `window.open()` aren't seen by the page's Navigation
  // API listener. Cancel the popup and route http(s) destinations to the OS
  // browser, only when a user action started it (laufey_external_links.h);
  // return true to prevent the new browser from being created.
  std::string url = target_url.ToString();
  switch (DecideLaufeyPopup(url, user_gesture)) {
    case LaufeyPopupDecision::kOpenInBrowser:
      LaufeyOpenExternalURL(url);
      break;
    case LaufeyPopupDecision::kBlockedNoGesture:
      std::cerr << "laufey: not opening " << url
                << " in the browser: the page asked without a user gesture"
                << std::endl;
      break;
    case LaufeyPopupDecision::kIgnored:
      break;
  }
  return true;
}

// How a top-level navigation started (API 56, LAUFEY_NAVIGATION_KIND_*).
static uint32_t LaufeyNavigationKind(CefRefPtr<CefRequest> request,
                                     bool user_gesture, bool is_redirect) {
  if (is_redirect)
    return LAUFEY_NAVIGATION_KIND_REDIRECT;
  const int source = request->GetTransitionType() & TT_SOURCE_MASK;
  if (source == TT_LINK)
    return user_gesture ? LAUFEY_NAVIGATION_KIND_LINK
                        : LAUFEY_NAVIGATION_KIND_SCRIPT;
  return LAUFEY_NAVIGATION_KIND_OTHER;
}

// A navigation will-navigate (API 56) let load, started again: CEF cannot
// hold one, so OnBeforeBrowse cancelled it. Only a GET is ever held
// (WillNavigateHoldsMethod), so it is loaded again by URL. The re-issue token
// lets that load through, and only it (TT_DIRECT_LOAD_FLAG: a LoadURL /
// LoadRequest load, which a page cannot start).
static void LaufeyReissueNavigation(CefRefPtr<CefBrowser> browser,
                                    uint32_t window_id,
                                    const std::string& url) {
  CefRefPtr<CefFrame> frame = browser->GetMainFrame();
  if (!frame)
    return;
  laufey_common::WillNavigateRequests::Instance().ExpectReissue(window_id, url);
  frame->LoadURL(url);
}

bool LaufeyHandler::OnBeforeBrowse(CefRefPtr<CefBrowser> browser,
                                   CefRefPtr<CefFrame> frame,
                                   CefRefPtr<CefRequest> request,
                                   bool user_gesture, bool is_redirect) {
  CEF_REQUIRE_UI_THREAD();
  if (!frame || !frame->IsMain() || !request)
    return false;
  uint32_t window_id =
      RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
  if (window_id == 0)
    return false;
  std::string url = request->GetURL().ToString();
  // Will-navigate (API 56): the embedder sees the navigation first. CEF
  // cannot hold it, so it is cancelled and started again once decided.
  auto& will = laufey_common::WillNavigateRequests::Instance();
  const int transition = request->GetTransitionType();
  // The re-issue token is bound to the load LaufeyReissueNavigation starts:
  // LoadURL's direct-load flag, which a page's own navigation never has.
  if (will.TakeReissue(window_id, url,
                       (transition & TT_DIRECT_LOAD_FLAG) != 0 && !is_redirect))
    return false;
  bool embedder = will.TakeEmbedderNavigation(window_id, url);
  // LAUFEY_TIMING: when the browser starts a top-level navigation, so a slow
  // first load shows whether it was held before this (the guard never saw
  // it) or after (the network: proxy resolution, the server).
  if (laufey_common::TimingEnabled())
    laufey_common::Timing(std::string("before browse main ") + url +
                          (embedder ? " (embedder)" : "") +
                          (is_redirect ? " (redirect)" : ""));
  bool history = (transition & TT_FORWARD_BACK_FLAG) ||
                 (transition & TT_SOURCE_MASK) == TT_RELOAD;
  // A non-GET navigation (a form POST) is never held: started again it
  // would carry its body on the main frame's authority, whatever frame
  // really submitted it. It is not reported; the guard decides it now.
  if (!embedder && !history && will.HandlerSet() &&
      laufey_common::WillNavigateReported(url) &&
      laufey_common::WillNavigateHoldsMethod(request->GetMethod().ToString())) {
    auto start = will.Ask(
        window_id, url, frame->GetURL().ToString(),
        LaufeyNavigationKind(request, user_gesture, is_redirect),
        [browser, window_id, url](uint32_t answer) {
          CefPostTask(
              TID_UI,
              base::BindOnce(
                  [](CefRefPtr<CefBrowser> b, uint32_t wid, std::string u,
                     uint32_t d) {
                    if (d == LAUFEY_NAVIGATION_REFUSE)
                      return;
                    if (d == LAUFEY_NAVIGATION_DEFAULT) {
                      laufey_common::NavigationDecision decision =
                          laufey_common::NavigationGuard::Instance().Decide(wid,
                                                                            u);
                      if (decision !=
                          laufey_common::NavigationDecision::kAllow) {
                        laufey_common::LogGuardedNavigation(u, decision);
                        if (decision ==
                            laufey_common::NavigationDecision::kOpenInBrowser)
                          LaufeyOpenExternalURL(u);
                        return;
                      }
                    }
                    LaufeyReissueNavigation(b, wid, u);
                  },
                  browser, window_id, url, answer));
        });
    if (start == laufey_common::WillNavigateStart::kAsked)
      return true;
  }
  laufey_common::NavigationDecision decision =
      laufey_common::NavigationGuard::Instance().Decide(window_id, url);
  if (decision == laufey_common::NavigationDecision::kAllow)
    return false;
  laufey_common::LogGuardedNavigation(url, decision);
  if (decision == laufey_common::NavigationDecision::kOpenInBrowser)
    LaufeyOpenExternalURL(url);
  return true;
}

bool LaufeyHandler::DoClose(CefRefPtr<CefBrowser> browser) {
  CEF_REQUIRE_UI_THREAD();
  // No close-requested dispatch here: it lives in
  // LaufeyWindowDelegate::CanClose, because Chrome-runtime-style browsers
  // (laufey's default) never receive a DoClose call at all.
  if (browser_list_.size() == 1) {
    is_closing_ = true;
  }
  return false;
}

void LaufeyHandler::OnLoadStart(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                TransitionType transition_type) {
  const std::string url = frame->GetURL().ToString();
  int released = laufey_common::CommitGates().Committed(
      browser->GetIdentifier(), frame->IsMain(), url);
  // The main frame committed another document (CEF doesn't call this for a
  // same-document navigation): a microphone / camera request the old document
  // waits on is refused, so a late answer never reaches the new one
  // (laufey_media_capture.h); the same goes for a bridge call it made.
  if (frame->IsMain()) {
    RuntimeLoader* loader = RuntimeLoader::GetInstance();
    if (uint32_t wid = loader->GetLaufeyIdForBrowser(browser)) {
      laufey_common::MediaCaptureRequests::Instance().ForgetDocument(wid);
      loader->ForgetJsCallsOfDocument(wid);
    }
  }
  if (laufey_common::TimingEnabled())
    laufey_common::Timing(std::string("load start ") +
                          (frame->IsMain() ? "main " : "sub ") + url + " (" +
                          std::to_string(released) + " held bodies released)");
}

void LaufeyHandler::OnLoadEnd(CefRefPtr<CefBrowser> browser,
                              CefRefPtr<CefFrame> frame, int httpStatusCode) {
  (void)httpStatusCode;
  if (!frame->IsMain() || frame->GetURL().ToString() == "about:blank")
    return;
  RuntimeLoader* loader = RuntimeLoader::GetInstance();
  if (uint32_t id = loader->GetLaufeyIdForBrowser(browser))
    loader->DispatchPageLoadEvent(id);
}

void LaufeyHandler::OnBeforeClose(CefRefPtr<CefBrowser> browser) {
  // A body still held for a commit that won't come.
  laufey_common::CommitGates().ReleaseBrowser(browser->GetIdentifier());
  CEF_REQUIRE_UI_THREAD();
  file_drag_paths_.erase(browser->GetIdentifier());
  file_drag_lookup_failed_.erase(browser->GetIdentifier());

  for (auto it = browser_list_.begin(); it != browser_list_.end(); ++it) {
    if ((*it)->IsSame(browser)) {
      browser_list_.erase(it);
      break;
    }
  }
  if (browser_list_.empty()) {
    // A tray / menu-bar app keeps running with no window when it asked to
    // (set_quit_on_last_window_closed(false), or an Accessory-policy macOS
    // app, as the WebView backend); quit() ends the loop either way.
#if defined(__APPLE__)
    bool end = laufey_common::ShouldQuitAfterLastWindowMac();
#else
    bool end = laufey_common::ShouldEndLoopAfterLastWindow();
#endif
    if (end)
      LaufeyQuitMainLoop();
  }
}

#if !defined(__APPLE__)
namespace {

bool g_wait_for_renderers_before_quit = false;
// The pre-quit drain under way (LaufeyQuitMainLoop), null before.
laufey_common::PreQuitDrain* g_quit_drain = nullptr;
constexpr int64_t kQuitDrainStepMs = 10;

void ReportQuitDrain(const laufey_common::WindowDrainResult& result) {
  if (result.closed_at_start > 0) {
    std::cerr << "laufey: closed " << result.closed_at_start
              << " window(s) still open when the app quit" << std::endl;
  }
  if (result.closed_at_deadline > 0) {
    std::cerr << "laufey: " << result.closed_at_deadline
              << " window(s) still not destroyed 2 s after the app quit; "
                 "closed them again"
              << std::endl;
  }
  if (result.left > 0) {
    std::cerr << "laufey: " << result.left
              << " window(s) still not destroyed when the loop ended"
              << std::endl;
  }
  if (result.renderers_left > 0) {
    std::cerr << "laufey: " << result.renderers_left
              << " renderer process(es) still running 2 s after the windows "
                 "closed; localStorage written just before may be lost"
              << std::endl;
  }
}

// One step of the pre-quit drain, then the next 10 ms later, while the loop
// runs CEF's work in between; the loop ends once the drain is done.
void StepQuitDrain() {
  if (!g_quit_drain->Step(std::chrono::steady_clock::now())) {
    CefPostDelayedTask(TID_UI, base::BindOnce(&StepQuitDrain),
                       kQuitDrainStepMs);
    return;
  }
  ReportQuitDrain(g_quit_drain->result());
  CefQuitMessageLoop();
}

}  // namespace

void LaufeySetWaitForRenderersBeforeQuit(bool wait) {
  g_wait_for_renderers_before_quit = wait;
}
#endif

namespace {
// The renderer processes that have hosted a page (LaufeyNotePageRendererPid).
std::vector<int> g_page_renderer_pids;
}  // namespace

void LaufeyNotePageRendererPid(int pid) {
  if (pid <= 0 ||
      std::find(g_page_renderer_pids.begin(), g_page_renderer_pids.end(),
                pid) != g_page_renderer_pids.end())
    return;
  // Drop the ones that have ended, so the list stays as long as the
  // renderers running.
  std::vector<int> running;
  for (int p : g_page_renderer_pids) {
    if (laufey_common::RunningProcessCount({p}) > 0)
      running.push_back(p);
  }
  running.push_back(pid);
  g_page_renderer_pids.swap(running);
}

std::vector<int> LaufeyPageRendererPids() {
  return g_page_renderer_pids;
}

void LaufeyQuitMainLoop() {
  // A window opened from here on would outlive the loop
  // (Backend_CreateWindowImpl refuses it).
  laufey_common::MarkUiLoopEnding();
#if defined(__APPLE__)
  // macOS runs [NSApp run] (external_message_pump); stop that instead. CEF
  // can still be pumped after it (the pump's keep-alive is held until
  // CefShutdown), so the host drains after the loop (main_mac.mm).
  LaufeyQuitMainLoopMac();
#else
  // Already draining (the last window's OnBeforeClose during the drain, a
  // second quit()): the drain ends the loop.
  if (g_quit_drain)
    return;
  // Before the loop ends, CEF runs until the app's windows have been
  // destroyed and (with a persistent profile on Windows) their renderer
  // processes have ended (laufey_cef_window_drain.h,
  // laufey_cef_profile_lock.h). That can't happen after it: once
  // CefRunMessageLoop has returned, Chromium's shutdown has begun, and the
  // first CefDoMessageLoopWork registers a keep-alive, a CHECK failure then
  // (CEF issue 4353). The runtime keeps answering meanwhile: its UI tasks
  // run in the same loop.
  laufey_common::PreQuitDrainHooks hooks;
  hooks.live_windows = [] { return g_live_windows.size(); };
  hooks.close_live_windows = CloseLiveWindowsForShutdown;
  if (g_wait_for_renderers_before_quit) {
    // The renderers that hosted a page, not every renderer child: Chromium
    // keeps a spare renderer (no page, no storage) until its shutdown
    // begins, which the loop never sees end.
    hooks.renderers_running = [] {
      return laufey_common::RunningProcessCount(g_page_renderer_pids);
    };
  }
  // Lives until the process ends: a quit request after the loop ended
  // finds it and does nothing.
  g_quit_drain = new laufey_common::PreQuitDrain(std::move(hooks));
  // From a task of its own: this may run inside a browser's OnBeforeClose,
  // and the first step may close windows.
  CefPostTask(TID_UI, base::BindOnce(&StepQuitDrain));
#endif
}

void LaufeyHandler::OnTitleChange(CefRefPtr<CefBrowser> browser,
                                  const CefString& title) {
  CEF_REQUIRE_UI_THREAD();
  // Don't let the page's document.title (or the URL, which CEF falls back to
  // when the document has no <title>) clobber a title the embedder set
  // explicitly via the C API.
  auto* loader = RuntimeLoader::GetInstance();
  uint32_t wid = loader ? loader->GetLaufeyIdForBrowser(browser) : 0;
  if (wid > 0 && loader->HasExplicitTitle(wid)) {
    return;
  }
  if (auto browser_view = CefBrowserView::GetForBrowser(browser)) {
    if (auto window = browser_view->GetWindow()) {
      window->SetTitle(title);
    }
  }
}

bool LaufeyHandler::OnDragEnter(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefDragData> dragData,
                                DragOperationsMask /*mask*/) {
  CEF_REQUIRE_UI_THREAD();
  std::vector<std::string> paths;
  if (dragData && dragData->IsFile()) {
    std::vector<CefString> names;
    // GetFilePaths: the full paths (GetFileNames is display names).
    if (dragData->GetFilePaths(names)) {
      for (const CefString& name : names) {
        std::string path = name.ToString();
        if (!path.empty() && paths.size() < LAUFEY_MAX_DROP_PATHS)
          paths.push_back(std::move(path));
      }
    }
  }
  if (paths.empty())
    file_drag_paths_.erase(browser->GetIdentifier());
  else
    file_drag_paths_[browser->GetIdentifier()] = std::move(paths);
  return false;
}

void LaufeyHandler::OnFileDropMessage(CefRefPtr<CefBrowser> browser,
                                      CefRefPtr<CefListValue> args) {
  if (!args || args->GetSize() < 4)
    return;
  int phase = args->GetInt(0);
  double x = args->GetDouble(1);
  double y = args->GetDouble(2);
  int count = args->GetInt(3);
  if (phase < LAUFEY_DRAG_ENTER || phase > LAUFEY_DRAG_DROP || count < 0)
    return;
  int id = browser->GetIdentifier();
  auto it = file_drag_paths_.find(id);
  // Only a drag known to carry files counts: the browser process is where
  // the paths come from, the page only says where the drag is. CEF calls
  // OnDragEnter only for Alloy-style browsers, so for laufey's (Chrome
  // style) the paths are read from the OS's drag data the first time the
  // page reports a drag with files.
  // Asked once per drag: a drag the OS has no paths for (no X source
  // answers; each lookup can block this thread up to 1 s) is not asked again
  // on every move, only once it has ended.
  if (it == file_drag_paths_.end() && count > 0 && phase != LAUFEY_DRAG_LEAVE &&
      !file_drag_lookup_failed_.count(id)) {
    std::vector<std::string> native = LaufeyNativeDragFilePaths();
    if (!native.empty())
      it = file_drag_paths_.emplace(id, std::move(native)).first;
    else
      file_drag_lookup_failed_.insert(id);
  }
  if (phase == LAUFEY_DRAG_LEAVE || phase == LAUFEY_DRAG_DROP)
    file_drag_lookup_failed_.erase(id);
  if (it == file_drag_paths_.end())
    return;
  uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
  if (wid == 0)
    return;
  std::vector<std::string> paths = it->second;
  if (phase == LAUFEY_DRAG_LEAVE || phase == LAUFEY_DRAG_DROP)
    file_drag_paths_.erase(it);
  laufey_common::DispatchFileDrop(wid, phase, x, y, paths, paths.size());
}

// Downloads (docs/downloads.md, laufey_downloads.h). Without a download
// handler CEF cancels page-triggered downloads outright (Alloy) or hands them
// to Chrome's download UI; laufey asks with the backend's save dialog (one
// file dialog at a time, test-driveable like the app's own) after the
// download policy allows asking at all (the app's origins only, a few
// prompts a window at a time). Never Continue() without a path: CEF then
// saves into the Downloads folder unasked. A download that is not
// continued is cancelled (its callback released, and Cancel() on its next
// update).
namespace {

// A download from the app's own scheme, fetched by laufey through the app's
// scheme handler (see CanDownload) and written to the chosen path.
class LaufeySchemeDownload : public LaufeySchemeExchange {
 public:
  LaufeySchemeDownload(const std::string& url, const std::string& path)
      : sink_(url, path) {}

  intptr_t ReadRequestBody(uint8_t*, size_t) override {
    return 0;
  }
  void Begin(int status, const char*, size_t) override {
    sink_.Begin(status);
  }
  intptr_t WriteResponse(const uint8_t* buf, size_t len) override {
    return sink_.Write(buf, len) ? static_cast<intptr_t>(len) : -1;
  }
  void FinishResponse() override {
    sink_.Finish();
    delete this;
  }

 private:
  laufey_common::SchemeDownloadSink sink_;
};

void FetchSchemeDownload(uint32_t wid, std::string url, std::string headers,
                         std::string path) {
  RuntimeLoader::GetInstance()->DispatchSchemeRequest(
      wid,
      static_cast<LaufeySchemeExchange*>(new LaufeySchemeDownload(url, path)),
      "GET", url, headers);
}

}  // namespace

bool LaufeyHandler::CanDownload(CefRefPtr<CefBrowser> browser,
                                const CefString& url,
                                const CefString& request_method) {
  CEF_REQUIRE_UI_THREAD();
  uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
  std::string u = url.ToString();
  // A download from the app's own scheme. Chromium fetches a download link
  // (`<a download>`) with a URL loader of its own, which has no factory for
  // the scheme, so that download silently never starts. laufey saves every
  // GET download from the app's scheme itself (an attachment too, the same
  // way on every engine): the policy and the dialog, then a GET through the
  // app's scheme handler (laufey_downloads.h). Anything else keeps
  // Chromium's path.
  std::string method = request_method.ToString();
  if (wid != 0 && laufey_common::IsAppSchemeUrl(u) &&
      laufey_common::IsRepeatableDownloadMethod(method)) {
    laufey_common::SchemeResponseNotes::Note note;
    laufey_common::SchemeResponseNotes::Instance().Find(u, &note);
    std::string headers = note.flat_request_headers;
    laufey_common::StartSchemeDownload(
        wid, u, "", method,
        laufey_common::SchemeDownloadName(u, note.disposition, ""),
        [wid](const laufey_file_dialog_options_t* options,
              laufey_file_dialog_result_fn result, void* user_data) {
          return LaufeyShowFileDialog(wid, options, result, user_data);
        },
        [wid, u, headers](std::string path) {
          CefPostTask(TID_UI, base::BindOnce(&FetchSchemeDownload, wid, u,
                                             headers, std::move(path)));
        });
    return false;
  }
  if (wid != 0 &&
      laufey_common::DownloadPolicy::Instance().OriginAllowed(wid, u, ""))
    return true;
  laufey_common::LogRefusedDownload(
      u, laufey_common::DownloadDecision::kForeignOrigin);
  return false;
}

bool LaufeyHandler::OnBeforeDownload(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefDownloadItem> download_item,
    const CefString& suggested_name,
    CefRefPtr<CefBeforeDownloadCallback> callback) {
  CEF_REQUIRE_UI_THREAD();
  uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
  uint32_t id = download_item->GetId();
  std::string original = download_item->GetOriginalUrl().ToString();
  std::string url = download_item->GetURL().ToString();
  if (url.empty())
    url = original;
  laufey_common::DownloadPolicy& policy =
      laufey_common::DownloadPolicy::Instance();
  laufey_common::DownloadDecision decision =
      laufey_common::DownloadDecision::kForeignOrigin;
  if (wid == 0 || url.empty()) {
    // Not a laufey window (DevTools): no downloads.
  } else if (!original.empty() && !policy.OriginAllowed(wid, original, "")) {
    url = original;
  } else {
    decision = policy.Decide(wid, url, "");
  }
  if (decision != laufey_common::DownloadDecision::kAsk) {
    laufey_common::LogRefusedDownload(url, decision);
    cancelled_downloads_.insert(id);
    return true;
  }

  laufey_common::AskDownloadDestination(
      suggested_name.ToString(),
      [wid](const laufey_file_dialog_options_t* options,
            laufey_file_dialog_result_fn result, void* user_data) {
        return LaufeyShowFileDialog(wid, options, result, user_data);
      },
      [callback, id](std::string path) {
        CefPostTask(TID_UI, base::BindOnce(
                                [](CefRefPtr<CefBeforeDownloadCallback> cb,
                                   uint32_t id, std::string path) {
                                  if (path.empty()) {
                                    LaufeyHandler::GetInstance()
                                        ->cancelled_downloads_.insert(id);
                                    return;
                                  }
                                  cb->Continue(path, /*show_dialog=*/false);
                                },
                                callback, id, std::move(path)));
      });
  return true;
}

void LaufeyHandler::OnDownloadUpdated(
    CefRefPtr<CefBrowser> /*browser*/, CefRefPtr<CefDownloadItem> download_item,
    CefRefPtr<CefDownloadItemCallback> callback) {
  CEF_REQUIRE_UI_THREAD();
  uint32_t id = download_item->GetId();
  auto it = cancelled_downloads_.find(id);
  if (it == cancelled_downloads_.end())
    return;
  if (download_item->IsCanceled() || download_item->IsComplete() ||
      download_item->IsInterrupted()) {
    cancelled_downloads_.erase(it);
    return;
  }
  callback->Cancel();
}

void LaufeyHandler::OnDraggableRegionsChanged(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
    const std::vector<CefDraggableRegion>& regions) {
  CEF_REQUIRE_UI_THREAD();
  // Apply the page's `-webkit-app-region` rectangles to the window so those
  // areas drag the OS window (the rest stays interactive). Lets a web toolbar
  // in the transparent title bar behave like a native one.
  if (auto browser_view = CefBrowserView::GetForBrowser(browser)) {
    if (auto window = browser_view->GetWindow()) {
      window->SetDraggableRegions(regions);
    }
  }
}

// Keyboard mapping lives in backend-common (laufey_common::VkToKey / VkToCode).
// CEF normalizes every platform's key events to Windows VK codes, so the
// same table works here.

bool LaufeyHandler::OnKeyEvent(CefRefPtr<CefBrowser> browser,
                               const CefKeyEvent& event,
                               CefEventHandle os_event) {
  int state;
  if (event.type == KEYEVENT_RAWKEYDOWN || event.type == KEYEVENT_KEYDOWN) {
    state = LAUFEY_KEY_PRESSED;
  } else if (event.type == KEYEVENT_KEYUP) {
    state = LAUFEY_KEY_RELEASED;
  } else {
    return false;
  }

  uint32_t modifiers = 0;
  if (event.modifiers & EVENTFLAG_SHIFT_DOWN)
    modifiers |= LAUFEY_MOD_SHIFT;
  if (event.modifiers & EVENTFLAG_CONTROL_DOWN)
    modifiers |= LAUFEY_MOD_CONTROL;
  if (event.modifiers & EVENTFLAG_ALT_DOWN)
    modifiers |= LAUFEY_MOD_ALT;
  if (event.modifiers & EVENTFLAG_COMMAND_DOWN)
    modifiers |= LAUFEY_MOD_META;

  std::string key = laufey_common::VkToKey(event.windows_key_code,
                                           event.character, false, false);
  std::string code = laufey_common::VkToCode(event.windows_key_code, false, 0);

  uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
  RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
      wid, state, key.c_str(), code.c_str(), modifiers, false);

  return false;  // Don't consume the event — let CEF handle it too
}

bool LaufeyHandler::OnJSDialog(CefRefPtr<CefBrowser> browser,
                               const CefString& origin_url,
                               JSDialogType dialog_type,
                               const CefString& message_text,
                               const CefString& default_prompt_text,
                               CefRefPtr<CefJSDialogCallback> callback,
                               bool& suppress_message) {
  CEF_REQUIRE_UI_THREAD();
  std::string msg = message_text.ToString();

#ifdef _WIN32
  // The window the dialog is modal to.
  HWND hwnd = nullptr;
  if (auto bv = CefBrowserView::GetForBrowser(browser)) {
    if (auto win = bv->GetWindow()) {
      hwnd = win->GetWindowHandle();
    }
  }
  // ShowDialogWin brackets the modal with a ScopedNativeModalLoop, so CEF's
  // tasks keep running while the dialog is open (this is TID_UI).
  if (dialog_type == JSDialogType::JSDIALOGTYPE_ALERT) {
    laufey_common::ShowDialogWin(LAUFEY_DIALOG_ALERT, "Alert", msg, "", nullptr,
                                 hwnd);
    callback->Continue(true, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_CONFIRM) {
    int confirmed = laufey_common::ShowDialogWin(
        LAUFEY_DIALOG_CONFIRM, "Confirm", msg, "", nullptr, hwnd);
    callback->Continue(confirmed != 0, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_PROMPT) {
    char* input = nullptr;
    int confirmed = laufey_common::ShowDialogWin(
        LAUFEY_DIALOG_PROMPT, "Prompt", msg, default_prompt_text.ToString(),
        &input, hwnd);
    std::string text = input ? input : "";
    free(input);
    callback->Continue(confirmed != 0, text);
    return true;
  }
#elif defined(__APPLE__)
  // macOS: use native NSAlert via helper in runtime_loader_mac.mm. runModal
  // is a nested loop on TID_UI: let CEF's tasks run inside it.
  laufey_common::ScopedNativeModalLoop modal_loop;
  if (dialog_type == JSDialogType::JSDIALOGTYPE_ALERT) {
    ShowNativeJSDialog_Mac(0, msg, "");
    callback->Continue(true, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_CONFIRM) {
    auto result = ShowNativeJSDialog_Mac(1, msg, "");
    callback->Continue(result.confirmed, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_PROMPT) {
    auto result =
        ShowNativeJSDialog_Mac(2, msg, default_prompt_text.ToString());
    callback->Continue(result.confirmed, result.text);
    return true;
  }
#elif defined(__linux__)
  // Linux: GTK dialogs, modal to the browser's window. Chromium's window is
  // not a GtkWindow, so GTK's own modality doesn't reach it: the dialog is
  // made transient for it on X11 (the window manager keeps it above and
  // centered on its parent; main_linux.cc), and the browser view takes no
  // input while it is up (both backends' display servers). gtk_dialog_run
  // is a nested loop on TID_UI: let CEF's tasks run inside it.
  laufey_common::ScopedNativeModalLoop modal_loop;
  CefRefPtr<CefBrowserView> view = CefBrowserView::GetForBrowser(browser);
  CefRefPtr<CefWindow> parent = view ? view->GetWindow() : nullptr;
  unsigned long parent_xid = parent ? parent->GetWindowHandle() : 0;
  auto run_modal = [&](GtkWidget* dlg) -> gint {
    LaufeySetDialogTransientFor(dlg, parent_xid);
    const bool was_enabled = view && view->IsEnabled();
    if (was_enabled)
      view->SetEnabled(false);
    // Ended (as a cancel) when the app quits while it is up.
    gint result = laufey_common::RunGtkDialog(dlg);
    if (was_enabled)
      view->SetEnabled(true);
    return result;
  };
  if (dialog_type == JSDialogType::JSDIALOGTYPE_ALERT) {
    GtkWidget* dlg =
        gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
                               GTK_BUTTONS_OK, "%s", msg.c_str());
    run_modal(dlg);
    gtk_widget_destroy(dlg);
    callback->Continue(true, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_CONFIRM) {
    GtkWidget* dlg =
        gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                               GTK_BUTTONS_OK_CANCEL, "%s", msg.c_str());
    gint result = run_modal(dlg);
    gtk_widget_destroy(dlg);
    callback->Continue(result == GTK_RESPONSE_OK, "");
    return true;
  }
  if (dialog_type == JSDialogType::JSDIALOGTYPE_PROMPT) {
    std::string defaultText = default_prompt_text.ToString();
    GtkWidget* dlg =
        gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                               GTK_BUTTONS_OK_CANCEL, "%s", msg.c_str());
    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), defaultText.c_str());
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    gtk_container_add(GTK_CONTAINER(content), entry);
    gtk_widget_show(entry);
    gint result = run_modal(dlg);
    std::string resultText =
        (result == GTK_RESPONSE_OK) ? gtk_entry_get_text(GTK_ENTRY(entry)) : "";
    gtk_widget_destroy(dlg);
    callback->Continue(result == GTK_RESPONSE_OK, resultText);
    return true;
  }
#endif

  return false;
}

bool LaufeyHandler::OnBeforeUnloadDialog(
    CefRefPtr<CefBrowser> browser, const CefString& message_text,
    bool is_reload, CefRefPtr<CefJSDialogCallback> callback) {
  callback->Continue(true, "");
  return true;
}

void LaufeyHandler::CloseAllBrowsers(bool force_close) {
  if (!CefCurrentlyOn(TID_UI)) {
    CefPostTask(TID_UI, base::BindOnce(&LaufeyHandler::CloseAllBrowsers, this,
                                       force_close));
    return;
  }
  // App-level quit: mark every window close-allowed so CanClose skips the
  // close-requested negotiation -- quit is deliberately not interceptable
  // by a window's on_close hook. Note CloseBrowser(force_close=true) only
  // skips the beforeunload/unload prompt (see include/cef_browser.h); it
  // does NOT bypass CanClose or DoClose, which is why the marks are needed.
  // is_closing_ doubles as terminate:'s reentry guard against a second quit
  // attempt while the closes are in flight; with the negotiation skipped
  // the quit always completes, so latching it is safe.
  auto* loader = RuntimeLoader::GetInstance();
  if (force_close) {
    is_closing_ = true;
    for (const auto& browser : browser_list_) {
      uint32_t wid = loader->GetLaufeyIdForBrowser(browser);
      if (wid > 0) {
        loader->MarkCloseAllowed(wid);
      }
    }
  }
  for (const auto& browser : browser_list_) {
    browser->GetHost()->CloseBrowser(force_close);
  }
}

// Where the external-link interceptor's navigation goes, once will-navigate
// answered (`answer`; UI thread): REFUSE drops it; ALLOW loads it in the
// window, as the embedder's own navigation would; DEFAULT has the guard
// decide: an origin it lets this window load (one the embedder allows)
// stays in the window, and anything else goes to the OS browser when the
// URL rule allows it, within the window's per-second budget.
static void DecideOpenExternal(CefRefPtr<CefBrowser> browser,
                               uint32_t window_id, const std::string& url,
                               uint32_t answer) {
  if (answer == LAUFEY_NAVIGATION_REFUSE)
    return;
  if (answer == LAUFEY_NAVIGATION_ALLOW && window_id != 0) {
    laufey_common::NavigationGuard::Instance().SetWindowUrl(window_id, url);
    laufey_common::WillNavigateRequests::Instance().ExpectEmbedderNavigation(
        window_id, url);
    if (CefRefPtr<CefFrame> main = browser->GetMainFrame())
      main->LoadURL(url);
    return;
  }
  laufey_common::NavigationDecision decision =
      window_id != 0
          ? laufey_common::NavigationGuard::Instance().Decide(window_id, url)
          : (IsAllowedExternalLinkUrl(url)
                 ? laufey_common::NavigationDecision::kOpenInBrowser
                 : laufey_common::NavigationDecision::kBlock);
  if (decision == laufey_common::NavigationDecision::kAllow) {
    if (CefRefPtr<CefFrame> main = browser->GetMainFrame())
      main->LoadURL(url);
  } else if (decision == laufey_common::NavigationDecision::kOpenInBrowser) {
    LaufeyOpenExternalURL(url);
  } else {
    laufey_common::LogGuardedNavigation(url, decision);
  }
}

bool LaufeyHandler::OnProcessMessageReceived(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
    CefProcessId source_process, CefRefPtr<CefProcessMessage> message) {
  CEF_REQUIRE_UI_THREAD();

  const std::string& name = message->GetName().ToString();

  // A renderer that hosts a page (render_process_handler.cc), for the
  // pre-quit drain.
  if (name == "laufey_renderer_pid") {
    LaufeyNotePageRendererPid(message->GetArgumentList()->GetInt(0));
    return true;
  }

  if (name == "laufey_call") {
    // Defense in depth: even though the renderer only installs the bridge in
    // the main frame, a compromised renderer could forge a laufey_call from a
    // sub-frame. Frame provenance is discarded once dispatched to the runtime
    // (only the browser maps to a window id), so drop anything that is not the
    // main frame here.
    if (!frame || !frame->IsMain()) {
      return true;
    }

    CefRefPtr<CefListValue> args = message->GetArgumentList();
    uint64_t call_id = static_cast<uint64_t>(args->GetDouble(0));
    std::string method_path = args->GetString(1).ToString();
    CefRefPtr<CefListValue> callArgs = args->GetList(2);

    // Reserved bridge call from the injected external-link interceptor
    // (laufey_external_links.h): open the URL in the OS browser instead of
    // forwarding to the runtime, then resolve the page-side promise.
    if (method_path == LAUFEY_OPEN_EXTERNAL_METHOD) {
      if (callArgs && callArgs->GetSize() > 0 &&
          callArgs->GetType(0) == VTYPE_STRING) {
        std::string url = callArgs->GetString(0).ToString();
        uint32_t window_id =
            RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
        // The interceptor cancelled a top-level navigation the page
        // started, so OnBeforeBrowse never sees it: will-navigate (API 56)
        // is asked here first, as it would have been there.
        auto& will = laufey_common::WillNavigateRequests::Instance();
        bool asked = false;
        if (window_id != 0 && IsAllowedExternalLinkUrl(url) &&
            will.HandlerSet() && laufey_common::WillNavigateReported(url)) {
          asked = will.Ask(window_id, url, frame->GetURL().ToString(),
                           LAUFEY_NAVIGATION_KIND_OTHER,
                           [browser, window_id, url](uint32_t answer) {
                             CefPostTask(
                                 TID_UI,
                                 base::BindOnce(
                                     [](CefRefPtr<CefBrowser> b, uint32_t wid,
                                        std::string u, uint32_t a) {
                                       DecideOpenExternal(b, wid, u, a);
                                     },
                                     browser, window_id, url, answer));
                           }) == laufey_common::WillNavigateStart::kAsked;
        }
        if (!asked)
          DecideOpenExternal(browser, window_id, url,
                             LAUFEY_NAVIGATION_DEFAULT);
      }
      CefRefPtr<CefProcessMessage> reply =
          CefProcessMessage::Create("laufey_response");
      CefRefPtr<CefListValue> replyArgs = reply->GetArgumentList();
      replyArgs->SetDouble(0, static_cast<double>(call_id));
      replyArgs->SetNull(1);
      replyArgs->SetString(2, "");
      frame->SendProcessMessage(PID_RENDERER, reply);
      return true;
    }

    uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
    // API 44: the calling document's origin, from the browser's view of the
    // frame (not from the renderer's message).
    RuntimeLoader::GetInstance()->OnJsCall(
        wid, call_id, method_path, callArgs,
        laufey_common::OriginOfUrl(frame->GetURL().ToString()));
    return true;
  }

  if (name == "laufey_file_drop") {
    // From the observer the renderer injects into the main frame only; drop
    // anything else, as for laufey_call.
    if (frame && frame->IsMain())
      OnFileDropMessage(browser, message->GetArgumentList());
    return true;
  }

  if (name == "laufey_eval_result") {
    // The script went to the main frame (Backend_ExecuteJs): its result comes
    // from there, and settles only an evaluation sent to this browser. Drop
    // anything else, as for laufey_call.
    if (!frame || !frame->IsMain())
      return true;
    CefRefPtr<CefListValue> args = message->GetArgumentList();
    uint64_t eval_id = static_cast<uint64_t>(args->GetDouble(0));
    CefRefPtr<CefValue> result = args->GetValue(1);
    std::string error = args->GetString(2).ToString();
    RuntimeLoader::GetInstance()->HandleEvalResult(browser->GetIdentifier(),
                                                   eval_id, result, error);
    return true;
  }

  return false;
}

bool LaufeyHandleAlreadyRunningAppRelaunch() {
  std::cerr << "laufey: another launch of this app was ignored (it shares this "
               "instance's web data directory)"
            << std::endl;
  return true;
}

#if !defined(__APPLE__)
namespace {

// Brings the app to the front for a forwarded launch: the first (oldest)
// window that isn't hidden. CEF UI thread. (macOS: ActivateAppMac.)
void ActivateAppCef(void*) {
  for (const CefRefPtr<CefBrowser>& browser :
       RuntimeLoader::GetInstance()->GetAllBrowsers()) {
    CefRefPtr<CefBrowserView> view = CefBrowserView::GetForBrowser(browser);
    CefRefPtr<CefWindow> window = view ? view->GetWindow() : nullptr;
    if (!window || !window->IsVisible())
      continue;
    if (window->IsMinimized())
      window->Restore();
    window->Activate();
    return;
  }
}

}  // namespace
#endif  // !defined(__APPLE__)

void LaufeyInstallSecondInstanceHooks() {
#if defined(__APPLE__)
  // [NSApp run] drains the main dispatch queue (see main_mac.mm).
  laufey_common::InstallSecondInstanceHooksMac();
#else
  laufey_common::SecondInstanceUiHooks hooks;
  hooks.post = [](void*, void (*task)(void*), void* data) {
    CefPostTask(TID_UI, base::BindOnce([](void (*t)(void*), void* d) { t(d); },
                                       task, data));
  };
  hooks.activate = ActivateAppCef;
  laufey_common::SetSecondInstanceUiHooks(hooks);
#endif
}

void LaufeyClearSecondInstanceHooks() {
  laufey_common::SetSecondInstanceUiHooks({});
}

void LaufeyReportCefInitializeFailure(const std::string& root_cache_path) {
  if (CefGetExitCode() == CEF_RESULT_CODE_NORMAL_EXIT_PROCESS_NOTIFIED) {
    std::cerr << "laufey: another instance is already running with the web "
                 "data directory \""
              << root_cache_path << "\"; exiting" << std::endl;
  }
}

void LaufeyApp::OnRegisterCustomSchemes(
    CefRawPtr<CefSchemeRegistrar> registrar) {
  laufey_schemes::RegisterAll(registrar);
}

void LaufeyApp::OnBeforeChildProcessLaunch(
    CefRefPtr<CefCommandLine> command_line) {
  laufey_schemes::ForwardToChild(command_line);
}

// --- DevTools gating (API 40) ---------------------------------------------

namespace {
// The switches that expose a DevTools endpoint on the browser process.
const char* const kRemoteDebuggingSwitches[] = {
    "remote-debugging-port", "remote-debugging-pipe",
    "remote-debugging-address", "remote-debugging-io-pipes",
    "auto-open-devtools-for-tabs"};
}  // namespace

bool LaufeyIsDevToolsCommand(int command_id) {
  switch (command_id) {
    case IDC_DEV_TOOLS:
    case IDC_DEV_TOOLS_CONSOLE:
    case IDC_DEV_TOOLS_DEVICES:
    case IDC_DEV_TOOLS_INSPECT:
    case IDC_DEV_TOOLS_TOGGLE:
    case IDC_CONTENT_CONTEXT_INSPECTELEMENT:
    case IDC_CONTENT_CONTEXT_INSPECTBACKGROUNDPAGE:
    case IDC_CONTENT_CONTEXT_INSPECTELEMENT_WITH_DEVTOOLS:
#ifdef IDC_CONTENT_CONTEXT_INSPECTELEMENT_WITH_GEMINI
    // Removed from cef_command_ids.h in CEF 156 (Chromium dropped the item).
    case IDC_CONTENT_CONTEXT_INSPECTELEMENT_WITH_GEMINI:
#endif
      return true;
  }
  return false;
}

void LaufeyApplyInspectableToCommandLine(
    CefRefPtr<CefCommandLine> command_line) {
  if (laufey_common::LaunchInspectable())
    return;
  for (const char* sw : kRemoteDebuggingSwitches) {
    if (command_line->HasSwitch(sw))
      command_line->RemoveSwitch(sw);
  }
}

void LaufeyStripDeepLinkSwitches(CefRefPtr<CefCommandLine> command_line) {
  const std::vector<std::string> strip =
      laufey_common::DeepLinkSwitchesToStrip(laufey_common::ProcessArgs(), {});
  for (const std::string& name : strip) {
    if (command_line->HasSwitch(name)) {
      std::cerr << "laufey: ignoring --" << name
                << " on the command line of a deep-link launch" << std::endl;
      command_line->RemoveSwitch(name);
    }
  }
}

void LaufeyApplyNetworkQuietDefaults(CefRefPtr<CefCommandLine> command_line) {
  auto value = [&](const char* name) {
    return command_line->HasSwitch(name)
               ? command_line->GetSwitchValue(name).ToString()
               : std::string();
  };
  const std::string disable = value("disable-features");
  const std::string merged = laufey_common::MergeQuietDisabledFeatures(
      disable, value("enable-features"));
  if (merged != disable) {
    if (command_line->HasSwitch("disable-features"))
      command_line->RemoveSwitch("disable-features");
    command_line->AppendSwitchWithValue("disable-features", merged);
  }
  if (!command_line->HasSwitch("gaia-url")) {
    command_line->AppendSwitchWithValue("gaia-url",
                                        laufey_common::kCefQuietGaiaUrl);
  }
  // The component updater, which --disable-background-networking leaves
  // running: a minute after launch it checks update.googleapis.com and
  // downloads components from edgedl.me.gvt1.com. An app that configures
  // it (--component-updater=...) keeps it.
  if (!command_line->HasSwitch("component-updater")) {
    command_line->AppendSwitch("disable-component-update");
    // Chromium 156's on-device model manifest broker (always built, no
    // feature turns it off) registers its "Optimization Guide On DeviceModels
    // Manifest" component (ceofaddefefcbblgcgnibnonglccbfja) with the
    // component updater itself and installs it at once, past
    // --disable-component-update: update.googleapis.com, then
    // edgedl.me.gvt1.com, at every launch. With a manifest override the
    // broker reads its manifest from that file instead and never touches the
    // updater; an empty path (no file anyone could put there) gives it none,
    // as 150 had none with the updater off. An app's own override wins.
    // AppendSwitch, not AppendSwitchWithValue(name, ""): CEF's C API drops
    // a call whose value is empty.
    if (!command_line->HasSwitch(
            laufey_common::kCefQuietManifestOverrideSwitch))
      command_line->AppendSwitch(
          laufey_common::kCefQuietManifestOverrideSwitch);
  }
}

#if defined(__linux__)
namespace {

std::vector<std::string> LaufeyListDir(const std::string& path) {
  std::vector<std::string> names;
  if (DIR* dir = opendir(path.c_str())) {
    while (struct dirent* entry = readdir(dir))
      names.push_back(entry->d_name);
    closedir(dir);
  }
  return names;
}

// The directory holding the host executable (its real path).
std::string LaufeyExecutableDir() {
  char exe[4096];
  ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (len <= 0)
    return std::string();
  std::string path(exe, static_cast<size_t>(len));
  size_t slash = path.rfind('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

// Copies `from` to `to` through a temporary name, so Chromium never sees a
// partial dictionary under the final one.
bool LaufeyCopyFile(const std::string& from, const std::string& to) {
  const std::string tmp = to + ".laufey-tmp";
  {
    std::ifstream in(from, std::ios::binary);
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!in || !out)
      return false;
    out << in.rdbuf();
    if (!out.good()) {
      out.close();
      unlink(tmp.c_str());
      return false;
    }
  }
  if (rename(tmp.c_str(), to.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

// The folders bundled Hunspell dictionaries are taken from, in order:
// LAUFEY_SPELLCHECK_DICTIONARIES (a launcher's or developer's folder), then
// "dictionaries" beside the host executable, where the runtime ships the
// common languages and an app adds or replaces its own at packaging time.
std::vector<std::string> LaufeyDictionarySources() {
  std::vector<std::string> sources;
  if (const char* env = std::getenv("LAUFEY_SPELLCHECK_DICTIONARIES")) {
    if (*env)
      sources.push_back(env);
  }
  const std::string exe_dir = LaufeyExecutableDir();
  if (!exe_dir.empty())
    sources.push_back(exe_dir + "/dictionaries");
  return sources;
}

// Copies the dictionaries of `languages` that the profile lacks from the
// bundled folders into <root_cache_path>/Dictionaries. Returns the
// folder's names afterwards.
std::vector<std::string> LaufeySeedSpellcheckDictionaries(
    const std::string& root_cache_path,
    const std::vector<std::string>& languages) {
  const std::string target = root_cache_path + "/Dictionaries";
  std::vector<std::string> files = LaufeyListDir(target);
  for (const std::string& source : LaufeyDictionarySources()) {
    const std::vector<std::string> seed = laufey_common::DictionariesToSeed(
        languages, LaufeyListDir(source), files);
    for (const std::string& name : seed) {
      mkdir(target.c_str(), 0700);
      if (LaufeyCopyFile(source + "/" + name, target + "/" + name)) {
        files.push_back(name);
      } else {
        std::cerr << "laufey: could not copy the spellcheck dictionary "
                  << source << "/" << name << " to " << target << std::endl;
      }
    }
  }
  return files;
}

}  // namespace

void LaufeyKeepLocalSpellcheckDictionaries(const std::string& root_cache_path) {
  CefRefPtr<CefRequestContext> context = CefRequestContext::GetGlobalContext();
  if (!context || root_cache_path.empty())
    return;
  std::vector<std::string> languages;
  CefRefPtr<CefValue> pref = context->GetPreference("spellcheck.dictionaries");
  if (pref && pref->GetType() == VTYPE_LIST) {
    CefRefPtr<CefListValue> list = pref->GetList();
    for (size_t i = 0; i < list->GetSize(); ++i) {
      if (list->GetType(i) == VTYPE_STRING)
        languages.push_back(list->GetString(i).ToString());
    }
  }
  const std::vector<std::string> listed = languages;
  // The single-language pref (its default is the UI language), which
  // Chromium moves into an empty list when the spellchecker starts: done
  // here instead, so the language is checked like the others.
  CefRefPtr<CefValue> single = context->GetPreference("spellcheck.dictionary");
  if (single && single->GetType() == VTYPE_STRING &&
      !single->GetString().empty()) {
    if (languages.empty())
      languages.push_back(single->GetString().ToString());
    CefRefPtr<CefValue> empty = CefValue::Create();
    empty->SetString("");
    CefString error;
    if (!context->SetPreference("spellcheck.dictionary", empty, error)) {
      std::cerr << "laufey: spellcheck.dictionary: " << error.ToString()
                << std::endl;
    }
  }
  // The bundled dictionaries of the languages in use, copied into the
  // profile so Chromium finds them where it looks (and never downloads).
  const std::vector<std::string> files =
      LaufeySeedSpellcheckDictionaries(root_cache_path, languages);
  const std::vector<std::string> kept =
      laufey_common::LocalHunspellDictionaries(languages, files);
  if (kept == listed)
    return;
  CefRefPtr<CefListValue> list = CefListValue::Create();
  for (size_t i = 0; i < kept.size(); ++i)
    list->SetString(i, kept[i]);
  CefRefPtr<CefValue> value = CefValue::Create();
  value->SetList(list);
  CefString error;
  if (!context->SetPreference("spellcheck.dictionaries", value, error)) {
    std::cerr << "laufey: spellcheck.dictionaries: " << error.ToString()
              << std::endl;
  }
}
#endif

void LaufeySecureDnsOff() {
  CefRefPtr<CefPreferenceManager> global =
      CefPreferenceManager::GetGlobalPreferenceManager();
  if (!global)
    return;
  CefRefPtr<CefValue> mode = global->GetPreference(kLaufeySecureDnsModePref);
  if (mode && mode->GetType() == VTYPE_STRING &&
      mode->GetString() == kLaufeySecureDnsModeOff)
    return;  // Off already (kept from an earlier launch).
  CefRefPtr<CefValue> off = CefValue::Create();
  off->SetString(kLaufeySecureDnsModeOff);
  CefString error;
  if (!global->SetPreference(kLaufeySecureDnsModePref, off, error)) {
    std::cerr << "laufey: " << kLaufeySecureDnsModePref << ": "
              << error.ToString() << std::endl;
  }
}

bool LaufeyDevToolsReachable() {
  if (laufey_common::LaunchInspectable())
    return true;
  // Off: reachable only if a remote-debugging switch got through anyway.
  CefRefPtr<CefCommandLine> cl = CefCommandLine::GetGlobalCommandLine();
  if (!cl)
    return false;
  for (const char* sw : kRemoteDebuggingSwitches) {
    if (cl->HasSwitch(sw))
      return true;
  }
  return false;
}

bool LaufeyHandler::OnShowPermissionPrompt(
    CefRefPtr<CefBrowser> browser, uint64_t /*prompt_id*/,
    const CefString& requesting_origin, uint32_t requested_permissions,
    CefRefPtr<CefPermissionPromptCallback> callback) {
  // Chromium's "download multiple files" prompt (its DownloadRequestLimiter,
  // after a page's first download without a click). The CEF host has no
  // prompt UI, so every later export would wait on it forever. laufey's own
  // download policy gates each download instead (laufey_downloads.h: the
  // app's origins, a few save dialogs a window, each one asked), so the app's
  // origins are let through and any other origin is refused.
  if (requested_permissions == CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS) {
    uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
    bool ok =
        wid != 0 && laufey_common::DownloadPolicy::Instance().OriginAllowed(
                        wid, requesting_origin.ToString(), "");
    callback->Continue(ok ? CEF_PERMISSION_RESULT_ACCEPT
                          : CEF_PERMISSION_RESULT_DENY);
    return true;
  }
  // Chromium's Local Network Access prompt (CEF 136 named it
  // LOCAL_NETWORK_ACCESS, CEF 145 split it into LOCAL_NETWORK and
  // LOOPBACK_NETWORK, CEF 150 renamed the old bit
  // LOCAL_NETWORK_ACCESS_DEPRECATED). The CEF host has no prompt UI, so an
  // unanswered one holds the page's request forever.
#if CEF_API_ADDED(15000)
  constexpr uint32_t kLocalNetworkAccessBit =
      CEF_PERMISSION_TYPE_LOCAL_NETWORK_ACCESS_DEPRECATED;
#else
  constexpr uint32_t kLocalNetworkAccessBit =
      CEF_PERMISSION_TYPE_LOCAL_NETWORK_ACCESS;
#endif
  constexpr uint32_t kLocalNetwork = kLocalNetworkAccessBit |
                                     CEF_PERMISSION_TYPE_LOCAL_NETWORK |
                                     CEF_PERMISSION_TYPE_LOOPBACK_NETWORK;
  switch (laufey_common::DecideLocalNetworkPrompt(
      requesting_origin.ToString(), requested_permissions, kLocalNetwork,
      laufey_schemes::Declared())) {
    case laufey_common::LocalNetworkPromptDecision::kAccept:
      callback->Continue(CEF_PERMISSION_RESULT_ACCEPT);
      return true;
    case laufey_common::LocalNetworkPromptDecision::kDeny:
      callback->Continue(CEF_PERMISSION_RESULT_DENY);
      return true;
    case laufey_common::LocalNetworkPromptDecision::kDefault:
      break;
  }
  // A microphone or camera prompt only comes here for a request that went
  // around OnRequestMediaAccessPermission, which decides every getUserMedia:
  // refused, never Chrome's prompt.
  if (requested_permissions &
      (CEF_PERMISSION_TYPE_CAMERA_STREAM | CEF_PERMISSION_TYPE_MIC_STREAM)) {
    callback->Continue(CEF_PERMISSION_RESULT_DENY);
    return true;
  }
  return false;
}

bool LaufeyHandler::OnRequestMediaAccessPermission(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
    const CefString& requesting_origin, uint32_t requested_permissions,
    CefRefPtr<CefMediaAccessCallback> callback) {
  if (!callback)
    return true;
  uint32_t kinds = 0;
  if (requested_permissions & CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE)
    kinds |= LAUFEY_MEDIA_CAPTURE_MICROPHONE;
  if (requested_permissions & CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE)
    kinds |= LAUFEY_MEDIA_CAPTURE_CAMERA;
  if (requested_permissions &
      ~static_cast<uint32_t>(CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE |
                             CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE))
    kinds |= laufey_common::kMediaCaptureOther;
  // The asking document: the origin Chromium names, which must be its
  // frame's. Chromium names the embedding (top-level) origin for a sub-frame
  // the device is delegated to (`<iframe allow="microphone">`), so the frame's
  // own URL is what tells a cross-origin sub-frame apart; with no frame to
  // check, the request is refused. The top-level document's from the main
  // frame.
  std::string requesting =
      laufey_common::OriginOfUrl(requesting_origin.ToString());
  if (!frame || !frame->IsValid() ||
      laufey_common::OriginOfUrl(frame->GetURL().ToString()) != requesting)
    requesting = laufey_common::kOpaqueOrigin;
  std::string top = laufey_common::kOpaqueOrigin;
  CefRefPtr<CefFrame> main = browser ? browser->GetMainFrame() : nullptr;
  if (main && main->IsValid())
    top = laufey_common::OriginOfUrl(main->GetURL().ToString());
  // A browser that is no laufey window (DevTools) has id 0: nothing grants
  // it anything but the launch file, and the runtime is never asked for it.
  uint32_t wid = RuntimeLoader::GetInstance()->GetLaufeyIdForBrowser(browser);
  if (wid == 0)
    top = laufey_common::kOpaqueOrigin;
  const uint32_t granted = requested_permissions;
  laufey_common::MediaCaptureRequests::Instance().Request(
      wid, top, requesting, kinds,
      [callback, granted, browser, top](bool allow) {
        // On TID_UI. A grant stands only while the browser's top-level
        // document is still of the origin the request was made for.
        CefPostTask(TID_UI, base::BindOnce(
                                [](CefRefPtr<CefMediaAccessCallback> cb,
                                   CefRefPtr<CefBrowser> b, std::string origin,
                                   uint32_t mask, bool ok) {
                                  std::string current =
                                      laufey_common::kOpaqueOrigin;
                                  CefRefPtr<CefFrame> main =
                                      ok && b ? b->GetMainFrame() : nullptr;
                                  if (main && main->IsValid())
                                    current = laufey_common::OriginOfUrl(
                                        main->GetURL().ToString());
                                  if (laufey_common::MediaCaptureGrantStands(
                                          ok, origin, current))
                                    cb->Continue(mask);
                                  else
                                    cb->Cancel();
                                },
                                callback, browser, top, granted, allow));
      });
  return true;
}

bool LaufeyHandler::OnChromeCommand(
    CefRefPtr<CefBrowser> /*browser*/, int command_id,
    cef_window_open_disposition_t /*disposition*/) {
  // Handled (= dropped) only while DevTools are off.
  return !laufey_common::LaunchInspectable() &&
         LaufeyIsDevToolsCommand(command_id);
}

void LaufeyHandler::OnBeforeContextMenu(
    CefRefPtr<CefBrowser> /*browser*/, CefRefPtr<CefFrame> /*frame*/,
    CefRefPtr<CefContextMenuParams> /*params*/, CefRefPtr<CefMenuModel> model) {
  if (laufey_common::LaunchInspectable() || !model)
    return;
  for (size_t i = model->GetCount(); i > 0; i--) {
    int id = model->GetCommandIdAt(i - 1);
    if (LaufeyIsDevToolsCommand(id))
      model->RemoveAt(i - 1);
  }
  // Drop a separator left dangling at the end.
  size_t count = model->GetCount();
  if (count > 0 && model->GetTypeAt(count - 1) == MENUITEMTYPE_SEPARATOR)
    model->RemoveAt(count - 1);
}

bool LaufeyHandler::OnContextMenuCommand(
    CefRefPtr<CefBrowser> /*browser*/, CefRefPtr<CefFrame> /*frame*/,
    CefRefPtr<CefContextMenuParams> /*params*/, int command_id,
    EventFlags /*event_flags*/) {
  return !laufey_common::LaunchInspectable() &&
         LaufeyIsDevToolsCommand(command_id);
}

void LaufeyApp::OnContextInitialized() {
  CEF_REQUIRE_UI_THREAD();

  // No DNS-over-HTTPS connections of its own (app.h).
  LaufeySecureDnsOff();

  // Create the handler and keep it alive for the lifetime of the app.
  // Backend_CreateWindow uses LaufeyHandler::GetInstance() from the runtime
  // thread, so the handler must outlive this function scope.
  static CefRefPtr<LaufeyHandler> handler(new LaufeyHandler());

  if (!g_runtime_path.empty()) {
    if (!RuntimeLoader::GetInstance()->Load(g_runtime_path)) {
      std::cerr << "Failed to load runtime, exiting" << std::endl;
      // macOS runs [NSApp run], which CefQuitMessageLoop doesn't end: the
      // process stayed up with no window. LaufeyQuitMainLoop ends either.
      LaufeyQuitMainLoop();
      return;
    }
    // Defer Start() to the next message loop iteration. OnContextInitialized
    // runs during CefInitialize(), before CefRunMessageLoop() has started.
    // The runtime thread's Backend_CreateWindow posts CefPostTasks to the UI
    // thread and blocks until they complete — this deadlocks if the message
    // loop isn't running yet.
    CefPostTask(TID_UI, base::BindOnce(
                            []() { RuntimeLoader::GetInstance()->Start(); }));
  } else {
    // No runtime: create a default window for demo
    uint32_t laufey_id = RuntimeLoader::GetInstance()->AllocateWindowId();
    g_pending_laufey_ids.push(laufey_id);
    CefBrowserSettings browser_settings;
    CefRefPtr<CefBrowserView> browser_view = CefBrowserView::CreateBrowserView(
        handler, "https://example.com", browser_settings, nullptr, nullptr,
        nullptr);
    CefWindow::CreateTopLevelWindow(
        new LaufeyWindowDelegate(browser_view, laufey_id));
  }
}
