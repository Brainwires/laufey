// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// FedCM's browser role (API 68) for WebKitGTK pages, in a window's own page
// or a child web view: a page's navigator.credentials.get({ identity })
// becomes laufey's FedCM request (laufey_fedcm.h), whose IdP fetches go
// through libsoup 3 here and whose account chooser is the app's
// (set_fedcm_handler). See docs/webviews.md ("FedCM").
//
// Who is asking comes from WebKit, never from the page. WebKitGTK's script
// messages name no frame, so (as the WebAuthn bridge does):
// - the message handler is registered in laufey's FedCM script world, and
//   the glue that posts to it is injected into that world in the top frame
//   only (fedcm_bridge_js.h): a message can only come from the top frame;
// - the RP is the origin the top frame committed (recorded at
//   WEBKIT_LOAD_COMMITTED), which the glue's own self.origin must equal; user
//   activation is read by the glue, in its own world.
// A pending request ends when another document commits, the web process
// ends or the view goes; its answer goes only to the message's own reply.
//
// The IdP requests (FedcmHttp): a SoupSession of the bridge's own, with no
// cookie jar, cache or redirects (SOUP_MESSAGE_NO_REDIRECT: the 3xx is the
// response, which the core refuses); the body read in chunks and stopped
// past the core's cap; a GCancellable at the core's timeout. A credentialed
// request's Cookie header is built from the view's partition (its
// WebKitWebContext's website data manager's WebKitCookieManager):
// webkit_cookie_manager_get_cookies for the URL, then laufey_fedcm.h's
// FedcmCookieHeader (domain, path, Secure, expiry; only SameSite=None).
// Set-Cookie is never written back.
//
// WebKitGTK 2.40+ (script message replies); earlier, nothing. GTK thread
// only, unless said otherwise.

#ifndef LAUFEY_FEDCM_BRIDGE_LINUX_H_
#define LAUFEY_FEDCM_BRIDGE_LINUX_H_

#include <laufey.h>

#include "laufey_gtk.h"
#if LAUFEY_GTK4
#include <webkit/webkit.h>
#else
#include <webkit2/webkit2.h>
#endif

#include <cstdint>

namespace laufey_fedcm_gtk {

// Adds FedCM to a web view (its own content manager): `window_id`,
// `webview_id` (0: the window's own page) and `partition` (NULL for a
// window's own page) name it in events. The scripts are installed once a
// handler is registered (pages loaded after that). Torn down with the view.
void Attach(WebKitWebView* view, WebKitUserContentManager* content_manager,
            uint32_t window_id, uint32_t webview_id, const char* partition);

// set_fedcm_handler / fedcm_respond (API 68). Any thread.
void SetHandler(laufey_fedcm_handler_fn handler, void* user_data);
int32_t Respond(uint64_t id, const char* answer_json);

// LAUFEY_FEDCM_ISOLATED on WebKitGTK 2.40+, else LAUFEY_FEDCM_UNSUPPORTED.
// Any thread.
uint32_t Capabilities();

// Tests only, never in an app: lets views attached afterwards fetch an IdP
// over http on a loopback host (FedcmEnv::allow_insecure_loopback).
void AllowInsecureLoopbackForTesting(bool allow);

}  // namespace laufey_fedcm_gtk

#endif  // LAUFEY_FEDCM_BRIDGE_LINUX_H_
