// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The dock badge on Windows as the taskbar button's overlay icon
// (ITaskbarList3::SetOverlayIcon), shared by the CEF and WebView2 backends.
// App-scoped like the progress bar (laufey_dock_progress.h): the badge the
// overlay shows is kept here, so a window created later shows it too.
//
//   dock_badge.cc         the portable part: what the overlay draws for a
//                         badge, its accessible description, the pixels, and
//                         whether small taskbar buttons hide overlays
//   dock_badge_win.cc     Windows: the probe, the icon, SetOverlayIcon
//   dock_progress_win.cc  the tracked windows: each applies the overlay on
//                         its own thread, again on "TaskbarButtonCreated"
//                         and on a DPI change
//
// Where the overlay can't show (no ITaskbarList3, no taskbar, or small
// taskbar buttons, which hide overlays) the badge is the "(N) " title prefix
// (title_badge.cc) and platform_features reports badge "title" with the
// reason. See docs/dock-taskbar.md.

#ifndef LAUFEY_DOCK_BADGE_H_
#define LAUFEY_DOCK_BADGE_H_

#include <cstdint>
#include <string>
#include <vector>

namespace laufey_common {

// What the overlay draws for a badge.
enum class OverlayBadgeKind {
  kNone,  // no badge: the overlay is removed
  kText,  // `text` on the disc: a number up to 99, "99+", or 1-2 characters
  kDot,   // the disc alone: text too long to fit
};

struct OverlayBadge {
  OverlayBadgeKind kind = OverlayBadgeKind::kNone;
  std::string text;         // UTF-8, kText only
  std::string description;  // the overlay's accessible description
};

// The overlay for set_dock_badge's text. Digits are a count: leading zeros
// dropped, more than 99 is "99+" ("1 notification", "N notifications",
// "More than 99 notifications"). Other text of one or two characters (code
// points) is drawn as it is; longer text is a dot. The description of text
// is the text itself. Empty: kNone.
OverlayBadge PlanOverlayBadge(const std::string& badge);

// Whether "small taskbar buttons" hide the overlay: Explorer's
// TaskbarSmallIcons (HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\
// Advanced) is 1. The Windows 10 taskbar draws no overlay on a small button;
// the Windows 11 taskbar (build 22000 and later) ignores the value, so it
// never hides the overlay there. An absent value is large buttons.
bool SmallTaskbarButtonsHideOverlay(bool value_present, uint32_t value,
                                    uint32_t os_build);

// The fill of the overlay's disc, 0xRRGGBB: Windows 11's "critical" red.
constexpr uint32_t kOverlayBadgeColor = 0xC42B1C;

// The overlay's pixels, `size` x `size`, top-down, as straight-alpha
// 0xAARRGGBB: an anti-aliased disc filling the square in
// kOverlayBadgeColor, white where `text_coverage` (size * size, 0-255, the
// rasterised text; empty for none) covers it, clipped to the disc.
std::vector<uint32_t> ComposeOverlayBadgePixels(
    int size, const std::vector<uint8_t>& text_coverage);

// The overlay's size in pixels for a window at `dpi` (16 at 96 DPI).
int OverlayBadgeSizeForDpi(uint32_t dpi);

#if defined(_WIN32)
// set_dock_badge on Windows: keeps the badge for the overlay and has every
// tracked window apply it (posted to each window's thread) when the overlay
// can show here, else clears the overlay. Returns the text the title prefix
// should show: "" when the overlay shows the badge (or it is cleared), the
// badge itself when it can't. Any thread.
std::string SetDockBadgeWin(const std::string& badge);

// Whether the overlay can show the badge now, and why not ("" when it can):
// ITaskbarList3 initialises, a taskbar (Shell_TrayWnd) exists, and small
// taskbar buttons don't hide overlays. Any thread.
bool TaskbarOverlayAvailableWin(std::string* reason);

// The badge the overlay shows now ("" for none). Any thread.
std::string CurrentOverlayBadgeWin();

// The overlay's icon for `badge` at `size` pixels, or null (kNone, or GDI
// failed). The caller destroys it (DestroyIcon).
void* CreateOverlayBadgeIconWin(const OverlayBadge& badge, int size);

// Apply CurrentOverlayBadgeWin() to `hwnd`'s taskbar button through
// `taskbar_list` (the window thread's ITaskbarList3*), sized for the
// window's DPI. On the window's own thread (dock_progress_win.cc's
// subclass).
void ApplyTaskbarOverlayWin(void* hwnd, void* taskbar_list);

// Post the overlay to every window TrackTaskbarProgressWin follows (each
// applies it on its own thread). Any thread. In dock_progress_win.cc.
void PostTaskbarOverlayToTrackedWindowsWin();
#endif

}  // namespace laufey_common

#endif  // LAUFEY_DOCK_BADGE_H_
