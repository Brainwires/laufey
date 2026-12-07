// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// Clearing a web view partition's browsing data (API 65, laufey.h
// webview_clear_data): the rules every engine shares, with no OS API, so
// they are tested once (webview_clear_test.cc). See docs/webviews.md
// ("Clearing browsing data").
//
//   - ParseWebViewClearData: the entry point's arguments, validated (NULL or
//     "" is the default partition).
//   - WebViewClearKindNames: the kinds as words, for reasons.
//   - WebViewClearTimespanUs: WebKitGTK's "modified in the last N
//     microseconds" for a since_ms.
//   - WebViewClearJoin: the exactly-once completion over an engine's steps
//     (some of which may be asynchronous), with the kinds it can't clear
//     and why.
//   - ChromiumProfileEntries / MoveChromiumProfileEntries: what each kind is
//     in a Chromium profile directory, and moving those entries out of a
//     profile no browser has open (CEF, a partition not opened since
//     launch), so they can be deleted off the UI thread.

#ifndef LAUFEY_WEBVIEW_CLEAR_H_
#define LAUFEY_WEBVIEW_CLEAR_H_

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "laufey.h"

namespace laufey_common {

struct WebViewClearRequest {
  std::string partition;  // a valid partition name
  uint32_t kinds = 0;     // LAUFEY_WEBVIEW_CLEAR_*, non-zero, known bits only
  int64_t since_ms = 0;   // 0: everything
};

// Validates webview_clear_data's arguments: `partition` NULL or "" is the
// default partition ("webview:default"), else IsValidPartitionName; `kinds`
// non-zero with no bit outside LAUFEY_WEBVIEW_CLEAR_ALL; `since_ms` >= 0.
// LAUFEY_WEBVIEW_OK, or LAUFEY_WEBVIEW_INVALID with `error` saying which.
int32_t ParseWebViewClearData(const char* partition, uint32_t kinds,
                              int64_t since_ms, WebViewClearRequest* out,
                              std::string* error);

// "cookies, cache, storage, service workers, history, passwords" for the
// kinds set in `kinds`, in that order; "" for none.
std::string WebViewClearKindNames(uint32_t kinds);

// The span WebKitGTK's webkit_website_data_manager_clear takes for
// `since_ms` at `now_ms` (both ms since the UNIX epoch): 0 (everything) for
// since_ms 0, else the microseconds from since_ms to now, at least 1 (a
// since_ms in the future must not read as 0, which clears everything).
int64_t WebViewClearTimespanUs(int64_t since_ms, int64_t now_ms);

// The completion of one webview_clear_data call over the engine's steps.
// Create it with the request's kinds and the caller's `done`, report the
// kinds the engine can't clear (Unsupported), wrap each asynchronous step
// in Begin / End, and Seal once every step has begun: `done` fires exactly
// once, after Seal and the last End, from the thread that made the last of
// those calls, with no lock held. Any thread.
class WebViewClearJoin {
 public:
  static std::shared_ptr<WebViewClearJoin> Create(
      uint32_t kinds, laufey_webview_clear_data_fn done, void* user_data);

  // `kinds` (masked to the request's) can't be cleared here; `why` names
  // the reason (it goes into `done`'s reason after the kinds' names).
  void Unsupported(uint32_t kinds, const std::string& why);
  // A step starts / ends. `error` non-empty: the step failed, and `done`
  // answers LAUFEY_WEBVIEW_FAILED with it (the first one wins).
  void Begin();
  void End(const std::string& error = std::string());
  // Every step has begun.
  void Seal();

  // The request's kinds minus the unsupported ones so far.
  uint32_t Remaining() const;

  WebViewClearJoin(uint32_t kinds, laufey_webview_clear_data_fn done,
                   void* user_data);

 private:
  void FireIfDone(std::unique_lock<std::mutex>* lock);

  mutable std::mutex mu_;
  const uint32_t kinds_;
  laufey_webview_clear_data_fn done_;
  void* user_data_;
  uint32_t unsupported_ = 0;
  std::string why_;    // "<kinds>: <why>; ..."
  std::string error_;  // the first failure
  int pending_ = 0;
  bool sealed_ = false;
  bool fired_ = false;
};

// The entries (relative paths, '/'-separated) of a Chromium profile
// directory that hold `kinds`: cookies ("Network/Cookies", ...), cache
// ("Cache", "Code Cache", "GPUCache", ...), storage ("Local Storage",
// "Session Storage", "IndexedDB", "databases", "File System", "WebStorage",
// ...), service workers ("Service Worker"), history ("History",
// "Visited Links", ...), passwords ("Login Data", "Web Data", ...), each
// with its SQLite journal / WAL where it has one.
std::vector<std::string> ChromiumProfileEntries(uint32_t kinds);

// Moves the ChromiumProfileEntries(kinds) of profile directory `profile`
// that exist into directory `trash` (created if missing; on the same
// volume, so each move is a rename), each under its path with '/' as '~'.
// Only for a profile no browser has open. True when every existing entry
// moved (`*moved` says whether there was any); false with `error` naming
// the first that didn't (the ones before it are already in `trash`). A
// symbolic link is moved, never followed. Delete `trash` afterwards
// (RemoveTrash), off the UI thread.
bool MoveChromiumProfileEntries(const std::string& profile, uint32_t kinds,
                                const std::string& trash, bool* moved,
                                std::string* error);

// Deletes `trash` and everything in it (no symbolic link is followed).
// True when nothing is left.
bool RemoveTrash(const std::string& trash);

}  // namespace laufey_common

#endif  // LAUFEY_WEBVIEW_CLEAR_H_
