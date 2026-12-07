// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// Clearing a web view partition's browsing data (API 65): the shared rules
// (laufey_webview_clear.h).

#include "laufey_webview_clear.h"

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <system_error>
#include <utility>

#include "laufey_webview.h"

#if defined(_WIN32)
#include "laufey_backend_common.h"
#endif

namespace laufey_common {

namespace {

std::filesystem::path FsPath(const std::string& utf8) {
#if defined(_WIN32)
  return std::filesystem::path(Utf8ToWide(utf8));
#else
  return std::filesystem::path(utf8);
#endif
}

}  // namespace

int32_t ParseWebViewClearData(const char* partition, uint32_t kinds,
                              int64_t since_ms, WebViewClearRequest* out,
                              std::string* error) {
  std::string name = partition && *partition ? std::string(partition)
                                             : kDefaultWebViewPartition;
  if (!IsValidPartitionName(name)) {
    *error =
        "the partition must be 1 to 64 characters of A-Z a-z 0-9 . _ : -, "
        "the first a letter or digit";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (kinds == 0) {
    *error = "no kinds of data to clear";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (kinds & ~LAUFEY_WEBVIEW_CLEAR_ALL) {
    *error = "unknown kinds of data to clear";
    return LAUFEY_WEBVIEW_INVALID;
  }
  if (since_ms < 0) {
    *error = "since_ms must be 0 or more";
    return LAUFEY_WEBVIEW_INVALID;
  }
  out->partition = name;
  out->kinds = kinds;
  out->since_ms = since_ms;
  return LAUFEY_WEBVIEW_OK;
}

std::string WebViewClearKindNames(uint32_t kinds) {
  static const std::pair<uint32_t, const char*> kNames[] = {
      {LAUFEY_WEBVIEW_CLEAR_COOKIES, "cookies"},
      {LAUFEY_WEBVIEW_CLEAR_CACHE, "cache"},
      {LAUFEY_WEBVIEW_CLEAR_STORAGE, "storage"},
      {LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS, "service workers"},
      {LAUFEY_WEBVIEW_CLEAR_HISTORY, "history"},
      {LAUFEY_WEBVIEW_CLEAR_PASSWORDS, "passwords"},
  };
  std::string out;
  for (const auto& n : kNames) {
    if (!(kinds & n.first))
      continue;
    if (!out.empty())
      out += ", ";
    out += n.second;
  }
  return out;
}

int64_t WebViewClearTimespanUs(int64_t since_ms, int64_t now_ms) {
  if (since_ms <= 0)
    return 0;
  if (now_ms <= since_ms)
    return 1;
  int64_t span_ms = now_ms - since_ms;
  if (span_ms > INT64_MAX / 1000)
    return INT64_MAX;
  return span_ms * 1000;
}

// --- WebViewClearJoin --------------------------------------------------------

WebViewClearJoin::WebViewClearJoin(uint32_t kinds,
                                   laufey_webview_clear_data_fn done,
                                   void* user_data)
    : kinds_(kinds), done_(done), user_data_(user_data) {}

std::shared_ptr<WebViewClearJoin> WebViewClearJoin::Create(
    uint32_t kinds, laufey_webview_clear_data_fn done, void* user_data) {
  return std::make_shared<WebViewClearJoin>(kinds, done, user_data);
}

void WebViewClearJoin::Unsupported(uint32_t kinds, const std::string& why) {
  std::lock_guard<std::mutex> lock(mu_);
  uint32_t fresh = kinds & kinds_ & ~unsupported_;
  if (!fresh)
    return;
  unsupported_ |= fresh;
  if (!why_.empty())
    why_ += "; ";
  why_ += WebViewClearKindNames(fresh) + ": " + why;
}

void WebViewClearJoin::Begin() {
  std::lock_guard<std::mutex> lock(mu_);
  ++pending_;
}

void WebViewClearJoin::End(const std::string& error) {
  std::unique_lock<std::mutex> lock(mu_);
  if (pending_ > 0)
    --pending_;
  if (!error.empty() && error_.empty())
    error_ = error;
  FireIfDone(&lock);
}

void WebViewClearJoin::Seal() {
  std::unique_lock<std::mutex> lock(mu_);
  sealed_ = true;
  FireIfDone(&lock);
}

uint32_t WebViewClearJoin::Remaining() const {
  std::lock_guard<std::mutex> lock(mu_);
  return kinds_ & ~unsupported_;
}

void WebViewClearJoin::FireIfDone(std::unique_lock<std::mutex>* lock) {
  if (!sealed_ || pending_ > 0 || fired_)
    return;
  fired_ = true;
  int32_t status = LAUFEY_WEBVIEW_OK;
  std::string reason;
  if (!error_.empty()) {
    status = LAUFEY_WEBVIEW_FAILED;
    reason = error_;
    if (!why_.empty())
      reason += " (not cleared here: " + why_ + ")";
  } else if (unsupported_) {
    status = LAUFEY_WEBVIEW_UNSUPPORTED;
    reason = "not cleared here: " + why_;
  }
  uint32_t unsupported = unsupported_;
  laufey_webview_clear_data_fn done = done_;
  void* user_data = user_data_;
  lock->unlock();
  if (done)
    done(user_data, status, unsupported,
         status == LAUFEY_WEBVIEW_OK ? nullptr : reason.c_str());
}

// --- Chromium profiles -------------------------------------------------------

std::vector<std::string> ChromiumProfileEntries(uint32_t kinds) {
  std::vector<std::string> out;
  auto add = [&](std::initializer_list<const char*> entries) {
    for (const char* e : entries)
      out.emplace_back(e);
  };
  if (kinds & LAUFEY_WEBVIEW_CLEAR_COOKIES) {
    add({"Network/Cookies", "Network/Cookies-journal", "Cookies",
         "Cookies-journal"});
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_CACHE) {
    add({"Cache", "Code Cache", "GPUCache", "DawnGraphiteCache",
         "DawnWebGPUCache", "Application Cache", "Shared Dictionary"});
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_STORAGE) {
    add({"Local Storage", "Session Storage", "IndexedDB", "databases",
         "File System", "WebStorage", "blob_storage", "SharedStorage",
         "SharedStorage-wal"});
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS)
    add({"Service Worker"});
  if (kinds & LAUFEY_WEBVIEW_CLEAR_HISTORY) {
    add({"History", "History-journal", "Visited Links", "Top Sites",
         "Top Sites-journal", "Favicons", "Favicons-journal", "Shortcuts",
         "Shortcuts-journal", "Network Action Predictor",
         "Network Action Predictor-journal"});
  }
  if (kinds & LAUFEY_WEBVIEW_CLEAR_PASSWORDS) {
    add({"Login Data", "Login Data-journal", "Login Data For Account",
         "Login Data For Account-journal", "Web Data", "Web Data-journal",
         "Affiliation Database", "Affiliation Database-journal"});
  }
  return out;
}

bool MoveChromiumProfileEntries(const std::string& profile, uint32_t kinds,
                                const std::string& trash, bool* moved,
                                std::string* error) {
  *moved = false;
  std::filesystem::path root = FsPath(profile);
  std::filesystem::path bin = FsPath(trash);
  bool bin_ready = false;
  for (const std::string& entry : ChromiumProfileEntries(kinds)) {
    std::filesystem::path from = root;
    std::string flat = entry;
    size_t start = 0;
    while (true) {
      size_t slash = entry.find('/', start);
      from /= FsPath(entry.substr(start, slash - start));
      if (slash == std::string::npos)
        break;
      start = slash + 1;
    }
    for (char& c : flat) {
      if (c == '/')
        c = '~';
    }
    std::error_code ec;
    std::filesystem::file_status st = std::filesystem::symlink_status(from, ec);
    if (ec || !std::filesystem::exists(st))
      continue;  // not there (or its parent isn't): nothing to move
    if (!bin_ready) {
      std::filesystem::create_directories(bin, ec);
      if (ec || !std::filesystem::is_directory(bin, ec)) {
        *error = "could not create \"" + trash + "\"";
        return false;
      }
      bin_ready = true;
    }
    std::filesystem::rename(from, bin / FsPath(flat), ec);
    if (ec) {
      *error = "could not move \"" + entry + "\" out of the partition (" +
               ec.message() + ")";
      return false;
    }
    *moved = true;
  }
  return true;
}

bool RemoveTrash(const std::string& trash) {
  std::error_code ec;
  std::filesystem::path bin = FsPath(trash);
  std::filesystem::remove_all(bin, ec);
  return !std::filesystem::exists(std::filesystem::symlink_status(bin, ec));
}

}  // namespace laufey_common
