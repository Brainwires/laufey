// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// macOS OS accessibility settings and notifications (API 74) via NSWorkspace.

#import <Cocoa/Cocoa.h>

#include <mutex>

#include "laufey_accessibility.h"
#include "laufey_ui_tasks.h"

namespace laufey_common {

namespace {

std::mutex g_mac_a11y_obs_mutex;
id g_mac_a11y_observer = nil;

AccessibilitySettings ReadOnMain() {
  AccessibilitySettings s;
  NSWorkspace* ws = [NSWorkspace sharedWorkspace];
  if (!ws)
    return s;
  s.reduce_motion = [ws accessibilityDisplayShouldReduceMotion] != NO;
  s.high_contrast = [ws accessibilityDisplayShouldIncreaseContrast] != NO;
  s.inverted_colors = [ws accessibilityDisplayShouldInvertColors] != NO;
  s.reduce_transparency =
      [ws accessibilityDisplayShouldReduceTransparency] != NO;
  if ([ws respondsToSelector:@selector(isVoiceOverEnabled)]) {
    s.screen_reader = [ws isVoiceOverEnabled] != NO;
  }
  return s;
}

void EnsureMacObserver(bool enabled) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(g_mac_a11y_obs_mutex);
      NSNotificationCenter* ws_center =
          [[NSWorkspace sharedWorkspace] notificationCenter];
      if (!enabled) {
        if (g_mac_a11y_observer) {
          [ws_center removeObserver:g_mac_a11y_observer];
          g_mac_a11y_observer = nil;
        }
        return;
      }
      if (g_mac_a11y_observer)
        return;
      g_mac_a11y_observer = [ws_center
          addObserverForName:
              NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                      object:nil
                       queue:[NSOperationQueue mainQueue]
                  usingBlock:^(NSNotification*) {
                    EmitAccessibilitySettings(ReadOnMain(), /*force=*/true);
                  }];
    }
  });
}

}  // namespace

AccessibilitySettings MacReadAccessibilitySettings() {
  __block AccessibilitySettings s;
  RunOnMainSync(^{
    @autoreleasepool {
      s = ReadOnMain();
    }
  });
  return s;
}

bool MacGetAccessibilitySettingsJson(char** json_out) {
  if (!json_out)
    return false;
  char* copy = DupAccessibilitySettingsJson(MacReadAccessibilitySettings());
  if (!copy)
    return false;
  *json_out = copy;
  return true;
}

void MacSetAccessibilityHandler(laufey_accessibility_fn handler,
                                void* user_data) {
  bool enabled = StoreAccessibilityHandler(handler, user_data);
  EnsureMacObserver(enabled);
}

}  // namespace laufey_common
