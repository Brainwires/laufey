// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Window state, size constraints, screens, title bar / backdrop and app
// lifetime (API 38). See docs/window-management.md.
//
// The portable part (window_state.cc) is the bookkeeping every CEF and
// WebView backend shares: the last reported state of each window (so the
// state handler fires once per real change, whatever OS signal noticed it),
// the size constraints the embedder set (so set_window_size can clamp to them
// on every OS), the bounds a window returns to when it leaves the maximized /
// minimized / fullscreen state, the display-changed handler, and whether the
// event loop ends with the last window. The per-OS parts work on native
// handles so the WebView and CEF backends of one OS share them:
// window_mac.mm (NSWindow) and window_win.cc (HWND).

#ifndef LAUFEY_WINDOW_H_
#define LAUFEY_WINDOW_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "laufey.h"

namespace laufey_common {

// --- Window state -----------------------------------------------------------

// Registers the embedder's window-state handler (NULL clears it).
void SetWindowStateHandler(laufey_window_state_fn handler, void* user_data);

// Records `state` (LAUFEY_WINDOW_STATE_* bits) as the window's current state
// and, if it differs from the last one recorded, calls the handler with the
// old and new state. The first report of a window only records it (a window
// is born normal; a first report that is not 0 is a change from 0). Returns
// true if the handler was due. Call it from the UI thread, from whichever OS
// signals can reveal a change; duplicates are dropped here.
bool ReportWindowState(uint32_t window_id, uint32_t state);

// The state last recorded for the window (0 if none).
uint32_t LastReportedWindowState(uint32_t window_id);

// Drops everything recorded for a window (state, constraints, bounds). Call
// it when the window is destroyed.
void ForgetWindow(uint32_t window_id);

// --- Size constraints -------------------------------------------------------

struct SizeConstraints {
  int min_width = 0;  // 0: no constraint on that axis
  int min_height = 0;
  int max_width = 0;
  int max_height = 0;
};

// Stores the constraints for a window after normalizing them: negative values
// become 0, and a maximum below the minimum on an axis is raised to it.
// Returns the normalized constraints.
SizeConstraints SetSizeConstraints(uint32_t window_id, int min_width,
                                   int min_height, int max_width,
                                   int max_height);
SizeConstraints GetSizeConstraints(uint32_t window_id);

// Clamps a requested size to the window's constraints. Returns true if the
// size was changed.
bool ClampSize(const SizeConstraints& c, int* width, int* height);
bool ClampSizeForWindow(uint32_t window_id, int* width, int* height);

// --- Normal bounds ----------------------------------------------------------
//
// The bounds a window returns to when it leaves the maximized, minimized or
// fullscreen state. Backends that can't ask the OS (macOS, GTK, CEF) feed
// every observed geometry here; geometry seen while the window is normal is a
// candidate that becomes the normal bounds once it has been stable for
// kNormalBoundsSettleMs, so the intermediate frames of a zoom animation (which
// macOS reports while the window still looks normal) never replace the frame
// the window had before.

constexpr int64_t kNormalBoundsSettleMs = 300;

struct Bounds {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

// Records geometry observed at `now_ms` (any monotonic clock, in ms).
// `is_normal` is whether the window is neither maximized, minimized nor
// fullscreen right now.
void NoteWindowGeometry(uint32_t window_id, const Bounds& bounds,
                        bool is_normal, int64_t now_ms);

// Commits geometry that must be taken as normal right away, such as the
// frame of a window that is about to enter fullscreen (macOS announces it
// before the frame changes).
void CommitNormalBounds(uint32_t window_id, const Bounds& bounds);

// Called when the window leaves the normal state at `now_ms`: a candidate
// older than kNormalBoundsSettleMs is committed, a younger one (an animation
// frame) is dropped.
void NoteWindowLeftNormal(uint32_t window_id, int64_t now_ms);

// The committed normal bounds. Returns false if none was recorded yet.
bool GetCommittedNormalBounds(uint32_t window_id, Bounds* out);

// Milliseconds on a monotonic clock, for the functions above.
int64_t MonotonicMs();

// --- Screens ----------------------------------------------------------------

// Copies `screens` into `out` (up to `capacity`) and returns the count, the
// get_screens contract.
size_t CopyScreens(const std::vector<laufey_screen_t>& screens,
                   laufey_screen_t* out, size_t capacity);

// The id of the screen that overlaps `bounds` the most (the nearest one when
// none overlaps); 0 for an empty list.
int64_t ScreenForBounds(const std::vector<laufey_screen_t>& screens,
                        const Bounds& bounds);

// Stable 64-bit FNV-1a hash of a byte string, for display ids built from a
// device name. Never 0.
int64_t HashDisplayName(const char* data, size_t len);

// Registers the display-changed handler (NULL clears it).
void SetDisplayChangedHandler(laufey_display_changed_fn handler,
                              void* user_data);
// Calls the handler, if any.
void NotifyDisplayChanged();

// --- App lifetime -----------------------------------------------------------

void SetQuitOnLastWindowClosed(bool quit);
bool QuitOnLastWindowClosed();
// Set by quit(): the loop must end even with keep-alive on.
void MarkQuitting();
bool IsQuitting();
// Whether closing the last window should end the event loop now: quitting,
// or keep-alive off. (macOS backends also keep an Accessory-policy app
// alive; see ShouldQuitAfterLastWindowMac.)
bool ShouldEndLoopAfterLastWindow();
// Set when the host's loop is ending (CEF's LaufeyQuitMainLoop) or has ended
// (UiLoopEnded).
void MarkUiLoopEnding();
// Whether a new window must be refused: the app is quitting or the loop is
// ending. A window opened then would outlive the loop, and on CEF reach
// CefShutdown still open (laufey_cef_window_drain.h).
bool NewWindowsRefused();
// Set by exit_app (API 46), with MarkQuitting: the app asked to end with
// `code`. The host makes it the process's exit code once the loop has ended
// and the engine has shut down, and doesn't wait for the runtime thread,
// which may never return (an exit() that blocks for good, as Deno.exit()).
// The first request's code wins.
void MarkExitRequested(int code);
bool ExitRequested();
// The code exit_app asked for, else 0.
int RequestedExitCode();

#if defined(_WIN32) || defined(__APPLE__)
// Ends this process with `code` after flushing the host's stdout and stderr,
// without running a static destructor or atexit callback.
//
// Windows: through TerminateProcess, so no DLL_PROCESS_DETACH runs either.
// ExitProcess runs them all after it has ended the other threads, and one of
// them can wait for good on a COM call into an apartment whose thread is
// already gone (Windows.Media.dll's exit-time cleanup in a CEF browser
// process; see docs/backends.md, "How an app ends").
//
// macOS (the CEF host): through _exit. exit() runs the static destructors and
// atexit callbacks of the host and of the CEF framework while threads CEF
// leaves behind after CefShutdown may still run.
//
// Call it only once everything that must persist has been written: after
// CefShutdown (and the wait for its helpers), or after the WebView2
// controllers are released.
[[noreturn]] void EndProcess(int code);
#endif

#if defined(__linux__)
// --- Linux, GTK 3 and GTK 4 (window_linux.cc). GTK thread. ------------------

// `gtk_window` is a GtkWindow*.
// A vertical box (a GtkWidget*: a GtkBox in GTK 3, a widget with a column
// layout of its own in GTK 4; fill it with laufey_gtk::BoxAppend /
// BoxPrepend / BoxRemove) for a window's content whose natural size is its
// minimum size. WebKitWebView's natural height is its page's content
// height, and GTK sizes a non-resizable window to its natural size, so a page
// taller than the window grew it (a 360x480 tray panel opened 360x504); in this
// box the window keeps the size it is given.
void* LinuxNewContentBox();
// GTK 4 only (GTK 3 reports sizes with "configure-event"): `on_size` runs
// with the box's width and height each time GTK allocates it, which is the
// window's content size (laufey_gtk::WindowContentSize). One callback per
// box; it is dropped with the box.
void LinuxContentBoxOnSize(void* content_box,
                           std::function<void(int, int)> on_size);
// Resizes the window's content to w x h. The default size moves with it:
// GTK3 holds a non-resizable window at max(default size, requested size) and
// drops gtk_window_resize, so a window created at 800x600 stayed that size
// once it was made non-resizable, whatever size was asked for afterwards.
// (GTK 4 has only the default size, which resizes a window on screen too.)
void LinuxResizeWindow(void* gtk_window, int width, int height);
// gtk_window_set_resizable, keeping the window's current size when it stops
// being resizable (else it snaps to its default size).
void LinuxSetResizable(void* gtk_window, bool resizable);
// For a frameless (undecorated) window, before it is realized: on Wayland,
// announce client-side decorations once it is realized, so a compositor that
// decorates by default (KWin's server-decoration protocol) draws no title bar
// or frame. GTK3 announces them only for a window it decorates itself. Not
// for a layer surface. Nothing on X11.
void LinuxWatchFramelessDecorations(void* gtk_window);
// GTK_MODULES for a GTK3 process about to open a Wayland display
// (`wayland_display` is WAYLAND_DISPLAY, `gdk_backend` GDK_BACKEND, either
// NULL when unset): `gtk_modules` without "appmenu-gtk-module". That module
// (in Ubuntu's GNOME session environment) exports a window's menu bar for an
// X11 global menu; on Wayland it has none to serve, and on every launch it
// called gdk_wayland_window_set_dbus_properties_libgtk_only on a window
// WebKitGTK realizes without a GdkWindow (a Gdk-CRITICAL twice per launch).
// Unchanged for an X11 session or GDK_BACKEND that doesn't start with
// "wayland" (or "*").
std::string LinuxGtkModulesForDisplay(const char* gtk_modules,
                                      const char* wayland_display,
                                      const char* gdk_backend);

// --- Linux, GTK 4 on X11 (window_x11_gtk4_linux.cc). GTK thread. ------------
//
// GTK 4 has no gtk_window_get_position, gtk_window_move or
// gtk_window_set_keep_above, no "configure-event" position, no window type
// hints and no maximum size: these ask the X server instead, over GDK's own
// connection. Each takes a GtkWindow*, works in GDK's units (X pixels over
// the scale factor), and answers false on a display that isn't X11 (Wayland
// has none of this, in GTK 3 either) or, for the getters, for a window that
// isn't realized. Only in a GTK 4 build.

// Whether the window is realized on an X11 display, and its X window (0).
bool X11IsToplevel(void* gtk_window);
unsigned long X11ToplevelXid(void* gtk_window);
// The window manager's frame around the window (what GTK 3's
// gdk_window_get_frame_extents answered); the outputs may be NULL.
bool X11GetFrameRect(void* gtk_window, int* x, int* y, int* width, int* height);
// The frame's top-left corner (gtk_window_get_position).
bool X11GetFramePosition(void* gtk_window, int* x, int* y);
// The client window's top-left corner on the screen (gdk_window_get_origin).
bool X11GetClientPosition(void* gtk_window, int* x, int* y);
// gtk_window_move. For a window that isn't on screen yet the position is
// remembered and requested as soon as it is mapped (and each time after).
bool X11MoveToplevel(void* gtk_window, int x, int y);
// The position last given to X11MoveToplevel, if any.
bool X11WantedPosition(void* gtk_window, int* x, int* y);
// _NET_WM_STATE_ABOVE / _NET_WM_STATE_STICKY (gtk_window_set_keep_above,
// gtk_window_stick): requested now when mapped, and each time it is mapped.
bool X11SetKeepAbove(void* gtk_window, bool above);
bool X11IsKeepAbove(void* gtk_window);
bool X11SetSticky(void* gtk_window, bool sticky);
// The skip-taskbar and skip-pager hints (kept for a window that isn't
// realized yet), and the urgency hint (realized windows only).
bool X11SetSkipTaskbar(void* gtk_window, bool skip);
bool X11SetUrgent(void* gtk_window, bool urgent);
// A utility window that takes no focus when it maps (GTK 3's
// GDK_WINDOW_TYPE_HINT_UTILITY and gtk_window_set_focus_on_map(FALSE)).
// Realized, before it is mapped.
bool X11SetUtilityWindow(void* gtk_window);
// Sets _NET_WM_USER_TIME = 0 on a realized X11 surface so mapping it does not
// steal focus (GTK 4 equivalent of gtk_window_set_focus_on_map(FALSE), API 74).
bool X11SetNoFocusOnMap(void* gtk_window);
// The largest content size the window manager lets the user give the window
// (0: no limit on that axis). GDK 4 writes WM_NORMAL_HINTS without a maximum
// at every layout; the maximum is put back each time.
bool X11SetMaxSize(void* gtk_window, int max_width, int max_height);
// `moved` runs with the frame's position each time it changes.
void X11WatchToplevelMoves(void* gtk_window,
                           std::function<void(int, int)> moved);
// A GdkMonitor*'s work area (the monitor less the desktop's panels) and
// whether it is the primary one: GDK 4 knows both only on X11 (false
// elsewhere, and for a work area the window manager doesn't publish).
bool X11MonitorWorkarea(void* gdk_monitor, int* x, int* y, int* width,
                        int* height);
bool X11MonitorIsPrimary(void* gdk_monitor);
// GTK 3's gtk_window_set_default_icon_from_file (GTK 4 names icons from the
// icon theme only): reads the image, and X11ApplyDefaultIcon gives a
// realized window its pixels (_NET_WM_ICON). False with `*error` set when
// the file can't be read. Wayland shows the icon of the app id's desktop
// entry, whatever a client sets.
bool X11SetDefaultIconFromFile(const char* path, std::string* error);
void X11ApplyDefaultIcon(void* gtk_window);
#endif

#if defined(__APPLE__)
// --- macOS (window_mac.mm). Main thread unless noted. -----------------------

// `nswindow` is an NSWindow* (bridged, unretained).
void MacSetWindowState(void* nswindow, int action);
uint32_t MacGetWindowState(void* nswindow);
// Applies the constraints as contentMinSize / contentMaxSize.
void MacApplySizeConstraints(void* nswindow, const SizeConstraints& c);
// Top-left-origin bounds (anchored to the primary screen) of the window frame
// and content size, the get_window_position / get_window_size convention.
Bounds MacWindowBounds(void* nswindow);
// The size AppKit's frame adds around the window's content view, in points:
// the title bar of a titled window, nothing for a borderless or
// full-size-content one. False without a window, and for a full-screen one
// (no frame is drawn there). Main thread.
bool MacFrameAroundContent(void* nswindow, int* width, int* height);
// Observes the window's miniaturize / zoom / fullscreen / resize / move
// notifications and feeds ReportWindowState and the normal-bounds tracker.
void MacWatchWindowState(void* nswindow, uint32_t window_id);
void MacUnwatchWindowState(void* nswindow);
// For a backend that keeps its own geometry bookkeeping (CEF): calls
// `on_change(window_id)` for the miniaturize / fullscreen / resize / move
// notifications instead. Removed by MacUnwatchWindowState.
void MacObserveWindowStateChanges(void* nswindow, uint32_t window_id,
                                  void (*on_change)(uint32_t window_id));
// Size constraints on the window's content (contentMinSize /
// contentMaxSize), for a backend that does not set them itself (CEF).
void MacApplyContentSizeConstraints(void* nswindow, const SizeConstraints& c);
// Screens (any thread; hops to the main thread when needed).
std::vector<laufey_screen_t> MacGetScreens();
int64_t MacScreenForWindow(void* nswindow);
// Starts forwarding NSApplicationDidChangeScreenParametersNotification to
// NotifyDisplayChanged (idempotent).
void MacInstallDisplayWatcher();
// The title bar style, title visibility and toolbar style (API 57) are kept
// per window and composed (laufey_title_options.h): each returns false and
// changes nothing for an untitled (borderless) window or a combination
// TitleOptionsCompatible refuses (a toolbar style under HIDDEN).
bool MacSetTitlebarStyle(void* nswindow, int style);
bool MacSetTitleVisibility(void* nswindow, int visibility);
bool MacSetToolbarStyle(void* nswindow, int style);
// Records the style a window was created with (HIDDEN for
// LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR) without changing the window, so
// the setters above compose with it.
void MacNoteTitlebarStyle(void* nswindow, int style);
// NSWindow.toolbarStyle exists (macOS 11+). Any thread.
bool MacToolbarStyleAvailable();
// Places the traffic lights so the close button's top-left is (x, y) points
// from the window's top-left (the title bar container y + button height + y
// tall, the buttons AppKit's spacing apart), and keeps them there through
// AppKit's layout passes. Applied while the content extends under the title
// bar (NSWindowStyleMaskFullSizeContentView) and the window is not in full
// screen; a normal title bar keeps the system's layout (the position is
// recorded and applies once the title bar is hidden). Negative values put
// AppKit's layout back. False for an untitled window. Main thread.
bool MacSetTrafficLightPosition(void* nswindow, int x, int y);
// Re-applies a custom traffic-light position (after a resize / fullscreen /
// title change re-laid out the title bar). No-op without one, for a normal
// title bar and in full screen.
void MacReapplyTrafficLightPosition(void* nswindow);
// Vibrancy behind `webview` (an NSView* that must be the window's content
// view or its only subview). `backdrop` is LAUFEY_BACKDROP_VIBRANCY or
// LAUFEY_BACKDROP_NONE. Returns false for any other backdrop.
bool MacSetVibrancy(void* nswindow, void* webview, int backdrop, int material);
// MacSetVibrancy with set_window_backdrop_ex's options (API 62): `state` is
// LAUFEY_VIBRANCY_STATE_* (NSVisualEffectView.state); `corner_radius` (points,
// clamped to half the window's shorter side; negative: square, as before)
// rounds the effect view through a resizable maskImage and the web view's
// layer to match, and the window's shadow follows. NONE removes both.
bool MacSetVibrancyEx(void* nswindow, void* webview, int backdrop, int material,
                      int state, double corner_radius);
// Brings the app's first shown window to the front, once per process: the
// app is activated and `nswindow` made key, and the window is ordered in
// front of other apps' windows even when the system declines the activation
// (macOS 14+ only lets an app take activation cooperatively, so one started
// from a terminal, an IDE or a background agent can stay inactive). Without
// that the window opens behind the active app's, and WebKit / Chromium read
// a covered window as occluded: the page reports visibilityState "hidden"
// and requestAnimationFrame stops. Later calls only make the window key and
// order it front within the app, as before. Only for a window that is being
// shown and may activate the app: never call it for a hidden or a
// non-activating (panel) window.
void MacRevealWindowAtLaunch(void* nswindow);
// Brings `nswindow` to the front and makes it key for an explicit focus
// request (Window::focus), whatever the activation policy: the app is
// activated ignoring other apps, and the window is ordered in front of other
// apps' windows even when the system declines the activation. It never
// changes the activation policy, so an Accessory (tray / menu-bar) app can
// focus its window without becoming Regular: an app that was ever Regular
// gets a tile in the Dock's recent apps once its running tile goes away
// (on quit, or on switching back to Accessory), and macOS has no opt-out.
// `-[NSApp activate]` (macOS 14+) only asks for activation cooperatively and
// often leaves an Accessory app's window behind the active app, so this uses
// the deprecated `activateIgnoringOtherApps:`. A non-activating window
// (MacIsNonActivatingWindow) is made key and ordered front without
// activating the app. Main thread only.
void MacFocusWindow(void* nswindow);
// Non-activating windows (LAUFEY_WINDOW_FLAG_NO_ACTIVATE): the WebView
// backend's are NSPanels with NSWindowStyleMaskNonactivatingPanel; CEF's are
// Chromium's own NSWindow class, which can't take that style, so the CEF
// backend marks them with MacMarkNonActivatingWindow when it configures them.
// Main thread only.
void MacMarkNonActivatingWindow(void* nswindow);
bool MacIsNonActivatingWindow(void* nswindow);
// show() of a non-activating window: ordered in, in front of the other
// windows of its level whatever app is active, and never made key, so the
// keyboard stays where it was (in another app, or in another window of this
// one). The same as creating it shown. focus() is how it takes the keyboard
// (MacFocusWindow: key, without activating the app). Main thread only.
void MacShowWithoutActivating(void* nswindow);
// show_window_inactive (API 74): orders `nswindow` front without making it key
// or activating NSApp. Main thread only.
void MacOrderFrontInactive(void* nswindow);
// Returns [NSApp isActive] (works with zero windows open, API 74). Any thread.
bool MacIsAppActive();
// Subscribes to NSApplicationDidBecomeActiveNotification /
// NSApplicationDidResignActiveNotification (API 74). Any thread.
void MacSetAppActivationHandler(laufey_app_activation_fn handler,
                                void* user_data);
// Whether closing the last window should end the loop on macOS:
// ShouldEndLoopAfterLastWindow(), except that an Accessory-policy app
// (set_dock_visible(false)) keeps running unless it is quitting.
bool ShouldQuitAfterLastWindowMac();
#endif

#if defined(_WIN32)
// --- Windows (window_win.cc). UI thread unless noted. -----------------------

// `hwnd` is the top-level HWND.
void WinSetWindowState(void* hwnd, uint32_t window_id, int action);
uint32_t WinGetWindowState(void* hwnd, uint32_t window_id);
bool WinIsFullscreen(uint32_t window_id);
// Fills a MINMAXINFO from the constraints. `units_to_pixels` converts the
// constraint units to the window's pixels (1 when the constraints are in
// outer window pixels, as in the WebView2 backend), and `chrome_w/h` is added
// when they are content sizes. Returns false when there is nothing to apply.
bool WinApplyMinMaxInfo(void* minmaxinfo, const SizeConstraints& c,
                        double units_to_pixels, int chrome_width,
                        int chrome_height);
// GetWindowPlacement's restored rectangle in screen coordinates (the
// workspace offset applied), or the rectangle saved when the window entered
// fullscreen. Returns false on failure.
bool WinGetNormalRect(void* hwnd, uint32_t window_id, int* x, int* y,
                      int* width, int* height);
// Screens in physical pixels (the coordinates GetWindowRect uses in a
// per-monitor-DPI-aware process), primary first. Any thread.
std::vector<laufey_screen_t> WinGetScreens();
// The id (as WinGetScreens) of the monitor the window is on, 0 if unknown.
int64_t WinScreenForWindow(void* hwnd);
// Creates (once) a hidden top-level window on the calling (UI) thread that
// turns WM_DISPLAYCHANGE / WM_DPICHANGED / work-area changes into
// NotifyDisplayChanged.
void WinInstallDisplayWatcher();
// The Windows build number (e.g. 22631), 0 if unknown.
uint32_t WinBuildNumber();
// Backdrop capability bits (LAUFEY_WINDOW_CAP_BACKDROP_*) for this build.
uint32_t WinBackdropCapabilities();
// Applies a LAUFEY_BACKDROP_* through DWM: DWMWA_SYSTEMBACKDROP_TYPE on
// 22621+, the older DWMWA_MICA_EFFECT for Mica on 22000-22620, and extends
// the frame into the client area so the backdrop can show. Returns false for
// a backdrop this build can't show (and changes nothing).
bool WinSetBackdrop(void* hwnd, int backdrop);
// Extended backdrop (API 74 Windows D4): when `backdrop` is
// LAUFEY_BACKDROP_ACRYLIC and `vibrancy_state` is LAUFEY_VIBRANCY_STATE_ACTIVE,
// uses SetWindowCompositionAttribute(ACCENT_ENABLE_ACRYLICBLURBEHIND) so
// Acrylic stays blurred even when inactive; cleanly resets to ACCENT_DISABLED
// when switching back to NONE or FOLLOWS_WINDOW / other DWM backdrops.
bool WinSetBackdropEx(void* hwnd, int backdrop, int vibrancy_state);
// Returns true if the foreground window belongs to this process (API 74).
bool WinIsAppActive();
// Registers the app-activation change handler (API 74). Any thread.
void WinSetAppActivationHandler(laufey_app_activation_fn handler,
                                void* user_data);
// Called from WndProc on WM_ACTIVATEAPP (wParam != FALSE). Deduplicates across
// multiple windows of the same process.
void WinNotifyAppActivation(bool active);
// DWMWA_WINDOW_CORNER_PREFERENCE for a set_window_backdrop_ex radius
// (WinCornerPreferenceForRadius; API 62). False before Windows 11 (22000),
// where DWM draws square corners anyway.
bool WinSetCornerPreference(void* hwnd, double corner_radius);
// Hides (LAUFEY_TITLE_HIDDEN) or shows the caption text and icon of a
// captioned window through SetWindowThemeAttribute(WTA_NONCLIENT,
// WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON) (API 57): the caption buttons,
// the drag area and the window's text (taskbar, alt-tab) stay. False for a
// window without WS_CAPTION, an unknown value, or when uxtheme lacks the
// call.
bool WinSetTitleVisibility(void* hwnd, int visibility);
// SetWindowThemeAttribute is there. Any thread.
bool WinTitleVisibilityAvailable();
// Subclasses a window this code does not own (CEF's) to call
// `on_change(window_id)` on WM_SIZE (minimize / maximize / restore).
// Removed by WinUnsubclassForStateChanges (call it before the window is
// destroyed, e.g. from the destroy notification).
void WinSubclassForStateChanges(void* hwnd, uint32_t window_id,
                                void (*on_change)(uint32_t window_id));
void WinUnsubclassForStateChanges(void* hwnd);
#endif

// --- Window stacking and the pointer (API 60) -------------------------------
//
// get_window_z_order / get_pointer_state. Each backend lists its windows as
// NativeWindow (its id and the OS's own key for the window) and the per-OS
// functions below ask the OS; the matching is portable (window_state.cc).

// One of the app's windows: the laufey id and the OS's handle for it
// (macOS: the NSWindow*; Windows: the top-level HWND; Linux X11: the
// window's XID).
struct NativeWindow {
  uint32_t id = 0;
  uintptr_t handle = 0;
};

// The ids of `windows` in the order their keys appear in `stacking` (the
// OS's list, front to back, which also names windows that are not the app's
// and leaves out the app's windows that are not on screen). A key listed
// twice counts once; `key_of` maps a NativeWindow to its key in that list
// (0: not on screen).
std::vector<uint32_t> StackedWindowIds(
    const std::vector<uintptr_t>& stacking,
    const std::vector<NativeWindow>& windows,
    uintptr_t (*key_of)(const NativeWindow&) = nullptr);

// The id of the window whose handle is `handle`, 0 for none (and for a zero
// handle).
uint32_t WindowIdForHandle(const std::vector<NativeWindow>& windows,
                           uintptr_t handle);

// Copies `ids` into `out` (up to `capacity`) and returns the count, the
// get_window_z_order contract.
size_t CopyWindowIds(const std::vector<uint32_t>& ids, uint32_t* out,
                     size_t capacity);

#if defined(__APPLE__)
// The app's on-screen windows on the active Space, front to back
// (+[NSWindow windowNumbersWithOptions:]). Main thread only.
std::vector<uint32_t> MacWindowZOrder(const std::vector<NativeWindow>& windows);
// The pointer in get_window_position's screen space (points, top-left
// origin), the buttons held, and the app's window a click there would reach
// (+[NSWindow windowNumberAtPoint:belowWindowWithWindowNumber:], which looks
// at every application's windows). Main thread only.
void MacPointerState(const std::vector<NativeWindow>& windows,
                     laufey_pointer_state_t* out);
#elif defined(_WIN32)
// The app's visible, not minimized, not cloaked (another virtual desktop)
// top-level windows, front to back (EnumWindows). Any thread.
std::vector<uint32_t> WinWindowZOrder(const std::vector<NativeWindow>& windows);
// The pointer in physical pixels (GetCursorPos), the buttons held (the
// swapped-buttons setting applied) and the app's window under it
// (WindowFromPoint's top-level ancestor). Any thread.
void WinPointerState(const std::vector<NativeWindow>& windows,
                     laufey_pointer_state_t* out);
#else
// Whether the X server can be asked: the session's display is X11
// (DisplayBackend(): never under Wayland, where XWayland knows neither the
// stacking of native windows nor the pointer outside X11 windows) and a
// connection opens. Any thread.
bool LinuxX11StackingAvailable();
// The app's viewable windows, front to back: the root window's children
// (the window manager's frames, in stacking order) matched to each window's
// top-level ancestor. Empty where LinuxX11StackingAvailable() is false. Any
// thread (its own X connection).
std::vector<uint32_t> LinuxX11WindowZOrder(
    const std::vector<NativeWindow>& windows);
// The pointer in X root-window pixels (xcb_query_pointer), the buttons held
// and the app's window whose frame is under it. False where
// LinuxX11StackingAvailable() is false or the server does not answer. Any
// thread.
bool LinuxX11PointerState(const std::vector<NativeWindow>& windows,
                          laufey_pointer_state_t* out);
#endif

}  // namespace laufey_common

#endif  // LAUFEY_WINDOW_H_
