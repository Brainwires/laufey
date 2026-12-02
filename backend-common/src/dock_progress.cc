// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The portable half of the dock progress bar (laufey_dock_progress.h): the
// app's one state, clamped, and the hand-off to the OS's part.

#include "laufey_dock_progress.h"

#include <cmath>
#include <mutex>

namespace laufey_common {

namespace {

std::mutex& ProgressMutex() {
  static std::mutex m;
  return m;
}

DockProgress& ProgressState() {
  static DockProgress state;
  return state;
}

}  // namespace

DockProgress NormalizeDockProgress(double value, int state) {
  DockProgress p;
  switch (state) {
    case LAUFEY_DOCK_PROGRESS_NORMAL:
    case LAUFEY_DOCK_PROGRESS_ERROR:
    case LAUFEY_DOCK_PROGRESS_PAUSED:
      p.state = state;
      p.value = std::isnan(value) ? 0 : std::fmin(1.0, std::fmax(0.0, value));
      break;
    case LAUFEY_DOCK_PROGRESS_INDETERMINATE:
      p.state = state;
      break;
    default:
      break;  // NONE, or a state this build doesn't know: no bar.
  }
  return p;
}

DockProgress CurrentDockProgress() {
  std::lock_guard<std::mutex> lock(ProgressMutex());
  return ProgressState();
}

void SetDockProgress(double value, int state) {
  DockProgress p = NormalizeDockProgress(value, state);
  {
    std::lock_guard<std::mutex> lock(ProgressMutex());
    ProgressState() = p;
  }
#if defined(__APPLE__)
  SetDockProgressMac(p);
#elif defined(_WIN32)
  ApplyTaskbarProgressWin();
#elif defined(__linux__)
  SetLauncherEntryProgress(p);
#endif
}

}  // namespace laufey_common
