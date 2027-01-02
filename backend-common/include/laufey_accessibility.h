// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// OS accessibility settings and change notifications (API 74).
// JSON shape:
//   {"reduceMotion":bool,"highContrast":bool,"invertedColors":bool,
//    "reduceTransparency":bool,"screenReader":bool}

#ifndef LAUFEY_ACCESSIBILITY_H_
#define LAUFEY_ACCESSIBILITY_H_

#include <string>

#include "laufey.h"

namespace laufey_common {

struct AccessibilitySettings {
  bool reduce_motion = false;
  bool high_contrast = false;
  bool inverted_colors = false;
  bool reduce_transparency = false;
  bool screen_reader = false;

  bool operator==(const AccessibilitySettings& other) const {
    return reduce_motion == other.reduce_motion &&
           high_contrast == other.high_contrast &&
           inverted_colors == other.inverted_colors &&
           reduce_transparency == other.reduce_transparency &&
           screen_reader == other.screen_reader;
  }
  bool operator!=(const AccessibilitySettings& other) const {
    return !(*this == other);
  }
};

// Serializes `settings` to the canonical API 74 JSON object.
std::string FormatAccessibilitySettingsJson(
    const AccessibilitySettings& settings);

// Allocates a NUL-terminated copy of the formatted JSON with std::malloc
// (caller frees via string_free).
char* DupAccessibilitySettingsJson(const AccessibilitySettings& settings);

// Stores / clears the global accessibility change handler. Thread-safe.
// Returns true if the handler became non-null (caller should ensure the
// platform observer is installed on the UI thread).
bool StoreAccessibilityHandler(laufey_accessibility_fn handler,
                               void* user_data);

// Fires the registered handler with `settings` (deduplicated against the last
// emitted value unless `force` is true). Safe to call from any thread; platform
// observers call it on the UI thread.
void EmitAccessibilitySettings(const AccessibilitySettings& settings,
                               bool force = false);

// Platform hooks (implemented in accessibility_mac.mm, accessibility_win.cc,
// accessibility_linux.cc).
#if defined(__APPLE__)
AccessibilitySettings MacReadAccessibilitySettings();
bool MacGetAccessibilitySettingsJson(char** json_out);
void MacSetAccessibilityHandler(laufey_accessibility_fn handler,
                                void* user_data);
#endif

#if defined(_WIN32)
AccessibilitySettings WinReadAccessibilitySettings();
bool WinGetAccessibilitySettingsJson(char** json_out);
void WinSetAccessibilityHandler(laufey_accessibility_fn handler,
                                void* user_data);
// Called from WndProc / DisplayWatcherProc on WM_SETTINGCHANGE.
void WinNotifyAccessibilityMaybeChanged();
#endif

#if defined(__linux__)
// Must be called on the GTK main thread.
AccessibilitySettings LinuxReadAccessibilitySettings();
// Installs GTK/GSettings observers on the GTK main thread (idempotent).
void LinuxInstallAccessibilityWatcher();
// Must be called on the GTK main thread.
void LinuxNotifyAccessibilityMaybeChanged();
#endif

}  // namespace laufey_common

#endif  // LAUFEY_ACCESSIBILITY_H_
