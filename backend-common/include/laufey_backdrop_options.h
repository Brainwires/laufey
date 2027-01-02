// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// set_window_backdrop_ex's options made safe (API 62), shared by the
// WebView and CEF backends: the vibrancy state, the corner radius clamped to
// the window, and the Windows 11 corner preference a radius maps to. No OS
// API here; window_mac.mm and window_win.cc apply the result. See
// docs/window-management.md.

#ifndef LAUFEY_BACKDROP_OPTIONS_H_
#define LAUFEY_BACKDROP_OPTIONS_H_

#include "laufey.h"

namespace laufey_common {

// A LAUFEY_VIBRANCY_STATE_* as given, or FOLLOWS_WINDOW for a value this
// build doesn't know.
int NormalizeVibrancyState(int state);

// The radius to apply to a `width` x `height` window: negative (the OS's own
// corners) for a negative or NaN `radius`, else `radius` clamped to half the
// shorter side (and to 0 for a zero or negative size).
double ClampBackdropCornerRadius(double radius, double width, double height);

// DWM_WINDOW_CORNER_PREFERENCE for a radius (Windows 11): DWMWCP_DEFAULT (0)
// for a negative or NaN radius, DWMWCP_DONOTROUND (1) for 0,
// DWMWCP_ROUNDSMALL (3) under kWinRoundCornerThreshold, DWMWCP_ROUND (2)
// from it on. DWM draws 4 and 8 pixel corners; 6 is half way.
constexpr double kWinRoundCornerThreshold = 6;
int WinCornerPreferenceForRadius(double radius);

// Windows D4 (API 74): whether set_window_backdrop_ex should apply
// SetWindowCompositionAttribute(ACCENT_ENABLE_ACRYLICBLURBEHIND) so Acrylic
// stays blurred even on inactive/unfocused windows, rather than DWM's
// DWMWA_SYSTEMBACKDROP_TYPE (which flattens Acrylic on focus loss).
bool WinShouldUseActiveAcrylicComposition(int backdrop, int vibrancy_state);

}  // namespace laufey_common

#endif  // LAUFEY_BACKDROP_OPTIONS_H_
