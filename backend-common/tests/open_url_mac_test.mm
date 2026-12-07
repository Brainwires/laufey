// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// macOS-only unit tests for the open-url plumbing both AppKit delegates share
// (open_url_mac.mm): every URL application:openURLs: hands over reaches the
// handler unchanged and in order, whatever its scheme, a custom-scheme deep
// link, an http(s) link the OS sends a default web browser
// (docs/default-browser.md) and an opened file (a file: URL) alike; URLs
// delivered before a handler registered are held (up to
// LAUFEY_MAX_PENDING_OPEN_URLS, the oldest dropped) and flushed to it. No
// window, no app run.

#include "laufey_backend_common.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace laufey_common;

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

static void Record(void* user_data, const char* url) {
  static_cast<std::vector<std::string>*>(user_data)->push_back(url);
}

static void TestEverySchemePassesThrough() {
  std::vector<std::string> got;
  SetOpenUrlHandlerMac(Record, &got);
  const std::vector<std::string> urls = {
      "acme://open/document/42",
      "http://example.com/",
      "https://example.com/search?q=a%20b#frag",
      "HTTPS://Example.COM/Path",
      "file:///Users/me/My%20Page.html",
  };
  for (const std::string& url : urls)
    FireOpenUrlMac(url.c_str());
  EXPECT(got == urls);
  // The test hook reports a live delivery.
  EXPECT(TestTriggerOpenUrlMac("https://example.com/live"));
  EXPECT(got.size() == urls.size() + 1);
  EXPECT(got.back() == "https://example.com/live");
  SetOpenUrlHandlerMac(nullptr, nullptr);
}

static void TestColdStartBuffer() {
  // No handler: a cold-start web link and file are held, in order.
  EXPECT(!TestTriggerOpenUrlMac("https://example.com/cold"));
  FireOpenUrlMac("file:///Users/me/page.html");
  std::vector<std::string> got;
  SetOpenUrlHandlerMac(Record, &got);
  EXPECT(got.size() == 2);
  EXPECT(got[0] == "https://example.com/cold");
  EXPECT(got[1] == "file:///Users/me/page.html");
  SetOpenUrlHandlerMac(nullptr, nullptr);

  // Past the cap the oldest go; the newest link is kept.
  for (int i = 0; i < LAUFEY_MAX_PENDING_OPEN_URLS + 3; ++i)
    FireOpenUrlMac(("https://example.com/" + std::to_string(i)).c_str());
  got.clear();
  SetOpenUrlHandlerMac(Record, &got);
  EXPECT(got.size() == LAUFEY_MAX_PENDING_OPEN_URLS);
  EXPECT(got.front() == "https://example.com/3");
  EXPECT(got.back() == "https://example.com/" +
                           std::to_string(LAUFEY_MAX_PENDING_OPEN_URLS + 2));
  SetOpenUrlHandlerMac(nullptr, nullptr);
}

int main() {
  TestEverySchemePassesThrough();
  TestColdStartBuffer();
  std::printf("open_url_mac_test: all passed\n");
  return 0;
}
