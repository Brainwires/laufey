// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// FedCM on WebKitGTK end to end in a real web view (Xvfb; skipped without a
// display unless LAUFEY_TEST_REQUIRE_DISPLAY=1). One libsoup server is both
// the RP (http://localhost:<port>, a secure context) and a stub IdP
// (http://127.0.0.1:<port>, reached through the test-only insecure-loopback
// switch). Each case runs in two views: the WebAuthn bridge's shim injected
// before FedCM's, and after it.
//
// - the shape: IdentityCredential and IdentityCredentialError exist, the
//   handler is invisible to the page;
// - a get without `identity` still reaches the WebAuthn bridge's provider;
// - a get with `identity` runs the whole flow: the chooser event carries the
//   engine's origin, the account chosen comes back as an IdentityCredential;
//   the IdP saw each step's Cookie (the partition's SameSite=None cookie
//   only, on the accounts and assertion requests), Origin (client metadata
//   and assertion only), Sec-Fetch-Dest: webidentity and no Referer;
// - a cancel rejects NotAllowedError; an AbortSignal rejects AbortError and
//   sends CANCEL; a page forging the glue's channel reaches nothing.

#include <libsoup/soup.h>

#include "laufey_gtk.h"
#if LAUFEY_GTK4
#include <webkit/webkit.h>
#else
#include <webkit2/webkit2.h>
#endif

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "fedcm_bridge_linux.h"
#include "laufey_fedcm.h"
#include "webauthn_bridge_linux.h"

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::fflush(stderr);                                                   \
      std::_Exit(1);                                                         \
    }                                                                        \
  } while (0)

namespace {

using Clock = std::chrono::steady_clock;

WebKitWebView* g_view = nullptr;
std::string g_rp;   // http://localhost:<port>
std::string g_idp;  // http://127.0.0.1:<port>

// --- The stub IdP and the RP's page
// -------------------------------------------

struct Seen {
  std::string path, method, cookie, origin, dest, referer, body;
  bool has_cookie = false, has_origin = false, has_referer = false;
};
std::vector<Seen> g_seen;

const char kPage[] = "<!doctype html><html><body>rp</body></html>";

void Reply(SoupServerMessage* msg, int status, const char* type,
           const std::string& body) {
  soup_server_message_set_status(msg, status, nullptr);
  soup_server_message_set_response(msg, type, SOUP_MEMORY_COPY, body.data(),
                                   body.size());
}

void Serve(SoupServer*, SoupServerMessage* msg, const char* path, GHashTable*,
           gpointer) {
  SoupMessageHeaders* in = soup_server_message_get_request_headers(msg);
  SoupMessageHeaders* out = soup_server_message_get_response_headers(msg);
  if (std::strcmp(path, "/page") == 0) {
    Reply(msg, 200, "text/html", kPage);
    return;
  }
  Seen s;
  s.path = path;
  s.method = soup_server_message_get_method(msg);
  auto header = [&](const char* name, std::string* value, bool* has) {
    const char* v = soup_message_headers_get_one(in, name);
    if (has)
      *has = v != nullptr;
    *value = v ? v : "";
  };
  header("Cookie", &s.cookie, &s.has_cookie);
  header("Origin", &s.origin, &s.has_origin);
  header("Sec-Fetch-Dest", &s.dest, nullptr);
  header("Referer", &s.referer, &s.has_referer);
  SoupMessageBody* body = soup_server_message_get_request_body(msg);
  if (GBytes* bytes = body ? soup_message_body_flatten(body) : nullptr) {
    gsize size = 0;
    const char* data = static_cast<const char*>(g_bytes_get_data(bytes, &size));
    if (data)
      s.body.assign(data, size);
    g_bytes_unref(bytes);
  }
  g_seen.push_back(s);
  const char* json = "application/json";
  if (std::strcmp(path, "/.well-known/web-identity") == 0) {
    Reply(msg, 200, json, "{\"provider_urls\":[\"" + g_idp + "/fedcm.json\"]}");
  } else if (std::strcmp(path, "/fedcm.json") == 0) {
    Reply(msg, 200, json,
          "{\"accounts_endpoint\":\"/accounts\","
          "\"id_assertion_endpoint\":\"/assert\",\"login_url\":\"/login\","
          "\"client_metadata_endpoint\":\"/meta\","
          "\"branding\":{\"name\":\"Stub IdP\"}}");
  } else if (std::strcmp(path, "/accounts") == 0) {
    Reply(msg, 200, json,
          "{\"accounts\":[{\"id\":\"1\",\"name\":\"Ann\","
          "\"email\":\"ann@idp.test\",\"approved_clients\":[\"rp1\"]}]}");
  } else if (std::strcmp(path, "/meta") == 0) {
    Reply(msg, 200, json, "{}");
  } else if (std::strcmp(path, "/assert") == 0) {
    soup_message_headers_append(out, "Access-Control-Allow-Origin",
                                g_rp.c_str());
    soup_message_headers_append(out, "Access-Control-Allow-Credentials",
                                "true");
    Reply(msg, 200, json, "{\"token\":\"tok-1\"}");
  } else {
    Reply(msg, 404, "text/plain", "no");
  }
}

const Seen* SeenAt(const std::string& path) {
  for (const auto& s : g_seen) {
    if (s.path == path)
      return &s;
  }
  return nullptr;
}

// --- The host
// ----------------------------------------------------------------------

enum class Mode { kChoose, kCancel, kHold };
Mode g_mode = Mode::kChoose;
std::vector<std::string> g_requests;
std::vector<std::string> g_cancels;

uint64_t IdOf(const std::string& json) {
  return std::strtoull(json.c_str() + 6, nullptr, 10);  // {"id":
}

void OnFedcm(void*, uint32_t kind, const char* json) {
  std::string event = json;
  if (kind == LAUFEY_FEDCM_EVENT_CANCEL) {
    g_cancels.push_back(event);
    return;
  }
  g_requests.push_back(event);
  switch (g_mode) {
    case Mode::kChoose:
      // From inside the handler: the session takes it on its next turn.
      EXPECT(laufey_fedcm_gtk::Respond(IdOf(event), "{\"accountId\":\"1\"}") ==
             LAUFEY_WEBVIEW_OK);
      break;
    case Mode::kCancel:
      EXPECT(laufey_fedcm_gtk::Respond(IdOf(event), "{\"cancel\":true}") ==
             LAUFEY_WEBVIEW_OK);
      break;
    case Mode::kHold:
      break;
  }
}

std::vector<std::string> g_webauthn;
void OnWebAuthn(void*, uint32_t kind, const char* json) {
  if (kind != LAUFEY_WEBAUTHN_PROVIDER_REQUEST)
    return;
  std::string event = json;
  g_webauthn.push_back(event);
  size_t at = event.find("\"id\":");
  uint64_t id = std::strtoull(event.c_str() + at + 5, nullptr, 10);
  EXPECT(laufey_webauthn_gtk::Respond(
             id, "{\"type\":\"error\",\"name\":\"InvalidStateError\"}") ==
         LAUFEY_WEBVIEW_OK);
}

// --- Driving the page
// ----------------------------------------------------------------

bool g_loaded = false;
void OnLoad(WebKitWebView*, WebKitLoadEvent event, gpointer) {
  if (event == WEBKIT_LOAD_FINISHED)
    g_loaded = true;
}

bool RunUntil(const std::function<bool()>& done, int seconds = 20) {
  auto deadline = Clock::now() + std::chrono::seconds(seconds);
  while (!done()) {
    if (Clock::now() > deadline)
      return false;
    g_main_context_iteration(nullptr, FALSE);
    if (!done())
      g_usleep(1000);
  }
  return true;
}

// Runs `body` (an async function body) in the page's world.
std::string Js(const std::string& body, int seconds = 30) {
  struct Out {
    bool done = false;
    std::string value;
  } out;
  webkit_web_view_call_async_javascript_function(
      g_view, body.c_str(), -1, nullptr, nullptr, nullptr, nullptr,
      [](GObject* source, GAsyncResult* result, gpointer data) {
        auto* o = static_cast<Out*>(data);
        GError* error = nullptr;
        JSCValue* v = webkit_web_view_call_async_javascript_function_finish(
            WEBKIT_WEB_VIEW(source), result, &error);
        if (v) {
          char* s = jsc_value_to_string(v);
          o->value = s ? s : "";
          g_free(s);
          g_object_unref(v);
        } else {
          o->value =
              std::string("JS-ERROR: ") + (error ? error->message : "unknown");
          g_clear_error(&error);
        }
        o->done = true;
      },
      &out);
  EXPECT(RunUntil([&] { return out.done; }, seconds));
  return out.value;
}

bool Has(const std::string& s, const std::string& part) {
  if (s.find(part) != std::string::npos)
    return true;
  std::fprintf(stderr, "missing %s in %s\n", part.c_str(), s.c_str());
  return false;
}

std::string IdentityGet(const std::string& extra = "") {
  return R"JS(
  try {
    const c = await navigator.credentials.get({ )JS" +
         extra + R"JS( identity: { providers: [{
      configURL: ')JS" +
         g_idp + R"JS(/fedcm.json', clientId: 'rp1', nonce: 'n1' }] } });
    return JSON.stringify({ ok: true, inst: c instanceof IdentityCredential,
      type: c.type, token: c.token, auto: c.isAutoSelected, config: c.configURL });
  } catch (e) { return JSON.stringify({ ok: false, name: e.name, message: e.message }); }
)JS";
}

const char kShape[] = R"JS(
  const handlers = window.webkit && window.webkit.messageHandlers;
  const e = new IdentityCredentialError('m', { code: 'c', url: 'u' });
  return JSON.stringify({ ic: typeof IdentityCredential, ice: typeof IdentityCredentialError,
    get: typeof navigator.credentials.get, handler: !!(handlers && handlers.laufeyFedcm),
    code: e.code, url: e.url, name: e.name, dom: e instanceof DOMException });
)JS";

const char kWebAuthnGet[] = R"JS(
  try {
    await navigator.credentials.get({ publicKey: { challenge: new Uint8Array([1, 2, 3]) } });
    return 'resolved';
  } catch (e) { return e.name; }
)JS";

const char kStartHeld[] = R"JS(
  window.__c = new AbortController();
  window.__p = navigator.credentials.get({ signal: window.__c.signal, identity: { providers: [{
    configURL: document.body.dataset.idp + '/fedcm.json', clientId: 'rp1' }] } });
  window.__p.catch(() => {});
  return 'started';
)JS";

const char kAbortHeld[] = R"JS(
  window.__c.abort();
  try { await window.__p; return 'resolved'; } catch (e) { return e.name; }
)JS";

const char kForge[] = R"JS(
  const span = document.createElement('span');
  document.dispatchEvent(new MouseEvent('laufey-fedcm-shim', { relatedTarget: span }));
  span.setAttribute('data-request', JSON.stringify({ op: 'get', id: 99, request: '{}' }));
  span.dispatchEvent(new Event('laufey-fedcm-request'));
  document.dispatchEvent(new Event('laufey-fedcm-request'));
  await new Promise((r) => setTimeout(r, 500));
  return span.getAttribute('data-response-99') === null ? 'nothing' : 'answered';
)JS";

void Load() {
  g_loaded = false;
  webkit_web_view_load_uri(g_view, (g_rp + "/page").c_str());
  EXPECT(RunUntil([] { return g_loaded; }));
}

// The partition's cookies for the IdP: one sent cross-site, one not.
void AddIdpCookies() {
#if LAUFEY_GTK4
  WebKitCookieManager* cm = webkit_network_session_get_cookie_manager(
      webkit_web_view_get_network_session(g_view));
#else
  WebKitWebsiteDataManager* data = webkit_web_context_get_website_data_manager(
      webkit_web_view_get_context(g_view));
  WebKitCookieManager* cm =
      webkit_website_data_manager_get_cookie_manager(data);
#endif
  for (int i = 0; i < 2; i++) {
    SoupCookie* c = soup_cookie_new(i == 0 ? "idp_session" : "idp_lax",
                                    i == 0 ? "s1" : "x", "127.0.0.1", "/", -1);
    soup_cookie_set_same_site_policy(
        c, i == 0 ? SOUP_SAME_SITE_POLICY_NONE : SOUP_SAME_SITE_POLICY_LAX);
    // WebKit refuses SameSite=None without Secure (as browsers do); Secure
    // over loopback http is sent (FedcmCookieHeader treats loopback as secure).
    if (i == 0)
      soup_cookie_set_secure(c, TRUE);
    bool done = false;
    webkit_cookie_manager_add_cookie(
        cm, c, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer p) {
          webkit_cookie_manager_add_cookie_finish(WEBKIT_COOKIE_MANAGER(source),
                                                  result, nullptr);
          *static_cast<bool*>(p) = true;
        },
        &done);
    EXPECT(RunUntil([&] { return done; }));
    soup_cookie_free(c);
  }
}

void TestView(bool webauthn_first) {
  std::printf("view: WebAuthn shim %s FedCM's\n",
              webauthn_first ? "before" : "after");
  WebKitUserContentManager* ucm = webkit_user_content_manager_new();
  g_view = WEBKIT_WEB_VIEW(
      g_object_new(WEBKIT_TYPE_WEB_VIEW, "user-content-manager", ucm, nullptr));
  // Handlers are registered: Attach injects the scripts in this order.
  if (webauthn_first)
    laufey_webauthn_gtk::Attach(g_view, ucm, 1, 0);
  laufey_fedcm_gtk::Attach(g_view, ucm, 1, 0, nullptr);
  if (!webauthn_first)
    laufey_webauthn_gtk::Attach(g_view, ucm, 1, 0);
  g_signal_connect(g_view, "load-changed", G_CALLBACK(OnLoad), nullptr);
#if LAUFEY_GTK4
  GtkWidget* window = gtk_window_new();
  gtk_window_set_default_size(GTK_WINDOW(window), 400, 300);
#else
  GtkWidget* window = gtk_offscreen_window_new();
#endif
  laufey_gtk::SetWindowChild(window, GTK_WIDGET(g_view));
  laufey_gtk::ShowAll(window);
  AddIdpCookies();
  Load();
  Js("document.body.dataset.idp = '" + g_idp + "'; return 'ok';");

  // The shape.
  std::string r = Js(kShape);
  EXPECT(Has(r, R"("ic":"function","ice":"function","get":"function")"));
  EXPECT(Has(r, R"("handler":false,"code":"c","url":"u")"));
  EXPECT(Has(r, R"("name":"IdentityCredentialError","dom":true)"));

  // Without `identity`: the WebAuthn bridge's provider, untouched.
  g_webauthn.clear();
  EXPECT(Js(kWebAuthnGet) == "InvalidStateError");
  EXPECT(g_webauthn.size() == 1);

  // The whole flow.
  g_mode = Mode::kChoose;
  g_requests.clear();
  g_seen.clear();
  r = Js(IdentityGet());
  std::printf("identity get: %s\n", r.c_str());
  EXPECT(Has(r, R"("ok":true,"inst":true,"type":"identity","token":"tok-1")"));
  EXPECT(Has(r, "\"config\":\"" + g_idp + "/fedcm.json\""));
  EXPECT(g_requests.size() == 1);
  EXPECT(Has(g_requests[0], "\"kind\":\"choose\""));
  EXPECT(Has(g_requests[0], "\"rp\":{\"origin\":\"" + g_rp + "\""));
  EXPECT(Has(g_requests[0], R"("name":"Ann")"));
  EXPECT(Has(g_requests[0], R"("returning":true)"));
  // What the IdP saw.
  for (const auto& s : g_seen) {
    EXPECT(s.dest == "webidentity");
    EXPECT(!s.has_referer);
  }
  const Seen* wk = SeenAt("/.well-known/web-identity");
  const Seen* config = SeenAt("/fedcm.json");
  const Seen* accounts = SeenAt("/accounts");
  const Seen* meta = SeenAt("/meta");
  const Seen* assertion = SeenAt("/assert");
  EXPECT(wk && config && accounts && meta && assertion);
  EXPECT(!wk->has_cookie && !wk->has_origin);
  EXPECT(!config->has_cookie && !config->has_origin);
  EXPECT(accounts->cookie == "idp_session=s1" && !accounts->has_origin);
  EXPECT(!meta->has_cookie && meta->origin == g_rp);
  EXPECT(assertion->method == "POST" && assertion->cookie == "idp_session=s1" &&
         assertion->origin == g_rp);
  EXPECT(Has(assertion->body, "client_id=rp1&nonce=n1&account_id=1"));

  // A cancel.
  g_mode = Mode::kCancel;
  r = Js(IdentityGet());
  EXPECT(Has(r, R"("ok":false,"name":"NotAllowedError")"));

  // An AbortSignal while the chooser is up: AbortError and a CANCEL.
  g_mode = Mode::kHold;
  g_requests.clear();
  g_cancels.clear();
  EXPECT(Js(kStartHeld) == "started");
  EXPECT(RunUntil([] { return !g_requests.empty(); }));
  uint64_t held = IdOf(g_requests.back());
  EXPECT(Js(kAbortHeld) == "AbortError");
  EXPECT(RunUntil([] { return !g_cancels.empty(); }));
  EXPECT(IdOf(g_cancels.back()) == held);
  EXPECT(laufey_fedcm_gtk::Respond(held, "{\"accountId\":\"1\"}") ==
         LAUFEY_WEBVIEW_INVALID);

  // A page forging the glue's channel reaches nothing.
  size_t before = g_requests.size();
  EXPECT(Js(kForge) == "nothing");
  EXPECT(g_requests.size() == before);

  laufey_gtk::DestroyWindow(window);
  g_object_unref(ucm);
  g_view = nullptr;
}

}  // namespace

int main(int argc, char** argv) {
  const char* display = std::getenv("DISPLAY");
  const char* require = std::getenv("LAUFEY_TEST_REQUIRE_DISPLAY");
  if (!display || !*display) {
    if (require && std::strcmp(require, "1") == 0) {
      std::fprintf(stderr, "no DISPLAY\n");
      return 1;
    }
    std::printf("laufey_fedcm_gtk_test: skipped (no display)\n");
    return 0;
  }
  (void)argc;
  (void)argv;
  EXPECT(laufey_gtk::InitCheck());
  laufey_fedcm_gtk::AllowInsecureLoopbackForTesting(true);
  laufey_fedcm_gtk::SetHandler(OnFedcm, nullptr);
  laufey_webauthn_gtk::SetProvider(OnWebAuthn, nullptr, 0);
  EXPECT(laufey_fedcm_gtk::Capabilities() == LAUFEY_FEDCM_ISOLATED);

  SoupServer* server = soup_server_new(nullptr, nullptr);
  soup_server_add_handler(server, nullptr, Serve, nullptr, nullptr);
  GError* error = nullptr;
  EXPECT(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY,
                                  &error));
  GSList* uris = soup_server_get_uris(server);
  EXPECT(uris);
  std::string port =
      std::to_string(g_uri_get_port(static_cast<GUri*>(uris->data)));
  g_slist_free_full(uris, reinterpret_cast<GDestroyNotify>(g_uri_unref));
  g_rp = "http://localhost:" + port;
  g_idp = "http://127.0.0.1:" + port;

  TestView(true);
  TestView(false);
  std::printf("laufey_fedcm_gtk_test: ok\n");
  std::fflush(stdout);
  std::_Exit(0);
}
