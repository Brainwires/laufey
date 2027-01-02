// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on WebView2 (API 58); see child_webview_win.h and
// docs/webviews.md.
//
// Each view is its own ICoreWebView2Controller, created from the window's
// environment with ICoreWebView2Environment10::
// CreateCoreWebView2ControllerWithOptions in a profile named after its
// partition (never the app's own profile; InPrivate for an ephemeral
// partition). Its parent is a host window of its own, a child of the
// window's HWND placed above the page's controller, so the view draws over
// the page and its bounds are the host's.
//
// Isolation: the view's web view gets no init script, no WebMessageReceived
// handler (web messages and host objects are off), no WebResourceRequested
// filter but content blocking's (the environment's custom schemes are
// served only for the page's controllers) and none of the window's
// NavigationStarting / will-navigate handlers, which belong to the page's
// web view. Its own NavigationStarting cancels anything
// IsAllowedWebViewNavigation refuses.
//
// Content blocking (API 66; WebView2 has no content blocker): laufey's
// matcher (laufey_content_rules.h). A view with rule lists has a
// WebResourceRequested filter for every request ("*", every context and,
// where ICoreWebView2_22 has it, every source: workers too): "block" answers
// a 403 of laufey's own, "make-https" rewrites the request's URI. The main
// frame's document is decided in NavigationStarting instead (cancelled with
// LOAD "failed" "blocked", or navigated again over https). css-display-none
// is a style sheet ExecuteScript adds to the main frame's document at
// ContentLoading (not to frames). "block-cookies" is not enforced: WebView2
// adds the cookies after WebResourceRequested and reports Set-Cookie only
// read-only.
//
// Evaluate and capture go through the DevTools protocol
// (CallDevToolsProtocolMethod), as on CEF: Runtime.evaluate in an isolated
// world made with Page.createIsolatedWorld (no page CSP applies), and
// Page.captureScreenshot. Console messages come from Runtime.consoleAPICalled
// and Runtime.exceptionThrown.
//
// Keys: the controller's AcceleratorKeyPressed gives the "forwardKeys" marked
// '!' the key first, then the app menu's accelerators
// (win32_menu::HandleAcceleratorKey, as the page's controller does), then the
// other "forwardKeys"; any of them marks it handled. A forwarded keydown's
// keyup is the app's too: AcceleratorKeyPressed's KEY_UP when WebView2 raises
// one, else the host's timer, which runs only while a forwarded key is held
// and reads the key's state (GetAsyncKeyState) every kHeldKeyPollMs; a view
// that loses the focus releases them all. WebView2
// raises it only for "accelerator" keys (Ctrl or Alt held, a key that types no
// character, Escape), so a forward key that types a character with no Ctrl /
// Alt (Shift+L, Meta+L) reaches the page. WebView2 tells nothing of the keys
// the page did not handle (no LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS). Focus: a
// mouse button pressed in the view's windows notifies its host
// (WM_PARENTNOTIFY) as the press is dispatched, which reports FOCUS ahead of
// the controller's GotFocus. Hiding a focused view (and BLUR) moves the focus
// to the page's controller (MoveFocus, in the foreground window only: no
// activation): FOCUS false with its "reason".
//
// "downloads": "app" (API 59): DownloadStarting is handled (no WebView2 UI)
// and held open with its deferral until webview_download_control answers:
// SAVE sets ResultFilePath, SAVE_AS asks with the save dialog the window's
// "ask" policy uses (AskDownloadDestination), CANCEL cancels the event. Then
// the ICoreWebView2DownloadOperation's BytesReceivedChanged / StateChanged
// report it; WebView2 pauses by interrupting with USER_PAUSED, which is
// reported as paused, not as an interruption. StateChanged can come late or
// never on a loaded machine, so a decided download's state is also polled
// (OnDownloadPoll) and its end reported once, whichever sees it first.
//
// "permissions": "app" (API 59): PermissionRequested is held open with its
// deferral until webview_permission_respond answers (never remembered in the
// partition's profile where SavesInProfile exists). A subframe's request is
// raised first on its ICoreWebView2Frame (FrameCreated +
// ICoreWebView2Frame3), handled there as the frame's ("isMain": false), so
// one reaching the CoreWebView2 is the main frame's; when a frame can't take
// that handler the frame is left out. A new main-frame navigation and closing
// the view refuse the requests still waiting.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "child_webview_win.h"
#include "webauthn_bridge_win.h"

#include <psapi.h>
#include <roapi.h>
#include <shellapi.h>
#include <systemmediatransportcontrolsinterop.h>
#include <windows.media.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "laufey_backend_common.h"
#include "laufey_content_rules.h"
#include "laufey_downloads.h"
#include "laufey_json.h"
#include "laufey_launch_config.h"
#include "laufey_media_capture.h"
#include "laufey_navigation_guard.h"
#include "laufey_notifications.h"
#include "laufey_passkey.h"
#include "laufey_webview_clear.h"
#include "laufey_window.h"
#include "WebView2EnvironmentOptions.h"
#include <win32_menu.h>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;

namespace laufey_child_webview_win {

namespace {

using laufey_common::WebViewOptions;
using laufey_common::WebViewSinks;

// A DevTools method's answer: `success` and the result (or error) object,
// always a dictionary.
using DevToolsCallback =
    std::function<void(bool success, laufey::ValuePtr result)>;

constexpr UINT kDevToolsTimeoutMs = 15000;
constexpr int kConsolePerSecond = 200;
constexpr size_t kConsoleMaxBytes = 16 * 1024;
constexpr wchar_t kHostClass[] = L"LaufeyChildWebViewHost";
constexpr char kEvalGroup[] = "laufey-webview-eval";

// A download of a view under "downloads": "app" (API 59).
struct ChildDownload {
  uint32_t id = 0;
  laufey_common::WebViewDownloadPhase phase =
      laufey_common::WebViewDownloadPhase::kRequested;
  // The DownloadStarting event held open until the download is decided.
  ComPtr<ICoreWebView2DownloadStartingEventArgs> args;
  ComPtr<ICoreWebView2Deferral> deferral;
  ComPtr<ICoreWebView2DownloadOperation> operation;
  EventRegistrationToken bytes_token = {};
  EventRegistrationToken state_token = {};
  bool subscribed = false;
  std::string url;
  std::string filename;  // sanitized
  std::string mime_type;
  std::string path;          // once decided
  int64_t total_bytes = -1;  // < 0: unknown
  laufey_common::WebViewProgressThrottle throttle;
  // The state poll behind StateChanged (see OnDownloadPoll), armed once the
  // download is decided.
  laufey_common::WebViewDownloadPoll poll;
  // Pause() is asynchronous: WebView2 pauses by interrupting with
  // USER_PAUSED some time later, and a Resume() before that does nothing.
  // pause_in_flight: PAUSE was asked and its interruption not seen yet;
  // resume_pending: RESUME came meanwhile, applied when it is;
  // resume_in_flight: Resume() was called and the download is not back in
  // progress yet (an interruption state seen meanwhile is the old pause).
  bool pause_in_flight = false;
  bool resume_pending = false;
  bool resume_in_flight = false;
};

// A permission request of a view under "permissions": "app" (API 59), held
// open until the app answers.
struct ChildPermission {
  ComPtr<ICoreWebView2PermissionRequestedEventArgs> args;
  ComPtr<ICoreWebView2Deferral> deferral;
};

struct ChildView {
  uint32_t id = 0;
  uint32_t window_id = 0;
  HWND parent = nullptr;
  // The view's own child window of `parent`: its controller's parent.
  HWND host = nullptr;
  // The window's page controller (its bounds and scale place the view).
  ComPtr<ICoreWebView2Controller> page;
  ComPtr<ICoreWebView2Controller> controller;
  ComPtr<ICoreWebView2> webview;
  ComPtr<ICoreWebView2DevToolsProtocolEventReceiver> console_receiver;
  ComPtr<ICoreWebView2DevToolsProtocolEventReceiver> exception_receiver;
  EventRegistrationToken console_token = {};
  EventRegistrationToken exception_token = {};
  // HTML5 element fullscreen state (ContainsFullScreenElementChanged).
  bool in_element_fullscreen = false;
  bool parent_was_fullscreen = false;
  EventRegistrationToken fullscreen_token = {};
  WebViewOptions options;
  // The URL to load once the controller exists (and the state's URL until
  // the first URL event).
  std::string pending_url;
  bool creating = false;    // the controller is being created
  bool first_load = false;  // the first navigation was started
  const char* load = "complete";
  UINT64 navigation = 0;  // the main-frame navigation the events are for
  // A download started since that navigation began (it ends the navigation
  // without a page, which is no failed load).
  bool download_started = false;
  std::string title;
  laufey_common::WebViewBounds bounds;
  bool visible = true;
  bool focused = false;
  // Why laufey is moving the focus out (kWebViewFocusHidden / Blur).
  const char* focus_reason = nullptr;
  // Forwarded keydowns whose keyup goes to the app too, with each one's
  // virtual key (the host's timer polls it).
  laufey_common::WebViewHeldKeys held_keys;
  std::map<std::string, UINT> held_vk;
  std::string sent_url;
  bool sent_back = false;
  bool sent_forward = false;
  bool url_sent = false;
  int64_t console_second = 0;
  int console_count = 0;
  int next_call = 1;
  std::map<int, DevToolsCallback> pending;
  // "downloads": "app" / "permissions": "app" (API 59), by id.
  std::map<uint32_t, std::unique_ptr<ChildDownload>> downloads;
  std::map<uint32_t, ChildPermission> permissions;
  // Every subframe so far took the frame-level PermissionRequested handler,
  // so a request reaching the CoreWebView2 is the main frame's.
  bool frames_attributed = false;
  // The last mouse press in the view's windows (WM_PARENTNOTIFY) and the
  // modifiers held then: NewWindowRequested tells neither the button nor the
  // modifiers of the click that asked. press_tick 0: none, or used.
  ULONGLONG press_tick = 0;
  bool press_middle = false;
  bool press_ctrl = false;
  bool press_shift = false;
  // The environment the controller came from (a popup's comes from its
  // opener's: put_NewWindow wants the opener's browser).
  ComPtr<ICoreWebView2Environment> env;
  // "allowPopups": "window": the opener's NewWindowRequested, held (with its
  // deferral) until this popup's CoreWebView2 exists to answer it.
  ComPtr<ICoreWebView2NewWindowRequestedEventArgs> new_window_args;
  ComPtr<ICoreWebView2Deferral> new_window_deferral;
  // Content blocking (API 66): the WebResourceRequested filter is on (and
  // whether through ICoreWebView2_22's source kinds), and the URL the main
  // frame is navigating to (its document request was decided already).
  bool content_filter = false;
  bool content_filter_kinds = false;
  std::string navigating_url;
  // API 69 state.
  std::string allowed_file_root;
  bool inspectable = false;
  bool responsive = true;
  bool cert_bypassed = false;
  std::vector<std::string> last_cert_errors;
  std::vector<std::string> last_cert_chain_b64;
  std::wstring gpc_script_id;
  bool gpc_applied = false;
  // API 71 Wave 2 & Wave 3 state.
  bool media_pip = false;
  std::string last_media_json;
  struct CdpSub {
    ComPtr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
    EventRegistrationToken token = {};
  };
  std::map<std::string, CdpSub> cdp_subs;
  // API 72 state: tab suspension & PID CPU delta sampling.
  bool suspended = false;
  uint32_t last_cpu_pid = 0;
  uint64_t last_cpu_ns = 0;
  std::chrono::steady_clock::time_point last_cpu_wall;
  bool has_cpu_sample = false;
  double last_cpu_percent = 0.0;
};

constexpr UINT kSmtcCommandMsg = WM_APP + 0x42;
void HandleWinSmtcCommand(uint32_t view_id, UINT cmd);
void ClearWinSmtcIfOwned(uint32_t view_id);

void EmitWinMediaState(ChildView* v, bool force = false);

struct PartitionPrivacyState {
  bool block_third_party_cookies = false;
  bool global_privacy_control = false;
};

std::map<std::string, PartitionPrivacyState>& PartitionPrivacy() {
  static auto* m = new std::map<std::string, PartitionPrivacyState>();
  return *m;
}

bool EffectiveBlock3pCookies(const ChildView& v) {
  if (v.options.has_block_third_party_cookies)
    return v.options.block_third_party_cookies;
  auto it = PartitionPrivacy().find(v.options.partition);
  return it != PartitionPrivacy().end() && it->second.block_third_party_cookies;
}

bool EffectiveGpc(const ChildView& v) {
  if (v.options.has_global_privacy_control)
    return v.options.global_privacy_control;
  auto it = PartitionPrivacy().find(v.options.partition);
  return it != PartitionPrivacy().end() && it->second.global_privacy_control;
}

struct PendingCertError {
  uint64_t id = 0;
  uint32_t view_id = 0;
  ComPtr<ICoreWebView2ServerCertificateErrorDetectedEventArgs> args;
  ComPtr<ICoreWebView2Deferral> deferral;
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
    if (p.args)
      p.args->put_Action(COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL);
    if (p.deferral)
      p.deferral->Complete();
    WebViewSinks::Instance().Emit(view_id, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
                                  laufey_common::WebViewCertErrorJson(
                                      p.id, "cancelled", "", "", true, {}, {}));
  }
}

std::string StripPemToB64(const std::string& pem) {
  std::string out;
  out.reserve(pem.size());
  size_t pos = 0;
  while (pos < pem.size()) {
    size_t nl = pem.find('\n', pos);
    std::string line =
        nl == std::string::npos ? pem.substr(pos) : pem.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (!line.empty() && line.rfind("-----", 0) != 0)
      out += line;
    if (nl == std::string::npos)
      break;
    pos = nl + 1;
  }
  return out;
}

std::vector<std::string> ExtractWinCertChainB64(
    ICoreWebView2Certificate* cert) {
  std::vector<std::string> out;
  if (!cert)
    return out;
  LPWSTR pem_raw = nullptr;
  if (SUCCEEDED(cert->ToPemEncoding(&pem_raw)) && pem_raw) {
    std::string b64 = StripPemToB64(laufey_common::WideToUtf8(pem_raw));
    if (!b64.empty())
      out.push_back(std::move(b64));
    CoTaskMemFree(pem_raw);
  }
  ComPtr<ICoreWebView2StringCollection> chain;
  if (SUCCEEDED(cert->get_PemEncodedIssuerCertificateChain(&chain)) && chain) {
    UINT32 count = 0;
    if (SUCCEEDED(chain->get_Count(&count))) {
      for (UINT32 i = 0; i < count && out.size() < 16; ++i) {
        LPWSTR item = nullptr;
        if (SUCCEEDED(chain->GetValueAtIndex(i, &item)) && item) {
          std::string b64 = StripPemToB64(laufey_common::WideToUtf8(item));
          if (!b64.empty())
            out.push_back(std::move(b64));
          CoTaskMemFree(item);
        }
      }
    }
  }
  return out;
}

std::vector<std::string> ClassifyWinTlsStatus(COREWEBVIEW2_WEB_ERROR_STATUS s) {
  switch (s) {
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED:
      return {"expired"};
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT:
      return {"hostname-mismatch"};
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED:
      return {"revoked"};
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID:
      return {"invalid"};
    case COREWEBVIEW2_WEB_ERROR_STATUS_CLIENT_CERTIFICATE_CONTAINS_ERRORS:
    default:
      return {"untrusted-root"};
  }
}

std::string HostFromUrlWin(const std::string& url) {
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

ChildView* Find(uint32_t id);

void ApplyPrivacyToView(ChildView* v) {
  if (!v || !v->webview)
    return;
  bool block_3p = EffectiveBlock3pCookies(*v);
  ComPtr<ICoreWebView2_13> w13;
  if (SUCCEEDED(v->webview.As(&w13)) && w13) {
    ComPtr<ICoreWebView2Profile> profile;
    if (SUCCEEDED(w13->get_Profile(&profile)) && profile) {
      ComPtr<ICoreWebView2Profile3> profile3;
      if (SUCCEEDED(profile.As(&profile3)) && profile3) {
        profile3->put_PreferredTrackingPreventionLevel(
            block_3p ? COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_STRICT
                     : COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_BALANCED);
      }
    }
  }
  bool want_gpc = EffectiveGpc(*v);
  if (want_gpc != v->gpc_applied) {
    if (want_gpc) {
      uint32_t vid = v->id;
      std::wstring script =
          laufey_common::Utf8ToWide(laufey_common::kWebViewGpcScript);
      v->webview->AddScriptToExecuteOnDocumentCreated(
          script.c_str(),
          Callback<
              ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
              [vid](HRESULT hr, LPCWSTR script_id) -> HRESULT {
                ChildView* cv = Find(vid);
                if (cv && SUCCEEDED(hr) && script_id)
                  cv->gpc_script_id = script_id;
                return S_OK;
              })
              .Get());
      v->gpc_applied = true;
    } else {
      if (!v->gpc_script_id.empty()) {
        v->webview->RemoveScriptToExecuteOnDocumentCreated(
            v->gpc_script_id.c_str());
        v->gpc_script_id.clear();
      }
      v->gpc_applied = false;
    }
  }
}

// UI thread only.
std::map<uint32_t, std::unique_ptr<ChildView>>& Views() {
  static auto* views = new std::map<uint32_t, std::unique_ptr<ChildView>>();
  return *views;
}

ChildView* Find(uint32_t id) {
  auto it = Views().find(id);
  return it == Views().end() ? nullptr : it->second.get();
}

// DevTools timeouts: SetTimer id -> (view, call). UI thread only.
std::map<UINT_PTR, std::pair<uint32_t, int>>& Timers() {
  static auto* timers = new std::map<UINT_PTR, std::pair<uint32_t, int>>();
  return *timers;
}

// Whether the environments have profiles: 0 not known yet, 1 yes, 2 no.
std::atomic<int> g_env_profiles{0};

std::string Utf8(LPCWSTR s) {
  return s ? laufey_common::WideToUtf8(s) : std::string();
}

std::wstring Wide(const std::string& s) {
  return laufey_common::Utf8ToWide(s);
}

// A JSON string literal.
std::string Quote(const std::string& s) {
  return "\"" + json::Escape(s) + "\"";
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

// --- Values ------------------------------------------------------------------

laufey::ValuePtr Field(const laufey::ValuePtr& dict, const char* key) {
  if (!dict || !dict->IsDict())
    return nullptr;
  const laufey::ValueDict& d = dict->GetDict();
  auto it = d.find(key);
  return it == d.end() ? nullptr : it->second;
}

bool HasString(const laufey::ValuePtr& dict, const char* key) {
  laufey::ValuePtr v = Field(dict, key);
  return v && v->IsString();
}

std::string StringField(const laufey::ValuePtr& dict, const char* key) {
  laufey::ValuePtr v = Field(dict, key);
  return v && v->IsString() ? v->GetString() : std::string();
}

bool IntField(const laufey::ValuePtr& dict, const char* key, int* out) {
  laufey::ValuePtr v = Field(dict, key);
  if (v && v->IsInt()) {
    *out = v->GetInt();
    return true;
  }
  if (v && v->IsDouble() && std::isfinite(v->GetDouble())) {
    *out = static_cast<int>(v->GetDouble());
    return true;
  }
  return false;
}

laufey::ValuePtr ErrorDict(const char* message) {
  laufey::ValuePtr d = laufey::Value::Dict();
  d->GetDict()["message"] = laufey::Value::String(message);
  return d;
}

std::string ErrorMessage(const laufey::ValuePtr& d, const char* fallback) {
  std::string message = StringField(d, "message");
  return message.empty() ? std::string(fallback) : message;
}

// The text of a Runtime exceptionDetails object.
std::string ExceptionText(const laufey::ValuePtr& details) {
  if (!details || !details->IsDict())
    return "the script threw";
  laufey::ValuePtr e = Field(details, "exception");
  if (e && e->IsDict()) {
    if (HasString(e, "description")) {
      std::string d = StringField(e, "description");
      // The first line ("Error: x"), not the stack.
      size_t nl = d.find('\n');
      return nl == std::string::npos ? d : d.substr(0, nl);
    }
    if (HasString(e, "value"))
      return StringField(e, "value");
  }
  if (HasString(details, "text"))
    return StringField(details, "text");
  return "the script threw";
}

// --- Navigation --------------------------------------------------------------

std::string CurrentUrl(ChildView* v) {
  if (!v->webview)
    return v->pending_url;
  LPWSTR source = nullptr;
  std::string url;
  if (SUCCEEDED(v->webview->get_Source(&source)) && source)
    url = Utf8(source);
  if (source)
    CoTaskMemFree(source);
  return url;
}

void MaybeSendUrl(ChildView* v) {
  if (!v->webview)
    return;
  std::string url = CurrentUrl(v);
  if (url.empty() || (url == "about:blank" && !v->url_sent))
    return;  // the blank page every web view starts on
  BOOL back = FALSE, forward = FALSE;
  v->webview->get_CanGoBack(&back);
  v->webview->get_CanGoForward(&forward);
  if (v->url_sent && url == v->sent_url && (back != FALSE) == v->sent_back &&
      (forward != FALSE) == v->sent_forward)
    return;
  v->url_sent = true;
  v->sent_url = url;
  v->sent_back = back != FALSE;
  v->sent_forward = forward != FALSE;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_URL,
       laufey_common::WebViewUrlJson(url, v->sent_back, v->sent_forward));
}

void OpenInBrowser(const std::string& url) {
  if (!laufey_common::IsAllowedWebViewUrl(url))
    return;
  if (laufey_common::ExternalOpenCapture::Instance().Capture(url))
    return;
  std::wstring wurl = Wide(url);
  ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr,
                SW_SHOWNORMAL);
}

// A popup / new-tab request under the view's popup policy.
void HandlePopup(ChildView* v, const std::string& url, bool popup) {
  switch (v->options.popups) {
    case laufey_common::WebViewPopups::kSameView:
      if (v->webview && laufey_common::IsAllowedWebViewUrl(url)) {
        std::wstring wurl = Wide(url);
        v->webview->Navigate(wurl.c_str());
      }
      break;
    case laufey_common::WebViewPopups::kBrowser:
      OpenInBrowser(url);
      break;
    case laufey_common::WebViewPopups::kDeny:
    case laufey_common::WebViewPopups::kWindow:  // when none could open
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
           laufey_common::WebViewNewWindowJson(
               url.empty() ? "about:blank" : url, popup));
      break;
  }
}

// "allowPopups": "window": a popup's view in a new window answers the
// opener's NewWindowRequested `args` (held with its deferral until the
// popup's CoreWebView2 exists). False when none could open (a URL the view
// could not load, the popup limit, no window): the request is the caller's.
bool OpenPopupWindow(ChildView* opener,
                     ICoreWebView2NewWindowRequestedEventArgs* args,
                     const std::string& url,
                     ICoreWebView2WindowFeatures* features);

// The window's HWND (WebView2Backend's), for a popup's window.
std::function<HWND(uint32_t)>& WindowLookup() {
  static auto* lookup = new std::function<HWND(uint32_t)>();
  return *lookup;
}

// Answers a popup's held NewWindowRequested: with its CoreWebView2 (the
// page's window.open() gets the popup, window.opener kept), or with none
// (null).
void AnswerNewWindow(ChildView* v, ICoreWebView2* webview) {
  if (!v->new_window_deferral)
    return;
  if (webview && v->new_window_args)
    v->new_window_args->put_NewWindow(webview);
  ComPtr<ICoreWebView2Deferral> deferral = v->new_window_deferral;
  v->new_window_args.Reset();
  v->new_window_deferral.Reset();
  deferral->Complete();
}

// How long after its press a click's NewWindowRequested may come and still
// be the press's.
constexpr ULONGLONG kLinkClickMs = 2000;

// A user-initiated new-window request with no window features (a link's)
// asked to open elsewhere: Ctrl held (at the press or now, for a keyboard
// activation) or the middle button pressed just before. Chromium raises
// NewWindowRequested for such a link whatever its target; nullptr: not one.
// The last press is used up.
const char* LinkClickDisposition(ChildView* v) {
  ULONGLONG now = GetTickCount64();
  bool recent = v->press_tick != 0 && now - v->press_tick <= kLinkClickMs;
  v->press_tick = 0;
  bool ctrl =
      (recent && v->press_ctrl) ||
      ((GetKeyState(VK_CONTROL) | GetAsyncKeyState(VK_CONTROL)) & 0x8000) != 0;
  bool shift =
      (recent && v->press_shift) ||
      ((GetKeyState(VK_SHIFT) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) != 0;
  return laufey_common::WebViewLinkClickDisposition(ctrl, shift,
                                                    recent && v->press_middle);
}

// COREWEBVIEW2_WEB_ERROR_STATUS to the engine-neutral codes; nullptr: not a
// failure (a stop, a navigation replaced by another or refused).
const char* LoadErrorCode(COREWEBVIEW2_WEB_ERROR_STATUS status) {
  switch (status) {
    case COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED:
      return nullptr;
    case COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED:
      return "dns";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CLIENT_CERTIFICATE_CONTAINS_ERRORS:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID:
      return "tls";
    case COREWEBVIEW2_WEB_ERROR_STATUS_SERVER_UNREACHABLE:
    case COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT:
    case COREWEBVIEW2_WEB_ERROR_STATUS_ERROR_HTTP_INVALID_SERVER_RESPONSE:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET:
    case COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT:
      return "network";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED:
      return "aborted";
    default:
      return "failed";
  }
}

// WebView2 gives a status, no text: the message of a failed load.
const char* LoadErrorMessage(COREWEBVIEW2_WEB_ERROR_STATUS status) {
  switch (status) {
    case COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED:
      return "the server's name could not be resolved";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT:
      return "the server's certificate is not for this host";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED:
      return "the server's certificate has expired";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CLIENT_CERTIFICATE_CONTAINS_ERRORS:
      return "the client certificate contains errors";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED:
      return "the server's certificate has been revoked";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID:
      return "the server's certificate is not valid";
    case COREWEBVIEW2_WEB_ERROR_STATUS_SERVER_UNREACHABLE:
      return "the server could not be reached";
    case COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT:
      return "the connection timed out";
    case COREWEBVIEW2_WEB_ERROR_STATUS_ERROR_HTTP_INVALID_SERVER_RESPONSE:
      return "the server's response was not valid";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED:
      return "the connection was aborted";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET:
      return "the connection was reset";
    case COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED:
      return "the network connection was lost";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT:
      return "the server could not be connected to";
    case COREWEBVIEW2_WEB_ERROR_STATUS_REDIRECT_FAILED:
      return "the server's redirect failed";
    case COREWEBVIEW2_WEB_ERROR_STATUS_VALID_AUTHENTICATION_CREDENTIALS_REQUIRED:
      return "the server requires authentication";
    case COREWEBVIEW2_WEB_ERROR_STATUS_VALID_PROXY_AUTHENTICATION_REQUIRED:
      return "the proxy requires authentication";
    default:
      return "the page could not be loaded";
  }
}

// The held-key poll's timer id on the view's host window.
constexpr UINT_PTR kHeldKeyTimer = 0x4c46;
constexpr UINT kHeldKeyPollMs = 30;

// The current modifiers, as a keyup's fields.
void FillModifiers(laufey_common::WebViewKeyFields* f) {
  f->shift_key = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  f->ctrl_key = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  f->alt_key = (GetKeyState(VK_MENU) & 0x8000) != 0;
  f->meta_key = ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0;
}

// The keyup of held key `code`: true when it was held (and is sent).
bool SendKeyUp(ChildView* v, const std::string& code) {
  std::string key;
  if (!v->held_keys.Release(code, &key))
    return false;
  v->held_vk.erase(code);
  if (v->held_keys.empty() && v->host)
    KillTimer(v->host, kHeldKeyTimer);
  laufey_common::WebViewKeyFields f;
  f.type = "keyup";
  f.key = key;
  f.code = code;
  FillModifiers(&f);
  f.forwarded = true;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
  return true;
}

// Sends the keyup of every forwarded key `v` still holds.
void ReleaseHeldKeys(ChildView* v) {
  v->held_vk.clear();
  if (v->host)
    KillTimer(v->host, kHeldKeyTimer);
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

bool ConsoleAllowed(ChildView* v) {
  int64_t second = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  if (second != v->console_second) {
    v->console_second = second;
    v->console_count = 0;
  }
  return ++v->console_count <= kConsolePerSecond;
}

void EmitConsole(ChildView* v, const char* level, std::string text,
                 const std::string& source, int line) {
  if (text.size() > kConsoleMaxBytes)
    text.resize(kConsoleMaxBytes);
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_CONSOLE,
       laufey_common::WebViewConsoleJson(level, text, source, line));
}

const char* ConsoleLevel(const std::string& type) {
  if (type == "warning")
    return "warn";
  if (type == "error" || type == "assert")
    return "error";
  if (type == "debug")
    return "debug";
  if (type == "info")
    return "info";
  return "log";
}

// One Runtime.RemoteObject of a console call as text.
std::string RemoteObjectText(const laufey::ValuePtr& arg) {
  laufey::ValuePtr value = Field(arg, "value");
  if (value)
    return value->IsString() ? value->GetString() : json::Serialize(value);
  if (HasString(arg, "unserializableValue"))
    return StringField(arg, "unserializableValue");
  if (HasString(arg, "description"))
    return StringField(arg, "description");
  return StringField(arg, "type");
}

// Runtime.consoleAPICalled's parameters.
void OnConsoleApiCalled(uint32_t id, const laufey::ValuePtr& params) {
  ChildView* v = Find(id);
  if (!v || !ConsoleAllowed(v))
    return;
  std::string text;
  laufey::ValuePtr args = Field(params, "args");
  if (args && args->IsList()) {
    const laufey::ValueList& list = args->GetList();
    for (size_t i = 0; i < list.size() && text.size() <= kConsoleMaxBytes;
         ++i) {
      if (i > 0)
        text += ' ';
      text += RemoteObjectText(list[i]);
    }
  }
  std::string source;
  int line = 0;
  laufey::ValuePtr frames = Field(Field(params, "stackTrace"), "callFrames");
  if (frames && frames->IsList() && !frames->GetList().empty()) {
    const laufey::ValuePtr& top = frames->GetList()[0];
    source = StringField(top, "url");
    if (IntField(top, "lineNumber", &line))
      line += 1;  // 0-based
  }
  EmitConsole(v, ConsoleLevel(StringField(params, "type")), std::move(text),
              source, line);
}

// Runtime.exceptionThrown's parameters: an uncaught error, level "error".
void OnExceptionThrown(uint32_t id, const laufey::ValuePtr& params) {
  ChildView* v = Find(id);
  if (!v || !ConsoleAllowed(v))
    return;
  laufey::ValuePtr details = Field(params, "exceptionDetails");
  int line = 0;
  if (IntField(details, "lineNumber", &line))
    line += 1;  // 0-based
  EmitConsole(v, "error", ExceptionText(details), StringField(details, "url"),
              line);
}

// --- DevTools ----------------------------------------------------------------

DevToolsCallback TakePending(uint32_t id, int call) {
  ChildView* v = Find(id);
  if (!v)
    return nullptr;
  auto it = v->pending.find(call);
  if (it == v->pending.end())
    return nullptr;
  DevToolsCallback cb = std::move(it->second);
  v->pending.erase(it);
  return cb;
}

void FailPending(ChildView* v, const char* message) {
  std::map<int, DevToolsCallback> pending;
  pending.swap(v->pending);
  for (auto& kv : pending)
    kv.second(false, ErrorDict(message));
}

void CALLBACK OnDevToolsTimeout(HWND /*hwnd*/, UINT /*msg*/, UINT_PTR timer,
                                DWORD /*time*/) {
  KillTimer(nullptr, timer);
  auto it = Timers().find(timer);
  if (it == Timers().end())
    return;
  std::pair<uint32_t, int> call = it->second;
  Timers().erase(it);
  DevToolsCallback cb = TakePending(call.first, call.second);
  if (cb)
    cb(false, ErrorDict("the page did not answer in time"));
}

// Sends a DevTools method (`params` a JSON object); `callback` runs exactly
// once (UI thread): with the result, the protocol's error, or a timeout /
// closed error.
void SendDevTools(uint32_t id, const char* method, const std::string& params,
                  DevToolsCallback callback) {
  ChildView* v = Find(id);
  if (!v || !v->webview) {
    callback(false,
             ErrorDict(v ? "the page is not ready" : "the web view is closed"));
    return;
  }
  int call = v->next_call++;
  v->pending[call] = std::move(callback);
  std::wstring wmethod = Wide(method);
  std::wstring wparams = Wide(params);
  HRESULT hr = v->webview->CallDevToolsProtocolMethod(
      wmethod.c_str(), wparams.c_str(),
      Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
          [id, call](HRESULT error, LPCWSTR result) -> HRESULT {
            DevToolsCallback cb = TakePending(id, call);
            if (!cb)
              return S_OK;  // timed out, or the view closed
            laufey::ValuePtr dict;
            if (result)
              dict = json::ParseJson(Utf8(result));
            if (!dict || !dict->IsDict())
              dict = laufey::Value::Dict();
            cb(SUCCEEDED(error), dict);
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    DevToolsCallback cb = TakePending(id, call);
    if (cb)
      cb(false, ErrorDict("the DevTools method could not be sent"));
    return;
  }
  UINT_PTR timer = SetTimer(nullptr, 0, kDevToolsTimeoutMs, &OnDevToolsTimeout);
  if (timer)
    Timers()[timer] = {id, call};
}

// Evaluate's last step: the result serialized in the script's world.
void EvalSerialize(uint32_t id, int context_id, const laufey::ValuePtr& remote,
                   std::function<void(int32_t, std::string)> done) {
  std::string arg = "{}";  // undefined
  if (HasString(remote, "objectId")) {
    arg = "{\"objectId\":" + Quote(StringField(remote, "objectId")) + "}";
  } else if (HasString(remote, "unserializableValue")) {
    arg = "{\"unserializableValue\":" +
          Quote(StringField(remote, "unserializableValue")) + "}";
  } else if (laufey::ValuePtr value = Field(remote, "value")) {
    arg = "{\"value\":" + json::Serialize(value) + "}";
  }
  std::string params =
      "{\"functionDeclaration\":" +
      Quote(laufey_common::kWebViewSerializeFunction) +
      ",\"executionContextId\":" + std::to_string(context_id) +
      ",\"arguments\":[" + arg +
      "],\"returnByValue\":true,\"objectGroup\":" + Quote(kEvalGroup) + "}";
  SendDevTools(id, "Runtime.callFunctionOn", params,
               [id, done](bool success, laufey::ValuePtr r) {
                 SendDevTools(id, "Runtime.releaseObjectGroup",
                              "{\"objectGroup\":" + Quote(kEvalGroup) + "}",
                              [](bool, laufey::ValuePtr) {});
                 if (!success) {
                   done(
                       Find(id) ? LAUFEY_WEBVIEW_FAILED : LAUFEY_WEBVIEW_CLOSED,
                       ErrorMessage(r, "the result could not be read"));
                   return;
                 }
                 laufey::ValuePtr details = Field(r, "exceptionDetails");
                 if (details && details->IsDict()) {
                   std::string text = ExceptionText(details);
                   const std::string prefix = "TypeError: not_serializable: ";
                   if (text.rfind(prefix, 0) == 0)
                     text = text.substr(prefix.size());
                   done(LAUFEY_WEBVIEW_NOT_SERIALIZABLE, text);
                   return;
                 }
                 laufey::ValuePtr result = Field(r, "result");
                 if (!HasString(result, "value")) {
                   done(LAUFEY_WEBVIEW_FAILED, "the result could not be read");
                   return;
                 }
                 done(LAUFEY_WEBVIEW_OK, StringField(result, "value"));
               });
}

// --- Layout ------------------------------------------------------------------

LRESULT CALLBACK HostWindowProc(HWND hwnd, UINT msg, WPARAM wParam,
                                LPARAM lParam) {
  // A button pressed in the web view's windows: the view takes the focus
  // with the press, so FOCUS goes out before the page has the click.
  if (msg == WM_PARENTNOTIFY) {
    UINT event = LOWORD(wParam);
    if (event == WM_LBUTTONDOWN || event == WM_MBUTTONDOWN ||
        event == WM_RBUTTONDOWN || event == WM_XBUTTONDOWN) {
      for (auto& kv : Views()) {
        if (kv.second->host == hwnd) {
          // The keys held as the button goes down (the press is being
          // dispatched in WebView2's process, so the async state is the
          // click's), for a NewWindowRequested it may cause.
          ChildView* v = kv.second.get();
          v->press_tick = GetTickCount64();
          v->press_middle = event == WM_MBUTTONDOWN;
          v->press_ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
          v->press_shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
          NoteFocus(kv.first, true);
          break;
        }
      }
    }
  }
  // A held forwarded key released while WebView2 raised no KEY_UP for it.
  if (msg == WM_TIMER && wParam == kHeldKeyTimer) {
    for (auto& kv : Views()) {
      ChildView* v = kv.second.get();
      if (v->host != hwnd)
        continue;
      std::vector<std::string> up;
      for (const auto& held : v->held_vk) {
        if (!(GetAsyncKeyState(static_cast<int>(held.second)) & 0x8000))
          up.push_back(held.first);
      }
      for (const std::string& code : up)
        SendKeyUp(v, code);
      if (v->held_keys.empty())
        KillTimer(hwnd, kHeldKeyTimer);
      return 0;
    }
    KillTimer(hwnd, kHeldKeyTimer);
    return 0;
  }
  if (msg == kSmtcCommandMsg) {
    for (auto& kv : Views()) {
      if (kv.second->host == hwnd) {
        HandleWinSmtcCommand(kv.first, static_cast<UINT>(wParam));
        return 0;
      }
    }
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool RegisterHostClass() {
  static bool registered = false;
  if (registered)
    return true;
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = HostWindowProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  // White until the view's first frame, as an empty web view paints.
  wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
  wc.lpszClassName = kHostClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    return false;
  registered = true;
  return true;
}

// CSS pixels to the parent's physical pixels: the page's rasterization scale
// (monitor scale and text scaling), else the window's DPI.
double ScaleFor(ChildView* v) {
  ComPtr<ICoreWebView2Controller3> page3;
  double scale = 0;
  if (v->page && SUCCEEDED(v->page.As(&page3)) && page3 &&
      SUCCEEDED(page3->get_RasterizationScale(&scale)) && scale > 0)
    return scale;
  UINT dpi = v->parent ? GetDpiForWindow(v->parent) : 0;
  return dpi ? dpi / 96.0 : 1.0;
}

// Places the host (and the controller inside it) at the view's bounds,
// relative to where the page's controller sits in the parent's client area.
// A popup's view fills it (the window's client area until its page exists).
void ApplyBounds(ChildView* v) {
  if (!v->host)
    return;
  double scale = ScaleFor(v);
  RECT page = {0, 0, 0, 0};
  if (v->page)
    v->page->get_Bounds(&page);
  else if (v->options.popup_window && v->parent)
    GetClientRect(v->parent, &page);
  if (v->in_element_fullscreen) {
    RECT area = {0, 0, 0, 0};
    if (v->parent)
      GetClientRect(v->parent, &area);
    else if (v->page)
      v->page->get_Bounds(&area);
    int width = area.right - area.left;
    int height = area.bottom - area.top;
    SetWindowPos(v->host, HWND_TOP, area.left, area.top, width, height,
                 SWP_NOACTIVATE);
    if (v->controller) {
      RECT inner = {0, 0, width, height};
      v->controller->put_Bounds(inner);
    }
    return;
  }
  if (v->options.popup_window) {
    int width = page.right - page.left;
    int height = page.bottom - page.top;
    SetWindowPos(v->host, nullptr, page.left, page.top, width, height,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    if (v->controller) {
      RECT inner = {0, 0, width, height};
      v->controller->put_Bounds(inner);
    }
    return;
  }
  int x = page.left + static_cast<int>(std::lround(v->bounds.x * scale));
  int y = page.top + static_cast<int>(std::lround(v->bounds.y * scale));
  int width = static_cast<int>(std::lround(v->bounds.width * scale));
  int height = static_cast<int>(std::lround(v->bounds.height * scale));
  // The stacking order is set once (Start); a move keeps it.
  SetWindowPos(v->host, nullptr, x, y, width, height,
               SWP_NOZORDER | SWP_NOACTIVATE);
  if (v->controller) {
    RECT inner = {0, 0, width, height};
    v->controller->put_Bounds(inner);
  }
}

void ApplyVisible(ChildView* v) {
  bool show = v->visible && !v->suspended;
  if (v->host)
    ShowWindow(v->host, show ? SW_SHOWNA : SW_HIDE);
  if (v->controller)
    v->controller->put_IsVisible(show ? TRUE : FALSE);
}

// Gives the keyboard focus back to the window's page (the view is hidden,
// blurred or closing while it has it), in the foreground window only (a
// focus change never activates a window); FOCUS false with `reason`.
void ReturnFocus(ChildView* v, const char* reason = nullptr) {
  if (!v->focused)
    return;
  uint32_t id = v->id;
  HWND root = v->parent ? GetAncestor(v->parent, GA_ROOT) : nullptr;
  v->focus_reason = reason;
  if (v->page && root && GetForegroundWindow() == root)
    v->page->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  // LostFocus comes later (or not at all from an inactive window): report
  // the change now, with its reason.
  if (ChildView* still = Find(id)) {
    if (still->focused)
      NoteFocus(id, false);
    if (ChildView* again = Find(id))
      again->focus_reason = nullptr;
  }
}

// --- Partitions --------------------------------------------------------------

// The WebView2 profile of a partition. Profile names are 1..64 characters of
// a limited set, compared without case, so a name that is short enough and
// lower case is used as it is, prefixed "wv~"; any other is a hash of the
// partition, prefixed "wvh~". Neither can be the app's own profile.
std::string ProfileNameFor(const std::string& partition) {
  std::string dir = laufey_common::PartitionDirName(partition);
  bool plain = !dir.empty() && dir.size() + 3 <= 64 && dir.back() != '.';
  for (char c : dir) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
              c == '-' || c == '_' || c == '~';
    if (!ok)
      plain = false;
  }
  if (plain)
    return "wv~" + dir;
  // FNV-1a, 64 bits, of the partition name (case kept).
  uint64_t hash = 14695981039346656037ull;
  for (unsigned char c : partition) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  char hex[17];
  snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
  return std::string("wvh~") + hex;
}

// --- Clearing a partition's browsing data (API 65) ---------------------------

// The COREWEBVIEW2_BROWSING_DATA_KINDS of LAUFEY_WEBVIEW_CLEAR_* `kinds`.
int BrowsingDataKinds(uint32_t kinds) {
  int out = 0;
  if (kinds & LAUFEY_WEBVIEW_CLEAR_COOKIES)
    out |= COREWEBVIEW2_BROWSING_DATA_KINDS_COOKIES;
  if (kinds & LAUFEY_WEBVIEW_CLEAR_CACHE)
    out |= COREWEBVIEW2_BROWSING_DATA_KINDS_DISK_CACHE;
  if (kinds & LAUFEY_WEBVIEW_CLEAR_STORAGE) {
    out |= COREWEBVIEW2_BROWSING_DATA_KINDS_FILE_SYSTEMS |
           COREWEBVIEW2_BROWSING_DATA_KINDS_INDEXED_DB |
           COREWEBVIEW2_BROWSING_DATA_KINDS_LOCAL_STORAGE |
           COREWEBVIEW2_BROWSING_DATA_KINDS_WEB_SQL;
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS) {
    out |= COREWEBVIEW2_BROWSING_DATA_KINDS_CACHE_STORAGE |
           COREWEBVIEW2_BROWSING_DATA_KINDS_SERVICE_WORKERS;
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_HISTORY) {
    out |= COREWEBVIEW2_BROWSING_DATA_KINDS_BROWSING_HISTORY |
           COREWEBVIEW2_BROWSING_DATA_KINDS_DOWNLOAD_HISTORY;
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_PASSWORDS) {
    out |= COREWEBVIEW2_BROWSING_DATA_KINDS_PASSWORD_AUTOSAVE |
           COREWEBVIEW2_BROWSING_DATA_KINDS_GENERAL_AUTOFILL;
  }
  return out;
}

std::string HrMessage(const char* what, HRESULT hr) {
  char message[160];
  snprintf(message, sizeof(message), "%s (hr=0x%08lx)", what,
           static_cast<unsigned long>(hr));
  return message;
}

ComPtr<ICoreWebView2Profile2> ProfileOf(ICoreWebView2* webview) {
  ComPtr<ICoreWebView2_13> w13;
  ComPtr<ICoreWebView2Profile> profile;
  ComPtr<ICoreWebView2Profile2> profile2;
  if (webview && SUCCEEDED(webview->QueryInterface(IID_PPV_ARGS(&w13))) &&
      w13 && SUCCEEDED(w13->get_Profile(&profile)) && profile &&
      SUCCEEDED(profile.As(&profile2)))
    return profile2;
  return nullptr;
}

// The profile of a live view of `partition`, or null.
ComPtr<ICoreWebView2Profile2> LiveProfile(const std::string& partition) {
  for (const auto& kv : Views()) {
    ChildView* v = kv.second.get();
    if (v->options.partition != partition || !v->webview)
      continue;
    if (ComPtr<ICoreWebView2Profile2> p = ProfileOf(v->webview.Get()))
      return p;
  }
  return nullptr;
}

using ClearJoin = std::shared_ptr<laufey_common::WebViewClearJoin>;

constexpr int kWorkers = COREWEBVIEW2_BROWSING_DATA_KINDS_SERVICE_WORKERS;

// One ClearBrowsingData(InTimeRange) call; `done` gets its result (also a
// call that failed to start).
void RunProfileClear(ICoreWebView2Profile2* profile, int kinds,
                     int64_t since_ms, std::function<void(HRESULT)> done) {
  auto handler = Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>(
      [done](HRESULT result) -> HRESULT {
        done(result);
        return S_OK;
      });
  auto data_kinds = static_cast<COREWEBVIEW2_BROWSING_DATA_KINDS>(kinds);
  HRESULT hr;
  if (since_ms > 0) {
    // Seconds since the UNIX epoch; the end a day ahead covers a clock
    // that moves while it runs.
    double now = std::chrono::duration<double>(
                     std::chrono::system_clock::now().time_since_epoch())
                     .count();
    hr = profile->ClearBrowsingDataInTimeRange(
        data_kinds, static_cast<double>(since_ms) / 1000.0, now + 86400,
        handler.Get());
  } else {
    hr = profile->ClearBrowsingData(data_kinds, handler.Get());
  }
  if (FAILED(hr))
    done(hr);
}

// Clears `kinds` (BrowsingDataKinds) in `profile`, then runs `after`. A
// runtime from before the SERVICE_WORKERS kind refuses it (E_INVALIDARG):
// cleared again without it, service workers then unsupported.
void ClearProfile(ComPtr<ICoreWebView2Profile2> profile, int kinds,
                  int64_t since_ms, ClearJoin join,
                  std::function<void()> after) {
  join->Begin();
  auto finish = [join, after](HRESULT hr) {
    if (after)
      after();
    join->End(FAILED(hr) ? HrMessage("WebView2 could not clear the data", hr)
                         : std::string());
  };
  RunProfileClear(
      profile.Get(), kinds, since_ms,
      [profile, kinds, since_ms, join, finish](HRESULT hr) {
        if (hr == E_INVALIDARG && (kinds & kWorkers)) {
          join->Unsupported(LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS,
                            "this WebView2 runtime can't clear service worker "
                            "registrations (its Cache Storage was cleared)");
          RunProfileClear(profile.Get(), kinds & ~kWorkers, since_ms, finish);
          return;
        }
        finish(hr);
      });
}

// No live view of the persistent `partition`: its profile is opened by a
// controller of its own, without a window (HWND_MESSAGE), closed again once
// the data is cleared.
void ClearWithOwnController(ICoreWebView2Environment* env,
                            const std::string& partition, int kinds,
                            int64_t since_ms, ClearJoin join) {
  ComPtr<ICoreWebView2Environment10> env10;
  ComPtr<ICoreWebView2ControllerOptions> options;
  std::wstring profile = Wide(ProfileNameFor(partition));
  HRESULT hr = E_NOINTERFACE;
  if (env && SUCCEEDED(env->QueryInterface(IID_PPV_ARGS(&env10))) && env10)
    hr = env10->CreateCoreWebView2ControllerOptions(&options);
  if (SUCCEEDED(hr) && !options)
    hr = E_FAIL;
  if (SUCCEEDED(hr))
    hr = options->put_ProfileName(profile.c_str());
  if (SUCCEEDED(hr))
    hr = options->put_IsInPrivateModeEnabled(FALSE);
  join->Begin();  // the controller's creation
  if (SUCCEEDED(hr)) {
    hr = env10->CreateCoreWebView2ControllerWithOptions(
        HWND_MESSAGE, options.Get(),
        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [kinds, since_ms, join](
                HRESULT result, ICoreWebView2Controller* created) -> HRESULT {
              ComPtr<ICoreWebView2Controller> controller(created);
              if (FAILED(result) || !controller) {
                join->End(HrMessage(
                    "the partition's WebView2 profile could not be opened",
                    FAILED(result) ? result : E_FAIL));
                return S_OK;
              }
              ComPtr<ICoreWebView2> webview;
              controller->get_CoreWebView2(&webview);
              ComPtr<ICoreWebView2Profile2> p = ProfileOf(webview.Get());
              if (!p) {
                controller->Close();
                join->End(
                    "this WebView2 runtime can't clear browsing data "
                    "(ICoreWebView2Profile2)");
                return S_OK;
              }
              ClearProfile(p, kinds, since_ms, join,
                           [controller] { controller->Close(); });
              join->End();
              return S_OK;
            })
            .Get());
  }
  if (FAILED(hr))
    join->End(
        HrMessage("the partition's WebView2 profile could not be opened", hr));
}

// --- Creation ----------------------------------------------------------------

void SubscribeConsole(ChildView* v) {
  uint32_t id = v->id;
  if (SUCCEEDED(v->webview->GetDevToolsProtocolEventReceiver(
          L"Runtime.consoleAPICalled", &v->console_receiver)) &&
      v->console_receiver) {
    v->console_receiver->add_DevToolsProtocolEventReceived(
        Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
            [id](ICoreWebView2*,
                 ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args)
                -> HRESULT {
              LPWSTR raw = nullptr;
              if (FAILED(args->get_ParameterObjectAsJson(&raw)) || !raw)
                return S_OK;
              std::string params = Utf8(raw);
              CoTaskMemFree(raw);
              OnConsoleApiCalled(id, json::ParseJson(params));
              return S_OK;
            })
            .Get(),
        &v->console_token);
  }
  if (SUCCEEDED(v->webview->GetDevToolsProtocolEventReceiver(
          L"Runtime.exceptionThrown", &v->exception_receiver)) &&
      v->exception_receiver) {
    v->exception_receiver->add_DevToolsProtocolEventReceived(
        Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
            [id](ICoreWebView2*,
                 ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args)
                -> HRESULT {
              LPWSTR raw = nullptr;
              if (FAILED(args->get_ParameterObjectAsJson(&raw)) || !raw)
                return S_OK;
              std::string params = Utf8(raw);
              CoTaskMemFree(raw);
              OnExceptionThrown(id, json::ParseJson(params));
              return S_OK;
            })
            .Get(),
        &v->exception_token);
  }
}

// The controller's AcceleratorKeyPressed: the app menu, then "forwardKeys".
void OnAcceleratorKey(uint32_t id,
                      ICoreWebView2AcceleratorKeyPressedEventArgs* args) {
  ChildView* v = Find(id);
  COREWEBVIEW2_KEY_EVENT_KIND kind;
  UINT key = 0;
  if (!v || FAILED(args->get_KeyEventKind(&kind)) ||
      FAILED(args->get_VirtualKey(&key)))
    return;
  COREWEBVIEW2_PHYSICAL_KEY_STATUS status = {};
  if (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP ||
      kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_UP) {
    args->get_PhysicalKeyStatus(&status);
    if (SendKeyUp(v, laufey_common::VkToCode(static_cast<int>(key),
                                             status.IsExtendedKey != FALSE,
                                             status.ScanCode)))
      args->put_Handled(TRUE);
    return;
  }
  if (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN &&
      kind != COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN)
    return;
  args->get_PhysicalKeyStatus(&status);
  laufey_common::WebViewKeyFields f;
  f.shift_key = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
  f.ctrl_key = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
  f.alt_key = (GetKeyState(VK_MENU) & 0x8000) != 0;
  f.meta_key = ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0;
  f.key = laufey_common::VkToKey(static_cast<int>(key), 0, f.shift_key,
                                 (GetKeyState(VK_CAPITAL) & 1) != 0);
  f.code = laufey_common::VkToCode(
      static_cast<int>(key), status.IsExtendedKey != FALSE, status.ScanCode);
  f.repeat = status.WasKeyDown != FALSE;
  f.forwarded = true;
  // '!' entries before the menu, the others after it.
  if (!laufey_common::WebViewKeyMatchesBeforeMenu(v->options.forward_keys,
                                                  f.code, f.alt_key, f.ctrl_key,
                                                  f.meta_key, f.shift_key)) {
    if (win32_menu::HandleAcceleratorKey(GetAncestor(v->parent, GA_ROOT),
                                         key)) {
      args->put_Handled(TRUE);
      return;
    }
    v = Find(id);
    if (!v || !laufey_common::WebViewKeyMatches(v->options.forward_keys, f.code,
                                                f.alt_key, f.ctrl_key,
                                                f.meta_key, f.shift_key))
      return;
  }
  args->put_Handled(TRUE);
  v->held_keys.Press(f.code, f.key);
  if (!f.code.empty()) {
    v->held_vk[f.code] = key;
    if (v->host)
      SetTimer(v->host, kHeldKeyTimer, kHeldKeyPollMs, nullptr);
  }
  Emit(id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
}

// --- Downloads the app decides (API 59) --------------------------------------

using laufey_common::WebViewDownloadPhase;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// The file name of a Windows path (after its last separator).
std::string FileNameOf(LPCWSTR path) {
  if (!path)
    return std::string();
  std::wstring p(path);
  size_t sep = p.find_last_of(L"\\/");
  return Utf8(sep == std::wstring::npos ? p.c_str() : p.c_str() + sep + 1);
}

ChildDownload* FindDownload(ChildView* v, uint32_t download_id) {
  auto it = v->downloads.find(download_id);
  return it == v->downloads.end() ? nullptr : it->second.get();
}

// Takes the download out of its view (its id is forgotten).
std::unique_ptr<ChildDownload> TakeDownload(ChildView* v,
                                            uint32_t download_id) {
  auto it = v->downloads.find(download_id);
  if (it == v->downloads.end())
    return nullptr;
  std::unique_ptr<ChildDownload> d = std::move(it->second);
  v->downloads.erase(it);
  return d;
}

bool Decided(const ChildDownload& d) {
  return d.phase != WebViewDownloadPhase::kRequested &&
         d.phase != WebViewDownloadPhase::kChoosing;
}

int CanResume(const ChildDownload& d) {
  BOOL can = FALSE;
  if (!d.operation || FAILED(d.operation->get_CanResume(&can)))
    return -1;
  return can ? 1 : 0;
}

// The DOWNLOAD event's fields for `state` (receivedBytes from the operation
// once the download is decided).
laufey_common::WebViewDownloadFields DownloadFields(const ChildDownload& d,
                                                    const char* state) {
  laufey_common::WebViewDownloadFields f;
  f.id = d.id;
  f.state = state;
  f.url = d.url;
  f.filename = d.filename;
  f.mime_type = d.mime_type;
  f.total_bytes = d.total_bytes;
  f.path = d.path;
  INT64 received = 0;
  if (Decided(d) && d.operation &&
      SUCCEEDED(d.operation->get_BytesReceived(&received)))
    f.received_bytes = received;
  if (d.operation && f.total_bytes < 0) {
    INT64 total = 0;
    if (SUCCEEDED(d.operation->get_TotalBytesToReceive(&total)) && total > 0)
      f.total_bytes = total;
  }
  return f;
}

void EmitDownload(uint32_t view_id,
                  const laufey_common::WebViewDownloadFields& f) {
  Emit(view_id, LAUFEY_WEBVIEW_EVENT_DOWNLOAD,
       laufey_common::WebViewDownloadJson(f));
}

void Unsubscribe(ChildDownload* d) {
  if (d->subscribed && d->operation) {
    d->operation->remove_BytesReceivedChanged(d->bytes_token);
    d->operation->remove_StateChanged(d->state_token);
  }
  d->subscribed = false;
}

// Ends a download that is not done, without an event: refuses the held
// DownloadStarting (nothing was written), or cancels the operation (WebView2
// removes its partial file).
void AbortDownload(ChildDownload* d) {
  Unsubscribe(d);
  if (d->deferral) {
    if (d->args)
      d->args->put_Cancel(TRUE);
    d->deferral->Complete();
    d->deferral.Reset();
    d->args.Reset();
  } else if (d->operation) {
    d->operation->Cancel();
  }
  d->phase = WebViewDownloadPhase::kDone;
}

// Cancels a download of `v` and sends its "cancelled" (its last event).
void CancelDownload(ChildView* v, uint32_t download_id) {
  uint32_t view_id = v->id;
  std::unique_ptr<ChildDownload> d = TakeDownload(v, download_id);
  if (!d)
    return;
  laufey_common::WebViewDownloadFields f =
      DownloadFields(*d, laufey_common::kWebViewDownloadCancelled);
  AbortDownload(d.get());
  EmitDownload(view_id, f);
}

// COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON to the "interrupted" reasons.
const char* InterruptReason(COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON reason) {
  switch (reason) {
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_FAILED:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_ACCESS_DENIED:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_NO_SPACE:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_NAME_TOO_LONG:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_TOO_LARGE:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_MALICIOUS:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_TRANSIENT_ERROR:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_BLOCKED_BY_POLICY:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_SECURITY_CHECK_FAILED:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_TOO_SHORT:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_HASH_MISMATCH:
      return laufey_common::kWebViewDownloadReasonFile;
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NETWORK_FAILED:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NETWORK_TIMEOUT:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NETWORK_DISCONNECTED:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NETWORK_SERVER_DOWN:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NETWORK_INVALID_REQUEST:
      return laufey_common::kWebViewDownloadReasonNetwork;
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_FAILED:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_NO_RANGE:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_BAD_CONTENT:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_UNAUTHORIZED:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_CERTIFICATE_PROBLEM:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_FORBIDDEN:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_UNEXPECTED_RESPONSE:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_CONTENT_LENGTH_MISMATCH:
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_SERVER_CROSS_ORIGIN_REDIRECT:
      return laufey_common::kWebViewDownloadReasonServer;
    case COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_DOWNLOAD_PROCESS_CRASHED:
      return laufey_common::kWebViewDownloadReasonCrash;
    default:
      return laufey_common::kWebViewDownloadReasonFailed;
  }
}

// The size of the file at `path`, or -1.
int64_t FileSize(const std::string& path) {
  WIN32_FILE_ATTRIBUTE_DATA data = {};
  std::wstring wpath = Wide(path);
  if (path.empty() ||
      !GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &data))
    return -1;
  ULARGE_INTEGER size;
  size.LowPart = data.nFileSizeLow;
  size.HighPart = data.nFileSizeHigh;
  return static_cast<int64_t>(size.QuadPart);
}

void ArmDownloadPoll(ChildDownload* d, int64_t now_ms);

void OnDownloadBytes(uint32_t view_id, uint32_t download_id) {
  ChildView* v = Find(view_id);
  ChildDownload* d = v ? FindDownload(v, download_id) : nullptr;
  if (!d || d->phase != WebViewDownloadPhase::kProgressing)
    return;
  int64_t now = NowMs();
  // A sign of life: the poll's grace starts again.
  ArmDownloadPoll(d, now);
  if (!d->throttle.Ready(now))
    return;
  laufey_common::WebViewDownloadFields f =
      DownloadFields(*d, laufey_common::kWebViewDownloadProgressing);
  f.can_resume = CanResume(*d);
  EmitDownload(view_id, f);
}

void OnDownloadState(uint32_t view_id, uint32_t download_id) {
  ChildView* v = Find(view_id);
  ChildDownload* d = v ? FindDownload(v, download_id) : nullptr;
  if (!d || !d->operation)
    return;
  COREWEBVIEW2_DOWNLOAD_STATE state = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
  if (FAILED(d->operation->get_State(&state)))
    return;
  if (state == COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS) {
    d->resume_in_flight = false;
    // A resume laufey did not ask for (the phase moved with RESUME), after
    // an interruption or a pause; never while a PAUSE is still on its way
    // (this is then the state change of an earlier resume).
    if (d->phase == WebViewDownloadPhase::kInterrupted ||
        (d->phase == WebViewDownloadPhase::kPaused && !d->pause_in_flight))
      d->phase = WebViewDownloadPhase::kProgressing;
    return;
  }
  if (state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED) {
    std::unique_ptr<ChildDownload> owned = TakeDownload(v, download_id);
    Unsubscribe(owned.get());
    LPWSTR raw = nullptr;
    if (SUCCEEDED(owned->operation->get_ResultFilePath(&raw)) && raw && *raw)
      owned->path = Utf8(raw);
    if (raw)
      CoTaskMemFree(raw);
    owned->deferral.Reset();
    owned->args.Reset();
    laufey_common::WebViewDownloadFields f =
        DownloadFields(*owned, laufey_common::kWebViewDownloadCompleted);
    int64_t size = FileSize(owned->path);
    if (size >= 0)
      f.received_bytes = size;
    owned->phase = WebViewDownloadPhase::kDone;
    EmitDownload(view_id, f);
    return;
  }
  // INTERRUPTED.
  COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON reason =
      COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NONE;
  d->operation->get_InterruptReason(&reason);
  if (reason == COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_USER_PAUSED) {
    // WebView2's pause. PAUSE already reported it; a pause laufey did not
    // ask for is reported now. A RESUME that came before the pause took
    // effect (its Resume() would have done nothing) is applied now; a
    // Resume() on its way makes this the old pause's state.
    if (d->resume_in_flight && !d->pause_in_flight)
      return;
    d->pause_in_flight = false;
    if (d->resume_pending) {
      d->resume_pending = false;
      if (SUCCEEDED(d->operation->Resume())) {
        d->resume_in_flight = true;
        d->phase = WebViewDownloadPhase::kProgressing;
        return;
      }
      // It stays paused: report it.
      d->phase = WebViewDownloadPhase::kProgressing;
    }
    if (d->phase == WebViewDownloadPhase::kProgressing) {
      d->phase = WebViewDownloadPhase::kPaused;
      laufey_common::WebViewDownloadFields f =
          DownloadFields(*d, laufey_common::kWebViewDownloadProgressing);
      f.paused = true;
      f.can_resume = CanResume(*d);
      EmitDownload(view_id, f);
    }
    return;
  }
  if (reason == COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_USER_CANCELED) {
    CancelDownload(v, download_id);
    return;
  }
  // Reported already ("interrupted" with "canResume": true) and not resumed
  // since: the same interruption seen again (by the poll, then by its
  // StateChanged), never sent twice.
  if (d->phase == WebViewDownloadPhase::kInterrupted)
    return;
  int can_resume = Decided(*d) ? CanResume(*d) : 0;
  laufey_common::WebViewDownloadFields f =
      DownloadFields(*d, laufey_common::kWebViewDownloadInterrupted);
  f.reason = InterruptReason(reason);
  f.can_resume = can_resume > 0 ? 1 : 0;
  if (can_resume > 0) {
    d->phase = WebViewDownloadPhase::kInterrupted;
    EmitDownload(view_id, f);
    return;
  }
  std::unique_ptr<ChildDownload> owned = TakeDownload(v, download_id);
  // A download interrupted while it waited still holds its event.
  AbortDownload(owned.get());
  EmitDownload(view_id, f);
}

void Subscribe(uint32_t view_id, ChildDownload* d) {
  if (!d->operation || d->subscribed)
    return;
  uint32_t download_id = d->id;
  HRESULT bytes = d->operation->add_BytesReceivedChanged(
      Callback<ICoreWebView2BytesReceivedChangedEventHandler>(
          [view_id, download_id](ICoreWebView2DownloadOperation*,
                                 IUnknown*) -> HRESULT {
            OnDownloadBytes(view_id, download_id);
            return S_OK;
          })
          .Get(),
      &d->bytes_token);
  HRESULT state = d->operation->add_StateChanged(
      Callback<ICoreWebView2StateChangedEventHandler>(
          [view_id, download_id](ICoreWebView2DownloadOperation*,
                                 IUnknown*) -> HRESULT {
            OnDownloadState(view_id, download_id);
            return S_OK;
          })
          .Get(),
      &d->state_token);
  d->subscribed = SUCCEEDED(bytes) && SUCCEEDED(state);
}

// WebView2 has been seen to raise a download's StateChanged 20+ s late, or
// not at all, on a loaded machine (the completion the app waits on never
// came). So while a decided download may still end, the UI thread reads its
// state every kWebViewDownloadPollIntervalMs (one thread timer for every
// view) and hands a completion, or an interruption StateChanged has not
// reported, to OnDownloadState: its event goes once whichever comes first.
// Each download's poll ends kWebViewDownloadPollGraceMs after its last sign
// of life; the timer stops when no download polls. UI thread only.
UINT_PTR g_download_poll_timer = 0;

void CALLBACK OnDownloadPoll(HWND /*hwnd*/, UINT /*msg*/, UINT_PTR /*timer*/,
                             DWORD /*time*/) {
  int64_t now = NowMs();
  std::vector<std::pair<uint32_t, uint32_t>> due;
  for (auto& kv : Views()) {
    for (auto& dk : kv.second->downloads) {
      if (dk.second->poll.Due(now))
        due.emplace_back(kv.first, dk.first);
    }
  }
  if (due.empty()) {
    if (g_download_poll_timer)
      KillTimer(nullptr, g_download_poll_timer);
    g_download_poll_timer = 0;
    return;
  }
  for (const auto& [view_id, download_id] : due) {
    ChildView* v = Find(view_id);
    ChildDownload* d = v ? FindDownload(v, download_id) : nullptr;
    if (!d || !d->operation)
      continue;  // ended by an earlier one's event handler
    COREWEBVIEW2_DOWNLOAD_STATE state = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
    if (FAILED(d->operation->get_State(&state)))
      continue;
    COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON reason =
        COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NONE;
    laufey_common::WebViewEngineDownloadState read =
        laufey_common::WebViewEngineDownloadState::kInProgress;
    if (state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED) {
      read = laufey_common::WebViewEngineDownloadState::kCompleted;
    } else if (state == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED) {
      read = laufey_common::WebViewEngineDownloadState::kInterrupted;
      d->operation->get_InterruptReason(&reason);
    }
    if (!laufey_common::WebViewDownloadPollReports(
            d->phase, read,
            reason == COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_USER_PAUSED,
            d->pause_in_flight))
      continue;
    fprintf(stderr,
            "laufey: web view %u: download %u %s with no StateChanged from "
            "WebView2 yet; reported from its state poll\n",
            view_id, download_id,
            read == laufey_common::WebViewEngineDownloadState::kCompleted
                ? "completed"
                : "was interrupted");
    OnDownloadState(view_id, download_id);
  }
}

// Arms (or extends) `d`'s poll and starts the timer if it is not running.
void ArmDownloadPoll(ChildDownload* d, int64_t now_ms) {
  d->poll.Touch(now_ms);
  if (!g_download_poll_timer)
    g_download_poll_timer =
        SetTimer(nullptr, 0, laufey_common::kWebViewDownloadPollIntervalMs,
                 &OnDownloadPoll);
}

// A DownloadStarting of a view under "downloads": "app": held open with its
// deferral, and DOWNLOAD "requested".
void OnAppDownloadStarting(ChildView* v,
                           ICoreWebView2DownloadStartingEventArgs* args) {
  // WebView2's own download UI never shows.
  args->put_Handled(TRUE);
  size_t waiting = 0;
  for (const auto& kv : v->downloads) {
    if (!Decided(*kv.second))
      ++waiting;
  }
  if (waiting >= static_cast<size_t>(LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS)) {
    fprintf(stderr,
            "laufey: web view %u: %d downloads already wait for an answer; "
            "a new one is cancelled\n",
            v->id, LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS);
    args->put_Cancel(TRUE);
    return;
  }
  ComPtr<ICoreWebView2Deferral> deferral;
  if (FAILED(args->GetDeferral(&deferral)) || !deferral) {
    args->put_Cancel(TRUE);
    return;
  }
  auto d = std::make_unique<ChildDownload>();
  d->id = laufey_common::NextWebViewDownloadId();
  d->args = args;
  d->deferral = deferral;
  args->get_DownloadOperation(&d->operation);
  if (d->operation) {
    LPWSTR raw = nullptr;
    if (SUCCEEDED(d->operation->get_Uri(&raw)) && raw)
      d->url = Utf8(raw);
    if (raw)
      CoTaskMemFree(raw);
    raw = nullptr;
    if (SUCCEEDED(d->operation->get_MimeType(&raw)) && raw)
      d->mime_type = Utf8(raw);
    if (raw)
      CoTaskMemFree(raw);
    INT64 total = 0;
    if (SUCCEEDED(d->operation->get_TotalBytesToReceive(&total)) && total > 0)
      d->total_bytes = total;
  }
  // ResultFilePath is pre-filled with the suggested name in the default
  // download folder; only the name is the suggestion.
  LPWSTR suggested = nullptr;
  if (SUCCEEDED(args->get_ResultFilePath(&suggested)) && suggested)
    d->filename =
        laufey_common::SanitizeDownloadFileName(FileNameOf(suggested));
  if (suggested)
    CoTaskMemFree(suggested);
  uint32_t view_id = v->id;
  uint32_t download_id = d->id;
  // Before the answer too: an engine-side end while it waits is reported.
  Subscribe(view_id, d.get());
  laufey_common::WebViewDownloadFields f =
      DownloadFields(*d, laufey_common::kWebViewDownloadRequested);
  v->downloads[download_id] = std::move(d);
  EmitDownload(view_id, f);
}

// SAVE (or the save dialog's answer): the held event writes to `path`.
// Sends the first "progressing" (with the path).
int32_t ApplySave(ChildView* v, ChildDownload* d, const std::string& path) {
  if (!d->args || !d->deferral)
    return LAUFEY_WEBVIEW_FAILED;
  std::wstring wpath = Wide(path);
  // An existing file there is replaced (the app, or the save dialog, asked):
  // removed first, so WebView2 never saves beside it under another name and
  // nothing of it stays should the download not complete.
  if (!DeleteFileW(wpath.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
    return LAUFEY_WEBVIEW_FAILED;
  if (FAILED(d->args->put_ResultFilePath(wpath.c_str())))
    return LAUFEY_WEBVIEW_FAILED;
  d->path = path;
  d->phase = WebViewDownloadPhase::kProgressing;
  ComPtr<ICoreWebView2Deferral> deferral = std::move(d->deferral);
  d->args.Reset();
  uint32_t view_id = v->id;
  int64_t now = NowMs();
  d->throttle.Ready(now);
  // Its end is read from the operation too, should StateChanged not come.
  ArmDownloadPoll(d, now);
  laufey_common::WebViewDownloadFields f =
      DownloadFields(*d, laufey_common::kWebViewDownloadProgressing);
  f.can_resume = CanResume(*d);
  deferral->Complete();
  EmitDownload(view_id, f);
  return LAUFEY_WEBVIEW_OK;
}

// SAVE_AS: the save dialog answered (UI thread); empty: dismissed.
void OnSaveAsChosen(uint32_t view_id, uint32_t download_id,
                    const std::string& chosen) {
  ChildView* v = Find(view_id);
  ChildDownload* d = v ? FindDownload(v, download_id) : nullptr;
  if (!d || d->phase != WebViewDownloadPhase::kChoosing)
    return;  // cancelled meanwhile, or the view closed
  if (chosen.empty()) {
    CancelDownload(v, download_id);
    return;
  }
  if (ApplySave(v, d, chosen) != LAUFEY_WEBVIEW_OK) {
    if (ChildView* still = Find(view_id))
      CancelDownload(still, download_id);
  }
}

void CancelPermissions(ChildView* v);

// Ends every download and permission request of a closing view, each with
// its "cancelled" (before CLOSED).
void EndDownloadsAndPermissions(ChildView* v) {
  uint32_t view_id = v->id;
  std::map<uint32_t, std::unique_ptr<ChildDownload>> downloads;
  downloads.swap(v->downloads);
  for (auto& kv : downloads) {
    laufey_common::WebViewDownloadFields f =
        DownloadFields(*kv.second, laufey_common::kWebViewDownloadCancelled);
    AbortDownload(kv.second.get());
    EmitDownload(view_id, f);
  }
  CancelPermissions(v);
}

// --- Permission requests the app answers (API 59) ----------------------------

// The PERMISSION_REQUEST name of a WebView2 permission kind, or nullptr (one
// laufey can't name: refused without an event).
const char* PermissionName(COREWEBVIEW2_PERMISSION_KIND kind) {
  switch (kind) {
    case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE:
      return laufey_common::kWebViewPermissionMicrophone;
    case COREWEBVIEW2_PERMISSION_KIND_CAMERA:
      return laufey_common::kWebViewPermissionCamera;
    case COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION:
      return laufey_common::kWebViewPermissionGeolocation;
    case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS:
      return laufey_common::kWebViewPermissionNotifications;
    case COREWEBVIEW2_PERMISSION_KIND_OTHER_SENSORS:
      return laufey_common::kWebViewPermissionSensors;
    case COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ:
      return laufey_common::kWebViewPermissionClipboardRead;
    case COREWEBVIEW2_PERMISSION_KIND_MULTIPLE_AUTOMATIC_DOWNLOADS:
      return laufey_common::kWebViewPermissionMultipleDownloads;
    case COREWEBVIEW2_PERMISSION_KIND_FILE_READ_WRITE:
      return laufey_common::kWebViewPermissionFileSystem;
    case COREWEBVIEW2_PERMISSION_KIND_AUTOPLAY:
      return laufey_common::kWebViewPermissionAutoplay;
    case COREWEBVIEW2_PERMISSION_KIND_LOCAL_FONTS:
      return laufey_common::kWebViewPermissionLocalFonts;
    case COREWEBVIEW2_PERMISSION_KIND_MIDI_SYSTEM_EXCLUSIVE_MESSAGES:
      return laufey_common::kWebViewPermissionMidi;
    case COREWEBVIEW2_PERMISSION_KIND_WINDOW_MANAGEMENT:
      return laufey_common::kWebViewPermissionWindowManagement;
    default:
      return nullptr;
  }
}

// Sets the answer, never saved in the partition's profile where the runtime
// lets that be said (ICoreWebView2PermissionRequestedEventArgs3).
void SetPermissionState(ICoreWebView2PermissionRequestedEventArgs* args,
                        bool allow) {
  ComPtr<ICoreWebView2PermissionRequestedEventArgs3> args3;
  if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args3))) && args3)
    args3->put_SavesInProfile(FALSE);
  args->put_State(allow ? COREWEBVIEW2_PERMISSION_STATE_ALLOW
                        : COREWEBVIEW2_PERMISSION_STATE_DENY);
}

void ResolvePermission(ChildPermission* p, bool allow) {
  if (p->args)
    SetPermissionState(p->args.Get(), allow);
  if (p->deferral)
    p->deferral->Complete();
  p->deferral.Reset();
  p->args.Reset();
}

// Refuses every request `v` still waits on, each with its "cancelled".
void CancelPermissions(ChildView* v) {
  uint32_t view_id = v->id;
  std::map<uint32_t, ChildPermission> pending;
  pending.swap(v->permissions);
  for (auto& kv : pending) {
    ResolvePermission(&kv.second, false);
    Emit(view_id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
         laufey_common::WebViewPermissionCancelledJson(kv.first));
  }
}

// A PermissionRequested of a view under "permissions": "app": held open with
// its deferral, and PERMISSION_REQUEST "requested". `frame_is_main`: 1 the
// main frame, 0 a subframe, -1 not known.
void OnAppPermissionRequested(uint32_t id,
                              ICoreWebView2PermissionRequestedEventArgs* args,
                              int frame_is_main) {
  ChildView* v = Find(id);
  COREWEBVIEW2_PERMISSION_KIND kind =
      COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
  args->get_PermissionKind(&kind);
  const char* name = PermissionName(kind);
  ComPtr<ICoreWebView2Deferral> deferral;
  if (!v || !name ||
      v->permissions.size() >=
          static_cast<size_t>(LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS) ||
      FAILED(args->GetDeferral(&deferral)) || !deferral) {
    SetPermissionState(args, false);
    return;
  }
  LPWSTR raw = nullptr;
  std::string url;
  if (SUCCEEDED(args->get_Uri(&raw)) && raw)
    url = Utf8(raw);
  if (raw)
    CoTaskMemFree(raw);
  laufey_common::WebViewPermissionFields f;
  f.id = laufey_common::NextWebViewPermissionId();
  f.origin = laufey_common::WebViewOriginOf(url);
  f.permissions.push_back(name);
  f.frame_is_main = frame_is_main;
  if (frame_is_main >= 0)
    f.frame_origin = f.origin;
  ChildPermission p;
  p.args = args;
  p.deferral = deferral;
  v->permissions[f.id] = std::move(p);
  Emit(id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
       laufey_common::WebViewPermissionRequestJson(f));
}

// Under "permissions": "app": each subframe's PermissionRequested is handled
// on its ICoreWebView2Frame (raised there before the CoreWebView2, for the
// frame and its descendants), reported as a subframe's.
void AttributeFrames(ChildView* view, ICoreWebView2_4* webview4) {
  uint32_t id = view->id;
  EventRegistrationToken token = {};
  if (FAILED(webview4->add_FrameCreated(
          Callback<ICoreWebView2FrameCreatedEventHandler>(
              [id](ICoreWebView2*,
                   ICoreWebView2FrameCreatedEventArgs* args) -> HRESULT {
                ComPtr<ICoreWebView2Frame> frame;
                ComPtr<ICoreWebView2Frame3> frame3;
                EventRegistrationToken frame_token = {};
                bool ok =
                    SUCCEEDED(args->get_Frame(&frame)) && frame &&
                    SUCCEEDED(frame.As(&frame3)) && frame3 &&
                    SUCCEEDED(frame3->add_PermissionRequested(
                        Callback<
                            ICoreWebView2FramePermissionRequestedEventHandler>(
                            [id](ICoreWebView2Frame*,
                                 ICoreWebView2PermissionRequestedEventArgs2*
                                     request) -> HRESULT {
                              // Not raised again on the CoreWebView2.
                              request->put_Handled(TRUE);
                              OnAppPermissionRequested(id, request, 0);
                              return S_OK;
                            })
                            .Get(),
                        &frame_token));
                // A frame without the handler: its requests reach the
                // CoreWebView2's, which then can't tell the frames apart.
                if (!ok) {
                  if (ChildView* v = Find(id))
                    v->frames_attributed = false;
                }
                return S_OK;
              })
              .Get(),
          &token)))
    return;
  view->frames_attributed = true;
}

// --- Content blocking (API 66) ----------------------------------------------

// The "resource-type" bits a WebView2 request context satisfies.
uint32_t ContentTypesOf(COREWEBVIEW2_WEB_RESOURCE_CONTEXT context) {
  using namespace laufey_common;
  switch (context) {
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT:
      return kContentDocument;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_STYLESHEET:
      return kContentStyleSheet;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE:
      return kContentImage;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_MEDIA:
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_TEXT_TRACK:
      return kContentMedia;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_FONT:
      return kContentFont;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_SCRIPT:
      return kContentScript;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_XML_HTTP_REQUEST:
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_FETCH:
      return kContentRaw | kContentFetch;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_EVENT_SOURCE:
      return kContentRaw;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_WEBSOCKET:
      return kContentRaw | kContentWebSocket;
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_PING:
    case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_CSP_VIOLATION_REPORT:
      return kContentPing;
    default:
      return kContentOther;
  }
}

// The view's WebResourceRequested filter is on while it has rule lists.
void ApplyContentRulesTo(ChildView* v) {
  if (!v->webview)
    return;  // Configure applies them once it exists
  bool want =
      laufey_common::ContentRules::Instance().AnyFor(v->id) || EffectiveGpc(*v);
  if (want == v->content_filter)
    return;
  ComPtr<ICoreWebView2_22> w22;
  bool kinds = SUCCEEDED(v->webview.As(&w22)) && w22;
  if (want) {
    HRESULT hr = kinds
                     ? w22->AddWebResourceRequestedFilterWithRequestSourceKinds(
                           L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                           COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL)
                     : v->webview->AddWebResourceRequestedFilter(
                           L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    if (SUCCEEDED(hr)) {
      v->content_filter = true;
      v->content_filter_kinds = kinds;
    }
  } else {
    if (v->content_filter_kinds && kinds)
      w22->RemoveWebResourceRequestedFilterWithRequestSourceKinds(
          L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
          COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL);
    else
      v->webview->RemoveWebResourceRequestedFilter(
          L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    v->content_filter = false;
  }
}

// A subresource (or a frame's document): "block" answers a 403 of laufey's
// own, "make-https" rewrites the URI. UI thread.
void OnContentRequest(ChildView* v,
                      ICoreWebView2WebResourceRequestedEventArgs* args) {
  ComPtr<ICoreWebView2WebResourceRequest> request;
  if (FAILED(args->get_Request(&request)) || !request)
    return;
  LPWSTR raw = nullptr;
  std::string url;
  if (SUCCEEDED(request->get_Uri(&raw)) && raw)
    url = Utf8(raw);
  if (raw)
    CoTaskMemFree(raw);
  COREWEBVIEW2_WEB_RESOURCE_CONTEXT context =
      COREWEBVIEW2_WEB_RESOURCE_CONTEXT_OTHER;
  args->get_ResourceContext(&context);
  // The main frame's document was decided in NavigationStarting.
  if (context == COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT &&
      url == v->navigating_url)
    return;
  laufey_common::ContentRequest r;
  r.url = url;
  r.top_url = CurrentUrl(v);
  r.resource_types = ContentTypesOf(context);
  laufey_common::ContentVerdict verdict =
      laufey_common::ContentRules::Instance().EvaluateForView(v->id, r, false);
  if (verdict.block) {
    ComPtr<ICoreWebView2WebResourceResponse> response;
    if (v->env &&
        SUCCEEDED(v->env->CreateWebResourceResponse(
            nullptr, 403, L"Blocked by a content rule",
            L"Content-Type: text/plain", &response)) &&
        response && SUCCEEDED(args->put_Response(response.Get())))
      laufey_common::ContentRules::Instance().NoteBlocked(v->id);
    return;
  }
  if (verdict.make_https) {
    std::string secure = laufey_common::ContentMakeHttpsUrl(url);
    if (!secure.empty()) {
      std::wstring wide = Wide(secure);
      request->put_Uri(wide.c_str());
    }
  }
}

// The view's settings and event handlers, before its first navigation.
void Configure(ChildView* view) {
  uint32_t id = view->id;
  ICoreWebView2* webview = view->webview.Get();

  ComPtr<ICoreWebView2Settings> settings;
  if (SUCCEEDED(webview->get_Settings(&settings)) && settings) {
    settings->put_IsWebMessageEnabled(FALSE);
    settings->put_AreHostObjectsAllowed(FALSE);
    // DevTools follow per-view inspectability or LAUFEY_INSPECTABLE.
    settings->put_AreDevToolsEnabled(view->inspectable ? TRUE : FALSE);
    ComPtr<ICoreWebView2Settings2> settings2;
    if (!view->options.user_agent.empty() &&
        SUCCEEDED(settings.As(&settings2)) && settings2) {
      std::wstring ua = Wide(view->options.user_agent);
      settings2->put_UserAgent(ua.c_str());
    }
  }

  // WebAuthn through the app's provider (API 63; webauthn_bridge_win.h).
  // Web messages stay off until its script is installed.
  laufey_webauthn_win::Attach(webview, GetAncestor(view->host, GA_ROOT),
                              view->window_id, id, true);

  webview->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            LPWSTR raw = nullptr;
            std::string url;
            if (SUCCEEDED(args->get_Uri(&raw)) && raw)
              url = Utf8(raw);
            if (raw)
              CoTaskMemFree(raw);
            ChildView* v = Find(id);
            // file:, data:, javascript:, the app's schemes, mailto: ...
            if (!v || !laufey_common::IsAllowedWebViewNavigationWithFileRoot(
                          url, v->allowed_file_root)) {
              args->put_Cancel(TRUE);
              return S_OK;
            }
            UINT64 navigation = 0;
            args->get_NavigationId(&navigation);
            BOOL redirected = FALSE;
            args->get_IsRedirected(&redirected);
            // Content blocking (API 66): the main frame's document.
            laufey_common::ContentRules& rules =
                laufey_common::ContentRules::Instance();
            if (!redirected)
              rules.ResetBlocked(id);
            v->navigating_url = url;
            if (v->content_filter) {
              laufey_common::ContentRequest doc;
              doc.url = url;
              doc.top_url = url;
              doc.resource_types = laufey_common::kContentDocument;
              laufey_common::ContentVerdict verdict =
                  rules.EvaluateForView(id, doc, false);
              std::string secure = verdict.make_https
                                       ? laufey_common::ContentMakeHttpsUrl(url)
                                       : std::string();
              if (verdict.block) {
                args->put_Cancel(TRUE);
                rules.NoteBlocked(id);
                v->navigation = navigation;
                SetLoad(v, "failed", url, "blocked",
                        "a content rule blocked the page");
                return S_OK;
              }
              if (!secure.empty() && v->webview) {
                args->put_Cancel(TRUE);
                std::wstring wide = Wide(secure);
                v->webview->Navigate(wide.c_str());
                return S_OK;
              }
            }
            v->navigation = navigation;
            if (!redirected) {
              v->download_started = false;
              v->cert_bypassed = false;
              v->last_cert_errors.clear();
              v->last_cert_chain_b64.clear();
              SetLoad(v, "loading", url);
              // The page goes away: its requests still waiting are refused.
              if (ChildView* still = Find(id)) {
                CancelPermissions(still);
                CancelPendingCertErrorsOfView(id);
              }
            }
            return S_OK;
          })
          .Get(),
      nullptr);

  // Content blocking (API 66) & GPC Sec-GPC: 1 header (API 69).
  webview->add_WebResourceRequested(
      Callback<ICoreWebView2WebResourceRequestedEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
            ChildView* v = Find(id);
            if (!v || !args)
              return S_OK;
            if (EffectiveGpc(*v)) {
              ComPtr<ICoreWebView2WebResourceRequest> req;
              ComPtr<ICoreWebView2HttpRequestHeaders> headers;
              if (SUCCEEDED(args->get_Request(&req)) && req &&
                  SUCCEEDED(req->get_Headers(&headers)) && headers) {
                headers->SetHeader(L"Sec-GPC", L"1");
              }
            }
            if (laufey_common::ContentRules::Instance().AnyFor(v->id))
              OnContentRequest(v, args);
            return S_OK;
          })
          .Get(),
      nullptr);
  ApplyPrivacyToView(view);
  ApplyContentRulesTo(view);

  // API 69: interceptable server certificate error events (ICoreWebView2_14).
  ComPtr<ICoreWebView2_14> webview14;
  if (SUCCEEDED(view->webview.As(&webview14)) && webview14) {
    webview14->add_ServerCertificateErrorDetected(
        Callback<ICoreWebView2ServerCertificateErrorDetectedEventHandler>(
            [id](ICoreWebView2*,
                 ICoreWebView2ServerCertificateErrorDetectedEventArgs* args)
                -> HRESULT {
              ChildView* v = Find(id);
              if (!v || !args ||
                  CountPendingCertErrorsForView(id) >=
                      LAUFEY_WEBVIEW_MAX_PENDING_CERT_ERRORS) {
                if (args)
                  args->put_Action(
                      COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL);
                return S_OK;
              }
              ComPtr<ICoreWebView2Deferral> deferral;
              if (FAILED(args->GetDeferral(&deferral)) || !deferral) {
                args->put_Action(
                    COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL);
                return S_OK;
              }
              LPWSTR uri_raw = nullptr;
              std::string url;
              if (SUCCEEDED(args->get_RequestUri(&uri_raw)) && uri_raw) {
                url = Utf8(uri_raw);
                CoTaskMemFree(uri_raw);
              }
              COREWEBVIEW2_WEB_ERROR_STATUS status =
                  COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID;
              args->get_ErrorStatus(&status);
              ComPtr<ICoreWebView2Certificate> cert;
              args->get_ServerCertificate(&cert);
              std::vector<std::string> chain =
                  ExtractWinCertChainB64(cert.Get());
              std::vector<std::string> errors = ClassifyWinTlsStatus(status);
              std::string host = HostFromUrlWin(url);
              uint64_t req_id = NextCertErrorId();
              PendingCertError p;
              p.id = req_id;
              p.view_id = id;
              p.args = args;
              p.deferral = deferral;
              PendingCertErrors()[req_id] = std::move(p);
              v->last_cert_errors = errors;
              v->last_cert_chain_b64 = chain;
              Emit(id, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
                   laufey_common::WebViewCertErrorJson(
                       req_id, "requested", url, host, true, errors, chain));
              return S_OK;
            })
            .Get(),
        nullptr);
  }

  // API 71 Wave 2: audio playing / muted state events (ICoreWebView2_8).
  ComPtr<ICoreWebView2_8> webview8;
  if (SUCCEEDED(view->webview.As(&webview8)) && webview8) {
    webview8->add_IsDocumentPlayingAudioChanged(
        Callback<ICoreWebView2IsDocumentPlayingAudioChangedEventHandler>(
            [id](ICoreWebView2*, IUnknown*) -> HRESULT {
              if (ChildView* v = Find(id))
                EmitWinMediaState(v);
              return S_OK;
            })
            .Get(),
        nullptr);
    webview8->add_IsMutedChanged(
        Callback<ICoreWebView2IsMutedChangedEventHandler>([id](ICoreWebView2*,
                                                               IUnknown*)
                                                              -> HRESULT {
          if (ChildView* v = Find(id))
            EmitWinMediaState(v);
          return S_OK;
        }).Get(),
        nullptr);
  }

  webview->add_ContentLoading(
      Callback<ICoreWebView2ContentLoadingEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2ContentLoadingEventArgs* args) -> HRESULT {
            ChildView* v = Find(id);
            if (!v)
              return S_OK;
            BOOL error_page = FALSE;
            args->get_IsErrorPage(&error_page);
            UINT64 navigation = 0;
            args->get_NavigationId(&navigation);
            // The error page of a failed load is not the page's document.
            if (error_page || navigation != v->navigation)
              return S_OK;
            // Content blocking (API 66): css-display-none for the document.
            if (v->content_filter && v->webview) {
              std::string doc_url = CurrentUrl(v);
              laufey_common::ContentRequest doc;
              doc.url = doc_url;
              doc.top_url = doc_url;
              doc.resource_types = laufey_common::kContentDocument;
              std::string script = laufey_common::ContentStyleScript(
                  laufey_common::ContentRules::Instance()
                      .EvaluateForView(id, doc, true)
                      .selectors);
              if (!script.empty()) {
                std::wstring wide = Wide(script);
                v->webview->ExecuteScript(wide.c_str(), nullptr);
              }
            }
            if (!v->responsive) {
              v->responsive = true;
              Emit(v->id, LAUFEY_WEBVIEW_EVENT_RESPONSIVE,
                   laufey_common::WebViewResponsiveJson(true));
            }
            std::string cur_url = CurrentUrl(v);
            SetLoad(v, "interactive", cur_url);
            if (cur_url.rfind("https://", 0) == 0 ||
                cur_url.rfind("HTTPS://", 0) == 0) {
              Emit(v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED,
                   laufey_common::WebViewSecurityInfoJson(
                       v->cert_bypassed ? "broken" : "secure", "", "",
                       v->cert_bypassed ? v->last_cert_errors
                                        : std::vector<std::string>{},
                       v->last_cert_chain_b64));
            } else if (cur_url.rfind("http://", 0) == 0 ||
                       cur_url.rfind("HTTP://", 0) == 0) {
              Emit(v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED,
                   laufey_common::WebViewSecurityInfoJson("insecure", "", "",
                                                          {}, {}));
            } else {
              Emit(v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED,
                   laufey_common::WebViewSecurityInfoJson("neutral", "", "", {},
                                                          {}));
            }
            MaybeSendUrl(v);
            return S_OK;
          })
          .Get(),
      nullptr);

  webview->add_NavigationCompleted(
      Callback<ICoreWebView2NavigationCompletedEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
            ChildView* v = Find(id);
            if (!v)
              return S_OK;
            UINT64 navigation = 0;
            args->get_NavigationId(&navigation);
            if (navigation != v->navigation)
              return S_OK;  // replaced by a later navigation
            BOOL success = FALSE;
            args->get_IsSuccess(&success);
            if (success) {
              SetLoad(v, "complete", CurrentUrl(v));
              MaybeSendUrl(v);
              return S_OK;
            }
            COREWEBVIEW2_WEB_ERROR_STATUS status =
                COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
            args->get_WebErrorStatus(&status);
            const char* code = LoadErrorCode(status);
            if (!code || v->download_started) {
              // Stopped, or a download: no "failed"; the view is not loading
              // it any more.
              v->load = "complete";
              return S_OK;
            }
            SetLoad(v, "failed", CurrentUrl(v), code, LoadErrorMessage(status));
            return S_OK;
          })
          .Get(),
      nullptr);

  webview->add_ContainsFullScreenElementChanged(
      Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>(
          [id](ICoreWebView2* sender, IUnknown*) -> HRESULT {
            ChildView* v = Find(id);
            if (!v || !sender)
              return S_OK;
            BOOL contains_fs = FALSE;
            if (FAILED(sender->get_ContainsFullScreenElement(&contains_fs)))
              return S_OK;
            HWND root = v->parent ? GetAncestor(v->parent, GA_ROOT) : nullptr;
            if (contains_fs) {
              if (!v->in_element_fullscreen) {
                v->in_element_fullscreen = true;
                v->parent_was_fullscreen =
                    laufey_common::WinIsFullscreen(v->window_id);
                if (root && !v->parent_was_fullscreen) {
                  laufey_common::WinSetWindowState(
                      root, v->window_id,
                      LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN);
                }
              }
              ApplyBounds(v);
            } else if (v->in_element_fullscreen) {
              v->in_element_fullscreen = false;
              bool restore_parent = !v->parent_was_fullscreen;
              v->parent_was_fullscreen = false;
              if (root && restore_parent) {
                laufey_common::WinSetWindowState(
                    root, v->window_id, LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN);
              }
              ApplyBounds(v);
            }
            return S_OK;
          })
          .Get(),
      &view->fullscreen_token);

  webview->add_DocumentTitleChanged(
      Callback<ICoreWebView2DocumentTitleChangedEventHandler>(
          [id](ICoreWebView2* sender, IUnknown*) -> HRESULT {
            ChildView* v = Find(id);
            if (!v)
              return S_OK;
            LPWSTR raw = nullptr;
            std::string title;
            if (SUCCEEDED(sender->get_DocumentTitle(&raw)) && raw)
              title = Utf8(raw);
            if (raw)
              CoTaskMemFree(raw);
            v->title = title;
            // A popup's window is titled after its page.
            if (v->options.popup_window)
              laufey_common::SetWebViewPopupWindowTitle(v->window_id, title);
            Emit(id, LAUFEY_WEBVIEW_EVENT_TITLE,
                 laufey_common::WebViewTitleJson(v->title));
            return S_OK;
          })
          .Get(),
      nullptr);

  webview->add_SourceChanged(
      Callback<ICoreWebView2SourceChangedEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
            if (ChildView* v = Find(id))
              MaybeSendUrl(v);
            return S_OK;
          })
          .Get(),
      nullptr);

  webview->add_HistoryChanged(Callback<ICoreWebView2HistoryChangedEventHandler>(
                                  [id](ICoreWebView2*, IUnknown*) -> HRESULT {
                                    if (ChildView* v = Find(id))
                                      MaybeSendUrl(v);
                                    return S_OK;
                                  })
                                  .Get(),
                              nullptr);

  // No second web view ever: Handled with no NewWindow makes the page's
  // window.open() return null, and the policy decides where the URL goes.
  webview->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            args->put_Handled(TRUE);
            ChildView* v = Find(id);
            if (!v)
              return S_OK;
            LPWSTR raw = nullptr;
            std::string url;
            if (SUCCEEDED(args->get_Uri(&raw)) && raw)
              url = Utf8(raw);
            if (raw)
              CoTaskMemFree(raw);
            bool popup = false;
            ComPtr<ICoreWebView2WindowFeatures> features;
            if (SUCCEEDED(args->get_WindowFeatures(&features)) && features) {
              BOOL has_position = FALSE, has_size = FALSE;
              features->get_HasPosition(&has_position);
              features->get_HasSize(&has_size);
              popup = has_position || has_size;
            }
            // A link opened with Ctrl / the middle button: NEW_WINDOW with
            // its tab disposition, whatever allowPopups says.
            BOOL user = FALSE;
            args->get_IsUserInitiated(&user);
            const char* disposition =
                user && !popup ? LinkClickDisposition(v) : nullptr;
            v->press_tick = 0;
            if (disposition) {
              if (laufey_common::IsAllowedWebViewNavigation(url))
                Emit(v->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
                     laufey_common::WebViewNewWindowJson(url, disposition));
              return S_OK;
            }
            // "window": a view of its own in a new window answers it (the
            // page keeps window.opener); only for a user action.
            if (v->options.popups == laufey_common::WebViewPopups::kWindow &&
                user && OpenPopupWindow(v, args, url, features.Get()))
              return S_OK;
            if (ChildView* still = Find(id))
              HandlePopup(still, url, popup);
            return S_OK;
          })
          .Get(),
      nullptr);

  // A popup's page called window.close(): the view closes with its window.
  if (view->options.popup_window) {
    webview->add_WindowCloseRequested(
        Callback<ICoreWebView2WindowCloseRequestedEventHandler>(
            [id](ICoreWebView2*, IUnknown*) -> HRESULT {
              laufey_child_webview_win::Close(id);
              return S_OK;
            })
            .Get(),
        nullptr);
  }

  ComPtr<ICoreWebView2_4> webview4;
  if (SUCCEEDED(view->webview.As(&webview4)) && webview4) {
    webview4->add_DownloadStarting(
        Callback<ICoreWebView2DownloadStartingEventHandler>(
            [id](ICoreWebView2*,
                 ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT {
              ChildView* v = Find(id);
              if (!v) {
                args->put_Cancel(TRUE);
                return S_OK;
              }
              v->download_started = true;
              switch (v->options.downloads) {
                case laufey_common::WebViewDownloads::kAsk:
                  // WebView2's own download handling and UI.
                  return S_OK;
                case laufey_common::WebViewDownloads::kBrowser: {
                  args->put_Cancel(TRUE);
                  ComPtr<ICoreWebView2DownloadOperation> download;
                  LPWSTR raw = nullptr;
                  if (SUCCEEDED(args->get_DownloadOperation(&download)) &&
                      download && SUCCEEDED(download->get_Uri(&raw)) && raw)
                    OpenInBrowser(Utf8(raw));
                  if (raw)
                    CoTaskMemFree(raw);
                  return S_OK;
                }
                case laufey_common::WebViewDownloads::kDeny:
                  args->put_Cancel(TRUE);
                  return S_OK;
                case laufey_common::WebViewDownloads::kApp:
                  OnAppDownloadStarting(v, args);
                  return S_OK;
              }
              args->put_Cancel(TRUE);
              return S_OK;
            })
            .Get(),
        nullptr);
  }

  // "ask": WebView2's own prompt (the default); "deny": refused without
  // one, and the refusal is not saved in the partition's profile; "app":
  // held for the app (OnAppPermissionRequested), the main frame's when every
  // subframe has its own handler (AttributeFrames).
  if (view->options.permissions == laufey_common::WebViewPermissions::kApp &&
      webview4)
    AttributeFrames(view, webview4.Get());
  webview->add_PermissionRequested(
      Callback<ICoreWebView2PermissionRequestedEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
            ChildView* v = Find(id);
            if (v && v->options.permissions ==
                         laufey_common::WebViewPermissions::kAsk)
              return S_OK;
            if (v && v->options.permissions ==
                         laufey_common::WebViewPermissions::kApp) {
              OnAppPermissionRequested(id, args, v->frames_attributed ? 1 : -1);
              return S_OK;
            }
            SetPermissionState(args, false);
            return S_OK;
          })
          .Get(),
      nullptr);

  // Screen capture raises no PermissionRequested (WebView2 shows its source
  // picker): under "deny" and "app" it is refused before the picker (the app
  // is never asked: no "screen" request on WebView2).
  ComPtr<ICoreWebView2_27> webview27;
  if (view->options.permissions != laufey_common::WebViewPermissions::kAsk &&
      SUCCEEDED(view->webview.As(&webview27)) && webview27) {
    webview27->add_ScreenCaptureStarting(
        Callback<ICoreWebView2ScreenCaptureStartingEventHandler>(
            [](ICoreWebView2*,
               ICoreWebView2ScreenCaptureStartingEventArgs* args) -> HRESULT {
              args->put_Cancel(TRUE);
              return S_OK;
            })
            .Get(),
        nullptr);
  }

  webview->add_ProcessFailed(
      Callback<ICoreWebView2ProcessFailedEventHandler>(
          [id](ICoreWebView2*,
               ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
            ChildView* v = Find(id);
            COREWEBVIEW2_PROCESS_FAILED_KIND kind =
                COREWEBVIEW2_PROCESS_FAILED_KIND_UNKNOWN_PROCESS_EXITED;
            if (!v || FAILED(args->get_ProcessFailedKind(&kind)))
              return S_OK;
            if (kind ==
                COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE) {
              if (v->responsive) {
                v->responsive = false;
                Emit(v->id, LAUFEY_WEBVIEW_EVENT_RESPONSIVE,
                     laufey_common::WebViewResponsiveJson(false));
              }
              return S_OK;
            }
            if (kind ==
                    COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED ||
                kind ==
                    COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
              const char* reason = "crash";
              bool has_exit = false;
              int32_t exit_code = 0;
              ComPtr<ICoreWebView2ProcessFailedEventArgs2> args2;
              if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2))) &&
                  args2) {
                COREWEBVIEW2_PROCESS_FAILED_REASON r =
                    COREWEBVIEW2_PROCESS_FAILED_REASON_UNEXPECTED;
                if (SUCCEEDED(args2->get_Reason(&r))) {
                  switch (r) {
                    case COREWEBVIEW2_PROCESS_FAILED_REASON_CRASHED:
                      reason = "crash";
                      break;
                    case COREWEBVIEW2_PROCESS_FAILED_REASON_OUT_OF_MEMORY:
                      reason = "memory";
                      break;
                    case COREWEBVIEW2_PROCESS_FAILED_REASON_TERMINATED:
                      reason = "killed";
                      break;
                    default:
                      reason = "unknown";
                      break;
                  }
                }
                int code = 0;
                if (SUCCEEDED(args2->get_ExitCode(&code))) {
                  has_exit = true;
                  exit_code = static_cast<int32_t>(code);
                }
              }
              CancelPendingCertErrorsOfView(v->id);
              Emit(v->id, LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED,
                   laufey_common::WebViewProcessTerminatedJson(reason, has_exit,
                                                               exit_code));
              SetLoad(
                  v, "failed", CurrentUrl(v), "failed",
                  kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED
                      ? "the page's renderer process ended"
                      : "the browser process ended");
            }
            return S_OK;
          })
          .Get(),
      nullptr);

  view->controller->add_AcceleratorKeyPressed(
      Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
          [id](ICoreWebView2Controller*,
               ICoreWebView2AcceleratorKeyPressedEventArgs* args) -> HRESULT {
            OnAcceleratorKey(id, args);
            return S_OK;
          })
          .Get(),
      nullptr);
  view->controller->add_GotFocus(
      Callback<ICoreWebView2FocusChangedEventHandler>(
          [id](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
            NoteFocus(id, true);
            return S_OK;
          })
          .Get(),
      nullptr);
  view->controller->add_LostFocus(
      Callback<ICoreWebView2FocusChangedEventHandler>(
          [id](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
            NoteFocus(id, false);
            return S_OK;
          })
          .Get(),
      nullptr);

  SubscribeConsole(view);
}

void StartFirstLoad(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || !v->webview || v->first_load)
    return;
  v->first_load = true;
  if (!v->pending_url.empty()) {
    std::wstring url = Wide(v->pending_url);
    v->webview->Navigate(url.c_str());
  }
}

void OnControllerCreated(uint32_t id, HRESULT result,
                         ICoreWebView2Controller* controller) {
  ChildView* v = Find(id);
  if (!v) {
    // Closed while it was being created.
    if (controller)
      controller->Close();
    return;
  }
  v->creating = false;
  if (SUCCEEDED(result) && controller) {
    v->controller = controller;
    controller->get_CoreWebView2(&v->webview);
    if (!v->webview) {
      controller->Close();
      v->controller.Reset();
      result = E_FAIL;
    }
  }
  if (FAILED(result) || !v->controller) {
    char message[96];
    snprintf(message, sizeof(message),
             "the web view could not be created (hr=0x%08lx)",
             static_cast<unsigned long>(result));
    Fail(id, message);
    return;
  }
  if (v->options.has_background_color) {
    ComPtr<ICoreWebView2Controller2> controller2;
    if (SUCCEEDED(v->controller.As(&controller2)) && controller2) {
      const auto& c = v->options.background_color;
      // WebView2's put_DefaultBackgroundColor strictly accepts A == 0 or
      // A == 255 (intermediate alpha returns E_INVALIDARG).
      COREWEBVIEW2_COLOR color = c.a == 0
                                     ? COREWEBVIEW2_COLOR{0, 0, 0, 0}
                                     : COREWEBVIEW2_COLOR{255, c.r, c.g, c.b};
      controller2->put_DefaultBackgroundColor(color);
    }
  }
  Configure(v);
  ApplyBounds(v);
  ApplyVisible(v);
  // A popup's CoreWebView2 answers the opener's request before anything
  // loads in it (WebView2 then loads the popup's URL there).
  AnswerNewWindow(v, v->webview.Get());
  if (v->options.popup_window && v->controller)
    v->controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  // Console events from the first document on: the first load waits for
  // Runtime.enable (and starts whatever its answer).
  SendDevTools(id, "Runtime.enable", "{}",
               [id](bool, laufey::ValuePtr) { StartFirstLoad(id); });
}

}  // namespace

uint32_t Capabilities() {
  int known = g_env_profiles.load();
  bool supported = known == 1;
  if (known == 0) {
    // No environment yet: the installed runtime's version. Profiles
    // (ICoreWebView2Environment10) are in every runtime from 110 on.
    static const bool runtime_has_profiles = [] {
      LPWSTR version = nullptr;
      bool ok = false;
      if (SUCCEEDED(GetAvailableCoreWebView2BrowserVersionString(nullptr,
                                                                 &version)) &&
          version) {
        int result = -1;
        ok =
            SUCCEEDED(CompareBrowserVersions(version, L"110.0.0.0", &result)) &&
            result >= 0;
      }
      if (version)
        CoTaskMemFree(version);
      return ok;
    }();
    supported = runtime_has_profiles;
  }
  if (!supported)
    return 0;
  // WebAuthn: WebView2 hands a page's ceremony to webauthn.dll (Windows
  // Hello, security keys), which takes any RP ID and shows its own dialog.
  // Probed once (the z-order calls ask for the capabilities too): Windows
  // Hello set up after launch shows from the next launch.
  static const uint32_t webauthn = laufey_common::WebViewWebAuthnCapabilities(
      laufey_common::PasskeyCapabilitiesWin(), true);
  return webauthn | laufey_webauthn_win::Capabilities() |
         LAUFEY_WEBVIEW_CAP_SUPPORTED | LAUFEY_WEBVIEW_CAP_CAPTURE |
         LAUFEY_WEBVIEW_CAP_EVALUATE | LAUFEY_WEBVIEW_CAP_Z_ORDER |
         // AcceleratorKeyPressed (OnAcceleratorKey).
         LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS |
         LAUFEY_WEBVIEW_CAP_FORWARD_KEYS |
         LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU |
         LAUFEY_WEBVIEW_CAP_KEY_UP | LAUFEY_WEBVIEW_CAP_BLUR |
         LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS |
         LAUFEY_WEBVIEW_CAP_PERMISSION_PROMPTS |
         // DownloadStarting (ICoreWebView2_4) and PermissionRequested's
         // deferral are in every runtime with profiles (110+).
         LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS |
         LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE |
         LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS |
         // "allowPopups": "window": NewWindowRequested answered with a
         // popup view's CoreWebView2 (put_NewWindow).
         LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS |
         // ICoreWebView2Profile2::ClearBrowsingData (API 65).
         LAUFEY_WEBVIEW_CAP_CLEAR_DATA |
         // laufey's matcher on WebResourceRequested (API 66), which sees
         // each blocked request.
         LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING |
         LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT |
         LAUFEY_WEBVIEW_CAP_DEVTOOLS | LAUFEY_WEBVIEW_CAP_PRINT |
         (LAUFEY_WEBVIEW_ENGINE_WEBVIEW2 << LAUFEY_WEBVIEW_ENGINE_SHIFT);
}

uint32_t ContentRuleActions() {
  // No block-cookies (see the top of this file).
  return LAUFEY_CONTENT_RULE_BLOCK | LAUFEY_CONTENT_RULE_MAKE_HTTPS |
         LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE |
         LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES;
}

void ApplyContentRules() {
  for (auto& [id, v] : Views())
    ApplyContentRulesTo(v.get());
}

bool SupportsEnvironment(ICoreWebView2Environment* env) {
  ComPtr<ICoreWebView2Environment10> env10;
  return env && SUCCEEDED(env->QueryInterface(IID_PPV_ARGS(&env10))) && env10;
}

void ClearData(const laufey_common::WebViewClearRequest& request,
               ICoreWebView2Environment* env, laufey_webview_clear_data_fn done,
               void* user_data) {
  ClearJoin join =
      laufey_common::WebViewClearJoin::Create(request.kinds, done, user_data);
  int kinds = BrowsingDataKinds(request.kinds);
  if (ComPtr<ICoreWebView2Profile2> live = LiveProfile(request.partition)) {
    ClearProfile(live, kinds, request.since_ms, join, nullptr);
  } else if (laufey_common::IsEphemeralPartition(request.partition)) {
    // An InPrivate profile's data goes with its last view: nothing held.
  } else if (env) {
    ClearWithOwnController(env, request.partition, kinds, request.since_ms,
                           join);
  } else {
    join->Begin();
    join->End(
        "no window's web view is ready yet (the partition's profile is "
        "opened from a window's WebView2 environment)");
  }
  join->Seal();
}

void NoteEnvironment(ICoreWebView2Environment* env) {
  if (env)
    g_env_profiles.store(SupportsEnvironment(env) ? 1 : 2);
}

namespace {

// The view's host window in `parent` and its record, under `id` (the sink
// already added); nullptr (and the id abandoned) when the host can't be made.
ChildView* RegisterView(uint32_t id, uint32_t window_id, HWND parent,
                        const WebViewOptions& options, uint32_t opener_id = 0) {
  HWND host = nullptr;
  if (RegisterHostClass()) {
    host = CreateWindowExW(
        0, kHostClass, L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0,
        0, 0, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
  }
  if (!host) {
    WebViewSinks::Instance().Abandon(id);
    return nullptr;
  }
  auto v = std::make_unique<ChildView>();
  v->id = id;
  v->window_id = window_id;
  v->parent = parent;
  v->host = host;
  v->options = options;
  v->bounds = options.bounds;
  v->visible = options.visible;
  v->pending_url = !options.file_url.empty() ? options.file_url : options.url;
  v->allowed_file_root = options.read_access_url;
  v->inspectable = options.has_inspectable ? options.inspectable
                                           : laufey_common::LaunchInspectable();
  ChildView* raw = v.get();
  Views()[id] = std::move(v);
  // Content blocking (API 66): the partition's lists, or a popup's opener's
  // own (applied once its web view exists).
  laufey_common::ContentRules::Instance().NoteView(id, options.partition,
                                                   opener_id);
  SetWindowPos(host, HWND_TOP, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  ApplyBounds(raw);
  ApplyVisible(raw);
  return raw;
}

}  // namespace

uint32_t Create(uint32_t window_id, HWND parent, const WebViewOptions& options,
                laufey_webview_event_fn on_event, void* user_data,
                int32_t* status_out) {
  if (!parent || !IsWindow(parent)) {
    *status_out = LAUFEY_WEBVIEW_NO_WINDOW;
    return 0;
  }
  uint32_t id = WebViewSinks::Instance().Add(window_id, on_event, user_data);
  if (!id) {
    *status_out = LAUFEY_WEBVIEW_LIMIT;
    return 0;
  }
  if (!RegisterView(id, window_id, parent, options)) {
    *status_out = LAUFEY_WEBVIEW_FAILED;
    return 0;
  }
  *status_out = LAUFEY_WEBVIEW_OK;
  return id;
}

void SetWindowLookup(std::function<HWND(uint32_t window_id)> lookup) {
  WindowLookup() = std::move(lookup);
}

namespace {

bool OpenPopupWindow(ChildView* opener,
                     ICoreWebView2NewWindowRequestedEventArgs* args,
                     const std::string& url,
                     ICoreWebView2WindowFeatures* features) {
  if (!args || !opener->env || !WindowLookup() ||
      !laufey_common::IsAllowedWebViewNavigation(url) ||
      !WebViewSinks::Instance().CanAddPopup(opener->id))
    return false;
  laufey_common::WebViewPopupFeatures f;
  if (features) {
    BOOL has_position = FALSE, has_size = FALSE;
    features->get_HasPosition(&has_position);
    features->get_HasSize(&has_size);
    UINT32 value = 0;
    if (has_position) {
      f.has_x = SUCCEEDED(features->get_Left(&value));
      f.x = value;
      f.has_y = SUCCEEDED(features->get_Top(&value));
      f.y = value;
    }
    if (has_size) {
      f.has_width = SUCCEEDED(features->get_Width(&value));
      f.width = value;
      f.has_height = SUCCEEDED(features->get_Height(&value));
      f.height = value;
    }
  }
  uint32_t opener_id = opener->id;
  ComPtr<ICoreWebView2Environment> env = opener->env;
  WebViewOptions options = opener->options;
  uint32_t window_id = laufey_common::CreateWebViewPopupWindow(
      laufey_common::WebViewPopupWindowGeometry(f));
  if (!window_id)
    return false;
  HWND parent = WindowLookup()(window_id);
  uint32_t id = parent && IsWindow(parent)
                    ? WebViewSinks::Instance().AddPopup(window_id, opener_id)
                    : 0;
  if (!id) {
    laufey_common::CloseWebViewPopupWindow(window_id);
    return false;
  }
  options.url.clear();  // the opener's request loads it (put_NewWindow)
  options.bounds = {};
  options.visible = true;
  options.popup_window = true;
  ChildView* v = RegisterView(id, window_id, parent, options, opener_id);
  if (!v) {
    laufey_common::CloseWebViewPopupWindow(window_id);
    return false;
  }
  v->pending_url = url;  // the state's URL until the first URL event
  v->first_load = true;  // nothing for StartFirstLoad to navigate
  v->new_window_args = args;
  if (FAILED(args->GetDeferral(&v->new_window_deferral)) ||
      !v->new_window_deferral) {
    v->new_window_args.Reset();
    Close(id);  // its CLOSED, and its window
    return false;
  }
  Emit(opener_id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
       laufey_common::WebViewPopupWindowJson(url, window_id, id));
  // From the opener's environment (one browser with the opener, as
  // put_NewWindow wants), before the new window's own page exists; the same
  // profile as the opener's (the partition).
  HRESULT hr = Start(id, env.Get(), nullptr);
  if (FAILED(hr)) {
    char message[96];
    snprintf(message, sizeof(message),
             "the web view could not be created (hr=0x%08lx)",
             static_cast<unsigned long>(hr));
    Fail(id, message);
  }
  return true;
}

struct AutoplayEnvCacheEntry {
  ComPtr<ICoreWebView2Environment> env;
  bool creating = false;
  std::vector<uint32_t> waiters;
};

using AutoplayEnvKey = std::pair<std::string, laufey_common::AutoplayPolicy>;

std::map<AutoplayEnvKey, AutoplayEnvCacheEntry>& AutoplayEnvironments() {
  static auto* m = new std::map<AutoplayEnvKey, AutoplayEnvCacheEntry>();
  return *m;
}

std::wstring AutoplayUserDataFolder(const std::string& partition,
                                    laufey_common::AutoplayPolicy policy) {
  std::string policy_tag = policy == laufey_common::AutoplayPolicy::NoAudio
                               ? "no-audio"
                               : "user-gesture";
  std::string leaf =
      laufey_common::PartitionDirName(partition) + "-" + policy_tag;
  std::string base = laufey_common::AppDataSubdir("WebView2-autoplay");
  if (!base.empty())
    return Wide(base + "\\" + leaf);
  wchar_t exe_path[MAX_PATH] = {};
  DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
  if (len > 0 && len < MAX_PATH)
    return std::wstring(exe_path, len) + L".WebView2-autoplay\\" + Wide(leaf);
  wchar_t temp_dir[MAX_PATH] = {};
  DWORD tlen = GetTempPathW(MAX_PATH, temp_dir);
  if (tlen > 0 && tlen < MAX_PATH)
    return std::wstring(temp_dir, tlen) + L"laufey-wv2-autoplay\\" + Wide(leaf);
  return L"";
}

HRESULT StartWithEnvironment(uint32_t id, ICoreWebView2Environment* env,
                             ICoreWebView2Controller* page) {
  ChildView* v = Find(id);
  if (!v || v->creating || v->controller)
    return S_OK;
  ComPtr<ICoreWebView2Environment10> env10;
  if (!env || FAILED(env->QueryInterface(IID_PPV_ARGS(&env10))) || !env10)
    return E_NOINTERFACE;
  ComPtr<ICoreWebView2ControllerOptions> options;
  HRESULT hr = env10->CreateCoreWebView2ControllerOptions(&options);
  if (FAILED(hr) || !options)
    return FAILED(hr) ? hr : E_FAIL;
  std::wstring profile = Wide(ProfileNameFor(v->options.partition));
  hr = options->put_ProfileName(profile.c_str());
  if (FAILED(hr))
    return hr;
  hr = options->put_IsInPrivateModeEnabled(
      laufey_common::IsEphemeralPartition(v->options.partition) ? TRUE : FALSE);
  if (FAILED(hr))
    return hr;
  v->page = page;
  v->env = env;
  // Above the page's controller (whose window may be newer than the host),
  // at the bounds now that the page's place and scale are known.
  SetWindowPos(v->host, HWND_TOP, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  ApplyBounds(v);
  hr = env10->CreateCoreWebView2ControllerWithOptions(
      v->host, options.Get(),
      Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
          [id](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
            OnControllerCreated(id, result, controller);
            return S_OK;
          })
          .Get());
  if (FAILED(hr))
    return hr;
  v->creating = true;
  return S_OK;
}

}  // namespace

HRESULT Start(uint32_t id, ICoreWebView2Environment* env,
              ICoreWebView2Controller* page) {
  ChildView* v = Find(id);
  if (!v || v->creating || v->controller)
    return S_OK;
  // Popup windows must share their opener's environment for put_NewWindow.
  if (!v->options.has_autoplay_policy ||
      v->options.autoplay_policy == laufey_common::AutoplayPolicy::Allow ||
      v->options.popup_window) {
    return StartWithEnvironment(id, env, page);
  }
  AutoplayEnvKey key{v->options.partition, v->options.autoplay_policy};
  AutoplayEnvCacheEntry& entry = AutoplayEnvironments()[key];
  if (entry.env)
    return StartWithEnvironment(id, entry.env.Get(), page);
  v->page = page;
  v->creating = true;
  entry.waiters.push_back(id);
  if (entry.creating)
    return S_OK;
  entry.creating = true;

  auto env_opts = Make<CoreWebView2EnvironmentOptions>();
  std::wstring browser_args =
      L"--autoplay-policy=document-user-gesture-required";
  if (laufey_common::MockCaptureDevicesForTests())
    browser_args += L" --use-fake-device-for-media-stream";
  env_opts->put_AdditionalBrowserArguments(browser_args.c_str());
  ComPtr<ICoreWebView2EnvironmentOptions6> opts6;
  if (SUCCEEDED(env_opts.As(&opts6)) && opts6)
    opts6->put_AreBrowserExtensionsEnabled(TRUE);

  std::wstring folder =
      AutoplayUserDataFolder(v->options.partition, v->options.autoplay_policy);
  HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, folder.empty() ? nullptr : folder.c_str(), env_opts.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [key](HRESULT result,
                ICoreWebView2Environment* created_env) -> HRESULT {
            AutoplayEnvCacheEntry& e = AutoplayEnvironments()[key];
            e.creating = false;
            std::vector<uint32_t> waiters = std::move(e.waiters);
            e.waiters.clear();
            if (SUCCEEDED(result) && created_env &&
                SupportsEnvironment(created_env)) {
              e.env = created_env;
              for (uint32_t wid : waiters) {
                ChildView* wv = Find(wid);
                if (!wv)
                  continue;
                wv->creating = false;
                HRESULT shr =
                    StartWithEnvironment(wid, created_env, wv->page.Get());
                if (FAILED(shr)) {
                  char message[96];
                  snprintf(message, sizeof(message),
                           "the web view could not be created (hr=0x%08lx)",
                           static_cast<unsigned long>(shr));
                  Fail(wid, message);
                }
              }
            } else {
              HRESULT err_hr = FAILED(result) ? result : E_NOINTERFACE;
              for (uint32_t wid : waiters) {
                ChildView* wv = Find(wid);
                if (!wv)
                  continue;
                wv->creating = false;
                char message[112];
                snprintf(message, sizeof(message),
                         "the web view environment could not be created "
                         "(hr=0x%08lx)",
                         static_cast<unsigned long>(err_hr));
                Fail(wid, message);
              }
            }
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) {
    entry.creating = false;
    entry.waiters.clear();
    v->creating = false;
    return hr;
  }
  return S_OK;
}

void Fail(uint32_t id, const std::string& message) {
  ChildView* v = Find(id);
  if (!v)
    return;
  SetLoad(v, "failed", v->pending_url, "failed", message);
  Close(id);
}

void Abandon(uint32_t id) {
  auto it = Views().find(id);
  if (it != Views().end()) {
    std::unique_ptr<ChildView> v = std::move(it->second);
    Views().erase(it);
    if (v->host)
      DestroyWindow(v->host);
  }
  WebViewSinks::Instance().Abandon(id);
}

bool SetBounds(uint32_t id, double x, double y, double width, double height) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->bounds = {x, y, width, height};
  ApplyBounds(v);
  return true;
}

bool SetVisible(uint32_t id, bool visible) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  if (!visible) {
    ReturnFocus(v, laufey_common::kWebViewFocusHidden);
    v = Find(id);
    if (!v)
      return false;
  }
  v->visible = visible;
  ApplyVisible(v);
  return true;
}

int32_t Navigate(uint32_t id, const std::string& url) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->allowed_file_root.clear();
  if (!v->webview || !v->first_load) {
    v->pending_url = url;  // loaded once the controller is ready
    return LAUFEY_WEBVIEW_OK;
  }
  std::wstring wurl = Wide(url);
  if (FAILED(v->webview->Navigate(wurl.c_str())))
    return LAUFEY_WEBVIEW_NOT_ALLOWED_URL;
  return LAUFEY_WEBVIEW_OK;
}

bool Command(uint32_t id, int32_t command) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  if (command == LAUFEY_WEBVIEW_COMMAND_BLUR) {
    ReturnFocus(v, laufey_common::kWebViewFocusBlur);
    return true;
  }
  if (!v->webview)
    return command != LAUFEY_WEBVIEW_COMMAND_FOCUS;
  ICoreWebView2* w = v->webview.Get();
  BOOL can = FALSE;
  switch (command) {
    case LAUFEY_WEBVIEW_COMMAND_BACK:
      if (SUCCEEDED(w->get_CanGoBack(&can)) && can)
        w->GoBack();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FORWARD:
      if (SUCCEEDED(w->get_CanGoForward(&can)) && can)
        w->GoForward();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD:
      w->Reload();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD_IGNORE_CACHE:
      // WebView2 has no reload that bypasses the cache; DevTools does.
      SendDevTools(id, "Page.reload", "{\"ignoreCache\":true}",
                   [](bool, laufey::ValuePtr) {});
      return true;
    case LAUFEY_WEBVIEW_COMMAND_STOP:
      w->Stop();
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FOCUS:
      if (!v->visible || !v->controller)
        return false;
      return SUCCEEDED(v->controller->MoveFocus(
          COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC));
  }
  return false;
}

std::string State(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return "";
  laufey_common::WebViewStateFields s;
  s.url = CurrentUrl(v);
  if (s.url.empty() || (s.url == "about:blank" && !v->url_sent))
    s.url = v->pending_url;
  s.title = v->title;
  s.load = v->load;
  if (v->webview) {
    BOOL back = FALSE, forward = FALSE;
    v->webview->get_CanGoBack(&back);
    v->webview->get_CanGoForward(&forward);
    s.can_go_back = back != FALSE;
    s.can_go_forward = forward != FALSE;
  }
  s.visible = v->visible;
  s.bounds = v->bounds;
  s.z_order = laufey_common::WebViewSinks::Instance().ZOrderOf(id);
  return laufey_common::WebViewStateJson(s);
}

void Evaluate(uint32_t id, const std::string& script,
              laufey_webview_eval_fn callback, void* user_data) {
  if (!Find(id)) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, "the web view is closed");
    return;
  }
  auto done = [callback, user_data](int32_t status, std::string text) {
    callback(user_data, status, text.c_str());
  };
  auto fail = [id, done](const laufey::ValuePtr& r, const char* what) {
    done(Find(id) ? LAUFEY_WEBVIEW_FAILED : LAUFEY_WEBVIEW_CLOSED,
         ErrorMessage(r, what));
  };
  SendDevTools(
      id, "Page.getFrameTree", "{}",
      [id, script, done, fail](bool ok, laufey::ValuePtr r) {
        laufey::ValuePtr frame = Field(Field(r, "frameTree"), "frame");
        if (!ok || !HasString(frame, "id")) {
          fail(r, "the page has no frame to run the script in");
          return;
        }
        std::string world = "{\"frameId\":" + Quote(StringField(frame, "id")) +
                            ",\"worldName\":\"laufey-webview\"}";
        SendDevTools(
            id, "Page.createIsolatedWorld", world,
            [id, script, done, fail](bool ok, laufey::ValuePtr r) {
              int context_id = 0;
              if (!ok || !IntField(r, "executionContextId", &context_id)) {
                fail(r, "the script's world could not be made");
                return;
              }
              std::string eval =
                  "{\"expression\":" + Quote(script) +
                  ",\"contextId\":" + std::to_string(context_id) +
                  ",\"awaitPromise\":true,\"returnByValue\":false,"
                  // DevTools' own default, stated: no page CSP refuses it.
                  "\"allowUnsafeEvalBlockedByCSP\":true,"
                  "\"objectGroup\":" +
                  Quote(kEvalGroup) + "}";
              SendDevTools(
                  id, "Runtime.evaluate", eval,
                  [id, context_id, done, fail](bool ok, laufey::ValuePtr r) {
                    if (!ok) {
                      fail(r, "the script could not be run");
                      return;
                    }
                    laufey::ValuePtr details = Field(r, "exceptionDetails");
                    if (details && details->IsDict()) {
                      done(LAUFEY_WEBVIEW_SCRIPT_ERROR, ExceptionText(details));
                      return;
                    }
                    laufey::ValuePtr result = Field(r, "result");
                    if (!result || !result->IsDict()) {
                      fail(r, "the script's result could not be read");
                      return;
                    }
                    EvalSerialize(id, context_id, result, done);
                  });
            });
      });
}

namespace {

double NumberField(const laufey::ValuePtr& dict, const char* key) {
  laufey::ValuePtr v = Field(dict, key);
  if (v && v->IsDouble() && std::isfinite(v->GetDouble()))
    return v->GetDouble();
  if (v && v->IsInt())
    return static_cast<double>(v->GetInt());
  return 0;
}

std::string JsonNumber(double d) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.6f", d);
  for (char* p = buf; *p; ++p) {
    if (*p == ',')
      *p = '.';
  }
  return buf;
}

// `params` is captureScreenshot's JSON object without its closing brace.
void CaptureWith(uint32_t id, std::string params,
                 laufey_webview_capture_fn callback, void* user_data) {
  params += "}";
  SendDevTools(
      id, "Page.captureScreenshot", params,
      [id, callback, user_data](bool ok, laufey::ValuePtr r) {
        if (!ok || !HasString(r, "data")) {
          std::string message =
              ErrorMessage(r, "the page could not be captured");
          callback(user_data,
                   Find(id) ? LAUFEY_WEBVIEW_FAILED : LAUFEY_WEBVIEW_CLOSED,
                   nullptr, 0, message.c_str());
          return;
        }
        std::vector<uint8_t> data;
        if (!laufey_common::Base64Decode(StringField(r, "data"), &data) ||
            data.empty()) {
          callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                   "the image could not be decoded");
          return;
        }
        callback(user_data, LAUFEY_WEBVIEW_OK, data.data(), data.size(),
                 nullptr);
      });
}

}  // namespace

void Capture(uint32_t id, int32_t format, int32_t quality, double scale,
             laufey_webview_capture_fn callback, void* user_data) {
  if (!Find(id)) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, nullptr, 0,
             "the web view is closed");
    return;
  }
  bool jpeg = format == LAUFEY_WEBVIEW_CAPTURE_JPEG;
  std::string params = std::string("{\"format\":\"") + (jpeg ? "jpeg" : "png") +
                       "\"" +
                       (jpeg ? ",\"quality\":" + std::to_string(quality) : "") +
                       ",\"fromSurface\":true";
  if (!(scale > 0)) {
    CaptureWith(id, params, callback, user_data);
    return;
  }
  // A scale: clip to the visual viewport at scale / devicePixelRatio (the
  // screenshot's pixels are clip CSS px x clip.scale x the device scale).
  SendDevTools(
      id, "Page.getLayoutMetrics", "{}",
      [id, params, scale, callback, user_data](bool ok, laufey::ValuePtr r) {
        std::string p = params;
        laufey::ValuePtr css = ok ? Field(r, "cssVisualViewport") : nullptr;
        laufey::ValuePtr device = ok ? Field(r, "visualViewport") : nullptr;
        double w = NumberField(css, "clientWidth");
        double h = NumberField(css, "clientHeight");
        if (w > 0 && h > 0) {
          double dpr = NumberField(device, "clientWidth") / w;
          double clip_scale = dpr > 0 ? scale / dpr : scale;
          p += ",\"clip\":{\"x\":" + JsonNumber(NumberField(css, "pageX")) +
               ",\"y\":" + JsonNumber(NumberField(css, "pageY")) +
               ",\"width\":" + JsonNumber(w) + ",\"height\":" + JsonNumber(h) +
               ",\"scale\":" + JsonNumber(clip_scale) + "}";
        }
        CaptureWith(id, p, callback, user_data);
      });
}

bool Restack(const std::vector<uint32_t>& bottom_to_top) {
  bool all = true;
  for (uint32_t id : bottom_to_top) {
    ChildView* v = Find(id);
    if (!v || !v->host) {
      all = false;
      continue;
    }
    // Each in turn to the top of its siblings: the last one ends up highest.
    SetWindowPos(v->host, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  return all;
}

namespace {

bool CloseView(uint32_t id, bool close_popup_window) {
  auto it = Views().find(id);
  if (it == Views().end())
    return false;
  std::unique_ptr<ChildView> v = std::move(it->second);
  Views().erase(it);
  // A popup still being created: the opener's window.open() gets null.
  AnswerNewWindow(v.get(), nullptr);
  // Every pending evaluate / capture answers now (CLOSED: the view is gone).
  FailPending(v.get(), "the web view is closed");
  // Its downloads, permission requests and cert errors end before CLOSED.
  EndDownloadsAndPermissions(v.get());
  CancelPendingCertErrorsOfView(id);
  if (v->webview && v->fullscreen_token.value != 0)
    v->webview->remove_ContainsFullScreenElementChanged(v->fullscreen_token);
  if (v->in_element_fullscreen) {
    v->in_element_fullscreen = false;
    bool restore_parent = !v->parent_was_fullscreen;
    v->parent_was_fullscreen = false;
    if (restore_parent && v->parent) {
      if (HWND root = GetAncestor(v->parent, GA_ROOT)) {
        laufey_common::WinSetWindowState(root, v->window_id,
                                         LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN);
      }
    }
  }
  if (v->console_receiver)
    v->console_receiver->remove_DevToolsProtocolEventReceived(v->console_token);
  if (v->exception_receiver)
    v->exception_receiver->remove_DevToolsProtocolEventReceived(
        v->exception_token);
  for (auto& kv : v->cdp_subs) {
    if (kv.second.receiver)
      kv.second.receiver->remove_DevToolsProtocolEventReceived(kv.second.token);
  }
  v->cdp_subs.clear();
  ClearWinSmtcIfOwned(id);
  ReturnFocus(v.get());
  laufey_webauthn_win::Detach(v->window_id, id);
  if (v->controller)
    v->controller->Close();
  if (v->host)
    DestroyWindow(v->host);
  WebViewSinks::Instance().Close(id);
  // A popup's window goes with it, unless the window is what is closing.
  if (v->options.popup_window && close_popup_window)
    laufey_common::CloseWebViewPopupWindow(v->window_id);
  return true;
}

}  // namespace

bool Close(uint32_t id) {
  return CloseView(id, true);
}

bool SetForwardKeys(uint32_t id, const std::vector<std::string>& keys) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->options.forward_keys = keys;
  return true;
}

int32_t DownloadControl(uint32_t id, uint32_t download_id, int32_t action,
                        const std::string& path, const SaveDialogShow& show,
                        const UiPost& post) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  ChildDownload* d = FindDownload(v, download_id);
  if (!d)
    return LAUFEY_WEBVIEW_INVALID;
  int32_t accepted =
      laufey_common::WebViewDownloadAccepts(d->phase, action, true);
  if (accepted != LAUFEY_WEBVIEW_OK)
    return accepted;
  switch (action) {
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE:
      return ApplySave(v, d, path);
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS: {
      d->phase = WebViewDownloadPhase::kChoosing;
      uint32_t window_id = v->window_id;
      std::string name = d->filename;
      laufey_common::DownloadDialogShow dialog;
      if (show) {
        dialog = [show, window_id](const laufey_file_dialog_options_t* options,
                                   laufey_file_dialog_result_fn callback,
                                   void* user_data) {
          return show(window_id, options, callback, user_data);
        };
      }
      // The dialog answers on laufey's dialog thread; the view's objects
      // belong to the UI thread. `v` and `d` are not used past this call.
      UiPost to_ui = post;
      laufey_common::AskDownloadDestination(
          name, dialog, [id, download_id, to_ui](std::string chosen) {
            std::function<void()> task = [id, download_id, chosen] {
              OnSaveAsChosen(id, download_id, chosen);
            };
            if (to_ui)
              to_ui(std::move(task));
            else
              task();
          });
      return LAUFEY_WEBVIEW_OK;
    }
    case LAUFEY_WEBVIEW_DOWNLOAD_CANCEL:
      CancelDownload(v, download_id);
      return LAUFEY_WEBVIEW_OK;
    case LAUFEY_WEBVIEW_DOWNLOAD_PAUSE: {
      if (!d->operation || FAILED(d->operation->Pause()))
        return LAUFEY_WEBVIEW_FAILED;
      d->phase = WebViewDownloadPhase::kPaused;
      d->pause_in_flight = true;
      d->resume_pending = false;
      d->resume_in_flight = false;
      laufey_common::WebViewDownloadFields f =
          DownloadFields(*d, laufey_common::kWebViewDownloadProgressing);
      f.paused = true;
      f.can_resume = CanResume(*d);
      EmitDownload(id, f);
      return LAUFEY_WEBVIEW_OK;
    }
    case LAUFEY_WEBVIEW_DOWNLOAD_RESUME: {
      if (!d->operation)
        return LAUFEY_WEBVIEW_FAILED;
      COREWEBVIEW2_DOWNLOAD_STATE state =
          COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
      if (d->pause_in_flight && SUCCEEDED(d->operation->get_State(&state)) &&
          state == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED)
        d->pause_in_flight = false;  // it took effect; its event is queued
      if (d->pause_in_flight) {
        // The pause hasn't taken effect yet: resumed once it has.
        d->resume_pending = true;
      } else if (FAILED(d->operation->Resume())) {
        return LAUFEY_WEBVIEW_FAILED;
      } else {
        d->resume_in_flight = true;
      }
      d->phase = WebViewDownloadPhase::kProgressing;
      ArmDownloadPoll(d, NowMs());
      laufey_common::WebViewDownloadFields f =
          DownloadFields(*d, laufey_common::kWebViewDownloadProgressing);
      f.can_resume = CanResume(*d);
      EmitDownload(id, f);
      return LAUFEY_WEBVIEW_OK;
    }
  }
  return LAUFEY_WEBVIEW_INVALID;
}

int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  auto it = v->permissions.find(request_id);
  if (it == v->permissions.end())
    return LAUFEY_WEBVIEW_INVALID;
  ChildPermission p = std::move(it->second);
  v->permissions.erase(it);
  ResolvePermission(&p, allow);
  return LAUFEY_WEBVIEW_OK;
}

void RelayoutForWindow(uint32_t window_id) {
  for (auto& kv : Views()) {
    if (kv.second->window_id == window_id)
      ApplyBounds(kv.second.get());
  }
}

void CloseAllForWindow(uint32_t window_id) {
  std::vector<uint32_t> ids;
  for (const auto& kv : Views()) {
    if (kv.second->window_id == window_id)
      ids.push_back(kv.first);
  }
  for (uint32_t id : ids)
    CloseView(id, false);
}

// --- API 69 implementations -------------------------------------------------

int32_t OpenDevTools(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->inspectable)
    return LAUFEY_WEBVIEW_NOT_ALLOWED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  return SUCCEEDED(v->webview->OpenDevToolsWindow()) ? LAUFEY_WEBVIEW_OK
                                                     : LAUFEY_WEBVIEW_FAILED;
}

bool Print(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || !v->webview)
    return false;
  ComPtr<ICoreWebView2_16> w16;
  if (SUCCEEDED(v->webview.As(&w16)) && w16) {
    if (SUCCEEDED(w16->ShowPrintUI(COREWEBVIEW2_PRINT_DIALOG_KIND_SYSTEM)))
      return true;
  }
  return SUCCEEDED(v->webview->ExecuteScript(L"window.print()", nullptr));
}

uint32_t CapabilitiesEx() {
  if (Capabilities() == 0)
    return 0;
  return LAUFEY_WEBVIEW_CAP_EX_FILE_URL | LAUFEY_WEBVIEW_CAP_EX_TLS_INFO |
         LAUFEY_WEBVIEW_CAP_EX_CERT_ERROR |
         LAUFEY_WEBVIEW_CAP_EX_PROCESS_LIFECYCLE |
         LAUFEY_WEBVIEW_CAP_EX_PROCESS_RESPONSIVE |
         LAUFEY_WEBVIEW_CAP_EX_PROCESS_INFO |
         LAUFEY_WEBVIEW_CAP_EX_THIRD_PARTY_COOKIES |
         LAUFEY_WEBVIEW_CAP_EX_GPC_JS | LAUFEY_WEBVIEW_CAP_EX_GPC_HEADER |
         LAUFEY_WEBVIEW_CAP_EX_INSPECTABLE |
         LAUFEY_WEBVIEW_CAP_EX_PRINT_TO_PDF |
         LAUFEY_WEBVIEW_CAP_EX_PICTURE_IN_PICTURE |
         LAUFEY_WEBVIEW_CAP_EX_MEDIA_CONTROLS |
         LAUFEY_WEBVIEW_CAP_EX_MEDIA_SESSION |
         LAUFEY_WEBVIEW_CAP_EX_CDP_NATIVE | LAUFEY_WEBVIEW_CAP_EX_EXTENSIONS |
         LAUFEY_WEBVIEW_CAP_EX_SUSPEND |
         LAUFEY_WEBVIEW_CAP_EX_CAPTURE_FULL_PAGE |
         LAUFEY_WEBVIEW_CAP_EX_CAPTURE_CLIP | LAUFEY_WEBVIEW_CAP_EX_COOKIES |
         LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY |
         LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR |
         LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL;
}

int32_t LoadFile(uint32_t id, const std::string& file_url,
                 const std::string& read_access_url) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->allowed_file_root = read_access_url;
  if (!v->webview || !v->first_load) {
    v->pending_url = file_url;
    return LAUFEY_WEBVIEW_OK;
  }
  std::wstring wurl = Wide(file_url);
  if (FAILED(v->webview->Navigate(wurl.c_str())))
    return LAUFEY_WEBVIEW_NOT_ALLOWED_URL;
  return LAUFEY_WEBVIEW_OK;
}

int32_t GetSecurityInfo(uint32_t id, laufey_webview_eval_fn callback,
                        void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  std::string cur_url = CurrentUrl(v);
  std::string json;
  if (cur_url.rfind("https://", 0) == 0 || cur_url.rfind("HTTPS://", 0) == 0) {
    json = laufey_common::WebViewSecurityInfoJson(
        v->cert_bypassed ? "broken" : "secure", "", "",
        v->cert_bypassed ? v->last_cert_errors : std::vector<std::string>{},
        v->last_cert_chain_b64);
  } else if (cur_url.rfind("http://", 0) == 0 ||
             cur_url.rfind("HTTP://", 0) == 0) {
    json = laufey_common::WebViewSecurityInfoJson("insecure", "", "", {}, {});
  } else {
    json = laufey_common::WebViewSecurityInfoJson("neutral", "", "", {}, {});
  }
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t CertErrorRespond(uint32_t id, uint64_t request_id, bool allow) {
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
    if (p.args)
      p.args->put_Action(
          COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_ALWAYS_ALLOW);
  } else {
    if (p.args)
      p.args->put_Action(COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL);
  }
  if (p.deferral)
    p.deferral->Complete();
  return LAUFEY_WEBVIEW_OK;
}

int32_t TerminateProcess(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  HRESULT hr =
      v->webview->CallDevToolsProtocolMethod(L"Page.crash", L"{}", nullptr);
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t GetProcessInfo(uint32_t id, laufey_webview_eval_fn callback,
                       void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  bool has_pid = false;
  uint32_t pid_out = 0;
  bool has_mem = false;
  uint64_t mem_out = 0;
  bool has_cpu = false;
  double cpu_out = 0.0;
  if (v->webview) {
    UINT32 pid = 0;
    if (SUCCEEDED(v->webview->get_BrowserProcessId(&pid)) && pid > 0) {
      has_pid = true;
      pid_out = pid;
      HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (proc) {
        PROCESS_MEMORY_COUNTERS pmc;
        std::memset(&pmc, 0, sizeof(pmc));
        pmc.cb = sizeof(pmc);
        if (K32GetProcessMemoryInfo(proc, &pmc, sizeof(pmc))) {
          has_mem = true;
          mem_out = static_cast<uint64_t>(pmc.WorkingSetSize);
        }
        FILETIME ft_create = {}, ft_exit = {}, ft_kernel = {}, ft_user = {};
        if (GetProcessTimes(proc, &ft_create, &ft_exit, &ft_kernel, &ft_user)) {
          ULARGE_INTEGER k = {}, u = {};
          k.LowPart = ft_kernel.dwLowDateTime;
          k.HighPart = ft_kernel.dwHighDateTime;
          u.LowPart = ft_user.dwLowDateTime;
          u.HighPart = ft_user.dwHighDateTime;
          uint64_t cpu_ns = (k.QuadPart + u.QuadPart) * 100ULL;
          auto now = std::chrono::steady_clock::now();
          if (v->has_cpu_sample && v->last_cpu_pid == pid_out) {
            auto dt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             now - v->last_cpu_wall)
                             .count();
            if (dt_ns >= 10'000'000 && cpu_ns >= v->last_cpu_ns) {
              double pct = (static_cast<double>(cpu_ns - v->last_cpu_ns) /
                            static_cast<double>(dt_ns)) *
                           100.0;
              v->last_cpu_percent = pct;
              v->last_cpu_ns = cpu_ns;
              v->last_cpu_wall = now;
            }
            has_cpu = true;
            cpu_out = v->last_cpu_percent;
          } else {
            v->last_cpu_pid = pid_out;
            v->last_cpu_ns = cpu_ns;
            v->last_cpu_wall = now;
            v->has_cpu_sample = true;
            v->last_cpu_percent = 0.0;
            has_cpu = true;
            cpu_out = 0.0;
          }
        }
        CloseHandle(proc);
      }
    }
  }
  std::string json = laufey_common::WebViewProcessInfoJson(
      has_pid, pid_out, has_mem, mem_out, has_cpu, cpu_out);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetPrivacyPolicy(const std::string& partition,
                         const laufey_common::WebViewPrivacyPolicy& policy,
                         laufey_webview_eval_fn callback, void* user_data) {
  auto& state = PartitionPrivacy()[partition];
  if (policy.has_block_third_party_cookies)
    state.block_third_party_cookies = policy.block_third_party_cookies;
  if (policy.has_global_privacy_control)
    state.global_privacy_control = policy.global_privacy_control;
  for (auto& [vid, v] : Views()) {
    if (v->options.partition == partition) {
      ApplyPrivacyToView(v.get());
      ApplyContentRulesTo(v.get());
    }
  }
  callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetInspectable(uint32_t id, bool inspectable) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->inspectable = inspectable;
  if (v->webview) {
    ComPtr<ICoreWebView2Settings> settings;
    if (SUCCEEDED(v->webview->get_Settings(&settings)) && settings)
      settings->put_AreDevToolsEnabled(inspectable ? TRUE : FALSE);
  }
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsInspectable(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return -1;
  return v->inspectable ? 1 : 0;
}

int32_t PrintToPdf(uint32_t id, const laufey_common::WebViewPdfOptions& opts,
                   laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  ComPtr<ICoreWebView2_16> w16;
  if (FAILED(v->webview.As(&w16)) || !w16)
    return LAUFEY_WEBVIEW_UNSUPPORTED;
  ComPtr<ICoreWebView2PrintSettings> ps;
  if (v->env) {
    ComPtr<ICoreWebView2Environment6> env6;
    if (SUCCEEDED(v->env.As(&env6)) && env6 &&
        SUCCEEDED(env6->CreatePrintSettings(&ps)) && ps) {
      ps->put_Orientation(opts.landscape
                              ? COREWEBVIEW2_PRINT_ORIENTATION_LANDSCAPE
                              : COREWEBVIEW2_PRINT_ORIENTATION_PORTRAIT);
      ps->put_ScaleFactor(opts.scale);
      ps->put_PageWidth(opts.paper_width_in);
      ps->put_PageHeight(opts.paper_height_in);
      ps->put_MarginTop(opts.margin_top_in);
      ps->put_MarginBottom(opts.margin_bottom_in);
      ps->put_MarginLeft(opts.margin_left_in);
      ps->put_MarginRight(opts.margin_right_in);
      ps->put_ShouldPrintBackgrounds(opts.print_background ? TRUE : FALSE);
      if (!opts.page_ranges.empty()) {
        ComPtr<ICoreWebView2PrintSettings2> ps2;
        if (SUCCEEDED(ps.As(&ps2)) && ps2) {
          std::wstring r = Wide(opts.page_ranges);
          ps2->put_PageRanges(r.c_str());
        }
      }
    }
  }
  HRESULT hr = w16->PrintToPdfStream(
      ps.Get(),
      Callback<ICoreWebView2PrintToPdfStreamCompletedHandler>(
          [callback, user_data](HRESULT error_code,
                                IStream* pdf_stream) -> HRESULT {
            if (FAILED(error_code) || !pdf_stream) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                       "PrintToPdfStream failed");
              return S_OK;
            }
            std::vector<uint8_t> buf;
            uint8_t chunk[65536];
            ULONG read = 0;
            for (;;) {
              HRESULT rhr = pdf_stream->Read(chunk, sizeof(chunk), &read);
              if (FAILED(rhr)) {
                callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                         "failed to read PDF stream");
                return S_OK;
              }
              if (read == 0)
                break;
              buf.insert(buf.end(), chunk, chunk + read);
            }
            callback(user_data, LAUFEY_WEBVIEW_OK,
                     buf.empty() ? nullptr : buf.data(), buf.size(), nullptr);
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

// --- API 71 implementations (Wave 2, Wave 3, Wave 4) ------------------------

namespace {

laufey_common::WebViewMediaStateFields BuildWinMediaState(ChildView* v) {
  laufey_common::WebViewMediaStateFields f;
  if (!v || !v->webview)
    return f;
  ComPtr<ICoreWebView2_8> w8;
  if (SUCCEEDED(v->webview.As(&w8)) && w8) {
    BOOL playing = FALSE;
    BOOL muted = FALSE;
    w8->get_IsDocumentPlayingAudio(&playing);
    w8->get_IsMuted(&muted);
    f.playing = playing != FALSE;
    f.muted = muted != FALSE;
    f.audible = f.playing && !f.muted;
  }
  f.pip = v->media_pip;
  f.title = v->title;
  return f;
}

void EmitWinMediaState(ChildView* v, bool force) {
  if (!v)
    return;
  std::string json =
      laufey_common::WebViewMediaStateJson(BuildWinMediaState(v));
  if (!force && json == v->last_media_json)
    return;
  v->last_media_json = json;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_STATE, json);
}

ComPtr<ICoreWebView2Profile7> FindProfile7ForPartition(
    const std::string& partition) {
  for (auto& kv : Views()) {
    if (kv.second->options.partition == partition && kv.second->webview) {
      ComPtr<ICoreWebView2_13> w13;
      ComPtr<ICoreWebView2Profile> prof;
      ComPtr<ICoreWebView2Profile7> prof7;
      if (SUCCEEDED(kv.second->webview.As(&w13)) && w13 &&
          SUCCEEDED(w13->get_Profile(&prof)) && prof &&
          SUCCEEDED(prof.As(&prof7)) && prof7) {
        return prof7;
      }
    }
  }
  return nullptr;
}

laufey_common::WebViewExtensionInfoFields ReadWinExtensionInfo(
    const std::string& partition, const std::string& path,
    ICoreWebView2BrowserExtension* ext) {
  laufey_common::WebViewExtensionInfoFields f;
  f.partition = partition;
  f.path = path;
  if (!ext)
    return f;
  LPWSTR raw_id = nullptr;
  if (SUCCEEDED(ext->get_Id(&raw_id)) && raw_id) {
    f.id = Utf8(raw_id);
    CoTaskMemFree(raw_id);
  }
  LPWSTR raw_name = nullptr;
  if (SUCCEEDED(ext->get_Name(&raw_name)) && raw_name) {
    f.name = Utf8(raw_name);
    CoTaskMemFree(raw_name);
  }
  BOOL en = TRUE;
  if (SUCCEEDED(ext->get_IsEnabled(&en)))
    f.enabled = en != FALSE;
  return f;
}

}  // namespace

int32_t SetMuted(uint32_t id, bool muted) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  ComPtr<ICoreWebView2_8> w8;
  if (FAILED(v->webview.As(&w8)) || !w8)
    return LAUFEY_WEBVIEW_UNSUPPORTED;
  HRESULT hr = w8->put_IsMuted(muted ? TRUE : FALSE);
  if (FAILED(hr))
    return LAUFEY_WEBVIEW_FAILED;
  EmitWinMediaState(v, true);
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsMuted(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || !v->webview)
    return -1;
  ComPtr<ICoreWebView2_8> w8;
  if (FAILED(v->webview.As(&w8)) || !w8)
    return -1;
  BOOL muted = FALSE;
  if (FAILED(w8->get_IsMuted(&muted)))
    return -1;
  return muted ? 1 : 0;
}

int32_t TogglePip(uint32_t id, laufey_webview_eval_fn callback,
                  void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  static const wchar_t kParams[] =
      L"{\"expression\":\"(async()=>{if(document.pictureInPictureElement){"
      L"await document.exitPictureInPicture();return false;}"
      L"const vs=Array.from(document.querySelectorAll('video'));"
      L"const v=vs.find(x=>!x.paused&&x.readyState>0)||vs[0];"
      L"if(!v||!v.requestPictureInPicture)return false;"
      L"await v.requestPictureInPicture();return true;})()\","
      L"\"awaitPromise\":true,\"userGesture\":true,\"returnByValue\":true}";
  HRESULT hr = v->webview->CallDevToolsProtocolMethod(
      L"Runtime.evaluate", kParams,
      Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
          [id, callback, user_data](HRESULT error_code,
                                    LPCWSTR result_json) -> HRESULT {
            if (FAILED(error_code)) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED, "PiP toggle failed");
              return S_OK;
            }
            std::string raw = result_json ? Utf8(result_json) : "";
            bool pip = raw.find("\"value\":true") != std::string::npos;
            if (ChildView* cv = Find(id)) {
              cv->media_pip = pip;
              EmitWinMediaState(cv, true);
            }
            std::string out =
                std::string("{\"pip\":") + (pip ? "true}" : "false}");
            callback(user_data, LAUFEY_WEBVIEW_OK, out.c_str());
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  std::string json =
      laufey_common::WebViewMediaStateJson(BuildWinMediaState(v));
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t CdpSend(uint32_t id, const std::string& method,
                const std::string& params_json, laufey_webview_eval_fn callback,
                void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  std::wstring wmethod = Wide(method);
  std::wstring wparams = Wide(params_json.empty() ? "{}" : params_json);
  HRESULT hr = v->webview->CallDevToolsProtocolMethod(
      wmethod.c_str(), wparams.c_str(),
      Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
          [callback, user_data](HRESULT error_code,
                                LPCWSTR result_json) -> HRESULT {
            std::string res = result_json ? Utf8(result_json) : "{}";
            if (FAILED(error_code)) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED,
                       res.empty() ? "CDP call failed" : res.c_str());
              return S_OK;
            }
            callback(user_data, LAUFEY_WEBVIEW_OK,
                     res.empty() ? "{}" : res.c_str());
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t CdpSubscribe(uint32_t id, const std::string& event_name) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  if (v->cdp_subs.count(event_name))
    return LAUFEY_WEBVIEW_OK;
  ComPtr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
  std::wstring wev = Wide(event_name);
  if (FAILED(v->webview->GetDevToolsProtocolEventReceiver(wev.c_str(),
                                                          &receiver)) ||
      !receiver) {
    return LAUFEY_WEBVIEW_FAILED;
  }
  EventRegistrationToken token = {};
  std::string ev = event_name;
  HRESULT hr = receiver->add_DevToolsProtocolEventReceived(
      Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
          [id, ev](ICoreWebView2*,
                   ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args)
              -> HRESULT {
            LPWSTR raw = nullptr;
            std::string params = "{}";
            if (args && SUCCEEDED(args->get_ParameterObjectAsJson(&raw)) &&
                raw) {
              params = Utf8(raw);
              CoTaskMemFree(raw);
            }
            Emit(id, LAUFEY_WEBVIEW_EVENT_CDP_EVENT,
                 laufey_common::WebViewCdpEventJson(ev, params));
            return S_OK;
          })
          .Get(),
      &token);
  if (FAILED(hr))
    return LAUFEY_WEBVIEW_FAILED;
  v->cdp_subs[event_name] = {receiver, token};
  return LAUFEY_WEBVIEW_OK;
}

int32_t CdpUnsubscribe(uint32_t id, const std::string& event_name) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  auto it = v->cdp_subs.find(event_name);
  if (it != v->cdp_subs.end()) {
    if (it->second.receiver)
      it->second.receiver->remove_DevToolsProtocolEventReceived(
          it->second.token);
    v->cdp_subs.erase(it);
  }
  return LAUFEY_WEBVIEW_OK;
}

int32_t ExtensionLoad(const std::string& partition, const std::string& path,
                      laufey_webview_eval_fn callback, void* user_data) {
  ComPtr<ICoreWebView2Profile7> prof7 = FindProfile7ForPartition(partition);
  if (!prof7)
    return LAUFEY_WEBVIEW_FAILED;
  std::wstring wpath = Wide(path);
  std::string part = partition;
  std::string p_copy = path;
  HRESULT hr = prof7->AddBrowserExtension(
      wpath.c_str(),
      Callback<ICoreWebView2ProfileAddBrowserExtensionCompletedHandler>(
          [part, p_copy, callback, user_data](
              HRESULT error_code,
              ICoreWebView2BrowserExtension* ext) -> HRESULT {
            if (FAILED(error_code) || !ext) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED,
                       "AddBrowserExtension failed");
              return S_OK;
            }
            std::string json = laufey_common::WebViewExtensionInfoJson(
                ReadWinExtensionInfo(part, p_copy, ext));
            callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t ExtensionList(const std::string& partition,
                      laufey_webview_eval_fn callback, void* user_data) {
  ComPtr<ICoreWebView2Profile7> prof7 = FindProfile7ForPartition(partition);
  if (!prof7) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "[]");
    return LAUFEY_WEBVIEW_OK;
  }
  std::string part = partition;
  HRESULT hr = prof7->GetBrowserExtensions(
      Callback<ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler>(
          [part, callback, user_data](
              HRESULT error_code,
              ICoreWebView2BrowserExtensionList* list) -> HRESULT {
            if (FAILED(error_code) || !list) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED,
                       "GetBrowserExtensions failed");
              return S_OK;
            }
            UINT count = 0;
            list->get_Count(&count);
            std::vector<laufey_common::WebViewExtensionInfoFields> items;
            for (UINT i = 0; i < count; ++i) {
              ComPtr<ICoreWebView2BrowserExtension> ext;
              if (SUCCEEDED(list->GetValueAtIndex(i, &ext)) && ext)
                items.push_back(ReadWinExtensionInfo(part, "", ext.Get()));
            }
            std::string json = laufey_common::WebViewExtensionListJson(items);
            callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t ExtensionSetEnabled(const std::string& partition,
                            const std::string& extension_id, bool enabled,
                            laufey_webview_eval_fn callback, void* user_data) {
  ComPtr<ICoreWebView2Profile7> prof7 = FindProfile7ForPartition(partition);
  if (!prof7)
    return LAUFEY_WEBVIEW_INVALID;
  std::string eid = extension_id;
  HRESULT hr = prof7->GetBrowserExtensions(
      Callback<ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler>(
          [eid, enabled, callback, user_data](
              HRESULT error_code,
              ICoreWebView2BrowserExtensionList* list) -> HRESULT {
            if (FAILED(error_code) || !list) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED,
                       "GetBrowserExtensions failed");
              return S_OK;
            }
            UINT count = 0;
            list->get_Count(&count);
            for (UINT i = 0; i < count; ++i) {
              ComPtr<ICoreWebView2BrowserExtension> ext;
              if (SUCCEEDED(list->GetValueAtIndex(i, &ext)) && ext) {
                LPWSTR raw_id = nullptr;
                std::string cur;
                if (SUCCEEDED(ext->get_Id(&raw_id)) && raw_id) {
                  cur = Utf8(raw_id);
                  CoTaskMemFree(raw_id);
                }
                if (cur == eid) {
                  HRESULT ehr = ext->Enable(
                      enabled ? TRUE : FALSE,
                      Callback<
                          ICoreWebView2BrowserExtensionEnableCompletedHandler>(
                          [callback, user_data](HRESULT hr2) -> HRESULT {
                            if (FAILED(hr2)) {
                              callback(user_data, LAUFEY_WEBVIEW_FAILED,
                                       "Enable extension failed");
                            } else {
                              callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
                            }
                            return S_OK;
                          })
                          .Get());
                  if (FAILED(ehr)) {
                    callback(user_data, LAUFEY_WEBVIEW_FAILED,
                             "Enable extension failed");
                  }
                  return S_OK;
                }
              }
            }
            callback(user_data, LAUFEY_WEBVIEW_INVALID, "extension not found");
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t ExtensionRemove(const std::string& partition,
                        const std::string& extension_id,
                        laufey_webview_eval_fn callback, void* user_data) {
  ComPtr<ICoreWebView2Profile7> prof7 = FindProfile7ForPartition(partition);
  if (!prof7)
    return LAUFEY_WEBVIEW_INVALID;
  std::string eid = extension_id;
  HRESULT hr = prof7->GetBrowserExtensions(
      Callback<ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler>(
          [eid, callback, user_data](
              HRESULT error_code,
              ICoreWebView2BrowserExtensionList* list) -> HRESULT {
            if (FAILED(error_code) || !list) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED,
                       "GetBrowserExtensions failed");
              return S_OK;
            }
            UINT count = 0;
            list->get_Count(&count);
            for (UINT i = 0; i < count; ++i) {
              ComPtr<ICoreWebView2BrowserExtension> ext;
              if (SUCCEEDED(list->GetValueAtIndex(i, &ext)) && ext) {
                LPWSTR raw_id = nullptr;
                std::string cur;
                if (SUCCEEDED(ext->get_Id(&raw_id)) && raw_id) {
                  cur = Utf8(raw_id);
                  CoTaskMemFree(raw_id);
                }
                if (cur == eid) {
                  HRESULT rhr = ext->Remove(
                      Callback<
                          ICoreWebView2BrowserExtensionRemoveCompletedHandler>(
                          [callback, user_data](HRESULT hr2) -> HRESULT {
                            if (FAILED(hr2)) {
                              callback(user_data, LAUFEY_WEBVIEW_FAILED,
                                       "Remove extension failed");
                            } else {
                              callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
                            }
                            return S_OK;
                          })
                          .Get());
                  if (FAILED(rhr)) {
                    callback(user_data, LAUFEY_WEBVIEW_FAILED,
                             "Remove extension failed");
                  }
                  return S_OK;
                }
              }
            }
            callback(user_data, LAUFEY_WEBVIEW_INVALID, "extension not found");
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

// --- API 72 implementations (suspend, capture_ex, cookies, Windows SMTC) ----

namespace {

ComPtr<ICoreWebView2CookieManager> FindCookieManagerForPartition(
    const std::string& partition) {
  for (auto& kv : Views()) {
    if (kv.second->options.partition == partition && kv.second->webview) {
      ComPtr<ICoreWebView2_2> w2;
      ComPtr<ICoreWebView2CookieManager> cm;
      if (SUCCEEDED(kv.second->webview.As(&w2)) && w2 &&
          SUCCEEDED(w2->get_CookieManager(&cm)) && cm) {
        return cm;
      }
    }
  }
  return nullptr;
}

namespace WM = ABI::Windows::Media;
namespace WF = ABI::Windows::Foundation;
using Microsoft::WRL::Wrappers::HStringReference;

enum WinSmtcCmd : UINT {
  kWinSmtcPlay = 1,
  kWinSmtcPause = 2,
  kWinSmtcStop = 3,
  kWinSmtcNext = 4,
  kWinSmtcPrevious = 5,
};

struct WinSmtcState {
  HWND root_hwnd = nullptr;
  uint32_t active_view_id = 0;
  HWND active_host_hwnd = nullptr;
  ComPtr<WM::ISystemMediaTransportControls> smtc;
  EventRegistrationToken button_token = {};
  bool subscribed = false;
};

WinSmtcState& SmtcState() {
  static auto* s = new WinSmtcState();
  return *s;
}

void ClearWinSmtcIfOwned(uint32_t view_id) {
  auto& s = SmtcState();
  if (s.active_view_id != view_id)
    return;
  s.active_view_id = 0;
  s.active_host_hwnd = nullptr;
  if (s.smtc) {
    s.smtc->put_PlaybackStatus(WM::MediaPlaybackStatus_Stopped);
    ComPtr<WM::ISystemMediaTransportControlsDisplayUpdater> updater;
    if (SUCCEEDED(s.smtc->get_DisplayUpdater(&updater)) && updater) {
      updater->ClearAll();
      updater->Update();
    }
  }
}

void HandleWinSmtcCommand(uint32_t view_id, UINT cmd) {
  ChildView* v = Find(view_id);
  if (!v)
    return;
  const char* name = "toggle";
  switch (cmd) {
    case kWinSmtcPlay:
      name = "play";
      break;
    case kWinSmtcPause:
      name = "pause";
      break;
    case kWinSmtcStop:
      name = "stop";
      break;
    case kWinSmtcNext:
      name = "next";
      break;
    case kWinSmtcPrevious:
      name = "previous";
      break;
    default:
      return;
  }
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
       laufey_common::WebViewMediaCommandJson(name));
  if (!v->webview)
    return;
  if (cmd == kWinSmtcPlay) {
    v->webview->ExecuteScript(
        L"document.querySelectorAll('video,audio').forEach(e=>e.play().catch(()"
        L"=>{}))",
        nullptr);
  } else if (cmd == kWinSmtcPause) {
    v->webview->ExecuteScript(
        L"document.querySelectorAll('video,audio').forEach(e=>e.pause())",
        nullptr);
  } else if (cmd == kWinSmtcStop) {
    v->webview->ExecuteScript(
        L"document.querySelectorAll('video,audio').forEach(e=>{e.pause();try{e."
        L"currentTime=0;}catch(_){}})",
        nullptr);
  }
}

bool EnsureSmtcForWindow(HWND root_hwnd) {
  if (!root_hwnd || !IsWindow(root_hwnd))
    return false;
  auto& s = SmtcState();
  if (s.smtc && s.root_hwnd == root_hwnd)
    return true;
  if (s.smtc && s.subscribed) {
    s.smtc->remove_ButtonPressed(s.button_token);
    s.subscribed = false;
  }
  s.smtc.Reset();
  s.root_hwnd = root_hwnd;
  ComPtr<ISystemMediaTransportControlsInterop> interop;
  HRESULT hr = RoGetActivationFactory(
      HStringReference(RuntimeClass_Windows_Media_SystemMediaTransportControls)
          .Get(),
      IID_PPV_ARGS(&interop));
  if (FAILED(hr) || !interop)
    return false;
  hr = interop->GetForWindow(root_hwnd, IID_PPV_ARGS(&s.smtc));
  if (FAILED(hr) || !s.smtc)
    return false;
  s.smtc->put_IsEnabled(TRUE);
  s.smtc->put_IsPlayEnabled(TRUE);
  s.smtc->put_IsPauseEnabled(TRUE);
  s.smtc->put_IsStopEnabled(TRUE);
  s.smtc->put_IsNextEnabled(TRUE);
  s.smtc->put_IsPreviousEnabled(TRUE);
  auto handler = Callback<WF::ITypedEventHandler<
      WM::SystemMediaTransportControls*,
      WM::SystemMediaTransportControlsButtonPressedEventArgs*>>(
      [](WM::ISystemMediaTransportControls*,
         WM::ISystemMediaTransportControlsButtonPressedEventArgs* args)
          -> HRESULT {
        if (!args)
          return S_OK;
        WM::SystemMediaTransportControlsButton btn;
        if (FAILED(args->get_Button(&btn)))
          return S_OK;
        UINT cmd = 0;
        switch (btn) {
          case WM::SystemMediaTransportControlsButton_Play:
            cmd = kWinSmtcPlay;
            break;
          case WM::SystemMediaTransportControlsButton_Pause:
            cmd = kWinSmtcPause;
            break;
          case WM::SystemMediaTransportControlsButton_Stop:
            cmd = kWinSmtcStop;
            break;
          case WM::SystemMediaTransportControlsButton_Next:
            cmd = kWinSmtcNext;
            break;
          case WM::SystemMediaTransportControlsButton_Previous:
            cmd = kWinSmtcPrevious;
            break;
          default:
            return S_OK;
        }
        HWND host = SmtcState().active_host_hwnd;
        if (host && IsWindow(host))
          PostMessageW(host, kSmtcCommandMsg, cmd, 0);
        return S_OK;
      });
  if (SUCCEEDED(s.smtc->add_ButtonPressed(handler.Get(), &s.button_token)))
    s.subscribed = true;
  return true;
}

}  // namespace

int32_t SetSuspended(uint32_t id, bool suspended,
                     laufey_webview_eval_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview) {
    v->suspended = suspended;
    ApplyVisible(v);
    std::string json = laufey_common::WebViewSuspendedJson(suspended);
    callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
    return LAUFEY_WEBVIEW_OK;
  }
  ComPtr<ICoreWebView2_3> w3;
  v->webview.As(&w3);
  if (suspended) {
    v->suspended = true;
    ReturnFocus(v, laufey_common::kWebViewFocusHidden);
    ApplyVisible(v);
    if (w3) {
      HRESULT hr = w3->TrySuspend(
          Callback<ICoreWebView2TrySuspendCompletedHandler>(
              [id, callback, user_data](HRESULT error_code,
                                        BOOL is_successful) -> HRESULT {
                bool ok = SUCCEEDED(error_code) && is_successful != FALSE;
                if (ChildView* still = Find(id)) {
                  if (!ok) {
                    still->suspended = false;
                    ApplyVisible(still);
                  }
                }
                std::string json = laufey_common::WebViewSuspendedJson(ok);
                callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
                return S_OK;
              })
              .Get());
      if (SUCCEEDED(hr))
        return LAUFEY_WEBVIEW_OK;
    }
    std::string json = laufey_common::WebViewSuspendedJson(true);
    callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
    return LAUFEY_WEBVIEW_OK;
  }
  v->suspended = false;
  if (w3)
    w3->Resume();
  ApplyVisible(v);
  std::string json = laufey_common::WebViewSuspendedJson(false);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsSuspended(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return -1;
  if (v->webview) {
    ComPtr<ICoreWebView2_3> w3;
    BOOL susp = FALSE;
    if (SUCCEEDED(v->webview.As(&w3)) && w3 &&
        SUCCEEDED(w3->get_IsSuspended(&susp))) {
      return (susp != FALSE || v->suspended) ? 1 : 0;
    }
  }
  return v->suspended ? 1 : 0;
}

int32_t CaptureEx(uint32_t id, const laufey_common::WebViewCaptureOptions& opts,
                  laufey_webview_capture_fn callback, void* user_data) {
  if (!Find(id))
    return LAUFEY_WEBVIEW_CLOSED;
  bool jpeg = opts.format == LAUFEY_WEBVIEW_CAPTURE_JPEG;
  std::string params =
      std::string("{\"format\":\"") + (jpeg ? "jpeg" : "png") + "\"" +
      (jpeg ? ",\"quality\":" + std::to_string(opts.quality) : "") +
      ",\"fromSurface\":true";
  if (!opts.full_page && !opts.has_clip && !(opts.scale > 0.0)) {
    CaptureWith(id, params, callback, user_data);
    return LAUFEY_WEBVIEW_OK;
  }
  laufey_common::WebViewCaptureOptions copy = opts;
  SendDevTools(
      id, "Page.getLayoutMetrics", "{}",
      [id, params, copy, callback, user_data](bool ok, laufey::ValuePtr r) {
        std::string p = params;
        laufey::ValuePtr css = ok ? Field(r, "cssVisualViewport") : nullptr;
        laufey::ValuePtr device = ok ? Field(r, "visualViewport") : nullptr;
        laufey::ValuePtr content = ok ? Field(r, "cssContentSize") : nullptr;
        double vw = NumberField(css, "clientWidth");
        double vh = NumberField(css, "clientHeight");
        double dpr =
            (vw > 0.0) ? (NumberField(device, "clientWidth") / vw) : 1.0;
        if (!(dpr > 0.0))
          dpr = 1.0;
        double clip_scale = (copy.scale > 0.0) ? (copy.scale / dpr) : 1.0;
        if (copy.has_clip) {
          p += ",\"captureBeyondViewport\":true,\"clip\":{\"x\":" +
               JsonNumber(copy.clip.x) + ",\"y\":" + JsonNumber(copy.clip.y) +
               ",\"width\":" + JsonNumber(copy.clip.width) +
               ",\"height\":" + JsonNumber(copy.clip.height) +
               ",\"scale\":" + JsonNumber(clip_scale) + "}";
        } else if (copy.full_page) {
          double cw = NumberField(content, "width");
          double ch = NumberField(content, "height");
          if (!(cw > 0.0))
            cw = vw > 0.0 ? vw : 1.0;
          if (!(ch > 0.0))
            ch = vh > 0.0 ? vh : 1.0;
          cw = std::min(cw, 16384.0);
          ch = std::min(ch, 16384.0);
          p += ",\"captureBeyondViewport\":true,\"clip\":{\"x\":0,\"y\":0,"
               "\"width\":" +
               JsonNumber(cw) + ",\"height\":" + JsonNumber(ch) +
               ",\"scale\":" + JsonNumber(clip_scale) + "}";
        } else if (vw > 0.0 && vh > 0.0) {
          p += ",\"clip\":{\"x\":" + JsonNumber(NumberField(css, "pageX")) +
               ",\"y\":" + JsonNumber(NumberField(css, "pageY")) +
               ",\"width\":" + JsonNumber(vw) +
               ",\"height\":" + JsonNumber(vh) +
               ",\"scale\":" + JsonNumber(clip_scale) + "}";
        }
        CaptureWith(id, p, callback, user_data);
      });
  return LAUFEY_WEBVIEW_OK;
}

int32_t ListCookies(const std::string& partition, const std::string& domain,
                    laufey_webview_eval_fn callback, void* user_data) {
  ComPtr<ICoreWebView2CookieManager> cm =
      FindCookieManagerForPartition(partition);
  if (!cm) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "[]");
    return LAUFEY_WEBVIEW_OK;
  }
  std::string filter = domain;
  HRESULT hr = cm->GetCookies(
      L"",
      Callback<ICoreWebView2GetCookiesCompletedHandler>(
          [filter, callback, user_data](
              HRESULT error_code, ICoreWebView2CookieList* list) -> HRESULT {
            if (FAILED(error_code) || !list) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED, "GetCookies failed");
              return S_OK;
            }
            UINT count = 0;
            list->get_Count(&count);
            std::vector<laufey_common::WebViewCookieFields> out;
            out.reserve(count);
            for (UINT i = 0; i < count; ++i) {
              ComPtr<ICoreWebView2Cookie> c;
              if (FAILED(list->GetValueAtIndex(i, &c)) || !c)
                continue;
              auto read_str = [&](auto getter) -> std::string {
                LPWSTR raw = nullptr;
                std::string s;
                if (SUCCEEDED((c.Get()->*getter)(&raw)) && raw) {
                  s = Utf8(raw);
                  CoTaskMemFree(raw);
                }
                return s;
              };
              std::string cdom = read_str(&ICoreWebView2Cookie::get_Domain);
              if (!laufey_common::CookieDomainMatches(cdom, filter))
                continue;
              laufey_common::WebViewCookieFields f;
              f.name = read_str(&ICoreWebView2Cookie::get_Name);
              f.value = read_str(&ICoreWebView2Cookie::get_Value);
              f.domain = cdom;
              f.path = read_str(&ICoreWebView2Cookie::get_Path);
              BOOL b = FALSE;
              if (SUCCEEDED(c->get_IsHttpOnly(&b)))
                f.http_only = b != FALSE;
              if (SUCCEEDED(c->get_IsSecure(&b)))
                f.secure = b != FALSE;
              if (SUCCEEDED(c->get_IsSession(&b)))
                f.session = b != FALSE;
              double exp = 0.0;
              if (SUCCEEDED(c->get_Expires(&exp)) && !f.session && exp > 0.0) {
                f.has_expires = true;
                f.expires = exp;
              }
              COREWEBVIEW2_COOKIE_SAME_SITE_KIND ss =
                  COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE;
              if (SUCCEEDED(c->get_SameSite(&ss))) {
                if (ss == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX)
                  f.same_site = "lax";
                else if (ss == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT)
                  f.same_site = "strict";
                else if (ss == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE)
                  f.same_site = "none";
              }
              out.push_back(std::move(f));
            }
            std::string json = laufey_common::WebViewCookieListJson(out);
            callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t DeleteCookie(const std::string& partition,
                     const laufey_common::WebViewDeleteCookieRequest& req,
                     laufey_webview_eval_fn callback, void* user_data) {
  ComPtr<ICoreWebView2CookieManager> cm =
      FindCookieManagerForPartition(partition);
  if (!cm) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "{\"deleted\":0}");
    return LAUFEY_WEBVIEW_OK;
  }
  laufey_common::WebViewDeleteCookieRequest target = req;
  HRESULT hr = cm->GetCookies(
      L"",
      Callback<ICoreWebView2GetCookiesCompletedHandler>(
          [cm, target, callback, user_data](
              HRESULT error_code, ICoreWebView2CookieList* list) -> HRESULT {
            if (FAILED(error_code) || !list) {
              callback(user_data, LAUFEY_WEBVIEW_FAILED, "GetCookies failed");
              return S_OK;
            }
            UINT count = 0;
            list->get_Count(&count);
            size_t deleted = 0;
            for (UINT i = 0; i < count; ++i) {
              ComPtr<ICoreWebView2Cookie> c;
              if (FAILED(list->GetValueAtIndex(i, &c)) || !c)
                continue;
              auto read_str = [&](auto getter) -> std::string {
                LPWSTR raw = nullptr;
                std::string s;
                if (SUCCEEDED((c.Get()->*getter)(&raw)) && raw) {
                  s = Utf8(raw);
                  CoTaskMemFree(raw);
                }
                return s;
              };
              if (read_str(&ICoreWebView2Cookie::get_Name) != target.name)
                continue;
              if (!laufey_common::CookieDomainEquals(
                      read_str(&ICoreWebView2Cookie::get_Domain),
                      target.domain))
                continue;
              if (!target.path.empty() &&
                  read_str(&ICoreWebView2Cookie::get_Path) != target.path)
                continue;
              if (SUCCEEDED(cm->DeleteCookie(c.Get())))
                ++deleted;
            }
            std::string json = "{\"deleted\":" + std::to_string(deleted) + "}";
            callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
            return S_OK;
          })
          .Get());
  return SUCCEEDED(hr) ? LAUFEY_WEBVIEW_OK : LAUFEY_WEBVIEW_FAILED;
}

int32_t SetNowPlaying(uint32_t id,
                      const laufey_common::WebViewNowPlayingFields& meta) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!meta.active) {
    ClearWinSmtcIfOwned(id);
    return LAUFEY_WEBVIEW_OK;
  }
  HWND root = v->parent ? GetAncestor(v->parent, GA_ROOT) : v->host;
  if (!EnsureSmtcForWindow(root))
    return LAUFEY_WEBVIEW_UNSUPPORTED;
  auto& s = SmtcState();
  s.active_view_id = id;
  s.active_host_hwnd = v->host;
  auto ms = BuildWinMediaState(v);
  bool playing = meta.has_playing ? meta.playing : ms.playing;
  s.smtc->put_PlaybackStatus(playing ? WM::MediaPlaybackStatus_Playing
                                     : WM::MediaPlaybackStatus_Paused);
  if (meta.has_can_next)
    s.smtc->put_IsNextEnabled(meta.can_next ? TRUE : FALSE);
  if (meta.has_can_previous)
    s.smtc->put_IsPreviousEnabled(meta.can_previous ? TRUE : FALSE);
  ComPtr<WM::ISystemMediaTransportControlsDisplayUpdater> updater;
  if (SUCCEEDED(s.smtc->get_DisplayUpdater(&updater)) && updater) {
    updater->put_Type(WM::MediaPlaybackType_Music);
    ComPtr<WM::IMusicDisplayProperties> music;
    if (SUCCEEDED(updater->get_MusicProperties(&music)) && music) {
      std::wstring wtitle = Wide(meta.has_title ? meta.title : ms.title);
      if (!wtitle.empty())
        music->put_Title(
            HStringReference(wtitle.c_str(), static_cast<UINT32>(wtitle.size()))
                .Get());
      if (meta.has_artist && !meta.artist.empty()) {
        std::wstring wart = Wide(meta.artist);
        music->put_Artist(
            HStringReference(wart.c_str(), static_cast<UINT32>(wart.size()))
                .Get());
      }
      if (meta.has_album && !meta.album.empty()) {
        ComPtr<WM::IMusicDisplayProperties2> music2;
        if (SUCCEEDED(music.As(&music2)) && music2) {
          std::wstring walb = Wide(meta.album);
          music2->put_AlbumTitle(
              HStringReference(walb.c_str(), static_cast<UINT32>(walb.size()))
                  .Get());
        }
      }
    }
    updater->Update();
  }
  return LAUFEY_WEBVIEW_OK;
}

// --- API 74 implementations (programmatic URL download) ----------------------

int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& /*options_json*/) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->webview)
    return LAUFEY_WEBVIEW_FAILED;
  std::wstring script = Wide(laufey_common::BuildWebViewDownloadScript(url));
  if (FAILED(v->webview->ExecuteScript(script.c_str(), nullptr)))
    return LAUFEY_WEBVIEW_FAILED;
  return LAUFEY_WEBVIEW_OK;
}

}  // namespace laufey_child_webview_win
