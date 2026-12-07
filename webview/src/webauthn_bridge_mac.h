// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The WebAuthn provider hook (API 63) for WKWebView pages: a page's
// navigator.credentials.create / .get, in a window's own page or a child web
// view, reaches the app's provider (set_webauthn_provider) first, and on
// "fallthrough" the OS's passkeys (AuthenticationServices). Top frame only;
// see docs/webviews.md ("WebAuthn provider") and webauthn_bridge_js.h for
// the scripts (the same two WebKitGTK runs).
//
// Which document asks, and its origin, come from WebKit, never the page:
// - the message handler is registered in a WKContentWorld of laufey's own,
//   with the glue script that posts to it as that world's only script,
//   injected into the main frame only: page script runs in the page world,
//   where the handler doesn't exist, and can't reach the glue's globals;
// - the origin is WKScriptMessage.frameInfo.securityOrigin, and the frame
//   must be the main frame (frameInfo.isMainFrame); the glue's self.origin
//   must say the same, so an opaque (sandboxed) document is refused;
// - the answer goes through the message's reply handler, which WebKit drops
//   once that document is gone.
// The browser checks, the clientDataJSON, the provider and the timeout are
// laufey_webauthn_session.h's.
//
// WebKit's own navigator.credentials (associated domains, or any RP with the
// web-browser public-key-credential entitlement) stays as it is until a
// provider is registered; pages loaded after that get the bridge's. Needs
// macOS 11 (content worlds and reply handlers): earlier, nothing changes.
//
// Main thread only, unless said otherwise. Pointers are WKWebView*.

#ifndef LAUFEY_WEBAUTHN_BRIDGE_MAC_H_
#define LAUFEY_WEBAUTHN_BRIDGE_MAC_H_

#include <laufey.h>

#include <cstdint>

namespace laufey_webauthn_mac {

// Adds the bridge to a web view created with its configuration's own
// content controller: `window_id` and `webview_id` (0: the window's own
// page) name it in provider events. The scripts are installed once a
// provider is registered.
void Attach(void* web_view, uint32_t window_id, uint32_t webview_id);
// The view is closing: its ceremony ends unanswered, the handler goes.
void Detach(void* web_view);
// The main frame started a navigation, committed another document, or lost
// its content process: the ceremony ends (NotAllowedError).
void DocumentChanging(void* web_view);

// set_webauthn_provider / webauthn_provider_respond (API 63). Any thread.
void SetProvider(laufey_webauthn_provider_fn handler, void* user_data,
                 uint32_t flags);
int32_t Respond(uint64_t id, const char* response_json);

// LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER on macOS 11+, else 0. Any thread.
uint32_t Capabilities();

}  // namespace laufey_webauthn_mac

#endif  // LAUFEY_WEBAUTHN_BRIDGE_MAC_H_
