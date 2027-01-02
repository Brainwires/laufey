// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// The portable half of set_window_backdrop_ex (laufey_backdrop_options.h).

#include "laufey_backdrop_options.h"

#include <algorithm>
#include <cmath>

namespace laufey_common {

int NormalizeVibrancyState(int state) {
  switch (state) {
    case LAUFEY_VIBRANCY_STATE_ACTIVE:
    case LAUFEY_VIBRANCY_STATE_INACTIVE:
      return state;
    default:
      return LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW;
  }
}

double ClampBackdropCornerRadius(double radius, double width, double height) {
  if (std::isnan(radius) || radius < 0)
    return -1;
  double half = std::min(width, height) / 2;
  if (std::isnan(half) || half < 0)
    half = 0;
  return std::min(radius, half);
}

int WinCornerPreferenceForRadius(double radius) {
  if (std::isnan(radius) || radius < 0)
    return 0;  // DWMWCP_DEFAULT
  if (radius == 0)
    return 1;  // DWMWCP_DONOTROUND
  if (radius < kWinRoundCornerThreshold)
    return 3;  // DWMWCP_ROUNDSMALL
  return 2;    // DWMWCP_ROUND
}

bool WinShouldUseActiveAcrylicComposition(int backdrop, int vibrancy_state) {
  return backdrop == LAUFEY_BACKDROP_ACRYLIC &&
         NormalizeVibrancyState(vibrancy_state) == LAUFEY_VIBRANCY_STATE_ACTIVE;
}

}  // namespace laufey_common
