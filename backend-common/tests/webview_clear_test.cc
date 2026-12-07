// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// laufey_webview_clear.h (API 65): webview_clear_data's arguments, the kind
// names, WebKitGTK's timespan, the exactly-once completion and the Chromium
// profile entries CEF moves out of a partition no browser has open. No OS.

#include "laufey_webview_clear.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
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

namespace fs = std::filesystem;

static void TestAbiNumbers() {
  // The header's numbers are the ABI: never renumber them.
  EXPECT(LAUFEY_WEBVIEW_CLEAR_COOKIES == 1u &&
         LAUFEY_WEBVIEW_CLEAR_CACHE == 2u);
  EXPECT(LAUFEY_WEBVIEW_CLEAR_STORAGE == 4u);
  EXPECT(LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS == 8u);
  EXPECT(LAUFEY_WEBVIEW_CLEAR_HISTORY == 16u);
  EXPECT(LAUFEY_WEBVIEW_CLEAR_PASSWORDS == 32u);
  EXPECT(LAUFEY_WEBVIEW_CLEAR_ALL == 0x3fu);
  // Bit 28: bits 24..27 are the engine.
  EXPECT(LAUFEY_WEBVIEW_CAP_CLEAR_DATA == (1u << 28));
  EXPECT((LAUFEY_WEBVIEW_CAP_CLEAR_DATA & LAUFEY_WEBVIEW_ENGINE_MASK) == 0);
}

static void TestParse() {
  WebViewClearRequest r;
  std::string e;
  // NULL and "" are the default partition.
  EXPECT(ParseWebViewClearData(nullptr, LAUFEY_WEBVIEW_CLEAR_COOKIES, 0, &r,
                               &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(r.partition == "webview:default" &&
         r.kinds == LAUFEY_WEBVIEW_CLEAR_COOKIES && r.since_ms == 0);
  EXPECT(ParseWebViewClearData("", LAUFEY_WEBVIEW_CLEAR_ALL, 5, &r, &e) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT(r.partition == "webview:default" && r.since_ms == 5);
  EXPECT(ParseWebViewClearData("ephemeral:a", LAUFEY_WEBVIEW_CLEAR_CACHE, 0, &r,
                               &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(r.partition == "ephemeral:a");
  // Refusals, each with a message, leaving `out` as it was.
  r.partition = "kept";
  for (const char* bad : {"../app", ":x", "a b", "a/b"}) {
    e.clear();
    EXPECT(ParseWebViewClearData(bad, LAUFEY_WEBVIEW_CLEAR_ALL, 0, &r, &e) ==
           LAUFEY_WEBVIEW_INVALID);
    EXPECT(!e.empty());
  }
  std::string long_name(65, 'a');
  EXPECT(ParseWebViewClearData(long_name.c_str(), LAUFEY_WEBVIEW_CLEAR_ALL, 0,
                               &r, &e) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewClearData("p", 0, 0, &r, &e) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewClearData("p", LAUFEY_WEBVIEW_CLEAR_ALL + 1, 0, &r, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewClearData("p", 1u << 31, 0, &r, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewClearData("p", LAUFEY_WEBVIEW_CLEAR_COOKIES, -1, &r, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(r.partition == "kept");
}

static void TestKindNames() {
  EXPECT(WebViewClearKindNames(0).empty());
  EXPECT(WebViewClearKindNames(LAUFEY_WEBVIEW_CLEAR_HISTORY) == "history");
  EXPECT(WebViewClearKindNames(LAUFEY_WEBVIEW_CLEAR_ALL) ==
         "cookies, cache, storage, service workers, history, passwords");
  EXPECT(WebViewClearKindNames(LAUFEY_WEBVIEW_CLEAR_PASSWORDS |
                               LAUFEY_WEBVIEW_CLEAR_COOKIES) ==
         "cookies, passwords");
}

static void TestTimespan() {
  EXPECT(WebViewClearTimespanUs(0, 1000) == 0);  // everything
  EXPECT(WebViewClearTimespanUs(400, 1000) == 600 * 1000);
  // Since now or later: the shortest span, never 0 (everything).
  EXPECT(WebViewClearTimespanUs(1000, 1000) == 1);
  EXPECT(WebViewClearTimespanUs(5000, 1000) == 1);
  EXPECT(WebViewClearTimespanUs(1, INT64_MAX) == INT64_MAX);
}

struct Answer {
  int calls = 0;
  int32_t status = -1;
  uint32_t unsupported = 0;
  std::string reason;
  bool reason_null = false;
};

static void Record(void* user_data, int32_t status, uint32_t unsupported,
                   const char* reason) {
  Answer* a = static_cast<Answer*>(user_data);
  ++a->calls;
  a->status = status;
  a->unsupported = unsupported;
  a->reason_null = reason == nullptr;
  a->reason = reason ? reason : "";
}

static void TestJoin() {
  {
    // No steps: fires at Seal, once, OK with no reason.
    Answer a;
    auto j = WebViewClearJoin::Create(LAUFEY_WEBVIEW_CLEAR_COOKIES, Record, &a);
    EXPECT(a.calls == 0);
    j->Seal();
    EXPECT(a.calls == 1 && a.status == LAUFEY_WEBVIEW_OK);
    EXPECT(a.unsupported == 0 && a.reason_null);
    j->Seal();
    j->End();
    EXPECT(a.calls == 1);
  }
  {
    // Steps: fires after Seal and the last End, never before.
    Answer a;
    auto j = WebViewClearJoin::Create(LAUFEY_WEBVIEW_CLEAR_ALL, Record, &a);
    j->Unsupported(LAUFEY_WEBVIEW_CLEAR_HISTORY, "no history API");
    // Kinds outside the request, or already reported, change nothing.
    j->Unsupported(LAUFEY_WEBVIEW_CLEAR_HISTORY, "again");
    EXPECT(j->Remaining() ==
           (LAUFEY_WEBVIEW_CLEAR_ALL & ~LAUFEY_WEBVIEW_CLEAR_HISTORY));
    j->Begin();
    j->Begin();
    j->End();
    j->Seal();
    EXPECT(a.calls == 0);
    j->Unsupported(LAUFEY_WEBVIEW_CLEAR_STORAGE, "in use");
    j->End();
    EXPECT(a.calls == 1 && a.status == LAUFEY_WEBVIEW_UNSUPPORTED);
    EXPECT(a.unsupported ==
           (LAUFEY_WEBVIEW_CLEAR_HISTORY | LAUFEY_WEBVIEW_CLEAR_STORAGE));
    EXPECT(a.reason ==
           "not cleared here: history: no history API; storage: in use");
  }
  {
    // A kind outside the request is never reported.
    Answer a;
    auto j = WebViewClearJoin::Create(LAUFEY_WEBVIEW_CLEAR_COOKIES, Record, &a);
    j->Unsupported(LAUFEY_WEBVIEW_CLEAR_HISTORY, "no history API");
    j->Seal();
    EXPECT(a.status == LAUFEY_WEBVIEW_OK && a.unsupported == 0);
  }
  {
    // A failure wins, keeps the first error and still names the
    // unsupported kinds.
    Answer a;
    auto j = WebViewClearJoin::Create(LAUFEY_WEBVIEW_CLEAR_ALL, Record, &a);
    j->Unsupported(LAUFEY_WEBVIEW_CLEAR_PASSWORDS, "none");
    j->Begin();
    j->Begin();
    j->End("the cookie store failed");
    j->End("later");
    j->Seal();
    EXPECT(a.calls == 1 && a.status == LAUFEY_WEBVIEW_FAILED);
    EXPECT(a.unsupported == LAUFEY_WEBVIEW_CLEAR_PASSWORDS);
    EXPECT(a.reason ==
           "the cookie store failed (not cleared here: passwords: none)");
  }
  {
    // Steps ending on other threads: exactly once.
    std::atomic<int> calls{0};
    auto count = [](void* ud, int32_t, uint32_t, const char*) {
      static_cast<std::atomic<int>*>(ud)->fetch_add(1);
    };
    for (int round = 0; round < 20; ++round) {
      calls = 0;
      auto j =
          WebViewClearJoin::Create(LAUFEY_WEBVIEW_CLEAR_ALL, count, &calls);
      std::vector<std::thread> threads;
      for (int i = 0; i < 8; ++i)
        j->Begin();
      for (int i = 0; i < 8; ++i)
        threads.emplace_back([j] { j->End(); });
      j->Seal();
      for (auto& t : threads)
        t.join();
      EXPECT(calls == 1);
    }
  }
  {
    // A NULL callback is never called (and doesn't crash).
    auto j =
        WebViewClearJoin::Create(LAUFEY_WEBVIEW_CLEAR_ALL, nullptr, nullptr);
    j->Seal();
  }
}

static bool Has(const std::vector<std::string>& v, const char* s) {
  for (const auto& e : v) {
    if (e == s)
      return true;
  }
  return false;
}

static void TestProfileEntries() {
  EXPECT(ChromiumProfileEntries(0).empty());
  auto cookies = ChromiumProfileEntries(LAUFEY_WEBVIEW_CLEAR_COOKIES);
  EXPECT(Has(cookies, "Network/Cookies") && Has(cookies, "Cookies"));
  EXPECT(!Has(cookies, "Cache") && !Has(cookies, "Local Storage"));
  auto cache = ChromiumProfileEntries(LAUFEY_WEBVIEW_CLEAR_CACHE);
  EXPECT(Has(cache, "Cache") && Has(cache, "Code Cache") &&
         Has(cache, "GPUCache"));
  auto storage = ChromiumProfileEntries(LAUFEY_WEBVIEW_CLEAR_STORAGE);
  EXPECT(Has(storage, "Local Storage") && Has(storage, "IndexedDB") &&
         Has(storage, "Session Storage") && Has(storage, "File System"));
  EXPECT(!Has(storage, "Service Worker"));
  EXPECT(Has(ChromiumProfileEntries(LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS),
             "Service Worker"));
  EXPECT(Has(ChromiumProfileEntries(LAUFEY_WEBVIEW_CLEAR_HISTORY), "History"));
  EXPECT(Has(ChromiumProfileEntries(LAUFEY_WEBVIEW_CLEAR_PASSWORDS),
             "Login Data"));
  // Nothing outside a kind's list (the network state, preferences, the
  // profile's lock) is ever touched.
  auto all = ChromiumProfileEntries(LAUFEY_WEBVIEW_CLEAR_ALL);
  EXPECT(!Has(all, "Network") && !Has(all, "Preferences") &&
         !Has(all, "Network/TransportSecurity") && !Has(all, "LOCK"));
  for (const auto& e : all)
    EXPECT(!e.empty() && e[0] != '/' && e.find("..") == std::string::npos);
}

static std::string PathUtf8(const fs::path& p) {
  auto u = p.u8string();
  return std::string(u.begin(), u.end());
}

static void Touch(const fs::path& p) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary);
  f << "x";
  EXPECT(f.good());
}

static void TestMoveEntries() {
  std::error_code ec;
  fs::path root =
      fs::temp_directory_path(ec) /
      ("laufey-webview-clear-test-" +
       std::to_string(static_cast<long long>(
           std::chrono::steady_clock::now().time_since_epoch().count())));
  fs::remove_all(root, ec);
  fs::path profile = root / "WebViews" / "p";
  fs::path trash = root / "WebViews" / ".laufey-trash-1";
  Touch(profile / "Network" / "Cookies");
  Touch(profile / "Network" / "TransportSecurity");
  Touch(profile / "Cache" / "Cache_Data" / "index");
  Touch(profile / "Local Storage" / "leveldb" / "CURRENT");
  Touch(profile / "Preferences");

  bool moved = true;
  std::string e;
  // Nothing of a kind there: true, nothing moved, no trash made.
  EXPECT(MoveChromiumProfileEntries(PathUtf8(profile),
                                    LAUFEY_WEBVIEW_CLEAR_HISTORY,
                                    PathUtf8(trash), &moved, &e));
  EXPECT(!moved && !fs::exists(trash));

  EXPECT(MoveChromiumProfileEntries(
      PathUtf8(profile),
      LAUFEY_WEBVIEW_CLEAR_COOKIES | LAUFEY_WEBVIEW_CLEAR_CACHE,
      PathUtf8(trash), &moved, &e));
  EXPECT(moved);
  EXPECT(!fs::exists(profile / "Network" / "Cookies"));
  EXPECT(!fs::exists(profile / "Cache"));
  EXPECT(fs::exists(trash / "Network~Cookies"));
  EXPECT(fs::exists(trash / "Cache" / "Cache_Data" / "index"));
  // The rest of the profile stays.
  EXPECT(fs::exists(profile / "Network" / "TransportSecurity"));
  EXPECT(fs::exists(profile / "Local Storage" / "leveldb" / "CURRENT"));
  EXPECT(fs::exists(profile / "Preferences"));

#ifndef _WIN32
  // A symbolic link is moved, never followed.
  fs::path outside = root / "outside";
  Touch(outside / "keep");
  fs::create_directory_symlink(outside, profile / "IndexedDB", ec);
  if (!ec) {
    EXPECT(MoveChromiumProfileEntries(PathUtf8(profile),
                                      LAUFEY_WEBVIEW_CLEAR_STORAGE,
                                      PathUtf8(trash), &moved, &e));
    EXPECT(moved && fs::is_symlink(fs::symlink_status(trash / "IndexedDB")));
    EXPECT(RemoveTrash(PathUtf8(trash)));
    EXPECT(fs::exists(outside / "keep"));
  }
#endif
  EXPECT(RemoveTrash(PathUtf8(trash)));
  EXPECT(!fs::exists(trash));
  EXPECT(RemoveTrash(PathUtf8(trash)));  // already gone

  // A profile that isn't there: nothing to move.
  EXPECT(MoveChromiumProfileEntries(PathUtf8(root / "missing"),
                                    LAUFEY_WEBVIEW_CLEAR_ALL, PathUtf8(trash),
                                    &moved, &e));
  EXPECT(!moved);
  fs::remove_all(root, ec);
}

int main() {
  TestAbiNumbers();
  TestParse();
  TestKindNames();
  TestTimespan();
  TestJoin();
  TestProfileEntries();
  TestMoveEntries();
  std::printf("webview_clear_test: ok\n");
  return 0;
}
