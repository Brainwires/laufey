// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views (API 58): the rules every backend shares, with no OS API,
// so they are tested once (webview_test.cc). See docs/webviews.md.
//
//   - ParseWebViewOptions: create_webview's options JSON, validated (status
//     LAUFEY_WEBVIEW_INVALID / NOT_ALLOWED_URL with a message).
//   - IsAllowedWebViewUrl / IsAllowedWebViewNavigation: what a web view may
//     load (http(s) with a host; the view's own navigations may also be
//     about:blank).
//   - Partitions: IsValidPartitionName, IsEphemeralPartition,
//     PartitionDirName (a directory name under the app data directory),
//     PartitionUuid (a stable UUID per name, for engines that key stores by
//     UUID: WKWebsiteDataStore).
//   - The JSON of each event and of webview_state.
//   - kWebViewEvalWrapper / WebViewEvalScript: the script engines without a
//     protocol-level evaluate run (WKWebView, WebKitGTK), and
//     ParseWebViewEvalEnvelope, which reads its answer back.
//   - Keys: ParseWebViewForwardKeys ("forwardKeys", accelerator strings; a
//     leading '!' puts an entry before the app menu's accelerators),
//     WebViewKeyAccelerator / WebViewKeyMatches / WebViewKeyMatchesBeforeMenu
//     (a keydown, as DOM `code` and modifiers, against them), the KEY event's
//     JSON, and WebViewHeldKeys (the forwarded keydowns whose keyup is owed
//     to the app).
//   - Downloads and permission requests the app decides (API 59,
//     "downloads": "app" / "permissions": "app"): CheckWebViewOptionsSupported
//     (an engine without them refuses the option), the DOWNLOAD and
//     PERMISSION_REQUEST events' JSON, the ids, which
//     webview_download_control action each download phase takes
//     (WebViewDownloadAccepts), the SAVE path check
//     (IsValidWebViewDownloadPath) and the progress throttle.
//   - WebViewSinks: id allocation, each view's window and event sink, the
//     per-window limit, and the exactly-once CLOSED; popup views
//     ("allowPopups": "window") reporting through their opener's sink.
//   - Popup windows: WebViewPopupWindowGeometry (window features to a
//     window), the NEW_WINDOW "popup-window" JSON, and the backend's
//     WebViewPopupWindowHost (how an engine opens / closes a popup's window).
//   - WebViewChromiumLinkClickDisposition: CEF's link-click dispositions,
//     checked against the input laufey saw.

#ifndef LAUFEY_WEBVIEW_H_
#define LAUFEY_WEBVIEW_H_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "laufey.h"
#include "laufey_system.h"

namespace laufey_common {

// kWindow: a popup opens in a new top-level window of the app's, hosting a
// view of the opener's partition (LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS).
enum class WebViewPopups { kSameView, kBrowser, kDeny, kWindow };
// kApp (API 59): the app decides each download / permission request from the
// view's DOWNLOAD / PERMISSION_REQUEST events.
enum class WebViewDownloads { kDeny, kAsk, kBrowser, kApp };
enum class WebViewPermissions { kDeny, kAsk, kApp };
enum class AutoplayPolicy { Allow, UserGesture, NoAudio };

struct WebViewColor {
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  uint8_t a = 255;
};

constexpr const char* kDefaultWebViewPartition = "webview:default";

struct WebViewBounds {
  double x = 0;
  double y = 0;
  double width = 0;
  double height = 0;
};

struct WebViewOptions {
  std::string url;
  WebViewBounds bounds;
  std::string partition = kDefaultWebViewPartition;
  bool visible = true;
  WebViewPopups popups = WebViewPopups::kSameView;
  WebViewDownloads downloads = WebViewDownloads::kDeny;
  WebViewPermissions permissions = WebViewPermissions::kDeny;
  std::string user_agent;         // empty: the engine's own
  bool app_context_menu = false;  // "contextMenu": "app"
  bool clipboard_read = false;
  bool clipboard_write = true;  // on a user gesture
  // "forwardKeys", each in its canonical form (CanonicalAccelerator), with
  // its leading '!' when it goes before the app menu's accelerators.
  std::vector<std::string> forward_keys;
  // Not an option (never parsed): the view is a popup's, alone in the window
  // laufey opened for it ("allowPopups": "window"). It fills the window's
  // page area whatever its bounds say, the window's title follows its page,
  // the page's window.close() closes the window, and closing the view closes
  // the window.
  bool popup_window = false;
  // API 69 creation-time options.
  bool has_inspectable = false;
  bool inspectable = false;
  std::string file_url;
  std::string read_access_url;
  bool has_block_third_party_cookies = false;
  bool block_third_party_cookies = false;
  bool has_global_privacy_control = false;
  bool global_privacy_control = false;
  // API 72 creation-time options.
  bool isolated_process = false;
  // API 73 creation-time options.
  bool has_autoplay_policy = false;
  AutoplayPolicy autoplay_policy = AutoplayPolicy::Allow;
  bool has_background_color = false;
  WebViewColor background_color{0, 0, 0, 255};
};

// "forwardKeys" limits: entries, and characters per entry.
constexpr size_t kMaxWebViewForwardKeys = 64;
constexpr size_t kMaxWebViewForwardKeyLength = 64;

// Parses webview_set_forward_keys' JSON array of accelerator strings (the
// menu / global shortcut syntax, ParseAccelerator; CmdOrCtrl is Command on
// macOS, Ctrl elsewhere) into their canonical forms, duplicates dropped. A
// leading '!' ("!CmdOrCtrl+W") is kept on the canonical form: that entry is
// matched before the app menu's accelerators (WebViewKeyMatchesBeforeMenu).
// LAUFEY_WEBVIEW_OK or LAUFEY_WEBVIEW_INVALID (not an array of strings, more
// than kMaxWebViewForwardKeys entries, one longer than
// kMaxWebViewForwardKeyLength or not an accelerator; `error` says which).
int32_t ParseWebViewForwardKeys(const std::string& json_array,
                                std::vector<std::string>* out,
                                std::string* error);

// Parses "transparent" (case-insensitive) or hex #RGB, #RRGGBB, #RRGGBBAA
// (ASCII hex digits only, exact length 4, 7 or 9).
bool ParseWebViewColor(const std::string& input, WebViewColor* out);

// Parses and validates create_webview's options. Returns LAUFEY_WEBVIEW_OK,
// LAUFEY_WEBVIEW_INVALID (bad JSON, a missing / mistyped / unknown-valued
// field, bad bounds or partition; `error` says which) or
// LAUFEY_WEBVIEW_NOT_ALLOWED_URL.
int32_t ParseWebViewOptions(const std::string& json, WebViewOptions* out,
                            std::string* error);

// LAUFEY_WEBVIEW_OK, or LAUFEY_WEBVIEW_INVALID with a message when the
// options ask for "downloads": "app", "permissions": "app" or "allowPopups":
// "window" and `capabilities` (the backend's webview_capabilities) lacks
// LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS / _PERMISSION_REQUESTS / _POPUP_WINDOWS:
// an app that meant to decide them itself (or to get its popups as windows)
// must never get the engine's default instead.
// Every backend calls it right after ParseWebViewOptions.
int32_t CheckWebViewOptionsSupported(const WebViewOptions& options,
                                     uint32_t capabilities, std::string* error);

// The LAUFEY_WEBVIEW_CAP_WEBAUTHN_* bits of an engine whose page WebAuthn
// goes through the OS for any relying party: PLATFORM where `passkey_caps`
// (LAUFEY_PASSKEY_* flags, as PasskeyCapabilitiesWin / _Mac report them)
// has LAUFEY_PASSKEY_PLATFORM_AUTHENTICATOR, SECURITY_KEY where it has
// LAUFEY_PASSKEY_SECURITY_KEYS. `any_rp`: whether the engine lets a page
// use an arbitrary RP ID at all (WKWebView: only with the web-browser
// public-key-credential entitlement); false yields 0.
uint32_t WebViewWebAuthnCapabilities(uint32_t passkey_caps, bool any_rp);

// Finite, width / height >= 0, and every value within +-1e6 CSS pixels.
bool IsValidWebViewBounds(double x, double y, double width, double height);

// What create_webview / webview_navigate accept: an absolute http(s) URL
// with a host, no whitespace or control characters
// (IsAllowedExternalLinkUrl's rule).
bool IsAllowedWebViewUrl(const std::string& url);

// What the view's own navigations (links, scripts, redirects) may load:
// IsAllowedWebViewUrl, plus about:blank / about:srcdoc. Anything else
// (file:, data:, javascript:, the app's custom schemes, mailto:) is
// cancelled.
bool IsAllowedWebViewNavigation(const std::string& url);

// API 69: validates a file:// URL and checks it is contained within
// `read_access_url` (which must itself be a valid file:// URL equal to
// `file_url` or an ancestor directory of it). Rejects control chars, `..`
// traversal segments, and non-file schemes.
bool IsAllowedWebViewFileUrl(const std::string& file_url,
                             const std::string& read_access_url);

// API 69: IsAllowedWebViewNavigation, plus file:// URLs strictly inside
// `read_access_url` when non-empty.
bool IsAllowedWebViewNavigationWithFileRoot(const std::string& url,
                                            const std::string& read_access_url);

// API 69: per-partition privacy policy.
struct WebViewPrivacyPolicy {
  bool has_block_third_party_cookies = false;
  bool block_third_party_cookies = false;
  bool has_global_privacy_control = false;
  bool global_privacy_control = false;
  // API 72 creation-time options.
  bool isolated_process = false;
};
int32_t ParseWebViewPrivacyPolicy(const std::string& json,
                                  WebViewPrivacyPolicy* out,
                                  std::string* error);

// API 69: PDF export options for webview_print_to_pdf.
struct WebViewPdfOptions {
  bool landscape = false;
  bool print_background = true;
  double scale = 1.0;
  double paper_width_in = 8.5;
  double paper_height_in = 11.0;
  double margin_top_in = 0.4;
  double margin_bottom_in = 0.4;
  double margin_left_in = 0.4;
  double margin_right_in = 0.4;
  std::string page_ranges;
};
int32_t ParseWebViewPdfOptions(const std::string& json, WebViewPdfOptions* out,
                               std::string* error);

// API 69: shared helpers and JSON builders.
std::string WebViewBase64Encode(const uint8_t* data, size_t len);
std::string WebViewProcessTerminatedJson(const char* reason, bool has_exit_code,
                                         int32_t exit_code);
std::string WebViewResponsiveJson(bool responsive);
std::string WebViewSecurityInfoJson(
    const char* state, const std::string& protocol, const std::string& cipher,
    const std::vector<std::string>& errors,
    const std::vector<std::string>& chain_der_b64);
std::string WebViewCertErrorJson(uint64_t id, const char* state,
                                 const std::string& url,
                                 const std::string& host, bool is_main_frame,
                                 const std::vector<std::string>& errors,
                                 const std::vector<std::string>& chain_der_b64);
std::string WebViewProcessInfoJson(bool has_pid, uint32_t pid,
                                   bool has_memory_bytes, uint64_t memory_bytes,
                                   bool has_cpu_percent = false,
                                   double cpu_percent = 0.0);

// API 72: extended capture options, cookies, Now Playing & media commands.
struct WebViewCaptureClip {
  double x = 0;
  double y = 0;
  double width = 0;
  double height = 0;
};
struct WebViewCaptureOptions {
  int32_t format = LAUFEY_WEBVIEW_CAPTURE_PNG;
  int32_t quality = 85;
  double scale = 0.0;
  bool full_page = false;
  bool has_clip = false;
  WebViewCaptureClip clip;
};
int32_t ParseWebViewCaptureOptions(const std::string& json,
                                   WebViewCaptureOptions* out,
                                   std::string* error);

struct WebViewCookieFields {
  std::string name;
  std::string value;
  std::string domain;
  std::string path;
  bool has_expires = false;
  double expires = 0.0;  // Unix seconds
  bool http_only = false;
  bool secure = false;
  std::string same_site;  // "none" | "lax" | "strict" | ""
  bool session = false;
};
std::string WebViewCookieListJson(
    const std::vector<WebViewCookieFields>& cookies);
struct WebViewDeleteCookieRequest {
  std::string name;
  std::string domain;
  std::string path;  // empty matches any path
};
int32_t ParseWebViewDeleteCookie(const std::string& json,
                                 WebViewDeleteCookieRequest* out,
                                 std::string* error);
bool CookieDomainMatches(const std::string& cookie_domain,
                         const std::string& filter_domain);
bool CookieDomainEquals(const std::string& a, const std::string& b);

struct WebViewNowPlayingFields {
  bool active = true;
  bool has_title = false;
  std::string title;
  bool has_artist = false;
  std::string artist;
  bool has_album = false;
  std::string album;
  bool has_artwork = false;
  std::string artwork;
  bool has_playing = false;
  bool playing = false;
  bool has_duration = false;
  double duration_sec = 0.0;
  bool has_position = false;
  double position_sec = 0.0;
  bool has_can_next = false;
  bool can_next = false;
  bool has_can_previous = false;
  bool can_previous = false;
};
int32_t ParseWebViewNowPlaying(const std::string& json,
                               WebViewNowPlayingFields* out,
                               std::string* error);
std::string WebViewMediaCommandJson(const char* command,
                                    bool has_position = false,
                                    double position_sec = 0.0);
std::string WebViewSuspendedJson(bool suspended);

// API 71: media state (Wave 2), CDP event (Wave 3), and extension info/events
// (Wave 4).
struct WebViewMediaStateFields {
  bool playing = false;
  bool audible = false;
  bool muted = false;
  bool pip = false;
  std::string title;
  std::string artist;
  std::string artwork;
};
std::string WebViewMediaStateJson(const WebViewMediaStateFields& f);
std::string WebViewCdpEventJson(const std::string& method,
                                const std::string& params_json);
struct WebViewExtensionInfoFields {
  std::string id;
  std::string name;
  std::string version;
  bool enabled = true;
  std::string partition;
  std::string path;
  bool has_popup = false;
};
std::string WebViewExtensionInfoJson(const WebViewExtensionInfoFields& f);
std::string WebViewExtensionListJson(
    const std::vector<WebViewExtensionInfoFields>& items);
std::string WebViewExtensionActionEventJson(const std::string& partition,
                                            const std::string& extension_id,
                                            const std::string& badge_text,
                                            const std::string& title,
                                            bool enabled);
std::string WebViewExtensionPermissionEventJson(
    uint64_t request_id, const std::string& partition,
    const std::string& extension_id,
    const std::vector<std::string>& permissions,
    const std::vector<std::string>& origins);

// Document-start JS setting navigator.globalPrivacyControl = true.
extern const char kWebViewGpcScript[];
// WebKit content-blocker rule list JSON blocking third-party cookies.
extern const char kWebViewBlock3pCookiesRuleJson[];
// Reserved internal identifier for WKWebView/WebKitGTK 3P cookie rule list.
constexpr const char* kWebView3pCookiesRuleId = "__laufey_3p_cookies";

// 1..64 characters of [A-Za-z0-9._:-], the first alphanumeric.
bool IsValidPartitionName(const std::string& name);

// "ephemeral" or "ephemeral:<anything>": kept in memory only.
bool IsEphemeralPartition(const std::string& name);

// A directory name for a persistent partition (':' becomes '~', which a
// valid name never contains, so distinct names never share a directory).
std::string PartitionDirName(const std::string& name);

// A stable, name-derived RFC 4122 version-5-shaped UUID (16 bytes).
std::array<uint8_t, 16> PartitionUuid(const std::string& name);
// The same as "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", upper case.
std::string PartitionUuidString(const std::string& name);

// --- Event and state JSON -------------------------------------------------

std::string WebViewTitleJson(const std::string& title);
std::string WebViewUrlJson(const std::string& url, bool can_go_back,
                           bool can_go_forward);
// `state` is one of "loading", "interactive", "complete", "failed"; the
// error fields are written only for "failed".
std::string WebViewLoadJson(const char* state, const std::string& url,
                            const char* error_code = nullptr,
                            const std::string& error_message = std::string());
// `level` one of "log", "info", "warn", "error", "debug" (anything else is
// written as "log"); `line` <= 0 and an empty `source` are left out.
std::string WebViewConsoleJson(const char* level, const std::string& message,
                               const std::string& source, int line);
// `reason` (nullptr: left out) says why laufey moved the focus itself:
// kWebViewFocusHidden (the focused view was hidden) or kWebViewFocusBlur
// (webview_command BLUR).
std::string WebViewFocusJson(bool focused, const char* reason = nullptr);
constexpr const char* kWebViewFocusHidden = "hidden";
constexpr const char* kWebViewFocusBlur = "blur";
// NEW_WINDOW's disposition: kWebViewNewWindowPopup / kWebViewNewWindowTab
// for a refused popup (only under allowPopups "deny"), or what
// WebViewLinkClickDisposition gives for a link the user asked to open
// elsewhere (whatever allowPopups says).
constexpr const char* kWebViewNewWindowPopup = "popup";
constexpr const char* kWebViewNewWindowTab = "tab";
constexpr const char* kWebViewNewWindowBackgroundTab = "background-tab";
constexpr const char* kWebViewNewWindowForegroundTab = "foreground-tab";
// A link activation's disposition, browser style: with the platform's
// primary modifier (`primary_modifier`: Cmd on macOS, Ctrl elsewhere) held
// or by the middle button, kWebViewNewWindowBackgroundTab, or
// kWebViewNewWindowForegroundTab with Shift also held. nullptr: an ordinary
// activation, which navigates as usual.
const char* WebViewLinkClickDisposition(bool primary_modifier, bool shift,
                                        bool middle_button);
std::string WebViewNewWindowJson(const std::string& url,
                                 const char* disposition);
// A refused popup: "popup" when the page asked for window features, "tab"
// otherwise.
std::string WebViewNewWindowJson(const std::string& url, bool popup);

// CEF (Chromium) names the disposition of every popup / new-tab request,
// but says NEW_FOREGROUND_TAB for a plain target=_blank click as well as for
// a Ctrl+Shift one, so its word is checked against the input laufey saw:
// `chromium` is what Chromium said, `user_gesture` whether a user action
// started it, and `primary` / `shift` / `middle` the modifiers and button of
// the click (or the keys held now). The tab disposition of a link the user
// opened elsewhere (as WebViewLinkClickDisposition), or nullptr for anything
// else (a popup, which the view's allowPopups decides):
//   - NEW_BACKGROUND_TAB comes only from such a click: background-tab, or
//     foreground-tab when Shift was seen;
//   - NEW_FOREGROUND_TAB is one only when the input says so (a primary
//     modifier, or the middle button, with Shift);
//   - any other disposition, or no user gesture, is never one.
enum class WebViewChromiumDisposition {
  kForegroundTab,
  kBackgroundTab,
  kOther
};
const char* WebViewChromiumLinkClickDisposition(
    WebViewChromiumDisposition chromium, bool user_gesture, bool primary,
    bool shift, bool middle);

// --- Popup windows ("allowPopups": "window") --------------------------------

constexpr const char* kWebViewNewWindowPopupWindow = "popup-window";
// A popup window's content size without (or outside) the page's window
// features, in CSS pixels.
constexpr int kWebViewPopupDefaultWidth = 800;
constexpr int kWebViewPopupDefaultHeight = 600;
constexpr int kWebViewPopupMinSize = 100;
constexpr int kWebViewPopupMaxSize = 8192;
// The most popup views open at once under one view create_webview made (its
// popups, theirs, ...); one more is refused like a popup under "deny".
constexpr size_t kMaxWebViewPopupWindows = 16;

// The page's window features (window.open's width / height / left / top),
// each where it was given.
struct WebViewPopupFeatures {
  bool has_x = false;
  bool has_y = false;
  bool has_width = false;
  bool has_height = false;
  double x = 0;
  double y = 0;
  double width = 0;
  double height = 0;
};

// The window a popup opens in: its content size (the features' size, else
// the default; each clamped to kWebViewPopupMinSize..kWebViewPopupMaxSize)
// and, when the page gave left or top, its position on the screen (the other
// one 0; each clamped to +-kWebViewPopupMaxPosition).
struct WebViewPopupGeometry {
  int width = kWebViewPopupDefaultWidth;
  int height = kWebViewPopupDefaultHeight;
  bool has_position = false;
  int x = 0;
  int y = 0;
};
constexpr int kWebViewPopupMaxPosition = 100000;
WebViewPopupGeometry WebViewPopupWindowGeometry(const WebViewPopupFeatures& f);

// NEW_WINDOW for a popup that opened in a window of its own:
// {"url", "disposition": "popup-window", "windowId", "webviewId"}.
std::string WebViewPopupWindowJson(const std::string& url, uint32_t window_id,
                                   uint32_t webview_id);
// A popup view's CLOSED: {"openerId": n} (the view that opened it), which
// tells the embedder this CLOSED does not end the sink's user_data.
std::string WebViewPopupClosedJson(uint32_t opener_id);

// How a backend opens and closes the window of a popup ("allowPopups":
// "window"). The backend's runtime loader sets it once; the engines' child
// view code calls it on the UI thread. Unset members: no popup windows
// (CreateWebViewPopupWindow answers 0).
struct WebViewPopupWindowHost {
  // Allocates a window id and creates an ordinary top-level window (as
  // create_window does) with `geometry`'s content size, moved to its
  // position when it has one, and shown. The window's page stays blank (the
  // popup's view covers it). 0: refused (the app is quitting). Where the
  // backend builds windows asynchronously (WKWebView) the window may exist
  // only once the UI thread's queue has run past the call.
  std::function<uint32_t(const WebViewPopupGeometry& geometry)> create_window;
  // close_window for it (the close the app would make).
  std::function<void(uint32_t window_id)> close_window;
  // set_title for it.
  std::function<void(uint32_t window_id, const std::string& title)> set_title;
  // Sizes (content size) and, when it has a position, moves it: for an
  // engine that learns the page's window features only once the window is
  // open (WebKitGTK's ready-to-show).
  std::function<void(uint32_t window_id, const WebViewPopupGeometry& geometry)>
      place_window;
};
void SetWebViewPopupWindowHost(WebViewPopupWindowHost host);
// 0 when no host is set or it refused.
uint32_t CreateWebViewPopupWindow(const WebViewPopupGeometry& geometry);
void CloseWebViewPopupWindow(uint32_t window_id);
void SetWebViewPopupWindowTitle(uint32_t window_id, const std::string& title);
void PlaceWebViewPopupWindow(uint32_t window_id,
                             const WebViewPopupGeometry& geometry);
bool HasWebViewPopupWindowHost();
std::string WebViewFindResultJson(int matches, int active_match);

struct WebViewContextMenuFields {
  double x = 0;
  double y = 0;
  std::string link_url;        // empty: left out
  std::string image_url;       // empty: left out
  std::string selection_text;  // empty: left out
  bool is_editable = false;
  const char* media_type = nullptr;  // "image", "video", "audio", "canvas",
                                     // "plugin"; nullptr: left out
};
std::string WebViewContextMenuJson(const WebViewContextMenuFields& f);

// The KEY event: a keydown matching "forwardKeys" (`forwarded`), the keyup
// of such a keydown (`type` "keyup", `forwarded`), or a keydown the page did
// not handle.
struct WebViewKeyFields {
  const char* type = "keydown";  // "keydown" or "keyup"
  std::string key;               // DOM KeyboardEvent.key
  std::string code;              // DOM KeyboardEvent.code
  bool alt_key = false;
  bool ctrl_key = false;
  bool meta_key = false;  // Command on macOS, the Windows / Super key elsewhere
  bool shift_key = false;
  bool repeat = false;
  bool forwarded = false;
};
std::string WebViewKeyJson(const WebViewKeyFields& f);

// The accelerator a keydown is (its DOM `code` names the physical key, as
// accelerators do; `meta` is kModSuper), or false when the code names no
// accelerator key (a modifier, an unmapped key, "Unidentified").
bool WebViewKeyAccelerator(const std::string& code, bool alt, bool ctrl,
                           bool meta, bool shift, Accelerator* out);

// Whether that keydown is one of `forward_keys` (canonical forms, as
// ParseWebViewForwardKeys returns them, with or without the '!').
bool WebViewKeyMatches(const std::vector<std::string>& forward_keys,
                       const std::string& code, bool alt, bool ctrl, bool meta,
                       bool shift);
// Whether it is one of the entries with a leading '!': those are matched
// before the app menu's accelerators (the others after them).
bool WebViewKeyMatchesBeforeMenu(const std::vector<std::string>& forward_keys,
                                 const std::string& code, bool alt, bool ctrl,
                                 bool meta, bool shift);

// The forwarded keydowns still held: each one's keyup goes to the app too
// (its page never saw the keydown), matched by the physical key (`code`)
// whatever modifiers are down by then. A view whose keyboard focus goes
// (or whose app is deactivated) releases them all at once, so a keyup that
// went elsewhere still ends the hold.
class WebViewHeldKeys {
 public:
  // Notes a forwarded keydown (a repeat of a held key changes nothing).
  void Press(const std::string& code, const std::string& key);
  // The keyup of `code`: true (with the keydown's `key`) when it was held,
  // and it no longer is.
  bool Release(const std::string& code, std::string* key);
  // The keyup fields of every held key (no modifiers, forwarded), oldest
  // first; none is held afterwards.
  std::vector<WebViewKeyFields> ReleaseAll();
  bool empty() const {
    return keys_.empty();
  }

 private:
  std::vector<std::pair<std::string, std::string>> keys_;  // code, key
};

// --- Downloads the app decides (API 59) ------------------------------------

// A process-unique download id (never 0, never reused). Any thread.
uint32_t NextWebViewDownloadId();

// The DOWNLOAD event's "state".
constexpr const char* kWebViewDownloadRequested = "requested";
constexpr const char* kWebViewDownloadProgressing = "progressing";
constexpr const char* kWebViewDownloadCompleted = "completed";
constexpr const char* kWebViewDownloadCancelled = "cancelled";
constexpr const char* kWebViewDownloadInterrupted = "interrupted";
// The "reason" of an interrupted download.
constexpr const char* kWebViewDownloadReasonNetwork = "network";
constexpr const char* kWebViewDownloadReasonServer = "server";
constexpr const char* kWebViewDownloadReasonFile = "file";
constexpr const char* kWebViewDownloadReasonCrash = "crash";
constexpr const char* kWebViewDownloadReasonFailed = "failed";

struct WebViewDownloadFields {
  uint32_t id = 0;
  const char* state = kWebViewDownloadRequested;
  std::string url;
  // The engine's suggestion; written through SanitizeDownloadFileName
  // (laufey_downloads.h), so always a bare file name.
  std::string filename;
  std::string mime_type;       // empty: left out
  int64_t total_bytes = -1;    // < 0: unknown, left out
  int64_t received_bytes = 0;  // < 0 is written as 0
  std::string path;            // empty: left out
  bool paused = false;         // false: left out
  // "canResume": written for "progressing" (where it is known) and
  // "interrupted"; < 0: left out.
  int can_resume = -1;
  const char* reason = nullptr;  // "interrupted" only; nullptr: "failed"
};
std::string WebViewDownloadJson(const WebViewDownloadFields& f);

// Where a download the app decides is in its life, as
// webview_download_control sees it.
enum class WebViewDownloadPhase {
  kRequested,    // "requested" sent; waiting for SAVE / SAVE_AS / CANCEL
  kChoosing,     // SAVE_AS: the save panel is up
  kProgressing,  // being written
  kPaused,       // paused by PAUSE
  kInterrupted,  // "interrupted" with "canResume": true
  kDone,         // its last event was sent
};
// LAUFEY_WEBVIEW_OK when a download in `phase` takes `action`
// (LAUFEY_WEBVIEW_DOWNLOAD_*), LAUFEY_WEBVIEW_UNSUPPORTED for PAUSE / RESUME
// when `can_pause` is false (the engine lacks
// LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE), else LAUFEY_WEBVIEW_INVALID:
//   SAVE, SAVE_AS  kRequested
//   CANCEL         every phase but kDone
//   PAUSE          kProgressing
//   RESUME         kPaused, kInterrupted
int32_t WebViewDownloadAccepts(WebViewDownloadPhase phase, int32_t action,
                               bool can_pause);

// What SAVE's `path` must be: UTF-8 without control characters, absolute
// (a drive or UNC path on Windows), at most 4096 bytes, not ending in a
// separator, in a directory that exists, and not itself a directory or a
// symbolic link (the engine would write through it). `error` says which.
bool IsValidWebViewDownloadPath(const std::string& path, std::string* error);
// SAVE's path as the engines take it: a Windows verbatim path
// ("\\\\?\\C:\\dir\\f", "\\\\?\\UNC\\server\\share\\f"; what a path
// canonicalized by Rust or Win32 looks like) without its prefix, which the
// engines' own path handling refuses. Any other path is returned unchanged.
std::string NormalizeWebViewDownloadPath(const std::string& path);
// The same without touching the file system (the syntax rules only), for
// tests of the other platform's rules.
bool IsWellFormedWebViewDownloadPath(const std::string& path, bool windows,
                                     std::string* error);

// "progressing" events: at most one per kWebViewDownloadProgressInterval
// per download. Ready() is true the first time and then once the interval
// has passed since the last true; a pause, resume or final event is sent
// without asking.
constexpr int kWebViewDownloadProgressIntervalMs = 200;
class WebViewProgressThrottle {
 public:
  bool Ready(int64_t now_ms);

 private:
  bool sent_ = false;
  int64_t last_ms_ = 0;
};

// A fallback for an engine whose download state change can come late or not
// at all (WebView2's StateChanged on a loaded machine): while a decided
// download may still end, its state is read every
// kWebViewDownloadPollIntervalMs, until kWebViewDownloadPollGraceMs after its
// last sign of life (SAVE, RESUME, bytes received). Touch() arms or extends
// it; Due() is true while armed and inside the grace, and disarms it past
// the grace; Stop() disarms it.
constexpr int kWebViewDownloadPollIntervalMs = 1000;
constexpr int64_t kWebViewDownloadPollGraceMs = 5 * 60 * 1000;
class WebViewDownloadPoll {
 public:
  void Touch(int64_t now_ms);
  void Stop();
  bool Due(int64_t now_ms);
  bool Armed() const {
    return armed_;
  }

 private:
  bool armed_ = false;
  int64_t until_ms_ = 0;
};

// A download's state as the engine reports it.
enum class WebViewEngineDownloadState {
  kInProgress,
  kInterrupted,
  kCompleted,
};
// Whether a poll that read `state` hands the download to the engine's state
// change handling (which sends its last event, or "interrupted"): a
// completed download always (the handler takes it out, so the event goes
// once); an interruption that is not the engine's pause (`user_paused`) only
// while the download is still progressing with no PAUSE on its way (the
// handler then moves it out of kProgressing, so again once); never a
// download still in progress, or one that is not decided.
bool WebViewDownloadPollReports(WebViewDownloadPhase phase,
                                WebViewEngineDownloadState state,
                                bool user_paused, bool pause_in_flight);

// --- Permission requests the app answers (API 59) ----------------------------

// A process-unique permission request id (never 0, never reused). Any thread.
uint32_t NextWebViewPermissionId();

// The names in PERMISSION_REQUEST's "permissions".
constexpr const char* kWebViewPermissionCamera = "camera";
constexpr const char* kWebViewPermissionMicrophone = "microphone";
constexpr const char* kWebViewPermissionScreen = "screen";
constexpr const char* kWebViewPermissionGeolocation = "geolocation";
constexpr const char* kWebViewPermissionNotifications = "notifications";
constexpr const char* kWebViewPermissionMidi = "midi";
constexpr const char* kWebViewPermissionPointerLock = "pointer-lock";
constexpr const char* kWebViewPermissionStorageAccess = "storage-access";
constexpr const char* kWebViewPermissionSensors = "sensors";
constexpr const char* kWebViewPermissionClipboardRead = "clipboard-read";
constexpr const char* kWebViewPermissionWindowManagement = "window-management";
constexpr const char* kWebViewPermissionLocalFonts = "local-fonts";
constexpr const char* kWebViewPermissionFileSystem = "file-system";
constexpr const char* kWebViewPermissionMultipleDownloads =
    "multiple-downloads";
constexpr const char* kWebViewPermissionAutoplay = "autoplay";

struct WebViewPermissionFields {
  uint32_t id = 0;
  std::string origin;  // the requesting origin ("https://example.com")
  std::vector<std::string> permissions;  // kWebViewPermission*, in this order
  // The frame that asked, where the engine says: < 0 unknown ("frame" is
  // left out), 0 a subframe, 1 the main frame.
  int frame_is_main = -1;
  std::string frame_origin;  // empty: left out
};
std::string WebViewPermissionRequestJson(const WebViewPermissionFields& f);
// {"id": id, "state": "cancelled"}
std::string WebViewPermissionCancelledJson(uint32_t id);

// The origin of an absolute URL as PERMISSION_REQUEST reports it:
// "scheme://host[:port]" in lower case with the scheme's default port left
// out, the URL's path, query, fragment and credentials dropped. "" when
// `url` has no host (about:blank, data:).
std::string WebViewOriginOf(const std::string& url);

// Zoom factors webview_set_zoom accepts.
bool IsValidWebViewZoom(double factor);

struct WebViewStateFields {
  std::string url;
  std::string title;
  const char* load = "complete";
  bool can_go_back = false;
  bool can_go_forward = false;
  bool visible = true;
  WebViewBounds bounds;
  int32_t z_order = 0;
};
std::string WebViewStateJson(const WebViewStateFields& s);

// --- Evaluate ---------------------------------------------------------------
//
// For engines that run a function body with `await` but have no
// protocol-level evaluate: WebViewEvalScript(script) is an async function
// body that evaluates `script` (an indirect eval: the completion value of a
// classic script), awaits it, serializes it, and returns an envelope string:
//   {"ok":true,"json":"<the JSON>"}
//   {"ok":false,"kind":"error"|"not_serializable","message":"..."}
// The serializer refuses functions, symbols, bigints, DOM nodes, windows and
// cycles (not_serializable); undefined becomes null.
std::string WebViewEvalScript(const std::string& script);

// The serializer alone: a JS function expression `(value) => string` that
// throws a TypeError whose message starts with "not_serializable: " for a
// value JSON can't hold. Protocol-level evaluates (DevTools'
// Runtime.callFunctionOn) call it on the script's result.
extern const char kWebViewSerializeFunction[];

// Before it runs the script, WebViewEvalScript checks that the page lets
// `eval` run (a Content-Security-Policy without 'unsafe-eval' refuses it in
// every world): when it doesn't, the envelope is
//   {"ok":false,"kind":"eval_blocked","message":"..."}
// and nothing of the script ran, so the engine runs it again through its own
// evaluate, which no page CSP restricts (WKWebView's evaluateJavaScript:
// inFrame:inContentWorld:, WebKitGTK's webkit_web_view_evaluate_javascript).
// Never an embedder status: ParseWebViewEvalEnvelope's answer for it only.
constexpr int32_t kWebViewEvalBlocked = -1;
// Reads an envelope back: LAUFEY_WEBVIEW_OK with `text` the JSON, or
// SCRIPT_ERROR / NOT_SERIALIZABLE with `text` the message,
// kWebViewEvalBlocked, or FAILED when `envelope` is not one.
int32_t ParseWebViewEvalEnvelope(const std::string& envelope,
                                 std::string* text);

// --- Registry ---------------------------------------------------------------
//
// Ids are unique in the process and never reused. Emit and Close call the
// sink with the registry's lock held (a recursive mutex: a sink may call back
// into the registry), so a sink must not block; Close emits CLOSED exactly
// once and forgets the id, after which Emit for it does nothing.
class WebViewSinks {
 public:
  static WebViewSinks& Instance();

  // Allocates an id for a view of `window_id` with this sink, or returns 0
  // when the window already holds LAUFEY_WEBVIEW_MAX_PER_WINDOW views.
  uint32_t Add(uint32_t window_id, laufey_webview_event_fn fn, void* user_data);
  bool Has(uint32_t webview_id);
  // The window of `webview_id`, or 0.
  uint32_t WindowOf(uint32_t webview_id);
  size_t CountForWindow(uint32_t window_id);
  std::vector<uint32_t> ViewsOfWindow(uint32_t window_id);
  void Emit(uint32_t webview_id, int32_t kind, const std::string& detail);
  // Emits CLOSED and forgets the id. False when unknown (already closed).
  bool Close(uint32_t webview_id);
  // Drops an id without an event (a creation that failed after Add).
  void Abandon(uint32_t webview_id);

  // A popup view ("allowPopups": "window") that `opener_id` opened, in the
  // popup's window `window_id`. It has no sink of its own: its events go to
  // the sink of the view create_webview made at the root of its openers (the
  // owner) with the popup's own id, while that view is open; after the
  // owner's CLOSED nothing of the popup's is sent. Its own CLOSED carries
  // WebViewPopupClosedJson(opener_id) (not "{}"). 0 when the opener is
  // unknown, when the owner already has kMaxWebViewPopupWindows popups open,
  // or when the window is full.
  uint32_t AddPopup(uint32_t window_id, uint32_t opener_id);
  // Whether AddPopup would take one more popup of `opener_id` (its owner is
  // open and below the limit), so an engine opens no window in vain.
  bool CanAddPopup(uint32_t opener_id);
  // Whether `webview_id` is a popup view (AddPopup's).
  bool IsPopup(uint32_t webview_id);
  // The popup views open under `owner_id` (a create_webview view).
  size_t PopupCount(uint32_t owner_id);

  // Stacking among a window's views (webview_set_z_order): Add gives one
  // more than the window's highest. False for an unknown id.
  bool SetZOrder(uint32_t webview_id, int32_t z_order);
  bool Raise(uint32_t webview_id);  // one more than the window's highest
  bool Lower(uint32_t webview_id);  // one less than the window's lowest
  int32_t ZOrderOf(uint32_t webview_id);
  // The window's views bottom to top (z order, then creation order).
  std::vector<uint32_t> StackOrder(uint32_t window_id);

  // Test-only.
  void ResetForTest();

 private:
  struct Sink {
    uint32_t window_id;
    laufey_webview_event_fn fn;
    void* user_data;
    int32_t z_order;
    // A popup's: the view whose sink it reports through, and its opener;
    // 0 for a view create_webview made.
    uint32_t owner = 0;
    uint32_t opener = 0;
  };
  uint32_t AddLocked(uint32_t window_id, laufey_webview_event_fn fn,
                     void* user_data);
  // The open owner of `opener_id`'s popups if it may take one more, else 0.
  uint32_t PopupOwnerLocked(uint32_t opener_id);
  std::recursive_mutex mu_;
  std::map<uint32_t, Sink> sinks_;
  uint32_t next_id_ = 1;
};

}  // namespace laufey_common

#endif  // LAUFEY_WEBVIEW_H_
