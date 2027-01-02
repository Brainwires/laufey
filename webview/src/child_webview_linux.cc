// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on WebKitGTK (API 58); see child_webview_linux.h and
// docs/webviews.md.
//
// Each view is its own WebKitWebView in a WebKitWebContext of its own (one
// per partition name, over a WebKitWebsiteDataManager: persistent under
// <app data dir>/WebViews/<name>, or ephemeral), never the page's context,
// with a user content manager of its own: no "laufey" script message
// handler, no init script, no URI scheme handlers. It is an overlay child of
// the GtkOverlay that holds the window's page view, so it draws above the
// page, placed by the overlay's get-child-position at the view's bounds; the
// window's navigation guard and will-navigate handler are the page view's
// signal handlers and never see it.
//
// Keys: GtkWindow's own key-press-event activates the window's accelerators
// (the menu bar's GtkAccelGroup) before it hands the key to the focus
// widget, so the app menu's accelerators win over the view as over the page.
// The window's own key-press-event handler (webview_linux.cc), which runs
// before GtkWindow's, hands a focused view's keys to TakeKeyBeforeMenu for
// the "forwardKeys" marked '!'. The view's key-press-event handler runs
// before WebKit's (connected, not after) and takes the other "forwardKeys";
// its key-release-event handler takes a forwarded keydown's keyup, and a view
// that loses the focus releases the rest. A keydown the page did not handle
// comes back from WebKit through gtk_main_do_event (PageClientImpl::
// doneWithKeyEvent) as a copy of the same event (same time, keycode and
// state); seeing it again is how an unhandled key is told. A button press
// gives the view the focus (FOCUS) before WebKit's own handler sends the
// click on. Hiding a focused view (and BLUR) gives the window's focus to the
// page view (no activation): FOCUS false with its "reason".
//
// Evaluate runs WebViewEvalScript (call_async_javascript_function, in the
// script world kEvalWorld). A page whose CSP refuses eval answers
// eval_blocked before anything ran; the script then runs through
// webkit_web_view_evaluate_javascript in the same world, which no page CSP
// restricts and which returns a classic script's completion value (not
// awaited).
//
// Content blocking (API 66): each rule list is compiled by
// WebKitUserContentFilterStore (under the app data directory, else a
// temporary directory) from the JSON laufey validated, and a view's user
// content manager holds the WebKitUserContentFilters ContentRules assigns
// it. A view with allowed sites holds variants of its lists, compiled on
// demand: the JSON with a trailing if-domain "ignore-previous-rules" on
// those sites (ContentRulesWithAllowedSites). No blocked count: WebKit
// tells the embedder nothing per blocked request.

#include "child_webview_linux.h"

#include <cairo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <sys/stat.h>
#include <unistd.h>

// GTK 4 + WebKitGTK 6.0, or GTK 3 + webkit2gtk-4.1 (laufey_gtk.h).
#include "laufey_gtk.h"
#include <gtk/gtkunixprint.h>
#if LAUFEY_GTK4
#include <webkit/webkit.h>
#else
#include <webkit2/webkit2.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "laufey_backend_common.h"
#include "laufey_committed_origin.h"
#include "laufey_content_rules.h"
#include "laufey_downloads.h"
#include "laufey_launch_config.h"
#include "laufey_navigation_guard.h"
#include "laufey_webview_clear.h"
#include "autofill_bridge_linux.h"
#include "fedcm_bridge_linux.h"
#include "webauthn_bridge_linux.h"

using laufey_common::WebViewOptions;
using laufey_common::WebViewSinks;

namespace laufey_child_webview_linux {
namespace {

// Content blocking (API 66): WebKitUserContentFilterStore (2.24).
#if WEBKIT_CHECK_VERSION(2, 24, 0)
#define LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS 1
#else
#define LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS 0
#endif

// call_async_javascript_function (with a script world) is WebKitGTK 2.40.
#if WEBKIT_CHECK_VERSION(2, 40, 0)
#define LAUFEY_CHILD_WEBVIEW_EVALUATE 1
#else
#define LAUFEY_CHILD_WEBVIEW_EVALUATE 0
#endif

// "downloads": "app" (API 59) holds each download in decide-destination
// until the app answers, which needs the asynchronous decide-destination of
// WebKitGTK 2.40 (as "ask" does).
#if WEBKIT_CHECK_VERSION(2, 40, 0)
#define LAUFEY_CHILD_WEBVIEW_APP_DOWNLOADS 1
#else
#define LAUFEY_CHILD_WEBVIEW_APP_DOWNLOADS 0
#endif

struct ChildView {
  uint32_t id = 0;
  uint32_t window_id = 0;
  // Strong references, dropped by Close.
  WebKitWebView* view = nullptr;
  WebKitUserContentManager* content_manager = nullptr;
  GtkWidget* overlay = nullptr;
  // Cancelled by Close, so a pending evaluate / capture answers once.
  GCancellable* cancellable = nullptr;
  WebViewOptions options;
  const char* load = "complete";
  // The current navigation already ended (failed, stopped or replaced), so
  // its FINISHED sends no "complete".
  bool load_ended = false;
  laufey_common::WebViewBounds bounds;
  bool visible = true;
  bool focused = false;
  // Why laufey is moving the focus out (kWebViewFocusHidden / Blur).
  const char* focus_reason = nullptr;
  // Forwarded keydowns whose keyup goes to the app too.
  laufey_common::WebViewHeldKeys held_keys;
  // The last URL event, so notify::uri and the back-forward list's changes
  // of one navigation send it once.
  std::string sent_url;
  bool sent_back = false;
  bool sent_forward = false;
  bool url_flush_pending = false;
  // Console events this second (a page can't flood the embedder).
  int64_t console_second = 0;
  int console_count = 0;
  // The page world's last window.open() (the shim's "open" message): WebKitGTK
  // reports a popup's window features only to the view it would create.
  std::string open_url;
  bool open_popup = false;
  // Permission prompts this view has open (closed with it).
  std::vector<GtkWidget*> dialogs;
  // "permissions": "app" (API 59): the requests waiting for
  // webview_permission_respond, by request id (strong references; refused
  // when the main frame navigates or the view closes).
  std::map<uint32_t, WebKitPermissionRequest*> permissions;
  // The origin of the document the main frame committed, and whether a
  // navigation is pending (laufey_committed_origin.h): a permission request
  // names no origin, and the view's URI already names a pending navigation's
  // target while the old document still runs.
  laufey_common::CommittedOriginGate committed;
  // The last keydown the view's handler saw (WebKit re-sends an unhandled
  // one), whether it was reported as unhandled, and the key held down (a
  // press of it again is a repeat).
  guint32 key_time = 0;
  guint key_keyval = 0;
  guint16 key_keycode = 0;
  guint key_state = 0;
  bool key_seen = false;
  bool key_reported = false;
  bool key_repeat = false;
  guint16 held_keycode = 0;
  // Content blocking (API 66): the filters the content manager holds, as
  // Filters() names with the generation they were added at ("" for none).
  std::string content_rules;
  // API 69 state.
  std::string allowed_file_root;
  bool inspectable = false;
  bool cert_bypassed = false;
  std::vector<std::string> last_cert_errors;
  std::string last_media_json;
  bool gpc_applied = false;
  WebKitUserScript* gpc_script = nullptr;
  // API 72 state.
  bool suspended = false;
  bool pre_suspend_muted = false;
  // HTML5 element fullscreen state (enter-fullscreen / leave-fullscreen).
  bool in_element_fullscreen = false;
  bool parent_was_fullscreen = false;
};

void ClearLinuxMprisIfOwned(uint32_t view_id);

struct PartitionPrivacyState {
  bool block_third_party_cookies = false;
  bool global_privacy_control = false;
};

std::map<std::string, PartitionPrivacyState>& PartitionPrivacy() {
  static auto* m = new std::map<std::string, PartitionPrivacyState>();
  return *m;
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
  GTlsCertificate* cert = nullptr;
  std::string host;
  std::string url;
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
    if (p.cert)
      g_object_unref(p.cert);
    WebViewSinks::Instance().Emit(view_id, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
                                  laufey_common::WebViewCertErrorJson(
                                      p.id, "cancelled", "", "", true, {}, {}));
  }
}

std::vector<std::string> ExtractGtlsChainB64(GTlsCertificate* leaf) {
  std::vector<std::string> out;
  for (GTlsCertificate* c = leaf; c != nullptr;
       c = g_tls_certificate_get_issuer(c)) {
    GByteArray* der = nullptr;
    g_object_get(c, "certificate", &der, nullptr);
    if (der && der->data && der->len > 0) {
      out.push_back(laufey_common::WebViewBase64Encode(der->data, der->len));
    }
    if (der)
      g_byte_array_unref(der);
    if (out.size() >= 16)
      break;
  }
  return out;
}

std::vector<std::string> ClassifyGtlsFlags(GTlsCertificateFlags flags) {
  std::vector<std::string> errs;
  if (flags & G_TLS_CERTIFICATE_EXPIRED)
    errs.push_back("expired");
  if (flags & G_TLS_CERTIFICATE_NOT_ACTIVATED)
    errs.push_back("not-yet-valid");
  if (flags & G_TLS_CERTIFICATE_BAD_IDENTITY)
    errs.push_back("hostname-mismatch");
  if (flags & G_TLS_CERTIFICATE_REVOKED)
    errs.push_back("revoked");
  if (flags & G_TLS_CERTIFICATE_UNKNOWN_CA)
    errs.push_back("untrusted-root");
  if (flags & G_TLS_CERTIFICATE_INSECURE)
    errs.push_back("weak-algorithm");
  if ((flags & G_TLS_CERTIFICATE_GENERIC_ERROR) || (flags != 0 && errs.empty()))
    errs.push_back("invalid");
  return errs;
}

std::string HostFromUrl(const std::string& url) {
  size_t pos = url.find("://");
  if (pos == std::string::npos)
    return "";
  pos += 3;
  size_t end = url.find_first_of("/?#:@", pos);
  if (end != std::string::npos && url[end] == '@') {
    pos = end + 1;
    end = url.find_first_of("/?:#", pos);
  }
  if (pos < url.size() && url[pos] == '[') {
    size_t close = url.find(']', pos);
    if (close != std::string::npos)
      return url.substr(pos, close - pos + 1);
  }
  return end == std::string::npos ? url.substr(pos)
                                  : url.substr(pos, end - pos);
}

void ApplyGpcTo(ChildView* v) {
  if (!v || !v->content_manager)
    return;
  bool want = EffectiveGpc(*v);
  if (want == v->gpc_applied)
    return;
  if (want) {
    WebKitUserScript* script = webkit_user_script_new(
        laufey_common::kWebViewGpcScript, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
    webkit_user_content_manager_add_script(v->content_manager, script);
    v->gpc_script = script;
    v->gpc_applied = true;
  } else {
    if (v->gpc_script) {
      webkit_user_script_unref(v->gpc_script);
      v->gpc_script = nullptr;
    }
    v->gpc_applied = false;
  }
}

// What holds a partition's data: a WebKitWebContext over its own website
// data manager in WebKitGTK 4.1, a WebKitNetworkSession in 6.0 (which moved
// the data, cookies and downloads there from the context).
#if LAUFEY_GTK4
typedef WebKitNetworkSession LaufeyPartitionStore;
#else
typedef WebKitWebContext LaufeyPartitionStore;
#endif

void ApplyCookiePolicyToContext(LaufeyPartitionStore* ctx, bool block_3p) {
  if (!ctx)
    return;
#if LAUFEY_GTK4
  WebKitCookieManager* cm = webkit_network_session_get_cookie_manager(ctx);
  if (cm) {
    webkit_cookie_manager_set_accept_policy(
        cm, block_3p ? WEBKIT_COOKIE_POLICY_ACCEPT_NO_THIRD_PARTY
                     : WEBKIT_COOKIE_POLICY_ACCEPT_ALWAYS);
  }
  webkit_network_session_set_itp_enabled(ctx, block_3p ? TRUE : FALSE);
#else
  WebKitWebsiteDataManager* mgr =
      webkit_web_context_get_website_data_manager(ctx);
  if (!mgr)
    return;
  WebKitCookieManager* cm = webkit_website_data_manager_get_cookie_manager(mgr);
  if (cm) {
    webkit_cookie_manager_set_accept_policy(
        cm, block_3p ? WEBKIT_COOKIE_POLICY_ACCEPT_NO_THIRD_PARTY
                     : WEBKIT_COOKIE_POLICY_ACCEPT_ALWAYS);
  }
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  webkit_website_data_manager_set_itp_enabled(mgr, block_3p ? TRUE : FALSE);
#endif
#endif
}

// GTK thread only.
std::map<uint32_t, ChildView>& Views() {
  static auto* views = new std::map<uint32_t, ChildView>();
  return *views;
}

ChildView* Find(uint32_t id) {
  auto it = Views().find(id);
  return it == Views().end() ? nullptr : &it->second;
}

ChildView* FindByWidget(GtkWidget* widget) {
  for (auto& kv : Views()) {
    if (GTK_WIDGET(kv.second.view) == widget)
      return &kv.second;
  }
  return nullptr;
}

gpointer IdData(uint32_t id) {
  return GUINT_TO_POINTER(id);
}

uint32_t DataId(gpointer data) {
  return GPOINTER_TO_UINT(data);
}

std::string Str(const char* s) {
  return s ? std::string(s) : std::string();
}

std::string CurrentUrl(ChildView* v) {
  return Str(webkit_web_view_get_uri(v->view));
}

constexpr int kConsolePerSecond = 200;
constexpr size_t kConsoleMaxBytes = 16 * 1024;
constexpr const char* kConsoleHandler = "__laufeyWebViewConsole";
constexpr const char* kEvalWorld = "laufey-webview";

// Page-world shim: WebKitGTK reports no console messages to the embedder.
// The page can see (and post to) this handler; it carries console text, and
// the URL and geometry of a window.open() call, which only pick the
// disposition of a refused popup's NEW_WINDOW event.
constexpr const char kConsoleShim[] =
    "(() => {"
    " const h = window.webkit && window.webkit.messageHandlers &&"
    "  window.webkit.messageHandlers.__laufeyWebViewConsole;"
    " if (!h) return;"
    " const post = h.postMessage.bind(h);"
    " const text = (args) => Array.prototype.map.call(args, (a) => {"
    "  if (typeof a === 'string') return a;"
    "  try { const s = JSON.stringify(a); return s === undefined ? String(a) "
    ": s; }"
    "  catch (_) { return String(a); } }).join(' ');"
    " for (const level of ['log', 'info', 'warn', 'error', 'debug']) {"
    "  const orig = console[level];"
    "  console[level] = function (...args) {"
    "   try { post({ level, message: text(args) }); } catch (_) {}"
    "   return orig.apply(this, args);"
    "  };"
    " }"
    " window.addEventListener('error', (e) => {"
    "  try { post({ level: 'error', message: String(e.message),"
    "   source: String(e.filename || ''), line: e.lineno | 0 }); } catch (_) "
    "{}"
    " });"
    " const open = window.open;"
    " window.open = function (url, target, features) {"
    "  try {"
    "   const href = url === undefined || url === null || url === '' ?"
    "    'about:blank' : new URL(String(url), document.baseURI).href;"
    "   post({ kind: 'open', url: href, popup:"
    "    /(^|[\\s,])(width|height|left|top|screenx|screeny)\\s*=/i"
    "     .test(String(features || '')) });"
    "  } catch (_) {}"
    "  return open.apply(this, arguments);"
    " };"
    "})();";

void Emit(uint32_t id, int32_t kind, const std::string& detail) {
  WebViewSinks::Instance().Emit(id, kind, detail);
}

void SetLoad(ChildView* v, const char* state, const std::string& url,
             const char* code = nullptr, const std::string& message = "") {
  v->load = state;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_LOAD,
       laufey_common::WebViewLoadJson(state, url, code, message));
}

// Sends the URL event when the URL or the history edges changed; notify::uri
// and the back-forward list report one navigation in pieces, so it waits for
// the burst.
void ScheduleUrlEvent(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || v->url_flush_pending)
    return;
  v->url_flush_pending = true;
  g_idle_add(
      [](gpointer data) -> gboolean {
        uint32_t view_id = DataId(data);
        ChildView* view = Find(view_id);
        if (!view)
          return G_SOURCE_REMOVE;
        view->url_flush_pending = false;
        std::string url = CurrentUrl(view);
        bool back = webkit_web_view_can_go_back(view->view);
        bool forward = webkit_web_view_can_go_forward(view->view);
        if (url == view->sent_url && back == view->sent_back &&
            forward == view->sent_forward)
          return G_SOURCE_REMOVE;
        view->sent_url = url;
        view->sent_back = back;
        view->sent_forward = forward;
        Emit(view_id, LAUFEY_WEBVIEW_EVENT_URL,
             laufey_common::WebViewUrlJson(url, back, forward));
        return G_SOURCE_REMOVE;
      },
      IdData(id));
}

void OpenInBrowser(const std::string& url) {
  if (!laufey_common::IsAllowedWebViewUrl(url))
    return;
  if (laufey_common::ExternalOpenCapture::Instance().Capture(url))
    return;
  g_app_info_launch_default_for_uri(url.c_str(), nullptr, nullptr);
}

// The engine-neutral error code of a failed load, or nullptr for a load that
// ended without failing (a stop, a navigation replaced by another, a
// download, a navigation this view refused).
const char* LoadErrorCode(const GError* error) {
  if (!error)
    return "failed";
  if (error->domain == WEBKIT_NETWORK_ERROR) {
    switch (error->code) {
      case WEBKIT_NETWORK_ERROR_CANCELLED:
        return nullptr;
      case WEBKIT_NETWORK_ERROR_TRANSPORT:
        return "network";
      case WEBKIT_NETWORK_ERROR_UNKNOWN_PROTOCOL:
        return "blocked";
      default:
        return "failed";
    }
  }
  if (error->domain == WEBKIT_POLICY_ERROR) {
    switch (error->code) {
      case WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE:
        return nullptr;
      case WEBKIT_POLICY_ERROR_CANNOT_SHOW_URI:
      case WEBKIT_POLICY_ERROR_CANNOT_USE_RESTRICTED_PORT:
        return "blocked";
      default:
        return "failed";
    }
  }
#if LAUFEY_GTK4
  // (WebKitGTK 6.0 has no plugins; the media player's is the same case.)
  if (error->domain == WEBKIT_MEDIA_ERROR &&
      error->code == WEBKIT_MEDIA_ERROR_WILL_HANDLE_LOAD)
    return nullptr;
#else
  if (error->domain == WEBKIT_PLUGIN_ERROR &&
      error->code == WEBKIT_PLUGIN_ERROR_WILL_HANDLE_LOAD)
    return nullptr;
#endif
  // libsoup's (GIO's) own errors keep their domains.
  if (error->domain == G_RESOLVER_ERROR)
    return "dns";
  if (error->domain == G_TLS_ERROR)
    return "tls";
  if (error->domain == G_IO_ERROR) {
    switch (error->code) {
      case G_IO_ERROR_CANCELLED:
        return nullptr;
      case G_IO_ERROR_HOST_NOT_FOUND:
        return "dns";
      case G_IO_ERROR_CONNECTION_REFUSED:
      case G_IO_ERROR_TIMED_OUT:
      case G_IO_ERROR_HOST_UNREACHABLE:
      case G_IO_ERROR_NETWORK_UNREACHABLE:
      case G_IO_ERROR_BROKEN_PIPE:  // also G_IO_ERROR_CONNECTION_CLOSED
      case G_IO_ERROR_PROXY_FAILED:
      case G_IO_ERROR_PROXY_AUTH_FAILED:
      case G_IO_ERROR_PROXY_NEED_AUTH:
      case G_IO_ERROR_PROXY_NOT_ALLOWED:
        return "network";
      default:
        return "failed";
    }
  }
  return "failed";
}

// --- Partitions
// ---------------------------------------------------------------

// "download-started" of a partition's context (4.1) / network session (6.0).
void OnDownloadStarted(gpointer context, WebKitDownload* download,
                       gpointer data);

// Contexts by partition name: one WebKitWebContext (over its own website
// data manager) per name, so views with the same partition share cookies and
// storage. Kept for the life of the process.
std::map<std::string, LaufeyPartitionStore*>& Contexts() {
  static auto* contexts = new std::map<std::string, LaufeyPartitionStore*>();
  return *contexts;
}

// Persistent partitions live under the app's data directory; without one
// (no LAUFEY_DATA_DIR / LAUFEY_APP_ID) every partition is in memory.
bool HasPersistentRoot() {
  return !laufey_common::AppDataDir().empty();
}

// The data and cache directories of a persistent partition, created; false
// when there is no root or they can't be made (the partition is then kept in
// memory).
bool PartitionDirs(const std::string& partition, std::string* data_dir,
                   std::string* cache_dir) {
  if (!HasPersistentRoot())
    return false;
  std::string root = laufey_common::AppDataSubdir("WebViews");
  if (root.empty())
    return false;
  std::string dir =
      laufey_common::JoinPath(root, laufey_common::PartitionDirName(partition));
  *data_dir = laufey_common::JoinPath(dir, "data");
  *cache_dir = laufey_common::JoinPath(dir, "cache");
  if (!laufey_common::EnsureDirectory(*data_dir) ||
      !laufey_common::EnsureDirectory(*cache_dir)) {
    g_warning(
        "laufey: could not create the web view partition directory "
        "\"%s\"; the partition is kept in memory",
        dir.c_str());
    return false;
  }
  return true;
}

#if LAUFEY_GTK4
// The web context of every child view: not the default one, on which the
// app's URI schemes are registered (a child view's page must not reach
// them), and with no web extension. One serves all partitions: in
// WebKitGTK 6.0 the data is the network session's.
WebKitWebContext* ChildWebContext() {
  static WebKitWebContext* context = webkit_web_context_new();
  return context;
}
#endif

LaufeyPartitionStore* ContextFor(const std::string& partition) {
  auto it = Contexts().find(partition);
  if (it != Contexts().end())
    return it->second;
  std::string data_dir, cache_dir;
  bool persistent = !laufey_common::IsEphemeralPartition(partition) &&
                    PartitionDirs(partition, &data_dir, &cache_dir);
  std::string cookies = laufey_common::JoinPath(data_dir, "cookies.sqlite");
#if LAUFEY_GTK4
  WebKitNetworkSession* context =
      persistent
          ? webkit_network_session_new(data_dir.c_str(), cache_dir.c_str())
          : webkit_network_session_new_ephemeral();
  if (persistent) {
    webkit_cookie_manager_set_persistent_storage(
        webkit_network_session_get_cookie_manager(context), cookies.c_str(),
        WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
  }
#else
  WebKitWebsiteDataManager* manager = nullptr;
  if (persistent) {
    manager = webkit_website_data_manager_new(
        "base-data-directory", data_dir.c_str(), "base-cache-directory",
        cache_dir.c_str(), nullptr);
    webkit_cookie_manager_set_persistent_storage(
        webkit_website_data_manager_get_cookie_manager(manager),
        cookies.c_str(), WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
  } else {
    manager = webkit_website_data_manager_new_ephemeral();
  }
  WebKitWebContext* context =
      webkit_web_context_new_with_website_data_manager(manager);
  g_object_unref(manager);  // the context keeps its own reference
  // Guarantee per-view web process isolation (WebKitGTK 2.40+ default;
  // WebKitGTK 6.0 has only this model and removed the setter).
  webkit_web_context_set_process_model(
      context, WEBKIT_PROCESS_MODEL_MULTIPLE_SECONDARY_PROCESSES);
#endif
  auto pit = PartitionPrivacy().find(partition);
  if (pit != PartitionPrivacy().end())
    ApplyCookiePolicyToContext(context, pit->second.block_third_party_cookies);
  // No URI scheme is registered on it, and no web extension is loaded.
  g_signal_connect(context, "download-started", G_CALLBACK(OnDownloadStarted),
                   nullptr);
  Contexts()[partition] = context;
  return context;
}

// --- Clearing a partition's browsing data (API 65)
// ------------------------------------------------------------------------

// Whether persistent partition `partition` has a directory under the app's
// data directory (PersistentManager's), without creating one.
bool PersistentDirExists(const std::string& partition) {
  if (!HasPersistentRoot())
    return false;
  std::string dir = laufey_common::JoinPath(
      laufey_common::JoinPath(laufey_common::AppDataDir(), "WebViews"),
      laufey_common::PartitionDirName(partition));
  return g_file_test(dir.c_str(), G_FILE_TEST_IS_DIR);
}

// The WebKitWebsiteDataTypes of `kinds`; the kinds this WebKitGTK can't
// clear go into `*unsupported`.
int ClearDataTypes(uint32_t kinds, uint32_t* unsupported) {
  int types = 0;
  if (kinds & LAUFEY_WEBVIEW_CLEAR_COOKIES)
    types |= WEBKIT_WEBSITE_DATA_COOKIES;
  if (kinds & LAUFEY_WEBVIEW_CLEAR_CACHE)
    types |= WEBKIT_WEBSITE_DATA_MEMORY_CACHE | WEBKIT_WEBSITE_DATA_DISK_CACHE;
  if (kinds & LAUFEY_WEBVIEW_CLEAR_STORAGE) {
    types |= WEBKIT_WEBSITE_DATA_SESSION_STORAGE |
             WEBKIT_WEBSITE_DATA_LOCAL_STORAGE |
             WEBKIT_WEBSITE_DATA_INDEXEDDB_DATABASES;
#if WEBKIT_CHECK_VERSION(2, 24, 0)
    types |= WEBKIT_WEBSITE_DATA_DEVICE_ID_HASH_SALT;
#endif
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS) {
#if WEBKIT_CHECK_VERSION(2, 34, 0)
    // The Cache API's storage is the "DOM cache".
    types |= WEBKIT_WEBSITE_DATA_SERVICE_WORKER_REGISTRATIONS |
             WEBKIT_WEBSITE_DATA_DOM_CACHE;
#else
    *unsupported |= LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS;
#endif
  }
  return types;
}

void OnDataCleared(GObject* source, GAsyncResult* result, gpointer data) {
  std::unique_ptr<std::shared_ptr<laufey_common::WebViewClearJoin>> join(
      static_cast<std::shared_ptr<laufey_common::WebViewClearJoin>*>(data));
  GError* error = nullptr;
  std::string message;
  if (!webkit_website_data_manager_clear_finish(
          WEBKIT_WEBSITE_DATA_MANAGER(source), result, &error)) {
    message = error && error->message
                  ? std::string("WebKitGTK could not clear the data: ") +
                        error->message
                  : std::string("WebKitGTK could not clear the data");
  }
  if (error)
    g_error_free(error);
  (*join)->End(message);
}

// --- Content blocking (API 66)
// ------------------------------------------------------------------------

#if LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS

// The compiled filters (strong references; GTK thread only): an installed
// list under its identifier, and its variant for a view's allowed sites
// under "<identifier>#<ContentAllowedSitesKey>".
std::map<std::string, WebKitUserContentFilter*>& Filters() {
  static auto* filters = new std::map<std::string, WebKitUserContentFilter*>();
  return *filters;
}

// Each installed list's JSON, for its variants.
std::map<std::string, std::string>& FilterSources() {
  static auto* sources = new std::map<std::string, std::string>();
  return *sources;
}

std::set<std::string>& PendingFilters() {
  static auto* pending = new std::set<std::string>();
  return *pending;
}

// Bumped whenever a filter is replaced or dropped: views apply again.
uint64_t g_filters_generation = 0;

WebKitUserContentFilterStore* FilterStore() {
  static WebKitUserContentFilterStore* store = nullptr;
  if (store)
    return store;
  std::string dir = laufey_common::AppDataSubdir("ContentFilters");
  if (dir.empty()) {
    if (gchar* tmp = g_dir_make_tmp("laufey-content-filters-XXXXXX", nullptr)) {
      dir = tmp;
      g_free(tmp);
    }
  }
  if (!dir.empty())
    store = webkit_user_content_filter_store_new(dir.c_str());
  return store;
}

std::string FilterStoreId(const std::string& name) {
  std::string id = name;
  std::replace(id.begin(), id.end(), '#', '.');
  return "laufey-content-rules." + id;
}

// `then` gets the filter (a reference it owns) or the error.
using FilterSaved = std::function<void(WebKitUserContentFilter*, GError*)>;

void OnFilterSaved(GObject* source, GAsyncResult* result, gpointer data) {
  std::unique_ptr<FilterSaved> then(static_cast<FilterSaved*>(data));
  GError* error = nullptr;
  WebKitUserContentFilter* filter =
      webkit_user_content_filter_store_save_finish(
          WEBKIT_USER_CONTENT_FILTER_STORE(source), result, &error);
  (*then)(filter, error);
  if (error)
    g_error_free(error);
}

void SaveNamed(const std::string& name, const std::string& source,
               FilterSaved then) {
  WebKitUserContentFilterStore* store = FilterStore();
  if (!store) {
    then(nullptr, nullptr);
    return;
  }
  GBytes* bytes = g_bytes_new(source.data(), source.size());
  webkit_user_content_filter_store_save(store, FilterStoreId(name).c_str(),
                                        bytes, nullptr, OnFilterSaved,
                                        new FilterSaved(std::move(then)));
  g_bytes_unref(bytes);
}

void SetFilter(const std::string& name, WebKitUserContentFilter* filter) {
  auto it = Filters().find(name);
  if (it != Filters().end())
    webkit_user_content_filter_unref(it->second);
  Filters()[name] = filter;
  ++g_filters_generation;
}

void DropNamed(const std::string& name) {
  auto it = Filters().find(name);
  if (it == Filters().end())
    return;
  webkit_user_content_filter_unref(it->second);
  Filters().erase(it);
  ++g_filters_generation;
  if (WebKitUserContentFilterStore* store = FilterStore())
    webkit_user_content_filter_store_remove(store, FilterStoreId(name).c_str(),
                                            nullptr, nullptr, nullptr);
}

void DropVariants(const std::string& identifier) {
  std::string prefix = identifier + "#";
  std::vector<std::string> names;
  for (const auto& [name, filter] : Filters()) {
    if (name.compare(0, prefix.size(), prefix) == 0)
      names.push_back(name);
  }
  for (const std::string& name : names)
    DropNamed(name);
}

void ApplyAll();

void CompileVariant(const std::string& identifier, const std::string& key,
                    const std::vector<std::string>& sites) {
  std::string name = identifier + "#" + key;
  auto source = FilterSources().find(identifier);
  if (source == FilterSources().end() || PendingFilters().count(name))
    return;
  PendingFilters().insert(name);
  SaveNamed(name,
            laufey_common::ContentRulesWithAllowedSites(source->second, sites),
            [name, identifier](WebKitUserContentFilter* filter, GError* error) {
              PendingFilters().erase(name);
              // Replaced or removed meanwhile: a stale variant stays out.
              if (filter && FilterSources().count(identifier)) {
                SetFilter(name, filter);
              } else {
                if (filter)
                  webkit_user_content_filter_unref(filter);
                if (error)
                  g_warning(
                      "laufey: WebKitGTK could not compile a rule list for a "
                      "web view's allowed sites: %s",
                      error->message);
              }
              ApplyAll();
            });
}

// The view's content manager holds the filters ContentRules assigns it now,
// in order: for a view with allowed sites, their variants (until one is
// compiled, the list itself).
void ApplyContentRulesTo(ChildView* v) {
  laufey_common::ContentRules& rules = laufey_common::ContentRules::Instance();
  std::vector<std::string> ids = rules.IdentifiersFor(v->id);
  std::vector<std::string> sites;
  std::string key;
  if (!ids.empty()) {
    sites = rules.AllowedSitesFor(v->id);
    key = laufey_common::ContentAllowedSitesKey(sites);
  }
  std::vector<WebKitUserContentFilter*> filters;
  std::string applied;
  for (const std::string& id : ids) {
    std::string name = id;
    auto it = Filters().end();
    if (!key.empty()) {
      it = Filters().find(id + "#" + key);
      if (it != Filters().end())
        name = id + "#" + key;
      else
        CompileVariant(id, key, sites);
    }
    if (it == Filters().end())
      it = Filters().find(id);
    if (it != Filters().end()) {
      filters.push_back(it->second);
      applied += name + "\n";
    }
  }
  if (!applied.empty())
    applied += std::to_string(g_filters_generation);
  if (applied == v->content_rules)
    return;
  webkit_user_content_manager_remove_all_filters(v->content_manager);
  for (WebKitUserContentFilter* filter : filters)
    webkit_user_content_manager_add_filter(v->content_manager, filter);
  v->content_rules = applied;
}

// Every view applies again; variants no view uses any more are dropped.
void ApplyAll() {
  std::set<std::string> used;
  for (auto& [id, v] : Views()) {
    ApplyContentRulesTo(&v);
    size_t start = 0;
    while (start < v.content_rules.size()) {
      size_t end = v.content_rules.find('\n', start);
      if (end == std::string::npos)
        break;
      used.insert(v.content_rules.substr(start, end - start));
      start = end + 1;
    }
  }
  std::vector<std::string> stale;
  for (const auto& [name, filter] : Filters()) {
    if (name.find('#') != std::string::npos && !used.count(name) &&
        !PendingFilters().count(name))
      stale.push_back(name);
  }
  for (const std::string& name : stale)
    DropNamed(name);
}

#else  // !LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS

void ApplyContentRulesTo(ChildView*) {}
void ApplyAll() {}

#endif  // LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS

// --- Placement
// ------------------------------------------------------------------

constexpr double kMaxCoordinate = 32767;  // GDK / X11 window geometry limit

int ClampCoordinate(double value, double min) {
  return static_cast<int>(std::lround(std::clamp(value, min, kMaxCoordinate)));
}

// The overlay's get-child-position: a child view sits at its bounds, in
// logical GTK pixels (CSS pixels at zoom 1) from the page's top-left corner.
gboolean OnGetChildPosition(GtkOverlay* overlay, GtkWidget* widget,
                            GdkRectangle* allocation, gpointer data) {
  ChildView* v = FindByWidget(widget);
  if (!v)
    return FALSE;  // not a web view: GTK's own placement
  // GTK wants a size request before an allocation.
  GtkRequisition min;
  gtk_widget_get_preferred_size(widget, &min, nullptr);
  (void)data;
  if (v->options.popup_window || v->in_element_fullscreen) {
    // A popup's view, or a child view in HTML5 element fullscreen, fills its
    // window's overlay.
    allocation->x = 0;
    allocation->y = 0;
#if LAUFEY_GTK4
    allocation->width = gtk_widget_get_width(GTK_WIDGET(overlay));
    allocation->height = gtk_widget_get_height(GTK_WIDGET(overlay));
#else
    allocation->width = gtk_widget_get_allocated_width(GTK_WIDGET(overlay));
    allocation->height = gtk_widget_get_allocated_height(GTK_WIDGET(overlay));
#endif
    return TRUE;
  }
  allocation->x = ClampCoordinate(v->bounds.x, -kMaxCoordinate);
  allocation->y = ClampCoordinate(v->bounds.y, -kMaxCoordinate);
  allocation->width = ClampCoordinate(v->bounds.width, 0);
  allocation->height = ClampCoordinate(v->bounds.height, 0);
  return TRUE;
}

void HookOverlay(GtkWidget* overlay) {
  static const char kHooked[] = "laufey-webview-overlay";
  if (g_object_get_data(G_OBJECT(overlay), kHooked))
    return;
  g_object_set_data(G_OBJECT(overlay), kHooked, GINT_TO_POINTER(1));
  g_signal_connect(overlay, "get-child-position",
                   G_CALLBACK(OnGetChildPosition), nullptr);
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

// Gives the window's focus to the page view if the view has it: FOCUS false
// with `reason`. gtk_widget_grab_focus never presents the window.
void ReturnFocusToPage(ChildView* v, const char* reason) {
  if (!gtk_widget_is_focus(GTK_WIDGET(v->view)) && !v->focused)
    return;
  uint32_t id = v->id;
  v->focus_reason = reason;
#if LAUFEY_GTK4
  GtkWidget* page = gtk_overlay_get_child(GTK_OVERLAY(v->overlay));
#else
  GtkWidget* page = gtk_bin_get_child(GTK_BIN(v->overlay));
#endif
  if (page)
    gtk_widget_grab_focus(page);
  if (ChildView* still = Find(id)) {
    if (still->focused)
      NoteFocus(id, false);
    if (ChildView* again = Find(id))
      again->focus_reason = nullptr;
  }
}

// --- Popups
// -----------------------------------------------------------------------

// A link the user asked to open elsewhere (Ctrl held, or the middle
// button): reported as NEW_WINDOW with its tab disposition, whatever
// allowPopups says; true when it was one (nothing loads then). WebKitGTK
// asks about such a click as a NAVIGATION_ACTION for an ordinary link and
// as a NEW_WINDOW_ACTION for a target=_blank one; both come here.
bool EmitLinkClick(ChildView* v, WebKitNavigationAction* action,
                   const std::string& url) {
  if (!action || webkit_navigation_action_get_navigation_type(action) !=
                     WEBKIT_NAVIGATION_TYPE_LINK_CLICKED)
    return false;
  guint modifiers = webkit_navigation_action_get_modifiers(action);
  const char* disposition = laufey_common::WebViewLinkClickDisposition(
      (modifiers & GDK_CONTROL_MASK) != 0, (modifiers & GDK_SHIFT_MASK) != 0,
      webkit_navigation_action_get_mouse_button(action) == 2);
  if (!disposition)
    return false;
  // A URL the view would not load (javascript:, mailto:, ...) opens nowhere.
  if (laufey_common::IsAllowedWebViewNavigation(url))
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
         laufey_common::WebViewNewWindowJson(url, disposition));
  return true;
}

GtkWidget* OpenPopupWindow(ChildView* opener, const std::string& url);

// A popup the page asked for (window.open, a target=_blank link, the
// context menu's "open in new window"): nothing new is created (but under
// "window", the popup's own view in a new window, returned for "create");
// the URL loads here, opens in the browser, or is reported, as the view's
// allowPopups says. A link opened with Ctrl / the middle button is
// EmitLinkClick's.
GtkWidget* HandlePopup(ChildView* v, WebKitNavigationAction* action) {
  WebKitURIRequest* request =
      action ? webkit_navigation_action_get_request(action) : nullptr;
  std::string url =
      Str(request ? webkit_uri_request_get_uri(request) : nullptr);
  if (url.empty())
    url = "about:blank";
  if (EmitLinkClick(v, action, url)) {
    v->open_url.clear();
    v->open_popup = false;
    return nullptr;
  }
  bool popup = !v->open_url.empty() && v->open_url == url && v->open_popup;
  v->open_url.clear();
  v->open_popup = false;
  switch (v->options.popups) {
    case laufey_common::WebViewPopups::kSameView:
      if (laufey_common::IsAllowedWebViewUrl(url))
        webkit_web_view_load_uri(v->view, url.c_str());
      break;
    case laufey_common::WebViewPopups::kBrowser:
      OpenInBrowser(url);
      break;
    case laufey_common::WebViewPopups::kWindow:
      // Only one a user action started (WebKit blocks the others first).
      if (action && webkit_navigation_action_is_user_gesture(action)) {
        if (GtkWidget* opened = OpenPopupWindow(v, url))
          return opened;
      }
      [[fallthrough]];  // none could open: refused as under "deny"
    case laufey_common::WebViewPopups::kDeny:
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
           laufey_common::WebViewNewWindowJson(url, popup));
      break;
  }
  return nullptr;
}

GtkWidget* OnCreate(WebKitWebView* web_view, WebKitNavigationAction* action,
                    gpointer data) {
  if (ChildView* v = Find(DataId(data)))
    return HandlePopup(v, action);
  return nullptr;  // no second web view: the page's window.open() gets null
}

// --- Downloads
// ----------------------------------------------------------------------

bool IsAttachment(WebKitURIResponse* response) {
  SoupMessageHeaders* headers =
      response ? webkit_uri_response_get_http_headers(response) : nullptr;
  const char* value =
      headers ? soup_message_headers_get_one(headers, "Content-Disposition")
              : nullptr;
  return value && g_ascii_strncasecmp(value, "attachment", 10) == 0;
}

std::string DownloadUrl(WebKitDownload* download) {
  WebKitURIResponse* response = webkit_download_get_response(download);
  const char* uri = response ? webkit_uri_response_get_uri(response) : nullptr;
  if (!uri) {
    WebKitURIRequest* request = webkit_download_get_request(download);
    uri = request ? webkit_uri_request_get_uri(request) : nullptr;
  }
  return Str(uri);
}

#if WEBKIT_CHECK_VERSION(2, 40, 0)
// The OS save dialog of a download ("ask", and SAVE_AS under "app").
struct SaveChooser {
  // Runs once with the chosen path, or "" when the dialog was dismissed.
  std::function<void(std::string)> done;
};

void FreeSaveChooser(gpointer data, GClosure*) {
  delete static_cast<SaveChooser*>(data);
}

void OnSaveChooserResponse(GtkNativeDialog* dialog, gint response,
                           gpointer data) {
  auto* chooser = static_cast<SaveChooser*>(data);
  gchar* path = nullptr;
  if (response == GTK_RESPONSE_ACCEPT) {
#if LAUFEY_GTK4
    if (GFile* file = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dialog))) {
      path = g_file_get_path(file);
      g_object_unref(file);
    }
#else
    path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
#endif
  }
  std::string chosen = Str(path);
  g_free(path);
  std::function<void(std::string)> done = std::move(chooser->done);
  chooser->done = nullptr;
  if (done)
    done(chosen);
  g_object_unref(dialog);  // the last reference: frees `chooser` too
}

// Shows the save dialog over `anchor`'s window (none when it has no
// toplevel), seeded with `suggested`, asking before it replaces a file.
// Returns the dialog, which the response drops; CloseSaveChooser drops it
// first without an answer.
GtkFileChooserNative* ShowSaveChooser(GtkWidget* anchor,
                                      const std::string& suggested,
                                      std::function<void(std::string)> done) {
  GtkWidget* toplevel = laufey_gtk::ToplevelOf(anchor);
  GtkWindow* parent =
      toplevel && GTK_IS_WINDOW(toplevel) ? GTK_WINDOW(toplevel) : nullptr;
  GtkFileChooserNative* chooser = gtk_file_chooser_native_new(
      nullptr, parent, GTK_FILE_CHOOSER_ACTION_SAVE, nullptr, nullptr);
#if !LAUFEY_GTK4
  // (GTK 4's chooser always asks.)
  gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(chooser),
                                                 TRUE);
#endif
  gtk_file_chooser_set_current_name(
      GTK_FILE_CHOOSER(chooser),
      suggested.empty() ? "download" : suggested.c_str());
  gtk_native_dialog_set_modal(GTK_NATIVE_DIALOG(chooser), parent != nullptr);
  g_signal_connect_data(chooser, "response", G_CALLBACK(OnSaveChooserResponse),
                        new SaveChooser{std::move(done)}, FreeSaveChooser,
                        static_cast<GConnectFlags>(0));
  gtk_native_dialog_show(GTK_NATIVE_DIALOG(chooser));
  return chooser;
}

// Closes a dialog ShowSaveChooser opened, before it answered: its `done`
// never runs.
void CloseSaveChooser(GtkFileChooserNative* chooser) {
  g_signal_handlers_disconnect_matched(
      chooser, G_SIGNAL_MATCH_FUNC, 0, 0, nullptr,
      reinterpret_cast<gpointer>(OnSaveChooserResponse), nullptr);
  gtk_native_dialog_hide(GTK_NATIVE_DIALOG(chooser));
  g_object_unref(chooser);
}
#endif

// decide-destination of a download "downloads": "ask" let through: the OS
// save dialog. Asynchronous (WebKitGTK 2.40+: returning TRUE without a
// destination holds the download until one is set or it is cancelled).
gboolean OnDecideDestination(WebKitDownload* download,
                             const gchar* suggested_filename, gpointer data) {
#if WEBKIT_CHECK_VERSION(2, 40, 0)
  ChildView* v = Find(DataId(data));
  g_object_ref(download);
  ShowSaveChooser(v ? GTK_WIDGET(v->view) : nullptr, Str(suggested_filename),
                  [download](std::string path) {
                    if (!path.empty()) {
                      // The save dialog asked before replacing a file; WebKit
                      // refuses to replace one unless told.
                      webkit_download_set_allow_overwrite(download, TRUE);
                      webkit_download_set_destination(download, path.c_str());
                    } else {
                      webkit_download_cancel(download);
                    }
                    g_object_unref(download);
                  });
#else
  // An older WebKitGTK can't wait for the dialog's answer: refuse rather
  // than save unasked.
  webkit_download_cancel(download);
#endif
  return TRUE;
}

// --- Downloads the app decides (API 59)
// --------------------------------------------------------------
//
// Under "downloads": "app" each download of the view is held in
// decide-destination (WebKitGTK 2.40+) and reported as "requested"; SAVE
// sets the destination, SAVE_AS shows the save dialog first, CANCEL cancels
// it. WebKitGTK can't pause or resume a download, so canResume is always
// false. The downloads are kept by download id, apart from the views
// (WebKitDownload signals can arrive after the view is gone): a download
// whose last event was sent stays here, silent, until WebKit reports its end,
// so a cancelled one's file is removed even when WebKit was still writing it.

#if LAUFEY_CHILD_WEBVIEW_APP_DOWNLOADS
struct AppDownload {
  uint32_t id = 0;
  uint32_t view_id = 0;
  WebKitDownload* download = nullptr;  // strong reference
  laufey_common::WebViewDownloadPhase phase =
      laufey_common::WebViewDownloadPhase::kRequested;
  // "requested" was sent (decide-destination ran).
  bool requested = false;
  // The last event was sent (or none is owed): control answers INVALID and
  // only the engine's end remains.
  bool ended = false;
  bool completed = false;
  std::string url;
  std::string filename;
  std::string mime_type;
  int64_t total_bytes = -1;
  std::string path;
  GtkFileChooserNative* chooser = nullptr;  // SAVE_AS's dialog while up
  laufey_common::WebViewProgressThrottle throttle;
};

// GTK thread only.
std::map<uint32_t, AppDownload>& AppDownloads() {
  static auto* downloads = new std::map<uint32_t, AppDownload>();
  return *downloads;
}

AppDownload* FindAppDownload(uint32_t id) {
  auto it = AppDownloads().find(id);
  return it == AppDownloads().end() ? nullptr : &it->second;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void EmitDownload(const AppDownload& d, const char* state,
                  int64_t received_bytes, const char* reason = nullptr) {
  laufey_common::WebViewDownloadFields f;
  f.id = d.id;
  f.state = state;
  f.url = d.url;
  f.filename = d.filename;
  f.mime_type = d.mime_type;
  f.total_bytes = d.total_bytes;
  f.received_bytes = received_bytes;
  f.path = d.path;
  if (std::strcmp(state, laufey_common::kWebViewDownloadProgressing) == 0 ||
      std::strcmp(state, laufey_common::kWebViewDownloadInterrupted) == 0)
    f.can_resume = 0;  // WebKitGTK has no resume
  f.reason = reason;
  Emit(d.view_id, LAUFEY_WEBVIEW_EVENT_DOWNLOAD,
       laufey_common::WebViewDownloadJson(f));
}

// Removes what an unfinished download left at `path` (a regular file only:
// never a directory or what a symbolic link points to).
void RemovePartialFile(const std::string& path) {
  if (path.empty())
    return;
  GStatBuf st;
  if (g_lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode))
    g_unlink(path.c_str());
}

// Drops a download for good: its signals, the save dialog, the reference.
void ForgetAppDownload(uint32_t id) {
  auto it = AppDownloads().find(id);
  if (it == AppDownloads().end())
    return;
  AppDownload d = std::move(it->second);
  AppDownloads().erase(it);
  if (d.chooser)
    CloseSaveChooser(d.chooser);
  g_signal_handlers_disconnect_by_data(d.download, IdData(id));
  g_object_unref(d.download);
}

// Ends a download the app (or the view's close) cancelled: "cancelled" now,
// when "requested" was sent, then the engine's cancel; the download stays
// until WebKit reports its end, which removes its file again.
void CancelAppDownload(AppDownload* d) {
  if (d->ended)
    return;
  d->ended = true;
  d->phase = laufey_common::WebViewDownloadPhase::kDone;
  if (d->chooser) {
    GtkFileChooserNative* chooser = d->chooser;
    d->chooser = nullptr;
    CloseSaveChooser(chooser);
  }
  uint32_t id = d->id;
  if (d->requested) {
    EmitDownload(*d, laufey_common::kWebViewDownloadCancelled,
                 static_cast<int64_t>(
                     webkit_download_get_received_data_length(d->download)));
  }
  d = FindAppDownload(id);
  if (!d)
    return;
  RemovePartialFile(d->path);
  webkit_download_cancel(d->download);
}

// SAVE, or SAVE_AS's chosen path: WebKit writes to exactly `path`, replacing
// a regular file there (the app or the dialog asked).
void StartAppDownload(AppDownload* d, const std::string& path) {
  d->path = path;
  d->phase = laufey_common::WebViewDownloadPhase::kProgressing;
  webkit_download_set_allow_overwrite(d->download, TRUE);
  webkit_download_set_destination(d->download, path.c_str());
}

// Held until the app answers (WebKitGTK 2.40+), as "ask" holds it for the
// dialog.
gboolean OnAppDecideDestination(WebKitDownload* download,
                                const gchar* suggested_filename,
                                gpointer data) {
  AppDownload* d = FindAppDownload(DataId(data));
  if (!d || d->ended) {
    webkit_download_cancel(download);
    return TRUE;
  }
  d->url = DownloadUrl(download);
  d->filename = Str(suggested_filename);
  if (d->filename.empty())
    d->filename = laufey_common::UrlFileName(d->url);
  if (WebKitURIResponse* response = webkit_download_get_response(download)) {
    d->mime_type = Str(webkit_uri_response_get_mime_type(response));
    guint64 length = webkit_uri_response_get_content_length(response);
    if (length > 0)
      d->total_bytes = static_cast<int64_t>(length);
  }
  d->requested = true;
  d->phase = laufey_common::WebViewDownloadPhase::kRequested;
  EmitDownload(*d, laufey_common::kWebViewDownloadRequested, 0);
  return TRUE;
}

void OnAppReceivedData(WebKitDownload* download, guint64, gpointer data) {
  AppDownload* d = FindAppDownload(DataId(data));
  if (!d || d->ended ||
      d->phase != laufey_common::WebViewDownloadPhase::kProgressing)
    return;
  if (d->total_bytes < 0) {
    WebKitURIResponse* response = webkit_download_get_response(download);
    guint64 length =
        response ? webkit_uri_response_get_content_length(response) : 0;
    if (length > 0)
      d->total_bytes = static_cast<int64_t>(length);
  }
  if (!d->throttle.Ready(NowMs()))
    return;
  EmitDownload(
      *d, laufey_common::kWebViewDownloadProgressing,
      static_cast<int64_t>(webkit_download_get_received_data_length(download)));
}

// Before "finished" when the download fails (a cancel included).
void OnAppDownloadFailed(WebKitDownload* download, GError* error,
                         gpointer data) {
  uint32_t id = DataId(data);
  AppDownload* d = FindAppDownload(id);
  if (!d)
    return;
  if (!d->ended) {
    d->ended = true;
    d->phase = laufey_common::WebViewDownloadPhase::kDone;
    if (d->requested) {
      int64_t received = static_cast<int64_t>(
          webkit_download_get_received_data_length(download));
      if (error && error->domain == WEBKIT_DOWNLOAD_ERROR &&
          error->code == WEBKIT_DOWNLOAD_ERROR_CANCELLED_BY_USER) {
        EmitDownload(*d, laufey_common::kWebViewDownloadCancelled, received);
      } else {
        const char* reason = laufey_common::kWebViewDownloadReasonFailed;
        if (error && error->domain == WEBKIT_DOWNLOAD_ERROR) {
          if (error->code == WEBKIT_DOWNLOAD_ERROR_NETWORK)
            reason = laufey_common::kWebViewDownloadReasonNetwork;
          else if (error->code == WEBKIT_DOWNLOAD_ERROR_DESTINATION)
            reason = laufey_common::kWebViewDownloadReasonFile;
        }
        EmitDownload(*d, laufey_common::kWebViewDownloadInterrupted, received,
                     reason);
      }
    }
  }
  if ((d = FindAppDownload(id)))
    RemovePartialFile(d->path);
}

// The end of every download, after "failed" for one that failed.
void OnAppDownloadFinished(WebKitDownload* download, gpointer data) {
  uint32_t id = DataId(data);
  AppDownload* d = FindAppDownload(id);
  if (!d)
    return;
  if (!d->ended) {
    d->ended = true;
    d->completed = true;
    d->phase = laufey_common::WebViewDownloadPhase::kDone;
    int64_t size = static_cast<int64_t>(
        webkit_download_get_received_data_length(download));
    GStatBuf st;
    if (!d->path.empty() && g_stat(d->path.c_str(), &st) == 0)
      size = static_cast<int64_t>(st.st_size);
    if (d->requested)
      EmitDownload(*d, laufey_common::kWebViewDownloadCompleted, size);
    d = FindAppDownload(id);
  }
  // Cancelled (or failed) before WebKit stopped writing: nothing stays.
  if (d && !d->completed)
    RemovePartialFile(d->path);
  ForgetAppDownload(id);
}

void StartAppDownloadTracking(ChildView* v, WebKitDownload* download) {
  size_t waiting = 0;
  for (const auto& kv : AppDownloads()) {
    const AppDownload& d = kv.second;
    if (d.view_id == v->id && !d.ended &&
        (d.phase == laufey_common::WebViewDownloadPhase::kRequested ||
         d.phase == laufey_common::WebViewDownloadPhase::kChoosing))
      ++waiting;
  }
  if (waiting >= LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS) {
    std::cerr << "laufey: web view " << v->id << " has "
              << LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS
              << " downloads waiting for the app; another one is cancelled"
              << std::endl;
    webkit_download_cancel(download);
    return;
  }
  uint32_t id = laufey_common::NextWebViewDownloadId();
  AppDownload& d = AppDownloads()[id];
  d.id = id;
  d.view_id = v->id;
  d.download = WEBKIT_DOWNLOAD(g_object_ref(download));
  d.url = DownloadUrl(download);
  gpointer data = IdData(id);
  g_signal_connect(download, "decide-destination",
                   G_CALLBACK(OnAppDecideDestination), data);
  g_signal_connect(download, "received-data", G_CALLBACK(OnAppReceivedData),
                   data);
  g_signal_connect(download, "failed", G_CALLBACK(OnAppDownloadFailed), data);
  g_signal_connect(download, "finished", G_CALLBACK(OnAppDownloadFinished),
                   data);
}

// The view is closing: its downloads that are not done are cancelled
// ("cancelled" before the view's CLOSED).
void CancelAppDownloadsOf(uint32_t view_id) {
  std::vector<uint32_t> ids;
  for (const auto& kv : AppDownloads()) {
    if (kv.second.view_id == view_id && !kv.second.ended)
      ids.push_back(kv.first);
  }
  for (uint32_t id : ids) {
    if (AppDownload* d = FindAppDownload(id))
      CancelAppDownload(d);
  }
}
#else
void CancelAppDownloadsOf(uint32_t) {}
#endif

// Every download of a web view's context: a response the view could not
// show that "ask" or "app" let through (webkit_policy_decision_download), or
// an <a download> link, which WebKit turns into a download on its own.
void OnDownloadStarted(gpointer context, WebKitDownload* download,
                       gpointer data) {
  WebKitWebView* web_view = webkit_download_get_web_view(download);
  ChildView* v = web_view ? FindByWidget(GTK_WIDGET(web_view)) : nullptr;
  if (!v) {
    webkit_download_cancel(download);
    return;
  }
  switch (v->options.downloads) {
    case laufey_common::WebViewDownloads::kAsk:
      g_signal_connect(download, "decide-destination",
                       G_CALLBACK(OnDecideDestination), IdData(v->id));
      return;
    case laufey_common::WebViewDownloads::kApp:
#if LAUFEY_CHILD_WEBVIEW_APP_DOWNLOADS
      StartAppDownloadTracking(v, download);
#else
      // Not reported (CheckWebViewOptionsSupported refuses the option).
      webkit_download_cancel(download);
#endif
      return;
    case laufey_common::WebViewDownloads::kBrowser: {
      std::string url = DownloadUrl(download);
      webkit_download_cancel(download);
      OpenInBrowser(url);
      return;
    }
    case laufey_common::WebViewDownloads::kDeny:
      webkit_download_cancel(download);
      return;
  }
}

// --- Permissions
// --------------------------------------------------------------------

// What a prompt calls the permission, or nullptr for one that is refused
// without asking.
const char* PermissionName(WebKitPermissionRequest* request) {
  if (WEBKIT_IS_GEOLOCATION_PERMISSION_REQUEST(request))
    return "your location";
  if (WEBKIT_IS_NOTIFICATION_PERMISSION_REQUEST(request))
    return "notifications";
  if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(request)) {
    auto* media = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(request);
#if WEBKIT_CHECK_VERSION(2, 34, 0)
    if (webkit_user_media_permission_is_for_display_device(media))
      return "your screen";
#endif
    bool audio = webkit_user_media_permission_is_for_audio_device(media);
    bool video = webkit_user_media_permission_is_for_video_device(media);
    if (audio && video)
      return "your camera and microphone";
    if (video)
      return "your camera";
    if (audio)
      return "your microphone";
    return nullptr;
  }
#if WEBKIT_CHECK_VERSION(2, 28, 0)
  if (WEBKIT_IS_POINTER_LOCK_PERMISSION_REQUEST(request))
    return "pointer lock";
#endif
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  if (WEBKIT_IS_WEBSITE_DATA_ACCESS_PERMISSION_REQUEST(request))
    return "its cookies and site data while embedded";
#endif
  return nullptr;
}

struct PermissionAsk {
  WebKitPermissionRequest* request;
  bool decided = false;
};

void FreePermissionAsk(gpointer data) {
  auto* ask = static_cast<PermissionAsk*>(data);
  if (!ask->decided)
    webkit_permission_request_deny(ask->request);
  g_object_unref(ask->request);
  delete ask;
}

constexpr const char* kPermissionAskKey = "laufey-webview-permission";

void OnPermissionResponse(GtkDialog* dialog, gint response, gpointer) {
  auto* ask = static_cast<PermissionAsk*>(
      g_object_get_data(G_OBJECT(dialog), kPermissionAskKey));
  if (ask && !ask->decided) {
    ask->decided = true;
    if (response == GTK_RESPONSE_ACCEPT)
      webkit_permission_request_allow(ask->request);
    else
      webkit_permission_request_deny(ask->request);
  }
  laufey_gtk::DestroyWindow(GTK_WIDGET(dialog));
}

void OnPermissionDialogDestroy(GtkWidget* dialog, gpointer data) {
  if (ChildView* v = Find(DataId(data))) {
    auto& d = v->dialogs;
    d.erase(std::remove(d.begin(), d.end(), dialog), d.end());
  }
}

// The origin a permission request is reported under: the committed
// document's, "" (refused) while a navigation is pending or before anything
// committed. Never the view's URI.
std::string RequestOrigin(ChildView* v) {
  return v->committed.AttributableOrigin();
}

// --- Permission requests the app answers (API 59)
//
// WebKitGTK says neither which frame asked nor (but for storage access) which
// origin: the request is reported as the committed top-level page's, without
// "frame", and refused while a navigation is pending (RequestOrigin).

// The kWebViewPermission* names of `request`, empty for a kind that is
// refused without asking (as PermissionName refuses it). `origin` is set
// when the request names its own requester (storage access).
std::vector<std::string> AppPermissionNames(WebKitPermissionRequest* request,
                                            std::string* origin) {
  std::vector<std::string> names;
  if (WEBKIT_IS_GEOLOCATION_PERMISSION_REQUEST(request)) {
    names.push_back(laufey_common::kWebViewPermissionGeolocation);
  } else if (WEBKIT_IS_NOTIFICATION_PERMISSION_REQUEST(request)) {
    names.push_back(laufey_common::kWebViewPermissionNotifications);
  } else if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(request)) {
    auto* media = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(request);
#if WEBKIT_CHECK_VERSION(2, 34, 0)
    if (webkit_user_media_permission_is_for_display_device(media)) {
      names.push_back(laufey_common::kWebViewPermissionScreen);
      return names;
    }
#endif
    if (webkit_user_media_permission_is_for_video_device(media))
      names.push_back(laufey_common::kWebViewPermissionCamera);
    if (webkit_user_media_permission_is_for_audio_device(media))
      names.push_back(laufey_common::kWebViewPermissionMicrophone);
  }
#if WEBKIT_CHECK_VERSION(2, 28, 0)
  else if (WEBKIT_IS_POINTER_LOCK_PERMISSION_REQUEST(request)) {
    names.push_back(laufey_common::kWebViewPermissionPointerLock);
  }
#endif
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  else if (WEBKIT_IS_WEBSITE_DATA_ACCESS_PERMISSION_REQUEST(request)) {
    // The embedded site asking for its cookies under this page: a domain,
    // and the Storage Access API is for secure contexts only.
    const char* domain =
        webkit_website_data_access_permission_request_get_requesting_domain(
            WEBKIT_WEBSITE_DATA_ACCESS_PERMISSION_REQUEST(request));
    if (domain && *domain)
      *origin = laufey_common::WebViewOriginOf(std::string("https://") +
                                               domain + "/");
    names.push_back(laufey_common::kWebViewPermissionStorageAccess);
  }
#endif
#if WEBKIT_CHECK_VERSION(2, 42, 0)
  else if (WEBKIT_IS_CLIPBOARD_PERMISSION_REQUEST(request)) {
    // A paste the page started without a user gesture (DOM paste access).
    names.push_back(laufey_common::kWebViewPermissionClipboardRead);
  }
#endif
  // Device info (enumerateDevices' labels) and media key systems are refused
  // without asking, as under "ask".
  return names;
}

gboolean OnAppPermissionRequest(ChildView* v,
                                WebKitPermissionRequest* request) {
  std::string origin;
  std::vector<std::string> names = AppPermissionNames(request, &origin);
  if (names.empty() ||
      v->permissions.size() >= LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS) {
    webkit_permission_request_deny(request);
    return TRUE;
  }
  if (origin.empty())
    origin = RequestOrigin(v);
  if (origin.empty()) {
    webkit_permission_request_deny(request);
    return TRUE;
  }
  laufey_common::WebViewPermissionFields f;
  f.id = laufey_common::NextWebViewPermissionId();
  f.origin = origin;
  f.permissions = std::move(names);
  // Pending while the reference is held and the handler returns TRUE.
  v->permissions[f.id] = WEBKIT_PERMISSION_REQUEST(g_object_ref(request));
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
       laufey_common::WebViewPermissionRequestJson(f));
  return TRUE;
}

// Refuses the view's unanswered requests, each reported "cancelled": its
// main frame navigates, or it closes.
void CancelAppPermissions(uint32_t view_id) {
  ChildView* v = Find(view_id);
  if (!v || v->permissions.empty())
    return;
  std::map<uint32_t, WebKitPermissionRequest*> pending;
  pending.swap(v->permissions);
  for (auto& [id, request] : pending) {
    webkit_permission_request_deny(request);
    g_object_unref(request);
    Emit(view_id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
         laufey_common::WebViewPermissionCancelledJson(id));
  }
}

gboolean OnPermissionRequest(WebKitWebView* web_view,
                             WebKitPermissionRequest* request, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (v && v->options.permissions == laufey_common::WebViewPermissions::kApp)
    return OnAppPermissionRequest(v, request);
  const char* what = PermissionName(request);
  std::string origin = v ? RequestOrigin(v) : std::string();
  if (!v || !what ||
      v->options.permissions != laufey_common::WebViewPermissions::kAsk ||
      origin.empty()) {
    webkit_permission_request_deny(request);
    return TRUE;
  }
  GtkWidget* toplevel = laufey_gtk::ToplevelOf(GTK_WIDGET(web_view));
  GtkWindow* parent =
      toplevel && GTK_IS_WINDOW(toplevel) ? GTK_WINDOW(toplevel) : nullptr;
  GtkWidget* dialog = gtk_message_dialog_new(
      parent, GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_QUESTION,
      GTK_BUTTONS_NONE, "%s wants to use %s", origin.c_str(), what);
  gtk_dialog_add_buttons(GTK_DIALOG(dialog), "_Block", GTK_RESPONSE_REJECT,
                         "_Allow", GTK_RESPONSE_ACCEPT, nullptr);
  gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_REJECT);
  gtk_window_set_modal(GTK_WINDOW(dialog), parent != nullptr);
  auto* ask = new PermissionAsk{
      WEBKIT_PERMISSION_REQUEST(g_object_ref(request)), false};
  // Undecided when the dialog goes (the view closed): refused.
  g_object_set_data_full(G_OBJECT(dialog), kPermissionAskKey, ask,
                         FreePermissionAsk);
  g_signal_connect(dialog, "response", G_CALLBACK(OnPermissionResponse),
                   nullptr);
  g_signal_connect(dialog, "destroy", G_CALLBACK(OnPermissionDialogDestroy),
                   IdData(v->id));
  v->dialogs.push_back(dialog);
  gtk_widget_set_visible(dialog, TRUE);
  return TRUE;
}

// --- Navigation
// -----------------------------------------------------------------------

gboolean OnDecidePolicy(WebKitWebView* web_view, WebKitPolicyDecision* decision,
                        WebKitPolicyDecisionType type, gpointer data) {
  ChildView* v = Find(DataId(data));
  switch (type) {
    case WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION: {
      WebKitNavigationAction* action =
          webkit_navigation_policy_decision_get_navigation_action(
              WEBKIT_NAVIGATION_POLICY_DECISION(decision));
      WebKitURIRequest* request =
          action ? webkit_navigation_action_get_request(action) : nullptr;
      std::string url =
          Str(request ? webkit_uri_request_get_uri(request) : nullptr);
      if (!v ||
          !laufey_common::IsAllowedWebViewNavigationWithFileRoot(
              url, v->allowed_file_root) ||
          EmitLinkClick(v, action, url))
        webkit_policy_decision_ignore(decision);
      else
        webkit_policy_decision_use(decision);
      return TRUE;
    }
    case WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION: {
      WebKitNavigationAction* action =
          webkit_navigation_policy_decision_get_navigation_action(
              WEBKIT_NAVIGATION_POLICY_DECISION(decision));
      if (v && v->options.popups == laufey_common::WebViewPopups::kWindow) {
        // "window": "create" opens it (HandlePopup), unless the user opened
        // the link elsewhere (Ctrl / the middle button).
        WebKitURIRequest* request =
            action ? webkit_navigation_action_get_request(action) : nullptr;
        std::string url =
            Str(request ? webkit_uri_request_get_uri(request) : nullptr);
        if (url.empty())
          url = "about:blank";
        if (EmitLinkClick(v, action, url))
          webkit_policy_decision_ignore(decision);
        else
          webkit_policy_decision_use(decision);
        return TRUE;
      }
      if (v)
        HandlePopup(v, action);
      // Never "create": no second web view.
      webkit_policy_decision_ignore(decision);
      return TRUE;
    }
    case WEBKIT_POLICY_DECISION_TYPE_RESPONSE: {
      auto* response_decision = WEBKIT_RESPONSE_POLICY_DECISION(decision);
      WebKitURIResponse* response =
          webkit_response_policy_decision_get_response(response_decision);
      if (webkit_response_policy_decision_is_mime_type_supported(
              response_decision) &&
          !IsAttachment(response))
        return FALSE;  // shown: WebKit's default
      std::string url =
          Str(response ? webkit_uri_response_get_uri(response) : nullptr);
      auto downloads =
          v ? v->options.downloads : laufey_common::WebViewDownloads::kDeny;
      switch (downloads) {
        case laufey_common::WebViewDownloads::kAsk:
        case laufey_common::WebViewDownloads::kApp:
          webkit_policy_decision_download(decision);
          break;
        case laufey_common::WebViewDownloads::kBrowser:
          webkit_policy_decision_ignore(decision);
          OpenInBrowser(url);
          break;
        case laufey_common::WebViewDownloads::kDeny:
          webkit_policy_decision_ignore(decision);
          break;
      }
      return TRUE;
    }
    default:
      return FALSE;
  }
}

void OnLoadChanged(WebKitWebView* web_view, WebKitLoadEvent event,
                   gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v)
    return;
  switch (event) {
    case WEBKIT_LOAD_STARTED: {
      v->load_ended = false;
      uint32_t id = v->id;
      v->committed.LoadStarted();
      // A new main-frame navigation: the old page's requests go away.
      CancelAppPermissions(id);
      CancelPendingCertErrorsOfView(id);
      v = Find(id);
      if (!v)
        return;
      v->cert_bypassed = false;
      v->last_cert_errors.clear();
      SetLoad(v, "loading", CurrentUrl(v));
      break;
    }
    case WEBKIT_LOAD_REDIRECTED:
      break;
    case WEBKIT_LOAD_COMMITTED: {
      // At commit the URI is the committed document's.
      std::string cur_url = CurrentUrl(v);
      v->committed.Committed(laufey_common::WebViewOriginOf(cur_url));
      SetLoad(v, "interactive", cur_url);
      GTlsCertificate* cert = nullptr;
      GTlsCertificateFlags flags = static_cast<GTlsCertificateFlags>(0);
      if (cur_url.rfind("https://", 0) == 0 ||
          cur_url.rfind("HTTPS://", 0) == 0) {
        webkit_web_view_get_tls_info(web_view, &cert, &flags);
        std::vector<std::string> errs = ClassifyGtlsFlags(flags);
        std::vector<std::string> chain = ExtractGtlsChainB64(cert);
        const char* state =
            (flags != 0 || v->cert_bypassed) ? "broken" : "secure";
        Emit(v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED,
             laufey_common::WebViewSecurityInfoJson(
                 state, "", "", !errs.empty() ? errs : v->last_cert_errors,
                 chain));
      } else if (cur_url.rfind("http://", 0) == 0 ||
                 cur_url.rfind("HTTP://", 0) == 0) {
        Emit(
            v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED,
            laufey_common::WebViewSecurityInfoJson("insecure", "", "", {}, {}));
      } else {
        Emit(v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED,
             laufey_common::WebViewSecurityInfoJson("neutral", "", "", {}, {}));
      }
      // The back-forward list has the entry once the load commits: report
      // the history edges again.
      ScheduleUrlEvent(v->id);
      break;
    }
    case WEBKIT_LOAD_FINISHED:
      // Also after a failed load: the shown document is still the
      // committed one.
      v->committed.LoadSettled();
      if (v->load_ended) {
        // Failed (already reported), or stopped / replaced: no "complete".
        v->load_ended = false;
        if (std::strcmp(v->load, "failed") != 0 &&
            !webkit_web_view_is_loading(web_view))
          v->load = "complete";
        break;
      }
      SetLoad(v, "complete", CurrentUrl(v));
      ScheduleUrlEvent(v->id);
      break;
  }
}

gboolean OnLoadFailed(WebKitWebView* web_view, WebKitLoadEvent event,
                      gchar* failing_uri, GError* error, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v)
    return TRUE;
  v->load_ended = true;
  const char* code = LoadErrorCode(error);
  if (code) {
    std::string url = failing_uri ? failing_uri : CurrentUrl(v);
    SetLoad(v, "failed", url, code, Str(error ? error->message : nullptr));
  }
  // No WebKit error page: the embedder has the event.
  return TRUE;
}

gboolean OnLoadFailedWithTlsErrors(WebKitWebView* web_view, gchar* failing_uri,
                                   GTlsCertificate* certificate,
                                   GTlsCertificateFlags errors, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v)
    return TRUE;
  v->load_ended = true;
  std::string url = failing_uri ? failing_uri : CurrentUrl(v);
  std::vector<std::string> err_list = ClassifyGtlsFlags(errors);
  v->last_cert_errors = err_list;
  if (certificate && CountPendingCertErrorsForView(v->id) <
                         LAUFEY_WEBVIEW_MAX_PENDING_CERT_ERRORS) {
    uint64_t req_id = NextCertErrorId();
    std::string host = HostFromUrl(url);
    PendingCertError p;
    p.id = req_id;
    p.view_id = v->id;
    p.cert = G_TLS_CERTIFICATE(g_object_ref(certificate));
    p.host = host;
    p.url = url;
    PendingCertErrors()[req_id] = std::move(p);
    std::vector<std::string> chain = ExtractGtlsChainB64(certificate);
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
         laufey_common::WebViewCertErrorJson(req_id, "requested", url, host,
                                             true, err_list, chain));
  }
  SetLoad(v, "failed", url, "tls", "the site's certificate is not trusted");
  return TRUE;  // handled: no load-failed follows
}

void OnWebProcessTerminated(WebKitWebView* web_view,
                            WebKitWebProcessTerminationReason reason,
                            gpointer data) {
  if (ChildView* v = Find(DataId(data))) {
    const char* reason_str = "unknown";
    switch (reason) {
      case WEBKIT_WEB_PROCESS_CRASHED:
        reason_str = "crash";
        break;
      case WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT:
        reason_str = "memory";
        break;
#if WEBKIT_CHECK_VERSION(2, 34, 0)
      case WEBKIT_WEB_PROCESS_TERMINATED_BY_API:
        reason_str = "killed";
        break;
#endif
      default:
        break;
    }
    CancelPendingCertErrorsOfView(v->id);
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED,
         laufey_common::WebViewProcessTerminatedJson(reason_str, false, 0));
    SetLoad(v, "failed", CurrentUrl(v), "failed",
            "the page's web content process ended");
  }
}

#if WEBKIT_CHECK_VERSION(2, 34, 0)
void OnIsWebProcessResponsive(GObject* object, GParamSpec*, gpointer data) {
  if (ChildView* v = Find(DataId(data))) {
    gboolean responsive =
        webkit_web_view_get_is_web_process_responsive(WEBKIT_WEB_VIEW(object));
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_RESPONSIVE,
         laufey_common::WebViewResponsiveJson(responsive != FALSE));
  }
}
#endif

void OnMediaChanged(GObject*, GParamSpec*, gpointer data);

void OnTitle(GObject* object, GParamSpec*, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v)
    return;
  std::string title = Str(webkit_web_view_get_title(v->view));
  // A popup's window is titled after its page.
  if (v->options.popup_window)
    laufey_common::SetWebViewPopupWindowTitle(v->window_id, title);
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_TITLE,
       laufey_common::WebViewTitleJson(title));
}

// A popup's page called window.close() (WebKit asks only of a view a script
// opened): the view closes with its window.
void OnClose(WebKitWebView*, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v || !v->options.popup_window)
    return;
  // Not inside the view's own signal: from the loop.
  g_idle_add(
      [](gpointer id) -> gboolean {
        laufey_child_webview_linux::Close(DataId(id));
        return G_SOURCE_REMOVE;
      },
      data);
}

// A popup's view may show: the page's window features place its window, and
// the view takes the keyboard.
void OnReadyToShow(WebKitWebView* web_view, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v || !v->options.popup_window)
    return;
  WebKitWindowProperties* props =
      webkit_web_view_get_window_properties(web_view);
  GdkRectangle geometry = {0, 0, 0, 0};
  if (props)
    webkit_window_properties_get_geometry(props, &geometry);
  laufey_common::WebViewPopupFeatures f;
  // WebKit leaves what the page did not give at 0.
  f.has_width = geometry.width > 0;
  f.width = geometry.width;
  f.has_height = geometry.height > 0;
  f.height = geometry.height;
  f.has_x = f.has_y = geometry.x != 0 || geometry.y != 0;
  f.x = geometry.x;
  f.y = geometry.y;
  if (f.has_width || f.has_height || f.has_x)
    laufey_common::PlaceWebViewPopupWindow(
        v->window_id, laufey_common::WebViewPopupWindowGeometry(f));
  v->visible = true;
  gtk_widget_set_visible(GTK_WIDGET(v->view), TRUE);
  gtk_widget_grab_focus(GTK_WIDGET(v->view));
}

void OnUri(GObject* object, GParamSpec*, gpointer data) {
  ScheduleUrlEvent(DataId(data));
}

void OnBackForwardChanged(WebKitBackForwardList* list,
                          WebKitBackForwardListItem* added, gpointer removed,
                          gpointer data) {
  ScheduleUrlEvent(DataId(data));
}

bool StateHas(guint state, guint mask) {
  return (state & mask) != 0;
}

laufey_common::WebViewKeyFields KeyFields(const KeyPress& event, bool repeat,
                                          bool forwarded) {
  laufey_common::WebViewKeyFields f;
  f.key = laufey_common::GdkKeyvalToKey(event.keyval);
  f.code = laufey_common::GdkKeycodeToCode(event.keycode);
  f.shift_key = StateHas(event.state, GDK_SHIFT_MASK);
  f.ctrl_key = StateHas(event.state, GDK_CONTROL_MASK);
#if LAUFEY_GTK4
  f.alt_key = StateHas(event.state, GDK_ALT_MASK);
  f.meta_key = StateHas(event.state, GDK_META_MASK | GDK_SUPER_MASK);
#else
  f.alt_key = StateHas(event.state, GDK_MOD1_MASK);
  f.meta_key = StateHas(event.state, GDK_MOD4_MASK | GDK_SUPER_MASK);
#endif
  f.repeat = repeat;
  f.forwarded = forwarded;
  return f;
}

// Before WebKit's handler (the window's accelerators already had the key):
// "forwardKeys", or WebKit's re-send of a keydown the page did not handle
// (the same event again, with the same time). True: the key is consumed.
bool HandleKeyPress(ChildView* v, const KeyPress& event) {
  if (v->key_seen && event.time == v->key_time &&
      event.keyval == v->key_keyval && event.keycode == v->key_keycode &&
      event.state == v->key_state) {
    if (!v->key_reported) {
      v->key_reported = true;
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY,
           laufey_common::WebViewKeyJson(
               KeyFields(event, v->key_repeat, false)));
    }
    return false;
  }
  bool repeat = v->held_keycode == event.keycode;
  v->held_keycode = event.keycode;
  v->key_seen = true;
  v->key_reported = false;
  v->key_time = event.time;
  v->key_keyval = event.keyval;
  v->key_keycode = event.keycode;
  v->key_state = event.state;
  v->key_repeat = repeat;
  laufey_common::WebViewKeyFields f = KeyFields(event, repeat, true);
  if (!laufey_common::WebViewKeyMatches(v->options.forward_keys, f.code,
                                        f.alt_key, f.ctrl_key, f.meta_key,
                                        f.shift_key))
    return false;
  v->held_keys.Press(f.code, f.key);
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
  return true;
}

// A held forwarded key's keyup goes to the app (and not to the page, which
// never saw the keydown).
bool HandleKeyRelease(ChildView* v, const KeyPress& event) {
  if (v->held_keycode == event.keycode)
    v->held_keycode = 0;
  laufey_common::WebViewKeyFields f = KeyFields(event, false, true);
  std::string key;
  if (!v->held_keys.Release(f.code, &key))
    return false;
  f.type = "keyup";
  f.key = key;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
  return true;
}

// Before WebKit's handler: the focus (and FOCUS) first, then the click.
void HandleButtonPress(ChildView* v, GtkWidget* widget) {
  if (v->focused)
    return;
  if (!gtk_widget_is_focus(widget))
    gtk_widget_grab_focus(widget);
  NoteFocus(v->id, true);
}

#if LAUFEY_GTK4

// GTK 4: event controllers on the view, in the capture phase (GTK 3's
// signal handlers ran before the widget's own, which is WebKit's).

void OnFocusEnter(GtkEventControllerFocus*, gpointer data) {
  NoteFocus(DataId(data), true);
}

void OnFocusLeave(GtkEventControllerFocus*, gpointer data) {
  NoteFocus(DataId(data), false);
}

KeyPress KeyPressOf(GtkEventControllerKey* controller, guint keyval,
                    guint keycode, GdkModifierType state) {
  return {keyval, keycode, static_cast<unsigned>(state),
          gtk_event_controller_get_current_event_time(
              GTK_EVENT_CONTROLLER(controller))};
}

gboolean OnKeyPressed(GtkEventControllerKey* controller, guint keyval,
                      guint keycode, GdkModifierType state, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v)
    return FALSE;
  return HandleKeyPress(v, KeyPressOf(controller, keyval, keycode, state))
             ? TRUE
             : FALSE;
}

void OnKeyReleased(GtkEventControllerKey* controller, guint keyval,
                   guint keycode, GdkModifierType state, gpointer data) {
  if (ChildView* v = Find(DataId(data)))
    HandleKeyRelease(v, KeyPressOf(controller, keyval, keycode, state));
}

gboolean OnButtonEvent(GtkEventControllerLegacy* controller, GdkEvent* event,
                       gpointer data) {
  if (gdk_event_get_event_type(event) != GDK_BUTTON_PRESS)
    return FALSE;
  if (ChildView* v = Find(DataId(data))) {
    HandleButtonPress(
        v, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller)));
  }
  return FALSE;
}

void ConnectInput(WebKitWebView* view, gpointer data) {
  GtkWidget* widget = GTK_WIDGET(view);
  GtkEventController* focus = gtk_event_controller_focus_new();
  g_signal_connect(focus, "enter", G_CALLBACK(OnFocusEnter), data);
  g_signal_connect(focus, "leave", G_CALLBACK(OnFocusLeave), data);
  gtk_widget_add_controller(widget, focus);
  GtkEventController* keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(OnKeyPressed), data);
  g_signal_connect(keys, "key-released", G_CALLBACK(OnKeyReleased), data);
  gtk_widget_add_controller(widget, keys);
  GtkEventController* buttons = gtk_event_controller_legacy_new();
  gtk_event_controller_set_propagation_phase(buttons, GTK_PHASE_CAPTURE);
  g_signal_connect(buttons, "event", G_CALLBACK(OnButtonEvent), data);
  gtk_widget_add_controller(widget, buttons);
}

#else  // GTK 3

gboolean OnFocusIn(GtkWidget* widget, GdkEventFocus*, gpointer data) {
  NoteFocus(DataId(data), true);
  return FALSE;
}

gboolean OnFocusOut(GtkWidget* widget, GdkEventFocus*, gpointer data) {
  NoteFocus(DataId(data), false);
  return FALSE;
}

KeyPress KeyPressOf(const GdkEventKey* event) {
  return {event->keyval, event->hardware_keycode, event->state, event->time};
}

gboolean OnKeyPress(GtkWidget*, GdkEventKey* event, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v || event->type != GDK_KEY_PRESS)
    return FALSE;
  return HandleKeyPress(v, KeyPressOf(event)) ? TRUE : FALSE;
}

gboolean OnKeyRelease(GtkWidget*, GdkEventKey* event, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v)
    return FALSE;
  return HandleKeyRelease(v, KeyPressOf(event)) ? TRUE : FALSE;
}

gboolean OnButtonPress(GtkWidget* widget, GdkEventButton* event,
                       gpointer data) {
  ChildView* v = Find(DataId(data));
  if (v && event->type == GDK_BUTTON_PRESS)
    HandleButtonPress(v, widget);
  return FALSE;
}

void ConnectInput(WebKitWebView* view, gpointer data) {
  g_signal_connect(view, "focus-in-event", G_CALLBACK(OnFocusIn), data);
  g_signal_connect(view, "focus-out-event", G_CALLBACK(OnFocusOut), data);
  g_signal_connect(view, "key-press-event", G_CALLBACK(OnKeyPress), data);
  g_signal_connect(view, "key-release-event", G_CALLBACK(OnKeyRelease), data);
  g_signal_connect(view, "button-press-event", G_CALLBACK(OnButtonPress), data);
}

#endif  // LAUFEY_GTK4

// --- Console shim
// -------------------------------------------------------------------

std::string StringProperty(JSCValue* object, const char* name) {
  JSCValue* value = jsc_value_object_get_property(object, name);
  std::string result;
  if (value && jsc_value_is_string(value)) {
    gchar* text = jsc_value_to_string(value);
    result = Str(text);
    g_free(text);
  }
  if (value)
    g_object_unref(value);
  return result;
}

#if LAUFEY_GTK4
void OnConsoleMessage(WebKitUserContentManager* manager, JSCValue* body,
                      gpointer data) {
#else
void OnConsoleMessage(WebKitUserContentManager* manager,
                      WebKitJavascriptResult* result, gpointer data) {
#endif
  ChildView* v = Find(DataId(data));
  if (!v)
    return;
#if !LAUFEY_GTK4
  JSCValue* body = webkit_javascript_result_get_js_value(result);
#endif
  if (!body || !jsc_value_is_object(body))
    return;
  int64_t second = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  if (second != v->console_second) {
    v->console_second = second;
    v->console_count = 0;
  }
  if (++v->console_count > kConsolePerSecond)
    return;
  if (StringProperty(body, "kind") == "open") {
    v->open_url = StringProperty(body, "url");
    JSCValue* popup = jsc_value_object_get_property(body, "popup");
    v->open_popup =
        popup && jsc_value_is_boolean(popup) && jsc_value_to_boolean(popup);
    if (popup)
      g_object_unref(popup);
    return;
  }
  std::string level = StringProperty(body, "level");
  std::string text = StringProperty(body, "message");
  if (text.size() > kConsoleMaxBytes)
    text.resize(kConsoleMaxBytes);
  int line_number = 0;
  JSCValue* line = jsc_value_object_get_property(body, "line");
  if (line) {
    if (jsc_value_is_number(line))
      line_number = jsc_value_to_int32(line);
    g_object_unref(line);
  }
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_CONSOLE,
       laufey_common::WebViewConsoleJson(
           level.c_str(), text, StringProperty(body, "source"), line_number));
}

// --- Evaluate and capture
// ---------------------------------------------------------

bool IsCancelled(const GError* error) {
  return error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

#if LAUFEY_CHILD_WEBVIEW_EVALUATE
struct EvalCall {
  laufey_webview_eval_fn callback;
  void* user_data;
  uint32_t view_id;
  std::string script;  // run again without eval under a CSP that refuses it
};

// webkit_web_view_evaluate_javascript's answer: the completion value as JSON
// (undefined / null: null).
void OnEvalWithoutEvalDone(GObject* source, GAsyncResult* res, gpointer data) {
  auto* call = static_cast<EvalCall*>(data);
  GError* error = nullptr;
  JSCValue* value = webkit_web_view_evaluate_javascript_finish(
      WEBKIT_WEB_VIEW(source), res, &error);
  if (error) {
    if (IsCancelled(error)) {
      call->callback(call->user_data, LAUFEY_WEBVIEW_CLOSED,
                     "the web view is closed");
    } else if (g_error_matches(error, WEBKIT_JAVASCRIPT_ERROR,
                               WEBKIT_JAVASCRIPT_ERROR_INVALID_RESULT)) {
      call->callback(call->user_data, LAUFEY_WEBVIEW_NOT_SERIALIZABLE,
                     "the result has no JSON form (under this page's "
                     "Content-Security-Policy a promise is not awaited)");
    } else {
      call->callback(call->user_data, LAUFEY_WEBVIEW_SCRIPT_ERROR,
                     error->message ? error->message : "the script failed");
    }
    g_error_free(error);
  } else if (!value || jsc_value_is_undefined(value) ||
             jsc_value_is_null(value)) {
    call->callback(call->user_data, LAUFEY_WEBVIEW_OK, "null");
  } else {
    gchar* json = jsc_value_to_json(value, 0);
    if (json) {
      call->callback(call->user_data, LAUFEY_WEBVIEW_OK, json);
      g_free(json);
    } else {
      call->callback(call->user_data, LAUFEY_WEBVIEW_NOT_SERIALIZABLE,
                     "the result has no JSON form");
    }
  }
  if (value)
    g_object_unref(value);
  delete call;
}

void OnEvalDone(GObject* source, GAsyncResult* res, gpointer data) {
  auto* call = static_cast<EvalCall*>(data);
  GError* error = nullptr;
  JSCValue* value = webkit_web_view_call_async_javascript_function_finish(
      WEBKIT_WEB_VIEW(source), res, &error);
  if (error) {
    if (IsCancelled(error)) {
      call->callback(call->user_data, LAUFEY_WEBVIEW_CLOSED,
                     "the web view is closed");
    } else {
      call->callback(call->user_data, LAUFEY_WEBVIEW_SCRIPT_ERROR,
                     error->message ? error->message : "the script failed");
    }
    g_error_free(error);
  } else if (!value || !jsc_value_is_string(value)) {
    call->callback(call->user_data, LAUFEY_WEBVIEW_SCRIPT_ERROR,
                   "the script's result could not be read");
  } else {
    gchar* envelope = jsc_value_to_string(value);
    std::string text;
    int32_t status =
        laufey_common::ParseWebViewEvalEnvelope(Str(envelope), &text);
    g_free(envelope);
    ChildView* v = Find(call->view_id);
    if (status == laufey_common::kWebViewEvalBlocked && v) {
      // Nothing ran: the script again, through the engine's own evaluate.
      g_object_unref(value);
      webkit_web_view_evaluate_javascript(
          v->view, call->script.c_str(),
          static_cast<gssize>(call->script.size()), kEvalWorld, nullptr,
          v->cancellable, OnEvalWithoutEvalDone, call);
      return;
    }
    if (status == laufey_common::kWebViewEvalBlocked) {
      status = LAUFEY_WEBVIEW_CLOSED;
      text = "the web view is closed";
    }
    call->callback(call->user_data, status, text.c_str());
  }
  if (value)
    g_object_unref(value);
  delete call;
}
#endif

struct CaptureCall {
  laufey_webview_capture_fn callback;
  void* user_data;
  int32_t format;
  int32_t quality;
  // Output pixels per CSS px (0: device pixels) and the view's CSS size.
  double scale;
  double css_width;
  double css_height;
  // API 72 extended capture options.
  bool full_page = false;
  bool has_clip = false;
  double clip_x = 0;
  double clip_y = 0;
  double clip_w = 0;
  double clip_h = 0;
};

cairo_surface_t* CropSurface(cairo_surface_t* surface, int x, int y, int width,
                             int height) {
  cairo_surface_set_device_scale(surface, 1, 1);
  int sw = cairo_image_surface_get_width(surface);
  int sh = cairo_image_surface_get_height(surface);
  if (sw <= 0 || sh <= 0)
    return nullptr;
  int cx = std::clamp(x, 0, sw - 1);
  int cy = std::clamp(y, 0, sh - 1);
  int cw = std::clamp(width, 1, sw - cx);
  int ch = std::clamp(height, 1, sh - cy);
  cairo_surface_t* out =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cw, ch);
  cairo_t* cr = cairo_create(out);
  cairo_set_source_surface(cr, surface, -cx, -cy);
  cairo_paint(cr);
  cairo_destroy(cr);
  return out;
}

// The snapshot resampled to `width` x `height` pixels (a new surface; the
// caller destroys both).
cairo_surface_t* Rescale(cairo_surface_t* surface, int width, int height) {
  cairo_surface_set_device_scale(surface, 1, 1);
  int sw = cairo_image_surface_get_width(surface);
  int sh = cairo_image_surface_get_height(surface);
  if (sw <= 0 || sh <= 0 || width <= 0 || height <= 0)
    return nullptr;
  cairo_surface_t* out =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  cairo_t* cr = cairo_create(out);
  cairo_scale(cr, static_cast<double>(width) / sw,
              static_cast<double>(height) / sh);
  cairo_set_source_surface(cr, surface, 0, 0);
  cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
  cairo_paint(cr);
  cairo_destroy(cr);
  return out;
}

cairo_status_t AppendBytes(void* closure, const unsigned char* data,
                           unsigned int length) {
  auto* out = static_cast<std::vector<uint8_t>*>(closure);
  out->insert(out->end(), data, data + length);
  return CAIRO_STATUS_SUCCESS;
}

// The snapshot as PNG or JPEG, at its device pixels (WebKit scales the
// surface by the window's scale factor). Empty on failure.
std::vector<uint8_t> Encode(cairo_surface_t* surface, int32_t format,
                            int32_t quality) {
  std::vector<uint8_t> out;
  if (cairo_surface_get_type(surface) != CAIRO_SURFACE_TYPE_IMAGE)
    return out;
  cairo_surface_flush(surface);
  if (format == LAUFEY_WEBVIEW_CAPTURE_PNG) {
    if (cairo_surface_write_to_png_stream(surface, AppendBytes, &out) !=
        CAIRO_STATUS_SUCCESS)
      out.clear();
    return out;
  }
  // gdk_pixbuf_get_from_surface reads `width` x `height` in surface units:
  // read the pixels 1:1.
  cairo_surface_set_device_scale(surface, 1, 1);
  int width = cairo_image_surface_get_width(surface);
  int height = cairo_image_surface_get_height(surface);
  GdkPixbuf* pixbuf =
      width > 0 && height > 0
          ? gdk_pixbuf_get_from_surface(surface, 0, 0, width, height)
          : nullptr;
  if (!pixbuf)
    return out;
  std::string q = std::to_string(std::clamp(quality, 0, 100));
  gchar* buffer = nullptr;
  gsize size = 0;
  if (gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &size, "jpeg", nullptr,
                                "quality", q.c_str(), nullptr) &&
      buffer) {
    out.assign(reinterpret_cast<uint8_t*>(buffer),
               reinterpret_cast<uint8_t*>(buffer) + size);
  }
  g_free(buffer);
  g_object_unref(pixbuf);
  return out;
}

void OnSnapshotDone(GObject* source, GAsyncResult* res, gpointer data) {
  auto* call = static_cast<CaptureCall*>(data);
  GError* error = nullptr;
#if LAUFEY_GTK4
  // 6.0 answers with a GdkTexture: its pixels, as the image surface 4.1
  // answered with.
  cairo_surface_t* surface = nullptr;
  if (GdkTexture* texture = webkit_web_view_get_snapshot_finish(
          WEBKIT_WEB_VIEW(source), res, &error)) {
    int width = gdk_texture_get_width(texture);
    int height = gdk_texture_get_height(texture);
    if (width > 0 && height > 0) {
      surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
      if (cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS) {
        gdk_texture_download(texture, cairo_image_surface_get_data(surface),
                             cairo_image_surface_get_stride(surface));
        cairo_surface_mark_dirty(surface);
        int scale = gtk_widget_get_scale_factor(GTK_WIDGET(source));
        if (scale > 1)
          cairo_surface_set_device_scale(surface, scale, scale);
      } else {
        cairo_surface_destroy(surface);
        surface = nullptr;
      }
    }
    g_object_unref(texture);
  }
#else
  cairo_surface_t* surface =
      webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), res, &error);
#endif
  if (!surface) {
    if (IsCancelled(error)) {
      call->callback(call->user_data, LAUFEY_WEBVIEW_CLOSED, nullptr, 0,
                     "the web view is closed");
    } else {
      std::string message =
          error && error->message ? error->message : "nothing to capture";
      call->callback(call->user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                     message.c_str());
    }
    if (error)
      g_error_free(error);
    delete call;
    return;
  }
  if (cairo_surface_get_type(surface) == CAIRO_SURFACE_TYPE_IMAGE) {
    double sx = 1.0, sy = 1.0;
    cairo_surface_get_device_scale(surface, &sx, &sy);
    if (!(sx > 0.0))
      sx = 1.0;
    if (!(sy > 0.0))
      sy = 1.0;
    if (call->has_clip) {
      int cx = static_cast<int>(std::lround(call->clip_x * sx));
      int cy = static_cast<int>(std::lround(call->clip_y * sy));
      int cw = std::max(1, static_cast<int>(std::lround(call->clip_w * sx)));
      int ch = std::max(1, static_cast<int>(std::lround(call->clip_h * sy)));
      if (cairo_surface_t* cropped = CropSurface(surface, cx, cy, cw, ch)) {
        cairo_surface_destroy(surface);
        surface = cropped;
      }
    }
    if (call->scale > 0) {
      double css_w =
          call->has_clip
              ? call->clip_w
              : (call->full_page ? cairo_image_surface_get_width(surface) / sx
                                 : call->css_width);
      double css_h =
          call->has_clip
              ? call->clip_h
              : (call->full_page ? cairo_image_surface_get_height(surface) / sy
                                 : call->css_height);
      int width = std::max(1, static_cast<int>(css_w * call->scale + 0.5));
      int height = std::max(1, static_cast<int>(css_h * call->scale + 0.5));
      if (cairo_surface_t* scaled = Rescale(surface, width, height)) {
        cairo_surface_destroy(surface);
        surface = scaled;
      }
    }
  }
  std::vector<uint8_t> bytes = Encode(surface, call->format, call->quality);
  cairo_surface_destroy(surface);
  if (bytes.empty()) {
    call->callback(call->user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                   "the image could not be encoded");
  } else {
    call->callback(call->user_data, LAUFEY_WEBVIEW_OK, bytes.data(),
                   bytes.size(), nullptr);
  }
  delete call;
}

}  // namespace

uint32_t Capabilities() {
  uint32_t caps =
      LAUFEY_WEBVIEW_CAP_SUPPORTED | LAUFEY_WEBVIEW_CAP_CAPTURE |
      LAUFEY_WEBVIEW_CAP_Z_ORDER | LAUFEY_WEBVIEW_CAP_PERMISSION_PROMPTS |
      (LAUFEY_WEBVIEW_ENGINE_WEBKITGTK << LAUFEY_WEBVIEW_ENGINE_SHIFT);
#if LAUFEY_CHILD_WEBVIEW_EVALUATE
  caps |= LAUFEY_WEBVIEW_CAP_EVALUATE;
#endif
  // The window's accelerators come first (GtkWindow); OnKeyPress.
  caps |= LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS |
          LAUFEY_WEBVIEW_CAP_FORWARD_KEYS | LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS |
          LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU |
          LAUFEY_WEBVIEW_CAP_KEY_UP | LAUFEY_WEBVIEW_CAP_BLUR |
          LAUFEY_WEBVIEW_CAP_DEVTOOLS | LAUFEY_WEBVIEW_CAP_PRINT;
  if (HasPersistentRoot())
    caps |= LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS;
  // API 59: no LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE (WebKitGTK can't pause or
  // resume a download).
#if LAUFEY_CHILD_WEBVIEW_APP_DOWNLOADS
  caps |= LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS;
#endif
  caps |= LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS;
  // "allowPopups": "window": "create" returns a related view in a window of
  // its own (OpenPopupWindow).
  caps |= LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS;
  // WebKitGTK has no WebAuthn (WebKit bug 205350): the bridge
  // (webauthn_bridge_linux.h) gives pages the app's provider (API 63) and
  // security keys through liblaufey_webauthn.so. No PLATFORM bit: what the
  // provider is, it tells the page itself.
  caps |= laufey_webauthn_gtk::Capabilities();
  // webkit_website_data_manager_clear on the partition's context (API 65).
  caps |= LAUFEY_WEBVIEW_CAP_CLEAR_DATA;
#if LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS
  // WebKitUserContentFilterStore + the views' content managers (API 66).
  caps |= LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING;
#endif
  return caps;
}

uint32_t ContentRuleActions() {
#if LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS
  // WebKit's own content blocker: every action laufey accepts.
  return LAUFEY_CONTENT_RULE_ALL;
#else
  return 0;
#endif
}

void CompileContentRules(
    const std::string& identifier, const std::string& json,
    std::function<void(int32_t, const std::string&)> then) {
#if LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS
  SaveNamed(
      identifier, json,
      [identifier, json, then](WebKitUserContentFilter* filter, GError* error) {
        if (filter) {
          // A new list: its old variants are stale.
          DropVariants(identifier);
          SetFilter(identifier, filter);
          FilterSources()[identifier] = json;
          then(LAUFEY_WEBVIEW_OK, "");
          return;
        }
        bool invalid =
            error && error->domain == WEBKIT_USER_CONTENT_FILTER_ERROR &&
            error->code == WEBKIT_USER_CONTENT_FILTER_ERROR_INVALID_SOURCE;
        std::string why = error && error->message
                              ? std::string(error->message)
                              : std::string("no filter store");
        then(invalid ? LAUFEY_WEBVIEW_INVALID : LAUFEY_WEBVIEW_FAILED,
             "WebKitGTK could not compile the rule list: " + why);
      });
#else
  (void)identifier;
  (void)json;
  then(LAUFEY_WEBVIEW_UNSUPPORTED, "this WebKitGTK has no content filters");
#endif
}

void RemoveContentRules(const std::string& identifier) {
#if LAUFEY_CHILD_WEBVIEW_CONTENT_FILTERS
  FilterSources().erase(identifier);
  DropVariants(identifier);
  DropNamed(identifier);
#else
  (void)identifier;
#endif
  ApplyAll();
}

void ApplyContentRules() {
  ApplyAll();
}

void ClearData(const laufey_common::WebViewClearRequest& request,
               laufey_webview_clear_data_fn done, void* user_data) {
  auto join =
      laufey_common::WebViewClearJoin::Create(request.kinds, done, user_data);
  join->Unsupported(LAUFEY_WEBVIEW_CLEAR_HISTORY,
                    "WebKitGTK keeps visited links outside the website data "
                    "manager, with no API to clear them");
  uint32_t unsupported = 0;
  // WebKitGTK saves no passwords or form autofill: nothing to clear.
  int types = ClearDataTypes(
      join->Remaining() & ~LAUFEY_WEBVIEW_CLEAR_PASSWORDS, &unsupported);
  join->Unsupported(unsupported,
                    "this WebKitGTK (before 2.34) can't clear service workers "
                    "and Cache Storage");
  if (!types) {
    join->Seal();
    return;
  }
  // No context made since launch: an in-memory partition holds nothing; a
  // persistent one is opened only when it is on disk.
  LaufeyPartitionStore* context = nullptr;
  auto it = Contexts().find(request.partition);
  if (it != Contexts().end())
    context = it->second;
  else if (!laufey_common::IsEphemeralPartition(request.partition) &&
           PersistentDirExists(request.partition))
    context = ContextFor(request.partition);
  if (context) {
    GTimeSpan span = laufey_common::WebViewClearTimespanUs(
        request.since_ms, g_get_real_time() / 1000);
    join->Begin();
#if LAUFEY_GTK4
    WebKitWebsiteDataManager* wdm =
        webkit_network_session_get_website_data_manager(context);
#else
    WebKitWebsiteDataManager* wdm =
        webkit_web_context_get_website_data_manager(context);
#endif
    webkit_website_data_manager_clear(
        wdm, static_cast<WebKitWebsiteDataTypes>(types), span, nullptr,
        OnDataCleared,
        new std::shared_ptr<laufey_common::WebViewClearJoin>(join));
  }
  join->Seal();
}

namespace {

// A view's WebKitWebView, set up and recorded under `id` (the sink already
// added) in `overlay`. `related`: the opener of a popup (its web context, so
// its partition, and window.opener), else none.
GtkWindow* ToplevelWindow(ChildView* v) {
  if (!v || !v->view)
    return nullptr;
#if LAUFEY_GTK4
  GtkRoot* root = gtk_widget_get_root(GTK_WIDGET(v->view));
  return (root && GTK_IS_WINDOW(root)) ? GTK_WINDOW(root) : nullptr;
#else
  GtkWidget* tl = gtk_widget_get_toplevel(GTK_WIDGET(v->view));
  return (tl && GTK_IS_WINDOW(tl)) ? GTK_WINDOW(tl) : nullptr;
#endif
}

bool IsGtkWindowFullscreen(GtkWindow* win) {
  if (!win)
    return false;
#if LAUFEY_GTK4
  return gtk_window_is_fullscreen(win) != FALSE;
#else
  GdkWindow* gwin = gtk_widget_get_window(GTK_WIDGET(win));
  return gwin && (gdk_window_get_state(gwin) & GDK_WINDOW_STATE_FULLSCREEN);
#endif
}

gboolean OnEnterFullscreen(WebKitWebView*, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v || !v->view)
    return FALSE;
  GtkWindow* win = ToplevelWindow(v);
  if (!v->in_element_fullscreen) {
    v->parent_was_fullscreen = IsGtkWindowFullscreen(win);
    v->in_element_fullscreen = true;
  }
  if (v->overlay) {
    GtkWidget* widget = GTK_WIDGET(v->view);
#if LAUFEY_GTK4
    gtk_widget_insert_before(widget, v->overlay, nullptr);
#else
    gtk_overlay_reorder_overlay(GTK_OVERLAY(v->overlay), widget, -1);
#endif
  }
  if (win && !v->parent_was_fullscreen)
    gtk_window_fullscreen(win);
  gtk_widget_queue_resize(GTK_WIDGET(v->view));
  return TRUE;
}

gboolean OnLeaveFullscreen(WebKitWebView*, gpointer data) {
  ChildView* v = Find(DataId(data));
  if (!v || !v->view)
    return FALSE;
  if (v->in_element_fullscreen) {
    v->in_element_fullscreen = false;
    bool restore_parent = !v->parent_was_fullscreen;
    v->parent_was_fullscreen = false;
    if (restore_parent) {
      if (GtkWindow* win = ToplevelWindow(v))
        gtk_window_unfullscreen(win);
    }
    gtk_widget_queue_resize(GTK_WIDGET(v->view));
  }
  return TRUE;
}

WebKitWebView* MakeView(uint32_t id, uint32_t window_id, GtkWidget* overlay,
                        WebKitWebView* related, const WebViewOptions& options) {
  WebKitUserContentManager* content_manager = webkit_user_content_manager_new();
  WebKitUserScript* shim = webkit_user_script_new(
      kConsoleShim, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
  webkit_user_content_manager_add_script(content_manager, shim);
  webkit_user_script_unref(shim);
  std::string signal =
      std::string("script-message-received::") + kConsoleHandler;
  g_signal_connect(content_manager, signal.c_str(),
                   G_CALLBACK(OnConsoleMessage), IdData(id));
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  WebKitWebsitePolicies* policies = nullptr;
  if (options.has_autoplay_policy) {
    WebKitAutoplayPolicy ap = WEBKIT_AUTOPLAY_ALLOW;
    switch (options.autoplay_policy) {
      case laufey_common::AutoplayPolicy::Allow:
        ap = WEBKIT_AUTOPLAY_ALLOW;
        break;
      case laufey_common::AutoplayPolicy::UserGesture:
        ap = WEBKIT_AUTOPLAY_DENY;
        break;
      case laufey_common::AutoplayPolicy::NoAudio:
        ap = WEBKIT_AUTOPLAY_ALLOW_WITHOUT_SOUND;
        break;
    }
    policies =
        webkit_website_policies_new_with_policies("autoplay", ap, nullptr);
  }
#endif
#if LAUFEY_GTK4
  webkit_user_content_manager_register_script_message_handler(
      content_manager, kConsoleHandler, nullptr);

  // A popup's view comes from its opener (its network session, context,
  // settings and window.opener) with a content manager of its own. Otherwise
  // the partition's data is its network session; the web context is one of
  // the child views' own, never the app's (ChildWebContext).
  WebKitWebView* view = nullptr;
  if (related) {
    view = policies ? WEBKIT_WEB_VIEW(g_object_new(
                          WEBKIT_TYPE_WEB_VIEW, "related-view", related,
                          "user-content-manager", content_manager,
                          "website-policies", policies, nullptr))
                    : WEBKIT_WEB_VIEW(g_object_new(
                          WEBKIT_TYPE_WEB_VIEW, "related-view", related,
                          "user-content-manager", content_manager, nullptr));
  } else {
    view = policies
               ? WEBKIT_WEB_VIEW(g_object_new(
                     WEBKIT_TYPE_WEB_VIEW, "network-session",
                     ContextFor(options.partition), "web-context",
                     ChildWebContext(), "user-content-manager", content_manager,
                     "website-policies", policies, nullptr))
               : WEBKIT_WEB_VIEW(
                     g_object_new(WEBKIT_TYPE_WEB_VIEW, "network-session",
                                  ContextFor(options.partition), "web-context",
                                  ChildWebContext(), "user-content-manager",
                                  content_manager, nullptr));
  }
#else
  webkit_user_content_manager_register_script_message_handler(content_manager,
                                                              kConsoleHandler);

  // A popup's view comes from its opener (its context, settings and the
  // page's window.opener) with a content manager of its own.
  WebKitWebView* view = nullptr;
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  if (related) {
    view = policies ? WEBKIT_WEB_VIEW(g_object_new(
                          WEBKIT_TYPE_WEB_VIEW, "related-view", related,
                          "user-content-manager", content_manager,
                          "website-policies", policies, nullptr))
                    : WEBKIT_WEB_VIEW(g_object_new(
                          WEBKIT_TYPE_WEB_VIEW, "related-view", related,
                          "user-content-manager", content_manager, nullptr));
  } else {
    view = policies
               ? WEBKIT_WEB_VIEW(g_object_new(
                     WEBKIT_TYPE_WEB_VIEW, "web-context",
                     ContextFor(options.partition), "user-content-manager",
                     content_manager, "website-policies", policies, nullptr))
               : WEBKIT_WEB_VIEW(g_object_new(
                     WEBKIT_TYPE_WEB_VIEW, "web-context",
                     ContextFor(options.partition), "user-content-manager",
                     content_manager, nullptr));
  }
#else
  view = related ? WEBKIT_WEB_VIEW(g_object_new(
                       WEBKIT_TYPE_WEB_VIEW, "related-view", related,
                       "user-content-manager", content_manager, nullptr))
                 : WEBKIT_WEB_VIEW(g_object_new(
                       WEBKIT_TYPE_WEB_VIEW, "web-context",
                       ContextFor(options.partition), "user-content-manager",
                       content_manager, nullptr));
#endif
#endif
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  if (policies)
    g_object_unref(policies);
#endif
  g_object_ref_sink(view);
  if (options.has_background_color) {
    const auto& c = options.background_color;
    GdkRGBA rgba = {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
    webkit_web_view_set_background_color(view, &rgba);
  }
  // WebAuthn for the view's top frame (webauthn_bridge_linux.h).
  laufey_webauthn_gtk::Attach(view, content_manager, window_id, id);
  // The autofill hook (API 67; autofill_bridge_linux.h).
  laufey_autofill_gtk::Attach(view, content_manager, window_id, id,
                              options.partition.c_str());
  // FedCM, the browser role (API 68; fedcm_bridge_linux.h).
  laufey_fedcm_gtk::Attach(view, content_manager, window_id, id,
                           options.partition.c_str());

  WebKitSettings* settings = webkit_web_view_get_settings(view);
  if (!options.user_agent.empty())
    webkit_settings_set_user_agent(settings, options.user_agent.c_str());
  bool initial_inspectable = options.has_inspectable
                                 ? options.inspectable
                                 : laufey_common::LaunchInspectable();
  // Web Inspector follows per-view inspectability or LAUFEY_INSPECTABLE.
  webkit_settings_set_enable_developer_extras(
      settings, initial_inspectable ? TRUE : FALSE);
  // getUserMedia exists (WebKitGTK leaves it off); who may capture is
  // OnPermissionRequest's decision.
  webkit_settings_set_enable_media_stream(settings, TRUE);
  webkit_settings_set_enable_fullscreen(settings, TRUE);
  // "allowPopups": "window": only a popup a user action started opens one.
  if (options.popups == laufey_common::WebViewPopups::kWindow)
    webkit_settings_set_javascript_can_open_windows_automatically(settings,
                                                                  FALSE);

  gpointer data = IdData(id);
  g_signal_connect(view, "decide-policy", G_CALLBACK(OnDecidePolicy), data);
  g_signal_connect(view, "create", G_CALLBACK(OnCreate), data);
  g_signal_connect(view, "load-changed", G_CALLBACK(OnLoadChanged), data);
  g_signal_connect(view, "load-failed", G_CALLBACK(OnLoadFailed), data);
  g_signal_connect(view, "load-failed-with-tls-errors",
                   G_CALLBACK(OnLoadFailedWithTlsErrors), data);
  g_signal_connect(view, "web-process-terminated",
                   G_CALLBACK(OnWebProcessTerminated), data);
#if WEBKIT_CHECK_VERSION(2, 34, 0)
  g_signal_connect(view, "notify::is-web-process-responsive",
                   G_CALLBACK(OnIsWebProcessResponsive), data);
#endif
  g_signal_connect(view, "permission-request", G_CALLBACK(OnPermissionRequest),
                   data);
  g_signal_connect(view, "notify::title", G_CALLBACK(OnTitle), data);
  g_signal_connect(view, "notify::is-playing-audio", G_CALLBACK(OnMediaChanged),
                   data);
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  g_signal_connect(view, "notify::is-muted", G_CALLBACK(OnMediaChanged), data);
#endif
  g_signal_connect(view, "notify::uri", G_CALLBACK(OnUri), data);
  ConnectInput(view, data);
  g_signal_connect(view, "close", G_CALLBACK(OnClose), data);
  g_signal_connect(view, "ready-to-show", G_CALLBACK(OnReadyToShow), data);
  g_signal_connect(view, "enter-fullscreen", G_CALLBACK(OnEnterFullscreen),
                   data);
  g_signal_connect(view, "leave-fullscreen", G_CALLBACK(OnLeaveFullscreen),
                   data);
  g_signal_connect(webkit_web_view_get_back_forward_list(view), "changed",
                   G_CALLBACK(OnBackForwardChanged), data);

  ChildView& v = Views()[id];
  v.id = id;
  v.window_id = window_id;
  v.view = view;
  v.content_manager = content_manager;
  v.overlay = GTK_WIDGET(g_object_ref(overlay));
  v.cancellable = g_cancellable_new();
  v.options = options;
  v.bounds = options.bounds;
  v.visible = options.visible;
  v.inspectable = initial_inspectable;
  v.allowed_file_root = options.read_access_url;
  if (options.has_block_third_party_cookies) {
#if LAUFEY_GTK4
    ApplyCookiePolicyToContext(webkit_web_view_get_network_session(view),
                               options.block_third_party_cookies);
#else
    ApplyCookiePolicyToContext(webkit_web_view_get_context(view),
                               options.block_third_party_cookies);
#endif
  }
  ApplyGpcTo(&v);

  // Content blocking (API 66): the partition's lists before the first load
  // (a popup's: OpenPopupWindow, which knows its opener).
  if (!related) {
    laufey_common::ContentRules::Instance().NoteView(id, options.partition);
    ApplyContentRulesTo(&v);
  }

  HookOverlay(overlay);
#if !LAUFEY_GTK4
  // A gtk_widget_show_all of the window never reveals a hidden view.
  gtk_widget_set_no_show_all(GTK_WIDGET(view), TRUE);
#endif
  gtk_overlay_add_overlay(GTK_OVERLAY(overlay), GTK_WIDGET(view));
  gtk_widget_set_visible(GTK_WIDGET(view), options.visible);
  return view;
}

// The window's GtkOverlay (WebKitGTKBackend's), for a popup's window.
std::function<GtkWidget*(uint32_t)>& OverlayLookup() {
  static auto* lookup = new std::function<GtkWidget*(uint32_t)>();
  return *lookup;
}

}  // namespace

uint32_t Create(uint32_t window_id, void* overlay_ptr,
                const WebViewOptions& options, laufey_webview_event_fn on_event,
                void* user_data, int32_t* status_out) {
  GtkWidget* overlay = static_cast<GtkWidget*>(overlay_ptr);
  if (!overlay || !GTK_IS_OVERLAY(overlay)) {
    *status_out = LAUFEY_WEBVIEW_NO_WINDOW;
    return 0;
  }
  uint32_t id = WebViewSinks::Instance().Add(window_id, on_event, user_data);
  if (!id) {
    *status_out = LAUFEY_WEBVIEW_LIMIT;
    return 0;
  }
  WebKitWebView* view = MakeView(id, window_id, overlay, nullptr, options);
  const std::string& initial_url =
      !options.file_url.empty() ? options.file_url : options.url;
  webkit_web_view_load_uri(view, initial_url.c_str());
  *status_out = LAUFEY_WEBVIEW_OK;
  return id;
}

void SetOverlayLookup(std::function<GtkWidget*(uint32_t window_id)> lookup) {
  OverlayLookup() = std::move(lookup);
}

namespace {

GtkWidget* OpenPopupWindow(ChildView* opener, const std::string& url) {
  if (!laufey_common::IsAllowedWebViewNavigation(url) ||
      !WebViewSinks::Instance().CanAddPopup(opener->id) || !OverlayLookup())
    return nullptr;
  // WebKit tells the page's window features only at ready-to-show
  // (OnReadyToShow places the window then).
  uint32_t window_id = laufey_common::CreateWebViewPopupWindow(
      laufey_common::WebViewPopupGeometry());
  if (!window_id)
    return nullptr;
  GtkWidget* overlay = OverlayLookup()(window_id);
  uint32_t opener_id = opener->id;
  WebKitWebView* related = opener->view;
  uint32_t id =
      overlay ? WebViewSinks::Instance().AddPopup(window_id, opener_id) : 0;
  if (!id) {
    laufey_common::CloseWebViewPopupWindow(window_id);
    return nullptr;
  }
  WebViewOptions options = opener->options;
  options.url = url;
  options.bounds = {};
  options.visible = false;  // until ready-to-show
  options.popup_window = true;
  WebKitWebView* view = MakeView(id, window_id, overlay, related, options);
  // Content blocking (API 66): the opener's own lists and allowed sites, or
  // the partition's lists.
  laufey_common::ContentRules::Instance().NoteView(id, options.partition,
                                                   opener_id);
  if (ChildView* v = Find(id))
    ApplyContentRulesTo(v);
  Emit(opener_id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
       laufey_common::WebViewPopupWindowJson(url, window_id, id));
  // "create" hands WebKit a floating reference; ours (MakeView's) stays.
  return GTK_WIDGET(view);
}

}  // namespace

bool SetBounds(uint32_t id, double x, double y, double width, double height) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->bounds = {x, y, width, height};
  gtk_widget_queue_resize(GTK_WIDGET(v->view));
  return true;
}

bool SetVisible(uint32_t id, bool visible) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->visible = visible;
  GtkWidget* widget = GTK_WIDGET(v->view);
  if (!visible) {
    // The keyboard focus goes back to the page (FOCUS "hidden").
    ReturnFocusToPage(v, laufey_common::kWebViewFocusHidden);
    v = Find(id);
    if (!v)
      return false;
  }
  gtk_widget_set_visible(widget, visible && !v->suspended);
  return true;
}

int32_t Navigate(uint32_t id, const std::string& url) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->allowed_file_root.clear();
  webkit_web_view_load_uri(v->view, url.c_str());
  return LAUFEY_WEBVIEW_OK;
}

bool Command(uint32_t id, int32_t command) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  switch (command) {
    case LAUFEY_WEBVIEW_COMMAND_BACK:
      if (webkit_web_view_can_go_back(v->view))
        webkit_web_view_go_back(v->view);
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FORWARD:
      if (webkit_web_view_can_go_forward(v->view))
        webkit_web_view_go_forward(v->view);
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD:
      webkit_web_view_reload(v->view);
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD_IGNORE_CACHE:
      webkit_web_view_reload_bypass_cache(v->view);
      return true;
    case LAUFEY_WEBVIEW_COMMAND_STOP:
      webkit_web_view_stop_loading(v->view);
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FOCUS: {
      GtkWidget* widget = GTK_WIDGET(v->view);
      if (!v->visible || !gtk_widget_get_mapped(widget))
        return false;
      gtk_widget_grab_focus(widget);
      return true;
    }
    case LAUFEY_WEBVIEW_COMMAND_BLUR:
      ReturnFocusToPage(v, laufey_common::kWebViewFocusBlur);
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
  s.title = Str(webkit_web_view_get_title(v->view));
  s.load = v->load;
  s.can_go_back = webkit_web_view_can_go_back(v->view);
  s.can_go_forward = webkit_web_view_can_go_forward(v->view);
  s.visible = v->visible;
  s.bounds = v->bounds;
  s.z_order = laufey_common::WebViewSinks::Instance().ZOrderOf(id);
  return laufey_common::WebViewStateJson(s);
}

void Evaluate(uint32_t view_id, const std::string& script,
              laufey_webview_eval_fn callback, void* user_data) {
  ChildView* v = Find(view_id);
  if (!v) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, "the web view is closed");
    return;
  }
#if LAUFEY_CHILD_WEBVIEW_EVALUATE
  std::string body = laufey_common::WebViewEvalScript(script);
  webkit_web_view_call_async_javascript_function(
      v->view, body.c_str(), static_cast<gssize>(body.size()), nullptr,
      kEvalWorld, nullptr, v->cancellable, OnEvalDone,
      new EvalCall{callback, user_data, view_id, script});
#else
  callback(user_data, LAUFEY_WEBVIEW_UNSUPPORTED,
           "evaluate needs WebKitGTK 2.40 or later");
#endif
}

void Capture(uint32_t id, int32_t format, int32_t quality, double scale,
             laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, nullptr, 0,
             "the web view is closed");
    return;
  }
  webkit_web_view_get_snapshot(
      v->view, WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE,
      v->cancellable, OnSnapshotDone,
      new CaptureCall{callback, user_data, format, quality, scale,
                      v->bounds.width, v->bounds.height});
}

bool Restack(const std::vector<uint32_t>& bottom_to_top) {
  bool all = true;
  for (uint32_t id : bottom_to_top) {
    ChildView* v = Find(id);
    if (!v || !v->overlay) {
      all = false;
      continue;
    }
    // The last overlay child, drawn above the others.
#if LAUFEY_GTK4
    gtk_widget_insert_before(GTK_WIDGET(v->view), v->overlay, nullptr);
#else
    gtk_overlay_reorder_overlay(GTK_OVERLAY(v->overlay), GTK_WIDGET(v->view),
                                -1);
#endif
  }
  return all;
}

namespace {

bool CloseView(uint32_t id, bool close_popup_window) {
  if (!Find(id))
    return false;
  // Its downloads, permission requests and cert errors end before CLOSED.
  CancelAppDownloadsOf(id);
  CancelAppPermissions(id);
  CancelPendingCertErrorsOfView(id);
  ClearLinuxMprisIfOwned(id);
  auto it = Views().find(id);
  if (it == Views().end())
    return false;
  ChildView v = std::move(it->second);
  Views().erase(it);
  gpointer data = IdData(id);
  // A pending evaluate / capture answers CLOSED (once).
  g_cancellable_cancel(v.cancellable);
  g_object_unref(v.cancellable);
  // Its open prompts close, refused.
  std::vector<GtkWidget*> dialogs = v.dialogs;
  for (GtkWidget* dialog : dialogs)
    laufey_gtk::DestroyWindow(dialog);
  g_signal_handlers_disconnect_by_data(v.view, data);
  g_signal_handlers_disconnect_by_data(
      webkit_web_view_get_back_forward_list(v.view), data);
  g_signal_handlers_disconnect_by_data(v.content_manager, data);
#if LAUFEY_GTK4
  webkit_user_content_manager_unregister_script_message_handler(
      v.content_manager, kConsoleHandler, nullptr);
#else
  webkit_user_content_manager_unregister_script_message_handler(
      v.content_manager, kConsoleHandler);
#endif
  webkit_web_view_stop_loading(v.view);
  if (v.in_element_fullscreen && !v.parent_was_fullscreen) {
    if (GtkWindow* win = ToplevelWindow(&v))
      gtk_window_unfullscreen(win);
  }
  GtkWidget* widget = GTK_WIDGET(v.view);
#if LAUFEY_GTK4
  // Out of the overlay; the reference below is the last (GTK 4 has no
  // gtk_widget_destroy).
  if (gtk_widget_get_parent(widget) == v.overlay)
    gtk_overlay_remove_overlay(GTK_OVERLAY(v.overlay), widget);
#else
  if (gtk_widget_get_parent(widget) == v.overlay)
    gtk_container_remove(GTK_CONTAINER(v.overlay), widget);
  gtk_widget_destroy(widget);
#endif
  if (v.gpc_script) {
    webkit_user_script_unref(v.gpc_script);
    v.gpc_script = nullptr;
  }
  g_object_unref(v.view);
  g_object_unref(v.content_manager);
  g_object_unref(v.overlay);
  WebViewSinks::Instance().Close(id);
  // A popup's window goes with it, unless the window is what is closing.
  if (v.options.popup_window && close_popup_window)
    laufey_common::CloseWebViewPopupWindow(v.window_id);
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
                        const std::string& path) {
  if (!Find(id))
    return LAUFEY_WEBVIEW_CLOSED;
#if LAUFEY_CHILD_WEBVIEW_APP_DOWNLOADS
  AppDownload* d = FindAppDownload(download_id);
  if (!d || d->view_id != id || !d->requested)
    return LAUFEY_WEBVIEW_INVALID;
  auto phase = d->ended ? laufey_common::WebViewDownloadPhase::kDone : d->phase;
  int32_t status = laufey_common::WebViewDownloadAccepts(phase, action, false);
  if (status != LAUFEY_WEBVIEW_OK)
    return status;
  switch (action) {
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE:
      StartAppDownload(d, path);
      return LAUFEY_WEBVIEW_OK;
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS: {
      d->phase = laufey_common::WebViewDownloadPhase::kChoosing;
      ChildView* v = Find(id);
      d->chooser =
          ShowSaveChooser(GTK_WIDGET(v->view),
                          laufey_common::SanitizeDownloadFileName(d->filename),
                          [download_id](std::string chosen) {
                            AppDownload* d = FindAppDownload(download_id);
                            if (!d || d->ended)
                              return;
                            d->chooser = nullptr;  // the response drops it
                            if (chosen.empty())
                              CancelAppDownload(d);
                            else
                              StartAppDownload(d, chosen);
                          });
      return LAUFEY_WEBVIEW_OK;
    }
    case LAUFEY_WEBVIEW_DOWNLOAD_CANCEL:
      CancelAppDownload(d);
      return LAUFEY_WEBVIEW_OK;
  }
  return LAUFEY_WEBVIEW_INVALID;
#else
  return LAUFEY_WEBVIEW_UNSUPPORTED;
#endif
}

int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  auto it = v->permissions.find(request_id);
  if (it == v->permissions.end())
    return LAUFEY_WEBVIEW_INVALID;
  WebKitPermissionRequest* request = it->second;
  v->permissions.erase(it);
  if (allow)
    webkit_permission_request_allow(request);
  else
    webkit_permission_request_deny(request);
  g_object_unref(request);
  return LAUFEY_WEBVIEW_OK;
}

void CloseAllForWindow(uint32_t window_id) {
  std::vector<uint32_t> ids;
  for (const auto& kv : Views()) {
    if (kv.second.window_id == window_id)
      ids.push_back(kv.first);
  }
  for (uint32_t id : ids)
    CloseView(id, false);
}

bool TakeKeyBeforeMenu(GtkWidget* focus, void* event_ptr) {
#if LAUFEY_GTK4
  auto* press = static_cast<const KeyPress*>(event_ptr);
  if (!press)
    return false;
  KeyPress event = *press;
#else
  auto* gdk_event = static_cast<GdkEventKey*>(event_ptr);
  if (!gdk_event || gdk_event->type != GDK_KEY_PRESS)
    return false;
  KeyPress event = KeyPressOf(gdk_event);
#endif
  ChildView* v = nullptr;
  for (GtkWidget* w = focus; w && !v; w = gtk_widget_get_parent(w))
    v = FindByWidget(w);
  if (!v)
    return false;
  bool repeat = v->held_keycode == event.keycode;
  laufey_common::WebViewKeyFields f = KeyFields(event, repeat, true);
  if (!laufey_common::WebViewKeyMatchesBeforeMenu(v->options.forward_keys,
                                                  f.code, f.alt_key, f.ctrl_key,
                                                  f.meta_key, f.shift_key))
    return false;
  v->held_keycode = event.keycode;
  v->held_keys.Press(f.code, f.key);
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
  return true;
}

bool OwnsWidget(GtkWidget* widget) {
  for (GtkWidget* w = widget; w; w = gtk_widget_get_parent(w)) {
    if (FindByWidget(w))
      return true;
  }
  return false;
}

#if LAUFEY_GTK4
bool OwnsPointerEvent(GtkWidget* window, void* event_ptr) {
  GdkEvent* event = static_cast<GdkEvent*>(event_ptr);
  double x = 0, y = 0;
  if (!event || !gdk_event_get_position(event, &x, &y))
    return false;
  // The event's position is the surface's: into the window widget's.
  double nx = 0, ny = 0;
  gtk_native_get_surface_transform(GTK_NATIVE(window), &nx, &ny);
  x -= nx;
  y -= ny;
  for (auto& kv : Views()) {
    GtkWidget* view = GTK_WIDGET(kv.second.view);
    if (!kv.second.visible || !gtk_widget_get_mapped(view) ||
        laufey_gtk::ToplevelOf(view) != window)
      continue;
    double vx = 0, vy = 0;
    if (!gtk_widget_translate_coordinates(window, view, x, y, &vx, &vy))
      continue;
    if (vx >= 0 && vy >= 0 && vx < gtk_widget_get_width(view) &&
        vy < gtk_widget_get_height(view))
      return true;
  }
  return false;
}
#else
bool OwnsPointerEvent(GtkWidget* window, void* event_ptr) {
  GdkEvent* event = static_cast<GdkEvent*>(event_ptr);
  double x = 0, y = 0;
  if (!event || !gdk_event_get_coords(event, &x, &y))
    return false;
  // Into the toplevel's coordinates: the event's are its own GdkWindow's.
  GdkWindow* top = gtk_widget_get_window(window);
  for (GdkWindow* w = event->any.window; w && w != top;
       w = gdk_window_get_parent(w)) {
    double px = x, py = y;
    gdk_window_coords_to_parent(w, x, y, &px, &py);
    x = px;
    y = py;
  }
  for (auto& kv : Views()) {
    GtkWidget* view = GTK_WIDGET(kv.second.view);
    if (!kv.second.visible || !gtk_widget_get_mapped(view) ||
        gtk_widget_get_toplevel(view) != window)
      continue;
    int vx = 0, vy = 0;
    if (!gtk_widget_translate_coordinates(window, view, static_cast<int>(x),
                                          static_cast<int>(y), &vx, &vy))
      continue;
    if (vx >= 0 && vy >= 0 && vx < gtk_widget_get_allocated_width(view) &&
        vy < gtk_widget_get_allocated_height(view))
      return true;
  }
  return false;
}
#endif

// --- API 69 implementations -------------------------------------------------

int32_t OpenDevTools(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->inspectable)
    return LAUFEY_WEBVIEW_NOT_ALLOWED;
  WebKitWebInspector* inspector = webkit_web_view_get_inspector(v->view);
  if (!inspector)
    return LAUFEY_WEBVIEW_UNSUPPORTED;
  webkit_web_inspector_show(inspector);
  return LAUFEY_WEBVIEW_OK;
}

bool Print(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || !webkit_web_view_get_uri(v->view))
    return false;
  WebKitPrintOperation* op = webkit_print_operation_new(v->view);
  GtkWidget* toplevel = laufey_gtk::ToplevelOf(GTK_WIDGET(v->view));
  GtkWindow* parent =
      toplevel && GTK_IS_WINDOW(toplevel) ? GTK_WINDOW(toplevel) : nullptr;
  webkit_print_operation_run_dialog(op, parent);
  g_object_unref(op);
  return true;
}

uint32_t CapabilitiesEx() {
  uint32_t caps =
      LAUFEY_WEBVIEW_CAP_EX_FILE_URL | LAUFEY_WEBVIEW_CAP_EX_TLS_INFO |
      LAUFEY_WEBVIEW_CAP_EX_CERT_ERROR |
      LAUFEY_WEBVIEW_CAP_EX_PROCESS_LIFECYCLE |
      LAUFEY_WEBVIEW_CAP_EX_THIRD_PARTY_COOKIES | LAUFEY_WEBVIEW_CAP_EX_GPC_JS |
      LAUFEY_WEBVIEW_CAP_EX_INSPECTABLE | LAUFEY_WEBVIEW_CAP_EX_PRINT_TO_PDF |
      LAUFEY_WEBVIEW_CAP_EX_SUSPEND | LAUFEY_WEBVIEW_CAP_EX_CAPTURE_FULL_PAGE |
      LAUFEY_WEBVIEW_CAP_EX_CAPTURE_CLIP |
      LAUFEY_WEBVIEW_CAP_EX_ISOLATED_PROCESS |
      LAUFEY_WEBVIEW_CAP_EX_MEDIA_SESSION |
      LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR |
      LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL;
#if WEBKIT_CHECK_VERSION(2, 34, 0)
  caps |= LAUFEY_WEBVIEW_CAP_EX_PROCESS_RESPONSIVE;
#endif
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  caps |= LAUFEY_WEBVIEW_CAP_EX_MEDIA_CONTROLS |
          LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY;
#endif
#if WEBKIT_CHECK_VERSION(2, 42, 0)
  caps |= LAUFEY_WEBVIEW_CAP_EX_COOKIES;
#endif
  return caps;
}

int32_t LoadFile(uint32_t id, const std::string& file_url,
                 const std::string& read_access_url) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->allowed_file_root = read_access_url;
  webkit_web_view_load_uri(v->view, file_url.c_str());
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
    GTlsCertificate* cert = nullptr;
    GTlsCertificateFlags flags = static_cast<GTlsCertificateFlags>(0);
    webkit_web_view_get_tls_info(v->view, &cert, &flags);
    std::vector<std::string> errs = ClassifyGtlsFlags(flags);
    std::vector<std::string> chain = ExtractGtlsChainB64(cert);
    const char* state = (flags != 0 || v->cert_bypassed) ? "broken" : "secure";
    json = laufey_common::WebViewSecurityInfoJson(
        state, "", "", !errs.empty() ? errs : v->last_cert_errors, chain);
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
  if (allow && p.cert && !p.host.empty()) {
#if LAUFEY_GTK4
    WebKitNetworkSession* session =
        webkit_web_view_get_network_session(v->view);
    webkit_network_session_allow_tls_certificate_for_host(session, p.cert,
                                                          p.host.c_str());
#else
    WebKitWebContext* ctx = webkit_web_view_get_context(v->view);
    webkit_web_context_allow_tls_certificate_for_host(ctx, p.cert,
                                                      p.host.c_str());
#endif
    v->cert_bypassed = true;
    if (!p.url.empty())
      webkit_web_view_load_uri(v->view, p.url.c_str());
  }
  if (p.cert)
    g_object_unref(p.cert);
  return LAUFEY_WEBVIEW_OK;
}

int32_t TerminateProcess(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
#if WEBKIT_CHECK_VERSION(2, 34, 0)
  webkit_web_view_terminate_web_process(v->view);
  return LAUFEY_WEBVIEW_OK;
#else
  return LAUFEY_WEBVIEW_UNSUPPORTED;
#endif
}

int32_t GetProcessInfo(uint32_t id, laufey_webview_eval_fn callback,
                       void* user_data) {
  if (!Find(id))
    return LAUFEY_WEBVIEW_CLOSED;
  // WebKitGTK does not expose per-view web process PIDs via public API.
  std::string json = laufey_common::WebViewProcessInfoJson(false, 0, false, 0);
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

  auto ctx_it = Contexts().find(partition);
  if (ctx_it != Contexts().end())
    ApplyCookiePolicyToContext(ctx_it->second, state.block_third_party_cookies);
  for (auto& [vid, v] : Views()) {
    if (v.options.partition == partition)
      ApplyGpcTo(&v);
  }
  callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetInspectable(uint32_t id, bool inspectable) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->inspectable = inspectable;
  WebKitSettings* settings = webkit_web_view_get_settings(v->view);
  webkit_settings_set_enable_developer_extras(settings,
                                              inspectable ? TRUE : FALSE);
  if (!inspectable) {
    WebKitWebInspector* inspector = webkit_web_view_get_inspector(v->view);
    if (inspector)
      webkit_web_inspector_close(inspector);
  }
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsInspectable(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return -1;
  return v->inspectable ? 1 : 0;
}

namespace {

struct ChildPdfData {
  laufey_webview_capture_fn callback;
  void* user_data;
  std::string output_path;
  bool failed = false;
  std::string error_msg;
};

void OnChildPdfFailed(WebKitPrintOperation*, GError* err, gpointer user_data) {
  auto* d = static_cast<ChildPdfData*>(user_data);
  d->failed = true;
  d->error_msg =
      (err && err->message) ? err->message : "WebKitPrintOperation failed";
}

void OnChildPdfFinished(WebKitPrintOperation* op, gpointer user_data) {
  auto* d = static_cast<ChildPdfData*>(user_data);
  if (d->failed) {
    d->callback(d->user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                d->error_msg.c_str());
  } else {
    std::ifstream ifs(d->output_path, std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                               std::istreambuf_iterator<char>());
    if (bytes.empty()) {
      d->callback(d->user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                  "PDF output was empty");
    } else {
      d->callback(d->user_data, LAUFEY_WEBVIEW_OK, bytes.data(), bytes.size(),
                  nullptr);
    }
  }
  unlink(d->output_path.c_str());
  g_object_unref(op);
  delete d;
}

struct ChildPdfPrinterSearch {
  uint32_t view_id;
  laufey_common::WebViewPdfOptions opts;
  laufey_webview_capture_fn callback;
  void* user_data;
  std::string printer;
  guint timeout_id = 0;
  bool settled = false;
};

void RunChildPdfOnPrinter(uint32_t view_id,
                          const laufey_common::WebViewPdfOptions& opts,
                          const std::string& printer,
                          laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(view_id);
  if (!v || !v->view) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, nullptr, 0, "view closed");
    return;
  }
  if (!webkit_web_view_get_uri(v->view)) {
    callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
             "nothing has been loaded in the view yet");
    return;
  }
  gchar* tmp_path = nullptr;
  GError* tmp_err = nullptr;
  int fd = g_file_open_tmp("laufey-wv-pdf-XXXXXX", &tmp_path, &tmp_err);
  if (fd < 0) {
    callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
             (tmp_err && tmp_err->message) ? tmp_err->message
                                           : "failed to create temp file");
    if (tmp_err)
      g_error_free(tmp_err);
    return;
  }
  close(fd);
  gchar* uri = g_filename_to_uri(tmp_path, nullptr, nullptr);
  std::string path_str = tmp_path;
  g_free(tmp_path);
  if (!uri) {
    unlink(path_str.c_str());
    callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
             "invalid temp file path");
    return;
  }

  GtkPrintSettings* settings = gtk_print_settings_new();
  gtk_print_settings_set_printer(settings, printer.c_str());
  gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_OUTPUT_URI, uri);
  gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_OUTPUT_FILE_FORMAT,
                         "pdf");
  gtk_print_settings_set_scale(settings, opts.scale * 100.0);
  g_free(uri);

  GtkPageSetup* setup = gtk_page_setup_new();
  gtk_page_setup_set_orientation(setup, opts.landscape
                                            ? GTK_PAGE_ORIENTATION_LANDSCAPE
                                            : GTK_PAGE_ORIENTATION_PORTRAIT);
  GtkPaperSize* paper =
      gtk_paper_size_new_custom("custom", "custom", opts.paper_width_in,
                                opts.paper_height_in, GTK_UNIT_INCH);
  gtk_page_setup_set_paper_size(setup, paper);
  gtk_paper_size_free(paper);
  gtk_page_setup_set_top_margin(setup, opts.margin_top_in, GTK_UNIT_INCH);
  gtk_page_setup_set_bottom_margin(setup, opts.margin_bottom_in, GTK_UNIT_INCH);
  gtk_page_setup_set_left_margin(setup, opts.margin_left_in, GTK_UNIT_INCH);
  gtk_page_setup_set_right_margin(setup, opts.margin_right_in, GTK_UNIT_INCH);

  auto* d = new ChildPdfData{callback, user_data, path_str, false, ""};
  WebKitPrintOperation* op = webkit_print_operation_new(v->view);
  webkit_print_operation_set_print_settings(op, settings);
  webkit_print_operation_set_page_setup(op, setup);
  g_object_unref(settings);
  g_object_unref(setup);
  g_signal_connect(op, "failed", G_CALLBACK(OnChildPdfFailed), d);
  g_signal_connect(op, "finished", G_CALLBACK(OnChildPdfFinished), d);
  webkit_print_operation_print(op);
}

gboolean FindChildPdfPrinter(GtkPrinter* printer, gpointer data) {
  auto* s = static_cast<ChildPdfPrinterSearch*>(data);
  if (gtk_printer_accepts_pdf(printer) &&
      g_strcmp0(gtk_printer_get_name(printer), "Print to File") == 0) {
    s->printer = gtk_printer_get_name(printer);
    return TRUE;
  }
  if (s->printer.empty() && gtk_printer_accepts_pdf(printer)) {
    const char* name = gtk_printer_get_name(printer);
    if (name)
      s->printer = name;
  }
  return FALSE;
}

void ChildPdfSearchDone(gpointer data) {
  auto* s = static_cast<ChildPdfPrinterSearch*>(data);
  if (s->timeout_id) {
    g_source_remove(s->timeout_id);
    s->timeout_id = 0;
  }
  if (!s->settled) {
    s->settled = true;
    std::string p = s->printer.empty() ? "Print to File" : s->printer;
    RunChildPdfOnPrinter(s->view_id, s->opts, p, s->callback, s->user_data);
  }
  delete s;
}

gboolean ChildPdfSearchTimeout(gpointer data) {
  auto* s = static_cast<ChildPdfPrinterSearch*>(data);
  s->timeout_id = 0;
  if (!s->settled) {
    s->settled = true;
    std::string p = s->printer.empty() ? "Print to File" : s->printer;
    RunChildPdfOnPrinter(s->view_id, s->opts, p, s->callback, s->user_data);
  }
  return G_SOURCE_REMOVE;
}

}  // namespace

int32_t PrintToPdf(uint32_t id, const laufey_common::WebViewPdfOptions& opts,
                   laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!webkit_web_view_get_uri(v->view))
    return LAUFEY_WEBVIEW_FAILED;
  auto* s = new ChildPdfPrinterSearch{id, opts, callback, user_data, ""};
  s->timeout_id = g_timeout_add(5000, ChildPdfSearchTimeout, s);
  gtk_enumerate_printers(FindChildPdfPrinter, s, ChildPdfSearchDone, FALSE);
  return LAUFEY_WEBVIEW_OK;
}

// --- API 71 Wave 2: Media controls (WebKitGTK) ------------------------------

namespace {

laufey_common::WebViewMediaStateFields BuildLinuxMediaState(ChildView* v) {
  laufey_common::WebViewMediaStateFields f;
  if (!v || !v->view)
    return f;
  f.playing = webkit_web_view_is_playing_audio(v->view) != FALSE;
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  f.muted = webkit_web_view_get_is_muted(v->view) != FALSE;
#endif
  f.audible = f.playing && !f.muted;
  const gchar* title = webkit_web_view_get_title(v->view);
  if (title)
    f.title = title;
  return f;
}

void EmitLinuxMediaState(ChildView* v, bool force = false) {
  if (!v)
    return;
  std::string json =
      laufey_common::WebViewMediaStateJson(BuildLinuxMediaState(v));
  if (!force && json == v->last_media_json)
    return;
  v->last_media_json = json;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_STATE, json);
}

void OnMediaChanged(GObject*, GParamSpec*, gpointer data) {
  if (ChildView* v = Find(static_cast<uint32_t>(GPOINTER_TO_UINT(data))))
    EmitLinuxMediaState(v);
}

}  // namespace

int32_t SetMuted(uint32_t id, bool muted) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  webkit_web_view_set_is_muted(v->view, muted ? TRUE : FALSE);
  EmitLinuxMediaState(v, true);
  return LAUFEY_WEBVIEW_OK;
#else
  (void)muted;
  return LAUFEY_WEBVIEW_UNSUPPORTED;
#endif
}

int32_t IsMuted(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return -1;
#if WEBKIT_CHECK_VERSION(2, 30, 0)
  return webkit_web_view_get_is_muted(v->view) ? 1 : 0;
#else
  return -1;
#endif
}

int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
  std::string json =
      laufey_common::WebViewMediaStateJson(BuildLinuxMediaState(v));
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

// --- API 72: suspend, capture_ex, cookies & Linux MPRIS2 Now Playing --------

int32_t SetSuspended(uint32_t id, bool suspended,
                     laufey_webview_eval_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
  if (suspended && !v->suspended) {
    v->suspended = true;
    ReturnFocusToPage(v, laufey_common::kWebViewFocusHidden);
    v = Find(id);
    if (!v || !v->view)
      return LAUFEY_WEBVIEW_CLOSED;
    gtk_widget_set_visible(GTK_WIDGET(v->view), FALSE);
#if WEBKIT_CHECK_VERSION(2, 30, 0)
    v->pre_suspend_muted = webkit_web_view_get_is_muted(v->view) != FALSE;
    webkit_web_view_set_is_muted(v->view, TRUE);
#endif
  } else if (!suspended && v->suspended) {
    v->suspended = false;
    gtk_widget_set_visible(GTK_WIDGET(v->view), v->visible ? TRUE : FALSE);
#if WEBKIT_CHECK_VERSION(2, 30, 0)
    webkit_web_view_set_is_muted(v->view, v->pre_suspend_muted ? TRUE : FALSE);
#endif
  }
  std::string json = laufey_common::WebViewSuspendedJson(v->suspended);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsSuspended(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return -1;
  return v->suspended ? 1 : 0;
}

int32_t CaptureEx(uint32_t id, const laufey_common::WebViewCaptureOptions& opts,
                  laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
  WebKitSnapshotRegion region = (opts.full_page || opts.has_clip)
                                    ? WEBKIT_SNAPSHOT_REGION_FULL_DOCUMENT
                                    : WEBKIT_SNAPSHOT_REGION_VISIBLE;
  auto* call = new CaptureCall{
      callback,        user_data,       opts.format,      opts.quality,
      opts.scale,      v->bounds.width, v->bounds.height, opts.full_page,
      opts.has_clip,   opts.clip.x,     opts.clip.y,      opts.clip.width,
      opts.clip.height};
  webkit_web_view_get_snapshot(v->view, region, WEBKIT_SNAPSHOT_OPTIONS_NONE,
                               v->cancellable, OnSnapshotDone, call);
  return LAUFEY_WEBVIEW_OK;
}

#if WEBKIT_CHECK_VERSION(2, 42, 0)
namespace {

WebKitCookieManager* CookieManagerForPartition(const std::string& partition) {
  auto it = Contexts().find(partition);
  LaufeyPartitionStore* ctx = nullptr;
  if (it != Contexts().end()) {
    ctx = it->second;
  } else if (!laufey_common::IsEphemeralPartition(partition) &&
             HasPersistentRoot()) {
    ctx = ContextFor(partition);
  }
#if LAUFEY_GTK4
  return ctx ? webkit_network_session_get_cookie_manager(ctx) : nullptr;
#else
  return ctx ? webkit_web_context_get_cookie_manager(ctx) : nullptr;
#endif
}

struct ListCookiesCtx {
  std::string filter;
  laufey_webview_eval_fn callback;
  void* user_data;
};

void OnLinuxCookiesListed(GObject* source, GAsyncResult* res, gpointer data) {
  auto* ctx = static_cast<ListCookiesCtx*>(data);
  GError* err = nullptr;
  GList* list = webkit_cookie_manager_get_all_cookies_finish(
      WEBKIT_COOKIE_MANAGER(source), res, &err);
  if (err) {
    std::string msg = err->message ? err->message : "get_all_cookies failed";
    g_error_free(err);
    ctx->callback(ctx->user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
    delete ctx;
    return;
  }
  std::vector<laufey_common::WebViewCookieFields> out;
  for (GList* l = list; l != nullptr; l = l->next) {
    SoupCookie* c = static_cast<SoupCookie*>(l->data);
    if (!c)
      continue;
    const char* dom = soup_cookie_get_domain(c);
    std::string cdom = dom ? dom : "";
    if (!laufey_common::CookieDomainMatches(cdom, ctx->filter))
      continue;
    laufey_common::WebViewCookieFields f;
    const char* nm = soup_cookie_get_name(c);
    const char* val = soup_cookie_get_value(c);
    const char* pth = soup_cookie_get_path(c);
    f.name = nm ? nm : "";
    f.value = val ? val : "";
    f.domain = cdom;
    f.path = pth ? pth : "/";
    f.http_only = soup_cookie_get_http_only(c) != FALSE;
    f.secure = soup_cookie_get_secure(c) != FALSE;
    GDateTime* exp = soup_cookie_get_expires(c);
    if (exp) {
      f.has_expires = true;
      f.expires = static_cast<double>(g_date_time_to_unix(exp));
      f.session = false;
    } else {
      f.session = true;
    }
    SoupSameSitePolicy ss = soup_cookie_get_same_site_policy(c);
    if (ss == SOUP_SAME_SITE_POLICY_LAX)
      f.same_site = "lax";
    else if (ss == SOUP_SAME_SITE_POLICY_STRICT)
      f.same_site = "strict";
    else if (ss == SOUP_SAME_SITE_POLICY_NONE)
      f.same_site = "none";
    out.push_back(std::move(f));
  }
  g_list_free_full(list, reinterpret_cast<GDestroyNotify>(soup_cookie_free));
  std::string json = laufey_common::WebViewCookieListJson(out);
  ctx->callback(ctx->user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  delete ctx;
}

struct DeleteCookiesCtx {
  laufey_common::WebViewDeleteCookieRequest target;
  laufey_webview_eval_fn callback;
  void* user_data;
  size_t pending = 0;
  size_t deleted = 0;
};

void OnLinuxCookieDeleted(GObject* source, GAsyncResult* res, gpointer data) {
  auto* ctx = static_cast<DeleteCookiesCtx*>(data);
  GError* err = nullptr;
  gboolean ok = webkit_cookie_manager_delete_cookie_finish(
      WEBKIT_COOKIE_MANAGER(source), res, &err);
  if (err)
    g_error_free(err);
  if (ok)
    ++ctx->deleted;
  if (--ctx->pending == 0) {
    std::string json = "{\"deleted\":" + std::to_string(ctx->deleted) + "}";
    ctx->callback(ctx->user_data, LAUFEY_WEBVIEW_OK, json.c_str());
    delete ctx;
  }
}

void OnLinuxCookiesForDelete(GObject* source, GAsyncResult* res,
                             gpointer data) {
  auto* ctx = static_cast<DeleteCookiesCtx*>(data);
  GError* err = nullptr;
  WebKitCookieManager* cm = WEBKIT_COOKIE_MANAGER(source);
  GList* list = webkit_cookie_manager_get_all_cookies_finish(cm, res, &err);
  if (err) {
    std::string msg = err->message ? err->message : "get_all_cookies failed";
    g_error_free(err);
    ctx->callback(ctx->user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
    delete ctx;
    return;
  }
  std::vector<SoupCookie*> matches;
  for (GList* l = list; l != nullptr; l = l->next) {
    SoupCookie* c = static_cast<SoupCookie*>(l->data);
    if (!c)
      continue;
    const char* nm = soup_cookie_get_name(c);
    const char* dom = soup_cookie_get_domain(c);
    const char* pth = soup_cookie_get_path(c);
    if (!nm || ctx->target.name != nm)
      continue;
    if (!dom || !laufey_common::CookieDomainEquals(dom, ctx->target.domain))
      continue;
    if (!ctx->target.path.empty() && (!pth || ctx->target.path != pth))
      continue;
    matches.push_back(soup_cookie_copy(c));
  }
  g_list_free_full(list, reinterpret_cast<GDestroyNotify>(soup_cookie_free));
  if (matches.empty()) {
    ctx->callback(ctx->user_data, LAUFEY_WEBVIEW_OK, "{\"deleted\":0}");
    delete ctx;
    return;
  }
  ctx->pending = matches.size();
  for (SoupCookie* c : matches) {
    webkit_cookie_manager_delete_cookie(cm, c, nullptr, OnLinuxCookieDeleted,
                                        ctx);
    soup_cookie_free(c);
  }
}

}  // namespace
#endif

int32_t ListCookies(const std::string& partition, const std::string& domain,
                    laufey_webview_eval_fn callback, void* user_data) {
#if WEBKIT_CHECK_VERSION(2, 42, 0)
  WebKitCookieManager* cm = CookieManagerForPartition(partition);
  if (!cm) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "[]");
    return LAUFEY_WEBVIEW_OK;
  }
  auto* ctx = new ListCookiesCtx{domain, callback, user_data};
  webkit_cookie_manager_get_all_cookies(cm, nullptr, OnLinuxCookiesListed, ctx);
  return LAUFEY_WEBVIEW_OK;
#else
  (void)partition;
  (void)domain;
  (void)callback;
  (void)user_data;
  return LAUFEY_WEBVIEW_UNSUPPORTED;
#endif
}

int32_t DeleteCookie(const std::string& partition,
                     const laufey_common::WebViewDeleteCookieRequest& req,
                     laufey_webview_eval_fn callback, void* user_data) {
#if WEBKIT_CHECK_VERSION(2, 42, 0)
  WebKitCookieManager* cm = CookieManagerForPartition(partition);
  if (!cm) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "{\"deleted\":0}");
    return LAUFEY_WEBVIEW_OK;
  }
  auto* ctx = new DeleteCookiesCtx{req, callback, user_data, 0, 0};
  webkit_cookie_manager_get_all_cookies(cm, nullptr, OnLinuxCookiesForDelete,
                                        ctx);
  return LAUFEY_WEBVIEW_OK;
#else
  (void)partition;
  (void)req;
  (void)callback;
  (void)user_data;
  return LAUFEY_WEBVIEW_UNSUPPORTED;
#endif
}

namespace {

constexpr const char* kMprisIntrospectionXml =
    "<node>"
    "  <interface name='org.mpris.MediaPlayer2'>"
    "    <method name='Raise'/>"
    "    <method name='Quit'/>"
    "    <property name='CanQuit' type='b' access='read'/>"
    "    <property name='CanRaise' type='b' access='read'/>"
    "    <property name='HasTrackList' type='b' access='read'/>"
    "    <property name='Identity' type='s' access='read'/>"
    "    <property name='SupportedUriSchemes' type='as' access='read'/>"
    "    <property name='SupportedMimeTypes' type='as' access='read'/>"
    "  </interface>"
    "  <interface name='org.mpris.MediaPlayer2.Player'>"
    "    <method name='Next'/>"
    "    <method name='Previous'/>"
    "    <method name='Pause'/>"
    "    <method name='PlayPause'/>"
    "    <method name='Stop'/>"
    "    <method name='Play'/>"
    "    <method name='Seek'><arg direction='in' name='Offset' "
    "type='x'/></method>"
    "    <method name='SetPosition'>"
    "      <arg direction='in' name='TrackId' type='o'/>"
    "      <arg direction='in' name='Position' type='x'/>"
    "    </method>"
    "    <property name='PlaybackStatus' type='s' access='read'/>"
    "    <property name='Metadata' type='a{sv}' access='read'/>"
    "    <property name='Position' type='x' access='read'/>"
    "    <property name='CanGoNext' type='b' access='read'/>"
    "    <property name='CanGoPrevious' type='b' access='read'/>"
    "    <property name='CanPlay' type='b' access='read'/>"
    "    <property name='CanPause' type='b' access='read'/>"
    "    <property name='CanSeek' type='b' access='read'/>"
    "    <property name='CanControl' type='b' access='read'/>"
    "  </interface>"
    "</node>";

struct LinuxMprisState {
  GDBusConnection* bus = nullptr;
  GDBusNodeInfo* node_info = nullptr;
  guint root_reg_id = 0;
  guint player_reg_id = 0;
  guint name_owner_id = 0;
  bool init_attempted = false;
  uint32_t active_view_id = 0;
  std::string playback_status = "Stopped";
  std::string title;
  std::string artist;
  std::string album;
  std::string artwork;
  gint64 duration_us = 0;
  gint64 position_us = 0;
  bool can_next = true;
  bool can_previous = true;
};

LinuxMprisState& MprisState() {
  static auto* s = new LinuxMprisState();
  return *s;
}

GVariant* BuildMprisMetadataVariant(const LinuxMprisState& s) {
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
  std::string track_id =
      "/org/mpris/MediaPlayer2/laufey/view_" + std::to_string(s.active_view_id);
  g_variant_builder_add(&b, "{sv}", "mpris:trackid",
                        g_variant_new_object_path(track_id.c_str()));
  if (!s.title.empty()) {
    g_variant_builder_add(&b, "{sv}", "xesam:title",
                          g_variant_new_string(s.title.c_str()));
  }
  if (!s.artist.empty()) {
    const gchar* artists[] = {s.artist.c_str(), nullptr};
    g_variant_builder_add(&b, "{sv}", "xesam:artist",
                          g_variant_new_strv(artists, 1));
  }
  if (!s.album.empty()) {
    g_variant_builder_add(&b, "{sv}", "xesam:album",
                          g_variant_new_string(s.album.c_str()));
  }
  if (!s.artwork.empty()) {
    g_variant_builder_add(&b, "{sv}", "mpris:artUrl",
                          g_variant_new_string(s.artwork.c_str()));
  }
  if (s.duration_us > 0) {
    g_variant_builder_add(&b, "{sv}", "mpris:length",
                          g_variant_new_int64(s.duration_us));
  }
  return g_variant_builder_end(&b);
}

void EmitMprisPropertiesChanged() {
  auto& s = MprisState();
  if (!s.bus)
    return;
  GVariantBuilder changed;
  g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&changed, "{sv}", "PlaybackStatus",
                        g_variant_new_string(s.playback_status.c_str()));
  g_variant_builder_add(&changed, "{sv}", "Metadata",
                        BuildMprisMetadataVariant(s));
  g_variant_builder_add(&changed, "{sv}", "CanGoNext",
                        g_variant_new_boolean(s.can_next ? TRUE : FALSE));
  g_variant_builder_add(&changed, "{sv}", "CanGoPrevious",
                        g_variant_new_boolean(s.can_previous ? TRUE : FALSE));
  GVariantBuilder invalidated;
  g_variant_builder_init(&invalidated, G_VARIANT_TYPE("as"));
  g_dbus_connection_emit_signal(
      s.bus, nullptr, "/org/mpris/MediaPlayer2",
      "org.freedesktop.DBus.Properties", "PropertiesChanged",
      g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2.Player", &changed,
                    &invalidated),
      nullptr);
}

void RunLinuxMediaJs(ChildView* v, const std::string& js) {
  if (!v || !v->view)
    return;
#if WEBKIT_CHECK_VERSION(2, 40, 0)
  webkit_web_view_evaluate_javascript(v->view, js.c_str(),
                                      static_cast<gssize>(js.size()), nullptr,
                                      nullptr, nullptr, nullptr, nullptr);
#else
  webkit_web_view_run_javascript(v->view, js.c_str(), nullptr, nullptr,
                                 nullptr);
#endif
}

void HandleMprisPlayerCall(GDBusConnection*, const gchar*, const gchar*,
                           const gchar*, const gchar* method_name,
                           GVariant* parameters,
                           GDBusMethodInvocation* invocation, gpointer) {
  auto& s = MprisState();
  ChildView* v = Find(s.active_view_id);
  if (v && method_name) {
    if (std::strcmp(method_name, "Play") == 0) {
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("play"));
      RunLinuxMediaJs(v,
                      "document.querySelectorAll('video,audio').forEach(e=>e."
                      "play().catch(()=>{}))");
    } else if (std::strcmp(method_name, "Pause") == 0) {
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("pause"));
      RunLinuxMediaJs(
          v, "document.querySelectorAll('video,audio').forEach(e=>e.pause())");
    } else if (std::strcmp(method_name, "PlayPause") == 0) {
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("toggle"));
      if (webkit_web_view_is_playing_audio(v->view)) {
        RunLinuxMediaJs(
            v,
            "document.querySelectorAll('video,audio').forEach(e=>e.pause())");
      } else {
        RunLinuxMediaJs(v,
                        "document.querySelectorAll('video,audio').forEach(e=>e."
                        "play().catch(()=>{}))");
      }
    } else if (std::strcmp(method_name, "Stop") == 0) {
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("stop"));
      RunLinuxMediaJs(v,
                      "document.querySelectorAll('video,audio').forEach(e=>{e."
                      "pause();try{e.currentTime=0;}catch(_){}})");
    } else if (std::strcmp(method_name, "Next") == 0) {
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("next"));
    } else if (std::strcmp(method_name, "Previous") == 0) {
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("previous"));
    } else if (std::strcmp(method_name, "SetPosition") == 0 && parameters) {
      const gchar* track_id = nullptr;
      gint64 pos_us = 0;
      g_variant_get(parameters, "(&ox)", &track_id, &pos_us);
      double sec = std::max(0.0, static_cast<double>(pos_us) / 1e6);
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("seek", true, sec));
      char js[256];
      std::snprintf(js, sizeof(js),
                    "document.querySelectorAll('video,audio').forEach(e=>{try{"
                    "e.currentTime=%.3f;}catch(_){}})",
                    sec);
      RunLinuxMediaJs(v, js);
    } else if (std::strcmp(method_name, "Seek") == 0 && parameters) {
      gint64 offset_us = 0;
      g_variant_get(parameters, "(x)", &offset_us);
      double sec =
          std::max(0.0, static_cast<double>(s.position_us + offset_us) / 1e6);
      Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
           laufey_common::WebViewMediaCommandJson("seek", true, sec));
    }
  }
  g_dbus_method_invocation_return_value(invocation, nullptr);
}

GVariant* HandleMprisRootProp(GDBusConnection*, const gchar*, const gchar*,
                              const gchar*, const gchar* prop, GError**,
                              gpointer) {
  if (std::strcmp(prop, "CanQuit") == 0 || std::strcmp(prop, "CanRaise") == 0 ||
      std::strcmp(prop, "HasTrackList") == 0) {
    return g_variant_new_boolean(FALSE);
  }
  if (std::strcmp(prop, "Identity") == 0)
    return g_variant_new_string("Laufey");
  const gchar* empty[] = {nullptr};
  return g_variant_new_strv(empty, 0);
}

GVariant* HandleMprisPlayerProp(GDBusConnection*, const gchar*, const gchar*,
                                const gchar*, const gchar* prop, GError**,
                                gpointer) {
  auto& s = MprisState();
  if (std::strcmp(prop, "PlaybackStatus") == 0)
    return g_variant_new_string(s.playback_status.c_str());
  if (std::strcmp(prop, "Metadata") == 0)
    return BuildMprisMetadataVariant(s);
  if (std::strcmp(prop, "Position") == 0)
    return g_variant_new_int64(s.position_us);
  if (std::strcmp(prop, "CanGoNext") == 0)
    return g_variant_new_boolean(s.can_next ? TRUE : FALSE);
  if (std::strcmp(prop, "CanGoPrevious") == 0)
    return g_variant_new_boolean(s.can_previous ? TRUE : FALSE);
  if (std::strcmp(prop, "CanPlay") == 0 || std::strcmp(prop, "CanPause") == 0 ||
      std::strcmp(prop, "CanSeek") == 0 || std::strcmp(prop, "CanControl") == 0)
    return g_variant_new_boolean(TRUE);
  return nullptr;
}

bool EnsureLinuxMpris() {
  auto& s = MprisState();
  if (s.bus)
    return true;
  if (s.init_attempted)
    return false;
  s.init_attempted = true;
  GError* err = nullptr;
  s.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!s.bus) {
    if (err)
      g_error_free(err);
    return false;
  }
  s.node_info = g_dbus_node_info_new_for_xml(kMprisIntrospectionXml, &err);
  if (!s.node_info) {
    if (err)
      g_error_free(err);
    g_object_unref(s.bus);
    s.bus = nullptr;
    return false;
  }
  static const GDBusInterfaceVTable kRootVtable = {
      [](GDBusConnection*, const gchar*, const gchar*, const gchar*,
         const gchar*, GVariant*, GDBusMethodInvocation* inv,
         gpointer) { g_dbus_method_invocation_return_value(inv, nullptr); },
      HandleMprisRootProp,
      nullptr,
      {nullptr}};
  static const GDBusInterfaceVTable kPlayerVtable = {
      HandleMprisPlayerCall, HandleMprisPlayerProp, nullptr, {nullptr}};
  s.root_reg_id = g_dbus_connection_register_object(
      s.bus, "/org/mpris/MediaPlayer2", s.node_info->interfaces[0],
      &kRootVtable, nullptr, nullptr, nullptr);
  s.player_reg_id = g_dbus_connection_register_object(
      s.bus, "/org/mpris/MediaPlayer2", s.node_info->interfaces[1],
      &kPlayerVtable, nullptr, nullptr, nullptr);
  std::string name =
      "org.mpris.MediaPlayer2.laufey.instance" + std::to_string(getpid());
  s.name_owner_id = g_bus_own_name_on_connection(
      s.bus, name.c_str(), G_BUS_NAME_OWNER_FLAGS_NONE, nullptr, nullptr,
      nullptr, nullptr);
  return true;
}

void ClearLinuxMprisIfOwned(uint32_t view_id) {
  auto& s = MprisState();
  if (s.active_view_id != view_id)
    return;
  s.active_view_id = 0;
  s.playback_status = "Stopped";
  s.title.clear();
  s.artist.clear();
  s.album.clear();
  s.artwork.clear();
  s.duration_us = 0;
  s.position_us = 0;
  EmitMprisPropertiesChanged();
}

}  // namespace

int32_t SetNowPlaying(uint32_t id,
                      const laufey_common::WebViewNowPlayingFields& meta) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!meta.active) {
    ClearLinuxMprisIfOwned(id);
    return LAUFEY_WEBVIEW_OK;
  }
  if (!EnsureLinuxMpris())
    return LAUFEY_WEBVIEW_UNSUPPORTED;
  auto& s = MprisState();
  s.active_view_id = id;
  auto ms = BuildLinuxMediaState(v);
  bool playing = meta.has_playing ? meta.playing : ms.playing;
  s.playback_status = playing ? "Playing" : "Paused";
  s.title = meta.has_title ? meta.title : ms.title;
  s.artist = meta.has_artist ? meta.artist : "";
  s.album = meta.has_album ? meta.album : "";
  s.artwork = meta.has_artwork ? meta.artwork : "";
  s.duration_us =
      meta.has_duration ? static_cast<gint64>(meta.duration_sec * 1e6) : 0;
  s.position_us =
      meta.has_position ? static_cast<gint64>(meta.position_sec * 1e6) : 0;
  if (meta.has_can_next)
    s.can_next = meta.can_next;
  if (meta.has_can_previous)
    s.can_previous = meta.can_previous;
  EmitMprisPropertiesChanged();
  return LAUFEY_WEBVIEW_OK;
}

// --- API 74 implementations (programmatic URL download) ----------------------

int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& /*options_json*/) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
  WebKitDownload* dl = webkit_web_view_download_uri(v->view, url.c_str());
  if (!dl)
    return LAUFEY_WEBVIEW_FAILED;
  g_object_unref(dl);
  return LAUFEY_WEBVIEW_OK;
}

}  // namespace laufey_child_webview_linux
