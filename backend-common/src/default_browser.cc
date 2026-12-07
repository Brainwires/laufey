// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The portable half of the default web browser (API 65): the status
// document, the ABI wrappers, the .desktop MimeType check and the Windows
// Settings URI. See laufey_default_browser.h and docs/default-browser.md.

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>

#include "laufey_default_browser.h"
#include "laufey_notifications.h"  // JsonQuote

namespace laufey_common {

namespace {

const char* Bool(bool b) {
  return b ? "true" : "false";
}

char* Dup(const std::string& s) {
  char* out = static_cast<char*>(std::malloc(s.size() + 1));
  if (out)
    std::memcpy(out, s.c_str(), s.size() + 1);
  return out;
}

std::string Trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t");
  if (b == std::string::npos)
    return "";
  size_t e = s.find_last_not_of(" \t");
  return s.substr(b, e - b + 1);
}

}  // namespace

std::string DefaultBrowserStatusJson(const DefaultBrowserStatus& status) {
  std::string out = "{\"isDefault\":";
  out += Bool(status.http && status.https);
  out += ",\"canSet\":";
  out += Bool(status.can_set);
  if (!status.reason.empty())
    out += ",\"reason\":" + JsonQuote(status.reason);
  out += ",\"schemes\":{\"http\":";
  out += Bool(status.http);
  out += ",\"https\":";
  out += Bool(status.https);
  out += "}}";
  return out;
}

std::vector<std::string> DesktopEntryMimeTypes(const std::string& text) {
  std::vector<std::string> out;
  std::istringstream in(text);
  std::string line;
  bool in_entry = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (!line.empty() && line[0] == '[') {
      in_entry = Trim(line) == "[Desktop Entry]";
      continue;
    }
    if (!in_entry)
      continue;
    size_t eq = line.find('=');
    if (eq == std::string::npos || Trim(line.substr(0, eq)) != "MimeType")
      continue;
    // A list value: items end with ';', "\;" is a literal ';'.
    std::string value = Trim(line.substr(eq + 1));
    out.clear();
    std::string item;
    for (size_t i = 0; i < value.size(); ++i) {
      char c = value[i];
      if (c == '\\' && i + 1 < value.size() && value[i + 1] == ';') {
        item += ';';
        ++i;
      } else if (c == ';') {
        if (!item.empty())
          out.push_back(item);
        item.clear();
      } else {
        item += c;
      }
    }
    if (!item.empty())
      out.push_back(item);
  }
  return out;
}

std::vector<std::string> MissingBrowserMimeTypes(
    const std::vector<std::string>& mime_types) {
  std::vector<std::string> missing;
  for (const char* want :
       {"x-scheme-handler/http", "x-scheme-handler/https", "text/html"}) {
    bool found = false;
    for (const std::string& m : mime_types) {
      if (m == want) {
        found = true;
        break;
      }
    }
    if (!found)
      missing.push_back(want);
  }
  return missing;
}

std::string JoinWithAnd(const std::vector<std::string>& items) {
  std::string out;
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0)
      out += i + 1 == items.size() ? " and " : ", ";
    out += items[i];
  }
  return out;
}

std::string DefaultAppsSettingsUri(const std::string& registered_name,
                                   bool per_machine) {
  std::string out = per_machine
                        ? "ms-settings:defaultapps?registeredAppMachine="
                        : "ms-settings:defaultapps?registeredAppUser=";
  static const char kHex[] = "0123456789ABCDEF";
  for (unsigned char c : registered_name) {
    bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                 c == '~';
    if (plain) {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0xf];
    }
  }
  return out;
}

int32_t DefaultBrowserStatusForAbi(char** json_out) {
  if (json_out)
    *json_out = nullptr;
  DefaultBrowserStatus status;
  bool ok = ReadDefaultBrowserStatus(&status);
  if (json_out)
    *json_out = Dup(DefaultBrowserStatusJson(status));
  return ok ? LAUFEY_DEFAULT_BROWSER_OK : LAUFEY_DEFAULT_BROWSER_FAILED;
}

int32_t SetDefaultBrowserForAbi(laufey_default_browser_fn done,
                                void* user_data) {
  if (!done)
    return LAUFEY_DEFAULT_BROWSER_FAILED;
  // The OS calls may block (COM, xdg-settings, LaunchServices), and `done`
  // must never run before this returns: always a worker thread.
  std::thread([done, user_data] {
    SetDefaultBrowserPlatform(
        [done, user_data](int32_t result, const DefaultBrowserStatus& status) {
          std::string json = DefaultBrowserStatusJson(status);
          done(user_data, result, json.c_str());
        });
  }).detach();
  return LAUFEY_DEFAULT_BROWSER_OK;
}

}  // namespace laufey_common
