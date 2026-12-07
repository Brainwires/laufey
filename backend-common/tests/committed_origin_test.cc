// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// CommittedOriginGate (laufey_committed_origin.h): a message is attributed
// to the committed document only, never to a navigation still pending.

#include "laufey_committed_origin.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using laufey_common::CommittedOriginGate;
using Decision = CommittedOriginGate::Decision;

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::_Exit(1);                                                         \
    }                                                                        \
  } while (0)

int main() {
  CommittedOriginGate gate;
  std::string origin;

  // Nothing committed yet: nothing is accepted.
  EXPECT(gate.Decide("https://evil.test", "m0", &origin) == Decision::kDrop);

  gate.LoadStarted();
  gate.Committed("https://evil.test");
  gate.LoadSettled();
  EXPECT(gate.Decide("https://evil.test", "m1", &origin) == Decision::kAccept);
  EXPECT(origin == "https://evil.test");

  // The attack: the evil page starts a navigation to the victim, which
  // doesn't commit (a 204), and calls meanwhile. The engine's URI already
  // names the victim; the gate holds the call...
  gate.LoadStarted();
  origin.clear();
  EXPECT(gate.Decide("https://evil.test", "call", &origin) == Decision::kHold);
  EXPECT(origin.empty());
  // ...and a claim to be the victim is no better.
  EXPECT(gate.Decide("https://victim.test", "forged", &origin) ==
         Decision::kHold);
  // The load ends without committing: the held calls are the evil page's,
  // decided again against the committed (evil) origin.
  std::vector<std::string> released = gate.LoadSettled();
  EXPECT(released.size() == 2);
  EXPECT(released[0] == "call" && released[1] == "forged");
  EXPECT(gate.Decide("https://evil.test", "call", &origin) ==
         Decision::kAccept);
  EXPECT(origin == "https://evil.test");
  EXPECT(gate.Decide("https://victim.test", "forged", &origin) ==
         Decision::kDrop);

  // A navigation that commits: calls held meanwhile belonged to the old
  // document and are dropped; the old document's late calls don't match.
  gate.LoadStarted();
  EXPECT(gate.Decide("https://evil.test", "late", &origin) == Decision::kHold);
  gate.Committed("https://victim.test");
  EXPECT(gate.held() == 0);
  EXPECT(gate.LoadSettled().empty());
  EXPECT(gate.Decide("https://evil.test", "later", &origin) == Decision::kDrop);
  EXPECT(gate.Decide("https://victim.test", "own", &origin) ==
         Decision::kAccept);
  EXPECT(origin == "https://victim.test");

  // An opaque document (a CSP-sandboxed page) reports "null": never the
  // URL's origin.
  gate.LoadStarted();
  gate.Committed("app://main");
  gate.LoadSettled();
  EXPECT(gate.Decide("null", "m", &origin) == Decision::kDrop);
  EXPECT(gate.Decide("", "m", &origin) == Decision::kDrop);
  EXPECT(gate.Decide("app://main", "m", &origin) == Decision::kAccept);

  // Held calls are bounded.
  gate.LoadStarted();
  for (size_t i = 0; i < CommittedOriginGate::kMaxHeld; ++i)
    EXPECT(gate.Decide("app://main", "x", &origin) == Decision::kHold);
  EXPECT(gate.Decide("app://main", "x", &origin) == Decision::kDrop);
  EXPECT(gate.LoadSettled().size() == CommittedOriginGate::kMaxHeld);

  // A permission request names no origin (WebKitGTK): it is the committed
  // document's, and none while a navigation is pending, so a page can't
  // start a navigation to a trusted origin (a 204) and ask for the camera
  // meanwhile under that origin.
  {
    CommittedOriginGate media;
    EXPECT(media.AttributableOrigin().empty());
    media.LoadStarted();
    EXPECT(media.AttributableOrigin().empty());
    media.Committed("https://evil.test");
    EXPECT(media.AttributableOrigin() == "https://evil.test");
    media.LoadSettled();
    EXPECT(media.AttributableOrigin() == "https://evil.test");
    media.LoadStarted();  // to https://victim.test, which never commits
    EXPECT(media.AttributableOrigin().empty());
    media.LoadSettled();
    EXPECT(media.AttributableOrigin() == "https://evil.test");
    media.LoadStarted();
    media.Committed("https://victim.test");
    EXPECT(media.AttributableOrigin() == "https://victim.test");
    // An opaque document's origin is reported as it is ("null"), which no
    // grant accepts (MediaCaptureGrantStands).
    media.LoadStarted();
    media.Committed("null");
    EXPECT(media.AttributableOrigin() == "null");
  }

  std::printf("laufey_committed_origin_test: ok\n");
  return 0;
}
