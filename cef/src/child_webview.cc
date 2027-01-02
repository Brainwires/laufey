// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on CEF (API 58); see child_webview.h and docs/webviews.md.
//
// Isolation: each view's browser has its own CefClient (ChildClient), never
// LaufeyHandler, so none of the window's machinery reaches it: no JS-call
// dispatch (every process message from its renderer is swallowed), no
// navigation guard or will-navigate, no scheme handlers (those are
// registered on the global request context; a view's partition is a
// CefRequestContext of its own), and the renderer gives it no bridge
// (extra_info's kExtraInfoKey; render_process_handler.cc). Its main frame may
// only load http(s) (and about:blank).
//
// Evaluate and capture go through the browser's DevTools protocol
// (ExecuteDevToolsMethod): Runtime.evaluate in an isolated world made with
// Page.createIsolatedWorld (no page CSP applies), and Page.captureScreenshot.
//
// Zoom is the browser's zoom level (factor = 1.2^level); Chromium keeps it
// per host within a request context, so the view's own factor is applied
// again after each main-frame navigation. Find is CefBrowserHost::Find with
// a CefFindHandler; the context menu is reported from OnBeforeContextMenu
// (and emptied under "contextMenu": "app"); "clipboardRead" answers the
// clipboard permission prompt.
//
// Downloads and permission requests the app decides (API 59, "downloads":
// "app" / "permissions": "app"). A download: OnBeforeDownload keeps the
// CefBeforeDownloadCallback under a laufey id (the item's GetId() maps CEF's
// id to it) and sends "requested"; SAVE / SAVE_AS run Continue() with a path
// (never without one: CEF would save into the Downloads folder unasked);
// OnDownloadUpdated keeps the latest CefDownloadItemCallback (Cancel / Pause /
// Resume) and sends "progressing" and the last event. A download laufey ends
// before CEF has (CANCEL, the view closing, one too many waiting) is never
// continued: its callback is released and Cancel() runs on its next update
// (CancelOnUpdate). A permission request: OnRequestMediaAccessPermission (it
// says which frame asked) and OnShowPermissionPrompt (it doesn't) keep their
// callback under a laufey id; OnDismissPermissionPrompt withdraws one.
//
// Keys (CefKeyboardHandler): OnPreKeyEvent, before the renderer has a
// keydown, gives it to the app menu (macOS: [NSApp.mainMenu
// performKeyEquivalent:] with the os_event; Windows / Linux: the window's Views
// menu accelerators, views_menu.cc), then to "forwardKeys"; either consumes
// it; a "forwardKeys" entry marked '!' goes before the menu. A forwarded
// keydown's keyup is the app's too: OnPreKeyEvent's KEYUP (on macOS a local
// keyUp monitor, as AppKit sends no keyUp while Command is down), or a
// release when the view loses the focus. OnKeyEvent hears the keydowns the
// page did not handle. Focus: OnGotFocus (CefFocusHandler) as the render
// widget takes the focus, which Chromium does on a mouse press before
// forwarding it to the renderer. Hiding a focused view (and BLUR) gives the
// focus to the page's browser view (on macOS the parent window is made key
// again, without activating the app): FOCUS false with its "reason".
//
// Links opened elsewhere: Chromium names each popup / new-tab request's
// disposition (OnBeforePopup, and OnOpenURLFromTab for a link without a
// target), but says NEW_FOREGROUND_TAB for a plain target=_blank click as
// well as for a Ctrl+Shift one, so laufey checks it against the input it saw
// (WebViewChromiumLinkClickDisposition): the last mouse press on the view
// (NoteMousePress from the Windows mouse hook and the Linux XI2 monitor,
// MacNoteMousePress from the macOS mouse monitor) with the keys held then,
// the modifiers of the view's last keydown (a keyboard activation), and the
// keys held now (macOS, Windows). Such a link is NEW_WINDOW "background-tab"
// / "foreground-tab" and nothing opens.
//
// Content blocking (API 66; CEF has no content blocker): laufey's matcher
// (laufey_content_rules.h). While a view has rule lists, ChildClient's
// GetResourceRequestHandler (IO thread) gives each request a
// ContentRequestHandler: OnBeforeResourceLoad cancels a blocked one
// (RV_CANCEL) and rewrites a make-https one (CefRequest::SetURL, an internal
// redirect), and its CefCookieAccessFilter neither sends nor saves cookies
// for a block-cookies one. css-display-none is a style sheet each frame's
// document gets at OnLoadStart (ExecuteJavaScript). WebSockets never reach
// the resource handler: rules for them don't apply here.
//
// Popup windows ("allowPopups": "window"): OnBeforePopup lets CEF create the
// popup browser (so the page keeps window.opener, and the popup shares the
// opener's request context: its partition) with a ChildClient of its own,
// after LaufeyCefCreatePopupWindow opened a laufey window for it; the
// opener's ChildViewDelegate gives the popup's BrowserView a delegate of its
// own and, in OnPopupBrowserViewCreated, lays it over that window's page as
// an overlay filling it (RelayoutForWindow keeps it so). Its events report
// through the opener's sink (WebViewSinks::AddPopup).

#include "child_webview.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "app.h"
#include "include/base/cef_callback.h"
#include "include/cef_devtools_message_observer.h"
#include "include/cef_find_handler.h"
#include "include/cef_focus_handler.h"
#include "include/cef_keyboard_handler.h"
#include "include/cef_cookie.h"
#include "include/cef_parser.h"
#include "include/cef_request_context.h"
#include "include/cef_resource_request_handler.h"
#include "include/views/cef_browser_view_delegate.h"
#include "include/views/cef_display.h"
#include "include/views/cef_overlay_controller.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"
#include "laufey_backend_common.h"
#include "laufey_content_rules.h"
#include "laufey_downloads.h"
#include "laufey_launch_config.h"
#include "laufey_navigation_guard.h"
#include "laufey_webview_clear.h"
#include "runtime_loader.h"
#if defined(_WIN32) || defined(__linux__)
#include "views_menu.h"
#endif
#if defined(_WIN32)
#include <windows.h>
#endif

namespace laufey_cef_child_webview {

namespace {

using laufey_common::WebViewOptions;
using laufey_common::WebViewSinks;

// A DevTools method's answer: `success` and the result (or error) object.
using DevToolsCallback =
    std::function<void(bool success, CefRefPtr<CefDictionaryValue> result)>;

constexpr int kDevToolsTimeoutMs = 15000;
constexpr int kConsolePerSecond = 200;
constexpr size_t kConsoleMaxBytes = 16 * 1024;

class ChildClient;

// A download of a "downloads": "app" view (API 59).
struct ChildDownload {
  uint32_t cef_id = 0;  // CefDownloadItem::GetId()
  laufey_common::WebViewDownloadPhase phase =
      laufey_common::WebViewDownloadPhase::kRequested;
  std::string url;
  std::string filename;  // the engine's suggestion (sanitized in the JSON)
  std::string mime_type;
  int64_t total_bytes = -1;
  int64_t received_bytes = 0;
  std::string path;  // once decided
  // Until SAVE / SAVE_AS continue it; released unrun, CEF cancels it.
  CefRefPtr<CefBeforeDownloadCallback> before;
  // The latest OnDownloadUpdated callback (Cancel / Pause / Resume).
  CefRefPtr<CefDownloadItemCallback> item;
  laufey_common::WebViewProgressThrottle throttle;
};

// A permission request of a "permissions": "app" view waiting for
// webview_permission_respond (API 59): one of the two callbacks.
struct ChildPermission {
  CefRefPtr<CefMediaAccessCallback> media;
  uint32_t media_permissions = 0;  // what Continue() allows
  CefRefPtr<CefPermissionPromptCallback> prompt;
  uint64_t prompt_id = 0;
};

struct ChildView {
  uint32_t id = 0;
  uint32_t window_id = 0;
  CefRefPtr<CefBrowserView> view;
  CefRefPtr<CefBrowserView> page_view;
  CefRefPtr<CefOverlayController> overlay;
  CefRefPtr<CefBrowser> browser;  // from OnAfterCreated
  CefRefPtr<ChildClient> client;
  CefRefPtr<CefRegistration> devtools;
  WebViewOptions options;
  std::string pending_url;  // loaded once the browser exists
  const char* load = "complete";
  bool suppress_load_events = false;  // after "failed", until a navigation
  std::string title;
  laufey_common::WebViewBounds bounds;
  bool visible = true;
  bool focused = false;
  bool in_element_fullscreen = false;
  bool parent_was_fullscreen = false;
  // Why laufey is moving the focus out (kWebViewFocusHidden / Blur).
  const char* focus_reason = nullptr;
  // Forwarded keydowns whose keyup goes to the app too.
  laufey_common::WebViewHeldKeys held_keys;
  bool closing = false;
  std::string sent_url;
  bool sent_back = false;
  // The history edges OnLoadingStateChange last reported (fresher than
  // CefBrowser::CanGoBack while a navigation commits).
  bool history_known = false;
  bool can_back = false;
  bool can_forward = false;
  bool sent_forward = false;
  bool url_sent = false;
  int64_t console_second = 0;
  int console_count = 0;
  std::map<int, DevToolsCallback> pending;
  // webview_set_zoom's factor (0: never set), applied again after each
  // main-frame navigation, as Chromium's zoom follows the host.
  double zoom = 0;
  // The last find (findNext repeats it); empty after stop_find.
  std::string find_text;
  bool find_match_case = false;
  bool devtools_on_create = false;  // open_devtools before the browser
  // API 59: downloads by laufey id, CEF's download id to laufey's, and the
  // permission requests waiting for the app.
  std::map<uint32_t, ChildDownload> downloads;
  std::map<uint32_t, uint32_t> download_ids;
  std::map<uint32_t, ChildPermission> permissions;
  // The last mouse press on the view (NoteMousePress / MacNoteMousePress)
  // and the keys held then, and the modifiers of the last keydown it had (a
  // keyboard activation: Ctrl+Enter): what a popup / new-tab request is
  // checked against (LinkClickDisposition). 0: none, or used.
  int64_t press_ms = 0;
  bool press_middle = false;
  bool press_primary = false;
  bool press_shift = false;
  int64_t key_ms = 0;
  bool key_primary = false;
  bool key_shift = false;
  // "allowPopups": "window": the popups this view asked CEF for, by CEF's
  // popup_id, until their browser exists (OnBeforePopupAborted drops one).
  std::map<int, uint32_t> pending_popups;
  // A popup's (options.popup_window): the view that opened it and CEF's id
  // for the request, and its window, closed with the view unless the window
  // is what is closing (window_closing).
  uint32_t opener_id = 0;
  int popup_id = 0;
  CefRefPtr<CefWindow> popup_window;
  bool window_closing = false;
  // API 69 state.
  std::string allowed_file_root;
  bool inspectable = false;
  bool cert_bypassed = false;
  std::vector<std::string> last_cert_errors;
  std::vector<std::string> last_cert_chain_b64;
  // API 71 state.
  std::set<std::string> cdp_events;
  std::string last_media_json;
  // API 72 state.
  bool suspended = false;
  bool pre_suspend_muted = false;
};

struct PartitionPrivacyState {
  bool block_third_party_cookies = false;
  bool global_privacy_control = false;
};

std::mutex& PrivacyMutex() {
  static auto* m = new std::mutex();
  return *m;
}

std::map<std::string, PartitionPrivacyState>& PartitionPrivacyMap() {
  static auto* m = new std::map<std::string, PartitionPrivacyState>();
  return *m;
}

std::map<uint32_t, std::string>& ViewPartitionsMap() {
  static auto* m = new std::map<uint32_t, std::string>();
  return *m;
}

struct ViewPrivacyOverride {
  bool has_3p = false;
  bool block_3p = false;
  bool has_gpc = false;
  bool gpc = false;
};

std::map<uint32_t, ViewPrivacyOverride>& ViewPrivacyOverrides() {
  static auto* m = new std::map<uint32_t, ViewPrivacyOverride>();
  return *m;
}

PartitionPrivacyState EffectivePrivacyForView(uint32_t view_id) {
  std::lock_guard<std::mutex> lock(PrivacyMutex());
  PartitionPrivacyState res;
  auto pit = ViewPartitionsMap().find(view_id);
  if (pit != ViewPartitionsMap().end()) {
    auto sit = PartitionPrivacyMap().find(pit->second);
    if (sit != PartitionPrivacyMap().end())
      res = sit->second;
  }
  auto oit = ViewPrivacyOverrides().find(view_id);
  if (oit != ViewPrivacyOverrides().end()) {
    if (oit->second.has_3p)
      res.block_third_party_cookies = oit->second.block_3p;
    if (oit->second.has_gpc)
      res.global_privacy_control = oit->second.gpc;
  }
  return res;
}

struct PendingCertError {
  uint64_t id = 0;
  uint32_t view_id = 0;
  CefRefPtr<CefCallback> callback;
};

std::map<uint64_t, PendingCertError>& PendingCertErrors() {
  static auto* m = new std::map<uint64_t, PendingCertError>();
  return *m;
}

uint64_t NextCertErrorId() {
  static uint64_t next = 1;
  return next++;
}

size_t CountPendingCertErrorsForView(uint32_t view_id) {
  size_t n = 0;
  for (const auto& [_, p] : PendingCertErrors()) {
    if (p.view_id == view_id)
      ++n;
  }
  return n;
}

void CancelPendingCertErrorsOfView(uint32_t view_id) {
  std::vector<PendingCertError> to_cancel;
  auto& m = PendingCertErrors();
  for (auto it = m.begin(); it != m.end();) {
    if (it->second.view_id == view_id) {
      to_cancel.push_back(std::move(it->second));
      it = m.erase(it);
    } else {
      ++it;
    }
  }
  for (auto& p : to_cancel) {
    if (p.callback)
      p.callback->Cancel();
    WebViewSinks::Instance().Emit(view_id, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
                                  laufey_common::WebViewCertErrorJson(
                                      p.id, "cancelled", "", "", true, {}, {}));
  }
}

std::vector<std::string> ExtractCefCertChainB64(
    CefRefPtr<CefX509Certificate> cert) {
  std::vector<std::string> out;
  if (!cert)
    return out;
  CefX509Certificate::IssuerChainBinaryList chain;
  cert->GetDEREncodedIssuerChain(chain);
  auto push_bin = [&out](CefRefPtr<CefBinaryValue> bin) {
    if (!bin || bin->GetSize() == 0)
      return;
    std::vector<uint8_t> buf(bin->GetSize());
    size_t got = bin->GetData(buf.data(), buf.size(), 0);
    if (got > 0)
      out.push_back(laufey_common::WebViewBase64Encode(buf.data(), got));
  };
  push_bin(cert->GetDEREncoded());
  for (const auto& b : chain) {
    if (out.size() >= 16)
      break;
    push_bin(b);
  }
  return out;
}

std::vector<std::string> ClassifyCefCertStatus(cef_cert_status_t status) {
  std::vector<std::string> errs;
  if (status & CERT_STATUS_COMMON_NAME_INVALID)
    errs.push_back("hostname-mismatch");
  if (status & CERT_STATUS_DATE_INVALID)
    errs.push_back("expired");
  if (status & CERT_STATUS_AUTHORITY_INVALID)
    errs.push_back("untrusted-root");
  if (status & CERT_STATUS_REVOKED)
    errs.push_back("revoked");
  if (status & CERT_STATUS_WEAK_SIGNATURE_ALGORITHM)
    errs.push_back("weak-algorithm");
  if ((status & CERT_STATUS_INVALID) || (status != 0 && errs.empty()))
    errs.push_back("invalid");
  return errs;
}

std::string CefSslVersionName(cef_ssl_version_t v) {
  switch (v) {
    case SSL_CONNECTION_VERSION_TLS1:
      return "TLS 1.0";
    case SSL_CONNECTION_VERSION_TLS1_1:
      return "TLS 1.1";
    case SSL_CONNECTION_VERSION_TLS1_2:
      return "TLS 1.2";
    case SSL_CONNECTION_VERSION_TLS1_3:
      return "TLS 1.3";
    case SSL_CONNECTION_VERSION_QUIC:
      return "QUIC";
    default:
      return "";
  }
}

std::string HostFromUrlCef(const std::string& url) {
  size_t pos = url.find("://");
  if (pos == std::string::npos)
    return "";
  pos += 3;
  size_t end = url.find_first_of("/?#:@", pos);
  if (end != std::string::npos && url[end] == '@') {
    pos = end + 1;
    end = url.find_first_of("/?:#", pos);
  }
  return end == std::string::npos ? url.substr(pos)
                                  : url.substr(pos, end - pos);
}

bool HostsSameSite(const std::string& a, const std::string& b) {
  if (a.empty() || b.empty())
    return true;
  if (a == b)
    return true;
  if (a.size() > b.size() && a[a.size() - b.size() - 1] == '.' &&
      a.compare(a.size() - b.size(), b.size(), b) == 0)
    return true;
  if (b.size() > a.size() && b[b.size() - a.size() - 1] == '.' &&
      b.compare(b.size() - a.size(), a.size(), a) == 0)
    return true;
  return false;
}

std::string BuildCefSecurityJson(ChildView* v) {
  if (!v || !v->browser || !v->browser->GetMainFrame())
    return laufey_common::WebViewSecurityInfoJson("neutral", "", "", {}, {});
  std::string url = v->browser->GetMainFrame()->GetURL().ToString();
  if (url.rfind("https://", 0) == 0 || url.rfind("HTTPS://", 0) == 0) {
    CefRefPtr<CefNavigationEntry> entry =
        v->browser->GetHost()->GetVisibleNavigationEntry();
    CefRefPtr<CefSSLStatus> ssl = entry ? entry->GetSSLStatus() : nullptr;
    std::string proto =
        ssl ? CefSslVersionName(ssl->GetSSLVersion()) : std::string();
    cef_cert_status_t st = ssl ? ssl->GetCertStatus() : CERT_STATUS_NONE;
    std::vector<std::string> errs = ClassifyCefCertStatus(st);
    std::vector<std::string> chain =
        ssl ? ExtractCefCertChainB64(ssl->GetX509Certificate())
            : v->last_cert_chain_b64;
    const char* state =
        (!errs.empty() || v->cert_bypassed) ? "broken" : "secure";
    return laufey_common::WebViewSecurityInfoJson(
        state, proto, "", !errs.empty() ? errs : v->last_cert_errors, chain);
  }
  if (url.rfind("http://", 0) == 0 || url.rfind("HTTP://", 0) == 0)
    return laufey_common::WebViewSecurityInfoJson("insecure", "", "", {}, {});
  return laufey_common::WebViewSecurityInfoJson("neutral", "", "", {}, {});
}

// UI thread only.
std::map<uint32_t, std::unique_ptr<ChildView>>& Views() {
  static auto* views = new std::map<uint32_t, std::unique_ptr<ChildView>>();
  return *views;
}

// The view, or nullptr when unknown or closing.
ChildView* Find(uint32_t id) {
  auto it = Views().find(id);
  if (it == Views().end() || it->second->closing)
    return nullptr;
  return it->second.get();
}

// Partitions: one request context per name (UI thread only).
std::map<std::string, CefRefPtr<CefRequestContext>>& Contexts() {
  static auto* contexts =
      new std::map<std::string, CefRefPtr<CefRequestContext>>();
  return *contexts;
}

std::string RootCachePath() {
  CefRefPtr<CefRequestContext> global = CefRequestContext::GetGlobalContext();
  return global ? global->GetCachePath().ToString() : std::string();
}

#if defined(_WIN32)
constexpr char kSep[] = "\\";
#else
constexpr char kSep[] = "/";
#endif

// <root cache path>/WebViews: the persistent partitions' profiles.
std::string WebViewsDir(const std::string& root) {
  return root + kSep + "WebViews";
}

CefRefPtr<CefRequestContext> ContextFor(const std::string& partition) {
  auto it = Contexts().find(partition);
  if (it != Contexts().end())
    return it->second;
  CefRequestContextSettings settings;
  std::string root = RootCachePath();
  if (!laufey_common::IsEphemeralPartition(partition) && !root.empty()) {
    std::string path =
        WebViewsDir(root) + kSep + laufey_common::PartitionDirName(partition);
    CefString(&settings.cache_path) = path;
    settings.persist_session_cookies = true;
  }
  // An empty cache_path is an in-memory ("incognito") context.
  CefRefPtr<CefRequestContext> context =
      CefRequestContext::CreateContext(settings, nullptr);
  Contexts()[partition] = context;
  return context;
}

// --- Clearing a partition's browsing data (API 65) ---------------------------

using ClearJoin = std::shared_ptr<laufey_common::WebViewClearJoin>;

// One step of a clear: ends the join's step exactly once, whichever of the
// CEF callback or a refused call comes first.
class ClearStep : public CefCompletionCallback,
                  public CefDeleteCookiesCallback {
 public:
  explicit ClearStep(ClearJoin join) : join_(std::move(join)) {
    join_->Begin();
  }
  void Finish(const std::string& error = std::string()) {
    if (done_)
      return;
    done_ = true;
    join_->End(error);
  }
  // CefCompletionCallback (ClearHttpCache).
  void OnComplete() override {
    Finish();
  }
  // CefDeleteCookiesCallback.
  void OnComplete(int /*num_deleted*/) override {
    Finish();
  }

 private:
  ClearJoin join_;
  bool done_ = false;  // UI thread only
  IMPLEMENT_REFCOUNTING(ClearStep);
};

// A partition no browser has opened since launch: the entries of its
// profile that hold the kinds are moved out (renames, at once, so a view
// opened right after finds them gone) and deleted on a file thread.
void ClearUnopened(const laufey_common::WebViewClearRequest& request,
                   const ClearJoin& join) {
  std::string root = RootCachePath();
  // An in-memory partition (or every partition of an in-memory profile)
  // holds nothing until it is opened.
  if (laufey_common::IsEphemeralPartition(request.partition) || root.empty())
    return;
  static int counter = 0;
  std::string dir = WebViewsDir(root);
  std::string trash =
      dir + kSep + ".laufey-trash-" +
      std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()) +
      "-" + std::to_string(++counter);
  bool moved = false;
  std::string error;
  bool ok = laufey_common::MoveChromiumProfileEntries(
      dir + kSep + laufey_common::PartitionDirName(request.partition),
      request.kinds, trash, &moved, &error);
  if (moved) {
    CefPostTask(
        TID_FILE_BACKGROUND,
        base::BindOnce(
            [](std::string path) { laufey_common::RemoveTrash(path); }, trash));
  }
  if (!ok) {
    join->Begin();
    join->End(error);
  }
}

void Emit(uint32_t id, int32_t kind, const std::string& detail) {
  WebViewSinks::Instance().Emit(id, kind, detail);
}

void SetLoad(ChildView* v, const char* state, const std::string& url,
             const char* code = nullptr, const std::string& message = "") {
  v->load = state;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_LOAD,
       laufey_common::WebViewLoadJson(state, url, code, message));
}

std::string CurrentUrl(ChildView* v) {
  if (!v->browser)
    return v->pending_url;
  CefRefPtr<CefFrame> main = v->browser->GetMainFrame();
  return main ? main->GetURL().ToString() : std::string();
}

void MaybeSendUrl(ChildView* v) {
  if (!v->browser)
    return;
  std::string url = CurrentUrl(v);
  if (url.empty() || url == "about:blank")
    return;
  bool back = v->history_known ? v->can_back : v->browser->CanGoBack();
  bool forward = v->history_known ? v->can_forward : v->browser->CanGoForward();
  if (v->url_sent && url == v->sent_url && back == v->sent_back &&
      forward == v->sent_forward)
    return;
  v->url_sent = true;
  v->sent_url = url;
  v->sent_back = back;
  v->sent_forward = forward;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_URL,
       laufey_common::WebViewUrlJson(url, back, forward));
}

void OpenInBrowser(const std::string& url) {
  if (laufey_common::IsAllowedWebViewUrl(url))
    LaufeyOpenExternalURL(url);
}

int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// How long after its press (or keydown) a click's popup request may come
// and still be the press's.
constexpr int64_t kLinkClickMs = 2000;

// The modifiers held now (the primary one: Cmd on macOS, Ctrl elsewhere);
// false where the OS can't say here (Linux).
void HeldModifiers(bool* primary, bool* shift) {
  *primary = false;
  *shift = false;
#if defined(_WIN32)
  *primary = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
  *shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
#elif defined(__APPLE__)
  LaufeyCefHeldModifiersMac(primary, shift);
#endif
}

// A popup / new-tab request (Chromium's `disposition`) the user asked to
// open elsewhere: its tab disposition, or nullptr. The view's last press or
// keydown, whichever is newer and recent, is used up.
const char* LinkClickDisposition(ChildView* v,
                                 cef_window_open_disposition_t disposition,
                                 bool user_gesture) {
  int64_t now = SteadyMs();
  bool press = v->press_ms != 0 && now - v->press_ms <= kLinkClickMs;
  bool key = v->key_ms != 0 && now - v->key_ms <= kLinkClickMs;
  if (press && key) {
    if (v->key_ms > v->press_ms)
      press = false;
    else
      key = false;
  }
  bool primary = false;
  bool shift = false;
  HeldModifiers(&primary, &shift);
  primary = primary || (press && v->press_primary) || (key && v->key_primary);
  shift = shift || (press && v->press_shift) || (key && v->key_shift);
  bool middle = press && v->press_middle;
  v->press_ms = 0;
  v->key_ms = 0;
  laufey_common::WebViewChromiumDisposition chromium =
      disposition == CEF_WOD_NEW_BACKGROUND_TAB
          ? laufey_common::WebViewChromiumDisposition::kBackgroundTab
      : disposition == CEF_WOD_NEW_FOREGROUND_TAB
          ? laufey_common::WebViewChromiumDisposition::kForegroundTab
          : laufey_common::WebViewChromiumDisposition::kOther;
  return laufey_common::WebViewChromiumLinkClickDisposition(
      chromium, user_gesture, primary, shift, middle);
}

// A refused popup / new-tab request under the view's popup policy ("window"
// lands here only when no window could open: it is refused as "deny").
void HandlePopup(ChildView* v, const std::string& url, bool popup) {
  switch (v->options.popups) {
    case laufey_common::WebViewPopups::kSameView:
      if (v->browser && laufey_common::IsAllowedWebViewUrl(url))
        v->browser->GetMainFrame()->LoadURL(url);
      break;
    case laufey_common::WebViewPopups::kBrowser:
      OpenInBrowser(url);
      break;
    case laufey_common::WebViewPopups::kDeny:
    case laufey_common::WebViewPopups::kWindow:
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
           laufey_common::WebViewNewWindowJson(
               url.empty() ? "about:blank" : url, popup));
      break;
  }
}

// A popup view's window closes with it, unless the window is what is
// closing (its views close then).
void ClosePopupWindowOf(ChildView* v) {
  if (!v->options.popup_window || v->window_closing || v->window_id == 0)
    return;
  v->window_closing = true;
  LaufeyCefClosePopupWindow(v->window_id);
}

// net::Error to the engine-neutral codes; nullptr: not a failure (aborted).
const char* LoadErrorCode(int code) {
  if (code == ERR_ABORTED)
    return nullptr;
  if (code == ERR_NAME_NOT_RESOLVED || code == ERR_NAME_RESOLUTION_FAILED)
    return "dns";
  if (code <= -200 && code > -300)  // certificate errors
    return "tls";
  if (code == ERR_SSL_PROTOCOL_ERROR ||
      code == ERR_SSL_VERSION_OR_CIPHER_MISMATCH)
    return "tls";
  if (code == ERR_BLOCKED_BY_CLIENT || code == ERR_BLOCKED_BY_ADMINISTRATOR ||
      code == ERR_BLOCKED_BY_RESPONSE || code == ERR_UNSAFE_REDIRECT ||
      code == ERR_UNSAFE_PORT || code == ERR_DISALLOWED_URL_SCHEME)
    return "blocked";
  if (code <= -100 && code > -200)  // connection errors
    return "network";
  if (code == ERR_TIMED_OUT || code == ERR_INTERNET_DISCONNECTED ||
      code == ERR_NETWORK_CHANGED || code == ERR_ADDRESS_UNREACHABLE)
    return "network";
  return "failed";
}

double ZoomLevel(double factor) {
  return std::log(factor) / std::log(1.2);
}

// Puts the view's own zoom back when the page's host brought another level.
void ReapplyZoom(ChildView* v) {
  if (!v->browser || !(v->zoom > 0))
    return;
  double level = ZoomLevel(v->zoom);
  CefRefPtr<CefBrowserHost> host = v->browser->GetHost();
  if (std::fabs(host->GetZoomLevel() - level) > 1e-6)
    host->SetZoomLevel(level);
}

void ShowDevToolsFor(CefRefPtr<CefBrowser> browser) {
  CefWindowInfo window_info;
#if defined(_WIN32)
  window_info.SetAsPopup(nullptr, "DevTools");
#endif
  browser->GetHost()->ShowDevTools(window_info, nullptr, CefBrowserSettings(),
                                   CefPoint());
}

const char* ContextMediaType(cef_context_menu_media_type_t type) {
  switch (type) {
    case CM_MEDIATYPE_IMAGE:
      return "image";
    case CM_MEDIATYPE_VIDEO:
      return "video";
    case CM_MEDIATYPE_AUDIO:
      return "audio";
    case CM_MEDIATYPE_CANVAS:
      return "canvas";
    case CM_MEDIATYPE_PLUGIN:
      return "plugin";
    default:
      return nullptr;
  }
}

// Sends the keyup of every forwarded key `v` still holds.
void ReleaseHeldKeys(ChildView* v) {
  for (const auto& f : v->held_keys.ReleaseAll())
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
}

void NoteFocus(uint32_t id, bool focused) {
  ChildView* v = Find(id);
  if (!v || v->focused == focused)
    return;
  v->focused = focused;
  const char* reason = focused ? nullptr : v->focus_reason;
  if (!focused)
    ReleaseHeldKeys(v);
  Emit(id, LAUFEY_WEBVIEW_EVENT_FOCUS,
       laufey_common::WebViewFocusJson(focused, reason));
}

// Gives the keyboard to the window's page if the view has it: FOCUS false
// with `reason`. Never activates the window or the app.
void ReturnFocusToPage(ChildView* v, const char* reason) {
  if (!v->focused || !v->browser)
    return;
  uint32_t id = v->id;
  v->focus_reason = reason;
  v->browser->GetHost()->SetFocus(false);
#if defined(__APPLE__)
  LaufeyCefBlurOverlayMac(
      reinterpret_cast<void*>(v->browser->GetHost()->GetWindowHandle()));
#endif
  if (v->page_view) {
    v->page_view->RequestFocus();
    if (CefRefPtr<CefBrowser> page = v->page_view->GetBrowser())
      page->GetHost()->SetFocus(true);
  }
  if (ChildView* still = Find(id)) {
    if (still->focused)
      NoteFocus(id, false);
    if (ChildView* again = Find(id))
      again->focus_reason = nullptr;
  }
}

// A keydown as the KEY event's fields (CEF reports Windows virtual-key codes
// on every platform: keymap_vk.cc, as the page's keyboard events).
laufey_common::WebViewKeyFields KeyFields(const CefKeyEvent& event,
                                          bool forwarded) {
  laufey_common::WebViewKeyFields f;
  f.shift_key = (event.modifiers & EVENTFLAG_SHIFT_DOWN) != 0;
  f.ctrl_key = (event.modifiers & EVENTFLAG_CONTROL_DOWN) != 0;
  f.alt_key = (event.modifiers & EVENTFLAG_ALT_DOWN) != 0;
  f.meta_key = (event.modifiers & EVENTFLAG_COMMAND_DOWN) != 0;
  f.key = laufey_common::VkToKey(event.windows_key_code, event.character,
                                 f.shift_key, false);
  f.code = laufey_common::VkToCode(event.windows_key_code, false, 0);
  f.repeat = (event.modifiers & EVENTFLAG_IS_REPEAT) != 0;
  f.forwarded = forwarded;
  return f;
}

bool IsKeyDown(const CefKeyEvent& event) {
  return event.type == KEYEVENT_RAWKEYDOWN || event.type == KEYEVENT_KEYDOWN;
}

// The keyup of a held forwarded key (its fields from `event`): true when one
// was sent.
bool SendKeyUp(ChildView* v, const laufey_common::WebViewKeyFields& up) {
  std::string key;
  if (!v->held_keys.Release(up.code, &key))
    return false;
  laufey_common::WebViewKeyFields f = up;
  f.type = "keyup";
  f.key = key;
  f.repeat = false;
  f.forwarded = true;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
  return true;
}

// The app menu's accelerator for this keydown, fired; true when one was.
bool RunMenuAccelerator(ChildView* v, const laufey_common::WebViewKeyFields& f,
                        CefEventHandle os_event) {
#if defined(__APPLE__)
  (void)v;
  (void)f;
  return os_event && LaufeyCefMainMenuKeyEquivalentMac(os_event);
#else
  (void)os_event;
  laufey_common::Accelerator accel;
  return laufey_common::WebViewKeyAccelerator(
             f.code, f.alt_key, f.ctrl_key, f.meta_key, f.shift_key, &accel) &&
         laufey_cef_menu::RunAccelerator(v->window_id, accel);
#endif
}

void FailPending(ChildView* v, const char* message) {
  auto pending = std::move(v->pending);
  v->pending.clear();
  for (auto& kv : pending) {
    CefRefPtr<CefDictionaryValue> error = CefDictionaryValue::Create();
    error->SetString("message", message);
    kv.second(false, error);
  }
}

// Sends a DevTools method; `callback` runs exactly once (UI thread): with
// the result, the protocol's error, or a timeout / closed error.
void SendDevTools(uint32_t id, const std::string& method,
                  CefRefPtr<CefDictionaryValue> params,
                  DevToolsCallback callback) {
  ChildView* v = Find(id);
  if (!v || !v->browser) {
    CefRefPtr<CefDictionaryValue> error = CefDictionaryValue::Create();
    error->SetString("message", v ? "the page is not ready" : "closed");
    callback(false, error);
    return;
  }
  int message_id =
      v->browser->GetHost()->ExecuteDevToolsMethod(0, method, params);
  if (message_id <= 0) {
    CefRefPtr<CefDictionaryValue> error = CefDictionaryValue::Create();
    error->SetString("message", "the DevTools method could not be sent");
    callback(false, error);
    return;
  }
  v->pending[message_id] = std::move(callback);
  CefPostDelayedTask(
      TID_UI,
      base::BindOnce(
          [](uint32_t view_id, int mid) {
            auto it = Views().find(view_id);
            if (it == Views().end())
              return;
            auto p = it->second->pending.find(mid);
            if (p == it->second->pending.end())
              return;
            DevToolsCallback cb = std::move(p->second);
            it->second->pending.erase(p);
            CefRefPtr<CefDictionaryValue> error = CefDictionaryValue::Create();
            error->SetString("message", "the page did not answer in time");
            cb(false, error);
          },
          id, message_id),
      kDevToolsTimeoutMs);
}

std::string ErrorMessage(CefRefPtr<CefDictionaryValue> d,
                         const char* fallback) {
  if (d && d->GetType("message") == VTYPE_STRING)
    return d->GetString("message").ToString();
  return fallback;
}

// The text of a Runtime exceptionDetails object.
std::string ExceptionText(CefRefPtr<CefDictionaryValue> details) {
  if (!details)
    return "the script threw";
  if (details->GetType("exception") == VTYPE_DICTIONARY) {
    CefRefPtr<CefDictionaryValue> e = details->GetDictionary("exception");
    if (e->GetType("description") == VTYPE_STRING) {
      std::string d = e->GetString("description").ToString();
      // The first line ("Error: x"), not the stack.
      size_t nl = d.find('\n');
      return nl == std::string::npos ? d : d.substr(0, nl);
    }
    if (e->GetType("value") == VTYPE_STRING)
      return e->GetString("value").ToString();
  }
  if (details->GetType("text") == VTYPE_STRING)
    return details->GetString("text").ToString();
  return "the script threw";
}

const char* ConsoleLevel(cef_log_severity_t level) {
  switch (level) {
    case LOGSEVERITY_VERBOSE:
      return "debug";
    case LOGSEVERITY_WARNING:
      return "warn";
    case LOGSEVERITY_ERROR:
    case LOGSEVERITY_FATAL:
      return "error";
    default:
      return "log";
  }
}

std::string PermissionText(uint32_t media, uint32_t prompt) {
  std::vector<std::string> what;
  if ((media & (CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE |
                CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE)) ||
      (prompt & CEF_PERMISSION_TYPE_CAMERA_STREAM))
    what.push_back("use your camera");
  if ((media & (CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE |
                CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE)) ||
      (prompt & CEF_PERMISSION_TYPE_MIC_STREAM))
    what.push_back("use your microphone");
  if (media & (CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE |
               CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE))
    what.push_back("record your screen");
  if (prompt & CEF_PERMISSION_TYPE_GEOLOCATION)
    what.push_back("know your location");
  if (prompt & CEF_PERMISSION_TYPE_NOTIFICATIONS)
    what.push_back("show notifications");
  if (what.empty())
    what.push_back("use a device or a browser feature");
  std::string out;
  for (size_t i = 0; i < what.size(); ++i) {
    if (i > 0)
      out += i + 1 == what.size() ? " and " : ", ";
    out += what[i];
  }
  return out;
}

// Asks the user with a message dialog; `done(allowed)` runs exactly once.
void AskPermission(uint32_t window_id, const std::string& origin,
                   const std::string& what, std::function<void(bool)> done) {
  struct Ctx {
    std::function<void(bool)> done;
  };
  auto* ctx = new Ctx{std::move(done)};
  std::string message = origin + " wants to " + what + ".";
  const char* buttons[] = {"Allow", "Deny"};
  laufey_message_dialog_options_t options{};
  options.kind = LAUFEY_MESSAGE_DIALOG_WARNING;
  options.message = message.c_str();
  options.buttons = buttons;
  options.button_count = 2;
  options.default_index = 1;
  options.cancel_index = 1;
  uint32_t dialog = LaufeyShowMessageDialogForWindow(
      window_id, &options,
      [](void* user_data, uint32_t, int status, int32_t response) {
        auto* c = static_cast<Ctx*>(user_data);
        bool allowed =
            status == LAUFEY_MESSAGE_DIALOG_ANSWERED && response == 0;
        // The dialog may answer on another thread: decide on the UI thread.
        CefPostTask(TID_UI, base::BindOnce(
                                [](Ctx* c, bool allowed) {
                                  c->done(allowed);
                                  delete c;
                                },
                                c, allowed));
      },
      ctx);
  if (!dialog) {
    ctx->done(false);
    delete ctx;
  }
}

// --- Downloads and permission requests the app decides (API 59) ------------

using laufey_common::WebViewDownloadPhase;

// The view even while it closes (its downloads end before CLOSED), or
// nullptr.
ChildView* FindForAppEvents(uint32_t id) {
  auto it = Views().find(id);
  return it == Views().end() ? nullptr : it->second.get();
}

// CEF downloads of each view laufey ended before CEF did: OnDownloadUpdated
// cancels them on their next update, until CEF reports them cancelled or
// complete. Keyed by view id, as CEF's ids are per request context (a
// partition), and kept after the view is gone (late updates). UI thread only.
std::map<uint32_t, std::set<uint32_t>>& CancelOnUpdate() {
  static auto* cancels = new std::map<uint32_t, std::set<uint32_t>>();
  return *cancels;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool IsWaiting(WebViewDownloadPhase phase) {
  return phase == WebViewDownloadPhase::kRequested ||
         phase == WebViewDownloadPhase::kChoosing;
}

laufey_common::WebViewDownloadFields DownloadFields(uint32_t id,
                                                    const ChildDownload& d,
                                                    const char* state) {
  laufey_common::WebViewDownloadFields f;
  f.id = id;
  f.state = state;
  f.url = d.url;
  f.filename = d.filename;
  f.mime_type = d.mime_type;
  f.total_bytes = d.total_bytes;
  f.received_bytes = d.received_bytes;
  f.path = d.path;
  return f;
}

void EmitDownload(uint32_t view_id,
                  const laufey_common::WebViewDownloadFields& f) {
  Emit(view_id, LAUFEY_WEBVIEW_EVENT_DOWNLOAD,
       laufey_common::WebViewDownloadJson(f));
}

// Forgets download `id` of view `view_id` and cancels it in CEF (never
// continued: its callback released; else Cancel()), then sends its last
// event: `last` (an "interrupted" already filled), else "cancelled".
void EndAppDownload(uint32_t view_id, uint32_t id,
                    const laufey_common::WebViewDownloadFields* last) {
  ChildView* v = FindForAppEvents(view_id);
  if (!v)
    return;
  auto it = v->downloads.find(id);
  if (it == v->downloads.end())
    return;
  ChildDownload d = std::move(it->second);
  v->downloads.erase(it);
  v->download_ids.erase(d.cef_id);
  CancelOnUpdate()[view_id].insert(d.cef_id);
  // Forgotten first: Cancel() can report the item back (OnDownloadUpdated)
  // before it returns.
  d.before = nullptr;
  if (d.item)
    d.item->Cancel();
  if (last) {
    EmitDownload(view_id, *last);
  } else {
    EmitDownload(view_id, DownloadFields(
                              id, d, laufey_common::kWebViewDownloadCancelled));
  }
}

// Continues a download waiting for its destination (SAVE, or SAVE_AS's
// panel answered) to `path`.
void ContinueAppDownload(ChildDownload* d, const std::string& path) {
  CefRefPtr<CefBeforeDownloadCallback> before = d->before;
  d->before = nullptr;
  d->phase = WebViewDownloadPhase::kProgressing;
  d->path = path;
  if (before)
    before->Continue(path, /*show_dialog=*/false);
}

// The interrupt reason's family (cef_download_interrupt_reason_t numbers
// them by tens: FILE_ 1.., NETWORK_ 20.., SERVER_ 30.., CRASH 50).
const char* InterruptReason(cef_download_interrupt_reason_t reason) {
  int r = static_cast<int>(reason);
  if (r >= 1 && r < 20)
    return laufey_common::kWebViewDownloadReasonFile;
  if (r >= 20 && r < 30)
    return laufey_common::kWebViewDownloadReasonNetwork;
  if (r >= 30 && r < 40)
    return laufey_common::kWebViewDownloadReasonServer;
  if (reason == CEF_DOWNLOAD_INTERRUPT_REASON_CRASH)
    return laufey_common::kWebViewDownloadReasonCrash;
  return laufey_common::kWebViewDownloadReasonFailed;
}

// Whether Chromium can resume a download interrupted for `reason`
// (DownloadItemImpl::GetResumeMode is not INVALID): CEF has no CanResume.
bool InterruptResumable(cef_download_interrupt_reason_t reason) {
  switch (reason) {
    case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_ACCESS_DENIED:
    case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_VIRUS_INFECTED:
    case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_BLOCKED:
    case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_SECURITY_CHECK_FAILED:
    case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_HASH_MISMATCH:
    case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_SAME_AS_SOURCE:
    case CEF_DOWNLOAD_INTERRUPT_REASON_NETWORK_INVALID_REQUEST:
    case CEF_DOWNLOAD_INTERRUPT_REASON_SERVER_BAD_CONTENT:
    case CEF_DOWNLOAD_INTERRUPT_REASON_SERVER_CROSS_ORIGIN_REDIRECT:
    case CEF_DOWNLOAD_INTERRUPT_REASON_USER_CANCELED:
    case CEF_DOWNLOAD_INTERRUPT_REASON_NONE:
      return false;
    default:
      return true;
  }
}

// OnDownloadUpdated for a download the view tracks.
void UpdateAppDownload(uint32_t view_id, uint32_t id,
                       CefRefPtr<CefDownloadItem> item) {
  ChildView* v = FindForAppEvents(view_id);
  if (!v)
    return;
  auto it = v->downloads.find(id);
  if (it == v->downloads.end())
    return;
  ChildDownload& d = it->second;
  if (item->GetTotalBytes() > 0)
    d.total_bytes = item->GetTotalBytes();
  d.received_bytes = item->GetReceivedBytes();
  if (item->IsComplete()) {
    laufey_common::WebViewDownloadFields f =
        DownloadFields(id, d, laufey_common::kWebViewDownloadCompleted);
    std::string full = item->GetFullPath().ToString();
    if (!full.empty())
      f.path = full;
    v->download_ids.erase(d.cef_id);
    v->downloads.erase(it);
    EmitDownload(view_id, f);
    return;
  }
  if (item->IsCanceled()) {
    laufey_common::WebViewDownloadFields f =
        DownloadFields(id, d, laufey_common::kWebViewDownloadCancelled);
    v->download_ids.erase(d.cef_id);
    v->downloads.erase(it);
    EmitDownload(view_id, f);
    return;
  }
  if (item->IsInterrupted()) {
    cef_download_interrupt_reason_t reason = item->GetInterruptReason();
    if (reason == CEF_DOWNLOAD_INTERRUPT_REASON_USER_CANCELED) {
      EndAppDownload(view_id, id, nullptr);
      return;
    }
    if (d.phase == WebViewDownloadPhase::kInterrupted)
      return;  // already reported
    laufey_common::WebViewDownloadFields f =
        DownloadFields(id, d, laufey_common::kWebViewDownloadInterrupted);
    f.reason = InterruptReason(reason);
    bool resumable = !IsWaiting(d.phase) && InterruptResumable(reason);
    f.can_resume = resumable ? 1 : 0;
    if (resumable) {
      d.phase = WebViewDownloadPhase::kInterrupted;
      EmitDownload(view_id, f);
    } else {
      // Done: cancelled in CEF too, so its partial file goes.
      EndAppDownload(view_id, id, &f);
    }
    return;
  }
  if (!item->IsInProgress() || IsWaiting(d.phase))
    return;  // nothing is reported before the app's answer
  if (d.phase == WebViewDownloadPhase::kInterrupted) {
    // Chromium resumed it itself (its automatic retries).
    d.phase = WebViewDownloadPhase::kProgressing;
    d.throttle.Ready(NowMs());
    EmitDownload(
        view_id,
        DownloadFields(id, d, laufey_common::kWebViewDownloadProgressing));
    return;
  }
  if (d.phase != WebViewDownloadPhase::kProgressing || item->IsPaused())
    return;
  if (d.throttle.Ready(NowMs()))
    EmitDownload(
        view_id,
        DownloadFields(id, d, laufey_common::kWebViewDownloadProgressing));
}

// Refuses a pending permission request (the page's request ends denied).
void DenyPermission(const ChildPermission& p) {
  if (p.media)
    p.media->Cancel();
  if (p.prompt)
    p.prompt->Continue(CEF_PERMISSION_RESULT_DENY);
}

// Every pending permission request of the view refused, each reported
// "cancelled" (a main-frame navigation, the view closing).
void CancelAppPermissions(uint32_t view_id) {
  for (;;) {
    ChildView* v = FindForAppEvents(view_id);
    if (!v || v->permissions.empty())
      return;
    auto it = v->permissions.begin();
    uint32_t id = it->first;
    ChildPermission p = std::move(it->second);
    v->permissions.erase(it);
    DenyPermission(p);
    Emit(view_id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
         laufey_common::WebViewPermissionCancelledJson(id));
  }
}

// The view is closing: every download it has not finished is cancelled and
// every pending request refused, each reported before CLOSED.
void EndAppRequests(uint32_t view_id) {
  for (;;) {
    ChildView* v = FindForAppEvents(view_id);
    if (!v || v->downloads.empty())
      break;
    EndAppDownload(view_id, v->downloads.begin()->first, nullptr);
  }
  CancelAppPermissions(view_id);
  CancelPendingCertErrorsOfView(view_id);
  {
    std::lock_guard<std::mutex> lock(PrivacyMutex());
    ViewPartitionsMap().erase(view_id);
    ViewPrivacyOverrides().erase(view_id);
  }
}

// Sends a request to the app: false (refuse it at once, no event) when the
// view already has LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS waiting.
bool RequestAppPermission(ChildView* v, ChildPermission pending,
                          laufey_common::WebViewPermissionFields f) {
  if (v->permissions.size() >= LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS) {
    std::cerr << "laufey: web view " << v->id << ": more than "
              << LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS
              << " permission requests wait for an answer; refusing one"
              << std::endl;
    return false;
  }
  uint32_t id = laufey_common::NextWebViewPermissionId();
  v->permissions[id] = std::move(pending);
  f.id = id;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
       laufey_common::WebViewPermissionRequestJson(f));
  return true;
}

// OnShowPermissionPrompt's kinds as PERMISSION_REQUEST names; false when one
// has no name (the request is then refused without an event). Clipboard is
// taken out before ("clipboardRead" decides it).
bool PromptPermissionNames(uint32_t requested, std::vector<std::string>* out) {
  struct Kind {
    uint32_t bits;
    const char* name;
  };
  static const Kind kKinds[] = {
      {CEF_PERMISSION_TYPE_CAMERA_STREAM |
           CEF_PERMISSION_TYPE_CAMERA_PAN_TILT_ZOOM,
       laufey_common::kWebViewPermissionCamera},
      {CEF_PERMISSION_TYPE_MIC_STREAM,
       laufey_common::kWebViewPermissionMicrophone},
      {CEF_PERMISSION_TYPE_GEOLOCATION,
       laufey_common::kWebViewPermissionGeolocation},
      {CEF_PERMISSION_TYPE_NOTIFICATIONS,
       laufey_common::kWebViewPermissionNotifications},
      {CEF_PERMISSION_TYPE_MIDI_SYSEX, laufey_common::kWebViewPermissionMidi},
      {CEF_PERMISSION_TYPE_POINTER_LOCK,
       laufey_common::kWebViewPermissionPointerLock},
      {CEF_PERMISSION_TYPE_STORAGE_ACCESS |
           CEF_PERMISSION_TYPE_TOP_LEVEL_STORAGE_ACCESS,
       laufey_common::kWebViewPermissionStorageAccess},
#if CEF_API_ADDED(14700)
      {CEF_PERMISSION_TYPE_SENSORS, laufey_common::kWebViewPermissionSensors},
#endif
      {CEF_PERMISSION_TYPE_WINDOW_MANAGEMENT,
       laufey_common::kWebViewPermissionWindowManagement},
      {CEF_PERMISSION_TYPE_LOCAL_FONTS,
       laufey_common::kWebViewPermissionLocalFonts},
      {CEF_PERMISSION_TYPE_FILE_SYSTEM_ACCESS,
       laufey_common::kWebViewPermissionFileSystem},
      {CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS,
       laufey_common::kWebViewPermissionMultipleDownloads},
  };
  uint32_t named = 0;
  for (const Kind& k : kKinds) {
    if (requested & k.bits) {
      out->push_back(k.name);
      named |= k.bits;
    }
  }
  return !out->empty() && (requested & ~named) == 0;
}

// Windows whose close waits for their child views' browsers to close
// (CloseBeforeWindow). UI thread only.
std::map<uint32_t, CefRefPtr<CefWindow>>& PendingWindowCloses() {
  static auto* pending = new std::map<uint32_t, CefRefPtr<CefWindow>>();
  return *pending;
}

// The last child browser of a closing window has closed: close the window
// again (its CanClose now goes on to the page's own browser).
void FinishWindowCloseIfReady(uint32_t window_id) {
  auto it = PendingWindowCloses().find(window_id);
  if (it == PendingWindowCloses().end())
    return;
  for (const auto& kv : Views()) {
    if (kv.second->window_id == window_id)
      return;
  }
  CefRefPtr<CefWindow> window = it->second;
  PendingWindowCloses().erase(it);
  CefPostTask(TID_UI, base::BindOnce(
                          [](CefRefPtr<CefWindow> w) {
                            if (w && !w->IsClosed())
                              w->Close();
                          },
                          window));
}

// "allowPopups": "window": opens a laufey window for a popup `opener` asked
// for (CEF's `popup_id`) and records the popup's view (its client and
// extra_info go back to CEF). False when none could open (no user gesture, a
// URL the view could not load, the popup limit, a window the app refused):
// the popup is then refused.
bool PreparePopupWindow(ChildView* opener, int popup_id, const std::string& url,
                        const CefPopupFeatures& features,
                        CefRefPtr<CefClient>* client,
                        CefRefPtr<CefDictionaryValue>* extra_info);

// --- Content blocking (API 66) ----------------------------------------------

// The "resource-type" bits a CEF resource type satisfies.
uint32_t ContentTypesOf(cef_resource_type_t type) {
  using namespace laufey_common;
  switch (type) {
    case RT_MAIN_FRAME:
    case RT_SUB_FRAME:
    case RT_NAVIGATION_PRELOAD_MAIN_FRAME:
    case RT_NAVIGATION_PRELOAD_SUB_FRAME:
      return kContentDocument;
    case RT_STYLESHEET:
      return kContentStyleSheet;
    case RT_SCRIPT:
    case RT_WORKER:
    case RT_SHARED_WORKER:
    case RT_SERVICE_WORKER:
      return kContentScript;
    case RT_IMAGE:
    case RT_FAVICON:
      return kContentImage;
    case RT_FONT_RESOURCE:
      return kContentFont;
    case RT_MEDIA:
      return kContentMedia;
    case RT_XHR:  // fetch() too
      return kContentRaw | kContentFetch;
    case RT_PING:
    case RT_CSP_REPORT:
      return kContentPing;
    default:
      return kContentOther;
  }
}

// What view `view_id`'s lists say about `request` (any thread).
laufey_common::ContentVerdict EvaluateContentRequest(
    uint32_t view_id, CefRefPtr<CefBrowser> browser,
    CefRefPtr<CefRequest> request) {
  laufey_common::ContentRequest r;
  r.url = request->GetURL().ToString();
  cef_resource_type_t type = request->GetResourceType();
  r.resource_types = ContentTypesOf(type);
  if (type == RT_MAIN_FRAME || type == RT_NAVIGATION_PRELOAD_MAIN_FRAME)
    r.top_url = r.url;
  else if (browser && browser->GetMainFrame())
    r.top_url = browser->GetMainFrame()->GetURL().ToString();
  return laufey_common::ContentRules::Instance().EvaluateForView(view_id, r,
                                                                 false);
}

// One request of a view with rule lists (IO thread).
class ContentRequestHandler : public CefResourceRequestHandler,
                              public CefCookieAccessFilter {
 public:
  ContentRequestHandler(uint32_t view_id, bool block_cookies,
                        bool block_3p_cookies, bool send_gpc,
                        bool has_content_rules)
      : view_id_(view_id),
        block_cookies_(block_cookies),
        block_3p_cookies_(block_3p_cookies),
        send_gpc_(send_gpc),
        has_content_rules_(has_content_rules) {}

  CefRefPtr<CefCookieAccessFilter> GetCookieAccessFilter(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
      CefRefPtr<CefRequest>) override {
    return (block_cookies_ || block_3p_cookies_) ? this : nullptr;
  }

  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser> browser,
                                   CefRefPtr<CefFrame>,
                                   CefRefPtr<CefRequest> request,
                                   CefRefPtr<CefCallback>) override {
    if (send_gpc_ && request)
      request->SetHeaderByName("Sec-GPC", "1", true);
    if (!has_content_rules_)
      return RV_CONTINUE;
    // Again for each redirect, with its URL.
    laufey_common::ContentVerdict verdict =
        EvaluateContentRequest(view_id_, browser, request);
    if (verdict.block) {
      laufey_common::ContentRules::Instance().NoteBlocked(view_id_);
      return RV_CANCEL;
    }
    if (verdict.make_https) {
      std::string secure =
          laufey_common::ContentMakeHttpsUrl(request->GetURL().ToString());
      if (!secure.empty())
        request->SetURL(secure);
    }
    return RV_CONTINUE;
  }

  bool CanSendCookie(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame>,
                     CefRefPtr<CefRequest> request, const CefCookie&) override {
    if (block_cookies_)
      return false;
    if (block_3p_cookies_ && request) {
      std::string req_host = HostFromUrlCef(request->GetURL().ToString());
      std::string top_host =
          HostFromUrlCef(request->GetFirstPartyForCookies().ToString());
      if (top_host.empty() && browser && browser->GetMainFrame())
        top_host = HostFromUrlCef(browser->GetMainFrame()->GetURL().ToString());
      if (!HostsSameSite(req_host, top_host))
        return false;
    }
    return true;
  }
  bool CanSaveCookie(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame>,
                     CefRefPtr<CefRequest> request, CefRefPtr<CefResponse>,
                     const CefCookie&) override {
    if (block_cookies_)
      return false;
    if (block_3p_cookies_ && request) {
      std::string req_host = HostFromUrlCef(request->GetURL().ToString());
      std::string top_host =
          HostFromUrlCef(request->GetFirstPartyForCookies().ToString());
      if (top_host.empty() && browser && browser->GetMainFrame())
        top_host = HostFromUrlCef(browser->GetMainFrame()->GetURL().ToString());
      if (!HostsSameSite(req_host, top_host))
        return false;
    }
    return true;
  }

 private:
  const uint32_t view_id_;
  const bool block_cookies_;
  const bool block_3p_cookies_;
  const bool send_gpc_;
  const bool has_content_rules_;
  IMPLEMENT_REFCOUNTING(ContentRequestHandler);
};

// css-display-none: the frame's document gets a style sheet hiding the
// selectors its lists name for it. UI thread.
void InjectContentStyles(uint32_t view_id, CefRefPtr<CefBrowser> browser,
                         CefRefPtr<CefFrame> frame) {
  laufey_common::ContentRules& rules = laufey_common::ContentRules::Instance();
  if (!frame || !rules.AnyFor(view_id))
    return;
  laufey_common::ContentRequest doc;
  doc.url = frame->GetURL().ToString();
  doc.top_url = frame->IsMain() || !browser || !browser->GetMainFrame()
                    ? doc.url
                    : browser->GetMainFrame()->GetURL().ToString();
  doc.resource_types = laufey_common::kContentDocument;
  std::string script = laufey_common::ContentStyleScript(
      rules.EvaluateForView(view_id, doc, true).selectors);
  if (!script.empty())
    frame->ExecuteJavaScript(script, doc.url, 0);
}

CefRect OverlayRect(ChildView* v);

// Every browser of a child view shares this client type (one per view).
class ChildClient : public CefClient,
                    public CefLifeSpanHandler,
                    public CefDisplayHandler,
                    public CefLoadHandler,
                    public CefRequestHandler,
                    public CefDownloadHandler,
                    public CefPermissionHandler,
                    public CefContextMenuHandler,
                    public CefFindHandler,
                    public CefKeyboardHandler,
                    public CefFocusHandler,
                    public CefDevToolsMessageObserver {
 public:
  explicit ChildClient(uint32_t id) : id_(id) {}

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override {
    return this;
  }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override {
    return this;
  }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override {
    return this;
  }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override {
    return this;
  }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override {
    return this;
  }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override {
    return this;
  }
  CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override {
    return this;
  }
  CefRefPtr<CefFindHandler> GetFindHandler() override {
    return this;
  }
  CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override {
    return this;
  }
  CefRefPtr<CefFocusHandler> GetFocusHandler() override {
    return this;
  }

  // Nothing a child page's renderer sends reaches laufey: it has no bridge,
  // and a compromised renderer's "laufey_call" is dropped here.
  bool OnProcessMessageReceived(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                CefProcessId,
                                CefRefPtr<CefProcessMessage>) override {
    return true;
  }

  // --- CefLifeSpanHandler ---

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    auto it = Views().find(id_);
    if (it == Views().end()) {
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    ChildView* v = it->second.get();
    v->browser = browser;
    if (v->opener_id) {
      // A popup's browser exists: no longer its opener's pending request.
      if (ChildView* opener = Find(v->opener_id))
        opener->pending_popups.erase(v->popup_id);
    }
    if (v->closing) {
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    v->devtools = browser->GetHost()->AddDevToolsMessageObserver(this);
    if (v->zoom > 0)
      browser->GetHost()->SetZoomLevel(ZoomLevel(v->zoom));
    if (v->devtools_on_create && v->inspectable)
      ShowDevToolsFor(browser);
    v->devtools_on_create = false;
    uint32_t id = id_;
    auto load_first = [id](bool, CefRefPtr<CefDictionaryValue>) {
      ChildView* view = Find(id);
      if (view && view->browser && !view->pending_url.empty()) {
        std::string url = view->pending_url;
        view->browser->GetMainFrame()->LoadURL(url);
      }
    };
    if (!v->options.user_agent.empty()) {
      // Before the first load: navigator.userAgent and the request header.
      CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
      params->SetString("userAgent", v->options.user_agent);
      SendDevTools(id, "Emulation.setUserAgentOverride", params, load_first);
    } else {
      load_first(true, nullptr);
    }
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int popup_id,
                     const CefString& target_url, const CefString&,
                     cef_window_open_disposition_t target_disposition,
                     bool user_gesture, const CefPopupFeatures& features,
                     CefWindowInfo&, CefRefPtr<CefClient>& client,
                     CefBrowserSettings& settings,
                     CefRefPtr<CefDictionaryValue>& extra_info,
                     bool*) override {
    ChildView* v = Find(id_);
    if (!v)
      return true;
    std::string url = target_url.ToString();
    if (url.empty())
      url = "about:blank";
    // A link the user opened elsewhere (Ctrl / Cmd or the middle button):
    // NEW_WINDOW with its tab disposition, whatever allowPopups says.
    if (const char* tab =
            LinkClickDisposition(v, target_disposition, user_gesture)) {
      if (laufey_common::IsAllowedWebViewNavigation(url))
        Emit(id_, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
             laufey_common::WebViewNewWindowJson(url, tab));
      return true;
    }
    bool popup = target_disposition == CEF_WOD_NEW_POPUP;
    if (v->options.popups == laufey_common::WebViewPopups::kWindow &&
        user_gesture &&
        PreparePopupWindow(v, popup_id, url, features, &client, &extra_info)) {
      if (v->options.has_background_color) {
        const auto& c = v->options.background_color;
        settings.background_color = CefColorSetARGB(c.a, c.r, c.g, c.b);
      }
      return false;  // CEF creates the popup browser (window.opener kept)
    }
    // No second browser: the policy decides where the URL goes.
    HandlePopup(v, url, popup);
    return true;
  }

  void OnBeforePopupAborted(CefRefPtr<CefBrowser>, int popup_id) override {
    ChildView* v = Find(id_);
    if (!v)
      return;
    auto it = v->pending_popups.find(popup_id);
    if (it == v->pending_popups.end())
      return;
    uint32_t popup = it->second;
    v->pending_popups.erase(it);
    laufey_cef_child_webview::Close(popup);  // its CLOSED, and its window
  }

  bool DoClose(CefRefPtr<CefBrowser>) override {
    return false;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    auto it = Views().find(id_);
    if (it == Views().end())
      return;
    ChildView* v = it->second.get();
    FailPending(v, "the web view is closed");
    // Closed by the browser itself: its downloads and requests end before
    // CLOSED (after Close they already have).
    EndAppRequests(id_);
    it = Views().find(id_);
    if (it == Views().end())
      return;
    v = it->second.get();
    v->devtools = nullptr;
    // The browser has closed: its view and overlay can go now.
    if (v->overlay && v->overlay->IsValid())
      v->overlay->Destroy();
    // Closed by the browser itself (not through Close): CLOSED now.
    WebViewSinks::Instance().Close(id_);
    // A popup's window goes with it (the page's window.close(), or
    // webview_close), unless the window is closing already.
    ClosePopupWindowOf(v);
    uint32_t window_id = v->window_id;
    Views().erase(it);
    FinishWindowCloseIfReady(window_id);
  }

  // --- CefDisplayHandler ---

  void OnTitleChange(CefRefPtr<CefBrowser>, const CefString& title) override {
    ChildView* v = Find(id_);
    if (!v)
      return;
    v->title = title.ToString();
    // A popup's window is titled after its page.
    if (v->options.popup_window && v->popup_window &&
        !v->popup_window->IsClosed())
      v->popup_window->SetTitle(v->title);
    Emit(id_, LAUFEY_WEBVIEW_EVENT_TITLE,
         laufey_common::WebViewTitleJson(v->title));
  }

  void OnAddressChange(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                       const CefString&) override {
    ChildView* v = Find(id_);
    if (v && frame && frame->IsMain())
      MaybeSendUrl(v);
  }

  void OnFullscreenModeChange(CefRefPtr<CefBrowser>, bool fullscreen) override {
    ChildView* v = Find(id_);
    if (!v)
      return;
    CefRefPtr<CefWindow> win =
        v->page_view ? v->page_view->GetWindow() : nullptr;
    if (fullscreen) {
      if (!v->in_element_fullscreen) {
        v->in_element_fullscreen = true;
        v->parent_was_fullscreen = win && win->IsFullscreen();
        if (win && !v->parent_was_fullscreen)
          win->SetFullscreen(true);
      }
      if (v->overlay && v->overlay->IsValid())
        v->overlay->SetBounds(OverlayRect(v));
    } else if (v->in_element_fullscreen) {
      v->in_element_fullscreen = false;
      bool restore_parent = !v->parent_was_fullscreen;
      v->parent_was_fullscreen = false;
      if (win && restore_parent)
        win->SetFullscreen(false);
      if (v->overlay && v->overlay->IsValid())
        v->overlay->SetBounds(OverlayRect(v));
    }
  }

  bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t level,
                        const CefString& message, const CefString& source,
                        int line) override {
    ChildView* v = Find(id_);
    if (!v)
      return false;
    int64_t second = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    if (second != v->console_second) {
      v->console_second = second;
      v->console_count = 0;
    }
    if (++v->console_count > kConsolePerSecond)
      return false;
    std::string text = message.ToString();
    if (text.size() > kConsoleMaxBytes)
      text.resize(kConsoleMaxBytes);
    Emit(id_, LAUFEY_WEBVIEW_EVENT_CONSOLE,
         laufey_common::WebViewConsoleJson(ConsoleLevel(level), text,
                                           source.ToString(), line));
    return false;
  }

  // --- CefLoadHandler ---

  void OnLoadingStateChange(CefRefPtr<CefBrowser>, bool isLoading,
                            bool canGoBack, bool canGoForward) override {
    ChildView* v = Find(id_);
    if (!v)
      return;
    // The URL event carries the history edges after the entry commits:
    // OnAddressChange can come before CefBrowser::CanGoBack moves.
    v->history_known = true;
    v->can_back = canGoBack;
    v->can_forward = canGoForward;
    MaybeSendUrl(v);
    if (!isLoading && strcmp(v->load, "loading") == 0)
      v->load = "complete";  // stopped
  }

  void OnLoadStart(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                   TransitionType) override {
    if (Find(id_)) {
      InjectContentStyles(id_, browser, frame);  // every frame's document
      if (frame && EffectivePrivacyForView(id_).global_privacy_control) {
        frame->ExecuteJavaScript(laufey_common::kWebViewGpcScript,
                                 frame->GetURL(), 0);
      }
    }
    ChildView* v = Find(id_);
    if (!v || !frame || !frame->IsMain() || v->suppress_load_events)
      return;
    std::string url = frame->GetURL().ToString();
    if (url == "about:blank" && !v->url_sent)
      return;  // the blank page every browser starts on
    ReapplyZoom(v);
    SetLoad(v, "interactive", url);
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED, BuildCefSecurityJson(v));
  }

  void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                 int) override {
    ChildView* v = Find(id_);
    if (!v || !frame || !frame->IsMain() || v->suppress_load_events)
      return;
    std::string url = frame->GetURL().ToString();
    if (url == "about:blank" && !v->url_sent)
      return;
    ReapplyZoom(v);
    SetLoad(v, "complete", url);
    MaybeSendUrl(v);
  }

  void OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                   ErrorCode errorCode, const CefString& errorText,
                   const CefString& failedUrl) override {
    ChildView* v = Find(id_);
    if (!v || !frame || !frame->IsMain())
      return;
    const char* code = LoadErrorCode(errorCode);
    if (!code) {
      if (!browser->IsLoading())
        v->load = "complete";
      return;
    }
    std::string message = errorText.ToString();
    if (message.empty())
      message = "the page could not be loaded";
    SetLoad(v, "failed", failedUrl.ToString(), code, message);
    // The error page that may follow is not the page's load.
    v->suppress_load_events = true;
  }

  // --- CefRequestHandler ---

  bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                      CefRefPtr<CefRequest> request, bool,
                      bool is_redirect) override {
    ChildView* v = Find(id_);
    if (!v)
      return true;
    if (!frame || !frame->IsMain())
      return false;  // frames inside the page load what the page asks
    std::string url = request->GetURL().ToString();
    if (!laufey_common::IsAllowedWebViewNavigationWithFileRoot(
            url, v->allowed_file_root))
      return true;  // cancel: file:, data:, javascript:, app schemes...
    if (!is_redirect) {
      // A new top-level navigation: the blocked count starts again (API 66).
      laufey_common::ContentRules::Instance().ResetBlocked(id_);
      // A new document: what the old one asked for goes unanswered.
      CancelAppPermissions(id_);
      CancelPendingCertErrorsOfView(id_);
      v = Find(id_);
      if (!v)
        return true;
      v->cert_bypassed = false;
      v->last_cert_errors.clear();
      v->last_cert_chain_b64.clear();
    }
    if (!is_redirect && url != "about:blank") {
      v->suppress_load_events = false;
      SetLoad(v, "loading", url);
    }
    return false;
  }

  // Content blocking (API 66) & privacy policy (API 69; IO thread).
  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
      CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame>,
      CefRefPtr<CefRequest> request, bool, bool, const CefString&,
      bool&) override {
    if (!request)
      return nullptr;
    bool has_rules = laufey_common::ContentRules::Instance().AnyFor(id_);
    PartitionPrivacyState priv = EffectivePrivacyForView(id_);
    if (!has_rules && !priv.block_third_party_cookies &&
        !priv.global_privacy_control)
      return nullptr;
    bool block_cookies =
        has_rules &&
        EvaluateContentRequest(id_, browser, request).block_cookies;
    return new ContentRequestHandler(id_, block_cookies,
                                     priv.block_third_party_cookies,
                                     priv.global_privacy_control, has_rules);
  }

  bool OnCertificateError(CefRefPtr<CefBrowser>, cef_errorcode_t,
                          const CefString& request_url,
                          CefRefPtr<CefSSLInfo> ssl_info,
                          CefRefPtr<CefCallback> callback) override {
    CEF_REQUIRE_UI_THREAD();
    ChildView* v = Find(id_);
    if (!v || !callback ||
        CountPendingCertErrorsForView(id_) >=
            LAUFEY_WEBVIEW_MAX_PENDING_CERT_ERRORS) {
      return false;
    }
    std::string url = request_url.ToString();
    std::string host = HostFromUrlCef(url);
    std::vector<std::string> errors =
        ssl_info ? ClassifyCefCertStatus(ssl_info->GetCertStatus())
                 : std::vector<std::string>{"invalid"};
    std::vector<std::string> chain =
        ssl_info ? ExtractCefCertChainB64(ssl_info->GetX509Certificate())
                 : std::vector<std::string>{};
    uint64_t req_id = NextCertErrorId();
    PendingCertError p;
    p.id = req_id;
    p.view_id = id_;
    p.callback = callback;
    PendingCertErrors()[req_id] = std::move(p);
    v->last_cert_errors = errors;
    v->last_cert_chain_b64 = chain;
    Emit(id_, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
         laufey_common::WebViewCertErrorJson(req_id, "requested", url, host,
                                             true, errors, chain));
    return true;
  }

  bool OnRenderProcessUnresponsive(
      CefRefPtr<CefBrowser>,
      CefRefPtr<CefUnresponsiveProcessCallback> callback) override {
    CEF_REQUIRE_UI_THREAD();
    if (Find(id_)) {
      Emit(id_, LAUFEY_WEBVIEW_EVENT_RESPONSIVE,
           laufey_common::WebViewResponsiveJson(false));
      if (callback)
        callback->Wait();
      return true;
    }
    return false;
  }

  void OnRenderProcessResponsive(CefRefPtr<CefBrowser>) override {
    CEF_REQUIRE_UI_THREAD();
    if (Find(id_)) {
      Emit(id_, LAUFEY_WEBVIEW_EVENT_RESPONSIVE,
           laufey_common::WebViewResponsiveJson(true));
    }
  }

  void OnRenderProcessTerminated(CefRefPtr<CefBrowser>,
                                 TerminationStatus status, int error_code,
                                 const CefString&) override {
    CEF_REQUIRE_UI_THREAD();
    if (ChildView* v = Find(id_)) {
      const char* reason = "unknown";
      switch (status) {
        case TS_ABNORMAL_TERMINATION:
        case TS_PROCESS_CRASHED:
          reason = "crash";
          break;
        case TS_PROCESS_OOM:
          reason = "memory";
          break;
        case TS_PROCESS_WAS_KILLED:
          reason = "killed";
          break;
        default:
          break;
      }
      CancelPendingCertErrorsOfView(id_);
      Emit(id_, LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED,
           laufey_common::WebViewProcessTerminatedJson(reason, true,
                                                       error_code));
      SetLoad(v, "failed",
              v->browser && v->browser->GetMainFrame()
                  ? v->browser->GetMainFrame()->GetURL().ToString()
                  : v->pending_url,
              "failed", "the page's renderer process ended");
    }
  }

  // A link without a target opened in a new tab or window (Ctrl / Cmd, the
  // middle button, Shift): never in this view.
  bool OnOpenURLFromTab(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                        const CefString& target_url,
                        cef_window_open_disposition_t target_disposition,
                        bool user_gesture) override {
    ChildView* v = Find(id_);
    if (!v)
      return true;
    std::string url = target_url.ToString();
    if (const char* tab =
            LinkClickDisposition(v, target_disposition, user_gesture)) {
      if (laufey_common::IsAllowedWebViewNavigation(url))
        Emit(id_, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
             laufey_common::WebViewNewWindowJson(url, tab));
      return true;
    }
    // Not a popup the page opened (no window.opener to keep): under
    // "window" it is refused as under "deny".
    HandlePopup(v, url, target_disposition == CEF_WOD_NEW_POPUP);
    return true;
  }

  // --- CefDownloadHandler ---

  bool CanDownload(CefRefPtr<CefBrowser>, const CefString& url,
                   const CefString&) override {
    ChildView* v = Find(id_);
    if (!v)
      return false;
    switch (v->options.downloads) {
      case laufey_common::WebViewDownloads::kAsk:
      case laufey_common::WebViewDownloads::kApp:
        return true;
      case laufey_common::WebViewDownloads::kBrowser:
        OpenInBrowser(url.ToString());
        return false;
      case laufey_common::WebViewDownloads::kDeny:
        return false;
    }
    return false;
  }

  bool OnBeforeDownload(
      CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> download_item,
      const CefString& suggested_name,
      CefRefPtr<CefBeforeDownloadCallback> callback) override {
    ChildView* v = Find(id_);
    if (v && v->options.downloads == laufey_common::WebViewDownloads::kApp)
      return BeginAppDownload(v, download_item, suggested_name.ToString(),
                              callback);
    if (!v || v->options.downloads != laufey_common::WebViewDownloads::kAsk)
      return false;
    callback->Continue("", true);  // the OS save dialog
    return true;
  }

  void OnDownloadUpdated(CefRefPtr<CefBrowser>,
                         CefRefPtr<CefDownloadItem> download_item,
                         CefRefPtr<CefDownloadItemCallback> callback) override {
    uint32_t cef_id = download_item->GetId();
    // One laufey ended before CEF did: cancelled until CEF says so.
    auto c = CancelOnUpdate().find(id_);
    if (c != CancelOnUpdate().end() && c->second.count(cef_id)) {
      if (download_item->IsCanceled() || download_item->IsComplete()) {
        c->second.erase(cef_id);
        if (c->second.empty())
          CancelOnUpdate().erase(c);
      } else {
        callback->Cancel();  // may report the item back before it returns
      }
      return;
    }
    // Chromium may report a download after its view closed: by id only.
    ChildView* v = FindForAppEvents(id_);
    if (!v)
      return;
    auto m = v->download_ids.find(cef_id);
    if (m == v->download_ids.end())
      return;
    uint32_t id = m->second;
    auto d = v->downloads.find(id);
    if (d == v->downloads.end())
      return;
    d->second.item = callback;
    UpdateAppDownload(id_, id, download_item);
  }

  // --- CefPermissionHandler ---

  bool OnRequestMediaAccessPermission(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
      const CefString& requesting_origin, uint32_t requested_permissions,
      CefRefPtr<CefMediaAccessCallback> callback) override {
    ChildView* v = Find(id_);
    if (v &&
        v->options.permissions == laufey_common::WebViewPermissions::kApp) {
      AskAppMedia(v, frame, requesting_origin.ToString(), requested_permissions,
                  callback);
      return true;
    }
    if (!v ||
        v->options.permissions != laufey_common::WebViewPermissions::kAsk) {
      callback->Cancel();
      return true;
    }
    AskPermission(v->window_id, requesting_origin.ToString(),
                  PermissionText(requested_permissions, 0),
                  [callback, requested_permissions](bool allowed) {
                    if (allowed)
                      callback->Continue(requested_permissions);
                    else
                      callback->Cancel();
                  });
    return true;
  }

  bool OnShowPermissionPrompt(
      CefRefPtr<CefBrowser>, uint64_t prompt_id,
      const CefString& requesting_origin, uint32_t requested_permissions,
      CefRefPtr<CefPermissionPromptCallback> callback) override {
    ChildView* v = Find(id_);
    if (!v) {
      callback->Continue(CEF_PERMISSION_RESULT_DENY);
      return true;
    }
    // The clipboard (navigator.clipboard.read / readText; writes on a user
    // gesture need no prompt) follows "clipboardRead", never a prompt.
    if (requested_permissions & CEF_PERMISSION_TYPE_CLIPBOARD) {
      if (!v->options.clipboard_read) {
        callback->Continue(CEF_PERMISSION_RESULT_DENY);
        return true;
      }
      requested_permissions &=
          ~static_cast<uint32_t>(CEF_PERMISSION_TYPE_CLIPBOARD);
      if (!requested_permissions) {
        callback->Continue(CEF_PERMISSION_RESULT_ACCEPT);
        return true;
      }
    }
    if (v->options.permissions == laufey_common::WebViewPermissions::kApp) {
      AskAppPrompt(v, prompt_id, requesting_origin.ToString(),
                   requested_permissions, callback);
      return true;
    }
    // "downloads": "app" decides each download itself: Chromium's "download
    // multiple files" prompt (a page's later downloads without a click)
    // must not refuse them before the app hears of them.
    if (requested_permissions == CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS &&
        v->options.downloads == laufey_common::WebViewDownloads::kApp) {
      callback->Continue(CEF_PERMISSION_RESULT_ACCEPT);
      return true;
    }
    if (v->options.permissions != laufey_common::WebViewPermissions::kAsk) {
      callback->Continue(CEF_PERMISSION_RESULT_DENY);
      return true;
    }
    AskPermission(v->window_id, requesting_origin.ToString(),
                  PermissionText(0, requested_permissions),
                  [callback](bool allowed) {
                    callback->Continue(allowed ? CEF_PERMISSION_RESULT_ACCEPT
                                               : CEF_PERMISSION_RESULT_DENY);
                  });
    return true;
  }

  // Chromium withdrew a prompt (the page navigated, the request was
  // dropped): one still waiting for the app is reported cancelled.
  void OnDismissPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t prompt_id,
                                 cef_permission_request_result_t) override {
    ChildView* v = Find(id_);
    if (!v)
      return;
    for (auto it = v->permissions.begin(); it != v->permissions.end(); ++it) {
      if (it->second.prompt && it->second.prompt_id == prompt_id) {
        uint32_t id = it->first;
        v->permissions.erase(it);
        Emit(id_, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
             laufey_common::WebViewPermissionCancelledJson(id));
        return;
      }
    }
  }

  // --- CefContextMenuHandler ---

  void OnBeforeContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                           CefRefPtr<CefContextMenuParams> params,
                           CefRefPtr<CefMenuModel> model) override {
    // view-source: is not an http(s) page this view may load.
    model->Remove(MENU_ID_VIEW_SOURCE);
    ChildView* v = Find(id_);
    if (!v)
      return;
    laufey_common::WebViewContextMenuFields f;
    // View coordinates (DIP), which are the view's CSS px.
    f.x = params->GetXCoord();
    f.y = params->GetYCoord();
    f.link_url = params->GetLinkUrl().ToString();
    f.media_type = ContextMediaType(params->GetMediaType());
    if (params->GetMediaType() == CM_MEDIATYPE_IMAGE)
      f.image_url = params->GetSourceUrl().ToString();
    f.selection_text = params->GetSelectionText().ToString();
    f.is_editable = params->IsEditable();
    Emit(id_, LAUFEY_WEBVIEW_EVENT_CONTEXT_MENU,
         laufey_common::WebViewContextMenuJson(f));
    // "app": the app shows its own menu; an empty model shows none.
    if (v->options.app_context_menu)
      model->Clear();
  }

  // --- CefFindHandler ---

  void OnFindResult(CefRefPtr<CefBrowser>, int, int count, const CefRect&,
                    int active_match, bool final_update) override {
    ChildView* v = Find(id_);
    if (!v || !final_update || v->find_text.empty())
      return;
    Emit(id_, LAUFEY_WEBVIEW_EVENT_FIND_RESULT,
         laufey_common::WebViewFindResultJson(count, active_match));
  }

  // --- CefKeyboardHandler ---

  // Before the renderer: "forwardKeys" marked '!', the app menu, then the
  // other "forwardKeys" (consumed); a held forwarded key's keyup (consumed).
  bool OnPreKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& event,
                     CefEventHandle os_event, bool*) override {
    ChildView* v = Find(id_);
    if (!v)
      return false;
    laufey_common::WebViewKeyFields f = KeyFields(event, true);
    if (IsKeyDown(event)) {
      // For a link this keydown may activate (Ctrl+Enter).
      v->key_ms = SteadyMs();
#if defined(__APPLE__)
      v->key_primary = f.meta_key;
#else
      v->key_primary = f.ctrl_key;
#endif
      v->key_shift = f.shift_key;
    }
    if (event.type == KEYEVENT_KEYUP)
      return SendKeyUp(v, f);
    if (!IsKeyDown(event))
      return false;
    if (!laufey_common::WebViewKeyMatchesBeforeMenu(
            v->options.forward_keys, f.code, f.alt_key, f.ctrl_key, f.meta_key,
            f.shift_key)) {
      if (RunMenuAccelerator(v, f, os_event))
        return true;
      v = Find(id_);
      if (!v || !laufey_common::WebViewKeyMatches(v->options.forward_keys,
                                                  f.code, f.alt_key, f.ctrl_key,
                                                  f.meta_key, f.shift_key))
        return false;
    }
#if defined(__APPLE__)
    LaufeyCefEnsureKeyUpMonitorMac();
#endif
    v->held_keys.Press(f.code, f.key);
    Emit(id_, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
    return true;
  }

  // A keydown the page did not handle (not prevented, no editor used it).
  bool OnKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& event,
                  CefEventHandle) override {
    if (Find(id_) && IsKeyDown(event))
      Emit(id_, LAUFEY_WEBVIEW_EVENT_KEY,
           laufey_common::WebViewKeyJson(KeyFields(event, false)));
    return false;
  }

  // --- CefFocusHandler ---

  void OnGotFocus(CefRefPtr<CefBrowser>) override {
    NoteFocus(id_, true);
  }

  // --- CefDevToolsMessageObserver ---

  void OnDevToolsMethodResult(CefRefPtr<CefBrowser>, int message_id,
                              bool success, const void* result,
                              size_t result_size) override {
    auto it = Views().find(id_);
    if (it == Views().end())
      return;
    auto p = it->second->pending.find(message_id);
    if (p == it->second->pending.end())
      return;
    DevToolsCallback cb = std::move(p->second);
    it->second->pending.erase(p);
    CefRefPtr<CefDictionaryValue> dict;
    CefRefPtr<CefValue> value =
        CefParseJSON(result, result_size, JSON_PARSER_RFC);
    if (value && value->GetType() == VTYPE_DICTIONARY)
      dict = value->GetDictionary();
    cb(success, dict ? dict : CefDictionaryValue::Create());
  }

  void OnDevToolsEvent(CefRefPtr<CefBrowser>, const CefString& method,
                       const void* params, size_t params_size) override {
    auto it = Views().find(id_);
    if (it == Views().end())
      return;
    std::string m = method.ToString();
    if (!it->second->cdp_events.count(m))
      return;
    std::string params_json =
        (params && params_size > 0)
            ? std::string(static_cast<const char*>(params), params_size)
            : "{}";
    Emit(id_, LAUFEY_WEBVIEW_EVENT_CDP_EVENT,
         laufey_common::WebViewCdpEventJson(m, params_json));
  }

 private:
  // "downloads": "app": keeps the download waiting under a laufey id and
  // sends "requested".
  bool BeginAppDownload(ChildView* v, CefRefPtr<CefDownloadItem> item,
                        const std::string& suggested_name,
                        CefRefPtr<CefBeforeDownloadCallback> callback) {
    uint32_t cef_id = item->GetId();
    std::string url = item->GetURL().ToString();
    if (url.empty())
      url = item->GetOriginalUrl().ToString();
    size_t waiting = 0;
    for (const auto& kv : v->downloads) {
      if (IsWaiting(kv.second.phase))
        ++waiting;
    }
    if (waiting >= LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS) {
      std::string shown = url.size() > 200 ? url.substr(0, 200) + "..." : url;
      std::cerr << "laufey: not downloading " << shown << ": "
                << LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS
                << " downloads of the web view already wait for an answer"
                << std::endl;
      // Never continued (the callback released): cancelled.
      CancelOnUpdate()[id_].insert(cef_id);
      return true;
    }
    ChildDownload d;
    d.cef_id = cef_id;
    d.url = url;
    d.filename = suggested_name.empty()
                     ? item->GetSuggestedFileName().ToString()
                     : suggested_name;
    d.mime_type = item->GetMimeType().ToString();
    if (item->GetTotalBytes() > 0)
      d.total_bytes = item->GetTotalBytes();
    d.before = callback;
    uint32_t id = laufey_common::NextWebViewDownloadId();
    v->download_ids[cef_id] = id;
    laufey_common::WebViewDownloadFields f =
        DownloadFields(id, d, laufey_common::kWebViewDownloadRequested);
    f.received_bytes = 0;
    v->downloads[id] = std::move(d);
    EmitDownload(id_, f);
    return true;
  }

  // "permissions": "app": getUserMedia / getDisplayMedia.
  void AskAppMedia(ChildView* v, CefRefPtr<CefFrame> frame,
                   const std::string& requesting_origin, uint32_t requested,
                   CefRefPtr<CefMediaAccessCallback> callback) {
    const uint32_t screen = CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE |
                            CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE;
    const uint32_t known = CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE |
                           CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE | screen;
    laufey_common::WebViewPermissionFields f;
    if (requested & CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE)
      f.permissions.push_back(laufey_common::kWebViewPermissionCamera);
    if (requested & CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE)
      f.permissions.push_back(laufey_common::kWebViewPermissionMicrophone);
    if (requested & screen)
      f.permissions.push_back(laufey_common::kWebViewPermissionScreen);
    if (f.permissions.empty() || (requested & ~known)) {
      callback->Cancel();
      return;
    }
    f.origin = laufey_common::WebViewOriginOf(requesting_origin);
    if (frame) {
      f.frame_is_main = frame->IsMain() ? 1 : 0;
      f.frame_origin =
          laufey_common::WebViewOriginOf(frame->GetURL().ToString());
    }
    ChildPermission p;
    p.media = callback;
    p.media_permissions = requested;
    if (!RequestAppPermission(v, std::move(p), std::move(f)))
      callback->Cancel();
  }

  // "permissions": "app": a Chromium permission prompt (no frame).
  void AskAppPrompt(ChildView* v, uint64_t prompt_id,
                    const std::string& requesting_origin, uint32_t requested,
                    CefRefPtr<CefPermissionPromptCallback> callback) {
    laufey_common::WebViewPermissionFields f;
    if (!PromptPermissionNames(requested, &f.permissions)) {
      callback->Continue(CEF_PERMISSION_RESULT_DENY);
      return;
    }
    f.origin = laufey_common::WebViewOriginOf(requesting_origin);
    ChildPermission p;
    p.prompt = callback;
    p.prompt_id = prompt_id;
    if (!RequestAppPermission(v, std::move(p), std::move(f)))
      callback->Continue(CEF_PERMISSION_RESULT_DENY);
  }

  uint32_t id_;
  IMPLEMENT_REFCOUNTING(ChildClient);
};

class ChildViewDelegate : public CefBrowserViewDelegate {
 public:
  explicit ChildViewDelegate(uint32_t id) : id_(id) {}

  // Overlay browser views must be Alloy style (a Chrome-style browser needs
  // a window of its own).
  cef_runtime_style_t GetBrowserRuntimeStyle() override {
    return CEF_RUNTIME_STYLE_ALLOY;
  }
  void OnFocus(CefRefPtr<CefView>) override {
    NoteFocus(id_, true);
  }
  void OnBlur(CefRefPtr<CefView>) override {
    NoteFocus(id_, false);
  }
  // A popup of this view ("allowPopups": "window") gets a delegate of its
  // own; DevTools keep CEF's default.
  CefRefPtr<CefBrowserViewDelegate> GetDelegateForPopupBrowserView(
      CefRefPtr<CefBrowserView>, const CefBrowserSettings&,
      CefRefPtr<CefClient> client, bool is_devtools) override;
  // A popup's BrowserView: laid over its laufey window's page (true), never
  // a window of CEF's.
  bool OnPopupBrowserViewCreated(CefRefPtr<CefBrowserView>,
                                 CefRefPtr<CefBrowserView> popup_browser_view,
                                 bool is_devtools) override;

 private:
  uint32_t id_;
  IMPLEMENT_REFCOUNTING(ChildViewDelegate);
};

CefRect OverlayRect(ChildView* v) {
  CefRect page = v->page_view ? v->page_view->GetBounds() : CefRect();
  // A popup's view, or a child view in HTML5 element fullscreen, fills its
  // window's page area.
  if (v->options.popup_window || v->in_element_fullscreen)
    return page;
  auto round = [](double d) {
    return static_cast<int>(d < 0 ? d - 0.5 : d + 0.5);
  };
  return CefRect(page.x + round(v->bounds.x), page.y + round(v->bounds.y),
                 round(v->bounds.width), round(v->bounds.height));
}

CefRefPtr<CefBrowserViewDelegate>
ChildViewDelegate::GetDelegateForPopupBrowserView(CefRefPtr<CefBrowserView>,
                                                  const CefBrowserSettings&,
                                                  CefRefPtr<CefClient> client,
                                                  bool is_devtools) {
  if (!is_devtools && client) {
    for (const auto& kv : Views()) {
      if (kv.second->client && kv.second->client.get() == client.get() &&
          kv.second->opener_id == id_)
        return new ChildViewDelegate(kv.first);
    }
  }
  return this;
}

// A popup view that can't be laid over its window (the window closed in
// the meantime, or the overlay was refused): closed once CEF has finished
// creating its browser (OnAfterCreated has run), never from inside the
// creation itself.
void ClosePopupLater(uint32_t id) {
  CefPostTask(
      TID_UI,
      base::BindOnce(
          [](uint32_t popup) { laufey_cef_child_webview::Close(popup); }, id));
}

bool ChildViewDelegate::OnPopupBrowserViewCreated(
    CefRefPtr<CefBrowserView>, CefRefPtr<CefBrowserView> popup_browser_view,
    bool is_devtools) {
  if (is_devtools || !popup_browser_view)
    return false;  // DevTools: CEF's own window
  // CEF calls this before the popup's OnAfterCreated
  // (AlloyBrowserHostImpl::CreateInternal: PopupBrowserCreated, then
  // OnAfterCreated), so the record's `browser` is not set yet: the popup is
  // found by the client OnBeforePopup gave it (PreparePopupWindow), which
  // its browser already carries.
  CefRefPtr<CefBrowser> browser = popup_browser_view->GetBrowser();
  CefRefPtr<CefClient> client =
      browser ? browser->GetHost()->GetClient() : nullptr;
  ChildView* v = nullptr;
  for (const auto& kv : Views()) {
    ChildView* c = kv.second.get();
    if (c->opener_id == id_ && client && c->client &&
        c->client.get() == client.get()) {
      v = c;
      break;
    }
  }
  // Not ours (its OnAfterCreated finds no record and closes it), or not
  // hostable any more: CEF's own window holds it for the moment (false), as
  // nothing may close the browser before its OnAfterCreated.
  if (!v)
    return false;
  if (v->closing || !v->popup_window || v->popup_window->IsClosed()) {
    ClosePopupLater(v->id);
    return false;
  }
  CefRefPtr<CefOverlayController> overlay = v->popup_window->AddOverlayView(
      popup_browser_view, CEF_DOCKING_MODE_CUSTOM, true);
  if (!overlay) {
    ClosePopupLater(v->id);  // its CLOSED, and its window
    return false;
  }
  v->view = popup_browser_view;
  v->overlay = overlay;
  v->overlay->SetBounds(OverlayRect(v));
  v->overlay->SetVisible(true);
  popup_browser_view->RequestFocus();
  // The window may not have laid its page out yet: placed again once it
  // has (OnLayoutChanged / OnWindowBoundsChanged do too).
  CefPostTask(TID_UI,
              base::BindOnce(
                  [](uint32_t window_id) {
                    laufey_cef_child_webview::RelayoutForWindow(window_id);
                  },
                  v->window_id));
  return true;
}

bool PreparePopupWindow(ChildView* opener, int popup_id, const std::string& url,
                        const CefPopupFeatures& features,
                        CefRefPtr<CefClient>* client,
                        CefRefPtr<CefDictionaryValue>* extra_info) {
  if (!laufey_common::IsAllowedWebViewNavigation(url) ||
      !WebViewSinks::Instance().CanAddPopup(opener->id))
    return false;
  laufey_common::WebViewPopupFeatures f;
  f.has_x = features.xSet != 0;
  f.x = features.x;
  f.has_y = features.ySet != 0;
  f.y = features.y;
  f.has_width = features.widthSet != 0;
  f.width = features.width;
  f.has_height = features.heightSet != 0;
  f.height = features.height;
  CefRefPtr<CefWindow> window;
  CefRefPtr<CefBrowserView> page;
  uint32_t window_id = LaufeyCefCreatePopupWindow(
      laufey_common::WebViewPopupWindowGeometry(f), &window, &page);
  if (!window_id)
    return false;
  uint32_t id = WebViewSinks::Instance().AddPopup(window_id, opener->id);
  if (!id) {
    LaufeyCefClosePopupWindow(window_id);
    return false;
  }
  auto v = std::make_unique<ChildView>();
  v->id = id;
  v->window_id = window_id;
  v->options = opener->options;
  v->options.url = url;
  v->options.popup_window = true;
  v->options.visible = true;
  v->bounds = {};
  v->visible = true;
  v->page_view = page;
  v->popup_window = window;
  v->opener_id = opener->id;
  v->popup_id = popup_id;
  v->client = new ChildClient(id);
  *client = v->client;
  // Content blocking (API 66): the opener's own lists and allowed sites, or
  // the partition's lists.
  laufey_common::ContentRules::Instance().NoteView(id, v->options.partition,
                                                   opener->id);
  Views()[id] = std::move(v);
  opener->pending_popups[popup_id] = id;
  // The renderer gives the popup no bridge either.
  *extra_info = CefDictionaryValue::Create();
  (*extra_info)->SetBool(kExtraInfoKey, true);
  Emit(opener->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
       laufey_common::WebViewPopupWindowJson(url, window_id, id));
  return true;
}

// Evaluate's steps: the main frame id, an isolated world in it, the script,
// then the result serialized in that world.
void EvalSerialize(uint32_t id, int context_id,
                   CefRefPtr<CefDictionaryValue> remote,
                   std::function<void(int32_t, std::string)> done) {
  CefRefPtr<CefDictionaryValue> arg = CefDictionaryValue::Create();
  if (remote->GetType("objectId") == VTYPE_STRING) {
    arg->SetString("objectId", remote->GetString("objectId"));
  } else if (remote->GetType("unserializableValue") == VTYPE_STRING) {
    arg->SetString("unserializableValue",
                   remote->GetString("unserializableValue"));
  } else if (remote->HasKey("value")) {
    arg->SetValue("value", remote->GetValue("value"));
  }  // else undefined
  CefRefPtr<CefListValue> args = CefListValue::Create();
  args->SetDictionary(0, arg);
  CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
  params->SetString("functionDeclaration",
                    laufey_common::kWebViewSerializeFunction);
  params->SetInt("executionContextId", context_id);
  params->SetList("arguments", args);
  params->SetBool("returnByValue", true);
  params->SetString("objectGroup", "laufey-webview-eval");
  SendDevTools(
      id, "Runtime.callFunctionOn", params,
      [id, done](bool success, CefRefPtr<CefDictionaryValue> r) {
        CefRefPtr<CefDictionaryValue> release = CefDictionaryValue::Create();
        release->SetString("objectGroup", "laufey-webview-eval");
        SendDevTools(id, "Runtime.releaseObjectGroup", release,
                     [](bool, CefRefPtr<CefDictionaryValue>) {});
        if (!success) {
          done(Find(id) ? LAUFEY_WEBVIEW_FAILED : LAUFEY_WEBVIEW_CLOSED,
               ErrorMessage(r, "the result could not be read"));
          return;
        }
        if (r->GetType("exceptionDetails") == VTYPE_DICTIONARY) {
          std::string text =
              ExceptionText(r->GetDictionary("exceptionDetails"));
          const std::string prefix = "TypeError: not_serializable: ";
          if (text.rfind(prefix, 0) == 0)
            text = text.substr(prefix.size());
          done(LAUFEY_WEBVIEW_NOT_SERIALIZABLE, text);
          return;
        }
        CefRefPtr<CefDictionaryValue> result =
            r->GetType("result") == VTYPE_DICTIONARY
                ? r->GetDictionary("result")
                : nullptr;
        if (!result || result->GetType("value") != VTYPE_STRING) {
          done(LAUFEY_WEBVIEW_FAILED, "the result could not be read");
          return;
        }
        done(LAUFEY_WEBVIEW_OK, result->GetString("value").ToString());
      });
}

}  // namespace

uint32_t Capabilities() {
  return LAUFEY_WEBVIEW_CAP_SUPPORTED | LAUFEY_WEBVIEW_CAP_CAPTURE |
         // CefKeyboardHandler (ChildClient).
         LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS |
         LAUFEY_WEBVIEW_CAP_FORWARD_KEYS | LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS |
         LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU |
         LAUFEY_WEBVIEW_CAP_KEY_UP | LAUFEY_WEBVIEW_CAP_BLUR |
         LAUFEY_WEBVIEW_CAP_EVALUATE | LAUFEY_WEBVIEW_CAP_PERMISSION_PROMPTS |
         LAUFEY_WEBVIEW_CAP_ZOOM | LAUFEY_WEBVIEW_CAP_FIND |
         LAUFEY_WEBVIEW_CAP_DEVTOOLS | LAUFEY_WEBVIEW_CAP_CONTEXT_MENU |
         LAUFEY_WEBVIEW_CAP_PRINT |
         // API 59: CefDownloadHandler / CefPermissionHandler (ChildClient);
         // pause and resume through CefDownloadItemCallback.
         LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS |
         LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE |
         LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS |
         // Cookies and the HTTP cache of an open partition, the profile's
         // entries of an unopened one (API 65).
         LAUFEY_WEBVIEW_CAP_CLEAR_DATA |
         // laufey's matcher in the resource request handler (API 66), which
         // sees each blocked request.
         LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING |
         LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT |
         // "clipboardRead" is applied; "clipboardWrite": false is not (no
         // CEF switch: writes on a user gesture stay allowed).
         LAUFEY_WEBVIEW_CAP_CLIPBOARD |
         // "allowPopups": "window" (OnBeforePopup + OnPopupBrowserViewCreated).
         LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS |
         (RootCachePath().empty() ? 0u
                                  : LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS) |
#if defined(__APPLE__)
         // Overlays are child NSWindows there (Restack); Aura's on Windows
         // and Linux can't be reordered through CEF.
         LAUFEY_WEBVIEW_CAP_Z_ORDER |
#endif
         // No LAUFEY_WEBVIEW_CAP_WEBAUTHN_*: these are Alloy-style browsers,
         // which have none of Chrome's authenticator dialogs (PIN entry,
         // account choice, hybrid), and on macOS Chromium's iCloud Keychain
         // path needs the same web-browser entitlement; unverified on a
         // device, so not claimed (docs/webviews.md).
         (LAUFEY_WEBVIEW_ENGINE_CEF << LAUFEY_WEBVIEW_ENGINE_SHIFT);
}

uint32_t ContentRuleActions() {
  return LAUFEY_CONTENT_RULE_ALL;
}

void ClearData(const laufey_common::WebViewClearRequest& request,
               laufey_webview_clear_data_fn done, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  ClearJoin join =
      laufey_common::WebViewClearJoin::Create(request.kinds, done, user_data);
  if (request.since_ms > 0) {
    join->Unsupported(request.kinds,
                      "CEF clears a partition's data only in full, with no "
                      "time range");
    join->Seal();
    return;
  }
  auto it = Contexts().find(request.partition);
  if (it == Contexts().end()) {
    ClearUnopened(request, join);
    join->Seal();
    return;
  }
  // Opened since launch: CEF clears its cookies and HTTP cache; nothing in
  // CEF's API clears the rest of a live profile.
  CefRefPtr<CefRequestContext> context = it->second;
  join->Unsupported(
      LAUFEY_WEBVIEW_CLEAR_STORAGE | LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS |
          LAUFEY_WEBVIEW_CLEAR_HISTORY | LAUFEY_WEBVIEW_CLEAR_PASSWORDS,
      "CEF has no API to clear them from a partition opened "
      "since launch (clear them before a view of the partition "
      "opens)");
  if (request.kinds & LAUFEY_WEBVIEW_CLEAR_COOKIES) {
    CefRefPtr<ClearStep> step = new ClearStep(join);
    CefRefPtr<CefCookieManager> cookies = context->GetCookieManager(nullptr);
    // An empty URL and name: every cookie of the partition.
    if (!cookies || !cookies->DeleteCookies(CefString(), CefString(), step))
      step->Finish("CEF could not reach the partition's cookies");
  }
  if (request.kinds & LAUFEY_WEBVIEW_CLEAR_CACHE) {
#if CEF_API_ADDED(14400)
    context->ClearHttpCache(new ClearStep(join));
#else
    join->Unsupported(LAUFEY_WEBVIEW_CLEAR_CACHE,
                      "this CEF has no CefRequestContext::ClearHttpCache");
#endif
  }
  join->Seal();
}

bool Restack(uint32_t window_id, const std::vector<uint32_t>& bottom_to_top) {
  CEF_REQUIRE_UI_THREAD();
#if defined(__APPLE__)
  std::vector<void*> views;
  for (uint32_t id : bottom_to_top) {
    ChildView* v = Find(id);
    if (v && v->browser)
      views.push_back(
          reinterpret_cast<void*>(v->browser->GetHost()->GetWindowHandle()));
  }
  return LaufeyCefRestackOverlaysMac(window_id, views);
#else
  (void)window_id;
  (void)bottom_to_top;
  return false;
#endif
}

uint32_t Create(uint32_t window_id, CefRefPtr<CefWindow> window,
                CefRefPtr<CefBrowserView> page_view,
                const WebViewOptions& options, laufey_webview_event_fn on_event,
                void* user_data, int32_t* status_out) {
  CEF_REQUIRE_UI_THREAD();
  if (!window || !page_view) {
    *status_out = LAUFEY_WEBVIEW_NO_WINDOW;
    return 0;
  }
  uint32_t id = WebViewSinks::Instance().Add(window_id, on_event, user_data);
  if (!id) {
    *status_out = LAUFEY_WEBVIEW_LIMIT;
    return 0;
  }
  auto v = std::make_unique<ChildView>();
  v->id = id;
  v->window_id = window_id;
  v->options = options;
  v->bounds = options.bounds;
  v->visible = options.visible;
  v->pending_url = !options.file_url.empty() ? options.file_url : options.url;
  v->allowed_file_root = options.read_access_url;
  v->inspectable = options.has_inspectable ? options.inspectable
                                           : laufey_common::LaunchInspectable();
  {
    std::lock_guard<std::mutex> lock(PrivacyMutex());
    ViewPartitionsMap()[id] = options.partition;
    ViewPrivacyOverride ov;
    ov.has_3p = options.has_block_third_party_cookies;
    ov.block_3p = options.block_third_party_cookies;
    ov.has_gpc = options.has_global_privacy_control;
    ov.gpc = options.global_privacy_control;
    ViewPrivacyOverrides()[id] = ov;
  }
  v->page_view = page_view;
  v->client = new ChildClient(id);
  ChildView* raw = v.get();
  Views()[id] = std::move(v);
  // Content blocking (API 66): the partition's lists, read per request.
  laufey_common::ContentRules::Instance().NoteView(id, options.partition);

  CefBrowserSettings settings;
  if (options.has_background_color) {
    const auto& c = options.background_color;
    settings.background_color = CefColorSetARGB(c.a, c.r, c.g, c.b);
  }
  CefRefPtr<CefDictionaryValue> extra_info = CefDictionaryValue::Create();
  extra_info->SetBool(kExtraInfoKey, true);
  // Starts blank; OnAfterCreated loads the URL (after the user agent).
  raw->view = CefBrowserView::CreateBrowserView(
      raw->client, "about:blank", settings, extra_info,
      ContextFor(options.partition), new ChildViewDelegate(id));
  if (!raw->view) {
    Views().erase(id);
    WebViewSinks::Instance().Abandon(id);
    *status_out = LAUFEY_WEBVIEW_FAILED;
    return 0;
  }
  raw->overlay =
      window->AddOverlayView(raw->view, CEF_DOCKING_MODE_CUSTOM, true);
  if (!raw->overlay) {
    raw->view = nullptr;
    Views().erase(id);
    WebViewSinks::Instance().Abandon(id);
    *status_out = LAUFEY_WEBVIEW_FAILED;
    return 0;
  }
  raw->overlay->SetBounds(OverlayRect(raw));
  raw->overlay->SetVisible(options.visible);
  *status_out = LAUFEY_WEBVIEW_OK;
  return id;
}

bool SetBounds(uint32_t id, double x, double y, double width, double height) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->bounds = {x, y, width, height};  // a popup's keeps filling its window
  if (v->overlay && v->overlay->IsValid())
    v->overlay->SetBounds(OverlayRect(v));
  return true;
}

bool SetVisible(uint32_t id, bool visible) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->visible = visible;
  if (!visible) {
    ReturnFocusToPage(v, laufey_common::kWebViewFocusHidden);
    v = Find(id);
    if (!v)
      return false;
  }
  if (v->overlay && v->overlay->IsValid())
    v->overlay->SetVisible(visible && !v->suspended);
  return true;
}

int32_t Navigate(uint32_t id, const std::string& url) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->allowed_file_root.clear();
  if (!v->browser) {
    v->pending_url = url;  // OnAfterCreated loads it
    return LAUFEY_WEBVIEW_OK;
  }
  v->browser->GetMainFrame()->LoadURL(url);
  return LAUFEY_WEBVIEW_OK;
}

bool Command(uint32_t id, int32_t command) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  if (command == LAUFEY_WEBVIEW_COMMAND_BLUR) {
    ReturnFocusToPage(v, laufey_common::kWebViewFocusBlur);
    return true;
  }
  if (!v->browser)
    return command != LAUFEY_WEBVIEW_COMMAND_FOCUS;
  CefRefPtr<CefBrowser> b = v->browser;
  switch (command) {
    case LAUFEY_WEBVIEW_COMMAND_BACK:
      if (b->CanGoBack())
        b->GoBack();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FORWARD:
      if (b->CanGoForward())
        b->GoForward();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD:
      b->Reload();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD_IGNORE_CACHE:
      b->ReloadIgnoreCache();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_STOP:
      b->StopLoad();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FOCUS:
      if (!v->visible || !v->view)
        return false;
      v->view->RequestFocus();
#if defined(__APPLE__)
      // The overlay is a child window of its own: the keyboard reaches it
      // only once it is the key window. No CefWindow::Activate() here: the
      // host reads as inactive while its overlay is key, and activating it
      // made the host key again after the overlay (the overlay path brings
      // the parent forward itself when the app is inactive).
      LaufeyCefFocusOverlayMac(
          reinterpret_cast<void*>(b->GetHost()->GetWindowHandle()));
#else
      // A focus request in an inactive window doesn't stick: activate it
      // first (the app asked for the keyboard to go to the view).
      if (CefRefPtr<CefWindow> window =
              v->page_view ? v->page_view->GetWindow() : nullptr) {
        if (!window->IsActive())
          window->Activate();
      }
#endif
      b->GetHost()->SetFocus(true);
      return true;
  }
  return false;
}

std::string State(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return "";
  laufey_common::WebViewStateFields s;
  s.url = CurrentUrl(v);
  if (s.url == "about:blank" && !v->url_sent)
    s.url = v->pending_url;
  s.title = v->title;
  s.load = v->load;
  s.can_go_back = v->browser && v->browser->CanGoBack();
  s.can_go_forward = v->browser && v->browser->CanGoForward();
  s.visible = v->visible;
  s.bounds = v->bounds;
  s.z_order = WebViewSinks::Instance().ZOrderOf(id);
  return laufey_common::WebViewStateJson(s);
}

void Evaluate(uint32_t id, const std::string& script,
              laufey_webview_eval_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  if (!Find(id)) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, "the web view is closed");
    return;
  }
  auto done = [callback, user_data](int32_t status, std::string text) {
    callback(user_data, status, text.c_str());
  };
  auto fail = [id, done](CefRefPtr<CefDictionaryValue> r, const char* what) {
    done(Find(id) ? LAUFEY_WEBVIEW_FAILED : LAUFEY_WEBVIEW_CLOSED,
         ErrorMessage(r, what));
  };
  SendDevTools(
      id, "Page.getFrameTree", CefDictionaryValue::Create(),
      [id, script, done, fail](bool ok, CefRefPtr<CefDictionaryValue> r) {
        CefRefPtr<CefDictionaryValue> tree =
            ok && r->GetType("frameTree") == VTYPE_DICTIONARY
                ? r->GetDictionary("frameTree")
                : nullptr;
        CefRefPtr<CefDictionaryValue> frame =
            tree && tree->GetType("frame") == VTYPE_DICTIONARY
                ? tree->GetDictionary("frame")
                : nullptr;
        if (!frame || frame->GetType("id") != VTYPE_STRING) {
          fail(r, "the page has no frame to run the script in");
          return;
        }
        CefRefPtr<CefDictionaryValue> world = CefDictionaryValue::Create();
        world->SetString("frameId", frame->GetString("id"));
        world->SetString("worldName", "laufey-webview");
        SendDevTools(
            id, "Page.createIsolatedWorld", world,
            [id, script, done, fail](bool ok, CefRefPtr<CefDictionaryValue> r) {
              if (!ok || r->GetType("executionContextId") != VTYPE_INT) {
                fail(r, "the script's world could not be made");
                return;
              }
              int context_id = r->GetInt("executionContextId");
              CefRefPtr<CefDictionaryValue> eval = CefDictionaryValue::Create();
              eval->SetString("expression", script);
              eval->SetInt("contextId", context_id);
              eval->SetBool("awaitPromise", true);
              // DevTools' own default, stated: no page CSP refuses it.
              eval->SetBool("allowUnsafeEvalBlockedByCSP", true);
              eval->SetBool("returnByValue", false);
              eval->SetString("objectGroup", "laufey-webview-eval");
              SendDevTools(
                  id, "Runtime.evaluate", eval,
                  [id, context_id, done, fail](
                      bool ok, CefRefPtr<CefDictionaryValue> r) {
                    if (!ok) {
                      fail(r, "the script could not be run");
                      return;
                    }
                    if (r->GetType("exceptionDetails") == VTYPE_DICTIONARY) {
                      done(LAUFEY_WEBVIEW_SCRIPT_ERROR,
                           ExceptionText(r->GetDictionary("exceptionDetails")));
                      return;
                    }
                    if (r->GetType("result") != VTYPE_DICTIONARY) {
                      fail(r, "the script's result could not be read");
                      return;
                    }
                    EvalSerialize(id, context_id, r->GetDictionary("result"),
                                  done);
                  });
            });
      });
}

namespace {
void CaptureWith(uint32_t id, CefRefPtr<CefDictionaryValue> params,
                 laufey_webview_capture_fn callback, void* user_data) {
  SendDevTools(
      id, "Page.captureScreenshot", params,
      [id, callback, user_data](bool ok, CefRefPtr<CefDictionaryValue> r) {
        if (!ok || r->GetType("data") != VTYPE_STRING) {
          std::string message =
              ErrorMessage(r, "the page could not be captured");
          callback(user_data,
                   Find(id) ? LAUFEY_WEBVIEW_FAILED : LAUFEY_WEBVIEW_CLOSED,
                   nullptr, 0, message.c_str());
          return;
        }
        CefRefPtr<CefBinaryValue> bytes = CefBase64Decode(r->GetString("data"));
        size_t size = bytes ? bytes->GetSize() : 0;
        if (!size) {
          callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                   "the image could not be decoded");
          return;
        }
        std::vector<uint8_t> data(size);
        bytes->GetData(data.data(), size, 0);
        callback(user_data, LAUFEY_WEBVIEW_OK, data.data(), data.size(),
                 nullptr);
      });
}
}  // namespace

void Capture(uint32_t id, int32_t format, int32_t quality, double scale,
             laufey_webview_capture_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  if (!Find(id)) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, nullptr, 0,
             "the web view is closed");
    return;
  }
  CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
  bool jpeg = format == LAUFEY_WEBVIEW_CAPTURE_JPEG;
  params->SetString("format", jpeg ? "jpeg" : "png");
  if (jpeg)
    params->SetInt("quality", quality);
  params->SetBool("fromSurface", true);
  if (!(scale > 0)) {
    CaptureWith(id, params, callback, user_data);
    return;
  }
  // A scale: clip to the visual viewport at scale / devicePixelRatio (the
  // screenshot's pixels are clip CSS px x clip.scale x the device scale).
  SendDevTools(
      id, "Page.getLayoutMetrics", CefDictionaryValue::Create(),
      [id, params, scale, callback, user_data](
          bool ok, CefRefPtr<CefDictionaryValue> r) {
        auto viewport = [&](const char* key) {
          return ok && r->GetType(key) == VTYPE_DICTIONARY
                     ? r->GetDictionary(key)
                     : nullptr;
        };
        auto number = [](CefRefPtr<CefDictionaryValue> d, const char* key) {
          if (!d)
            return 0.0;
          if (d->GetType(key) == VTYPE_DOUBLE)
            return d->GetDouble(key);
          if (d->GetType(key) == VTYPE_INT)
            return static_cast<double>(d->GetInt(key));
          return 0.0;
        };
        CefRefPtr<CefDictionaryValue> css = viewport("cssVisualViewport");
        CefRefPtr<CefDictionaryValue> device = viewport("visualViewport");
        double css_width = number(css, "clientWidth");
        double dpr =
            css_width > 0 ? number(device, "clientWidth") / css_width : 0;
        if (css && css_width > 0 && number(css, "clientHeight") > 0) {
          CefRefPtr<CefDictionaryValue> clip = CefDictionaryValue::Create();
          clip->SetDouble("x", number(css, "pageX"));
          clip->SetDouble("y", number(css, "pageY"));
          clip->SetDouble("width", css_width);
          clip->SetDouble("height", number(css, "clientHeight"));
          clip->SetDouble("scale", dpr > 0 ? scale / dpr : scale);
          params->SetDictionary("clip", clip);
        }
        CaptureWith(id, params, callback, user_data);
      });
}

namespace {

// The shown, live view whose overlay covers the screen point (DIPs), or
// nullptr.
ChildView* ViewAtDip(const CefPoint& dip) {
  for (const auto& kv : Views()) {
    ChildView* v = kv.second.get();
    if (v->closing || !v->visible || !v->overlay || !v->overlay->IsValid())
      continue;
    CefRect b = v->overlay->GetBoundsInScreen();
    if (dip.x >= b.x && dip.y >= b.y && dip.x < b.x + b.width &&
        dip.y < b.y + b.height)
      return v;
  }
  return nullptr;
}

CefPoint PixelToDip(int x, int y) {
  CefPoint pixel(x, y);
#if defined(_WIN32)
  return CefDisplay::ConvertScreenPointFromPixels(pixel);
#else
  CefRefPtr<CefDisplay> display =
      CefDisplay::GetDisplayNearestPoint(pixel, true);
  float scale = display ? display->GetDeviceScaleFactor() : 1.0f;
  if (!(scale > 0))
    scale = 1.0f;
  return CefPoint(static_cast<int>(x / scale), static_cast<int>(y / scale));
#endif
}

void NotePress(ChildView* v, bool middle, bool primary, bool shift) {
  v->press_ms = SteadyMs();
  v->press_middle = middle;
  v->press_primary = primary;
  v->press_shift = shift;
}

}  // namespace

#if defined(__APPLE__)
bool MacKeyUp(void* ns_window, const std::string& code, bool alt, bool ctrl,
              bool meta, bool shift) {
  for (auto& kv : Views()) {
    ChildView* v = kv.second.get();
    if (v->closing || !v->browser || v->held_keys.empty() ||
        LaufeyCefOverlayWindowMac(reinterpret_cast<void*>(
            v->browser->GetHost()->GetWindowHandle())) != ns_window)
      continue;
    laufey_common::WebViewKeyFields f;
    f.code = code;
    f.alt_key = alt;
    f.ctrl_key = ctrl;
    f.meta_key = meta;
    f.shift_key = shift;
    if (SendKeyUp(v, f))
      return true;
  }
  return false;
}

void MacNoteMousePress(void* ns_window, bool middle, bool command, bool shift) {
  for (const auto& kv : Views()) {
    ChildView* v = kv.second.get();
    if (v->closing || !v->browser)
      continue;
    if (LaufeyCefOverlayWindowMac(reinterpret_cast<void*>(
            v->browser->GetHost()->GetWindowHandle())) == ns_window) {
      NotePress(v, middle, command, shift);
      return;
    }
  }
}

void MacAppDeactivated() {
  for (auto& kv : Views()) {
    if (!kv.second->closing)
      ReleaseHeldKeys(kv.second.get());
  }
}
#endif

bool Close(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->closing = true;
  if (v->in_element_fullscreen) {
    v->in_element_fullscreen = false;
    bool restore_parent = !v->parent_was_fullscreen;
    v->parent_was_fullscreen = false;
    if (restore_parent && v->page_view) {
      if (CefRefPtr<CefWindow> win = v->page_view->GetWindow())
        win->SetFullscreen(false);
    }
  }
  FailPending(v, "the web view is closed");
  // Its downloads and requests end ("cancelled") before CLOSED.
  EndAppRequests(id);
  v = FindForAppEvents(id);
  if (!v)
    return true;
  WebViewSinks::Instance().Close(id);
  if (v->browser) {
    // The browser closes first; OnBeforeClose then destroys its overlay and
    // forgets the record. Destroying the view under a live browser left
    // CEF (Linux) with a browser it never finished closing, so the app
    // could not quit.
    if (v->overlay && v->overlay->IsValid())
      v->overlay->SetVisible(false);
    v->browser->GetHost()->CloseBrowser(true);
    return true;
  }
  // Never created: no OnBeforeClose will come.
  if (v->overlay && v->overlay->IsValid())
    v->overlay->Destroy();
  if (v->opener_id) {
    if (ChildView* opener = Find(v->opener_id))
      opener->pending_popups.erase(v->popup_id);
  }
  ClosePopupWindowOf(v);
  uint32_t window_id = v->window_id;
  Views().erase(id);
  FinishWindowCloseIfReady(window_id);
  return true;
}

bool CloseBeforeWindow(uint32_t window_id, CefRefPtr<CefWindow> window) {
  CEF_REQUIRE_UI_THREAD();
  CloseAllForWindow(window_id);
  bool pending = false;
  for (const auto& kv : Views()) {
    if (kv.second->window_id == window_id)
      pending = true;  // closing, its OnBeforeClose still to come
  }
  if (pending)
    PendingWindowCloses()[window_id] = window;
  return pending;
}

void CloseAllForWindow(uint32_t window_id) {
  CEF_REQUIRE_UI_THREAD();
  std::vector<uint32_t> ids;
  for (const auto& kv : Views()) {
    if (kv.second->window_id == window_id) {
      // The window is what closes: a popup's view does not close it again.
      kv.second->window_closing = true;
      if (!kv.second->closing)
        ids.push_back(kv.first);
    }
  }
  for (uint32_t id : ids)
    Close(id);
}

void RelayoutForWindow(uint32_t window_id) {
  CEF_REQUIRE_UI_THREAD();
  for (const auto& kv : Views()) {
    ChildView* v = kv.second.get();
    if (v->window_id == window_id && !v->closing && v->overlay &&
        v->overlay->IsValid())
      v->overlay->SetBounds(OverlayRect(v));
  }
}

void NoteMousePress(int x, int y, bool middle, bool primary, bool shift) {
  if (Views().empty())
    return;
  if (ChildView* v = ViewAtDip(PixelToDip(x, y)))
    NotePress(v, middle, primary, shift);
}

bool SetZoom(uint32_t id, double factor) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->zoom = factor;
  if (v->browser)  // else OnAfterCreated applies it
    v->browser->GetHost()->SetZoomLevel(ZoomLevel(factor));
  return true;
}

double GetZoom(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return 0;
  if (!v->browser)
    return v->zoom > 0 ? v->zoom : 1;
  double level = v->browser->GetHost()->GetZoomLevel();
  // The factor as set, not 1.2^(log(factor) / log(1.2)) with rounding.
  if (v->zoom > 0 && std::fabs(level - ZoomLevel(v->zoom)) < 1e-6)
    return v->zoom;
  return std::pow(1.2, level);
}

bool Find(uint32_t id, const std::string& text, uint32_t flags) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v || !v->browser)
    return false;
  bool match_case = (flags & LAUFEY_WEBVIEW_FIND_MATCH_CASE) != 0;
  bool find_next = text == v->find_text && match_case == v->find_match_case;
  v->find_text = text;
  v->find_match_case = match_case;
  v->browser->GetHost()->Find(text, (flags & LAUFEY_WEBVIEW_FIND_FORWARD) != 0,
                              match_case, find_next);
  return true;
}

bool StopFind(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->find_text.clear();
  if (v->browser)
    v->browser->GetHost()->StopFinding(true);
  return true;
}

int32_t OpenDevTools(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->inspectable)
    return LAUFEY_WEBVIEW_NOT_ALLOWED;
  if (!v->browser) {
    v->devtools_on_create = true;  // OnAfterCreated opens them
    return LAUFEY_WEBVIEW_OK;
  }
  ShowDevToolsFor(v->browser);
  return LAUFEY_WEBVIEW_OK;
}

bool SetForwardKeys(uint32_t id, const std::vector<std::string>& keys) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->options.forward_keys = keys;
  return true;
}

int32_t DownloadControl(uint32_t id, uint32_t download_id, int32_t action,
                        const std::string& path) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  auto it = v->downloads.find(download_id);
  if (it == v->downloads.end())
    return LAUFEY_WEBVIEW_INVALID;
  ChildDownload& d = it->second;
  int32_t accepted =
      laufey_common::WebViewDownloadAccepts(d.phase, action, true);
  if (accepted != LAUFEY_WEBVIEW_OK)
    return accepted;
  switch (action) {
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE:
      ContinueAppDownload(&d, path);
      return LAUFEY_WEBVIEW_OK;
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS: {
      // The save panel the window's own downloads ask with
      // (laufey_downloads.h), seeded with the sanitized name; dismissed, the
      // download is cancelled.
      d.phase = WebViewDownloadPhase::kChoosing;
      uint32_t window_id = v->window_id;
      laufey_common::AskDownloadDestination(
          d.filename,
          [window_id](const laufey_file_dialog_options_t* options,
                      laufey_file_dialog_result_fn result, void* user_data) {
            return LaufeyShowFileDialog(window_id, options, result, user_data);
          },
          [id, download_id](std::string chosen) {
            CefPostTask(
                TID_UI,
                base::BindOnce(
                    [](uint32_t view_id, uint32_t did, std::string chosen) {
                      ChildView* view = Find(view_id);
                      if (!view)
                        return;  // closed: already cancelled
                      auto dl = view->downloads.find(did);
                      if (dl == view->downloads.end() ||
                          dl->second.phase != WebViewDownloadPhase::kChoosing)
                        return;  // cancelled while the panel was up
                      if (chosen.empty())
                        EndAppDownload(view_id, did, nullptr);
                      else
                        ContinueAppDownload(&dl->second, chosen);
                    },
                    id, download_id, std::move(chosen)));
          });
      return LAUFEY_WEBVIEW_OK;
    }
    case LAUFEY_WEBVIEW_DOWNLOAD_CANCEL:
      EndAppDownload(id, download_id, nullptr);
      return LAUFEY_WEBVIEW_OK;
    case LAUFEY_WEBVIEW_DOWNLOAD_PAUSE:
    case LAUFEY_WEBVIEW_DOWNLOAD_RESUME: {
      CefRefPtr<CefDownloadItemCallback> item = d.item;
      if (!item)
        return LAUFEY_WEBVIEW_FAILED;  // CEF has not reported it yet
      bool pause = action == LAUFEY_WEBVIEW_DOWNLOAD_PAUSE;
      // The state first: Pause() / Resume() can report the item back before
      // they return.
      d.phase = pause ? WebViewDownloadPhase::kPaused
                      : WebViewDownloadPhase::kProgressing;
      laufey_common::WebViewDownloadFields f = DownloadFields(
          download_id, d, laufey_common::kWebViewDownloadProgressing);
      f.paused = pause;
      EmitDownload(id, f);
      if (pause)
        item->Pause();
      else
        item->Resume();
      return LAUFEY_WEBVIEW_OK;
    }
  }
  return LAUFEY_WEBVIEW_INVALID;
}

int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  auto it = v->permissions.find(request_id);
  if (it == v->permissions.end())
    return LAUFEY_WEBVIEW_INVALID;
  ChildPermission p = std::move(it->second);
  v->permissions.erase(it);
  if (!allow) {
    DenyPermission(p);
  } else if (p.media) {
    p.media->Continue(p.media_permissions);
  } else if (p.prompt) {
    p.prompt->Continue(CEF_PERMISSION_RESULT_ACCEPT);
  }
  return LAUFEY_WEBVIEW_OK;
}

bool Print(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v || !v->browser)
    return false;
  v->browser->GetHost()->Print();  // the OS print dialog (Alloy style)
  return true;
}

bool CoversScreenPixel(int x, int y) {
  if (Views().empty())
    return false;
  return ViewAtDip(PixelToDip(x, y)) != nullptr;
}

// --- API 69 implementations -------------------------------------------------

uint32_t CapabilitiesEx() {
  return LAUFEY_WEBVIEW_CAP_EX_FILE_URL | LAUFEY_WEBVIEW_CAP_EX_TLS_INFO |
         LAUFEY_WEBVIEW_CAP_EX_CERT_ERROR |
         LAUFEY_WEBVIEW_CAP_EX_PROCESS_LIFECYCLE |
         LAUFEY_WEBVIEW_CAP_EX_PROCESS_RESPONSIVE |
         LAUFEY_WEBVIEW_CAP_EX_THIRD_PARTY_COOKIES |
         LAUFEY_WEBVIEW_CAP_EX_GPC_JS | LAUFEY_WEBVIEW_CAP_EX_GPC_HEADER |
         LAUFEY_WEBVIEW_CAP_EX_INSPECTABLE |
         LAUFEY_WEBVIEW_CAP_EX_PRINT_TO_PDF |
         LAUFEY_WEBVIEW_CAP_EX_MEDIA_CONTROLS |
         LAUFEY_WEBVIEW_CAP_EX_CDP_NATIVE | LAUFEY_WEBVIEW_CAP_EX_SUSPEND |
         LAUFEY_WEBVIEW_CAP_EX_CAPTURE_FULL_PAGE |
         LAUFEY_WEBVIEW_CAP_EX_CAPTURE_CLIP | LAUFEY_WEBVIEW_CAP_EX_COOKIES |
         LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR |
         LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL;
}

int32_t LoadFile(uint32_t id, const std::string& file_url,
                 const std::string& read_access_url) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->allowed_file_root = read_access_url;
  if (!v->browser) {
    v->pending_url = file_url;
    return LAUFEY_WEBVIEW_OK;
  }
  v->browser->GetMainFrame()->LoadURL(file_url);
  return LAUFEY_WEBVIEW_OK;
}

int32_t GetSecurityInfo(uint32_t id, laufey_webview_eval_fn callback,
                        void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  std::string json = BuildCefSecurityJson(v);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t CertErrorRespond(uint32_t id, uint64_t request_id, bool allow) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  auto& m = PendingCertErrors();
  auto it = m.find(request_id);
  if (it == m.end() || it->second.view_id != id)
    return LAUFEY_WEBVIEW_INVALID;
  PendingCertError p = std::move(it->second);
  m.erase(it);
  if (allow) {
    v->cert_bypassed = true;
    if (p.callback)
      p.callback->Continue();
  } else {
    if (p.callback)
      p.callback->Cancel();
  }
  return LAUFEY_WEBVIEW_OK;
}

int32_t TerminateProcess(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->browser)
    return LAUFEY_WEBVIEW_FAILED;
  v->browser->GetHost()->ExecuteDevToolsMethod(0, "Page.crash", nullptr);
  return LAUFEY_WEBVIEW_OK;
}

int32_t GetProcessInfo(uint32_t id, laufey_webview_eval_fn callback,
                       void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  if (!Find(id))
    return LAUFEY_WEBVIEW_CLOSED;
  std::string json = laufey_common::WebViewProcessInfoJson(false, 0, false, 0);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetPrivacyPolicy(const std::string& partition,
                         const laufey_common::WebViewPrivacyPolicy& policy,
                         laufey_webview_eval_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  {
    std::lock_guard<std::mutex> lock(PrivacyMutex());
    auto& state = PartitionPrivacyMap()[partition];
    if (policy.has_block_third_party_cookies)
      state.block_third_party_cookies = policy.block_third_party_cookies;
    if (policy.has_global_privacy_control)
      state.global_privacy_control = policy.global_privacy_control;
  }
  callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetInspectable(uint32_t id, bool inspectable) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->inspectable = inspectable;
  if (!inspectable && v->browser)
    v->browser->GetHost()->CloseDevTools();
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsInspectable(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return -1;
  return v->inspectable ? 1 : 0;
}

int32_t PrintToPdf(uint32_t id, const laufey_common::WebViewPdfOptions& opts,
                   laufey_webview_capture_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->browser)
    return LAUFEY_WEBVIEW_FAILED;
  CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
  params->SetBool("landscape", opts.landscape);
  params->SetBool("printBackground", opts.print_background);
  params->SetDouble("scale", opts.scale);
  params->SetDouble("paperWidth", opts.paper_width_in);
  params->SetDouble("paperHeight", opts.paper_height_in);
  params->SetDouble("marginTop", opts.margin_top_in);
  params->SetDouble("marginBottom", opts.margin_bottom_in);
  params->SetDouble("marginLeft", opts.margin_left_in);
  params->SetDouble("marginRight", opts.margin_right_in);
  if (!opts.page_ranges.empty())
    params->SetString("pageRanges", opts.page_ranges);
  SendDevTools(
      id, "Page.printToPDF", params,
      [callback, user_data](bool ok, CefRefPtr<CefDictionaryValue> result) {
        if (!ok || !result || !result->HasKey("data")) {
          std::string msg = (result && result->HasKey("message"))
                                ? result->GetString("message").ToString()
                                : "Page.printToPDF failed";
          callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0, msg.c_str());
          return;
        }
        CefRefPtr<CefBinaryValue> bin =
            CefBase64Decode(result->GetString("data"));
        if (!bin || bin->GetSize() == 0) {
          callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                   "PDF decode failed");
          return;
        }
        std::vector<uint8_t> buf(bin->GetSize());
        size_t got = bin->GetData(buf.data(), buf.size(), 0);
        callback(user_data, LAUFEY_WEBVIEW_OK, buf.data(), got, nullptr);
      });
  return LAUFEY_WEBVIEW_OK;
}

// --- API 71 implementations (Wave 2 mute & Wave 3 native CDP) ---------------

int32_t SetMuted(uint32_t id, bool muted) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->browser)
    return LAUFEY_WEBVIEW_FAILED;
  v->browser->GetHost()->SetAudioMuted(muted);
  laufey_common::WebViewMediaStateFields f;
  f.muted = muted;
  f.title = v->title;
  std::string json = laufey_common::WebViewMediaStateJson(f);
  v->last_media_json = json;
  Emit(id, LAUFEY_WEBVIEW_EVENT_MEDIA_STATE, json);
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsMuted(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v || !v->browser)
    return -1;
  return v->browser->GetHost()->IsAudioMuted() ? 1 : 0;
}

int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  laufey_common::WebViewMediaStateFields f;
  f.muted = v->browser && v->browser->GetHost()->IsAudioMuted();
  f.title = v->title;
  std::string json = laufey_common::WebViewMediaStateJson(f);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t CdpSend(uint32_t id, const std::string& method,
                const std::string& params_json, laufey_webview_eval_fn callback,
                void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->browser)
    return LAUFEY_WEBVIEW_FAILED;
  CefRefPtr<CefDictionaryValue> params;
  if (!params_json.empty()) {
    CefRefPtr<CefValue> parsed =
        CefParseJSON(params_json.data(), params_json.size(), JSON_PARSER_RFC);
    if (parsed && parsed->GetType() == VTYPE_DICTIONARY)
      params = parsed->GetDictionary();
  }
  SendDevTools(
      id, method, params,
      [callback, user_data](bool ok, CefRefPtr<CefDictionaryValue> result) {
        CefRefPtr<CefValue> wrap = CefValue::Create();
        wrap->SetDictionary(result ? result : CefDictionaryValue::Create());
        std::string json = CefWriteJSON(wrap, JSON_WRITER_DEFAULT).ToString();
        if (json.empty())
          json = "{}";
        callback(user_data, ok ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED,
                 json.c_str());
      });
  return LAUFEY_WEBVIEW_OK;
}

int32_t CdpSubscribe(uint32_t id, const std::string& event_name) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->cdp_events.insert(event_name);
  return LAUFEY_WEBVIEW_OK;
}

int32_t CdpUnsubscribe(uint32_t id, const std::string& event_name) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->cdp_events.erase(event_name);
  return LAUFEY_WEBVIEW_OK;
}

// --- API 72 implementations (suspend, capture_ex, cookies) ------------------

int32_t SetSuspended(uint32_t id, bool suspended,
                     laufey_webview_eval_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (suspended && !v->suspended) {
    v->suspended = true;
    ReturnFocusToPage(v, laufey_common::kWebViewFocusHidden);
    v = Find(id);
    if (!v)
      return LAUFEY_WEBVIEW_CLOSED;
    if (v->overlay && v->overlay->IsValid())
      v->overlay->SetVisible(false);
    if (v->browser) {
      v->pre_suspend_muted = v->browser->GetHost()->IsAudioMuted();
      v->browser->GetHost()->SetAudioMuted(true);
      v->browser->GetHost()->WasHidden(true);
      CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
      p->SetString("state", "frozen");
      v->browser->GetHost()->ExecuteDevToolsMethod(
          0, "Page.setWebLifecycleState", p);
    }
  } else if (!suspended && v->suspended) {
    v->suspended = false;
    if (v->overlay && v->overlay->IsValid())
      v->overlay->SetVisible(v->visible);
    if (v->browser) {
      CefRefPtr<CefDictionaryValue> p = CefDictionaryValue::Create();
      p->SetString("state", "active");
      v->browser->GetHost()->ExecuteDevToolsMethod(
          0, "Page.setWebLifecycleState", p);
      v->browser->GetHost()->WasHidden(!v->visible);
      v->browser->GetHost()->SetAudioMuted(v->pre_suspend_muted);
    }
  }
  std::string json = laufey_common::WebViewSuspendedJson(v->suspended);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsSuspended(uint32_t id) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return -1;
  return v->suspended ? 1 : 0;
}

int32_t CaptureEx(uint32_t id, const laufey_common::WebViewCaptureOptions& opts,
                  laufey_webview_capture_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  if (!Find(id))
    return LAUFEY_WEBVIEW_CLOSED;
  CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
  bool jpeg = opts.format == LAUFEY_WEBVIEW_CAPTURE_JPEG;
  params->SetString("format", jpeg ? "jpeg" : "png");
  if (jpeg)
    params->SetInt("quality", opts.quality);
  params->SetBool("fromSurface", true);
  if (!opts.full_page && !opts.has_clip && !(opts.scale > 0.0)) {
    CaptureWith(id, params, callback, user_data);
    return LAUFEY_WEBVIEW_OK;
  }
  laufey_common::WebViewCaptureOptions copy = opts;
  SendDevTools(
      id, "Page.getLayoutMetrics", CefDictionaryValue::Create(),
      [id, params, copy, callback, user_data](bool ok,
                                              CefRefPtr<CefDictionaryValue> r) {
        auto viewport = [&](const char* key) {
          return ok && r && r->GetType(key) == VTYPE_DICTIONARY
                     ? r->GetDictionary(key)
                     : nullptr;
        };
        auto number = [](CefRefPtr<CefDictionaryValue> d, const char* key) {
          if (!d)
            return 0.0;
          if (d->GetType(key) == VTYPE_DOUBLE)
            return d->GetDouble(key);
          if (d->GetType(key) == VTYPE_INT)
            return static_cast<double>(d->GetInt(key));
          return 0.0;
        };
        CefRefPtr<CefDictionaryValue> css = viewport("cssVisualViewport");
        CefRefPtr<CefDictionaryValue> device = viewport("visualViewport");
        CefRefPtr<CefDictionaryValue> content = viewport("cssContentSize");
        double vw = number(css, "clientWidth");
        double vh = number(css, "clientHeight");
        double dpr = vw > 0.0 ? number(device, "clientWidth") / vw : 1.0;
        if (!(dpr > 0.0))
          dpr = 1.0;
        double clip_scale = copy.scale > 0.0 ? copy.scale / dpr : 1.0;
        if (copy.has_clip) {
          params->SetBool("captureBeyondViewport", true);
          CefRefPtr<CefDictionaryValue> clip = CefDictionaryValue::Create();
          clip->SetDouble("x", copy.clip.x);
          clip->SetDouble("y", copy.clip.y);
          clip->SetDouble("width", copy.clip.width);
          clip->SetDouble("height", copy.clip.height);
          clip->SetDouble("scale", clip_scale);
          params->SetDictionary("clip", clip);
        } else if (copy.full_page) {
          double cw = number(content, "width");
          double ch = number(content, "height");
          if (!(cw > 0.0))
            cw = vw > 0.0 ? vw : 1.0;
          if (!(ch > 0.0))
            ch = vh > 0.0 ? vh : 1.0;
          cw = std::min(cw, 16384.0);
          ch = std::min(ch, 16384.0);
          params->SetBool("captureBeyondViewport", true);
          CefRefPtr<CefDictionaryValue> clip = CefDictionaryValue::Create();
          clip->SetDouble("x", 0.0);
          clip->SetDouble("y", 0.0);
          clip->SetDouble("width", cw);
          clip->SetDouble("height", ch);
          clip->SetDouble("scale", clip_scale);
          params->SetDictionary("clip", clip);
        } else if (vw > 0.0 && vh > 0.0) {
          CefRefPtr<CefDictionaryValue> clip = CefDictionaryValue::Create();
          clip->SetDouble("x", number(css, "pageX"));
          clip->SetDouble("y", number(css, "pageY"));
          clip->SetDouble("width", vw);
          clip->SetDouble("height", vh);
          clip->SetDouble("scale", clip_scale);
          params->SetDictionary("clip", clip);
        }
        CaptureWith(id, params, callback, user_data);
      });
  return LAUFEY_WEBVIEW_OK;
}

namespace {

class ListCookiesVisitor : public CefCookieVisitor {
 public:
  ListCookiesVisitor(std::string filter, laufey_webview_eval_fn callback,
                     void* user_data)
      : filter_(std::move(filter)),
        callback_(callback),
        user_data_(user_data) {}

  ~ListCookiesVisitor() override {
    std::string json = laufey_common::WebViewCookieListJson(cookies_);
    callback_(user_data_, LAUFEY_WEBVIEW_OK, json.c_str());
  }

  bool Visit(const CefCookie& cookie, int /*count*/, int /*total*/,
             bool& deleteCookie) override {
    deleteCookie = false;
    std::string cdom = CefString(&cookie.domain).ToString();
    if (!laufey_common::CookieDomainMatches(cdom, filter_))
      return true;
    laufey_common::WebViewCookieFields f;
    f.name = CefString(&cookie.name).ToString();
    f.value = CefString(&cookie.value).ToString();
    f.domain = cdom;
    f.path = CefString(&cookie.path).ToString();
    f.http_only = cookie.httponly != 0;
    f.secure = cookie.secure != 0;
    f.session = cookie.has_expires == 0;
    if (cookie.has_expires != 0) {
      constexpr int64_t kWinToUnixEpochUs = 11644473600000000LL;
      f.has_expires = true;
      f.expires =
          static_cast<double>(cookie.expires.val - kWinToUnixEpochUs) / 1e6;
    }
    if (cookie.same_site == CEF_COOKIE_SAME_SITE_LAX_MODE)
      f.same_site = "lax";
    else if (cookie.same_site == CEF_COOKIE_SAME_SITE_STRICT_MODE)
      f.same_site = "strict";
    else if (cookie.same_site == CEF_COOKIE_SAME_SITE_NO_RESTRICTION)
      f.same_site = "none";
    cookies_.push_back(std::move(f));
    return true;
  }

 private:
  std::string filter_;
  laufey_webview_eval_fn callback_;
  void* user_data_;
  std::vector<laufey_common::WebViewCookieFields> cookies_;
  IMPLEMENT_REFCOUNTING(ListCookiesVisitor);
};

class DeleteCookiesVisitor : public CefCookieVisitor {
 public:
  DeleteCookiesVisitor(laufey_common::WebViewDeleteCookieRequest target,
                       laufey_webview_eval_fn callback, void* user_data)
      : target_(std::move(target)),
        callback_(callback),
        user_data_(user_data) {}

  ~DeleteCookiesVisitor() override {
    std::string json = "{\"deleted\":" + std::to_string(deleted_) + "}";
    callback_(user_data_, LAUFEY_WEBVIEW_OK, json.c_str());
  }

  bool Visit(const CefCookie& cookie, int /*count*/, int /*total*/,
             bool& deleteCookie) override {
    deleteCookie = false;
    if (CefString(&cookie.name).ToString() != target_.name)
      return true;
    if (!laufey_common::CookieDomainEquals(CefString(&cookie.domain).ToString(),
                                           target_.domain))
      return true;
    if (!target_.path.empty() &&
        CefString(&cookie.path).ToString() != target_.path)
      return true;
    deleteCookie = true;
    ++deleted_;
    return true;
  }

 private:
  laufey_common::WebViewDeleteCookieRequest target_;
  laufey_webview_eval_fn callback_;
  void* user_data_;
  size_t deleted_ = 0;
  IMPLEMENT_REFCOUNTING(DeleteCookiesVisitor);
};

}  // namespace

int32_t ListCookies(const std::string& partition, const std::string& domain,
                    laufey_webview_eval_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  auto it = Contexts().find(partition);
  CefRefPtr<CefRequestContext> ctx;
  if (it != Contexts().end()) {
    ctx = it->second;
  } else if (!laufey_common::IsEphemeralPartition(partition) &&
             !RootCachePath().empty()) {
    ctx = ContextFor(partition);
  }
  if (!ctx) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "[]");
    return LAUFEY_WEBVIEW_OK;
  }
  CefRefPtr<CefCookieManager> cm = ctx->GetCookieManager(nullptr);
  if (!cm || !cm->VisitAllCookies(
                 new ListCookiesVisitor(domain, callback, user_data))) {
    callback(user_data, LAUFEY_WEBVIEW_FAILED, "VisitAllCookies failed");
  }
  return LAUFEY_WEBVIEW_OK;
}

int32_t DeleteCookie(const std::string& partition,
                     const laufey_common::WebViewDeleteCookieRequest& req,
                     laufey_webview_eval_fn callback, void* user_data) {
  CEF_REQUIRE_UI_THREAD();
  auto it = Contexts().find(partition);
  CefRefPtr<CefRequestContext> ctx;
  if (it != Contexts().end()) {
    ctx = it->second;
  } else if (!laufey_common::IsEphemeralPartition(partition) &&
             !RootCachePath().empty()) {
    ctx = ContextFor(partition);
  }
  if (!ctx) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "{\"deleted\":0}");
    return LAUFEY_WEBVIEW_OK;
  }
  CefRefPtr<CefCookieManager> cm = ctx->GetCookieManager(nullptr);
  if (!cm || !cm->VisitAllCookies(
                 new DeleteCookiesVisitor(req, callback, user_data))) {
    callback(user_data, LAUFEY_WEBVIEW_FAILED, "VisitAllCookies failed");
  }
  return LAUFEY_WEBVIEW_OK;
}

int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& /*options_json*/) {
  CEF_REQUIRE_UI_THREAD();
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->browser)
    return LAUFEY_WEBVIEW_FAILED;
  v->browser->GetHost()->StartDownload(url);
  return LAUFEY_WEBVIEW_OK;
}

}  // namespace laufey_cef_child_webview
