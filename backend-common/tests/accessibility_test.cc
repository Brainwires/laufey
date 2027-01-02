// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// laufey_accessibility.h (API 74): canonical JSON serialization, allocation
// for string_free, and transition deduplication. No OS.

#include "laufey_accessibility.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

using namespace laufey_common;

static void TestJsonFormatting() {
  AccessibilitySettings empty;
  EXPECT(
      FormatAccessibilitySettingsJson(empty) ==
      R"({"reduceMotion":false,"highContrast":false,"invertedColors":false,"reduceTransparency":false,"screenReader":false})");

  AccessibilitySettings full;
  full.reduce_motion = true;
  full.high_contrast = true;
  full.inverted_colors = false;
  full.reduce_transparency = true;
  full.screen_reader = true;
  std::string expected =
      R"({"reduceMotion":true,"highContrast":true,"invertedColors":false,"reduceTransparency":true,"screenReader":true})";
  EXPECT(FormatAccessibilitySettingsJson(full) == expected);

  char* dup = DupAccessibilitySettingsJson(full);
  EXPECT(dup != nullptr);
  EXPECT(std::string(dup) == expected);
  std::free(dup);
}

static void TestHandlerDeduplication() {
  std::vector<std::string> seen;
  auto handler = [](const char* json, void* ud) {
    auto* v = static_cast<std::vector<std::string>*>(ud);
    v->emplace_back(json ? json : "");
  };
  EXPECT(StoreAccessibilityHandler(handler, &seen));

  AccessibilitySettings a;
  a.reduce_motion = true;
  EmitAccessibilitySettings(a);
  EmitAccessibilitySettings(a);  // duplicate ignored
  EXPECT(seen.size() == 1);

  EmitAccessibilitySettings(a, /*force=*/true);  // forced emits again
  EXPECT(seen.size() == 2);

  AccessibilitySettings b = a;
  b.high_contrast = true;
  EmitAccessibilitySettings(b);
  EXPECT(seen.size() == 3);

  EXPECT(!StoreAccessibilityHandler(nullptr, nullptr));
  EmitAccessibilitySettings(a, /*force=*/true);
  EXPECT(seen.size() == 3);
}

int main() {
  TestJsonFormatting();
  TestHandlerDeduplication();
  std::printf("laufey_accessibility_test: ok\n");
  return 0;
}
