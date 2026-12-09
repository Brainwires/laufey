// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// laufey_content_rules.h (API 66): Safari content-blocker rule lists parsed,
// validated (the rule at fault) and evaluated by laufey's own matcher, the
// url-filter regular expression subset, the URL helpers the engines share,
// the registry of installed lists and their assignments, and the
// exactly-once answer. No OS.

#include "laufey_content_rules.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "laufey_webview.h"

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

using namespace laufey_common;

// Rule lists as file-scope constants: MSVC can't take a raw string holding
// \" inside EXPECT's arguments (C2017).
static const char kBasicList[] = R"([
  {"trigger": {"url-filter": "ads\\.example\\.com"}, "action": {"type": "block"}},
  {"trigger": {"url-filter": ".*", "resource-type": ["image"]},
   "action": {"type": "block-cookies"}},
  {"trigger": {"url-filter": "^http://"}, "action": {"type": "make-https"}},
  {"trigger": {"url-filter": ".*"},
   "action": {"type": "css-display-none", "selector": ".banner, #ad"}}
])";

static const char kOrderList[] = R"([
  {"trigger": {"url-filter": "tracker"}, "action": {"type": "block"}},
  {"trigger": {"url-filter": "tracker", "if-domain": ["*friend.example"]},
   "action": {"type": "ignore-previous-rules"}},
  {"trigger": {"url-filter": "tracker/always"}, "action": {"type": "block"}}
])";

static const char kTriggerList[] = R"([
  {"trigger": {"url-filter": "Img", "url-filter-is-case-sensitive": true,
               "resource-type": ["image", "style-sheet"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": "third", "load-type": ["third-party"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": "first", "load-type": ["first-party"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": "onlyon", "if-domain": ["news.example"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": "noton", "unless-domain": ["*shop.example"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": "toponly", "if-top-url": ["^https://top\\.example/a"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": "nottop", "unless-top-url": ["top\\.example"]},
   "action": {"type": "block"}},
  {"trigger": {"url-filter": "fetchy", "resource-type": ["raw"]},
   "action": {"type": "block"}}
])";

static const char kCssList[] = R"([
  {"trigger": {"url-filter": ".*", "resource-type": ["image"]},
   "action": {"type": "css-display-none", "selector": ".everywhere"}},
  {"trigger": {"url-filter": ".*", "if-domain": ["site.example"]},
   "action": {"type": "css-display-none", "selector": ".site-only"}},
  {"trigger": {"url-filter": "keep"}, "action": {"type": "ignore-previous-rules"}}
])";

static const char kSecondList[] = R"([
  {"trigger": {"url-filter": "tracker"}, "action": {"type": "block-cookies"}}
])";

// Each refused at the rule with the index in the pair.
struct BadList {
  const char* json;
  int64_t index;
};
static const BadList kBadLists[] = {
    {"not json", -1},
    {R"({"trigger": {}})", -1},
    {R"([{"trigger": {"url-filter": "a"}, "action": {"type": "block"}}, 5])",
     1},
    {R"([{"trigger": {"url-filter": "a"}}])", 0},
    {R"([{"action": {"type": "block"}}])", 0},
    {R"([{"trigger": {"url-filter": "a"}, "action": {"type": "block"},
          "extra": 1}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "bogus": 1}, "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "load-context": ["top-frame"]},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "if-frame-url": ["x"]},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "if-domain": ["a.com"],
                      "unless-top-url": ["b"]}, "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "if-domain": []}, "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "if-domain": ["Upper.COM"]},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "if-domain": ["**a.com"]},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "resource-type": ["video"]},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "load-type": ["second-party"]},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "url-filter-is-case-sensitive": 1},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": 5}, "action": {"type": "block"}}])", 0},
    {R"([{"trigger": {"url-filter": ""}, "action": {"type": "block"}}])", 0},
    {R"([{"trigger": {"url-filter": "a|b"}, "action": {"type": "block"}}])", 0},
    {R"([{"trigger": {"url-filter": "a", "if-top-url": ["(x"]},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a"}, "action": {"type": "notify"}}])", 0},
    {R"([{"trigger": {"url-filter": "a"}, "action": {"type": "hide"}}])", 0},
    {R"([{"trigger": {"url-filter": "a"}, "action": {}}])", 0},
    {R"([{"trigger": {"url-filter": "a"}, "action": {"type": "css-display-none"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a"},
          "action": {"type": "css-display-none", "selector": "a{color:red}"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a"},
          "action": {"type": "css-display-none", "selector": "a /* x */"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a"},
          "action": {"type": "block", "selector": ".x"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a", "url-filter": "b"},
          "action": {"type": "block"}}])",
     0},
    {R"([{"trigger": {"url-filter": "a"}, "action": {"type": "block"}},
         {"trigger": {"url-filter": "a"}, "action": {"type": "block"}},
         {"trigger": {"url-filter": "(a"}, "action": {"type": "block"}}])",
     2},
};

static void TestAbiNumbers() {
  // The header's numbers are the ABI: never renumber them.
  EXPECT(LAUFEY_CONTENT_RULE_BLOCK == 1u);
  EXPECT(LAUFEY_CONTENT_RULE_BLOCK_COOKIES == 2u);
  EXPECT(LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE == 4u);
  EXPECT(LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES == 8u);
  EXPECT(LAUFEY_CONTENT_RULE_MAKE_HTTPS == 16u);
  EXPECT(LAUFEY_CONTENT_RULE_ALL == 0x1fu);
  EXPECT(LAUFEY_CONTENT_RULES_MAX_RULES == 150000);
  // Bit 30: 24..27 are the engine, 28 popup windows, 29 clear data.
  EXPECT(LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING == (1u << 30));
  EXPECT((LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING & LAUFEY_WEBVIEW_ENGINE_MASK) ==
         0);
  EXPECT((LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING &
          (LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS | LAUFEY_WEBVIEW_CAP_CLEAR_DATA)) ==
         0);
}

static void TestArgs() {
  std::string id;
  std::string json;
  std::string e;
  EXPECT(ParseContentRulesAddArgs("ads", "[]", &id, &json, &e) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT(id == "ads" && json == "[]");
  EXPECT(ParseContentRulesAddArgs("list:v2.1_x-y", "[]", &id, &json, &e) ==
         LAUFEY_WEBVIEW_OK);
  for (const char* bad : {"", "-ads", ".x", "a b", "a/b", "é"}) {
    EXPECT(ParseContentRulesAddArgs(bad, "[]", &id, &json, &e) ==
           LAUFEY_WEBVIEW_INVALID);
  }
  EXPECT(ParseContentRulesAddArgs(std::string(65, 'a').c_str(), "[]", &id,
                                  &json, &e) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseContentRulesAddArgs(nullptr, "[]", &id, &json, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseContentRulesAddArgs("ads", nullptr, &id, &json, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  {
    std::string big(kMaxContentRulesJsonBytes + 1, ' ');
    EXPECT(ParseContentRulesAddArgs("ads", big.c_str(), &id, &json, &e) ==
           LAUFEY_WEBVIEW_INVALID);
    big.resize(kMaxContentRulesJsonBytes);
    EXPECT(ParseContentRulesAddArgs("ads", big.c_str(), &id, &json, &e) ==
           LAUFEY_WEBVIEW_OK);
    EXPECT(json.size() == kMaxContentRulesJsonBytes);
  }

  std::vector<std::string> out;
  bool follow = false;
  // NULL with 0: follow the partition (webview_content_rules_set only).
  EXPECT(ParseContentRulesIdentifiers(nullptr, 0, &follow, &out, &e) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT(follow && out.empty());
  EXPECT(ParseContentRulesIdentifiers(nullptr, 0, nullptr, &out, &e) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT(out.empty());
  EXPECT(ParseContentRulesIdentifiers(nullptr, 1, &follow, &out, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  const char* two[] = {"a", "b"};
  EXPECT(ParseContentRulesIdentifiers(two, 2, &follow, &out, &e) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT(!follow && out.size() == 2 && out[0] == "a" && out[1] == "b");
  EXPECT(ParseContentRulesIdentifiers(two, 0, &follow, &out, &e) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT(!follow && out.empty());
  const char* dup[] = {"a", "a"};
  EXPECT(ParseContentRulesIdentifiers(dup, 2, &follow, &out, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  const char* bad[] = {"a", nullptr};
  EXPECT(ParseContentRulesIdentifiers(bad, 2, &follow, &out, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  const char* bad2[] = {"a b"};
  EXPECT(ParseContentRulesIdentifiers(bad2, 1, &follow, &out, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  std::vector<std::string> names;
  for (size_t i = 0; i <= kMaxContentRuleListsApplied; ++i)
    names.push_back("l" + std::to_string(i));
  std::vector<const char*> ptrs;
  for (const std::string& n : names)
    ptrs.push_back(n.c_str());
  EXPECT(ParseContentRulesIdentifiers(ptrs.data(), ptrs.size(), &follow, &out,
                                      &e) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseContentRulesIdentifiers(ptrs.data(), ptrs.size() - 1, &follow,
                                      &out, &e) == LAUFEY_WEBVIEW_OK);
}

static bool FilterMatches(const char* pattern, const char* url,
                          bool case_sensitive = false) {
  ContentUrlFilter f;
  std::string e;
  if (!f.Compile(pattern, case_sensitive, &e)) {
    std::fprintf(stderr, "pattern %s: %s\n", pattern, e.c_str());
    std::exit(1);
  }
  return f.Matches(url);
}

static bool Compiles(const char* pattern) {
  ContentUrlFilter f;
  std::string e;
  bool ok = f.Compile(pattern, false, &e);
  EXPECT(ok == e.empty());
  return ok;
}

static void TestUrlFilterSubset() {
  // Safari's subset compiles.
  for (const char* ok :
       {".*",     "^https?://", "ads\\.", "[a-z]+\\.js$", "[^/]*/x",
        "(ab)+c", "(?:ab)?c",   "a.b",    "a*",           "\\$",
        "[-a]",   "[a-]",       "[\\]]",  "\\(\\)",       "^",
        "$",      "a$",         "^$",     "x{",           "((a)b)*"}) {
    // "x{" is refused below: skip it here.
    if (std::string(ok) == "x{")
      continue;
    EXPECT(Compiles(ok));
  }
  // Outside the subset.
  for (const char* bad :
       {"",    "a|b", "a{2}",  "x{",    "a^",   "^^a",  "a$b",
        "*a",  "+",   "a**",   "a*?",   "a+?",  "a??",  "(a",
        "a)",  "[a",  "[]",    "[z-a]", "\\d",  "\\w+", "\\s",
        "\\b", "a\\", "(?=a)", "(?!a)", "[[a]", "é",    "a\tb"}) {
    if (Compiles(bad)) {
      std::fprintf(stderr, "compiled: %s\n", bad);
      std::exit(1);
    }
  }
  // Too long.
  EXPECT(!Compiles(std::string(kMaxContentUrlFilterLength + 1, 'a').c_str()));
  EXPECT(Compiles(std::string(kMaxContentUrlFilterLength, 'a').c_str()));
  // Groups nest at most 32 deep.
  EXPECT(Compiles((std::string(32, '(') + "a" + std::string(32, ')')).c_str()));
  EXPECT(
      !Compiles((std::string(33, '(') + "a" + std::string(33, ')')).c_str()));
}

static void TestUrlFilterMatching() {
  // Unanchored: anywhere in the URL.
  EXPECT(FilterMatches("ads", "https://x.example/ads/1.js"));
  EXPECT(!FilterMatches("ads", "https://x.example/ad/1.js"));
  // Case: insensitive by default, sensitive when asked.
  EXPECT(FilterMatches("ADS", "https://x.example/ads"));
  EXPECT(FilterMatches("[A-C]x", "https://e/bx"));
  EXPECT(!FilterMatches("ADS", "https://x.example/ads", true));
  EXPECT(FilterMatches("ads", "https://x.example/ads", true));
  EXPECT(!FilterMatches("[A-C]x", "https://e/bx", true));
  // Anchors.
  EXPECT(FilterMatches("^https://", "https://e/"));
  EXPECT(!FilterMatches("^https://", "http://e/https://"));
  EXPECT(FilterMatches("\\.js$", "https://e/a.js"));
  EXPECT(!FilterMatches("\\.js$", "https://e/a.js?x"));
  EXPECT(FilterMatches("^https://e/$", "https://e/"));
  EXPECT(!FilterMatches("^https://e/$", "https://e/x"));
  EXPECT(FilterMatches("\\$", "https://e/$1"));
  // '.', sets, negated sets.
  EXPECT(FilterMatches("a.c", "xxabcxx"));
  EXPECT(!FilterMatches("a.c", "xxacxx"));
  EXPECT(FilterMatches("/[0-9]+x", "https://e/123x"));
  EXPECT(!FilterMatches("/[0-9]+x", "https://e/x"));
  EXPECT(FilterMatches("^[^:]+://cdn", "https://cdn.e/"));
  EXPECT(!FilterMatches("^[^:]+://cdn", "https://e/://cdn"));
  EXPECT(FilterMatches("[-.]x", "a.x"));
  EXPECT(FilterMatches("[\\]]", "a]"));
  // Quantifiers on characters and groups.
  EXPECT(FilterMatches("^ab*c$", "ac"));
  EXPECT(FilterMatches("^ab*c$", "abbbc"));
  EXPECT(!FilterMatches("^ab+c$", "ac"));
  EXPECT(FilterMatches("^ab?c$", "abc"));
  EXPECT(!FilterMatches("^ab?c$", "abbc"));
  EXPECT(FilterMatches("^(ab)+c$", "ababc"));
  EXPECT(!FilterMatches("^(ab)+c$", "abac"));
  EXPECT(FilterMatches("^(?:ab)?c$", "c"));
  EXPECT(FilterMatches("^((a)b)*$", "abab"));
  // No exponential blow-up (no backtracking): this is linear.
  EXPECT(!FilterMatches("^(a*)*b$", std::string(20000, 'a').c_str()));
  // A long URL is matched on its first kMaxContentMatchedUrlBytes, and '$'
  // never matches past them.
  std::string long_url =
      "https://e/" + std::string(kMaxContentMatchedUrlBytes, 'x') + "needle.js";
  EXPECT(!FilterMatches("needle", long_url.c_str()));
  EXPECT(!FilterMatches("x$", long_url.c_str()));
  EXPECT(FilterMatches("^https://e/x", long_url.c_str()));

  ContentUrlFilter f;
  std::string e;
  EXPECT(f.Compile(".*", false, &e) && f.MatchesEverything());
  EXPECT(f.Compile("^.*", false, &e) && f.MatchesEverything());
  EXPECT(f.Compile(".+", false, &e) && !f.MatchesEverything());
  // The required literal: the longest run every match contains.
  EXPECT(f.Compile("^https?://ADS\\.example\\.com/", false, &e));
  EXPECT(f.RequiredLiteral() == "://ads.example.com/");
  EXPECT(f.Compile("ab+cd", false, &e) && f.RequiredLiteral() == "bcd");
  EXPECT(f.Compile("a(bc)d*e", false, &e) && f.RequiredLiteral() == "abc");
  EXPECT(f.Compile("[ab]x?", false, &e) && f.RequiredLiteral().empty());
}

static ContentRequest Req(const std::string& url, const std::string& top,
                          uint32_t types = kContentScript) {
  ContentRequest r;
  r.url = url;
  r.top_url = top;
  r.resource_types = types;
  return r;
}

static std::shared_ptr<const ContentRuleList> MustParse(const char* json) {
  ContentRuleList::Error e;
  auto list = ContentRuleList::Parse(json, &e);
  if (!list) {
    std::fprintf(stderr, "parse: %lld %s\n", static_cast<long long>(e.index),
                 e.message.c_str());
    std::exit(1);
  }
  return list;
}

static void TestParseLists() {
  auto list = MustParse(kBasicList);
  EXPECT(list->size() == 4);
  EXPECT(list->Actions() ==
         (LAUFEY_CONTENT_RULE_BLOCK | LAUFEY_CONTENT_RULE_BLOCK_COOKIES |
          LAUFEY_CONTENT_RULE_MAKE_HTTPS |
          LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE));
  EXPECT(MustParse("[]")->size() == 0);
  EXPECT(
      MustParse(kOrderList)->Actions() ==
      (LAUFEY_CONTENT_RULE_BLOCK | LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES));
  MustParse(kTriggerList);
  MustParse(kCssList);

  for (const BadList& bad : kBadLists) {
    ContentRuleList::Error e;
    auto refused = ContentRuleList::Parse(bad.json, &e);
    if (refused || e.index != bad.index || e.message.empty()) {
      std::fprintf(stderr, "list %s: index %lld (%s), wanted %lld\n", bad.json,
                   static_cast<long long>(e.index), e.message.c_str(),
                   static_cast<long long>(bad.index));
      std::exit(1);
    }
  }
  // The message names the rule.
  {
    ContentRuleList::Error e;
    EXPECT(!ContentRuleList::Parse(kBadLists[2].json, &e));
    EXPECT(e.message.find("rule 1") == 0);
  }
  // Too many rules: refused as a whole.
  {
    std::string many = "[";
    for (size_t i = 0; i <= kMaxContentRules; ++i)
      many += i ? ",{}" : "{}";
    many += "]";
    ContentRuleList::Error e;
    EXPECT(!ContentRuleList::Parse(many, &e));
    EXPECT(e.index == -1);
  }
  // Too large.
  {
    ContentRuleList::Error e;
    EXPECT(!ContentRuleList::Parse(
        std::string(kMaxContentRulesJsonBytes + 1, ' '), &e));
    EXPECT(e.index == -1);
  }
  // Without matchers: what the list uses, and it never matches.
  {
    ContentRuleList::Error e;
    auto bare = ContentRuleList::Parse(kBasicList, &e, false);
    EXPECT(bare && bare->size() == 4 && bare->Actions() == list->Actions());
    ContentVerdict v;
    bare->Evaluate(Req("https://ads.example.com/a.js", "https://p.example/"),
                   true, &v);
    EXPECT(!v.block && v.selectors.empty());
  }
}

static void TestEvaluateActions() {
  auto list = MustParse(kBasicList);
  ContentVerdict v;
  list->Evaluate(Req("https://ads.example.com/a.js", "https://p.example/"),
                 false, &v);
  EXPECT(v.block && !v.block_cookies && !v.make_https && v.selectors.empty());

  v = ContentVerdict();
  list->Evaluate(
      Req("https://cdn.example/a.png", "https://p.example/", kContentImage),
      false, &v);
  EXPECT(!v.block && v.block_cookies && !v.make_https);

  v = ContentVerdict();
  list->Evaluate(Req("http://p.example/x.js", "http://p.example/"), false, &v);
  EXPECT(v.make_https && !v.block);

  // A document: its selectors too (only when asked).
  v = ContentVerdict();
  list->Evaluate(
      Req("https://p.example/", "https://p.example/", kContentDocument), true,
      &v);
  EXPECT(v.selectors.size() == 1 && v.selectors[0] == ".banner, #ad");
  v = ContentVerdict();
  list->Evaluate(
      Req("https://p.example/", "https://p.example/", kContentDocument), false,
      &v);
  EXPECT(v.selectors.empty());
}

static bool Blocks(const std::shared_ptr<const ContentRuleList>& list,
                   const std::string& url, const std::string& top,
                   uint32_t types = kContentScript) {
  ContentVerdict v;
  list->Evaluate(Req(url, top, types), false, &v);
  return v.block;
}

static void TestEvaluateTriggers() {
  auto list = MustParse(kTriggerList);
  const std::string top = "https://www.top.example/a";
  // resource-type (case-sensitive url-filter "Img").
  EXPECT(Blocks(list, "https://c.example/Img.png", top, kContentImage));
  EXPECT(Blocks(list, "https://c.example/Img.css", top, kContentStyleSheet));
  EXPECT(!Blocks(list, "https://c.example/Img.js", top, kContentScript));
  EXPECT(!Blocks(list, "https://c.example/img.png", top, kContentImage));
  // "raw" covers what an engine reports as raw (fetch / XHR).
  EXPECT(Blocks(list, "https://c.example/fetchy", top,
                kContentRaw | kContentFetch));
  EXPECT(!Blocks(list, "https://c.example/fetchy", top, kContentImage));
  // load-type, by registrable domain.
  EXPECT(Blocks(list, "https://other.example2/third", top));
  EXPECT(!Blocks(list, "https://cdn.top.example/third", top));
  EXPECT(Blocks(list, "https://cdn.top.example/first", top));
  EXPECT(!Blocks(list, "https://other.example2/first", top));
  // if-domain (exact) / unless-domain ('*': subdomains too): the top
  // document's host.
  EXPECT(Blocks(list, "https://c.example/onlyon", "https://news.example/"));
  EXPECT(
      !Blocks(list, "https://c.example/onlyon", "https://www.news.example/"));
  EXPECT(Blocks(list, "https://c.example/noton", "https://news.example/"));
  EXPECT(!Blocks(list, "https://c.example/noton", "https://shop.example/"));
  EXPECT(!Blocks(list, "https://c.example/noton", "https://a.b.shop.example/"));
  EXPECT(Blocks(list, "https://c.example/noton", "https://myshop.example/"));
  // if-top-url / unless-top-url.
  EXPECT(Blocks(list, "https://c.example/toponly", "https://top.example/a/b"));
  EXPECT(!Blocks(list, "https://c.example/toponly", "https://top.example/b"));
  EXPECT(!Blocks(list, "https://c.example/nottop", "https://top.example/b"));
  EXPECT(Blocks(list, "https://c.example/nottop", "https://else.example/"));
}

static void TestOrdering() {
  auto list = MustParse(kOrderList);
  // block, then ignore-previous-rules on the friend's pages, then a block
  // after it that still applies.
  EXPECT(Blocks(list, "https://t.example/tracker/x", "https://news.example/"));
  EXPECT(!Blocks(list, "https://t.example/tracker/x",
                 "https://www.friend.example/"));
  EXPECT(Blocks(list, "https://t.example/tracker/always",
                "https://friend.example/"));
  // Another list is never ignored by this one's ignore-previous-rules.
  auto second = MustParse(kSecondList);
  ContentVerdict v = EvaluateContentRules(
      {list, second},
      Req("https://t.example/tracker/x", "https://friend.example/"), false);
  EXPECT(!v.block && v.block_cookies);
  v = EvaluateContentRules(
      {second, list},
      Req("https://t.example/tracker/x", "https://news.example/"), false);
  EXPECT(v.block && v.block_cookies);
  // A null list is skipped.
  v = EvaluateContentRules(
      {nullptr, list},
      Req("https://t.example/tracker/x", "https://news.example/"), false);
  EXPECT(v.block);
}

static void TestCss() {
  auto list = MustParse(kCssList);
  // css-display-none ignores resource-type; if-domain is the top's.
  ContentVerdict v;
  list->Evaluate(Req("https://site.example/page", "https://site.example/page",
                     kContentDocument),
                 true, &v);
  EXPECT(v.selectors.size() == 2 && v.selectors[0] == ".everywhere" &&
         v.selectors[1] == ".site-only");
  v = ContentVerdict();
  list->Evaluate(Req("https://other.example/page", "https://other.example/",
                     kContentDocument),
                 true, &v);
  EXPECT(v.selectors.size() == 1 && v.selectors[0] == ".everywhere");
  // ignore-previous-rules drops them on a matching document.
  v = ContentVerdict();
  list->Evaluate(Req("https://site.example/keep", "https://site.example/keep",
                     kContentDocument),
                 true, &v);
  EXPECT(v.selectors.empty());

  EXPECT(ContentStyleScript({}).empty());
  std::string script = ContentStyleScript({".a", "a[title=\"</style>\"]"});
  EXPECT(script.find(".a{display:none!important}") != std::string::npos);
  EXPECT(script.find("</") == std::string::npos);
  EXPECT(script.find("\\u003c/style\\u003e") != std::string::npos);
  EXPECT(script.find("MutationObserver") != std::string::npos);
  std::string ls = ContentStyleScript({"a\xe2\x80\xa8"});
  EXPECT(ls.find("\\u2028") != std::string::npos);
}

static void TestPrefilterKeepsOrder() {
  // Many indexed rules, and unindexed ones between them: the order (and so
  // ignore-previous-rules) is the list's whatever the prefilter picks.
  std::string json = "[";
  for (int i = 0; i < 2000; ++i) {
    if (i)
      json += ",";
    json += "{\"trigger\":{\"url-filter\":\"token" + std::to_string(i) +
            "x\"},\"action\":{\"type\":\"block\"}}";
  }
  json +=
      ",{\"trigger\":{\"url-filter\":\"t.?\"},\"action\":{\"type\":"
      "\"ignore-previous-rules\"}}";
  json +=
      ",{\"trigger\":{\"url-filter\":\"token1999x\"},\"action\":{\"type\":"
      "\"block-cookies\"}}]";
  auto list = MustParse(json.c_str());
  EXPECT(list->size() == 2002);
  ContentVerdict v;
  list->Evaluate(Req("https://e/token1234x", "https://e/"), false, &v);
  EXPECT(!v.block && !v.block_cookies);  // ignored by the rule after it
  v = ContentVerdict();
  list->Evaluate(Req("https://e/token1999x", "https://e/"), false, &v);
  EXPECT(!v.block && v.block_cookies);
  // A URL no indexed rule's literal is in: only the unindexed rules run.
  v = ContentVerdict();
  list->Evaluate(Req("https://e/nothing", "https://e/"), false, &v);
  EXPECT(!v.block && !v.block_cookies);
}

static void TestUrlHelpers() {
  EXPECT(ContentUrlHost("https://User:pw@WWW.Example.COM:8443/a?b#c") ==
         "www.example.com");
  EXPECT(ContentUrlHost("http://[::1]:80/x") == "::1");
  EXPECT(ContentUrlHost("https://e.example") == "e.example");
  EXPECT(ContentUrlHost("about:blank").empty());
  EXPECT(ContentUrlHost("data:text/html,x").empty());

  EXPECT(!IsThirdPartyContentRequest("https://cdn.example.com/x",
                                     "https://www.example.com/"));
  EXPECT(IsThirdPartyContentRequest("https://example.net/x",
                                    "https://example.com/"));
  EXPECT(!IsThirdPartyContentRequest("https://a.bbc.co.uk/x",
                                     "https://www.bbc.co.uk/"));
  EXPECT(IsThirdPartyContentRequest("https://evil.co.uk/x",
                                    "https://www.bbc.co.uk/"));
  EXPECT(!IsThirdPartyContentRequest("http://127.0.0.1:1/x",
                                     "http://127.0.0.1:2/"));
  EXPECT(IsThirdPartyContentRequest("http://127.0.0.2/x", "http://127.0.0.1/"));
  EXPECT(!IsThirdPartyContentRequest("https://Example.com./x",
                                     "https://example.com/"));

  EXPECT(ContentMakeHttpsUrl("http://e.example/a?b") ==
         "https://e.example/a?b");
  EXPECT(ContentMakeHttpsUrl("HTTP://e.example:80/a") == "https://e.example/a");
  EXPECT(ContentMakeHttpsUrl("http://e.example:8080/a") ==
         "https://e.example:8080/a");
  EXPECT(ContentMakeHttpsUrl("http://u@e.example:80") == "https://u@e.example");
  EXPECT(ContentMakeHttpsUrl("ws://e.example/s") == "wss://e.example/s");
  EXPECT(ContentMakeHttpsUrl("http://[::1]:80/x") == "https://[::1]/x");
  EXPECT(ContentMakeHttpsUrl("https://e.example/").empty());
  EXPECT(ContentMakeHttpsUrl("data:text/plain,x").empty());

  EXPECT(ContentResourceTypeBit("style-sheet") == kContentStyleSheet);
  EXPECT(ContentResourceTypeBit("websocket") == kContentWebSocket);
  EXPECT(ContentResourceTypeBit("Image") == 0);
}

static void Noop(void*, uint32_t, int32_t, const char*) {}

static void TestRegistry() {
  WebViewSinks::Instance().ResetForTest();
  ContentRules& r = ContentRules::Instance();
  r.ResetForTest();
  auto list = MustParse(kBasicList);
  auto second = MustParse(kSecondList);
  EXPECT(r.Put("a", list) && r.Put("b", second));
  EXPECT(r.Has("a") && r.Get("b") == second && !r.Has("c"));

  uint32_t v1 = WebViewSinks::Instance().Add(1, Noop, nullptr);
  uint32_t v2 = WebViewSinks::Instance().Add(1, Noop, nullptr);
  r.NoteView(v1, "p1");
  r.NoteView(v2, "p1");
  EXPECT(r.IdentifiersFor(v1).empty() && !r.AnyFor(v1));

  std::string e;
  // The partition's lists, for every view following it.
  EXPECT(r.SetPartition("p1", {"a"}, &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(r.IdentifiersFor(v1) == std::vector<std::string>{"a"});
  EXPECT(r.AnyFor(v2));
  EXPECT(r.SetPartition("p1", {"zzz"}, &e) == LAUFEY_WEBVIEW_INVALID);
  // A view's own lists win; follow_partition returns to the partition's.
  std::vector<std::string> ba = {"b", "a"};
  EXPECT(r.SetView(v1, false, ba, &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(r.IdentifiersFor(v1) == ba);
  auto lists = r.ListsFor(v1);
  EXPECT(lists.size() == 2 && lists[0] == second && lists[1] == list);
  EXPECT(r.SetView(v2, false, {}, &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(r.IdentifiersFor(v2).empty());
  EXPECT(r.SetView(v2, true, {}, &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(r.IdentifiersFor(v2) == std::vector<std::string>{"a"});
  EXPECT(r.SetView(v1, false, {"nope"}, &e) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(r.IdentifiersFor(v1) == ba);  // unchanged
  // Unknown or closed views.
  EXPECT(r.SetView(999, false, {"a"}, &e) == LAUFEY_WEBVIEW_CLOSED);
  // A popup starts with its opener's own lists.
  uint32_t popup = WebViewSinks::Instance().Add(2, Noop, nullptr);
  r.NoteView(popup, "p1", v1);
  EXPECT(r.IdentifiersFor(popup) == ba);
  uint32_t popup2 = WebViewSinks::Instance().Add(2, Noop, nullptr);
  r.NoteView(popup2, "p1", v2);  // v2 follows its partition
  EXPECT(r.IdentifiersFor(popup2) == std::vector<std::string>{"a"});
  // Removing a list takes it off views and partitions.
  EXPECT(r.Remove("a"));
  EXPECT(!r.Remove("a"));
  EXPECT(r.IdentifiersFor(v1) == std::vector<std::string>{"b"});
  EXPECT(r.IdentifiersFor(v2).empty());
  // A closed view is forgotten at the next NoteView.
  WebViewSinks::Instance().Close(v1);
  uint32_t v3 = WebViewSinks::Instance().Add(1, Noop, nullptr);
  r.NoteView(v3, "p2");
  EXPECT(r.IdentifiersFor(v1).empty());
  EXPECT(r.SetView(v1, false, {"b"}, &e) == LAUFEY_WEBVIEW_CLOSED);

  // At most kMaxContentRuleLists installed; replacing one is no new one.
  r.ResetForTest();
  for (size_t i = 0; i < kMaxContentRuleLists; ++i)
    EXPECT(r.Put("l" + std::to_string(i), list));
  EXPECT(!r.Put("one-more", list));
  EXPECT(r.Put("l0", second));
  r.ResetForTest();
  WebViewSinks::Instance().ResetForTest();
}

static const char kSpacedEmptyList[] = " [ \n ] ";

static void TestAllowedSites() {
  std::vector<std::string> sites;
  std::string e;
  const char* hosts[] = {"Example.COM", "*.news.example", ".x.example",
                         "example.com", "y.example."};
  EXPECT(ParseContentAllowedSites(hosts, 5, &sites, &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(sites.size() == 4 && sites[0] == "example.com" &&
         sites[1] == "news.example" && sites[2] == "x.example" &&
         sites[3] == "y.example");
  EXPECT(ParseContentAllowedSites(nullptr, 0, &sites, &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(sites.empty());
  EXPECT(ParseContentAllowedSites(nullptr, 2, &sites, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  for (const char* bad :
       {"", "*", "a b", "a/b", "\xc3\xa9.example", "**a.com", "a:80"}) {
    const char* one[] = {bad};
    EXPECT(ParseContentAllowedSites(one, 1, &sites, &e) ==
           LAUFEY_WEBVIEW_INVALID);
  }
  const char* none[] = {nullptr};
  EXPECT(ParseContentAllowedSites(none, 1, &sites, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  std::vector<std::string> many;
  for (size_t i = 0; i <= kMaxContentAllowedSites; ++i)
    many.push_back("s" + std::to_string(i) + ".example");
  std::vector<const char*> ptrs;
  for (const std::string& m : many)
    ptrs.push_back(m.c_str());
  EXPECT(ParseContentAllowedSites(ptrs.data(), ptrs.size(), &sites, &e) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseContentAllowedSites(ptrs.data(), ptrs.size() - 1, &sites, &e) ==
         LAUFEY_WEBVIEW_OK);

  // A site takes its subdomains, never a look-alike.
  std::vector<std::string> allowed = {"example.com"};
  EXPECT(ContentSiteAllowed(allowed, "https://example.com/a"));
  EXPECT(ContentSiteAllowed(allowed, "https://WWW.Example.com./a"));
  EXPECT(!ContentSiteAllowed(allowed, "https://myexample.com/"));
  EXPECT(!ContentSiteAllowed(allowed, "https://example.com.evil.net/"));
  EXPECT(!ContentSiteAllowed(allowed, "about:blank"));
  EXPECT(!ContentSiteAllowed({}, "https://example.com/"));

  // The native variant: the list plus a trailing ignore-previous-rules, and
  // laufey's matcher agrees with it.
  std::string with = ContentRulesWithAllowedSites(kOrderList, allowed);
  auto variant = MustParse(with.c_str());
  EXPECT(variant->size() == 4);
  EXPECT(Blocks(variant, "https://t.example/tracker/always",
                "https://news.example/"));
  EXPECT(!Blocks(variant, "https://t.example/tracker/always",
                 "https://www.example.com/"));
  EXPECT(ContentRulesWithAllowedSites(kOrderList, {}) == kOrderList);
  auto from_empty = MustParse(
      ContentRulesWithAllowedSites(kSpacedEmptyList, allowed).c_str());
  EXPECT(from_empty->size() == 1);

  EXPECT(ContentAllowedSitesKey({}).empty());
  std::vector<std::string> ab = {"a.example", "b.example"};
  std::vector<std::string> ba = {"b.example", "a.example"};
  EXPECT(ContentAllowedSitesKey(ab) == ContentAllowedSitesKey(ba));
  EXPECT(ContentAllowedSitesKey(ab).size() == 16);
  EXPECT(ContentAllowedSitesKey(ab) != ContentAllowedSitesKey({"a.example"}));

  // Per view: an allowed site turns every list off; the count.
  WebViewSinks::Instance().ResetForTest();
  ContentRules& r = ContentRules::Instance();
  r.ResetForTest();
  EXPECT(r.Put("order", MustParse(kOrderList)));
  uint32_t v = WebViewSinks::Instance().Add(1, Noop, nullptr);
  r.NoteView(v, "p");
  EXPECT(r.SetPartition("p", {"order"}, &e) == LAUFEY_WEBVIEW_OK);
  ContentRequest req =
      Req("https://t.example/tracker/x", "https://www.ex.org/");
  EXPECT(r.EvaluateForView(v, req, false).block);
  EXPECT(r.SetAllowedSites(v, {"ex.org"}, &e) == LAUFEY_WEBVIEW_OK);
  EXPECT(r.AllowedSitesFor(v) == std::vector<std::string>{"ex.org"});
  EXPECT(!r.EvaluateForView(v, req, false).block);
  req.top_url = "https://other.org/";
  EXPECT(r.EvaluateForView(v, req, false).block);
  EXPECT(!r.EvaluateForView(999, req, false).block);
  EXPECT(r.SetAllowedSites(999, {}, &e) == LAUFEY_WEBVIEW_CLOSED);
  // A popup starts with its opener's sites.
  uint32_t popup = WebViewSinks::Instance().Add(2, Noop, nullptr);
  r.NoteView(popup, "p", v);
  EXPECT(r.AllowedSitesFor(popup) == std::vector<std::string>{"ex.org"});

  EXPECT(r.BlockedCount(v) == 0);
  r.NoteBlocked(v);
  r.NoteBlocked(v);
  EXPECT(r.BlockedCount(v) == 2);
  r.ResetBlocked(v);
  EXPECT(r.BlockedCount(v) == 0);
  EXPECT(r.BlockedCount(999) == -1);
  r.NoteBlocked(999);  // ignored
  WebViewSinks::Instance().Close(v);
  EXPECT(r.BlockedCount(v) == -1);
  r.ResetForTest();
  WebViewSinks::Instance().ResetForTest();
}

struct Answered {
  std::mutex mu;
  std::condition_variable cv;
  int calls = 0;
  int32_t status = -1;
  int64_t index = -2;
  uint32_t unenforced = 0;
  std::string error;
  bool had_error = false;
};

static void OnAnswer(void* user_data, int32_t status, int64_t index,
                     uint32_t unenforced, const char* error) {
  Answered* a = static_cast<Answered*>(user_data);
  std::lock_guard<std::mutex> lock(a->mu);
  ++a->calls;
  a->status = status;
  a->index = index;
  a->unenforced = unenforced;
  a->had_error = error != nullptr;
  a->error = error ? error : "";
  a->cv.notify_all();
}

static void WaitFor(Answered* a) {
  std::unique_lock<std::mutex> lock(a->mu);
  EXPECT(a->cv.wait_for(lock, std::chrono::seconds(30),
                        [a] { return a->calls > 0; }));
}

static void TestAnswer() {
  // Exactly once, whoever answers first.
  {
    Answered a;
    auto answer = ContentRulesAnswer::Create(OnAnswer, &a);
    answer->Ok(LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE);
    answer->Fail(LAUFEY_WEBVIEW_FAILED, "late");
    EXPECT(answer->answered());
    EXPECT(a.calls == 1 && a.status == LAUFEY_WEBVIEW_OK && a.index == -1 &&
           a.unenforced == LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE &&
           !a.had_error);
  }
  {
    Answered a;
    auto answer = ContentRulesAnswer::Create(OnAnswer, &a);
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i)
      threads.emplace_back(
          [answer] { answer->Fail(LAUFEY_WEBVIEW_FAILED, "boom"); });
    for (auto& t : threads)
      t.join();
    EXPECT(a.calls == 1 && a.status == LAUFEY_WEBVIEW_FAILED &&
           a.error == "boom" && a.unenforced == 0);
  }

  ContentRules::Instance().ResetForTest();
  // A list laufey refuses: INVALID with the rule, from the parse thread.
  {
    Answered a;
    std::atomic<bool> installed{false};
    CompileContentRuleListAsync(
        kBadLists[2].json, true, ContentRulesAnswer::Create(OnAnswer, &a),
        [&installed](std::shared_ptr<const ContentRuleList>,
                     std::shared_ptr<ContentRulesAnswer>) {
          installed = true;
        });
    WaitFor(&a);
    EXPECT(a.calls == 1 && a.status == LAUFEY_WEBVIEW_INVALID && a.index == 1);
    EXPECT(a.had_error && !installed);
  }
  // One it accepts goes to the engine, which installs and answers with what
  // it doesn't enforce.
  {
    Answered a;
    CompileContentRuleListAsync(
        kBasicList, true, ContentRulesAnswer::Create(OnAnswer, &a),
        [](std::shared_ptr<const ContentRuleList> list,
           std::shared_ptr<ContentRulesAnswer> answer) {
          FinishContentRulesAdd("basic", list,
                                LAUFEY_CONTENT_RULE_BLOCK |
                                    LAUFEY_CONTENT_RULE_MAKE_HTTPS |
                                    LAUFEY_CONTENT_RULE_IGNORE_PREVIOUS_RULES,
                                answer);
        });
    WaitFor(&a);
    EXPECT(a.status == LAUFEY_WEBVIEW_OK &&
           a.unenforced == (LAUFEY_CONTENT_RULE_BLOCK_COOKIES |
                            LAUFEY_CONTENT_RULE_CSS_DISPLAY_NONE));
    EXPECT(ContentRules::Instance().Has("basic"));
  }
  // The install limit answers LIMIT.
  {
    auto list = MustParse("[]");
    for (size_t i = 1; i < kMaxContentRuleLists; ++i)
      EXPECT(ContentRules::Instance().Put("n" + std::to_string(i), list));
    Answered a;
    EXPECT(!FinishContentRulesAdd("extra", list, LAUFEY_CONTENT_RULE_ALL,
                                  ContentRulesAnswer::Create(OnAnswer, &a)));
    EXPECT(a.calls == 1 && a.status == LAUFEY_WEBVIEW_LIMIT && a.had_error);
  }
  ContentRules::Instance().ResetForTest();
}

int main() {
  TestAbiNumbers();
  TestArgs();
  TestUrlFilterSubset();
  TestUrlFilterMatching();
  TestParseLists();
  TestEvaluateActions();
  TestEvaluateTriggers();
  TestOrdering();
  TestCss();
  TestPrefilterKeepsOrder();
  TestUrlHelpers();
  TestRegistry();
  TestAllowedSites();
  TestAnswer();
  std::printf("content_rules_test: ok\n");
  return 0;
}
