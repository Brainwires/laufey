// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Which document a message from a web view's top frame came from, on an
// engine whose script messages name no frame (WebKitGTK).
//
// The engine's "current URI" moves as soon as a navigation starts (and on
// every redirect), before the new document commits, while the old document
// keeps running and can still post messages. Reading the URI when a message
// arrives can therefore attribute the old document's call to the origin it
// is navigating to. CommittedOriginGate instead records the origin when the
// main frame commits a document (WEBKIT_LOAD_COMMITTED), and accepts a
// message only when:
//
// - no navigation is pending: while one is (LOAD_STARTED .. COMMITTED /
//   FINISHED), messages are held, then dropped if another document commits
//   (theirs is gone) or handed back when the load ends without committing
//   (a download, a 204, a failure: theirs is still the page);
// - the origin the sender reports (captured at document start, before any
//   page script runs, in the sender's own closure or isolated world) equals
//   the committed origin exactly: an opaque document ("null", e.g. a
//   CSP-sandboxed page whose URL has an origin) never matches a URL's
//   origin, and a message from a document that isn't the committed one is
//   dropped.
//
// AttributableOrigin gives the same answer for an engine request that names
// no origin at all (a permission request): the committed origin, or none
// while a navigation is pending.
//
// Single-threaded (the engine's UI thread); header-only and engine-free, so
// tests/committed_origin_test.cc covers it.

#ifndef LAUFEY_COMMITTED_ORIGIN_H_
#define LAUFEY_COMMITTED_ORIGIN_H_

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace laufey_common {

class CommittedOriginGate {
 public:
  // Messages held during one pending navigation; more are dropped.
  static constexpr size_t kMaxHeld = 64;

  enum class Decision {
    kAccept,  // `*origin` is the committed origin
    kHold,    // kept until the navigation settles
    kDrop,
  };

  // The main frame started a load (provisional).
  void LoadStarted() {
    pending_ = true;
  }

  // The main frame committed a document whose origin is `origin`
  // (serialized, as laufey_bridge_origin.h's OriginOfUrl gives it). Held
  // messages were the previous document's: dropped.
  void Committed(const std::string& origin) {
    committed_ = origin;
    has_committed_ = true;
    pending_ = false;
    held_.clear();
  }

  // The load ended (finished, or failed before committing): messages held
  // meanwhile belong to the document still shown; they are returned, to be
  // decided again.
  std::vector<std::string> LoadSettled() {
    pending_ = false;
    std::vector<std::string> out;
    out.swap(held_);
    return out;
  }

  // A message reporting `reported_origin` (its sender's own origin).
  // `message` is kept when the decision is kHold.
  Decision Decide(const std::string& reported_origin, std::string message,
                  std::string* origin) {
    if (!has_committed_)
      return Decision::kDrop;
    if (pending_) {
      if (held_.size() >= kMaxHeld)
        return Decision::kDrop;
      held_.push_back(std::move(message));
      return Decision::kHold;
    }
    if (reported_origin.empty() || reported_origin != committed_)
      return Decision::kDrop;
    if (origin)
      *origin = committed_;
    return Decision::kAccept;
  }

  // The origin of a request the engine attributes to the top frame without
  // naming its origin (WebKitGTK's permission requests): the committed
  // origin, or "" while a navigation is pending or before anything
  // committed. A request then is refused, never attributed to the web view's
  // URI (a pending navigation's target while the old document still runs).
  std::string AttributableOrigin() const {
    return has_committed_ && !pending_ ? committed_ : std::string();
  }

  bool pending() const {
    return pending_;
  }
  bool has_committed() const {
    return has_committed_;
  }
  const std::string& committed_origin() const {
    return committed_;
  }
  size_t held() const {
    return held_.size();
  }

 private:
  std::string committed_;
  bool has_committed_ = false;
  bool pending_ = false;
  std::vector<std::string> held_;
};

}  // namespace laufey_common

#endif  // LAUFEY_COMMITTED_ORIGIN_H_
