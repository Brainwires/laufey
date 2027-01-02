// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

//! Window state, size constraints, screens, title bar / backdrop and app
//! lifetime (API 38). See `docs/window-management.md`.

use std::collections::HashMap;
use std::ffi::{c_char, c_int, c_void, CStr};
use std::sync::{Arc, Mutex, OnceLock};

use crate::io::take_backend_string;
use crate::{api, ffi, try_api, LaufeyBackendApi, Window};

// --- Constants (mirror laufey.h) ---

pub const LAUFEY_WINDOW_STATE_MAXIMIZED: u32 = 1 << 0;
pub const LAUFEY_WINDOW_STATE_MINIMIZED: u32 = 1 << 1;
pub const LAUFEY_WINDOW_STATE_FULLSCREEN: u32 = 1 << 2;

pub const LAUFEY_WINDOW_ACTION_MAXIMIZE: c_int = 1;
pub const LAUFEY_WINDOW_ACTION_UNMAXIMIZE: c_int = 2;
pub const LAUFEY_WINDOW_ACTION_MINIMIZE: c_int = 3;
pub const LAUFEY_WINDOW_ACTION_RESTORE: c_int = 4;
pub const LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN: c_int = 5;
pub const LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN: c_int = 6;

pub const LAUFEY_TITLEBAR_DEFAULT: c_int = 0;
pub const LAUFEY_TITLEBAR_HIDDEN: c_int = 1;
pub const LAUFEY_TITLEBAR_HIDDEN_INSET: c_int = 2;

// API 57: title visibility and toolbar style.
pub const LAUFEY_TITLE_VISIBLE: c_int = 0;
pub const LAUFEY_TITLE_HIDDEN: c_int = 1;
pub const LAUFEY_TOOLBAR_STYLE_AUTOMATIC: c_int = 0;
pub const LAUFEY_TOOLBAR_STYLE_UNIFIED: c_int = 1;
pub const LAUFEY_TOOLBAR_STYLE_UNIFIED_COMPACT: c_int = 2;
pub const LAUFEY_TOOLBAR_STYLE_EXPANDED: c_int = 3;

pub const LAUFEY_BACKDROP_NONE: c_int = 0;
pub const LAUFEY_BACKDROP_MICA: c_int = 1;
pub const LAUFEY_BACKDROP_ACRYLIC: c_int = 2;
pub const LAUFEY_BACKDROP_MICA_ALT: c_int = 3;
pub const LAUFEY_BACKDROP_VIBRANCY: c_int = 4;
pub const LAUFEY_BACKDROP_BLUR: c_int = 5;

pub const LAUFEY_WINDOW_CAP_STATE: u32 = 1 << 0;
pub const LAUFEY_WINDOW_CAP_STATE_EVENTS: u32 = 1 << 1;
pub const LAUFEY_WINDOW_CAP_SIZE_CONSTRAINTS: u32 = 1 << 2;
pub const LAUFEY_WINDOW_CAP_SCREENS: u32 = 1 << 3;
pub const LAUFEY_WINDOW_CAP_DISPLAY_EVENTS: u32 = 1 << 4;
pub const LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN: u32 = 1 << 5;
pub const LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN_INSET: u32 = 1 << 6;
pub const LAUFEY_WINDOW_CAP_TRAFFIC_LIGHT_POSITION: u32 = 1 << 7;
pub const LAUFEY_WINDOW_CAP_BACKDROP_MICA: u32 = 1 << 8;
pub const LAUFEY_WINDOW_CAP_BACKDROP_ACRYLIC: u32 = 1 << 9;
pub const LAUFEY_WINDOW_CAP_BACKDROP_MICA_ALT: u32 = 1 << 10;
pub const LAUFEY_WINDOW_CAP_VIBRANCY: u32 = 1 << 11;
pub const LAUFEY_WINDOW_CAP_NORMAL_BOUNDS: u32 = 1 << 12;
pub const LAUFEY_WINDOW_CAP_KEEP_ALIVE: u32 = 1 << 13;
pub const LAUFEY_WINDOW_CAP_SET_POSITION: u32 = 1 << 14;
// API 39: drag and drop and native file dialogs.
pub const LAUFEY_WINDOW_CAP_FILE_DROP: u32 = 1 << 15;
pub const LAUFEY_WINDOW_CAP_FILE_DROP_ENTER_PATHS: u32 = 1 << 16;
pub const LAUFEY_WINDOW_CAP_FILE_DRAG_OUT: u32 = 1 << 17;
pub const LAUFEY_WINDOW_CAP_FILE_DIALOGS: u32 = 1 << 18;
pub const LAUFEY_WINDOW_CAP_FILE_DIALOG_FILES_AND_DIRECTORIES: u32 = 1 << 19;
pub const LAUFEY_WINDOW_CAP_FILE_DIALOG_MODAL: u32 = 1 << 20;
pub const LAUFEY_WINDOW_CAP_BACKDROP_BLUR: u32 = 1 << 21;
// API 54: native message dialogs.
pub const LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS: u32 = 1 << 22;
// API 57: title visibility and toolbar style.
pub const LAUFEY_WINDOW_CAP_TITLE_HIDDEN: u32 = 1 << 23;
pub const LAUFEY_WINDOW_CAP_TOOLBAR_STYLE: u32 = 1 << 24;
// API 60: the stacking order of the app's windows, and the pointer.
pub const LAUFEY_WINDOW_CAP_Z_ORDER: u32 = 1 << 25;
pub const LAUFEY_WINDOW_CAP_POINTER_STATE: u32 = 1 << 26;
// API 62: set_window_backdrop_ex's vibrancy state and exact corner radius.
pub const LAUFEY_WINDOW_CAP_VIBRANCY_STATE: u32 = 1 << 27;
pub const LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS: u32 = 1 << 28;
// API 70: OS-attached child / owned windows ordered above a parent window.
pub const LAUFEY_WINDOW_CAP_CHILD_WINDOW: u32 = 1 << 29;
// API 71: native OS speech recognition (macOS SFSpeechRecognizer, Windows WinRT).
pub const LAUFEY_WINDOW_CAP_SPEECH_RECOGNITION: u32 = 1 << 30;
// API 74: show_window_inactive shows a window without activating or stealing
// focus.
pub const LAUFEY_WINDOW_CAP_SHOW_INACTIVE: u32 = 1 << 31;

pub const LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW: c_int = 0;
pub const LAUFEY_VIBRANCY_STATE_ACTIVE: c_int = 1;
pub const LAUFEY_VIBRANCY_STATE_INACTIVE: c_int = 2;

/// The button that clicks (the right one for a user who swapped them): a
/// bit of [`PointerState::buttons`], as a DOM `MouseEvent.buttons`.
pub const LAUFEY_POINTER_BUTTON_PRIMARY: u32 = 1 << 0;
/// The context-menu button.
pub const LAUFEY_POINTER_BUTTON_SECONDARY: u32 = 1 << 1;
/// The middle button (the wheel).
pub const LAUFEY_POINTER_BUTTON_AUXILIARY: u32 = 1 << 2;

// --- Types ---

/// Where a window is: maximized, minimized and / or fullscreen. All false is
/// the normal state.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct WindowState {
  pub maximized: bool,
  pub minimized: bool,
  pub fullscreen: bool,
}

impl WindowState {
  /// From `LAUFEY_WINDOW_STATE_*` bits (unknown bits are ignored).
  pub fn from_bits(bits: u32) -> Self {
    Self {
      maximized: bits & LAUFEY_WINDOW_STATE_MAXIMIZED != 0,
      minimized: bits & LAUFEY_WINDOW_STATE_MINIMIZED != 0,
      fullscreen: bits & LAUFEY_WINDOW_STATE_FULLSCREEN != 0,
    }
  }

  pub fn bits(&self) -> u32 {
    let mut bits = 0;
    if self.maximized {
      bits |= LAUFEY_WINDOW_STATE_MAXIMIZED;
    }
    if self.minimized {
      bits |= LAUFEY_WINDOW_STATE_MINIMIZED;
    }
    if self.fullscreen {
      bits |= LAUFEY_WINDOW_STATE_FULLSCREEN;
    }
    bits
  }

  pub fn is_normal(&self) -> bool {
    !self.maximized && !self.minimized && !self.fullscreen
  }
}

/// A change of [`WindowState`], with the state before it.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WindowStateEvent {
  pub window_id: u32,
  pub state: WindowState,
  pub previous: WindowState,
}

/// A window's size limits, in [`Window::set_size`] units. 0 on an axis means
/// "no limit" there.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct SizeConstraints {
  pub min_width: i32,
  pub min_height: i32,
  pub max_width: i32,
  pub max_height: i32,
}

/// A rectangle in screen space (the [`Window::get_position`] space).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct Rect {
  pub x: i32,
  pub y: i32,
  pub width: i32,
  pub height: i32,
}

/// One display. Every rectangle is in the [`Window::get_position`] space of
/// this backend, so a window position can be compared with it directly.
#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct Screen {
  /// Identifies the display while it stays connected. Within the JS safe
  /// integer range.
  pub id: i64,
  pub bounds: Rect,
  /// The bounds minus the menu bar, dock, taskbar and panels.
  pub work_area: Rect,
  /// Physical pixels per DIP.
  pub scale_factor: f64,
  pub is_primary: bool,
}

impl From<&ffi::laufey_screen> for Screen {
  fn from(s: &ffi::laufey_screen) -> Self {
    Screen {
      id: s.id,
      bounds: Rect {
        x: s.x,
        y: s.y,
        width: s.width,
        height: s.height,
      },
      work_area: Rect {
        x: s.work_x,
        y: s.work_y,
        width: s.work_width,
        height: s.work_height,
      },
      scale_factor: s.scale_factor,
      is_primary: s.is_primary,
    }
  }
}

/// Title bar styles for [`Window::set_titlebar_style`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TitlebarStyle {
  Default,
  /// Transparent title bar, content under it, system buttons overlaid.
  Hidden,
  /// `Hidden` with the macOS traffic lights inset.
  HiddenInset,
}

impl TitlebarStyle {
  fn raw(self) -> c_int {
    match self {
      TitlebarStyle::Default => LAUFEY_TITLEBAR_DEFAULT,
      TitlebarStyle::Hidden => LAUFEY_TITLEBAR_HIDDEN,
      TitlebarStyle::HiddenInset => LAUFEY_TITLEBAR_HIDDEN_INSET,
    }
  }
}

/// Whether the title bar draws the window's title, for
/// [`Window::set_title_visibility`] (API 57).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TitleVisibility {
  Visible,
  /// No title text; the title bar, its buttons and its drag behaviour stay,
  /// and the title still names the window in the Dock / taskbar, the Window
  /// menu, Mission Control and alt-tab.
  Hidden,
}

impl TitleVisibility {
  fn raw(self) -> c_int {
    match self {
      TitleVisibility::Visible => LAUFEY_TITLE_VISIBLE,
      TitleVisibility::Hidden => LAUFEY_TITLE_HIDDEN,
    }
  }
}

/// How an (empty) toolbar lays the macOS title bar out, for
/// [`Window::set_toolbar_style`] (API 57, macOS 11+).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ToolbarStyle {
  /// No toolbar of the window's own.
  Automatic,
  /// One tall bar, the title left-aligned (Finder, Safari).
  Unified,
  /// [`ToolbarStyle::Unified`], shorter.
  UnifiedCompact,
  /// The title on its own row above the toolbar.
  Expanded,
}

impl ToolbarStyle {
  fn raw(self) -> c_int {
    match self {
      ToolbarStyle::Automatic => LAUFEY_TOOLBAR_STYLE_AUTOMATIC,
      ToolbarStyle::Unified => LAUFEY_TOOLBAR_STYLE_UNIFIED,
      ToolbarStyle::UnifiedCompact => LAUFEY_TOOLBAR_STYLE_UNIFIED_COMPACT,
      ToolbarStyle::Expanded => LAUFEY_TOOLBAR_STYLE_EXPANDED,
    }
  }
}

/// macOS vibrancy materials (NSVisualEffectMaterial).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VibrancyMaterial {
  Titlebar = 3,
  Selection = 4,
  Menu = 5,
  Popover = 6,
  Sidebar = 7,
  HeaderView = 10,
  Sheet = 11,
  WindowBackground = 12,
  Hud = 13,
  FullscreenUi = 15,
  Tooltip = 17,
  ContentBackground = 18,
  UnderWindowBackground = 21,
  UnderPageBackground = 22,
}

/// What [`Window::set_backdrop`] puts behind the page.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Backdrop {
  None,
  /// Windows 11 Mica.
  Mica,
  /// Windows 11 Acrylic.
  Acrylic,
  /// Windows 11 tabbed Mica.
  MicaAlt,
  /// macOS NSVisualEffectView.
  Vibrancy(VibrancyMaterial),
  /// The compositor's blur behind the window (KDE Plasma's KWin, on Wayland
  /// and X11; the WebView backend).
  Blur,
}

impl Backdrop {
  fn raw(self) -> (c_int, c_int) {
    match self {
      Backdrop::None => (LAUFEY_BACKDROP_NONE, 0),
      Backdrop::Mica => (LAUFEY_BACKDROP_MICA, 0),
      Backdrop::Acrylic => (LAUFEY_BACKDROP_ACRYLIC, 0),
      Backdrop::MicaAlt => (LAUFEY_BACKDROP_MICA_ALT, 0),
      Backdrop::Vibrancy(m) => (LAUFEY_BACKDROP_VIBRANCY, m as c_int),
      Backdrop::Blur => (LAUFEY_BACKDROP_BLUR, 0),
    }
  }
}

/// When macOS vibrancy blurs (NSVisualEffectState, API 62).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum VibrancyState {
  /// Blur while the window is key, the flat inactive material otherwise
  /// (what [`Window::set_backdrop`] gives). A window that never becomes key,
  /// such as a non-activating overlay, never blurs.
  #[default]
  FollowsWindow,
  /// Always blur.
  Active,
  /// Never blur (the inactive material).
  Inactive,
}

impl VibrancyState {
  fn raw(self) -> c_int {
    match self {
      VibrancyState::FollowsWindow => LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW,
      VibrancyState::Active => LAUFEY_VIBRANCY_STATE_ACTIVE,
      VibrancyState::Inactive => LAUFEY_VIBRANCY_STATE_INACTIVE,
    }
  }
}

/// The options of [`Window::set_backdrop_with_options`] (API 62). The default
/// is what [`Window::set_backdrop`] does.
#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct BackdropOptions {
  /// For [`Backdrop::Vibrancy`] only (see
  /// [`WindowCapabilities::vibrancy_state`]).
  pub vibrancy_state: VibrancyState,
  /// Round the window's corners to this many points (0: square); `None`
  /// leaves them as the OS draws them. Exact where
  /// [`WindowCapabilities::backdrop_corner_radius`] says so (macOS
  /// vibrancy: clamped to half the window's shorter side when applied);
  /// Windows 11 picks DWM's square, small-round or round corners.
  pub corner_radius: Option<f64>,
}

/// Why [`Window::set_backdrop_with_options`] refused its options.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum BackdropOptionsError {
  /// `corner_radius` was negative, NaN or infinite.
  InvalidCornerRadius(f64),
}

impl std::fmt::Display for BackdropOptionsError {
  fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
    match self {
      BackdropOptionsError::InvalidCornerRadius(r) => write!(
        f,
        "corner radius must be a finite number of points, 0 or more (got {r})"
      ),
    }
  }
}

impl std::error::Error for BackdropOptionsError {}

impl BackdropOptions {
  /// `Err` for a negative, NaN or infinite corner radius. A huge finite one
  /// is fine: the backend clamps it to the window.
  pub fn validate(&self) -> Result<(), BackdropOptionsError> {
    match self.corner_radius {
      Some(r) if !r.is_finite() || r < 0.0 => {
        Err(BackdropOptionsError::InvalidCornerRadius(r))
      }
      _ => Ok(()),
    }
  }

  /// `(vibrancy_state, corner_radius)` as `set_window_backdrop_ex` takes
  /// them: no radius is -1.
  fn raw(&self) -> (c_int, f64) {
    (
      self.vibrancy_state.raw(),
      self.corner_radius.unwrap_or(-1.0),
    )
  }
}

fn set_backdrop_with(
  api: &LaufeyBackendApi,
  window_id: u32,
  backdrop: Backdrop,
  options: BackdropOptions,
) -> Result<bool, BackdropOptionsError> {
  options.validate()?;
  let (kind, material) = backdrop.raw();
  if let Some(f) = api.set_window_backdrop_ex {
    let (state, radius) = options.raw();
    return Ok(unsafe {
      f(api.backend_data, window_id, kind, material, state, radius)
    });
  }
  // A backend from before API 62 applies the backdrop alone, ignoring the
  // options as a backend that can't honour them does.
  Ok(match api.set_window_backdrop {
    Some(f) => unsafe { f(api.backend_data, window_id, kind, material) },
    None => false,
  })
}

/// The pointer, as the OS reports it now ([`pointer_state`], API 60).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct PointerState {
  /// Where it is, in the [`Window::get_position`] space of this backend.
  pub x: i32,
  pub y: i32,
  /// The buttons held (`LAUFEY_POINTER_BUTTON_*`).
  pub buttons: u32,
  /// The app's window a click there would go to: `None` over another
  /// application's window, the desktop, a menu, or a window that lets clicks
  /// through.
  pub window_id: Option<u32>,
}

/// What this backend can do on this OS (see `LAUFEY_WINDOW_CAP_*`).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct WindowCapabilities {
  pub bits: u32,
}

impl WindowCapabilities {
  pub fn has(&self, cap: u32) -> bool {
    self.bits & cap == cap
  }
  pub fn state(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_STATE)
  }
  pub fn state_events(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_STATE_EVENTS)
  }
  pub fn size_constraints(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_SIZE_CONSTRAINTS)
  }
  pub fn screens(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_SCREENS)
  }
  pub fn display_events(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_DISPLAY_EVENTS)
  }
  pub fn titlebar_hidden(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN)
  }
  pub fn titlebar_hidden_inset(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_TITLEBAR_HIDDEN_INSET)
  }
  pub fn traffic_light_position(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_TRAFFIC_LIGHT_POSITION)
  }
  pub fn mica(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_BACKDROP_MICA)
  }
  pub fn acrylic(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_BACKDROP_ACRYLIC)
  }
  pub fn mica_alt(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_BACKDROP_MICA_ALT)
  }
  pub fn vibrancy(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_VIBRANCY)
  }
  /// [`BackdropOptions::vibrancy_state`] is honoured (macOS WKWebView).
  pub fn vibrancy_state(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_VIBRANCY_STATE)
  }
  /// [`BackdropOptions::corner_radius`] is honoured exactly (macOS WKWebView
  /// vibrancy; Windows 11 rounds to DWM's corners without reporting it).
  pub fn backdrop_corner_radius(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS)
  }
  /// [`Backdrop::Blur`] works (KWin's blur on Linux).
  pub fn blur(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_BACKDROP_BLUR)
  }
  pub fn normal_bounds(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_NORMAL_BOUNDS)
  }
  pub fn keep_alive(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_KEEP_ALIVE)
  }
  pub fn set_position(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_SET_POSITION)
  }
  /// The file-drop handler fires (API 39).
  pub fn file_drop(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_FILE_DROP)
  }
  /// ENTER / OVER already carry the paths (not only the count).
  pub fn file_drop_enter_paths(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_FILE_DROP_ENTER_PATHS)
  }
  /// `start_file_drag` works.
  pub fn file_drag_out(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_FILE_DRAG_OUT)
  }
  /// `show_file_dialog` works.
  pub fn file_dialogs(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_FILE_DIALOGS)
  }
  /// One open dialog can pick files and directories (macOS).
  pub fn file_dialog_files_and_directories(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_FILE_DIALOG_FILES_AND_DIRECTORIES)
  }
  /// A dialog given a window is modal to it.
  pub fn file_dialog_modal(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_FILE_DIALOG_MODAL)
  }
  /// `show_message_dialog` works, with no window open too (API 54).
  pub fn message_dialogs(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS)
  }
  /// [`Window::set_title_visibility`] can hide the title (API 57): macOS,
  /// Windows, and Linux where GTK draws the title bars.
  pub fn title_hidden(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_TITLE_HIDDEN)
  }
  /// [`Window::set_toolbar_style`] works (API 57, macOS 11+).
  pub fn toolbar_style(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_TOOLBAR_STYLE)
  }
  /// [`window_z_order`] answers (API 60): macOS, Windows, Linux on X11.
  pub fn z_order(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_Z_ORDER)
  }
  /// [`pointer_state`] answers (API 60): macOS, Windows, Linux on X11.
  pub fn pointer_state(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_POINTER_STATE)
  }
  /// OS-attached child windows (`WindowOptions::parent`, API 70) work with
  /// z-ordering above the parent and positioning: macOS, Windows, Linux on X11.
  pub fn child_window(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_CHILD_WINDOW)
  }
  /// Native OS speech-to-text recognition (`speech_recognition_start`, API 71):
  /// macOS `SFSpeechRecognizer`, Windows WinRT `SpeechRecognizer`.
  pub fn speech_recognition(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_SPEECH_RECOGNITION)
  }
  /// [`Window::show_inactive`] shows a window without activating the app or
  /// stealing focus (API 74).
  pub fn show_inactive(&self) -> bool {
    self.has(LAUFEY_WINDOW_CAP_SHOW_INACTIVE)
  }
}

// --- Free functions ---

/// What this backend can do on this OS (none on backends older than API 38).
/// Any thread.
pub fn window_capabilities() -> WindowCapabilities {
  window_capabilities_with(api())
}

fn window_capabilities_with(api: &LaufeyBackendApi) -> WindowCapabilities {
  WindowCapabilities {
    bits: match api.window_capabilities {
      Some(f) => unsafe { f(api.backend_data) },
      None => 0,
    },
  }
}

/// The connected displays, primary first (empty when the backend can't tell).
/// Any thread.
pub fn screens() -> Vec<Screen> {
  screens_with(api())
}

fn screens_with(api: &LaufeyBackendApi) -> Vec<Screen> {
  let Some(f) = api.get_screens else {
    return Vec::new();
  };
  // The count can change between the two calls (a display plugged in);
  // retry with the new size a few times.
  let mut buf: Vec<ffi::laufey_screen> = Vec::new();
  for _ in 0..4 {
    let cap = buf.len();
    let n = unsafe { f(api.backend_data, buf.as_mut_ptr(), cap) };
    if n <= cap {
      buf.truncate(n);
      return buf.iter().map(Screen::from).collect();
    }
    buf = vec![unsafe { std::mem::zeroed() }; n];
  }
  buf.iter().map(Screen::from).collect()
}

/// The app's windows as the OS stacks them now, front to back, by id: only
/// the ones on screen (not a hidden or minimized window, nor one on another
/// Space / virtual desktop / workspace). `None` where the backend can't tell
/// ([`WindowCapabilities::z_order`]: a Wayland session, Winit). Any thread
/// (it waits for the UI thread).
pub fn window_z_order() -> Option<Vec<u32>> {
  let api = api();
  window_z_order_with(api, window_capabilities_with(api))
}

fn window_z_order_with(
  api: &LaufeyBackendApi,
  caps: WindowCapabilities,
) -> Option<Vec<u32>> {
  let f = api.get_window_z_order?;
  if !caps.z_order() {
    return None;
  }
  // A window can open between the two calls; retry with the new size.
  let mut buf: Vec<u32> = Vec::new();
  for _ in 0..4 {
    let cap = buf.len();
    let n = unsafe { f(api.backend_data, buf.as_mut_ptr(), cap) };
    if n <= cap {
      buf.truncate(n);
      return Some(buf);
    }
    buf = vec![0; n];
  }
  Some(buf)
}

/// Where the pointer is, the buttons held and the app's window under it,
/// asked of the OS now: it answers while the pointer is outside every window
/// of the app and during a drag another window started. Poll it for the
/// length of a gesture. `None` where the backend can't tell
/// ([`WindowCapabilities::pointer_state`]: a Wayland session, Winit). Any
/// thread (it waits for the UI thread).
pub fn pointer_state() -> Option<PointerState> {
  pointer_state_with(api())
}

fn pointer_state_with(api: &LaufeyBackendApi) -> Option<PointerState> {
  let f = api.get_pointer_state?;
  let mut raw = ffi::laufey_pointer_state_t {
    x: 0,
    y: 0,
    buttons: 0,
    window_id: 0,
  };
  if !unsafe { f(api.backend_data, &mut raw) } {
    return None;
  }
  Some(PointerState {
    x: raw.x,
    y: raw.y,
    buttons: raw.buttons,
    window_id: (raw.window_id != 0).then_some(raw.window_id),
  })
}

/// Whether the event loop ends when the last window closes (the default).
/// A tray / menu-bar app passes `false` and ends through [`crate::quit`].
pub fn set_quit_on_last_window_closed(quit: bool) {
  let api = api();
  if let Some(f) = api.set_quit_on_last_window_closed {
    unsafe { f(api.backend_data, quit) };
  }
}

type DisplayHandler = Arc<dyn Fn() + Send + Sync>;

fn display_handler() -> &'static Mutex<Option<DisplayHandler>> {
  static STORE: OnceLock<Mutex<Option<DisplayHandler>>> = OnceLock::new();
  STORE.get_or_init(|| Mutex::new(None))
}

unsafe extern "C" fn display_changed_trampoline(_user_data: *mut c_void) {
  let handler = display_handler().lock().unwrap().clone();
  if let Some(handler) = handler {
    handler();
  }
}

/// Register the (single, process-wide) handler for display changes: a display
/// added or removed, or a change of arrangement, work area or scale. Call
/// [`screens`] in it for the new layout. Fires on the backend UI thread.
/// Replaces any previous handler.
pub fn on_display_changed<F>(handler: F)
where
  F: Fn() + Send + Sync + 'static,
{
  *display_handler().lock().unwrap() = Some(Arc::new(handler));
  let api = api();
  if let Some(f) = api.set_display_changed_handler {
    unsafe {
      f(
        api.backend_data,
        Some(display_changed_trampoline),
        std::ptr::null_mut(),
      )
    };
  }
}

// --- Window-state events ---

type StateHandler = Arc<dyn Fn(WindowStateEvent) + Send + Sync>;

fn state_handlers() -> &'static Mutex<HashMap<u32, StateHandler>> {
  static STORE: OnceLock<Mutex<HashMap<u32, StateHandler>>> = OnceLock::new();
  STORE.get_or_init(|| Mutex::new(HashMap::new()))
}

unsafe extern "C" fn window_state_trampoline(
  _user_data: *mut c_void,
  window_id: u32,
  state: u32,
  previous: u32,
) {
  // Clone out and release the lock before calling (the handler may call
  // back into the backend).
  let handler = state_handlers().lock().unwrap().get(&window_id).cloned();
  if let Some(handler) = handler {
    handler(WindowStateEvent {
      window_id,
      state: WindowState::from_bits(state),
      previous: WindowState::from_bits(previous),
    });
  }
}

fn ensure_state_handler() {
  static ONCE: OnceLock<()> = OnceLock::new();
  ONCE.get_or_init(|| {
    if let Some(api) = try_api() {
      if let Some(f) = api.set_window_state_handler {
        unsafe {
          f(
            api.backend_data,
            Some(window_state_trampoline),
            std::ptr::null_mut(),
          )
        };
      }
    }
  });
}

/// Register a handler for `window_id`'s state changes (maximize, unmaximize,
/// minimize, restore, enter / leave fullscreen). Fires on the backend UI
/// thread after the OS applied the change.
pub fn on_window_state_change<F>(window_id: u32, handler: F)
where
  F: Fn(WindowStateEvent) + Send + Sync + 'static,
{
  ensure_state_handler();
  state_handlers()
    .lock()
    .unwrap()
    .insert(window_id, Arc::new(handler));
}

// --- Window methods ---

impl Window {
  fn apply_state_action(&self, action: c_int) {
    let api = api();
    if let Some(f) = api.set_window_state {
      unsafe { f(api.backend_data, self.id(), action) };
    }
  }

  /// Maximize the window (zoom on macOS). Asynchronous where the OS animates
  /// it; [`Window::on_state_change`] reports when it took effect.
  pub fn maximize(&self) {
    self.apply_state_action(LAUFEY_WINDOW_ACTION_MAXIMIZE);
  }

  pub fn unmaximize(&self) {
    self.apply_state_action(LAUFEY_WINDOW_ACTION_UNMAXIMIZE);
  }

  pub fn minimize(&self) {
    self.apply_state_action(LAUFEY_WINDOW_ACTION_MINIMIZE);
  }

  /// Un-minimize: back to the state the window had before it was minimized.
  pub fn restore(&self) {
    self.apply_state_action(LAUFEY_WINDOW_ACTION_RESTORE);
  }

  pub fn set_fullscreen(&self, fullscreen: bool) {
    self.apply_state_action(if fullscreen {
      LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN
    } else {
      LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN
    });
  }

  /// The window's state as the OS reports it now (normal on backends older
  /// than API 38).
  pub fn get_state(&self) -> WindowState {
    let api = api();
    match api.get_window_state {
      Some(f) => {
        WindowState::from_bits(unsafe { f(api.backend_data, self.id()) })
      }
      None => WindowState::default(),
    }
  }

  pub fn is_maximized(&self) -> bool {
    self.get_state().maximized
  }

  pub fn is_minimized(&self) -> bool {
    self.get_state().minimized
  }

  pub fn is_fullscreen(&self) -> bool {
    self.get_state().fullscreen
  }

  /// See [`on_window_state_change`].
  pub fn on_state_change<F>(self, handler: F) -> Self
  where
    F: Fn(WindowStateEvent) + Send + Sync + 'static,
  {
    on_window_state_change(self.id(), handler);
    self
  }

  /// Set the size limits (in [`Window::set_size`] units; 0 = none on that
  /// axis). The OS enforces them while the user resizes, `set_size` clamps
  /// to them, and a window outside the new range is resized into it.
  pub fn set_size_constraints(&self, c: SizeConstraints) {
    let api = api();
    if let Some(f) = api.set_window_size_constraints {
      unsafe {
        f(
          api.backend_data,
          self.id(),
          c.min_width,
          c.min_height,
          c.max_width,
          c.max_height,
        )
      };
    }
  }

  pub fn get_size_constraints(&self) -> SizeConstraints {
    let api = api();
    let mut c = SizeConstraints::default();
    if let Some(f) = api.get_window_size_constraints {
      unsafe {
        f(
          api.backend_data,
          self.id(),
          &mut c.min_width,
          &mut c.min_height,
          &mut c.max_width,
          &mut c.max_height,
        )
      };
    }
    c
  }

  /// Set the minimum size, keeping the maximum.
  pub fn set_min_size(&self, width: i32, height: i32) {
    let mut c = self.get_size_constraints();
    c.min_width = width;
    c.min_height = height;
    self.set_size_constraints(c);
  }

  /// Set the maximum size, keeping the minimum.
  pub fn set_max_size(&self, width: i32, height: i32) {
    let mut c = self.get_size_constraints();
    c.max_width = width;
    c.max_height = height;
    self.set_size_constraints(c);
  }

  pub fn get_min_size(&self) -> (i32, i32) {
    let c = self.get_size_constraints();
    (c.min_width, c.min_height)
  }

  pub fn get_max_size(&self) -> (i32, i32) {
    let c = self.get_size_constraints();
    (c.max_width, c.max_height)
  }

  /// The id of the [`Screen`] the window is on, or `None` when unknown.
  pub fn get_screen_id(&self) -> Option<i64> {
    let api = api();
    let id = match api.get_window_screen {
      Some(f) => unsafe { f(api.backend_data, self.id()) },
      None => 0,
    };
    (id != 0).then_some(id)
  }

  /// The [`Screen`] the window is on.
  pub fn get_screen(&self) -> Option<Screen> {
    let id = self.get_screen_id()?;
    screens().into_iter().find(|s| s.id == id)
  }

  /// Change the title bar style. Returns `false` (nothing changes) where the
  /// backend can't (everything but macOS).
  pub fn set_titlebar_style(&self, style: TitlebarStyle) -> bool {
    let api = api();
    match api.set_window_titlebar_style {
      Some(f) => unsafe { f(api.backend_data, self.id(), style.raw()) },
      None => false,
    }
  }

  /// Show or hide the title text, keeping the native title bar, its buttons
  /// and its drag behaviour (API 57). Returns `false` (nothing changes) for
  /// a frameless window, under a Linux window manager's decorations, on
  /// Winit and on older backends; see
  /// [`WindowCapabilities::title_hidden`].
  pub fn set_title_visibility(&self, visibility: TitleVisibility) -> bool {
    set_title_visibility_with(api(), self.id(), visibility)
  }

  /// Lay the macOS title bar out with an empty toolbar in `style` (API 57,
  /// macOS 11+; [`ToolbarStyle::Automatic`] removes it). Returns `false`
  /// (nothing changes) under [`TitlebarStyle::Hidden`] for anything but
  /// `Automatic`, for a frameless window, off macOS and on older backends;
  /// see [`WindowCapabilities::toolbar_style`].
  pub fn set_toolbar_style(&self, style: ToolbarStyle) -> bool {
    set_toolbar_style_with(api(), self.id(), style)
  }

  /// Move the macOS traffic lights so the close button's top-left sits at
  /// `(x, y)` points from the window's top-left corner (y measured down from
  /// the frame's top edge; the title bar area becomes `y + button height +
  /// y` tall, so `y = 12` centres the 14 pt buttons on a 38 pt top bar).
  /// Applies while the content extends under the title bar
  /// ([`TitlebarStyle::Hidden`] / [`TitlebarStyle::HiddenInset`]); a normal
  /// title bar keeps the system layout until it is hidden, and fullscreen
  /// keeps the system's. `None` puts them back. Returns `false` where
  /// unsupported.
  pub fn set_traffic_light_position(
    &self,
    position: Option<(i32, i32)>,
  ) -> bool {
    let api = api();
    let (x, y) = position.unwrap_or((-1, -1));
    match api.set_window_traffic_light_position {
      Some(f) => unsafe { f(api.backend_data, self.id(), x, y) },
      None => false,
    }
  }

  /// Put a [`Backdrop`] behind the page (it shows where the page's
  /// background is transparent). Returns `false` (nothing changes) where
  /// this backend / OS can't show it; see [`window_capabilities`].
  pub fn set_backdrop(&self, backdrop: Backdrop) -> bool {
    let api = api();
    let (kind, material) = backdrop.raw();
    match api.set_window_backdrop {
      Some(f) => unsafe { f(api.backend_data, self.id(), kind, material) },
      None => false,
    }
  }

  /// [`Window::set_backdrop`] with [`BackdropOptions`] (API 62): the vibrancy
  /// state and rounded corners. The call replaces the whole backdrop setup,
  /// so the default options undo an earlier call's. `Err` for invalid
  /// options (nothing changes); otherwise what [`Window::set_backdrop`]
  /// returns. The options are honoured where
  /// [`WindowCapabilities::vibrancy_state`] and
  /// [`WindowCapabilities::backdrop_corner_radius`] say (Windows 11 maps the
  /// radius to DWM's corners) and ignored elsewhere, a backend from before
  /// API 62 included.
  pub fn set_backdrop_with_options(
    &self,
    backdrop: Backdrop,
    options: BackdropOptions,
  ) -> Result<bool, BackdropOptionsError> {
    set_backdrop_with(api(), self.id(), backdrop, options)
  }

  /// Shows this window without activating the application or stealing keyboard
  /// focus (API 74; see [`WindowCapabilities::show_inactive`]).
  pub fn show_inactive(&self) {
    show_window_inactive_with(api(), self.id());
  }

  /// The bounds the window returns to when it leaves the maximized,
  /// minimized or fullscreen state (the current bounds for a normal window):
  /// position as [`Window::get_position`], size as [`Window::get_size`].
  /// What an app persists to reopen the window where the user left it.
  pub fn get_normal_bounds(&self) -> Option<Rect> {
    let api = api();
    let f = api.get_window_normal_bounds?;
    let mut r = Rect::default();
    let ok = unsafe {
      f(
        api.backend_data,
        self.id(),
        &mut r.x,
        &mut r.y,
        &mut r.width,
        &mut r.height,
      )
    };
    ok.then_some(r)
  }
}

fn set_title_visibility_with(
  api: &LaufeyBackendApi,
  window_id: u32,
  visibility: TitleVisibility,
) -> bool {
  match api.set_window_title_visibility {
    Some(f) => unsafe { f(api.backend_data, window_id, visibility.raw()) },
    None => false,
  }
}

fn set_toolbar_style_with(
  api: &LaufeyBackendApi,
  window_id: u32,
  style: ToolbarStyle,
) -> bool {
  match api.set_window_toolbar_style {
    Some(f) => unsafe { f(api.backend_data, window_id, style.raw()) },
    None => false,
  }
}

fn show_window_inactive_with(api: &LaufeyBackendApi, window_id: u32) {
  if let Some(f) = api.show_window_inactive {
    unsafe { f(api.backend_data, window_id) };
  }
}

// --- App activation & OS accessibility settings (API 74) --------------------

/// Returns `true` if this application is currently the active / foreground
/// application (works even when zero windows are open on macOS; API 74).
pub fn is_app_active() -> bool {
  is_app_active_with(api())
}

fn is_app_active_with(api: &LaufeyBackendApi) -> bool {
  match api.is_app_active {
    Some(f) => unsafe { f(api.backend_data) },
    None => false,
  }
}

type AppActivationHandler = Arc<dyn Fn(bool) + Send + Sync>;

fn app_activation_handler() -> &'static Mutex<Option<AppActivationHandler>> {
  static SLOT: OnceLock<Mutex<Option<AppActivationHandler>>> = OnceLock::new();
  SLOT.get_or_init(|| Mutex::new(None))
}

unsafe extern "C" fn app_activation_trampoline(
  active: bool,
  _user_data: *mut c_void,
) {
  let handler = app_activation_handler().lock().unwrap().clone();
  if let Some(handler) = handler {
    handler(active);
  }
}

/// Registers a callback fired whenever the application's active state changes
/// (API 74). Replaces any previous handler.
pub fn on_app_activation<F>(handler: F)
where
  F: Fn(bool) + Send + Sync + 'static,
{
  *app_activation_handler().lock().unwrap() = Some(Arc::new(handler));
  let api = api();
  if let Some(f) = api.set_app_activation_handler {
    unsafe {
      f(
        api.backend_data,
        Some(app_activation_trampoline),
        std::ptr::null_mut(),
      )
    };
  }
}

/// Removes the application activation handler (API 74).
pub fn clear_app_activation_handler() {
  let api = api();
  if let Some(f) = api.set_app_activation_handler {
    unsafe { f(api.backend_data, None, std::ptr::null_mut()) };
  }
  *app_activation_handler().lock().unwrap() = None;
}

/// Reads the OS accessibility settings as JSON (API 74):
/// `{"reduceMotion":bool,"highContrast":bool,"invertedColors":bool,"reduceTransparency":bool,"screenReader":bool}`.
pub fn get_accessibility_settings() -> Option<String> {
  get_accessibility_settings_with(api())
}

fn get_accessibility_settings_with(api: &LaufeyBackendApi) -> Option<String> {
  let f = api.get_accessibility_settings?;
  let mut ptr: *mut c_char = std::ptr::null_mut();
  let ok = unsafe { f(api.backend_data, &mut ptr) };
  if !ok {
    return None;
  }
  unsafe { take_backend_string(api, ptr) }
}

type AccessibilityHandler = Arc<dyn Fn(&str) + Send + Sync>;

fn accessibility_handler() -> &'static Mutex<Option<AccessibilityHandler>> {
  static SLOT: OnceLock<Mutex<Option<AccessibilityHandler>>> = OnceLock::new();
  SLOT.get_or_init(|| Mutex::new(None))
}

unsafe extern "C" fn accessibility_trampoline(
  settings_json: *const c_char,
  _user_data: *mut c_void,
) {
  if settings_json.is_null() {
    return;
  }
  let json = unsafe { CStr::from_ptr(settings_json) }.to_string_lossy();
  let handler = accessibility_handler().lock().unwrap().clone();
  if let Some(handler) = handler {
    handler(&json);
  }
}

/// Registers a callback fired whenever OS accessibility settings change
/// (API 74). Replaces any previous handler.
pub fn on_accessibility_changed<F>(handler: F)
where
  F: Fn(&str) + Send + Sync + 'static,
{
  *accessibility_handler().lock().unwrap() = Some(Arc::new(handler));
  let api = api();
  if let Some(f) = api.set_accessibility_handler {
    unsafe {
      f(
        api.backend_data,
        Some(accessibility_trampoline),
        std::ptr::null_mut(),
      )
    };
  }
}

/// Removes the OS accessibility change handler (API 74).
pub fn clear_accessibility_handler() {
  let api = api();
  if let Some(f) = api.set_accessibility_handler {
    unsafe { f(api.backend_data, None, std::ptr::null_mut()) };
  }
  *accessibility_handler().lock().unwrap() = None;
}

#[cfg(test)]
mod tests {
  use super::*;

  #[test]
  fn window_state_bits_round_trip() {
    for bits in 0..8u32 {
      assert_eq!(WindowState::from_bits(bits).bits(), bits);
    }
    let s = WindowState::from_bits(
      LAUFEY_WINDOW_STATE_MAXIMIZED | LAUFEY_WINDOW_STATE_MINIMIZED | 0x100,
    );
    assert!(s.maximized && s.minimized && !s.fullscreen);
    assert!(!s.is_normal());
    assert!(WindowState::default().is_normal());
  }

  #[test]
  fn backdrop_and_titlebar_encode_like_the_header() {
    assert_eq!(Backdrop::None.raw(), (0, 0));
    assert_eq!(Backdrop::Mica.raw(), (1, 0));
    assert_eq!(Backdrop::Acrylic.raw(), (2, 0));
    assert_eq!(Backdrop::MicaAlt.raw(), (3, 0));
    assert_eq!(
      Backdrop::Vibrancy(VibrancyMaterial::Sidebar).raw(),
      (4, ffi::LAUFEY_VIBRANCY_SIDEBAR as c_int)
    );
    assert_eq!(
      VibrancyMaterial::UnderPageBackground as c_int,
      ffi::LAUFEY_VIBRANCY_UNDER_PAGE_BACKGROUND as c_int
    );
    assert_eq!(
      Backdrop::Blur.raw(),
      (ffi::LAUFEY_BACKDROP_BLUR as c_int, 0)
    );
    assert_eq!(
      LAUFEY_WINDOW_CAP_BACKDROP_BLUR,
      ffi::LAUFEY_WINDOW_CAP_BACKDROP_BLUR
    );
    assert_eq!(TitlebarStyle::HiddenInset.raw(), 2);
    assert_eq!(
      LAUFEY_WINDOW_CAP_SET_POSITION,
      ffi::LAUFEY_WINDOW_CAP_SET_POSITION
    );
    assert_eq!(
      LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN,
      ffi::LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN as c_int
    );
  }

  #[test]
  fn backdrop_options_validate_the_radius() {
    let ok = |r: Option<f64>| {
      BackdropOptions {
        corner_radius: r,
        ..Default::default()
      }
      .validate()
    };
    assert_eq!(ok(None), Ok(()));
    assert_eq!(ok(Some(0.0)), Ok(()));
    assert_eq!(ok(Some(12.5)), Ok(()));
    // Huge is fine here: the backend clamps it to half the shorter side.
    assert_eq!(ok(Some(1e12)), Ok(()));
    assert_eq!(
      ok(Some(-1.0)),
      Err(BackdropOptionsError::InvalidCornerRadius(-1.0))
    );
    assert!(matches!(
      ok(Some(f64::NAN)),
      Err(BackdropOptionsError::InvalidCornerRadius(r)) if r.is_nan()
    ));
    assert!(ok(Some(f64::INFINITY)).is_err());
    assert!(ok(Some(f64::NEG_INFINITY)).is_err());
    assert!(ok(Some(-0.0)).is_ok());
  }

  #[test]
  fn backdrop_options_encode_like_the_header() {
    assert_eq!(BackdropOptions::default().raw(), (0, -1.0));
    let o = BackdropOptions {
      vibrancy_state: VibrancyState::Active,
      corner_radius: Some(14.0),
    };
    assert_eq!(o.raw(), (ffi::LAUFEY_VIBRANCY_STATE_ACTIVE as c_int, 14.0));
    assert_eq!(
      VibrancyState::Inactive.raw(),
      ffi::LAUFEY_VIBRANCY_STATE_INACTIVE as c_int
    );
    assert_eq!(
      VibrancyState::FollowsWindow.raw(),
      ffi::LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW as c_int
    );
    assert_eq!(
      LAUFEY_WINDOW_CAP_VIBRANCY_STATE,
      ffi::LAUFEY_WINDOW_CAP_VIBRANCY_STATE
    );
    assert_eq!(
      LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS,
      ffi::LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS
    );
  }

  static LAST_EX: Mutex<Option<(u32, c_int, c_int, c_int, f64)>> =
    Mutex::new(None);

  unsafe extern "C" fn fake_ex(
    _: *mut c_void,
    id: u32,
    backdrop: c_int,
    material: c_int,
    state: c_int,
    radius: f64,
  ) -> bool {
    *LAST_EX.lock().unwrap() = Some((id, backdrop, material, state, radius));
    true
  }

  unsafe extern "C" fn fake_plain(
    _: *mut c_void,
    _: u32,
    _: c_int,
    _: c_int,
  ) -> bool {
    true
  }

  #[test]
  fn set_backdrop_with_options_reaches_the_backend() {
    let hud = Backdrop::Vibrancy(VibrancyMaterial::Hud);
    let opts = BackdropOptions {
      vibrancy_state: VibrancyState::Active,
      corner_radius: Some(1e9),
    };
    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    // No backend entry points: nothing applies.
    assert_eq!(
      set_backdrop_with(&fake, 7, hud, BackdropOptions::default()),
      Ok(false)
    );
    // A backend from before API 62: the plain backdrop, the options
    // ignored.
    fake.set_window_backdrop = Some(fake_plain);
    assert_eq!(
      set_backdrop_with(&fake, 7, hud, BackdropOptions::default()),
      Ok(true)
    );
    assert_eq!(set_backdrop_with(&fake, 7, hud, opts), Ok(true));
    // API 62: the options pass through; the radius unclamped (the backend
    // clamps it to the window it applies to).
    fake.set_window_backdrop_ex = Some(fake_ex);
    assert_eq!(set_backdrop_with(&fake, 7, hud, opts), Ok(true));
    assert_eq!(
      *LAST_EX.lock().unwrap(),
      Some((
        7,
        LAUFEY_BACKDROP_VIBRANCY,
        13,
        LAUFEY_VIBRANCY_STATE_ACTIVE,
        1e9
      ))
    );
    // Invalid options never reach it.
    *LAST_EX.lock().unwrap() = None;
    let bad = BackdropOptions {
      corner_radius: Some(-2.0),
      ..Default::default()
    };
    assert!(set_backdrop_with(&fake, 7, hud, bad).is_err());
    assert_eq!(*LAST_EX.lock().unwrap(), None);
    // The defaults go through set_window_backdrop_ex too, undoing an
    // earlier call's options.
    assert_eq!(
      set_backdrop_with(&fake, 7, Backdrop::None, BackdropOptions::default()),
      Ok(true)
    );
    assert_eq!(
      *LAST_EX.lock().unwrap(),
      Some((7, LAUFEY_BACKDROP_NONE, 0, 0, -1.0))
    );
  }

  unsafe extern "C" fn fake_caps(_: *mut c_void) -> u32 {
    LAUFEY_WINDOW_CAP_STATE | LAUFEY_WINDOW_CAP_VIBRANCY
  }

  #[test]
  fn capabilities_follow_the_bits() {
    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(window_capabilities_with(&fake).bits, 0);
    fake.window_capabilities = Some(fake_caps);
    let caps = window_capabilities_with(&fake);
    assert!(caps.state() && caps.vibrancy());
    assert!(!caps.mica() && !caps.screens() && !caps.keep_alive());
    assert!(!caps.blur());
    assert!(!caps.message_dialogs());
    let caps = WindowCapabilities {
      bits: LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS,
    };
    assert!(caps.message_dialogs() && !caps.file_dialogs());
    assert_eq!(
      LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS,
      ffi::LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS
    );
  }

  #[test]
  fn title_options_encode_like_the_header() {
    assert_eq!(
      TitleVisibility::Visible.raw(),
      ffi::LAUFEY_TITLE_VISIBLE as c_int
    );
    assert_eq!(
      TitleVisibility::Hidden.raw(),
      ffi::LAUFEY_TITLE_HIDDEN as c_int
    );
    assert_eq!(
      ToolbarStyle::Automatic.raw(),
      ffi::LAUFEY_TOOLBAR_STYLE_AUTOMATIC as c_int
    );
    assert_eq!(
      ToolbarStyle::Unified.raw(),
      ffi::LAUFEY_TOOLBAR_STYLE_UNIFIED as c_int
    );
    assert_eq!(
      ToolbarStyle::UnifiedCompact.raw(),
      ffi::LAUFEY_TOOLBAR_STYLE_UNIFIED_COMPACT as c_int
    );
    assert_eq!(
      ToolbarStyle::Expanded.raw(),
      ffi::LAUFEY_TOOLBAR_STYLE_EXPANDED as c_int
    );
    assert_eq!(
      LAUFEY_WINDOW_CAP_TITLE_HIDDEN,
      ffi::LAUFEY_WINDOW_CAP_TITLE_HIDDEN
    );
    assert_eq!(
      LAUFEY_WINDOW_CAP_TOOLBAR_STYLE,
      ffi::LAUFEY_WINDOW_CAP_TOOLBAR_STYLE
    );
    let caps = WindowCapabilities {
      bits: LAUFEY_WINDOW_CAP_TITLE_HIDDEN,
    };
    assert!(caps.title_hidden() && !caps.toolbar_style());
    assert_eq!(
      LAUFEY_WINDOW_CAP_CHILD_WINDOW,
      ffi::LAUFEY_WINDOW_CAP_CHILD_WINDOW
    );
    let child_caps = WindowCapabilities {
      bits: LAUFEY_WINDOW_CAP_CHILD_WINDOW,
    };
    assert!(child_caps.child_window() && !caps.child_window());
  }

  static TITLE_CALLS: Mutex<Vec<(&'static str, u32, c_int)>> =
    Mutex::new(Vec::new());

  unsafe extern "C" fn fake_title_visibility(
    _: *mut c_void,
    window_id: u32,
    visibility: c_int,
  ) -> bool {
    TITLE_CALLS
      .lock()
      .unwrap()
      .push(("visibility", window_id, visibility));
    true
  }

  unsafe extern "C" fn fake_toolbar_style(
    _: *mut c_void,
    window_id: u32,
    style: c_int,
  ) -> bool {
    TITLE_CALLS
      .lock()
      .unwrap()
      .push(("toolbar", window_id, style));
    // The backend refuses an unknown style, as laufey.h says.
    style <= LAUFEY_TOOLBAR_STYLE_EXPANDED
  }

  #[test]
  fn title_setters_reach_the_backend_or_answer_false() {
    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    // A backend without the entry points (Winit, an older one): false.
    assert!(!set_title_visibility_with(
      &fake,
      3,
      TitleVisibility::Hidden
    ));
    assert!(!set_toolbar_style_with(&fake, 3, ToolbarStyle::Unified));
    fake.set_window_title_visibility = Some(fake_title_visibility);
    fake.set_window_toolbar_style = Some(fake_toolbar_style);
    assert!(set_title_visibility_with(&fake, 3, TitleVisibility::Hidden));
    assert!(set_toolbar_style_with(
      &fake,
      4,
      ToolbarStyle::UnifiedCompact
    ));
    assert_eq!(
      *TITLE_CALLS.lock().unwrap(),
      vec![
        ("visibility", 3, LAUFEY_TITLE_HIDDEN),
        ("toolbar", 4, LAUFEY_TOOLBAR_STYLE_UNIFIED_COMPACT)
      ]
    );
  }

  static SCREEN_COUNT: std::sync::atomic::AtomicUsize =
    std::sync::atomic::AtomicUsize::new(2);

  unsafe extern "C" fn fake_screens(
    _: *mut c_void,
    out: *mut ffi::laufey_screen,
    cap: usize,
  ) -> usize {
    let n = SCREEN_COUNT.load(std::sync::atomic::Ordering::SeqCst);
    for i in 0..n.min(cap) {
      let s = &mut *out.add(i);
      s.id = 100 + i as i64;
      s.x = i as i32 * 1920;
      s.width = 1920;
      s.height = 1080;
      s.work_y = 25;
      s.work_width = 1920;
      s.work_height = 1055;
      s.scale_factor = 2.0;
      s.is_primary = i == 0;
    }
    n
  }

  #[test]
  fn screens_are_read_with_a_growing_buffer() {
    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert!(screens_with(&fake).is_empty());
    fake.get_screens = Some(fake_screens);
    let screens = screens_with(&fake);
    assert_eq!(screens.len(), 2);
    assert_eq!(screens[0].id, 100);
    assert!(screens[0].is_primary && !screens[1].is_primary);
    assert_eq!(
      screens[1].bounds,
      Rect {
        x: 1920,
        y: 0,
        width: 1920,
        height: 1080
      }
    );
    assert_eq!(screens[0].work_area.y, 25);
    assert_eq!(screens[0].work_area.height, 1055);
    assert_eq!(screens[0].scale_factor, 2.0);
  }

  static ORDER: Mutex<Vec<u32>> = Mutex::new(Vec::new());

  unsafe extern "C" fn fake_z_order(
    _: *mut c_void,
    out: *mut u32,
    cap: usize,
  ) -> usize {
    let order = ORDER.lock().unwrap();
    for (i, id) in order.iter().enumerate().take(cap) {
      *out.add(i) = *id;
    }
    order.len()
  }

  #[test]
  fn z_order_is_read_with_a_growing_buffer_and_only_when_reported() {
    assert_eq!(LAUFEY_WINDOW_CAP_Z_ORDER, ffi::LAUFEY_WINDOW_CAP_Z_ORDER);
    assert_eq!(
      LAUFEY_WINDOW_CAP_POINTER_STATE,
      ffi::LAUFEY_WINDOW_CAP_POINTER_STATE
    );
    let caps = WindowCapabilities {
      bits: LAUFEY_WINDOW_CAP_Z_ORDER,
    };
    assert!(caps.z_order() && !caps.pointer_state());
    let none = WindowCapabilities::default();

    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    // no function (an older or Winit backend), or no capability (Wayland)
    assert_eq!(window_z_order_with(&fake, caps), None);
    fake.get_window_z_order = Some(fake_z_order);
    assert_eq!(window_z_order_with(&fake, none), None);

    *ORDER.lock().unwrap() = vec![];
    assert_eq!(window_z_order_with(&fake, caps), Some(vec![]));
    *ORDER.lock().unwrap() = vec![7, 3, 12];
    assert_eq!(window_z_order_with(&fake, caps), Some(vec![7, 3, 12]));
  }

  unsafe extern "C" fn fake_pointer(
    _: *mut c_void,
    out: *mut ffi::laufey_pointer_state_t,
  ) -> bool {
    let out = &mut *out;
    out.x = -40;
    out.y = 900;
    out.buttons =
      LAUFEY_POINTER_BUTTON_PRIMARY | LAUFEY_POINTER_BUTTON_AUXILIARY;
    out.window_id = 5;
    true
  }

  unsafe extern "C" fn fake_pointer_outside(
    _: *mut c_void,
    out: *mut ffi::laufey_pointer_state_t,
  ) -> bool {
    let out = &mut *out;
    out.x = 10;
    out.y = 20;
    true
  }

  unsafe extern "C" fn fake_pointer_unsupported(
    _: *mut c_void,
    _: *mut ffi::laufey_pointer_state_t,
  ) -> bool {
    false
  }

  #[test]
  fn pointer_state_maps_no_window_and_no_answer() {
    assert_eq!(
      LAUFEY_POINTER_BUTTON_PRIMARY,
      ffi::LAUFEY_POINTER_BUTTON_PRIMARY
    );
    assert_eq!(
      LAUFEY_POINTER_BUTTON_SECONDARY,
      ffi::LAUFEY_POINTER_BUTTON_SECONDARY
    );
    assert_eq!(
      LAUFEY_POINTER_BUTTON_AUXILIARY,
      ffi::LAUFEY_POINTER_BUTTON_AUXILIARY
    );
    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert_eq!(pointer_state_with(&fake), None);
    fake.get_pointer_state = Some(fake_pointer);
    assert_eq!(
      pointer_state_with(&fake),
      Some(PointerState {
        x: -40,
        y: 900,
        buttons: 5,
        window_id: Some(5),
      })
    );
    fake.get_pointer_state = Some(fake_pointer_outside);
    assert_eq!(
      pointer_state_with(&fake),
      Some(PointerState {
        x: 10,
        y: 20,
        buttons: 0,
        window_id: None,
      })
    );
    fake.get_pointer_state = Some(fake_pointer_unsupported);
    assert_eq!(pointer_state_with(&fake), None);
  }

  #[test]
  fn state_trampoline_routes_per_window() {
    let seen: Arc<Mutex<Vec<WindowStateEvent>>> = Arc::default();
    let sink = seen.clone();
    state_handlers()
      .lock()
      .unwrap()
      .insert(4242, Arc::new(move |ev| sink.lock().unwrap().push(ev)));
    unsafe {
      window_state_trampoline(
        std::ptr::null_mut(),
        4242,
        LAUFEY_WINDOW_STATE_FULLSCREEN,
        0,
      );
      // Another window without a handler: ignored.
      window_state_trampoline(std::ptr::null_mut(), 4243, 1, 0);
    }
    let seen = seen.lock().unwrap();
    assert_eq!(seen.len(), 1);
    assert_eq!(seen[0].window_id, 4242);
    assert!(seen[0].state.fullscreen);
    assert!(seen[0].previous.is_normal());
  }

  #[test]
  fn api74_show_inactive_app_active_and_accessibility() {
    assert_eq!(
      LAUFEY_WINDOW_CAP_SHOW_INACTIVE,
      ffi::LAUFEY_WINDOW_CAP_SHOW_INACTIVE
    );
    let caps = WindowCapabilities {
      bits: LAUFEY_WINDOW_CAP_SHOW_INACTIVE,
    };
    assert!(caps.show_inactive());

    let mut fake: LaufeyBackendApi = unsafe { std::mem::zeroed() };
    assert!(!is_app_active_with(&fake));
    assert_eq!(get_accessibility_settings_with(&fake), None);

    static SHOWN_ID: Mutex<u32> = Mutex::new(0);
    unsafe extern "C" fn fake_show_inactive(_: *mut c_void, id: u32) {
      *SHOWN_ID.lock().unwrap() = id;
    }
    unsafe extern "C" fn fake_is_app_active(_: *mut c_void) -> bool {
      true
    }
    unsafe extern "C" fn fake_get_a11y(
      _: *mut c_void,
      out: *mut *mut c_char,
    ) -> bool {
      let s = std::ffi::CString::new(
        r#"{"reduceMotion":true,"highContrast":false,"invertedColors":false,"reduceTransparency":true,"screenReader":false}"#,
      )
      .unwrap();
      unsafe { *out = s.into_raw() };
      true
    }
    unsafe extern "C" fn fake_string_free(_: *mut c_void, s: *mut c_char) {
      if !s.is_null() {
        drop(unsafe { std::ffi::CString::from_raw(s) });
      }
    }

    fake.show_window_inactive = Some(fake_show_inactive);
    fake.is_app_active = Some(fake_is_app_active);
    fake.get_accessibility_settings = Some(fake_get_a11y);
    fake.string_free = Some(fake_string_free);

    show_window_inactive_with(&fake, 77);
    assert_eq!(*SHOWN_ID.lock().unwrap(), 77);
    assert!(is_app_active_with(&fake));
    let json = get_accessibility_settings_with(&fake).unwrap();
    assert!(json.contains(r#""reduceMotion":true"#));
    assert!(json.contains(r#""reduceTransparency":true"#));

    let seen_active: Arc<Mutex<Vec<bool>>> = Arc::default();
    let sink_active = seen_active.clone();
    *app_activation_handler().lock().unwrap() = Some(Arc::new(move |a| {
      sink_active.lock().unwrap().push(a);
    }));
    unsafe {
      app_activation_trampoline(true, std::ptr::null_mut());
      app_activation_trampoline(false, std::ptr::null_mut());
    }
    *app_activation_handler().lock().unwrap() = None;
    assert_eq!(*seen_active.lock().unwrap(), vec![true, false]);

    let seen_a11y: Arc<Mutex<Vec<String>>> = Arc::default();
    let sink_a11y = seen_a11y.clone();
    *accessibility_handler().lock().unwrap() = Some(Arc::new(move |s| {
      sink_a11y.lock().unwrap().push(s.to_owned());
    }));
    let payload = std::ffi::CString::new(r#"{"reduceMotion":true}"#).unwrap();
    unsafe {
      accessibility_trampoline(payload.as_ptr(), std::ptr::null_mut());
    }
    *accessibility_handler().lock().unwrap() = None;
    assert_eq!(*seen_a11y.lock().unwrap(), vec![r#"{"reduceMotion":true}"#]);
  }
}
