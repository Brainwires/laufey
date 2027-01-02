// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on CEF (API 58): an Alloy-style CefBrowserView laid over a
// window as a CEF Views overlay (CefWindow::AddOverlayView, custom docking),
// with a CefClient of its own (child_webview.cc) and a CefRequestContext per
// partition. See docs/webviews.md.
//
// Every function but Capabilities runs on the CEF UI thread (runtime_loader.cc
// hops there).

#ifndef LAUFEY_CEF_CHILD_WEBVIEW_H_
#define LAUFEY_CEF_CHILD_WEBVIEW_H_

#include <cstdint>
#include <string>
#include <vector>

#include "include/cef_browser.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "laufey.h"
#include "laufey_webview.h"
#include "laufey_webview_clear.h"

namespace laufey_cef_child_webview {

// The key a child browser's extra_info carries, so the renderer never gives
// it the bridge (render_process_handler.cc).
constexpr const char kExtraInfoKey[] = "laufey_child_webview";

// LAUFEY_WEBVIEW_CAP_* plus the engine. Any thread.
uint32_t Capabilities();

// Creates a view in `window` (the laufey window `window_id`) over
// `page_view` (its page's browser view). Returns the id, or 0 with
// `*status_out` set.
uint32_t Create(uint32_t window_id, CefRefPtr<CefWindow> window,
                CefRefPtr<CefBrowserView> page_view,
                const laufey_common::WebViewOptions& options,
                laufey_webview_event_fn on_event, void* user_data,
                int32_t* status_out);
bool SetBounds(uint32_t id, double x, double y, double width, double height);
bool SetVisible(uint32_t id, bool visible);
int32_t Navigate(uint32_t id, const std::string& url);
bool Command(uint32_t id, int32_t command);
// Empty for an unknown id.
std::string State(uint32_t id);
void Evaluate(uint32_t id, const std::string& script,
              laufey_webview_eval_fn callback, void* user_data);
// `scale`: output pixels per CSS pixel; 0: the display's device pixels.
void Capture(uint32_t id, int32_t format, int32_t quality, double scale,
             laufey_webview_capture_fn callback, void* user_data);
// Orders the window's views bottom to top (macOS only; false elsewhere).
bool Restack(uint32_t window_id, const std::vector<uint32_t>& bottom_to_top);
bool Close(uint32_t id);
bool SetZoom(uint32_t id, double factor);
double GetZoom(uint32_t id);  // 0: unknown id
bool Find(uint32_t id, const std::string& text, uint32_t flags);
bool StopFind(uint32_t id);
int32_t OpenDevTools(uint32_t id);
bool Print(uint32_t id);
// Replaces the view's "forwardKeys" (canonical forms).
bool SetForwardKeys(uint32_t id, const std::vector<std::string>& keys);
// API 59 (laufey.h webview_download_control / webview_permission_respond):
// the trampoline checked the action and SAVE's path. UI thread.
int32_t DownloadControl(uint32_t id, uint32_t download_id, int32_t action,
                        const std::string& path);
int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow);
// API 65 (laufey.h webview_clear_data; the caller checked the request). UI
// thread; `done` fires exactly once (on the UI thread).
void ClearData(const laufey_common::WebViewClearRequest& request,
               laufey_webview_clear_data_fn done, void* user_data);
// API 66 (laufey.h webview_content_rules_*): the LAUFEY_CONTENT_RULE_*
// actions laufey's matcher enforces here (all of them; WebSockets are not
// seen). The views read ContentRules per request: nothing to apply. Any
// thread.
uint32_t ContentRuleActions();
// The window is closing: close its views (each fires CLOSED).
void CloseAllForWindow(uint32_t window_id);
// The window is about to close (its CanClose, after the close-requested
// negotiation): closes its views and returns true while any of their
// browsers is still closing, in which case the window is closed again once
// the last one has (CEF closes a window's browsers before the window).
bool CloseBeforeWindow(uint32_t window_id, CefRefPtr<CefWindow> window);
// The window resized (its layout changed): its views are placed again (a
// popup's view keeps filling it). UI thread.
void RelayoutForWindow(uint32_t window_id);
// A mouse press at the screen point (`x`, `y` in pixels) with the primary
// modifier (Ctrl) / Shift held and the middle button or not (the Windows
// mouse hook, the Linux XI2 monitor): when it lands on a shown child web
// view, the view keeps it, for the popup / new-tab request the click may
// cause (Chromium's disposition is checked against it). UI thread.
void NoteMousePress(int x, int y, bool middle, bool primary, bool shift);
// Whether the screen point (`x`, `y` in pixels) is over a shown child web
// view: the window's mouse monitors (main_windows.cc's hook, main_linux.cc's
// XI2) leave such events to the view's page (API 58). UI thread.
bool CoversScreenPixel(int x, int y);
#if defined(__APPLE__)
// runtime_loader_mac.mm's keyUp monitor: a keyup in `ns_window` (an
// NSWindow*); true when it was a held forwarded key's (the event is then
// dropped). Main (UI) thread.
bool MacKeyUp(void* ns_window, const std::string& code, bool alt, bool ctrl,
              bool meta, bool shift);
// The app was deactivated: every held forwarded key is released.
void MacAppDeactivated();
// The macOS mouse monitor's NoteMousePress: a press in `ns_window` (an
// NSWindow*, a child web view's overlay) with Command / Shift held. Main
// (UI) thread.
void MacNoteMousePress(void* ns_window, bool middle, bool command, bool shift);
#endif

// API 69: extended browser capabilities.
uint32_t CapabilitiesEx();
int32_t LoadFile(uint32_t id, const std::string& file_url,
                 const std::string& read_access_url);
int32_t GetSecurityInfo(uint32_t id, laufey_webview_eval_fn callback,
                        void* user_data);
int32_t CertErrorRespond(uint32_t id, uint64_t request_id, bool allow);
int32_t TerminateProcess(uint32_t id);
int32_t GetProcessInfo(uint32_t id, laufey_webview_eval_fn callback,
                       void* user_data);
int32_t SetPrivacyPolicy(const std::string& partition,
                         const laufey_common::WebViewPrivacyPolicy& policy,
                         laufey_webview_eval_fn callback, void* user_data);
int32_t SetInspectable(uint32_t id, bool inspectable);
int32_t IsInspectable(uint32_t id);
int32_t PrintToPdf(uint32_t id, const laufey_common::WebViewPdfOptions& opts,
                   laufey_webview_capture_fn callback, void* user_data);

// API 71: Wave 2 media controls & Wave 3 native CDP.
int32_t SetMuted(uint32_t id, bool muted);
int32_t IsMuted(uint32_t id);
int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data);
int32_t CdpSend(uint32_t id, const std::string& method,
                const std::string& params_json, laufey_webview_eval_fn callback,
                void* user_data);
int32_t CdpSubscribe(uint32_t id, const std::string& event_name);
int32_t CdpUnsubscribe(uint32_t id, const std::string& event_name);

// API 72: tab suspension, extended capture & cookies.
int32_t SetSuspended(uint32_t id, bool suspended,
                     laufey_webview_eval_fn callback, void* user_data);
int32_t IsSuspended(uint32_t id);
int32_t CaptureEx(uint32_t id, const laufey_common::WebViewCaptureOptions& opts,
                  laufey_webview_capture_fn callback, void* user_data);
int32_t ListCookies(const std::string& partition, const std::string& domain,
                    laufey_webview_eval_fn callback, void* user_data);
int32_t DeleteCookie(const std::string& partition,
                     const laufey_common::WebViewDeleteCookieRequest& req,
                     laufey_webview_eval_fn callback, void* user_data);

// API 74: programmatic URL download through CEF's download handler pipeline.
int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& options_json);

}  // namespace laufey_cef_child_webview

// Shows a message dialog for window `window_id` (runtime_loader.cc's
// show_message_dialog), for "permissions": "ask".
uint32_t LaufeyShowMessageDialogForWindow(
    uint32_t window_id, const laufey_message_dialog_options_t* options,
    laufey_message_dialog_result_fn callback, void* user_data);

// runtime_loader.cc ("allowPopups": "window"): opens a laufey window for a
// popup, as create_window does but at once on the UI thread (a blank page,
// `geometry`'s content size and position, shown, its title left to the
// popup's page). Returns its id with the CefWindow and its page's
// CefBrowserView, or 0 (the app is quitting). UI thread.
uint32_t LaufeyCefCreatePopupWindow(
    const laufey_common::WebViewPopupGeometry& geometry,
    CefRefPtr<CefWindow>* window_out, CefRefPtr<CefBrowserView>* page_out);
// runtime_loader.cc: close_window for a popup's window (its Browser closes;
// before the Browser exists, the window itself). UI thread.
void LaufeyCefClosePopupWindow(uint32_t window_id);

#if defined(__APPLE__)
// runtime_loader_mac.mm: the Command / Shift keys held now.
void LaufeyCefHeldModifiersMac(bool* command, bool* shift);
// runtime_loader_mac.mm: orders the overlay windows holding `browser_views`
// (each a browser's NSView) above the window `window_id`, bottom to top.
// runtime_loader_mac.mm: makes the overlay window holding `browser_view` (a
// browser's NSView) the key window, and the view its first responder.
void LaufeyCefFocusOverlayMac(void* browser_view);
// runtime_loader_mac.mm: the overlay window holding `browser_view` gives up
// the keyboard; its parent (the laufey window) is made key again when the
// overlay was, without activating the app.
void LaufeyCefBlurOverlayMac(void* browser_view);
// runtime_loader_mac.mm: the NSWindow* holding `browser_view`, or nullptr.
void* LaufeyCefOverlayWindowMac(void* browser_view);
// runtime_loader_mac.mm: installs (once) the keyUp monitor and the
// app-deactivation observer that feed MacKeyUp / MacAppDeactivated.
void LaufeyCefEnsureKeyUpMonitorMac();
bool LaufeyCefRestackOverlaysMac(uint32_t window_id,
                                 const std::vector<void*>& browser_views);
// runtime_loader_mac.mm: [NSApp.mainMenu performKeyEquivalent:] for
// `ns_event` (an NSEvent*); true when a menu item took it.
bool LaufeyCefMainMenuKeyEquivalentMac(void* ns_event);
#endif

#endif  // LAUFEY_CEF_CHILD_WEBVIEW_H_
