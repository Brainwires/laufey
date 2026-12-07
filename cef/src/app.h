// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#ifndef LAUFEY_APP_H_
#define LAUFEY_APP_H_

#include <cctype>
#include <cstdlib>
#include <functional>
#include <list>
#include <map>
#include <set>
#include <queue>
#include <string>
#include <vector>

#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_command_handler.h"
#include "include/cef_command_line.h"
#include "include/cef_context_menu_handler.h"
#include "include/cef_download_handler.h"
#include "include/cef_jsdialog_handler.h"
#include "include/cef_permission_handler.h"
#include "include/cef_request_handler.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"

#if defined(__APPLE__)
#include "laufey_cef_keychain.h"
#endif

extern std::string g_runtime_path;

// Default CEF log severity for CefSettings.log_severity.
//
// Chromium continuously logs ERROR/WARNING lines that are irrelevant to an
// embedded webview app and not actionable by the app developer: GCM
// registration failures (`registration_request.cc ... PHONE_REGISTRATION_ERROR`
// / `DEPRECATED_ENDPOINT`), on-device model service disconnects
// (`on_device_model/...`), xdg desktop-portal "Request cancelled by user",
// long-running `CompositorAnimationObserver` warnings, "Unable to get gpu
// adapter", etc. Targeted `--disable-*` switches can't cover all of them (the
// portal and compositor messages aren't feature-gated), so raise the log floor
// to FATAL by default to hide the noise — matching what Electron production
// apps do. Set LAUFEY_CEF_LOG_SEVERITY to restore output while debugging:
// verbose | debug | info | warning | error | fatal | disable | default.
inline cef_log_severity_t LaufeyCefLogSeverity() {
  const char* env = getenv("LAUFEY_CEF_LOG_SEVERITY");
  if (!env || !*env) {
    return LOGSEVERITY_FATAL;
  }
  std::string v(env);
  for (char& c : v) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (v == "verbose")
    return LOGSEVERITY_VERBOSE;
  if (v == "debug")
    return LOGSEVERITY_DEBUG;
  if (v == "info")
    return LOGSEVERITY_INFO;
  if (v == "warning")
    return LOGSEVERITY_WARNING;
  if (v == "error")
    return LOGSEVERITY_ERROR;
  if (v == "fatal")
    return LOGSEVERITY_FATAL;
  if (v == "disable")
    return LOGSEVERITY_DISABLE;
  if (v == "default")
    return LOGSEVERITY_DEFAULT;
  return LOGSEVERITY_FATAL;
}

// Wayland app_id / X11 WM_CLASS for the app's windows. Read at startup from
// LAUFEY_APP_ID or the launch file's "appId" (laufey_launch_config.h),
// falling back to LAUFEY_APP_NAME. Empty leaves the
// CEF/Chromium default (the backend binary name). On Wayland the compositor
// keys the taskbar/overview icon off this app_id matching an installed
// `<app_id>.desktop`, so it must equal the desktop file's id for the icon to
// show.
extern std::string g_app_id;

// With a persistent profile (LAUFEY_DATA_DIR / LAUFEY_APP_ID), CEF's process
// singleton allows one instance per root_cache_path: a second launch hands its
// arguments to the running instance and exits from CefInitialize.
//
// Called from each platform's OnAlreadyRunningAppRelaunch in the running
// instance. Returns true (handled) so CEF doesn't open a default Chrome-style
// window; the relaunch is otherwise ignored. It is only a fallback: with
// single-instance mode on (docs/deep-links.md) a second launch forwards its
// arguments and exits in main() before CefInitialize, so CEF's own singleton
// never sees it.
bool LaufeyHandleAlreadyRunningAppRelaunch();

// Single-instance delivery (laufey_single_instance.h): installs the UI hooks
// that post forwarded launches to the CEF UI thread and bring the app's
// first visible window to the front. Call after CefInitialize succeeded; call
// LaufeyClearSecondInstanceHooks before CefShutdown.
void LaufeyInstallSecondInstanceHooks();
void LaufeyClearSecondInstanceHooks();

// Called in the launching process when CefInitialize fails; explains the
// "another instance owns this profile" case on stderr.
void LaufeyReportCefInitializeFailure(const std::string& root_cache_path);

// Open `url` in the user's default OS browser. Implemented per platform in
// main_mac.mm / main_windows.cc / main_linux.cc. Used to honor the external
// link redirect policy (laufey_external_links.h).
void LaufeyOpenExternalURL(const std::string& url);

// Queue of laufey window IDs waiting for OnAfterCreated to fire.
// Push before CreateBrowserView, pop in OnAfterCreated.
// Both happen on the UI thread so no synchronization needed.
extern std::queue<uint32_t> g_pending_laufey_ids;

// Shows a laufey window (show(), focus()). A window created hidden
// (LAUFEY_WINDOW_FLAG_HIDDEN) is not shown at creation, so its first show is
// the reveal a visible creation would have done: on macOS it also brings the
// window in front of the active app, unless it is a non-activating panel.
// UI thread only.
void LaufeyShowCefWindow(CefRefPtr<CefWindow> window, uint32_t laufey_id);

class LaufeyWindowDelegate : public CefWindowDelegate {
 public:
  LaufeyWindowDelegate(CefRefPtr<CefBrowserView> browser_view,
                       uint32_t laufey_id, uint32_t flags = 0)
      : browser_view_(browser_view), laufey_id_(laufey_id), flags_(flags) {}

  void OnWindowCreated(CefRefPtr<CefWindow> window) override;
  void OnWindowDestroyed(CefRefPtr<CefWindow> window) override;
  // Closes the window's child web views (API 58) as it closes.
  void OnWindowClosing(CefRefPtr<CefWindow> window) override;
  bool CanClose(CefRefPtr<CefWindow> window) override;
  CefSize GetPreferredSize(CefRefPtr<CefView> view) override;
  // Size constraints (API 38): what set_window_size_constraints stored.
  CefSize GetMinimumSize(CefRefPtr<CefView> view) override;
  CefSize GetMaximumSize(CefRefPtr<CefView> view) override;
  // Window-state events (API 38): both can follow a maximize, minimize,
  // restore or fullscreen change.
  void OnWindowBoundsChanged(CefRefPtr<CefWindow> window,
                             const CefRect& new_bounds) override;
  // Its child web views are placed again (a popup's keeps filling it).
  void OnLayoutChanged(CefRefPtr<CefView> view,
                       const CefRect& new_bounds) override;
  void OnWindowFullscreenTransition(CefRefPtr<CefWindow> window,
                                    bool is_completed) override;

  // Frameless windows (LAUFEY_WINDOW_FLAG_FRAMELESS) drop the title bar and
  // standard window buttons.
  bool IsFrameless(CefRefPtr<CefWindow> window) override;
  // Non-activating panels (LAUFEY_WINDOW_FLAG_NO_ACTIVATE) accept the first
  // click without the app having to activate first, so a tray popover can be
  // interacted with while the previously-focused app keeps focus.
  cef_state_t AcceptsFirstMouse(CefRefPtr<CefWindow> window) override;

#if defined(_WIN32) || defined(__linux__)
  // The app menu's accelerators (API 41; views_menu.h).
  bool OnAccelerator(CefRefPtr<CefWindow> window, int command_id) override;
#endif

#if defined(__linux__)
  // CEF Views reports activation on both X11 and Wayland. Use this instead of
  // the X11-only XI2 monitor so focus events work with either Ozone backend.
  void OnWindowActivationChanged(CefRefPtr<CefWindow> window,
                                 bool active) override;

  // Advertise the Wayland app_id / X11 WM_CLASS (from g_app_id) so window
  // managers can attribute the right `.desktop` file — and therefore the right
  // taskbar/overview icon — to our windows. Without this the app_id defaults to
  // the backend binary name and Wayland shows a generic placeholder icon.
  bool GetLinuxWindowProperties(CefRefPtr<CefWindow> window,
                                CefLinuxWindowProperties& properties) override;
#endif

 private:
  CefRefPtr<CefBrowserView> browser_view_;
  uint32_t laufey_id_ = 0;
  uint32_t flags_ = 0;
  IMPLEMENT_REFCOUNTING(LaufeyWindowDelegate);
};

// DevTools gating (API 40; app.cc). With LAUFEY_INSPECTABLE=0 /
// "inspectable": false, DevTools are off for the whole process:
//   - the remote-debugging switches are stripped from the browser process's
//     command line (and settings.remote_debugging_port is never set);
//   - LaufeyHandler swallows Chrome's DevTools commands (F12,
//     Ctrl/Cmd+Shift+I / J / C, Cmd+Option+I / J / C) and drops the context
//     menu's Inspect items;
//   - open_devtools is a no-op.
// Chromium's "devtools.availability" preference is NOT used: it also refuses
// the in-process DevTools protocol client that print_to_pdf drives
// (ExecuteDevToolsMethod), so PDFs would break.
void LaufeyApplyInspectableToCommandLine(
    CefRefPtr<CefCommandLine> command_line);
// A deep-link launch (a URL among the process's positional arguments, see
// laufey_launch_args.h) drops every Chromium switch its own command line
// carried before "--": an allow-list that is empty, since a link-started app
// needs none. Registrations run `"<exe>" -- "%1"`, which Chromium's parser
// already stops at; this covers an older registration without the "--".
// Uses the arguments the host recorded with laufey_common::SetProcessArgs (a
// no-op where it recorded none). Browser process only.
void LaufeyStripDeepLinkSwitches(CefRefPtr<CefCommandLine> command_line);
// No network requests of laufey's own (laufey_cef_network_quiet.h): adds
// the Chrome features that contact Google unasked to --disable-features
// (except one the command line's --enable-features names), unless the
// command line sets one, a --gaia-url Chromium refuses to connect to, and
// --disable-component-update unless it configures the component updater
// (--component-updater). It also re-adds CEF's own default disabled
// features (CefOwnDisabledFeatures), which a deep-link launch's strip drops
// with the command line's --disable-features, and the features the host turns
// off for its own correctness (CefHostDisabledFeatures: macOS's code-signing
// clone of the app bundle). Browser process only.
void LaufeyApplyNetworkQuietDefaults(CefRefPtr<CefCommandLine> command_line);
#if defined(__linux__)
// Linux: copies the Hunspell dictionaries of the profile's spellcheck
// languages into <root_cache_path>/Dictionaries from the bundled folders
// (LAUFEY_SPELLCHECK_DICTIONARIES, then "dictionaries" beside the host
// executable), then keeps only the languages whose dictionary is there, so
// Chromium never downloads one from Google. Before the first browser; UI
// thread.
void LaufeyKeepLocalSpellcheckDictionaries(const std::string& root_cache_path);
#endif
// Chrome's secure DNS mode (a local-state preference; "off", "automatic" or
// "secure"). Chrome's default, "automatic", upgrades the system resolver to
// its provider's DNS-over-HTTPS server when that resolver is a known DoH
// provider's (8.8.8.8, 1.1.1.1, ...), and then probes and queries that
// server: connections the app never asked for. No switch or feature turns it
// off; only this preference (or the DnsOverHttpsMode policy) does.
inline constexpr char kLaufeySecureDnsModePref[] = "dns_over_https.mode";
inline constexpr char kLaufeySecureDnsModeOff[] = "off";
// Sets the secure DNS mode to off (docs/backends.md, "No network requests of
// its own"), so the host makes no DNS-over-HTTPS connection of its own; the
// system resolver answers every lookup. Kept in Local State, so later
// launches start with it off. First thing in OnContextInitialized, before
// any browser and before Chrome's DoH probes start; UI thread.
void LaufeySecureDnsOff();
// Whether DevTools can be reached in this process: inspectable, or a
// remote-debugging switch present on the browser process's command line
// despite it (read back from CEF's global command line). UI thread.
bool LaufeyDevToolsReachable();
// Whether a command id is one of Chrome's DevTools / Inspect commands.
bool LaufeyIsDevToolsCommand(int command_id);

// The file paths of the external drag over a window, read from the OS's own
// drag data: on X11 the XDND source's text/uri-list (XdndSelection,
// drag_paths_linux.cc), on Windows the OLE drag's CF_HDROP
// (drag_paths_win.cc), on macOS the drag pasteboard (drag_paths_mac.mm).
// Empty when no files are being dragged, or where there is no such source
// to ask (Wayland). Needed because laufey's browsers are of the Chrome
// runtime style, and CEF calls CefDragHandler::OnDragEnter only for
// Alloy-style ones, so that hook never sees the drag. UI thread; on X11 it
// may wait up to a second for the source.
std::vector<std::string> LaufeyNativeDragFilePaths();

#if defined(_WIN32)
// Windows: wraps the drop target Chromium registered on a CEF window, so the
// files of an OLE drag over it are recorded for LaufeyNativeDragFilePaths
// (cef/src/drag_paths_win.cc). Once per window; UI thread.
void LaufeyHookWindowDropTarget(HWND hwnd);

// Windows: while a native modal loop runs on the UI thread (a context or tray
// menu's TrackPopupMenu), keeps the keys and clicks waiting for it from being
// taken by Chromium's message pump, which would hand them to the page
// instead (cef/src/modal_loop_input_win.cc). Told about the outermost loop's
// start (true) and end (false) by the native modal loop hook; UI thread.
void LaufeyGuardModalLoopInput(bool entering);
#endif

class LaufeyHandler : public CefClient,
                      public CefLifeSpanHandler,
                      public CefDisplayHandler,
                      public CefKeyboardHandler,
                      public CefDragHandler,
                      public CefJSDialogHandler,
                      public CefDownloadHandler,
                      public CefCommandHandler,
                      public CefContextMenuHandler,
                      public CefPermissionHandler,
                      public CefLoadHandler,
                      public CefRequestHandler {
 public:
  LaufeyHandler();
  ~LaufeyHandler() override;

  static LaufeyHandler* GetInstance();

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override {
    return this;
  }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override {
    return this;
  }
  CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override {
    return this;
  }
  CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override {
    return this;
  }
  CefRefPtr<CefDragHandler> GetDragHandler() override {
    return this;
  }
  CefRefPtr<CefCommandHandler> GetCommandHandler() override {
    return this;
  }
  CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override {
    return this;
  }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override {
    return this;
  }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override {
    return this;
  }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override {
    return this;
  }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override {
    return this;
  }

  // A frame's document committed (CEF calls this from DidFinishNavigation,
  // once the browser has taken in the commit): its body, held by the custom
  // scheme handler, may go to the renderer (laufey_cef_commit_gate.h).
  void OnLoadStart(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                   TransitionType transition_type) override;

  // A window's main frame finished loading a document: the page load event
  // (set_page_load_handler, API 27), which a window created hidden is
  // revealed from. Not for the about:blank every browser starts on, which is
  // no content to reveal (WebKitGTK and WebView2 start with no load at all).
  // A navigation that fails shows Chromium's error page, whose load counts.
  void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                 int httpStatusCode) override;

  // The navigation guard (API 48, laufey_navigation_guard.h): a main-frame
  // navigation of a laufey window (and each of its server redirects) to an
  // origin the window may not load is cancelled, and an http(s) destination
  // opens in the OS browser. Sub-frames are left to the page's CSP; a
  // browser that is no laufey window (DevTools) is not checked.
  bool OnBeforeBrowse(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                      CefRefPtr<CefRequest> request, bool user_gesture,
                      bool is_redirect) override;

  // Local Network Access: the embedder's own origins (its declared custom
  // schemes and "app") may reach loopback / private addresses; everyone
  // else is denied. See LocalNetworkPromptDecision in
  // laufey_scheme_registry.h. Other prompts keep the default handling.
  bool OnShowPermissionPrompt(
      CefRefPtr<CefBrowser> browser, uint64_t prompt_id,
      const CefString& requesting_origin, uint32_t requested_permissions,
      CefRefPtr<CefPermissionPromptCallback> callback) override;

  // getUserMedia (API 53; laufey_media_capture.h): refused for a sub-frame
  // of another origin and for screen capture, allowed for what the launch
  // file's "mediaCapture" grants, else asked of the runtime's handler (or
  // refused). Always handled, so Chrome's own prompt never shows; the
  // callback runs exactly once, on TID_UI.
  bool OnRequestMediaAccessPermission(
      CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
      const CefString& requesting_origin, uint32_t requested_permissions,
      CefRefPtr<CefMediaAccessCallback> callback) override;

  // DevTools off (API 40, LAUFEY_INSPECTABLE=0): Chrome's DevTools commands
  // (F12, Ctrl/Cmd+Shift+I / J / C, the app menu) are swallowed and the
  // context menu loses its Inspect items. See LaufeyApplyInspectable* below.
  bool OnChromeCommand(CefRefPtr<CefBrowser> browser, int command_id,
                       cef_window_open_disposition_t disposition) override;
  void OnBeforeContextMenu(CefRefPtr<CefBrowser> browser,
                           CefRefPtr<CefFrame> frame,
                           CefRefPtr<CefContextMenuParams> params,
                           CefRefPtr<CefMenuModel> model) override;
  bool OnContextMenuCommand(CefRefPtr<CefBrowser> browser,
                            CefRefPtr<CefFrame> frame,
                            CefRefPtr<CefContextMenuParams> params,
                            int command_id, EventFlags event_flags) override;

  // A drag entering a browser (API 39 file drops): remembers the dragged
  // files' native paths for that browser; the page's observer then reports
  // where the drag goes and the drop (see OnProcessMessageReceived). Never
  // cancels the drag.
  bool OnDragEnter(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefDragData> dragData,
                   DragOperationsMask mask) override;

  // Forward the page's `-webkit-app-region: drag` rectangles to the window so
  // those areas drag the OS window (used by the transparent-titlebar layout).
  void OnDraggableRegionsChanged(
      CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
      const std::vector<CefDraggableRegion>& regions) override;

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override;
  // `target="_blank"` / `window.open()` requests aren't seen by the page's
  // Navigation API listener; cancel the popup and open http(s) destinations in
  // the OS browser instead.
  bool OnBeforePopup(
      CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int popup_id,
      const CefString& target_url, const CefString& target_frame_name,
      CefLifeSpanHandler::WindowOpenDisposition target_disposition,
      bool user_gesture, const CefPopupFeatures& popupFeatures,
      CefWindowInfo& windowInfo, CefRefPtr<CefClient>& client,
      CefBrowserSettings& settings, CefRefPtr<CefDictionaryValue>& extra_info,
      bool* no_javascript_access) override;
  bool DoClose(CefRefPtr<CefBrowser> browser) override;
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override;

  void OnTitleChange(CefRefPtr<CefBrowser> browser,
                     const CefString& title) override;

  // Page-triggered downloads (`<a download>`, `Content-Disposition:
  // attachment`, blob exports; laufey_downloads.h): only from the app's
  // origins, saved where the user picks in the backend's save dialog;
  // dismissing it cancels the download.
  bool CanDownload(CefRefPtr<CefBrowser> browser, const CefString& url,
                   const CefString& request_method) override;
  bool OnBeforeDownload(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefDownloadItem> download_item,
                        const CefString& suggested_name,
                        CefRefPtr<CefBeforeDownloadCallback> callback) override;
  void OnDownloadUpdated(CefRefPtr<CefBrowser> browser,
                         CefRefPtr<CefDownloadItem> download_item,
                         CefRefPtr<CefDownloadItemCallback> callback) override;

  bool OnKeyEvent(CefRefPtr<CefBrowser> browser, const CefKeyEvent& event,
                  CefEventHandle os_event) override;

  bool OnJSDialog(CefRefPtr<CefBrowser> browser, const CefString& origin_url,
                  JSDialogType dialog_type, const CefString& message_text,
                  const CefString& default_prompt_text,
                  CefRefPtr<CefJSDialogCallback> callback,
                  bool& suppress_message) override;

  bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser> browser,
                            const CefString& message_text, bool is_reload,
                            CefRefPtr<CefJSDialogCallback> callback) override;

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                CefProcessId source_process,
                                CefRefPtr<CefProcessMessage> message) override;

  void CloseAllBrowsers(bool force_close);
  bool IsClosing() const {
    return is_closing_;
  }

 private:
  std::list<CefRefPtr<CefBrowser>> browser_list_;
  bool is_closing_ = false;
  // The file paths of the drag currently over each browser (by browser id),
  // from OnDragEnter. UI thread only.
  std::map<int, std::vector<std::string>> file_drag_paths_;
  // Browsers whose current drag the OS had no paths for: not asked again
  // (each lookup can block TID_UI, up to 1 s on X11) until the drag ends.
  std::set<int> file_drag_lookup_failed_;
  // Downloads refused or dismissed but not yet seen cancelled (UI thread):
  // OnDownloadUpdated cancels them (see OnBeforeDownload).
  std::set<uint32_t> cancelled_downloads_;
  // Handles a "laufey_file_drop" message from the page observer.
  void OnFileDropMessage(CefRefPtr<CefBrowser> browser,
                         CefRefPtr<CefListValue> args);

  IMPLEMENT_REFCOUNTING(LaufeyHandler);
};

class LaufeyApp : public CefApp, public CefBrowserProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override {
    return this;
  }

  void OnBeforeCommandLineProcessing(
      const CefString& process_type,
      CefRefPtr<CefCommandLine> command_line) override {
    // macOS: Chromium's mock keychain, unless this is a team-signed app with
    // an app id (laufey_cef_keychain.h). Chromium's own item, "Chromium Safe
    // Storage", has a name fixed at Chromium's build time and is shared by
    // every unbranded Chromium and CEF app; a team-signed app gets an item of
    // its own through the host's SecItem* interposers instead (renamed to
    // "<app id> Safe Storage", its profile migrated before CefInitialize,
    // main_mac.mm). Ad-hoc and unsigned builds, and a launch whose migration
    // failed, keep the mock keychain: a constant key, so platform_features
    // reports "cookieEncryption": "basic" there (runtime_loader.cc).
#if defined(__APPLE__)
    if (laufey_common::ProcessCefKeychainMode() ==
        laufey_common::CefKeychainMode::kMock)
      command_line->AppendSwitch("use-mock-keychain");
#else
    command_line->AppendSwitch("use-mock-keychain");
#endif

    // Silence Chromium's background networking. The GCM (Google Cloud
    // Messaging) client tries to register on startup and logs noisy
    // `registration_request.cc ... PHONE_REGISTRATION_ERROR` /
    // `DEPRECATED_ENDPOINT` errors that have nothing to do with the app. A
    // webview-embedding desktop app doesn't use GCM, the component updater,
    // safebrowsing auto-update, etc., so disable the lot (matches what
    // Electron/Puppeteer do). Only the browser process needs the switch; CEF
    // propagates it to subprocesses.
    if (process_type.empty()) {
      LaufeyStripDeepLinkSwitches(command_line);
      command_line->AppendSwitch("disable-background-networking");
      // What --disable-background-networking leaves: the Chrome services
      // that still contact Google at startup (laufey_cef_network_quiet.h).
      LaufeyApplyNetworkQuietDefaults(command_line);
      LaufeyApplyInspectableToCommandLine(command_line);
    }
  }

  void OnContextInitialized() override;

  bool OnAlreadyRunningAppRelaunch(
      CefRefPtr<CefCommandLine> command_line,
      const CefString& current_directory) override {
    return LaufeyHandleAlreadyRunningAppRelaunch();
  }

  // Register the custom "app" scheme plus every scheme declared with
  // --laufey-custom-schemes / LAUFEY_CUSTOM_SCHEMES (standard, secure,
  // fetch/CORS-enabled) so the in-process scheme handler can serve pages over
  // them like an https origin. Called early in every process; see
  // custom_schemes.h for why the list must come from the command line.
  void OnRegisterCustomSchemes(
      CefRawPtr<CefSchemeRegistrar> registrar) override;

  // Forward the declared custom schemes to renderer / utility processes so
  // they register the same set.
  void OnBeforeChildProcessLaunch(
      CefRefPtr<CefCommandLine> command_line) override;

#if defined(__APPLE__)
  // Drive CefDoMessageLoopWork from the main run loop (external_message_pump)
  // so the libdispatch main queue keeps draining — tray/status-item creation
  // and other dispatch_async(main_queue) work would otherwise never run under
  // CEF's own message loop.
  void OnScheduleMessagePumpWork(int64_t delay_ms) override;
#endif

 private:
  IMPLEMENT_REFCOUNTING(LaufeyApp);
};

#if defined(__APPLE__)
// Stop the [NSApp run] main loop (replaces CefQuitMessageLoop on macOS).
// Implemented in main_mac.mm.
void LaufeyQuitMainLoopMac();
#endif

// Ends the CEF backend's main loop on every platform. On macOS it stops
// [NSApp run] at once (LaufeyQuitMainLoopMac; the host drains after the loop).
// On Windows and Linux it first runs the pre-quit drain inside the loop
// (laufey_cef_window_drain.h: every window destroyed, then, when asked for,
// the renderer processes ended, at most about 5 s) and then calls
// CefQuitMessageLoop; a call while that runs does nothing. UI thread.
void LaufeyQuitMainLoop();

// A renderer process that hosts a page reported its process id (UI thread).
// The pre-quit drain waits for these, not for every renderer child.
void LaufeyNotePageRendererPid(int pid);
// Those process ids (the ones still running when the last was noted). UI
// thread.
std::vector<int> LaufeyPageRendererPids();

#if !defined(__APPLE__)
// Whether the pre-quit drain also waits for the renderer processes to end
// (laufey_cef_profile_lock.h; Windows, with a persistent profile). Before
// the loop runs.
void LaufeySetWaitForRenderersBeforeQuit(bool wait);
#endif

// The app's windows (LaufeyWindowDelegate) created and not yet destroyed. UI
// thread.
int LaufeyLiveWindowCount();

// The browser view of the live window with laufey id `laufey_id` (null for
// none). Unlike RuntimeLoader::GetBrowserForWindow it has the window from
// OnWindowCreated on, before its Browser is registered (OnAfterCreated), so a
// show or size the app asks for meanwhile still reaches it. UI thread.
CefRefPtr<CefBrowserView> LaufeyBrowserViewForId(uint32_t laufey_id);

// Before CefShutdown, once the loop has ended (macOS only: Windows and Linux
// drain inside the loop, LaufeyQuitMainLoop): runs CEF's UI-thread tasks
// (`pump`) until the app's windows have been destroyed (at most 2 s), and
// then a few more times. Chromium deletes a closed window's Browser in a task
// it posts when the window's close completes; one the stopped loop never ran
// is deleted inside CefShutdown instead (BrowserManagerService::Shutdown,
// under ProfileManager's teardown), where Chromium 156 reads freed memory in
// ~TabDragServiceImpl (SIGSEGV, about 1 quit in 5,600 on macOS x64). It
// first refuses new windows
// (laufey_common::MarkUiLoopEnding) and asks any window still open to close,
// and asks again when the 2 s run out: app code still running on the runtime
// thread may have opened one after the loop ended, or a creation may have
// been in flight (laufey_cef_window_drain.h). UI thread.
#if defined(__APPLE__)
void LaufeyDrainClosedWindowsBeforeShutdown(const std::function<void()>& pump);
#endif

// The app's own quit() (runtime_loader.cc): every window is closed and the
// loop ends, so the host goes on to the runtime's shutdown and CefShutdown.
// Any thread. The Linux host calls it for SIGTERM, SIGINT and SIGHUP.
void LaufeyRequestQuit();

// Window-state bookkeeping (API 38; runtime_loader.cc). Recheck reads the
// window's state back from CefWindow on the UI thread and reports a change;
// Schedule does that now and a few times over the next ~1.5 s, from any
// thread.
void CefRecheckWindowState(uint32_t window_id);
void CefScheduleWindowStateRecheck(uint32_t window_id);

#endif
