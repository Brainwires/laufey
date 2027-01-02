// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// laufey_backdrop_options.h (API 62): set_window_backdrop_ex's options made
// safe (the state, the radius clamped to the window, the Windows corner
// preference) and the ABI's numbers. No OS.

#include "laufey_backdrop_options.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

using namespace laufey_common;

static void TestVibrancyState() {
  EXPECT(NormalizeVibrancyState(LAUFEY_VIBRANCY_STATE_ACTIVE) ==
         LAUFEY_VIBRANCY_STATE_ACTIVE);
  EXPECT(NormalizeVibrancyState(LAUFEY_VIBRANCY_STATE_INACTIVE) ==
         LAUFEY_VIBRANCY_STATE_INACTIVE);
  EXPECT(NormalizeVibrancyState(LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW) ==
         LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW);
  // A value this build doesn't know follows the window, as before API 62.
  EXPECT(NormalizeVibrancyState(3) == LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW);
  EXPECT(NormalizeVibrancyState(-1) == LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW);
}

static void TestCornerRadius() {
  // Negative and NaN: the OS's own corners.
  EXPECT(ClampBackdropCornerRadius(-1, 400, 300) < 0);
  EXPECT(ClampBackdropCornerRadius(NAN, 400, 300) < 0);
  // In range: as given.
  EXPECT(ClampBackdropCornerRadius(0, 400, 300) == 0);
  EXPECT(ClampBackdropCornerRadius(12, 400, 300) == 12);
  // Huge: half the shorter side (a pill, never overlapping corners).
  EXPECT(ClampBackdropCornerRadius(1e9, 400, 300) == 150);
  EXPECT(ClampBackdropCornerRadius(1e9, 30, 500) == 15);
  EXPECT(ClampBackdropCornerRadius(INFINITY, 40, 40) == 20);
  // A window with no size yet: square.
  EXPECT(ClampBackdropCornerRadius(12, 0, 0) == 0);
  EXPECT(ClampBackdropCornerRadius(12, -5, 100) == 0);
}

static void TestWinCornerPreference() {
  EXPECT(WinCornerPreferenceForRadius(-1) == 0);   // DWMWCP_DEFAULT
  EXPECT(WinCornerPreferenceForRadius(NAN) == 0);  // DWMWCP_DEFAULT
  EXPECT(WinCornerPreferenceForRadius(0) == 1);    // DWMWCP_DONOTROUND
  EXPECT(WinCornerPreferenceForRadius(4) == 3);    // DWMWCP_ROUNDSMALL
  EXPECT(WinCornerPreferenceForRadius(5.9) == 3);  // DWMWCP_ROUNDSMALL
  EXPECT(WinCornerPreferenceForRadius(6) == 2);    // DWMWCP_ROUND
  EXPECT(WinCornerPreferenceForRadius(24) == 2);   // DWMWCP_ROUND
}

static void TestWinActiveAcrylicComposition() {
  // Windows D4 (API 74): only ACRYLIC + ACTIVE uses
  // SetWindowCompositionAttribute(ACCENT_ENABLE_ACRYLICBLURBEHIND).
  EXPECT(WinShouldUseActiveAcrylicComposition(LAUFEY_BACKDROP_ACRYLIC,
                                              LAUFEY_VIBRANCY_STATE_ACTIVE));
  EXPECT(!WinShouldUseActiveAcrylicComposition(
      LAUFEY_BACKDROP_ACRYLIC, LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW));
  EXPECT(!WinShouldUseActiveAcrylicComposition(LAUFEY_BACKDROP_ACRYLIC,
                                               LAUFEY_VIBRANCY_STATE_INACTIVE));
  EXPECT(!WinShouldUseActiveAcrylicComposition(LAUFEY_BACKDROP_ACRYLIC, 99));
  EXPECT(!WinShouldUseActiveAcrylicComposition(LAUFEY_BACKDROP_NONE,
                                               LAUFEY_VIBRANCY_STATE_ACTIVE));
  EXPECT(!WinShouldUseActiveAcrylicComposition(LAUFEY_BACKDROP_MICA,
                                               LAUFEY_VIBRANCY_STATE_ACTIVE));
  EXPECT(!WinShouldUseActiveAcrylicComposition(LAUFEY_BACKDROP_MICA_ALT,
                                               LAUFEY_VIBRANCY_STATE_ACTIVE));
}

static void TestAbiNumbers() {
  // The header's numbers are the ABI (and NSVisualEffectState's): never
  // renumber them.
  EXPECT(LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW == 0);
  EXPECT(LAUFEY_VIBRANCY_STATE_ACTIVE == 1);
  EXPECT(LAUFEY_VIBRANCY_STATE_INACTIVE == 2);
  EXPECT(LAUFEY_WINDOW_CAP_VIBRANCY_STATE == (1u << 27));
  EXPECT(LAUFEY_WINDOW_CAP_BACKDROP_CORNER_RADIUS == (1u << 28));
  EXPECT(LAUFEY_WINDOW_CAP_SHOW_INACTIVE == (1u << 31));
}

int main() {
  TestVibrancyState();
  TestCornerRadius();
  TestWinCornerPreference();
  TestWinActiveAcrylicComposition();
  TestAbiNumbers();
  std::printf("laufey_backdrop_options_test: ok\n");
  return 0;
}
