// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// Unit tests for laufey_autofill.h, the autofill hook's engine-independent
// half (API 67): the script's messages parsed strictly, the event documents
// with the bridge's frame facts, answers checked against the event they
// answer (no values in an offer, no fill without the user's click), one
// answer per event, unknown ids, and the waiting events dropped when the
// handler goes, the document goes or the owner has too many. Plain asserts,
// no framework; no engine or OS API.

#include "laufey_autofill.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::fflush(stderr);                                                   \
      std::_Exit(1);                                                         \
    }                                                                        \
  } while (0)

using namespace laufey_common;

namespace {

// Documents with \" in them stay out of EXPECT's arguments: the macro
// stringizes them, and MSVC rejects a raw string holding \" there (C2017).

constexpr char kFormFound[] =
    R"({"kind":"form-found","origin":"https://a.example","sameOriginWithAncestors":true,)"
    R"("forms":[{"formId":"m1","fields":[)"
    R"({"id":"i1","type":"email","autocomplete":"username"},)"
    R"({"id":"i2","type":"password","autocomplete":"current-password","minLength":8,"maxLength":64,"pattern":"[a-z\"]+"}]}]})";
constexpr char kFormFoundEvent[] =
    R"({"id":5,"kind":"form-found","webviewId":3,"windowId":1,"partition":"ephemeral:x",)"
    R"("frame":{"origin":"https://a.example","topOrigin":"https://a.example","sameOriginWithAncestors":true},)"
    R"("forms":[{"formId":"m1","fields":[)"
    R"({"id":"i1","type":"email","autocomplete":"username"},)"
    R"({"id":"i2","type":"password","autocomplete":"current-password","minLength":8,"maxLength":64,"pattern":"[a-z\"]+"}]}]})";
constexpr char kFocus[] =
    R"({"kind":"focus","origin":"https://a.example","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2"})";
constexpr char kKeyIcon[] =
    R"({"kind":"key-icon","origin":"https://a.example","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2","userActivation":true})";
constexpr char kKeyIconSynthetic[] =
    R"({"kind":"key-icon","origin":"https://a.example","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2","userActivation":false})";
constexpr char kPick[] =
    R"({"kind":"pick","origin":"https://a.example","sameOriginWithAncestors":false,"formId":"m1","accountId":"acct 1","userActivation":true})";
constexpr char kPickEvent[] =
    R"({"id":9,"kind":"pick","webviewId":0,"windowId":2,"partition":null,)"
    R"("frame":{"origin":"https://a.example","topOrigin":"https://top.example","sameOriginWithAncestors":false},)"
    R"("formId":"m1","accountId":"acct 1","userActivation":true})";
constexpr char kSubmit[] =
    R"({"kind":"submit","origin":"https://a.example","sameOriginWithAncestors":true,"formId":"m1","values":{"i1":"me@a.example","i2":"p\"w"},"userActivation":true})";
constexpr char kSubmitBody[] =
    R"(,"formId":"m1","values":{"i1":"me@a.example","i2":"p\"w"},"userActivation":true)";

constexpr char kOffer[] =
    R"({"kind":"offer","fields":["i1","i2"],"accounts":[{"id":"a1","label":"me@a.example","site":"a.example"},{"id":"a2","label":"other"}],"generate":true})";
constexpr char kOfferPage[] =
    R"({"kind":"offer","fields":["i1","i2"],"accounts":[{"id":"a1","label":"me@a.example","site":"a.example"},{"id":"a2","label":"other"}],"generate":true})";
constexpr char kOfferMinimal[] = R"({"kind":"offer","fields":["i2"]})";
constexpr char kOfferMinimalPage[] =
    R"({"kind":"offer","fields":["i2"],"accounts":[],"generate":false})";
constexpr char kOfferWithValues[] =
    R"({"kind":"offer","fields":["i2"],"accounts":[],"values":{"i2":"secret"}})";
constexpr char kOfferWithPassword[] =
    R"({"kind":"offer","fields":["i2"],"accounts":[{"id":"a1","label":"me","password":"secret"}]})";
constexpr char kFill[] =
    R"({"kind":"fill","values":{"i1":"me@a.example","i2":"s3cr\"t"}})";
constexpr char kFillPage[] =
    R"({"kind":"fill","values":{"i1":"me@a.example","i2":"s3cr\"t"}})";
constexpr char kNone[] = R"({"kind":"none"})";
constexpr char kNoneWithValues[] = R"({"kind":"none","values":{"i2":"x"}})";

AutofillMessage Parse(const char* text) {
  AutofillMessage m;
  std::string why;
  bool ok = ParseAutofillMessage(text, &m, &why);
  if (!ok)
    std::fprintf(stderr, "parse failed: %s\n", why.c_str());
  EXPECT(ok);
  EXPECT(why.empty());
  return m;
}

AutofillSource Source() {
  AutofillSource s;
  s.window_id = 1;
  s.webview_id = 3;
  s.has_partition = true;
  s.partition = "ephemeral:x";
  s.origin = "https://a.example";
  s.top_origin = "https://a.example";
  s.same_origin_with_ancestors = true;
  return s;
}

// --- Messages
// --------------------------------------------------------------------

void TestMessages() {
  AutofillMessage m = Parse(kFormFound);
  EXPECT(m.kind == AutofillKind::kFormFound);
  EXPECT(m.origin == "https://a.example");
  EXPECT(m.same_origin_with_ancestors);
  EXPECT(!m.user_activation);
  EXPECT(AutofillEventJson(5, Source(), m) == kFormFoundEvent);

  m = Parse(kFocus);
  EXPECT(m.kind == AutofillKind::kFocus);
  EXPECT(m.body == R"(,"formId":"m1","fieldId":"i2")");

  m = Parse(kKeyIcon);
  EXPECT(m.kind == AutofillKind::kKeyIcon && m.user_activation);
  m = Parse(kKeyIconSynthetic);
  EXPECT(m.kind == AutofillKind::kKeyIcon && !m.user_activation);

  // The frame members are the bridge's, whatever the script said.
  m = Parse(kPick);
  EXPECT(m.kind == AutofillKind::kPick && !m.same_origin_with_ancestors);
  AutofillSource s;
  s.window_id = 2;
  s.webview_id = 0;
  s.origin = "https://a.example";
  s.top_origin = "https://top.example";
  s.same_origin_with_ancestors = false;
  EXPECT(AutofillEventJson(9, s, m) == kPickEvent);

  m = Parse(kSubmit);
  EXPECT(m.kind == AutofillKind::kSubmit && m.user_activation);
  EXPECT(m.body == kSubmitBody);

  std::string long_value(kAutofillMaxValueBytes + 1, 'x');
  std::string too_long_value =
      R"({"kind":"submit","origin":"https://a.example","sameOriginWithAncestors":true,"formId":"m1","values":{"i1":")" +
      long_value + R"("},"userActivation":true})";
  std::string many_forms =
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[)";
  for (size_t i = 0; i <= kAutofillMaxForms; i++) {
    many_forms += (i ? "," : "") + std::string(R"({"formId":"m)") +
                  std::to_string(i) +
                  R"(","fields":[{"id":"f)" + std::to_string(i) +
                  R"(","type":"password","autocomplete":""}]})";
  }
  many_forms += "]}";

  const std::vector<std::string> bad = {
      "",
      "[]",
      "{}",
      "not json",
      R"({"kind":"steal","origin":"o","sameOriginWithAncestors":true})",
      // Unknown, repeated or missing members.
      R"({"kind":"focus","origin":"o","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2","extra":1})",
      R"({"kind":"focus","origin":"o","sameOriginWithAncestors":true,"formId":"m1","formId":"m2","fieldId":"i2"})",
      R"({"kind":"focus","origin":"o","formId":"m1","fieldId":"i2"})",
      R"({"kind":"focus","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2"})",
      R"({"kind":"key-icon","origin":"o","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2"})",
      R"({"kind":"key-icon","origin":"o","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2","userActivation":1})",
      // Values only in a submit.
      R"({"kind":"focus","origin":"o","sameOriginWithAncestors":true,"formId":"m1","fieldId":"i2","values":{"i2":"x"}})",
      // Ids.
      R"({"kind":"focus","origin":"o","sameOriginWithAncestors":true,"formId":"m 1","fieldId":"i2"})",
      R"({"kind":"focus","origin":"o","sameOriginWithAncestors":true,"formId":"","fieldId":"i2"})",
      R"({"kind":"focus","origin":"o","sameOriginWithAncestors":true,"formId":"m1","fieldId":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"})",
      // Forms.
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[]})",
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[{"formId":"m1","fields":[]}]})",
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[{"formId":"m1","fields":[{"id":"i1","type":"Pass word","autocomplete":""}]}]})",
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[{"formId":"m1","fields":[{"id":"i1","type":"text","autocomplete":"","minLength":-1}]}]})",
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[{"formId":"m1","fields":[{"id":"i1","type":"text","autocomplete":"","maxLength":1.5}]}]})",
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[{"formId":"m1","fields":[{"id":"i1","type":"text","autocomplete":"","value":"x"}]}]})",
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[{"formId":"m1","fields":[{"id":"i1","type":"text","autocomplete":""},{"id":"i1","type":"text","autocomplete":""}]}]})",
      R"({"kind":"form-found","origin":"o","sameOriginWithAncestors":true,"forms":[{"formId":"m1","fields":[{"id":"i1","type":"text","autocomplete":""}]},{"formId":"m1","fields":[{"id":"i2","type":"text","autocomplete":""}]}]})",
      many_forms,
      // Submits.
      R"({"kind":"submit","origin":"o","sameOriginWithAncestors":true,"formId":"m1","values":{"i 1":"x"},"userActivation":true})",
      R"({"kind":"submit","origin":"o","sameOriginWithAncestors":true,"formId":"m1","values":{"i1":1},"userActivation":true})",
      R"({"kind":"submit","origin":"o","sameOriginWithAncestors":true,"formId":"m1","values":{"i1":"a","i1":"b"},"userActivation":true})",
      too_long_value,
      std::string(kAutofillMaxMessageBytes + 1, ' '),
  };
  for (const std::string& text : bad) {
    AutofillMessage scratch;
    std::string why;
    EXPECT(!ParseAutofillMessage(text, &scratch, &why));
    EXPECT(!why.empty());
    // A refusal never quotes the message (which may hold values).
    EXPECT(why.find("me@a.example") == std::string::npos);
  }
}

// --- Answers
// ---------------------------------------------------------------------

AutofillAnswerCheck Check(AutofillKind kind, bool activation, const char* a,
                          std::string* page = nullptr) {
  std::string out, why;
  AutofillAnswerCheck c = CheckAutofillAnswer(kind, activation, a, &out, &why);
  if (c == AutofillAnswerCheck::kOk) {
    EXPECT(why.empty());
    EXPECT(!out.empty());
  } else {
    EXPECT(!why.empty());
    EXPECT(out.empty());
  }
  if (page)
    *page = out;
  return c;
}

void TestAnswers() {
  using K = AutofillKind;
  using C = AutofillAnswerCheck;
  std::string page;

  // Offers: form-found and focus only, never with values.
  EXPECT(Check(K::kFormFound, false, kOffer, &page) == C::kOk);
  EXPECT(page == kOfferPage);
  EXPECT(Check(K::kFocus, false, kOfferMinimal, &page) == C::kOk);
  EXPECT(page == kOfferMinimalPage);
  EXPECT(Check(K::kFormFound, false, kOfferWithValues) == C::kRefused);
  EXPECT(Check(K::kFocus, false, kOfferWithValues) == C::kRefused);
  EXPECT(Check(K::kFormFound, false, kOfferWithPassword) == C::kRefused);
  EXPECT(Check(K::kKeyIcon, true, kOffer) == C::kRefused);
  EXPECT(Check(K::kPick, true, kOffer) == C::kRefused);

  // Fills: key-icon and pick with the user's click only.
  EXPECT(Check(K::kKeyIcon, true, kFill, &page) == C::kOk);
  EXPECT(page == kFillPage);
  EXPECT(Check(K::kPick, true, kFill, &page) == C::kOk);
  EXPECT(Check(K::kKeyIcon, false, kFill) == C::kRefused);
  EXPECT(Check(K::kPick, false, kFill) == C::kRefused);
  EXPECT(Check(K::kFormFound, false, kFill) == C::kRefused);
  EXPECT(Check(K::kFocus, true, kFill) == C::kRefused);

  // None: any of the four; never values.
  for (K k : {K::kFormFound, K::kFocus, K::kKeyIcon, K::kPick}) {
    EXPECT(Check(k, false, kNone, &page) == C::kOk);
    EXPECT(page == kNone);
    EXPECT(Check(k, true, kNoneWithValues) == C::kRefused);
  }

  // A submit takes no answer.
  EXPECT(Check(K::kSubmit, true, kNone) == C::kInvalid);

  for (const char* bad : {
           "", "[]", "{}", "null", R"({"kind":"steal"})",
           R"({"kind":"offer"})", R"({"kind":"offer","fields":[]})",
           R"({"kind":"offer","fields":["i 2"]})",
           R"({"kind":"offer","fields":["i2","i2"]})",
           R"({"kind":"offer","fields":["i2"],"accounts":{}})",
           R"({"kind":"offer","fields":["i2"],"accounts":["a1"]})",
           R"({"kind":"offer","fields":["i2"],"accounts":[{"id":"a1"}]})",
           R"({"kind":"offer","fields":["i2"],"accounts":[{"id":"","label":"x"}]})",
           R"({"kind":"offer","fields":["i2"],"accounts":[{"id":"generate","label":"x"}]})",
           R"({"kind":"offer","fields":["i2"],"accounts":[{"id":"a","label":"x"},{"id":"a","label":"y"}]})",
           R"({"kind":"offer","fields":["i2"],"generate":"yes"})",
           R"({"kind":"offer","fields":["i2"],"extra":true})",
           R"({"kind":"none","extra":true})",
       }) {
    EXPECT(Check(K::kFormFound, false, bad) == C::kInvalid);
  }
  for (const char* bad : {
           R"({"kind":"fill"})", R"({"kind":"fill","values":{}})",
           R"({"kind":"fill","values":[]})",
           R"({"kind":"fill","values":{"i2":1}})",
           R"({"kind":"fill","values":{"i 2":"x"}})",
           R"({"kind":"fill","values":{"i2":"x"},"extra":1})",
       }) {
    EXPECT(Check(K::kPick, true, bad) == C::kInvalid);
  }
}

// --- The registry
// -----------------------------------------------------------------

std::vector<std::string> g_events;

void Handler(void* user_data, const char* json) {
  EXPECT(user_data == &g_events);
  g_events.push_back(json);
}

uint64_t IdOf(const std::string& event) {
  // {"id":<n>,...
  return std::strtoull(event.c_str() + 6, nullptr, 10);
}

struct Done {
  int calls = 0;
  bool answered = false;
  std::string page;
  AutofillDone Fn() {
    return [this](const std::string* p) {
      calls++;
      answered = p != nullptr;
      page = p ? *p : std::string();
    };
  }
};

void TestRegistry() {
  // No handler: nothing is delivered.
  SetAutofillHandler(nullptr, nullptr);
  EXPECT(!HasAutofillHandler());
  Done none;
  EXPECT(DeliverAutofillEvent(NewAutofillOwner(), Source(), Parse(kFocus),
                              none.Fn()) == 0);
  EXPECT(none.calls == 0);
  EXPECT(PendingAutofillEventsForTesting() == 0);

  SetAutofillHandler(Handler, &g_events);
  EXPECT(HasAutofillHandler());
  uint64_t owner = NewAutofillOwner();
  EXPECT(owner != 0 && NewAutofillOwner() != owner);

  // Answered once.
  Done d;
  uint64_t id = DeliverAutofillEvent(owner, Source(), Parse(kFormFound), d.Fn());
  EXPECT(id != 0);
  EXPECT(g_events.size() == 1 && IdOf(g_events.back()) == id);
  EXPECT(g_events.back().find("\"kind\":\"form-found\"") != std::string::npos);
  EXPECT(PendingAutofillEventsForTesting() == 1);
  EXPECT(RespondAutofill(id, kOffer) == LAUFEY_WEBVIEW_OK);
  EXPECT(d.calls == 1 && d.answered && d.page == kOfferPage);
  EXPECT(RespondAutofill(id, kOffer) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondAutofill(id, kNone) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(d.calls == 1);
  EXPECT(PendingAutofillEventsForTesting() == 0);

  // Unknown ids and NULL answers.
  EXPECT(RespondAutofill(0, kNone) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondAutofill(987654321, kNone) == LAUFEY_WEBVIEW_INVALID);

  // A refused answer leaves the event waiting; a good one then answers it.
  Done off;
  id = DeliverAutofillEvent(owner, Source(), Parse(kFocus), off.Fn());
  EXPECT(RespondAutofill(id, nullptr) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondAutofill(id, "{") == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondAutofill(id, kOfferWithValues) == LAUFEY_WEBVIEW_NOT_ALLOWED);
  EXPECT(RespondAutofill(id, kFill) == LAUFEY_WEBVIEW_NOT_ALLOWED);
  EXPECT(off.calls == 0);
  EXPECT(RespondAutofill(id, kNone) == LAUFEY_WEBVIEW_OK);
  EXPECT(off.calls == 1 && off.page == kNone);

  // A fill needs the user's click.
  Done synthetic;
  id = DeliverAutofillEvent(owner, Source(), Parse(kKeyIconSynthetic),
                            synthetic.Fn());
  EXPECT(RespondAutofill(id, kFill) == LAUFEY_WEBVIEW_NOT_ALLOWED);
  EXPECT(synthetic.calls == 0);
  EXPECT(RespondAutofill(id, kNone) == LAUFEY_WEBVIEW_OK);
  Done clicked;
  id = DeliverAutofillEvent(owner, Source(), Parse(kKeyIcon), clicked.Fn());
  EXPECT(RespondAutofill(id, kFill) == LAUFEY_WEBVIEW_OK);
  EXPECT(clicked.calls == 1 && clicked.page == kFillPage);

  // A submit carries its values to the handler and never waits.
  Done submit;
  size_t before = g_events.size();
  id = DeliverAutofillEvent(owner, Source(), Parse(kSubmit), submit.Fn());
  EXPECT(id != 0 && g_events.size() == before + 1);
  EXPECT(g_events.back().find(kSubmitBody) != std::string::npos);
  EXPECT(submit.calls == 1 && !submit.answered);
  EXPECT(RespondAutofill(id, kNone) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(PendingAutofillEventsForTesting() == 0);

  // The handler may answer from inside its call.
  struct Inline {
    static void Fn(void* ud, const char* json) {
      static_cast<std::vector<std::string>*>(ud)->push_back(json);
      EXPECT(RespondAutofill(IdOf(json), kNone) == LAUFEY_WEBVIEW_OK);
    }
  };
  std::vector<std::string> inline_events;
  SetAutofillHandler(Inline::Fn, &inline_events);
  Done in;
  id = DeliverAutofillEvent(owner, Source(), Parse(kFocus), in.Fn());
  EXPECT(id != 0 && in.calls == 1 && in.answered);
  EXPECT(PendingAutofillEventsForTesting() == 0);
  SetAutofillHandler(Handler, &g_events);

  // The document goes: its events are dropped, others stay.
  uint64_t other = NewAutofillOwner();
  Done a, b, c;
  uint64_t ida = DeliverAutofillEvent(owner, Source(), Parse(kFocus), a.Fn());
  uint64_t idb = DeliverAutofillEvent(owner, Source(), Parse(kFocus), b.Fn());
  uint64_t idc = DeliverAutofillEvent(other, Source(), Parse(kFocus), c.Fn());
  WithdrawAutofillEvents(owner);
  EXPECT(a.calls == 1 && !a.answered && b.calls == 1 && !b.answered);
  EXPECT(c.calls == 0);
  EXPECT(RespondAutofill(ida, kNone) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondAutofill(idb, kNone) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondAutofill(idc, kNone) == LAUFEY_WEBVIEW_OK);

  // An owner past the limit loses its oldest waiting event.
  std::vector<Done> many(kAutofillMaxPendingPerOwner + 1);
  std::vector<uint64_t> ids;
  for (auto& m : many)
    ids.push_back(DeliverAutofillEvent(owner, Source(), Parse(kFocus), m.Fn()));
  EXPECT(many[0].calls == 1 && !many[0].answered);
  EXPECT(RespondAutofill(ids[0], kNone) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(PendingAutofillEventsForTesting() == kAutofillMaxPendingPerOwner);
  EXPECT(many[1].calls == 0);

  // The handler goes: every waiting event is dropped, its answer refused.
  SetAutofillHandler(nullptr, nullptr);
  EXPECT(PendingAutofillEventsForTesting() == 0);
  for (size_t i = 1; i < many.size(); i++)
    EXPECT(many[i].calls == 1 && !many[i].answered);
  EXPECT(RespondAutofill(ids[1], kNone) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(!HasAutofillHandler());
}

// Answers race from several threads: each event is done exactly once.
void TestConcurrentAnswers() {
  SetAutofillHandler(Handler, &g_events);
  uint64_t owner = NewAutofillOwner();
  std::atomic<int> calls{0};
  uint64_t id = DeliverAutofillEvent(
      owner, Source(), Parse(kFocus),
      [&calls](const std::string*) { calls.fetch_add(1); });
  std::atomic<int> ok{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; i++) {
    threads.emplace_back([&] {
      if (RespondAutofill(id, kNone) == LAUFEY_WEBVIEW_OK)
        ok.fetch_add(1);
    });
  }
  for (auto& t : threads)
    t.join();
  EXPECT(ok.load() == 1);
  EXPECT(calls.load() == 1);
  SetAutofillHandler(nullptr, nullptr);
}

}  // namespace

int main() {
  TestMessages();
  TestAnswers();
  TestRegistry();
  TestConcurrentAnswers();
  std::printf("autofill_test: ok\n");
  return 0;
}
