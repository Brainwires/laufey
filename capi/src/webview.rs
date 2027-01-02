// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

//! Child web views (API 58): a second, native browser view inside a window,
//! laid over the window's page, that loads http(s) sites as a browsing
//! context of its own (no bridge, its own storage partition, none of the
//! window's navigation rules). See `docs/webviews.md`.

use std::ffi::{c_char, c_void, CStr, CString};

use crate::io::take_backend_string;
use crate::{api, ffi, LaufeyBackendApi};

/// What this backend can do with web views ([`webview_capabilities`]).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct WebViewCapabilities(pub u32);

/// The engine that draws a backend's web views.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WebViewEngine {
  Cef,
  WkWebView,
  WebView2,
  WebKitGtk,
}

impl WebViewEngine {
  /// `"cef"`, `"wkwebview"`, `"webview2"` or `"webkitgtk"`.
  pub fn name(&self) -> &'static str {
    match self {
      WebViewEngine::Cef => "cef",
      WebViewEngine::WkWebView => "wkwebview",
      WebViewEngine::WebView2 => "webview2",
      WebViewEngine::WebKitGtk => "webkitgtk",
    }
  }
}

impl WebViewCapabilities {
  fn has(&self, bit: u32) -> bool {
    self.0 & bit != 0
  }
  /// [`create_webview`] works.
  pub fn supported(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_SUPPORTED)
  }
  /// [`WebView::capture`] works.
  pub fn capture(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_CAPTURE)
  }
  /// [`WebView::evaluate`] works.
  pub fn evaluate(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EVALUATE)
  }
  /// Persistent partitions keep their storage across launches (else every
  /// partition is kept in memory).
  pub fn persistent_partitions(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS)
  }
  /// `permissions: "ask"` prompts the user (else it acts as `"deny"`).
  pub fn permission_prompts(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_PERMISSION_PROMPTS)
  }
  /// [`WebView::set_z_order`], [`WebView::raise`] and [`WebView::lower`]
  /// restack the window's views.
  pub fn z_order(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_Z_ORDER)
  }
  /// [`WebView::set_zoom`] / [`WebView::zoom`].
  pub fn zoom(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_ZOOM)
  }
  /// [`WebView::find`] and [`WebViewEventKind::FindResult`].
  pub fn find(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_FIND)
  }
  /// [`WebView::open_devtools`].
  pub fn devtools(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_DEVTOOLS)
  }
  /// [`WebViewEventKind::ContextMenu`] and `context_menu: "app"`.
  pub fn context_menu(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_CONTEXT_MENU)
  }
  /// [`WebView::print`].
  pub fn print(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_PRINT)
  }
  /// `clipboard_read` / `clipboard_write` are applied.
  pub fn clipboard(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_CLIPBOARD)
  }
  /// The app menu's accelerators win over a focused view's page.
  pub fn menu_accelerators(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS)
  }
  /// [`WebViewEventKind::Key`] events with `"forwarded": false` for keydowns
  /// the page did not handle.
  pub fn unhandled_keys(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS)
  }
  /// `forward_keys` / [`WebView::set_forward_keys`].
  pub fn forward_keys(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_FORWARD_KEYS)
  }
  /// [`WebView::blur`] hands the keyboard back to the window's page.
  pub fn blur(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_BLUR)
  }
  /// [`WebViewEventKind::Key`] events with `"type": "keyup"` for each
  /// forwarded keydown's keyup.
  pub fn key_up(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_KEY_UP)
  }
  /// A `forward_keys` entry with a leading `!` (`"!CmdOrCtrl+W"`) is matched
  /// before the app menu's accelerators.
  pub fn forward_keys_before_menu(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU)
  }
  /// The engine, `None` when unsupported.
  /// `downloads: "app"` works: downloads come as
  /// [`WebViewEventKind::Download`] events the app decides
  /// ([`WebView::download_control`]).
  pub fn download_events(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS != 0
  }
  /// [`DownloadAction::Pause`] / [`DownloadAction::Resume`] work.
  pub fn download_pause(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE != 0
  }
  /// `permissions: "app"` works: requests come as
  /// [`WebViewEventKind::PermissionRequest`] events the app answers
  /// ([`WebView::permission_respond`]).
  pub fn permission_requests(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS != 0
  }
  /// A view's page can run WebAuthn with the OS platform authenticator
  /// (Touch ID / iCloud Keychain, Windows Hello) for any relying party.
  pub fn webauthn_platform(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM != 0
  }
  /// A view's page can run WebAuthn with a roaming security key for any
  /// relying party.
  pub fn webauthn_security_key(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY != 0
  }
  /// The app's WebAuthn provider ([`crate::set_webauthn_provider`], API 63)
  /// receives the ceremonies pages start (WebKitGTK, WKWebView on macOS 11+,
  /// WebView2).
  pub fn webauthn_provider(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER != 0
  }
  /// `allow_popups: "window"`: a popup opens in a new window with a view of
  /// its own (laufey 0.14).
  pub fn popup_windows(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS != 0
  }
  /// [`webview_clear_data`] works (API 65).
  pub fn clear_data(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_CLEAR_DATA != 0
  }
  /// The `webview_content_rules_*` functions work (API 66); which actions
  /// are enforced: [`webview_content_rule_actions`].
  pub fn content_blocking(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING != 0
  }
  /// [`WebView::content_blocked_count`] counts (API 66; WebView2 and CEF,
  /// not WKWebView or WebKitGTK).
  pub fn content_blocked_count(&self) -> bool {
    self.0 & ffi::LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT != 0
  }
  pub fn engine(&self) -> Option<WebViewEngine> {
    let raw = (self.0 & ffi::LAUFEY_WEBVIEW_ENGINE_MASK)
      >> ffi::LAUFEY_WEBVIEW_ENGINE_SHIFT;
    match raw {
      ffi::LAUFEY_WEBVIEW_ENGINE_CEF => Some(WebViewEngine::Cef),
      ffi::LAUFEY_WEBVIEW_ENGINE_WKWEBVIEW => Some(WebViewEngine::WkWebView),
      ffi::LAUFEY_WEBVIEW_ENGINE_WEBVIEW2 => Some(WebViewEngine::WebView2),
      ffi::LAUFEY_WEBVIEW_ENGINE_WEBKITGTK => Some(WebViewEngine::WebKitGtk),
      _ => None,
    }
  }
}

/// What this backend can do with web views; nothing on a backend without
/// the entry point (Winit). Any thread.
pub fn webview_capabilities() -> WebViewCapabilities {
  webview_capabilities_with(api())
}

fn webview_capabilities_with(api: &LaufeyBackendApi) -> WebViewCapabilities {
  match api.webview_capabilities {
    Some(f) => WebViewCapabilities(unsafe { f(api.backend_data) }),
    None => WebViewCapabilities(0),
  }
}

/// Extended web view capabilities (API >= 69, [`webview_capabilities_ex`]).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct WebViewCapabilitiesEx(pub u32);

impl WebViewCapabilitiesEx {
  fn has(&self, bit: u32) -> bool {
    self.0 & bit != 0
  }
  pub fn file_url(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_FILE_URL)
  }
  pub fn tls_info(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_TLS_INFO)
  }
  pub fn cert_error(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_CERT_ERROR)
  }
  pub fn process_lifecycle(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_PROCESS_LIFECYCLE)
  }
  pub fn process_responsive(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_PROCESS_RESPONSIVE)
  }
  pub fn process_info(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_PROCESS_INFO)
  }
  pub fn third_party_cookies(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_THIRD_PARTY_COOKIES)
  }
  pub fn gpc_js(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_GPC_JS)
  }
  pub fn gpc_header(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_GPC_HEADER)
  }
  pub fn inspectable(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_INSPECTABLE)
  }
  pub fn print_to_pdf(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_PRINT_TO_PDF)
  }
  pub fn picture_in_picture(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_PICTURE_IN_PICTURE)
  }
  pub fn media_controls(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_MEDIA_CONTROLS)
  }
  pub fn media_session(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_MEDIA_SESSION)
  }
  pub fn cdp_native(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_CDP_NATIVE)
  }
  pub fn extensions(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_EXTENSIONS)
  }
  pub fn suspend(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_SUSPEND)
  }
  pub fn capture_full_page(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_CAPTURE_FULL_PAGE)
  }
  pub fn capture_clip(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_CAPTURE_CLIP)
  }
  pub fn cookies(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_COOKIES)
  }
  pub fn isolated_process(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_ISOLATED_PROCESS)
  }
  pub fn autoplay_policy(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY)
  }
  pub fn background_color(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR)
  }
  pub fn media_playback_suspension(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_MEDIA_PLAYBACK_SUSPENSION)
  }
  pub fn download_url(&self) -> bool {
    self.has(ffi::LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL)
  }
}

/// Extended capabilities for child web views (API >= 69). Any thread.
pub fn webview_capabilities_ex() -> WebViewCapabilitiesEx {
  webview_capabilities_ex_with(api())
}

fn webview_capabilities_ex_with(
  api: &LaufeyBackendApi,
) -> WebViewCapabilitiesEx {
  match api.webview_capabilities_ex {
    Some(f) => WebViewCapabilitiesEx(unsafe { f(api.backend_data) }),
    None => WebViewCapabilitiesEx(0),
  }
}

/// A web view's rectangle: CSS pixels relative to the top-left corner of the
/// window's page area.
#[derive(Debug, Clone, Copy, PartialEq, Default)]
pub struct WebViewBounds {
  pub x: f64,
  pub y: f64,
  pub width: f64,
  pub height: f64,
}

/// [`create_webview`]'s options. `None` takes the backend's default (see
/// `create_webview` in laufey.h); the policy strings are passed through and
/// checked by the backend ([`WebViewError::Invalid`]).
#[derive(Debug, Clone, Default, PartialEq)]
pub struct WebViewOptions {
  /// http(s) only.
  pub url: String,
  pub bounds: WebViewBounds,
  /// Default `"webview:default"`; `"ephemeral"` / `"ephemeral:<name>"` is
  /// kept in memory.
  pub partition: Option<String>,
  /// Default `true`.
  pub visible: Option<bool>,
  /// `"same-view"` (default), `"browser"`, `"deny"` or `"window"` (a popup
  /// opens in a new window with a view of its own, where
  /// [`WebViewCapabilities::popup_windows`]: [`WebViewEventKind::NewWindow`]
  /// `"popup-window"` names both, and the popup view's events come to the
  /// opener's `on_event` with the popup's id).
  pub allow_popups: Option<String>,
  /// `"deny"` (default), `"ask"`, `"browser"` or `"app"` (API 59:
  /// [`WebViewEventKind::Download`] events the app decides, where
  /// [`WebViewCapabilities::download_events`]).
  pub downloads: Option<String>,
  /// `"deny"` (default), `"ask"` or `"app"` (API 59:
  /// [`WebViewEventKind::PermissionRequest`] events the app answers, where
  /// [`WebViewCapabilities::permission_requests`]).
  pub permissions: Option<String>,
  pub user_agent: Option<String>,
  /// `"native"` (default) or `"app"`.
  pub context_menu: Option<String>,
  /// Default `false`.
  pub clipboard_read: Option<bool>,
  /// Default `true` (on a user gesture).
  pub clipboard_write: Option<bool>,
  /// Accelerators (`"CmdOrCtrl+1"`, `"Meta+Shift+L"`; at most 64 of at most
  /// 64 characters) that skip the page and come as
  /// [`WebViewEventKind::Key`] events (`"forwarded": true`; the keyup too
  /// where [`WebViewCapabilities::key_up`]). A leading `!` (`"!CmdOrCtrl+W"`)
  /// matches the entry before the app menu's accelerators.
  pub forward_keys: Option<Vec<String>>,
  /// Runtime per-view DevTools / Web Inspector availability (API >= 69).
  pub inspectable: Option<bool>,
  /// Optional local `file://` URL to load at creation time (API >= 69).
  /// Requires `read_access_url` to be set.
  pub file_url: Option<String>,
  /// Read-access scope (`file://` URL equal to `file_url` or an ancestor
  /// directory) for `file_url` (API >= 69).
  pub read_access_url: Option<String>,
  /// Per-view initial third-party cookie blocking override (API >= 69).
  pub block_third_party_cookies: Option<bool>,
  /// Per-view initial Global Privacy Control override (API >= 69).
  pub global_privacy_control: Option<bool>,
  /// Strict per-tab process isolation (API >= 72): unrelated tabs never share
  /// a web content process (only `window.opener` popups share).
  pub isolated_process: Option<bool>,
  /// Per-view autoplay policy (API >= 73): `"allow"` (default),
  /// `"user-gesture"`, or `"no-audio"`.
  pub autoplay_policy: Option<String>,
  /// Per-view initial background color (API >= 73): `"#rgb"`, `"#rrggbb"`,
  /// `"#rrggbbaa"`, or `"transparent"`.
  pub background_color: Option<String>,
}

/// A JSON array of strings.
fn json_string_array(items: &[String]) -> String {
  let items: Vec<String> = items.iter().map(|s| json_string(s)).collect();
  format!("[{}]", items.join(","))
}

fn json_string(s: &str) -> String {
  let mut out = String::with_capacity(s.len() + 2);
  out.push('"');
  for c in s.chars() {
    match c {
      '"' => out.push_str("\\\""),
      '\\' => out.push_str("\\\\"),
      c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
      c => out.push(c),
    }
  }
  out.push('"');
  out
}

/// A JSON number for `v` (`null` for NaN / infinity, which the backend
/// refuses as invalid).
fn json_number(v: f64) -> String {
  if v.is_finite() {
    format!("{v}")
  } else {
    "null".to_string()
  }
}

impl WebViewOptions {
  fn to_json(&self) -> String {
    let mut parts = vec![
      format!("\"url\":{}", json_string(&self.url)),
      format!("\"x\":{}", json_number(self.bounds.x)),
      format!("\"y\":{}", json_number(self.bounds.y)),
      format!("\"width\":{}", json_number(self.bounds.width)),
      format!("\"height\":{}", json_number(self.bounds.height)),
    ];
    let strings = [
      ("partition", &self.partition),
      ("allowPopups", &self.allow_popups),
      ("downloads", &self.downloads),
      ("permissions", &self.permissions),
      ("userAgent", &self.user_agent),
      ("contextMenu", &self.context_menu),
      ("fileUrl", &self.file_url),
      ("readAccessUrl", &self.read_access_url),
      ("autoplayPolicy", &self.autoplay_policy),
      ("backgroundColor", &self.background_color),
    ];
    for (key, value) in strings {
      if let Some(v) = value {
        parts.push(format!("\"{key}\":{}", json_string(v)));
      }
    }
    for (key, value) in [
      ("visible", self.visible),
      ("clipboardRead", self.clipboard_read),
      ("clipboardWrite", self.clipboard_write),
      ("inspectable", self.inspectable),
      ("blockThirdPartyCookies", self.block_third_party_cookies),
      ("globalPrivacyControl", self.global_privacy_control),
      ("isolatedProcess", self.isolated_process),
    ] {
      if let Some(v) = value {
        parts.push(format!("\"{key}\":{v}"));
      }
    }
    if let Some(keys) = &self.forward_keys {
      parts.push(format!("\"forwardKeys\":{}", json_string_array(keys)));
    }
    format!("{{{}}}", parts.join(","))
  }
}

/// A web view event's kind.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WebViewEventKind {
  Title,
  Url,
  Load,
  Console,
  FocusChange,
  NewWindow,
  Closed,
  FindResult,
  ContextMenu,
  Key,
  /// A download of a view created with `downloads: "app"` (API 59).
  Download,
  /// A permission request of a view created with `permissions: "app"`
  /// (API 59).
  PermissionRequest,
  /// The view's web content / renderer process terminated (API 69).
  ProcessTerminated,
  /// The view's web content / renderer process became unresponsive or
  /// recovered (API 69).
  Responsive,
  /// The view's TLS / security state changed (API 69).
  SecurityChanged,
  /// An interceptable certificate error occurred (API 69).
  CertError,
  /// Media playback / audio / mute / PiP / Now Playing state changed (API 71).
  MediaState,
  /// A native Chrome DevTools Protocol event from the engine (API 71).
  CdpEvent,
  /// A browser extension action or permission event (API 71).
  ExtensionEvent,
  /// An OS hardware media key / Now Playing remote command (API 72).
  MediaCommand,
}

impl WebViewEventKind {
  fn from_raw(kind: i32) -> Option<Self> {
    Some(match kind as u32 {
      ffi::LAUFEY_WEBVIEW_EVENT_TITLE => WebViewEventKind::Title,
      ffi::LAUFEY_WEBVIEW_EVENT_URL => WebViewEventKind::Url,
      ffi::LAUFEY_WEBVIEW_EVENT_LOAD => WebViewEventKind::Load,
      ffi::LAUFEY_WEBVIEW_EVENT_CONSOLE => WebViewEventKind::Console,
      ffi::LAUFEY_WEBVIEW_EVENT_FOCUS => WebViewEventKind::FocusChange,
      ffi::LAUFEY_WEBVIEW_EVENT_NEW_WINDOW => WebViewEventKind::NewWindow,
      ffi::LAUFEY_WEBVIEW_EVENT_CLOSED => WebViewEventKind::Closed,
      ffi::LAUFEY_WEBVIEW_EVENT_FIND_RESULT => WebViewEventKind::FindResult,
      ffi::LAUFEY_WEBVIEW_EVENT_CONTEXT_MENU => WebViewEventKind::ContextMenu,
      ffi::LAUFEY_WEBVIEW_EVENT_KEY => WebViewEventKind::Key,
      ffi::LAUFEY_WEBVIEW_EVENT_DOWNLOAD => WebViewEventKind::Download,
      ffi::LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST => {
        WebViewEventKind::PermissionRequest
      }
      ffi::LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED => {
        WebViewEventKind::ProcessTerminated
      }
      ffi::LAUFEY_WEBVIEW_EVENT_RESPONSIVE => WebViewEventKind::Responsive,
      ffi::LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED => {
        WebViewEventKind::SecurityChanged
      }
      ffi::LAUFEY_WEBVIEW_EVENT_CERT_ERROR => WebViewEventKind::CertError,
      ffi::LAUFEY_WEBVIEW_EVENT_MEDIA_STATE => WebViewEventKind::MediaState,
      ffi::LAUFEY_WEBVIEW_EVENT_CDP_EVENT => WebViewEventKind::CdpEvent,
      ffi::LAUFEY_WEBVIEW_EVENT_EXTENSION_EVENT => {
        WebViewEventKind::ExtensionEvent
      }
      ffi::LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND => WebViewEventKind::MediaCommand,
      _ => return None,
    })
  }

  /// `"title"`, `"url"`, `"load"`, `"console"`, `"focus-change"`,
  /// `"new-window"`, `"closed"`, `"find-result"`, `"context-menu"`,
  /// `"key"`, `"download"`, `"permission-request"`, `"process-terminated"`,
  /// `"responsive"`, `"security-changed"` or `"certificate-error"`.
  pub fn name(&self) -> &'static str {
    match self {
      WebViewEventKind::Title => "title",
      WebViewEventKind::Url => "url",
      WebViewEventKind::Load => "load",
      WebViewEventKind::Console => "console",
      WebViewEventKind::FocusChange => "focus-change",
      WebViewEventKind::NewWindow => "new-window",
      WebViewEventKind::Closed => "closed",
      WebViewEventKind::FindResult => "find-result",
      WebViewEventKind::ContextMenu => "context-menu",
      WebViewEventKind::Key => "key",
      WebViewEventKind::Download => "download",
      WebViewEventKind::PermissionRequest => "permission-request",
      WebViewEventKind::ProcessTerminated => "process-terminated",
      WebViewEventKind::Responsive => "responsive",
      WebViewEventKind::SecurityChanged => "security-changed",
      WebViewEventKind::CertError => "certificate-error",
      WebViewEventKind::MediaState => "media-state",
      WebViewEventKind::CdpEvent => "cdp-event",
      WebViewEventKind::ExtensionEvent => "extension-event",
      WebViewEventKind::MediaCommand => "media-command",
    }
  }
}

/// One web view event; `detail_json` is the event's JSON object (see the
/// event kinds in laufey.h).
#[derive(Debug, Clone, PartialEq)]
pub struct WebViewEvent {
  pub web_view_id: u32,
  pub kind: WebViewEventKind,
  pub detail_json: String,
}

/// Why a web view call was refused.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WebViewError {
  Unsupported,
  NotAllowedUrl,
  Limit,
  NoWindow,
  Invalid,
  Closed,
  Failed,
  NotAllowed,
}

impl WebViewError {
  fn from_status(status: i32) -> Self {
    match status as u32 {
      ffi::LAUFEY_WEBVIEW_UNSUPPORTED => WebViewError::Unsupported,
      ffi::LAUFEY_WEBVIEW_NOT_ALLOWED_URL => WebViewError::NotAllowedUrl,
      ffi::LAUFEY_WEBVIEW_LIMIT => WebViewError::Limit,
      ffi::LAUFEY_WEBVIEW_NO_WINDOW => WebViewError::NoWindow,
      ffi::LAUFEY_WEBVIEW_INVALID => WebViewError::Invalid,
      ffi::LAUFEY_WEBVIEW_CLOSED => WebViewError::Closed,
      ffi::LAUFEY_WEBVIEW_NOT_ALLOWED => WebViewError::NotAllowed,
      _ => WebViewError::Failed,
    }
  }

  /// `"unsupported"`, `"not_allowed_url"`, `"limit"`, `"no_window"`,
  /// `"invalid"`, `"closed"`, `"failed"` or `"not_allowed"`.
  pub fn code(&self) -> &'static str {
    match self {
      WebViewError::Unsupported => "unsupported",
      WebViewError::NotAllowedUrl => "not_allowed_url",
      WebViewError::Limit => "limit",
      WebViewError::NoWindow => "no_window",
      WebViewError::Invalid => "invalid",
      WebViewError::Closed => "closed",
      WebViewError::Failed => "failed",
      WebViewError::NotAllowed => "not_allowed",
    }
  }
}

impl std::fmt::Display for WebViewError {
  fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
    f.write_str(self.code())
  }
}

impl std::error::Error for WebViewError {}

/// A failed [`WebView::evaluate`] / [`WebView::capture`]: `code` is one of
/// [`WebViewError::code`]'s, `"error"` (the script threw) or
/// `"not_serializable"` (no JSON for the value).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WebViewFailure {
  pub code: &'static str,
  pub message: String,
}

fn failure_code(status: i32) -> &'static str {
  match status as u32 {
    ffi::LAUFEY_WEBVIEW_SCRIPT_ERROR => "error",
    ffi::LAUFEY_WEBVIEW_NOT_SERIALIZABLE => "not_serializable",
    _ => WebViewError::from_status(status).code(),
  }
}

/// The image format of [`WebView::capture`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CaptureFormat {
  Png,
  Jpeg,
}

type EventSink = Box<dyn Fn(WebViewEvent) + Send + Sync>;

unsafe extern "C" fn event_trampoline(
  user_data: *mut c_void,
  webview_id: u32,
  kind: i32,
  detail_json: *const c_char,
) {
  if user_data.is_null() {
    return;
  }
  let Some(kind) = WebViewEventKind::from_raw(kind) else {
    return;
  };
  let detail_json = if detail_json.is_null() {
    "{}".to_string()
  } else {
    unsafe { CStr::from_ptr(detail_json) }
      .to_string_lossy()
      .into_owned()
  };
  let event = WebViewEvent {
    web_view_id: webview_id,
    kind,
    detail_json,
  };
  if kind == WebViewEventKind::Closed && !is_popup_closed(&event.detail_json) {
    // SAFETY: the box made in create_webview_with; CLOSED (`{}`) is the last
    // call for the view create_webview made, so the backend never passes
    // `user_data` again. A popup view's CLOSED (`{"openerId":n}`, under
    // allowPopups "window") comes through the same sink and leaves it alone.
    let sink = unsafe { Box::from_raw(user_data as *mut EventSink) };
    sink(event);
  } else {
    // SAFETY: alive until CLOSED.
    let sink = unsafe { &*(user_data as *const EventSink) };
    sink(event);
  }
}

/// A popup view's CLOSED (`{"openerId":n}`): it does not end the sink.
fn is_popup_closed(detail_json: &str) -> bool {
  detail_json.starts_with("{\"openerId\":")
}

/// Create a web view in window `window_id`; `on_event` receives its events
/// (any thread), [`WebViewEventKind::Closed`] last. Any thread.
pub fn create_webview<F>(
  window_id: u32,
  options: &WebViewOptions,
  on_event: F,
) -> Result<WebView, WebViewError>
where
  F: Fn(WebViewEvent) + Send + Sync + 'static,
{
  create_webview_with(api(), window_id, options, on_event)
}

fn create_webview_with<F>(
  api: &LaufeyBackendApi,
  window_id: u32,
  options: &WebViewOptions,
  on_event: F,
) -> Result<WebView, WebViewError>
where
  F: Fn(WebViewEvent) + Send + Sync + 'static,
{
  let Some(f) = api.create_webview else {
    return Err(WebViewError::Unsupported);
  };
  let Ok(json) = CString::new(options.to_json()) else {
    return Err(WebViewError::Invalid);
  };
  let sink: Box<EventSink> = Box::new(Box::new(on_event));
  let user_data = Box::into_raw(sink) as *mut c_void;
  let mut status: i32 = ffi::LAUFEY_WEBVIEW_FAILED as i32;
  let id = unsafe {
    f(
      api.backend_data,
      window_id,
      json.as_ptr(),
      Some(event_trampoline),
      user_data,
      &mut status,
    )
  };
  if id == 0 {
    // SAFETY: no id, so the backend keeps no reference to `user_data`.
    drop(unsafe { Box::from_raw(user_data as *mut EventSink) });
    let status = if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
      ffi::LAUFEY_WEBVIEW_FAILED as i32
    } else {
      status
    };
    return Err(WebViewError::from_status(status));
  }
  Ok(WebView { id })
}

/// A web view, by id. Calls on a closed one are refused (`false`,
/// [`WebViewError::Closed`], `None`).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct WebView {
  id: u32,
}

type EvalCallback = Box<dyn FnOnce(Result<String, WebViewFailure>) + Send>;
type CaptureCallback = Box<dyn FnOnce(Result<Vec<u8>, WebViewFailure>) + Send>;

unsafe extern "C" fn eval_trampoline(
  user_data: *mut c_void,
  status: i32,
  text: *const c_char,
) {
  if user_data.is_null() {
    return;
  }
  // SAFETY: the box made in evaluate_with; the backend fires it once.
  let cb = unsafe { Box::from_raw(user_data as *mut EvalCallback) };
  let text = if text.is_null() {
    String::new()
  } else {
    unsafe { CStr::from_ptr(text) }
      .to_string_lossy()
      .into_owned()
  };
  if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
    cb(Ok(text));
  } else {
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: text,
    }));
  }
}

unsafe extern "C" fn capture_trampoline(
  user_data: *mut c_void,
  status: i32,
  data: *const u8,
  len: usize,
  error: *const c_char,
) {
  if user_data.is_null() {
    return;
  }
  // SAFETY: the box made in capture_with; the backend fires it once.
  let cb = unsafe { Box::from_raw(user_data as *mut CaptureCallback) };
  if status == ffi::LAUFEY_WEBVIEW_OK as i32 && !data.is_null() {
    // SAFETY: the backend's buffer, valid for this call.
    let bytes = unsafe { std::slice::from_raw_parts(data, len) }.to_vec();
    cb(Ok(bytes));
  } else {
    let message = if error.is_null() {
      String::new()
    } else {
      unsafe { CStr::from_ptr(error) }
        .to_string_lossy()
        .into_owned()
    };
    let status = if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
      ffi::LAUFEY_WEBVIEW_FAILED as i32
    } else {
      status
    };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message,
    }));
  }
}

impl WebView {
  /// The web view with this id (as [`WebView::id`] / events report it).
  pub fn from_id(id: u32) -> Self {
    WebView { id }
  }

  pub fn id(&self) -> u32 {
    self.id
  }

  /// Move / resize it. False when closed or for a negative / non-finite
  /// value.
  pub fn set_bounds(&self, bounds: WebViewBounds) -> bool {
    let api = api();
    match api.webview_set_bounds {
      Some(f) => unsafe {
        f(
          api.backend_data,
          self.id,
          bounds.x,
          bounds.y,
          bounds.width,
          bounds.height,
        )
      },
      None => false,
    }
  }

  /// Show or hide it (a hidden view keeps its page).
  pub fn set_visible(&self, visible: bool) -> bool {
    let api = api();
    match api.webview_set_visible {
      Some(f) => unsafe { f(api.backend_data, self.id, visible) },
      None => false,
    }
  }

  /// Load `url` (http(s) only).
  pub fn navigate(&self, url: &str) -> Result<(), WebViewError> {
    navigate_with(api(), self.id, url)
  }

  fn command(&self, command: u32) -> bool {
    let api = api();
    match api.webview_command {
      Some(f) => unsafe { f(api.backend_data, self.id, command as i32) },
      None => false,
    }
  }

  pub fn back(&self) -> bool {
    self.command(ffi::LAUFEY_WEBVIEW_COMMAND_BACK)
  }

  pub fn forward(&self) -> bool {
    self.command(ffi::LAUFEY_WEBVIEW_COMMAND_FORWARD)
  }

  pub fn reload(&self, ignore_cache: bool) -> bool {
    self.command(if ignore_cache {
      ffi::LAUFEY_WEBVIEW_COMMAND_RELOAD_IGNORE_CACHE
    } else {
      ffi::LAUFEY_WEBVIEW_COMMAND_RELOAD
    })
  }

  pub fn stop(&self) -> bool {
    self.command(ffi::LAUFEY_WEBVIEW_COMMAND_STOP)
  }

  /// Give it the keyboard focus.
  pub fn focus(&self) -> bool {
    self.command(ffi::LAUFEY_WEBVIEW_COMMAND_FOCUS)
  }

  /// Hand the keyboard focus back to the window's page, if the view has it,
  /// without activating the app or reordering windows. False where
  /// unsupported ([`WebViewCapabilities::blur`]) or closed.
  pub fn blur(&self) -> bool {
    self.command(ffi::LAUFEY_WEBVIEW_COMMAND_BLUR)
  }

  /// Above every other web view of its window.
  pub fn raise(&self) -> bool {
    self.command(ffi::LAUFEY_WEBVIEW_COMMAND_RAISE)
  }

  /// Below every other web view of its window.
  pub fn lower(&self) -> bool {
    self.command(ffi::LAUFEY_WEBVIEW_COMMAND_LOWER)
  }

  /// Its place among the window's web views (higher is above; equal ones
  /// keep their creation order). False where unsupported or closed.
  pub fn set_z_order(&self, z_order: i32) -> bool {
    let api = api();
    match api.webview_set_z_order {
      Some(f) => unsafe { f(api.backend_data, self.id, z_order) },
      None => false,
    }
  }

  /// Page zoom (1 = 100%, 0.25..5). False where unsupported or closed.
  pub fn set_zoom(&self, factor: f64) -> bool {
    let api = api();
    match api.webview_set_zoom {
      Some(f) => unsafe { f(api.backend_data, self.id, factor) },
      None => false,
    }
  }

  /// The page zoom, `None` when closed or unsupported.
  pub fn zoom(&self) -> Option<f64> {
    let api = api();
    let f = api.webview_get_zoom?;
    let z = unsafe { f(api.backend_data, self.id) };
    (z > 0.0).then_some(z)
  }

  /// Highlight the next (`forward`) or previous match of `text`; a
  /// [`WebViewEventKind::FindResult`] event reports the count.
  pub fn find(&self, text: &str, forward: bool, match_case: bool) -> bool {
    let api = api();
    let (Some(f), Ok(text)) = (api.webview_find, CString::new(text)) else {
      return false;
    };
    let mut flags = 0;
    if forward {
      flags |= ffi::LAUFEY_WEBVIEW_FIND_FORWARD;
    }
    if match_case {
      flags |= ffi::LAUFEY_WEBVIEW_FIND_MATCH_CASE;
    }
    unsafe { f(api.backend_data, self.id, text.as_ptr(), flags) }
  }

  /// Clear the find highlight.
  pub fn stop_find(&self) -> bool {
    let api = api();
    match api.webview_stop_find {
      Some(f) => unsafe { f(api.backend_data, self.id) },
      None => false,
    }
  }

  /// Open the engine's developer tools for this view.
  pub fn open_devtools(&self) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_open_devtools else {
      return Err(WebViewError::Unsupported);
    };
    let status = unsafe { f(api.backend_data, self.id) };
    if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Print the page with the OS print dialog.
  pub fn print(&self) -> bool {
    let api = api();
    match api.webview_print {
      Some(f) => unsafe { f(api.backend_data, self.id) },
      None => false,
    }
  }

  /// Decide or control a download of a view created with
  /// `downloads: "app"` (`id`: the `"id"` of its
  /// [`WebViewEventKind::Download`] events). `Err(Invalid)` for an unknown
  /// or finished download, an action its state does not take or a bad
  /// path; `Err(Unsupported)` where the engine can't.
  pub fn download_control(
    &self,
    id: u32,
    action: DownloadAction<'_>,
  ) -> Result<(), WebViewError> {
    download_control_with(api(), self.id, id, action)
  }

  /// Allow or refuse a permission request of a view created with
  /// `permissions: "app"` (`id`: the `"id"` of its
  /// [`WebViewEventKind::PermissionRequest`] event).
  pub fn permission_respond(
    &self,
    id: u32,
    allow: bool,
  ) -> Result<(), WebViewError> {
    permission_respond_with(api(), self.id, id, allow)
  }

  /// Replace the view's forward keys (`forward_keys`; empty clears them).
  /// False where unsupported, closed, or for an invalid accelerator.
  pub fn set_forward_keys(&self, keys: &[String]) -> bool {
    set_forward_keys_with(api(), self.id, keys)
  }

  /// Its state as JSON (`webview_state` in laufey.h); `None` when closed.
  pub fn state(&self) -> Option<String> {
    let api = api();
    let f = api.webview_state?;
    unsafe { take_backend_string(api, f(api.backend_data, self.id)) }
  }

  /// Run `script` in an isolated world of its page; `callback` gets the
  /// result as JSON, exactly once.
  pub fn evaluate<F>(&self, script: &str, callback: F)
  where
    F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
  {
    evaluate_with(api(), self.id, script, callback)
  }

  /// Capture what it shows; `callback` gets the image, exactly once.
  /// `scale` is output pixels per CSS pixel (`None`: device pixels).
  pub fn capture<F>(
    &self,
    format: CaptureFormat,
    quality: u8,
    scale: Option<f64>,
    callback: F,
  ) where
    F: FnOnce(Result<Vec<u8>, WebViewFailure>) + Send + 'static,
  {
    capture_with(api(), self.id, format, quality, scale, callback)
  }

  /// Load a local `file://` URL with read access restricted to
  /// `read_access_url` (API >= 69).
  pub fn load_file(
    &self,
    file_url: &str,
    read_access_url: &str,
  ) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_load_file else {
      return Err(WebViewError::Unsupported);
    };
    let (Ok(file_c), Ok(root_c)) =
      (CString::new(file_url), CString::new(read_access_url))
    else {
      return Err(WebViewError::Invalid);
    };
    let status =
      unsafe { f(api.backend_data, self.id, file_c.as_ptr(), root_c.as_ptr()) };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Query the view's current TLS / security state as JSON (API >= 69).
  pub fn security_info<F>(&self, callback: F)
  where
    F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_get_security_info else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend does not expose web view security info".into(),
      }));
      return;
    };
    let boxed: Box<EvalCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status =
      unsafe { f(api.backend_data, self.id, Some(eval_trampoline), ud) };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_get_security_info refused".into(),
      }));
    }
  }

  /// Answer a pending [`WebViewEventKind::CertError`] event (API >= 69).
  pub fn cert_error_respond(
    &self,
    request_id: u64,
    allow: bool,
  ) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_cert_error_respond else {
      return Err(WebViewError::Unsupported);
    };
    let status = unsafe {
      f(
        api.backend_data,
        self.id,
        request_id,
        if allow { 1 } else { 0 },
      )
    };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Terminate the view's web content / renderer process (API >= 69).
  pub fn terminate_process(&self) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_terminate_process else {
      return Err(WebViewError::Unsupported);
    };
    let status = unsafe { f(api.backend_data, self.id) };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Query the view's renderer process info (PID / memory bytes) as JSON
  /// (API >= 69).
  pub fn process_info<F>(&self, callback: F)
  where
    F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_get_process_info else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend does not expose web view process info".into(),
      }));
      return;
    };
    let boxed: Box<EvalCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status =
      unsafe { f(api.backend_data, self.id, Some(eval_trampoline), ud) };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_get_process_info refused".into(),
      }));
    }
  }

  /// Toggle runtime DevTools / Web Inspector inspectability for this view
  /// (API >= 69).
  pub fn set_inspectable(&self, inspectable: bool) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_set_inspectable else {
      return Err(WebViewError::Unsupported);
    };
    let status =
      unsafe { f(api.backend_data, self.id, if inspectable { 1 } else { 0 }) };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Whether this view is currently inspectable (API >= 69).
  pub fn is_inspectable(&self) -> Result<bool, WebViewError> {
    let api = api();
    let Some(f) = api.webview_is_inspectable else {
      return Err(WebViewError::Unsupported);
    };
    let res = unsafe { f(api.backend_data, self.id) };
    if res < 0 {
      Err(WebViewError::Closed)
    } else {
      Ok(res != 0)
    }
  }

  /// Render this view's current page to PDF bytes (API >= 69).
  pub fn print_to_pdf<F>(&self, options_json: Option<&str>, callback: F)
  where
    F: FnOnce(Result<Vec<u8>, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_print_to_pdf else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend cannot render web views to PDF".into(),
      }));
      return;
    };
    let Ok(opts) = CString::new(options_json.unwrap_or("{}")) else {
      callback(Err(WebViewFailure {
        code: "invalid",
        message: "options contain a NUL byte".into(),
      }));
      return;
    };
    let boxed: Box<CaptureCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status = unsafe {
      f(
        api.backend_data,
        self.id,
        opts.as_ptr(),
        Some(capture_trampoline),
        ud,
      )
    };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut CaptureCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_print_to_pdf refused".into(),
      }));
    }
  }

  /// Mute or unmute audio in this web view (API >= 71).
  pub fn set_muted(&self, muted: bool) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_set_muted else {
      return Err(WebViewError::Unsupported);
    };
    let status =
      unsafe { f(api.backend_data, self.id, if muted { 1 } else { 0 }) };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Whether this web view is currently muted (API >= 71).
  pub fn is_muted(&self) -> Result<bool, WebViewError> {
    let api = api();
    let Some(f) = api.webview_is_muted else {
      return Err(WebViewError::Unsupported);
    };
    let res = unsafe { f(api.backend_data, self.id) };
    if res < 0 {
      Err(WebViewError::Closed)
    } else {
      Ok(res != 0)
    }
  }

  /// Toggle Picture-in-Picture on this web view (API >= 71). Callback receives
  /// JSON `{"pip": bool}`.
  pub fn toggle_pip<F>(&self, callback: F)
  where
    F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_toggle_pip else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend does not support Picture-in-Picture".into(),
      }));
      return;
    };
    let boxed: Box<EvalCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status =
      unsafe { f(api.backend_data, self.id, Some(eval_trampoline), ud) };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_toggle_pip refused".into(),
      }));
    }
  }

  /// Query current media state of this web view (API >= 71).
  pub fn get_media_state<F>(&self, callback: F)
  where
    F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_get_media_state else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend does not support web view media state".into(),
      }));
      return;
    };
    let boxed: Box<EvalCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status =
      unsafe { f(api.backend_data, self.id, Some(eval_trampoline), ud) };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_get_media_state refused".into(),
      }));
    }
  }

  /// Send a native Chrome DevTools Protocol command to this web view
  /// (WebView2 / CEF, API >= 71).
  pub fn cdp_send<F>(&self, method: &str, params_json: &str, callback: F)
  where
    F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_cdp_send else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend does not support native CDP".into(),
      }));
      return;
    };
    let (Ok(method_c), Ok(params_c)) =
      (CString::new(method), CString::new(params_json))
    else {
      callback(Err(WebViewFailure {
        code: "invalid",
        message: "method or params contain a NUL byte".into(),
      }));
      return;
    };
    let boxed: Box<EvalCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status = unsafe {
      f(
        api.backend_data,
        self.id,
        method_c.as_ptr(),
        params_c.as_ptr(),
        Some(eval_trampoline),
        ud,
      )
    };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_cdp_send refused".into(),
      }));
    }
  }

  /// Subscribe to a native CDP event on this web view (API >= 71).
  pub fn cdp_subscribe(&self, event_name: &str) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_cdp_subscribe else {
      return Err(WebViewError::Unsupported);
    };
    let Ok(ev_c) = CString::new(event_name) else {
      return Err(WebViewError::Invalid);
    };
    let status = unsafe { f(api.backend_data, self.id, ev_c.as_ptr()) };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Unsubscribe from a native CDP event on this web view (API >= 71).
  pub fn cdp_unsubscribe(&self, event_name: &str) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_cdp_unsubscribe else {
      return Err(WebViewError::Unsupported);
    };
    let Ok(ev_c) = CString::new(event_name) else {
      return Err(WebViewError::Invalid);
    };
    let status = unsafe { f(api.backend_data, self.id, ev_c.as_ptr()) };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Suspend (`suspended == true`) or resume this web view (API >= 72).
  /// Callback receives JSON `{"suspended": bool}`.
  pub fn set_suspended<F>(&self, suspended: bool, callback: F)
  where
    F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_set_suspended else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend does not support tab suspension".into(),
      }));
      return;
    };
    let boxed: Box<EvalCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status = unsafe {
      f(
        api.backend_data,
        self.id,
        if suspended { 1 } else { 0 },
        Some(eval_trampoline),
        ud,
      )
    };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_set_suspended refused".into(),
      }));
    }
  }

  /// Whether this web view is currently suspended (API >= 72).
  pub fn is_suspended(&self) -> Result<bool, WebViewError> {
    let api = api();
    let Some(f) = api.webview_is_suspended else {
      return Err(WebViewError::Unsupported);
    };
    let res = unsafe { f(api.backend_data, self.id) };
    if res < 0 {
      Err(WebViewError::Closed)
    } else {
      Ok(res != 0)
    }
  }

  /// Extended screenshot capture (`options_json`: `format`, `quality`,
  /// `scale`, `fullPage`, `clip`) (API >= 72).
  pub fn capture_ex<F>(&self, options_json: Option<&str>, callback: F)
  where
    F: FnOnce(Result<Vec<u8>, WebViewFailure>) + Send + 'static,
  {
    let api = api();
    let Some(f) = api.webview_capture_ex else {
      callback(Err(WebViewFailure {
        code: "unsupported",
        message: "this backend does not support extended capture".into(),
      }));
      return;
    };
    let Ok(opts) = CString::new(options_json.unwrap_or("{}")) else {
      callback(Err(WebViewFailure {
        code: "invalid",
        message: "capture options contain a NUL byte".into(),
      }));
      return;
    };
    let boxed: Box<CaptureCallback> = Box::new(Box::new(callback));
    let ud = Box::into_raw(boxed) as *mut c_void;
    let status = unsafe {
      f(
        api.backend_data,
        self.id,
        opts.as_ptr(),
        Some(capture_trampoline),
        ud,
      )
    };
    if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
      let cb = unsafe { Box::from_raw(ud as *mut CaptureCallback) };
      cb(Err(WebViewFailure {
        code: failure_code(status),
        message: "webview_capture_ex refused".into(),
      }));
    }
  }

  /// Updates OS Now Playing metadata / playback state for this web view
  /// (API >= 72). Pass `None` (or `"{\"active\":false}"`) to clear.
  pub fn set_now_playing(
    &self,
    metadata_json: Option<&str>,
  ) -> Result<(), WebViewError> {
    let api = api();
    let Some(f) = api.webview_set_now_playing else {
      return Err(WebViewError::Unsupported);
    };
    let meta_c = match metadata_json {
      Some(s) => Some(CString::new(s).map_err(|_| WebViewError::Invalid)?),
      None => None,
    };
    let ptr = meta_c
      .as_ref()
      .map(|c| c.as_ptr())
      .unwrap_or(std::ptr::null());
    let status = unsafe { f(api.backend_data, self.id, ptr) };
    if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
      Ok(())
    } else {
      Err(WebViewError::from_status(status))
    }
  }

  /// Pause all active media playback in this web view without suspending
  /// future playback (API >= 73).
  pub fn pause_all_media_playback(&self) -> Result<(), WebViewError> {
    pause_all_media_playback_with(api(), self.id)
  }

  /// Suspend (`suspended == true`) or resume (`suspended == false`) all media
  /// playback in this web view (API >= 73).
  pub fn set_media_playback_suspended(
    &self,
    suspended: bool,
  ) -> Result<(), WebViewError> {
    set_media_playback_suspended_with(api(), self.id, suspended)
  }

  /// Initiates a programmatic download of `url` through this web view's
  /// download pipeline (API >= 74).
  pub fn download_url(
    &self,
    url: &str,
    options_json: Option<&str>,
  ) -> Result<(), WebViewError> {
    webview_download_url_with(api(), self.id, url, options_json)
  }

  /// Close it ([`WebViewEventKind::Closed`] follows). False when already
  /// closed.
  pub fn close(&self) -> bool {
    let api = api();
    match api.webview_close {
      Some(f) => unsafe { f(api.backend_data, self.id) },
      None => false,
    }
  }
}

fn pause_all_media_playback_with(
  api: &LaufeyBackendApi,
  id: u32,
) -> Result<(), WebViewError> {
  let Some(f) = api.webview_pause_all_media_playback else {
    return Err(WebViewError::Unsupported);
  };
  let status = unsafe { f(api.backend_data, id) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

fn set_media_playback_suspended_with(
  api: &LaufeyBackendApi,
  id: u32,
  suspended: bool,
) -> Result<(), WebViewError> {
  let Some(f) = api.webview_set_media_playback_suspended else {
    return Err(WebViewError::Unsupported);
  };
  let status =
    unsafe { f(api.backend_data, id, if suspended { 1 } else { 0 }) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

/// Initiates a programmatic download of `url` through top-level window
/// `window_id`'s existing download pipeline (API >= 74).
pub fn window_download_url(
  window_id: u32,
  url: &str,
  options_json: Option<&str>,
) -> Result<(), WebViewError> {
  window_download_url_with(api(), window_id, url, options_json)
}

impl crate::Window {
  /// Initiates a programmatic download of `url` through this window's existing
  /// download pipeline (API >= 74).
  pub fn download_url(
    &self,
    url: &str,
    options_json: Option<&str>,
  ) -> Result<(), WebViewError> {
    window_download_url_with(api(), self.id(), url, options_json)
  }
}

fn window_download_url_with(
  api: &LaufeyBackendApi,
  window_id: u32,
  url: &str,
  options_json: Option<&str>,
) -> Result<(), WebViewError> {
  let Some(f) = api.window_download_url else {
    return Err(WebViewError::Unsupported);
  };
  let url_c = CString::new(url).map_err(|_| WebViewError::Invalid)?;
  let opts_c = match options_json {
    Some(s) => Some(CString::new(s).map_err(|_| WebViewError::Invalid)?),
    None => None,
  };
  let opts_ptr = opts_c
    .as_ref()
    .map(|c| c.as_ptr())
    .unwrap_or(std::ptr::null());
  let status =
    unsafe { f(api.backend_data, window_id, url_c.as_ptr(), opts_ptr) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

fn webview_download_url_with(
  api: &LaufeyBackendApi,
  webview_id: u32,
  url: &str,
  options_json: Option<&str>,
) -> Result<(), WebViewError> {
  let Some(f) = api.webview_download_url else {
    return Err(WebViewError::Unsupported);
  };
  let url_c = CString::new(url).map_err(|_| WebViewError::Invalid)?;
  let opts_c = match options_json {
    Some(s) => Some(CString::new(s).map_err(|_| WebViewError::Invalid)?),
    None => None,
  };
  let opts_ptr = opts_c
    .as_ref()
    .map(|c| c.as_ptr())
    .unwrap_or(std::ptr::null());
  let status =
    unsafe { f(api.backend_data, webview_id, url_c.as_ptr(), opts_ptr) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

/// What [`WebView::download_control`] does to a download.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DownloadAction<'a> {
  /// Answer a requested download: write it to this absolute path (an
  /// existing regular file is replaced; its directory must exist).
  Save(&'a str),
  /// Answer a requested download with the OS save panel.
  SaveAs,
  /// Cancel it (any state before its last event).
  Cancel,
  /// Pause a progressing download
  /// ([`WebViewCapabilities::download_pause`]).
  Pause,
  /// Resume a paused download, or an interrupted one that can resume.
  Resume,
}

fn download_control_with(
  api: &LaufeyBackendApi,
  view: u32,
  id: u32,
  action: DownloadAction<'_>,
) -> Result<(), WebViewError> {
  let Some(f) = api.webview_download_control else {
    return Err(WebViewError::Unsupported);
  };
  let (code, path) = match action {
    DownloadAction::Save(path) => {
      let Ok(path) = CString::new(path) else {
        return Err(WebViewError::Invalid);
      };
      (ffi::LAUFEY_WEBVIEW_DOWNLOAD_SAVE, Some(path))
    }
    DownloadAction::SaveAs => (ffi::LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS, None),
    DownloadAction::Cancel => (ffi::LAUFEY_WEBVIEW_DOWNLOAD_CANCEL, None),
    DownloadAction::Pause => (ffi::LAUFEY_WEBVIEW_DOWNLOAD_PAUSE, None),
    DownloadAction::Resume => (ffi::LAUFEY_WEBVIEW_DOWNLOAD_RESUME, None),
  };
  let path_ptr = path.as_ref().map_or(std::ptr::null(), |p| p.as_ptr());
  let status = unsafe { f(api.backend_data, view, id, code as i32, path_ptr) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

fn permission_respond_with(
  api: &LaufeyBackendApi,
  view: u32,
  id: u32,
  allow: bool,
) -> Result<(), WebViewError> {
  let Some(f) = api.webview_permission_respond else {
    return Err(WebViewError::Unsupported);
  };
  let status = unsafe { f(api.backend_data, view, id, allow) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

fn set_forward_keys_with(
  api: &LaufeyBackendApi,
  id: u32,
  keys: &[String],
) -> bool {
  let (Some(f), Ok(json)) = (
    api.webview_set_forward_keys,
    CString::new(json_string_array(keys)),
  ) else {
    return false;
  };
  unsafe { f(api.backend_data, id, json.as_ptr()) }
}

fn navigate_with(
  api: &LaufeyBackendApi,
  id: u32,
  url: &str,
) -> Result<(), WebViewError> {
  let Some(f) = api.webview_navigate else {
    return Err(WebViewError::Unsupported);
  };
  let Ok(url) = CString::new(url) else {
    return Err(WebViewError::NotAllowedUrl);
  };
  let status = unsafe { f(api.backend_data, id, url.as_ptr()) };
  if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

fn evaluate_with<F>(api: &LaufeyBackendApi, id: u32, script: &str, callback: F)
where
  F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
{
  let Some(f) = api.webview_evaluate else {
    callback(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend has no web views".into(),
    }));
    return;
  };
  let Ok(script) = CString::new(script) else {
    callback(Err(WebViewFailure {
      code: "invalid",
      message: "the script contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> = Box::new(Box::new(callback));
  unsafe {
    f(
      api.backend_data,
      id,
      script.as_ptr(),
      Some(eval_trampoline),
      Box::into_raw(boxed) as *mut c_void,
    )
  };
}

fn capture_with<F>(
  api: &LaufeyBackendApi,
  id: u32,
  format: CaptureFormat,
  quality: u8,
  scale: Option<f64>,
  callback: F,
) where
  F: FnOnce(Result<Vec<u8>, WebViewFailure>) + Send + 'static,
{
  let Some(f) = api.webview_capture else {
    callback(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend has no web views".into(),
    }));
    return;
  };
  let format = match format {
    CaptureFormat::Png => ffi::LAUFEY_WEBVIEW_CAPTURE_PNG,
    CaptureFormat::Jpeg => ffi::LAUFEY_WEBVIEW_CAPTURE_JPEG,
  };
  let boxed: Box<CaptureCallback> = Box::new(Box::new(callback));
  unsafe {
    f(
      api.backend_data,
      id,
      format as i32,
      quality.min(100) as i32,
      scale.filter(|s| s.is_finite() && *s > 0.0).unwrap_or(0.0),
      Some(capture_trampoline),
      Box::into_raw(boxed) as *mut c_void,
    )
  };
}

/// Kinds of browsing data [`webview_clear_data`] clears
/// (`LAUFEY_WEBVIEW_CLEAR_*`); combine them with `|`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Hash)]
pub struct ClearDataKinds(pub u32);

impl ClearDataKinds {
  pub const COOKIES: Self = Self(ffi::LAUFEY_WEBVIEW_CLEAR_COOKIES);
  /// The HTTP cache and the engine's other caches of fetched resources.
  pub const CACHE: Self = Self(ffi::LAUFEY_WEBVIEW_CLEAR_CACHE);
  /// localStorage, sessionStorage, IndexedDB, Web SQL, the file system /
  /// OPFS and the engine's other site storage.
  pub const STORAGE: Self = Self(ffi::LAUFEY_WEBVIEW_CLEAR_STORAGE);
  /// Service worker registrations and Cache Storage.
  pub const SERVICE_WORKERS: Self =
    Self(ffi::LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS);
  /// The browsing history the engine keeps (never a live view's back /
  /// forward list).
  pub const HISTORY: Self = Self(ffi::LAUFEY_WEBVIEW_CLEAR_HISTORY);
  /// Saved passwords and form autofill, where the engine stores them.
  pub const PASSWORDS: Self = Self(ffi::LAUFEY_WEBVIEW_CLEAR_PASSWORDS);
  pub const ALL: Self = Self(ffi::LAUFEY_WEBVIEW_CLEAR_ALL);

  pub fn is_empty(self) -> bool {
    self.0 == 0
  }
  /// Whether every kind of `other` is in `self`.
  pub fn contains(self, other: Self) -> bool {
    self.0 & other.0 == other.0
  }
}

impl std::ops::BitOr for ClearDataKinds {
  type Output = Self;
  fn bitor(self, rhs: Self) -> Self {
    Self(self.0 | rhs.0)
  }
}

impl std::ops::BitOrAssign for ClearDataKinds {
  fn bitor_assign(&mut self, rhs: Self) {
    self.0 |= rhs.0;
  }
}

/// [`webview_clear_data`]'s answer: every requested kind but `unsupported`
/// was cleared; `reason` says why those weren't (`None` when all were).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ClearDataOutcome {
  pub unsupported: ClearDataKinds,
  pub reason: Option<String>,
}

type ClearCallback =
  Box<dyn FnOnce(Result<ClearDataOutcome, WebViewFailure>) + Send>;

unsafe extern "C" fn clear_trampoline(
  user_data: *mut c_void,
  status: i32,
  unsupported: u32,
  reason: *const c_char,
) {
  if user_data.is_null() {
    return;
  }
  // SAFETY: the box made in webview_clear_data_with; the backend fires it
  // once.
  let cb = unsafe { Box::from_raw(user_data as *mut ClearCallback) };
  let reason = (!reason.is_null()).then(|| {
    unsafe { CStr::from_ptr(reason) }
      .to_string_lossy()
      .into_owned()
  });
  match status as u32 {
    ffi::LAUFEY_WEBVIEW_OK => cb(Ok(ClearDataOutcome {
      unsupported: ClearDataKinds(0),
      reason: None,
    })),
    ffi::LAUFEY_WEBVIEW_UNSUPPORTED if unsupported != 0 => {
      cb(Ok(ClearDataOutcome {
        unsupported: ClearDataKinds(unsupported),
        reason,
      }))
    }
    _ => cb(Err(WebViewFailure {
      code: failure_code(status),
      message: reason.unwrap_or_default(),
    })),
  }
}

/// Sets the privacy policy (`{"blockThirdPartyCookies"?: bool,
/// "globalPrivacyControl"?: bool}`) for web view partition `partition`
/// (`None`: `"webview:default"`) (API >= 69).
pub fn webview_set_privacy_policy<F>(
  partition: Option<&str>,
  policy_json: &str,
  done: F,
) where
  F: FnOnce(Result<(), WebViewFailure>) + Send + 'static,
{
  let api = api();
  let Some(f) = api.webview_set_privacy_policy else {
    done(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend does not support web view privacy policies".into(),
    }));
    return;
  };
  let (Ok(part_c), Ok(pol_c)) = (
    CString::new(partition.unwrap_or("")),
    CString::new(policy_json),
  ) else {
    done(Err(WebViewFailure {
      code: "invalid",
      message: "partition or policy contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> = Box::new(Box::new(move |res| {
    done(res.map(|_| ()));
  }));
  let ud = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      part_c.as_ptr(),
      pol_c.as_ptr(),
      Some(eval_trampoline),
      ud,
    )
  };
  if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
    let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: "webview_set_privacy_policy refused".into(),
    }));
  }
}

/// Loads an unpacked WebExtension directory `path` into `partition` (API >= 71).
pub fn webview_extension_load<F>(partition: Option<&str>, path: &str, done: F)
where
  F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
{
  let api = api();
  let Some(f) = api.webview_extension_load else {
    done(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend does not support browser extensions".into(),
    }));
    return;
  };
  let (Ok(part_c), Ok(path_c)) =
    (CString::new(partition.unwrap_or("")), CString::new(path))
  else {
    done(Err(WebViewFailure {
      code: "invalid",
      message: "partition or path contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> = Box::new(Box::new(done));
  let ud = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      part_c.as_ptr(),
      path_c.as_ptr(),
      Some(eval_trampoline),
      ud,
    )
  };
  if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
    let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: "webview_extension_load refused".into(),
    }));
  }
}

/// Lists loaded WebExtensions in `partition` as JSON array (API >= 71).
pub fn webview_extension_list<F>(partition: Option<&str>, done: F)
where
  F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
{
  let api = api();
  let Some(f) = api.webview_extension_list else {
    done(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend does not support browser extensions".into(),
    }));
    return;
  };
  let Ok(part_c) = CString::new(partition.unwrap_or("")) else {
    done(Err(WebViewFailure {
      code: "invalid",
      message: "partition contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> = Box::new(Box::new(done));
  let ud = Box::into_raw(boxed) as *mut c_void;
  let status =
    unsafe { f(api.backend_data, part_c.as_ptr(), Some(eval_trampoline), ud) };
  if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
    let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: "webview_extension_list refused".into(),
    }));
  }
}

/// Enables or disables an extension by `extension_id` in `partition` (API >= 71).
pub fn webview_extension_set_enabled<F>(
  partition: Option<&str>,
  extension_id: &str,
  enabled: bool,
  done: F,
) where
  F: FnOnce(Result<(), WebViewFailure>) + Send + 'static,
{
  let api = api();
  let Some(f) = api.webview_extension_set_enabled else {
    done(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend does not support browser extensions".into(),
    }));
    return;
  };
  let (Ok(part_c), Ok(id_c)) = (
    CString::new(partition.unwrap_or("")),
    CString::new(extension_id),
  ) else {
    done(Err(WebViewFailure {
      code: "invalid",
      message: "partition or extension id contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> =
    Box::new(Box::new(move |res| done(res.map(|_| ()))));
  let ud = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      part_c.as_ptr(),
      id_c.as_ptr(),
      if enabled { 1 } else { 0 },
      Some(eval_trampoline),
      ud,
    )
  };
  if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
    let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: "webview_extension_set_enabled refused".into(),
    }));
  }
}

/// Removes an extension by `extension_id` from `partition` (API >= 71).
pub fn webview_extension_remove<F>(
  partition: Option<&str>,
  extension_id: &str,
  done: F,
) where
  F: FnOnce(Result<(), WebViewFailure>) + Send + 'static,
{
  let api = api();
  let Some(f) = api.webview_extension_remove else {
    done(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend does not support browser extensions".into(),
    }));
    return;
  };
  let (Ok(part_c), Ok(id_c)) = (
    CString::new(partition.unwrap_or("")),
    CString::new(extension_id),
  ) else {
    done(Err(WebViewFailure {
      code: "invalid",
      message: "partition or extension id contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> =
    Box::new(Box::new(move |res| done(res.map(|_| ()))));
  let ud = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      part_c.as_ptr(),
      id_c.as_ptr(),
      Some(eval_trampoline),
      ud,
    )
  };
  if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
    let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: "webview_extension_remove refused".into(),
    }));
  }
}

/// Opens an extension's action popup anchored to `webview_id` (API >= 71).
pub fn webview_extension_open_popup(
  partition: Option<&str>,
  extension_id: &str,
  webview_id: u32,
) -> Result<(), WebViewError> {
  let api = api();
  let Some(f) = api.webview_extension_open_popup else {
    return Err(WebViewError::Unsupported);
  };
  let (Ok(part_c), Ok(id_c)) = (
    CString::new(partition.unwrap_or("")),
    CString::new(extension_id),
  ) else {
    return Err(WebViewError::Invalid);
  };
  let status =
    unsafe { f(api.backend_data, part_c.as_ptr(), id_c.as_ptr(), webview_id) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

/// Answers a pending extension permission prompt `request_id` (API >= 71).
pub fn webview_extension_respond_permission(
  request_id: u64,
  allow: bool,
) -> Result<(), WebViewError> {
  let api = api();
  let Some(f) = api.webview_extension_respond_permission else {
    return Err(WebViewError::Unsupported);
  };
  let status =
    unsafe { f(api.backend_data, request_id, if allow { 1 } else { 0 }) };
  if status as u32 == ffi::LAUFEY_WEBVIEW_OK {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

/// Lists cookies in `partition` (`None`: `"webview:default"`), optionally
/// filtered to `domain`, returning a JSON array (API >= 72).
pub fn webview_list_cookies<F>(
  partition: Option<&str>,
  domain: Option<&str>,
  done: F,
) where
  F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
{
  let api = api();
  let Some(f) = api.webview_list_cookies else {
    done(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend does not support cookie inspection".into(),
    }));
    return;
  };
  let (Ok(part_c), Ok(dom_c)) = (
    CString::new(partition.unwrap_or("")),
    CString::new(domain.unwrap_or("")),
  ) else {
    done(Err(WebViewFailure {
      code: "invalid",
      message: "partition or domain contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> = Box::new(Box::new(done));
  let ud = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      part_c.as_ptr(),
      dom_c.as_ptr(),
      Some(eval_trampoline),
      ud,
    )
  };
  if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
    let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: "webview_list_cookies refused".into(),
    }));
  }
}

/// Deletes matching cookie(s) in `partition` (`cookie_json`:
/// `{"name": string, "domain": string, "path"?: string}`). Callback receives
/// JSON `{"deleted": number}` (API >= 72).
pub fn webview_delete_cookie<F>(
  partition: Option<&str>,
  cookie_json: &str,
  done: F,
) where
  F: FnOnce(Result<String, WebViewFailure>) + Send + 'static,
{
  let api = api();
  let Some(f) = api.webview_delete_cookie else {
    done(Err(WebViewFailure {
      code: "unsupported",
      message: "this backend does not support cookie deletion".into(),
    }));
    return;
  };
  let (Ok(part_c), Ok(cookie_c)) = (
    CString::new(partition.unwrap_or("")),
    CString::new(cookie_json),
  ) else {
    done(Err(WebViewFailure {
      code: "invalid",
      message: "partition or cookie descriptor contains a NUL byte".into(),
    }));
    return;
  };
  let boxed: Box<EvalCallback> = Box::new(Box::new(done));
  let ud = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      part_c.as_ptr(),
      cookie_c.as_ptr(),
      Some(eval_trampoline),
      ud,
    )
  };
  if status as u32 != ffi::LAUFEY_WEBVIEW_OK {
    let cb = unsafe { Box::from_raw(ud as *mut EvalCallback) };
    cb(Err(WebViewFailure {
      code: failure_code(status),
      message: "webview_delete_cookie refused".into(),
    }));
  }
}

/// Clears `kinds` of web view partition `partition` (`None`: the default,
/// `"webview:default"`), whether or not a view of it is open. `since`:
/// only what was stored or changed from then on (`None`: everything).
/// `done` runs exactly once, on any thread: `Ok` with the kinds this engine
/// could not clear (and why), or a [`WebViewFailure`] (`"invalid"`: a bad
/// partition name or no kinds; `"unsupported"`: no web views here, see
/// [`WebViewCapabilities::clear_data`]; `"failed"`: the engine failed). A
/// view of the partition keeps its page: reload it to see the cleared
/// state. See docs/webviews.md ("Clearing browsing data").
pub fn webview_clear_data<F>(
  partition: Option<&str>,
  kinds: ClearDataKinds,
  since: Option<std::time::SystemTime>,
  done: F,
) where
  F: FnOnce(Result<ClearDataOutcome, WebViewFailure>) + Send + 'static,
{
  webview_clear_data_with(api(), partition, kinds, since, done)
}

fn since_millis(since: Option<std::time::SystemTime>) -> i64 {
  since
    .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
    .map(|d| d.as_millis().min(i64::MAX as u128) as i64)
    .unwrap_or(0)
}

fn webview_clear_data_with<F>(
  api: &LaufeyBackendApi,
  partition: Option<&str>,
  kinds: ClearDataKinds,
  since: Option<std::time::SystemTime>,
  done: F,
) where
  F: FnOnce(Result<ClearDataOutcome, WebViewFailure>) + Send + 'static,
{
  let fail = |code: &'static str, message: &str| WebViewFailure {
    code,
    message: message.into(),
  };
  let Some(f) = api.webview_clear_data else {
    done(Err(fail(
      "unsupported",
      "this backend can't clear web view data",
    )));
    return;
  };
  let Ok(name) = CString::new(partition.unwrap_or("")) else {
    done(Err(fail("invalid", "the partition contains a NUL byte")));
    return;
  };
  let boxed: Box<ClearCallback> = Box::new(Box::new(done));
  let user_data = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      name.as_ptr(),
      kinds.0,
      since_millis(since),
      Some(clear_trampoline),
      user_data,
    )
  };
  if status != ffi::LAUFEY_WEBVIEW_OK as i32 {
    // Refused: the backend never calls `done`, so the box is still ours.
    let cb = unsafe { Box::from_raw(user_data as *mut ClearCallback) };
    let message = if status == ffi::LAUFEY_WEBVIEW_INVALID as i32 {
      "a bad partition name, no kinds or unknown ones"
    } else {
      "this backend can't clear web view data"
    };
    cb(Err(fail(failure_code(status), message)));
  }
}

// --- Content blocking (API 66) ---------------------------------------------

/// Content rule actions (`LAUFEY_CONTENT_RULE_*`); combine them with `|`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Hash)]
pub struct ContentRuleActions(pub u32);

impl ContentRuleActions {
  /// `"block"`.
  pub const BLOCK: Self = Self(ffi::LAUFEY_CONTENT_RULE_BLOCK);
  /// `"block-cookies"`.
  pub const BLOCK_COOKIES: Self = Self(ffi::LAUFEY_CONTENT_RULE_BLOCK_COOKIES);
  /// `"css-display-none"`.
  pub const CSS_DISPLAY_NONE: Self =
    Self(ffi::LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE);
  /// `"ignore-previous-rules"`.
  pub const IGNORE_PREVIOUS_RULES: Self =
    Self(ffi::LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES);
  /// `"make-https"`.
  pub const MAKE_HTTPS: Self = Self(ffi::LAUFEY_CONTENT_RULE_MAKE_HTTPS);
  pub const ALL: Self = Self(ffi::LAUFEY_CONTENT_RULE_ALL);

  pub fn is_empty(self) -> bool {
    self.0 == 0
  }
  /// Whether every action of `other` is in `self`.
  pub fn contains(self, other: Self) -> bool {
    self.0 & other.0 == other.0
  }
}

impl std::ops::BitOr for ContentRuleActions {
  type Output = Self;
  fn bitor(self, rhs: Self) -> Self {
    Self(self.0 | rhs.0)
  }
}

/// A content rule list call that failed: `code` is [`WebViewError::code`]'s
/// (`"invalid"`, `"limit"`, `"unsupported"`, `"failed"`), `rule_index` the
/// rule at fault when the list was refused because of one.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ContentRulesError {
  pub code: &'static str,
  pub rule_index: Option<usize>,
  pub message: String,
}

/// The `LAUFEY_CONTENT_RULE_*` actions this backend's engine enforces
/// (empty: none, or no content blocking).
pub fn webview_content_rule_actions() -> ContentRuleActions {
  content_rule_actions_with(api())
}

fn content_rule_actions_with(api: &LaufeyBackendApi) -> ContentRuleActions {
  match api.webview_content_rule_actions {
    Some(f) => ContentRuleActions(unsafe { f(api.backend_data) }),
    None => ContentRuleActions(0),
  }
}

type ContentRulesCallback =
  Box<dyn FnOnce(Result<ContentRuleActions, ContentRulesError>) + Send>;

unsafe extern "C" fn content_rules_trampoline(
  user_data: *mut c_void,
  status: i32,
  rule_index: i64,
  unenforced: u32,
  error: *const c_char,
) {
  if user_data.is_null() {
    return;
  }
  // SAFETY: the box made in content_rules_call; the backend fires it once.
  let cb = unsafe { Box::from_raw(user_data as *mut ContentRulesCallback) };
  if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
    cb(Ok(ContentRuleActions(unenforced)));
    return;
  }
  let message = if error.is_null() {
    String::new()
  } else {
    unsafe { CStr::from_ptr(error) }
      .to_string_lossy()
      .into_owned()
  };
  cb(Err(ContentRulesError {
    code: failure_code(status),
    rule_index: usize::try_from(rule_index).ok(),
    message,
  }));
}

fn content_rules_error(code: &'static str, message: &str) -> ContentRulesError {
  ContentRulesError {
    code,
    rule_index: None,
    message: message.into(),
  }
}

/// Compiles `json` (a Safari content-blocker rule list) and installs it as
/// `identifier`, replacing a list of that name. `done` runs exactly once, on
/// any thread: `Ok` with the actions the list uses that this engine does not
/// enforce (kept, without effect), or a [`ContentRulesError`] (`"invalid"`
/// with the rule at fault, `"limit"`, `"unsupported"`, `"failed"`). See
/// docs/webviews.md ("Content blocking").
pub fn webview_content_rules_add<F>(identifier: &str, json: &str, done: F)
where
  F: FnOnce(Result<ContentRuleActions, ContentRulesError>) + Send + 'static,
{
  content_rules_add_with(api(), identifier, json, done)
}

fn content_rules_add_with<F>(
  api: &LaufeyBackendApi,
  identifier: &str,
  json: &str,
  done: F,
) where
  F: FnOnce(Result<ContentRuleActions, ContentRulesError>) + Send + 'static,
{
  let Some(f) = api.webview_content_rules_add else {
    done(Err(content_rules_error(
      "unsupported",
      "this backend has no content blocking",
    )));
    return;
  };
  let (Ok(id), Ok(text)) = (CString::new(identifier), CString::new(json))
  else {
    done(Err(content_rules_error(
      "invalid",
      "the identifier or the rule list contains a NUL byte",
    )));
    return;
  };
  let boxed: Box<ContentRulesCallback> = Box::new(Box::new(done));
  let user_data = Box::into_raw(boxed) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      id.as_ptr(),
      text.as_ptr(),
      Some(content_rules_trampoline),
      user_data,
    )
  };
  refused(
    status,
    user_data,
    "a bad identifier or a rule list too large",
  );
}

// A refused call: the backend never calls `done`, so the box is still ours.
fn refused(status: i32, user_data: *mut c_void, invalid: &str) {
  if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
    return;
  }
  let cb = unsafe { Box::from_raw(user_data as *mut ContentRulesCallback) };
  let message = if status == ffi::LAUFEY_WEBVIEW_INVALID as i32 {
    invalid
  } else {
    "this backend has no content blocking"
  };
  cb(Err(content_rules_error(failure_code(status), message)));
}

/// Removes the list installed as `identifier` from every web view and
/// partition. `done` runs exactly once, on any thread (`"invalid"`: no such
/// list).
pub fn webview_content_rules_remove<F>(identifier: &str, done: F)
where
  F: FnOnce(Result<(), ContentRulesError>) + Send + 'static,
{
  content_rules_remove_with(api(), identifier, done)
}

fn content_rules_remove_with<F>(
  api: &LaufeyBackendApi,
  identifier: &str,
  done: F,
) where
  F: FnOnce(Result<(), ContentRulesError>) + Send + 'static,
{
  let Some(f) = api.webview_content_rules_remove else {
    done(Err(content_rules_error(
      "unsupported",
      "this backend has no content blocking",
    )));
    return;
  };
  let Ok(id) = CString::new(identifier) else {
    done(Err(content_rules_error(
      "invalid",
      "the identifier contains a NUL byte",
    )));
    return;
  };
  let wrapped: ContentRulesCallback = Box::new(move |r| done(r.map(|_| ())));
  let user_data = Box::into_raw(Box::new(wrapped)) as *mut c_void;
  let status = unsafe {
    f(
      api.backend_data,
      id.as_ptr(),
      Some(content_rules_trampoline),
      user_data,
    )
  };
  refused(
    status,
    user_data,
    "no rule list is installed under that name",
  );
}

// `names` as C strings and the pointer array the ABI takes.
fn c_strings(names: &[&str]) -> Option<(Vec<CString>, Vec<*const c_char>)> {
  let owned = names
    .iter()
    .map(|n| CString::new(*n).ok())
    .collect::<Option<Vec<_>>>()?;
  let ptrs = owned.iter().map(|c| c.as_ptr()).collect();
  Some((owned, ptrs))
}

fn status_result(status: i32) -> Result<(), WebViewError> {
  if status == ffi::LAUFEY_WEBVIEW_OK as i32 {
    Ok(())
  } else {
    Err(WebViewError::from_status(status))
  }
}

/// The lists web views of `partition` (`None`: `"webview:default"`) apply
/// when they have none of their own, now and when created later; empty:
/// none.
pub fn webview_content_rules_set_partition(
  partition: Option<&str>,
  identifiers: &[&str],
) -> Result<(), WebViewError> {
  content_rules_set_partition_with(api(), partition, identifiers)
}

fn content_rules_set_partition_with(
  api: &LaufeyBackendApi,
  partition: Option<&str>,
  identifiers: &[&str],
) -> Result<(), WebViewError> {
  let f = api
    .webview_content_rules_set_partition
    .ok_or(WebViewError::Unsupported)?;
  let name =
    CString::new(partition.unwrap_or("")).map_err(|_| WebViewError::Invalid)?;
  let (_owned, ptrs) = c_strings(identifiers).ok_or(WebViewError::Invalid)?;
  status_result(unsafe {
    f(api.backend_data, name.as_ptr(), ptrs.as_ptr(), ptrs.len())
  })
}

fn content_rules_set_with(
  api: &LaufeyBackendApi,
  webview_id: u32,
  identifiers: Option<&[&str]>,
) -> Result<(), WebViewError> {
  let f = api
    .webview_content_rules_set
    .ok_or(WebViewError::Unsupported)?;
  let Some(identifiers) = identifiers else {
    // NULL with 0: the view follows its partition's lists again.
    return status_result(unsafe {
      f(api.backend_data, webview_id, std::ptr::null(), 0)
    });
  };
  let (_owned, ptrs) = c_strings(identifiers).ok_or(WebViewError::Invalid)?;
  status_result(unsafe {
    f(api.backend_data, webview_id, ptrs.as_ptr(), ptrs.len())
  })
}

fn content_rules_allow_sites_with(
  api: &LaufeyBackendApi,
  webview_id: u32,
  hosts: &[&str],
) -> Result<(), WebViewError> {
  let f = api
    .webview_content_rules_allow_sites
    .ok_or(WebViewError::Unsupported)?;
  let (_owned, ptrs) = c_strings(hosts).ok_or(WebViewError::Invalid)?;
  status_result(unsafe {
    f(api.backend_data, webview_id, ptrs.as_ptr(), ptrs.len())
  })
}

fn content_blocked_count_with(
  api: &LaufeyBackendApi,
  webview_id: u32,
) -> Option<u64> {
  let f = api.webview_content_rules_blocked_count?;
  u64::try_from(unsafe { f(api.backend_data, webview_id) }).ok()
}

impl WebView {
  /// The content rule lists this view applies, in order (`Some(&[])`:
  /// none), replacing what it applied; `None`: its partition's again
  /// ([`webview_content_rules_set_partition`]). Next requests and documents
  /// see it.
  pub fn set_content_rules(
    &self,
    identifiers: Option<&[&str]>,
  ) -> Result<(), WebViewError> {
    content_rules_set_with(api(), self.id(), identifiers)
  }

  /// The sites (hosts, each with its subdomains) on whose pages none of
  /// this view's rule lists act; empty: none. From the view's next
  /// top-level navigation.
  pub fn allow_content_rules_sites(
    &self,
    hosts: &[&str],
  ) -> Result<(), WebViewError> {
    content_rules_allow_sites_with(api(), self.id(), hosts)
  }

  /// The requests this view's rule lists blocked since its last top-level
  /// navigation; `None` where the engine can't count them
  /// ([`WebViewCapabilities::content_blocked_count`]) or the view is gone.
  pub fn content_blocked_count(&self) -> Option<u64> {
    content_blocked_count_with(api(), self.id())
  }
}

#[cfg(test)]
mod tests {
  use super::*;
  use std::sync::mpsc;
  use std::sync::Mutex;

  static LAST_OPTIONS: Mutex<String> = Mutex::new(String::new());

  unsafe extern "C" fn fake_create(
    _: *mut c_void,
    window_id: u32,
    json: *const c_char,
    on_event: Option<
      unsafe extern "C" fn(*mut c_void, u32, i32, *const c_char),
    >,
    user_data: *mut c_void,
    status_out: *mut i32,
  ) -> u32 {
    *LAST_OPTIONS.lock().unwrap() = unsafe { CStr::from_ptr(json) }
      .to_string_lossy()
      .into_owned();
    if window_id == 0 {
      unsafe { *status_out = ffi::LAUFEY_WEBVIEW_NO_WINDOW as i32 };
      return 0;
    }
    unsafe { *status_out = ffi::LAUFEY_WEBVIEW_OK as i32 };
    let on_event = on_event.unwrap();
    let title = CString::new(r#"{"title":"T"}"#).unwrap();
    let closed = CString::new("{}").unwrap();
    unsafe {
      on_event(
        user_data,
        9,
        ffi::LAUFEY_WEBVIEW_EVENT_TITLE as i32,
        title.as_ptr(),
      );
      on_event(user_data, 9, 99, title.as_ptr());
      on_event(
        user_data,
        9,
        ffi::LAUFEY_WEBVIEW_EVENT_CLOSED as i32,
        closed.as_ptr(),
      );
    }
    9
  }

  #[test]
  fn capabilities_and_engine() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    let caps = webview_capabilities_with(&none);
    assert!(!caps.supported());
    assert_eq!(caps.engine(), None);
    let caps = WebViewCapabilities(
      ffi::LAUFEY_WEBVIEW_CAP_SUPPORTED
        | ffi::LAUFEY_WEBVIEW_CAP_CAPTURE
        | ffi::LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS
        | (ffi::LAUFEY_WEBVIEW_ENGINE_WEBVIEW2
          << ffi::LAUFEY_WEBVIEW_ENGINE_SHIFT),
    );
    assert!(caps.supported() && caps.capture());
    assert!(!caps.evaluate() && !caps.permission_prompts());
    assert!(caps.persistent_partitions() && !caps.z_order());
    assert!(WebViewCapabilities(ffi::LAUFEY_WEBVIEW_CAP_Z_ORDER).z_order());
    assert_eq!(caps.engine(), Some(WebViewEngine::WebView2));
    assert_eq!(caps.engine().unwrap().name(), "webview2");
    // The header's numbers are the ABI.
    assert_eq!(ffi::LAUFEY_WEBVIEW_ENGINE_SHIFT, 24);
    assert_eq!(ffi::LAUFEY_WEBVIEW_ENGINE_CEF, 1);
    assert_eq!(ffi::LAUFEY_WEBVIEW_ENGINE_WEBKITGTK, 4);
  }

  #[test]
  fn options_json() {
    let opts = WebViewOptions {
      url: "https://a.example/\"q\"".into(),
      bounds: WebViewBounds {
        x: 1.0,
        y: 2.5,
        width: 300.0,
        height: f64::NAN,
      },
      partition: Some("ephemeral:x".into()),
      visible: Some(false),
      allow_popups: Some("deny".into()),
      downloads: None,
      permissions: Some("ask".into()),
      user_agent: Some("UA".into()),
      context_menu: Some("app".into()),
      clipboard_read: Some(true),
      clipboard_write: None,
      forward_keys: Some(vec!["CmdOrCtrl+1".into(), "Meta+\"".into()]),
      ..Default::default()
    };
    assert_eq!(
      opts.to_json(),
      r#"{"url":"https://a.example/\"q\"","x":1,"y":2.5,"width":300,"height":null,"partition":"ephemeral:x","allowPopups":"deny","permissions":"ask","userAgent":"UA","contextMenu":"app","visible":false,"clipboardRead":true,"forwardKeys":["CmdOrCtrl+1","Meta+\""]}"#
    );
  }

  unsafe extern "C" fn fake_set_forward_keys(
    _: *mut c_void,
    id: u32,
    keys: *const c_char,
  ) -> bool {
    let keys = unsafe { CStr::from_ptr(keys) }.to_str().unwrap();
    id == 4 && keys == r#"["Ctrl+L","F5"]"#
  }

  unsafe extern "C" fn fake_download_control(
    _: *mut c_void,
    view: u32,
    id: u32,
    action: i32,
    path: *const c_char,
  ) -> i32 {
    let path = if path.is_null() {
      None
    } else {
      Some(unsafe { CStr::from_ptr(path) }.to_str().unwrap())
    };
    let ok = view == 4
      && id == 9
      && match action as u32 {
        ffi::LAUFEY_WEBVIEW_DOWNLOAD_SAVE => path == Some("/tmp/a.bin"),
        ffi::LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS
        | ffi::LAUFEY_WEBVIEW_DOWNLOAD_CANCEL
        | ffi::LAUFEY_WEBVIEW_DOWNLOAD_RESUME => path.is_none(),
        _ => return ffi::LAUFEY_WEBVIEW_UNSUPPORTED as i32,
      };
    if ok {
      ffi::LAUFEY_WEBVIEW_OK as i32
    } else {
      ffi::LAUFEY_WEBVIEW_INVALID as i32
    }
  }

  unsafe extern "C" fn fake_permission_respond(
    _: *mut c_void,
    view: u32,
    id: u32,
    allow: bool,
  ) -> i32 {
    if view != 4 {
      ffi::LAUFEY_WEBVIEW_CLOSED as i32
    } else if id == 2 && allow {
      ffi::LAUFEY_WEBVIEW_OK as i32
    } else {
      ffi::LAUFEY_WEBVIEW_INVALID as i32
    }
  }

  #[test]
  fn download_control_and_permission_respond_map_the_abi() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(
      download_control_with(&api, 4, 9, DownloadAction::Cancel),
      Err(WebViewError::Unsupported)
    );
    assert_eq!(
      permission_respond_with(&api, 4, 2, true),
      Err(WebViewError::Unsupported)
    );
    api.webview_download_control = Some(fake_download_control);
    api.webview_permission_respond = Some(fake_permission_respond);
    assert_eq!(
      download_control_with(&api, 4, 9, DownloadAction::Save("/tmp/a.bin")),
      Ok(())
    );
    assert_eq!(
      download_control_with(&api, 4, 9, DownloadAction::Save("/tmp/b.bin")),
      Err(WebViewError::Invalid)
    );
    assert_eq!(
      download_control_with(&api, 4, 9, DownloadAction::Save("/tmp/\0")),
      Err(WebViewError::Invalid)
    );
    for action in [
      DownloadAction::SaveAs,
      DownloadAction::Cancel,
      DownloadAction::Resume,
    ] {
      assert_eq!(download_control_with(&api, 4, 9, action), Ok(()));
    }
    assert_eq!(
      download_control_with(&api, 4, 9, DownloadAction::Pause),
      Err(WebViewError::Unsupported)
    );
    assert_eq!(
      download_control_with(&api, 4, 8, DownloadAction::Cancel),
      Err(WebViewError::Invalid)
    );
    assert_eq!(permission_respond_with(&api, 4, 2, true), Ok(()));
    assert_eq!(
      permission_respond_with(&api, 4, 2, false),
      Err(WebViewError::Invalid)
    );
    assert_eq!(
      permission_respond_with(&api, 5, 2, true),
      Err(WebViewError::Closed)
    );
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_DOWNLOAD as i32)
        .map(|k| k.name()),
      Some("download")
    );
    assert_eq!(
      WebViewEventKind::from_raw(
        ffi::LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST as i32
      )
      .map(|k| k.name()),
      Some("permission-request")
    );
    let caps = WebViewCapabilities(
      ffi::LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS
        | ffi::LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS,
    );
    assert!(caps.download_events() && caps.permission_requests());
    assert!(!caps.download_pause());
    assert!(!caps.webauthn_platform() && !caps.webauthn_security_key());
    let caps =
      WebViewCapabilities(ffi::LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY);
    assert!(caps.webauthn_security_key() && !caps.webauthn_platform());
    let caps = WebViewCapabilities(
      ffi::LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM
        | ffi::LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY,
    );
    assert!(caps.webauthn_platform() && caps.webauthn_security_key());
    assert!(!caps.webauthn_provider());
    let caps = WebViewCapabilities(ffi::LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER);
    assert!(caps.webauthn_provider() && !caps.webauthn_security_key());
  }

  #[test]
  fn set_forward_keys_sends_a_json_array() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    let keys = vec!["Ctrl+L".to_string(), "F5".to_string()];
    assert!(!set_forward_keys_with(&api, 4, &keys), "unsupported");
    api.webview_set_forward_keys = Some(fake_set_forward_keys);
    assert!(set_forward_keys_with(&api, 4, &keys));
    assert!(!set_forward_keys_with(&api, 5, &keys));
    assert!(!set_forward_keys_with(&api, 4, &["Ctrl+\0".to_string()]));
    let caps = WebViewCapabilities(
      ffi::LAUFEY_WEBVIEW_CAP_FORWARD_KEYS
        | ffi::LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS,
    );
    assert!(caps.forward_keys() && caps.menu_accelerators());
    assert!(!caps.unhandled_keys());
    assert!(!caps.blur() && !caps.key_up() && !caps.forward_keys_before_menu());
    let caps = WebViewCapabilities(
      ffi::LAUFEY_WEBVIEW_CAP_BLUR
        | ffi::LAUFEY_WEBVIEW_CAP_KEY_UP
        | ffi::LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU,
    );
    assert!(caps.blur() && caps.key_up() && caps.forward_keys_before_menu());
    assert!(!caps.forward_keys());
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_KEY as i32)
        .map(|k| k.name()),
      Some("key")
    );
  }

  #[test]
  fn create_routes_events_and_frees_the_sink_at_closed() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.create_webview = Some(fake_create);
    let (tx, rx) = mpsc::channel();
    let tx = Mutex::new(tx);
    let view = create_webview_with(
      &api,
      3,
      &WebViewOptions {
        url: "https://a.example/".into(),
        ..Default::default()
      },
      move |e| {
        let _ = tx.lock().unwrap().send(e);
      },
    )
    .unwrap();
    assert_eq!(view.id(), 9);
    let events: Vec<WebViewEvent> = rx.iter().collect();
    assert_eq!(events.len(), 2, "the unknown kind is dropped");
    assert_eq!(events[0].kind, WebViewEventKind::Title);
    assert_eq!(events[0].detail_json, r#"{"title":"T"}"#);
    assert_eq!(events[1].kind.name(), "closed");
    // rx.iter() ended: the sink (and its sender) was dropped at CLOSED.
  }

  // A view whose popup (allowPopups "window") reports through its sink:
  // NEW_WINDOW, the popup's TITLE and CLOSED ({"openerId":9}), then the
  // view's own CLOSED.
  unsafe extern "C" fn fake_create_with_popup(
    _: *mut c_void,
    _: u32,
    _: *const c_char,
    on_event: Option<
      unsafe extern "C" fn(*mut c_void, u32, i32, *const c_char),
    >,
    user_data: *mut c_void,
    status_out: *mut i32,
  ) -> u32 {
    unsafe { *status_out = ffi::LAUFEY_WEBVIEW_OK as i32 };
    let on_event = on_event.unwrap();
    let opened = CString::new(
      r#"{"url":"https://p/","disposition":"popup-window","windowId":4,"webviewId":10}"#,
    )
    .unwrap();
    let title = CString::new(r#"{"title":"P"}"#).unwrap();
    let popup_closed = CString::new(r#"{"openerId":9}"#).unwrap();
    let closed = CString::new("{}").unwrap();
    let closed_kind = ffi::LAUFEY_WEBVIEW_EVENT_CLOSED as i32;
    unsafe {
      on_event(
        user_data,
        9,
        ffi::LAUFEY_WEBVIEW_EVENT_NEW_WINDOW as i32,
        opened.as_ptr(),
      );
      on_event(
        user_data,
        10,
        ffi::LAUFEY_WEBVIEW_EVENT_TITLE as i32,
        title.as_ptr(),
      );
      // The sink survives the popup's CLOSED (a use after free otherwise).
      on_event(user_data, 10, closed_kind, popup_closed.as_ptr());
      on_event(user_data, 9, closed_kind, closed.as_ptr());
    }
    9
  }

  #[test]
  fn a_popup_closed_keeps_the_sink() {
    assert!(is_popup_closed(r#"{"openerId":3}"#));
    assert!(!is_popup_closed("{}"));
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.create_webview = Some(fake_create_with_popup);
    let (tx, rx) = mpsc::channel();
    let tx = Mutex::new(tx);
    let view = create_webview_with(
      &api,
      3,
      &WebViewOptions {
        url: "https://a.example/".into(),
        allow_popups: Some("window".into()),
        ..Default::default()
      },
      move |e| {
        let _ = tx.lock().unwrap().send(e);
      },
    )
    .unwrap();
    assert_eq!(view.id(), 9);
    let events: Vec<WebViewEvent> = rx.iter().collect();
    assert_eq!(events.len(), 4);
    assert_eq!(events[0].kind, WebViewEventKind::NewWindow);
    assert!(events[0].detail_json.contains("\"webviewId\":10"));
    assert_eq!(
      (events[1].web_view_id, events[1].kind),
      (10, WebViewEventKind::Title)
    );
    assert_eq!(
      (events[2].web_view_id, events[2].kind),
      (10, WebViewEventKind::Closed)
    );
    assert_eq!(
      (events[3].web_view_id, events[3].kind),
      (9, WebViewEventKind::Closed)
    );
    // rx.iter() ended: the sink was dropped at the view's own CLOSED.
    assert!(WebViewCapabilities(ffi::LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS)
      .popup_windows());
    assert!(!WebViewCapabilities(0).popup_windows());
  }

  #[test]
  fn create_failure_maps_the_status() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    let opts = WebViewOptions::default();
    assert_eq!(
      create_webview_with(&none, 1, &opts, |_| {}),
      Err(WebViewError::Unsupported)
    );
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.create_webview = Some(fake_create);
    let err = create_webview_with(&api, 0, &opts, |_| {}).unwrap_err();
    assert_eq!(err, WebViewError::NoWindow);
    assert_eq!(err.code(), "no_window");
  }

  unsafe extern "C" fn fake_navigate(
    _: *mut c_void,
    _: u32,
    url: *const c_char,
  ) -> i32 {
    let url = unsafe { CStr::from_ptr(url) }.to_str().unwrap();
    if url.starts_with("https:") {
      ffi::LAUFEY_WEBVIEW_OK as i32
    } else {
      ffi::LAUFEY_WEBVIEW_NOT_ALLOWED_URL as i32
    }
  }

  #[test]
  fn navigate_statuses() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(
      navigate_with(&api, 1, "https://a/"),
      Err(WebViewError::Unsupported)
    );
    api.webview_navigate = Some(fake_navigate);
    assert_eq!(navigate_with(&api, 1, "https://a/"), Ok(()));
    assert_eq!(
      navigate_with(&api, 1, "file:///x"),
      Err(WebViewError::NotAllowedUrl)
    );
    assert_eq!(
      navigate_with(&api, 1, "https://a/\0"),
      Err(WebViewError::NotAllowedUrl)
    );
  }

  unsafe extern "C" fn fake_evaluate(
    _: *mut c_void,
    _: u32,
    script: *const c_char,
    cb: Option<unsafe extern "C" fn(*mut c_void, i32, *const c_char)>,
    ud: *mut c_void,
  ) {
    let script = unsafe { CStr::from_ptr(script) }.to_str().unwrap();
    let (status, text) = match script {
      "1+1" => (ffi::LAUFEY_WEBVIEW_OK, "2"),
      "f" => (ffi::LAUFEY_WEBVIEW_NOT_SERIALIZABLE, "a function"),
      _ => (ffi::LAUFEY_WEBVIEW_SCRIPT_ERROR, "Error: x"),
    };
    let text = CString::new(text).unwrap();
    unsafe { cb.unwrap()(ud, status as i32, text.as_ptr()) };
  }

  #[test]
  fn evaluate_results() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    let (tx, rx) = mpsc::channel();
    let t = tx.clone();
    evaluate_with(&api, 1, "1+1", move |r| {
      let _ = t.send(r);
    });
    assert_eq!(rx.recv().unwrap().unwrap_err().code, "unsupported");
    api.webview_evaluate = Some(fake_evaluate);
    for (script, want) in [
      ("1+1", Ok("2".to_string())),
      (
        "f",
        Err(WebViewFailure {
          code: "not_serializable",
          message: "a function".into(),
        }),
      ),
      (
        "throw",
        Err(WebViewFailure {
          code: "error",
          message: "Error: x".into(),
        }),
      ),
    ] {
      let t = tx.clone();
      evaluate_with(&api, 1, script, move |r| {
        let _ = t.send(r);
      });
      assert_eq!(rx.recv().unwrap(), want);
    }
  }

  unsafe extern "C" fn fake_capture(
    _: *mut c_void,
    id: u32,
    format: i32,
    quality: i32,
    scale: f64,
    cb: Option<
      unsafe extern "C" fn(*mut c_void, i32, *const u8, usize, *const c_char),
    >,
    ud: *mut c_void,
  ) {
    if id == 0 {
      let msg = CString::new("closed").unwrap();
      unsafe {
        cb.unwrap()(
          ud,
          ffi::LAUFEY_WEBVIEW_CLOSED as i32,
          std::ptr::null(),
          0,
          msg.as_ptr(),
        )
      };
      return;
    }
    let bytes = [format as u8, quality as u8, scale as u8];
    unsafe {
      cb.unwrap()(
        ud,
        ffi::LAUFEY_WEBVIEW_OK as i32,
        bytes.as_ptr(),
        bytes.len(),
        std::ptr::null(),
      )
    };
  }

  #[test]
  fn capture_results() {
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.webview_capture = Some(fake_capture);
    let (tx, rx) = mpsc::channel();
    let t = tx.clone();
    capture_with(&api, 1, CaptureFormat::Jpeg, 250, Some(2.0), move |r| {
      let _ = t.send(r);
    });
    assert_eq!(rx.recv().unwrap(), Ok(vec![1, 100, 2]));
    let t = tx.clone();
    capture_with(&api, 1, CaptureFormat::Png, 0, Some(f64::NAN), move |r| {
      let _ = t.send(r);
    });
    assert_eq!(rx.recv().unwrap(), Ok(vec![0, 0, 0]));
    capture_with(&api, 0, CaptureFormat::Png, 0, None, move |r| {
      let _ = tx.send(r);
    });
    let err = rx.recv().unwrap().unwrap_err();
    assert_eq!((err.code, err.message.as_str()), ("closed", "closed"));
  }

  #[test]
  fn event_kind_names_and_error_codes() {
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_FOCUS as i32)
        .map(|k| k.name()),
      Some("focus-change")
    );
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_NEW_WINDOW as i32)
        .map(|k| k.name()),
      Some("new-window")
    );
    assert_eq!(WebViewEventKind::from_raw(0), None);
    assert_eq!(WebViewError::from_status(3).code(), "limit");
    assert_eq!(WebViewError::from_status(2).code(), "not_allowed_url");
    assert_eq!(WebViewError::from_status(42).code(), "failed");
    assert_eq!(WebViewError::from_status(10).code(), "not_allowed");
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_FIND_RESULT as i32)
        .map(|k| k.name()),
      Some("find-result")
    );
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_CONTEXT_MENU as i32)
        .map(|k| k.name()),
      Some("context-menu")
    );
    assert_eq!(failure_code(8), "error");
    assert_eq!(failure_code(6), "closed");
  }

  static LAST_CLEAR: Mutex<(String, u32, i64)> =
    Mutex::new((String::new(), 0, 0));

  unsafe extern "C" fn fake_clear(
    _: *mut c_void,
    partition: *const c_char,
    kinds: u32,
    since_ms: i64,
    done: Option<unsafe extern "C" fn(*mut c_void, i32, u32, *const c_char)>,
    user_data: *mut c_void,
  ) -> i32 {
    let partition = unsafe { CStr::from_ptr(partition) }
      .to_string_lossy()
      .into_owned();
    *LAST_CLEAR.lock().unwrap() = (partition.clone(), kinds, since_ms);
    let done = done.unwrap();
    match partition.as_str() {
      "bad" => return ffi::LAUFEY_WEBVIEW_INVALID as i32,
      "none" => return ffi::LAUFEY_WEBVIEW_UNSUPPORTED as i32,
      "partial" => {
        let why = CString::new("history: no API").unwrap();
        unsafe {
          done(
            user_data,
            ffi::LAUFEY_WEBVIEW_UNSUPPORTED as i32,
            ffi::LAUFEY_WEBVIEW_CLEAR_HISTORY,
            why.as_ptr(),
          )
        };
      }
      "broken" => {
        let why = CString::new("the engine failed").unwrap();
        unsafe {
          done(
            user_data,
            ffi::LAUFEY_WEBVIEW_FAILED as i32,
            0,
            why.as_ptr(),
          )
        };
      }
      _ => unsafe {
        done(
          user_data,
          ffi::LAUFEY_WEBVIEW_OK as i32,
          0,
          std::ptr::null(),
        )
      },
    }
    ffi::LAUFEY_WEBVIEW_OK as i32
  }

  fn clear(
    api: &LaufeyBackendApi,
    partition: Option<&str>,
    kinds: ClearDataKinds,
    since: Option<std::time::SystemTime>,
  ) -> Result<ClearDataOutcome, WebViewFailure> {
    let (tx, rx) = mpsc::channel();
    webview_clear_data_with(api, partition, kinds, since, move |r| {
      let _ = tx.send(r);
    });
    rx.recv().unwrap()
  }

  #[test]
  fn clear_data_kinds_match_the_header() {
    assert_eq!(ClearDataKinds::ALL.0, 0x3f);
    let all = ClearDataKinds::COOKIES
      | ClearDataKinds::CACHE
      | ClearDataKinds::STORAGE
      | ClearDataKinds::SERVICE_WORKERS
      | ClearDataKinds::HISTORY
      | ClearDataKinds::PASSWORDS;
    assert_eq!(all, ClearDataKinds::ALL);
    let mut some = ClearDataKinds::default();
    assert!(some.is_empty());
    some |= ClearDataKinds::COOKIES;
    assert!(some.contains(ClearDataKinds::COOKIES));
    assert!(!some.contains(ClearDataKinds::COOKIES | ClearDataKinds::CACHE));
    assert!(
      WebViewCapabilities(ffi::LAUFEY_WEBVIEW_CAP_CLEAR_DATA).clear_data()
    );
    assert!(!WebViewCapabilities(0).clear_data());
  }

  #[test]
  fn clear_data_results() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(
      clear(&none, None, ClearDataKinds::ALL, None)
        .unwrap_err()
        .code,
      "unsupported"
    );
    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.webview_clear_data = Some(fake_clear);
    // The default partition is "" over the ABI, with no time range.
    assert_eq!(
      clear(&api, None, ClearDataKinds::COOKIES, None),
      Ok(ClearDataOutcome {
        unsupported: ClearDataKinds(0),
        reason: None
      })
    );
    assert_eq!(
      *LAST_CLEAR.lock().unwrap(),
      (String::new(), ffi::LAUFEY_WEBVIEW_CLEAR_COOKIES, 0)
    );
    // A time range goes as milliseconds since the epoch.
    let since = std::time::UNIX_EPOCH
      + std::time::Duration::from_millis(1_700_000_000_123);
    clear(&api, Some("p"), ClearDataKinds::ALL, Some(since)).unwrap();
    assert_eq!(
      *LAST_CLEAR.lock().unwrap(),
      ("p".to_string(), 0x3f, 1_700_000_000_123)
    );
    assert_eq!(
      clear(&api, Some("partial"), ClearDataKinds::ALL, None),
      Ok(ClearDataOutcome {
        unsupported: ClearDataKinds::HISTORY,
        reason: Some("history: no API".into())
      })
    );
    assert_eq!(
      clear(&api, Some("broken"), ClearDataKinds::ALL, None),
      Err(WebViewFailure {
        code: "failed",
        message: "the engine failed".into()
      })
    );
    // Refused calls answer at once (the backend never calls back).
    assert_eq!(
      clear(&api, Some("bad"), ClearDataKinds::ALL, None)
        .unwrap_err()
        .code,
      "invalid"
    );
    assert_eq!(
      clear(&api, Some("none"), ClearDataKinds::ALL, None)
        .unwrap_err()
        .code,
      "unsupported"
    );
    assert_eq!(
      clear(&api, Some("nul\0"), ClearDataKinds::ALL, None)
        .unwrap_err()
        .code,
      "invalid"
    );
    assert_eq!(since_millis(None), 0);
    assert_eq!(since_millis(Some(std::time::UNIX_EPOCH)), 0);
  }

  static LAST_SET: Mutex<(u32, Option<Vec<String>>)> = Mutex::new((0, None));

  unsafe fn read_names(
    names: *const *const c_char,
    count: usize,
  ) -> Vec<String> {
    (0..count)
      .map(|i| {
        unsafe { CStr::from_ptr(*names.add(i)) }
          .to_string_lossy()
          .into_owned()
      })
      .collect()
  }

  unsafe extern "C" fn fake_rules_add(
    _: *mut c_void,
    identifier: *const c_char,
    json: *const c_char,
    done: Option<
      unsafe extern "C" fn(*mut c_void, i32, i64, u32, *const c_char),
    >,
    user_data: *mut c_void,
  ) -> i32 {
    let id = unsafe { CStr::from_ptr(identifier) }.to_string_lossy();
    let json = unsafe { CStr::from_ptr(json) }.to_string_lossy();
    let done = done.unwrap();
    match id.as_ref() {
      "bad" => return ffi::LAUFEY_WEBVIEW_INVALID as i32,
      "rule" => {
        let why = CString::new("rule 3: bad").unwrap();
        unsafe {
          done(
            user_data,
            ffi::LAUFEY_WEBVIEW_INVALID as i32,
            3,
            0,
            why.as_ptr(),
          )
        };
      }
      "whole" => {
        let why = CString::new("not JSON").unwrap();
        unsafe {
          done(
            user_data,
            ffi::LAUFEY_WEBVIEW_INVALID as i32,
            -1,
            0,
            why.as_ptr(),
          )
        };
      }
      _ => {
        assert_eq!(json, "[]");
        unsafe {
          done(
            user_data,
            ffi::LAUFEY_WEBVIEW_OK as i32,
            -1,
            ffi::LAUFEY_CONTENT_RULE_BLOCK_COOKIES,
            std::ptr::null(),
          )
        };
      }
    }
    ffi::LAUFEY_WEBVIEW_OK as i32
  }

  unsafe extern "C" fn fake_rules_remove(
    _: *mut c_void,
    identifier: *const c_char,
    done: Option<
      unsafe extern "C" fn(*mut c_void, i32, i64, u32, *const c_char),
    >,
    user_data: *mut c_void,
  ) -> i32 {
    if unsafe { CStr::from_ptr(identifier) }.to_bytes() == b"none" {
      return ffi::LAUFEY_WEBVIEW_INVALID as i32;
    }
    unsafe {
      done.unwrap()(
        user_data,
        ffi::LAUFEY_WEBVIEW_OK as i32,
        -1,
        0,
        std::ptr::null(),
      )
    };
    ffi::LAUFEY_WEBVIEW_OK as i32
  }

  unsafe extern "C" fn fake_rules_set(
    _: *mut c_void,
    webview_id: u32,
    names: *const *const c_char,
    count: usize,
  ) -> i32 {
    let list = (!names.is_null()).then(|| unsafe { read_names(names, count) });
    *LAST_SET.lock().unwrap() = (webview_id, list);
    if webview_id == 0 {
      ffi::LAUFEY_WEBVIEW_CLOSED as i32
    } else {
      ffi::LAUFEY_WEBVIEW_OK as i32
    }
  }

  unsafe extern "C" fn fake_rules_set_partition(
    _: *mut c_void,
    partition: *const c_char,
    names: *const *const c_char,
    count: usize,
  ) -> i32 {
    let p = unsafe { CStr::from_ptr(partition) }.to_string_lossy();
    let list = unsafe { read_names(names, count) };
    *LAST_SET.lock().unwrap() = (p.len() as u32, Some(list));
    ffi::LAUFEY_WEBVIEW_OK as i32
  }

  unsafe extern "C" fn fake_blocked_count(_: *mut c_void, id: u32) -> i64 {
    if id == 7 {
      12
    } else {
      -1
    }
  }

  unsafe extern "C" fn fake_rule_actions(_: *mut c_void) -> u32 {
    ffi::LAUFEY_CONTENT_RULE_BLOCK | ffi::LAUFEY_CONTENT_RULE_MAKE_HTTPS
  }

  fn add(
    api: &LaufeyBackendApi,
    id: &str,
    json: &str,
  ) -> Result<ContentRuleActions, ContentRulesError> {
    let (tx, rx) = mpsc::channel();
    content_rules_add_with(api, id, json, move |r| {
      let _ = tx.send(r);
    });
    rx.recv().unwrap()
  }

  fn remove(api: &LaufeyBackendApi, id: &str) -> Result<(), ContentRulesError> {
    let (tx, rx) = mpsc::channel();
    content_rules_remove_with(api, id, move |r| {
      let _ = tx.send(r);
    });
    rx.recv().unwrap()
  }

  #[test]
  fn content_rule_actions_match_the_header() {
    assert_eq!(ContentRuleActions::ALL.0, 0x1f);
    let all = ContentRuleActions::BLOCK
      | ContentRuleActions::BLOCK_COOKIES
      | ContentRuleActions::CSS_DISPLAY_NONE
      | ContentRuleActions::IGNORE_PREVIOUS_RULES
      | ContentRuleActions::MAKE_HTTPS;
    assert_eq!(all, ContentRuleActions::ALL);
    assert!(ContentRuleActions::default().is_empty());
    assert!(all.contains(ContentRuleActions::BLOCK));
    let caps = WebViewCapabilities(
      ffi::LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING
        | ffi::LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT,
    );
    assert!(caps.content_blocking() && caps.content_blocked_count());
    assert!(!WebViewCapabilities(0).content_blocking());
    assert_eq!(ffi::LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING, 1 << 30);
    assert_eq!(ffi::LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT, 1 << 31);
  }

  #[test]
  fn content_rules_calls() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(add(&none, "a", "[]").unwrap_err().code, "unsupported");
    assert_eq!(remove(&none, "a").unwrap_err().code, "unsupported");
    assert!(content_rule_actions_with(&none).is_empty());
    assert_eq!(
      content_rules_set_with(&none, 1, Some(&["a"][..])),
      Err(WebViewError::Unsupported)
    );
    assert_eq!(content_blocked_count_with(&none, 7), None);

    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.webview_content_rule_actions = Some(fake_rule_actions);
    api.webview_content_rules_add = Some(fake_rules_add);
    api.webview_content_rules_remove = Some(fake_rules_remove);
    api.webview_content_rules_set = Some(fake_rules_set);
    api.webview_content_rules_set_partition = Some(fake_rules_set_partition);
    api.webview_content_rules_allow_sites = Some(fake_rules_set);
    api.webview_content_rules_blocked_count = Some(fake_blocked_count);

    assert_eq!(
      content_rule_actions_with(&api),
      ContentRuleActions::BLOCK | ContentRuleActions::MAKE_HTTPS
    );
    assert_eq!(add(&api, "ok", "[]"), Ok(ContentRuleActions::BLOCK_COOKIES));
    assert_eq!(
      add(&api, "rule", "[]"),
      Err(ContentRulesError {
        code: "invalid",
        rule_index: Some(3),
        message: "rule 3: bad".into()
      })
    );
    let whole = add(&api, "whole", "[]").unwrap_err();
    assert_eq!((whole.code, whole.rule_index), ("invalid", None));
    // Refused at once: the backend never calls back.
    assert_eq!(add(&api, "bad", "[]").unwrap_err().code, "invalid");
    assert_eq!(add(&api, "nul\0", "[]").unwrap_err().code, "invalid");
    assert_eq!(remove(&api, "a"), Ok(()));
    assert_eq!(remove(&api, "none").unwrap_err().code, "invalid");

    assert_eq!(
      content_rules_set_with(&api, 4, Some(&["a", "b"][..])),
      Ok(())
    );
    assert_eq!(
      *LAST_SET.lock().unwrap(),
      (4, Some(vec!["a".to_string(), "b".to_string()]))
    );
    // None: NULL over the ABI (follow the partition).
    assert_eq!(content_rules_set_with(&api, 4, None), Ok(()));
    assert_eq!(*LAST_SET.lock().unwrap(), (4, None));
    assert_eq!(
      content_rules_set_with(&api, 0, Some(&[][..])),
      Err(WebViewError::Closed)
    );
    assert_eq!(
      content_rules_set_with(&api, 4, Some(&["n\0ul"][..])),
      Err(WebViewError::Invalid)
    );
    assert_eq!(
      content_rules_set_partition_with(&api, Some("p1"), &["x"]),
      Ok(())
    );
    assert_eq!(*LAST_SET.lock().unwrap(), (2, Some(vec!["x".to_string()])));
    assert_eq!(content_rules_set_partition_with(&api, None, &[]), Ok(()));
    assert_eq!(*LAST_SET.lock().unwrap(), (0, Some(vec![])));
    assert_eq!(
      content_rules_allow_sites_with(&api, 9, &["example.com"]),
      Ok(())
    );
    assert_eq!(
      *LAST_SET.lock().unwrap(),
      (9, Some(vec!["example.com".to_string()]))
    );
    assert_eq!(content_blocked_count_with(&api, 7), Some(12));
    assert_eq!(content_blocked_count_with(&api, 8), None);
  }

  #[test]
  fn api69_capabilities_events_and_options() {
    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    let empty = webview_capabilities_ex_with(&none);
    assert!(!empty.file_url() && !empty.tls_info() && !empty.print_to_pdf());

    let all = WebViewCapabilitiesEx(
      ffi::LAUFEY_WEBVIEW_CAP_EX_FILE_URL
        | ffi::LAUFEY_WEBVIEW_CAP_EX_TLS_INFO
        | ffi::LAUFEY_WEBVIEW_CAP_EX_CERT_ERROR
        | ffi::LAUFEY_WEBVIEW_CAP_EX_PROCESS_LIFECYCLE
        | ffi::LAUFEY_WEBVIEW_CAP_EX_PROCESS_RESPONSIVE
        | ffi::LAUFEY_WEBVIEW_CAP_EX_PROCESS_INFO
        | ffi::LAUFEY_WEBVIEW_CAP_EX_THIRD_PARTY_COOKIES
        | ffi::LAUFEY_WEBVIEW_CAP_EX_GPC_JS
        | ffi::LAUFEY_WEBVIEW_CAP_EX_GPC_HEADER
        | ffi::LAUFEY_WEBVIEW_CAP_EX_INSPECTABLE
        | ffi::LAUFEY_WEBVIEW_CAP_EX_PRINT_TO_PDF,
    );
    assert!(all.file_url());
    assert!(all.tls_info());
    assert!(all.cert_error());
    assert!(all.process_lifecycle());
    assert!(all.process_responsive());
    assert!(all.process_info());
    assert!(all.third_party_cookies());
    assert!(all.gpc_js());
    assert!(all.gpc_header());
    assert!(all.inspectable());
    assert!(all.print_to_pdf());

    assert_eq!(
      WebViewEventKind::from_raw(
        ffi::LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED as i32
      )
      .map(|k| k.name()),
      Some("process-terminated")
    );
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_RESPONSIVE as i32)
        .map(|k| k.name()),
      Some("responsive")
    );
    assert_eq!(
      WebViewEventKind::from_raw(
        ffi::LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED as i32
      )
      .map(|k| k.name()),
      Some("security-changed")
    );
    assert_eq!(
      WebViewEventKind::from_raw(ffi::LAUFEY_WEBVIEW_EVENT_CERT_ERROR as i32)
        .map(|k| k.name()),
      Some("certificate-error")
    );

    let opts = WebViewOptions {
      file_url: Some("file:///tmp/index.html".into()),
      read_access_url: Some("file:///tmp".into()),
      inspectable: Some(true),
      block_third_party_cookies: Some(true),
      global_privacy_control: Some(false),
      ..Default::default()
    };
    let json = opts.to_json();
    assert!(json.contains(r#""fileUrl":"file:///tmp/index.html""#));
    assert!(json.contains(r#""readAccessUrl":"file:///tmp""#));
    assert!(json.contains(r#""inspectable":true"#));
    assert!(json.contains(r#""blockThirdPartyCookies":true"#));
    assert!(json.contains(r#""globalPrivacyControl":false"#));
  }

  #[test]
  fn api73_capabilities_options_and_media_suspension() {
    assert_eq!(ffi::LAUFEY_API_VERSION, 74);
    assert_eq!(ffi::LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY, 1 << 21);
    assert_eq!(ffi::LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR, 1 << 22);
    assert_eq!(
      ffi::LAUFEY_WEBVIEW_CAP_EX_MEDIA_PLAYBACK_SUSPENSION,
      1 << 23
    );
    assert_eq!(ffi::LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL, 1 << 24);

    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    let empty = webview_capabilities_ex_with(&none);
    assert!(!empty.autoplay_policy());
    assert!(!empty.background_color());
    assert!(!empty.media_playback_suspension());

    let caps = WebViewCapabilitiesEx(
      ffi::LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY
        | ffi::LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR
        | ffi::LAUFEY_WEBVIEW_CAP_EX_MEDIA_PLAYBACK_SUSPENSION,
    );
    assert!(caps.autoplay_policy());
    assert!(caps.background_color());
    assert!(caps.media_playback_suspension());
    assert!(!caps.isolated_process());

    // Options serialization when omitted vs provided.
    let default_json = WebViewOptions::default().to_json();
    assert!(!default_json.contains("autoplayPolicy"));
    assert!(!default_json.contains("backgroundColor"));

    let opts = WebViewOptions {
      url: "https://example.com".into(),
      autoplay_policy: Some("no-audio".into()),
      background_color: Some("#112233cc".into()),
      ..Default::default()
    };
    let json = opts.to_json();
    assert!(json.contains(r#""autoplayPolicy":"no-audio""#));
    assert!(json.contains(r##""backgroundColor":"#112233cc""##));

    // Media playback pause / suspension vtable dispatch.
    assert_eq!(
      pause_all_media_playback_with(&none, 1),
      Err(WebViewError::Unsupported)
    );
    assert_eq!(
      set_media_playback_suspended_with(&none, 1, true),
      Err(WebViewError::Unsupported)
    );

    static LAST_CALL: Mutex<(u32, i32)> = Mutex::new((0, -1));

    unsafe extern "C" fn fake_pause(_: *mut c_void, id: u32) -> i32 {
      *LAST_CALL.lock().unwrap() = (id, 99);
      match id {
        0 => ffi::LAUFEY_WEBVIEW_CLOSED as i32,
        9 => ffi::LAUFEY_WEBVIEW_UNSUPPORTED as i32,
        _ => ffi::LAUFEY_WEBVIEW_OK as i32,
      }
    }

    unsafe extern "C" fn fake_suspend(
      _: *mut c_void,
      id: u32,
      suspended: i32,
    ) -> i32 {
      *LAST_CALL.lock().unwrap() = (id, suspended);
      match id {
        0 => ffi::LAUFEY_WEBVIEW_CLOSED as i32,
        9 => ffi::LAUFEY_WEBVIEW_UNSUPPORTED as i32,
        _ => ffi::LAUFEY_WEBVIEW_OK as i32,
      }
    }

    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.webview_pause_all_media_playback = Some(fake_pause);
    api.webview_set_media_playback_suspended = Some(fake_suspend);

    assert_eq!(pause_all_media_playback_with(&api, 42), Ok(()));
    assert_eq!(*LAST_CALL.lock().unwrap(), (42, 99));
    assert_eq!(
      pause_all_media_playback_with(&api, 0),
      Err(WebViewError::Closed)
    );
    assert_eq!(
      pause_all_media_playback_with(&api, 9),
      Err(WebViewError::Unsupported)
    );

    assert_eq!(set_media_playback_suspended_with(&api, 7, true), Ok(()));
    assert_eq!(*LAST_CALL.lock().unwrap(), (7, 1));
    assert_eq!(set_media_playback_suspended_with(&api, 7, false), Ok(()));
    assert_eq!(*LAST_CALL.lock().unwrap(), (7, 0));
    assert_eq!(
      set_media_playback_suspended_with(&api, 0, true),
      Err(WebViewError::Closed)
    );
    assert_eq!(
      set_media_playback_suspended_with(&api, 9, false),
      Err(WebViewError::Unsupported)
    );
  }

  #[test]
  fn api74_download_url_capabilities_and_dispatch() {
    let caps = WebViewCapabilitiesEx(ffi::LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL);
    assert!(caps.download_url());
    assert!(!WebViewCapabilitiesEx(0).download_url());

    let none: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(
      window_download_url_with(&none, 1, "https://example.com/a.zip", None),
      Err(WebViewError::Unsupported)
    );
    assert_eq!(
      webview_download_url_with(&none, 2, "https://example.com/b.zip", None),
      Err(WebViewError::Unsupported)
    );

    static LAST_DL: Mutex<(u32, String, Option<String>)> =
      Mutex::new((0, String::new(), None));

    unsafe extern "C" fn fake_win_dl(
      _: *mut c_void,
      id: u32,
      url: *const c_char,
      opts: *const c_char,
    ) -> i32 {
      let u = unsafe { CStr::from_ptr(url) }
        .to_string_lossy()
        .into_owned();
      let o = if opts.is_null() {
        None
      } else {
        Some(
          unsafe { CStr::from_ptr(opts) }
            .to_string_lossy()
            .into_owned(),
        )
      };
      *LAST_DL.lock().unwrap() = (id, u.clone(), o);
      if !u.starts_with("http://") && !u.starts_with("https://") {
        return ffi::LAUFEY_WEBVIEW_NOT_ALLOWED_URL as i32;
      }
      if id == 0 {
        return ffi::LAUFEY_WEBVIEW_NO_WINDOW as i32;
      }
      ffi::LAUFEY_WEBVIEW_OK as i32
    }

    unsafe extern "C" fn fake_wv_dl(
      _: *mut c_void,
      id: u32,
      url: *const c_char,
      opts: *const c_char,
    ) -> i32 {
      let u = unsafe { CStr::from_ptr(url) }
        .to_string_lossy()
        .into_owned();
      let o = if opts.is_null() {
        None
      } else {
        Some(
          unsafe { CStr::from_ptr(opts) }
            .to_string_lossy()
            .into_owned(),
        )
      };
      *LAST_DL.lock().unwrap() = (id, u.clone(), o);
      if !u.starts_with("http://") && !u.starts_with("https://") {
        return ffi::LAUFEY_WEBVIEW_NOT_ALLOWED_URL as i32;
      }
      if id == 0 {
        return ffi::LAUFEY_WEBVIEW_CLOSED as i32;
      }
      ffi::LAUFEY_WEBVIEW_OK as i32
    }

    let mut api: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    api.window_download_url = Some(fake_win_dl);
    api.webview_download_url = Some(fake_wv_dl);

    assert_eq!(
      window_download_url_with(
        &api,
        5,
        "https://example.com/a.zip",
        Some("{}")
      ),
      Ok(())
    );
    assert_eq!(
      *LAST_DL.lock().unwrap(),
      (5, "https://example.com/a.zip".into(), Some("{}".into()))
    );
    assert_eq!(
      window_download_url_with(&api, 5, "file:///etc/passwd", None),
      Err(WebViewError::NotAllowedUrl)
    );
    assert_eq!(
      window_download_url_with(&api, 0, "https://example.com/a.zip", None),
      Err(WebViewError::NoWindow)
    );

    assert_eq!(
      webview_download_url_with(&api, 9, "https://example.com/b.zip", None),
      Ok(())
    );
    assert_eq!(
      *LAST_DL.lock().unwrap(),
      (9, "https://example.com/b.zip".into(), None)
    );
    assert_eq!(
      webview_download_url_with(&api, 9, "javascript:alert(1)", None),
      Err(WebViewError::NotAllowedUrl)
    );
    assert_eq!(
      webview_download_url_with(&api, 0, "https://example.com/b.zip", None),
      Err(WebViewError::Closed)
    );
  }
}
