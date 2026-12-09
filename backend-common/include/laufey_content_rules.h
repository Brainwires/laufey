// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// Content blocking for web views (API 66, laufey.h webview_content_rules_*):
// Safari's content-blocker JSON format, parsed and evaluated with no OS API,
// so it is tested once (content_rules_test.cc). See docs/webviews.md
// ("Content blocking").
//
//   - ContentRuleList::Parse: a rule list, validated (the rule at fault and
//     why), each trigger compiled. Every engine parses with it, so a list is
//     accepted or refused the same way everywhere; WKWebView and WebKitGTK
//     then compile the same JSON natively.
//   - ContentRuleList::Evaluate: laufey's own matcher, for the engines with
//     no native content blocker (WebView2, CEF): which actions a request (or
//     a document's stylesheet) gets, with Safari's ordering
//     ("ignore-previous-rules" drops the earlier rules' actions).
//   - ContentUrlFilter: Safari's url-filter regular expression subset, as a
//     Thompson NFA (linear time, no recursion, no backtracking).
//   - ContentRules: the installed lists by identifier, the lists each web
//     view and each partition applies, each view's allowed sites (none of
//     its lists act on their pages) and blocked-request count.
//   - ContentRulesAnswer: webview_content_rules_add / _remove's
//     exactly-once `done`, and CompileContentRuleListAsync, the parse off
//     the caller's thread.

#ifndef LAUFEY_CONTENT_RULES_H_
#define LAUFEY_CONTENT_RULES_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "laufey.h"

namespace laufey_common {

// laufey.h's limits, and the ones it leaves to laufey.
constexpr size_t kMaxContentRules = LAUFEY_CONTENT_RULES_MAX_RULES;
constexpr size_t kMaxContentRulesJsonBytes =
    LAUFEY_CONTENT_RULES_MAX_JSON_BYTES;
constexpr size_t kMaxContentRuleLists = LAUFEY_CONTENT_RULES_MAX_LISTS;
constexpr size_t kMaxContentRuleListsApplied = LAUFEY_CONTENT_RULES_MAX_APPLIED;
constexpr size_t kMaxContentAllowedSites =
    LAUFEY_CONTENT_RULES_MAX_ALLOWED_SITES;
// A url-filter / if-top-url pattern, in bytes.
constexpr size_t kMaxContentUrlFilterLength = 4096;
// A css-display-none selector list, in bytes.
constexpr size_t kMaxContentSelectorLength = 8192;
// Entries of one if-domain / unless-domain / if-top-url / unless-top-url
// array.
constexpr size_t kMaxContentTriggerEntries = 50000;
// The longest URL matched in full: past it, the first this many bytes are
// matched and '$' never matches (a page can't make laufey scan megabytes of
// a data: URL per rule).
constexpr size_t kMaxContentMatchedUrlBytes = 64 * 1024;

// A rule list identifier: 1..64 characters of [A-Za-z0-9._:-], the first
// alphanumeric (a partition name's rules).
bool IsValidContentRuleListIdentifier(const std::string& identifier);

// --- Resource types --------------------------------------------------------
//
// "resource-type" values as bits. An engine maps its request type to the
// bits it satisfies (a fetch() is both "raw" and "fetch"; a WebSocket both
// "raw" and "websocket").
enum ContentResourceType : uint32_t {
  kContentDocument = 1u << 0,
  kContentImage = 1u << 1,
  kContentStyleSheet = 1u << 2,
  kContentScript = 1u << 3,
  kContentFont = 1u << 4,
  kContentRaw = 1u << 5,
  kContentSvgDocument = 1u << 6,
  kContentMedia = 1u << 7,
  kContentPopup = 1u << 8,
  kContentPing = 1u << 9,
  kContentFetch = 1u << 10,
  kContentWebSocket = 1u << 11,
  kContentOther = 1u << 12,
  kContentAllTypes = (1u << 13) - 1,
};

// The bit of a "resource-type" value, or 0 when it names none.
uint32_t ContentResourceTypeBit(const std::string& name);

// --- url-filter --------------------------------------------------------------

// Safari's url-filter subset (WebKit's URLFilterParser): ASCII only;
// literal characters, '\' escaping a non-alphanumeric character, '.', a
// character set ("[a-z]", "[^/]", ranges, a '\'-escaped member), groups
// "(...)", the quantifiers '*', '+', '?' after a character, set, '.' or
// group, '^' only first and '$' only last. No '|', no "{n,m}", no
// backreferences or lookarounds, no "\d" / "\w" / "\s" / "\b" classes.
class ContentUrlFilter {
 public:
  // Compiles `pattern`; false with `error` saying why. `case_sensitive`
  // false (Safari's default) matches ASCII letters in either case.
  bool Compile(const std::string& pattern, bool case_sensitive,
               std::string* error);
  // Whether the pattern matches somewhere in `url` (anchored by '^' / '$').
  bool Matches(const std::string& url) const;
  // Whether it matches every URL (".*", "^.*", ...): no NFA run needed.
  bool MatchesEverything() const {
    return matches_everything_;
  }
  // The longest run of literal characters every match contains, ASCII
  // lower case (the prefilter); may be empty.
  const std::string& RequiredLiteral() const {
    return literal_;
  }

  // A compiled instruction (public for the compiler's helpers).
  struct Inst {
    enum Op : uint8_t { kChar, kSet, kAny, kSplit, kJmp, kMatch };
    Op op = kMatch;
    uint8_t c1 = 0;  // kChar: the byte, and its other case (or itself)
    uint8_t c2 = 0;
    uint32_t x = 0;  // kSet: the set's index; kSplit / kJmp: targets
    uint32_t y = 0;
  };

 private:
  std::vector<Inst> prog_;
  std::vector<std::vector<uint64_t>> sets_;  // 4 x 64 bits each
  bool anchored_start_ = false;
  bool anchored_end_ = false;
  bool matches_everything_ = false;
  std::string literal_;
};

// --- Rule lists --------------------------------------------------------------

// A request (or a document, for its stylesheet) to evaluate.
struct ContentRequest {
  std::string url;      // the request's URL
  std::string top_url;  // the top-level document's URL (the request's own
                        // for a main-frame document)
  uint32_t resource_types = kContentOther;  // ContentResourceType bits
};

// What the rules say about a request.
struct ContentVerdict {
  bool block = false;
  bool block_cookies = false;
  bool make_https = false;
  // css-display-none selectors (Evaluate with `want_selectors` only), in
  // rule order.
  std::vector<std::string> selectors;
};

class ContentRuleList {
 public:
  struct Error {
    int64_t index = -1;  // the rule at fault, or -1
    std::string message;
  };

  // Parses a Safari content-blocker rule list. Null with `error` when it is
  // not one laufey accepts: not JSON, not an array, more than
  // kMaxContentRules rules, or a rule that is malformed or uses what laufey
  // does not support (an unknown trigger field or action, a url-filter
  // outside the subset, ...): `error->index` is that rule's. `keep_matchers`
  // false keeps only what Actions() / size() need (an engine compiling the
  // JSON natively).
  static std::shared_ptr<const ContentRuleList> Parse(
      const std::string& json, Error* error, bool keep_matchers = true);

  size_t size() const {
    return count_;
  }
  // The LAUFEY_CONTENT_RULE_* actions the list uses.
  uint32_t Actions() const {
    return actions_;
  }

  // Adds to `verdict` what this list's rules say about `request`, Safari's
  // way: the matching rules in order, "ignore-previous-rules" dropping the
  // actions of the ones before it. `want_selectors`: `request` is a
  // document (main frame or subframe) and its css-display-none selectors
  // are wanted too (their rules ignore "resource-type"); else those rules
  // are skipped. A list parsed without `keep_matchers` adds nothing.
  void Evaluate(const ContentRequest& request, bool want_selectors,
                ContentVerdict* verdict) const;

  // One compiled rule.
  struct Rule {
    enum class Scope : uint8_t {
      kAny,
      kIfDomain,
      kUnlessDomain,
      kIfTopUrl,
      kUnlessTopUrl
    };
    ContentUrlFilter url_filter;
    uint32_t resource_types = kContentAllTypes;
    bool first_party = true;  // "load-type"
    bool third_party = true;
    Scope scope = Scope::kAny;
    // if-domain / unless-domain: lower case, a leading '*' kept (the domain
    // and its subdomains).
    std::vector<std::string> domains;
    std::vector<ContentUrlFilter> top_urls;  // if-top-url / unless-top-url
    uint32_t action = 0;                     // one LAUFEY_CONTENT_RULE_* bit
    std::string selector;                    // css-display-none
  };

 private:
  ContentRuleList() = default;

  std::vector<Rule> rules_;
  // Prefilter: rules by a 4-byte gram of their required literal; the rest
  // are checked against every URL.
  std::unordered_map<uint32_t, std::vector<uint32_t>> by_gram_;
  std::vector<uint32_t> unindexed_;
  size_t count_ = 0;
  uint32_t actions_ = 0;
};

// Evaluates `lists` (each on its own: "ignore-previous-rules" never reaches
// into another list) and merges their verdicts: any list's block /
// block-cookies / make-https wins; the selectors of all of them.
ContentVerdict EvaluateContentRules(
    const std::vector<std::shared_ptr<const ContentRuleList>>& lists,
    const ContentRequest& request, bool want_selectors);

// --- Helpers the engines share
// -------------------------------------------------

// The host of an absolute URL, ASCII lower case, without brackets for an
// IPv6 literal; "" when there is none.
std::string ContentUrlHost(const std::string& url);
// Whether `url` is a third party of `top_url`: their registrable domains
// differ. Without the Public Suffix List the registrable domain is
// approximated: the last two labels, or three when the last is a two-letter
// country code and the one before it is at most three letters ("co.uk",
// "com.au"); an IP address is itself.
bool IsThirdPartyContentRequest(const std::string& url,
                                const std::string& top_url);
// make-https: `url` with http: / ws: made https: / wss: (an explicit port
// 80 dropped), or "" when it has another scheme.
std::string ContentMakeHttpsUrl(const std::string& url);
// --- Allowed sites (webview_content_rules_allow_sites) ----------------------

// webview_content_rules_allow_sites' hosts: each an ASCII domain ("a-z 0-9 .
// -", upper case made lower; a leading '*' or '.' dropped: a site always
// takes its subdomains), no duplicates after that, at most
// kMaxContentAllowedSites. `hosts` NULL with `count` 0: none.
// LAUFEY_WEBVIEW_OK or INVALID (`error`).
int32_t ParseContentAllowedSites(const char* const* hosts, size_t count,
                                 std::vector<std::string>* out,
                                 std::string* error);
// Whether `top_url`'s host is one of `sites` or a subdomain of one.
bool ContentSiteAllowed(const std::vector<std::string>& sites,
                        const std::string& top_url);
// For the engines that compile the JSON natively: `json` (a rule list laufey
// accepted) with one more rule at its end, an "ignore-previous-rules" on
// every page of `sites` (if-domain "*<site>"), so none of the list's rules
// act there. `json` itself for no sites.
std::string ContentRulesWithAllowedSites(const std::string& json,
                                         const std::vector<std::string>& sites);
// A short stable name for a set of sites (a native list variant's suffix);
// "" for none.
std::string ContentAllowedSitesKey(const std::vector<std::string>& sites);

// A script that adds a style sheet hiding `selectors` (each its own rule, so
// one invalid selector drops alone) to the document it runs in, now or once
// it has a root element; "" for no selectors.
std::string ContentStyleScript(const std::vector<std::string>& selectors);

// --- Installed lists and their assignments ---------------------------------

class ContentRules {
 public:
  static ContentRules& Instance();

  // Installs `list` as `identifier` (replacing one there). False when
  // `identifier` is new and kMaxContentRuleLists are installed.
  bool Put(const std::string& identifier,
           std::shared_ptr<const ContentRuleList> list);
  // Removes it and takes it off every view and partition. False when none.
  bool Remove(const std::string& identifier);
  bool Has(const std::string& identifier);
  std::shared_ptr<const ContentRuleList> Get(const std::string& identifier);

  // A view was created in `partition` (its opener `opener_id`, 0 for none:
  // a popup starts with its opener's own lists, if it has some). Views not
  // open any more (WebViewSinks) are forgotten here.
  void NoteView(uint32_t view_id, const std::string& partition,
                uint32_t opener_id = 0);
  // webview_content_rules_set: LAUFEY_WEBVIEW_OK, CLOSED (no such view
  // noted, or not open) or INVALID (`identifiers` not all installed).
  // `follow_partition`: drop the view's own lists.
  int32_t SetView(uint32_t view_id, bool follow_partition,
                  const std::vector<std::string>& identifiers,
                  std::string* error);
  // webview_content_rules_set_partition: OK or INVALID.
  int32_t SetPartition(const std::string& partition,
                       const std::vector<std::string>& identifiers,
                       std::string* error);

  // The identifiers view `view_id` applies, in order (its own, else its
  // partition's); empty for an unknown view.
  std::vector<std::string> IdentifiersFor(uint32_t view_id);
  // Their lists.
  std::vector<std::shared_ptr<const ContentRuleList>> ListsFor(
      uint32_t view_id);
  // Whether view `view_id` applies any list (cheap; any thread).
  bool AnyFor(uint32_t view_id);

  // webview_content_rules_allow_sites (`sites` from
  // ParseContentAllowedSites): OK or CLOSED.
  int32_t SetAllowedSites(uint32_t view_id, std::vector<std::string> sites,
                          std::string* error);
  std::vector<std::string> AllowedSitesFor(uint32_t view_id);
  // laufey's matcher for view `view_id`: nothing when `request.top_url` is
  // an allowed site of the view, else EvaluateContentRules over its lists.
  ContentVerdict EvaluateForView(uint32_t view_id,
                                 const ContentRequest& request,
                                 bool want_selectors);

  // The blocked-request count (engines that enforce "block" themselves):
  // one more blocked request, a new top-level navigation (back to 0), and
  // the count (-1 for an unknown view).
  void NoteBlocked(uint32_t view_id);
  void ResetBlocked(uint32_t view_id);
  int64_t BlockedCount(uint32_t view_id);

  // Test-only.
  void ResetForTest();

 private:
  struct View {
    std::string partition;
    bool own = false;  // `identifiers` are the view's own
    std::vector<std::string> identifiers;
    std::vector<std::string> allowed_sites;
    int64_t blocked = 0;
  };
  std::vector<std::string> IdentifiersLocked(uint32_t view_id);
  bool AllInstalledLocked(const std::vector<std::string>& identifiers,
                          std::string* error);

  std::mutex mu_;
  std::map<std::string, std::shared_ptr<const ContentRuleList>> lists_;
  std::map<std::string, std::vector<std::string>> partitions_;
  std::map<uint32_t, View> views_;
};

// --- The entry points' arguments -------------------------------------------

// webview_content_rules_add: `identifier` valid, `json` non-NULL and at
// most kMaxContentRulesJsonBytes. LAUFEY_WEBVIEW_OK or INVALID (`error`).
int32_t ParseContentRulesAddArgs(const char* identifier, const char* json,
                                 std::string* identifier_out,
                                 std::string* json_out, std::string* error);
// webview_content_rules_set / _set_partition's list: `identifiers` NULL
// with `count` 0 sets `*follow_partition` (when `follow_partition` is
// non-NULL; INVALID otherwise), else each a valid identifier, no
// duplicates, at most kMaxContentRuleListsApplied (whether each is
// installed is ContentRules' check).
int32_t ParseContentRulesIdentifiers(const char* const* identifiers,
                                     size_t count, bool* follow_partition,
                                     std::vector<std::string>* out,
                                     std::string* error);

// --- webview_content_rules_add / _remove's answer ---------------------------

// Calls `done` exactly once, whichever of Answer's callers comes first (the
// later ones do nothing), on that caller's thread. Any thread.
class ContentRulesAnswer {
 public:
  static std::shared_ptr<ContentRulesAnswer> Create(
      laufey_webview_content_rules_fn done, void* user_data);
  ContentRulesAnswer(laufey_webview_content_rules_fn done, void* user_data)
      : done_(done), user_data_(user_data) {}

  void Answer(int32_t status, int64_t rule_index, uint32_t unenforced,
              const std::string& error);
  void Ok(uint32_t unenforced = 0) {
    Answer(LAUFEY_WEBVIEW_OK, -1, unenforced, "");
  }
  void Fail(int32_t status, const std::string& error) {
    Answer(status, -1, 0, error);
  }
  bool answered() const {
    return answered_.load();
  }

 private:
  laufey_webview_content_rules_fn done_;
  void* user_data_;
  std::atomic<bool> answered_{false};
};

// Installs `list` as `identifier` (ContentRules::Put), runs `apply` (the
// engine applies the lists where they are assigned; may be empty) and
// answers: OK with the actions of `list` outside `engine_actions`, or LIMIT
// (nothing installed, `apply` not run). True when installed.
bool FinishContentRulesAdd(const std::string& identifier,
                           std::shared_ptr<const ContentRuleList> list,
                           uint32_t engine_actions,
                           const std::shared_ptr<ContentRulesAnswer>& answer,
                           const std::function<void()>& apply = {});

// Parses `json` on a thread of its own. A list laufey refuses is answered
// there (INVALID with the rule's index); one it accepts goes to `install`
// (on that thread), which installs it (natively too, where the engine
// compiles the JSON itself) and answers. `keep_matchers`: the engine
// evaluates with laufey's matcher (ContentRuleList::Parse).
using ContentRulesInstall =
    std::function<void(std::shared_ptr<const ContentRuleList> list,
                       std::shared_ptr<ContentRulesAnswer> answer)>;
void CompileContentRuleListAsync(std::string json, bool keep_matchers,
                                 std::shared_ptr<ContentRulesAnswer> answer,
                                 ContentRulesInstall install);

}  // namespace laufey_common

#endif  // LAUFEY_CONTENT_RULES_H_
