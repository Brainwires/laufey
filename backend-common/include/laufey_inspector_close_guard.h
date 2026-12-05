// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// DevTools closed while an open is still being answered (WebKitGTK, and
// WKWebView's _WKInspector, which works the same way). The engine opens the
// inspector in two steps: webkit_web_inspector_show() makes the inspector's
// page at once and asks the inspected page's web process to start; only when
// that process answers does it load the inspector and open it ("attach" /
// "open-window"; isVisible on macOS). A webkit_web_inspector_close() in
// between drops the page, but the answer still arrives and opens a new one.
//
// Every show() that reached the web process can be answered that way, and
// more than one can be outstanding: an open whose page appeared at once (and
// so read as open) and was closed before its answer, then another open and
// close. A guard that is set only when the close finds the inspector still
// opening, is used up by the first late open and is cleared by the next
// open lets the second answer bring the DevTools back for good.
//
// So the intent is kept, not the engine's moment: a close within
// kInspectorCloseGuardUsec of an API open (or one that finds the inspector
// still opening) holds "closed" for kInspectorCloseGuardUsec. Meanwhile the
// DevTools read as closed, and EVERY open the engine reports is closed again
// (not just the first). Only an API open ends it. Past the window the engine's
// state is believed again (an inspector the user opens from the context menu
// long after is theirs). Outside a close, "open" is the engine's: open while
// the inspector's page exists, which it does from the moment show() returns.
//
// Header-only and clock-free (times are the caller's monotonic microseconds),
// so the interleavings are unit-tested (inspector_close_guard_test.cc).

#ifndef LAUFEY_INSPECTOR_CLOSE_GUARD_H_
#define LAUFEY_INSPECTOR_CLOSE_GUARD_H_

#include <cstdint>

namespace laufey_common {

// How long a show() may still be answered after it was asked for, and how
// long a close holds after it.
constexpr int64_t kInspectorCloseGuardUsec = 10 * 1000 * 1000;

class InspectorCloseGuard {
 public:
  // open_devtools: the app wants them open; a held close ends.
  void ApiOpen(int64_t now_usec) {
    closing_ = false;
    opened_ = true;
    opened_at_ = now_usec;
  }

  // close_devtools, before the engine's close. `page_exists`: the inspector
  // has a page (it is open or still opening).
  void ApiClose(int64_t now_usec, bool page_exists) {
    bool answer_may_come =
        opened_ && now_usec - opened_at_ < kInspectorCloseGuardUsec;
    bool still_opening = page_exists && !shown_;
    if (answer_may_come || still_opening) {
      closing_ = true;
      closing_since_ = now_usec;
    }
  }

  // Whether a close is held now.
  bool Closing(int64_t now_usec) const {
    return closing_ && now_usec - closing_since_ < kInspectorCloseGuardUsec;
  }

  // The engine opened the inspector ("attach" / "open-window"). Returns
  // whether to close it again (once the engine's own open has returned).
  bool EngineShown(int64_t now_usec) {
    shown_ = true;
    return Closing(now_usec);
  }

  // The engine closed it ("closed").
  void EngineClosed() {
    shown_ = false;
  }

  // is_devtools_open. `page_exists`: as for ApiClose.
  bool ReadsOpen(int64_t now_usec, bool page_exists) const {
    return page_exists && !Closing(now_usec);
  }

 private:
  bool shown_ = false;   // Opened by the engine and not closed since.
  bool opened_ = false;  // An API open happened (at opened_at_).
  int64_t opened_at_ = 0;
  bool closing_ = false;  // A close is held (since closing_since_).
  int64_t closing_since_ = 0;
};

}  // namespace laufey_common

#endif  // LAUFEY_INSPECTOR_CLOSE_GUARD_H_
