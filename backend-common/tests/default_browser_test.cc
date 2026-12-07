// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// laufey_default_browser.h (API 65): the status document, the .desktop
// MimeType check, the Windows Settings URI and the ABI's argument checks.
// No OS call: the per-OS status is never read here.

#include "laufey_default_browser.h"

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

static void TestStatusJson() {
  DefaultBrowserStatus s;
  EXPECT(DefaultBrowserStatusJson(s) ==
         "{\"isDefault\":false,\"canSet\":false,"
         "\"schemes\":{\"http\":false,\"https\":false}}");
  // isDefault needs both schemes.
  s.http = true;
  s.can_set = true;
  EXPECT(DefaultBrowserStatusJson(s) ==
         "{\"isDefault\":false,\"canSet\":true,"
         "\"schemes\":{\"http\":true,\"https\":false}}");
  s.https = true;
  s.reason = "a \"quoted\"\nreason";
  EXPECT(DefaultBrowserStatusJson(s) ==
         "{\"isDefault\":true,\"canSet\":true,"
         "\"reason\":\"a \\\"quoted\\\"\\nreason\","
         "\"schemes\":{\"http\":true,\"https\":true}}");
}

static void TestDesktopEntryMimeTypes() {
  const std::string entry =
      "[Desktop Entry]\n"
      "Type=Application\n"
      "MimeType=text/html;x-scheme-handler/http;x-scheme-handler/https;\r\n"
      "[Desktop Action new]\n"
      "MimeType=application/x-other;\n";
  std::vector<std::string> m = DesktopEntryMimeTypes(entry);
  EXPECT(m.size() == 3);
  EXPECT(m[0] == "text/html" && m[1] == "x-scheme-handler/http" &&
         m[2] == "x-scheme-handler/https");
  EXPECT(MissingBrowserMimeTypes(m).empty());
  // No trailing ';', an escaped ';', spaces around '='.
  m = DesktopEntryMimeTypes(
      "[Desktop Entry]\nMimeType = a/b\\;c;x-scheme-handler/http\n");
  EXPECT(m.size() == 2 && m[0] == "a/b;c" && m[1] == "x-scheme-handler/http");
  std::vector<std::string> missing = MissingBrowserMimeTypes(m);
  EXPECT(missing.size() == 2 && missing[0] == "x-scheme-handler/https" &&
         missing[1] == "text/html");
  // Only the [Desktop Entry] group counts.
  EXPECT(DesktopEntryMimeTypes("[Other]\nMimeType=text/html;\n").empty());
  EXPECT(MissingBrowserMimeTypes({}).size() == 3);
}

static void TestJoin() {
  EXPECT(JoinWithAnd({}) == "");
  EXPECT(JoinWithAnd({"a"}) == "a");
  EXPECT(JoinWithAnd({"a", "b"}) == "a and b");
  EXPECT(JoinWithAnd({"a", "b", "c"}) == "a, b and c");
}

static void TestSettingsUri() {
  EXPECT(DefaultAppsSettingsUri("com.example.Browser", false) ==
         "ms-settings:defaultapps?registeredAppUser=com.example.Browser");
  EXPECT(DefaultAppsSettingsUri("com.example.Browser", true) ==
         "ms-settings:defaultapps?registeredAppMachine=com.example.Browser");
  // Anything outside the unreserved set is percent-encoded (UTF-8 bytes).
  EXPECT(DefaultAppsSettingsUri("My App&x=\xc3\xa9", false) ==
         "ms-settings:defaultapps?registeredAppUser=My%20App%26x%3D%C3%A9");
}

static void TestAbiArguments() {
  // A NULL callback is refused and nothing starts.
  EXPECT(SetDefaultBrowserForAbi(nullptr, nullptr) ==
         LAUFEY_DEFAULT_BROWSER_FAILED);
  // The ABI's numbers (laufey.h).
  EXPECT(LAUFEY_DEFAULT_BROWSER_OK == 0);
  EXPECT(LAUFEY_DEFAULT_BROWSER_DECLINED == 1);
  EXPECT(LAUFEY_DEFAULT_BROWSER_SETTINGS_OPENED == 2);
  EXPECT(LAUFEY_DEFAULT_BROWSER_NOT_SUPPORTED == 3);
  EXPECT(LAUFEY_DEFAULT_BROWSER_FAILED == 4);
}

int main() {
  TestStatusJson();
  TestDesktopEntryMimeTypes();
  TestJoin();
  TestSettingsUri();
  TestAbiArguments();
  std::printf("default_browser_test: ok\n");
  return 0;
}
