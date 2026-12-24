// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The autofill hook (API 67) for WebKitGTK pages, in a window's own page or
// a child web view: the hook's script (autofill_bridge_js.h) reports login
// forms to the app's handler (set_autofill_handler), and the app's answers
// come back as key icons, a chooser and fills. See docs/webviews.md
// ("Autofill hook").
//
// Who is asking comes from WebKit, never from the page. WebKitGTK's script
// messages name no frame (WebKitUserContentManager's
// script-message-with-reply-received carries a value and a reply only), so:
// - the message handler is registered in the hook's own script world, and
//   the script that posts to it is injected into that world (every frame):
//   page script runs in the page's world, where the handler doesn't exist;
// - the script runs only in documents whose every ancestor is same-origin
//   with them (the top frame and same-origin iframes), and sends its
//   `self.origin`, read in its own world;
// - the backend accepts a message only when that origin equals the origin
//   the top frame committed (recorded at WEBKIT_LOAD_COMMITTED), and reports
//   that origin as both `origin` and `topOrigin`. Cross-origin frames are
//   never reported: there is no engine fact to attribute them by.
// An answer goes only to the message's own reply object, which WebKit drops
// with its document. The top frame's events are dropped when another
// document commits, the web process ends or the view is destroyed.
//
// WebKitGTK 2.40+ (script message replies); earlier, nothing. GTK thread
// only, unless said otherwise.

#ifndef LAUFEY_AUTOFILL_BRIDGE_LINUX_H_
#define LAUFEY_AUTOFILL_BRIDGE_LINUX_H_

#include <laufey.h>

#include "laufey_gtk.h"
#if LAUFEY_GTK4
#include <webkit/webkit.h>
#else
#include <webkit2/webkit2.h>
#endif

#include <cstdint>

namespace laufey_autofill_gtk {

// Adds the hook to a web view (its own content manager): `window_id`,
// `webview_id` (0: the window's own page) and `partition` (NULL for a
// window's own page) name it in events. The script is installed once a
// handler is registered (pages loaded after that). Torn down with the view.
void Attach(WebKitWebView* view, WebKitUserContentManager* content_manager,
            uint32_t window_id, uint32_t webview_id, const char* partition);

// set_autofill_handler / autofill_respond (API 67). Any thread.
void SetHandler(laufey_autofill_fn handler, void* user_data);
int32_t Respond(uint64_t id, const char* answer_json);

// LAUFEY_AUTOFILL_CAP_ISOLATED_WORLD | _SAME_ORIGIN_FRAMES on WebKitGTK
// 2.40+, else 0. Any thread.
uint32_t Capabilities();

}  // namespace laufey_autofill_gtk

#endif  // LAUFEY_AUTOFILL_BRIDGE_LINUX_H_
