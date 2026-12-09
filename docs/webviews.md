# Child web views

A child web view (API 58) is a second, native browser view inside a window, laid
over the window's page at bounds the embedder sets. It loads http(s) sites,
including ones that refuse to be framed, so an app can show a web page next to
its own UI without an `<iframe>`.

```rust
use laufey::{create_webview, WebViewBounds, WebViewOptions};

let view = create_webview(
  window.id(),
  &WebViewOptions {
    url: "https://github.com/".into(),
    bounds: WebViewBounds { x: 0.0, y: 48.0, width: 800.0, height: 552.0 },
    partition: Some("github".into()),
    ..Default::default()
  },
  |event| println!("{} {}", event.kind.name(), event.detail_json),
)?;
view.set_bounds(WebViewBounds { x: 0.0, y: 48.0, width: 1024.0, height: 700.0 });
view.navigate("https://github.com/denoland")?;
```

## Engines

| Backend                     | Engine                                                                                  | Capabilities                                                                                                                                                                                |
| --------------------------- | --------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| CEF                         | An Alloy-style `CefBrowserView` added with `CefWindow::AddOverlayView` (custom docking) | everything; persistent partitions when the app's profile is on disk                                                                                                                         |
| WebView, macOS              | A second `WKWebView`, a subview of the window's page view                               | everything; persistent partitions on macOS 14+ (`WKWebsiteDataStore` per partition), permission prompts on macOS 12+                                                                        |
| WebView, Windows (WebView2) | A second `ICoreWebView2Controller` in a host window above the page's controller         | everything but zoom, find, DevTools, context menu, print, clipboard and unhandled keys (below), on a runtime with profiles (`ICoreWebView2Environment10`; else `webview_capabilities` is 0) |
| WebView, Linux (WebKitGTK)  | A second `WebKitWebView`, a child of the `GtkOverlay` that holds the window's page view | everything but zoom, find, DevTools, context menu, print and clipboard (below); persistent partitions when the app has a data directory, evaluate on WebKitGTK 2.40+                        |
| Winit                       | None (the entry points are NULL)                                                        |                                                                                                                                                                                             |

`webview_capabilities` reports `LAUFEY_WEBVIEW_CAP_*` and the engine (bits
24–27). On a backend without web views `create_webview` answers
`LAUFEY_WEBVIEW_UNSUPPORTED`.

## Isolation

A web view is a browsing context of its own:

- **No bridge.** Its pages get no injected bridge or external-link script, no
  JS-call handler hears them, and no binding or custom-scheme handler is
  reachable from them. On CEF it has its own `CefClient`, which drops every
  process message its renderer sends, and the renderer is told (through the
  browser's `extra_info`) never to install the bridge. On WebView2 its web view
  has no init script, web messages and host objects off, and no
  `WebResourceRequested` filter (the environment's custom schemes are served
  only for the page's controllers).
- **Its own storage.** `partition` names a storage profile (cookies,
  localStorage, IndexedDB, cache) shared by the views with the same name and
  never the app's own: a `CefRequestContext` per name under
  `<profile>/WebViews/<name>` on CEF, a `WKWebsiteDataStore` for a UUID derived
  from the name on macOS 14+ (`PartitionUuid`), a WebView2 profile in the app's
  user data folder (`wv~<name with ':' as '~'>`, or `wvh~<hash>` for a name with
  upper case, over 61 characters or a final `.`, as profile names ignore case
  and stop at 64) on Windows, InPrivate for an ephemeral one, a
  `WebKitWebContext` over a `WebKitWebsiteDataManager` under
  `<app data dir>/WebViews/<name>` on WebKitGTK. `"ephemeral"` or
  `"ephemeral:<name>"` is kept in memory; so is every partition where
  `LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS` is not reported (macOS before 14, a
  CEF app with an in-memory profile, a WebKitGTK app without a data directory:
  no `LAUFEY_DATA_DIR` / `LAUFEY_APP_ID`). The default is `"webview:default"`.
- **None of the window's keyboard events.** Keys typed into a view are its
  page's: they never reach the window's keyboard handler (they may be a
  third-party page's passwords). Only the app menu's accelerators, the view's
  `forwardKeys` matches and the keys its page didn't handle reach the embedder,
  the last two as the view's KEY events. WKWebView's window-wide key monitor and
  WebKitGTK's window key handler skip a focused child view; CEF and WebView2
  give a child view's keys to its own browser only.
- **None of the window's mouse events.** Clicks, moves and scrolls over a shown
  view are its page's: the window's mouse handlers never see them. WKWebView's
  window-wide monitors hit-test the event against the child views, WebKitGTK's
  window handlers check the event's widget, and CEF's mouse monitors on Windows
  (a thread hook) and Linux (XI2) skip points over a shown overlay
  (`CoversScreenPixel`). On CEF for macOS each overlay is a window of its own,
  and WebView2 delivers a view's input to its own window only. The view still
  reports FOCUS before the first click reaches its page.
- **None of the window's cursor.** Over a shown view only its page sets the
  cursor; over a hidden one the window's page does. A WKWebView child is a
  subview of the window's page view, whose WebKit tracking area covers it, so
  the page view drops the mouse moves that hit-test into a shown child (as
  WebKit drops those over a view stacked above it); a drag that starts in the
  window's page is still the page's. A WebKitGTK view has a window of its own,
  whose cursor is the only one shown over it, and Chromium (CEF, WebView2) sets
  a page's cursor only while the page's own view is under the pointer.
- **None of the window's navigation rules.** The window's navigation guard and
  will-navigate handler never see the view; its main frame may load http(s)
  pages and `about:blank`, and any other scheme (`file:`, `data:`,
  `javascript:`, the app's custom schemes, `mailto:`) is cancelled.

## Popups, downloads and permissions

| Option        | Values                                                                                                                                                                                                                                          |
| ------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `allowPopups` | `"same-view"` (default): the popup's URL loads in the view. `"browser"`: it opens in the OS browser. `"deny"`: nothing opens and a `NEW_WINDOW` event says what was asked. `"window"`: it opens in a new window with a view of its own (below). |
| `downloads`   | `"deny"` (default), `"ask"` (a save panel; WebView2's own download UI), `"browser"` (the URL opens in the OS browser), `"app"` (API 59: the app decides, below).                                                                                |
| `permissions` | `"deny"` (default: refused without a prompt), `"ask"` (the engine's prompt, or a message dialog naming the origin on CEF and WebKitGTK), `"app"` (API 59: the app answers).                                                                     |

Except under `"window"`, no second view is ever created for a popup: the page's
`window.open()` returns `null`.

A link the user opens elsewhere is never a popup: activating a link with Cmd
(macOS) or Ctrl (Windows, Linux) held, or with the middle button, loads nothing
in the view, whatever `allowPopups` says, and a `NEW_WINDOW` event carries the
URL with the disposition `"background-tab"`, or `"foreground-tab"` when Shift is
held too, as a browser would open it. The app decides where it goes. A URL the
view could not load (`javascript:`, `mailto:`, ...) raises no event. WKWebView
and WebKitGTK report the click's own modifiers and button; WebView2 does not, so
laufey takes the keys held at the view's last mouse press (2 seconds at most
before the request) and that press's button, or the keys held at the request for
a keyboard activation (Ctrl+Enter). CEF names a disposition for every popup and
new-tab request (`OnBeforePopup`, and `OnOpenURLFromTab` for a link without a
target), but Chromium says "new foreground tab" for a plain `target=_blank`
click as well as for a Ctrl+Shift one, so laufey checks its word against the
input it saw: the keys and button of the view's last mouse press (2 seconds at
most before the request; the OS input hooks laufey already runs on each
platform), the modifiers of the view's last keydown (Ctrl+Enter), and the keys
held at the request (macOS, Windows). "New background tab" is always such a
click; "new foreground tab" is one only when Shift was seen with Ctrl / Cmd or
the middle button; a plain `target=_blank` click stays a popup.

| `disposition`      | When                                                                                    |
| ------------------ | --------------------------------------------------------------------------------------- |
| `"popup"`          | A refused popup (`allowPopups: "deny"`, or one `"window"` could not open) with features |
| `"tab"`            | Any other refused popup                                                                 |
| `"background-tab"` | A link opened with Cmd / Ctrl or the middle button                                      |
| `"foreground-tab"` | The same with Shift held too                                                            |
| `"popup-window"`   | A popup opened in a window of its own (`allowPopups: "window"`), with its ids           |

## Popups in windows of their own

With `"allowPopups": "window"` (`LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS`; an engine
without it refuses the option as `LAUFEY_WEBVIEW_INVALID`) a popup the page
opens with a user gesture (`window.open()`, a `target=_blank` link or form)
opens as a browser would open it: in a new top-level window. laufey creates the
window as `create_window` would (an id of the same series, closed with
`close_window`, its close button going through the close-requested handler like
any window's) and, filling its page area, a view of its own:

- **The opener's settings.** The same partition (cookies and storage),
  `downloads`, `permissions`, `userAgent`, `contextMenu`, `clipboardRead`,
  `clipboardWrite`, `forwardKeys` and `allowPopups` (a popup's popup opens a
  window too). The navigation rules are the same as any view's: none of the
  window's guard, http(s) and `about:blank` only (a popup to another scheme is
  refused).
- **`window.opener`.** The popup's page is related to the opener's, as each
  engine relates them: WKWebView's `createWebViewWithConfiguration` returns the
  popup's view made from the configuration WebKit gave; WebView2's
  `NewWindowRequested` is answered (`put_NewWindow`) with the popup's
  `CoreWebView2`, made from the opener's environment and profile; WebKitGTK's
  `create` returns a view made with `related-view`; CEF lets `OnBeforePopup`
  create the popup's browser (the opener's request context) and lays its
  `BrowserView` over the new window. OAuth-style flows that `postMessage` to the
  opener work.
- **Window features.** `width` / `height` give the window's content size
  (default 800 x 600, each clamped to 100..8192); `left` / `top` its position on
  the screen. WebKitGTK tells them only once the popup is ready to show, so its
  window opens at the default size and is then resized and moved.
- **Events.** The opener's `NEW_WINDOW` comes first:
  `{"url", "disposition": "popup-window", "windowId", "webviewId"}`. Then the
  popup view's events come to the opener's sink (the `on_event` and `user_data`
  of the view `create_webview` made, for a popup's popup too) with the popup's
  own id, and every `webview_*` call takes that id. The popup's `CLOSED` is
  `{"openerId": n}` (the view that opened it), which does not end the sink's
  `user_data`; the opener's own `CLOSED` (`{}`) still does, and after it nothing
  of its popups is reported (they stay open until closed).
- **Closing.** The window's title follows the popup's page. The page's
  `window.close()` closes the window; closing the window (`close_window`, or the
  user) closes the view; `webview_close` on the popup's view closes its window
  too. `webview_set_bounds` changes nothing for it: it keeps filling the window.
- **Refused** (a `NEW_WINDOW` `"popup"` / `"tab"`, as under `"deny"`): a popup
  without a user gesture (WKWebView and WebKitGTK block those before laufey
  hears of them, so no event), a URL the view could not load, a 17th popup open
  at once under one `create_webview` view, and a window the app is quitting too
  late to open. On CEF a popup's first request may still carry the engine's user
  agent: `userAgent` is applied once its browser exists.

## Downloads the app decides (API 59)

With `"downloads": "app"` (`LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS`) the view shows
no download UI and writes nothing by itself. Each download is a series of
`DOWNLOAD` events with one `id`:

```rust
use laufey::{DownloadAction, WebViewEventKind};

let view = create_webview(window.id(), &options, move |event| {
  if event.kind == WebViewEventKind::Download {
    // {"id": 7, "state": "requested", "url": "...", "filename": "report.pdf",
    //  "mimeType": "application/pdf", "totalBytes": 48213, "receivedBytes": 0}
    println!("{}", event.detail_json);
  }
})?;
view.download_control(7, DownloadAction::Save("/Users/me/Downloads/report.pdf"))?;
```

- `"requested"` is the first event. The download waits until the app answers
  with `download_control`: `Save(path)` (an absolute path whose directory
  exists; a regular file there is replaced; a directory or a symbolic link is
  refused), `SaveAs` (the OS save panel, as `"ask"`; dismissing it cancels the
  download) or `Cancel`.
- `"progressing"` then repeats, at most five a second per download, with
  `receivedBytes`, `totalBytes` where known and `path`.
- `"completed"`, `"cancelled"` and `"interrupted"` end it. An interrupted
  download whose `canResume` is true waits for `Resume` or `Cancel`.
- `Pause` / `Resume` work where `LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE` is reported.
- `filename` is always a bare, sanitized file name (`SanitizeDownloadFileName`):
  the page and the server only propose a name, never a path.
- Closing the view cancels its downloads; their `"cancelled"` events come before
  `CLOSED`. At most `LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS` (16) may wait for an
  answer in one view; one more is cancelled without an event.
- A download that did not complete leaves no file at its path.

An engine without the capability refuses the option (`LAUFEY_WEBVIEW_INVALID`)
rather than fall back to its default.

| Engine    | Events from                                                                                           | Pause / resume                                                                              | Notes                                                                                                                                                                                                                                    |
| --------- | ----------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| CEF       | `CefDownloadHandler` (`OnBeforeDownload`, `OnDownloadUpdated`)                                        | yes (`CefDownloadItemCallback::Pause` / `Resume`); `canResume` follows the interrupt reason | Chromium starts receiving into a temporary file of its own while the download waits for the app, and deletes it on cancel; nothing is written to a path the app did not choose. A cancel after `Save` also removes what was at the path. |
| WKWebView | `WKDownloadDelegate` (macOS 11.3+); progress from the download's `NSProgress`                         | no: a `WKDownload` can only be cancelled with resume data, which a server may not honour    | `Pause` / `Resume` answer `UNSUPPORTED`; `canResume` is always false.                                                                                                                                                                    |
| WebView2  | `ICoreWebView2_4::DownloadStarting` (held with a deferral), `ICoreWebView2DownloadOperation`'s events | yes (`Pause` / `Resume`, `CanResume`)                                                       | WebView2's own download UI never shows (`Handled`).                                                                                                                                                                                      |
| WebKitGTK | `WebKitDownload`'s `decide-destination`, `received-data`, `failed`, `finished` (WebKitGTK 2.40+)      | no (WebKitGTK has no pause)                                                                 | `Pause` / `Resume` answer `UNSUPPORTED`; `canResume` is always false.                                                                                                                                                                    |

WebView2 pauses a download asynchronously (`Pause` interrupts it with
`USER_PAUSED` a moment later, and a `Resume` before that does nothing): a
`RESUME` that comes before the pause has taken effect is applied once it has, so
a pause followed at once by a resume leaves the download running.

WebView2 has been seen to raise a download's `StateChanged` 20 s or more late,
or not at all, on a loaded machine; a likely cause is the work Windows does on a
finished download before WebView2 calls it complete (the mark of the web, a
Defender scan), which can be slow on a cold machine. So once a download is saved
(or resumed), laufey also reads its state every second, until 5 minutes after
its last sign of life (the save, a resume, received bytes), and reports a
completion or an interruption `StateChanged` has not: each event still goes
once, whichever sees it first. SmartScreen stays on.

## Permission requests the app answers (API 59)

With `"permissions": "app"` (`LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS`) the
engine's own prompt never shows. Each request is a `PERMISSION_REQUEST` event:

```json
{
  "id": 3,
  "state": "requested",
  "origin": "https://meet.example",
  "permissions": ["camera", "microphone"],
  "frame": { "isMain": false, "origin": "https://embed.example" }
}
```

`permission_respond(id, allow)` allows or refuses everything the request asked
for. A request that goes away unanswered (the page navigates, the engine
withdraws it, the view closes) is refused and reported with
`{"id": 3, "state": "cancelled"}`. A kind laufey cannot name is refused without
an event, and at most `LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS` (16) may wait per
view. An allowed capture still needs the OS's own consent for the app (on macOS
the camera / microphone prompt and the bundle's usage strings).

| Engine    | Kinds it can raise                                                                                                                                                                   | `frame`                                                                                    | What the engine remembers                                                                                                                                                                         |
| --------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| CEF       | camera, microphone, screen, geolocation, notifications, midi, pointer-lock, storage-access, sensors, window-management, local-fonts, file-system, multiple-downloads                 | for camera, microphone and screen (`OnRequestMediaAccessPermission`); not for the others   | Chromium stores an allow or a refusal of a prompted kind per origin in the view's partition, so the same origin may not be asked again there; camera, microphone and screen are asked every time. |
| WKWebView | camera, microphone (macOS 12+). WebKit refuses the others without asking the embedder.                                                                                               | yes (`initiatedByFrame`)                                                                   | WebKit may reuse an answer for the same document.                                                                                                                                                 |
| WebView2  | camera, microphone, geolocation, notifications, sensors, clipboard-read, multiple-downloads, file-system, autoplay, local-fonts, midi, window-management. Screen capture is refused. | yes, where every frame took the frame-level handler (`ICoreWebView2Frame3`); else left out | nothing where the runtime has `SavesInProfile` (set to false); an older runtime may save the answer in the partition's profile.                                                                   |
| WebKitGTK | camera, microphone, screen, geolocation, notifications, pointer-lock, storage-access, clipboard-read (2.42+)                                                                         | no; `origin` is the top-level page's (for storage-access, the requesting domain)           | the web process keeps a notification answer per origin while it lives, and geolocation / capture answers per document.                                                                            |

Clipboard reads stay under the `clipboardRead` option where the engine applies
it (CEF, WKWebView).

## WebAuthn (passkeys) in a view's page

WebAuthn is not a permission request: no engine asks the embedder, so
`"permissions"` never refuses it. Whether a site's own
`navigator.credentials.create()` / `.get()` works in a view depends on the
engine and, on macOS, on how the app is signed. `webview_capabilities` reports
it for any relying party (a third-party site's RP ID):
`LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM` (the OS platform authenticator and its
passkey sheet) and `LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY` (roaming security
keys).

| Engine    | Reported                                                                                                                                                                                                                                                                                                                                         |
| --------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| WKWebView | both, on macOS 13.5+, only when the process is signed with `com.apple.developer.web-browser.public-key-credential` (a managed entitlement Apple grants on request, carried by an embedded provisioning profile). Without it WebKit accepts only RP IDs in the app's associated domains (`webcredentials:`), which the bits do not describe.      |
| WebView2  | what webauthn.dll offers (Windows 10 1903+): `SECURITY_KEY` when the API is there, `PLATFORM` when Windows Hello is set up (probed once per launch). The OS dialog takes any RP ID.                                                                                                                                                              |
| WebKitGTK | `SECURITY_KEY` when `liblaufey_webauthn.so` loads and can list keys (probed once per launch), through laufey's own WebAuthn bridge (WebKitGTK has none, WebKit bug 205350); see [WebAuthn on WebKitGTK](#webauthn-on-webkitgtk). Never `PLATFORM`: an app that is its own authenticator says so itself (`LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER`). |
| CEF       | neither: views are Alloy-style browsers, without Chrome's authenticator dialogs (PIN entry, account choice, hybrid); not verified on a device.                                                                                                                                                                                                   |

The window's own page uses the same engine, so the same rules apply to it; the
app's passkey API (passkeys.md) is separate and needs no web-browser entitlement
for the app's associated domains. Once the app registers a
[WebAuthn provider](#webauthn-provider), WKWebView and WebView2 pages loaded
after that use laufey's `navigator.credentials` instead of the engine's (the
provider first, then the OS passkey API).

### WebAuthn on WebKitGTK

WebKitGTK has no `navigator.credentials` at all, so laufey brings its own (phase
1: the top frame only, security keys over USB and the app's provider; no hybrid
/ phone sign-in yet). It is on by default in every window page and child web
view, wherever it can answer: a provider is registered, or
`liblaufey_webauthn.so` is installed beside the backend (pages loaded after a
provider is first registered get it too).

The page sees `navigator.credentials.create()` / `.get()`, `store()`
(NotSupportedError), `preventSilentAccess()` and `PublicKeyCredential` (with
`isUserVerifyingPlatformAuthenticatorAvailable()`,
`isConditionalMediationAvailable()`, `getClientCapabilities()`,
`parseCreationOptionsFromJSON()` / `parseRequestOptionsFromJSON()`, and
`toJSON()` on its results), defined non-writable and non-configurable, and only
where `window.isSecureContext`. Sub-frames get nothing (WebKitGTK's own
behaviour: no `navigator.credentials`).

What makes it safe is where the facts come from:

- **The caller.** WebKitGTK's script messages name no frame. The bridge's
  message handler is registered in its own script world, and the only script in
  that world is injected into the top frame only, so a message can only come
  from that script in the top frame: page script runs in the page's world, and
  no other frame has it. The page's `navigator.credentials` talks to that script
  through a DOM element it never inserts into the document, exchanged at
  document start before any page script runs: the page can neither read the
  requests and answers nor forge them.
- **The origin.** That script sends `self.origin`, read in its own world, whose
  globals page script cannot reach: the requesting document's own origin. The
  backend accepts a request only when it equals the origin the top frame
  committed (recorded at `WEBKIT_LOAD_COMMITTED`, never the web view's URI,
  which already names a navigation's target while the old page still runs) and
  no navigation is pending. An opaque origin (a CSP-sandboxed page, `data:`) is
  refused.
- **The checks** are a browser's (WebAuthn L3 5.1.3 / 5.1.4), done natively: a
  secure context (https, or http on a loopback host); the RP ID defaults to the
  origin's host, and one given must equal it or be a parent domain that isn't a
  public suffix (the Public Suffix List through libsoup, every single label
  counted as one), compared exactly (lowercase A-labels); on an IP host only the
  host itself; options parsed strictly (malformed: TypeError); `clientDataJSON`
  built natively (`type`, `challenge`, `origin`, `crossOrigin: false`, in that
  order), never taken from the page; a timeout of 30 to 300 s (120 s by
  default); one ceremony per view; and an answer only when the credential is
  well-formed, its authenticator data carries the RP ID's hash and user
  presence, and it signs exactly those `clientDataJSON` bytes.
- **The end of a ceremony.** A page's `AbortSignal`, a load starting, another
  document committing, the view closing and the timeout end it; the answer goes
  only to the requesting document (WebKit drops it if that document is gone).

Without a provider (or when it answers `fallthrough`), the ceremony goes to a
security key through `liblaufey_webauthn.so`, with the same dialogs as the app's
passkey API (insert / touch the key, its PIN with the attempts left, Cancel). A
discoverable `get` signs in with the first credential the key returns for the RP
ID; there is no account chooser yet.

DOMExceptions follow the spec: a refusal or failure the page isn't told more
about is `NotAllowedError` (cancelled, timed out, no credential, another
document); `SecurityError` for an RP ID the origin can't claim or an insecure
context; `NotSupportedError` for options no authenticator here can meet (a
platform authenticator, conditional mediation without a provider that offers
it); `InvalidStateError` for an excluded credential; `AbortError` for an aborted
signal (or its reason); `TypeError` for malformed options.

### WebAuthn provider

An app can be the authenticator itself (a software passkey store, say):
`set_webauthn_provider(handler, user_data, flags)` (API 63; Rust:
`laufey::set_webauthn_provider`) makes it receive every ceremony a page starts,
after the checks above, and `webauthn_provider_respond(id, json)` answers it.
`LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER` says where the hook works: WebKitGTK,
WKWebView (macOS 11+) and WebView2 (the entry points are NULL on CEF and Winit).
`flags`: `LAUFEY_WEBAUTHN_PROVIDER_PLATFORM` (the page's
`isUserVerifyingPlatformAuthenticatorAvailable()` is true; it is also true where
the fallthrough reaches an OS platform authenticator for any RP: WKWebView with
the web-browser entitlement, WebView2 with Windows Hello set up) and
`_CONDITIONAL` (it answers `mediation: "conditional"` requests, and
`isConditionalMediationAvailable()` is true).

This is the contract every engine's back end implements, so an app's provider
works unchanged wherever the bit is reported:

1. **Only engine facts.** The event's `origin` is the requesting document's
   origin as the engine knows it (the table below), and the script's own
   `self.origin` must say the same, so an opaque (sandboxed) document is
   refused. `topOrigin` is the top-level document's; a back end that can't tell
   refuses sub-frames (all do in phase 1, so `sameOriginWithAncestors` is always
   true).
2. **The browser checks first** (secure context, RP ID and Public Suffix List,
   strict options, timeout), in the back end, whatever the provider checks
   again. Nothing failing them reaches the provider.
3. **`clientDataJSON` is the back end's.** The event carries the exact bytes
   (`clientDataJSON`, base64url) and their SHA-256 (`clientDataHash`): the
   provider signs over `authenticatorData || clientDataHash`. A credential whose
   own `clientDataJSON` differs is refused; the page always gets the back end's
   bytes. The one exception is WKWebView's fallthrough: AuthenticationServices
   serializes `clientDataJSON` itself, so its answer must say exactly the same
   members (`type`, `challenge`, `origin`, `crossOrigin` false or absent, no
   `topOrigin`, nothing else, nothing twice), and the page gets the OS's bytes,
   which its signature covers.
4. **One answer.** `{"type":"credential", "credential": ...}` is WebAuthn's
   `RegistrationResponseJSON` / `AuthenticationResponseJSON` (base64url binary
   members; `id` equal to `rawId`'s base64url; `response.authenticatorData`
   required for both kinds, with the RP ID hash and user presence, plus attested
   credential data for `create`; `attestationObject` and `publicKeyAlgorithm`
   for `create`; `signature` and an optional `userHandle` of at most 64 bytes
   for `get`; `clientExtensionResults` an object).
   `{"type":"error", "name": ...,
   "message": ...}` names `NotAllowedError`,
   `InvalidStateError`, `NotSupportedError`, `SecurityError`, `AbortError` or
   `ConstraintError` (any other name is `NotAllowedError`).
   `{"type":"fallthrough"}` hands the ceremony to the back end's own
   authenticators (the table below), as if no provider were registered; the
   provider's timeout stops, the OS's own runs. A credential that fails the
   checks reaches the page as `NotAllowedError`, whichever authenticator made
   it.
5. **Cancellation.** When a ceremony ends unanswered (`AbortSignal`, a
   navigation, the view closing, the timeout), the provider gets a `CANCEL`
   event `{"id": <id>}`; an answer after it is refused
   (`LAUFEY_WEBVIEW_INVALID`). Removing the provider (`handler` NULL) fails
   every unanswered ceremony with `NotAllowedError`.
6. **Threads.** Events arrive on the UI thread, and the handler returns
   promptly; `webauthn_provider_respond` works from any thread, even from inside
   the handler.

Per engine:

| Engine    | Where the script runs, and how it gets in first                                                                                                                                                                                                                                                                                                                                                                                                | Who supplies the origin                                                                                                                                                                             | What `fallthrough` (and no provider) does                                                                                                                                                                                                                                                                                                                                                                                                                                     | Public Suffix List                                                                        |
| --------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------- |
| WebKitGTK | Always (it has no WebAuthn), where a provider or the security-key library can answer. The glue and its handler in a script world of their own, the top frame only.                                                                                                                                                                                                                                                                             | The glue's `self.origin`, read in its own world, equal to the origin the top frame committed (`WEBKIT_LOAD_COMMITTED`) with no navigation pending.                                                  | Security keys through `liblaufey_webauthn.so`, with laufey's `clientDataJSON` byte for byte.                                                                                                                                                                                                                                                                                                                                                                                  | libsoup's.                                                                                |
| WKWebView | From the first document loaded after a provider is registered (before that, WebKit's own WebAuthn). The glue and its reply handler in a `WKContentWorld` of laufey's own, the main frame only; the page-world shim replaces WebKit's `navigator.credentials` and `PublicKeyCredential`, so the page never reaches WebKit's. Sub-frames keep WebKit's.                                                                                          | `WKScriptMessage.frameInfo.securityOrigin` of a main-frame message (`frameInfo.isMainFrame`).                                                                                                       | AuthenticationServices (the OS passkey sheet: iCloud Keychain, security keys, a phone). With the web-browser public-key-credential entitlement (macOS 13.5+), through the web-browser providers' client data naming the page's origin; without it the OS names `https://<rpId>` itself and takes only an RP ID of the app's associated domains, so only a page at exactly that origin can use it (any other: `NotAllowedError`). The OS serializes `clientDataJSON` (item 3). | CFNetwork's (`_CFHostIsDomainTopLevel`, WebKit's own); without it, the RP ID is the host. |
| WebView2  | From the first document loaded after a provider is registered (before that, Chromium's own WebAuthn). `AddScriptToExecuteOnDocumentCreated` runs the glue and shim in each new document before any page script; in the top-level document they replace Chromium's `navigator.credentials` and `PublicKeyCredential`. Sub-frames return at once and keep Chromium's. WebView2 has no isolated worlds: the glue shares the page's world (below). | The `WebMessageReceived` of the WebView itself (raised for its top-level document; a frame's messages go to its `CoreWebView2Frame`): the message's `Source`, which must be the WebView's `Source`. | webauthn.dll (Windows Hello, security keys, a phone), with laufey's `clientDataJSON` byte for byte.                                                                                                                                                                                                                                                                                                                                                                           | None (Windows has no API for it): the RP ID must be the document's host.                  |

On WebView2 the page can see and post on the glue's channel (it shares the
page's world), but every request is attributed to its sending document by
WebView2, so a page can only ever ask for its own origin; each answer names the
requesting document's random token, and the glue of any other document ignores
it. A child web view's web messages (`window.chrome.webview`), off otherwise,
are turned on with the script. A ceremony ends when the main frame starts a
navigation (WKWebView: provisional; WebView2: `NavigationStarting` not
cancelled), commits another document, loses its content process, or the view
closes.

The `REQUEST` event (`LAUFEY_WEBAUTHN_PROVIDER_REQUEST`):

```json
{
  "id": 7,
  "kind": "get",
  "origin": "https://accounts.example.com",
  "topOrigin": "https://accounts.example.com",
  "sameOriginWithAncestors": true,
  "rpId": "example.com",
  "clientDataJSON": "eyJ0eXBlIjoid2ViYXV0aG4uZ2V0Iiwi...",
  "clientDataHash": "q5S6...",
  "mediation": "optional",
  "timeout": 120000,
  "windowId": 1,
  "webviewId": 0,
  "options": {
    "challenge": "AAEC",
    "timeout": 120000,
    "rpId": "example.com",
    "allowCredentials": [
      { "type": "public-key", "id": "AQID", "transports": ["usb"] }
    ],
    "userVerification": "preferred",
    "extensions": { "credProps": true },
    "hints": ["security-key"]
  }
}
```

`kind` is `"create"` or `"get"`; `mediation` `"optional"` (also when the page
gave none), `"conditional"`, `"required"` or `"silent"`; `timeout` the clamped
time in ms (`0` for a conditional request, which waits for the provider, an
abort or a navigation); `webviewId` `0` for a window's own page. For `create`,
`options` is `PublicKeyCredentialCreationOptionsJSON` with the defaults filled
in: `rp` (`id` decided by the back end), `user`, `challenge`, `pubKeyCredParams`
(ES256 and RS256 when the page gave none), `timeout`, `excludeCredentials`,
`authenticatorSelection` (`authenticatorAttachment` when given, `residentKey`,
`requireResidentKey`, `userVerification`) and `attestation`. `extensions` and
`hints` are passed as the page gave them (binary values base64url): they are the
page's, so the provider treats them as untrusted input.

The answer for a `get`:

```json
{
  "type": "credential",
  "credential": {
    "id": "AQID",
    "rawId": "AQID",
    "type": "public-key",
    "authenticatorAttachment": "platform",
    "response": {
      "authenticatorData": "SZYN5YgOjGh0NBcPZHZgW4_krrmihjLHmVzzuoMdl2MFAAAAAQ",
      "signature": "MEUCIQ...",
      "userHandle": "dXNlcg"
    },
    "clientExtensionResults": {}
  }
}
```

### Being the authenticator: user verification and keys

A provider that answers with its own credentials needs two things from the OS:
to verify the user (the `UV` flag it sets in `authenticatorData`) and a key the
private half of which never leaves the machine. API 64 adds both, on the WebView
backend on macOS, Windows and Linux (the entry points are `NULL` on CEF, Winit
and iOS; Rust: `laufey::authenticator_capabilities`, `verify_user`,
`key_create`, `key_sign`, `key_get`, `key_delete`, `key_list`).

`authenticator_capabilities(reason)` says what exists, as
`LAUFEY_AUTHENTICATOR_CAP_*` bits, and why something is missing. It asks the OS,
so it may block for a few seconds: call it off the UI thread, once at start-up,
and set `LAUFEY_WEBAUTHN_PROVIDER_PLATFORM` from it.

| Bit                            | macOS                                                                    | Windows                                       | Linux                                           |
| ------------------------------ | ------------------------------------------------------------------------ | --------------------------------------------- | ----------------------------------------------- |
| `USER_VERIFICATION`            | LocalAuthentication can evaluate device-owner authentication             | Windows Hello is available and set up         | polkit's authority is on (or starts on) the bus |
| `KEYS`                         | always                                                                   | always                                        | `liblaufey_webauthn.so` has the P-256 calls     |
| `KEYS_SECURE_ENCLAVE`          | a Secure Enclave, and the app signed with a keychain access group        | never                                         | never                                           |
| `KEYS_TPM`                     | never                                                                    | the Platform Crypto Provider opens with P-256 | never                                           |
| `KEYS_BOUND_USER_VERIFICATION` | the app signed with a keychain access group (the OS enforces it per key) | never (laufey verifies before each signature) | never (laufey verifies before each signature)   |

#### User verification

`verify_user(window_id, reason, polkit_action, timeout_ms, callback, user_data)`
asks the OS to verify the user; `callback(user_data, result, reason)` runs
exactly once, on any thread, with `LAUFEY_USER_VERIFICATION_VERIFIED`,
`_CANCELLED` (dismissed, or `timeout_ms` passed: 0 is 120 s, at most 600 s),
`_UNAVAILABLE` (nothing here can verify, with why) or `_FAILED` (not verified,
or bad arguments).

- **macOS**: `LAContext` with `LAPolicyDeviceOwnerAuthentication`: Touch ID, a
  paired Apple Watch or the account password, `reason` in the system's panel.
  The panel belongs to no window (LocalAuthentication takes none); the timeout
  invalidates the context, which dismisses it.
- **Windows**: Windows Hello's `UserConsentVerifier`, through
  `IUserConsentVerifierInterop::RequestVerificationForWindowAsync`, owned by
  `window_id`'s window (0: the app's foreground window, else its first visible
  one). Its availability is checked first, so a machine without Hello answers
  `UNAVAILABLE` ("Windows Hello isn't set up for this user ...") instead of an
  error. The timeout cancels the operation.
- **Linux**: polkit's `CheckAuthorization` on the system bus for
  `polkit_action`, an action the app installs, with `AllowUserInteraction` and
  the app's own process as the subject, so the session's authentication agent
  asks for the user's password (or fingerprint, where PAM has one). Without
  `polkit_action` the answer is `UNAVAILABLE`. polkit refuses message details
  from an ordinary caller, so `reason` goes in the details as `laufey.reason`,
  which the action's message shows with `$(laufey.reason)`. A dismissed dialog
  is `CANCELLED`; no agent in the session, no polkit, no system bus or an action
  that isn't installed are `UNAVAILABLE`, with why. The timeout calls
  `CancelCheckAuthorization`, which closes the dialog. An action for this
  (`/usr/share/polkit-1/actions/com.example.app.verify.policy`):

```xml
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE policyconfig PUBLIC "-//freedesktop//DTD PolicyKit Policy Configuration 1.0//EN"
  "http://www.freedesktop.org/standards/PolicyKit/1/policyconfig.dtd">
<policyconfig>
  <action id="com.example.app.verify">
    <description>Verify it's you</description>
    <message>$(laufey.reason)</message>
    <defaults>
      <allow_any>no</allow_any>
      <allow_inactive>no</allow_inactive>
      <allow_active>auth_self</allow_active>
    </defaults>
  </action>
</policyconfig>
```

`auth_self` (not `auth_self_keep`) asks every time, which is what user
verification means.

#### Keys

ECDSA P-256 keys the OS holds, named by a `tag` the app picks (1 to 128 of
`A-Z a-z 0-9 . _ -`; the app id keeps apps apart). Each call blocks and must not
be made on the UI thread; strings out are freed with `string_free`. Statuses:
`LAUFEY_KEY_OK`, `_NOT_FOUND`, `_UNAVAILABLE` (the OS facility can't answer,
with why), `_FAILED`, `_CANCELLED` (the user didn't verify) and `_EXISTS`.

- `key_create(tag, flags, key_json, reason)`:
  `LAUFEY_KEY_REQUIRE_USER_VERIFICATION` (every signature needs the user
  verified) and `LAUFEY_KEY_HARDWARE_ONLY` (`UNAVAILABLE` rather than a software
  key). A tag that is taken is `EXISTS`; a key is never replaced.
- `key_sign(window_id, tag, data_b64url, format, prompt, polkit_action,
  timeout_ms, signature_b64url, reason)`:
  ECDSA over SHA-256 of the data (1 to `LAUFEY_KEY_MAX_SIGN_BYTES` bytes,
  base64url), as `LAUFEY_KEY_SIGNATURE_DER` (an X9.62 `Ecdsa-Sig-Value`: what a
  WebAuthn ES256 `signature` is) or `_RAW` (`r || s`, 64 bytes: JOSE,
  WebCrypto). For a WebAuthn assertion the data is
  `authenticatorData || clientDataHash`, the hash being the event's
  `clientDataHash`. A key that needs user verification asks for it first, with
  `prompt`, owned by `window_id`, within `timeout_ms`.
- `key_get(tag, key_json, reason)`, `key_delete(tag, reason)` (for good;
  `NOT_FOUND` without one) and `key_list(tag_prefix, keys_json, reason)` (a JSON
  array, sorted by tag).

A key's document:

```json
{
  "tag": "example.com.1",
  "protection": "secure-enclave",
  "userVerification": "os",
  "algorithm": -7,
  "publicKey": "BGd2...",
  "cosePublicKey": "pQECAyYgASFYIG..."
}
```

`protection` is `"secure-enclave"`, `"tpm"` or `"software"`: a Secure Enclave or
TPM key never leaves the hardware, while a software key is kept from other apps
but not from the app that made it (`LAUFEY_KEY_HARDWARE_ONLY` asks for
hardware); `userVerification` `"none"`, `"os"` (the OS refuses the key until the
user is verified) or `"app"` (laufey calls `verify_user` before each signature);
`publicKey` the SEC1 uncompressed point (65 bytes) and `cosePublicKey` the same
key as a COSE_Key (`{1: 2, 3: -7, -1: 1, -2: x, -3: y}`, CTAP2's canonical
order), which goes in the attested credential data of a registration's
`authenticatorData`.

| OS      | Where keys live                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       | `REQUIRE_USER_VERIFICATION`                                                                                                                                                                                                                          |
| ------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| macOS   | An app signed with a keychain access group: the Secure Enclave (`kSecAttrTokenIDSecureEnclave`), or a software key in the data-protection keychain on a Mac without one, `kSecAttrAccessibleWhenUnlockedThisDeviceOnly`. Any other build (unsigned, ad-hoc, no access group) can't use the data-protection keychain, so has no Secure Enclave keys (`HARDWARE_ONLY` is `UNAVAILABLE`, naming the entitlement): software keys in the login keychain, kept from other apps but not from the app itself. | Data-protection keychain: `kSecAccessControlUserPresence` on the key (`"os"`); the signature's `LAContext` carries `prompt` and the timeout. Login keychain: `"app"`.                                                                                |
| Windows | NCrypt, per user: the Microsoft Platform Crypto Provider (the TPM) when it takes P-256, else the Microsoft Software Key Storage Provider (the key file under the user's DPAPI key, export policy 0).                                                                                                                                                                                                                                                                                                  | `"app"`: Windows Hello before each signature. NCrypt's `NCRYPT_UI_POLICY` is not Windows Hello (a password dialog of its own, or the TPM's usage PIN), and Windows Hello's own key provider ties keys to the Hello container rather than to the app. |
| Linux   | Software keys: the P-256 scalar sealed in the Secret Service through the [secure store](secure-store.md) (service `laufey.platform-keys`, the app's own items, never a plaintext fallback), the arithmetic in `liblaufey_webauthn.so` (RustCrypto's `p256`, RFC 6979 signatures). The scalar is in the app's memory only while a call uses it. `HARDWARE_ONLY` is `UNAVAILABLE`.                                                                                                                      | `"app"`: polkit before each signature, for the signature's `polkit_action`.                                                                                                                                                                          |

On Windows and Linux (as with the secure store) a program running as the same
user can use the app's keys; on macOS another program gets the Keychain's
prompt, except where code runs inside the app. `"app"` user verification is
laufey's promise, not the hardware's: code in the app's process can sign without
it. A rebuilt unsigned or ad-hoc macOS app is another app to the login
keychain's access list, so macOS asks before it uses an older build's key.

## Events

Every event carries a JSON object; `CLOSED` is the last one and fires exactly
once, after `webview_close` or when the window closes. See the event kinds in
`laufey.h` (`DOWNLOAD` and `PERMISSION_REQUEST` are described above). `CONSOLE`
events are capped at 200 per second per view; on WKWebView and WebKitGTK they
come from a page-world script (WebKit reports no console messages to the
embedder), which the page could also post to. On WebKitGTK that script also
tells a refused popup's `NEW_WINDOW` disposition (`"popup"` when `window.open()`
was given a size or position), since WebKitGTK reports window features only to a
view it would create.

## Evaluate and capture

`webview_evaluate` runs a classic script in an isolated world of the main frame
named `laufey-webview`: it shares the DOM, not the page's globals (a page
variable, a page function or a prototype the page patched is not seen). Its
completion value comes back as JSON, a promise awaited. No page
Content-Security-Policy refuses it:

- **CEF and WebView2** use DevTools (`Page.createIsolatedWorld`,
  `Runtime.evaluate` with `allowUnsafeEvalBlockedByCSP`;
  `CallDevToolsProtocolMethod` on WebView2).
- **WKWebView and WebKitGTK** run a wrapper through `callAsyncJavaScript` in a
  `WKContentWorld` / `webkit_web_view_call_async_javascript_function` in a
  script world (WebKitGTK 2.40+; older versions report no
  `LAUFEY_WEBVIEW_CAP_EVALUATE`), which evaluates the script with an indirect
  `eval`. WebKit applies the page's CSP to `eval` in every world, so the wrapper
  first tries `eval('0')`: when the CSP refuses it, nothing of the script has
  run, and the script runs again through the engine's own evaluate
  (`evaluateJavaScript:inFrame:inContentWorld:`, macOS 11+;
  `webkit_web_view_evaluate_javascript`), in the same world, which no page CSP
  restricts. That path returns the completion value as it is: a promise is not
  awaited (`NOT_SERIALIZABLE`), so under such a CSP end the script with a plain
  value. A page with a CSP `report-uri` gets one report for the refused
  `eval('0')` per call.

`webview_capture` encodes what the view shows as PNG or JPEG, in device pixels
(CEF and WebView2: `Page.captureScreenshot`; WKWebView:
`takeSnapshotWithConfiguration`; WebKitGTK: `webkit_web_view_get_snapshot` of
the visible region).

## Stacking

A web view is native and draws above the window's page; among the views of one
window, a higher z order is above a lower one (`webview_set_z_order`;
`LAUFEY_WEBVIEW_COMMAND_RAISE` / `LOWER` put a view above / below all the
others; equal ones keep their creation order). A new view starts on top.
`webview_state` reports `zOrder`. Engines without `LAUFEY_WEBVIEW_CAP_Z_ORDER`
keep the creation order and refuse the calls: CEF on Windows and Linux, whose
Views overlays are Aura windows CEF can't reorder (on macOS they are child
`NSWindow`s, reordered with `addChildWindow:ordered:`). WKWebView reorders the
subviews of the page view, WebView2 the host windows (`SetWindowPos`), WebKitGTK
the `GtkOverlay` children (`gtk_overlay_reorder_overlay`).

HTML can't draw over a web view. A page that shows a menu, dialog or another
element over one captures it (`webview_capture` with `scale` 1 and JPEG is the
cheapest), shows the image in its place, and hides the view
(`webview_set_visible(false)`) until the element is gone. On WKWebView the
capture takes what is on screen without waiting for a new frame
(`afterScreenUpdates = NO`) and encodes through ImageIO; CEF and WebView2 clip
`Page.captureScreenshot` to the visual viewport at the requested scale;
WebKitGTK resamples the snapshot with cairo.

## Clearing browsing data

`webview_clear_data` (API >= 65, `LAUFEY_WEBVIEW_CAP_CLEAR_DATA`; Rust
`laufey::webview_clear_data`) clears a partition's browsing data, as a browser's
"Clear browsing data" does: the `LAUFEY_WEBVIEW_CLEAR_*` kinds (cookies, cache,
storage, service workers, history, passwords, or `ALL`) of one partition (`NULL`
or `""` is the default, `"webview:default"`), whether or not a view of it is
open. `since_ms` > 0 clears only what was stored or changed from then on
(milliseconds since the UNIX epoch); 0 clears everything.

```rust
laufey::webview_clear_data(
  Some("github"),
  laufey::ClearDataKinds::COOKIES | laufey::ClearDataKinds::STORAGE,
  None, // everything, not just the last hour
  |result| match result {
    Ok(o) if o.unsupported.is_empty() => {} // all cleared
    Ok(o) => eprintln!("not cleared: {:?} ({:?})", o.unsupported, o.reason),
    Err(f) => eprintln!("{}: {}", f.code, f.message),
  },
);
```

The call returns `LAUFEY_WEBVIEW_OK` once the clear has started, and `done`
fires exactly once on any thread (maybe before the call returns); `INVALID` (a
bad partition name, no kinds or unknown bits, a negative `since_ms`) and
`UNSUPPORTED` (no web views here) return at once and never call `done`. `done`
answers:

- `LAUFEY_WEBVIEW_OK`: every requested kind was cleared.
- `LAUFEY_WEBVIEW_UNSUPPORTED`: the kinds in `unsupported_kinds` could not be
  cleared here, for this partition now or for this `since_ms`, and were left as
  they are; the other requested kinds were cleared. `reason` names each with
  why. A kind the engine keeps but can't clear is never reported as cleared; a
  kind the engine never stores (WebKit's passwords) has nothing to clear and
  counts as cleared.
- `LAUFEY_WEBVIEW_FAILED`: the engine failed (some kinds may have been cleared).

The partition's open views keep their pages, their back / forward lists and what
the page holds in memory: reload them to see the cleared state. A partition with
no open view is cleared where its data is. An ephemeral one never opened since
launch holds nothing; once opened, WKWebView, WebKitGTK and CEF keep its store
until the app quits (and clear it there), while WebView2 drops an InPrivate
profile's data with its last view. A persistent one not opened since launch is
cleared on disk, opened only when it has data there (WebView2 opens it
regardless).

| Kind              | WKWebView (`WKWebsiteDataStore`)                                                                               | WebKitGTK (`WebKitWebsiteDataManager`)                                              | WebView2 (`ICoreWebView2Profile2::ClearBrowsingData`)                 | CEF                                                                                         |
| ----------------- | -------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------- | --------------------------------------------------------------------- | ------------------------------------------------------------------------------------------- |
| `COOKIES`         | `Cookies`                                                                                                      | `COOKIES`                                                                           | `COOKIES`                                                             | open: `CefCookieManager::DeleteCookies`; unopened: `Network/Cookies`                        |
| `CACHE`           | `DiskCache`, `MemoryCache`                                                                                     | `MEMORY_CACHE`, `DISK_CACHE`                                                        | `DISK_CACHE`                                                          | open: `CefRequestContext::ClearHttpCache`; unopened: `Cache`, `Code Cache`, `GPUCache`, ... |
| `STORAGE`         | every other type of `allWebsiteDataTypes` (localStorage, sessionStorage, IndexedDB, Web SQL, file system, ...) | `LOCAL_STORAGE`, `SESSION_STORAGE`, `INDEXEDDB_DATABASES`, `DEVICE_ID_HASH_SALT`    | `LOCAL_STORAGE`, `INDEXED_DB`, `FILE_SYSTEMS`, `WEB_SQL`              | open: **unsupported**; unopened: `Local Storage`, `IndexedDB`, `WebStorage`, ...            |
| `SERVICE_WORKERS` | `ServiceWorkerRegistrations`, `FetchCache` (Cache Storage)                                                     | `SERVICE_WORKER_REGISTRATIONS`, `DOM_CACHE` (WebKitGTK 2.34+, else **unsupported**) | `SERVICE_WORKERS`, `CACHE_STORAGE`                                    | open: **unsupported**; unopened: `Service Worker`                                           |
| `HISTORY`         | **unsupported** (visited links live outside the data store)                                                    | **unsupported** (visited links live outside the data manager)                       | `BROWSING_HISTORY`, `DOWNLOAD_HISTORY`                                | open: **unsupported**; unopened: `History`, `Visited Links`, `Top Sites`, ...               |
| `PASSWORDS`       | nothing stored                                                                                                 | nothing stored                                                                      | `PASSWORD_AUTOSAVE`, `GENERAL_AUTOFILL`                               | open: **unsupported**; unopened: `Login Data`, `Web Data`, ...                              |
| `since_ms`        | `removeDataOfTypes:modifiedSince:`                                                                             | the span of `webkit_website_data_manager_clear`                                     | `ClearBrowsingDataInTimeRange`                                        | **unsupported**: every requested kind (CEF clears only in full)                             |
| no open view      | the partition's store if made since launch; else a macOS 14+ persistent store only if it is on disk            | the partition's context if made since launch; else only if its directory exists     | a windowless controller (`HWND_MESSAGE`) opens the persistent profile | the profile's entries are moved out and deleted (below)                                     |

- **WKWebView**: storage is every type the data store knows but the cookie,
  cache and service worker ones, so a type a newer WebKit adds is cleared too.
  `fetchAllDataStoreIdentifiers:` tells whether a persistent partition not
  opened since launch is on disk.
- **WebView2**: a runtime from before the `SERVICE_WORKERS` kind refuses it; the
  clear is made again without it (Cache Storage is still cleared) and
  `SERVICE_WORKERS` comes back unsupported. A persistent partition with no open
  view is opened by a controller with no window, from any window's environment
  (`FAILED` before a window's web view is ready); opening it creates its profile
  folder if it had none.
- **CEF**: a partition opened since launch (a `CefRequestContext` exists, with
  or without views) can only have its cookies and HTTP cache cleared; CEF has no
  API that clears a live profile's site storage, service workers, history or
  autofill. A partition not opened since launch has no browser using its profile
  (`<profile>/WebViews/<name>`): the entries of each kind are renamed into
  `<profile>/WebViews/.laufey-trash-*` at once (so a view opened right after
  starts without them) and deleted on a file thread. To clear storage on CEF,
  clear before a view of the partition opens (for example at launch).

## Content blocking

`webview_content_rules_*` (API >= 66, `LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING`)
block requests, hide elements and upgrade URLs in views' pages with rule lists
in Safari's content-blocker JSON format
([Creating a content blocker](https://developer.apple.com/documentation/safariservices/creating-a-content-blocker)).
An app installs a list under an identifier, then says which lists apply to a
view or to every view of a partition.

```rust
let rules = r#"[
  {"trigger": {"url-filter": "ads\\.example\\.com", "load-type": ["third-party"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": ".*", "if-domain": ["*news.example"]},
   "action": {"type": "css-display-none", "selector": ".banner, #promo"}}
]"#;
laufey::webview_content_rules_add("ads", rules, |result| match result {
  Ok(unenforced) if unenforced.is_empty() => {}
  Ok(unenforced) => eprintln!("not enforced here: {unenforced:?}"),
  Err(e) => eprintln!("{} (rule {:?}): {}", e.code, e.rule_index, e.message),
});
// Every view of the partition, now and later...
laufey::webview_content_rules_set_partition(Some("browser"), &["ads"])?;
// ...or one view (None: back to its partition's lists).
view.set_content_rules(Some(&["ads", "trackers"][..]))?;
// Sites the user trusts: none of the view's lists act on their pages.
view.allow_content_rules_sites(&["example.com"])?;
let blocked = view.content_blocked_count(); // None on WebKit
```

- `webview_content_rules_add(identifier, json, done, user_data)` compiles a list
  and installs it as `identifier` (1..64 characters of `[A-Za-z0-9._:-]`, the
  first alphanumeric), replacing the list of that name (the views and partitions
  using it switch to the new one). `done` fires exactly once, on any thread:
  `OK` with `unenforced_actions` (the actions the list uses that this engine
  does not enforce: those rules are kept but have no effect), `INVALID` with
  `rule_index` (the rule at fault, or -1 when the fault is the whole list or
  WebKit's compiler gave no index) and a message, `LIMIT` (64 lists installed
  already) or `FAILED`. Lists live until removed or the process ends: install
  them at each launch.
- `webview_content_rules_remove(identifier, done, user_data)` takes a list off
  every view and partition and drops it.
- `webview_content_rules_set(webview_id, identifiers, count)`: the lists a view
  applies, in order (`count` 0: none), instead of its partition's; `identifiers`
  `NULL` with `count` 0 makes it follow its partition again.
  `webview_content_rules_set_partition(partition, identifiers, count)`: the
  lists every view of the partition applies unless it has its own, including
  views created later. A popup view (`"allowPopups": "window"`) starts with its
  opener's own lists and allowed sites. At most 16 lists apply to a view or
  partition.
- `webview_content_rules_allow_sites(webview_id, hosts, count)`: on a page whose
  top-level document's host is one of `hosts` or a subdomain of one, none of the
  view's lists act (no block, block-cookies, css-display-none or make-https);
  `count` 0 clears it. Hosts are ASCII domains (punycode for an IDN), at
  most 1024.
- `webview_content_rules_blocked_count(webview_id)`: the requests the view's
  lists blocked since its last top-level navigation started (the blocked
  navigation itself included), or -1 where
  `LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT` is not reported.
- `webview_content_rule_actions()`: the `LAUFEY_CONTENT_RULE_*` actions this
  engine enforces (`BLOCK`, `BLOCK_COOKIES`, `CSS_DISPLAY_NONE`,
  `IGNORE_PREVIOUS_RULES`, `MAKE_HTTPS`).

A change of lists or allowed sites reaches the view's next requests and
documents; a page already loaded keeps its style sheet and the outcome of
requests it made until it reloads.

### The format laufey accepts

Every engine parses a list with laufey's own parser first, so a list is accepted
or refused the same way everywhere, with the index of the rule at fault:

- The JSON is an array of at most 150,000 rules in at most 32 MiB. Each rule is
  `{"trigger": {...}, "action": {...}}` and nothing else.
- `trigger`: `url-filter` (required), `url-filter-is-case-sensitive` (default
  false: ASCII letters match in either case), at most one of `if-domain` /
  `unless-domain` (the top-level document's host: lower-case ASCII, a leading
  `*` takes subdomains too) and `if-top-url` / `unless-top-url` (url-filter
  patterns matched against the top-level document's URL), `resource-type`
  (`document`, `image`, `style-sheet`, `script`, `font`, `raw`, `svg-document`,
  `media`, `popup`, `ping`, `fetch`, `websocket`, `other`) and `load-type`
  (`first-party`, `third-party`). `load-context`, `if-frame-url`,
  `unless-frame-url`, `request-method` and unknown fields are refused, never
  ignored: laufey's matcher can't honour them, and a condition dropped silently
  would block more than the list says.
- `action.type`: `block`, `block-cookies`, `css-display-none` (with a
  `selector`: no `{`, `}`, comment or control character, at most 8 KiB),
  `ignore-previous-rules` or `make-https`. `notify`, `redirect`,
  `modify-headers` and unknown types are refused.
- `url-filter` is Safari's regular expression subset, at most 4 KiB of printable
  ASCII: literal characters, `\` before a non-alphanumeric character, `.`,
  character sets (`[a-z]`, `[^/]`), groups `(...)` (and `(?:...)`), the
  quantifiers `*`, `+` and `?`, `^` only first and `$` only last. No `|`, no
  `{n,m}`, no `\d` / `\w` / `\s` / `\b`, no lookarounds or backreferences.

The rules of a list apply in order: a matching `ignore-previous-rules` drops the
actions of the rules before it in that list (never another list's).
`css-display-none` rules are matched against the document's URL and ignore
`resource-type`.

### Engines

| Engine    | How                                                                                                                                                         | Actions enforced                                                                                              | Blocked count |
| --------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------- | ------------- |
| WKWebView | native: `WKContentRuleListStore` compiles the JSON, each view's `WKUserContentController` holds the lists                                                   | all                                                                                                           | no (-1)       |
| WebKitGTK | native (2.24+): `WebKitUserContentFilterStore` compiles the JSON, each view's `WebKitUserContentManager` holds the filters                                  | all                                                                                                           | no (-1)       |
| WebView2  | laufey's matcher on `WebResourceRequested` (every context and source); the main frame's document in `NavigationStarting`                                    | `block`, `make-https`, `css-display-none` (main frame only), `ignore-previous-rules`; **not** `block-cookies` | yes           |
| CEF       | laufey's matcher in a `CefResourceRequestHandler` per request (`OnBeforeResourceLoad`, `CefCookieAccessFilter`); style sheets at each frame's `OnLoadStart` | all                                                                                                           | yes           |

- **WKWebView** and **WebKitGTK** enforce lists exactly as Safari does, in
  WebKit's own process. The compiled lists are kept under the app data directory
  (`ContentRuleLists` / `ContentFilters`; WKWebView's default store or a
  temporary directory without one) and replaced or removed with their lists.
  Allowed sites: laufey appends an `ignore-previous-rules` rule with `if-domain`
  `*<site>` to each list and compiles that variant once per set of sites, off
  the caller's thread; until it is compiled the view keeps its lists as they
  were. WebKit reports nothing per blocked request, so there is no count.
- **WebView2** has no content blocker. A blocked request is answered with a 403
  of laufey's own; a blocked main-frame navigation is cancelled with LOAD
  `"failed"` / `"blocked"`; `make-https` rewrites a request's URI (the main
  frame's navigation starts again over https). css-display-none is a style sheet
  `ExecuteScript` adds to the main frame's document when its content starts
  loading, not to frames. `block-cookies` is not enforced: WebView2 adds cookies
  after `WebResourceRequested`, and shows `Set-Cookie` read-only.
- **CEF** has no content blocker either. A blocked request is cancelled
  (`RV_CANCEL`), `make-https` redirects inside the network stack
  (`CefRequest::SetURL`), `block-cookies` neither sends nor saves cookies, and
  every frame's document gets its style sheet at `OnLoadStart`. WebSockets never
  reach the resource handler, so rules for them do not apply.

Limits of laufey's matcher (WebView2, CEF): first- and third-party are decided
by registrable domain without the Public Suffix List (the last two labels of the
host, or three after a two-letter country code with a short second-level label
such as `co.uk`); a URL longer than 64 KiB is matched on its first 64 KiB (and
`$` never matches it); the injected style sheet lives in the page's own world,
so the page can remove it (WebKit's is a user style sheet). Matching is linear
in the URL's length (a Thompson NFA, no backtracking), and rules are prefiltered
by a literal each must contain.

## Autofill hook

An app can be its pages' password manager: `set_autofill_handler` (API 67; Rust:
`laufey::set_autofill_handler`) makes it receive what a page's login forms do,
and `autofill_respond(id, json)` answers. laufey draws the key icon and the
account chooser itself and fills the fields; the app only decides. It works in
child web views and in windows' own pages, in every partition, ephemeral ones
included (each event names its partition, so the app decides what to offer or
save there).

`autofill_capabilities()` says where it fires (`LAUFEY_AUTOFILL_CAP_*`; 0: it
never does). It is a function of its own rather than a `LAUFEY_WEBVIEW_CAP_*`
bit.

| Engine                | `autofill_capabilities`                                       | Frames                                                                                                                                                         |
| --------------------- | ------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| WKWebView (macOS 11+) | `ISOLATED_WORLD`, `SAME_ORIGIN_FRAMES`, `CROSS_ORIGIN_FRAMES` | Every frame. `origin` is the message's `WKFrameInfo.securityOrigin`; a cross-origin frame is reported with its own origin and `sameOriginWithAncestors` false. |
| WebKitGTK (2.40+)     | `ISOLATED_WORLD`, `SAME_ORIGIN_FRAMES`                        | The top frame and iframes same-origin with every ancestor. WebKitGTK's script messages name no frame, so cross-origin frames are skipped.                      |
| WebView2              | 0 for now                                                     | The entry points exist; the handler never fires. A main-world hook (`MAIN_WORLD`) is a later change.                                                           |
| CEF                   | 0 for now                                                     | As WebView2.                                                                                                                                                   |
| Winit, iOS            | NULL entry points                                             |                                                                                                                                                                |

### Trust rules

1. **The page can't speak for the hook.** The hook's script and its message
   handler live in a script world of laufey's own (a `WKContentWorld`, a
   WebKitGTK script world), injected into every frame at document start. Page
   script runs in the page's world, where the handler doesn't exist and the
   script's globals (its ids, offers and pending replies) can't be reached; DOM
   methods the script calls on page nodes are its own world's, captured before
   any page script runs.
2. **The frame is the engine's.** `frame.origin`, `frame.topOrigin` and
   `frame.sameOriginWithAncestors` come from the backend: WKWebView's
   `WKScriptMessage.frameInfo` (the script's own `self.origin` must say the
   same; an opaque document is refused), with `topOrigin` the origin of the
   document the main frame last committed; on WebKitGTK the origin the top frame
   committed (`WEBKIT_LOAD_COMMITTED`), which the script's `self.origin` must
   equal. Nothing in an event is taken from page script; the form descriptions
   are the hook's own reading of the DOM, checked and rebuilt by the backend
   (sizes, ids, known members only).
3. **Values travel only at submit.** No event but `submit` carries a field
   value, and no answer but a `fill` carries one to the page. A `fill` answers
   only a `key-icon` or `pick` whose `userActivation` is true; anything else is
   refused (`LAUFEY_WEBVIEW_NOT_ALLOWED`). An `offer` with `values`, or an
   account with any member but `id`, `label` and `site`, is refused too.
4. **`userActivation` is the user's.** It is true only for a trusted event
   (`event.isTrusted` in the hook's world, which page script can't forge) while
   the document has transient activation (`navigator.userActivation.isActive`
   where the engine has it). For `submit` it means a trusted submit event, or
   the SPA click below, within a second of trusted input.
5. **A fill goes back to the document that asked.** The answer travels in the
   reply to that document's own message, which the engine drops once the
   document is gone; the script then fills only fields of the event's form that
   are still in the document, with its world's native value setter, and fires
   `input` and `change` (bubbling), as typing would.
6. **One answer, none needed.** Each event takes at most one answer; an
   unanswered one needs none (no timeout, nothing reaches the page). A refused
   answer leaves the event waiting. A view's events are dropped when its main
   frame commits another document, its content process ends or it closes, and
   past 32 waiting events per view the oldest goes; then, and after
   `set_autofill_handler(NULL)`, answers are `LAUFEY_WEBVIEW_INVALID`.
7. **Threads.** Events arrive on the UI thread, and the handler returns
   promptly; `autofill_respond` works from any thread, even from inside the
   handler.

What never reaches the app: a field value outside `submit`, the page's URL (only
origins), anything from a cross-origin frame on WebKitGTK. What never reaches
page script: the offer (account ids, labels, `site`, `generate`) and the reply
to each message, which stay in the hook's world; the chooser, in a closed shadow
root, shows only the `label`s (and "Suggest a strong password"); a password
reaches the page only as the value a `fill` the user clicked for writes into the
field. With `LAUFEY_TRACE_AUTOFILL=1` the backend logs refusals to stderr, never
a value, an account or a URL.

### Events

Every event is a JSON object:

```json
{
  "id": 12,
  "kind": "form-found",
  "webviewId": 3,
  "windowId": 1,
  "partition": "ephemeral:login",
  "frame": {
    "origin": "https://accounts.example.com",
    "topOrigin": "https://accounts.example.com",
    "sameOriginWithAncestors": true
  },
  "forms": [
    {
      "formId": "m1",
      "fields": [
        { "id": "i2", "type": "email", "autocomplete": "username" },
        {
          "id": "i3",
          "type": "password",
          "autocomplete": "current-password",
          "minLength": 8
        }
      ]
    }
  ]
}
```

`webviewId` is `0` and `partition` `null` for a window's own page. `formId` and
field ids are the hook's, opaque, stable for the element's life. The kinds:

- `form-found`: a group with a password field, or a lone username field
  (`autocomplete` username / email, or `type=email`, with a button near it),
  appeared or changed: a `<form>`, or the document for inputs outside one (one
  group per document). New and SPA-inserted forms are found through a
  `MutationObserver`, debounced 250 ms. `fields` lists the group's fillable
  inputs (only the username fields for a lone one): `id`, `type`, the raw
  `autocomplete` attribute, and `minLength`, `maxLength`, `pattern` when set.
  Inputs inside the page's own shadow roots are not seen.
- `focus`: a reported field got focus (`formId`, `fieldId`).
- `key-icon`: the user clicked a field's key icon (`formId`, `fieldId`,
  `userActivation`).
- `pick`: the user picked a chooser entry (`formId`, `accountId`: an offered
  account's `id`, or `"generate"`; `userActivation`).
- `submit`: the form's submit event, or a trusted click on its submit button (a
  button of the document for a formless group) followed within 2 s by the group
  leaving the document or the page navigating; `formId`, `values`
  (`{ fieldId: value }` of the group's non-empty fields, read at the submit, or
  at the click for the second form) and `userActivation`. It takes no answer.

### Answers

```json
{
  "kind": "offer",
  "fields": ["i2", "i3"],
  "accounts": [
    { "id": "a1", "label": "me@example.com", "site": "example.com" }
  ],
  "generate": true
}
```

- To `form-found` / `focus`: `offer` draws a key icon at the end of each listed
  field (in a closed shadow root the hook owns); clicking it sends `key-icon`
  and opens a chooser of the accounts' `label`s (plus "Suggest a strong
  password" when `generate`), whose entries send `pick`. `accounts` at most 64,
  `id` and `label` non-empty (an `id` of `"generate"` is refused), `site`
  optional.
- To `key-icon` / `pick` with `userActivation` true:
  `{"kind": "fill",
  "values": {"i2": "me@example.com", "i3": "..."}}` (at most
  64 fields, values of at most 4096 bytes).
- To any of the four: `{"kind": "none"}` clears the event's forms' offers.

`autofill_respond` returns `LAUFEY_WEBVIEW_OK`, `LAUFEY_WEBVIEW_INVALID` (no
such event waiting, a malformed answer) or `LAUFEY_WEBVIEW_NOT_ALLOWED` (an
answer the event can't take; the event still waits). Rust:
`laufey::autofill_respond` → `Ok(())` or an `AutofillRespondError` (`Invalid`,
`Refused`, `Unsupported`).

## FedCM (the browser role)

A page's `navigator.credentials.get({ identity: { providers: [...] } })` (FedCM)
in a view is carried out by laufey, not by the engine: WKWebView and WebKitGTK
have no FedCM, and WebView2 doesn't expose Chromium's to an embedder. laufey
makes every request to the identity provider (IdP) itself, under FedCM's privacy
rules, and the app, as the browser, only shows the account chooser:
`set_fedcm_handler(handler, user_data)` (API 68; Rust
`laufey::set_fedcm_handler`) receives each request and `fedcm_respond(id, json)`
answers it. The app as an IdP is out of scope.

**Where it runs.** `fedcm_capabilities()` (Rust `laufey::fedcm_capabilities`)
answers `LAUFEY_FEDCM_UNSUPPORTED`, `_ISOLATED` (a page-world shim forwarding to
laufey's isolated world: WKWebView, WebKitGTK) or `_MAIN_WORLD` (the same shim
in the page's world: WebView2). There is no `LAUFEY_WEBVIEW_CAP_*` bit.

| Backend                     | `fedcm_capabilities`                            |
| --------------------------- | ----------------------------------------------- |
| WebView, macOS (WKWebView)  | `ISOLATED` on macOS 11+                         |
| WebView, Linux (WebKitGTK)  | `ISOLATED` on WebKitGTK 2.40+                   |
| WebView, Windows (WebView2) | `UNSUPPORTED` (the main-world shim comes later) |
| CEF, Winit                  | `UNSUPPORTED` (the entry points are NULL)       |

On WKWebView and WebKitGTK the page gets `IdentityCredential` and
`IdentityCredentialError`, and `navigator.credentials.get` with `identity`
becomes laufey's request; every other `get` goes to the one that was there
before, untouched: the engine's own on WKWebView, or the WebAuthn bridge's when
it is installed (the two shims hand `identity` requests over at document start,
whichever runs first). The shim runs in the top frame only (a sub-frame's
`get({ identity })` is the engine's, which has no FedCM). It talks to glue in
laufey's own script world, which adds what the page must not be able to say: its
origin and `navigator.userActivation.isActive`, both read in that world. The
RP's origin is still the engine's: WKWebView's
`WKScriptMessage.frameInfo.securityOrigin` of a main-frame message, the origin
WebKitGTK's top frame committed; the glue's must equal it. A navigation of the
top frame ends a pending request.

**The IdP's requests per engine.** Neither stores what the IdP sets (no cookie
jar, `Set-Cookie` is never written back), caches, or follows a redirect. A
credentialed request's `Cookie` header is built from the requesting view's own
partition: the cookies whose domain and path match the URL, not expired,
`Secure` ones only over https or to a loopback host, and only those the engine
would send cross-site (FedCM's requests are cross-site from the RP's page).

- WKWebView: an ephemeral `NSURLSession` per request (no cookie, cache or
  credential storage; the delegate refuses redirects and stops the body past 1
  MiB); the cookies are the view's `WKWebsiteDataStore.httpCookieStore`'s (the
  partition's data store, the default one for a window's page), where
  "cross-site" means no `SameSite=Lax` / `Strict` (WebKit sends an unspecified
  `SameSite` cross-site).
- WebKitGTK: a libsoup 3 `SoupSession` of the view's own (no cookie jar or
  cache; `SOUP_MESSAGE_NO_REDIRECT`; the body read in chunks up to 1 MiB); the
  cookies come from `webkit_cookie_manager_get_cookies` on the view's
  `WebKitWebContext` (the partition's), `SameSite=None` only.

### The contract

1. **Engine facts only.** The relying party (RP) is the requesting frame's
   origin as the engine reports it, never page data: a secure, non-opaque
   origin, the view's top-level document (or, in the core, a same-origin frame;
   the engines run the shim in the top frame only, and a cross-origin iframe
   rejects `NotAllowedError`). `mode: "active"` needs transient user activation.
   One request per view at a time (a second rejects `NotAllowedError`). Without
   a handler a request rejects `NotAllowedError` before anything is fetched.
2. **A strict request.** Exactly one provider; `configURL` an https URL;
   `clientId` a non-empty string of at most 256 bytes; `nonce`, `loginHint` and
   `domainHint` strings of at most 256 bytes; `params` at most 4 KiB of JSON.
   Anything else is a `TypeError` (more than one provider, or
   `mediation:
   "conditional"`, is `NotSupportedError`).
3. **laufey's fetches.** Every request carries `Sec-Fetch-Dest: webidentity` and
   `Accept: application/json`, never a `Referer`; a redirect is refused, each
   request gives up after 10 s, a body over 1 MiB is refused, and a response
   must be JSON (a JSON MIME type). Cookies come from the requesting view's
   partition and are never written back. In order:
   - the **well-known file**
     `https://<eTLD+1 of configURL>/.well-known/web-identity`, uncredentialed,
     no `Origin`: its `provider_urls` must be exactly `[configURL]`, or it names
     `accounts_endpoint` and `login_url` and the config must use exactly those.
     It is skipped when the RP and the IdP are same-site (FedCM: no privacy gain
     there). eTLD+1 uses the engine's Public Suffix List, the one the WebAuthn
     bridge's RP ID check uses;
   - the **config** (`configURL`), uncredentialed, no `Origin`:
     `accounts_endpoint`, `id_assertion_endpoint` and `login_url` are required,
     and every endpoint must be same-origin with `configURL`;
   - the **accounts**, credentialed (the IdP's cookies), no `Origin`, no client
     id: the IdP doesn't learn the RP before the user picks an account. Every
     account needs an `id` (unique) and something to show (`name`, `email`,
     `tel` or `username`), or the list is refused. `loginHint`, `domainHint`
     (`"any"`: any account with domain hints) and the config's `account_label`
     filter them;
   - the **client metadata** (when the config names an endpoint),
     uncredentialed, `Origin` = the RP, `?client_id=`: the RP's privacy policy
     and terms of service links. A failure here only leaves them out.
4. **The chooser.** The handler gets a `REQUEST` event (below). Failing any of
   the steps above rejects the page's promise with `NetworkError` after a random
   delay of up to 10 s, whichever step it was, so a page can't tell which one
   failed or whether the user has an account; the app is never asked.
5. **The ID assertion.** After the app picks an account: a credentialed `POST`
   to `id_assertion_endpoint` with `Origin` = the RP and a form body
   (`client_id`, `nonce` when given, `account_id`, `disclosure_text_shown`,
   `is_auto_selected=false`, `params` when given). The response must allow the
   RP by CORS (`Access-Control-Allow-Origin` exactly the RP's origin and
   `Access-Control-Allow-Credentials: true`), else `NetworkError`. `{"token"}`
   resolves the page's promise with an `IdentityCredential` (`token`,
   `isAutoSelected: false`, `configURL`); `{"error": {"code", "url"}}` (or a
   failed status) rejects `IdentityCredentialError` with them (`url` only when
   same-site with the endpoint). `continue_on` is not supported yet
   (`NetworkError`).

Phase 1 never signs in without the app: `mediation: "silent"` rejects
`NetworkError`, and `"optional"` always asks. `IdentityCredential.disconnect()`,
`continue_on` and the Login Status API come later.

### Events and answers

Events (`kind` `LAUFEY_FEDCM_EVENT_REQUEST` or `_CANCEL`) arrive on the UI
thread; the handler returns promptly and answers later from any thread. Every
event starts with `{"id": <n>`.

```json
{
  "id": 4,
  "kind": "choose",
  "webviewId": 7,
  "windowId": 3,
  "partition": "work",
  "rp": { "origin": "https://rp.example", "topOrigin": "https://rp.example" },
  "idp": {
    "configURL": "https://accounts.idp.example/fedcm.json",
    "origin": "https://accounts.idp.example",
    "name": "IdP",
    "iconUrl": "https://cdn.idp.example/i.png",
    "brandColor": "#123456",
    "termsUrl": "https://rp.example/t",
    "privacyUrl": "https://rp.example/p"
  },
  "mode": "passive",
  "context": "signin",
  "accounts": [
    {
      "id": "1",
      "name": "Ann",
      "email": "ann@x.example",
      "givenName": "Ann",
      "pictureUrl": "https://cdn.idp.example/a.png",
      "returning": true,
      "loginHints": ["ann"],
      "domainHints": ["x.example"]
    }
  ]
}
```

`returning` is true when the account's `approved_clients` names the RP's client
id. `name`, `email`, `tel`, `username`, `givenName`, `pictureUrl`, the hints and
the `idp` members besides `configURL` and `origin` appear only when the IdP gave
them. laufey never fetches `pictureUrl` or `iconUrl`: an app that shows them
fetches them itself, uncredentialed. Answer `{"accountId": "1"}` (one of the
event's accounts; add `"disclosureTextShown": true` when the app showed the RP's
terms and privacy links for a new account) or `{"cancel": true}` (the page gets
`NotAllowedError`).

With no matching account (none signed in at the IdP, or none matches the hints),
the event is `"kind": "signin-needed"`, with `loginUrl` (the IdP's `login_url`
with the page's `login_hint` / `domain_hint`) and `canRetry` instead of
`accounts`. The app may open `loginUrl` in a popup or tab (in the same
partition, so the cookies land where the next fetch looks) and answer
`{"retry": true}`: laufey fetches the accounts once more and sends a new
`REQUEST`. A second `signin-needed` has `canRetry: false` and takes only
`{"cancel": true}`.

`fedcm_respond` answers once: it returns `LAUFEY_WEBVIEW_INVALID` for an id that
isn't pending, a document that isn't a JSON object, or an answer the request
doesn't take (an account it didn't offer, `retry` on a chooser); the request
then stays pending. When a request ends unanswered (the page's `AbortSignal`, a
navigation, the view closing) the handler gets `CANCEL` (`{"id": <n>}`).
Removing the handler (`handler` NULL) rejects every pending request with
`NotAllowedError`.

## Zoom, find, DevTools, context menu, print and clipboard

Each is behind its `LAUFEY_WEBVIEW_CAP_*` bit; where it is not reported the call
returns false / `LAUFEY_WEBVIEW_UNSUPPORTED`. WebView2 and WebKitGTK report none
of them yet.

| Feature                       | CEF                                                            | WKWebView                                                                                |
| ----------------------------- | -------------------------------------------------------------- | ---------------------------------------------------------------------------------------- |
| Zoom (`ZOOM`)                 | `SetZoomLevel(log(factor) / log(1.2))`                         | `pageZoom` (macOS 11+)                                                                   |
| Find (`FIND`)                 | `CefBrowserHost::Find` + `CefFindHandler` (Chromium's count)   | `findString:withConfiguration:` (macOS 11+); count and active match approximated (below) |
| DevTools (`DEVTOOLS`)         | `ShowDevTools` (a DevTools window of its own)                  | the view's Web Inspector (`_inspector` `show`, as the window's `open_devtools`)          |
| Context menu (`CONTEXT_MENU`) | `OnBeforeContextMenu` (`model->Clear()` under `"app"`)         | a page-world `contextmenu` listener (`preventDefault` under `"app"`)                     |
| Print (`PRINT`)               | `CefBrowserHost::Print` (the OS dialog)                        | `printOperationWithPrintInfo:` as a sheet on the window (macOS 11+)                      |
| Clipboard (`CLIPBOARD`)       | `clipboardRead` answers Chromium's clipboard permission prompt | a page-world shim; `clipboardRead` also sets WebKit's clipboard preferences              |

- **Zoom.** On CEF the level is Chromium's, which follows the host within a
  request context: views of one partition showing the same host share it, and a
  navigation to another host takes that host's level. The view puts its own
  factor back after each main-frame navigation, so it keeps the factor it was
  given; another view of the partition on the same host changes with it.
- **Find.** CEF reports Chromium's own count and active match (the final update
  of each search). WKWebView's find says only whether there was a match; laufey
  counts the case-folded (or, with `MATCH_CASE`, exact) occurrences of the text
  in `document.body.innerText` in a content world of its own, and tracks the
  active match from the calls: a new text starts at 1 (forward) or the last
  match (backward), the same text again moves one on and wraps. Text WebKit
  finds that `innerText` doesn't show (hidden text, frames, shadow roots) or
  folds differently (WebKit also folds some characters, such as quote marks)
  makes the count and index approximate; a match WebKit found is always reported
  as at least one. `stop_find` clears the page's selection (the match WebKit
  selected).
- **DevTools.** `webview_open_devtools` answers `LAUFEY_WEBVIEW_NOT_ALLOWED`
  whenever the app's DevTools are off (`LAUFEY_INSPECTABLE=0` /
  `"inspectable": false`); WKWebView's `inspectable` (and
  `developerExtrasEnabled` before macOS 13.3) follow the same switch. On CEF a
  call before the browser exists opens them once it does.
- **Context menu.** `CONTEXT_MENU` fires for every request in both modes; `x` /
  `y` are in the view's CSS pixels (WKWebView: the event's `clientX` / `clientY`
  times `pageZoom`). On WKWebView the page-world listener runs before the page's
  scripts, ignores untrusted events and posts to a message handler that only the
  main frame's messages reach, checked field by field and capped at 20 a second;
  still, the page can see it, post a fake request to the handler, or cancel a
  native menu itself. A `contextmenu` in a subframe is not reported (`"app"`
  still suppresses its menu). CEF's comes from the browser process: the page
  can't fake one, but it can still cancel it (and then nothing is reported), as
  in any browser.
- **Print** returns once the dialog started; the dialog runs on its own.
- **Clipboard.** CEF: `clipboardRead` decides Chromium's clipboard permission
  prompt (`CEF_PERMISSION_TYPE_CLIPBOARD`, accepted only with it, never shown);
  `clipboardWrite: false` is **not applied**, as CEF has no switch for it: a
  page may write on a user gesture, as in Chrome. WKWebView: unless
  `clipboardRead`, a script in every frame replaces `navigator.clipboard`'s
  `read` / `readText` with ones that reject (`NotAllowedError`); with
  `clipboardWrite: false` it does the same to `write` / `writeText`, makes
  `document.execCommand('copy' | 'cut')` return false and stops the page's own
  `copy` / `cut` handlers (the user's own copy of a selection still copies it).
  With `clipboardRead` the view also sets WebKit's
  `javaScriptCanAccessClipboard` / `DOMPasteAllowed` preferences, so reads work
  without WebKit's Paste callout. The shim is best effort: a frame it does not
  reach, or a page that finds another realm's untouched clipboard, gets around
  it.

## Keys and focus

While a web view has the keyboard focus, its keys go in this order:

1. **`forwardKeys` entries marked `!`** (`"!CmdOrCtrl+W"`;
   `LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU`): a matching keydown skips the
   menu and the page, as a forwarded `KEY` event. Use it for a key the view's
   app means while the view has the keyboard (its own ⌘W, say), which the menu
   would otherwise take.
2. **The app menu's accelerators** (the app menu, the window's menu bar and its
   Window items: ⌘W, ⌘T, ⌘N, ...). A key matching one fires the item and the
   page never sees it, as in a browser (`LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS`).
3. **`forwardKeys`**: accelerators in the menu / global shortcut syntax
   (`"CmdOrCtrl+1"`, `"Meta+Shift+L"`; `CmdOrCtrl` is Command on macOS, Ctrl
   elsewhere; at most 64 entries of at most 64 characters, an invalid one is
   `LAUFEY_WEBVIEW_INVALID`; a leading `!` moves the entry to step 1), set at
   creation or with `webview_set_forward_keys`. A matching keydown skips the
   page and comes as a `KEY` event with `"forwarded": true`
   (`LAUFEY_WEBVIEW_CAP_FORWARD_KEYS`). Keys are matched by the physical key
   (DOM `code`), as accelerators are.
4. **The page.** A keydown it did not handle (not `preventDefault`ed, no
   editable used it) comes afterwards as a `KEY` event with `"forwarded": false`
   where `LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS` is reported.

**Keyups** (`LAUFEY_WEBVIEW_CAP_KEY_UP`): the keyup of a forwarded keydown comes
as a `KEY` event with `"type": "keyup"` and `"forwarded": true`, matched by the
physical key whatever modifiers are down by then (Ctrl released before the W of
Ctrl+W still ends it), and the page never sees it. A held key's repeats are
forwarded keydowns with `"repeat": true`. When the view loses the focus (a click
elsewhere, `BLUR`, hiding it, the window or the app deactivated) with forwarded
keys still down, their keyups come then, so a hold always ends. Keyups of keys
that were not forwarded are the page's.

**Giving the keyboard back.** `webview_command(BLUR)`
(`LAUFEY_WEBVIEW_CAP_BLUR`) moves the focus from the view to the window's page
if the view has it, and reports `FOCUS` `{"focused":false,"reason":"blur"}`; the
app is not activated and no window is raised or reordered (`FOCUS` the command,
by contrast, brings the window forward). Hiding a focused view
(`webview_set_visible(false)`) does the same with `"reason":"hidden"`. A `FOCUS`
change laufey did not make has no `"reason"`.

`KEY` carries DOM `KeyboardEvent` names (`key`, `code`) and `altKey` / `ctrlKey`
/ `metaKey` (Command on macOS, the Windows / Super key elsewhere) / `shiftKey` /
`repeat`, mapped by the same tables as the window's own keyboard events
(keymap_mac.mm, keymap_vk.cc, keymap_gdk.cc).

A mouse-down in a view that does not have the focus reports `FOCUS`
`{"focused":true}` before the page has the click, and the click still reaches
the page (no lost first click).

| Engine    | Menu accelerators                                                                                                                         | `forwardKeys`                                                                                                                                                                                                                  | Unhandled keys                                                                                                                                            | Focus before the click                                                                                                                         |
| --------- | ----------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- |
| WKWebView | the view's `performKeyEquivalent:` / `keyDown:` ask `[NSApp.mainMenu performKeyEquivalent:]` first                                        | the same overrides, after the menu                                                                                                                                                                                             | WebKit re-sends a keydown the page did not handle as the same `NSEvent` through `NSApp`; the view seeing it again reports it                              | `mouseDown:` makes the view the first responder before WebKit has the click; `acceptsFirstMouse:` is YES                                       |
| CEF       | `OnPreKeyEvent`: macOS `[NSApp.mainMenu performKeyEquivalent:]` with the `os_event`; Windows / Linux the window's Views menu accelerators | `OnPreKeyEvent`, after the menu                                                                                                                                                                                                | `OnKeyEvent` (Chromium's unhandled keyboard events)                                                                                                       | `OnGotFocus`: Chromium focuses the render widget on a press before forwarding it to the renderer                                               |
| WebView2  | the child controller's `AcceleratorKeyPressed`, matched against the window's menu accelerators as the page's is                           | `AcceleratorKeyPressed`, which WebView2 raises only for Ctrl / Alt combinations, keys that type no character and Escape: a forward key that types a character without Ctrl or Alt (`Shift+L`, `Meta+L`) still reaches the page | not reported (WebView2 says nothing of the page's handling)                                                                                               | the host window's `WM_PARENTNOTIFY` for a button press in the web view's windows, as the press is dispatched; best effort (`GotFocus` follows) |
| WebKitGTK | GtkWindow activates the window's accelerators (the menu bar's `GtkAccelGroup`) before the focus widget has the key                        | the view's `key-press-event` handler, run before WebKit's                                                                                                                                                                      | WebKit re-sends an unhandled keydown through `gtk_main_do_event` (a copy of the event: same time, keycode, state); the handler seeing it again reports it | the view's `button-press-event` handler, before WebKit's, takes the focus                                                                      |

| Engine    | `!` entries                                                                            | Keyups                                                                                                                                                       | `BLUR` / hiding                                                                                                             |
| --------- | -------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------------- |
| WKWebView | `performKeyEquivalent:` / `keyDown:`, before `[NSApp.mainMenu ...]`                    | a local `keyUp` monitor (AppKit sends no `keyUp:` while Command is down); the app's deactivation releases the rest                                           | the page view becomes the window's first responder (`makeFirstResponder:`; no `makeKeyWindow`)                              |
| CEF       | `OnPreKeyEvent`, before the menu                                                       | `OnPreKeyEvent`'s `KEYEVENT_KEYUP`; on macOS a local `keyUp` monitor and the app's deactivation, as on WKWebView                                             | `SetFocus(false)`, the page's browser view `RequestFocus()`; on macOS the parent window made key again when the overlay was |
| WebView2  | `AcceleratorKeyPressed`, before `HandleAcceleratorKey`                                 | `AcceleratorKeyPressed`'s `KEY_UP`, and, as WebView2 raises it only for accelerator keys, a host timer reading the key's state every 30 ms while one is held | the page controller's `MoveFocus`, in the foreground window only                                                            |
| WebKitGTK | the window's own `key-press-event` handler, which runs before GtkWindow's accelerators | the view's `key-release-event` handler                                                                                                                       | `gtk_widget_grab_focus` on the page view (it never presents the window)                                                     |

The unhandled-key paths on WKWebView and WebKitGTK rest on how WebKit hands an
unhandled key back to the toolkit (WebKit's `doneWithKeyEvent`), which no API
documents. On WebView2 the order of `FOCUS` and the page's click is not
guaranteed: `WM_PARENTNOTIFY` only reaches the host when the web view's own
windows let it, and `GotFocus` is raised asynchronously.
