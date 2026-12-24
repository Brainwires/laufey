// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The WebKitGTK WebAuthn bridge end to end in a real web view (Xvfb; skipped
// without a display unless LAUFEY_TEST_REQUIRE_DISPLAY=1): pages served from
// http://localhost (a secure context) call navigator.credentials, and a
// provider registered through webauthn_bridge_linux.h answers.
//
// - the shim's shape: navigator.credentials and PublicKeyCredential exist,
//   can't be replaced, the bridge's message handler is invisible to the
//   page, a sub-frame gets nothing;
// - create / get through the provider: the event carries the engine's
//   origin, the RP ID decided natively and the clientDataJSON built
//   natively; the page gets PublicKeyCredential objects over exactly those
//   bytes;
// - refusals: an RP ID the origin can't claim (SecurityError, no event), a
//   provider error name, a malformed credential, a credential for another
//   RP ID (NotAllowedError);
// - AbortSignal and a navigation cancel the ceremony (a CANCEL event; a late
//   answer is refused); a CSP-sandboxed document (opaque origin) is refused;
//   a page forging the glue's channel reaches nothing;
// - the capabilities the statics report follow the provider's flags;
// - with LAUFEY_TEST_WEBAUTHN_LIBRARY (liblaufey_webauthn.so built with
//   virt-test): "fallthrough" and no provider reach the virtual security key.

#include <dlfcn.h>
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

#include "../../backend-common/src/laufey_webauthn_abi.h"
#include "laufey_notifications.h"
#include "laufey_passkey.h"
#include "laufey_webauthn_bridge.h"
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
std::string g_base;  // http://localhost:<port>

// --- The provider
// ------------------------------------------------------------------

enum class Mode {
  kCredential,
  kError,
  kHold,
  kFallthrough,
  kWrongRp,
  kGarbage
};
Mode g_mode = Mode::kCredential;
std::vector<std::string> g_requests;
std::vector<std::string> g_cancels;
uint64_t g_last_id = 0;

std::string Field(const std::string& json, const std::string& name) {
  std::string key = "\"" + name + "\":\"";
  size_t at = json.find(key);
  if (at == std::string::npos)
    return "";
  at += key.size();
  return json.substr(at, json.find('"', at) - at);
}

std::string B64(const std::string& s) {
  return laufey_common::Base64UrlEncode(
      reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

std::string Answer(const std::string& event) {
  bool create = event.find("\"kind\":\"create\"") != std::string::npos;
  std::string rp =
      g_mode == Mode::kWrongRp ? "evil.test" : Field(event, "rpId");
  std::string auth = laufey_common::Sha256Digest(rp) +
                     std::string(1, create ? '\x45' : '\x05') +
                     std::string("\0\0\0\x01", 4);
  if (create) {
    return R"({"type":"credential","credential":{"id":"AQID","rawId":"AQID","type":"public-key","authenticatorAttachment":"platform","response":{"clientDataJSON":")" +
           Field(event, "clientDataJSON") + R"(","authenticatorData":")" +
           B64(auth) +
           R"(","attestationObject":"o2NmbXRkbm9uZQ","publicKey":"MFkw","publicKeyAlgorithm":-7,"transports":["internal"]},"clientExtensionResults":{"credProps":{"rk":true}}}})";
  }
  return R"({"type":"credential","credential":{"id":"AQID","rawId":"AQID","type":"public-key","authenticatorAttachment":"platform","response":{"authenticatorData":")" +
         B64(auth) + R"(","signature":"MEUCIQ","userHandle":"dXNlcg"}}})";
}

void OnProvider(void*, uint32_t kind, const char* json) {
  std::string event = json;
  if (kind == LAUFEY_WEBAUTHN_PROVIDER_CANCEL) {
    g_cancels.push_back(event);
    return;
  }
  g_requests.push_back(event);
  size_t at = event.find("\"id\":");
  g_last_id = std::strtoull(event.c_str() + at + 5, nullptr, 10);
  switch (g_mode) {
    case Mode::kCredential:
    case Mode::kWrongRp:
      // Answered from inside the handler: the bridge copes.
      EXPECT(laufey_webauthn_gtk::Respond(g_last_id, Answer(event).c_str()) ==
             LAUFEY_WEBVIEW_OK);
      break;
    case Mode::kError:
      EXPECT(
          laufey_webauthn_gtk::Respond(
              g_last_id,
              R"({"type":"error","name":"InvalidStateError","message":"already registered"})") ==
          LAUFEY_WEBVIEW_OK);
      break;
    case Mode::kGarbage:
      EXPECT(laufey_webauthn_gtk::Respond(
                 g_last_id, R"({"type":"credential","credential":{}})") ==
             LAUFEY_WEBVIEW_OK);
      break;
    case Mode::kFallthrough: {
      // Answered later, from another turn of the loop.
      uint64_t id = g_last_id;
      g_idle_add(
          [](gpointer p) -> gboolean {
            uint64_t id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
            EXPECT(laufey_webauthn_gtk::Respond(
                       id, R"({"type":"fallthrough"})") == LAUFEY_WEBVIEW_OK);
            return G_SOURCE_REMOVE;
          },
          reinterpret_cast<gpointer>(static_cast<uintptr_t>(id)));
      break;
    }
    case Mode::kHold:
      break;
  }
}

// --- The page
// ------------------------------------------------------------------------

const char kPage[] =
    "<!doctype html><html><body>page<iframe "
    "src='/frame'></iframe></body></html>";
const char kFrame[] = "<!doctype html><p>frame</p>";

void Serve(SoupServer*, SoupServerMessage* msg, const char* path, GHashTable*,
           gpointer) {
  const char* body = std::strcmp(path, "/frame") == 0 ? kFrame : kPage;
  if (std::strcmp(path, "/sandboxed") == 0) {
    soup_message_headers_append(soup_server_message_get_response_headers(msg),
                                "Content-Security-Policy",
                                "sandbox allow-scripts");
  }
  soup_server_message_set_status(msg, 200, nullptr);
  soup_server_message_set_response(msg, "text/html", SOUP_MEMORY_COPY, body,
                                   std::strlen(body));
}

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

void Load(const std::string& path) {
  g_loaded = false;
  webkit_web_view_load_uri(g_view, (g_base + path).c_str());
  EXPECT(RunUntil([] { return g_loaded; }));
}

// Runs `body` (an async function body) in the page's world; its result as a
// string.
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

const char kCreate[] = R"JS(
  try {
    const c = await navigator.credentials.create({ publicKey: {
      rp: { name: 'Example' }, user: { id: new Uint8Array([1]), name: 'ada', displayName: 'Ada' },
      challenge: new Uint8Array([1, 2, 3]), pubKeyCredParams: [{ type: 'public-key', alg: -7 }],
      authenticatorSelection: { residentKey: 'required', userVerification: 'discouraged' } } });
    return JSON.stringify({ ok: true, inst: c instanceof PublicKeyCredential,
      resp: c.response instanceof AuthenticatorAttestationResponse, id: c.id, type: c.type,
      att: c.authenticatorAttachment, raw: Array.from(new Uint8Array(c.rawId)),
      cd: new TextDecoder().decode(c.response.clientDataJSON),
      alg: c.response.getPublicKeyAlgorithm(), transports: c.response.getTransports(),
      ad: c.response.getAuthenticatorData().byteLength, ext: c.getClientExtensionResults(),
      json: c.toJSON() });
  } catch (e) { return JSON.stringify({ ok: false, name: e.name, message: e.message }); }
)JS";

std::string GetJs(const std::string& extra, const std::string& rp_id = "") {
  return R"JS(
  try {
    const c = await navigator.credentials.get({ )JS" +
         extra + R"JS( publicKey: { challenge: new Uint8Array([9, 8, 7]))JS" +
         (rp_id.empty() ? "" : ", rpId: '" + rp_id + "'") + R"JS( } });
    return JSON.stringify({ ok: true, inst: c instanceof PublicKeyCredential,
      cd: new TextDecoder().decode(c.response.clientDataJSON),
      uh: c.response.userHandle ? Array.from(new Uint8Array(c.response.userHandle)) : null,
      sig: c.response.signature.byteLength });
  } catch (e) { return JSON.stringify({ ok: false, name: e.name, message: e.message }); }
)JS";
}

void TestShape() {
  std::string r = Js(R"JS(
    const d = Object.getOwnPropertyDescriptor(navigator, 'credentials');
    const p = Object.getOwnPropertyDescriptor(window, 'PublicKeyCredential');
    let frame = 'no-frame';
    try { frame = typeof frames[0].navigator.credentials; } catch (e) { frame = 'err:' + e.name; }
    navigator.credentials = null; window.PublicKeyCredential = null;
    return JSON.stringify({ get: typeof navigator.credentials.get, create: typeof navigator.credentials.create,
      pkc: typeof PublicKeyCredential, dConf: d && d.configurable, dWrite: d && d.writable,
      pConf: p && p.configurable, handler: typeof (window.webkit && window.webkit.messageHandlers.laufeyWebAuthn),
      frame: frame, uvpaa: await PublicKeyCredential.isUserVerifyingPlatformAuthenticatorAvailable(),
      cond: await PublicKeyCredential.isConditionalMediationAvailable(),
      caps: await PublicKeyCredential.getClientCapabilities() });
  )JS");
  std::printf("shape: %s\n", r.c_str());
  EXPECT(Has(r, R"("get":"function","create":"function","pkc":"function")"));
  EXPECT(Has(r, R"("dConf":false,"dWrite":false,"pConf":false)"));
  EXPECT(Has(r, R"("handler":"undefined")"));
  EXPECT(Has(r, R"("frame":"undefined")"));
}

void TestProvider() {
  const std::string origin = g_base;
  g_mode = Mode::kCredential;
  g_requests.clear();
  std::string r = Js(kCreate);
  std::printf("create: %s\n", r.c_str());
  EXPECT(g_requests.size() == 1);
  const std::string& event = g_requests[0];
  std::string expected_cd = laufey_common::BuildWebAuthnClientDataJson(
      "webauthn.create", "AQID", origin);
  // The event: the engine's origin, the RP ID decided here, the bytes built
  // here.
  EXPECT(Has(event, "\"origin\":\"" + origin + "\""));
  EXPECT(Has(event, "\"topOrigin\":\"" + origin + "\""));
  EXPECT(Has(event, R"("rpId":"localhost")"));
  EXPECT(Has(event, R"("kind":"create")"));
  EXPECT(Has(event, "\"clientDataJSON\":\"" + B64(expected_cd) + "\""));
  EXPECT(Has(event, R"("user":{"id":"AQ","name":"ada","displayName":"Ada"})"));
  EXPECT(Has(event, R"("timeout":120000)"));
  // The page: a PublicKeyCredential over exactly those bytes.
  EXPECT(Has(
      r,
      R"("ok":true,"inst":true,"resp":true,"id":"AQID","type":"public-key","att":"platform","raw":[1,2,3])"));
  std::string cd_json = expected_cd;
  std::string escaped;
  for (char c : cd_json) {
    if (c == '"')
      escaped += "\\\"";
    else
      escaped += c;
  }
  EXPECT(Has(r, "\"cd\":\"" + escaped + "\""));
  EXPECT(Has(r, R"("alg":-7,"transports":["internal"],"ad":37)"));
  EXPECT(Has(r, R"("ext":{"credProps":{"rk":true}})"));

  g_requests.clear();
  r = Js(GetJs(""));
  std::printf("get: %s\n", r.c_str());
  EXPECT(g_requests.size() == 1);
  EXPECT(Has(g_requests[0], R"("kind":"get")"));
  EXPECT(Has(g_requests[0], R"("mediation":"optional")"));
  EXPECT(Has(r, R"("ok":true,"inst":true)"));
  EXPECT(Has(r, R"("uh":[117,115,101,114],"sig":4)"));

  // The provider's error name reaches the page.
  g_mode = Mode::kError;
  r = Js(kCreate);
  EXPECT(Has(
      r,
      R"("ok":false,"name":"InvalidStateError","message":"already registered")"));
  // A malformed credential, a credential for another RP ID: NotAllowedError.
  g_mode = Mode::kGarbage;
  EXPECT(Has(Js(GetJs("")), R"("name":"NotAllowedError")"));
  g_mode = Mode::kWrongRp;
  EXPECT(Has(Js(GetJs("")), R"("name":"NotAllowedError")"));

  // An RP ID the origin can't claim: SecurityError before the provider.
  g_mode = Mode::kCredential;
  g_requests.clear();
  r = Js(GetJs("", "example.com"));
  EXPECT(Has(r, R"("name":"SecurityError")"));
  EXPECT(g_requests.empty());
  // Malformed options: TypeError, no event.
  r = Js(
      R"JS(try { await navigator.credentials.get({ publicKey: {} }); return 'resolved'; }
              catch (e) { return e.name; })JS");
  EXPECT(r == "TypeError");
  EXPECT(g_requests.empty());
  // No conditional mediation without the flag.
  r = Js(GetJs("mediation: 'conditional',"));
  EXPECT(Has(r, R"("name":"NotSupportedError")"));
}

void TestCancels() {
  // AbortSignal: AbortError at once, a CANCEL event, a late answer refused.
  g_mode = Mode::kHold;
  g_requests.clear();
  g_cancels.clear();
  std::string r = Js(R"JS(
    const ac = new AbortController();
    setTimeout(() => ac.abort(), 200);
    try { await navigator.credentials.get({ signal: ac.signal, publicKey: { challenge: new Uint8Array([1]) } });
      return 'resolved'; } catch (e) { return e.name; }
  )JS");
  EXPECT(r == "AbortError");
  EXPECT(g_requests.size() == 1);
  EXPECT(RunUntil([] { return g_cancels.size() == 1; }));
  EXPECT(Has(g_cancels[0], "{\"id\":" + std::to_string(g_last_id) + "}"));
  EXPECT(laufey_webauthn_gtk::Respond(g_last_id, R"({"type":"fallthrough"})") ==
         LAUFEY_WEBVIEW_INVALID);
  // A signal already aborted: nothing is sent.
  r = Js(R"JS(const ac = new AbortController(); ac.abort();
    try { await navigator.credentials.get({ signal: ac.signal, publicKey: { challenge: new Uint8Array([1]) } });
      return 'resolved'; } catch (e) { return e.name; })JS");
  EXPECT(r == "AbortError");
  EXPECT(g_requests.size() == 1);

  // A navigation ends the ceremony: CANCEL.
  g_cancels.clear();
  Js(R"JS(navigator.credentials.get({ publicKey: { challenge: new Uint8Array([1]) } }).catch(() => {});
          return 'started';)JS");
  EXPECT(RunUntil([] { return g_requests.size() == 2; }));
  Load("/page");
  EXPECT(RunUntil([] { return g_cancels.size() == 1; }));
}

void TestForgery() {
  g_mode = Mode::kCredential;
  g_requests.clear();
  // The page hands the glue a node of its own and asks through it.
  std::string r = Js(R"JS(
    const n = document.createElement('span');
    document.dispatchEvent(new MouseEvent('laufey-webauthn-shim', { relatedTarget: n }));
    n.setAttribute('data-request', JSON.stringify({ op: 'get', id: 99, origin: 'https://victim.test',
      publicKey: { challenge: 'AQID', rpId: 'victim.test' } }));
    n.dispatchEvent(new Event('laufey-webauthn-request'));
    await new Promise((r) => setTimeout(r, 300));
    return String(n.getAttribute('data-response-99'));
  )JS");
  EXPECT(r == "null");
  EXPECT(g_requests.empty());
}

void TestSandboxed() {
  g_requests.clear();
  Load("/sandboxed");
  std::string r = Js(GetJs(""));
  std::printf("sandboxed: %s\n", r.c_str());
  EXPECT(Has(r, R"("name":"NotAllowedError")"));
  EXPECT(g_requests.empty());
  Load("/page");
}

void TestCapabilities() {
  laufey_webauthn_gtk::SetProvider(
      OnProvider, nullptr,
      LAUFEY_WEBAUTHN_PROVIDER_PLATFORM | LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL);
  std::string r = Js(R"JS(return JSON.stringify([
      await PublicKeyCredential.isUserVerifyingPlatformAuthenticatorAvailable(),
      await PublicKeyCredential.isConditionalMediationAvailable()]);)JS");
  EXPECT(r == "[true,true]");
  // A conditional get waits (no timeout) and reaches the provider.
  g_mode = Mode::kCredential;
  g_requests.clear();
  r = Js(GetJs("mediation: 'conditional',"));
  EXPECT(Has(r, R"("ok":true)"));
  EXPECT(Has(g_requests[0], R"("mediation":"conditional","timeout":0)"));
  laufey_webauthn_gtk::SetProvider(OnProvider, nullptr, 0);
}

void TestSecurityKey(const char* library) {
  laufey_common::SetPasskeyLinuxLibraryForTesting(library);
  void* handle = laufey_common::PasskeyLinuxLibraryHandleForTesting();
  EXPECT(handle);
  auto use_key = reinterpret_cast<laufey_webauthn_test_use_virtual_key_fn>(
      dlsym(handle, "laufey_webauthn_test_use_virtual_key"));
  EXPECT(use_key);
  use_key(nullptr, 0);
  static laufey_common::PasskeyLinuxUi ui;  // no dialogs
  laufey_common::SetPasskeyLinuxUiForTesting(&ui);
  // The provider falls through: the virtual key answers.
  g_mode = Mode::kFallthrough;
  g_requests.clear();
  std::string r = Js(kCreate, 60);
  std::printf("fallthrough create: %.200s\n", r.c_str());
  EXPECT(g_requests.size() == 1);
  EXPECT(Has(r, R"("ok":true,"inst":true,"resp":true)"));
  EXPECT(Has(r, R"("att":"cross-platform")"));
  // clientDataJSON names the page's origin (the bridge checked the bytes).
  EXPECT(Has(r, g_base));
  // No provider at all: straight to the key.
  laufey_webauthn_gtk::SetProvider(nullptr, nullptr, 0);
  g_requests.clear();
  r = Js(GetJs(""), 60);
  std::printf("security key get: %.200s\n", r.c_str());
  EXPECT(Has(r, R"("ok":true,"inst":true)"));
  EXPECT(g_requests.empty());
  laufey_common::SetPasskeyLinuxUiForTesting(nullptr);
  use_key(nullptr, 0xffffffffu);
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
    std::printf("laufey_webauthn_bridge_gtk_test: skipped (no display)\n");
    return 0;
  }
  (void)argc;
  (void)argv;
  EXPECT(laufey_gtk::InitCheck());
  // No security-key library unless the test names one.
  laufey_common::SetPasskeyLinuxLibraryForTesting("/nonexistent/lib.so");
  laufey_webauthn_gtk::SetProvider(OnProvider, nullptr, 0);

  SoupServer* server = soup_server_new(nullptr, nullptr);
  soup_server_add_handler(server, nullptr, Serve, nullptr, nullptr);
  GError* error = nullptr;
  EXPECT(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY,
                                  &error));
  GSList* uris = soup_server_get_uris(server);
  EXPECT(uris);
  g_base = "http://localhost:" +
           std::to_string(g_uri_get_port(static_cast<GUri*>(uris->data)));
  g_slist_free_full(uris, reinterpret_cast<GDestroyNotify>(g_uri_unref));

  WebKitUserContentManager* ucm = webkit_user_content_manager_new();
  g_view = WEBKIT_WEB_VIEW(
      g_object_new(WEBKIT_TYPE_WEB_VIEW, "user-content-manager", ucm, nullptr));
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
  EXPECT(laufey_webauthn_gtk::Capabilities() &
         LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER);
  EXPECT(laufey_webauthn_gtk::IsPublicSuffix("localhost"));
  EXPECT(laufey_webauthn_gtk::IsPublicSuffix("co.uk"));
  EXPECT(laufey_webauthn_gtk::IsPublicSuffix("github.io"));
  EXPECT(!laufey_webauthn_gtk::IsPublicSuffix("example.co.uk"));

  Load("/page");
  TestShape();
  TestProvider();
  TestCancels();
  TestForgery();
  TestSandboxed();
  TestCapabilities();
  const char* library = std::getenv("LAUFEY_TEST_WEBAUTHN_LIBRARY");
  if (library && *library) {
    TestSecurityKey(library);
  } else {
    std::printf(
        "security-key fallthrough skipped: no "
        "LAUFEY_TEST_WEBAUTHN_LIBRARY\n");
  }
  std::printf("laufey_webauthn_bridge_gtk_test: ok\n");
  std::fflush(stdout);
  std::_Exit(0);
}
