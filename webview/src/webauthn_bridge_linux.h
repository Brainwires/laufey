// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// WebAuthn for WebKitGTK pages (WebKitGTK has none: WebKit bug 205350).
// A page's navigator.credentials.create / .get, in a window's own page or a
// child web view, reaches the app's WebAuthn provider (set_webauthn_provider,
// API 63), or, without one or when it falls through, security keys through
// liblaufey_webauthn.so. Top frame only; see docs/webviews.md ("WebAuthn")
// and webauthn_bridge_js.h for the scripts.
//
// Which document asks, and its origin, come from WebKit, never from the
// page. WebKitGTK's script messages name no frame, so:
// - the message handler is registered in the bridge's own script world, and
//   the script that posts to it is injected into that world in the top frame
//   only: a message can only come from that script, in the top frame;
// - the script sends `self.origin`, read in its own world (page script can't
//   reach that world's globals): the requesting document's own origin;
// - the backend accepts it only when it equals the origin the top frame
//   committed (recorded at WEBKIT_LOAD_COMMITTED, not the web view's URI,
//   which already names a pending navigation's target) and no navigation is
//   pending. An opaque document ("null") is refused.
// A ceremony is aborted when a load starts, when another document commits
// and when the view is destroyed; its answer goes only to the message's own
// reply object (dropped by WebKit if the document is gone).
//
// Then the browser checks (laufey_webauthn_bridge.h): a secure context, the
// RP ID against the origin and the Public Suffix List (libsoup's, with every
// single label counted as a public suffix), the options parsed strictly, the
// clientDataJSON built here, one ceremony per view, a timeout of 30..300 s.
//
// GTK thread only, unless said otherwise.

#ifndef LAUFEY_WEBAUTHN_BRIDGE_LINUX_H_
#define LAUFEY_WEBAUTHN_BRIDGE_LINUX_H_

#include <laufey.h>

#include "laufey_gtk.h"
#if LAUFEY_GTK4
#include <webkit/webkit.h>
#else
#include <webkit2/webkit2.h>
#endif

#include <cstdint>

namespace laufey_webauthn_gtk {

// Adds the bridge to a web view (its own content manager): `window_id` and
// `webview_id` (0: the window's own page) name it in provider events. The
// scripts are installed when the bridge can answer (a provider is
// registered, or the security-key library has the bridge's entry point);
// otherwise once a provider is registered (pages loaded after that). Torn
// down with the view.
void Attach(WebKitWebView* view, WebKitUserContentManager* content_manager,
            uint32_t window_id, uint32_t webview_id);

// set_webauthn_provider / webauthn_provider_respond (API 63). Any thread.
void SetProvider(laufey_webauthn_provider_fn handler, void* user_data,
                 uint32_t flags);
int32_t Respond(uint64_t id, const char* response_json);

// LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER, and _SECURITY_KEY when the
// security-key library loads, has the bridge's entry point and can list
// keys (probed once). Any thread.
uint32_t Capabilities();

// The Public Suffix rule the bridge uses (exposed for tests).
bool IsPublicSuffix(const char* domain);

}  // namespace laufey_webauthn_gtk

#endif  // LAUFEY_WEBAUTHN_BRIDGE_LINUX_H_
