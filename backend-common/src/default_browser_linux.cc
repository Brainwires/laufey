// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The default web browser on Linux (API 65): xdg-settings (xdg-utils),
// which knows each desktop's own store (GNOME's gio / mimeapps.list, KDE's
// kdeglobals, Xfce's helpers). The app is its desktop entry,
// <app id>.desktop (LaunchAppId), installed in an XDG data dir's
// applications/ (the .deb and .rpm install it); its MimeType must list
// x-scheme-handler/http, x-scheme-handler/https and text/html. The status
// asks `xdg-settings get default-url-scheme-handler http|https` (falling
// back to `get default-web-browser`); setting runs `xdg-settings set
// default-web-browser <app id>.desktop`. xdg-settings is spawned directly
// (posix_spawnp, no shell), with a 5 s limit. See docs/default-browser.md.

#include <fcntl.h>
#include <glib.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "laufey_backend_common.h"
#include "laufey_default_browser.h"
#include "laufey_launch_config.h"

extern char** environ;

namespace laufey_common {

namespace {

constexpr int kTimeoutMs = 5000;

int64_t NowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// Runs `args` (args[0] looked up in PATH) with stdout captured and stdin /
// stderr on /dev/null. The exit status, or -1 when it couldn't start
// (`*missing` true when the program isn't there) or ran past the limit
// (killed).
int Run(const std::vector<std::string>& args, std::string* out, bool* missing) {
  if (missing)
    *missing = false;
  out->clear();
  int fds[2];
  if (pipe2(fds, O_CLOEXEC) != 0)
    return -1;
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                   O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                   O_WRONLY, 0);
  std::vector<char*> argv;
  for (const std::string& a : args)
    argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  int spawned =
      posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(fds[1]);
  if (spawned != 0) {
    close(fds[0]);
    if (missing)
      *missing = spawned == ENOENT;
    return -1;
  }
  int64_t deadline = NowMs() + kTimeoutMs;
  bool timed_out = false;
  char buf[512];
  while (true) {
    int64_t left = deadline - NowMs();
    if (left <= 0) {
      timed_out = true;
      break;
    }
    struct pollfd p = {fds[0], POLLIN, 0};
    int r = poll(&p, 1, static_cast<int>(left));
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0) {
      timed_out = r == 0;
      break;
    }
    ssize_t n = read(fds[0], buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    if (out->size() < 64 * 1024)
      out->append(buf, static_cast<size_t>(n));
  }
  close(fds[0]);
  if (timed_out)
    kill(pid, SIGKILL);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (timed_out || !WIFEXITED(status))
    return -1;
  return WEXITSTATUS(status);
}

std::string FirstLine(const std::string& s) {
  std::string line = s.substr(0, s.find('\n'));
  size_t e = line.find_last_not_of(" \t\r");
  return e == std::string::npos ? "" : line.substr(0, e + 1);
}

// The installed desktop entry's path (XDG data dirs), or "".
std::string InstalledEntry(const std::string& file) {
  std::vector<std::string> dirs;
  dirs.push_back(g_get_user_data_dir());
  for (const gchar* const* d = g_get_system_data_dirs(); d && *d; ++d)
    dirs.push_back(*d);
  for (const std::string& dir : dirs) {
    std::string path = dir + "/applications/" + file;
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode))
      return path;
  }
  return "";
}

bool ReadFile(const std::string& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  *out = ss.str();
  return true;
}

// The app's desktop file id, or "" (with `reason`) when it has none.
std::string DesktopFileId(std::string* reason) {
  std::string id = LaunchAppId();
  if (id.empty() || !IsSafeAppId(id)) {
    *reason =
        "the app has no app id (LAUFEY_APP_ID / the launch file's \"appId\") "
        "to name its desktop entry by";
    return "";
  }
  return id + ".desktop";
}

}  // namespace

bool ReadDefaultBrowserStatus(DefaultBrowserStatus* out) {
  *out = DefaultBrowserStatus();
  std::string reason;
  std::string file = DesktopFileId(&reason);
  if (file.empty()) {
    out->reason = reason;
    return true;
  }
  std::string text;
  bool missing = false;
  int code =
      Run({"xdg-settings", "get", "default-web-browser"}, &text, &missing);
  if (missing) {
    out->reason =
        "xdg-settings isn't installed (xdg-utils), so the default browser "
        "can't be read or set";
    return true;
  }
  std::string browser = code == 0 ? FirstLine(text) : "";
  for (const char* scheme : {"http", "https"}) {
    std::string handler;
    if (Run({"xdg-settings", "get", "default-url-scheme-handler", scheme},
            &text, nullptr) == 0) {
      handler = FirstLine(text);
    } else {
      handler = browser;  // an xdg-settings without the property
    }
    bool ours = !handler.empty() && handler == file;
    (std::string(scheme) == "http" ? out->http : out->https) = ours;
  }
  std::string path = InstalledEntry(file);
  if (path.empty()) {
    out->reason = "no " + file +
                  " is installed in an XDG applications directory (the .deb "
                  "and .rpm install it; a tarball or AppImage doesn't)";
    return true;
  }
  std::string entry;
  if (!ReadFile(path, &entry)) {
    out->reason = "cannot read " + path;
    return true;
  }
  std::vector<std::string> lacks =
      MissingBrowserMimeTypes(DesktopEntryMimeTypes(entry));
  if (!lacks.empty()) {
    out->reason = path + "'s MimeType doesn't list " + JoinWithAnd(lacks) +
                  ", which a default browser's entry needs";
    return true;
  }
  out->can_set = true;
  return true;
}

void SetDefaultBrowserPlatform(
    std::function<void(int32_t, const DefaultBrowserStatus&)> done) {
  DefaultBrowserStatus status;
  ReadDefaultBrowserStatus(&status);
  if (status.http && status.https) {
    done(LAUFEY_DEFAULT_BROWSER_OK, status);
    return;
  }
  if (!status.can_set) {
    done(LAUFEY_DEFAULT_BROWSER_NOT_SUPPORTED, status);
    return;
  }
  std::string reason;
  std::string file = DesktopFileId(&reason);
  std::string out;
  int code =
      Run({"xdg-settings", "set", "default-web-browser", file}, &out, nullptr);
  ReadDefaultBrowserStatus(&status);
  if (status.http && status.https) {
    status.reason.clear();
    done(LAUFEY_DEFAULT_BROWSER_OK, status);
    return;
  }
  status.reason =
      code == 0
          ? "xdg-settings set default-web-browser succeeded, but the desktop "
            "still sends http / https elsewhere"
          : "xdg-settings set default-web-browser " + file +
                (code < 0 ? " didn't finish"
                          : " exited with " + std::to_string(code));
  done(LAUFEY_DEFAULT_BROWSER_FAILED, status);
}

}  // namespace laufey_common
