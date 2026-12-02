// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The dock / taskbar progress bar (set_dock_progress, API 61), shared by the
// CEF and WebView backends. App-scoped like the badge: the last state is kept
// here, so it survives every window closing and a window created later shows
// it too.
//
//   dock_progress.cc           the portable part: the state, its clamping
//   dock_mac.mm                macOS: the Dock tile's content view
//   dock_progress_win.cc       Windows: ITaskbarList3 on each tracked window
//   launcher_entry_linux.cc    Linux: the launcher's progress (LauncherEntry)
//
// See docs/dock-taskbar.md.

#ifndef LAUFEY_DOCK_PROGRESS_H_
#define LAUFEY_DOCK_PROGRESS_H_

#include <string>

#include "laufey.h"

namespace laufey_common {

// A progress bar as set_dock_progress describes it: `state` is
// LAUFEY_DOCK_PROGRESS_*, `value` 0..1 (0 for NONE and INDETERMINATE).
struct DockProgress {
  int state = LAUFEY_DOCK_PROGRESS_NONE;
  double value = 0;
};

// set_dock_progress's arguments made safe: `value` clamped to 0..1 (NaN is
// 0), an unknown state is NONE, and the value is 0 where the state has none.
DockProgress NormalizeDockProgress(double value, int state);

// The bar now (NONE until set_dock_progress is called). Any thread.
DockProgress CurrentDockProgress();

// set_dock_progress: keeps the state and applies it with the OS's API. Any
// thread.
void SetDockProgress(double value, int state);

#if defined(__APPLE__)
// The Dock tile: the app icon with the bar drawn along its bottom, or the
// plain icon again for NONE. Hops to the main queue.
void SetDockProgressMac(const DockProgress& progress);
#endif

#if defined(_WIN32)
// Follow a top-level window (an HWND): it shows the current state on its
// taskbar button from when the shell creates the button
// ("TaskbarButtonCreated"), and every later state; it is forgotten when it
// is destroyed. Call on the window's own thread, once it exists.
void TrackTaskbarProgressWin(void* hwnd);

// Apply CurrentDockProgress() to every tracked window (posted to each
// window's thread). Any thread.
void ApplyTaskbarProgressWin();
#endif

#if defined(__linux__)
// The bar as the launcher's `progress` / `progress-visible`
// (com.canonical.Unity.LauncherEntry Update, where a dock reads it: see
// SetLauncherEntryBadge). NORMAL, ERROR and PAUSED show the value (the
// launcher has no colours); NONE and INDETERMINATE hide the bar. Returns
// true when a launcher shows it (or it was hidden). Any thread.
bool SetLauncherEntryProgress(const DockProgress& progress);

// Whether a launcher shows the bar here, and why not ("" when it can).
bool LauncherEntryProgressAvailable(std::string* reason);
#endif

}  // namespace laufey_common

#endif  // LAUFEY_DOCK_PROGRESS_H_
