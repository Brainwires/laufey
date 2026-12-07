// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The WebAuthn provider hook (API 63) for WebView2 pages: a page's
// navigator.credentials.create / .get, in a window's own page or a child web
// view, reaches the app's provider (set_webauthn_provider) first, and on
// "fallthrough" the Windows WebAuthn API (webauthn.dll). Top frame only; see
// docs/webviews.md ("WebAuthn provider").
//
// How it gets in before WebView2's own WebAuthn: WebView2 runs Chromium's
// navigator.credentials, which hands a ceremony to webauthn.dll with
// Chromium's clientDataJSON and never asks the embedder. Once a provider is
// registered, a script added with AddScriptToExecuteOnDocumentCreated, which
// WebView2 runs in each new document before any of the page's scripts,
// replaces navigator.credentials and PublicKeyCredential in the top-level
// document (the same shim WebKitGTK and WKWebView run, webauthn_bridge_js.h,
// with a page-world glue in front of it: WebView2 has no isolated worlds). The
// page's calls then reach the shim, never Chromium's implementation. Sub-frames
// return before touching anything (the script runs in every frame) and keep
// Chromium's WebAuthn.
//
// Which document asks, and its origin, come from WebView2:
// - the glue posts with window.chrome.webview.postMessage, captured before
//   any page script; only the WebView's own WebMessageReceived is listened
//   to, which WebView2 raises for its top-level document only (a frame's
//   messages go to its CoreWebView2Frame), and its Source must be the
//   WebView's Source (the committed top-level document);
// - the origin is the message's Source (the sending document's URI), and the
//   glue's self.origin must say the same, so an opaque (sandboxed) document is
//   refused.
// The page can see and post on that channel itself (the glue shares its
// world), but it can only ever ask for its own origin, and an answer names
// the document it is for (a random token of the glue's), so one posted while
// another document commits is ignored there. The browser checks, the
// clientDataJSON, the provider and the timeout are laufey_webauthn_session.h's.
//
// The Public Suffix List: Windows has no API for it, so none is used and the
// rule fails closed (an RP ID must be the document's own host, never a parent
// domain).
//
// UI thread only, unless said otherwise.

#ifndef LAUFEY_WEBAUTHN_BRIDGE_WIN_H_
#define LAUFEY_WEBAUTHN_BRIDGE_WIN_H_

#include <windows.h>
// WebView2.h needs the COM / OLE declarations wrl.h brings in.
#include <wrl.h>

#include <cstdint>
#include <functional>

#include "WebView2.h"
#include "laufey.h"

namespace laufey_webauthn_win {

// How the bridge reaches the UI thread: queues `task` there, never runs it
// inline. Set once by the backend, before any Attach. Any thread.
void Init(std::function<void(std::function<void()> task)> post_ui);

// Adds the bridge to a web view: `window_id` and `webview_id` (0: the
// window's own page) name it; `owner` is the top-level window that owns the
// OS dialog. Registers its own WebMessageReceived, NavigationStarting,
// ContentLoading and ProcessFailed handlers. `enable_web_messages`: the view
// turned web messages off (a child web view), and the bridge turns them on
// when it installs its script. The script is installed once a provider is
// registered.
void Attach(ICoreWebView2* webview, HWND owner, uint32_t window_id,
            uint32_t webview_id, bool enable_web_messages);
// The view is closing: its ceremony ends unanswered, the handlers go.
void Detach(uint32_t window_id, uint32_t webview_id);

// Whether a web message is the bridge's (the window's own handler skips
// those). Any thread.
bool IsBridgeMessage(const wchar_t* message);

// set_webauthn_provider / webauthn_provider_respond (API 63). Any thread.
void SetProvider(laufey_webauthn_provider_fn handler, void* user_data,
                 uint32_t flags);
int32_t Respond(uint64_t id, const char* response_json);

// LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER. Any thread.
uint32_t Capabilities();

}  // namespace laufey_webauthn_win

#endif  // LAUFEY_WEBAUTHN_BRIDGE_WIN_H_
