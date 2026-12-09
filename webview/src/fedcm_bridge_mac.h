// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// FedCM's browser role (API 68) for WKWebView pages, in a window's own page
// or a child web view: a page's navigator.credentials.get({ identity })
// becomes laufey's FedCM request (laufey_fedcm.h), whose IdP fetches go
// through NSURLSession here and whose account chooser is the app's
// (set_fedcm_handler). See docs/webviews.md ("FedCM").
//
// Who is asking comes from WebKit, never from the page:
// - the message handler is registered in laufey's FedCM WKContentWorld, and
//   the glue that posts to it is that world's only script, in the main frame
//   only (fedcm_bridge_js.h); the page-world shim talks to the glue through
//   a channel page script can't reach;
// - the RP is WKScriptMessage.frameInfo.securityOrigin of a main-frame
//   message, which the glue's own self.origin must equal; user activation
//   is read by the glue, in its own world;
// - the answer goes through the message's reply handler, which WebKit drops
//   once that document is gone.
//
// The IdP requests (FedcmHttp): an ephemeral NSURLSession per request with
// no cookie storage, no cache and no credential storage; redirects refused
// in the delegate (the 3xx is the response, which the core refuses); the
// body stopped past the core's cap. A credentialed request's Cookie header
// is built from the view's own data store (the partition's
// WKWebsiteDataStore, the default one for a window's page):
// WKHTTPCookieStore's cookies through laufey_fedcm.h's FedcmCookieHeader
// (domain, path, Secure, expiry; only cookies WebKit sends cross-site, i.e.
// no SameSite=Lax / Strict). Set-Cookie is never written back.
//
// Needs macOS 11 (content worlds and reply handlers): earlier, nothing.
// Main thread only, unless said otherwise. Pointers are WKWebView*.

#ifndef LAUFEY_FEDCM_BRIDGE_MAC_H_
#define LAUFEY_FEDCM_BRIDGE_MAC_H_

#include <laufey.h>

#include <cstdint>

namespace laufey_fedcm_mac {

// Adds FedCM to a web view created with its configuration's own content
// controller: `window_id`, `webview_id` (0: the window's own page) and
// `partition` (NULL for a window's own page) name it in events. The scripts
// are installed once a handler is registered (the view's next document).
void Attach(void* web_view, uint32_t window_id, uint32_t webview_id,
            const char* partition);
// The view is closing: a pending request rejects NotAllowedError.
void Detach(void* web_view);
// The main frame committed another document, or lost its content process:
// a pending request ends (AbortError; the page that asked is gone).
void DocumentCommitted(void* web_view);

// set_fedcm_handler / fedcm_respond (API 68). Any thread.
void SetHandler(laufey_fedcm_handler_fn handler, void* user_data);
int32_t Respond(uint64_t id, const char* answer_json);

// LAUFEY_FEDCM_ISOLATED on macOS 11+, else LAUFEY_FEDCM_UNSUPPORTED. Any
// thread.
uint32_t Capabilities();

}  // namespace laufey_fedcm_mac

#endif  // LAUFEY_FEDCM_BRIDGE_MAC_H_
