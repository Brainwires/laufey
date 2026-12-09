// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The app's autofill hook (set_autofill_handler / autofill_respond, API 67):
// one handler for the whole app, the events the hook's script reports, and
// the answers routed back to the document that asked. Engine-independent;
// the web view bridges (autofill_bridge_mac.mm, autofill_bridge_linux.cc)
// take the script's messages, add the engine's facts (the frame's origin,
// the view) and act on the answers.
//
// What the core enforces, whatever the bridge or the script does:
// - a message from the script is checked strictly (ParseAutofillMessage):
//   its kind, its ids, its sizes; nothing else gets into an event;
// - the event's frame members (origin, topOrigin, sameOriginWithAncestors),
//   the view and the partition are the bridge's (AutofillSource), never the
//   script's;
// - an answer is checked against the event it answers
//   (CheckAutofillAnswer): an offer carries no values and goes only to
//   "form-found" / "focus"; a fill goes only to a "key-icon" / "pick" whose
//   userActivation is true; the page gets a rebuilt answer with only the
//   members its kind has;
// - an event is answered at most once; a "submit" is never waiting.
//
// Threading: everything here is safe from any thread. The handler is called
// without the registry's lock held, on the thread that calls
// DeliverAutofillEvent (the bridges' UI thread). `on_done` runs exactly once
// per delivered event, on the thread that answers (RespondAutofill), drops
// (WithdrawAutofillEvents, an eviction, SetAutofillHandler(NULL)) or, for a
// "submit", inside DeliverAutofillEvent.

#ifndef LAUFEY_AUTOFILL_H_
#define LAUFEY_AUTOFILL_H_

#include <laufey.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace laufey_common {

// Limits on what a message from the script may carry.
inline constexpr size_t kAutofillMaxMessageBytes = 256 * 1024;
inline constexpr size_t kAutofillMaxForms = 32;
inline constexpr size_t kAutofillMaxFields = 64;  // per form; per fill
inline constexpr size_t kAutofillMaxIdBytes = 32;
inline constexpr size_t kAutofillMaxTypeBytes = 32;
inline constexpr size_t kAutofillMaxAutocompleteBytes = 256;
inline constexpr size_t kAutofillMaxPatternBytes = 1024;
inline constexpr int64_t kAutofillMaxLength = 524288;
inline constexpr size_t kAutofillMaxValueBytes = 4096;
// Limits on an answer.
inline constexpr size_t kAutofillMaxAccounts = 64;
inline constexpr size_t kAutofillMaxAccountIdBytes = 256;
inline constexpr size_t kAutofillMaxLabelBytes = 256;
// Events one view (an owner) may have waiting; past it the oldest is dropped.
inline constexpr size_t kAutofillMaxPendingPerOwner = 32;

enum class AutofillKind { kFormFound, kFocus, kKeyIcon, kPick, kSubmit };

// "form-found", "focus", "key-icon", "pick", "submit".
const char* AutofillKindName(AutofillKind kind);

// A message from the hook's script, checked. `body` is the kind's members
// as the event carries them, canonical JSON starting with a comma
// (`,"forms":[...]`, `,"formId":"m1","fieldId":"i2"`, ...).
struct AutofillMessage {
  AutofillKind kind = AutofillKind::kFormFound;
  // The script's own reading of its document (`self.origin`) and of its
  // ancestors (every one same-origin with it). The bridge compares the
  // origin with the engine's and never reports either as the engine's.
  std::string origin;
  bool same_origin_with_ancestors = false;
  // key-icon / pick / submit: trusted input in the script's world.
  bool user_activation = false;
  std::string body;
};

// Parses a message from the script: false (and `why`, which never quotes the
// message) for anything malformed, oversized or unknown.
bool ParseAutofillMessage(const std::string& text, AutofillMessage* out,
                          std::string* why);

// Where an event comes from: the bridge's facts (the engine's), never the
// page's.
struct AutofillSource {
  uint32_t window_id = 0;
  uint32_t webview_id = 0;  // 0: the window's own page
  // A child web view's partition; a window's own page has none (null).
  bool has_partition = false;
  std::string partition;
  std::string origin;
  std::string top_origin;
  bool same_origin_with_ancestors = true;
};

// The event document: {"id","kind","webviewId","windowId","partition",
// "frame":{...},<the message's body>}.
std::string AutofillEventJson(uint64_t id, const AutofillSource& source,
                              const AutofillMessage& message);

enum class AutofillAnswerCheck {
  kOk,       // `page_json` is the answer to hand the script
  kInvalid,  // not an answer (LAUFEY_WEBVIEW_INVALID)
  kRefused,  // an answer this event can't take (LAUFEY_WEBVIEW_NOT_ALLOWED)
};

// Checks `answer` against an event of `kind` (with its `user_activation`)
// and rebuilds it for the script: {"kind":"offer","fields":[...],
// "accounts":[{"id","label","site"?}],"generate":bool},
// {"kind":"fill","values":{...}} or {"kind":"none"}.
AutofillAnswerCheck CheckAutofillAnswer(AutofillKind kind,
                                        bool user_activation,
                                        const std::string& answer,
                                        std::string* page_json,
                                        std::string* why);

// set_autofill_handler: `handler` NULL removes it; the events it hasn't
// answered are dropped (their `on_done` gets nullptr).
void SetAutofillHandler(laufey_autofill_fn handler, void* user_data);
bool HasAutofillHandler();

// A token naming one view's events (one per bridge).
uint64_t NewAutofillOwner();

// `page_json` the checked answer, or nullptr: dropped unanswered.
using AutofillDone = std::function<void(const std::string* page_json)>;

// Delivers an event for `owner`'s document. Returns its id, or 0 without a
// handler (nothing delivered; `on_done` is not called). A "submit" is
// delivered and done at once (`on_done(nullptr)` before this returns);
// another kind waits for RespondAutofill, and the owner's oldest waiting
// event is dropped first if it already has kAutofillMaxPendingPerOwner.
uint64_t DeliverAutofillEvent(uint64_t owner, const AutofillSource& source,
                              const AutofillMessage& message,
                              AutofillDone on_done);

// The owner's document went away (navigated, closed): drops its waiting
// events (`on_done(nullptr)` each); a later answer is INVALID.
void WithdrawAutofillEvents(uint64_t owner);

// autofill_respond: LAUFEY_WEBVIEW_OK (answered: `on_done` got the page's
// answer), LAUFEY_WEBVIEW_INVALID (no such waiting event, NULL or malformed
// answer) or LAUFEY_WEBVIEW_NOT_ALLOWED (refused; the event still waits).
int32_t RespondAutofill(uint64_t id, const char* answer_json);

// A debug line on stderr when LAUFEY_TRACE_AUTOFILL is set. `what` must
// never hold a field value, an account or a URL.
void AutofillTrace(const char* what);

// Events waiting for an answer (tests).
size_t PendingAutofillEventsForTesting();

}  // namespace laufey_common

#endif  // LAUFEY_AUTOFILL_H_
