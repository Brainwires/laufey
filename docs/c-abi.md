# C ABI

laufey is built around a single C header,
[`capi/include/laufey.h`](https://github.com/littledivy/laufey/blob/main/capi/include/laufey.h).
It defines the boundary between a **backend** (a native executable embedding a
browser engine) and a **runtime** (a shared library holding the application
logic). The backend implements the ABI; the runtime consumes it.

`LAUFEY_API_VERSION` (currently `55`) versions the contract. The `version` field
on the API table names the version the backend was built against, and the match
is **exact**: the `laufey` crate's `init_api` refuses a backend whose `version`
differs from its own `LAUFEY_API_VERSION` (`laufey_runtime_init` then fails), so
a runtime and a backend must come from the same laufey release. The "NULL on
backends older than API version N" notes in `laufey.h` record when each entry
point appeared; under the exact match a runtime never meets such a backend.
Entry points a backend does not implement — Winit has no web engine, no tray
menus on Linux, and so on — are still `NULL`, so a runtime null-checks them as
before.

## Runtime entry points

A runtime is a `.dylib`/`.so`/`.dll` that exports three symbols:

| Symbol (`*_SYMBOL` macro) | Signature                              | Role                                                                           |
| ------------------------- | -------------------------------------- | ------------------------------------------------------------------------------ |
| `laufey_runtime_init`     | `int(const laufey_backend_api_t* api)` | Backend hands the runtime the API table. Stash it; return 0 on success.        |
| `laufey_runtime_start`    | `int(void)`                            | Run application setup (create windows, register handlers). Returns when ready. |
| `laufey_runtime_shutdown` | `void(void)`                           | Tear down before the process exits.                                            |

The backend `dlopen`s the runtime, resolves these symbols, calls `init` then
`start`, and drives the OS event loop. Control flows backend → runtime through
the API table, and runtime → backend through the registered callbacks.

## The API table

`laufey_backend_api_t` is a struct of function pointers plus two data fields:

```c
struct laufey_backend_api {
  uint32_t version;     // == LAUFEY_API_VERSION the backend was built against
  void*    backend_data; // opaque; pass back as the first arg of every call
  /* ... function pointers ... */
};
```

Every function takes `backend_data` as its first argument, so the table is a
hand-rolled vtable with no global state. Windows are referenced by an opaque
`uint32_t window_id` returned from `create_window`.

The pointers group into:

- **Window lifecycle** — `create_window`, `create_window_ex` (style flags, see
  `LAUFEY_WINDOW_FLAG_*`, including `LAUFEY_WINDOW_FLAG_TRANSPARENT` for a
  transparent background), `close_window`, `navigate`, `set_title`,
  size/position get+set, `set_resizable`/`is_resizable`,
  `set_always_on_top`/`is_always_on_top`,
  `set_window_opacity`/`get_window_opacity` (whole-window alpha, API ≥ 28),
  `get_window_scale_factor` (`window.devicePixelRatio`, API ≥ 38),
  `get_window_inner_position` (content-view origin, API ≥ 38),
  `get_window_outer_size` (`window.outerWidth` / `outerHeight`, API ≥ 38),
  `test_inject_input` (synthetic pointer / key / wheel, API ≥ 38),
  `show`/`hide`/`is_visible`, `focus`, `quit`, `post_ui_task`, and from API 42
  `dispatch_ui_task` / `is_ui_thread` (see
  [UI-thread tasks](#ui-thread-tasks-api--42) below).
- **Value marshalling** — the `value_*` family (below).
- **JavaScript interop** — `set_js_call_handler`, `js_call_respond`,
  `invoke_js_callback`, `release_js_callback`, `execute_js`, `set_js_namespace`,
  `poll_js_calls`, `set_js_call_notify`, and from API 44
  `set_js_call_handler_ex` (the calling document's origin with every call; see
  [below](#javascript-call-flow)).
- **Event handlers** — `set_keyboard_event_handler`, `set_mouse_click_handler`,
  `set_mouse_move_handler`, `set_wheel_handler`,
  `set_cursor_enter_leave_handler`, `set_focused_handler`, `set_resize_handler`,
  `set_move_handler`, `set_close_requested_handler` (defer-until-close_window
  contract as of API ≥ 31 — see below).
- **Window handles** — `get_window_handle`, `get_display_handle`,
  `get_window_handle_type` (for GPU surface creation).
- **Menus** — `set_application_menu`, `show_context_menu`, and from API 41
  `show_context_menu_ex` (a close callback fired exactly once; the backend takes
  the template), `menu_capabilities`, and the `test_trigger_menu_accelerator` /
  `test_dismiss_context_menu` hooks. App-menu accelerators fire their items on
  every desktop backend from API 41. From API 55 `set_app_menu_click_handler`
  hears every application-menu click at the app level, the window that set the
  menu open or not. See [menus.md](menus.md).
- **DevTools** — `open_devtools` and, from API 40, `close_devtools`,
  `is_devtools_open` and `is_devtools_enabled` (read back from the engine;
  `LAUFEY_INSPECTABLE=0` / `"inspectable": false` turns DevTools off for the
  process). See [devtools.md](devtools.md).
- **Dialogs** — `show_dialog`, `string_free`.
- **Dock / taskbar** — `set_dock_badge`, `bounce_dock`, `set_dock_menu`,
  `set_dock_visible`, `set_dock_reopen_handler`; API 61 adds `set_dock_progress`
  (a progress bar on the icon, `LAUFEY_DOCK_PROGRESS_*`; see
  [dock-taskbar.md](dock-taskbar.md#the-progress-bar-api-61)), `NULL` on Winit.
- **Deep links** (API ≥ 35) — `set_open_url_handler`, macOS-only and buffered
  until a handler registers (see [deep-links.md](deep-links.md)).
- **Single instance** (API ≥ 36) — `set_second_instance_handler`: a later launch
  of the app forwarded by the opt-in single-instance lock (arguments and working
  directory), buffered until a handler registers. CEF and WebView on every
  desktop OS; `NULL` on Winit (see
  [deep-links.md](deep-links.md#single-instance)).
- **Window state, screens and chrome** (API ≥ 38) — `set_window_state` /
  `get_window_state` / `set_window_state_handler` (maximize, minimize, restore,
  fullscreen with change events), `set_window_size_constraints` /
  `get_window_size_constraints`, `get_screens` / `get_window_screen` /
  `set_display_changed_handler`, `window_capabilities` (what this backend / OS
  can do), `set_window_titlebar_style` / `set_window_traffic_light_position`
  (macOS), `set_window_backdrop` (Mica / Acrylic on Windows 11, vibrancy on
  macOS, KWin's blur on KDE Plasma: `LAUFEY_BACKDROP_BLUR` /
  `LAUFEY_WINDOW_CAP_BACKDROP_BLUR`; API 62 adds `set_window_backdrop_ex`, the
  vibrancy state and rounded corners, `LAUFEY_VIBRANCY_STATE_*`,
  `LAUFEY_WINDOW_CAP_VIBRANCY_STATE` / `_BACKDROP_CORNER_RADIUS`, `NULL` on
  Winit; see
  [window-management.md](window-management.md#vibrancy-state-and-rounded-corners-api--62)),
  `get_window_normal_bounds`, `set_quit_on_last_window_closed`, the `quit`
  contract (ends the loop like the last window closing) and, from API 46,
  `exit_app` (`quit` with the process's exit code, without waiting for the
  calling thread; see [backends.md](backends.md#how-an-app-ends)). See
  [window-management.md](window-management.md). API 39 adds the
  `LAUFEY_WINDOW_CAP_FILE_*` bits for drag and drop and file dialogs. API 57
  adds `set_window_title_visibility` (`LAUFEY_TITLE_*`: hide the title text,
  keep the native title bar; macOS, Windows, Linux under client-side
  decorations; `LAUFEY_WINDOW_CAP_TITLE_HIDDEN`) and `set_window_toolbar_style`
  (`LAUFEY_TOOLBAR_STYLE_*`, macOS 11+; `LAUFEY_WINDOW_CAP_TOOLBAR_STYLE`),
  `NULL` on Winit. API 60 adds `get_window_z_order` (the app's on-screen windows
  front to back; `LAUFEY_WINDOW_CAP_Z_ORDER`) and `get_pointer_state` (the
  pointer on the screen, the buttons held and the app's window under it;
  `LAUFEY_WINDOW_CAP_POINTER_STATE`): macOS, Windows and X11, not Wayland;
  `NULL` on Winit.
- **Child web views** (API ≥ 58) — `webview_capabilities`, `create_webview` (a
  native browser view over a window's page, options as JSON),
  `webview_set_bounds`, `webview_set_visible`, `webview_navigate`,
  `webview_command` (back, forward, reload, stop, focus), `webview_state`,
  `webview_evaluate`, `webview_capture` and `webview_close`; events through one
  `laufey_webview_event_fn` per view, `CLOSED` last. `NULL` on Winit. See
  [webviews.md](webviews.md). API 59 adds `"downloads": "app"` with
  `webview_download_control` (`LAUFEY_WEBVIEW_DOWNLOAD_*`, the `DOWNLOAD` event)
  and `"permissions": "app"` with `webview_permission_respond` (the
  `PERMISSION_REQUEST` event), behind `LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS`,
  `_DOWNLOAD_PAUSE` and `_PERMISSION_REQUESTS`.
  `LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM` and `_WEBAUTHN_SECURITY_KEY` say
  whether a view's page can run WebAuthn for any relying party (webviews.md).
- **WebAuthn provider** (API ≥ 63) — `set_webauthn_provider` (a handler for
  `LAUFEY_WEBAUTHN_PROVIDER_REQUEST` / `_CANCEL` events, with
  `LAUFEY_WEBAUTHN_PROVIDER_PLATFORM` / `_CONDITIONAL` flags) and
  `webauthn_provider_respond`: the app as the authenticator behind its pages'
  `navigator.credentials`, after the backend's browser checks, with the
  backend's `clientDataJSON`; `LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER`. WebKitGTK,
  WKWebView (the bit from macOS 11) and WebView2; `NULL` on CEF and Winit. The
  contract and the JSON are in [webviews.md](webviews.md#webauthn-provider).
- **Platform authenticator** (API ≥ 64) — `authenticator_capabilities`
  (`LAUFEY_AUTHENTICATOR_CAP_*`), `verify_user` (the OS verifying the user:
  LocalAuthentication, Windows Hello owned by a window, polkit;
  `LAUFEY_USER_VERIFICATION_*` through a `laufey_user_verification_fn`) and the
  key calls `key_create`, `key_sign`, `key_get`, `key_delete`, `key_list` (P-256
  keys in the Secure Enclave, the TPM or software, each reporting which;
  `LAUFEY_KEY_*` statuses, DER or raw signatures): what an app needs to be the
  authenticator behind its WebAuthn provider. The WebView backend on macOS,
  Windows and Linux; `NULL` on CEF and Winit. See
  [webviews.md](webviews.md#being-the-authenticator-user-verification-and-keys).
- **Default browser** (API ≥ 65) — `default_browser_status` (a JSON document:
  `isDefault`, `canSet`, `reason`, `schemes.http` / `schemes.https`) and
  `set_default_browser` (asynchronous, a `laufey_default_browser_fn` called once
  with a `LAUFEY_DEFAULT_BROWSER_*` result: macOS's own confirmation, Windows'
  Settings > Default apps opened at the app, `xdg-settings` on Linux). The
  WebView and CEF backends on macOS, Windows and Linux; `NULL` on Winit and iOS.
  What the package must declare is in [default-browser.md](default-browser.md).
- **Content blocking** (API ≥ 66) — `webview_content_rule_actions`,
  `webview_content_rules_add` / `_remove` (Safari content-blocker JSON, compiled
  off the caller's thread, answered once through a
  `laufey_webview_content_rules_fn` with the rule at fault or the actions the
  engine does not enforce), `webview_content_rules_set` / `_set_partition` (the
  lists a view or partition applies), `webview_content_rules_allow_sites` and
  `webview_content_rules_blocked_count` (`LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING`,
  `LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT`). Native on WKWebView and
  WebKitGTK, laufey's matcher on WebView2 and CEF; `NULL` on Winit. See
  [webviews.md](webviews.md#content-blocking).
- **Autofill hook** (API ≥ 67) — `autofill_capabilities`
  (`LAUFEY_AUTOFILL_CAP_*`), `set_autofill_handler` (a `laufey_autofill_fn` for
  JSON events: `form-found`, `focus`, `key-icon`, `pick`, `submit`) and
  `autofill_respond` (an offer, a fill for the user's click, or none): the app
  as its pages' password manager, with the frame's origin from the engine and
  the hook's script in a world of its own. WKWebView (macOS 11+) and WebKitGTK
  (2.40+); WebView2 and CEF report 0 for now; `NULL` on Winit and iOS. See
  [webviews.md](webviews.md#autofill-hook).
- **Menu read-back** (API ≥ 59) — `menu_snapshot` (`LAUFEY_MENU_KIND_*`,
  `LAUFEY_MENU_CAP_SNAPSHOT`): the application menu or the Dock menu as JSON,
  read from the native menu objects. `NULL` on Winit. See [menus.md](menus.md).
- **Drag and drop** (API ≥ 39) — `set_file_drop_handler` (files dragged over and
  dropped on a window, with native paths; the page keeps its DOM drag events),
  `start_file_drag` (drag files out to other apps), and the
  `test_trigger_file_drop` hook. See [drag-and-drop.md](drag-and-drop.md).
- **File dialogs** (API ≥ 39) — `show_file_dialog` (the OS's open / save /
  folder dialog, from any thread, resolved through a callback; never blocks the
  caller), `cancel_file_dialog`, and the `test_file_dialog_respond` hook. See
  [file-dialogs.md](file-dialogs.md).
- **Message dialogs** (API ≥ 54) — `show_message_dialog` (the OS's message box
  with custom button labels, app-modal with no window; asynchronous like the
  file dialogs). See [message-dialogs.md](message-dialogs.md).
- **Clipboard** — `read_clipboard_text` / `write_clipboard_text` (API ≥ 27) and,
  from API 39, `clipboard_capabilities`, HTML and PNG reads and writes,
  `read_clipboard_formats`, `set_clipboard_change_handler` and `buffer_free`;
  every clipboard call may then be made from any thread. See
  [clipboard.md](clipboard.md).
- **Passkeys** (API ≥ 37) — `passkey_capabilities`, `passkey_request`: WebAuthn
  ceremonies through the OS platform authenticator, one at a time, with the
  result (a JSON envelope) delivered exactly once on any thread. macOS and
  Windows (the platform authenticator and security keys); Linux, which has no
  platform authenticator API: USB security keys through libwebauthn
  (`liblaufey_webauthn.so` beside the backend; `passkey_capabilities` says
  whether it loaded), and an app that is its own platform authenticator for its
  pages answers through the WebAuthn provider above; `NULL` on Winit (see
  [passkeys.md](passkeys.md#linux)).
- **Global shortcuts** (API ≥ 40) — `system_capabilities`,
  `set_shortcut_handler`, `register_shortcut` (any thread, never blocks, the
  result delivered exactly once: OK with the canonical accelerator, or INVALID /
  CONFLICT / ALREADY_REGISTERED / NOT_SUPPORTED / DENIED / FAILED),
  `unregister_shortcut`, `unregister_all_shortcuts`, `list_shortcuts`,
  `canonicalize_accelerator` and the `test_trigger_shortcut` hook. macOS,
  Windows, X11 and the Wayland portal; `NULL` on Winit (see
  [global-shortcuts.md](global-shortcuts.md)).
- **Launch at login** (API ≥ 40) — `get_launch_at_login`, `set_launch_at_login`
  (`SMAppService`, the HKCU `Run` key, XDG autostart; `NULL` on Winit; see
  [launch-at-login.md](launch-at-login.md)).
- **Tray** — `create_tray_icon`, `destroy_tray_icon`, `set_tray_icon`(`_dark`),
  `set_tray_tooltip`, `set_tray_menu`, click handlers, `get_tray_icon_bounds`.
  On Linux `create_tray_icon` returns 0 when the session has no tray host (no
  `org.kde.StatusNotifierWatcher` and no XEmbed tray, as on stock GNOME); the
  reason is `tray_unavailable_reason` (the tray part of the probe only) and
  `platform_features`' `"trayReason"`.
- **Platform features** (API ≥ 45) — `platform_features`: what this session
  provides, as JSON (the tray host, the Secret Service, the notification server,
  the session type, the portal versions, CEF's cookie store);
  `tray_unavailable_reason`; `set_platform_features_changed_handler` (fires when
  a tray host appears or goes away: create the tray again). See
  [platform-features.md](platform-features.md).
- **Title bar preferences** (API ≥ 47) — `title_bar_preferences`: how the user
  set up title bars (the buttons on each side, the double-click action, the
  colour scheme, the accent colour, the title bar font), as JSON, for an app
  that draws its own; `set_title_bar_preferences_changed_handler` (fires when
  that answer changes). See [title-bar.md](title-bar.md).
- **Secure store** (API ≥ 47) — `secret_lookup`, `secret_store`,
  `secret_delete`: a small secret per (service, account) in the Secret Service
  on Linux and in the Keychain on macOS, as an item only the app may read
  without a prompt (CEF and WebView; what another program can write, and what an
  unsigned or ad-hoc build shares, in secure-store.md), blocking with a timeout;
  a missing provider or a locked keyring is `LAUFEY_SECRET_UNAVAILABLE` with a
  reason, never "not found" and never a hang. `NULL` elsewhere. See
  [secure-store.md](secure-store.md).
- **Notifications** — `show_notification`, `close_notification`, and from API 41
  the `"schedule_at"` and `"data"` options, `notification_capabilities`,
  `set_notification_response_handler` (clicks no live callback owns, buffered
  until a handler registers: the cold-start click),
  `list_scheduled_notifications`, `cancel_notification` and the
  `test_notification_respond` hook. See [notifications.md](notifications.md).
- **Permissions** — `query_permission`, `request_permission`
  (`LAUFEY_PERMISSION_NOTIFICATIONS_PROVISIONAL` from API 41).
- **Auth session** (API ≥ 42) — `auth_session_capabilities`,
  `auth_session_start` (an OS-run browser sign-in that ends at a callback URL,
  one at a time, the result delivered exactly once on any thread), from API 43
  `auth_session_cancel` (the app ends the running session: `CANCELLED`, once),
  and the `test_cancel_auth_session` hook. macOS `ASWebAuthenticationSession`
  (WKWebView and CEF); `NOT_SUPPORTED` on Windows and Linux, where RFC 8252 says
  to use the system browser, and `auth_session_cancel` answers `false` there;
  `NULL` on Winit, except `auth_session_cancel`, which answers `false` (see
  [auth-session.md](auth-session.md)).
- **Custom URL scheme handler** (API ≥ 26) — `register_scheme_handler`,
  `scheme_request_read_body`, `scheme_response_begin`, `scheme_response_write`,
  `scheme_response_finish`.

See [the feature pages](window-management.md) for behavior and per-platform
differences.

## Values (`laufey_value_t`)

`laufey_value_t` is an opaque, dynamically-typed value used for everything
crossing the JS ↔ native boundary (call arguments, results, menu templates,
notification options). It models the JSON types plus binary blobs and
JS-callback handles:

- **Inspect:** `value_is_null` / `_bool` / `_int` / `_double` / `_string` /
  `_list` / `_dict` / `_binary` / `_callback`.
- **Read:** `value_get_bool` / `_int` / `_double`; `value_get_string` (returns a
  heap buffer freed with `value_free_string`); list access (`value_list_size`,
  `value_list_get`); dict access (`value_dict_get`, `value_dict_has`,
  `value_dict_size`, `value_dict_keys` + `value_free_keys`); `value_get_binary`;
  `value_get_callback_id`.
- **Build:** `value_null` / `_bool` / `_int` / `_double` / `_string` / `_list` /
  `_dict` / `_binary` (constructors take `backend_data`), then
  `value_list_append` / `_set`, `value_dict_set`.
- **Free:** `value_free`.

**Ownership.** Constructors return a value the caller owns and must `value_free`
(unless handed off). So do `value_list_get` and `value_dict_get`: each returns a
new value (a copy of the item or entry), or `NULL` when there is none, which the
caller frees with `value_free`; the container is unchanged by that. Functions
that accept a template — `set_application_menu`, `show_context_menu`,
`set_tray_menu`, `set_dock_menu`, `show_notification` — take ownership of the
passed value and free it themselves.

A `_callback` value wraps a JS function passed as an argument: read its
`value_get_callback_id`, then call it later with `invoke_js_callback(id, args)`
and free it with `release_js_callback(id)`.

## JavaScript call flow

1. The runtime exposes a namespace in the page (`set_js_namespace`, default
   `"Laufey"`) and registers `set_js_call_handler`.
2. Page JS calls `Laufey.someMethod(args…)`; the backend invokes the handler
   with a `call_id`, the method name, and the arguments as a `laufey_value_t`
   list.
3. The runtime does its work and replies with
   `js_call_respond(call_id, result,
   error)` — resolving or rejecting the
   JS-side promise.

`call_id` is issued by the backend, unique in the process; it is not the page's
own number for the call. An answer reaches exactly the call that asked, and an
id that was never issued or was already answered reaches nothing. A call belongs
to the document that made it: once the window's main frame commits a navigation
to another document (WKWebView's `didCommitNavigation`, CEF's `OnLoadStart` for
the main frame, WebView2's `ContentLoading`, WebKitGTK's
`WEBKIT_LOAD_COMMITTED`; not a same-document one such as a fragment or
`pushState`), the old document's calls are forgotten, and their answers reach
nothing rather than the page the window shows now.

Only a window's top-level document can call: CEF binds the namespace in the main
frame and drops a call from any other frame, WKWebView takes script messages
from the main frame only, WebView2 the top document's, and on WebKitGTK the top
frame's bridge script sends a per-window token.

### The calling document's origin (API ≥ 44)

```c
typedef void (*laufey_js_call_ex_fn)(void* user_data, uint32_t window_id,
                                     uint64_t call_id, const char* method_path,
                                     laufey_value_t* args, const char* origin);
void (*set_js_call_handler_ex)(void* backend_data, laufey_js_call_ex_fn handler,
                               void* user_data);
```

A window's top-level document can navigate anywhere, and the bridge goes with
it. `set_js_call_handler_ex` registers a handler that also receives the origin
of the document that made each call, so the runtime can refuse a binding to a
document it doesn't trust. `origin` is the HTML serialization: lowercase
`scheme://host`, plus `:port` when the port isn't the scheme's default
(`"myapp://app"`, `"http://127.0.0.1:5173"`), or `"null"` for an opaque origin
(`about:blank`, `data:`, `file:`). It is never `NULL` and is valid for the
duration of the call. Each backend takes it from the engine, not from the page:
CEF from the frame's URL in the browser process, WKWebView from the frame's
`securityOrigin`, WebView2 from the message's source, WebKitGTK from the web
view's URL.

There is one handler slot: while an ex handler is set it receives every call and
the plain handler none; a `NULL` ex handler gives the slot back. Winit accepts
the handler and never calls it (no web engine).

A packaged app also pins its bridge in [laufey-launch.json](launch-config.md):
`"bridgeOrigins"`, or by default one `<scheme>://*` per `"customSchemes"` entry.
A document on any other origin gets no bridge namespace, and a call from one is
rejected by the backend (`"laufey: this page's origin may not call the app"`)
before it reaches either handler. Without a launch file, or with one that pins
neither key, every origin may call, as before API 44.

`execute_js` runs a script in a window and delivers its result/error through a
`laufey_js_result_fn`. It, `print_to_pdf` and `open_devtools` may be called as
soon as the window exists: WebView2 creates a window's web view asynchronously,
and calls made before it is ready wait for it (45 s from the window's creation
at most); past that, the ones with a callback answer the
`"web view not ready ..."` error, distinct from `"window not found"` (no such
window). When the runtime services calls off the UI thread, the backend signals
readiness via `set_js_call_notify` and the runtime drains the queue with
`poll_js_calls`.

On CEF the script runs in the window's main frame, and its result settles the
call only when it comes from that frame of the browser the script was sent to
(`laufey_pending_evals.h`); a result from a sub-frame or another browser is
dropped, and the call keeps waiting for its own.

## Custom URL scheme handler (API ≥ 26)

A custom scheme handler lets the runtime service webview requests for a
registered URL scheme (e.g. `app://`) entirely in-process — no network socket,
port, or `localhost` exposure. This is how the Deno desktop runtime serves an
embedded browser over an in-memory byte channel instead of a TCP loopback.

1. The runtime calls
   `register_scheme_handler(scheme, handler, on_cancel,
   user_data)` with the
   scheme name (e.g. `"app"`, no `://`). The backend registers it as a standard,
   secure, fetch/CORS-enabled scheme and installs a handler factory. Call it
   once per scheme: every web-engine backend serves the built-in `app`, and an
   embedder may add its own (`"myapp"`). One handler serves every registered
   scheme (a later call replaces the handler and adds the scheme), so dispatch
   on the request URL.
2. When the webview requests `<scheme>://…`, the backend invokes `handler` with
   request metadata (method, URL, headers) and an opaque
   `laufey_scheme_exchange_t*`. Headers use a flat `name\0value\0…\0` encoding
   (`headers_len` counts every terminating NUL).
3. The runtime pulls the request body (if any) with `scheme_request_read_body`
   (returns >0 bytes, 0 at EOF, <0 on error), then streams the response:
   `scheme_response_begin(status, headers)` once, `scheme_response_write(bytes)`
   any number of times, and `scheme_response_finish` to release the exchange.
   Every web-engine backend buffers the whole request body before it invokes
   `handler`, so `scheme_request_read_body` returns immediately. On Linux this
   needs WebKitGTK 2.40 or newer (`webkit_uri_scheme_request_get_http_body`); a
   WebView backend built against an older WebKitGTK forwards every request with
   an empty body.

`scheme_response_write` never blocks. It returns `len` when it took the bytes
and, from API 44, **0** when it took none because the page is behind: the
backend already holds its high-water mark (4 MiB) of the response. The runtime
then waits (a few milliseconds, or until `on_cancel`) and writes the same bytes
again; a write is taken whole whenever less than the mark is waiting, never in
part. See [custom-schemes.md](custom-schemes.md) for each backend.

If the webview cancels (navigation away, window closed) before the response
finishes, `scheme_response_write` / `scheme_request_read_body` return negative;
the runtime should stop and call `scheme_response_finish`. A backend without a
web engine (Winit) leaves these pointers `NULL`; the runtime must null-check and
fall back to a socket transport.

### Registered schemes are real origins

A page served over a registered scheme behaves like an `https` origin on every
web-engine backend: `location.origin` is `<scheme>://<host>`, `isSecureContext`
is true (so `crypto.subtle` and other secure-only APIs work), same-origin
`fetch` streams the response as the runtime writes it, cross-origin requests
carry `Origin: <scheme>://<host>` and honor CORS, and `localStorage` / IndexedDB
are scoped to that origin. On the WebView backends that storage persists across
launches; the CEF host keeps its profile in a per-process temporary directory,
so there it lasts for one run, as for any other origin. Scheme names follow the
RFC 3986 grammar (a letter, then letters, digits, `+`, `-`, `.`), are
case-insensitive and stored lowercase; an invalid name is logged and ignored.

**Register every scheme before creating the first window.** The engines read
their scheme tables when a web view is created — the `WKWebViewConfiguration` on
macOS, the default `WebKitWebContext` on Linux, the WebView2 environment options
on Windows — so a scheme registered after a window exists is not served by that
window. WebView2 goes further: all environments in a process share one user data
folder and must carry identical custom-scheme registrations, so the backend
freezes the set at the first window and later registrations are logged and
ignored. WebKitGTK is the lenient one: its schemes live on the shared web
context, so a late registration reaches existing windows too — portable code
must not rely on it. The WebView backends warn on stderr when the contract is
broken.

The CEF backend needs one more step. Chromium learns custom schemes in
`CefApp::OnRegisterCustomSchemes`, which runs during `CefInitialize` in every
process — before the runtime library is loaded and can call
`register_scheme_handler`. The embedder therefore declares its schemes when it
launches the CEF host, either as `--laufey-custom-schemes=myapp,other` or as
`LAUFEY_CUSTOM_SCHEMES=myapp,other` (comma-separated; `app` is implicit). The
browser process forwards the switch to its renderer and utility processes. On
CEF, registration timing does not matter for a declared scheme: its handler
factory is global, so every window serves it from the moment it is registered. A
scheme that is registered at runtime but was not declared is still served, but
as a non-standard scheme — opaque origin, insecure context — and the backend
logs a warning.

## Close-requested handler defers the close (API ≥ 31)

As of API 31, registering `set_close_requested_handler` changes the backend's
behavior: the window no longer closes on its own when the user clicks the close
button. Resolving is just a call to the existing `close_window` — no new handle
type, no synchronous return value. This isn't only a veto — it's a general hold
point for whatever needs to happen before the window actually goes away: flush
writes, close file handles, wait for a save to finish, ask the user, or just
always let it through once cleanup is done.

1. The runtime calls `set_close_requested_handler(handler, user_data)`.
2. When the user requests a close, the backend invokes `handler` and then does
   nothing further — the window stays open.
3. The runtime does whatever work it needs, then decides — synchronously inside
   `handler` or later from any thread: call `close_window(window_id)` to
   actually close it, or do nothing to leave it open. There's no separate
   "resolve" call and no opaque handle to release — `close_window` already
   bypasses each backend's close-confirm gate (`[NSWindow close]` not
   `performClose:`, `DestroyWindow` not `WM_CLOSE`, `gtk_widget_destroy` not
   `gtk_window_close`, CEF marks the window close-allowed so `CanClose` skips
   the negotiation before force-closing with `CloseBrowser(true)`), so it's safe
   to call from inside the handler without re-entering it.

With no handler registered, behavior is unchanged from backends predating API
31: the window closes immediately on click.

**The defer is process-wide, not per-window.** Once registered, the handler
receives — and holds open — _every_ window's close click, including windows the
embedder never meant to intercept. A handler that only cares about some windows
must call `close_window(window_id)` itself for the rest, or those windows become
unclosable. Higher-level per-window APIs (e.g. the Rust capi's
`Window::on_close_requested`) implement this exact pattern: their process-wide C
handler completes the close for any window without a registered per-window
handler.

**Scope: only the window's own close control.** `handler` fires for the window's
native close affordance — the title bar close button, `Alt+F4`, a window
manager's "close" action — and nothing else. It does **not** fire for `Cmd+Q`,
an app menu or tray "Quit" item, or any other app-level termination path, on any
backend. This is deliberate, not an oversight: a window that hides itself
instead of closing (e.g. a tray-icon app — see
[window-events.md](window-events.md)) needs an app-level quit that it _can't_
intercept, or "Quit" would just re-hide the window instead of exiting.
Concretely:

- macOS: CEF's `terminate:` override — which is what both the `"quit"` menu role
  and `Cmd+Q`'s default handling route through — marks every window
  close-allowed (so `CanClose` skips the close-requested negotiation) and
  force-closes with `CloseBrowser(true)`, which skips the beforeunload prompt
  (it does _not_ bypass `CanClose`/`DoClose`; the close-allowed marks are what
  skip the negotiation) — see `cef/src/main_mac.mm` and `CloseAllBrowsers` in
  `cef/src/app.cc`. WebView's `applicationShouldTerminate:` asks the quit
  handler, never `windowShouldClose:`, so it's outside this handler's reach too.
- Windows and Linux: the `"quit"` menu role has no automatic OS-level binding on
  either platform — clicking it just invokes the runtime's own registered
  menu-click callback (`menu_linux.cc`; unhandled on Windows, where `"quit"`
  isn't special-cased at all), so it never touches the close path unless the
  runtime's own callback explicitly calls `close_window`.

If a runtime wants "are you sure you want to quit?" behavior, it needs the
app-level quit hook, `set_quit_requested_handler` ("Quit requests" below), not
`set_close_requested_handler`.

`handler` fires synchronously on the backend's native UI thread (e.g. AppKit's
`windowShouldClose:`) — the same thread every other event handler
(`set_resize_handler`, `set_mouse_click_handler`, etc.) already fires on. A
_synchronous_ confirm dialog can be shown directly in the handler (the backend's
`show_dialog` pumps OS events while blocking, so this doesn't deadlock).
Runtimes that want to resolve asynchronously instead need their own way back
into their async runtime from that thread; e.g. the Rust `laufey` crate's
`Window::on_close_requested` docs recommend capturing a `tokio::runtime::Handle`
ahead of time rather than relying on a bare `tokio::spawn`, which requires an
ambient runtime context this thread doesn't have.

## Quit requests (API ≥ 52)

```c
#define LAUFEY_QUIT_REQUEST_APP 0
#define LAUFEY_QUIT_REQUEST_SESSION_END 1
typedef void (*laufey_quit_requested_fn)(int32_t kind, void* user_data);
void (*set_quit_requested_handler)(void* backend_data,
                                   laufey_quit_requested_fn handler,
                                   void* user_data);
void (*answer_quit_request)(void* backend_data, bool allow);
bool (*quit_request_pending)(void* backend_data);
```

The app-level hook: the OS is about to quit the app, and the runtime gets to say
whether it may. `handler` fires on the UI thread, and the OS waits for one of:
`answer_quit_request(allow)`; `quit()` or `exit_app()`, which allow it; or the
deadline, when the quit goes ahead however the app behaves.

| OS      | What asks                                                                    | `kind`        | Deadline |
| ------- | ---------------------------------------------------------------------------- | ------------- | -------- |
| macOS   | `terminate:` (Cmd+Q, the `"quit"` role, the Dock's Quit, a quit Apple Event) | `APP`         | 5 s      |
| macOS   | The same, with a logout, restart or shutdown as the event's `kAEQuitReason`  | `SESSION_END` | 10 s     |
| Windows | `WM_QUERYENDSESSION`, to a hidden top-level window (so a tray app is asked)  | `SESSION_END` | 4 s      |

After the deadline an answer does nothing, and `quit_request_pending` is false:
a runtime that tracks a held request checks it before reporting one.

A refusal on a session end is a request the OS may not honour. On macOS it was
tested with a real logout on macOS 26.6.2, through the dialog's Log Out button:

| Activation policy        | Backend | The runtime                   | The logout                  |
| ------------------------ | ------- | ----------------------------- | --------------------------- |
| Regular                  | WebView | Refuses after 300 ms, 8 s     | Stops: "interrupted logout" |
| Regular                  | CEF     | Refuses after 300 ms, 8 s     | Stops: "interrupted logout" |
| Regular                  | CEF     | Allows after 300 ms           | Goes on; the session ends   |
| Regular                  | CEF     | Never answers                 | Goes on at the deadline     |
| Accessory (no Dock icon) | WebView | Refuses at once, after 300 ms | Goes on; the session ends   |
| Accessory (no Dock icon) | CEF     | Refuses after 300 ms          | Goes on; the session ends   |

A refusal replies `userCanceledErr` to the quit event when the runtime answers,
and the alert comes up right away. It names the app, from the bundle's
`CFBundleName`, and offers Cancel and Try Again, which asks the runtime again.
macOS sends an accessory app the quit event and doesn't wait for its answer.
Restart and shutdown weren't tested.

On Windows the window answers `FALSE`; the checks send it the message, and a
real logoff hasn't been tested. A critical Windows shutdown
(`ENDSESSION_CRITICAL`) asks nobody, and `WM_ENDSESSION` runs the app's quit. On
Windows the wait stays under the 5 s after which the OS shows the "preventing
shutdown" screen.

On a plain quit answer at once: `answer_quit_request(false)` and then, if the
app decides later, call `quit()` (macOS keeps its menus and events from the user
while a request is unanswered). A session end is what to hold while the app asks
its pages.

`quit()` from the runtime never asks: it is the runtime's own decision. Nor does
a Windows tray menu's `"quit"` role, which quits like `quit()` with no reason
given. The handler never fires on Linux (a termination signal is its own path)
or on the Winit backends. A runtime that registers no handler quits as before.

## Media capture (API ≥ 53)

```c
#define LAUFEY_MEDIA_CAPTURE_MICROPHONE (1u << 0)
#define LAUFEY_MEDIA_CAPTURE_CAMERA (1u << 1)
typedef void (*laufey_media_capture_fn)(uint32_t window_id,
                                        uint64_t request_id,
                                        const char* origin, uint32_t kinds,
                                        void* user_data);
void (*set_media_capture_handler)(void* backend_data,
                                  laufey_media_capture_fn handler,
                                  void* user_data);
bool (*answer_media_capture)(void* backend_data, uint64_t request_id,
                             bool allow);
```

A page's `getUserMedia`. The backend refuses a request from a sub-frame of
another origin than the top-level document's, from an opaque origin, or for
anything but the microphone and camera; allows one the launch file's
`mediaCapture` grants for every kind it asks; and asks `handler` about the rest
(refused when no handler is set). `handler` fires on the UI thread with the
asking document's serialized origin; the request waits until
`answer_media_capture` (any thread), the window's `close_window`, or
`set_media_capture_handler(NULL)`, which refuses every request still waiting.
`answer_media_capture` returns false for a request that is not waiting. NULL on
the Winit backends. See [Microphone and camera](media-capture.md).

## Message dialogs (API ≥ 54)

```c
uint32_t (*show_message_dialog)(void* backend_data, uint32_t window_id,
                                const laufey_message_dialog_options_t* options,
                                laufey_message_dialog_result_fn callback,
                                void* user_data);
typedef void (*laufey_message_dialog_result_fn)(void* user_data,
                                                uint32_t dialog_id, int status,
                                                int32_t response);
```

The OS's message box (NSAlert, TaskDialogIndirect, GtkMessageDialog) with the
app's button labels. Asynchronous like `show_file_dialog`: any thread, never
blocking the caller, `callback` exactly once with `ANSWERED` and the pressed
button's index, `CANCELLED` (no button) or `FAILED`. A `window_id` of 0, or one
that is gone, gives an app-modal dialog, which works with no window open.
Several may be open at once. Reported by `LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS`;
NULL on the Winit backends. See [Message dialogs](message-dialogs.md).

## Application-menu clicks for the app (API ≥ 55)

```c
void (*set_app_menu_click_handler)(void* backend_data,
                                   laufey_menu_click_fn handler,
                                   void* user_data);
```

One app-level handler (NULL clears it) hears every click on a custom item of an
application menu set with `set_application_menu`, right after that menu's own
`on_click` (which may be NULL), with the id of the window the menu was set for.
That window may have closed: the macOS menu bar keeps the menu of the last
window that set one until another window with a menu becomes key, so this is how
an app with no window left still hears its menu. Context, dock and tray menus
are not reported. UI thread. CEF and WebView implement it (each builds its
application menus with `laufey_common::WrapAppMenuClick`); NULL on the Winit
backends, where the `laufey` crate's `set_app_menu_click_handler` takes the
clicks from the window menus' own callback instead. See
[menus.md](menus.md#application-menu-clicks-for-the-app).

## Scheme request frames, will-navigate, the app's own menu (API ≥ 56)

```c
uint32_t (*scheme_request_frame)(void* backend_data,
                                 laufey_scheme_exchange_t* exchange);
void (*set_will_navigate_handler)(void* backend_data,
                                  laufey_will_navigate_fn handler,
                                  void* user_data);
bool (*answer_will_navigate)(void* backend_data, uint64_t request_id,
                             uint32_t decision);
bool (*set_app_menu)(void* backend_data, laufey_value_t* menu_template,
                     laufey_menu_click_fn on_click, void* on_click_data);
```

`scheme_request_frame` says which frame made a scheme request
(`LAUFEY_FRAME_MAIN` / `_SUB`), from the engine's own record of it: CEF's
`CefFrame`, WKWebView's frame info where the scheme task exposes it.
`LAUFEY_FRAME_UNKNOWN` on WebView2 and WebKitGTK, which do not say. An embedder
can so tell its page from a frame inside it without trusting a header the page
sent. `set_will_navigate_handler` / `answer_will_navigate`: see
[window-management.md](window-management.md#will-navigate-api-56).
`set_app_menu`: see [menus.md](menus.md#the-apps-own-application-menu-api-56);
macOS only (false elsewhere).

## UI-thread tasks (API ≥ 42)

```c
typedef void (*laufey_ui_task_fn)(void* data, bool ran);
void (*dispatch_ui_task)(void* backend_data, laufey_ui_task_fn task, void* data);
bool (*is_ui_thread)(void* backend_data);
```

`post_ui_task` hands a task to the platform's queue (a GCD block, a window
message, a GLib idle source, a CEF task, a Winit user event) and forgets it.
Once the event loop has ended nothing drains that queue, so a runtime thread
waiting for such a task waits forever, and the backend's shutdown, which waits
for the runtime thread, waits with it. `dispatch_ui_task` adds the guarantee:
`task` is called **exactly once**, with `ran == true` on the UI thread (queued
behind the work already posted there, never inline), or with `ran == false` when
the loop has ended or ends before the task ran. The backend answers every
pending task that way on the thread that ends the loop, **before** it calls
`laufey_runtime_shutdown`, and answers later dispatches synchronously. A
headless worker (no loop) answers every dispatch with `ran == false`.

The backends' own synchronous hops ride the same guarantee: an entry point a
runtime thread calls that has to run on the UI thread and answer (a getter such
as `get_window_size`, `is_visible`, `get_screens`, a clipboard read, a dialog)
waits for the UI thread through the same dispatcher. Called after the loop has
ended, or still waiting when it ends, such a call returns at once with its
defaults (`0`, `false`, `NULL`, an empty list) instead of waiting forever. Once
the loop has ended the backend calls `laufey_runtime_shutdown` and waits up to
10 seconds for the runtime's thread to return from `laufey_runtime_start` (5 on
Winit); a runtime still running then is abandoned and the process exits without
it. After `exit_app` it waits only 200 ms: that thread may never return.

`is_ui_thread` is true on the thread that runs those tasks: the process main
thread on macOS (every backend) and for the WebView backends, CEF's `TID_UI`
(the main thread), the Winit event loop's thread. Both are callable from any
thread; the shared implementation is `backend-common/include/laufey_ui_tasks.h`
(`backend-winit-common/src/ui_tasks.rs` for Winit).

In the `laufey` crate: `is_ui_thread()`, `try_run_on_ui_thread(f)` (blocks;
inline on the UI thread; `Err(UiThreadError::Shutdown)` once the loop ended),
`spawn_on_ui_thread(f)` (a future; never blocks), and `run_on_ui_thread(f)`
(littledivy/laufey#79, which now hops through `dispatch_ui_task` on every
platform and panics instead of hanging when the loop has ended). A panic in `f`
is resumed on the caller. Blocking a thread the UI thread is itself waiting for
deadlocks: prefer `spawn_on_ui_thread` from an async runtime.

## Threading

All API calls must happen on the UI thread the backend's event loop runs on,
unless their documentation says otherwise. `post_ui_task` hops onto it from
another thread, and `dispatch_ui_task` (API ≥ 42) does so with an answer
guaranteed even when the app quits. `show_dialog` blocks on the UI thread but
pumps OS events so other windows stay responsive. The API 38 window calls, the
API 39 file dialogs, drag-out and every clipboard call may be made from any
thread; the backend hops itself, and a file dialog resolves through its callback
instead of blocking the caller.
