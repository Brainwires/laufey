// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// WebAuthn for WebKitGTK pages. See webauthn_bridge_linux.h.

#include "webauthn_bridge_linux.h"

#include <gtk/gtk.h>
#include <libsoup/soup.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "laufey_bridge_origin.h"
#include "laufey_io.h"  // GtkRunAsync
#include "laufey_passkey.h"
#include "laufey_webauthn_bridge.h"
#include "laufey_webauthn_provider.h"
#include "webauthn_bridge_js.h"

namespace laufey_webauthn_gtk {

#if WEBKIT_CHECK_VERSION(2, 40, 0)

namespace {

using laufey_common::WebAuthnDomError;

// The ceremony a view runs (one at a time).
struct Active {
  uint64_t page_id = 0;
  bool create = false;
  bool conditional = false;
  WebKitScriptMessageReply* reply = nullptr;  // ref'd
  JSCContext* context = nullptr;              // ref'd
  std::string origin;
  std::string host;
  std::string rp_id;
  std::string client_data;
  std::string public_key_json;
  uint64_t provider_id = 0;
  // The provider answered (perhaps from inside its handler: GtkRunAsync runs
  // a task at once on the GTK thread).
  bool provider_answered = false;
  std::shared_ptr<laufey_common::PasskeyCeremony> ceremony;
  guint timer = 0;
};

struct Bridge {
  WebKitWebView* view = nullptr;
  WebKitUserContentManager* content_manager = nullptr;  // ref'd
  uint32_t window_id = 0;
  uint32_t webview_id = 0;
  bool injected = false;
  bool alive = true;
  // The top frame's committed document (CommittedOriginGate's rule).
  std::string committed;
  bool has_committed = false;
  bool pending = false;
  std::unique_ptr<Active> active;
  // Bumped whenever a ceremony ends: late answers for it are ignored.
  uint64_t generation = 0;
  gulong message_handler = 0;
};

std::vector<std::weak_ptr<Bridge>>& Bridges() {
  static auto* v = new std::vector<std::weak_ptr<Bridge>>();
  return *v;
}

// A pending answer's way back to its ceremony.
struct Ticket {
  std::weak_ptr<Bridge> bridge;
  uint64_t generation;
};

std::shared_ptr<Bridge> Lock(const Ticket& t) {
  auto b = t.bridge.lock();
  if (!b || !b->alive || !b->active || b->generation != t.generation)
    return nullptr;
  return b;
}

// --- Replies
// ------------------------------------------------------------------------

void ReplyRaw(WebKitScriptMessageReply* reply, JSCContext* context,
              const std::string& text) {
  JSCValue* value = jsc_value_new_string(context, text.c_str());
  webkit_script_message_reply_return_value(reply, value);
  g_object_unref(value);
}

// Ends the active ceremony: `page_json` to the page (if any), the provider /
// security key told, nothing late gets through.
void Finish(Bridge* b, const std::string* page_json) {
  std::unique_ptr<Active> a = std::move(b->active);
  b->generation++;
  if (!a)
    return;
  if (a->timer)
    g_source_remove(a->timer);
  if (a->provider_id)
    laufey_common::CancelWebAuthnProviderRequest(a->provider_id);
  if (a->ceremony)
    a->ceremony->Abort(laufey_common::kPasskeyCancelled, "the request ended");
  if (page_json && a->reply)
    ReplyRaw(a->reply, a->context, *page_json);
  if (a->reply)
    webkit_script_message_reply_unref(a->reply);
  if (a->context)
    g_object_unref(a->context);
}

void FinishWith(Bridge* b, const std::string& page_json) {
  // The provider already answered (or never got it): no CANCEL for it.
  if (b->active)
    b->active->provider_id = 0;
  Finish(b, &page_json);
}

void FinishError(Bridge* b, WebAuthnDomError error, const std::string& why) {
  std::string page = laufey_common::WebAuthnPageErrorJson(error, why);
  Finish(b, &page);
}

// --- The security key (the fallthrough)
// ------------------------------------------

void OnEnvelope(void* user_data, const char* envelope) {
  auto* ticket = static_cast<Ticket*>(user_data);
  std::string text = envelope ? envelope : "";
  laufey_common::GtkRunAsync([ticket, text] {
    std::unique_ptr<Ticket> own(ticket);
    auto b = Lock(*own);
    if (!b)
      return;
    b->active->ceremony.reset();  // it ended; nothing to abort
    FinishWith(b.get(), laufey_common::WebAuthnPageResponseFromEnvelope(text));
  });
}

void StartSecurityKey(const std::shared_ptr<Bridge>& b) {
  Active* a = b->active.get();
  if (a->conditional) {
    FinishError(b.get(), WebAuthnDomError::kNotAllowed,
                "no credential was chosen");
    return;
  }
  if (!laufey_common::PasskeyLinuxBridgeAvailable()) {
    FinishError(b.get(), WebAuthnDomError::kNotAllowed,
                "no authenticator is available");
    return;
  }
  auto* ticket = new Ticket{b, b->generation};
  auto ceremony = laufey_common::PasskeyBeginForWebAuthnBridge(
      a->create ? LAUFEY_PASSKEY_CREATE : LAUFEY_PASSKEY_GET,
      a->public_key_json.c_str(), OnEnvelope, ticket,
      laufey_common::WebAuthnRpIdResolver(a->host, [](const std::string& d) {
        return IsPublicSuffix(d.c_str());
      }));
  // Refused up front: OnEnvelope has the answer (and frees the ticket).
  if (!ceremony)
    return;
  a->ceremony = ceremony;
  GtkWidget* top = gtk_widget_get_toplevel(GTK_WIDGET(b->view));
  void* window = top && GTK_IS_WINDOW(top) ? top : nullptr;
  laufey_common::PasskeyStartLinuxForWebAuthnBridge(ceremony, a->origin, window,
                                                    window);
}

// --- The provider
// -----------------------------------------------------------------

gboolean OnProviderTimeout(gpointer data) {
  auto* ticket = static_cast<Ticket*>(data);
  if (auto b = Lock(*ticket)) {
    b->active->timer = 0;
    FinishError(b.get(), WebAuthnDomError::kNotAllowed,
                "the request timed out");
  }
  return G_SOURCE_REMOVE;
}

void OnProviderAnswer(const Ticket& ticket, const std::string& answer) {
  auto b = Lock(ticket);
  if (!b)
    return;
  Active* a = b->active.get();
  a->provider_id = 0;  // answered: no CANCEL
  a->provider_answered = true;
  laufey_common::WebAuthnProviderAnswer decided =
      laufey_common::ParseWebAuthnProviderAnswer(a->create, answer, a->rp_id,
                                                 a->client_data);
  switch (decided.kind) {
    case laufey_common::WebAuthnProviderAnswer::Kind::kCredential:
      FinishWith(b.get(), decided.envelope);
      return;
    case laufey_common::WebAuthnProviderAnswer::Kind::kError:
      FinishError(b.get(), decided.error, decided.message);
      return;
    case laufey_common::WebAuthnProviderAnswer::Kind::kFallthrough:
      if (a->timer) {
        g_source_remove(a->timer);
        a->timer = 0;
      }
      StartSecurityKey(b);
      return;
  }
}

// --- Requests
// ------------------------------------------------------------------------

// "scheme://host[:port]" (OriginOfUrl's form) as a caller.
laufey_common::WebAuthnCaller CallerOf(const std::string& origin) {
  laufey_common::WebAuthnCaller c;
  if (origin == laufey_common::kOpaqueOrigin) {
    c.opaque = true;
    return c;
  }
  size_t sep = origin.find("://");
  if (sep == std::string::npos) {
    c.opaque = true;
    return c;
  }
  c.scheme = origin.substr(0, sep);
  std::string rest = origin.substr(sep + 3);
  size_t colon =
      rest[0] == '[' ? rest.find(':', rest.find(']')) : rest.find(':');
  c.host = rest.substr(0, colon);
  if (colon != std::string::npos)
    c.port = std::atoi(rest.c_str() + colon + 1);
  return c;
}

std::string CapabilitiesJson() {
  uint32_t flags = laufey_common::WebAuthnProviderFlags();
  std::string out = "{\"ok\":true,\"uvpaa\":";
  out += (flags & LAUFEY_WEBAUTHN_PROVIDER_PLATFORM) ? "true" : "false";
  out += ",\"conditional\":";
  out += (flags & LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL) ? "true" : "false";
  out += "}";
  return out;
}

void HandleRequest(const std::shared_ptr<Bridge>& b, const std::string& text,
                   WebKitScriptMessageReply* reply, JSCContext* context) {
  auto reply_now = [&](const std::string& json) {
    ReplyRaw(reply, context, json);
  };
  auto refuse = [&](WebAuthnDomError e, const std::string& why) {
    reply_now(laufey_common::WebAuthnPageErrorJson(e, why));
  };
  laufey_common::WebAuthnPageRequest req;
  std::string why;
  if (!laufey_common::ParseWebAuthnPageRequest(text, &req, &why)) {
    refuse(WebAuthnDomError::kNotAllowed, why);
    return;
  }
  if (req.op == "cancel") {
    if (b->active && b->active->page_id == req.id)
      FinishError(b.get(), WebAuthnDomError::kAbort, "the request was aborted");
    reply_now("{\"ok\":true}");
    return;
  }
  if (req.op == "capabilities") {
    reply_now(CapabilitiesJson());
    return;
  }
  // The document: WebKit's committed one, nothing pending, the same origin
  // the isolated-world script read in the requesting document.
  if (!b->has_committed || b->pending || req.origin.empty() ||
      req.origin != b->committed ||
      b->committed == laufey_common::kOpaqueOrigin) {
    refuse(WebAuthnDomError::kNotAllowed,
           "the requesting document is not the one shown");
    return;
  }
  laufey_common::WebAuthnCaller caller = CallerOf(b->committed);
  WebAuthnDomError e = laufey_common::CheckWebAuthnCaller(caller, &why);
  if (e != WebAuthnDomError::kNone) {
    refuse(e, why);
    return;
  }
  if (b->active) {
    refuse(WebAuthnDomError::kNotAllowed, "a request is already pending");
    return;
  }
  bool create = req.op == "create";
  bool conditional = req.mediation == "conditional";
  uint32_t flags = laufey_common::WebAuthnProviderFlags();
  if (conditional && !(flags & LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL)) {
    refuse(WebAuthnDomError::kNotSupported,
           "conditional mediation is not available");
    return;
  }
  // The options, with the RP ID decided here.
  laufey_common::PasskeyRpIdResolver rule = laufey_common::WebAuthnRpIdResolver(
      caller.host,
      [](const std::string& d) { return IsPublicSuffix(d.c_str()); });
  laufey_common::PasskeyCreationOptions creation;
  laufey_common::PasskeyRequestOptions request;
  laufey_common::PasskeyError parse_error;
  bool parsed = create ? laufey_common::ParsePasskeyCreationOptions(
                             req.public_key_json, &creation, &parse_error, rule)
                       : laufey_common::ParsePasskeyRequestOptions(
                             req.public_key_json, &request, &parse_error, rule);
  if (!parsed) {
    refuse(laufey_common::WebAuthnDomErrorForParse(parse_error),
           parse_error.message);
    return;
  }
  const std::string& challenge =
      create ? creation.challenge_b64url : request.challenge_b64url;
  std::string client_data = laufey_common::BuildWebAuthnClientDataJson(
      create ? "webauthn.create" : "webauthn.get", challenge, b->committed);
  if (client_data.empty()) {
    refuse(WebAuthnDomError::kSecurity, "the origin can't be used");
    return;
  }
  bool has_timeout = create ? creation.has_timeout : request.has_timeout;
  uint32_t timeout = laufey_common::ClampWebAuthnBridgeTimeout(
      has_timeout, create ? creation.timeout_ms : request.timeout_ms);

  auto a = std::make_unique<Active>();
  a->page_id = req.id;
  a->create = create;
  a->conditional = conditional;
  a->reply = webkit_script_message_reply_ref(reply);
  a->context = JSC_CONTEXT(g_object_ref(context));
  a->origin = b->committed;
  a->host = caller.host;
  a->rp_id = create ? creation.rp_id : request.rp_id;
  a->client_data = client_data;
  a->public_key_json = req.public_key_json;
  b->active = std::move(a);
  Ticket ticket{b, b->generation};

  laufey_common::WebAuthnProviderContext ctx;
  ctx.origin = b->committed;
  ctx.top_origin = b->committed;  // top frame only
  ctx.rp_id = b->active->rp_id;
  ctx.client_data_json = client_data;
  ctx.mediation = req.mediation;
  ctx.timeout_ms = conditional ? 0 : timeout;
  ctx.window_id = b->window_id;
  ctx.webview_id = b->webview_id;
  ctx.extensions_json = req.extensions_json;
  ctx.hints_json = req.hints_json;
  uint64_t id = laufey_common::StartWebAuthnProviderRequest(
      [&](uint64_t id) {
        return create
                   ? laufey_common::WebAuthnProviderCreateEvent(id, ctx,
                                                                creation)
                   : laufey_common::WebAuthnProviderGetEvent(id, ctx, request);
      },
      [ticket](const std::string& answer) {
        laufey_common::GtkRunAsync(
            [ticket, answer] { OnProviderAnswer(ticket, answer); });
      });
  // The handler ran synchronously and may have answered already (the
  // ceremony ended, or fell through to a security key).
  if (!b->active || b->generation != ticket.generation ||
      b->active->provider_answered) {
    return;
  }
  if (id == 0) {
    StartSecurityKey(b);  // no provider: security keys
    return;
  }
  b->active->provider_id = id;
  // A conditional request waits for the provider, an abort or a navigation.
  if (!conditional) {
    b->active->timer = g_timeout_add_full(
        G_PRIORITY_DEFAULT, timeout, OnProviderTimeout, new Ticket(ticket),
        [](gpointer p) { delete static_cast<Ticket*>(p); });
  }
}

gboolean OnMessage(WebKitUserContentManager*, JSCValue* value,
                   WebKitScriptMessageReply* reply, gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  std::shared_ptr<Bridge> b = *holder;
  JSCContext* context = jsc_value_get_context(value);
  if (!b->alive || !jsc_value_is_string(value)) {
    ReplyRaw(reply, context,
             laufey_common::WebAuthnPageErrorJson(WebAuthnDomError::kNotAllowed,
                                                  "the request failed"));
    return TRUE;
  }
  gchar* text = jsc_value_to_string(value);
  HandleRequest(b, text ? text : "", reply, context);
  g_free(text);
  return TRUE;
}

// --- The view's loads
// -----------------------------------------------------------------

void OnLoadChanged(WebKitWebView* view, WebKitLoadEvent event, gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  switch (event) {
    case WEBKIT_LOAD_STARTED:
      b->pending = true;
      // The document may be leaving: its ceremony ends.
      if (b->active)
        FinishError(b, WebAuthnDomError::kNotAllowed, "the page is navigating");
      break;
    case WEBKIT_LOAD_REDIRECTED:
      break;
    case WEBKIT_LOAD_COMMITTED: {
      const char* uri = webkit_web_view_get_uri(view);
      std::string origin =
          uri ? laufey_common::OriginOfUrl(uri) : laufey_common::kOpaqueOrigin;
      if (b->active)
        FinishError(b, WebAuthnDomError::kNotAllowed, "the page changed");
      b->committed = origin;
      b->has_committed = true;
      b->pending = false;
      break;
    }
    case WEBKIT_LOAD_FINISHED:
      b->pending = false;
      break;
  }
}

void OnViewDestroy(GtkWidget*, gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  if (b->active)
    Finish(b, nullptr);
}

void Teardown(gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  b->alive = false;
  if (b->active)
    Finish(b, nullptr);
  if (b->message_handler)
    g_signal_handler_disconnect(b->content_manager, b->message_handler);
  if (b->injected) {
    webkit_user_content_manager_unregister_script_message_handler_in_world(
        b->content_manager, kWebAuthnHandler, kWebAuthnWorld);
  }
  g_object_unref(b->content_manager);
  delete holder;
}

bool BridgeCanAnswer() {
  return laufey_common::HasWebAuthnProvider() ||
         laufey_common::PasskeyLinuxBridgeAvailable();
}

void Inject(const std::shared_ptr<Bridge>& b, std::shared_ptr<Bridge>* holder) {
  if (b->injected || !b->alive)
    return;
  b->injected = true;
  std::string signal =
      std::string("script-message-with-reply-received::") + kWebAuthnHandler;
  b->message_handler = g_signal_connect(b->content_manager, signal.c_str(),
                                        G_CALLBACK(OnMessage), holder);
  webkit_user_content_manager_register_script_message_handler_with_reply(
      b->content_manager, kWebAuthnHandler, kWebAuthnWorld);
  // The glue: the bridge's own world, the top frame only.
  WebKitUserScript* glue = webkit_user_script_new_for_world(
      kWebAuthnGlueJs, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, kWebAuthnWorld, nullptr,
      nullptr);
  webkit_user_content_manager_add_script(b->content_manager, glue);
  webkit_user_script_unref(glue);
  // The page's navigator.credentials: the page's world, the top frame only.
  WebKitUserScript* shim = webkit_user_script_new(
      kWebAuthnShimJs, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
  webkit_user_content_manager_add_script(b->content_manager, shim);
  webkit_user_script_unref(shim);
}

constexpr char kHolderKey[] = "laufey-webauthn-bridge";

}  // namespace

bool IsPublicSuffix(const char* domain) {
  if (!domain || !*domain)
    return true;
  // The list's "*" rule, which libsoup leaves out: any single label (an
  // unknown TLD, "localhost") is a public suffix.
  if (!std::strchr(domain, '.'))
    return true;
  return soup_tld_domain_is_public_suffix(domain);
}

void Attach(WebKitWebView* view, WebKitUserContentManager* content_manager,
            uint32_t window_id, uint32_t webview_id) {
  auto b = std::make_shared<Bridge>();
  b->view = view;
  b->content_manager =
      WEBKIT_USER_CONTENT_MANAGER(g_object_ref(content_manager));
  b->window_id = window_id;
  b->webview_id = webview_id;
  auto* holder = new std::shared_ptr<Bridge>(b);
  g_object_set_data_full(G_OBJECT(view), kHolderKey, holder, Teardown);
  g_signal_connect(view, "load-changed", G_CALLBACK(OnLoadChanged), holder);
  g_signal_connect(view, "destroy", G_CALLBACK(OnViewDestroy), holder);
  auto& all = Bridges();
  std::vector<std::weak_ptr<Bridge>> live;
  for (auto& w : all) {
    if (!w.expired())
      live.push_back(w);
  }
  live.push_back(b);
  all.swap(live);
  if (BridgeCanAnswer())
    Inject(b, holder);
}

void SetProvider(laufey_webauthn_provider_fn handler, void* user_data,
                 uint32_t flags) {
  laufey_common::SetWebAuthnProvider(handler, user_data, flags);
  if (!handler)
    return;
  // Views attached while nothing could answer get the scripts now (their
  // next document).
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

int32_t Respond(uint64_t id, const char* response_json) {
  return laufey_common::RespondWebAuthnProvider(id, response_json);
}

uint32_t Capabilities() {
  static std::once_flag once;
  static uint32_t security_keys = 0;
  std::call_once(once, [] {
    if (laufey_common::PasskeyLinuxBridgeAvailable() &&
        (laufey_common::PasskeyCapabilitiesLinux() &
         LAUFEY_PASSKEY_SECURITY_KEYS)) {
      security_keys = LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY;
    }
  });
  return LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER | security_keys;
}

#else  // WebKitGTK before 2.40: no script message replies, no bridge.

bool IsPublicSuffix(const char* domain) {
  return true;
}
void Attach(WebKitWebView*, WebKitUserContentManager*, uint32_t, uint32_t) {}
void SetProvider(laufey_webauthn_provider_fn handler, void* user_data,
                 uint32_t flags) {
  laufey_common::SetWebAuthnProvider(handler, user_data, flags);
}
int32_t Respond(uint64_t id, const char* response_json) {
  return laufey_common::RespondWebAuthnProvider(id, response_json);
}
uint32_t Capabilities() {
  return 0;
}

#endif

}  // namespace laufey_webauthn_gtk
