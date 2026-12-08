# Window management

Every laufey application is built around one or more native windows. A `Window`
controls its title, size, position, resizable and always-on-top flags, opacity,
click passthrough, visibility, and focus. The type is a builder, so you can
configure a window fluently when you create it, and each property also has a
plain setter you can call later while the window is open.

```rust
use laufey::Window;

let win = Window::new(800, 600)
  .title("My App")
  .position(100, 100)
  .resizable(true)
  .opacity(0.95)
  .load("index.html"); // or .navigate("https://example.com")

win.set_size(1024, 768);
let (width, height) = win.get_size();
let scale = win.get_scale_factor(); // window.devicePixelRatio
win.focus();
win.hide();
```

A few properties can only be chosen when the operating system creates the window
and cannot be changed afterwards: whether the window is frameless (drawn without
operating-system chrome), whether it is a non-activating panel that does not
steal keyboard focus, and whether it has a transparent background. You set those
through `Window::new_with_options`. Everything else is a live setter. All
positions and sizes are expressed in density-independent pixels with the origin
at the top-left of the screen. `Window::get_scale_factor` is the physical-to-DIP
ratio for that window (`window.devicePixelRatio`); it updates when the window
moves to another display. `get_inner_position` is the content-view origin
(`get_position` plus title-bar chrome), so `inner + client` is
`MouseEvent.screenX` / `screenY`. The Winit backend can create and manage
windows, but because it has no web engine it cannot navigate to a URL or execute
JavaScript.

## Opacity and transparency

These are two distinct things:

- **Opacity** (`Window::opacity` / `set_opacity` / `get_opacity`) fades the
  _entire_ window — web content and native chrome alike — by a uniform factor in
  `0.0..=1.0`, where `1.0` is fully opaque (the default), like CSS `opacity` on
  the whole window. It is a live setter you can animate at runtime. The web
  backends implement it on every desktop platform (macOS `NSWindow.alphaValue`,
  Windows layered-window alpha, Linux `gtk_widget_set_opacity`). The Winit
  backend has no opacity API, so the call is a no-op there and `get_opacity`
  returns `1.0`.

  ```rust
  win.set_opacity(0.8); // 80% opaque
  ```

- **Transparency** (`WindowOptions::transparent`) gives the window a transparent
  _background_ so the web content's own alpha composites against whatever is
  behind the window. Any region the page leaves transparent (e.g. a
  `transparent` root background) shows the desktop through it. This must be
  chosen at creation time and is commonly paired with `frameless`.

  ```rust
  use laufey::{Window, WindowOptions};

  let win = Window::new_with_options(
    400,
    300,
    WindowOptions { frameless: true, transparent: true, ..Default::default() },
  )
  .load("index.html");
  ```

  Transparency is supported by the system-WebView backend on macOS, on Linux
  (WebKitGTK, on a compositing window manager) and, from API 50, on Windows
  (WebView2: DWM blur-behind over an empty region turns on per-pixel alpha, and
  the web view's default background is transparent), and by the Winit backend.
  The CEF backend paints an opaque window in windowed mode and ignores the flag
  (it would need off-screen rendering). `overlay_capabilities()` reports
  `LAUFEY_OVERLAY_CAP_TRANSPARENT` where it takes effect (on Linux only with a
  compositor).

## Click passthrough

`Window::click_passthrough` / `set_click_passthrough` / `get_click_passthrough`
makes the window ignore _all_ mouse input — clicks, moves, and wheel events fall
through to whatever window is beneath it, like Electron's
`setIgnoreMouseEvents(true)`. Keyboard input is unaffected. It is a live setter
you can toggle at any time, intended for frameless/transparent overlay windows:
HUDs, notification toasts, screen annotations.

```rust
use laufey::{Window, WindowOptions};

let overlay = Window::new_with_options(
  400,
  300,
  WindowOptions { frameless: true, transparent: true, ..Default::default() },
)
.always_on_top(true)
.click_passthrough(true)
.load("overlay.html");

// Later, to start accepting input again:
overlay.set_click_passthrough(false);
```

Platform notes:

- **macOS** — `NSWindow.ignoresMouseEvents`; works with every backend.
- **Windows** — the top-level window gets the `WS_EX_TRANSPARENT` and
  `WS_EX_LAYERED` extended styles, which exclude it (children included) from
  mouse hit-testing. Composes with `set_opacity`, which shares the layered
  style.
- **Linux** — the window's X11/Wayland input shape region is cleared.
  Best-effort under a reparenting X11 window manager, where the WM's frame may
  still catch clicks — pair it with a frameless window (the intended overlay use
  case) for reliable behavior.
- The Winit backend uses winit's `set_cursor_hittest`, with the same platform
  behavior as above.

### Forwarding: passthrough, but still observing events

`Window::click_passthrough_forward` / `set_click_passthrough_forward` /
`get_click_passthrough_forward` keeps the window's mouse events flowing to your
registered `on_mouse_move` / `on_mouse_click` / `on_wheel` handlers _while_
passthrough is active — like Electron's
`setIgnoreMouseEvents(true, { forward: true })`. The OS still delivers every
event to the window beneath; forwarding is observation only, sourced from a
global input observer that hit-tests the overlay's frame. While passthrough is
disabled the flag has no effect, because normal per-window delivery already
fires the handlers.

You cannot selectively consume a forwarded event — hit-testing is decided by the
OS before your handler runs. The standard interactive-overlay pattern instead
toggles passthrough just-in-time: watch forwarded mouse moves and disable
passthrough when the cursor enters an interactive region, re-enable it on leave.

```rust
let overlay = Window::new_with_options(
  400,
  300,
  WindowOptions { frameless: true, transparent: true, ..Default::default() },
)
.always_on_top(true)
.click_passthrough(true)
.click_passthrough_forward(true)
.on_mouse_move(move |ev| {
  // e.g. flip set_click_passthrough(false) when (ev.x, ev.y) is over a button
})
.load("overlay.html");
```

Platform support: implemented on **macOS** (an `NSEvent` global monitor —
observing mouse events needs no extra permission) for the WebView and CEF
backends. **Windows** (a `WH_MOUSE_LL` hook), **Linux/X11** (XInput2 raw
events), and the Winit backend are not implemented yet and ignore the flag (the
getter reports `false`); **Linux/Wayland** cannot support it — the compositor
does not expose global input. One macOS caveat: global monitors never see events
delivered to your _own_ application, so if the event lands on another
(non-passthrough) window of the same app that overlaps the overlay, the
overlay's handlers do not fire for it.

## Overlay windows (API ≥ 50)

A desktop companion, a HUD or a tray popover needs more than passthrough: only
part of the window takes clicks, it stays on every Space and over full-screen
apps, it keeps off the taskbar, and on Wayland it can be placed at all.
`overlay_capabilities()` (`OverlayCapabilities`) says which of these work on
this backend and OS; a setter for something not reported changes nothing and
returns `false`.

```rust
use laufey::{InputRect, Window, WindowOptions, LAUFEY_WINDOW_LEVEL_STATUS};

let w = Window::new_with_options(
  260,
  300,
  WindowOptions {
    frameless: true,
    transparent: true,
    no_activate: true,
    overlay: true, // a layer-shell surface on wlroots / KDE Wayland
    ..Default::default()
  },
)
.load("companion.html");
// Only the character and its bubble take clicks; the rest passes through.
w.set_input_region(Some(&[InputRect { x: 40, y: 60, width: 180, height: 220 }]));
w.set_visible_on_all_workspaces(true, true);
w.set_level(LAUFEY_WINDOW_LEVEL_STATUS);
w.set_skip_taskbar(true);
```

- **Input region** (`set_input_region`, `LAUFEY_OVERLAY_CAP_INPUT_REGION`):
  rectangles in content DIPs (CSS pixels) that take mouse input; elsewhere a
  click reaches the window beneath. `None` removes the region; an empty list
  lets everything through. It is independent of `set_click_passthrough`, which
  wins while on and reads back only what it was set to. macOS has no input
  shape: the window's `ignoresMouseEvents` follows the cursor (a global and a
  local mouse monitor on moves, presses, releases and scrolls, no permission)
  and is recomputed at once when the region changes and when the window moves,
  resizes, shows, hides or changes screen (API 51; a 30 Hz timer before), so a
  click right after any of them meets the current region. A cursor warp
  (`CGWarpMouseCursorPosition`, as automation tools use) posts no event: while
  the cursor is within the frame of a window with a region, a 120 Hz timer reads
  the cursor as well, so a warp onto a rectangle there is taken within about 8
  ms; outside every such frame nothing polls, and a warp from there onto a
  rectangle is noticed at the press that follows (only that first click can
  pass). A click the window server receives within about 2 ms of the move that
  brought the cursor over a rectangle (a synthetic move-and-click) can still
  reach the window beneath: the move reaches the app after the window server has
  seen it. Windows: `WS_EX_TRANSPARENT` follows the cursor on a 60 Hz timer of
  the window's own thread, so the region is input-only (nothing is clipped;
  `SetWindowRgn` would clip the painting, and `HTTRANSPARENT` only passes clicks
  within one thread). Linux: the window's input shape (X11 SHAPE, Wayland
  `wl_surface.set_input_region`), through GDK.
- **Skip the taskbar** (`set_skip_taskbar`): Windows `ITaskbarList` `DeleteTab`
  / `AddTab`, re-applied after each show (the window stays in Alt-Tab); Linux
  X11 the skip-taskbar and skip-pager hints (`_NET_WM_STATE`); not on Wayland
  (no protocol) or macOS, where the Dock is app-level (see
  [the activation policy](dock-taskbar.md#activation-policy-api--50)).
- **Every workspace** (`set_visible_on_all_workspaces(visible, full_screen)`):
  macOS `collectionBehavior` `CanJoinAllSpaces | Stationary`, plus
  `FullScreenAuxiliary` with `full_screen` (over another app's full-screen Space
  the window must also be at `STATUS` or above, and an accessory app is the
  reliable case); Linux X11 sticky (`_NET_WM_STATE_STICKY`, `_NET_WM_DESKTOP`
  `0xFFFFFFFF`). Windows has no public API for it (a `no_activate` tool window
  shows on every virtual desktop already); a layer surface is on every workspace
  by construction.
- **Levels** (`set_level`, Electron's names): `NORMAL`, `FLOATING`, `STATUS`,
  `POP_UP_MENU`, `SCREEN_SAVER`, mapped to the macOS window levels. Windows and
  Linux have one floating level (topmost / keep-above) for every level above
  `NORMAL`.
- **Layer-shell placement** (`LAUFEY_OVERLAY_CAP_LAYER_EDGE_ANCHOR`, API 52):
  `set_position` on a layer surface takes screen coordinates. It puts the
  surface on the output at the window's centre and anchors it to that output's
  nearest edges, with the margin from each. With exclusive zone 0 the compositor
  measures a margin from the edge of the usable area, so a window placed 16 px
  from the bottom of the output sits 16 px above a bottom panel, whatever the
  panel's size. `get_position` answers the last position set.
- **Layer shell** (`WindowOptions::overlay`, `LAUFEY_OVERLAY_CAP_LAYER_SHELL`):
  on a Wayland compositor with `zwlr_layer_shell_v1` (wlroots compositors, KDE
  Plasma, COSMIC) the WebKitGTK window becomes an overlay-layer surface through
  `libgtk-layer-shell.so.0`, loaded at runtime (a package `Recommends`, not a
  build dependency): above every window, on every workspace, out of the task
  list, no keyboard focus, and placeable — `set_position` sets its margins from
  the top-left corner. GNOME has no layer shell: there, and on X11, the flag is
  ignored and the window is an ordinary one.

|                  | macOS        | Windows      | Linux X11            | Linux Wayland          |
| ---------------- | ------------ | ------------ | -------------------- | ---------------------- |
| input region     | WebView, CEF | WebView, CEF | WebView, CEF         | WebView                |
| skip taskbar     | —            | WebView, CEF | WebView, CEF         | —                      |
| every workspace  | WebView, CEF | —            | WebView, CEF         | layer shell            |
| over full screen | WebView, CEF | —            | —                    | layer shell            |
| levels           | WebView, CEF | WebView, CEF | WebView, CEF         | WebView (hint)         |
| transparent      | WebView      | WebView      | WebView (compositor) | WebView                |
| layer shell      | —            | —            | —                    | WebView (wlroots, KDE) |

The Winit backend reports none of them yet.

## Background throttling (API ≥ 51)

What the web engine does to a window's page while the window is not on screen
(created hidden, hidden, minimized or covered), like Electron's
`webPreferences.backgroundThrottling`. It is chosen when the window is created
(`WindowOptions::background_throttling`, the `LAUFEY_WINDOW_FLAG_BACKGROUND_*`
flags): WebKit reads it when it sets the page up.

```rust
use laufey::{BackgroundThrottling, Window, WindowOptions};

// A hidden window whose page answers the tray and its sockets at full speed.
let worker = Window::new_with_options(
  400,
  300,
  WindowOptions {
    hidden: true,
    background_throttling: BackgroundThrottling::None,
    ..Default::default()
  },
)
.load("background.html");
assert_eq!(worker.background_throttling(), Some(BackgroundThrottling::None)); // macOS 14+
```

| policy                   | flag                                        | the page while not on screen                                                 |
| ------------------------ | ------------------------------------------- | ---------------------------------------------------------------------------- |
| `Throttle` (the default) | none                                        | keeps running: timers fire at a reduced rate, events and sockets are handled |
| `None`                   | `LAUFEY_WINDOW_FLAG_BACKGROUND_UNTHROTTLED` | runs as if it were on screen (Electron's `backgroundThrottling: false`)      |
| `Suspend`                | `LAUFEY_WINDOW_FLAG_BACKGROUND_SUSPEND`     | may be frozen until it is on screen again                                    |

macOS (the WebView backend, macOS 14+) maps them to
`WKPreferences.inactiveSchedulingPolicy` (`Throttle`, `None`, `Suspend`); for
`None` it also turns off WebKit's hidden-page timer throttling (a WebKit SPI,
asked for by selector: without it a hidden page's timers still fire at most once
a second, but it is never frozen).

That alone doesn't keep a hidden page at full rate on a Mac with a display:
WebKit gives a page's web content process its foreground priority only while the
page's view is on screen, and the view of a window ordered out never is, so
macOS coalesced the hidden page's timers (a 100 ms interval fired every 200-600
ms; a CI runner's virtual display never showed it). So a `None` window is hidden
(`hide()`, or created hidden) by keeping it ordered in but invisible: fully
transparent, without a shadow, passing every click through, never key or main
(if AppKit makes it key, it steps aside at once), out of window cycling
(Cmd-\`), Mission Control and Exposé (a transient window), the Window menu,
screen sharing and screenshots (`sharingType` none), and accessibility, at the
back of the window list. `get_visible()` reports it hidden, a file dialog or
message box doesn't attach to it as a sheet, the Dock icon's click counts it as
no window, and `show()` / `focus()` restore every property it changed. A
full-screen window is ordered out all the same (an invisible one would leave its
Space empty), and a window hidden this way refuses `set_window_state`'s
`ENTER_FULLSCREEN` and `MINIMIZE` (it stays hidden; show it first). Opacity,
click passthrough and every-workspace visibility set while it is hidden apply
when it is shown. While a `None` window is open the app also holds a
user-initiated activity (idle sleep still allowed), so macOS never puts it into
App Nap, and the window's web view ignores window occlusion. An app that needs
the window really removed asks for `MacosHiddenMode::OrderOut`
(`WindowOptions::macos_hidden_mode`,
`LAUFEY_WINDOW_FLAG_MACOS_HIDDEN_ORDER_OUT`); its hidden page is then throttled
by the OS again. Every other platform and policy ignores the mode. A hidden
page's 100 ms interval ran about once a second throttled and at its full rate
with `None`, over three minutes alone and beside hidden windows of the other
policies (the policy is per page, though the windows share WebKit's process
pool). WKWebView's own default, `Suspend`, froze the page of a window created
hidden about a second after it loaded (its timers, the runtime's events and its
sockets waited until it showed), which a tray app handling clicks in a hidden
window can't have: every window now starts at `Throttle`.
`background_throttling()` reads the policy back. Before macOS 14 WebKit never
suspends a page; CEF, WebView2 and WebKitGTK throttle a hidden page's timers
without freezing it and take no flag: there the flags are ignored and
`background_throttling()` is `None`. Winit has no page.

## Maximize, minimize and fullscreen (API ≥ 38)

```rust
use laufey::{Window, WindowState};

let win = Window::new(800, 600)
  .on_state_change(|ev| {
    // ev.state / ev.previous: WindowState { maximized, minimized, fullscreen }
    if ev.state.fullscreen && !ev.previous.fullscreen {
      println!("entered fullscreen");
    }
  })
  .load("index.html");

win.maximize();
win.unmaximize();
win.minimize();
win.restore(); // un-minimize: back to the state before minimize
win.set_fullscreen(true);
let state: WindowState = win.get_state();
```

The setters are asynchronous wherever the OS animates the change (macOS zoom,
miniaturize and the fullscreen Space transition, every Linux window manager):
`get_state()` and the state handler report the change once the OS has applied
it, never before. The handler fires once per real change, whichever OS signal
noticed it, with the state before and after; resize, move, focus and blur keep
their own handlers. A window can be minimized while it is maximized (it restores
to maximized); `restore()` only un-minimizes, `unmaximize()` only un-maximizes.

- **macOS** (WKWebView and CEF): `zoom:`, `miniaturize:` / `deminiaturize:` and
  `toggleFullScreen:` (a fullscreen Space, Electron's default). A borderless
  window has no zoom button, so "maximized" is "fills the visible frame" there.
- **Windows** (WebView2 and CEF):
  `ShowWindow(SW_MAXIMIZE / SW_MINIMIZE /
  SW_RESTORE)`; fullscreen is
  borderless and covers the whole monitor, taskbar included, and leaving it
  restores the previous style and placement.
- **Linux** (WebKitGTK and CEF): `_NET_WM_STATE` requests through GTK /
  Chromium's X11 window, applied by the window manager. Under a bare X server
  (Xvfb without a window manager) nothing applies them and the state stays
  normal; the native e2e reports those checks as N/A there and runs them under
  xfwm4 for real coverage.
- **Winit**: `set_maximized`, `set_minimized`, `Fullscreen::Borderless`.

## Size constraints (API ≥ 38)

```rust
use laufey::SizeConstraints;

win.set_min_size(400, 300);
win.set_max_size(1600, 1200);
win.set_size_constraints(SizeConstraints { min_width: 400, min_height: 300, max_width: 0, max_height: 0 });
```

Constraints are content sizes in the same units as `set_size` (see below); 0 on
an axis means no limit there, and a maximum below the minimum is raised to it.
The OS enforces them while the user resizes (`contentMinSize` / `contentMaxSize`
on macOS, `WM_GETMINMAXINFO` on Windows, GTK geometry hints, the CEF window
delegate's `GetMinimumSize` / `GetMaximumSize`, winit's min / max inner size),
`set_size` clamps to them on every backend (some OS calls, such as
`-setContentSize:` and `SetWindowPos`, ignore the limits), and a window outside
a new range is resized into it.

## Screens (API ≥ 38)

```rust
for screen in laufey::screens() {
  println!("{} {:?} work {:?} @{}x primary={}", screen.id, screen.bounds,
    screen.work_area, screen.scale_factor, screen.is_primary);
}
let mine = win.get_screen(); // Option<Screen>
laufey::on_display_changed(|| { /* re-read laufey::screens() */ });
```

`screens()` lists the connected displays, primary first. Every rectangle is in
the same space as `get_position` / `set_position` on the backend, so a saved
window position can be checked against (and clamped to) the screens directly.
`work_area` is the bounds minus the menu bar, Dock, taskbar and panels. `id`
identifies a display while it stays connected (CGDirectDisplayID on macOS, a
hash of the device name on Windows and of the panel on GTK, CEF's display id)
and fits in a JS number. `on_display_changed` fires when a display is added or
removed, moved, or changes work area or scale (macOS
`NSApplicationDidChangeScreenParametersNotification`, Windows `WM_DISPLAYCHANGE`
/ `WM_SETTINGCHANGE(SPI_SETWORKAREA)` on a hidden top-level watcher window, GDK
monitor signals; CEF on Linux has no such signal and compares the layout every 2
s instead). Winit reports a screen's work area as its bounds (winit has no
work-area API) and has no display-changed event.

## Stacking order and the pointer (API ≥ 60)

```rust
// The app's windows that are on screen, front to back, by id.
if let Some(order) = laufey::window_z_order() {
  let front = order.first().copied();
}
// Where the pointer is, the buttons held, and the app's window under it.
if let Some(p) = laufey::pointer_state() {
  println!("({}, {}) buttons {:#b} over {:?}", p.x, p.y, p.buttons, p.window_id);
}
```

`window_z_order()` is the OS's own stacking order, not a record of which window
was focused last: a window raised without taking focus, an always-on-top window
and another application's window in between all show in the real order and not
in a focus history. Only windows that are on screen are listed: not a hidden or
minimized one, nor one on another Space (macOS), virtual desktop (Windows) or
workspace (X11). A child web view is not a window.

`pointer_state()` is asked of the OS at the call, so it answers while the
pointer is outside every window of the app and during a drag that another window
started, where a page only hears pointer events inside its own window. `x` / `y`
are in `get_position`'s space. `buttons` are the bits of a DOM
`MouseEvent.buttons` (`LAUFEY_POINTER_BUTTON_PRIMARY` is the button that clicks,
for a left-handed user too). `window_id` is the app's window a click at that
point would go to, counting every application's windows: `None` over another
application's window, the desktop, a menu, or a window that lets clicks through.

Together they are what a drag between two windows of one app needs: poll
`pointer_state()` once per frame while a button is held, and the window under
the pointer and its position inside it (`x - inner_position.x`) are known
whichever window the gesture started in. It is a query, not an event source.

| OS      | Stacking order                                                          | Pointer and the window under it                                           |
| ------- | ----------------------------------------------------------------------- | ------------------------------------------------------------------------- |
| macOS   | `+[NSWindow windowNumbersWithOptions:]` (the active Space)              | `+[NSEvent mouseLocation]`, `windowNumberAtPoint:`, `pressedMouseButtons` |
| Windows | `EnumWindows`, less hidden, minimized and cloaked windows               | `GetCursorPos`, `WindowFromPoint`, `GetAsyncKeyState`                     |
| X11     | the root window's children, matched to each window's top-level ancestor | `QueryPointer` on the root window                                         |
| Wayland | not available                                                           | not available                                                             |

Both answer `None` in a Wayland session (and on Winit), and
`window_capabilities().z_order()` / `.pointer_state()` are false there. This is
the protocol's design, not a missing implementation: a Wayland client is told
neither how the compositor stacks surfaces nor where the pointer is outside its
own surfaces, and XWayland knows only about X11 windows. An app that needs
cross-window hit testing there falls back to the order its windows were focused
in.

## Restoring a window where the user left it (API ≥ 38)

`get_normal_bounds()` returns the bounds a window returns to when it leaves the
maximized, minimized or fullscreen state (its current bounds when it is normal),
as a position (`get_position`) and size (`get_size`). Save that, plus whether
the window was maximized, when the app quits; on the next launch check the saved
rectangle against `screens()` (a monitor may be gone), then `set_position` +
`set_size` and `maximize()` if it was. Persisting it is the app's job, laufey
keeps nothing across runs.

Windows asks the OS (`GetWindowPlacement`, converted from workspace to screen
coordinates). Elsewhere the backend records the geometry it sees while the
window is normal and keeps it once it has been unchanged for 300 ms, so the
intermediate frames of a zoom animation (which macOS reports while the window
still looks normal) never replace the frame the window had before.

## Title bar styles (API ≥ 38, macOS)

```rust
use laufey::TitlebarStyle;

win.set_titlebar_style(TitlebarStyle::HiddenInset); // false where unsupported
win.set_traffic_light_position(Some((16, 18)));      // None puts them back
```

`Hidden` is the runtime form of `WindowOptions::transparent_titlebar` (the
content extends under a transparent title bar with the system buttons overlaid);
`HiddenInset` adds the taller title bar of Electron's `hiddenInset` (an empty
unified toolbar). `set_traffic_light_position(Some((x, y)))` puts the close
button's top-left `x` points from the window's left edge and `y` points down
from its top edge (the frame's, not the content's); the title bar area becomes
`y + button height + y` tall, so `(12, 12)` centres the 14 pt buttons on a 38 pt
top bar, and the buttons keep the system's spacing. It applies while the content
extends under the title bar (`Hidden`, `HiddenInset`, `transparent_titlebar`);
with the default title bar the position is kept and applies once the title bar
is hidden, and in fullscreen macOS places the buttons. The position is kept
across resizes, leaving fullscreen, key / main, title, toolbar and appearance
changes. Both work on WKWebView and on CEF's NSWindow; the other platforms have
no title bar API of this kind and return `false`.

## Title visibility and toolbar style (API ≥ 57)

```rust
use laufey::{TitleVisibility, ToolbarStyle};

win.set_title_visibility(TitleVisibility::Hidden); // false where unsupported
win.set_toolbar_style(ToolbarStyle::Unified);      // macOS 11+
```

`set_title_visibility(Hidden)` removes the title text and keeps everything else
of the native title bar: its buttons, its drag area, its double-click action.
The window keeps its title (`set_title`), so it is still named in the Dock /
taskbar, the Window menu, Mission Control and alt-tab. Each OS does it natively;
nothing is drawn by laufey:

- **macOS** (WKWebView and CEF's NSWindow):
  `NSWindow.titleVisibility =
  NSWindowTitleHidden`. Under
  `TitlebarStyle::Hidden` / `HiddenInset` the title is never drawn anyway; the
  choice is kept and applies again when the style goes back to `Default`.
- **Windows** (WebView2 and CEF):
  `SetWindowThemeAttribute(WTA_NONCLIENT,
  WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON)`
  on the window's native frame: the caption text and icon go, the caption
  buttons stay, with or without a Mica / Acrylic backdrop.
- **Linux** (WebKitGTK): only where GTK draws the window's title bar itself
  (client-side decorations: GNOME and other Wayland compositors without
  server-side decorations, or `GTK_CSD=1`). The title bar GTK made gets an empty
  title widget; the window's title is unchanged. Under a window manager's
  decorations (KDE Plasma, X11 window managers) GTK has no title bar to change,
  so `LAUFEY_WINDOW_CAP_TITLE_HIDDEN` is not reported and the setter returns
  `false`: the window is never switched to client-side decorations to fake it.
  The capability is probed once, on a window that is realized but never shown.
  CEF on Linux draws Chromium's own windows and reports nothing.
- **Winit**: not supported (`NULL`).

`set_toolbar_style` (macOS 11+, `LAUFEY_WINDOW_CAP_TOOLBAR_STYLE`) attaches an
empty `NSToolbar` and sets `NSWindow.toolbarStyle`; `Automatic` removes the
toolbar. How it combines with the title bar style:

| Title bar style | `Automatic`              | `Unified` / `UnifiedCompact`                       | `Expanded`                    |
| --------------- | ------------------------ | -------------------------------------------------- | ----------------------------- |
| `Default`       | the plain title bar      | one bar, the title left-aligned (Finder, Safari)   | the title on a row of its own |
| `HiddenInset`   | the inset look as before | the inset toolbar in that style (compact: shorter) | the inset toolbar, expanded   |
| `Hidden`        | no toolbar               | refused (`false`): use `HiddenInset` for that look | refused                       |

`set_titlebar_style(Hidden)` is refused in turn while the toolbar style is not
`Automatic`. `set_title_visibility(Hidden)` combines with every toolbar style.
Windows and Linux have no toolbar style and return `false`. A frameless window
has no title bar: both setters return `false` there.

## Backdrops: Mica, Acrylic, vibrancy, blur (API ≥ 38)

```rust
use laufey::{Backdrop, VibrancyMaterial};

win.set_backdrop(Backdrop::Mica);                                 // Windows 11
win.set_backdrop(Backdrop::Vibrancy(VibrancyMaterial::Sidebar));  // macOS
win.set_backdrop(Backdrop::Blur);                                 // KDE Plasma
win.set_backdrop(Backdrop::None);
```

A backdrop shows only where the page leaves its background transparent (e.g.
`html, body { background: transparent }`); the backend makes the web view's own
background transparent while one is set.

- **Windows 11, WebView2**: `DWMWA_SYSTEMBACKDROP_TYPE` (Mica, Acrylic, tabbed
  Mica) on build 22621 and later; on 22000–22620 only Mica, through the older
  `DWMWA_MICA_EFFECT`; nothing on Windows 10. The frame is extended into the
  client area and the WebView2 default background made transparent.
- **macOS, WKWebView**: an `NSVisualEffectView` (behind-window blending) is put
  behind the web view, which stops drawing its background.
- **CEF, every OS**: not supported — the CEF browser view paints an opaque
  background in windowed mode (the same reason `WindowOptions::transparent` is
  ignored there), so nothing could show through.
- **WebKitGTK on KDE Plasma**: KWin's blur behind the window
  (`LAUFEY_BACKDROP_BLUR`; `ACRYLIC` is accepted as the same blur, so an app
  that asks for Acrylic gets the nearest thing). On Wayland through KDE's
  `org_kde_kwin_blur_manager` protocol (the whole surface, applied with the
  window's next frame and again whenever it is mapped, since GTK replaces a
  Wayland window's surface when it hides it); on X11 through the
  `_KDE_NET_WM_BLUR_BEHIND_REGION` property (an empty list, the whole window).
  Found by feature probing, never by the desktop's name: KWin offers the global,
  or lists the atom in the root window's `_NET_SUPPORTED`, only while its Blur
  desktop effect is loaded (which needs OpenGL compositing), so another
  compositor (mutter, wlroots, any X11 window manager) or KWin with the effect
  off reports no blur, and the capability is read again on each call. While a
  blur is set the window paints no background of its own and the web view's
  background is clear; `None` restores both (a window created `TRANSPARENT`
  stays transparent). On X11 the window needs an RGBA visual, chosen before it
  is realized, so only a window created with `WindowOptions::transparent` can
  show it there; any other refuses (`false`) although the session offers it. The
  window manager's own decorations are not blurred, and on Wayland a
  client-side-decorated window's shadow margin is blurred with the rest of the
  surface.
- **WebKitGTK elsewhere / Winit**: no backdrop API.

`set_backdrop` returns `false` and changes nothing when the backend / OS can't
show that backdrop.

### Vibrancy state and rounded corners (API ≥ 62)

```rust
use laufey::{Backdrop, BackdropOptions, VibrancyMaterial, VibrancyState};

// A non-activating, transparent overlay: blur although it is never key, with
// 12-point corners.
win.set_backdrop_with_options(
  Backdrop::Vibrancy(VibrancyMaterial::Hud),
  BackdropOptions {
    vibrancy_state: VibrancyState::Active,
    corner_radius: Some(12.0),
  },
)?;
```

`set_backdrop_with_options` (C: `set_window_backdrop_ex`) replaces the window's
whole backdrop setup, so calling it (or it with the default options) again
undoes an earlier call's state and corners. A negative, NaN or infinite radius
is an error (`BackdropOptionsError`) and changes nothing; a huge one is clamped
to half the window's shorter side when applied.

- **macOS, WKWebView**: `vibrancy_state` is the `NSVisualEffectView`'s `state`.
  The default, `FollowsWindow`, shows the flat inactive material whenever the
  window is not key, so a window that never becomes key (one created
  `NO_ACTIVATE`) never blurs; `Active` always blurs. `corner_radius` (vibrancy
  only) sets the effect view's `maskImage` to a resizable rounded rectangle (cap
  insets = radius, so it follows the window as it resizes), rounds and clips the
  web view's layer to the same radius, makes an opaque window clear while
  rounded (the corners outside the mask show what is behind it; put back when
  the corners go) and recomputes the window's shadow from the new shape. The
  radius is clamped when applied, against the window's size then.
  `Backdrop::None` removes the corners with the backdrop.
- **Windows 11, WebView2**: `corner_radius` maps to
  `DWMWA_WINDOW_CORNER_PREFERENCE` for any backdrop: `0` square
  (`DWMWCP_DONOTROUND`), under 6 small round (`ROUNDSMALL`, 4 px), 6 or more
  round (`ROUND`, 8 px), `None` the system's default. Not the exact radius, so
  `backdrop_corner_radius()` stays `false`; nothing changes on Windows 10. There
  is no vibrancy, so no state.
- **WebKitGTK, CEF**: the options are ignored and the backdrop alone applied
  (CEF shows none). **Winit**: `false`.

`window_capabilities()` reports `vibrancy_state()`
(`LAUFEY_WINDOW_CAP_VIBRANCY_STATE`) and `backdrop_corner_radius()`
(`LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS`) where they are honoured exactly:
WKWebView on macOS. Elsewhere, a backend from before API 62 included, the
options are ignored and the backdrop alone applied, so an app can pass them
unconditionally.

## Capabilities (API ≥ 38)

`laufey::window_capabilities()` says what this backend can do on this OS (and
build), so an app can surface "unsupported" instead of pretending:

| Capability                | WKWebView | CEF macOS | WebView2       | CEF Windows | WebKitGTK | CEF Linux       | Winit                  |
| ------------------------- | --------- | --------- | -------------- | ----------- | --------- | --------------- | ---------------------- |
| state + state events      | ✓         | ✓         | ✓              | ✓           | ✓ (WM)    | ✓ (WM)          | ✓                      |
| size constraints          | ✓         | ✓         | ✓              | ✓           | ✓         | ✓               | ✓                      |
| screens                   | ✓         | ✓         | ✓              | ✓           | ✓         | ✓               | ✓ (work area = bounds) |
| display-changed events    | ✓         | ✓         | ✓              | ✓           | ✓         | ✓ (polled, 2 s) | –                      |
| title bar hidden / inset  | ✓         | ✓         | –              | –           | –         | –               | –                      |
| traffic-light position    | ✓         | ✓         | –              | –           | –         | –               | –                      |
| Mica / Acrylic / tabbed   | –         | –         | ✓ (Windows 11) | –           | –         | –               | –                      |
| vibrancy                  | ✓         | –         | –              | –           | –         | –               | –                      |
| vibrancy state, corners   | ✓         | –         | corners (DWM)  | –           | –         | –               | –                      |
| blur (KWin)               | –         | –         | –              | –           | ✓ (KWin)  | –               | –                      |
| normal bounds             | ✓         | ✓         | ✓              | ✓           | ✓         | ✓               | ✓                      |
| keep-alive with no window | ✓         | ✓         | ✓              | ✓           | ✓         | ✓               | ✓                      |
| set position              | ✓         | ✓         | ✓              | ✓           | X11 only  | X11 only        | not on Wayland         |
| stacking order, pointer   | ✓         | ✓         | ✓              | ✓           | X11 only  | X11 only        | –                      |

"(WM)": applied by the window manager; nothing changes under a bare X server.
"(KWin)": while KWin's Blur effect is on, on Wayland or X11 (with Acrylic
reported too, as the same blur); `platformFeatures().windowBlur` says whether
the session's compositor offers it at all.

**Units.** Sizes, constraints, positions and screen rectangles are in DIP
(density-independent pixels: points on macOS, CSS pixels at zoom 1) on every
backend. `get_size` / `set_size` and the size constraints are the window's
**content** area, the page (`window.innerWidth` / `innerHeight`), and
`get_outer_size` is the whole window, frame included; `get_position` is the
frame's top-left corner and `get_inner_position` the content's. On Windows the
process is per-monitor DPI aware: a window's geometry is converted with the
scale of the monitor it is on, a screen's with its own, so DIP coordinates are
continuous within one monitor (as in winit) but not across monitors with
different scales. WebView2 reported physical pixels and the outer window
rectangle for `get_size` / `set_size` in earlier versions, and CEF on Windows
and macOS the whole window; both now size the content like the other backends.
The page's `window.outerWidth` / `outerHeight` and `screenX` / `screenY` are the
same frame as `get_outer_size` / `get_position`; WKWebView answered 0 for all
four before laufey answered WebKit's request for the window frame.

## The first window at launch

An app is often started by something that stays frontmost: a terminal, an IDE's
task runner, a CI agent. On macOS 14 and later an app only takes activation
cooperatively, so such a launch can leave it inactive, and a window that was
merely made key and ordered front would open behind the active app's windows.
WebKit and Chromium read a fully covered window as occluded: the page reports
`document.visibilityState` "hidden" and `requestAnimationFrame` stops until the
window is uncovered. So the first window an app shows (at creation, or with
`show()` for one created `hidden`) activates the app, becomes key and is ordered
in front of other apps' windows even when the activation is declined. A window
created `hidden` is never revealed by this, and a non-activating panel
(`no_activate`) never activates the app. Later windows are made key and ordered
front within the app, as before. A window that is covered, minimized or on a
locked screen is still throttled by the engine, as in a browser.

On Linux a window the app creates visible is created hidden, given its size,
then shown, so it first appears at that size (the C ABI's create calls carry no
size, and a Wayland window's first size is the one it has when it maps). It
looks the same to the app: the window is visible when `Window::new_with_options`
returns. On CEF the size and the show reach the window even when its browser is
slow to start and creation stopped waiting for it, so such a window is not left
hidden.

## Focusing a window

`focus()` brings the window to the front and makes it key. On macOS it activates
the app ignoring other apps (`activateIgnoringOtherApps:`), makes the window key
and orders it in front of other apps' windows even when the system declines the
activation. It never changes the activation policy, so an Accessory (tray /
menu-bar) app's window comes to the front with no Dock icon. The cooperative
`-[NSApp activate]` of macOS 14 and later often leaves an Accessory app's window
behind the active app's, which is why `focus()` keeps the older call. A
non-activating panel is made key and ordered front without activating the app.
On Windows and Linux `focus()` is unchanged.

### Non-activating panels on macOS

A `no_activate` window (a tray popover, a floating companion) never takes the
keyboard by being shown: `show()` on a hidden panel orders it in front of its
level's windows and leaves the key window, and the active app, as they were,
exactly as creating the panel shown does. (Before laufey 0.9.0 `show()` made a
hidden panel key, so text typed in another app went to the panel.) A panel that
should take typing calls `focus()`: it becomes key, the app is not activated,
and the app that was active stays active. A tray popover therefore calls
`show()` then `focus()`; an overlay that only displays calls `show()` alone.

This holds on both backends. On WKWebView the panel is an `NSPanel` with
`NSWindowStyleMaskNonactivatingPanel`. On CEF it is Chromium's own window class,
which cannot take that style: laufey marks it, orders it in through AppKit
instead of Chromium's `Show()` (which makes a window key and activates the app),
and skips Chromium's `Activate()` in `focus()`.

A panel joins every Space by default
(`NSWindowCollectionBehaviorCanJoinAllSpaces`).
`set_visible_on_all_workspaces(false, …)` takes that away, so the panel stays on
the Space it was shown on; `true` puts it back.

A tray app should stay Accessory for good and open its windows with `focus()`,
never by switching to Regular first: see
[Tray apps and the Dock's recent apps](dock-taskbar.md#tray-apps-and-the-docks-recent-apps).

## Keeping a tray app alive; quitting (API ≥ 38)

By default the event loop ends when the last window closes. A tray / menu-bar
app calls `laufey::set_quit_on_last_window_closed(false)` and keeps running with
no window (it can open one again later); `laufey::quit()` ends it. On macOS an
app whose activation policy is Accessory (`set_dock_visible(false)`) also stays
alive when its last window closes, as it did before.

`laufey::quit()` ends the loop the way closing the last window does: the backend
returns from its run loop and calls the runtime's `laufey_runtime_shutdown`.
Windows still open are closed without a close-requested event (quitting is
app-level; see [window-events.md](window-events.md)). CEF closes its browsers
first and ends the loop when the last one is gone (macOS stops `[NSApp run]`,
which `CefQuitMessageLoop` did not); WebView2 posts the quit to its UI thread
(it used to post it to the calling thread's queue); Winit now calls the
runtime's shutdown once its loop has ended, like the other backends.

On Linux the CEF and WebView hosts end the same way on `SIGTERM`, `SIGINT` and
`SIGHUP` (they print `laufey: <signal>, quitting`). On CEF, Chromium's own
handlers, which `CefInitialize` installs, would end the browser process with
`_exit(0)` for `SIGTERM` (Chromium's session end), skipping the runtime's
shutdown and `CefShutdown`, so the profile was left marked `"SessionEnded"` and
the child processes found their browser gone. On WebView the signal's default
action killed the process, skipping the runtime's shutdown and the web storage
flush. A GTK dialog that is open ends as a cancel (see
[dialogs.md](dialogs.md)). The first signal starts the quit and gives the three
signals their default action back, so a second one ends a quit that hangs. The
signal is taken off the UI thread and the quit handed to it; a UI thread stuck
in a call that never returns to its loop (CEF waiting on an X server that does
not answer before its first window exists) would otherwise leave the signal
ignored until `SIGKILL`. If the UI thread has not taken the quit within
`LAUFEY_SIGNAL_QUIT_DEADLINE_SECS` (10 by default; 0 waits for ever), the
process says so on stderr and ends by the signal. A quit the UI thread has taken
is never cut short. A runtime that installs its own handlers for these signals
afterwards (Deno's `Deno.addSignalListener`) takes them over.

## External links and popups

A web-engine backend never opens a second web view for the page. A link to
another origin and a request for a new window (`window.open()`,
`<a target="_blank">`) open in the user's browser instead, under these rules:

- Only an absolute `http:` or `https:` URL with a host goes to the browser.
  Every other destination (`file:`, a custom scheme, `javascript:`,
  `about:blank`) is dropped.
- Only a request a user action started does. A page script that calls
  `window.open()` from a timer, on load or in a loop, or clicks a link with
  `element.click()`, opens nothing; the backend logs
  `laufey: not opening <url> in the browser: the page asked without a user gesture`.
  Each engine reports the gesture its own way: CEF's `OnBeforePopup`
  `user_gesture`, WebView2's `IsUserInitiated`, WebKitGTK's
  `webkit_navigation_action_is_user_gesture`. WKWebView has no public flag, so
  the macOS backend turns `javaScriptCanOpenWindowsAutomatically` off (macOS
  defaults it on) and WebKit's popup blocker drops a request without a gesture
  before it reaches the backend.
- A same-window navigation to another origin never loads in the window (the
  navigation guard, API 48, below). The page-side interceptor still hands a
  user-initiated one (the Navigation API's `userInitiated`, or on WKWebView,
  which lacks that API, a trusted click on a link) to the browser before the
  engine starts it; with a will-navigate handler set (below), the handler is
  asked about it first, as for any top-level navigation. WebKit treats a script
  the embedder runs (`execute_js`) as a user action, so there a
  `location.href = …` from `execute_js` takes this path too.

### The navigation guard (API 48)

A window's top-level frame loads only:

- the origin of the URL the embedder last navigated it to (`navigate`), so the
  app's own origin, whatever it is (a custom scheme, a loopback server, a dev
  server); the embedder's own navigation is never refused;
- the origins the embedder allows for every window with
  `set_allowed_navigation_origins` (exact origins, `scheme://host[:port]`;
  `laufey::set_allowed_navigation_origins` in Rust);
- `about:blank` and `about:srcdoc`, and, in a window the embedder pointed at a
  `file:` URL, other `file:` URLs.

Any other top-level navigation (a link, `location = …`, a form, a server
redirect, a meta refresh, a script on a timer) is cancelled and logged
(`laufey: <url> is not the app's origin: opening it in the browser instead`). An
`http(s)` destination that passes the URL rule above opens in the user's
browser; anything else (`file:`, `data:`, a custom scheme, `mailto:`) is
dropped. A window hands at most 3 such navigations a second to the browser; the
rest are cancelled and logged, so a page navigating away in a loop cannot flood
the browser. Sub-frames are not checked: what a page may frame is its Content
Security Policy's (`frame-src`).

| Backend   | Where                                                        | Redirects                           |
| --------- | ------------------------------------------------------------ | ----------------------------------- |
| CEF       | `CefRequestHandler::OnBeforeBrowse` (main frame)             | asked again per redirect            |
| WKWebView | `decidePolicyForNavigationAction` (target frame is the main) | asked again per redirect            |
| WebView2  | `NavigationStarting` (main frame only)                       | raised again per redirect           |
| WebKitGTK | `decide-policy`, the main frame's main-resource response     | the final response, after redirects |

WebKitGTK's navigation policy decision does not say which frame it targets, so
that backend refuses the main frame's response instead
(`webkit_response_policy_decision_is_main_frame_main_resource`, WebKitGTK 2.40):
the engine has already sent the request, but nothing from the response is
committed or run. Before 2.40 it stops the main frame's load as it starts or
redirects. With a will-navigate handler set, a navigation of a document that has
no child frames is decided at its navigation action instead (below).

### Will-navigate (API 56)

`laufey::set_will_navigate_handler(|nav| …)` (C ABI: `set_will_navigate_handler`
/ `answer_will_navigate`) sees each top-level navigation a page starts BEFORE
the guard decides it: `nav` carries the window, the URL, the URL of the document
that started it when the engine says, and how it started (`link`, `script`,
`redirect`, `other`). The navigation waits for
`laufey::answer_will_navigate(nav.id, answer)`: `Default` lets the guard decide
as it would have, `Allow` loads it in the window although the guard would refuse
it, `Refuse` cancels it and opens nothing in the browser. An unanswered one is
decided by the guard after 10 seconds; one whose window closes is cancelled. Not
reported: the embedder's own `navigate()`, back / forward and reloads,
`about:blank` / `about:srcdoc`, sub-frames and popups (which keep their own
rule). With no handler nothing waits.

| Backend   | How it waits                                                                                                                                                                                  |
| --------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| WKWebView | the navigation's `decisionHandler` is called with the answer                                                                                                                                  |
| WebKitGTK | the navigation action is held when the document has no child frames, else the main frame's response decision (2.40+; kind `other`, no initiator; an embedder load that redirects is reported) |
| CEF       | cancelled in `OnBeforeBrowse`, then started again by URL when it may load; a non-GET one is not reported                                                                                      |
| WebView2  | cancelled in `NavigationStarting`, then started again by URL when it may load; a non-GET one is not reported                                                                                  |

CEF and WebView2 cannot hold a navigation, so they cancel it and start it again.
A non-GET navigation (a form POST) is never held there: started again it would
carry its body on the window's own authority, whatever frame really submitted it
(a cross-origin sub-frame's `target="_top"` form would arrive as same-origin),
and WebView2 can only start a GET, dropping the body. Such a navigation is not
reported, and the guard decides it at once, as with no handler. WebView2 reports
no method, so laufey reads it from the request's headers: one carrying
`Content-Type` or `Origin` is taken as non-GET. The load started again is let
through by a one-shot token: the window's next navigation start spends it, and
it matches only the load the backend itself started (CEF's direct-load
transition; WebView2's API navigation, with no Referer), never a page's own
navigation to the same URL.

A navigation started again is a new history entry.

WebKitGTK starts a top-level load as soon as its navigation action is let
through, and from then until the load commits or is cancelled the page's own
loads fail (a fetch in flight with "Load failed", a new one with "access control
checks"). Its navigation action names no frame, though: only the response says
whether it is the main frame's. So laufey asks the page's main frame, in an
isolated script world, how many child frames it has (`window.length`): with
none, the navigation can only be the main frame's, and it is held at its action,
before anything starts; the guard decides there too, and the response that
follows is not asked again. A refused navigation then leaves the page exactly as
it was, its loads included. A document with frames (or one too busy to answer
within a second), a redirect, a reload or a history navigation is decided at the
main frame's response as before, where the page's loads made while the embedder
decides fail.

A test can turn on `test_capture_external_opens`: every URL a backend would hand
to the browser (the guard, a popup, the reserved call) is then recorded for
`test_take_external_opens` instead of opened.

A script can also call the reserved `__laufeyOpenExternal(url)` method of the
bridge namespace directly, without a gesture. The backend applies the URL rule
to that call (so it can only ever open an `http(s)` page in the browser) but
cannot see a gesture there, since the call is an ordinary bridge message. With a
will-navigate handler set, the handler sees that call's URL first (kind `other`;
on CEF the calling document's URL as the initiator): `Refuse` drops it, `Allow`
loads it in the window as the embedder's own navigation would, and `Default`
leaves it to the guard.
