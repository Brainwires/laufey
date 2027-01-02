// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on WKWebView (API 58): a second WKWebView laid over a
// window's page WKWebView. Every function but Capabilities runs on the main
// thread (WKWebViewBackend hops there). See docs/webviews.md.

#ifndef LAUFEY_CHILD_WEBVIEW_MAC_H_
#define LAUFEY_CHILD_WEBVIEW_MAC_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "laufey.h"
#include "laufey_webview.h"
#include "laufey_webview_clear.h"

namespace laufey_child_webview_mac {

// LAUFEY_WEBVIEW_CAP_* plus the engine. Any thread.
uint32_t Capabilities();

// Creates a view over `page_view` (the window's page WKWebView, an NSView*)
// in `window_id`. Returns the id, or 0 with `*status_out` set.
uint32_t Create(uint32_t window_id, void* page_view,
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
// Orders the window's views bottom to top (the registry's stack order).
bool Restack(const std::vector<uint32_t>& bottom_to_top);
// A popup's view closes its window too.
bool Close(uint32_t id);
// Page zoom (pageZoom); GetZoom answers 0 for an unknown id.
bool SetZoom(uint32_t id, double factor);
double GetZoom(uint32_t id);
// Find in page (findString:withConfiguration:) with a FIND_RESULT event;
// StopFindInPage clears the match.
bool FindInPage(uint32_t id, const std::string& text, uint32_t flags);
bool StopFindInPage(uint32_t id);
// OK, NOT_ALLOWED (the app's DevTools are off), CLOSED or UNSUPPORTED.
int32_t OpenDevTools(uint32_t id);
// The OS print dialog, as a sheet on the window (returns once it started).
bool Print(uint32_t id);
// Replaces the view's "forwardKeys" (canonical forms).
bool SetForwardKeys(uint32_t id, const std::vector<std::string>& keys);
// API 59: decide or control a download of a view created with
// "downloads": "app" (the caller checked the action, and SAVE's path), and
// answer a permission request of one created with "permissions": "app".
// LAUFEY_WEBVIEW_OK / CLOSED / INVALID / UNSUPPORTED, as in laufey.h.
int32_t DownloadControl(uint32_t id, uint32_t download_id, int32_t action,
                        const std::string& path);
int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow);
// API 65 (laufey.h webview_clear_data; the caller checked the request):
// clears the partition's store, opening a persistent one only when it is
// on disk. `done` fires exactly once, on the main thread.
void ClearData(const laufey_common::WebViewClearRequest& request,
               laufey_webview_clear_data_fn done, void* user_data);
// API 66 (laufey.h webview_content_rules_*). The LAUFEY_CONTENT_RULE_*
// actions WebKit enforces (any thread). CompileContentRules compiles
// `json` (validated by laufey) with WKContentRuleListStore as `identifier`
// and keeps the list; `then` gets LAUFEY_WEBVIEW_OK, INVALID (WebKit
// refused it) or FAILED with why, on the main thread. RemoveContentRules
// drops the list (off every view at once) and its store entry, then calls
// `then`. ApplyContentRules: each view's user content controller holds the
// lists ContentRules assigns it now.
uint32_t ContentRuleActions();
void CompileContentRules(const std::string& identifier, const std::string& json,
                         std::function<void(int32_t, const std::string&)> then);
void RemoveContentRules(const std::string& identifier,
                        std::function<void()> then);
void ApplyContentRules();
// The window is closing: close its views (each fires CLOSED; a popup's view
// leaves its window to the close under way).
void CloseAllForWindow(uint32_t window_id);
// "allowPopups": "window": how a popup's view finds its new window's page
// WKWebView (an NSView*, or nullptr) once the window exists. The backend sets
// it once; main thread.
void SetPageViewLookup(std::function<void*(uint32_t window_id)> lookup);
// Whether `responder` (an NSResponder*) is a child web view or inside one:
// its keys belong to that view's page, never to the window's own keyboard
// events (they may be a third-party page's passwords). Main thread.
bool OwnsResponder(void* responder);
// Whether a mouse event (an NSEvent*) lands on a child web view (or inside
// one) of its window. Main thread.
bool OwnsEventLocation(void* event);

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

// API 71: Wave 2 media/PiP/Now Playing & Wave 4 WKWebExtension.
int32_t SetMuted(uint32_t id, bool muted);
int32_t IsMuted(uint32_t id);
int32_t TogglePip(uint32_t id, laufey_webview_eval_fn callback,
                  void* user_data);
int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data);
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
int32_t ExtensionOpenPopup(const std::string& partition,
                           const std::string& extension_id, uint32_t view_id);
int32_t ExtensionRespondPermission(uint64_t request_id, bool allow);

// API 72: tab suspension, extended capture, cookies & Now Playing.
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

// API 73: media playback pause & suspension (macOS 12+).
int32_t PauseAllMediaPlayback(uint32_t id);
int32_t SetMediaPlaybackSuspended(uint32_t id, bool suspended);

// API 74: programmatic URL download through the view's download delegate
// pipeline (macOS 11.3+).
int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& options_json);

}  // namespace laufey_child_webview_mac

#endif  // LAUFEY_CHILD_WEBVIEW_MAC_H_
