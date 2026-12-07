// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The default web browser (default_browser_status / set_default_browser,
// API 65), shared by the CEF and WebView backends on macOS, Windows and
// Linux.
//
//   default_browser.cc        the portable part: the status document, the
//                             ABI wrappers, the .desktop MimeType check, the
//                             Settings URI
//   default_browser_mac.mm    macOS: LaunchServices (NSWorkspace)
//   default_browser_win.cc    Windows: the association registry, Settings
//   default_browser_linux.cc  Linux: xdg-settings
//
// See docs/default-browser.md.

#ifndef LAUFEY_DEFAULT_BROWSER_H_
#define LAUFEY_DEFAULT_BROWSER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "laufey.h"

namespace laufey_common {

// What default_browser_status reports.
struct DefaultBrowserStatus {
  bool http = false;   // the app handles http URLs
  bool https = false;  // the app handles https URLs
  bool can_set = false;
  std::string reason;  // why can_set is false, or what failed ("" for none)
};

// The status document: {"isDefault": http && https, "canSet",
// "reason" (only when non-empty), "schemes": {"http", "https"}}.
std::string DefaultBrowserStatusJson(const DefaultBrowserStatus& status);

// The MIME types a .desktop file's [Desktop Entry] group lists in
// MimeType ("a;b;" → {"a", "b"}; "\;" is a literal ';').
std::vector<std::string> DesktopEntryMimeTypes(const std::string& text);

// Of x-scheme-handler/http, x-scheme-handler/https and text/html, the ones
// `mime_types` lacks (in that order).
std::vector<std::string> MissingBrowserMimeTypes(
    const std::vector<std::string>& mime_types);

// "a, b and c".
std::string JoinWithAnd(const std::vector<std::string>& items);

// Settings > Default apps opened at a registered app:
// "ms-settings:defaultapps?registeredAppUser=<name>" (a per-user
// registration, HKCU) or "...registeredAppMachine=<name>" (HKLM), the name
// percent-encoded (everything but A-Z a-z 0-9 - . _ ~).
std::string DefaultAppsSettingsUri(const std::string& registered_name,
                                   bool per_machine);

// The per-OS parts (default_browser_{mac,win,linux}): read the status
// (false when it couldn't be read; `out->reason` says why). Blocks briefly.
bool ReadDefaultBrowserStatus(DefaultBrowserStatus* out);

// Ask the OS to make the app the default; `done` runs exactly once with a
// LAUFEY_DEFAULT_BROWSER_* result and the status afterwards. Called on a
// worker thread (it may block); `done` may run later on another thread.
void SetDefaultBrowserPlatform(
    std::function<void(int32_t, const DefaultBrowserStatus&)> done);

// The laufey_backend_api_t entry points (laufey.h).
int32_t DefaultBrowserStatusForAbi(char** json_out);
int32_t SetDefaultBrowserForAbi(laufey_default_browser_fn done,
                                void* user_data);

}  // namespace laufey_common

#endif  // LAUFEY_DEFAULT_BROWSER_H_
