// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The autofill hook (API 67) for WKWebView pages, in a window's own page or
// a child web view: the hook's script (autofill_bridge_js.h) reports login
// forms to the app's handler (set_autofill_handler), and the app's answers
// come back as key icons, a chooser and fills. See docs/webviews.md
// ("Autofill hook").
//
// Who is asking comes from WebKit, never from the page:
// - the message handler is registered in a WKContentWorld of laufey's own,
//   and the script that posts to it is that world's only script (every
//   frame): page script runs in the page world, where the handler doesn't
//   exist;
// - a message's frame origin is WKScriptMessage.frameInfo.securityOrigin,
//   and the script's own self.origin must say the same (an opaque document
//   is refused). The main frame's message is the top's; a sub-frame's
//   topOrigin is the origin of the document the main frame last committed,
//   and it is sameOriginWithAncestors only when its origin is that one and
//   the script's ancestor walk agrees. Cross-origin frames are reported with
//   their own origin and sameOriginWithAncestors false;
// - an answer goes through the message's reply handler, which WebKit drops
//   once that document is gone: a fill reaches only the document whose
//   click asked for it.
// Needs macOS 11 (content worlds and reply handlers): earlier, nothing.
//
// Main thread only, unless said otherwise. Pointers are WKWebView*.

#ifndef LAUFEY_AUTOFILL_BRIDGE_MAC_H_
#define LAUFEY_AUTOFILL_BRIDGE_MAC_H_

#include <laufey.h>

#include <cstdint>

namespace laufey_autofill_mac {

// Adds the hook to a web view created with its configuration's own content
// controller: `window_id`, `webview_id` (0: the window's own page) and
// `partition` (NULL for a window's own page) name it in events. The script
// is installed once a handler is registered (the view's next document).
void Attach(void* web_view, uint32_t window_id, uint32_t webview_id,
            const char* partition);
// The view is closing: its waiting events are dropped, the handler goes.
void Detach(void* web_view);
// The main frame committed another document, or lost its content process:
// the old document's waiting events are dropped and the committed origin
// (sub-frames' topOrigin) is read again.
void DocumentCommitted(void* web_view);

// set_autofill_handler / autofill_respond (API 67). Any thread.
void SetHandler(laufey_autofill_fn handler, void* user_data);
int32_t Respond(uint64_t id, const char* answer_json);

// LAUFEY_AUTOFILL_CAP_ISOLATED_WORLD | _SAME_ORIGIN_FRAMES |
// _CROSS_ORIGIN_FRAMES on macOS 11+, else 0. Any thread.
uint32_t Capabilities();

}  // namespace laufey_autofill_mac

#endif  // LAUFEY_AUTOFILL_BRIDGE_MAC_H_
