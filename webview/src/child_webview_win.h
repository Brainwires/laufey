// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on WebView2 (API 58): a second ICoreWebView2Controller laid
// over a window's page controller, in a profile of its own. Every function
// but Capabilities / NoteEnvironment runs on the UI thread (WebView2Backend
// hops there). See docs/webviews.md.
//
// Creation is asynchronous: Create registers the view (its id, its host
// window at the bounds) and returns at once; Start creates its controller
// once the window's own web view (and so its environment) is ready. Calls
// made before the controller exists are kept (bounds, visibility, the URL)
// or answered "not ready" (evaluate, capture).

#ifndef LAUFEY_CHILD_WEBVIEW_WIN_H_
#define LAUFEY_CHILD_WEBVIEW_WIN_H_

#include <windows.h>
// WebView2.h needs the COM / OLE declarations wrl.h brings in (as in
// webview_windows.cc).
#include <wrl.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "WebView2.h"
#include "laufey.h"
#include "laufey_webview.h"
#include "laufey_webview_clear.h"

namespace laufey_child_webview_win {

// LAUFEY_WEBVIEW_CAP_* plus the engine, or 0 when the WebView2 runtime has no
// profiles (ICoreWebView2Environment10). Any thread.
uint32_t Capabilities();

// Notes whether a window's environment has profiles, which then decides
// Capabilities. Any thread.
void NoteEnvironment(ICoreWebView2Environment* env);

// Whether views can be created from `env` (it has
// ICoreWebView2Environment10).
bool SupportsEnvironment(ICoreWebView2Environment* env);

// Registers a view over window `window_id` (its HWND `parent`) and returns its
// id, or 0 with `*status_out` set (NO_WINDOW, LIMIT, FAILED). No event fires
// before Start.
uint32_t Create(uint32_t window_id, HWND parent,
                const laufey_common::WebViewOptions& options,
                laufey_webview_event_fn on_event, void* user_data,
                int32_t* status_out);

// The window's web view is ready: creates the view's controller from `env`
// (the window's environment), laid out against `page` (the window's page
// controller). S_OK when started, or when the view is gone; otherwise the
// error, and the caller drops the view (Abandon) or fails it (Fail).
HRESULT Start(uint32_t id, ICoreWebView2Environment* env,
              ICoreWebView2Controller* page);

// The view could not be created: a LOAD "failed" event, then CLOSED.
void Fail(uint32_t id, const std::string& message);

// Forgets a view Create returned, without any event (its creation was refused
// before create_webview returned).
void Abandon(uint32_t id);

// A popup's view ("allowPopups": "window") keeps filling its window.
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
// Orders the window's views bottom to top.
bool Restack(const std::vector<uint32_t>& bottom_to_top);
// A popup's view closes its window too.
bool Close(uint32_t id);
// Replaces the view's "forwardKeys" (canonical forms).
bool SetForwardKeys(uint32_t id, const std::vector<std::string>& keys);

// Shows the OS save dialog over window `window_id` (WebView2Backend::
// ShowFileDialog): what SAVE_AS opens, as the "ask" policy of the window's
// own page does.
using SaveDialogShow = std::function<uint32_t(
    uint32_t window_id, const laufey_file_dialog_options_t* options,
    laufey_file_dialog_result_fn callback, void* user_data)>;
// Runs a task on the UI thread (the save dialog answers on laufey's I/O
// thread).
using UiPost = std::function<void(std::function<void()>)>;

// webview_download_control for a view created with "downloads": "app"
// (API 59): LAUFEY_WEBVIEW_OK, CLOSED, INVALID, UNSUPPORTED or FAILED.
int32_t DownloadControl(uint32_t id, uint32_t download_id, int32_t action,
                        const std::string& path, const SaveDialogShow& show,
                        const UiPost& post);
// webview_permission_respond for a view created with "permissions": "app"
// (API 59): LAUFEY_WEBVIEW_OK, CLOSED or INVALID.
int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow);

// webview_clear_data (API 65; the caller checked the request): through the
// profile of a live view of the partition, else (a persistent partition)
// through a windowless controller of its own made from `env` (a window's
// environment; null when none is ready). `done` fires exactly once, on the
// UI thread.
void ClearData(const laufey_common::WebViewClearRequest& request,
               ICoreWebView2Environment* env, laufey_webview_clear_data_fn done,
               void* user_data);

// API 66 (laufey.h webview_content_rules_*): the LAUFEY_CONTENT_RULE_*
// actions laufey's matcher enforces here (any thread), and every view's
// WebResourceRequested filter on while it has rule lists (UI thread).
uint32_t ContentRuleActions();
void ApplyContentRules();

// The window resized or changed its scale: lays its views out again.
void RelayoutForWindow(uint32_t window_id);
// The window is closing: closes its views (each fires CLOSED; a popup's view
// leaves its window to the close under way).
void CloseAllForWindow(uint32_t window_id);
// "allowPopups": "window": how a popup's view finds its new window's HWND
// (or nullptr). The backend sets it once; UI thread.
void SetWindowLookup(std::function<HWND(uint32_t window_id)> lookup);

// DevTools & Print (API 58/69) and extended browser capabilities (API 69).
int32_t OpenDevTools(uint32_t id);
bool Print(uint32_t id);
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

// API 71: Wave 2 media/PiP, Wave 3 native CDP, Wave 4 WebView2 extensions.
int32_t SetMuted(uint32_t id, bool muted);
int32_t IsMuted(uint32_t id);
int32_t TogglePip(uint32_t id, laufey_webview_eval_fn callback,
                  void* user_data);
int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data);
int32_t CdpSend(uint32_t id, const std::string& method,
                const std::string& params_json, laufey_webview_eval_fn callback,
                void* user_data);
int32_t CdpSubscribe(uint32_t id, const std::string& event_name);
int32_t CdpUnsubscribe(uint32_t id, const std::string& event_name);
int32_t ExtensionLoad(const std::string& partition, const std::string& path,
                      laufey_webview_eval_fn callback, void* user_data);
int32_t ExtensionList(const std::string& partition,
                      laufey_webview_eval_fn callback, void* user_data);
int32_t ExtensionSetEnabled(const std::string& partition,
                            const std::string& extension_id, bool enabled,
                            laufey_webview_eval_fn callback, void* user_data);
int32_t ExtensionRemove(const std::string& partition,
                        const std::string& extension_id,
                        laufey_webview_eval_fn callback, void* user_data);

// API 72: tab suspension, extended capture, cookies & Windows SMTC Now Playing.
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
int32_t SetNowPlaying(uint32_t id,
                      const laufey_common::WebViewNowPlayingFields& meta);

// API 74: programmatic URL download through the view's DownloadStarting
// pipeline.
int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& options_json);

}  // namespace laufey_child_webview_win

#endif  // LAUFEY_CHILD_WEBVIEW_WIN_H_
