// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// One web view's WebAuthn bridge, the engine-independent half: what a back
// end does with a request from its top frame's navigator.credentials once
// the ENGINE has said which document sent it (docs/webviews.md, "WebAuthn
// provider"). The WKWebView and WebView2 back ends drive it; each supplies
// the origin, a way back to the page, the UI thread and its OS
// authenticators (the fallthrough).
//
// A request goes: the page message parsed (laufey_webauthn_bridge.h); the
// glue's self.origin equal to the engine's origin, not opaque; the caller
// checks (secure context); one ceremony at a time; the options parsed with
// the RP ID rule (Public Suffix List); clientDataJSON built here; then the
// provider (laufey_webauthn_provider.h) with a 30..300 s timeout (none for
// conditional mediation), and on "fallthrough" or without a provider the
// back end's own authenticators. A navigation, the view closing, the page's
// AbortSignal and the timeout end a ceremony (the provider gets CANCEL).
//
// Threading: every method runs on the back end's UI thread. Answers from
// the provider and the fallthrough may arrive on any thread; they are posted
// to the UI thread through the host.

#ifndef LAUFEY_WEBAUTHN_SESSION_H_
#define LAUFEY_WEBAUTHN_SESSION_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "laufey_webauthn_bridge.h"

namespace laufey_common {

// What a fallthrough ceremony runs with: the page's options (re-parsed by
// PasskeyBeginForWebAuthnBridge with `host`'s RP ID rule), and what the
// session decided.
struct WebAuthnFallthrough {
  bool create = false;
  std::string origin;  // the engine's, serialized
  std::string host;    // the origin's host
  std::string rp_id;
  std::string client_data_json;  // BuildWebAuthnClientDataJson's bytes
  std::string public_key_json;
  uint32_t timeout_ms = 0;  // ClampWebAuthnBridgeTimeout's
};

struct WebAuthnSessionHost {
  // Runs `task` on the UI thread, later (never inline).
  std::function<void(std::function<void()> task)> post;
  // Calls `fire` on the UI thread after `ms`; the function returned cancels
  // it (UI thread).
  std::function<std::function<void()>(uint32_t ms, std::function<void()> fire)>
      start_timer;
  // The Public Suffix List (WebAuthnPublicSuffixFn's contract).
  WebAuthnPublicSuffixFn is_public;
  // The back end's own authenticators: runs the ceremony and calls `done`
  // with the page response JSON (any thread, at most once). Returns what
  // cancels it (UI thread; `done` may still run, and is then ignored).
  // Null: there are none (NotAllowedError).
  std::function<std::function<void()>(
      const WebAuthnFallthrough& ceremony,
      std::function<void(const std::string& page_json)> done)>
      fallthrough;
  // Whether a platform authenticator answers for any RP through the
  // fallthrough (isUserVerifyingPlatformAuthenticatorAvailable() without a
  // provider that says so).
  bool fallthrough_platform = false;
};

class WebAuthnSession : public std::enable_shared_from_this<WebAuthnSession> {
 public:
  // `window_id` / `webview_id` (0: the window's own page) name the view in
  // provider events.
  static std::shared_ptr<WebAuthnSession> Create(WebAuthnSessionHost host,
                                                 uint32_t window_id,
                                                 uint32_t webview_id);
  ~WebAuthnSession();
  WebAuthnSession(const WebAuthnSession&) = delete;
  WebAuthnSession& operator=(const WebAuthnSession&) = delete;

  // A message from the glue in the view's top frame. `engine_origin` is the
  // sending document's origin as the ENGINE reports it (kOpaqueOrigin, or
  // empty, when it has none). `reply` answers the page, at most once, on
  // the UI thread ({"ok":true} for a "cancel"); a ceremony that ends with
  // Close drops it unanswered.
  void HandleMessage(const std::string& text, const std::string& engine_origin,
                     std::function<void(const std::string& page_json)> reply);

  // The document is going away (a navigation started, another document
  // committed, its content process ended): the ceremony, if any, ends with
  // NotAllowedError.
  void DocumentChanging(const std::string& why);

  // The view is closing: the ceremony ends, the page is not answered, and
  // later messages are refused.
  void Close();

  bool active() const;

 private:
  struct Active;
  WebAuthnSession(WebAuthnSessionHost host, uint32_t window_id,
                  uint32_t webview_id);

  void Finish(const std::string* page_json);
  void FinishWith(const std::string& page_json);
  void FinishError(WebAuthnDomError error, const std::string& why);
  void OnProviderAnswer(uint64_t generation, const std::string& answer);
  void StartFallthrough();
  std::string CapabilitiesJson() const;

  WebAuthnSessionHost host_;
  const uint32_t window_id_;
  const uint32_t webview_id_;
  bool closed_ = false;
  std::unique_ptr<Active> active_;
  // Bumped whenever a ceremony ends: late answers for it are ignored.
  uint64_t generation_ = 0;
};

}  // namespace laufey_common

#endif  // LAUFEY_WEBAUTHN_SESSION_H_
