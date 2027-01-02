// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// Portable half of OS accessibility settings (API 74): canonical JSON
// formatting, heap allocation for string_free, and thread-safe handler
// dispatch with transition deduplication.

#include "laufey_accessibility.h"

#include <cstdlib>
#include <cstring>
#include <mutex>

namespace laufey_common {

namespace {

std::mutex g_a11y_mutex;
laufey_accessibility_fn g_a11y_handler = nullptr;
void* g_a11y_user_data = nullptr;
bool g_a11y_has_last = false;
AccessibilitySettings g_a11y_last = {};

}  // namespace

std::string FormatAccessibilitySettingsJson(
    const AccessibilitySettings& settings) {
  auto b = [](bool v) { return v ? "true" : "false"; };
  return std::string("{\"reduceMotion\":") + b(settings.reduce_motion) +
         ",\"highContrast\":" + b(settings.high_contrast) +
         ",\"invertedColors\":" + b(settings.inverted_colors) +
         ",\"reduceTransparency\":" + b(settings.reduce_transparency) +
         ",\"screenReader\":" + b(settings.screen_reader) + "}";
}

char* DupAccessibilitySettingsJson(const AccessibilitySettings& settings) {
  std::string json = FormatAccessibilitySettingsJson(settings);
  char* copy = static_cast<char*>(std::malloc(json.size() + 1));
  if (copy)
    std::memcpy(copy, json.c_str(), json.size() + 1);
  return copy;
}

bool StoreAccessibilityHandler(laufey_accessibility_fn handler,
                               void* user_data) {
  std::lock_guard<std::mutex> lock(g_a11y_mutex);
  g_a11y_handler = handler;
  g_a11y_user_data = handler ? user_data : nullptr;
  g_a11y_has_last = false;
  return handler != nullptr;
}

void EmitAccessibilitySettings(const AccessibilitySettings& settings,
                               bool force) {
  laufey_accessibility_fn handler = nullptr;
  void* user_data = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_a11y_mutex);
    if (!g_a11y_handler)
      return;
    if (!force && g_a11y_has_last && g_a11y_last == settings)
      return;
    g_a11y_has_last = true;
    g_a11y_last = settings;
    handler = g_a11y_handler;
    user_data = g_a11y_user_data;
  }
  std::string json = FormatAccessibilitySettingsJson(settings);
  handler(json.c_str(), user_data);
}

}  // namespace laufey_common
