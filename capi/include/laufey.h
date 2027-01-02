// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

#ifndef LAUFEY_H
#define LAUFEY_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// The version of this header. A backend sets `version` in its API table to
// the value it was built with, and the runtime side (the `laufey` crate's
// init_api) accepts only an exact match: runtime and backend must come from
// the same laufey release. "NULL on backends older than API version N" below
// records when an entry point appeared; a runtime that enforces the exact
// match never meets such a backend, but entry points a backend does not
// implement are still NULL and must be null-checked.
#define LAUFEY_API_VERSION 74

// Window handle types for get_window_handle_type
#define LAUFEY_WINDOW_HANDLE_UNKNOWN 0
#define LAUFEY_WINDOW_HANDLE_APPKIT 1
#define LAUFEY_WINDOW_HANDLE_WIN32 2
#define LAUFEY_WINDOW_HANDLE_X11 3
#define LAUFEY_WINDOW_HANDLE_WAYLAND 4

// Window creation flags for create_window_ex (bitmask).
//
// FRAMELESS removes the title bar and standard window chrome (border,
// traffic-light / caption buttons). NO_ACTIVATE creates a utility "panel"
// window that floats above normal windows and does not activate the app or
// steal key focus from the foreground app when shown — the combination used
// for tray / menu-bar popovers. On macOS NO_ACTIVATE maps to a
// non-activating NSPanel; on Windows to WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
// on Linux to a utility window type hint.
//
// TRANSPARENT_TITLEBAR keeps the standard window frame and traffic-light /
// caption buttons but makes the title bar transparent and lets the web
// content extend underneath it (Electron `titleBarStyle: 'hidden'`). The page
// can then draw its own toolbar in that strip, with the system buttons
// overlaid. The app is responsible for insetting its UI to clear the
// traffic-light buttons. macOS only for now; ignored by other backends.
//
// HIDDEN creates the OS window without mapping/showing it. The window stays
// invisible until the embedder calls `show` (or `focus`). This lets an app
// defer the first reveal until content has painted (see set_page_load_handler)
// so the user never sees the empty/black initial webview frame — particularly
// important on Wayland, where the compositor only ever presents committed
// buffers and the pre-load frame shows as solid black. API >= 27.
//
// TRANSPARENT creates the window with a transparent background so the alpha
// channel of the web content composites against whatever is behind the window
// (Electron `transparent: true`, Tauri `transparent: true`). The OS window is
// made non-opaque and the web engine is told not to paint an opaque backdrop,
// so any page region the document leaves transparent (e.g. `background:
// transparent` on the root) shows the desktop / windows underneath. Pair it
// with FRAMELESS for the common borderless-translucent look. This is distinct
// from `set_window_opacity`, which fades the whole window (chrome included) by
// a uniform factor; TRANSPARENT instead honors the page's own per-pixel alpha.
// Must be decided at creation time. Supported by the system-WebView backend on
// macOS and Linux (WebKitGTK) and by the Winit backend. The Windows WebView2
// and CEF backends paint an opaque window background in windowed mode and
// ignore this flag. API >= 28.
#define LAUFEY_WINDOW_FLAG_FRAMELESS (1u << 0)
#define LAUFEY_WINDOW_FLAG_NO_ACTIVATE (1u << 1)
#define LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR (1u << 2)
#define LAUFEY_WINDOW_FLAG_HIDDEN (1u << 3)
#define LAUFEY_WINDOW_FLAG_TRANSPARENT (1u << 4)

// OVERLAY (API >= 50) asks for a desktop overlay surface: on a Wayland
// compositor that implements wlr-layer-shell (wlroots compositors, KDE
// Plasma, COSMIC) the WebKitGTK backend makes the window a layer surface
// on the overlay layer through gtk-layer-shell (dlopen'd, optional): above
// every window, on every workspace, out of the task list, with no keyboard
// focus, and placeable with set_window_position (an anchor to the top-left
// edge plus margins). Everywhere else the flag is ignored and the window is
// an ordinary one (combine it with NO_ACTIVATE, set_window_level and
// set_visible_on_all_workspaces for the same effect where the OS allows).
// overlay_capabilities reports LAUFEY_OVERLAY_CAP_LAYER_SHELL where it takes
// effect.
#define LAUFEY_WINDOW_FLAG_OVERLAY (1u << 5)

// BACKGROUND_UNTHROTTLED and BACKGROUND_SUSPEND (API >= 51) choose what the
// web engine does to the window's page while the window is not on screen
// (created hidden, hidden, minimized or covered); without either the page is
// throttled (LAUFEY_BACKGROUND_THROTTLING_*, get_background_throttling).
// UNTHROTTLED wins when both are given. Decided at creation: WebKit reads it
// when it sets up the page.
#define LAUFEY_WINDOW_FLAG_BACKGROUND_UNTHROTTLED (1u << 6)
#define LAUFEY_WINDOW_FLAG_BACKGROUND_SUSPEND (1u << 7)

// MACOS_HIDDEN_ORDER_OUT (laufey 0.8.1) is for a BACKGROUND_UNTHROTTLED
// window on the macOS WebView backend. There WebKit runs a page at full rate
// only while its view is on screen, and a window ordered out never is, so by
// default such a window is hidden (hide_window, or created HIDDEN) by keeping
// it ordered in but invisible: fully transparent, passing every click
// through, never key or main, out of window cycling, Mission Control, the
// Window menu, screen sharing and accessibility, and reported as not visible.
// This flag asks for a window that is really removed instead (ordered out),
// whose hidden page the OS then throttles. Ignored everywhere else.
#define LAUFEY_WINDOW_FLAG_MACOS_HIDDEN_ORDER_OUT (1u << 8)

// --- Window state, screens and chrome (API >= 38) ---------------------------
//
// Window state bits returned by get_window_state and passed to the
// window-state handler. A window can be in more than one state at once where
// the OS allows it (e.g. MAXIMIZED and MINIMIZED for a minimized window that
// will restore to maximized, on platforms that report both).
#define LAUFEY_WINDOW_STATE_MAXIMIZED (1u << 0)
#define LAUFEY_WINDOW_STATE_MINIMIZED (1u << 1)
#define LAUFEY_WINDOW_STATE_FULLSCREEN (1u << 2)

// Actions for set_window_state.
#define LAUFEY_WINDOW_ACTION_MAXIMIZE 1
#define LAUFEY_WINDOW_ACTION_UNMAXIMIZE 2
#define LAUFEY_WINDOW_ACTION_MINIMIZE 3
// Un-minimize: the window returns to the state it had before it was
// minimized (maximized windows come back maximized).
#define LAUFEY_WINDOW_ACTION_RESTORE 4
#define LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN 5
#define LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN 6

// Title bar styles for set_window_titlebar_style.
//   DEFAULT       the platform's standard title bar.
//   HIDDEN        a transparent title bar with the content extended under it
//                 and the system buttons overlaid (the runtime form of
//                 LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR; Electron
//                 `titleBarStyle: 'hidden'`).
//   HIDDEN_INSET  HIDDEN with the macOS traffic lights inset from the window
//                 edge (Electron `titleBarStyle: 'hiddenInset'`).
#define LAUFEY_TITLEBAR_DEFAULT 0
#define LAUFEY_TITLEBAR_HIDDEN 1
#define LAUFEY_TITLEBAR_HIDDEN_INSET 2

// Title visibility for set_window_title_visibility (API >= 57).
//   VISIBLE  the title bar draws the window's title (the default).
//   HIDDEN   the title bar keeps its buttons and drag behaviour but draws no
//            title text; the window's title (set_title) still names it in the
//            Dock / taskbar, the Window menu, Mission Control and alt-tab.
#define LAUFEY_TITLE_VISIBLE 0
#define LAUFEY_TITLE_HIDDEN 1

// Toolbar styles for set_window_toolbar_style (API >= 57, macOS 11+): how an
// (empty) NSToolbar lays out the title bar.
//   AUTOMATIC       no toolbar of its own (the default; HIDDEN_INSET keeps
//                   its own inset toolbar in AppKit's automatic style).
//   UNIFIED         one tall bar, the title left-aligned like Finder / Safari.
//   UNIFIED_COMPACT UNIFIED, shorter.
//   EXPANDED        the title on its own row above the toolbar.
// The HIDDEN title bar style has no toolbar (HIDDEN_INSET is that look), so a
// style other than AUTOMATIC is refused there; see set_window_toolbar_style.
#define LAUFEY_TOOLBAR_STYLE_AUTOMATIC 0
#define LAUFEY_TOOLBAR_STYLE_UNIFIED 1
#define LAUFEY_TOOLBAR_STYLE_UNIFIED_COMPACT 2
#define LAUFEY_TOOLBAR_STYLE_EXPANDED 3

// Backdrops for set_window_backdrop.
//   NONE       remove any backdrop (the window is opaque again).
//   MICA       Windows 11 Mica (DWMSBT_MAINWINDOW).
//   ACRYLIC    Windows 11 Acrylic (DWMSBT_TRANSIENTWINDOW).
//   MICA_ALT   Windows 11 tabbed Mica (DWMSBT_TABBEDWINDOW).
//   VIBRANCY   macOS NSVisualEffectView behind the web view, with the
//              `material` argument (LAUFEY_VIBRANCY_*).
//   BLUR       the compositor blurs what is behind the window (KDE Plasma:
//              KWin's blur, on Wayland and X11; the WebView backend only).
//              On KDE Plasma ACRYLIC is the same blur.
// A backdrop only shows where the page leaves its background transparent:
// the backend makes the web view's own background transparent while one is
// set and restores it for NONE.
#define LAUFEY_BACKDROP_NONE 0
#define LAUFEY_BACKDROP_MICA 1
#define LAUFEY_BACKDROP_ACRYLIC 2
#define LAUFEY_BACKDROP_MICA_ALT 3
#define LAUFEY_BACKDROP_VIBRANCY 4
#define LAUFEY_BACKDROP_BLUR 5

// macOS vibrancy materials (the NSVisualEffectMaterial values, so they pass
// through unchanged).
#define LAUFEY_VIBRANCY_TITLEBAR 3
#define LAUFEY_VIBRANCY_SELECTION 4
#define LAUFEY_VIBRANCY_MENU 5
#define LAUFEY_VIBRANCY_POPOVER 6
#define LAUFEY_VIBRANCY_SIDEBAR 7
#define LAUFEY_VIBRANCY_HEADER_VIEW 10
#define LAUFEY_VIBRANCY_SHEET 11
#define LAUFEY_VIBRANCY_WINDOW_BACKGROUND 12
#define LAUFEY_VIBRANCY_HUD 13
#define LAUFEY_VIBRANCY_FULLSCREEN_UI 15
#define LAUFEY_VIBRANCY_TOOLTIP 17
#define LAUFEY_VIBRANCY_CONTENT_BACKGROUND 18
#define LAUFEY_VIBRANCY_UNDER_WINDOW_BACKGROUND 21
#define LAUFEY_VIBRANCY_UNDER_PAGE_BACKGROUND 22

// macOS vibrancy states for set_window_backdrop_ex (API >= 62), the
// NSVisualEffectState values. FOLLOWS_WINDOW (the default, and all
// set_window_backdrop gives) blurs only while the window is key: a window
// that never becomes key (an overlay made with LAUFEY_WINDOW_FLAG_NO_ACTIVATE)
// shows the flat inactive material. ACTIVE always blurs; INACTIVE never does.
#define LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW 0
#define LAUFEY_VIBRANCY_STATE_ACTIVE 1
#define LAUFEY_VIBRANCY_STATE_INACTIVE 2

// Capability bits returned by window_capabilities: what this backend can do
// on this OS (and OS build) right now. A setter for a capability that is not
// reported is a no-op (or returns false); a getter returns its "unknown"
// value. Embedders surface this instead of pretending.
#define LAUFEY_WINDOW_CAP_STATE (1u << 0)             // set/get_window_state
#define LAUFEY_WINDOW_CAP_STATE_EVENTS (1u << 1)      // window-state handler
#define LAUFEY_WINDOW_CAP_SIZE_CONSTRAINTS (1u << 2)  // min / max size
#define LAUFEY_WINDOW_CAP_SCREENS (1u << 3)           // get_screens
#define LAUFEY_WINDOW_CAP_DISPLAY_EVENTS (1u << 4)    // display-changed handler
#define LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN (1u << 5)
#define LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN_INSET (1u << 6)
#define LAUFEY_WINDOW_CAP_TRAFFIC_LIGHT_POSITION (1u << 7)
#define LAUFEY_WINDOW_CAP_BACKDROP_MICA (1u << 8)
#define LAUFEY_WINDOW_CAP_BACKDROP_ACRYLIC (1u << 9)
#define LAUFEY_WINDOW_CAP_BACKDROP_MICA_ALT (1u << 10)
#define LAUFEY_WINDOW_CAP_VIBRANCY (1u << 11)
#define LAUFEY_WINDOW_CAP_NORMAL_BOUNDS (1u << 12)  // get_window_normal_bounds
#define LAUFEY_WINDOW_CAP_KEEP_ALIVE \
  (1u << 13)  // set_quit_on_last_window_closed
#define LAUFEY_WINDOW_CAP_SET_POSITION \
  (1u << 14)  // set_window_position works
              // (not on Wayland)
// API >= 39: drag and drop and native file dialogs.
#define LAUFEY_WINDOW_CAP_FILE_DROP (1u << 15)  // file-drop handler fires
#define LAUFEY_WINDOW_CAP_FILE_DROP_ENTER_PATHS \
  (1u << 16)  // ENTER / OVER already carry the paths
              // (otherwise only the count until DROP)
#define LAUFEY_WINDOW_CAP_FILE_DRAG_OUT (1u << 17)  // start_file_drag
#define LAUFEY_WINDOW_CAP_FILE_DIALOGS (1u << 18)   // show_file_dialog
#define LAUFEY_WINDOW_CAP_FILE_DIALOG_FILES_AND_DIRECTORIES \
  (1u << 19)  // one open dialog may pick files and directories (macOS)
#define LAUFEY_WINDOW_CAP_FILE_DIALOG_MODAL \
  (1u << 20)  // a dialog with a window_id is modal to it (a sheet on macOS)
// LAUFEY_BACKDROP_BLUR: the compositor blurs behind the window (KWin's blur
// on Linux, probed when asked; ACRYLIC is then reported too, as the same
// blur).
#define LAUFEY_WINDOW_CAP_BACKDROP_BLUR (1u << 21)
// API >= 54: show_message_dialog works (with no window open too).
#define LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS (1u << 22)
// API >= 57: set_window_title_visibility can hide the title text (macOS;
// Windows; Linux only where GTK draws the window's title bar itself, i.e.
// client-side decorations: not under a window manager's server-side ones).
#define LAUFEY_WINDOW_CAP_TITLE_HIDDEN (1u << 23)
// API >= 57: set_window_toolbar_style works (macOS 11+).
#define LAUFEY_WINDOW_CAP_TOOLBAR_STYLE (1u << 24)

// get_window_z_order answers (API 60): the app's windows front to back.
#define LAUFEY_WINDOW_CAP_Z_ORDER (1u << 25)
// get_pointer_state answers (API 60): where the pointer is on the screen,
// the buttons held and the app's window under it.
#define LAUFEY_WINDOW_CAP_POINTER_STATE (1u << 26)
// set_window_backdrop_ex honours `vibrancy_state` (API 62; macOS WKWebView).
#define LAUFEY_WINDOW_CAP_VIBRANCY_STATE (1u << 27)
// set_window_backdrop_ex rounds the backdrop and the page to exactly
// `corner_radius` (API 62; macOS WKWebView). Windows 11 maps a radius to
// DWM's round / small-round / square corners without reporting this bit.
#define LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS (1u << 28)
// create_child_window attaches a new window to a parent as an OS child / owned
// window ordered immediately above the parent where positioning and z-order
// both work (API 70: macOS AppKit, Windows Win32, Linux GTK on X11; false on
// Wayland where clients cannot position windows).
#define LAUFEY_WINDOW_CAP_CHILD_WINDOW (1u << 29)
// speech_recognition_start / stop / locales_json work (API 71: macOS
// SFSpeechRecognizer, Windows WinRT SpeechRecognizer; false on Linux).
#define LAUFEY_WINDOW_CAP_SPEECH_RECOGNITION (1u << 30)
// show_window_inactive shows a window without activating the application or
// stealing keyboard focus (API 74: macOS orderFront:, Windows
// SW_SHOWNOACTIVATE, Linux GTK focus-on-map=FALSE / X11 user time 0).
#define LAUFEY_WINDOW_CAP_SHOW_INACTIVE (1u << 31)

// --- Drag and drop (API >= 39) ----------------------------------------------
//
// Phases of a file drag over a window, passed to laufey_file_drop_fn.
#define LAUFEY_DRAG_ENTER 0
#define LAUFEY_DRAG_OVER 1
#define LAUFEY_DRAG_LEAVE 2
#define LAUFEY_DRAG_DROP 3

// Most paths one drop reports; a bigger drop is cut to this many.
#define LAUFEY_MAX_DROP_PATHS 4096

// Callback fired while files are dragged over a window and when they are
// dropped on it (see set_file_drop_handler). `x`, `y` are the pointer in
// window content coordinates, the space of the mouse handlers. `paths` holds
// `count` absolute native paths (UTF-8), valid only for the duration of the
// call:
//   ENTER / OVER  `count` is the number of files dragged; `paths` is NULL
//                 unless the backend reports LAUFEY_WINDOW_CAP_FILE_DROP_
//                 ENTER_PATHS (some engines reveal the paths only on drop).
//   LEAVE         the drag left the window or was cancelled: count 0, NULL.
//   DROP          the files were dropped: `paths` is never NULL.
// Only drags that carry files are reported; text, links and file promises
// that are not files yet (e.g. a photo dragged out of Photos) are not.
typedef void (*laufey_file_drop_fn)(void* user_data, uint32_t window_id,
                                    int phase, double x, double y,
                                    const char* const* paths, size_t count);

// Outcome of start_file_drag, passed to laufey_drag_result_fn.
#define LAUFEY_DRAG_RESULT_DROPPED 0    // a target accepted the files
#define LAUFEY_DRAG_RESULT_CANCELLED 1  // the user cancelled, or no target
#define LAUFEY_DRAG_RESULT_FAILED 2     // not started (see start_file_drag)

typedef void (*laufey_drag_result_fn)(void* user_data, int result);

// --- Native file dialogs (API >= 39) ----------------------------------------
//
// Kinds for laufey_file_dialog_options_t.kind.
#define LAUFEY_FILE_DIALOG_OPEN 0
#define LAUFEY_FILE_DIALOG_SAVE 1

// Flags for laufey_file_dialog_options_t.flags. An OPEN dialog with neither
// CHOOSE_FILES nor CHOOSE_DIRECTORIES picks files. Both together pick either
// only where LAUFEY_WINDOW_CAP_FILE_DIALOG_FILES_AND_DIRECTORIES is reported;
// elsewhere the dialog picks directories.
#define LAUFEY_FILE_DIALOG_CHOOSE_FILES (1u << 0)
#define LAUFEY_FILE_DIALOG_CHOOSE_DIRECTORIES (1u << 1)
#define LAUFEY_FILE_DIALOG_MULTIPLE (1u << 2)     // OPEN only
#define LAUFEY_FILE_DIALOG_SHOW_HIDDEN (1u << 3)  // show dot / hidden files
#define LAUFEY_FILE_DIALOG_NO_OVERWRITE_CONFIRM \
  (1u << 4)  // SAVE: don't ask before replacing a file (where the OS lets us)

// Result statuses passed to laufey_file_dialog_result_fn.
#define LAUFEY_FILE_DIALOG_ACCEPTED 0  // `paths` holds the selection
#define LAUFEY_FILE_DIALOG_CANCELLED \
  1                                  // the user (or cancel_file_dialog)
                                     // dismissed it
#define LAUFEY_FILE_DIALOG_BUSY 2    // another file dialog is open
#define LAUFEY_FILE_DIALOG_FAILED 3  // the OS could not show it

// Most filters / extensions one dialog accepts; the rest are ignored.
#define LAUFEY_FILE_DIALOG_MAX_FILTERS 64
#define LAUFEY_FILE_DIALOG_MAX_EXTENSIONS 256

// One file-type filter: a label ("Images") and extensions without the dot
// ("png", "jpg"); the extension "*" means every file.
typedef struct laufey_file_filter {
  const char* name;
  const char* const* extensions;
  size_t extension_count;
} laufey_file_filter_t;

// Options for show_file_dialog. Every string is UTF-8 and may be NULL for the
// platform default. `default_path` is a directory to start in, or a file path
// (an OPEN dialog starts in its directory; a SAVE dialog also proposes its
// name); a SAVE dialog given only a name proposes that name. The backend copies
// everything it needs before show_file_dialog returns.
typedef struct laufey_file_dialog_options {
  int kind;        // LAUFEY_FILE_DIALOG_OPEN / _SAVE
  uint32_t flags;  // LAUFEY_FILE_DIALOG_* flags
  const char* title;
  const char* default_path;
  const char* button_label;  // the accept button ("Import")
  const laufey_file_filter_t* filters;
  size_t filter_count;
} laufey_file_dialog_options_t;

// Result of show_file_dialog: `status` is LAUFEY_FILE_DIALOG_*; for ACCEPTED
// `paths` holds `count` (>= 1) absolute native paths, otherwise it is NULL and
// `count` is 0. Valid only for the duration of the call.
typedef void (*laufey_file_dialog_result_fn)(void* user_data,
                                             uint32_t dialog_id, int status,
                                             const char* const* paths,
                                             size_t count);

// Actions for test_file_dialog_respond.
#define LAUFEY_TEST_DIALOG_CANCEL 0
#define LAUFEY_TEST_DIALOG_ACCEPT 1

// --- Native message dialogs (API >= 54) -------------------------------------
//
// Kinds for laufey_message_dialog_options_t.kind: the icon the OS shows.
#define LAUFEY_MESSAGE_DIALOG_INFO 0
#define LAUFEY_MESSAGE_DIALOG_WARNING 1
#define LAUFEY_MESSAGE_DIALOG_ERROR 2

// Result statuses passed to laufey_message_dialog_result_fn: ANSWERED, a
// button was pressed (`response`); CANCELLED, dismissed without a button
// (Escape with no cancel button, the close button, quitting); FAILED, the OS
// could not show it, or the options were invalid.
#define LAUFEY_MESSAGE_DIALOG_ANSWERED 0
#define LAUFEY_MESSAGE_DIALOG_CANCELLED 1
#define LAUFEY_MESSAGE_DIALOG_FAILED 2

// Most buttons one dialog has; a longer list is refused (FAILED).
#define LAUFEY_MESSAGE_DIALOG_MAX_BUTTONS 16

// Options for show_message_dialog. Every string is UTF-8; `message` is the
// main line (required, non-empty), `detail` the smaller text under it (NULL
// for none), `title` the window title where the OS shows one (NULL: the app's
// name; macOS alerts have no title bar). `buttons` are the labels, in the
// order the indexes count (each OS places them its own way: macOS stacks the
// first rightmost); 0 buttons is one "OK".
// `default_index` is the button Return presses (-1: the first);
// `cancel_index` the one Escape presses (-1: none, Escape then dismisses the
// dialog as CANCELLED where the OS lets it). The backend copies everything it
// needs before show_message_dialog returns.
typedef struct laufey_message_dialog_options {
  int kind;  // LAUFEY_MESSAGE_DIALOG_INFO / _WARNING / _ERROR
  const char* title;
  const char* message;
  const char* detail;
  const char* const* buttons;
  size_t button_count;
  int32_t default_index;
  int32_t cancel_index;
} laufey_message_dialog_options_t;

// Result of show_message_dialog: `status` is LAUFEY_MESSAGE_DIALOG_*;
// `response` is the index of the pressed button for ANSWERED, else -1.
typedef void (*laufey_message_dialog_result_fn)(void* user_data,
                                                uint32_t dialog_id, int status,
                                                int32_t response);

// --- Clipboard: HTML, images, formats and change events (API >= 39) ---------
//
// Capability bits returned by clipboard_capabilities.
#define LAUFEY_CLIPBOARD_CAP_TEXT (1u << 0)     // read/write_clipboard_text
#define LAUFEY_CLIPBOARD_CAP_HTML (1u << 1)     // read/write_clipboard_html
#define LAUFEY_CLIPBOARD_CAP_IMAGE (1u << 2)    // read/write_clipboard_image
#define LAUFEY_CLIPBOARD_CAP_FORMATS (1u << 3)  // read_clipboard_formats
#define LAUFEY_CLIPBOARD_CAP_CHANGE_EVENTS \
  (1u << 4)  // set_clipboard_change_handler fires

// Largest clipboard payload a read returns (text, HTML or PNG bytes). Bigger
// content reads as absent, so a huge copy elsewhere can't exhaust memory here.
#define LAUFEY_CLIPBOARD_MAX_READ_BYTES (64u * 1024u * 1024u)

// Callback fired when the system clipboard's content changes (any app,
// including this one). Fires on the backend UI thread; read the clipboard to
// see the new content.
typedef void (*laufey_clipboard_change_fn)(void* user_data);

// --- Global shortcuts, launch at login, DevTools (API >= 40) ----------------
//
// Capability bits returned by system_capabilities.
#define LAUFEY_SYSTEM_CAP_GLOBAL_SHORTCUTS \
  (1u << 0)  // register_shortcut can bind system-wide shortcuts here
#define LAUFEY_SYSTEM_CAP_SHORTCUTS_USER_BINDS \
  (1u << 1)  // the user approves each shortcut and may pick another trigger
             // (the XDG GlobalShortcuts portal on Wayland)
#define LAUFEY_SYSTEM_CAP_LAUNCH_AT_LOGIN (1u << 2)  // get/set_launch_at_login
#define LAUFEY_SYSTEM_CAP_DEVTOOLS \
  (1u << 3)  // open / close / is_devtools_open work per window

// Statuses passed to laufey_shortcut_result_fn.
#define LAUFEY_SHORTCUT_OK 0
#define LAUFEY_SHORTCUT_INVALID \
  1  // the accelerator does not parse, or names a key that can't be global
     // (a printable key with no modifier other than Shift)
#define LAUFEY_SHORTCUT_CONFLICT \
  2  // the OS refused it: another app (or another part of this process,
     // outside this API) holds that combination
#define LAUFEY_SHORTCUT_ALREADY_REGISTERED \
  3  // this app already registered it through register_shortcut
#define LAUFEY_SHORTCUT_NOT_SUPPORTED \
  4  // no global shortcuts here (Wayland without the GlobalShortcuts
     // portal, a backend without them)
#define LAUFEY_SHORTCUT_DENIED 5  // the user declined it (portal dialog)
#define LAUFEY_SHORTCUT_FAILED 6  // any other OS failure

// Most shortcuts one app holds at a time; more answer FAILED.
#define LAUFEY_MAX_SHORTCUTS 256

// Fired when a registered global shortcut is pressed, whichever app has the
// focus. `accelerator` is the canonical form register_shortcut reported
// (UTF-8, valid for the duration of the call). Fires on the backend UI
// thread.
typedef void (*laufey_shortcut_fn)(void* user_data, const char* accelerator);

// Result of register_shortcut: a LAUFEY_SHORTCUT_* status and, for OK and
// ALREADY_REGISTERED, the canonical accelerator (else NULL). Valid only for
// the duration of the call.
typedef void (*laufey_shortcut_result_fn)(void* user_data, int status,
                                          const char* accelerator);

// Launch-at-login states returned by get_launch_at_login and
// set_launch_at_login.
#define LAUFEY_LOGIN_ITEM_DISABLED 0  // the app does not start at login
#define LAUFEY_LOGIN_ITEM_ENABLED 1   // it does
#define LAUFEY_LOGIN_ITEM_REQUIRES_APPROVAL \
  2  // registered, but the user must allow it in the system settings first
     // (macOS Login Items; a Windows startup entry the user turned off)
#define LAUFEY_LOGIN_ITEM_NOT_SUPPORTED 3  // not on this backend / OS version
#define LAUFEY_LOGIN_ITEM_FAILED 4         // set_launch_at_login failed

// --- Menus: context-menu close, accelerators (API >= 41) --------------------
//
// Capability bits returned by menu_capabilities.
#define LAUFEY_MENU_CAP_APP_MENU \
  (1u << 0)  // set_application_menu shows a menu (bar) on this backend / OS
#define LAUFEY_MENU_CAP_ACCELERATORS \
  (1u << 1)  // app-menu items' accelerators fire their item from the keyboard
#define LAUFEY_MENU_CAP_CONTEXT_MENU (1u << 2)  // show_context_menu(_ex) works
#define LAUFEY_MENU_CAP_CONTEXT_CLOSED \
  (1u << 3)  // show_context_menu_ex reports the menu closing
#define LAUFEY_MENU_CAP_ICONS (1u << 4)     // item "icon" is drawn
#define LAUFEY_MENU_CAP_TOOLTIPS (1u << 5)  // item "tooltip" is shown
#define LAUFEY_MENU_CAP_DESTRUCTIVE \
  (1u << 6)  // item "destructive": true is drawn as a destructive action
             // (red text; API >= 49)
#define LAUFEY_MENU_CAP_SNAPSHOT \
  (1u << 7)  // menu_snapshot reads a menu back from the OS (API >= 59)
#define LAUFEY_MENU_CAP_DOCK_MENU \
  (1u << 8)  // set_dock_menu shows the menu: the macOS Dock menu, or the
             // Windows jump list's Tasks (API >= 60; older backends leave it
             // clear)
#define LAUFEY_MENU_CAP_JUMP_LIST \
  (1u << 9)  // the dock menu is a Windows jump list: flat (submenus are
             // inlined between separators), disabled items and roles left
             // out, no checkmarks; a click starts the executable with
             // "--laufey-dock-item=<id>", which the single-instance lock
             // turns into on_click (docs/dock-taskbar.md)

// Which menu menu_snapshot reads (API >= 59).
//   APPLICATION  the application menu: the menu bar of window `id` (on macOS
//                the menu the bar shows while that window is key). On macOS
//                `id` 0 reads the menu bar as it is now, whichever window or
//                the app itself (set_app_menu) owns it.
//   DOCK         the Dock menu (macOS; `id` is ignored): the items set with
//                set_dock_menu, as AppKit holds them for
//                applicationDockMenu:.
#define LAUFEY_MENU_KIND_APPLICATION 0
#define LAUFEY_MENU_KIND_DOCK 1

// --- The share sheet (API >= 49) -----------------------------------------
//
// Outcomes reported by share's callback.
#define LAUFEY_SHARE_COMPLETED \
  0  // a share target was chosen (`detail`: its
     // name where the OS says)
#define LAUFEY_SHARE_SHOWN \
  1  // the share UI opened; this OS reports nothing more about it
#define LAUFEY_SHARE_CANCELLED 2      // the user dismissed it
#define LAUFEY_SHARE_NOT_SUPPORTED 3  // no share sheet here (Linux)
#define LAUFEY_SHARE_FAILED 4         // a bad request, or the OS refused it

// share's callback. `detail` (UTF-8, may be NULL) is the chosen target for
// COMPLETED, else the reason; valid for the duration of the call.
typedef void (*laufey_share_fn)(void* user_data, int status,
                                const char* detail);

// --- User activities: Handoff and Spotlight (API >= 49) -----------------
//
// Fired when the user continues one of the app's activities (Handoff from
// another device, a Spotlight result): `activity_json` (UTF-8, valid for the
// call) is {"type", "title", "url" (or null), "userInfo": {string: string}}.
// Activities continued before a handler was registered (the one that
// launched the app) are held and delivered, in order, when one is. Fires on
// the main thread (macOS).
typedef void (*laufey_user_activity_fn)(void* user_data,
                                        const char* activity_json);

// Fired EXACTLY ONCE when a context menu shown with show_context_menu_ex
// closes: after the item's laufey_menu_click_fn when one was chosen, or alone
// when it was dismissed. Fires on the backend UI thread (or, for a request
// that never showed a menu, on the calling thread before
// show_context_menu_ex returns).
typedef void (*laufey_menu_closed_fn)(void* user_data, uint32_t window_id);

// --- Notifications: scheduling, actions, responses (API >= 41) -------------
//
// Capability bits returned by notification_capabilities.
#define LAUFEY_NOTIFICATION_CAP_SHOW \
  (1u << 0)  // show_notification can display a notification here
#define LAUFEY_NOTIFICATION_CAP_SCHEDULE \
  (1u << 1)  // "schedule_at" delivers at that time, at least while running
#define LAUFEY_NOTIFICATION_CAP_SCHEDULE_PERSISTS \
  (1u << 2)  // the OS delivers a scheduled notification even if the app is
             // not running then (macOS, Windows; Linux with a systemd user
             // manager, whose transient timers run the app's
             // `--laufey-notify` launch; without one laufey's own timer
             // re-arms the schedule at the next launch)
#define LAUFEY_NOTIFICATION_CAP_ACTIONS (1u << 3)  // action buttons are shown
#define LAUFEY_NOTIFICATION_CAP_CLICKS \
  (1u << 4)  // clicks (body and actions) are reported
#define LAUFEY_NOTIFICATION_CAP_COLD_START \
  (1u << 5)  // a click while the app is not running launches it and the
             // response reaches set_notification_response_handler (Linux:
             // the portal transport plus the app's D-Bus service file;
             // docs/notifications.md)
#define LAUFEY_NOTIFICATION_CAP_DELIVERED \
  (1u << 6)  // list_delivered_notifications reads, and
             // remove_delivered_notifications clears, the OS notification
             // center's list (macOS, Windows; API >= 49)

// Most responses held while no response handler is registered (a cold-start
// click is the usual one); beyond that the oldest are dropped.
#define LAUFEY_MAX_PENDING_NOTIFICATION_RESPONSES 16

// Longest "tag" (UTF-8 bytes) and "data" accepted by show_notification; a
// longer one makes it fail (return 0).
#define LAUFEY_NOTIFICATION_MAX_TAG_BYTES 256
#define LAUFEY_NOTIFICATION_MAX_DATA_BYTES 4096

// A click on a notification that no live show_notification callback owns:
// one posted by an earlier run of the app (a scheduled one, or one clicked
// in the notification center later), or the click that launched the app.
// `response_json` (UTF-8, valid for the duration of the call) is an object:
//   "tag"     string   the notification's tag
//   "action"  string   the action button's id, or null for the body
//   "data"    string   the notification's "data", or null
//   "launch"  bool     true when the response arrived before any handler was
//                      registered (the click that launched the app, or one
//                      made while it was starting), and on Windows for the
//                      click COM started the app for, however soon a handler
//                      was registered
// Fires on a backend thread (not necessarily the UI thread).
typedef void (*laufey_notification_response_fn)(void* user_data,
                                                const char* response_json);

// Result of list_scheduled_notifications: `list_json` (UTF-8, valid for the
// duration of the call) is an array of objects, soonest first:
//   "tag", "title", "body" strings; "at" number (Unix time, milliseconds);
//   "data" string or null; "actions" [{"id", "title"}].
typedef void (*laufey_notification_list_fn)(void* user_data,
                                            const char* list_json);

// Mouse buttons held, in laufey_pointer_state_t.buttons (API 60): the bits
// of a DOM MouseEvent's `buttons`. PRIMARY is the button that clicks, which
// is the right one for a user who swapped them.
#define LAUFEY_POINTER_BUTTON_PRIMARY (1u << 0)
#define LAUFEY_POINTER_BUTTON_SECONDARY (1u << 1)
#define LAUFEY_POINTER_BUTTON_AUXILIARY (1u << 2)

// The pointer, as get_pointer_state reports it (API 60). `x`, `y` are in the
// same top-left-origin screen space and units as get_window_position /
// get_screens. `window_id` is the app's window a click at that point would
// go to: the window of ANY application that is topmost there, when it is one
// of this app's; 0 over another application's window, the desktop, a menu or
// a window that lets clicks through.
typedef struct laufey_pointer_state {
  int32_t x;
  int32_t y;
  uint32_t buttons;
  uint32_t window_id;
} laufey_pointer_state_t;

// One display, as reported by get_screens. Every rectangle is in the same
// top-left-origin screen space and units as get_window_position /
// set_window_position on this backend, so a window position can be compared
// with (and clamped to) a screen directly. `id` identifies the display while
// it stays connected (CGDirectDisplayID on macOS; a hash of the device name on
// Windows; CEF's display id); it is not guaranteed to survive a reconnect or
// a restart. `scale_factor` is physical pixels per DIP for that display.
typedef struct laufey_screen {
  int64_t id;
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;
  int32_t work_x;  // the work area: the bounds minus the menu bar, dock,
  int32_t work_y;  // taskbar and panels
  int32_t work_width;
  int32_t work_height;
  double scale_factor;
  bool is_primary;
} laufey_screen_t;

// Callback fired when a window's state changes (maximized, minimized,
// fullscreen; LAUFEY_WINDOW_STATE_* bits), with the state before the change.
// Fires once per observed change, on the backend UI thread, after the OS has
// applied it (on macOS a fullscreen transition reports when its animation
// completes). Resize / move / focus keep their own handlers.
typedef void (*laufey_window_state_fn)(void* user_data, uint32_t window_id,
                                       uint32_t state, uint32_t previous);

// Callback fired when the set of displays, their arrangement, work areas or
// scale factors change. Fires on the backend UI thread; call get_screens to
// read the new layout.
typedef void (*laufey_display_changed_fn)(void* user_data);

// Callback fired when what platform_features reports may have changed
// (API 45): on Linux, a tray host (StatusNotifierWatcher) appeared or went
// away. Fires on whichever thread the backend observes the change on (the
// UI thread on CEF and WebView, a watcher thread on Winit); call
// platform_features again for the new answer.
typedef void (*laufey_platform_features_changed_fn)(void* user_data);

// Why the OS asks the app to quit (set_quit_requested_handler, API >= 52).
#define LAUFEY_QUIT_REQUEST_APP 0  // the user quit the app (Cmd+Q, the Dock)
#define LAUFEY_QUIT_REQUEST_SESSION_END \
  1  // the user's session is ending (logout, restart, shutdown)
typedef void (*laufey_quit_requested_fn)(int32_t kind, void* user_data);

// What a page asks to capture (set_media_capture_handler, API >= 53), a
// bitmask: getUserMedia({audio}) is MICROPHONE, {video} CAMERA, both both.
// Screen and window capture (getDisplayMedia) is never granted.
#define LAUFEY_MEDIA_CAPTURE_MICROPHONE (1u << 0)
#define LAUFEY_MEDIA_CAPTURE_CAMERA (1u << 1)
// A page asks for the microphone and / or camera: `request_id` names it for
// answer_media_capture, `origin` is the asking document's serialized origin
// (the window's top-level document's too: a sub-frame of another origin is
// refused before anyone is asked), `kinds` LAUFEY_MEDIA_CAPTURE_* bits.
// Fires on the UI thread.
typedef void (*laufey_media_capture_fn)(uint32_t window_id, uint64_t request_id,
                                        const char* origin, uint32_t kinds,
                                        void* user_data);

// Callback fired when what title_bar_preferences reports changed (API 47):
// the user moved the window buttons, picked another double-click action,
// colour scheme or accent colour. Fires on a watcher thread (Linux,
// Windows) or the main thread (macOS); call title_bar_preferences again
// for the new answer.
typedef void (*laufey_title_bar_preferences_changed_fn)(void* user_data);

// Statuses of secret_lookup / secret_store / secret_delete (API 47).
#define LAUFEY_SECRET_OK 0
#define LAUFEY_SECRET_NOT_FOUND 1
#define LAUFEY_SECRET_UNAVAILABLE 2
#define LAUFEY_SECRET_FAILED 3

// --- Overlay windows, tray events, activation policy, speech (API >= 50) ----

// A rectangle in a window's content area, in DIPs (CSS pixels) from its
// top-left corner (set_input_region).
typedef struct laufey_rect {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;
} laufey_rect_t;

// Window levels for set_window_level, Electron's names. NORMAL is an
// ordinary window; the others float above normal windows, in this order
// (macOS NSFloatingWindowLevel, NSStatusWindowLevel, NSPopUpMenuWindowLevel,
// NSScreenSaverWindowLevel). Windows and Linux have one floating level:
// every level above NORMAL is "topmost" / "keep above".
#define LAUFEY_WINDOW_LEVEL_NORMAL 0
#define LAUFEY_WINDOW_LEVEL_FLOATING 1
#define LAUFEY_WINDOW_LEVEL_STATUS 2
#define LAUFEY_WINDOW_LEVEL_POP_UP_MENU 3
#define LAUFEY_WINDOW_LEVEL_SCREEN_SAVER 4

// Bits returned by overlay_capabilities: what the overlay-window calls do on
// this backend and OS (and, on Linux, in this session).
#define LAUFEY_OVERLAY_CAP_CLICK_PASSTHROUGH (1u << 0)  // set_click_passthrough
#define LAUFEY_OVERLAY_CAP_PASSTHROUGH_FORWARD \
  (1u << 1)  // set_click_passthrough_forward reports moves (macOS)
#define LAUFEY_OVERLAY_CAP_INPUT_REGION (1u << 2)  // set_input_region
#define LAUFEY_OVERLAY_CAP_SKIP_TASKBAR (1u << 3)  // set_skip_taskbar
#define LAUFEY_OVERLAY_CAP_ALL_WORKSPACES \
  (1u << 4)  // set_visible_on_all_workspaces: every Space / desktop
#define LAUFEY_OVERLAY_CAP_VISIBLE_ON_FULL_SCREEN \
  (1u << 5)  // ... and over other apps' full-screen windows (macOS)
#define LAUFEY_OVERLAY_CAP_WINDOW_LEVELS (1u << 6)  // set_window_level
#define LAUFEY_OVERLAY_CAP_TRANSPARENT \
  (1u << 7)  // LAUFEY_WINDOW_FLAG_TRANSPARENT shows what is behind the window
#define LAUFEY_OVERLAY_CAP_LAYER_SHELL \
  (1u << 8)  // LAUFEY_WINDOW_FLAG_OVERLAY makes a wlr-layer-shell surface
#define LAUFEY_OVERLAY_CAP_ACTIVATION_POLICY \
  (1u << 9)  // set_activation_policy (macOS)
#define LAUFEY_OVERLAY_CAP_NON_ACTIVATING \
  (1u << 10)  // LAUFEY_WINDOW_FLAG_NO_ACTIVATE makes a non-activating panel
              // (Linux Wayland: only with LAUFEY_WINDOW_FLAG_OVERLAY, a
              // layer surface; reported only where layer-shell is)
#define LAUFEY_OVERLAY_CAP_LAYER_EDGE_ANCHOR \
  (1u << 11)  // set_window_position on a layer surface takes screen
              // coordinates: it picks the output there and anchors to the
              // nearest edges, so the compositor keeps it clear of panels

// Activation policies (macOS NSApplicationActivationPolicy):
//   REGULAR    a Dock icon and a menu bar (the default)
//   ACCESSORY  no Dock icon or menu bar; windows still show (a tray /
//              menu-bar app, LSUIElement)
//   PROHIBITED no windows of its own (rarely wanted)
#define LAUFEY_ACTIVATION_POLICY_REGULAR 0
#define LAUFEY_ACTIVATION_POLICY_ACCESSORY 1
#define LAUFEY_ACTIVATION_POLICY_PROHIBITED 2

// Background throttling policies (get_background_throttling, API >= 51):
// what the web engine does to a window's page while the window is not on
// screen (created hidden, hidden, minimized or fully covered). Electron's
// `backgroundThrottling` is THROTTLE (true, its default) or NONE (false).
//   THROTTLE  the page keeps running with its timers slowed down: setInterval
//             / setTimeout fire at a reduced rate, animation frames stop, and
//             events, messages and sockets are still handled (the default).
//   NONE      the page runs as if it were on screen (no throttling beyond what
//             the OS does to the whole app, such as App Nap).
//   SUSPEND   the engine may freeze the page entirely until it is on screen
//             again: no timers, no events (WKWebView's own default on macOS
//             14+, which laufey no longer uses).
// A window's policy comes from its creation flags: THROTTLE without a
// LAUFEY_WINDOW_FLAG_BACKGROUND_* flag, NONE with BACKGROUND_UNTHROTTLED,
// SUSPEND with BACKGROUND_SUSPEND.
#define LAUFEY_BACKGROUND_THROTTLING_THROTTLE 0
#define LAUFEY_BACKGROUND_THROTTLING_NONE 1
#define LAUFEY_BACKGROUND_THROTTLING_SUSPEND 2

// Tray event kinds (laufey_tray_event_t.kind).
#define LAUFEY_TRAY_EVENT_CLICK 1         // primary (left) button
#define LAUFEY_TRAY_EVENT_DOUBLE_CLICK 2  // after the first CLICK
#define LAUFEY_TRAY_EVENT_RIGHT_CLICK 3   // the tray menu still opens
#define LAUFEY_TRAY_EVENT_MIDDLE_CLICK 4
#define LAUFEY_TRAY_EVENT_MOUSE_ENTER 5  // hover (macOS, Windows)
#define LAUFEY_TRAY_EVENT_MOUSE_LEAVE 6

// One tray event. `button` is LAUFEY_MOUSE_BUTTON_* (LEFT for the hover
// kinds); `modifiers` LAUFEY_MOD_* bits held at the time; `x` / `y` the
// cursor in get_window_position's screen space when `has_position`
// (Linux hosts that send no point report false).
typedef struct laufey_tray_event {
  uint32_t tray_id;
  int32_t kind;
  int32_t button;
  uint32_t modifiers;
  int32_t x;
  int32_t y;
  bool has_position;
} laufey_tray_event_t;

// Receives every tray event of a tray (set_tray_event_handler). Fires on the
// UI thread; the event is valid only during the call.
typedef void (*laufey_tray_event_fn)(void* user_data,
                                     const laufey_tray_event_t* event);

// Bits returned by tray_capabilities: which events and data this backend's
// tray delivers on this OS / in this session.
#define LAUFEY_TRAY_CAP_CLICK (1u << 0)
#define LAUFEY_TRAY_CAP_DOUBLE_CLICK (1u << 1)
#define LAUFEY_TRAY_CAP_RIGHT_CLICK (1u << 2)
#define LAUFEY_TRAY_CAP_MIDDLE_CLICK (1u << 3)
#define LAUFEY_TRAY_CAP_HOVER (1u << 4)
#define LAUFEY_TRAY_CAP_MODIFIERS (1u << 5)
#define LAUFEY_TRAY_CAP_POSITION (1u << 6)
#define LAUFEY_TRAY_CAP_POP_UP_MENU (1u << 7)  // pop_up_tray_menu

// Outcomes of speak (laufey_speech_fn `status`).
#define LAUFEY_SPEECH_DONE 0         // spoken to the end
#define LAUFEY_SPEECH_CANCELLED 1    // stop_speaking, or a later speak
#define LAUFEY_SPEECH_FAILED 2       // `message` says why
#define LAUFEY_SPEECH_UNSUPPORTED 3  // no speech engine here

// Fires EXACTLY ONCE per speak call that returned an id, on any thread.
// `message` (UTF-8, never NULL) is valid only during the call.
typedef void (*laufey_speech_fn)(void* user_data, uint32_t utterance_id,
                                 int32_t status, const char* message);

// Streaming callback for speech_recognition_start (API >= 71). Fires on any
// thread with UTF-8 JSON (valid only during the call):
//   {"type":"result","transcript":string,"isFinal":bool,"confidence"?:number}
//   {"type":"end"}
//   {"type":"error","code":string,"message":string}
typedef void (*laufey_speech_recognition_event_fn)(void* user_data,
                                                   const char* event_json);

// Callback fired when the application becomes active or resigns active
// (API >= 74; set_app_activation_handler). Fires on the backend UI thread.
typedef void (*laufey_app_activation_fn)(bool active, void* user_data);

// Callback fired when OS accessibility settings change (API >= 74;
// set_accessibility_handler). `settings_json` (UTF-8, valid only for the call):
//   {"reduceMotion":bool,"highContrast":bool,"invertedColors":bool,
//    "reduceTransparency":bool,"screenReader":bool}
typedef void (*laufey_accessibility_fn)(const char* settings_json,
                                        void* user_data);

typedef struct laufey_backend_api laufey_backend_api_t;

typedef int (*laufey_runtime_init_fn)(const laufey_backend_api_t* api);
#define LAUFEY_RUNTIME_INIT_SYMBOL "laufey_runtime_init"

typedef int (*laufey_runtime_start_fn)(void);
#define LAUFEY_RUNTIME_START_SYMBOL "laufey_runtime_start"

typedef void (*laufey_runtime_shutdown_fn)(void);
#define LAUFEY_RUNTIME_SHUTDOWN_SYMBOL "laufey_runtime_shutdown"

typedef struct laufey_value laufey_value_t;

typedef void (*laufey_js_call_fn)(void* user_data, uint32_t window_id,
                                  uint64_t call_id, const char* method_path,
                                  laufey_value_t* args);

// A JS call with the calling document's origin (API >= 44; see
// set_js_call_handler_ex). `origin` is the HTML serialization of the
// security origin of the document that made the call: lowercase
// "scheme://host", plus ":port" when the port isn't the scheme's default
// ("myapp://app", "http://127.0.0.1:5173"), or "null" for an opaque origin
// (about:blank, data:, file:). Never NULL; valid only during the call. Calls
// come only from a window's top-level document. `call_id` is issued by the
// backend (unique in the process), not taken from the page.
typedef void (*laufey_js_call_ex_fn)(void* user_data, uint32_t window_id,
                                     uint64_t call_id, const char* method_path,
                                     laufey_value_t* args, const char* origin);

// Callback for execute_js results. Pass NULL to execute_js for fire-and-forget.
typedef void (*laufey_js_result_fn)(laufey_value_t* result,
                                    laufey_value_t* error, void* user_data);

// Callback for print_to_pdf results (API >= 32). On success `data`/`len` carry
// the PDF bytes and `error` is NULL; on failure `data` is NULL, `len` is 0 and
// `error` is a NUL-terminated UTF-8 message. The bytes are owned by the backend
// and valid only for the duration of the call -- copy them if you need them
// beyond the callback.
typedef void (*laufey_pdf_result_fn)(const uint8_t* data, size_t len,
                                     const char* error, void* user_data);

typedef void (*laufey_menu_click_fn)(void* user_data, uint32_t window_id,
                                     const char* item_id);

// Keyboard event state
#define LAUFEY_KEY_PRESSED 0
#define LAUFEY_KEY_RELEASED 1

// Keyboard modifier flags (bitmask)
#define LAUFEY_MOD_SHIFT (1 << 0)
#define LAUFEY_MOD_CONTROL (1 << 1)
#define LAUFEY_MOD_ALT (1 << 2)
#define LAUFEY_MOD_META (1 << 3)

// Mouse button constants
#define LAUFEY_MOUSE_BUTTON_LEFT 0
#define LAUFEY_MOUSE_BUTTON_RIGHT 1
#define LAUFEY_MOUSE_BUTTON_MIDDLE 2
#define LAUFEY_MOUSE_BUTTON_BACK 3
#define LAUFEY_MOUSE_BUTTON_FORWARD 4

// Mouse event state
#define LAUFEY_MOUSE_PRESSED 0
#define LAUFEY_MOUSE_RELEASED 1

// Synthetic input kinds for test_inject_input (API >= 38).
#define LAUFEY_TEST_INPUT_KEY 0
#define LAUFEY_TEST_INPUT_MOUSE_MOVE 1
#define LAUFEY_TEST_INPUT_MOUSE_BUTTON 2
#define LAUFEY_TEST_INPUT_WHEEL 3
#define LAUFEY_TEST_INPUT_CURSOR_ENTER 4
#define LAUFEY_TEST_INPUT_CURSOR_LEAVE 5
#define LAUFEY_TEST_INPUT_MODIFIERS 6

// Test-only input record. Unused fields are ignored per `kind`. Wheel
// deltas are DOM-signed (positive Y is scroll down); the winit backend
// converts them through the same mapping a real OS event uses.
typedef struct laufey_test_input {
  int kind;            // LAUFEY_TEST_INPUT_*
  uint32_t modifiers;  // bitmask of LAUFEY_MOD_*
  const char* key;     // KEY
  const char* code;    // KEY
  bool pressed;        // KEY / MOUSE_BUTTON
  bool repeat;         // KEY
  int button;          // MOUSE_BUTTON: LAUFEY_MOUSE_BUTTON_*
  double x;            // MOVE / BUTTON / WHEEL / ENTER / LEAVE
  double y;
  double delta_x;  // WHEEL
  double delta_y;
  int delta_mode;  // WHEEL: LAUFEY_WHEEL_DELTA_*
} laufey_test_input_t;

// Dialog types
#define LAUFEY_DIALOG_ALERT 0
#define LAUFEY_DIALOG_CONFIRM 1
#define LAUFEY_DIALOG_PROMPT 2

// Dock / taskbar bounce / flash types. Values match macOS
// NSRequestUserAttentionType so the ABI passes through unchanged.
#define LAUFEY_DOCK_BOUNCE_INFORMATIONAL 10
#define LAUFEY_DOCK_BOUNCE_CRITICAL 0

// Dock / taskbar progress states for set_dock_progress (API >= 61). NONE
// removes the bar; INDETERMINATE shows activity without a value; ERROR and
// PAUSED show the value in red / yellow (Windows' TBPF_ERROR / TBPF_PAUSED).
#define LAUFEY_DOCK_PROGRESS_NONE 0
#define LAUFEY_DOCK_PROGRESS_NORMAL 1
#define LAUFEY_DOCK_PROGRESS_INDETERMINATE 2
#define LAUFEY_DOCK_PROGRESS_ERROR 3
#define LAUFEY_DOCK_PROGRESS_PAUSED 4

// How many deep-link URLs a backend buffers while no open-url handler is
// registered (see set_open_url_handler). A cold start delivers one; the cap
// only bounds a pathological burst of links clicked before the runtime is up.
#define LAUFEY_MAX_PENDING_OPEN_URLS 16

// Callback fired when the user clicks the dock / taskbar icon for an app that
// has no visible windows (macOS only; Windows/Linux have no equivalent event).
// has_visible_windows is true if any app window is currently on-screen.
typedef void (*laufey_dock_reopen_fn)(void* user_data,
                                      bool has_visible_windows);

// Callback fired when the OS routes a URL to this app — a custom URL scheme
// (deep link) such as `acme://open/document/42`, an `http` / `https` link
// when the app is the default web browser, or an opened file as a `file://`
// URL — either at launch or while the app is already running (macOS only; see
// set_open_url_handler). Every scheme is passed through. `url` is the full URL
// as the OS delivered it, valid only for the duration of the call, and NOT
// validated: the embedder must check the scheme against the ones it
// registered before acting on it.
typedef void (*laufey_open_url_fn)(void* user_data, const char* url);

// How many second-instance launches a backend buffers while no handler is
// registered (see set_second_instance_handler); older ones are discarded.
#define LAUFEY_MAX_PENDING_SECOND_INSTANCES 16

// Callback fired in the running instance when the app is launched again while
// single-instance mode is on (see set_second_instance_handler). `argv` holds
// the `argc` arguments the new launch got after the executable name, `cwd`
// its working directory, all UTF-8 and valid only for the duration of the
// call. They are NOT validated beyond that: any process of the same user can
// send them.
typedef void (*laufey_second_instance_fn)(void* user_data,
                                          const char* const* argv, size_t argc,
                                          const char* cwd);

// --- Passkeys (API >= 37) ---------------------------------------------------
//
// Request kinds for passkey_request.
#define LAUFEY_PASSKEY_CREATE 0  // registration (navigator.credentials.create)
#define LAUFEY_PASSKEY_GET 1     // authentication (navigator.credentials.get)

// Capability flags returned by passkey_capabilities.
#define LAUFEY_PASSKEY_PLATFORM_AUTHENTICATOR (1u << 0)
#define LAUFEY_PASSKEY_SECURITY_KEYS (1u << 1)

// Largest options document passkey_request accepts, in bytes.
#define LAUFEY_PASSKEY_MAX_OPTIONS_BYTES 65536

// Result of passkey_request: `result_json` is a NUL-terminated UTF-8 JSON
// envelope, valid only for the duration of the call (copy it). See
// passkey_request for the format and the threading.
typedef void (*laufey_passkey_result_fn)(void* user_data,
                                         const char* result_json);

// --- WebAuthn provider (API >= 63) -----------------------------------------
//
// The app as the authenticator behind its web views' navigator.credentials
// (a page's own WebAuthn, for any relying party): set_webauthn_provider
// registers a handler that receives each ceremony a page starts, after the
// backend's browser checks, and answers it with webauthn_provider_respond.
// See docs/webviews.md ("WebAuthn provider") for the contract and the JSON.
//
// Event kinds the handler receives.
#define LAUFEY_WEBAUTHN_PROVIDER_REQUEST 0  // a ceremony: answer it
#define LAUFEY_WEBAUTHN_PROVIDER_CANCEL 1   // a ceremony ended unanswered
// Flags for set_webauthn_provider: what the provider is, which the page sees
// through PublicKeyCredential's static methods.
// A user-verifying platform authenticator
// (isUserVerifyingPlatformAuthenticatorAvailable() resolves true).
#define LAUFEY_WEBAUTHN_PROVIDER_PLATFORM (1u << 0)
// Answers mediation: "conditional" requests (isConditionalMediationAvailable()
// resolves true; without it a conditional get is NotSupportedError).
#define LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL (1u << 1)

// A provider event: `kind` LAUFEY_WEBAUTHN_PROVIDER_*, `event_json` a
// NUL-terminated UTF-8 JSON object valid only for the call (copy it). Called
// on the backend's UI thread; it must return promptly (answer later, from
// any thread).
typedef void (*laufey_webauthn_provider_fn)(void* user_data, uint32_t kind,
                                            const char* event_json);

// --- FedCM, the browser role (API >= 68) -----------------------------------
//
// A page's navigator.credentials.get({ identity }) in a web view: the backend
// makes every request to the identity provider (IdP) itself, under FedCM's
// privacy rules, and asks the app (the browser UI) only to show the account
// chooser. See docs/webviews.md ("FedCM") for the contract.
//
// Event kinds the handler receives.
#define LAUFEY_FEDCM_EVENT_REQUEST 0  // a request: answer it
#define LAUFEY_FEDCM_EVENT_CANCEL 1   // a request ended unanswered
// fedcm_capabilities: where the backend's FedCM runs.
#define LAUFEY_FEDCM_UNSUPPORTED 0
// A page-world shim forwarding to glue in the backend's isolated world
// (WKWebView, WebKitGTK).
#define LAUFEY_FEDCM_ISOLATED 1
// The same shim in the page's own world (WebView2: no isolated world).
#define LAUFEY_FEDCM_MAIN_WORLD 2

// A FedCM event: `kind` LAUFEY_FEDCM_EVENT_*, `event_json` a NUL-terminated
// UTF-8 JSON object valid only for the call (copy it). It always starts
// {"id":<n>,...}.
//
// REQUEST, "kind":"choose" (show the accounts; answer with one):
//   {"id","kind":"choose","webviewId","windowId","partition",
//    "rp":{"origin","topOrigin"},
//    "idp":{"configURL","origin","name"?,"iconUrl"?,"brandColor"?,
//           "termsUrl"?,"privacyUrl"?},
//    "mode":"passive"|"active","context":"signin"|"signup"|"use"|"continue",
//    "accounts":[{"id","name"?,"email"?,"tel"?,"username"?,"givenName"?,
//                 "pictureUrl"?,"returning":bool,"loginHints"?:[..],
//                 "domainHints"?:[..]}]}
// REQUEST, "kind":"signin-needed" (the IdP has no account for this request;
// the app may open "loginUrl" in a popup or tab, then retry):
//   {"id","kind":"signin-needed","webviewId","windowId","partition","rp",
//    "idp","mode","context","loginUrl","canRetry":bool}
// ("loginUrl" carries the page's login_hint / domain_hint; "canRetry" is
// false once the one retry was used.)
// CANCEL: {"id"} (the page aborted or navigated, the view closed).
//
// The backend never fetches "pictureUrl" or "iconUrl": the app fetches them,
// uncredentialed, if it shows them. Called on the backend's UI thread; it
// must return promptly (answer later, from any thread).
typedef void (*laufey_fedcm_handler_fn)(void* user_data, uint32_t kind,
                                        const char* event_json);

// --- Platform authenticator: user verification and keys (API >= 64) --------
//
// What an app needs to be a real authenticator behind its WebAuthn provider:
// the OS verifying the user (verify_user) and P-256 signing keys the OS holds
// (key_create / key_sign / key_get / key_delete / key_list). See
// docs/webviews.md ("Being the authenticator").
//
// verify_user results (the callback's `result`).
#define LAUFEY_USER_VERIFICATION_VERIFIED 0     // the OS verified the user
#define LAUFEY_USER_VERIFICATION_CANCELLED 1    // dismissed, or timed out
#define LAUFEY_USER_VERIFICATION_UNAVAILABLE 2  // nothing here can verify
#define LAUFEY_USER_VERIFICATION_FAILED 3       // not verified, or bad input
// The answer of verify_user, EXACTLY ONCE, on any thread: `result`
// LAUFEY_USER_VERIFICATION_*, `reason` a NUL-terminated UTF-8 explanation
// (NULL for VERIFIED) valid only for the call.
typedef void (*laufey_user_verification_fn)(void* user_data, int32_t result,
                                            const char* reason);

// authenticator_capabilities bits.
// verify_user can ask the user now (macOS: LocalAuthentication can evaluate
// device-owner authentication; Windows: Windows Hello is set up; Linux:
// polkit's authority is on the system bus).
#define LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION (1u << 0)
// The key entry points work (a key's protection is in its document).
#define LAUFEY_AUTHENTICATOR_CAP_KEYS (1u << 1)
// key_create makes Secure Enclave keys (macOS, the app signed with a
// keychain access group).
#define LAUFEY_AUTHENTICATOR_CAP_KEYS_SECURE_ENCLAVE (1u << 2)
// key_create makes TPM keys (Windows, the Platform Crypto Provider with
// P-256).
#define LAUFEY_AUTHENTICATOR_CAP_KEYS_TPM (1u << 3)
// LAUFEY_KEY_REQUIRE_USER_VERIFICATION binds the verification to the key in
// the OS (macOS data-protection keychain: an access control the key can't be
// used without); elsewhere laufey verifies the user before each signature.
#define LAUFEY_AUTHENTICATOR_CAP_KEYS_BOUND_USER_VERIFICATION (1u << 4)

// Statuses of the key entry points.
#define LAUFEY_KEY_OK 0
#define LAUFEY_KEY_NOT_FOUND 1    // no key with that tag
#define LAUFEY_KEY_UNAVAILABLE 2  // the OS facility can't answer (reason)
#define LAUFEY_KEY_FAILED 3       // bad arguments, or the OS call failed
#define LAUFEY_KEY_CANCELLED 4    // key_sign: the user didn't verify
#define LAUFEY_KEY_EXISTS 5       // key_create: the tag is taken
// key_create flags.
// Every signature needs the user verified (see
// LAUFEY_AUTHENTICATOR_CAP_KEYS_BOUND_USER_VERIFICATION for who enforces it).
#define LAUFEY_KEY_REQUIRE_USER_VERIFICATION (1u << 0)
// Secure Enclave or TPM only: UNAVAILABLE instead of a software key.
#define LAUFEY_KEY_HARDWARE_ONLY (1u << 1)
// key_sign formats: ECDSA over SHA-256(data) as DER (an X9.62
// Ecdsa-Sig-Value, what WebAuthn's ES256 signatures are) or raw r || s
// (IEEE P1363, 64 bytes; JOSE / WebCrypto).
#define LAUFEY_KEY_SIGNATURE_DER 0
#define LAUFEY_KEY_SIGNATURE_RAW 1
// Largest data key_sign signs (decoded bytes), and the longest tag.
#define LAUFEY_KEY_MAX_SIGN_BYTES 65536
#define LAUFEY_KEY_MAX_TAG_BYTES 128

// --- Default browser (API >= 65) -------------------------------------------
//
// Whether the app is the OS's default web browser (the handler of http and
// https), and asking to become it. See docs/default-browser.md.
//
// Results of default_browser_status, set_default_browser and its callback.
#define LAUFEY_DEFAULT_BROWSER_OK 0  // read / the app is now the default
#define LAUFEY_DEFAULT_BROWSER_DECLINED \
  1  // set: the user kept another browser (the OS's confirmation), or the
     // OS left the default as it was
#define LAUFEY_DEFAULT_BROWSER_SETTINGS_OPENED \
  2  // set: the OS lets only the user choose (Windows); its default-apps
     // settings were opened at this app for the user to pick it
#define LAUFEY_DEFAULT_BROWSER_NOT_SUPPORTED \
  3  // set: the app can't be the default as installed (the status JSON's
     // "reason" says why: no bundle, its Info.plist / .desktop entry /
     // registry doesn't declare http and https)
#define LAUFEY_DEFAULT_BROWSER_FAILED 4  // the OS call failed, bad arguments
// The answer of set_default_browser, EXACTLY ONCE, on any thread: `result`
// LAUFEY_DEFAULT_BROWSER_*, `status_json` default_browser_status's document
// as it is afterwards (with "reason" when result isn't OK), NUL-terminated
// UTF-8, valid only for the call.
typedef void (*laufey_default_browser_fn)(void* user_data, int32_t result,
                                          const char* status_json);

// --- UI-thread tasks (API >= 42) -------------------------------------------
//
// A task for dispatch_ui_task. Called EXACTLY ONCE: with `ran` true on the
// backend's UI thread, or with `ran` false (on any thread) when the backend
// can no longer run UI tasks because its event loop has ended or is ending.
typedef void (*laufey_ui_task_fn)(void* data, bool ran);

// --- Auth session (API >= 42) ----------------------------------------------
//
// Outcome of auth_session_start, passed to laufey_auth_session_result_fn.
#define LAUFEY_AUTH_SESSION_OK 0  // `value`: the callback URL
#define LAUFEY_AUTH_SESSION_CANCELLED \
  1  // the user closed the sheet / declined, the
     // anchor window closed, auth_session_cancel,
     // or test_cancel_auth_session
#define LAUFEY_AUTH_SESSION_NOT_SUPPORTED \
  2  // no OS auth session here (Windows, Linux,
     // Winit): use the system browser (RFC 8252)
#define LAUFEY_AUTH_SESSION_INVALID 3  // bad url / callback / window
#define LAUFEY_AUTH_SESSION_BUSY 4     // another session is in progress
#define LAUFEY_AUTH_SESSION_FAILED 5   // the OS refused or failed

// Capability bits returned by auth_session_capabilities.
#define LAUFEY_AUTH_SESSION_CAP_SUPPORTED (1u << 0)  // auth_session_start works
#define LAUFEY_AUTH_SESSION_CAP_EPHEMERAL \
  (1u << 1)  // LAUFEY_AUTH_SESSION_EPHEMERAL is honored
#define LAUFEY_AUTH_SESSION_CAP_HTTPS_CALLBACK \
  (1u << 2)  // an https:// callback (macOS 14.4+; the app
             // needs the host's associated domain)

// Flags for auth_session_start.
#define LAUFEY_AUTH_SESSION_EPHEMERAL \
  (1u << 0)  // no shared cookies / no consent prompt

// Longest url / callback auth_session_start accepts, in bytes.
#define LAUFEY_AUTH_SESSION_MAX_URL_BYTES 8192

// Result of auth_session_start: `status` is a LAUFEY_AUTH_SESSION_* outcome;
// `value` is the callback URL for LAUFEY_AUTH_SESSION_OK and a human-readable
// message otherwise (NUL-terminated UTF-8, never NULL, valid only for the
// duration of the call).
typedef void (*laufey_auth_session_result_fn)(void* user_data, int32_t status,
                                              const char* value);

// Callback fired when the user left-clicks a tray / status-bar icon.
// (Right-click is reserved for the tray's menu.)
typedef void (*laufey_tray_click_fn)(void* user_data, uint32_t tray_id);

// Notification event reasons (passed as `reason` to
// laufey_notification_event_fn).
#define LAUFEY_NOTIFICATION_SHOWN 0
#define LAUFEY_NOTIFICATION_CLICKED 1
#define LAUFEY_NOTIFICATION_CLOSED 2
#define LAUFEY_NOTIFICATION_ACTION 3

// Callback fired for events on a notification previously shown via
// `show_notification`. `action_id_or_null` is non-NULL only for
// LAUFEY_NOTIFICATION_ACTION (the id of the action button the user clicked).
typedef void (*laufey_notification_event_fn)(void* user_data,
                                             uint32_t notification_id,
                                             int reason,
                                             const char* action_id_or_null);

// --- Permissions / runtime authorization ---
//
// Capability kinds. `0` is reserved as INVALID so that an uninitialized int
// can't be mistaken for a real kind. Add new kinds at the end; this is
// part of the wire ABI.
#define LAUFEY_PERMISSION_INVALID 0
#define LAUFEY_PERMISSION_NOTIFICATIONS 1
// (API >= 41) request_permission only: ask for quiet ("provisional")
// notification authorization, which macOS grants without a prompt; the
// notifications go to the Notification Center without a banner or sound
// until the user keeps them. Elsewhere the same as NOTIFICATIONS.
// query_permission answers as for NOTIFICATIONS.
#define LAUFEY_PERMISSION_NOTIFICATIONS_PROVISIONAL 2

// Authorization state returned by permission callbacks.
//   GRANTED:     the runtime may use the capability.
//   DENIED:      the user (or policy) declined; do not prompt again -- the
//                OS won't show it.
//   PROMPT:      the user has not yet decided; calling request_permission
//                will display a system prompt.
//   UNSUPPORTED: this capability is not authorizable in the current
//                environment (e.g. unbundled macOS process with no
//                CFBundleIdentifier, or a backend that has no concept of
//                the kind on this platform).
#define LAUFEY_PERMISSION_STATUS_GRANTED 0
#define LAUFEY_PERMISSION_STATUS_DENIED 1
#define LAUFEY_PERMISSION_STATUS_PROMPT 2
#define LAUFEY_PERMISSION_STATUS_UNSUPPORTED 3

// Callback invoked with the result of request_permission / query_permission.
// Always fired on the UI thread (backends hop via their UI dispatch if the
// underlying OS API completes on a background queue).
typedef void (*laufey_permission_callback_fn)(void* user_data, int status);

// Callback for mouse click events.
typedef void (*laufey_mouse_click_fn)(
    void* user_data, uint32_t window_id,
    int state,           // LAUFEY_MOUSE_PRESSED or LAUFEY_MOUSE_RELEASED
    int button,          // LAUFEY_MOUSE_BUTTON_*
    double x,            // x position in window coordinates
    double y,            // y position in window coordinates
    uint32_t modifiers,  // bitmask of LAUFEY_MOD_* flags
    int32_t click_count  // 1 = single, 2 = double click
);

// Callback for mouse move events.
typedef void (*laufey_mouse_move_fn)(
    void* user_data, uint32_t window_id,
    double x,           // x position in window coordinates
    double y,           // y position in window coordinates
    uint32_t modifiers  // bitmask of LAUFEY_MOD_* flags
);

// Wheel delta mode
#define LAUFEY_WHEEL_DELTA_PIXEL 0
#define LAUFEY_WHEEL_DELTA_LINE 1
#define LAUFEY_WHEEL_DELTA_PAGE 2

// Callback for wheel (scroll) events.
typedef void (*laufey_wheel_fn)(
    void* user_data, uint32_t window_id,
    double delta_x,      // horizontal scroll; positive = right (DOM WheelEvent)
    double delta_y,      // vertical scroll; positive = down (DOM WheelEvent)
    double x,            // cursor x position in window coordinates
    double y,            // cursor y position in window coordinates
    uint32_t modifiers,  // bitmask of LAUFEY_MOD_* flags
    int32_t delta_mode   // LAUFEY_WHEEL_DELTA_*
);

// Callback for cursor enter/leave events (mouseenter/mouseleave).
typedef void (*laufey_cursor_enter_leave_fn)(
    void* user_data, uint32_t window_id,
    int entered,        // 1 = cursor entered window, 0 = cursor left window
    double x,           // cursor x position in window coordinates
    double y,           // cursor y position in window coordinates
    uint32_t modifiers  // bitmask of LAUFEY_MOD_* flags
);

// Callback for window move events.
typedef void (*laufey_move_fn)(void* user_data, uint32_t window_id,
                               int x,  // new x position
                               int y   // new y position
);

// Callback for window resize events.
typedef void (*laufey_resize_fn)(void* user_data, uint32_t window_id,
                                 int width,  // new width in pixels
                                 int height  // new height in pixels
);

// Callback for window focus/blur events.
typedef void (*laufey_focused_fn)(
    void* user_data, uint32_t window_id,
    int focused  // 1 = window gained focus, 0 = window lost focus
);

// Callback for keyboard events.
typedef void (*laufey_keyboard_event_fn)(
    void* user_data, uint32_t window_id,
    int state,        // LAUFEY_KEY_PRESSED or LAUFEY_KEY_RELEASED
    const char* key,  // logical key (W3C UI Events key value, e.g. "a",
                      // "Enter", "Shift")
    const char*
        code,  // physical key code (W3C UI Events code, e.g. "KeyA", "Enter")
    uint32_t modifiers,  // bitmask of LAUFEY_MOD_* flags
    bool repeat);

// Callback for window close requested events. Registering this handler
// (API >= 31) makes the backend WAIT: the window does not close on its own
// when the user clicks the close button. Do whatever work is needed --
// flush writes, close file handles, ask the user -- then call
// close_window(window_id) -- the existing API, safe to call from any
// thread, at any later time, synchronously or asynchronously -- to
// actually close it. Doing nothing leaves the window open indefinitely.
// With no handler registered, the window closes immediately on click, same
// as backends predating API 31.
//
// The defer is PROCESS-WIDE, not per-window: once registered, the handler
// receives (and holds open) EVERY window's close click. A handler that only
// wants to intercept some windows must call close_window(window_id) itself
// for the rest, or they become unclosable. (The Rust capi's per-window
// on_close_requested wrapper does this automatically for windows without a
// registered handler.)
typedef void (*laufey_close_requested_fn)(void* user_data, uint32_t window_id);

// Callback fired when a window finishes loading a navigation (the document and
// its subresources have loaded and the first content frame has been produced).
// Embedders use this to reveal a window created with LAUFEY_WINDOW_FLAG_HIDDEN
// only once there is real content to show. Fires once per completed navigation,
// so it may be called again on subsequent in-app navigations. API >= 27.
typedef void (*laufey_page_load_fn)(void* user_data, uint32_t window_id);

// --- Custom URL scheme handler (in-process app transport, API >= 26) --------
//
// A custom scheme handler lets the embedder service webview requests for a
// registered URL scheme (e.g. "app://...") entirely in-process, with no network
// socket. The backend delivers each request to a laufey_scheme_request_fn and
// the embedder streams a response back through the scheme_response_* vtable
// functions. Both request and response bodies are streamed.
//
// Every web-engine backend serves the built-in scheme "app". An embedder may
// register further schemes (e.g. its own "myapp"); each registered scheme is
// a real origin in the page: `location.origin` is `<scheme>://<host>`, the
// page is a secure context (crypto.subtle, secure-only APIs), cross-origin
// fetches carry `Origin: <scheme>://<host>`, CORS works, and localStorage /
// IndexedDB are per-origin (and persist wherever the backend keeps a
// persistent profile; the CEF host uses a per-process temporary one). See
// register_scheme_handler for the ordering contract that makes this hold on
// every backend.
//
// Header lists are encoded as a flat buffer of NUL-terminated strings laid out
// as name, value, name, value, ... -- `headers_len` is the total byte length
// including every terminating NUL. Header names are lowercase.

// Opaque handle for one in-flight scheme exchange. Valid from the moment the
// request callback fires until scheme_response_finish releases it.
typedef struct laufey_scheme_exchange laufey_scheme_exchange_t;

// Invoked when the webview issues a request for a registered scheme. Runs on a
// backend-internal thread; the embedder must not block it. `exchange` is used
// for every subsequent streaming call and is owned by the embedder, which must
// eventually call scheme_response_finish to release it. The request body (if
// any) is pulled via scheme_request_read_body.
typedef void (*laufey_scheme_request_fn)(void* user_data, uint32_t window_id,
                                         laufey_scheme_exchange_t* exchange,
                                         const char* method, const char* url,
                                         const char* headers,
                                         size_t headers_len);

// Invoked if the webview cancels the request (navigation away, window closed,
// the fetch aborted) before the response is finished. After this fires the
// embedder must stop writing and call scheme_response_finish to release
// `exchange`. Optional. Called at most once per exchange, on a backend
// thread, never once scheme_response_finish has returned; `exchange` stays
// valid for the call. The embedder may call scheme_response_finish from
// inside it, but must not block in it on a finish made on another thread.
// Where a backend can't observe a cancel (WebKitGTK before the response head
// is sent; WebView2 for a response it takes in one piece) it is not called,
// and the next scheme_response_write fails instead.
typedef void (*laufey_scheme_cancel_fn)(void* user_data,
                                        laufey_scheme_exchange_t* exchange);

// --- Frames of scheme requests (API >= 56) ----------------------------------
//
// Which frame of its window made a custom-scheme request, as the engine
// knows it (scheme_request_frame). UNKNOWN where the engine does not say:
// WebView2 and WebKitGTK, and WKWebView before the frame was exposed to the
// scheme handler.
#define LAUFEY_FRAME_UNKNOWN 0
#define LAUFEY_FRAME_MAIN 1  // the window's top-level document
#define LAUFEY_FRAME_SUB 2   // a frame inside it

// --- Will-navigate (API >= 56) -----------------------------------------------
//
// How a top-level navigation started (laufey_will_navigate_fn's `kind`).
#define LAUFEY_NAVIGATION_KIND_OTHER 0     // a form, typed, anything else
#define LAUFEY_NAVIGATION_KIND_LINK 1      // a link the user activated
#define LAUFEY_NAVIGATION_KIND_SCRIPT 2    // `location = …` and the like
#define LAUFEY_NAVIGATION_KIND_REDIRECT 3  // a server or meta redirect
#define LAUFEY_NAVIGATION_KIND_WINDOW_OPEN \
  4  // reserved: popups (window.open,
     // target=_blank) keep their own
     // rule and are not reported

// The embedder's answer (answer_will_navigate).
#define LAUFEY_NAVIGATION_DEFAULT 0  // the navigation guard decides
#define LAUFEY_NAVIGATION_ALLOW 1    // load it in the window, guard or not
#define LAUFEY_NAVIGATION_REFUSE 2   // cancel it; nothing opens anywhere

// A top-level navigation of `window_id` is about to happen and waits for
// answer_will_navigate(`request_id`, …). `url` is the destination; the
// `initiator` is the URL of the document that started it, or NULL when the
// engine does not say. Fires on the backend UI thread; the strings are valid
// for the call only.
typedef void (*laufey_will_navigate_fn)(void* user_data, uint32_t window_id,
                                        uint64_t request_id, const char* url,
                                        const char* initiator, uint32_t kind);

// --- Child web views (API >= 58) ---------------------------------------------
//
// A web view is a second, native browser view inside a window, laid over the
// window's page at bounds the embedder sets (create_webview). It loads
// http(s) sites, including ones that refuse to be framed, as a browsing
// context of its own: no bridge (no injected script, no JS calls, no
// bindings, no custom-scheme handlers), none of the app's storage (its own
// partition), and none of the window's navigation guard / will-navigate
// handler. It closes with its window. See docs/webviews.md.

// Bits returned by webview_capabilities.
#define LAUFEY_WEBVIEW_CAP_SUPPORTED (1u << 0)  // create_webview works
#define LAUFEY_WEBVIEW_CAP_CAPTURE (1u << 1)    // webview_capture
#define LAUFEY_WEBVIEW_CAP_EVALUATE (1u << 2)   // webview_evaluate
// Persistent partitions keep their cookies / storage across launches (a
// backend without them serves every partition in memory).
#define LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS (1u << 3)
// "permissions": "ask" prompts the user (else it behaves as "deny").
#define LAUFEY_WEBVIEW_CAP_PERMISSION_PROMPTS (1u << 4)
// webview_set_z_order and the RAISE / LOWER commands restack the window's
// views (else the order stays the creation order and they return false).
#define LAUFEY_WEBVIEW_CAP_Z_ORDER (1u << 5)
#define LAUFEY_WEBVIEW_CAP_ZOOM (1u << 6)      // webview_set_zoom / _get_zoom
#define LAUFEY_WEBVIEW_CAP_FIND (1u << 7)      // webview_find + FIND_RESULT
#define LAUFEY_WEBVIEW_CAP_DEVTOOLS (1u << 8)  // webview_open_devtools
#define LAUFEY_WEBVIEW_CAP_CONTEXT_MENU (1u << 9)  // CONTEXT_MENU, "app" menus
#define LAUFEY_WEBVIEW_CAP_PRINT (1u << 10)        // webview_print
// "clipboardRead" / "clipboardWrite" are applied (else the engine's default:
// writes on a user gesture, reads as the engine decides).
#define LAUFEY_WEBVIEW_CAP_CLIPBOARD (1u << 11)
// KEY events with "forwarded": false for keydowns the page did not handle.
#define LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS (1u << 12)
// "forwardKeys" / webview_set_forward_keys: those keys skip the page and
// come as KEY events with "forwarded": true.
#define LAUFEY_WEBVIEW_CAP_FORWARD_KEYS (1u << 13)
// The app menu's accelerators win over a focused view's page: the item
// fires and the page never sees the key.
#define LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS (1u << 14)
// webview_command BLUR hands the keyboard back to the window's page, without
// activating the app or reordering windows.
#define LAUFEY_WEBVIEW_CAP_BLUR (1u << 15)
// KEY events with "type": "keyup" for the keyup of each forwarded keydown.
#define LAUFEY_WEBVIEW_CAP_KEY_UP (1u << 16)
// A "forwardKeys" entry with a leading '!' ("!CmdOrCtrl+W") is matched before
// the app menu's accelerators (the others after them).
#define LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU (1u << 17)
// "downloads": "app" (API >= 59): each download comes as DOWNLOAD events and
// the app decides it with webview_download_control (else create_webview
// refuses the option as INVALID).
#define LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS (1u << 18)
// webview_download_control PAUSE / RESUME work (else they answer
// UNSUPPORTED). An engine that can only resume what the server lets it
// reports the bit and says "canResume" per download.
#define LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE (1u << 19)
// "permissions": "app" (API >= 59): each permission request comes as a
// PERMISSION_REQUEST event and the app answers it with
// webview_permission_respond (else create_webview refuses the option as
// INVALID).
#define LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS (1u << 20)
// WebAuthn (navigator.credentials.create / .get) in a view's page, for any
// relying party (a third-party site's own RP ID), not only ones the app's
// associated domains list. PLATFORM: the OS platform authenticator (Touch ID
// / iCloud Keychain, Windows Hello) and the OS passkey sheet; SECURITY_KEY:
// roaming security keys (USB / NFC). Neither: the engine refuses or cannot
// show the ceremony for an arbitrary RP. WKWebView reports both only when
// the process is signed with com.apple.developer.web-browser.public-key-
// credential (a managed entitlement, with a provisioning profile); WebView2
// reports what webauthn.dll offers; WebKitGTK and CEF report neither (see
// docs/webviews.md).
#define LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM (1u << 21)
#define LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY (1u << 22)
// The WebAuthn provider hook (API >= 63): set_webauthn_provider's handler
// receives the ceremonies pages start, in views and in windows' own pages
// (WebKitGTK, WKWebView on macOS 11+, WebView2; NULL entry points and no bit
// on CEF and Winit).
#define LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER (1u << 23)
// webview_clear_data works (API >= 65): a partition's browsing data can be
// cleared, live views or not (bits 24..27 are the engine, below).
#define LAUFEY_WEBVIEW_CAP_CLEAR_DATA (1u << 29)
// Bits 24..27: the engine (LAUFEY_WEBVIEW_ENGINE_*), 0 when unsupported.
#define LAUFEY_WEBVIEW_ENGINE_SHIFT 24
#define LAUFEY_WEBVIEW_ENGINE_MASK (0xfu << 24)
// "allowPopups": "window" (laufey 0.14): a popup opens in a new top-level
// window with a view of its own (else create_webview refuses the option as
// INVALID). See create_webview.
#define LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS (1u << 28)
// Content blocking (API >= 66): webview_content_rules_* work. Which rule
// actions this engine enforces: webview_content_rule_actions.
#define LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING (1u << 30)
// webview_content_rules_blocked_count counts the requests the view's rule
// lists blocked (API >= 66; the engines where laufey enforces "block"
// itself: WebView2, CEF). WKWebView and WebKitGTK block inside WebKit and
// tell nobody: no bit, and the count is -1.
#define LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT (1u << 31)
#define LAUFEY_WEBVIEW_ENGINE_CEF 1
#define LAUFEY_WEBVIEW_ENGINE_WKWEBVIEW 2
#define LAUFEY_WEBVIEW_ENGINE_WEBVIEW2 3
#define LAUFEY_WEBVIEW_ENGINE_WEBKITGTK 4

// Extended web view capabilities (API >= 69, webview_capabilities_ex).
// Native file:// loading with explicit read-access scope (webview_load_file).
#define LAUFEY_WEBVIEW_CAP_EX_FILE_URL (1u << 0)
// Live TLS / certificate chain reporting (SECURITY_CHANGED +
// webview_get_security_info).
#define LAUFEY_WEBVIEW_CAP_EX_TLS_INFO (1u << 1)
// Interceptable certificate error events (CERT_ERROR +
// webview_cert_error_respond).
#define LAUFEY_WEBVIEW_CAP_EX_CERT_ERROR (1u << 2)
// Structured process termination events (PROCESS_TERMINATED) and
// webview_terminate_process.
#define LAUFEY_WEBVIEW_CAP_EX_PROCESS_LIFECYCLE (1u << 3)
// Hung / recovered process state events (RESPONSIVE).
#define LAUFEY_WEBVIEW_CAP_EX_PROCESS_RESPONSIVE (1u << 4)
// Per-view process info (PID and/or memory via webview_get_process_info).
#define LAUFEY_WEBVIEW_CAP_EX_PROCESS_INFO (1u << 5)
// Per-partition third-party cookie blocking (webview_set_privacy_policy).
#define LAUFEY_WEBVIEW_CAP_EX_THIRD_PARTY_COOKIES (1u << 6)
// Per-partition navigator.globalPrivacyControl JS signal.
#define LAUFEY_WEBVIEW_CAP_EX_GPC_JS (1u << 7)
// Per-partition Sec-GPC: 1 HTTP request header injection.
#define LAUFEY_WEBVIEW_CAP_EX_GPC_HEADER (1u << 8)
// Runtime per-view DevTools / Web Inspector toggle (webview_set_inspectable).
#define LAUFEY_WEBVIEW_CAP_EX_INSPECTABLE (1u << 9)
// Save page as PDF bytes (webview_print_to_pdf).
#define LAUFEY_WEBVIEW_CAP_EX_PRINT_TO_PDF (1u << 10)
// Picture-in-Picture toggle (webview_toggle_pip, API >= 71).
#define LAUFEY_WEBVIEW_CAP_EX_PICTURE_IN_PICTURE (1u << 11)
// Per-view audio mute & playback state (webview_set_muted / is_muted /
// MEDIA_STATE, API >= 71).
#define LAUFEY_WEBVIEW_CAP_EX_MEDIA_CONTROLS (1u << 12)
// OS Now Playing / hardware media keys integration (API >= 71: macOS
// MPNowPlayingInfoCenter/MPRemoteCommandCenter, Windows SMTC).
#define LAUFEY_WEBVIEW_CAP_EX_MEDIA_SESSION (1u << 13)
// Native Chrome DevTools Protocol passthrough (webview_cdp_send / subscribe,
// API >= 71: WebView2 and CEF).
#define LAUFEY_WEBVIEW_CAP_EX_CDP_NATIVE (1u << 14)
// Browser extensions per partition (webview_extension_*, API >= 71: macOS
// 15.4+ WKWebExtensionController, Windows WebView2 ICoreWebView2Profile7).
#define LAUFEY_WEBVIEW_CAP_EX_EXTENSIONS (1u << 15)
// Native tab suspension (webview_set_suspended / webview_is_suspended,
// API >= 72).
#define LAUFEY_WEBVIEW_CAP_EX_SUSPEND (1u << 16)
// Full-page screenshot capture beyond viewport (webview_capture_ex with
// fullPage: true, API >= 72).
#define LAUFEY_WEBVIEW_CAP_EX_CAPTURE_FULL_PAGE (1u << 17)
// Clipped screenshot capture (webview_capture_ex with clip: {x,y,width,height},
// API >= 72).
#define LAUFEY_WEBVIEW_CAP_EX_CAPTURE_CLIP (1u << 18)
// Per-cookie inspection & deletion per partition (webview_list_cookies /
// webview_delete_cookie, API >= 72).
#define LAUFEY_WEBVIEW_CAP_EX_COOKIES (1u << 19)
// Strict per-tab process isolation on create_webview (isolatedProcess: true,
// API >= 72).
#define LAUFEY_WEBVIEW_CAP_EX_ISOLATED_PROCESS (1u << 20)
// Per-view autoplay policy on create_webview (autoplayPolicy: "allow" |
// "user-gesture" | "no-audio", API >= 73).
#define LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY (1u << 21)
// Per-view initial background color on create_webview (backgroundColor:
// "#rgb" | "#rrggbb" | "#rrggbbaa" | "transparent", API >= 73).
#define LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR (1u << 22)
// Per-view media playback pause / suspension (webview_pause_all_media_playback
// / webview_set_media_playback_suspended, API >= 73).
#define LAUFEY_WEBVIEW_CAP_EX_MEDIA_PLAYBACK_SUSPENSION (1u << 23)
// Programmatic URL download routed through the existing download pipeline
// (window_download_url / webview_download_url, API >= 74).
#define LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL (1u << 24)

// Statuses: create_webview's *status_out, webview_navigate's return value,
// and the result callbacks' `status`.
#define LAUFEY_WEBVIEW_OK 0
#define LAUFEY_WEBVIEW_UNSUPPORTED 1      // no web views on this backend / OS
#define LAUFEY_WEBVIEW_NOT_ALLOWED_URL 2  // not an http(s) URL with a host
#define LAUFEY_WEBVIEW_LIMIT 3         // LAUFEY_WEBVIEW_MAX_PER_WINDOW reached
#define LAUFEY_WEBVIEW_NO_WINDOW 4     // the window is unknown or closed
#define LAUFEY_WEBVIEW_INVALID 5       // malformed options or argument
#define LAUFEY_WEBVIEW_CLOSED 6        // the web view is unknown or closed
#define LAUFEY_WEBVIEW_FAILED 7        // the engine failed
#define LAUFEY_WEBVIEW_SCRIPT_ERROR 8  // evaluate: the script threw
#define LAUFEY_WEBVIEW_NOT_SERIALIZABLE 9  // evaluate: no JSON for the value
// open_devtools: app DevTools are off; autofill_respond: an answer the event
// can't take.
#define LAUFEY_WEBVIEW_NOT_ALLOWED 10

// The most web views one window holds at once.
#define LAUFEY_WEBVIEW_MAX_PER_WINDOW 32

// Commands for webview_command.
#define LAUFEY_WEBVIEW_COMMAND_BACK 1
#define LAUFEY_WEBVIEW_COMMAND_FORWARD 2
#define LAUFEY_WEBVIEW_COMMAND_RELOAD 3
#define LAUFEY_WEBVIEW_COMMAND_RELOAD_IGNORE_CACHE 4
#define LAUFEY_WEBVIEW_COMMAND_STOP 5
#define LAUFEY_WEBVIEW_COMMAND_FOCUS 6  // give the view the keyboard focus
// Above / below every other web view of its window
// (LAUFEY_WEBVIEW_CAP_Z_ORDER).
#define LAUFEY_WEBVIEW_COMMAND_RAISE 7
#define LAUFEY_WEBVIEW_COMMAND_LOWER 8
// Hand the keyboard focus back to the window's page if the view has it
// (LAUFEY_WEBVIEW_CAP_BLUR): FOCUS {"focused": false, "reason": "blur"}. The
// app is not activated and no window moves; true also when the view did not
// have the focus.
#define LAUFEY_WEBVIEW_COMMAND_BLUR 9

// Event kinds (laufey_webview_event_fn `kind`) and their `detail_json`:
//   TITLE       {"title": string}
//   URL         {"url": string, "canGoBack": bool, "canGoForward": bool}
//               (each main-frame URL change, same-document ones included)
//   LOAD        {"state": "loading" | "interactive" | "complete" | "failed",
//                "url": string, "error"?: {"code": string, "message": string}}
//               "loading" when a main-frame navigation starts, "interactive"
//               when its document commits, "complete" when it finishes,
//               "failed" when it fails (never for a stop or a navigation
//               replaced by another). error.code: "network", "dns", "tls",
//               "blocked", "aborted" or "failed".
//   CONSOLE     {"level": "log" | "info" | "warn" | "error" | "debug",
//                "message": string, "source"?: string, "line"?: number}
//   FOCUS       {"focused": bool, "reason"?: "hidden" | "blur"}: the view
//               gained / lost the keyboard focus. Hiding a focused view
//               (webview_set_visible false) gives the focus back to the
//               window's page, reported with "reason": "hidden"; BLUR with
//               "reason": "blur". Any other change has no "reason".
//   NEW_WINDOW  {"url": string, "disposition": "popup" | "tab" |
//                "background-tab" | "foreground-tab" | "popup-window",
//                "windowId"?: number, "webviewId"?: number}:
//               - "popup" / "tab": a popup was refused (under "allowPopups":
//                 "deny", or one "window" could not open); "popup" when the
//                 page asked for window features
//               - "background-tab" / "foreground-tab": the user activated a
//                 link with Cmd (macOS) / Ctrl (Windows, Linux) held or with
//                 the middle button; "foreground-tab" when Shift was held
//                 too. Nothing loads in the view, whatever "allowPopups"
//                 says; the app opens the URL where it likes. Only for a URL
//                 the view could load (http(s), about:blank). WebKit
//                 (WKWebView, WebKitGTK) reports the click's modifiers and
//                 button; on WebView2 they are the keys held at the
//                 view's last mouse press (or at the request, for a keyboard
//                 activation) and that press's button; on CEF Chromium's own
//                 disposition, checked against the keys and button of the
//                 view's last mouse press (a plain target=_blank click stays
//                 a popup)
//               - "popup-window" (under "allowPopups": "window"): the popup
//                 opened in a new window, "windowId", with a view of its own,
//                 "webviewId" (see create_webview). It comes before any event
//                 of that view
//   CLOSED      {}: the last event of the id. A popup view's ("allowPopups":
//               "window") is {"openerId": number} instead: it comes through
//               its owner's on_event and does not end the owner's user_data
#define LAUFEY_WEBVIEW_EVENT_TITLE 1
#define LAUFEY_WEBVIEW_EVENT_URL 2
#define LAUFEY_WEBVIEW_EVENT_LOAD 3
#define LAUFEY_WEBVIEW_EVENT_CONSOLE 4
#define LAUFEY_WEBVIEW_EVENT_FOCUS 5
#define LAUFEY_WEBVIEW_EVENT_NEW_WINDOW 6
#define LAUFEY_WEBVIEW_EVENT_CLOSED 7
//   FIND_RESULT {"matches": number, "activeMatch": number} (1-based; 0 with
//               no match), after webview_find
//   CONTEXT_MENU {"x", "y" (CSS px in the view), "linkUrl"?, "imageUrl"?,
//               "selectionText"?, "isEditable": bool, "mediaType"?: "image" |
//               "video" | "audio" | "canvas" | "plugin"}: the user asked for
//               a context menu (under "contextMenu": "app" the engine shows
//               none)
#define LAUFEY_WEBVIEW_EVENT_FIND_RESULT 8
#define LAUFEY_WEBVIEW_EVENT_CONTEXT_MENU 9
//   KEY         {"type": "keydown" | "keyup", "key", "code" (DOM
//               KeyboardEvent names), "altKey", "ctrlKey", "metaKey",
//               "shiftKey", "repeat", "forwarded": bool}: "forwarded" true for
//               a key matching the view's "forwardKeys" (the page never got
//               it), false for a keydown the page did not handle (where
//               LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS is reported). A forwarded
//               keydown's keyup comes as "keyup" (LAUFEY_WEBVIEW_CAP_KEY_UP),
//               matched by "code" whatever modifiers are down by then; when
//               the view loses the focus (or the app is deactivated) with
//               forwarded keys still down, their keyups come then. "metaKey"
//               is Command on macOS, the Windows / Super key elsewhere.
#define LAUFEY_WEBVIEW_EVENT_KEY 10
//   DOWNLOAD    (API >= 59, under "downloads": "app") {"id": number,
//               "state": "requested" | "progressing" | "completed" |
//               "cancelled" | "interrupted", "url": string, "filename":
//               string (the engine's suggestion as a bare, sanitized file
//               name), "mimeType"?: string, "totalBytes"?: number (left out
//               while unknown), "receivedBytes": number, "path"?: string
//               (where it is being saved, once decided), "paused"?: true,
//               "canResume"?: bool, "reason"?: string}.
//               "requested" is the first event of an id: the download waits
//               (nothing is written) until webview_download_control SAVE,
//               SAVE_AS or CANCEL answers it. "progressing" then repeats (at
//               most 5 a second per download, and once on each pause /
//               resume). "completed" and "cancelled" are the last event of
//               an id. "interrupted" ("reason": "network", "server", "file",
//               "crash" or "failed") is the last one too unless "canResume"
//               is true, in which case RESUME or CANCEL ends the wait.
//               Closing the view cancels its downloads ("cancelled" comes
//               before CLOSED). At most
//               LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS may wait for an answer
//               per view; one more is cancelled without an event.
//   PERMISSION_REQUEST (API >= 59, under "permissions": "app") {"id": number,
//               "state": "requested" | "cancelled", "origin": string (the
//               requesting origin), "permissions": [string] ("camera",
//               "microphone", "screen", "geolocation", "notifications",
//               "midi", "pointer-lock", "storage-access", "sensors",
//               "clipboard-read", "window-management", "local-fonts",
//               "file-system", "multiple-downloads", "autoplay"; one request
//               may name several), "frame"?: {"isMain": bool, "origin"?:
//               string} (left out where the engine does not say which frame
//               asked)}. "requested" waits for webview_permission_respond;
//               until then the page's request is pending. "cancelled" (only
//               "id" and "state") says a request went away unanswered: the
//               page navigated, the engine withdrew it, or the view closed
//               (laufey refuses it). A kind the engine can't name is refused
//               without an event. At most
//               LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS may wait per view; one
//               more is refused without an event.
#define LAUFEY_WEBVIEW_EVENT_DOWNLOAD 11
#define LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST 12
//   PROCESS_TERMINATED (API >= 69) {"reason": "crash" | "memory" | "killed" |
//                      "unknown", "exitCode"?: number}
//   RESPONSIVE         (API >= 69) {"responsive": bool}
//   SECURITY_CHANGED   (API >= 69) {"state": "secure" | "insecure" | "broken" |
//                      "neutral", "protocol"?: string, "cipher"?: string,
//                      "errors"?: [string], "chainDerB64"?: [string]}
//   CERT_ERROR         (API >= 69) {"id": number, "state": "requested" |
//                      "cancelled", "url"?: string, "host"?: string,
//                      "isMainFrame"?: bool, "errors"?: [string],
//                      "chainDerB64"?: [string]}. Fail-closed until
//                      webview_cert_error_respond answers it.
#define LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED 13
#define LAUFEY_WEBVIEW_EVENT_RESPONSIVE 14
#define LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED 15
#define LAUFEY_WEBVIEW_EVENT_CERT_ERROR 16
//   MEDIA_STATE        (API >= 71) {"playing": bool, "audible": bool,
//                      "muted": bool, "pip": bool, "title"?: string,
//                      "artist"?: string, "artwork"?: string}
//   CDP_EVENT          (API >= 71) {"method": string, "params": object}
//   EXTENSION_EVENT    (API >= 71) {"type": "action_updated" |
//                      "permission_prompt", "partition": string,
//                      "extensionId": string, "badgeText"?: string,
//                      "badgeColor"?: string, "iconDataUrl"?: string,
//                      "requestId"?: number, "permissions"?: [string],
//                      "origins"?: [string]}
#define LAUFEY_WEBVIEW_EVENT_MEDIA_STATE 17
#define LAUFEY_WEBVIEW_EVENT_CDP_EVENT 18
#define LAUFEY_WEBVIEW_EVENT_EXTENSION_EVENT 19
//   MEDIA_COMMAND      (API >= 72) {"command": "play" | "pause" | "toggle" |
//                      "next" | "previous" | "stop" | "seek",
//                      "positionSec"?: number}
#define LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND 20

#define LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS 16
#define LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS 16
#define LAUFEY_WEBVIEW_MAX_PENDING_CERT_ERRORS 16

// Actions for webview_download_control.
//   SAVE     answer a "requested" download: write it to `path` (absolute; an
//            existing regular file there is replaced, the app having asked
//            the user if it wanted to; its directory must exist)
//   SAVE_AS  answer a "requested" download with the OS save panel, as
//            "downloads": "ask" does (dismissing it cancels the download)
//   CANCEL   cancel a download in any state before its last event; nothing
//            stays at "path" for one that did not complete
//   PAUSE / RESUME  (LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE) a progressing
//            download; RESUME also restarts an interrupted one whose
//            "canResume" is true
#define LAUFEY_WEBVIEW_DOWNLOAD_SAVE 1
#define LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS 2
#define LAUFEY_WEBVIEW_DOWNLOAD_CANCEL 3
#define LAUFEY_WEBVIEW_DOWNLOAD_PAUSE 4
#define LAUFEY_WEBVIEW_DOWNLOAD_RESUME 5

// webview_find flags.
#define LAUFEY_WEBVIEW_FIND_FORWARD (1u << 0)
#define LAUFEY_WEBVIEW_FIND_MATCH_CASE (1u << 1)

// Image formats for webview_capture.
#define LAUFEY_WEBVIEW_CAPTURE_PNG 0
#define LAUFEY_WEBVIEW_CAPTURE_JPEG 1

// A web view's event. Fires on any thread (most on the UI thread);
// `detail_json` (UTF-8 JSON, never NULL) is valid only during the call.
// CLOSED is the last call for `webview_id`: after it the backend never uses
// `user_data` again, so the embedder may free it there.
typedef void (*laufey_webview_event_fn)(void* user_data, uint32_t webview_id,
                                        int32_t kind, const char* detail_json);

// webview_evaluate's result. Fires EXACTLY ONCE, on any thread. On
// LAUFEY_WEBVIEW_OK `text` is the result as JSON (undefined becomes null);
// otherwise `text` is a message. Never NULL; valid only during the call.
typedef void (*laufey_webview_eval_fn)(void* user_data, int32_t status,
                                       const char* text);

// webview_capture's result. Fires EXACTLY ONCE, on any thread. On
// LAUFEY_WEBVIEW_OK `data` / `len` hold the encoded image (owned by the
// backend, valid only during the call) and `error` is NULL; otherwise `data`
// is NULL, `len` 0 and `error` a message.
typedef void (*laufey_webview_capture_fn)(void* user_data, int32_t status,
                                          const uint8_t* data, size_t len,
                                          const char* error);

// --- Clearing a partition's browsing data (API >= 65) ----------------------
//
// Kinds for webview_clear_data (bitmask). See docs/webviews.md ("Clearing
// browsing data") for what each is on each engine.
#define LAUFEY_WEBVIEW_CLEAR_COOKIES (1u << 0)
// The HTTP cache (disk and memory) and the engine's other caches of fetched
// resources.
#define LAUFEY_WEBVIEW_CLEAR_CACHE (1u << 1)
// localStorage, sessionStorage, IndexedDB, Web SQL, the file system / OPFS
// and the engine's other site storage.
#define LAUFEY_WEBVIEW_CLEAR_STORAGE (1u << 2)
// Service worker registrations and Cache Storage (the Cache API).
#define LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS (1u << 3)
// The browsing history the engine keeps (visited links, history lists).
// A live view's back / forward list is never cleared.
#define LAUFEY_WEBVIEW_CLEAR_HISTORY (1u << 4)
// Saved passwords and form autofill, where the engine stores them.
#define LAUFEY_WEBVIEW_CLEAR_PASSWORDS (1u << 5)
#define LAUFEY_WEBVIEW_CLEAR_ALL (0x3fu)

// webview_clear_data's answer. Fires EXACTLY ONCE, on any thread. `status`:
//   LAUFEY_WEBVIEW_OK           every requested kind was cleared
//   LAUFEY_WEBVIEW_UNSUPPORTED  the kinds in `unsupported_kinds` (never 0
//                               then) could not be cleared here and were left
//                               as they are; the other requested kinds were
//                               cleared
//   LAUFEY_WEBVIEW_FAILED       the engine failed (some kinds may have been
//                               cleared)
// `reason` (NULL for OK) says why, UTF-8, valid only during the call.
typedef void (*laufey_webview_clear_data_fn)(void* user_data, int32_t status,
                                             uint32_t unsupported_kinds,
                                             const char* reason);

// --- Content blocking (API >= 66) -----------------------------------------
//
// Rule lists in Safari's content-blocker JSON format
// (https://developer.apple.com/documentation/safariservices/creating-a-content-blocker),
// installed under an identifier and applied to web views or partitions. See
// docs/webviews.md ("Content blocking") for the format laufey accepts and
// what each engine enforces.

// Rule actions ("action": {"type": ...}), as webview_content_rule_actions
// reports them and webview_content_rules_add's `unenforced_actions` names
// them (bitmask).
// "block", "block-cookies", "css-display-none", "ignore-previous-rules",
// "make-https".
#define LAUFEY_CONTENT_RULE_BLOCK (1u << 0)
#define LAUFEY_CONTENT_RULE_BLOCK_COOKIES (1u << 1)
#define LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE (1u << 2)
#define LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES (1u << 3)
#define LAUFEY_CONTENT_RULE_MAKE_HTTPS (1u << 4)
#define LAUFEY_CONTENT_RULE_ALL (0x1fu)

// Limits. A list holds at most LAUFEY_CONTENT_RULES_MAX_RULES rules in at
// most LAUFEY_CONTENT_RULES_MAX_JSON_BYTES of JSON; at most
// LAUFEY_CONTENT_RULES_MAX_LISTS lists are installed at once, and a web view
// or partition applies at most LAUFEY_CONTENT_RULES_MAX_APPLIED of them; a
// web view allows at most LAUFEY_CONTENT_RULES_MAX_ALLOWED_SITES sites.
#define LAUFEY_CONTENT_RULES_MAX_RULES 150000
#define LAUFEY_CONTENT_RULES_MAX_JSON_BYTES (32u * 1024u * 1024u)
#define LAUFEY_CONTENT_RULES_MAX_LISTS 64
#define LAUFEY_CONTENT_RULES_MAX_APPLIED 16
#define LAUFEY_CONTENT_RULES_MAX_ALLOWED_SITES 1024

// webview_content_rules_add's and _remove's answer. Fires EXACTLY ONCE, on
// any thread. `status`:
//   LAUFEY_WEBVIEW_OK       the list is installed (add: and applied where it
//                           is assigned) / removed
//   LAUFEY_WEBVIEW_INVALID  add: the JSON is not a rule list laufey accepts;
//                           `rule_index` is the 0-based index of the rule at
//                           fault, or -1 when the fault is not one rule's
//                           (not JSON, not an array, too many rules) or the
//                           engine's compiler gave no index
//   LAUFEY_WEBVIEW_LIMIT    add: LAUFEY_CONTENT_RULES_MAX_LISTS lists are
//                           installed already (replacing one is no new list)
//   LAUFEY_WEBVIEW_FAILED   the engine failed (add: the previous list under
//                           the identifier, if any, stays)
// `unenforced_actions` (add, OK only; else 0): the LAUFEY_CONTENT_RULE_*
// actions the list uses that this engine does not enforce. Those rules are
// kept but have no effect here, never a silent success. `error` (NULL for
// OK) says what, UTF-8, valid only during the call.
typedef void (*laufey_webview_content_rules_fn)(void* user_data, int32_t status,
                                                int64_t rule_index,
                                                uint32_t unenforced_actions,
                                                const char* error);

// --- Autofill hook (API >= 67) ----------------------------------------------
//
// The app as its pages' password manager: set_autofill_handler receives what
// a page's login forms do (found, focused, the key icon or a chooser entry
// clicked, submitted), as JSON events built by the backend with the frame's
// origin from the engine, and autofill_respond answers an event with an
// offer (a key icon and an account chooser drawn by laufey) or a fill. Field
// values cross to the app only in "submit" events, and from the app only in
// a "fill" answering a click the user made. See docs/webviews.md ("Autofill
// hook") for the events, the answers and the trust rules.
//
// autofill_capabilities bits (0: the hook never fires here).
// The hook's script and its message handler run in a script world of
// laufey's own (WKContentWorld, a WebKitGTK script world): page script can
// neither post events nor see the fields' ids, offers or fills.
#define LAUFEY_AUTOFILL_CAP_ISOLATED_WORLD (1u << 0)
// The hook's script shares the page's world (reserved: an engine without
// isolated worlds; none reports it yet).
#define LAUFEY_AUTOFILL_CAP_MAIN_WORLD (1u << 1)
// Forms in iframes whose every ancestor is same-origin with them are
// reported (and filled), as well as the top frame's.
#define LAUFEY_AUTOFILL_CAP_SAME_ORIGIN_FRAMES (1u << 2)
// Forms in cross-origin iframes are reported too, with the origin the engine
// gives that frame and "sameOriginWithAncestors": false.
#define LAUFEY_AUTOFILL_CAP_CROSS_ORIGIN_FRAMES (1u << 3)

// An autofill event: `event_json` a NUL-terminated UTF-8 JSON object valid
// only for the call (copy it). Called on the backend's UI thread; it must
// return promptly (answer later, from any thread, or from inside the call).
typedef void (*laufey_autofill_fn)(void* user_data, const char* event_json);

struct laufey_backend_api {
  uint32_t version;
  void* backend_data;

  // Window lifecycle
  uint32_t (*create_window)(void* backend_data);
  void (*close_window)(void* backend_data, uint32_t window_id);

  // Create a window with creation-time style flags (see LAUFEY_WINDOW_FLAG_*).
  // Flags that can only be decided when the OS window is constructed
  // (frameless chrome, non-activating panel level) are honored here;
  // post-creation properties (size, position, resizable, always-on-top) are
  // still set via their respective setters. Backends added before API
  // version 25 leave this NULL, in which case callers fall back to
  // create_window and the flags are ignored.
  uint32_t (*create_window_ex)(void* backend_data, uint32_t flags);

  void (*navigate)(void* backend_data, uint32_t window_id, const char* url);
  void (*set_title)(void* backend_data, uint32_t window_id, const char* title);
  // Run `script` in the window's page. Callable as soon as the window exists:
  // a backend whose web engine is still starting (WebView2) runs the script
  // once it is ready, or answers the "web view not ready ..." error (as
  // print_to_pdf does) if it never becomes ready.
  void (*execute_js)(void* backend_data, uint32_t window_id, const char* script,
                     laufey_js_result_fn callback, void* callback_data);
  // End the event loop: the backend's run loop returns and the process shuts
  // down the way it does when the last window closes. Windows that are still
  // open close without a close-requested event (quit is app-level; see
  // laufey_close_requested_fn). Any thread. Ends the loop even when
  // set_quit_on_last_window_closed(false) keeps it alive with no window.
  void (*quit)(void* backend_data);
  void (*set_window_size)(void* backend_data, uint32_t window_id, int width,
                          int height);
  void (*get_window_size)(void* backend_data, uint32_t window_id, int* width,
                          int* height);
  void (*set_window_position)(void* backend_data, uint32_t window_id, int x,
                              int y);
  void (*get_window_position)(void* backend_data, uint32_t window_id, int* x,
                              int* y);
  void (*set_resizable)(void* backend_data, uint32_t window_id, bool resizable);
  bool (*is_resizable)(void* backend_data, uint32_t window_id);
  void (*set_always_on_top)(void* backend_data, uint32_t window_id,
                            bool always_on_top);
  bool (*is_always_on_top)(void* backend_data, uint32_t window_id);
  bool (*is_visible)(void* backend_data, uint32_t window_id);
  void (*show)(void* backend_data, uint32_t window_id);
  void (*hide)(void* backend_data, uint32_t window_id);
  void (*focus)(void* backend_data, uint32_t window_id);
  void (*post_ui_task)(void* backend_data, void (*task)(void* data),
                       void* data);

  bool (*value_is_null)(laufey_value_t* val);
  bool (*value_is_bool)(laufey_value_t* val);
  bool (*value_is_int)(laufey_value_t* val);
  bool (*value_is_double)(laufey_value_t* val);
  bool (*value_is_string)(laufey_value_t* val);
  bool (*value_is_list)(laufey_value_t* val);
  bool (*value_is_dict)(laufey_value_t* val);
  bool (*value_is_binary)(laufey_value_t* val);
  bool (*value_is_callback)(laufey_value_t* val);

  bool (*value_get_bool)(laufey_value_t* val);
  int (*value_get_int)(laufey_value_t* val);
  double (*value_get_double)(laufey_value_t* val);

  char* (*value_get_string)(laufey_value_t* val, size_t* len_out);
  void (*value_free_string)(char* str);

  size_t (*value_list_size)(laufey_value_t* val);
  // A new value — a copy of the item at `index` — that the caller owns and
  // frees with value_free; NULL when there is none.
  laufey_value_t* (*value_list_get)(laufey_value_t* val, size_t index);

  // A new value — a copy of the entry under `key` — that the caller owns and
  // frees with value_free; NULL when there is none.
  laufey_value_t* (*value_dict_get)(laufey_value_t* dict, const char* key);
  bool (*value_dict_has)(laufey_value_t* dict, const char* key);
  size_t (*value_dict_size)(laufey_value_t* dict);

  char** (*value_dict_keys)(laufey_value_t* dict, size_t* count_out);
  void (*value_free_keys)(char** keys, size_t count);

  const void* (*value_get_binary)(laufey_value_t* val, size_t* len_out);

  uint64_t (*value_get_callback_id)(laufey_value_t* val);

  laufey_value_t* (*value_null)(void* backend_data);
  laufey_value_t* (*value_bool)(void* backend_data, bool val);
  laufey_value_t* (*value_int)(void* backend_data, int val);
  laufey_value_t* (*value_double)(void* backend_data, double val);
  laufey_value_t* (*value_string)(void* backend_data, const char* val);
  laufey_value_t* (*value_list)(void* backend_data);
  laufey_value_t* (*value_dict)(void* backend_data);
  laufey_value_t* (*value_binary)(void* backend_data, const void* data,
                                  size_t len);

  bool (*value_list_append)(laufey_value_t* list, laufey_value_t* val);
  bool (*value_list_set)(laufey_value_t* list, size_t index,
                         laufey_value_t* val);

  bool (*value_dict_set)(laufey_value_t* dict, const char* key,
                         laufey_value_t* val);

  void (*value_free)(laufey_value_t* val);

  void (*set_js_call_handler)(void* backend_data, laufey_js_call_fn handler,
                              void* user_data);
  void (*js_call_respond)(void* backend_data, uint64_t call_id,
                          laufey_value_t* result, laufey_value_t* error);
  void (*invoke_js_callback)(void* backend_data, uint64_t callback_id,
                             laufey_value_t* args);
  void (*release_js_callback)(void* backend_data, uint64_t callback_id);

  // Raw window/display handles for GPU surface creation.
  // Returns platform-specific handle:
  //   AppKit: NSView*, Win32: HWND, X11: Window (cast to void*), Wayland:
  //   wl_surface*
  void* (*get_window_handle)(void* backend_data, uint32_t window_id);
  // Returns platform-specific display handle:
  //   AppKit: NULL, Win32: NULL (or HINSTANCE), X11: Display*, Wayland:
  //   wl_display*
  void* (*get_display_handle)(void* backend_data, uint32_t window_id);
  // Returns LAUFEY_WINDOW_HANDLE_* constant identifying the platform
  int (*get_window_handle_type)(void* backend_data, uint32_t window_id);

  // Register a handler for keyboard input events (global, receives window_id in
  // callback).
  void (*set_keyboard_event_handler)(void* backend_data,
                                     laufey_keyboard_event_fn handler,
                                     void* user_data);

  // Register a handler for mouse click events.
  void (*set_mouse_click_handler)(void* backend_data,
                                  laufey_mouse_click_fn handler,
                                  void* user_data);

  // Register a handler for mouse move events.
  void (*set_mouse_move_handler)(void* backend_data,
                                 laufey_mouse_move_fn handler, void* user_data);

  // Register a handler for wheel (scroll) events.
  void (*set_wheel_handler)(void* backend_data, laufey_wheel_fn handler,
                            void* user_data);

  // Register a handler for cursor enter/leave events.
  void (*set_cursor_enter_leave_handler)(void* backend_data,
                                         laufey_cursor_enter_leave_fn handler,
                                         void* user_data);

  // Register a handler for window focus/blur events.
  void (*set_focused_handler)(void* backend_data, laufey_focused_fn handler,
                              void* user_data);

  // Register a handler for window resize events.
  void (*set_resize_handler)(void* backend_data, laufey_resize_fn handler,
                             void* user_data);

  // Register a handler for window move events.
  void (*set_move_handler)(void* backend_data, laufey_move_fn handler,
                           void* user_data);

  // Register a handler for window close requested events. See
  // laufey_close_requested_fn's doc comment for the defer-until-close_window
  // contract (API >= 31).
  void (*set_close_requested_handler)(void* backend_data,
                                      laufey_close_requested_fn handler,
                                      void* user_data);

  // Register a handler for page load-finished events (API >= 27). May be NULL
  // on older backends, in which case windows created hidden must be revealed by
  // the embedder through some other signal.
  void (*set_page_load_handler)(void* backend_data, laufey_page_load_fn handler,
                                void* user_data);

  void (*poll_js_calls)(void* backend_data);

  void (*set_js_call_notify)(void* backend_data,
                             void (*notify_fn)(void* notify_data),
                             void* notify_data);

  // Application menu. menu_template is a laufey_value_t list of menu items.
  // Each item is a dict with: label, submenu (list), role, type, id,
  // accelerator, checked (bool), icon (binary, PNG bytes), tooltip. When a
  // custom item (with "id") is clicked, on_click is called with the id. On
  // macOS the menu is applied to the global menu bar and swapped on window
  // focus. On Windows/Linux the menu is attached to the specific window.
  void (*set_application_menu)(void* backend_data, uint32_t window_id,
                               laufey_value_t* menu_template,
                               laufey_menu_click_fn on_click,
                               void* on_click_data);

  // Show a context menu at the given position (in window coordinates).
  // menu_template uses the same format as set_application_menu (list of menu
  // item dicts). on_click is called with the id of the clicked item.
  void (*show_context_menu)(void* backend_data, uint32_t window_id, int x,
                            int y, laufey_value_t* menu_template,
                            laufey_menu_click_fn on_click, void* on_click_data);

  // Open the DevTools inspector for the given window. A no-op when DevTools
  // are disabled (is_devtools_enabled, API >= 40).
  void (*open_devtools)(void* backend_data, uint32_t window_id);

  // Set the global JS namespace name for bindings (default: "Laufey").
  // Must be called before creating any windows.
  void (*set_js_namespace)(void* backend_data, const char* name);

  // Show a native dialog (alert, confirm, or prompt) and BLOCK until the
  // user dismisses it. Must be called on the main / UI thread (the same
  // thread the LAUFEY event loop runs on); backends use the platform's modal
  // run loop (`runModal` / `MessageBoxW` / `gtk_dialog_run`) which itself
  // pumps OS events while the dialog is up, so other LAUFEY windows continue
  // to render and respond.
  //
  // Returns 1 if the user clicked OK/Yes, 0 otherwise, and (API >= 45) -1
  // when the backend has no way to show the dialog here (Winit on Linux
  // without kdialog, zenity or a GTK display): nothing was shown, which is
  // not the user cancelling.
  // For LAUFEY_DIALOG_PROMPT, on a confirmed result `*out_input_value` is set
  // to a heap-allocated UTF-8 string the caller must free by calling
  // `string_free` (below). For alert/confirm, or on cancel, set to NULL.
  // Pass NULL for `out_input_value` if you don't need the input value.
  int (*show_dialog)(
      void* backend_data, uint32_t window_id,
      int dialog_type,  // LAUFEY_DIALOG_*
      const char* title, const char* message,
      const char* default_value,  // For prompt: default input text. NULL for
                                  // alert/confirm.
      char** out_input_value);

  // Free a string returned by `show_dialog` (the prompt input value).
  // Routed through the backend so the matching allocator is used (avoids
  // cross-runtime free hazards on Windows MSVC). Safe to call with NULL.
  void (*string_free)(void* backend_data, char* s);

  // --- Dock / taskbar ---
  //
  // Semantics are app-scoped on macOS (all operate on the process's Dock
  // tile) and focused-window-scoped on Windows/Linux (taskbar button for the
  // currently-focused LAUFEY window). Backends that don't support an operation
  // on a given platform leave the function pointer NULL.

  // Set or clear a short text badge on the app's dock / taskbar icon.
  // Pass NULL or "" to clear. macOS: NSDockTile badgeLabel. Windows: the
  // taskbar button's overlay icon ("99+" past 99, a dot for text longer than
  // two characters), else "(text) " before the window titles (small taskbar
  // buttons, no taskbar). Linux: the count on the app's launcher where a
  // dock reads com.canonical.Unity.LauncherEntry (a badge of digits; the CEF
  // and WebKitGTK backends), else "(text) " before the window titles
  // (docs/dock-taskbar.md).
  void (*set_dock_badge)(void* backend_data, const char* badge_or_null);

  // Request the user's attention by bouncing the dock icon (macOS) or
  // flashing the focused window's taskbar button (Windows) or setting the
  // urgency hint (Linux). `type` is LAUFEY_DOCK_BOUNCE_*.
  void (*bounce_dock)(void* backend_data, int type);

  // Set a custom menu for the app's dock icon: the macOS Dock menu, or on
  // Windows the "Tasks" of the taskbar button's jump list
  // (LAUFEY_MENU_CAP_JUMP_LIST). menu_template uses the same format as
  // set_application_menu (the caller's only for this call); NULL removes the
  // menu. on_click is called with the id of the clicked item. window_id in
  // the callback will be 0 since the menu is app-scoped. Linux: leave NULL.
  void (*set_dock_menu)(void* backend_data, laufey_value_t* menu_template,
                        laufey_menu_click_fn on_click, void* on_click_data);

  // Show or hide the app from the dock / task switcher (macOS activation
  // policy). Windows/Linux: leave NULL (no app-level equivalent).
  void (*set_dock_visible)(void* backend_data, bool visible);

  // Register a callback invoked when the user clicks the dock icon for an
  // app that has no visible windows (macOS). The backend always swallows
  // the default "show hidden window" behavior — the user callback is
  // informational. Windows/Linux: leave NULL.
  void (*set_dock_reopen_handler)(void* backend_data, laufey_dock_reopen_fn fn,
                                  void* user_data);

  // --- Tray / status-bar icon ---
  //
  // A tray icon is an explicitly-created, persistent icon in the OS status
  // area (macOS menu bar extras, Windows system tray, Linux AppIndicator).
  // Each call to create_tray_icon returns a new id; destroy removes it.
  // Backends that don't support tray icons leave these NULL.

  // Create a new empty tray icon. Returns a tray_id > 0, or 0 on failure.
  uint32_t (*create_tray_icon)(void* backend_data);

  // Destroy a tray icon created via create_tray_icon.
  void (*destroy_tray_icon)(void* backend_data, uint32_t tray_id);

  // Set the icon image (PNG-encoded bytes). Required before the icon is
  // visible on most platforms.
  void (*set_tray_icon)(void* backend_data, uint32_t tray_id,
                        const void* png_bytes, size_t len);

  // Set or clear the tooltip shown on hover. Pass NULL or "" to clear.
  void (*set_tray_tooltip)(void* backend_data, uint32_t tray_id,
                           const char* tooltip_or_null);

  // Set the context (right-click) menu. menu_template uses the same format
  // as set_application_menu. on_click is called with the id of the clicked
  // item; the window_id argument of the callback is 0 (tray menus are
  // app-scoped, not window-scoped). Pass NULL menu_template to clear.
  void (*set_tray_menu)(void* backend_data, uint32_t tray_id,
                        laufey_value_t* menu_template,
                        laufey_menu_click_fn on_click, void* on_click_data);

  // Register a handler for left-click on the tray icon.
  void (*set_tray_click_handler)(void* backend_data, uint32_t tray_id,
                                 laufey_tray_click_fn handler, void* user_data);

  // Register a handler for left-double-click. Fires after a quick second
  // click; the single-click handler (if any) still fires for the first
  // click. No-op on Linux (AppIndicator has no click events).
  void (*set_tray_double_click_handler)(void* backend_data, uint32_t tray_id,
                                        laufey_tray_click_fn handler,
                                        void* user_data);

  // Set the icon used when the OS is in dark mode. When set, the backend
  // swaps between the primary (light) icon from set_tray_icon and this
  // one based on the current system appearance. Pass NULL/zero len to
  // clear the dark variant (then the primary icon is used in both modes).
  void (*set_tray_icon_dark)(void* backend_data, uint32_t tray_id,
                             const void* png_bytes, size_t len);

  // Get the tray icon's bounding rectangle in screen coordinates, using the
  // same top-left-origin, density-independent-pixel space as
  // get_window_position / set_window_position so a window can be anchored to
  // the icon. Writes x/y/width/height (any may be NULL) and returns true on
  // success. Returns false if the id is unknown, the icon has no on-screen
  // position yet, or the backend/platform can't report it (NULL fn pointer
  // included). Used to position tray popover panels under the icon.
  bool (*get_tray_icon_bounds)(void* backend_data, uint32_t tray_id, int* x,
                               int* y, int* width, int* height);

  // --- Notifications (system / desktop) ---
  //
  // App-scoped. `options` is a laufey_value_t dict mirroring (a subset of)
  // the Web Notification API constructor options:
  //   "title"               string  (required)
  //   "body"                string
  //   "icon"                binary  (PNG bytes)
  //   "tag"                 string  — replaces an existing notification
  //                                   with the same tag rather than
  //                                   creating a new one
  //   "silent"              bool    — suppress system notification sound
  //   "require_interaction" bool    — keep visible until user dismisses
  //   "actions"             list of dicts, each {"id": string,
  //                                   "title": string} — action buttons.
  //                                   Ignored on platforms that don't
  //                                   support them
  //                                   (LAUFEY_NOTIFICATION_CAP_ACTIONS).
  //   "schedule_at"         number  — (API >= 41) Unix time in milliseconds
  //                                   to deliver at; a time in the past (or
  //                                   none) shows it now. Requires a "tag",
  //                                   which identifies it to
  //                                   cancel_notification and
  //                                   list_scheduled_notifications.
  //   "data"                string  — (API >= 41) opaque, at most
  //                                   LAUFEY_NOTIFICATION_MAX_DATA_BYTES;
  //                                   handed back in notification responses.
  //
  // A "tag" (at most LAUFEY_NOTIFICATION_MAX_TAG_BYTES) also identifies the
  // notification to the response handler and across launches.
  //
  // Ownership: the backend takes ownership of `options` (calls value_free
  // on it), matching the convention used by set_application_menu /
  // show_context_menu / set_tray_menu.
  //
  // Returns a notification_id > 0 used by close_notification and as the
  // first arg to the event callback. Returns 0 on failure (including when
  // notifications aren't supported on the current platform / backend).
  //
  // Pass NULL for `on_event` for fire-and-forget. Backends that don't
  // support tracking events for a given OS API may invoke only some of
  // the LAUFEY_NOTIFICATION_* reasons.
  uint32_t (*show_notification)(void* backend_data, laufey_value_t* options,
                                laufey_notification_event_fn on_event,
                                void* user_data);

  // Close a notification previously shown via show_notification. No-op
  // if the id is unknown or the notification has already been dismissed.
  void (*close_notification)(void* backend_data, uint32_t notification_id);

  // --- Permissions / runtime authorization ---
  //
  // Ask the OS for the current authorization status of a capability
  // (`kind` is LAUFEY_PERMISSION_*). Does NOT prompt the user. The callback
  // is invoked on the UI thread with one of LAUFEY_PERMISSION_STATUS_*.
  // If this function pointer is NULL the runtime treats every kind as
  // UNSUPPORTED.
  void (*query_permission)(void* backend_data, int kind,
                           laufey_permission_callback_fn cb, void* user_data);

  // Request authorization for a capability. If the current status is
  // PROMPT the OS will display a system prompt; otherwise the cached
  // decision is returned without re-prompting (the OS will not show a
  // second prompt for a kind the user has already decided -- this is an
  // OS-level constraint, not a laufey one). The callback fires on the UI
  // thread. NULL function pointer is equivalent to a stub that reports
  // UNSUPPORTED.
  void (*request_permission)(void* backend_data, int kind,
                             laufey_permission_callback_fn cb, void* user_data);

  // --- Clipboard (system, API >= 27) -----------------------------------------
  //
  // App-scoped access to the system clipboard's plain-text content, mirroring
  // the Web `navigator.clipboard.readText()` / `writeText()` surface. Backends
  // added before API version 27 leave these two pointers NULL; callers must
  // null-check.

  // Read the clipboard's text content. Returns a heap-allocated UTF-8 string
  // the caller must free via `string_free`, or NULL if the clipboard is empty
  // or holds no text representation. Any thread from API 39 (see the
  // clipboard section at the end of this table); before that, the UI thread.
  char* (*read_clipboard_text)(void* backend_data);

  // Replace the clipboard's content with `text` (UTF-8). Pass NULL or "" to
  // clear the clipboard. Any thread from API 39; before that, the UI thread.
  void (*write_clipboard_text)(void* backend_data, const char* text);

  // --- Custom URL scheme handler (API >= 26) ---------------------------------
  //
  // Register `handler` to service every request for `scheme` (the scheme name
  // only, e.g. "app", without "://"; RFC 3986 grammar — a letter followed by
  // letters, digits, "+", "-" or "."; case-insensitive, stored lowercase; an
  // invalid name is logged and ignored). Call it once per scheme: the built-in
  // "app" plus any of the embedder's own. One handler serves all registered
  // schemes — a later call replaces the handler for every scheme and adds the
  // new scheme — so dispatch on the request URL. A NULL handler unregisters.
  // `on_cancel` may be NULL.
  //
  // ORDERING CONTRACT: register every scheme BEFORE creating the first window.
  // The engines read their scheme tables when a web view is created (WKWebView
  // configuration, WebKitGTK web context, WebView2 environment — WebView2 in
  // particular fixes the set for the process at its first environment), so a
  // scheme registered after a window exists is not served by that window on
  // WKWebView and not at all on WebView2 (WebKitGTK, whose web context is
  // shared, does apply it to existing windows); the WebView backends log a
  // warning. CEF is different: Chromium learns custom schemes at process
  // start, before the runtime is loaded, so the embedder must declare them
  // when launching the CEF host — `--laufey-custom-schemes=myapp,other` or
  // `LAUFEY_CUSTOM_SCHEMES=myapp,other` (comma-separated; "app" is implicit).
  // A declared scheme is served in every window whenever it is registered; a
  // scheme that is registered but was not declared is still served, but as a
  // non-standard scheme (opaque origin, insecure context), with a warning.
  //
  // Backends added before API version 26 leave these four pointers NULL;
  // callers must null-check and fall back to a socket transport.
  void (*register_scheme_handler)(void* backend_data, const char* scheme,
                                  laufey_scheme_request_fn handler,
                                  laufey_scheme_cancel_fn on_cancel,
                                  void* user_data);

  // Pull up to `cap` bytes of the request body into `buf`. Returns the number
  // of bytes read (>0), 0 at end of body, or -1 on error. May block until body
  // data is available, so the embedder should call it off the critical path of
  // its async runtime (a request with no body returns 0 immediately).
  intptr_t (*scheme_request_read_body)(void* backend_data,
                                       laufey_scheme_exchange_t* exchange,
                                       uint8_t* buf, size_t cap);

  // Send the response status code and headers. Must be called exactly once,
  // before the first scheme_response_write. `headers` uses the flat encoding
  // documented above; pass NULL/0 for none.
  void (*scheme_response_begin)(void* backend_data,
                                laufey_scheme_exchange_t* exchange, int status,
                                const char* headers, size_t headers_len);

  // Append `len` bytes to the response body. May be called repeatedly after
  // scheme_response_begin. Never blocks. Returns `len` (all accepted), or -1
  // if the consumer has gone away (the embedder should then stop and call
  // scheme_response_finish). From API 44 it may also return 0: NOTHING was
  // accepted, because the page is behind and the backend already holds its
  // high-water mark (4 MiB) of this response; the embedder waits (a few ms,
  // or until on_cancel) and writes the same bytes again. A write is accepted
  // whole whenever less than the mark is waiting, whatever its size; never
  // in part. A response WebView2 takes in one piece is never throttled.
  intptr_t (*scheme_response_write)(void* backend_data,
                                    laufey_scheme_exchange_t* exchange,
                                    const uint8_t* buf, size_t len);

  // Complete the response and release `exchange`. After this returns the handle
  // is invalid. Call exactly once per exchange (including after a cancel).
  // Finishing an exchange that never called scheme_response_begin gives the
  // page no response: its request fails (a network error), on every backend.
  void (*scheme_response_finish)(void* backend_data,
                                 laufey_scheme_exchange_t* exchange);

  // --- Window opacity (API >= 28) --------------------------------------------
  //
  // Set the window's overall opacity as a uniform factor in [0.0, 1.0], where
  // 1.0 is fully opaque (the default) and 0.0 is fully transparent. Unlike
  // LAUFEY_WINDOW_FLAG_TRANSPARENT (which honors the page's per-pixel alpha),
  // this fades the *entire* window — web content and native chrome alike — by
  // the same amount, like CSS `opacity` on the whole window. Values are clamped
  // to [0.0, 1.0]. macOS: NSWindow.alphaValue. Windows: a layered window with
  // SetLayeredWindowAttributes(LWA_ALPHA). Linux: gtk_widget_set_opacity. The
  // Winit backend has no window-opacity API and leaves this NULL. Backends
  // added before API version 28 also leave it NULL; callers must null-check.
  void (*set_window_opacity)(void* backend_data, uint32_t window_id,
                             double opacity);

  // Return the window's current opacity in [0.0, 1.0]. Returns 1.0 if the id is
  // unknown or the backend can't report it. NULL on backends older than API
  // version 28.
  double (*get_window_opacity)(void* backend_data, uint32_t window_id);

  // --- Test hooks (API >= 30) ---
  //
  // Test-only. Synthesizes a click on the menu/tray item with id `item_id` by
  // invoking the same click-dispatch path a real click uses (looking up the
  // registered on_click handler by id and calling it). Returns true if an item
  // with that id was registered and its handler ran. Lets automated e2e tests
  // exercise menu/tray click round-trips without OS-level input injection or
  // main-thread UI access. NULL on backends that don't implement it.
  bool (*test_click_menu_item)(void* backend_data, const char* item_id);

  // Test-only. Synthesizes a close-requested event on window_id through the
  // same dispatch code a real OS close click runs. Returns true if a
  // registered close_requested_handler deferred the close (the window is
  // still open), false if the close proceeded (no handler was registered).
  // "Proceeded" means initiated, not necessarily completed: some backends
  // (winit, CEF) queue the actual close, so callers should poll window
  // state rather than assert immediately after a false return. Two
  // deliberate differences from a real close click: the handler runs
  // synchronously on the CALLING thread, not the backend UI thread, and
  // window_id is not validated -- an unknown id still reaches a registered
  // handler (and returns false with no effect otherwise). NULL on backends
  // that don't implement it (API < 31); callers should treat a NULL hook as
  // unavailable, like test_click_menu_item.
  bool (*test_trigger_close_requested)(void* backend_data, uint32_t window_id);

  // --- Print to PDF (API >= 32) ----------------------------------------------
  //
  // Render window `window_id`'s current page to a PDF document. The result is
  // delivered as bytes through `callback`: on success `data`/`len` hold the
  // PDF and the callback's `error` is NULL. Backends never touch the
  // filesystem — writing the bytes to a caller-requested path is handled
  // entirely by the capi layer above this API. Rendering is asynchronous: the
  // callback fires on the UI thread once it completes, and the backend MUST
  // invoke it exactly once on every path, including internal scheduling
  // failures. Backends that cannot produce a PDF invoke the callback with an
  // "unsupported" error rather than crashing. A window whose web engine is
  // still starting (WebView2 creates its controller asynchronously) is
  // rendered once the engine is ready; if it never becomes ready (WebView2:
  // within 45 s of the window's creation) the error is "web view not ready
  // ..." — "window not found" means only that no such window exists.
  // WebKitGTK refuses a window that has never been asked to load anything
  // ("nothing has been loaded in the window yet"; WebKitGTK itself crashes
  // printing one); once a load has been asked for, every engine renders, a
  // blank page until it commits. NULL on backends older than API version 32;
  // callers must null-check.
  void (*print_to_pdf)(void* backend_data, uint32_t window_id,
                       laufey_pdf_result_fn callback, void* callback_data);

  // --- Click passthrough (API >= 33) -----------------------------------------
  //
  // When enabled the window ignores ALL mouse input — clicks, moves, wheel —
  // and every event falls through to whatever window is beneath it, like
  // Electron's setIgnoreMouseEvents(true). Keyboard input is unaffected.
  // Intended for frameless/transparent overlay windows (HUDs, notification
  // toasts, screen annotations). A live setter that can be toggled at any
  // time. macOS: NSWindow.ignoresMouseEvents. Windows: WS_EX_TRANSPARENT |
  // WS_EX_LAYERED on the top-level window. Linux: an empty input shape region
  // (best-effort under a reparenting X11 window manager — pair it with a
  // frameless window). NULL on backends older than API version 33; callers
  // must null-check.
  void (*set_click_passthrough)(void* backend_data, uint32_t window_id,
                                bool enabled);

  // Return whether click passthrough is currently enabled for the window.
  // Returns false if the id is unknown or the backend can't report it. NULL
  // on backends older than API version 33.
  bool (*is_click_passthrough)(void* backend_data, uint32_t window_id);

  // --- Click passthrough forwarding (API >= 34) ------------------------------
  //
  // While a window has click passthrough enabled, forwarding keeps the
  // embedder's mouse handlers (set_mouse_click_handler /
  // set_mouse_move_handler / set_wheel_handler) fed for that window even
  // though the OS delivers the events to whatever is beneath it — like
  // Electron's setIgnoreMouseEvents(true, { forward: true }). Observation
  // only: the events cannot be consumed (the window below still receives
  // them), and by the time a handler runs the OS has already routed the
  // event. Delivery comes from a global OS observer that hit-tests the
  // window's frame, so events are reported only while passthrough is active
  // and the cursor is over the (visible) window; while passthrough is
  // disabled the flag has no effect — normal per-window delivery already
  // fires the handlers. Enables the standard interactive-overlay pattern:
  // observe moves, toggle passthrough off when the cursor enters an
  // interactive region.
  //
  // Implemented on macOS (NSEvent global monitor; mouse observation needs no
  // extra permission). Backends/platforms without global observation
  // (Windows, Linux, winit — see docs/window-management.md) currently ignore
  // the flag and report false from the getter. NULL on backends older than
  // API version 34; callers must null-check.
  void (*set_click_passthrough_forward)(void* backend_data, uint32_t window_id,
                                        bool forward);

  // Return whether forwarding is currently enabled for the window. Returns
  // false if the id is unknown or the backend doesn't support forwarding.
  // NULL on backends older than API version 34.
  bool (*is_click_passthrough_forward)(void* backend_data, uint32_t window_id);

  // --- Deep links / custom URL schemes (API >= 35) ---------------------------
  //
  // Register a callback invoked when the OS routes a custom URL scheme this
  // app has registered — `acme://open/document/42` — to the app. Registering
  // the scheme itself is NOT laufey's job: the embedder declares it in the
  // bundle it ships (macOS `CFBundleURLTypes`, Linux `.desktop`
  // `x-scheme-handler/<scheme>`, Windows `HKCU\Software\Classes\<scheme>`).
  // See docs/deep-links.md.
  //
  // macOS only, for the same reason as set_dock_reopen_handler: AppKit
  // delivers the URL to the *running* app as an Apple Event
  // (`application:openURLs:`), so one process handles every link. Windows and
  // Linux have no equivalent — the OS spawns a NEW process with the URL in
  // argv, and turning that into "focus the running app" needs a
  // single-instance lock, an app identity, and a policy on whether a second
  // instance is even wrong. All three belong to the embedder that owns the
  // packaging, so those backends leave this pointer NULL and the embedder
  // reads its own argv.
  //
  // Delivery contract:
  //   - URLs that arrive before a handler is registered are buffered and
  //     flushed, in order, as soon as one is. A runtime loaded on a worker
  //     thread is never ready when a launch URL lands, so without this every
  //     cold-start deep link would be dropped. At most
  //     LAUFEY_MAX_PENDING_OPEN_URLS are held; older ones are discarded.
  //   - The callback fires on the backend UI thread, synchronously, like
  //     every other event handler.
  //   - Passing a NULL `fn` clears the handler and re-arms buffering.
  //   - macOS hands over an array of URLs; the backend fans it out into one
  //     call per URL.
  //
  // NULL on backends older than API version 35; callers must null-check.
  void (*set_open_url_handler)(void* backend_data, laufey_open_url_fn fn,
                               void* user_data);

  // Test-only. Synthesizes a deep-link delivery of `url` through the same
  // dispatch path a real OS-routed URL takes — including the buffer, so a
  // call made before any handler is registered is replayed on registration
  // just like a cold-start URL. Returns true if the URL was delivered to a
  // registered handler, false if it was buffered instead. Lets automated e2e
  // tests cover the round-trip without OS-level scheme registration or Apple
  // Events. NULL on backends that don't implement it (API < 35, or any
  // non-macOS backend); callers should treat a NULL hook as unavailable,
  // like test_click_menu_item.
  bool (*test_trigger_open_url)(void* backend_data, const char* url);

  // --- Single instance (API >= 36) -------------------------------------------
  //
  // Register a callback invoked in the running instance when the app is
  // launched again. Single-instance mode is opt-in and decided before the
  // runtime loads: "singleInstance": true in laufey-launch.json, or
  // LAUFEY_SINGLE_INSTANCE=1, together with an app id (LAUFEY_APP_ID /
  // "appId"). The second launch forwards its arguments and working directory
  // to the running instance and exits 0 without starting a web engine or the
  // runtime; the running instance brings its window to the front and calls
  // this handler. See docs/deep-links.md.
  //
  // This is how a deep link or a file reaches an app that is already running
  // on Windows and Linux (the OS starts `app "<url>"`) and on macOS when the
  // binary is exec'd directly; on macOS LaunchServices uses
  // set_open_url_handler instead. laufey does not parse the arguments: the
  // embedder decides what is a URL, a file or a flag, as it does with its own
  // argv at a cold start.
  //
  // Delivery contract (as set_open_url_handler):
  //   - The callback fires on the backend UI thread.
  //   - Launches that arrive before a handler is registered are buffered (at
  //     most LAUFEY_MAX_PENDING_SECOND_INSTANCES, oldest dropped) and
  //     delivered, in order, on the registering thread when one is.
  //   - Passing a NULL `fn` clears the handler and re-arms buffering.
  //
  // Set on the CEF and WebView backends on every desktop OS (the handler
  // simply never fires unless single-instance mode is on). NULL on the Winit
  // backend, which has no single-instance lock, and on backends older than
  // API version 36; callers must null-check.
  void (*set_second_instance_handler)(void* backend_data,
                                      laufey_second_instance_fn fn,
                                      void* user_data);

  // --- Passkeys (API >= 37) --------------------------------------------------
  //
  // WebAuthn ceremonies through the OS platform authenticator, for apps whose
  // page origin can't satisfy the RP ID (a custom scheme or loopback origin).
  // The wire format is the one of @clerk/electron-passkeys, so its JS bridge
  // can sit on top unchanged. See docs/passkeys.md.
  //
  // Backends: macOS 12+ AuthenticationServices (ASAuthorizationController,
  // platform + security-key providers), Windows 10 1903+ webauthn.dll. Linux
  // (WebKitGTK, CEF) has no platform API: capabilities 0, requests answer
  // not_supported. NULL on the Winit backend and on backends older than API
  // version 37; callers must null-check.

  // LAUFEY_PASSKEY_* flags: what a request can use right now. Any thread.
  uint32_t (*passkey_capabilities)(void* backend_data);

  // Start a ceremony. `kind` is LAUFEY_PASSKEY_CREATE or _GET; `options_json`
  // is PublicKeyCredentialCreationOptions / RequestOptions as JSON with
  // base64url (unpadded) binary fields: {rp:{id,name}, user:{id,name,
  // displayName}, challenge, pubKeyCredParams, timeout,
  // authenticatorSelection, attestation, excludeCredentials} for create,
  // {challenge, rpId, timeout, userVerification, allowCredentials} for get.
  // The options are untrusted input: the backend parses them strictly
  // (<= LAUFEY_PASSKEY_MAX_OPTIONS_BYTES, UTF-8, required fields, base64url,
  // RP ID syntax) and passes the RP ID to the OS, which enforces that the app
  // may use it (macOS: the associated domain; Windows accepts any RP ID).
  //
  // `window_id` anchors the OS sheet / dialog; 0 means the focused window.
  // One ceremony runs at a time per app: a request made while another is in
  // progress is refused ("unknown", "a passkey request is already in
  // progress").
  //
  // `callback` is invoked EXACTLY ONCE with the envelope
  //   {"ok":true,"credential":{id, rawId, type, authenticatorAttachment,
  //     response:{clientDataJSON, attestationObject, transports} (create) |
  //     response:{clientDataJSON, authenticatorData, signature, userHandle}
  //     (get)}}
  //   {"ok":false,"error":{"code":"cancelled"|"invalid_rp"|"not_supported"|
  //     "timeout"|"unknown","message":"..."}}
  // and on ANY thread: synchronously on the calling thread, before
  // passkey_request returns, when the request is refused up front (invalid
  // options, busy, unsupported platform); on the main thread on macOS; on
  // the ceremony's worker thread on Windows; on an internal timer thread for
  // a timeout. Embedders must not assume a thread and must not block in it.
  // Any thread may call passkey_request. A NULL callback makes it a no-op.
  void (*passkey_request)(void* backend_data, uint32_t window_id, uint32_t kind,
                          const char* options_json,
                          laufey_passkey_result_fn callback, void* user_data);

  // --- Device pixel ratio (API >= 38) ----------------------------------------
  //
  // Physical pixels per density-independent pixel for this window, the same
  // ratio as the Web `window.devicePixelRatio`. Live: a window that moves to
  // another monitor reports the new scale on the next call. Returns 1.0 if
  // the id is unknown. NULL on backends older than API version 38; callers
  // must null-check and treat NULL as 1.0.
  double (*get_window_scale_factor)(void* backend_data, uint32_t window_id);

  // --- Content-view origin (API >= 38) ---------------------------------------
  //
  // Top-left of the content view in the same DIP, top-left-origin screen
  // space as get_window_position. Differs from get_window_position by the
  // title-bar / frame chrome, so `inner + clientX/Y` is MouseEvent.screenX/Y.
  // Writes 0,0 if the id is unknown. NULL on backends older than API 38;
  // callers must null-check and fall back to get_window_position.
  void (*get_window_inner_position)(void* backend_data, uint32_t window_id,
                                    int* x, int* y);

  // --- Outer window size (API >= 38) -----------------------------------------
  //
  // Chrome-inclusive size in the same DIP space as get_window_size
  // (`window.outerWidth` / `outerHeight`). A frameless window matches
  // get_window_size. Writes 0,0 if the id is unknown. NULL on backends
  // older than this field; callers must null-check and fall back to
  // get_window_size.
  void (*get_window_outer_size)(void* backend_data, uint32_t window_id,
                                int* width, int* height);

  // --- Test input injection (API >= 38) --------------------------------------
  //
  // Test-only. Posts a synthetic input event through the same dispatch a
  // real OS event uses for this backend (winit: WindowEvent handlers;
  // CEF / WebView: Dispatch* after native translation). Returns true if
  // the event was accepted (known kind; winit also requires a live
  // window). NULL on backends that do not implement it; callers should
  // treat NULL like the other test hooks.
  bool (*test_inject_input)(void* backend_data, uint32_t window_id,
                            const laufey_test_input_t* event);

  // --- Window state (API >= 38) ----------------------------------------------
  //
  // Apply a LAUFEY_WINDOW_ACTION_* to the window. Any thread; the backend
  // hops to its UI thread. Asynchronous on platforms that animate the change
  // (macOS fullscreen, minimize): the getter and the state handler report it
  // once it took effect. An action the window is already in is a no-op.
  // UNMAXIMIZE on a window that is not maximized, RESTORE on one that is not
  // minimized and LEAVE_FULLSCREEN outside fullscreen do nothing.
  void (*set_window_state)(void* backend_data, uint32_t window_id, int action);

  // LAUFEY_WINDOW_STATE_* bits for the window as the OS reports it now; 0 for
  // an unknown id or a normal window.
  uint32_t (*get_window_state)(void* backend_data, uint32_t window_id);

  // Register the (process-wide) window-state handler; NULL clears it.
  void (*set_window_state_handler)(void* backend_data,
                                   laufey_window_state_fn handler,
                                   void* user_data);

  // --- Size constraints (API >= 38) ------------------------------------------
  //
  // Minimum and maximum size of the window, in the same units as
  // set_window_size (content size in DIP on every backend; see
  // docs/window-management.md). 0 on an axis means "no constraint" for that
  // axis. The OS enforces them while the user resizes, and set_window_size
  // clamps to them; if the current size is outside the new range the window
  // is resized into it. A maximum smaller than the minimum on an axis is
  // raised to the minimum.
  void (*set_window_size_constraints)(void* backend_data, uint32_t window_id,
                                      int min_width, int min_height,
                                      int max_width, int max_height);
  // Writes the constraints last set (0 = none). Any pointer may be NULL.
  void (*get_window_size_constraints)(void* backend_data, uint32_t window_id,
                                      int* min_width, int* min_height,
                                      int* max_width, int* max_height);

  // --- Screens (API >= 38) ---------------------------------------------------
  //
  // Fill up to `capacity` entries of `out` with the connected displays, the
  // primary one first, and return how many displays there are (which may be
  // more than `capacity`: call again with a bigger buffer). `out` may be NULL
  // when `capacity` is 0. Any thread.
  size_t (*get_screens)(void* backend_data, laufey_screen_t* out,
                        size_t capacity);

  // The id of the display the window is on (the one it overlaps most), or 0
  // when unknown.
  int64_t (*get_window_screen)(void* backend_data, uint32_t window_id);

  // Register the display-changed handler; NULL clears it.
  void (*set_display_changed_handler)(void* backend_data,
                                      laufey_display_changed_fn handler,
                                      void* user_data);

  // --- Capabilities (API >= 38) ----------------------------------------------
  //
  // LAUFEY_WINDOW_CAP_* bits for this backend on this OS. Any thread.
  uint32_t (*window_capabilities)(void* backend_data);

  // --- Title bar and backdrop (API >= 38) ------------------------------------
  //
  // Set the title bar style (LAUFEY_TITLEBAR_*) at runtime. Returns false
  // (and changes nothing) when the backend can't do that style, which is
  // everything but macOS today. Frameless windows have no title bar to style.
  // From API 57, HIDDEN is refused while the window's toolbar style
  // (set_window_toolbar_style) is not AUTOMATIC.
  bool (*set_window_titlebar_style)(void* backend_data, uint32_t window_id,
                                    int style);

  // Move the macOS traffic lights so the close button's top-left sits at
  // (x, y) points from the window's top-left corner (the frame's, not the
  // content's): x from its left edge, y down from its top edge. The title
  // bar area becomes y + button height + y tall, so with a 14 pt button
  // y = 12 centres the buttons on a 38 pt top bar; the buttons keep the
  // system's spacing. Applies while the content extends under the title bar
  // (LAUFEY_TITLEBAR_HIDDEN / HIDDEN_INSET or
  // LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR); with a normal title bar the
  // position is kept and the system layout stays until the title bar is
  // hidden. In fullscreen the system places them. Negative values put them back
  // where the system draws them. Kept across resizes, fullscreen, key / main
  // and title / toolbar / appearance changes. Returns false when unsupported.
  bool (*set_window_traffic_light_position)(void* backend_data,
                                            uint32_t window_id, int x, int y);

  // Put a LAUFEY_BACKDROP_* behind the web content (`material` is a
  // LAUFEY_VIBRANCY_* for LAUFEY_BACKDROP_VIBRANCY and ignored otherwise).
  // Returns false (and changes nothing) when this backend / OS can't show
  // that backdrop; see window_capabilities.
  bool (*set_window_backdrop)(void* backend_data, uint32_t window_id,
                              int backdrop, int material);

  // --- Normal bounds (API >= 38) ---------------------------------------------
  //
  // The bounds the window returns to when it leaves the maximized, minimized
  // or fullscreen state (the current bounds for a normal window): the
  // position as get_window_position and the size as get_window_size, so
  // set_window_position + set_window_size restore it. This is what an app
  // persists to reopen its window where the user left it. Returns false for
  // an unknown id. Any pointer may be NULL.
  bool (*get_window_normal_bounds)(void* backend_data, uint32_t window_id,
                                   int* x, int* y, int* width, int* height);

  // --- App lifetime (API >= 38) ----------------------------------------------
  //
  // Whether the event loop ends when the last window closes (true, the
  // default). A tray / menu-bar app passes false so it keeps running with no
  // window; it then ends through quit(). On macOS an app whose activation
  // policy is Accessory (set_dock_visible(false)) also stays alive when its
  // last window closes, whatever this is set to. quit() always ends the loop.
  void (*set_quit_on_last_window_closed)(void* backend_data, bool quit);

  // --- Drag and drop (API >= 39) ---------------------------------------------
  //
  // Register the (process-wide) file-drop handler; NULL clears it. See
  // laufey_file_drop_fn and docs/drag-and-drop.md. The page keeps receiving
  // its own DOM drag events (with File objects, never paths); this handler is
  // where the native paths are. LAUFEY_WINDOW_CAP_FILE_DROP says whether it
  // fires. Fires on the backend UI thread.
  void (*set_file_drop_handler)(void* backend_data, laufey_file_drop_fn handler,
                                void* user_data);

  // Start dragging `count` files (absolute paths, UTF-8) out of the window to
  // another app or the desktop, as a copy, with `icon_png` (PNG bytes; NULL /
  // 0 for the platform's file icon) under the pointer. The OS drives the drag
  // modally from the pointer's current position, so call it while the left
  // mouse button is held: from the page's `dragstart` (cancel the page's own
  // drag with preventDefault()) or a `mousedown` + move. Any thread; the
  // backend hops to its UI thread.
  //
  // `callback` is invoked EXACTLY ONCE with a LAUFEY_DRAG_RESULT_*: on the
  // backend UI thread (Windows: its I/O thread) when the drag ends, or
  // synchronously on the calling thread with FAILED, before start_file_drag
  // returns, when the request is refused (no paths, more than
  // LAUFEY_MAX_DROP_PATHS, a path that is not an existing absolute path, or a
  // backend without drag-out). FAILED also comes from the UI thread when the
  // drag can't start there (no left button held, another drag in progress, an
  // unknown window, on Wayland no pointer over the app's GTK window). NULL
  // callback: fire and forget.
  // LAUFEY_WINDOW_CAP_FILE_DRAG_OUT says whether the backend can do it at all.
  void (*start_file_drag)(void* backend_data, uint32_t window_id,
                          const char* const* paths, size_t count,
                          const uint8_t* icon_png, size_t icon_len,
                          laufey_drag_result_fn callback, void* user_data);

  // Test-only. Delivers a file-drag phase to the registered file-drop handler
  // through the same dispatch the OS path uses (paths are copied and capped
  // the same way). Returns true if a handler received it. NULL on backends
  // that do not implement it.
  bool (*test_trigger_file_drop)(void* backend_data, uint32_t window_id,
                                 int phase, double x, double y,
                                 const char* const* paths, size_t count);

  // --- Native file dialogs (API >= 39) ---------------------------------------
  //
  // Show an open / save / folder dialog: the OS's own (NSOpenPanel /
  // NSSavePanel, IFileOpenDialog / IFileSaveDialog, GtkFileChooserNative, the
  // last one portal-aware). Any thread: the backend shows it on its UI thread
  // and returns at once, so the runtime thread never blocks. `window_id` != 0
  // makes the dialog modal to that window (a sheet on macOS) where
  // LAUFEY_WINDOW_CAP_FILE_DIALOG_MODAL is reported; 0 shows an app-level
  // dialog. One file dialog is open at a time per app.
  //
  // Returns the dialog id (> 0) that cancel_file_dialog takes and the callback
  // carries, or 0 when the request was answered at once. `callback` fires
  // EXACTLY ONCE: on the backend UI thread (Windows: the backend's own I/O
  // thread, so the dialog's modal loop never stalls the engine's UI thread)
  // when the dialog closes, or
  // synchronously on the calling thread before this returns 0 (BUSY while
  // another dialog is open; FAILED for bad options, a NULL `options`, or a
  // backend without dialogs). A NULL `callback` returns 0 and shows nothing.
  // `options` is copied before this returns.
  uint32_t (*show_file_dialog)(void* backend_data, uint32_t window_id,
                               const laufey_file_dialog_options_t* options,
                               laufey_file_dialog_result_fn callback,
                               void* user_data);

  // Close an open file dialog as if the user cancelled it (its callback gets
  // LAUFEY_FILE_DIALOG_CANCELLED). Returns false when no dialog with that id
  // is open. Any thread.
  bool (*cancel_file_dialog)(void* backend_data, uint32_t dialog_id);

  // Test-only. Acts on the open file dialog as a user would: CANCEL closes
  // it; ACCEPT first puts `path` (absolute, UTF-8; NULL keeps the dialog's
  // own selection) into it where the platform lets a program do that, then
  // accepts, so the result comes back through the dialog's own completion
  // path. Returns false when no dialog is open or the platform can't accept
  // programmatically (e.g. a portal dialog). Any thread. NULL on backends
  // that do not implement it.
  bool (*test_file_dialog_respond)(void* backend_data, int action,
                                   const char* path);

  // --- Clipboard: HTML, images, formats, changes (API >= 39) -----------------
  //
  // From API 39 every clipboard call, read_clipboard_text and
  // write_clipboard_text included, may be made from any thread: the backend
  // runs it where the platform requires (the main / GTK thread on macOS and
  // Linux). Reads larger than LAUFEY_CLIPBOARD_MAX_READ_BYTES answer NULL.

  // LAUFEY_CLIPBOARD_CAP_* bits for this backend on this OS. Any thread.
  uint32_t (*clipboard_capabilities)(void* backend_data);

  // The clipboard's HTML (UTF-8, a fragment or a document as the source app
  // wrote it), freed with string_free, or NULL when it holds none. On Windows
  // the CF_HTML header is stripped and the fragment returned.
  char* (*read_clipboard_html)(void* backend_data);

  // Replace the clipboard with `html`, plus `text_or_null` as the plain-text
  // alternative for apps that don't take HTML (NULL: none). Returns false when
  // the write failed.
  bool (*write_clipboard_html)(void* backend_data, const char* html,
                               const char* text_or_null);

  // The clipboard's image as PNG bytes (`*len_out` set), freed with
  // buffer_free, or NULL when it holds none. Other image formats on the
  // clipboard (TIFF on macOS, a DIB on Windows, any pixbuf format on Linux)
  // are converted to PNG.
  uint8_t* (*read_clipboard_image)(void* backend_data, size_t* len_out);

  // Replace the clipboard with the PNG image `png` (also offered in the
  // platform's native image format so every app can paste it). Returns false
  // when `png` is not a decodable PNG or the write failed.
  bool (*write_clipboard_image)(void* backend_data, const uint8_t* png,
                                size_t len);

  // The kinds of content on the clipboard, as MIME types separated by '\n'
  // (NUL-terminated, freed with string_free): "text/plain", "text/html",
  // "image/png" (any image), "text/uri-list" (files), "text/rtf". An empty
  // string for an empty clipboard; NULL on failure.
  char* (*read_clipboard_formats)(void* backend_data);

  // Register the (process-wide) clipboard-change handler; NULL clears it.
  // macOS has no change notification, so the backend polls the pasteboard's
  // change count (twice a second) only while a handler is set; Windows uses
  // AddClipboardFormatListener; Linux the GTK clipboard's owner-change (X11
  // needs XFixes; on Wayland GTK only hears of changes while one of the app's
  // windows has focus). LAUFEY_CLIPBOARD_CAP_CHANGE_EVENTS says whether it
  // fires. Any thread; the handler fires on the backend UI thread (Windows:
  // the backend's I/O thread).
  void (*set_clipboard_change_handler)(void* backend_data,
                                       laufey_clipboard_change_fn handler,
                                       void* user_data);

  // Free a buffer returned by read_clipboard_image. Safe with NULL.
  void (*buffer_free)(void* backend_data, void* buffer);

  // --- Global shortcuts, launch at login, DevTools (API >= 40) ---------------
  //
  // LAUFEY_SYSTEM_CAP_* bits for this backend on this OS and session. Any
  // thread.
  uint32_t (*system_capabilities)(void* backend_data);

  // Register the (process-wide) global-shortcut handler; NULL clears it. See
  // laufey_shortcut_fn and docs/global-shortcuts.md. Any thread.
  void (*set_shortcut_handler)(void* backend_data, laufey_shortcut_fn handler,
                               void* user_data);

  // Bind `accelerator` ("CommandOrControl+Shift+K", the menu accelerator
  // syntax; see docs/global-shortcuts.md) system-wide: macOS Carbon
  // RegisterEventHotKey, Windows RegisterHotKey, X11 XGrabKey on the root
  // window, the XDG GlobalShortcuts portal on Wayland. Any thread; never
  // blocks. `callback` fires EXACTLY ONCE with a LAUFEY_SHORTCUT_* status:
  // synchronously on the calling thread for INVALID, ALREADY_REGISTERED,
  // NOT_SUPPORTED and a NULL accelerator, else from the backend once the OS
  // answered (on Wayland, after the user answered the portal's dialog). A
  // NULL callback: fire and forget.
  void (*register_shortcut)(void* backend_data, const char* accelerator,
                            laufey_shortcut_result_fn callback,
                            void* user_data);

  // Release a shortcut this app registered (any spelling of it). Returns
  // false if it wasn't registered. Its handler stops firing before this
  // returns; the OS binding is released right after. Any thread.
  bool (*unregister_shortcut)(void* backend_data, const char* accelerator);

  // Release every shortcut this app registered. Any thread.
  void (*unregister_all_shortcuts)(void* backend_data);

  // The canonical accelerators currently registered, separated by '\n'
  // (freed with string_free; "" when there are none). Any thread.
  char* (*list_shortcuts)(void* backend_data);

  // The canonical form of `accelerator` (what register_shortcut reports and
  // the handler receives; "Ctrl+Shift+K"), freed with string_free, or NULL
  // when it doesn't parse. Any thread.
  char* (*canonicalize_accelerator)(void* backend_data,
                                    const char* accelerator);

  // Test-only. Fires the shortcut handler for a REGISTERED `accelerator`
  // (any spelling) through the dispatch the OS press uses. Returns false
  // when it isn't registered or no handler is set. NULL on backends that do
  // not implement it.
  bool (*test_trigger_shortcut)(void* backend_data, const char* accelerator);

  // Whether the app starts when the user logs in: a LAUFEY_LOGIN_ITEM_*
  // state. macOS 13+: SMAppService.mainAppService; Windows: the
  // HKCU\Software\Microsoft\Windows\CurrentVersion\Run value; Linux: the
  // XDG autostart entry ~/.config/autostart/<app id>.desktop. The entry is
  // named after LAUFEY_APP_ID (or the launch file's "appId"), else the
  // executable's name. Any thread.
  int (*get_launch_at_login)(void* backend_data);

  // Turn launch at login on or off. Returns the state afterwards (ENABLED,
  // REQUIRES_APPROVAL, DISABLED), NOT_SUPPORTED, or FAILED with a message in
  // `*error_out` (if non-NULL; freed with string_free). Any thread.
  int (*set_launch_at_login)(void* backend_data, bool enabled,
                             char** error_out);

  // Close the window's DevTools (opened with open_devtools, or by the user).
  // Any thread.
  void (*close_devtools)(void* backend_data, uint32_t window_id);

  // Whether the window's DevTools are open. Any thread.
  bool (*is_devtools_open)(void* backend_data, uint32_t window_id);

  // Whether DevTools can be opened at all: false when the app launched with
  // LAUFEY_INSPECTABLE=0 (or "inspectable": false in laufey-launch.json),
  // which turns off the engine's inspector (WKWebView `inspectable`,
  // WebView2 AreDevToolsEnabled, WebKitGTK enable-developer-extras, CEF's
  // DevTools and remote debugging) so neither open_devtools nor the user
  // (a shortcut, the context menu) can open them. With a `window_id`, the
  // window's engine setting as read back from the engine; with 0, the
  // launch setting. Any thread.
  bool (*is_devtools_enabled)(void* backend_data, uint32_t window_id);

  // --- Menus: context-menu close, accelerators (API >= 41) ------------------
  //
  // An app menu item's "accelerator" (the global-shortcut syntax:
  // "CommandOrControl+Shift+K", see docs/menus.md) fires the item from the
  // keyboard while its window has the focus: NSMenu key equivalents on macOS,
  // an accelerator table on Windows (TranslateAccelerator in the message loop
  // and WebView2's AcceleratorKeyPressed), a GtkAccelGroup on the WebKitGTK
  // window, CEF Views accelerators on the CEF backend (Windows and Linux).
  // A context menu shows the accelerators without binding them.

  // LAUFEY_MENU_CAP_* bits for this backend on this OS. Any thread.
  uint32_t (*menu_capabilities)(void* backend_data);

  // show_context_menu, plus `on_closed` (may be NULL), which fires EXACTLY
  // ONCE when the menu closes: see laufey_menu_closed_fn. The backend takes
  // ownership of `menu_template` (calls value_free on it), as for
  // show_notification. Never blocks: the menu shows on the UI thread. A NULL
  // template, an unknown window or a backend that can't show the menu fires
  // `on_closed` (on the calling thread or the UI thread) without a click.
  void (*show_context_menu_ex)(void* backend_data, uint32_t window_id, int x,
                               int y, laufey_value_t* menu_template,
                               laufey_menu_click_fn on_click,
                               void* on_click_data,
                               laufey_menu_closed_fn on_closed,
                               void* on_closed_data);

  // Test-only. Closes the open context menu as Escape would (its on_closed
  // fires, with no click). Returns false when no context menu is open. Any
  // thread. NULL on backends that do not implement it.
  bool (*test_dismiss_context_menu)(void* backend_data);

  // Test-only. Presses `accelerator` (any spelling) in window `window_id`
  // through the backend's own accelerator dispatch (performKeyEquivalent:,
  // TranslateAccelerator, gtk_accel_groups_activate, the CEF window's
  // accelerator), as a key press reaching the window would. Returns true if
  // an app menu item fired. Any thread. NULL on backends that do not
  // implement it.
  bool (*test_trigger_menu_accelerator)(void* backend_data, uint32_t window_id,
                                        const char* accelerator);

  // --- Notifications: scheduling, actions, responses (API >= 41) -----------
  //
  // See docs/notifications.md for each platform's mechanism: macOS
  // UNUserNotificationCenter (calendar / time-interval triggers, categories),
  // Windows toast notifications (ScheduledToastNotification, a COM activator
  // registered per user for the app's AppUserModelID), Linux
  // org.freedesktop.Notifications over D-Bus (laufey's own scheduler).

  // LAUFEY_NOTIFICATION_CAP_* bits for this backend on this OS (and, on
  // Linux, whether a notification server is running). Any thread.
  uint32_t (*notification_capabilities)(void* backend_data);

  // Register the (process-wide) handler for notification responses no live
  // show_notification callback owns; NULL clears it. Responses that arrive
  // while none is registered are held (LAUFEY_MAX_PENDING_NOTIFICATION_
  // RESPONSES) and delivered, in order and with "launch": true, on the
  // registering thread when one is. Any thread.
  void (*set_notification_response_handler)(
      void* backend_data, laufey_notification_response_fn handler,
      void* user_data);

  // The notifications scheduled with "schedule_at" and not delivered yet.
  // `callback` fires EXACTLY ONCE, on a backend thread or synchronously on
  // the calling thread. Any thread.
  void (*list_scheduled_notifications)(void* backend_data,
                                       laufey_notification_list_fn callback,
                                       void* user_data);

  // Cancel the scheduled notification with `tag` and remove delivered ones
  // carrying it from the notification center. A live notification's
  // callback gets LAUFEY_NOTIFICATION_CLOSED. Any thread; the OS may finish
  // asynchronously, but a later list_scheduled_notifications no longer
  // includes it.
  void (*cancel_notification)(void* backend_data, const char* tag);

  // Test-only. Delivers a click on the notification `tag` (the body for a
  // NULL `action_id`, else that action button) through the dispatch the OS
  // response uses: the live notification's callback when this process shows
  // it, else the response handler (or the pending buffer). Returns true if a
  // callback or handler received it. Any thread. NULL on backends that do
  // not implement it.
  bool (*test_notification_respond)(void* backend_data, const char* tag,
                                    const char* action_id);

  // --- UI-thread tasks (API >= 42) -----------------------------------------
  //
  // post_ui_task with a delivery guarantee, for runtimes that hop onto the UI
  // thread (AppKit / Win32 / GTK objects, a native extension's code) and
  // wait for the result. `task(data, true)` runs on the UI thread, queued
  // behind the work already posted there (never inline, even when called on
  // the UI thread). If the backend's event loop has ended, or ends before the
  // task ran, `task(data, false)` is called instead: synchronously when the
  // loop has already ended, else on the thread ending it, before the backend
  // calls laufey_runtime_shutdown. So a runtime thread waiting for a task is
  // always released, and never blocks the backend's shutdown. Any thread. A
  // NULL `task` is a no-op. NULL on backends older than API version 42.
  void (*dispatch_ui_task)(void* backend_data, laufey_ui_task_fn task,
                           void* data);

  // True when the calling thread is the backend's UI thread (the thread that
  // runs dispatch_ui_task's tasks: the process main thread on macOS and for
  // the WebView backends, CEF's TID_UI, the Winit event loop's thread). Any
  // thread.
  bool (*is_ui_thread)(void* backend_data);

  // --- Auth session (API >= 42) --------------------------------------------
  //
  // A browser sign-in the OS runs for the app and ends at a callback URL
  // (RFC 8252 "native app" OAuth): macOS ASWebAuthenticationSession, a sheet
  // on the app's window that shares Safari's cookies (or none, with
  // LAUFEY_AUTH_SESSION_EPHEMERAL), with a real "cancelled" when the user
  // closes it. Windows and Linux have no OS equivalent: RFC 8252 says to
  // open the system browser and receive the redirect through a loopback
  // listener or a claimed URL scheme, which the embedder does itself; there
  // the capabilities are 0 and every request answers NOT_SUPPORTED. See
  // docs/auth-session.md.

  // LAUFEY_AUTH_SESSION_CAP_* bits for this backend on this OS. Any thread.
  uint32_t (*auth_session_capabilities)(void* backend_data);

  // Start a session at `url` (http or https, <=
  // LAUFEY_AUTH_SESSION_MAX_URL_BYTES). `callback` is the custom scheme the
  // sign-in ends at ("myapp", the URL "myapp:..." completes the session) or,
  // with LAUFEY_AUTH_SESSION_CAP_HTTPS_CALLBACK, an https URL
  // ("https://example.com/auth/done": a navigation to that host and path
  // completes it). `window_id` anchors the sheet; 0 means the key window (or
  // the app's first visible window). `flags` are LAUFEY_AUTH_SESSION_*
  // flags. One session runs at a time per app: another request meanwhile
  // answers BUSY.
  //
  // `on_result` is called EXACTLY ONCE, on ANY thread: synchronously before
  // auth_session_start returns for a refusal (NOT_SUPPORTED, INVALID, BUSY);
  // later from an OS thread or the UI thread otherwise. A session anchored
  // to a window that closes ends CANCELLED, and so does one still running
  // when the event loop ends. Embedders must not block in it. A NULL
  // `on_result` makes the call a no-op. Any thread.
  void (*auth_session_start)(void* backend_data, uint32_t window_id,
                             const char* url, const char* callback,
                             uint32_t flags,
                             laufey_auth_session_result_fn on_result,
                             void* user_data);

  // Test-only. Ends the running session as the user closing its sheet
  // would (its result is CANCELLED). Returns false when no session is
  // running. Any thread. NULL on backends that do not implement it.
  bool (*test_cancel_auth_session)(void* backend_data);

  // --- Auth session cancel (API >= 43) -------------------------------------

  // Cancel the running session: the app gave up on it (the page cancelled,
  // a timeout). Its sheet closes, and its `on_result` is called with
  // CANCELLED, still exactly once; the slot is then free for the next
  // session. Returns false, and does nothing, when no session is running,
  // which is always the case where sessions are not supported (Windows,
  // Linux, Winit). Any thread. NULL on backends older than API version 43.
  bool (*auth_session_cancel)(void* backend_data);

  // --- JS calls with their origin (API >= 44) ------------------------------
  //
  // Like set_js_call_handler, and the handler also receives the calling
  // document's origin (see laufey_js_call_ex_fn). There is one handler slot:
  // while an ex handler is set it receives every call and the plain handler
  // none; setting a NULL ex handler gives the slot back to the plain one.
  //
  // A packaged app pins the origins its bridge serves in laufey-launch.json
  // ("bridgeOrigins", by default its "customSchemes"; docs/launch-config.md):
  // a document on any other origin gets no bridge namespace, and a call from
  // one is rejected by the backend without reaching either handler. NULL on
  // backends older than API version 44; never called on Winit (no web
  // engine).
  void (*set_js_call_handler_ex)(void* backend_data,
                                 laufey_js_call_ex_fn handler, void* user_data);

  // --- Platform features (API >= 45) ---------------------------------------
  //
  // What this session provides, as a JSON object freed with string_free
  // (NULL where the backend can't say: the iOS shell). Probed, never guessed
  // from the desktop's name: on Linux the tray host (a StatusNotifierWatcher,
  // or an XEmbed tray on X11, followed live), whether the Secret Service can
  // hand out a key without a prompt no one can answer, the session type and the
  // xdg-desktop-portal interface versions; on macOS and Windows a static
  // answer. CEF also reports the cookie store it chose ("os", or "basic"
  // when the Secret Service could not answer). Keys and values are listed in
  // docs/platform-features.md. Any thread; the first call on Linux may wait
  // up to a few seconds for xdg-desktop-portal to start.
  char* (*platform_features)(void* backend_data);

  // Why a tray icon can't be shown here (the "trayReason" of
  // platform_features), or NULL when one can: the tray part of the probe
  // alone, so it never waits for xdg-desktop-portal. Freed with string_free.
  // Any thread.
  char* (*tray_unavailable_reason)(void* backend_data);

  // The handler fired when platform_features may answer differently (see
  // laufey_platform_features_changed_fn): on Linux, when the tray host
  // appears (create the tray again) or goes away. One handler per process;
  // NULL clears it. Never fires on macOS and Windows.
  void (*set_platform_features_changed_handler)(
      void* backend_data, laufey_platform_features_changed_fn handler,
      void* user_data);

  // --- Exit with a code (API >= 46) ----------------------------------------
  //
  // Ends the app as quit() does and makes `exit_code` the process's exit
  // code: every window closes without a close-requested event, the event
  // loop ends, the web engine shuts down (so the profile, cookies and web
  // storage are on disk) and the process ends with `exit_code`. The backend
  // does not wait for the calling thread to return before it ends the
  // process, so a runtime may block that thread for good after this call, as
  // an exit() that never returns does (Deno.exit()); it must not block the UI
  // thread, which ends the loop. Returns at once. The first call's code wins;
  // quit() after it keeps that code. On Windows the process ends through
  // TerminateProcess once the engine has shut down (no DLL detach code runs;
  // see docs/backends.md, "How a Windows app ends"). Any thread. NULL on
  // backends older than API version 46.
  void (*exit_app)(void* backend_data, int exit_code);

  // --- Title bar preferences (API >= 47) -----------------------------------
  //
  // How the user set up title bars, for an app that draws its own (a hidden
  // title bar with a drag region): a JSON object freed with string_free,
  //   {"buttons": {"left": [...], "right": [...]},  // "close", "minimize",
  //                                                 // "maximize", "appmenu",
  //                                                 // "menu", "icon"
  //    "side": "left" | "right",                    // the close button's
  //    "doubleClick": "maximize" | "minimize" | "shade" | "lower" | "menu" |
  //                   "none",
  //    "colorScheme": "light" | "dark" | "no-preference",
  //    "accentColor": "#rrggbb" | null,
  //    "font": string | null,                       // the title bar font
  //    "source": "portal" | "gsettings" | "default" | "os"}
  // Linux reads xdg-desktop-portal's Settings first (the portal's answer wins
  // over GSettings key by key), then GSettings, then GTK's defaults; macOS:
  // the buttons on the left, the double click per AppleActionOnDoubleClick;
  // Windows: the buttons on the right, a double click maximizes. Never a
  // look of laufey's own: windows with the OS's frame already follow these
  // (see docs/title-bar.md). Any thread; on Linux the first call may wait a
  // few seconds for xdg-desktop-portal to start. NULL on backends older than
  // API version 47.
  char* (*title_bar_preferences)(void* backend_data);

  // The handler fired when title_bar_preferences answers differently (see
  // laufey_title_bar_preferences_changed_fn). One handler per process; NULL
  // clears it. NULL on backends older than API version 47.
  void (*set_title_bar_preferences_changed_handler)(
      void* backend_data, laufey_title_bar_preferences_changed_fn handler,
      void* user_data);

  // --- Secure store (API >= 47) --------------------------------------------
  //
  // A small secret per (service, account) in the OS's secret store: on Linux
  // the Secret Service (gnome-keyring, KWallet's Secret Service, KeePassXC)
  // through libsecret. Items carry the attributes `service` and `account`
  // (as `secret-tool store … service S account A` writes them, so either
  // reads the other's); a store replaces what is there. On macOS the
  // Keychain, as a generic password (kSecAttrService / kSecAttrAccount) that
  // only this app reads (code injected into its process aside): the
  // data-protection keychain when the app is signed with a keychain access
  // group, else the login keychain with an access list naming only this
  // app's host executable (its designated requirement when signed, its code
  // hash when unsigned or ad-hoc, so such builds with byte-identical hosts
  // read each other's items); other programs get macOS's prompt. Another
  // program of the user can write a login-keychain item without a prompt
  // (replace its value, or plant one): an Apple- or team-signed app reads
  // such an item as NOT_FOUND and refuses to store into it (UNAVAILABLE); an
  // ad-hoc build gets macOS's prompt for it, and an unsigned one reads it.
  // Items another tool wrote without the store's creator code are never
  // read (NOT_FOUND) and refuse a store (UNAVAILABLE). A lookup may show
  // macOS's prompt (a locked keychain, an ad-hoc build rebuilt since it
  // stored the item); a store or delete never does. See
  // docs/secure-store.md. Each call BLOCKS the calling thread for at most
  // about `timeout_ms` (0: 20 s) and must not be made on the UI thread.
  // Returns a LAUFEY_SECRET_* status:
  //   OK           lookup: `*value` is the secret; store / delete: done
  //                (deleting nothing is OK)
  //   NOT_FOUND    lookup: no such item (nothing locked matched either)
  //   UNAVAILABLE  the store can't answer: no session bus, no provider
  //                ("install gnome-keyring", "enable KWallet's Secret
  //                Service"), libsecret missing, or a locked keyring whose
  //                unlock prompt no one can answer here (refused at once) or
  //                no one answered within `timeout_ms`. Never a plaintext
  //                fallback, and a locked item is never "not found".
  //   FAILED       bad arguments (empty or non-UTF-8 strings)
  // `*value` and `*reason` (why, for UNAVAILABLE / FAILED; may be NULL) are
  // freed with string_free; either out pointer may be NULL. Strings are
  // UTF-8; the value is text. Linux and macOS CEF and WebView backends;
  // NULL elsewhere (Windows keeps its own credential API, Winit has none) and
  // on backends older than API version 47 (macOS: older than this backend's
  // Keychain store, with the same API version). See docs/secure-store.md.
  int (*secret_lookup)(void* backend_data, const char* service,
                       const char* account, uint32_t timeout_ms, char** value,
                       char** reason);
  int (*secret_store)(void* backend_data, const char* service,
                      const char* account, const char* label, const char* value,
                      uint32_t timeout_ms, char** reason);
  int (*secret_delete)(void* backend_data, const char* service,
                       const char* account, uint32_t timeout_ms, char** reason);

  // --- Navigation guard (API >= 48) ----------------------------------------
  //
  // A window's top-level frame loads only the origin of the URL the
  // embedder last navigated it to (`navigate`), the origins set here, and
  // about:blank / about:srcdoc. Any other top-level navigation (a link,
  // `location = ...`, a form, a server redirect, a meta refresh) is
  // cancelled, and an http(s) destination opens in the OS browser through
  // the checked open-external path (laufey_external_links.h). Sub-frames
  // are not checked: what a page may frame is its Content Security
  // Policy's. On every web-engine backend (CEF, WKWebView, WebView2,
  // WebKitGTK); WebKitGTK reports no frame in its navigation policy, so it
  // refuses the main frame's response instead: the engine has sent the
  // request, and nothing from the response commits or runs. See
  // docs/window-management.md, "External links and popups".
  //
  // `origins`: `count` exact origins ("scheme://host[:port]", a trailing
  // "/" allowed) every window may load besides its own, replacing any set
  // before; an entry that is not an origin is reported on stderr and
  // skipped. Any thread. NULL on backends older than API version 48 and on
  // backends without a web engine (Winit).
  void (*set_allowed_navigation_origins)(void* backend_data,
                                         const char* const* origins,
                                         size_t count);

  // Test hook (API >= 48): while `capture` is true, every URL the backend
  // would hand to the OS browser (the navigation guard, a popup, the
  // reserved __laufeyOpenExternal call) is recorded instead of opened.
  // test_take_external_opens returns the recorded URLs as a JSON array of
  // strings and clears them (freed with string_free). Turning capture off
  // drops what was recorded. Any thread. NULL where
  // set_allowed_navigation_origins is.
  void (*test_capture_external_opens)(void* backend_data, bool capture);
  char* (*test_take_external_opens)(void* backend_data);

  // --- Delivered notifications (API >= 49) ---------------------------------
  //
  // The app's notifications the OS notification center still shows (macOS
  // UNUserNotificationCenter's delivered list, Windows' toast history), as
  // list_scheduled_notifications' JSON ("at": when it was delivered, Unix ms,
  // or 0 where the OS doesn't say), oldest first. `callback` fires EXACTLY
  // ONCE, on a backend thread or synchronously. "[]" where the OS keeps no
  // such list (Linux: LAUFEY_NOTIFICATION_CAP_DELIVERED unset). Any thread.
  void (*list_delivered_notifications)(void* backend_data,
                                       laufey_notification_list_fn callback,
                                       void* user_data);

  // Remove delivered notifications from the notification center: those with
  // the `count` tags, or every one of the app's when `all` is true (then
  // `tags` is ignored). Scheduled ones are left alone (cancel_notification
  // removes both). Any thread; the OS may finish asynchronously.
  void (*remove_delivered_notifications)(void* backend_data,
                                         const char* const* tags, size_t count,
                                         bool all);

  // --- The share sheet (API >= 49) -----------------------------------------
  //
  // Show the OS share sheet over window `window_id` (0: the app's key /
  // foreground window) for `request_json`:
  //   {"title": string, "text": string, "url": string,
  //    "files": [absolute paths], "x": number, "y": number}
  // every key optional, at least one of text, url or files; "x"/"y" anchor
  // the macOS picker at that point of the window (DIPs; default: its
  // middle). macOS NSSharingServicePicker (COMPLETED with the service's
  // name, or CANCELLED); Windows DataTransferManager for the window
  // (COMPLETED / CANCELLED where Windows reports them, else SHOWN; files go
  // as their paths in the text); Linux has none (NOT_SUPPORTED). `callback`
  // fires EXACTLY ONCE, on the UI thread, or synchronously for a refusal.
  // Any thread.
  void (*share)(void* backend_data, uint32_t window_id,
                const char* request_json, laufey_share_fn callback,
                void* user_data);

  // --- User activities: Handoff and Spotlight (API >= 49) ------------------
  //
  // Make `activity_json` the app's current NSUserActivity (macOS), or end
  // the current one with NULL:
  //   {"type": reverse-DNS string (required; listed in the bundle's
  //    NSUserActivityTypes for continuation), "title": string,
  //    "url": http(s) string (webpageURL: Handoff to a browser),
  //    "userInfo": {string: string}, "keywords": [string],
  //    "handoff": bool (default true), "searchable": bool (Spotlight,
  //    default false)}
  // Returns false for an invalid activity, and where there are none
  // (Windows, Linux: NULL entries' answer too). Any thread.
  bool (*set_user_activity)(void* backend_data, const char* activity_json);

  // The handler for continued activities (see laufey_user_activity_fn);
  // NULL clears it. Any thread.
  void (*set_user_activity_handler)(void* backend_data,
                                    laufey_user_activity_fn handler,
                                    void* user_data);

  // --- Overlay windows (API >= 50) -----------------------------------------
  //
  // LAUFEY_OVERLAY_CAP_* bits for this backend on this OS (on Linux, in this
  // session). Any thread. See docs/window-management.md, "Overlay windows".
  uint32_t (*overlay_capabilities)(void* backend_data);

  // Set the window's input region: only the `count` rectangles (content
  // DIPs, from the content area's top-left) take mouse input, and a click
  // anywhere else goes to whatever is beneath the window, as with
  // set_click_passthrough. `rects` NULL removes the region (the whole window
  // takes input again); a non-NULL `rects` with `count` 0 lets every click
  // through. Independent of set_click_passthrough, which wins while on.
  // macOS: the window ignores mouse events while the cursor is outside the
  // rectangles (followed by a global and a local mouse monitor; no
  // permission). Windows: WS_EX_TRANSPARENT toggled the same way on a
  // cursor timer (the region is input-only; nothing is clipped). Linux: the
  // window's input shape (X11 SHAPE ShapeInput, Wayland
  // wl_surface.set_input_region). UI work is posted; any thread.
  void (*set_input_region)(void* backend_data, uint32_t window_id,
                           const laufey_rect_t* rects, size_t count);

  // Keep the window off (true) or put it back on (false) the taskbar / task
  // list while it lives, like Electron's setSkipTaskbar. Windows:
  // ITaskbarList DeleteTab / AddTab (the window stays in Alt-Tab). Linux:
  // the skip-taskbar and skip-pager hints (X11 _NET_WM_STATE; no protocol on
  // Wayland). macOS has no per-window taskbar entry (see
  // set_activation_policy). Returns false where it has no effect. Any
  // thread.
  bool (*set_skip_taskbar)(void* backend_data, uint32_t window_id, bool skip);

  // Show the window on every Space / virtual desktop (`visible`), and, with
  // `visible_on_full_screen`, over other apps' full-screen windows, like
  // Electron's setVisibleOnAllWorkspaces(visible, { visibleOnFullScreen }).
  // macOS: collectionBehavior CanJoinAllSpaces | FullScreenAuxiliary (and
  // Stationary), MoveToActiveSpace dropped. Linux X11: sticky
  // (_NET_WM_STATE_STICKY / _NET_WM_DESKTOP 0xFFFFFFFF). Windows has no
  // public API for it (a NO_ACTIVATE tool window is shown on every desktop
  // already). Returns false where it has no effect. Any thread.
  bool (*set_visible_on_all_workspaces)(void* backend_data, uint32_t window_id,
                                        bool visible,
                                        bool visible_on_full_screen);

  // Set the window's level (LAUFEY_WINDOW_LEVEL_*). set_always_on_top(true)
  // is FLOATING, (false) NORMAL. Returns false for an unknown level or
  // where it has no effect. Any thread.
  bool (*set_window_level)(void* backend_data, uint32_t window_id,
                           int32_t level);

  // The app's activation policy (LAUFEY_ACTIVATION_POLICY_*), macOS. A host
  // starts in the policy the launch configuration's "activationPolicy"
  // ("regular" / "accessory") or the bundle's LSUIElement names (else
  // REGULAR), so an accessory app never shows a Dock icon. Switching to
  // REGULAR also activates the app, so the window the app shows next comes
  // to the front. Returns false where there is no such policy (Windows,
  // Linux). get_activation_policy answers -1 there. Any thread.
  bool (*set_activation_policy)(void* backend_data, int32_t policy);
  int32_t (*get_activation_policy)(void* backend_data);

  // --- Tray events (API >= 50) ---------------------------------------------
  //
  // Every event of the tray (LAUFEY_TRAY_EVENT_*) with its button, modifiers
  // and position; NULL clears it. The click and double-click handlers keep
  // firing as before. macOS: from the status item's event, hover through a
  // tracking area. Windows: NOTIFYICON_VERSION_4 (NIN_SELECT, WM_CONTEXTMENU,
  // WM_MBUTTONUP, NIN_POPUPOPEN / NIN_POPUPCLOSE). Linux: the
  // StatusNotifierItem's Activate (click), SecondaryActivate (middle) and
  // ContextMenu (right) with the host's point; AppIndicator delivers none.
  void (*set_tray_event_handler)(void* backend_data, uint32_t tray_id,
                                 laufey_tray_event_fn handler, void* user_data);

  // LAUFEY_TRAY_CAP_* bits. Any thread.
  uint32_t (*tray_capabilities)(void* backend_data);

  // Open the tray's menu (set_tray_menu) at the icon now, as a click on it
  // would (Electron's tray.popUpContextMenu). False without a menu or where
  // the OS can't. Any thread.
  bool (*pop_up_tray_menu)(void* backend_data, uint32_t tray_id);

  // --- Text to speech (API >= 50) ------------------------------------------
  //
  // Speak `request_json`:
  //   {"text": string (required), "voice": voice id, "lang": BCP 47,
  //    "rate": 0.1..10 (1 normal), "pitch": 0..2 (1 normal),
  //    "volume": 0..1}
  // through the OS engine (macOS AVSpeechSynthesizer, Windows SAPI,
  // Linux speech-dispatcher, dlopen'd). A new utterance cancels the one
  // speaking. Returns the utterance's id (> 0; `callback` then fires exactly
  // once) or 0 when the request is invalid (no callback). Where there is no
  // engine the callback reports LAUFEY_SPEECH_UNSUPPORTED. Any thread.
  uint32_t (*speak)(void* backend_data, const char* request_json,
                    laufey_speech_fn callback, void* user_data);
  // Stop speaking (the utterance's callback reports CANCELLED). Any thread.
  void (*stop_speaking)(void* backend_data);
  // The installed voices as a JSON array of {"id", "name", "lang",
  // "default"}, freed with string_free; "[]" when there are none or no
  // engine. May block briefly; not on the UI thread.
  char* (*speech_voices)(void* backend_data);

  // --- Background throttling (API >= 51) -----------------------------------
  //
  // The window's LAUFEY_BACKGROUND_THROTTLING_* policy, from its creation
  // flags (LAUFEY_WINDOW_FLAG_BACKGROUND_*), or -1 for an unknown window and
  // where the backend doesn't choose. macOS (the WebView backend, macOS
  // 14+): WKPreferences.inactiveSchedulingPolicy Throttle / None / Suspend,
  // and for NONE also WebKit's hidden-page timer throttling off, so timers
  // keep their rate (Electron's backgroundThrottling: false). WKWebView's
  // own default, Suspend, froze the page of a window created hidden about a
  // second after it loaded, so every window now starts throttled instead.
  // CEF, WebView2 and WebKitGTK throttle a hidden page's timers without
  // freezing it and take no flag (-1); before macOS 14 WebKit never
  // suspends a page (-1). Any thread.
  int32_t (*get_background_throttling)(void* backend_data, uint32_t window_id);

  // --- Quit requests (API >= 52) -------------------------------------------
  //
  // The OS asks the app to quit: on macOS (WebView, CEF) terminate: from
  // Cmd+Q, a quit role, the Dock or a quit Apple Event, and a logout, restart
  // or shutdown; on Windows (WebView, CEF) WM_QUERYENDSESSION. `handler` fires
  // on the UI thread. One handler per process; NULL clears it and lets a
  // request in progress go ahead. With no handler the app quits as before.
  //
  // The OS is held until answer_quit_request, quit() or exit_app (which all
  // count as allowing it), but never past a deadline, when the quit goes
  // ahead: see docs/c-abi.md ("Quit requests"). Never fires on Linux or Winit;
  // a Windows tray menu's quit role does not ask (it quits at once).
  void (*set_quit_requested_handler)(void* backend_data,
                                     laufey_quit_requested_fn handler,
                                     void* user_data);
  // false: the quit doesn't happen (macOS cancels a logout; Windows's session
  // end stops). No effect when nothing is pending. Any thread.
  void (*answer_quit_request)(void* backend_data, bool allow);
  // Whether a request is still waiting for its answer: false once it was
  // answered or its deadline passed, so a runtime's own notion of "held" can't
  // outlive the OS's wait. Any thread.
  bool (*quit_request_pending)(void* backend_data);

  // --- Media capture (API >= 53) -------------------------------------------
  //
  // Who may use the microphone and camera (getUserMedia). Every request is
  // decided exactly once, and refused by default:
  //   1. a request from a sub-frame whose origin is not the top-level
  //      document's, an opaque origin, or one asking for anything but the
  //      microphone and camera (screen capture) is refused;
  //   2. a request the launch file's "mediaCapture" grants for every kind it
  //      asks (exact origins; docs/launch-config.md) is allowed;
  //   3. otherwise `handler`, when set, is asked and the request waits for
  //      answer_media_capture; with no handler it is refused.
  // The engines: WKWebView's requestMediaCapturePermissionForOrigin (macOS
  // 12+), CEF's OnRequestMediaAccessPermission, WebView2's
  // PermissionRequested (Microphone, Camera), WebKitGTK's permission-request
  // (WebKitUserMediaPermissionRequest). An allowed request still meets the
  // OS's own consent (macOS TCC: the app needs NSMicrophoneUsageDescription /
  // NSCameraUsageDescription, and the hardened runtime's audio-input /
  // camera entitlements). WebKitGTK does not say which frame asks: there the
  // top-level document's origin is checked, and a sub-frame reaches the
  // devices only when that document delegates them (Permissions Policy,
  // allow="microphone"). See docs/media-capture.md.
  //
  // One handler per process; NULL clears it and refuses every request still
  // waiting. Any thread.
  void (*set_media_capture_handler)(void* backend_data,
                                    laufey_media_capture_fn handler,
                                    void* user_data);
  // Answer request `request_id`: true allows every kind it asked for. False
  // when it is not waiting (answered, refused when its window closed, or
  // never asked). Any thread.
  bool (*answer_media_capture)(void* backend_data, uint64_t request_id,
                               bool allow);

  // --- Native message dialogs (API >= 54) ----------------------------------
  //
  // Show the OS's own message box: NSAlert (macOS), TaskDialogIndirect
  // (Windows; its custom buttons carry the labels), GtkMessageDialog (Linux).
  // `window_id` != 0 makes it modal to that window (a sheet on macOS) when
  // the window is open and visible; 0 (or a window that is gone) shows an
  // app-modal dialog, which works with no window open at all (a tray app, a
  // quit guard). Any thread: the backend shows it on its UI thread (Windows:
  // its I/O thread, so the dialog's modal loop never stalls the engine's UI
  // thread) and returns at once; the runtime thread never blocks. Several
  // may be open at once.
  //
  // Returns the dialog id (> 0) the callback carries, or 0 when the request
  // was answered at once. `callback` fires EXACTLY ONCE: when the dialog
  // closes, or FAILED when the OS could not show it (no display), on the UI
  // / I/O thread; or synchronously on the calling thread before this returns
  // 0 (FAILED for bad options or a NULL `options`). A NULL `callback` returns
  // 0 and shows nothing.
  uint32_t (*show_message_dialog)(
      void* backend_data, uint32_t window_id,
      const laufey_message_dialog_options_t* options,
      laufey_message_dialog_result_fn callback, void* user_data);

  // --- Application-menu clicks for the app (API >= 55) ---------------------
  //
  // Register the app-level handler (NULL clears it). Every click on a custom
  // item (one with an "id"; on Windows / Linux one without falls back to its
  // label, as on_click does) of an application menu set with
  // set_application_menu is reported here too, right after that menu's own
  // on_click (which may be NULL: a menu whose clicks only the app handles),
  // with the window id the menu was set for. That window may have closed:
  // the macOS menu bar keeps showing the menu of the last window that set
  // one until another window with a menu becomes key, so the handler is how
  // an app whose windows are gone (keepAlive, a tray app) still hears its
  // menu. On Windows and Linux the menu bar belongs to its window, so its
  // clicks come from an open window. Context, dock and tray menus are not
  // reported. Fires on the backend UI thread. CEF and WebView implement it;
  // NULL on Winit.
  void (*set_app_menu_click_handler)(void* backend_data,
                                     laufey_menu_click_fn handler,
                                     void* user_data);

  // --- Frames of scheme requests (API >= 56) -------------------------------
  //
  // The frame that made the request `exchange` carries (LAUFEY_FRAME_*):
  // MAIN for the window's top-level document, SUB for a frame inside it,
  // UNKNOWN where the engine does not tell (see LAUFEY_FRAME_UNKNOWN). Read
  // from the engine's own record of the request (CEF's frame, WKWebView's
  // frame info), never from anything the page sent. Valid while `exchange`
  // is; any thread.
  uint32_t (*scheme_request_frame)(void* backend_data,
                                   laufey_scheme_exchange_t* exchange);

  // --- Will-navigate (API >= 56) -------------------------------------------
  //
  // Register `handler` (NULL clears it): every top-level navigation of a
  // window — a link, a script, a form, a server redirect — is reported to it
  // BEFORE the navigation guard (set_allowed_navigation_origins) decides,
  // and waits for answer_will_navigate: DEFAULT lets the guard decide as it
  // would have, ALLOW loads it in the window although the guard would refuse
  // it, REFUSE cancels it (nothing opens in the browser either). Not
  // reported: the embedder's own navigate(), back / forward and reloads,
  // about:blank / about:srcdoc, and sub-frames. A navigation the embedder
  // does not answer within 10 seconds, or whose window closes first, is
  // decided by the guard (closed: cancelled). With no handler the guard
  // decides alone and nothing waits.
  //
  // WKWebView holds the navigation itself until the answer. WebKitGTK
  // (2.40+) holds the main frame's response, where its guard decides too
  // (its request is already sent; kind OTHER, no initiator, and an embedder
  // load that redirects is reported at its final URL). CEF and WebView2
  // cannot hold one: they cancel it and, when the answer (or the guard) lets
  // it load, start it again by URL, so a re-started navigation is a new
  // history entry. They never hold a non-GET navigation (a form POST): it is
  // not reported and the guard decides it at once, since started again it
  // would carry its body on the window's authority whatever frame submitted
  // it (WebView2, which reports no method, reads a non-GET from its
  // `Content-Type` / `Origin` request headers). Fires on the backend UI
  // thread. NULL on Winit.
  void (*set_will_navigate_handler)(void* backend_data,
                                    laufey_will_navigate_fn handler,
                                    void* user_data);
  // Answer `request_id` (a LAUFEY_NAVIGATION_* decision). False when it is
  // not waiting (answered, timed out, its window closed). Any thread.
  bool (*answer_will_navigate)(void* backend_data, uint64_t request_id,
                               uint32_t decision);

  // --- The app's own application menu (API >= 56) --------------------------
  //
  // Set the application menu of the app itself, owned by no window, so it
  // can be updated with every window closed (NULL `menu_template` removes
  // it). macOS: the menu bar shows it whenever the key window has no menu of
  // its own (set_application_menu) and while no window is open; it is
  // applied at once when that is the case now. Clicks reach `on_click` (may
  // be NULL) and the app-level handler (set_app_menu_click_handler) with
  // window id 0. Returns false where the OS has no app menu bar (Windows,
  // Linux: a menu bar belongs to its window, so an embedder sets the menu on
  // each window there) and on Winit. Any thread.
  bool (*set_app_menu)(void* backend_data, laufey_value_t* menu_template,
                       laufey_menu_click_fn on_click, void* on_click_data);

  // --- Title visibility and toolbar style (API >= 57) ----------------------
  //
  // Show or hide the title text (LAUFEY_TITLE_*) while the native title bar,
  // its buttons and its drag behaviour stay. The window keeps its title for
  // the Dock / taskbar, the Window menu, Mission Control and alt-tab. macOS:
  // NSWindow.titleVisibility (the HIDDEN / HIDDEN_INSET title bar styles never
  // draw the title; the choice is kept and applies again under DEFAULT).
  // Windows: SetWindowThemeAttribute(WTA_NONCLIENT, WTNCA_NODRAWCAPTION |
  // WTNCA_NODRAWICON), the caption buttons stay. Linux (WebKitGTK): only a
  // title bar GTK draws itself (client-side decorations, e.g. GNOME on
  // Wayland) can hide its title; under a window manager's decorations this
  // returns false. Returns false (and changes nothing) for a frameless
  // window, an unknown id or value, and where LAUFEY_WINDOW_CAP_TITLE_HIDDEN
  // is not reported. VISIBLE on a window that never hid its title is true.
  // Any thread. NULL on Winit.
  bool (*set_window_title_visibility)(void* backend_data, uint32_t window_id,
                                      int visibility);

  // Lay the title bar out with an empty NSToolbar in a LAUFEY_TOOLBAR_STYLE_*
  // (macOS 11+; AUTOMATIC removes it). Under the DEFAULT title bar style the
  // title sits in the toolbar's bar (left-aligned for UNIFIED /
  // UNIFIED_COMPACT); under HIDDEN_INSET it sets the inset toolbar's style
  // (UNIFIED_COMPACT: a shorter inset). Returns false (and changes nothing)
  // under the HIDDEN title bar style for anything but AUTOMATIC, for a
  // frameless window, an unknown id or value, and where
  // LAUFEY_WINDOW_CAP_TOOLBAR_STYLE is not reported (Windows, Linux). While a
  // window's toolbar style is not AUTOMATIC, set_window_titlebar_style(HIDDEN)
  // returns false too. Any thread. NULL on Winit.
  bool (*set_window_toolbar_style)(void* backend_data, uint32_t window_id,
                                   int style);

  // --- Child web views (API >= 58) -----------------------------------------
  //
  // LAUFEY_WEBVIEW_CAP_* bits plus the engine in bits 24..27. 0 where the
  // backend has none. Any thread. NULL on Winit.
  uint32_t (*webview_capabilities)(void* backend_data);

  // Create a web view in `window_id`. `options_json` is a JSON object:
  //   "url"          string, required: http(s) with a host
  //   "x", "y", "width", "height"  numbers, required: CSS pixels relative to
  //                  the top-left corner of the window's page area
  //   "partition"    string (default "webview:default"): 1..64 characters
  //                  of [A-Za-z0-9._:-], the first alphanumeric. Views with
  //                  the same partition share cookies and storage, never the
  //                  app's own. "ephemeral" or "ephemeral:<name>" is kept in
  //                  memory; any other name persists (under the app data
  //                  directory) where LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS
  //                  is reported, else it is kept in memory too.
  //   "visible"      bool (default true)
  //   "allowPopups"  "same-view" (default: the popup's URL loads in this
  //                  view), "browser" (it opens in the OS browser), "deny"
  //                  (nothing opens; a NEW_WINDOW event fires), "window"
  //                  (LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS: see below). A link
  //                  opened with Cmd / Ctrl / the middle button is never a
  //                  popup: NEW_WINDOW "background-tab" / "foreground-tab"
  //   "downloads"    "deny" (default), "ask" (a save panel), "browser" (the
  //                  URL opens in the OS browser), "app" (API >= 59,
  //                  LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS: DOWNLOAD events, and
  //                  the app decides each with webview_download_control)
  //   "permissions"  "deny" (default: camera, microphone, geolocation,
  //                  notifications, ... are refused without a prompt), "ask",
  //                  "app" (API >= 59, LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS:
  //                  PERMISSION_REQUEST events, answered with
  //                  webview_permission_respond)
  //   "userAgent"    string: replaces the engine's user agent
  //   "contextMenu"  "native" (default: the engine's menu) or "app" (no
  //                  engine menu; the CONTEXT_MENU event lets the app show
  //                  its own)
  //   "clipboardRead"  bool (default false): the page may read the clipboard
  //   "clipboardWrite" bool (default true): the page may write it on a user
  //                  gesture (false: never)
  //   "forwardKeys"  array of accelerator strings ("CmdOrCtrl+1",
  //                  "Meta+Shift+L"; the menu / global shortcut syntax, at
  //                  most 64 entries of at most 64 characters): while the
  //                  view has the focus, those keys skip the page and come as
  //                  KEY events ("forwarded": true). The app menu's
  //                  accelerators still win. LAUFEY_WEBVIEW_CAP_FORWARD_KEYS.
  // Returns the web view id (> 0), or 0 with `*status_out` set (OK on
  // success): UNSUPPORTED, INVALID, NOT_ALLOWED_URL, NO_WINDOW, LIMIT,
  // FAILED. `on_event` receives the view's events, starting after this call
  // returns. Any thread (it waits for the UI thread). NULL on Winit.
  //
  // "allowPopups": "window" (laufey 0.14): a popup the page opens with a
  // user gesture (window.open, a target=_blank link or form) opens in a new
  // top-level window laufey creates as create_window would (an id of the
  // same series; its page stays blank under the popup's view), sized to the
  // page's window features (width / height: the content size, default
  // 800 x 600, clamped to 100..8192; left / top: its screen position), and
  // shown. In it a view of its own fills the page area: the opener's options
  // (partition, so the same cookies and storage; downloads, permissions,
  // userAgent, contextMenu, clipboard*, forwardKeys, allowPopups) and, where
  // the engine keeps it (all four: WKWebView, WebView2, WebKitGTK, CEF), the
  // page's window.opener. The opener's NEW_WINDOW {"disposition":
  // "popup-window", "windowId", "webviewId"} comes first; then the popup
  // view's events come through the opener's `on_event` / `user_data` (the
  // ones create_webview took, also for a popup's popup) with the popup's own
  // id, and webview_* calls take that id. Its CLOSED is {"openerId": n} and
  // leaves `user_data` alone; after the CLOSED of the view create_webview
  // made, nothing of its popups is reported (they stay open until closed).
  // The window's title follows the popup's page; the page's window.close()
  // closes the window; close_window or the user (through the close-requested
  // handler, as for any window) closes the view with it; webview_close on the
  // popup view closes its window too; webview_set_bounds changes nothing for
  // it (it keeps filling the window). Not opened (NEW_WINDOW "popup" / "tab",
  // as under "deny"): a popup without a user gesture (WebKit engines block
  // those without an event), a URL the view could not load, a 17th popup
  // open at once under one create_webview view, or a window the app is
  // quitting too late to create.
  uint32_t (*create_webview)(void* backend_data, uint32_t window_id,
                             const char* options_json,
                             laufey_webview_event_fn on_event, void* user_data,
                             int32_t* status_out);

  // Move / resize the view (CSS pixels, as in create_webview). False for an
  // unknown id or a negative / non-finite value. Any thread.
  bool (*webview_set_bounds)(void* backend_data, uint32_t webview_id, double x,
                             double y, double width, double height);

  // Show or hide the view; a hidden view keeps its page. Any thread.
  bool (*webview_set_visible)(void* backend_data, uint32_t webview_id,
                              bool visible);

  // Load `url` (http(s) only). OK, NOT_ALLOWED_URL or CLOSED. Any thread.
  int32_t (*webview_navigate)(void* backend_data, uint32_t webview_id,
                              const char* url);

  // LAUFEY_WEBVIEW_COMMAND_*: back / forward (no-ops at either end of the
  // history), reload, reload bypassing the cache, stop, focus. False for an
  // unknown id or command. Any thread.
  bool (*webview_command)(void* backend_data, uint32_t webview_id,
                          int32_t command);

  // The view's state as JSON: {"url", "title", "load" (the last LOAD state),
  // "canGoBack", "canGoForward", "visible", "bounds": {"x", "y", "width",
  // "height"}, "zOrder" (see webview_set_z_order)}. Free with string_free; NULL
  // for an unknown id. Any thread.
  char* (*webview_state)(void* backend_data, uint32_t webview_id);

  // Run `script` as a classic script in an isolated world of the view's main
  // frame (it shares the DOM, not the page's globals). A promise completion
  // value is awaited; the value is returned as JSON. `callback` fires
  // exactly once: OK, SCRIPT_ERROR, NOT_SERIALIZABLE, CLOSED, UNSUPPORTED or
  // FAILED. Any thread.
  void (*webview_evaluate)(void* backend_data, uint32_t webview_id,
                           const char* script, laufey_webview_eval_fn callback,
                           void* user_data);

  // Capture what the view shows as LAUFEY_WEBVIEW_CAPTURE_* (`quality` 0..100
  // for JPEG). `scale` is output pixels per CSS pixel (0 < scale <= 4); 0 or
  // less: the display's device pixels. `callback` fires exactly once. Any
  // thread.
  void (*webview_capture)(void* backend_data, uint32_t webview_id,
                          int32_t format, int32_t quality, double scale,
                          laufey_webview_capture_fn callback, void* user_data);

  // Close the view; its CLOSED event follows (maybe after this returns).
  // False for an unknown id. Closing a window closes its views. Any thread.
  bool (*webview_close)(void* backend_data, uint32_t webview_id);

  // Stacking among the web views of one window (they all draw above the
  // window's page): a higher `z_order` is above a lower one, equal ones keep
  // their creation order. A new view gets one more than the highest of its
  // window, so it starts on top; RAISE / LOWER (webview_command) give one
  // more than the highest / one less than the lowest. False for an unknown id
  // and where LAUFEY_WEBVIEW_CAP_Z_ORDER is not reported. Any thread.
  bool (*webview_set_z_order)(void* backend_data, uint32_t webview_id,
                              int32_t z_order);

  // Page zoom (LAUFEY_WEBVIEW_CAP_ZOOM): `factor` 0.25..5 (1 = 100%).
  // set: false for an unknown id or value. get: the factor, 0 for an unknown
  // id. Any thread.
  bool (*webview_set_zoom)(void* backend_data, uint32_t webview_id,
                           double factor);
  double (*webview_get_zoom)(void* backend_data, uint32_t webview_id);

  // Find in page (LAUFEY_WEBVIEW_CAP_FIND): highlights the next / previous
  // (LAUFEY_WEBVIEW_FIND_FORWARD) match of `text` (non-empty UTF-8; MATCH_CASE
  // for case-sensitive), the same text again moving on; a FIND_RESULT event
  // reports the count. stop_find clears the highlight. Any thread.
  bool (*webview_find)(void* backend_data, uint32_t webview_id,
                       const char* text, uint32_t flags);
  bool (*webview_stop_find)(void* backend_data, uint32_t webview_id);

  // Open the engine's developer tools for the view
  // (LAUFEY_WEBVIEW_CAP_DEVTOOLS): OK, NOT_ALLOWED (the app's DevTools are
  // off: launch config "inspectable": false / LAUFEY_INSPECTABLE=0), CLOSED,
  // UNSUPPORTED. Any thread.
  int32_t (*webview_open_devtools)(void* backend_data, uint32_t webview_id);

  // Print the view's page with the OS print dialog (LAUFEY_WEBVIEW_CAP_PRINT).
  // False for an unknown id. Any thread.
  bool (*webview_print)(void* backend_data, uint32_t webview_id);

  // Replace the view's "forwardKeys" (`keys_json`: a JSON array of
  // accelerator strings, as in create_webview; [] clears them). False for an
  // unknown id, invalid keys, or where LAUFEY_WEBVIEW_CAP_FORWARD_KEYS is not
  // reported. Any thread.
  bool (*webview_set_forward_keys)(void* backend_data, uint32_t webview_id,
                                   const char* keys_json);

  // --- Web view downloads and permission requests (API >= 59) --------------
  //
  // Decide or control download `download_id` (a DOWNLOAD event's "id") of a
  // view created with "downloads": "app": LAUFEY_WEBVIEW_DOWNLOAD_*. `path`
  // is read only for SAVE (UTF-8, absolute; NULL otherwise). Returns OK,
  // CLOSED (unknown view), INVALID (unknown or finished download, an action
  // its state does not take, a bad path) or UNSUPPORTED (PAUSE / RESUME
  // without LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE, or no
  // LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS). The download's next DOWNLOAD event
  // reports the result. Any thread. NULL on Winit.
  int32_t (*webview_download_control)(void* backend_data, uint32_t webview_id,
                                      uint32_t download_id, int32_t action,
                                      const char* path);

  // Answer permission request `request_id` (a PERMISSION_REQUEST event's
  // "id") of a view created with "permissions": "app": allow or refuse
  // everything it asked for. Returns OK, CLOSED (unknown view), INVALID
  // (unknown, answered or cancelled request) or UNSUPPORTED. An allowed
  // capture still needs the OS's own consent for the app (the macOS camera
  // / microphone prompt and usage strings, as for the window's page). Any
  // thread. NULL on Winit.
  int32_t (*webview_permission_respond)(void* backend_data, uint32_t webview_id,
                                        uint32_t request_id, bool allow);

  // --- Menu read-back (API >= 59) -------------------------------------------
  //
  // Read a menu back from the native menu objects the OS shows
  // (LAUFEY_MENU_CAP_SNAPSHOT), for self-tests: what set_application_menu /
  // set_app_menu / set_dock_menu ended up as, including the items laufey or
  // the OS added (the macOS Edit submenu, Close Window). `kind` is
  // LAUFEY_MENU_KIND_*, `id` the window for APPLICATION.
  // Returns a JSON array of items, each
  //   {"type": "item" | "submenu" | "separator", "label": string,
  //    "id"?: string (a custom item's id), "role"?: string (an item laufey
  //    built from a role), "enabled": bool, "checked": bool,
  //    "visible": bool, "accelerator"?: string (the canonical form:
  //    "Ctrl+Alt+Shift+Super+<Key>" with the modifiers present; Command is
  //    "Super"), "submenu"?: [items]}
  // or NULL when there is no such menu, the kind is unknown or the backend
  // has no read-back. Free with string_free. Any thread (it waits for the UI
  // thread). NULL on Winit.
  char* (*menu_snapshot)(void* backend_data, int32_t kind, uint32_t id);

  // --- Window stacking and the pointer (API >= 60) ---------------------------
  //
  // The app's windows as the OS stacks them now, front to back
  // (LAUFEY_WINDOW_CAP_Z_ORDER): fills up to `capacity` ids of `out` and
  // returns how many there are (which may be more than `capacity`: call again
  // with a bigger buffer). `out` may be NULL when `capacity` is 0. Only
  // windows that are on screen are listed: not a hidden or minimized one, nor
  // one on another Space / virtual desktop / workspace. Child web views are
  // not windows and never listed. 0 where the capability is not reported (a
  // Wayland session, where no client can see the stacking order; Winit). Any
  // thread (it waits for the UI thread).
  size_t (*get_window_z_order)(void* backend_data, uint32_t* out,
                               size_t capacity);

  // Where the pointer is, which buttons are held and which of the app's
  // windows is under it (LAUFEY_WINDOW_CAP_POINTER_STATE), asked of the OS at
  // the call: it answers while the pointer is outside every window of the
  // app and during a drag another window started, which is what a drag
  // between two windows needs. Poll it for the length of a gesture (once per
  // frame is cheap); it is not an event source. Returns false, leaving `out`
  // untouched, where the capability is not reported (a Wayland session, where
  // a client learns the pointer's position only inside its own surfaces;
  // Winit). Any thread (it waits for the UI thread).
  bool (*get_pointer_state)(void* backend_data, laufey_pointer_state_t* out);

  // --- Dock progress (API >= 61) ---------------------------------------------
  //
  // A progress bar on the app's dock / taskbar icon, app-scoped like the
  // badge and kept with no window open. `state` is LAUFEY_DOCK_PROGRESS_*;
  // `progress` is 0..1 (clamped; NaN reads as 0) and ignored for NONE and
  // INDETERMINATE. An unknown state removes the bar. macOS: the Dock tile
  // draws the app icon with a bar along its bottom (red for ERROR, yellow
  // for PAUSED, a moving segment for INDETERMINATE); the badge stays on top.
  // Windows: ITaskbarList3 SetProgressState / SetProgressValue on the
  // taskbar button of every top-level window; a window created later gets
  // the current state once its button exists. Linux: the launcher's
  // `progress` / `progress-visible` (com.canonical.Unity.LauncherEntry, where
  // a dock reads it, as for the badge; no colours, and INDETERMINATE hides
  // the bar). platform_features' `progress` says which applies. Any thread.
  // NULL on Winit.
  void (*set_dock_progress)(void* backend_data, double progress, int state);

  // --- Backdrop options (API >= 62) ------------------------------------------
  //
  // set_window_backdrop with options; it replaces the window's whole backdrop
  // setup, so a call without them (state FOLLOWS_WINDOW, radius < 0) undoes
  // an earlier call's. `vibrancy_state` is LAUFEY_VIBRANCY_STATE_* and applies
  // to LAUFEY_BACKDROP_VIBRANCY only (an unknown value is FOLLOWS_WINDOW).
  // `corner_radius` is in points: negative or NaN leaves the corners as the
  // OS draws them; 0 or more rounds them (0: square).
  //   macOS (WKWebView, LAUFEY_BACKDROP_VIBRANCY): the effect view's
  //     maskImage is a resizable rounded rectangle and the web view's layer
  //     is rounded and clipped to the same radius, clamped to half the
  //     window's shorter side when applied; the window's shadow follows the
  //     shape. LAUFEY_BACKDROP_NONE removes both.
  //   Windows 11 (WebView2): DWMWA_WINDOW_CORNER_PREFERENCE, any backdrop:
  //     0 square, under 6 small round, 6 or more round, negative the
  //     default. Not the exact radius, so no CORNER_RADIUS capability.
  //   Elsewhere the options are ignored (the backdrop is still applied).
  // LAUFEY_WINDOW_CAP_VIBRANCY_STATE and _BACKDROP_CORNER_RADIUS say where
  // they are honoured exactly. Returns what set_window_backdrop would. NULL on
  // Winit; a caller facing a backend without it (API < 62) calls
  // set_window_backdrop and drops the options, as the capi does.
  bool (*set_window_backdrop_ex)(void* backend_data, uint32_t window_id,
                                 int backdrop, int material, int vibrancy_state,
                                 double corner_radius);

  // --- WebAuthn provider (API >= 63) -----------------------------------------
  //
  // Registers the app's WebAuthn provider (`handler` NULL removes it; a
  // ceremony it hasn't answered then fails with NotAllowedError). `flags`:
  // LAUFEY_WEBAUTHN_PROVIDER_*. Pages loaded after the call see it. Without
  // a provider, ceremonies go to the backend's own authenticators (WebKitGTK:
  // security keys, LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY; WKWebView and
  // WebView2: the engine's own WebAuthn until a provider is first
  // registered, the OS passkey API after). Any thread.
  // LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER says where it works; NULL elsewhere.
  void (*set_webauthn_provider)(void* backend_data,
                                laufey_webauthn_provider_fn handler,
                                void* user_data, uint32_t flags);
  // Answers REQUEST `id` once: {"type":"credential","credential":{...}},
  // {"type":"error","name":"<DOMException>"} or {"type":"fallthrough"}
  // (docs/webviews.md). LAUFEY_WEBVIEW_OK; LAUFEY_WEBVIEW_INVALID for an
  // unknown (answered, cancelled) id or a document that isn't a JSON object.
  // A credential that fails the backend's checks reaches the page as
  // NotAllowedError. Any thread. NULL where set_webauthn_provider is.
  int32_t (*webauthn_provider_respond)(void* backend_data, uint64_t id,
                                       const char* response_json);

  // --- Platform authenticator: user verification and keys (API >= 64) -------
  //
  // The OS verifying the user and P-256 signing keys the OS holds, for an
  // app that is the authenticator behind its WebAuthn provider (or any other
  // signer). See docs/webviews.md ("Being the authenticator"). The WebView
  // backend on macOS, Windows and Linux; NULL on CEF, Winit and iOS.
  //
  // What exists here (LAUFEY_AUTHENTICATOR_CAP_*). Asks the OS (macOS: a
  // LocalAuthentication evaluation check and an ephemeral Secure Enclave
  // key, once; Windows: Windows Hello's availability, the TPM provider;
  // Linux: the system bus): may block for up to a few seconds, so never on
  // the UI thread. `*reason` (may be NULL; string_free) says why user
  // verification or hardware keys are missing.
  uint32_t (*authenticator_capabilities)(void* backend_data, char** reason);
  // Asks the OS to verify the user, with `reason` (UTF-8, non-empty) shown
  // in its prompt: macOS LocalAuthentication's device-owner authentication
  // (Touch ID, a paired watch or the account password; the system's own
  // panel, not owned by a window), Windows Hello's UserConsentVerifier owned
  // by `window_id`'s window (0: the app's foreground or first visible
  // window), Linux polkit's CheckAuthorization of `polkit_action` (an action
  // the app installs, `auth_self` for the active session; the reason goes as
  // polkit.message, which the agent shows where polkit allows) with the
  // session's authentication agent. `polkit_action` is ignored elsewhere and
  // may be NULL; on Linux without it the answer is UNAVAILABLE. Gives up
  // after `timeout_ms` (0: 120 s; at most 600 s), dismissing the prompt
  // where the OS can, with CANCELLED. `callback` runs EXACTLY ONCE on any
  // thread (synchronously for bad arguments, on a worker thread otherwise).
  // Any thread; a NULL callback makes it a no-op.
  void (*verify_user)(void* backend_data, uint32_t window_id,
                      const char* reason, const char* polkit_action,
                      uint32_t timeout_ms, laufey_user_verification_fn callback,
                      void* user_data);
  // Keys: `tag` names a key within this app (1..LAUFEY_KEY_MAX_TAG_BYTES of
  // A-Z a-z 0-9 . _ -; the app id keeps apps apart). A key's document:
  //   {"tag","protection":"secure-enclave"|"tpm"|"software",
  //    "userVerification":"none"|"os"|"app","algorithm":-7,
  //    "publicKey":<SEC1 uncompressed point>,"cosePublicKey":<COSE_Key>}
  // binary members unpadded base64url. "os": the OS refuses the key without
  // the user verified; "app": laufey verifies the user (verify_user) before
  // each signature. The private key stays in the OS facility: a Secure
  // Enclave or TPM key never leaves it; a software key (the Keychain, the
  // Windows Software Key Storage Provider, on Linux the scalar sealed in the
  // Secret Service, the secure store, and handled in this process only while
  // it signs) is kept from other apps, not from the app that made it (macOS's
  // login keychain hands that app its bytes). Pass LAUFEY_KEY_HARDWARE_ONLY
  // for a key that never leaves. Each call BLOCKS (Linux: on the Secret
  // Service, at most about 20 s; key_sign: also on the user) and must not be
  // made on the UI thread. Strings out are freed with string_free; out pointers
  // may be NULL. LAUFEY_KEY_* statuses; `*reason` says why for anything but OK.
  //
  // Makes a key: LAUFEY_KEY_* flags. Secure Enclave or TPM when present,
  // else software (reported as such), unless LAUFEY_KEY_HARDWARE_ONLY.
  // EXISTS when the tag is taken.
  int32_t (*key_create)(void* backend_data, const char* tag, uint32_t flags,
                        char** key_json, char** reason);
  // Signs `data_b64url` (base64url, 1..LAUFEY_KEY_MAX_SIGN_BYTES decoded
  // bytes; WebAuthn: authenticatorData || clientDataHash): ECDSA P-256 over
  // SHA-256(data), as LAUFEY_KEY_SIGNATURE_DER or _RAW, base64url. A key
  // needing user verification asks for it first with `prompt` (and, on
  // Linux, `polkit_action`), within `timeout_ms` (0: 120 s): CANCELLED when
  // the user doesn't verify.
  int32_t (*key_sign)(void* backend_data, uint32_t window_id, const char* tag,
                      const char* data_b64url, uint32_t format,
                      const char* prompt, const char* polkit_action,
                      uint32_t timeout_ms, char** signature_b64url,
                      char** reason);
  // The key's document (NOT_FOUND without one).
  int32_t (*key_get)(void* backend_data, const char* tag, char** key_json,
                     char** reason);
  // Deletes the key for good (NOT_FOUND without one).
  int32_t (*key_delete)(void* backend_data, const char* tag, char** reason);
  // The app's keys whose tag starts with `tag_prefix` (NULL or "": all), as
  // a JSON array of key documents sorted by tag.
  int32_t (*key_list)(void* backend_data, const char* tag_prefix,
                      char** keys_json, char** reason);

  // --- Default browser (API >= 65) -------------------------------------------
  //
  // Whether the app is the default web browser, as a JSON object in
  // `*json_out` (freed with string_free; may be NULL):
  //   {"isDefault": bool,          // the default for both http and https
  //    "canSet": bool,             // set_default_browser can make it so
  //    "reason": string,           // why canSet is false (absent otherwise)
  //    "schemes": {"http": bool, "https": bool}}
  // macOS: NSWorkspace's URLForApplicationToOpenURL (LaunchServices) for an
  //   http and an https URL, compared with the running bundle; canSet needs
  //   an app bundle whose Info.plist lists http and https in
  //   CFBundleURLTypes and public.html in CFBundleDocumentTypes.
  // Windows: IApplicationAssociationRegistration::QueryCurrentDefault
  //   (AT_URLPROTOCOL) compared with the ProgID the app's registration
  //   (RegisteredApplications\<app id> → Capabilities\URLAssociations)
  //   names; canSet is always false (only the user chooses on Windows 10
  //   and 11; set_default_browser opens Settings).
  // Linux: `xdg-settings get default-web-browser` and `xdg-settings get
  //   default-url-scheme-handler http|https` against <app id>.desktop;
  //   canSet needs xdg-settings and that entry installed with
  //   x-scheme-handler/http, x-scheme-handler/https and text/html in its
  //   MimeType.
  // LAUFEY_DEFAULT_BROWSER_OK when it was read (`*json_out` is written
  // whatever the result: FAILED carries "reason"). May block briefly (it
  // asks LaunchServices, COM, or runs xdg-settings, at most about 5 s), so
  // not on the UI thread. The WebView and CEF backends on macOS, Windows and
  // Linux; NULL on Winit and iOS.
  int32_t (*default_browser_status)(void* backend_data, char** json_out);
  // Asks to make the app the default web browser (http and https).
  // macOS 12+: NSWorkspace setDefaultApplicationAtURL:toOpenURLsWithScheme:
  //   for http, then https where it didn't follow; the system asks the user
  //   to confirm (DECLINED when they keep the other browser). Earlier
  //   macOS: LSSetDefaultHandlerForURLScheme.
  // Windows: opens Settings > Default apps at the app
  //   (ms-settings:defaultapps?registeredAppUser=<app id>, or
  //   registeredAppMachine for a per-machine install), else
  //   IApplicationAssociationRegistrationUI::LaunchAdvancedAssociationUI:
  //   SETTINGS_OPENED; the user picks the browser there.
  // Linux: `xdg-settings set default-web-browser <app id>.desktop` (no
  //   confirmation).
  // Already the default: OK at once. NOT_SUPPORTED when status's canSet is
  // false (except on Windows, where Settings still opens for a registered
  // app). `done` runs EXACTLY ONCE, on a worker thread, never before
  // set_default_browser returns. Returns LAUFEY_DEFAULT_BROWSER_OK; FAILED
  // (and nothing happens) for a NULL `done`. Any thread.
  int32_t (*set_default_browser)(void* backend_data,
                                 laufey_default_browser_fn done,
                                 void* user_data);
  // --- Clearing a partition's browsing data (API >= 65) --------------------
  //
  // Clears the LAUFEY_WEBVIEW_CLEAR_* `kinds` of web view partition
  // `partition` (create_webview's name; NULL or "" is the default,
  // "webview:default"), whether or not a view of it is open: a persistent
  // partition with no live view is cleared on disk where the engine allows;
  // an ephemeral one that holds nothing has nothing to clear. `since_ms` > 0
  // clears only what was stored or changed at or after that time
  // (milliseconds since the UNIX epoch); 0 clears everything. The views of
  // the partition keep their pages and back / forward lists: a reload sees
  // the cleared state. Returns LAUFEY_WEBVIEW_OK when the clear started:
  // `done` then fires exactly once (maybe before this returns). Otherwise
  // `done` is never called: INVALID (`partition` not a valid name, `kinds` 0
  // or with unknown bits, `since_ms` < 0, `done` NULL) or UNSUPPORTED (no
  // web views here). A kind the engine stores but can't clear (for this
  // partition now, or for `since_ms`) is never reported as cleared: `done`
  // answers UNSUPPORTED with it in `unsupported_kinds`. Any thread.
  // LAUFEY_WEBVIEW_CAP_CLEAR_DATA says where it works (elsewhere it returns
  // UNSUPPORTED). NULL on Winit.
  int32_t (*webview_clear_data)(void* backend_data, const char* partition,
                                uint32_t kinds, int64_t since_ms,
                                laufey_webview_clear_data_fn done,
                                void* user_data);

  // --- Content blocking (API >= 66) ----------------------------------------
  //
  // Each entry point is NULL on Winit; where
  // LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING is not reported they return
  // LAUFEY_WEBVIEW_UNSUPPORTED (0 for webview_content_rule_actions). Any
  // thread.
  //
  // The LAUFEY_CONTENT_RULE_* actions this engine enforces (0: none). A list
  // using other actions still installs; webview_content_rules_add names them
  // in `unenforced_actions`.
  uint32_t (*webview_content_rule_actions)(void* backend_data);

  // Compiles `json` (UTF-8, a Safari content-blocker rule list, at most
  // LAUFEY_CONTENT_RULES_MAX_JSON_BYTES) and installs it as `identifier`
  // (1..64 characters of [A-Za-z0-9._:-], the first alphanumeric),
  // replacing the list installed under that identifier, if any (the views
  // and partitions using it switch to the new one). Installed lists live
  // until removed or the process ends. Returns LAUFEY_WEBVIEW_OK when the
  // compile started: `done` then fires exactly once (maybe before
  // this returns), after the list is applied wherever it is assigned. Otherwise
  // `done` is never called: INVALID (`identifier` not valid, `json` NULL or
  // longer than the limit, `done` NULL) or UNSUPPORTED.
  int32_t (*webview_content_rules_add)(void* backend_data,
                                       const char* identifier, const char* json,
                                       laufey_webview_content_rules_fn done,
                                       void* user_data);

  // Removes the list installed as `identifier` and takes it off every web
  // view and partition using it. Returns LAUFEY_WEBVIEW_OK when the removal
  // started: `done` fires exactly once (maybe before this returns). INVALID
  // (no list is installed as `identifier`, or `done` NULL) or UNSUPPORTED:
  // `done` is never called.
  int32_t (*webview_content_rules_remove)(void* backend_data,
                                          const char* identifier,
                                          laufey_webview_content_rules_fn done,
                                          void* user_data);

  // The lists web view `webview_id` applies, in order: the `count`
  // installed identifiers in `identifiers` (count 0: none), replacing what
  // it applied. `identifiers` NULL (with `count` 0): the view follows its
  // partition's lists again (webview_content_rules_set_partition), as a new
  // view does. A popup view ("allowPopups": "window") starts with its
  // opener's. The view's next requests and documents see the change (a page
  // already loaded keeps what it has until it reloads). LAUFEY_WEBVIEW_OK,
  // CLOSED (unknown view), INVALID (an identifier not installed, a duplicate,
  // more than LAUFEY_CONTENT_RULES_MAX_APPLIED) or UNSUPPORTED.
  int32_t (*webview_content_rules_set)(void* backend_data, uint32_t webview_id,
                                       const char* const* identifiers,
                                       size_t count);

  // The lists the web views of partition `partition` (create_webview's
  // name; NULL or "" is "webview:default") apply when they have none of
  // their own (webview_content_rules_set), now and when created later.
  // `count` 0: none. LAUFEY_WEBVIEW_OK, INVALID (a bad partition name, an
  // identifier not installed, a duplicate, more than
  // LAUFEY_CONTENT_RULES_MAX_APPLIED) or UNSUPPORTED.
  int32_t (*webview_content_rules_set_partition)(void* backend_data,
                                                 const char* partition,
                                                 const char* const* identifiers,
                                                 size_t count);

  // The sites web view `webview_id` allows (replacing the ones it had): on a
  // page whose top-level document's host is one of the `count` `hosts`, or a
  // subdomain of one, none of the view's rule lists act (no block, no
  // block-cookies, no css-display-none, no make-https); its other pages are
  // unchanged. Each host an ASCII domain (punycode for an IDN; upper case is
  // made lower; a leading "*." or "." is the same site). `hosts` NULL with
  // `count` 0, or `count` 0: none. A popup view starts with its opener's.
  // Takes effect from the view's next top-level navigation (a page already
  // loaded keeps what it has until it reloads); on WKWebView and WebKitGTK,
  // once WebKit compiled the lists for those sites, which happens off the
  // caller's thread (laufey appends an if-domain "ignore-previous-rules"
  // rule to each list and compiles that variant; until then the view keeps
  // its lists as they were). LAUFEY_WEBVIEW_OK, CLOSED (unknown view),
  // INVALID (a host that is not a domain, more than
  // LAUFEY_CONTENT_RULES_MAX_ALLOWED_SITES) or UNSUPPORTED.
  int32_t (*webview_content_rules_allow_sites)(void* backend_data,
                                               uint32_t webview_id,
                                               const char* const* hosts,
                                               size_t count);

  // The requests web view `webview_id`'s rule lists blocked since its last
  // top-level navigation started (the blocked navigation itself included):
  // >= 0, or -1 for an unknown view and where
  // LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKED_COUNT is not reported (WKWebView,
  // WebKitGTK: WebKit blocks with no per-request report).
  int64_t (*webview_content_rules_blocked_count)(void* backend_data,
                                                 uint32_t webview_id);

  // --- Autofill hook (API >= 67) ---------------------------------------------
  //
  // LAUFEY_AUTOFILL_CAP_* for this backend: WKWebView (macOS 11+) and
  // WebKitGTK (2.40+) report ISOLATED_WORLD with their frame bits; WebView2
  // and CEF report 0 for now (their entry points exist; the handler never
  // fires there). Any thread. NULL on Winit and iOS.
  uint32_t (*autofill_capabilities)(void* backend_data);
  // Registers the app's autofill handler (`handler` NULL removes it: the
  // events it hasn't answered are dropped, and pages get no answer). Pages
  // loaded after the first registration run the hook's script. Any thread.
  void (*set_autofill_handler)(void* backend_data, laufey_autofill_fn handler,
                               void* user_data);
  // Answers event `id` at most once: {"kind":"offer",...} to "form-found" /
  // "focus", {"kind":"fill","values":{...}} to "key-icon" / "pick" whose
  // "userActivation" is true, {"kind":"none"} to any of the four
  // (docs/webviews.md). LAUFEY_WEBVIEW_OK (the event is answered);
  // LAUFEY_WEBVIEW_INVALID for an id that isn't waiting (answered, dropped,
  // a "submit", unknown) or a malformed answer; LAUFEY_WEBVIEW_NOT_ALLOWED
  // for an answer the event can't take (values in an offer, a fill to
  // anything but a user's click): the event still waits. Any thread, also
  // from inside the handler. NULL where autofill_capabilities is.
  int32_t (*autofill_respond)(void* backend_data, uint64_t id,
                              const char* answer_json);

  // --- FedCM, the browser role (API >= 68) ---------------------------------
  //
  // Registers the app's FedCM handler (`handler` NULL removes it; a request
  // it hasn't answered then rejects NotAllowedError). Without a handler a
  // page's FedCM request rejects NotAllowedError before anything is fetched.
  // Any thread. See docs/webviews.md ("FedCM"). The WebView backend has the
  // entry points (fedcm_capabilities says where requests reach the handler:
  // WKWebView, WebKitGTK); NULL on CEF and Winit.
  void (*set_fedcm_handler)(void* backend_data, laufey_fedcm_handler_fn handler,
                            void* user_data);
  // Answers REQUEST `id` once:
  //   "choose":        {"accountId":"<one of the event's accounts>",
  //                     "disclosureTextShown"?: bool} | {"cancel":true}
  //   "signin-needed": {"retry":true} (fetch the accounts again, once) |
  //                    {"cancel":true}
  // A cancel rejects the page's promise with NotAllowedError.
  // LAUFEY_WEBVIEW_OK; LAUFEY_WEBVIEW_INVALID for an unknown (answered,
  // cancelled) id, a document that isn't a JSON object, or an answer the
  // request doesn't take (an account id it didn't offer, retry on a chooser):
  // the request then stays pending. Any thread. NULL where set_fedcm_handler
  // is.
  int32_t (*fedcm_respond)(void* backend_data, uint64_t id,
                           const char* answer_json);
  // Where FedCM runs here: LAUFEY_FEDCM_UNSUPPORTED, _ISOLATED or
  // _MAIN_WORLD. Any thread. NULL means unsupported.
  uint32_t (*fedcm_capabilities)(void* backend_data);

  // --- Browser WebView capabilities (API >= 69) ------------------------------
  //
  // Extended capability bits (LAUFEY_WEBVIEW_CAP_EX_*). Any thread. NULL means
  // 0 (none supported).
  uint32_t (*webview_capabilities_ex)(void* backend_data);

  // Loads a local file:// URL into web view `webview_id`, restricting file://
  // access to `read_access_url` (which must be a file:// URL equal to
  // `file_url` or an ancestor directory of it). Navigating away to http(s)
  // clears the file:// scope. LAUFEY_WEBVIEW_OK, CLOSED, INVALID,
  // NOT_ALLOWED_URL or UNSUPPORTED.
  int32_t (*webview_load_file)(void* backend_data, uint32_t webview_id,
                               const char* file_url,
                               const char* read_access_url);

  // Queries the current security / TLS state of web view `webview_id`.
  // `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and JSON matching
  // SECURITY_CHANGED, or an error status.
  int32_t (*webview_get_security_info)(void* backend_data, uint32_t webview_id,
                                       laufey_webview_eval_fn callback,
                                       void* user_data);

  // Answers a pending CERT_ERROR "requested" event `request_id` on
  // `webview_id`: `allow != 0` permits the load (for this host/certificate),
  // `allow == 0` cancels it. Fail-closed on close/navigation/timeout.
  // LAUFEY_WEBVIEW_OK, CLOSED, INVALID or UNSUPPORTED.
  int32_t (*webview_cert_error_respond)(void* backend_data, uint32_t webview_id,
                                        uint64_t request_id, int32_t allow);

  // Terminates the web content / renderer process of web view `webview_id`
  // (for hung-process "Kill page" recovery). Emits PROCESS_TERMINATED with
  // reason "killed" when the engine notifies termination. LAUFEY_WEBVIEW_OK,
  // CLOSED, FAILED or UNSUPPORTED.
  int32_t (*webview_terminate_process)(void* backend_data, uint32_t webview_id);

  // Queries process info (PID / resident memory bytes) for web view
  // `webview_id`. `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and
  // JSON {"pid"?: number, "memoryBytes"?: number}, or an error status.
  int32_t (*webview_get_process_info)(void* backend_data, uint32_t webview_id,
                                      laufey_webview_eval_fn callback,
                                      void* user_data);

  // Sets the privacy policy for partition `partition` (NULL or "" is
  // "webview:default"). `policy_json`: {"blockThirdPartyCookies"?: bool,
  // "globalPrivacyControl"?: bool}. Applied to existing and future views in
  // the partition. `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and
  // "{}" (or an error status).
  int32_t (*webview_set_privacy_policy)(void* backend_data,
                                        const char* partition,
                                        const char* policy_json,
                                        laufey_webview_eval_fn callback,
                                        void* user_data);

  // Toggles runtime DevTools / Web Inspector availability on web view
  // `webview_id` independently of the app shell's launch inspectability.
  // LAUFEY_WEBVIEW_OK, CLOSED or UNSUPPORTED.
  int32_t (*webview_set_inspectable)(void* backend_data, uint32_t webview_id,
                                     int32_t inspectable);

  // Returns 1 if web view `webview_id` is currently inspectable, 0 if not, or
  // -1 if the view is closed / unknown / unsupported.
  int32_t (*webview_is_inspectable)(void* backend_data, uint32_t webview_id);

  // Renders web view `webview_id`'s current page to PDF bytes. `options_json`
  // (may be NULL or "{}"): {"landscape"?: bool, "printBackground"?: bool,
  // "scale"?: number, "paperWidthIn"?: number, "paperHeightIn"?: number,
  // "marginTopIn"?: number, "marginBottomIn"?: number,
  // "marginLeftIn"?: number, "marginRightIn"?: number, "pageRanges"?: string}.
  // `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and raw PDF bytes.
  int32_t (*webview_print_to_pdf)(void* backend_data, uint32_t webview_id,
                                  const char* options_json,
                                  laufey_webview_capture_fn callback,
                                  void* user_data);

  // --- OS-attached child windows (API >= 70) ---------------------------------
  //
  // Creates a new window attached to `parent_window_id` as an OS child / owned
  // window ordered immediately above the parent
  // (LAUFEY_WINDOW_CAP_CHILD_WINDOW). `flags` is the same LAUFEY_WINDOW_FLAG_*
  // bitmask as create_window_ex. Returns the new window's ID (> 0), or 0 if
  // `parent_window_id` is unknown / closed or child windows are unsupported on
  // this backend.
  uint32_t (*create_child_window)(void* backend_data, uint32_t parent_window_id,
                                  uint32_t flags);

  // --- WebView media, PiP & Now Playing (API >= 71) --------------------------
  //
  // Mutes or unmutes audio in web view `webview_id`. LAUFEY_WEBVIEW_OK, CLOSED,
  // or UNSUPPORTED.
  int32_t (*webview_set_muted)(void* backend_data, uint32_t webview_id,
                               int32_t muted);
  // Returns 1 if muted, 0 if unmuted, -1 if closed / unknown / unsupported.
  int32_t (*webview_is_muted)(void* backend_data, uint32_t webview_id);
  // Toggles Picture-in-Picture on web view `webview_id`. `callback` fires
  // EXACTLY ONCE with LAUFEY_WEBVIEW_OK and JSON {"pip": bool}, or an error
  // status.
  int32_t (*webview_toggle_pip)(void* backend_data, uint32_t webview_id,
                                laufey_webview_eval_fn callback,
                                void* user_data);
  // Queries current media state of web view `webview_id`. `callback` fires
  // EXACTLY ONCE with LAUFEY_WEBVIEW_OK and JSON matching MEDIA_STATE, or an
  // error status.
  int32_t (*webview_get_media_state)(void* backend_data, uint32_t webview_id,
                                     laufey_webview_eval_fn callback,
                                     void* user_data);

  // --- Native CDP passthrough (API >= 71) ------------------------------------
  //
  // Sends a Chrome DevTools Protocol command `method` with `params_json` (may
  // be NULL or "{}") to web view `webview_id` (WebView2 / CEF). `callback`
  // fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and result JSON (or error status
  // and error JSON/message).
  int32_t (*webview_cdp_send)(void* backend_data, uint32_t webview_id,
                              const char* method, const char* params_json,
                              laufey_webview_eval_fn callback, void* user_data);
  // Subscribes web view `webview_id` to native CDP event `event_name` (emits
  // LAUFEY_WEBVIEW_EVENT_CDP_EVENT). LAUFEY_WEBVIEW_OK, CLOSED, INVALID or
  // UNSUPPORTED.
  int32_t (*webview_cdp_subscribe)(void* backend_data, uint32_t webview_id,
                                   const char* event_name);
  // Unsubscribes web view `webview_id` from native CDP event `event_name`.
  int32_t (*webview_cdp_unsubscribe)(void* backend_data, uint32_t webview_id,
                                     const char* event_name);

  // --- Browser extensions per partition (API >= 71) --------------------------
  //
  // Loads an unpacked WebExtension directory at `path` into `partition` (NULL
  // or "" is "webview:default"). `callback` fires EXACTLY ONCE with
  // LAUFEY_WEBVIEW_OK and WebViewExtensionInfo JSON, or an error status.
  int32_t (*webview_extension_load)(void* backend_data, const char* partition,
                                    const char* path,
                                    laufey_webview_eval_fn callback,
                                    void* user_data);
  // Lists loaded extensions for `partition`. `callback` fires EXACTLY ONCE with
  // LAUFEY_WEBVIEW_OK and JSON array of WebViewExtensionInfo.
  int32_t (*webview_extension_list)(void* backend_data, const char* partition,
                                    laufey_webview_eval_fn callback,
                                    void* user_data);
  // Enables (`enabled != 0`) or disables an extension by `extension_id` in
  // `partition`. `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and "{}".
  int32_t (*webview_extension_set_enabled)(
      void* backend_data, const char* partition, const char* extension_id,
      int32_t enabled, laufey_webview_eval_fn callback, void* user_data);
  // Removes an extension by `extension_id` from `partition`. `callback` fires
  // EXACTLY ONCE with LAUFEY_WEBVIEW_OK and "{}".
  int32_t (*webview_extension_remove)(void* backend_data, const char* partition,
                                      const char* extension_id,
                                      laufey_webview_eval_fn callback,
                                      void* user_data);
  // Opens the action popup for `extension_id` anchored to `webview_id`.
  // LAUFEY_WEBVIEW_OK, CLOSED, INVALID or UNSUPPORTED.
  int32_t (*webview_extension_open_popup)(void* backend_data,
                                          const char* partition,
                                          const char* extension_id,
                                          uint32_t webview_id);
  // Answers a pending extension permission prompt `request_id`.
  int32_t (*webview_extension_respond_permission)(void* backend_data,
                                                  uint64_t request_id,
                                                  int32_t allow);

  // --- Native OS speech recognition (API >= 71) ------------------------------
  //
  // Starts live speech-to-text recognition. `lang` (BCP-47, may be NULL for
  // system default), `on_device_only != 0` requires on-device recognition,
  // `interim_results != 0` streams partial transcripts. Returns
  // LAUFEY_SPEECH_DONE (0) if started, LAUFEY_SPEECH_UNSUPPORTED or
  // LAUFEY_SPEECH_FAILED on immediate refusal. `callback` receives streaming
  // JSON events until stopped or ended.
  int32_t (*speech_recognition_start)(
      void* backend_data, const char* lang, int32_t on_device_only,
      int32_t interim_results, laufey_speech_recognition_event_fn callback,
      void* user_data);
  // Stops any active speech recognition session (no-op if none).
  void (*speech_recognition_stop)(void* backend_data);
  // Returns a heap-allocated UTF-8 JSON array of supported BCP-47 locale
  // strings (caller frees via free_string), or NULL if unsupported.
  char* (*speech_recognition_locales_json)(void* backend_data);

  // --- Tab suspension, capture_ex, cookies & Now Playing (API >= 72) ---------
  //
  // Suspends (`suspended != 0`) or resumes (`suspended == 0`) web view
  // `webview_id` to reclaim RAM while preserving scroll/form state. `callback`
  // fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and JSON {"suspended": bool}, or
  // an error status.
  int32_t (*webview_set_suspended)(void* backend_data, uint32_t webview_id,
                                   int32_t suspended,
                                   laufey_webview_eval_fn callback,
                                   void* user_data);
  // Returns 1 if suspended, 0 if active, -1 if closed / unknown / unsupported.
  int32_t (*webview_is_suspended)(void* backend_data, uint32_t webview_id);

  // Extended screenshot capture for web view `webview_id`. `options_json` (may
  // be NULL or "{}"): {"format"?: "png" | "jpeg", "quality"?: 0..100,
  // "scale"?: number, "fullPage"?: bool,
  // "clip"?: {"x": number, "y": number, "width": number, "height": number}}.
  // `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and encoded image
  // bytes, or an error status.
  int32_t (*webview_capture_ex)(void* backend_data, uint32_t webview_id,
                                const char* options_json,
                                laufey_webview_capture_fn callback,
                                void* user_data);

  // Lists cookies in `partition` (NULL or "" is "webview:default"), optionally
  // filtered to `domain` (NULL or "" returns all cookies in the partition).
  // `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and a JSON array of
  // {"name", "value", "domain", "path", "expires"?: number, "httpOnly": bool,
  // "secure": bool, "sameSite"?: "none"|"lax"|"strict", "session": bool}.
  int32_t (*webview_list_cookies)(void* backend_data, const char* partition,
                                  const char* domain,
                                  laufey_webview_eval_fn callback,
                                  void* user_data);

  // Deletes matching cookie(s) in `partition` (NULL or "" is
  // "webview:default"). `cookie_json`: {"name": string, "domain": string,
  // "path"?: string}. `callback` fires EXACTLY ONCE with LAUFEY_WEBVIEW_OK and
  // JSON {"deleted": number}, or an error status.
  int32_t (*webview_delete_cookie)(void* backend_data, const char* partition,
                                   const char* cookie_json,
                                   laufey_webview_eval_fn callback,
                                   void* user_data);

  // Updates OS Now Playing metadata / playback state for `webview_id` (making
  // it the active Now Playing target unless `metadata_json` is NULL or has
  // `"active": false`, which clears Now Playing if owned by this view).
  // `metadata_json`: {"title"?: string, "artist"?: string, "album"?: string,
  // "artwork"?: string, "playing"?: bool, "durationSec"?: number,
  // "positionSec"?: number, "canNext"?: bool, "canPrevious"?: bool,
  // "active"?: bool}.
  int32_t (*webview_set_now_playing)(void* backend_data, uint32_t webview_id,
                                     const char* metadata_json);

  // --- WebView media playback suspension (API >= 73) -------------------------
  //
  // Pauses all active media playback in web view `webview_id` without locking
  // future playback. Returns LAUFEY_WEBVIEW_OK, CLOSED, or UNSUPPORTED.
  int32_t (*webview_pause_all_media_playback)(void* backend_data,
                                              uint32_t webview_id);
  // Suspends (`suspended != 0`) or resumes (`suspended == 0`) all media
  // playback in web view `webview_id`. Returns LAUFEY_WEBVIEW_OK, CLOSED, or
  // UNSUPPORTED.
  int32_t (*webview_set_media_playback_suspended)(void* backend_data,
                                                  uint32_t webview_id,
                                                  int32_t suspended);

  // --- Qutty desktop ops: show inactive, app activation, programmatic
  //     downloads & OS accessibility settings (API >= 74) ---------------------
  //
  // Shows window `window_id` without activating the application or stealing
  // keyboard focus (LAUFEY_WINDOW_CAP_SHOW_INACTIVE).
  void (*show_window_inactive)(void* backend_data, uint32_t window_id);

  // Returns true if this application is currently the active / foreground
  // application (works even with zero windows open on macOS).
  bool (*is_app_active)(void* backend_data);

  // Registers a callback fired whenever the application's active state
  // transitions (`handler` NULL removes it). Any thread; callback fires on the
  // backend UI thread.
  void (*set_app_activation_handler)(void* backend_data,
                                     laufey_app_activation_fn handler,
                                     void* user_data);

  // Initiates a programmatic download of `url` (must be an http:// or https://
  // URL with a host) through top-level window `window_id`'s existing download
  // pipeline. `options_json` is optional (may be NULL or "{}"). Returns
  // LAUFEY_WEBVIEW_OK, LAUFEY_WEBVIEW_NO_WINDOW, LAUFEY_WEBVIEW_INVALID,
  // LAUFEY_WEBVIEW_NOT_ALLOWED_URL, or LAUFEY_WEBVIEW_UNSUPPORTED.
  int32_t (*window_download_url)(void* backend_data, uint32_t window_id,
                                 const char* url, const char* options_json);

  // Initiates a programmatic download of `url` (must be an http:// or https://
  // URL with a host) through child web view `webview_id`'s existing download
  // pipeline (LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL). `options_json` is optional
  // (may be NULL or "{}"). Returns LAUFEY_WEBVIEW_OK, LAUFEY_WEBVIEW_CLOSED,
  // LAUFEY_WEBVIEW_INVALID, LAUFEY_WEBVIEW_NOT_ALLOWED_URL, or
  // LAUFEY_WEBVIEW_UNSUPPORTED.
  int32_t (*webview_download_url)(void* backend_data, uint32_t webview_id,
                                  const char* url, const char* options_json);

  // Reads the OS accessibility settings into `*json_out` (caller frees with
  // string_free):
  // {"reduceMotion":bool,"highContrast":bool,"invertedColors":bool,
  //  "reduceTransparency":bool,"screenReader":bool}.
  // Returns true on success, false if `json_out` is NULL or unsupported.
  bool (*get_accessibility_settings)(void* backend_data, char** json_out);

  // Registers a callback fired when OS accessibility settings change (`handler`
  // NULL removes it). Any thread; callback receives the same JSON shape as
  // get_accessibility_settings.
  void (*set_accessibility_handler)(void* backend_data,
                                    laufey_accessibility_fn handler,
                                    void* user_data);
};

#ifdef __cplusplus
}
#endif

#endif  // LAUFEY_H
