// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// FedCM for WebKitGTK pages. See fedcm_bridge_linux.h.

#include "fedcm_bridge_linux.h"

#include <libsoup/soup.h>

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fedcm_bridge_js.h"
#include "laufey_fedcm.h"
#include "laufey_io.h"  // GtkRunAsync
#include "script_world_linux.h"

namespace laufey_fedcm_gtk {

namespace {
std::atomic<bool> g_insecure_loopback{false};
}  // namespace

void AllowInsecureLoopbackForTesting(bool allow) {
  g_insecure_loopback.store(allow);
}

#if WEBKIT_CHECK_VERSION(2, 40, 0)

namespace {

using laufey_common::FedcmFetchDone;
using laufey_common::FedcmHttpRequest;
using laufey_common::FedcmHttpResponse;
using laufey_fedcm_js::kFedcmHandler;
using laufey_fedcm_js::kFedcmWorld;

// --- One IdP request
// ----------------------------------------------------------

constexpr gsize kReadChunk = 65536;

// One request in flight; frees itself after answering `done` once.
struct FetchJob {
  FedcmFetchDone done;
  SoupSession* session = nullptr;  // ref'd
  SoupMessage* message = nullptr;  // ref'd
  GCancellable* cancellable = nullptr;
  GInputStream* stream = nullptr;
  guint timer = 0;
  bool timed_out = false;
  bool too_large = false;
  size_t max_bytes = 0;
  FedcmHttpResponse response;

  ~FetchJob() {
    if (timer)
      g_source_remove(timer);
    if (stream)
      g_object_unref(stream);
    if (cancellable)
      g_object_unref(cancellable);
    if (message)
      g_object_unref(message);
    if (session)
      g_object_unref(session);
  }

  void Finish(FedcmHttpResponse::Result result) {
    response.result = result;
    if (result != FedcmHttpResponse::Result::kOk) {
      response.status = 0;
      response.headers.clear();
      response.body.clear();
    }
    FedcmFetchDone d = std::move(done);
    FedcmHttpResponse r = std::move(response);
    delete this;
    if (d)
      d(std::move(r));
  }

  FedcmHttpResponse::Result Failure(GError* error) const {
    if (timed_out)
      return FedcmHttpResponse::Result::kTimeout;
    if (too_large)
      return FedcmHttpResponse::Result::kTooLarge;
    if (error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT))
      return FedcmHttpResponse::Result::kTimeout;
    return FedcmHttpResponse::Result::kNetworkError;
  }
};

void OnRead(GObject* source, GAsyncResult* result, gpointer data) {
  auto* job = static_cast<FetchJob*>(data);
  GError* error = nullptr;
  GBytes* bytes =
      g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
  if (!bytes) {
    FedcmHttpResponse::Result r = job->Failure(error);
    g_clear_error(&error);
    job->Finish(r);
    return;
  }
  gsize size = 0;
  const char* chunk = static_cast<const char*>(g_bytes_get_data(bytes, &size));
  if (size == 0) {
    g_bytes_unref(bytes);
    job->Finish(FedcmHttpResponse::Result::kOk);
    return;
  }
  if (job->response.body.size() + size > job->max_bytes) {
    g_bytes_unref(bytes);
    job->too_large = true;
    job->Finish(FedcmHttpResponse::Result::kTooLarge);
    return;
  }
  job->response.body.append(chunk, size);
  g_bytes_unref(bytes);
  g_input_stream_read_bytes_async(job->stream, kReadChunk, G_PRIORITY_DEFAULT,
                                  job->cancellable, OnRead, job);
}

void CollectHeader(const char* name, const char* value, gpointer data) {
  static_cast<FetchJob*>(data)->response.headers.emplace_back(name, value);
}

void OnSent(GObject* source, GAsyncResult* result, gpointer data) {
  auto* job = static_cast<FetchJob*>(data);
  GError* error = nullptr;
  GInputStream* stream =
      soup_session_send_finish(SOUP_SESSION(source), result, &error);
  if (!stream) {
    FedcmHttpResponse::Result r = job->Failure(error);
    g_clear_error(&error);
    job->Finish(r);
    return;
  }
  job->stream = stream;
  job->response.status =
      static_cast<int>(soup_message_get_status(job->message));
  soup_message_headers_foreach(soup_message_get_response_headers(job->message),
                               CollectHeader, job);
  g_input_stream_read_bytes_async(stream, kReadChunk, G_PRIORITY_DEFAULT,
                                  job->cancellable, OnRead, job);
}

gboolean OnFetchTimeout(gpointer data) {
  auto* job = static_cast<FetchJob*>(data);
  job->timer = 0;
  job->timed_out = true;
  g_cancellable_cancel(job->cancellable);  // the pending call fails
  return G_SOURCE_REMOVE;
}

void StartFetch(SoupSession* session, const FedcmHttpRequest& req,
                const std::string& cookie, FedcmFetchDone done) {
  SoupMessage* message = soup_message_new(req.method.c_str(), req.url.c_str());
  if (!message) {
    // A URL libsoup refuses: a network error, never before Fetch returns.
    auto held = std::make_shared<FedcmFetchDone>(std::move(done));
    g_idle_add_full(
        G_PRIORITY_DEFAULT,
        [](gpointer p) -> gboolean {
          auto* d = static_cast<std::shared_ptr<FedcmFetchDone>*>(p);
          if (**d)
            (**d)(FedcmHttpResponse());
          return G_SOURCE_REMOVE;
        },
        new std::shared_ptr<FedcmFetchDone>(held),
        [](gpointer p) {
          delete static_cast<std::shared_ptr<FedcmFetchDone>*>(p);
        });
    return;
  }
  // FedCM's redirect mode "error": the 3xx is the response.
  soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
  SoupMessageHeaders* headers = soup_message_get_request_headers(message);
  for (const auto& [name, value] : req.headers)
    soup_message_headers_append(headers, name.c_str(), value.c_str());
  if (!cookie.empty())
    soup_message_headers_append(headers, "Cookie", cookie.c_str());
  if (req.method == "POST") {
    GBytes* body = g_bytes_new(req.body.data(), req.body.size());
    // The Content-Type is in `headers` already.
    soup_message_set_request_body_from_bytes(message, nullptr, body);
    g_bytes_unref(body);
  }
  auto* job = new FetchJob();
  job->done = std::move(done);
  job->session = SOUP_SESSION(g_object_ref(session));
  job->message = message;
  job->cancellable = g_cancellable_new();
  job->max_bytes = req.max_body_bytes;
  job->timer = g_timeout_add(req.timeout_ms, OnFetchTimeout, job);
  soup_session_send_async(session, message, G_PRIORITY_DEFAULT,
                          job->cancellable, OnSent, job);
}

// The partition's cookies as the core's.
std::vector<laufey_common::FedcmCookie> CookiesOf(GList* cookies) {
  std::vector<laufey_common::FedcmCookie> out;
  for (GList* l = cookies; l; l = l->next) {
    auto* c = static_cast<SoupCookie*>(l->data);
    laufey_common::FedcmCookie f;
    const char* name = soup_cookie_get_name(c);
    const char* value = soup_cookie_get_value(c);
    const char* domain = soup_cookie_get_domain(c);
    const char* path = soup_cookie_get_path(c);
    f.name = name ? name : "";
    f.value = value ? value : "";
    f.domain = domain ? domain : "";
    // libsoup keeps a Domain attribute's leading dot; a host-only cookie's
    // domain is its host.
    f.host_only = f.domain.empty() || f.domain[0] != '.';
    f.path = path && *path ? path : "/";
    f.secure = soup_cookie_get_secure(c);
    if (GDateTime* expires = soup_cookie_get_expires(c)) {
      f.expires_ms = g_date_time_to_unix(expires) * 1000;
      if (f.expires_ms == 0)
        f.expires_ms = 1;  // the epoch itself: long expired
    }
    f.cross_site =
        soup_cookie_get_same_site_policy(c) == SOUP_SAME_SITE_POLICY_NONE;
    out.push_back(std::move(f));
  }
  return out;
}

struct CookieJob {
  SoupSession* session;  // ref'd
  FedcmHttpRequest request;
  laufey_common::FedcmUrl url;
  FedcmFetchDone done;
};

void OnCookies(GObject* source, GAsyncResult* result, gpointer data) {
  std::unique_ptr<CookieJob> job(static_cast<CookieJob*>(data));
  GError* error = nullptr;
  GList* cookies = webkit_cookie_manager_get_cookies_finish(
      WEBKIT_COOKIE_MANAGER(source), result, &error);
  g_clear_error(&error);
  gint64 now = g_get_real_time() / 1000;
  std::string header =
      laufey_common::FedcmCookieHeader(CookiesOf(cookies), job->url, now);
  g_list_free_full(cookies, reinterpret_cast<GDestroyNotify>(soup_cookie_free));
  StartFetch(job->session, job->request, header, std::move(job->done));
  g_object_unref(job->session);
}

// The engine's FedcmHttp: a session of its own, the view's cookie manager.
class GtkFedcmHttp : public laufey_common::FedcmHttp {
 public:
  GtkFedcmHttp(WebKitCookieManager* cookies, bool insecure_loopback)
      : insecure_loopback_(insecure_loopback),
        cookies_(cookies ? WEBKIT_COOKIE_MANAGER(g_object_ref(cookies))
                         : nullptr),
        session_(soup_session_new_with_options(
            "timeout",
            static_cast<guint>(laufey_common::kFedcmFetchTimeoutMs / 1000),
            "idle-timeout", 30u, nullptr)) {
    // No jar: nothing stores the IdP's Set-Cookie.
    soup_session_remove_feature_by_type(session_, SOUP_TYPE_COOKIE_JAR);
    soup_session_remove_feature_by_type(session_, SOUP_TYPE_CACHE);
  }
  ~GtkFedcmHttp() override {
    soup_session_abort(session_);
    g_object_unref(session_);
    if (cookies_)
      g_object_unref(cookies_);
  }

  void Fetch(const FedcmHttpRequest& request, FedcmFetchDone done) override {
    laufey_common::FedcmUrl url;
    if (!request.credentialed || !cookies_ ||
        !laufey_common::ParseFedcmUrl(request.url, nullptr, true, &url)) {
      StartFetch(session_, request, "", std::move(done));
      return;
    }
    // Tests only (AllowInsecureLoopbackForTesting): the IdP is http on a
    // loopback host, and webkit_cookie_manager_get_cookies never returns a
    // Secure cookie for an http URL, loopback included, while WebKit keeps a
    // SameSite=None cookie only when it is Secure. So the store is asked for
    // the https form of the URL (same host and path; cookies ignore the
    // port), and FedcmCookieHeader then applies its own rules to the http
    // URL (Secure allowed on loopback). With the switch off every IdP URL is
    // https and the URL is asked as it is.
    std::string lookup = request.url;
    if (insecure_loopback_ && url.scheme == "http")
      lookup = "https://" + url.host + url.path + url.query;
    auto* job = new CookieJob{SOUP_SESSION(g_object_ref(session_)), request,
                              url, std::move(done)};
    webkit_cookie_manager_get_cookies(cookies_, lookup.c_str(), nullptr,
                                      OnCookies, job);
  }

 private:
  bool insecure_loopback_;
  WebKitCookieManager* cookies_;  // ref'd
  SoupSession* session_;
};

laufey_common::FedcmEnv EnvFor(WebKitWebView* view) {
#if LAUFEY_GTK4
  WebKitNetworkSession* session = webkit_web_view_get_network_session(view);
  WebKitCookieManager* cookies =
      session ? webkit_network_session_get_cookie_manager(session) : nullptr;
#else
  WebKitWebContext* context = webkit_web_view_get_context(view);
  WebKitWebsiteDataManager* data =
      context ? webkit_web_context_get_website_data_manager(context) : nullptr;
  WebKitCookieManager* cookies =
      data ? webkit_website_data_manager_get_cookie_manager(data) : nullptr;
#endif
  laufey_common::FedcmEnv env;
  env.allow_insecure_loopback = g_insecure_loopback.load();
  env.http =
      std::make_shared<GtkFedcmHttp>(cookies, env.allow_insecure_loopback);
  env.post_delayed = [](uint32_t ms, std::function<void()> task) {
    // The default main context: the GTK thread, from any thread.
    g_timeout_add_full(
        G_PRIORITY_DEFAULT, ms,
        [](gpointer p) -> gboolean {
          (*static_cast<std::function<void()>*>(p))();
          return G_SOURCE_REMOVE;
        },
        new std::function<void()>(std::move(task)),
        [](gpointer p) { delete static_cast<std::function<void()>*>(p); });
  };
  env.random = [] { return static_cast<uint32_t>(g_random_int()); };
  env.is_public = [](const std::string& d) {
    return laufey_world_gtk::IsPublicSuffix(d.c_str());
  };
  return env;
}

// --- The view
// -------------------------------------------------------------------

struct Bridge {
  WebKitWebView* view = nullptr;
  WebKitUserContentManager* content_manager = nullptr;  // ref'd
  laufey_common::FedcmCaller frame;                     // the view's names
  std::unique_ptr<laufey_common::FedcmView> fedcm;
  bool injected = false;
  bool alive = true;
  // The top frame's committed document ("" before one).
  std::string committed;
  gulong message_handler = 0;
};

std::vector<std::weak_ptr<Bridge>>& Bridges() {
  static auto* v = new std::vector<std::weak_ptr<Bridge>>();
  return *v;
}

constexpr char kHolderKey[] = "laufey-fedcm-bridge";

gboolean OnMessage(WebKitUserContentManager*, JSCValue* value,
                   WebKitScriptMessageReply* reply, gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  std::shared_ptr<Bridge> b = *holder;
  JSCContext* context = jsc_value_get_context(value);
  std::string refused = laufey_common::FedcmPageErrorJson(
      laufey_common::FedcmError::kNotAllowed, "the request failed");
  if (!b->alive || !b->fedcm || !jsc_value_is_string(value)) {
    laufey_world_gtk::ReplyNow(reply, context, refused);
    return TRUE;
  }
  gchar* raw = jsc_value_to_string(value);
  std::string text = raw ? raw : "";
  g_free(raw);
  // Answered exactly once (the refusal if dropped); the core answers on
  // this thread.
  auto pending =
      std::make_shared<laufey_world_gtk::ScriptReply>(reply, context, refused);
  b->fedcm->HandlePageMessage(
      text, b->committed, b->frame,
      [pending](const std::string& json) { pending->Send(json); });
  return TRUE;
}

void OnLoadChanged(WebKitWebView* view, WebKitLoadEvent event, gpointer data) {
  if (event != WEBKIT_LOAD_COMMITTED)
    return;
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  // Another document: the old one's request ends.
  if (b->fedcm)
    b->fedcm->AbortPending(laufey_common::FedcmError::kAbort,
                           "The page navigated.");
  b->committed = laufey_world_gtk::CommittedOrigin(view);
}

void OnWebProcessTerminated(WebKitWebView*, WebKitWebProcessTerminationReason,
                            gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  if (b->fedcm)
    b->fedcm->AbortPending(laufey_common::FedcmError::kAbort,
                           "The page's web process ended.");
  b->committed.clear();
}

void Teardown(gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  b->alive = false;
  if (b->fedcm) {
    b->fedcm->Close();
    b->fedcm.reset();
  }
  if (b->injected) {
    laufey_world_gtk::RemoveWorld(b->content_manager, kFedcmHandler,
                                  kFedcmWorld, b->message_handler);
  }
  g_object_unref(b->content_manager);
  delete holder;
}

void Inject(const std::shared_ptr<Bridge>& b, std::shared_ptr<Bridge>* holder) {
  if (b->injected || !b->alive)
    return;
  b->injected = true;
  // The glue in laufey's FedCM world and the shim in the page's, both the
  // top frame only.
  b->message_handler = laufey_world_gtk::InstallWorld(
      b->content_manager, kFedcmHandler, kFedcmWorld,
      laufey_fedcm_js::kFedcmGlueJs, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
      laufey_fedcm_js::kFedcmShimJs, G_CALLBACK(OnMessage), holder);
}

}  // namespace

void Attach(WebKitWebView* view, WebKitUserContentManager* content_manager,
            uint32_t window_id, uint32_t webview_id, const char* partition) {
  auto b = std::make_shared<Bridge>();
  b->view = view;
  b->content_manager =
      WEBKIT_USER_CONTENT_MANAGER(g_object_ref(content_manager));
  b->frame.window_id = window_id;
  b->frame.webview_id = webview_id;
  b->frame.partition = partition ? partition : "";
  b->fedcm = std::make_unique<laufey_common::FedcmView>(EnvFor(view));
  auto* holder = new std::shared_ptr<Bridge>(b);
  g_object_set_data_full(G_OBJECT(view), kHolderKey, holder, Teardown);
  g_signal_connect(view, "load-changed", G_CALLBACK(OnLoadChanged), holder);
  g_signal_connect(view, "web-process-terminated",
                   G_CALLBACK(OnWebProcessTerminated), holder);
  auto& all = Bridges();
  std::vector<std::weak_ptr<Bridge>> live;
  for (auto& w : all) {
    if (!w.expired())
      live.push_back(w);
  }
  live.push_back(b);
  all.swap(live);
  if (laufey_common::HasFedcmHandler())
    Inject(b, holder);
}

void SetHandler(laufey_fedcm_handler_fn handler, void* user_data) {
  laufey_common::SetFedcmHandler(handler, user_data);
  if (!handler)
    return;
  // Views attached while there was none get the scripts now (their next
  // document).
  laufey_common::GtkRunAsync([] {
    auto& all = Bridges();
    std::vector<std::weak_ptr<Bridge>> live;
    for (auto& w : all) {
      auto b = w.lock();
      if (!b || !b->alive)
        continue;
      live.push_back(b);
      auto* holder = static_cast<std::shared_ptr<Bridge>*>(
          g_object_get_data(G_OBJECT(b->view), kHolderKey));
      if (holder)
        Inject(b, holder);
    }
    all.swap(live);
  });
}

int32_t Respond(uint64_t id, const char* answer_json) {
  return laufey_common::RespondFedcm(id, answer_json);
}

uint32_t Capabilities() {
  return LAUFEY_FEDCM_ISOLATED;
}

#else  // WebKitGTK before 2.40: no script message replies, no FedCM.

void Attach(WebKitWebView*, WebKitUserContentManager*, uint32_t, uint32_t,
            const char*) {}
void SetHandler(laufey_fedcm_handler_fn handler, void* user_data) {
  laufey_common::SetFedcmHandler(handler, user_data);
}
int32_t Respond(uint64_t id, const char* answer_json) {
  return laufey_common::RespondFedcm(id, answer_json);
}
uint32_t Capabilities() {
  return LAUFEY_FEDCM_UNSUPPORTED;
}

#endif

}  // namespace laufey_fedcm_gtk
