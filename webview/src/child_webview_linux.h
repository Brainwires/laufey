// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on WebKitGTK (API 58): a second WebKitWebView laid over a
// window's page WebKitWebView, as a child of the GtkOverlay that holds the
// page. Every function but Capabilities runs on the GTK thread
// (WebKitGTKBackend hops there). See docs/webviews.md.

#ifndef LAUFEY_CHILD_WEBVIEW_LINUX_H_
#define LAUFEY_CHILD_WEBVIEW_LINUX_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "laufey.h"
#include "laufey_webview.h"
#include "laufey_webview_clear.h"

// GTK's own type, declared here so this header needs no GTK include.
typedef struct _GtkWidget GtkWidget;

namespace laufey_child_webview_linux {

// LAUFEY_WEBVIEW_CAP_* plus the engine. Any thread.
uint32_t Capabilities();

// Creates a view in `overlay` (the window's GtkOverlay*, whose main child is
// the page WebKitWebView) in `window_id`. Returns the id, or 0 with
// `*status_out` set.
uint32_t Create(uint32_t window_id, void* overlay,
                const laufey_common::WebViewOptions& options,
                laufey_webview_event_fn on_event, void* user_data,
                int32_t* status_out);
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
// API 59 (laufey.h webview_download_control / webview_permission_respond):
// the trampoline checked the action and SAVE's path.
int32_t DownloadControl(uint32_t id, uint32_t download_id, int32_t action,
                        const std::string& path);
int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow);
// API 65 (laufey.h webview_clear_data; the caller checked the request):
// clears the partition's website data manager, opening a persistent one
// only when its directory exists. `done` fires exactly once, on the GTK
// thread.
void ClearData(const laufey_common::WebViewClearRequest& request,
               laufey_webview_clear_data_fn done, void* user_data);
// API 66 (laufey.h webview_content_rules_*). The LAUFEY_CONTENT_RULE_*
// actions WebKitGTK enforces (all of them from 2.24; any thread).
// CompileContentRules compiles `json` (validated by laufey) with
// WebKitUserContentFilterStore as `identifier` and keeps the filter; `then`
// gets LAUFEY_WEBVIEW_OK, INVALID (WebKit refused it), FAILED or
// UNSUPPORTED with why, on the GTK thread. RemoveContentRules drops the
// filter (off every view) and its store entry. ApplyContentRules: each
// view's content manager holds the filters ContentRules assigns it now.
// GTK thread.
uint32_t ContentRuleActions();
void CompileContentRules(const std::string& identifier, const std::string& json,
                         std::function<void(int32_t, const std::string&)> then);
void RemoveContentRules(const std::string& identifier);
void ApplyContentRules();
// The window is closing: close its views (each fires CLOSED; a popup's view
// leaves its window to the close under way).
void CloseAllForWindow(uint32_t window_id);
// "allowPopups": "window": how a popup's view finds its new window's
// GtkOverlay (or nullptr). The backend sets it once; GTK thread.
void SetOverlayLookup(std::function<GtkWidget*(uint32_t window_id)> lookup);
// A key event's fields, whichever toolkit reported it (a GdkEventKey in
// GTK 3, a GtkEventControllerKey's arguments in GTK 4). `keycode` is the
// hardware keycode, `state` GDK's modifier mask, `time` the event's.
struct KeyPress {
  unsigned keyval;
  unsigned keycode;
  unsigned state;
  unsigned time;
};
// Whether `widget` is a child web view or inside one: its keys belong to that
// view's page, never to the window's own keyboard events. GTK thread.
bool OwnsWidget(GtkWidget* widget);
// The window's own key-press handler, before GtkWindow activates the
// window's accelerators: a keydown (GTK 3: a GdkEventKey*; GTK 4: a
// KeyPress*) in the view that holds
// `focus` (the window's focus widget) matching one of its "forwardKeys"
// marked '!' goes to the app as a forwarded KEY (true: the event is
// consumed). GTK thread.
bool TakeKeyBeforeMenu(GtkWidget* focus, void* event);
// Whether a pointer event (a GdkEvent*: button, motion, scroll; may be NULL
// in GTK 4, which answers false) reaching
// `window` lies over a shown child web view of it: an unhandled scroll or
// click a view passes up arrives with the window as its widget. GTK thread.
bool OwnsPointerEvent(GtkWidget* window, void* event);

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

// API 71: Wave 2 media controls (WebKitGTK).
int32_t SetMuted(uint32_t id, bool muted);
int32_t IsMuted(uint32_t id);
int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data);

// API 72: tab suspension, extended capture, cookies & Linux MPRIS2 Now Playing.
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

// API 74: programmatic URL download through WebKitGTK's download pipeline.
int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& options_json);

}  // namespace laufey_child_webview_linux

#endif  // LAUFEY_CHILD_WEBVIEW_LINUX_H_
