// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// One web view's WebAuthn bridge, engine-independent. See
// laufey_webauthn_session.h.

#include "laufey_webauthn_session.h"

#include <laufey.h>

#include <cstdlib>
#include <utility>

#include "laufey_bridge_origin.h"
#include "laufey_passkey.h"
#include "laufey_webauthn_provider.h"

namespace laufey_common {

namespace {

// "scheme://host[:port]" (OriginOfUrl's form) as a caller; anything else is
// opaque.
WebAuthnCaller CallerOf(const std::string& origin) {
  WebAuthnCaller c;
  size_t sep = origin.find("://");
  if (origin == kOpaqueOrigin || sep == std::string::npos ||
      sep + 3 >= origin.size()) {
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

}  // namespace

struct WebAuthnSession::Active {
  uint64_t page_id = 0;
  bool create = false;
  bool conditional = false;
  std::function<void(const std::string&)> reply;
  WebAuthnFallthrough ceremony;
  uint64_t provider_id = 0;
  std::function<void()> cancel_timer;
  std::function<void()> cancel_fallthrough;
};

std::shared_ptr<WebAuthnSession> WebAuthnSession::Create(
    WebAuthnSessionHost host, uint32_t window_id, uint32_t webview_id) {
  return std::shared_ptr<WebAuthnSession>(
      new WebAuthnSession(std::move(host), window_id, webview_id));
}

WebAuthnSession::WebAuthnSession(WebAuthnSessionHost host, uint32_t window_id,
                                 uint32_t webview_id)
    : host_(std::move(host)), window_id_(window_id), webview_id_(webview_id) {}

WebAuthnSession::~WebAuthnSession() {
  Close();
}

bool WebAuthnSession::active() const {
  return active_ != nullptr;
}

// Ends the active ceremony: `page_json` to the page (if any), the provider /
// the fallthrough told, nothing late gets through.
void WebAuthnSession::Finish(const std::string* page_json) {
  std::unique_ptr<Active> a = std::move(active_);
  generation_++;
  if (!a)
    return;
  if (a->cancel_timer)
    a->cancel_timer();
  if (a->provider_id)
    CancelWebAuthnProviderRequest(a->provider_id);
  if (a->cancel_fallthrough)
    a->cancel_fallthrough();
  if (page_json && a->reply)
    a->reply(*page_json);
}

void WebAuthnSession::FinishWith(const std::string& page_json) {
  // The provider already answered (or never got it): no CANCEL for it.
  if (active_)
    active_->provider_id = 0;
  Finish(&page_json);
}

void WebAuthnSession::FinishError(WebAuthnDomError error,
                                  const std::string& why) {
  std::string page = WebAuthnPageErrorJson(error, why);
  Finish(&page);
}

void WebAuthnSession::DocumentChanging(const std::string& why) {
  if (active_)
    FinishError(WebAuthnDomError::kNotAllowed, why);
}

void WebAuthnSession::Close() {
  closed_ = true;
  Finish(nullptr);
}

std::string WebAuthnSession::CapabilitiesJson() const {
  uint32_t flags = WebAuthnProviderFlags();
  bool uvpaa =
      (flags & LAUFEY_WEBAUTHN_PROVIDER_PLATFORM) || host_.fallthrough_platform;
  std::string out = "{\"ok\":true,\"uvpaa\":";
  out += uvpaa ? "true" : "false";
  out += ",\"conditional\":";
  out += (flags & LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL) ? "true" : "false";
  out += "}";
  return out;
}

void WebAuthnSession::StartFallthrough() {
  Active* a = active_.get();
  if (a->conditional) {
    FinishError(WebAuthnDomError::kNotAllowed, "no credential was chosen");
    return;
  }
  if (!host_.fallthrough) {
    FinishError(WebAuthnDomError::kNotAllowed, "no authenticator is available");
    return;
  }
  if (a->cancel_timer) {
    a->cancel_timer();
    a->cancel_timer = nullptr;
  }
  std::weak_ptr<WebAuthnSession> weak = weak_from_this();
  uint64_t generation = generation_;
  auto post = host_.post;
  std::function<void()> cancel = host_.fallthrough(
      a->ceremony, [weak, generation, post](const std::string& page_json) {
        post([weak, generation, page_json] {
          auto self = weak.lock();
          if (!self || !self->active_ || self->generation_ != generation)
            return;
          self->active_->cancel_fallthrough = nullptr;  // it ended
          self->FinishWith(page_json);
        });
      });
  // The fallthrough answers through a post, so the ceremony is still this
  // one here.
  if (active_ && generation_ == generation)
    active_->cancel_fallthrough = std::move(cancel);
}

void WebAuthnSession::OnProviderAnswer(uint64_t generation,
                                       const std::string& answer) {
  if (!active_ || generation_ != generation)
    return;
  Active* a = active_.get();
  a->provider_id = 0;  // answered: no CANCEL
  WebAuthnProviderAnswer decided = ParseWebAuthnProviderAnswer(
      a->create, answer, a->ceremony.rp_id, a->ceremony.client_data_json);
  switch (decided.kind) {
    case WebAuthnProviderAnswer::Kind::kCredential:
      FinishWith(decided.envelope);
      return;
    case WebAuthnProviderAnswer::Kind::kError:
      FinishError(decided.error, decided.message);
      return;
    case WebAuthnProviderAnswer::Kind::kFallthrough:
      StartFallthrough();
      return;
  }
}

void WebAuthnSession::HandleMessage(
    const std::string& text, const std::string& engine_origin,
    std::function<void(const std::string& page_json)> reply) {
  auto refuse = [&](WebAuthnDomError e, const std::string& why) {
    if (reply)
      reply(WebAuthnPageErrorJson(e, why));
  };
  if (closed_) {
    refuse(WebAuthnDomError::kNotAllowed, "the request failed");
    return;
  }
  WebAuthnPageRequest req;
  std::string why;
  if (!ParseWebAuthnPageRequest(text, &req, &why)) {
    refuse(WebAuthnDomError::kNotAllowed, why);
    return;
  }
  if (req.op == "cancel") {
    if (active_ && active_->page_id == req.id)
      FinishError(WebAuthnDomError::kAbort, "the request was aborted");
    if (reply)
      reply("{\"ok\":true}");
    return;
  }
  if (req.op == "capabilities") {
    if (reply)
      reply(CapabilitiesJson());
    return;
  }
  // The document: the engine's origin of the sending frame, the same one
  // the isolated glue read as self.origin in that document, not opaque.
  if (engine_origin.empty() || engine_origin == kOpaqueOrigin ||
      req.origin != engine_origin) {
    refuse(WebAuthnDomError::kNotAllowed,
           "the requesting document is not the one shown");
    return;
  }
  WebAuthnCaller caller = CallerOf(engine_origin);
  WebAuthnDomError e = CheckWebAuthnCaller(caller, &why);
  if (e != WebAuthnDomError::kNone) {
    refuse(e, why);
    return;
  }
  if (active_) {
    refuse(WebAuthnDomError::kNotAllowed, "a request is already pending");
    return;
  }
  bool create = req.op == "create";
  bool conditional = req.mediation == "conditional";
  uint32_t flags = WebAuthnProviderFlags();
  if (conditional && !(flags & LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL)) {
    refuse(WebAuthnDomError::kNotSupported,
           "conditional mediation is not available");
    return;
  }
  // The options, with the RP ID decided here.
  PasskeyRpIdResolver rule = WebAuthnRpIdResolver(caller.host, host_.is_public);
  PasskeyCreationOptions creation;
  PasskeyRequestOptions request;
  PasskeyError parse_error;
  bool parsed = create ? ParsePasskeyCreationOptions(
                             req.public_key_json, &creation, &parse_error, rule)
                       : ParsePasskeyRequestOptions(
                             req.public_key_json, &request, &parse_error, rule);
  if (!parsed) {
    refuse(WebAuthnDomErrorForParse(parse_error), parse_error.message);
    return;
  }
  const std::string& challenge =
      create ? creation.challenge_b64url : request.challenge_b64url;
  std::string client_data = BuildWebAuthnClientDataJson(
      create ? "webauthn.create" : "webauthn.get", challenge, engine_origin);
  if (client_data.empty()) {
    refuse(WebAuthnDomError::kSecurity, "the origin can't be used");
    return;
  }
  bool has_timeout = create ? creation.has_timeout : request.has_timeout;
  uint32_t timeout = ClampWebAuthnBridgeTimeout(
      has_timeout, create ? creation.timeout_ms : request.timeout_ms);

  auto a = std::make_unique<Active>();
  a->page_id = req.id;
  a->create = create;
  a->conditional = conditional;
  a->reply = std::move(reply);
  a->ceremony.create = create;
  a->ceremony.origin = engine_origin;
  a->ceremony.host = caller.host;
  a->ceremony.rp_id = create ? creation.rp_id : request.rp_id;
  a->ceremony.client_data_json = client_data;
  a->ceremony.public_key_json = req.public_key_json;
  a->ceremony.timeout_ms = timeout;
  active_ = std::move(a);
  const uint64_t generation = generation_;

  WebAuthnProviderContext ctx;
  ctx.origin = engine_origin;
  ctx.top_origin = engine_origin;  // top frame only
  ctx.rp_id = active_->ceremony.rp_id;
  ctx.client_data_json = client_data;
  ctx.mediation = req.mediation;
  ctx.timeout_ms = conditional ? 0 : timeout;
  ctx.window_id = window_id_;
  ctx.webview_id = webview_id_;
  ctx.extensions_json = req.extensions_json;
  ctx.hints_json = req.hints_json;
  std::weak_ptr<WebAuthnSession> weak = weak_from_this();
  auto post = host_.post;
  uint64_t id = StartWebAuthnProviderRequest(
      [&](uint64_t id) {
        return create ? WebAuthnProviderCreateEvent(id, ctx, creation)
                      : WebAuthnProviderGetEvent(id, ctx, request);
      },
      [weak, generation, post](const std::string& answer) {
        post([weak, generation, answer] {
          if (auto self = weak.lock())
            self->OnProviderAnswer(generation, answer);
        });
      });
  // Answers are posted, so the ceremony is still this one (unless the
  // handler closed the view).
  if (!active_ || generation_ != generation)
    return;
  if (id == 0) {
    StartFallthrough();  // no provider: the back end's authenticators
    return;
  }
  active_->provider_id = id;
  // A conditional request waits for the provider, an abort or a navigation.
  if (!conditional && host_.start_timer) {
    active_->cancel_timer = host_.start_timer(timeout, [weak, generation] {
      auto self = weak.lock();
      if (!self || !self->active_ || self->generation_ != generation)
        return;
      self->active_->cancel_timer = nullptr;  // it fired
      self->FinishError(WebAuthnDomError::kNotAllowed, "the request timed out");
    });
  }
}

}  // namespace laufey_common
