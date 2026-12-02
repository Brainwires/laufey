// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// laufey_dock_progress.h (API 61): set_dock_progress's arguments made safe
// (the value clamped, NaN, unknown states) and the ABI's numbers. No OS.

#include "laufey_dock_progress.h"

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

static void TestNormalize() {
  DockProgress p = NormalizeDockProgress(0.25, LAUFEY_DOCK_PROGRESS_NORMAL);
  EXPECT(p.state == LAUFEY_DOCK_PROGRESS_NORMAL && p.value == 0.25);
  EXPECT(NormalizeDockProgress(2, LAUFEY_DOCK_PROGRESS_NORMAL).value == 1);
  EXPECT(NormalizeDockProgress(-1, LAUFEY_DOCK_PROGRESS_PAUSED).value == 0);
  EXPECT(NormalizeDockProgress(NAN, LAUFEY_DOCK_PROGRESS_ERROR).value == 0);
  EXPECT(NormalizeDockProgress(0.5, LAUFEY_DOCK_PROGRESS_ERROR).state ==
         LAUFEY_DOCK_PROGRESS_ERROR);
  // No value where the state has none.
  p = NormalizeDockProgress(0.5, LAUFEY_DOCK_PROGRESS_INDETERMINATE);
  EXPECT(p.state == LAUFEY_DOCK_PROGRESS_INDETERMINATE && p.value == 0);
  p = NormalizeDockProgress(0.5, LAUFEY_DOCK_PROGRESS_NONE);
  EXPECT(p.state == LAUFEY_DOCK_PROGRESS_NONE && p.value == 0);
  // A state this build doesn't know: no bar.
  EXPECT(NormalizeDockProgress(0.5, 99).state == LAUFEY_DOCK_PROGRESS_NONE);
  EXPECT(NormalizeDockProgress(0.5, -1).state == LAUFEY_DOCK_PROGRESS_NONE);
  // No bar until one is set.
  EXPECT(CurrentDockProgress().state == LAUFEY_DOCK_PROGRESS_NONE);
}

static void TestAbiNumbers() {
  // The header's numbers are the ABI: never renumber them.
  EXPECT(LAUFEY_DOCK_PROGRESS_NONE == 0);
  EXPECT(LAUFEY_DOCK_PROGRESS_NORMAL == 1);
  EXPECT(LAUFEY_DOCK_PROGRESS_INDETERMINATE == 2);
  EXPECT(LAUFEY_DOCK_PROGRESS_ERROR == 3);
  EXPECT(LAUFEY_DOCK_PROGRESS_PAUSED == 4);
}

int main() {
  TestNormalize();
  TestAbiNumbers();
  std::printf("laufey_dock_progress_test: ok\n");
  return 0;
}
