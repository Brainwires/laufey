// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// laufey_inspector_close_guard.h: DevTools closed while a WebKitGTK show()
// may still be answered stay closed, in the orders the engine produces (an
// answer after the close, two answers outstanding, an answer between the
// open and the close), and an open after that still opens them. Plain
// asserts, no framework.

#include "laufey_inspector_close_guard.h"

#include <cstdio>
#include <cstdlib>

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

using laufey_common::InspectorCloseGuard;
using laufey_common::kInspectorCloseGuardUsec;

namespace {

// The engine as seen through the API: whether the inspector has a page, and
// the guard. Close drops the page (and "closed" fires if it was shown);
// a late answer makes a page and opens it.
struct Inspector {
  InspectorCloseGuard guard;
  bool page = false;
  bool shown = false;

  void Open(int64_t t) {
    guard.ApiOpen(t);
    page = true;  // show() makes the page at once.
  }
  void Close(int64_t t) {
    guard.ApiClose(t, page);
    EngineClose();
  }
  void EngineClose() {
    if (shown)
      guard.EngineClosed();
    page = false;
    shown = false;
  }
  // The web process answers a show(): the engine opens the inspector. If
  // the guard says so, the backend closes it again on the next idle.
  void Answer(int64_t t) {
    page = true;
    shown = true;
    if (guard.EngineShown(t))
      EngineClose();
  }
  bool ReadsOpen(int64_t t) const {
    return guard.ReadsOpen(t, page);
  }
};

constexpr int64_t kMs = 1000;

}  // namespace

int main() {
  const int64_t t0 = 1'000'000'000;

  // Nothing asked: closed; an open reads open at once (the page exists).
  {
    Inspector i;
    EXPECT(!i.ReadsOpen(t0));
    i.Open(t0);
    EXPECT(i.ReadsOpen(t0));
    i.Answer(t0 + 5 * kMs);
    EXPECT(i.ReadsOpen(t0 + 5 * kMs));
    i.Close(t0 + 10 * kMs);
    EXPECT(!i.ReadsOpen(t0 + 10 * kMs));
  }

  // Open then close before the answer; the answer comes after the close and
  // is closed again; reads closed throughout; an open afterwards opens.
  {
    Inspector i;
    i.Open(t0);
    i.Close(t0 + 1 * kMs);
    EXPECT(!i.ReadsOpen(t0 + 1 * kMs));
    i.Answer(t0 + 200 * kMs);
    EXPECT(!i.shown && !i.page);
    EXPECT(!i.ReadsOpen(t0 + 3000 * kMs));
    i.Open(t0 + 3000 * kMs);
    EXPECT(i.ReadsOpen(t0 + 3000 * kMs));
    i.Answer(t0 + 3100 * kMs);
    EXPECT(i.shown);
    EXPECT(i.ReadsOpen(t0 + 3100 * kMs));
  }

  // The CI failure: toggle open (reads open at once, answer A not in yet),
  // toggle close, then open + close back to back with answer A arriving
  // between them (opening the inspector for real, so the close finds it
  // shown) and answer B right after the close. Both answers are closed again,
  // it reads closed at once and 3 s later, and a toggle then opens them.
  {
    Inspector i;
    i.Open(t0);  // toggle open, show #A
    EXPECT(i.ReadsOpen(t0));
    i.Close(t0 + 1 * kMs);  // toggle close
    EXPECT(!i.ReadsOpen(t0 + 1 * kMs));
    i.Open(t0 + 2 * kMs);    // open_devtools, show #B
    i.Answer(t0 + 3 * kMs);  // answer A: opens it, nothing held
    EXPECT(i.shown);
    i.Close(t0 + 4 * kMs);  // close_devtools finds it shown
    EXPECT(!i.ReadsOpen(t0 + 4 * kMs));
    i.Answer(t0 + 5 * kMs);  // answer B: closed again
    EXPECT(!i.shown && !i.page);
    EXPECT(!i.ReadsOpen(t0 + 5 * kMs));
    EXPECT(!i.ReadsOpen(t0 + 3005 * kMs));
    // toggle_devtools reads closed, so it opens.
    i.Open(t0 + 3005 * kMs);
    EXPECT(i.ReadsOpen(t0 + 3005 * kMs));
    i.Close(t0 + 3010 * kMs);
    EXPECT(!i.ReadsOpen(t0 + 3010 * kMs));
  }

  // Two answers outstanding after one close: the first doesn't use up the
  // close, the second is closed too.
  {
    Inspector i;
    i.Open(t0);
    i.Close(t0 + 1 * kMs);
    i.Open(t0 + 2 * kMs);
    i.Close(t0 + 3 * kMs);
    i.Answer(t0 + 100 * kMs);
    EXPECT(!i.shown && !i.ReadsOpen(t0 + 100 * kMs));
    i.Answer(t0 + 200 * kMs);
    EXPECT(!i.shown && !i.ReadsOpen(t0 + 200 * kMs));
  }

  // The engine reopened it but the idle close hasn't run yet: it still reads
  // closed; an open before that idle runs ends the close, so the idle leaves
  // it open.
  {
    Inspector i;
    i.Open(t0);
    i.Close(t0 + 1 * kMs);
    EXPECT(i.guard.EngineShown(t0 + 50 * kMs));  // idle close scheduled
    i.page = true;
    i.shown = true;
    EXPECT(!i.ReadsOpen(t0 + 50 * kMs));
    i.Open(t0 + 60 * kMs);
    EXPECT(!i.guard.Closing(t0 + 70 * kMs));  // the idle leaves it open
    EXPECT(i.ReadsOpen(t0 + 70 * kMs));
  }

  // A close long after the last API open, of an inspector that is open
  // (the user's, or long settled), holds nothing: a later open from the
  // context menu is the user's and reads open.
  {
    Inspector i;
    i.Open(t0);
    i.Answer(t0 + 10 * kMs);
    const int64_t later = t0 + kInspectorCloseGuardUsec + 1;
    i.Close(later);
    EXPECT(!i.guard.Closing(later));
    i.Answer(later + 1000 * kMs);  // the user opens them
    EXPECT(i.shown && i.ReadsOpen(later + 1000 * kMs));
  }

  // A close that finds the inspector still opening holds even without a
  // recent API open (its show came from elsewhere).
  {
    Inspector i;
    i.page = true;  // opening, not shown, no API open
    i.Close(t0);
    EXPECT(i.guard.Closing(t0));
    i.Answer(t0 + 100 * kMs);
    EXPECT(!i.shown && !i.ReadsOpen(t0 + 100 * kMs));
  }

  // A held close lapses: an answer past the window is believed.
  {
    Inspector i;
    i.Open(t0);
    i.Close(t0 + 1 * kMs);
    const int64_t late = t0 + 1 * kMs + kInspectorCloseGuardUsec;
    EXPECT(!i.guard.Closing(late));
    i.Answer(late);
    EXPECT(i.shown && i.ReadsOpen(late));
  }

  // Never closed: nothing is held, whatever the engine does.
  {
    InspectorCloseGuard g;
    EXPECT(!g.Closing(t0));
    EXPECT(!g.EngineShown(t0));
    g.EngineClosed();
    EXPECT(!g.ReadsOpen(t0, false));
    EXPECT(g.ReadsOpen(t0, true));
  }

  std::printf("inspector_close_guard_test: ok\n");
  return 0;
}
