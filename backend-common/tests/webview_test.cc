// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// laufey_webview.h (API 58): create_webview's options, the URL and partition
// rules, the event / state JSON, the evaluate envelope and the registry. No
// OS.

#include "laufey_webview.h"

#include "laufey_menu_snapshot.h"

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

using namespace laufey_common;

static int32_t Parse(const std::string& json, WebViewOptions* o,
                     std::string* error = nullptr) {
  std::string e;
  int32_t status = ParseWebViewOptions(json, o, &e);
  if (error)
    *error = e;
  return status;
}

static void TestAbiNumbers() {
  // The header's numbers are the ABI: never renumber them.
  EXPECT(LAUFEY_WEBVIEW_OK == 0 && LAUFEY_WEBVIEW_NOT_SERIALIZABLE == 9);
  EXPECT(LAUFEY_WEBVIEW_LIMIT == 3 && LAUFEY_WEBVIEW_CLOSED == 6);
  EXPECT(LAUFEY_WEBVIEW_EVENT_TITLE == 1 && LAUFEY_WEBVIEW_EVENT_CLOSED == 7);
  EXPECT(LAUFEY_WEBVIEW_COMMAND_BACK == 1 && LAUFEY_WEBVIEW_COMMAND_FOCUS == 6);
  EXPECT(LAUFEY_WEBVIEW_ENGINE_SHIFT == 24);
  EXPECT(LAUFEY_WEBVIEW_ENGINE_MASK == (0xfu << 24));
  EXPECT(LAUFEY_WEBVIEW_MAX_PER_WINDOW == 32);
}

static void TestOptionsDefaults() {
  WebViewOptions o;
  EXPECT(Parse(R"({"url":"https://github.com/","x":10,"y":20.5,)"
               R"("width":300,"height":200})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.url == "https://github.com/");
  EXPECT(o.bounds.x == 10 && o.bounds.y == 20.5);
  EXPECT(o.bounds.width == 300 && o.bounds.height == 200);
  EXPECT(o.partition == "webview:default");
  EXPECT(o.visible);
  EXPECT(o.popups == WebViewPopups::kSameView);
  EXPECT(o.downloads == WebViewDownloads::kDeny);
  EXPECT(o.permissions == WebViewPermissions::kDeny);
  EXPECT(o.user_agent.empty());
}

static void TestOptionsAll() {
  WebViewOptions o;
  EXPECT(Parse(R"({"url":"http://127.0.0.1:8080/x?y#z","x":0,"y":0,)"
               R"("width":1.5e2,"height":0,"partition":"ephemeral:tile-1",)"
               R"("visible":false,"allowPopups":"deny","downloads":"ask",)"
               R"("permissions":"ask","userAgent":"Bot/1"})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.bounds.width == 150 && o.bounds.height == 0);
  EXPECT(o.partition == "ephemeral:tile-1" && !o.visible);
  EXPECT(o.popups == WebViewPopups::kDeny);
  EXPECT(o.downloads == WebViewDownloads::kAsk);
  EXPECT(o.permissions == WebViewPermissions::kAsk);
  EXPECT(o.user_agent == "Bot/1");
  EXPECT(Parse(R"({"url":"https://a.b/","x":0,"y":0,"width":1,"height":1,)"
               R"("allowPopups":"browser","downloads":"browser",)"
               R"("partition":null})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.popups == WebViewPopups::kBrowser);
  EXPECT(o.downloads == WebViewDownloads::kBrowser);
  EXPECT(o.partition == "webview:default");
}

static void TestOptionsRefused() {
  WebViewOptions o;
  std::string e;
  const char* invalid[] = {
      "",
      "[]",
      R"({"x":0,"y":0,"width":1,"height":1})",
      R"({"url":1,"x":0,"y":0,"width":1,"height":1})",
      R"({"url":"https://a/","y":0,"width":1,"height":1})",
      R"({"url":"https://a/","x":"0","y":0,"width":1,"height":1})",
      R"({"url":"https://a/","x":0,"y":0,"width":-1,"height":1})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":2e6})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,"visible":1})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
      R"("allowPopups":"tab"})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
      R"("downloads":"save"})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
      R"("permissions":"allow"})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
      R"("partition":""})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
      R"("partition":"../app"})",
      R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
      R"("userAgent":"a\nb"})",
      // A bad option is INVALID even with a bad URL.
      R"({"url":"file:///etc","x":0,"y":0,"width":1,"height":1,)"
      R"("downloads":"x"})",
  };
  for (const char* json : invalid) {
    if (Parse(json, &o, &e) != LAUFEY_WEBVIEW_INVALID) {
      std::fprintf(stderr, "not INVALID: %s\n", json);
      std::exit(1);
    }
    EXPECT(!e.empty());
  }
  const char* urls[] = {"file:///etc/hosts", "javascript:alert(1)",
                        "data:text/html,x",  "about:blank",
                        "myapp://app/",      "https:///nohost",
                        "https://a b/",      "ftp://a/",
                        "mailto:a@b.c",      "http://"};
  for (const char* url : urls) {
    std::string json = std::string(R"({"url":")") + url +
                       R"(","x":0,"y":0,"width":1,"height":1})";
    if (Parse(json, &o, &e) != LAUFEY_WEBVIEW_NOT_ALLOWED_URL) {
      std::fprintf(stderr, "not NOT_ALLOWED_URL: %s\n", url);
      std::exit(1);
    }
  }
}

static void TestNumbersIgnoreTheLocale() {
  // A GTK process calls setlocale(LC_ALL, ""); a comma-decimal locale must
  // not change how "2.5" reads or how state JSON is written.
  const char* locales[] = {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8"};
  for (const char* l : locales) {
    if (std::setlocale(LC_NUMERIC, l))
      break;
  }
  WebViewOptions o;
  EXPECT(Parse(R"({"url":"https://a/","x":2.5,"y":-0.25,"width":1e1,)"
               R"("height":3.125})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.bounds.x == 2.5 && o.bounds.y == -0.25);
  EXPECT(o.bounds.width == 10 && o.bounds.height == 3.125);
  WebViewStateFields s;
  s.bounds = {2.5, 0, 100, 33.3333333};
  std::string json = WebViewStateJson(s);
  EXPECT(
      json.find(R"("bounds":{"x":2.5,"y":0,"width":100,"height":33.3333})") !=
      std::string::npos);
  std::setlocale(LC_NUMERIC, "C");
}

static void TestUrlsAndPartitions() {
  EXPECT(IsAllowedWebViewUrl("https://github.com/denoland"));
  EXPECT(IsAllowedWebViewUrl("HTTP://LOCALHOST:3000/"));
  EXPECT(!IsAllowedWebViewUrl("about:blank"));
  EXPECT(IsAllowedWebViewNavigation("about:blank"));
  EXPECT(IsAllowedWebViewNavigation("About:Srcdoc"));
  EXPECT(!IsAllowedWebViewNavigation("javascript:void(0)"));
  EXPECT(!IsAllowedWebViewNavigation("file:///"));
  EXPECT(!IsAllowedWebViewNavigation("blob:https://a/x"));

  EXPECT(IsValidPartitionName("webview:default"));
  EXPECT(IsValidPartitionName("a"));
  EXPECT(IsValidPartitionName("Fleet.github_1-2"));
  EXPECT(IsValidPartitionName(std::string(64, 'x')));
  EXPECT(!IsValidPartitionName(std::string(65, 'x')));
  EXPECT(!IsValidPartitionName(":a") && !IsValidPartitionName(".a"));
  EXPECT(!IsValidPartitionName("a/b") && !IsValidPartitionName("a b"));
  EXPECT(!IsValidPartitionName("a~b") && !IsValidPartitionName("é"));

  EXPECT(IsEphemeralPartition("ephemeral"));
  EXPECT(IsEphemeralPartition("ephemeral:"));
  EXPECT(IsEphemeralPartition("ephemeral:x"));
  EXPECT(!IsEphemeralPartition("ephemeralx"));
  EXPECT(!IsEphemeralPartition("webview:default"));

  EXPECT(PartitionDirName("webview:default") == "webview~default");
  EXPECT(PartitionDirName("a.b-c_d") == "a.b-c_d");

  // Stable per name, distinct across names, RFC 4122 version / variant.
  EXPECT(PartitionUuidString("webview:default") ==
         PartitionUuidString("webview:default"));
  std::set<std::string> seen;
  for (const char* n : {"a", "b", "webview:default", "webview~default", "A"})
    seen.insert(PartitionUuidString(n));
  EXPECT(seen.size() == 5);
  auto u = PartitionUuid("x");
  EXPECT((u[6] & 0xf0) == 0x50);
  EXPECT((u[8] & 0xc0) == 0x80);
  std::string s = PartitionUuidString("x");
  EXPECT(s.size() == 36 && s[8] == '-' && s[13] == '-' && s[14] == '5');
}

// Raw strings holding \" stay out of EXPECT's arguments: the macro
// stringizes them, which MSVC rejects (C2017, illegal escape sequence).
static const char kTitleJson[] = R"({"title":"a \"b\"\n"})";
static const char kEvalOkEnvelope[] = R"({"ok":true,"json":"{\"a\":1}"})";
static const char kQuoteKeyJson[] = R"("key":"\"")";
// Out of EXPECT's arguments: the macro stringizes them, and MSVC rejects a
// raw string holding \" there (C2017, illegal escape sequence).
static const char kForegroundTabJson[] =
    R"({"url":"https://a/\"x","disposition":"foreground-tab"})";
static const char kPopupWindowJson[] =
    R"({"url":"https://a/\"p","disposition":"popup-window",)"
    R"("windowId":12,"webviewId":34})";

static void TestEventJson() {
  EXPECT(WebViewTitleJson("a \"b\"\n") == kTitleJson);
  EXPECT(WebViewUrlJson("https://a/", true, false) ==
         R"({"url":"https://a/","canGoBack":true,"canGoForward":false})");
  EXPECT(WebViewLoadJson("loading", "https://a/") ==
         R"({"state":"loading","url":"https://a/"})");
  EXPECT(WebViewLoadJson("complete", "https://a/", "dns", "x") ==
         R"({"state":"complete","url":"https://a/"})");
  EXPECT(WebViewLoadJson("failed", "https://a/", "dns", "no host") ==
         R"({"state":"failed","url":"https://a/","error":{"code":"dns",)"
         R"("message":"no host"}})");
  EXPECT(WebViewLoadJson("failed", "u") ==
         R"({"state":"failed","url":"u","error":{"code":"failed",)"
         R"("message":""}})");
  EXPECT(
      WebViewConsoleJson("warn", "m", "https://a/x.js", 3) ==
      R"({"level":"warn","message":"m","source":"https://a/x.js","line":3})");
  EXPECT(WebViewConsoleJson("verbose", "m", "", 0) ==
         R"({"level":"log","message":"m"})");
  EXPECT(WebViewFocusJson(true) == R"({"focused":true})");
  EXPECT(WebViewFocusJson(false, kWebViewFocusHidden) ==
         R"({"focused":false,"reason":"hidden"})");
  EXPECT(WebViewFocusJson(false, kWebViewFocusBlur) ==
         R"({"focused":false,"reason":"blur"})");
  EXPECT(WebViewNewWindowJson("https://a/", true) ==
         R"({"url":"https://a/","disposition":"popup"})");
  EXPECT(WebViewNewWindowJson("https://a/", false) ==
         R"({"url":"https://a/","disposition":"tab"})");
  EXPECT(WebViewNewWindowJson("https://a/", kWebViewNewWindowBackgroundTab) ==
         R"({"url":"https://a/","disposition":"background-tab"})");
  EXPECT(
      WebViewNewWindowJson("https://a/\"x", kWebViewNewWindowForegroundTab) ==
      kForegroundTabJson);
  // A link activation: Cmd / Ctrl or the middle button asks for a tab,
  // Shift brings it to the front; anything else navigates in place.
  EXPECT(WebViewLinkClickDisposition(false, false, false) == nullptr);
  EXPECT(WebViewLinkClickDisposition(false, true, false) == nullptr);
  EXPECT(std::string(WebViewLinkClickDisposition(true, false, false)) ==
         "background-tab");
  EXPECT(std::string(WebViewLinkClickDisposition(true, true, false)) ==
         "foreground-tab");
  EXPECT(std::string(WebViewLinkClickDisposition(false, false, true)) ==
         "background-tab");
  EXPECT(std::string(WebViewLinkClickDisposition(false, true, true)) ==
         "foreground-tab");
  EXPECT(std::string(WebViewLinkClickDisposition(true, true, true)) ==
         "foreground-tab");
  WebViewStateFields s;
  s.url = "https://a/";
  s.title = "T";
  s.load = "interactive";
  s.can_go_back = true;
  s.visible = false;
  s.bounds = {1, 2, 3, 4};
  EXPECT(WebViewStateJson(s) ==
         R"({"url":"https://a/","title":"T","load":"interactive",)"
         R"("canGoBack":true,"canGoForward":false,"visible":false,)"
         R"("bounds":{"x":1,"y":2,"width":3,"height":4},"zOrder":0})");
}

static void TestEvalEnvelope() {
  std::string script = WebViewEvalScript("document.title + \"\\n\"");
  EXPECT(script.find("await (0, eval)(\"document.title + \\\"\\\\n\\\"\")") !=
         std::string::npos);
  EXPECT(script.find("kind: 'not_serializable'") != std::string::npos);
  std::string text;
  EXPECT(ParseWebViewEvalEnvelope(kEvalOkEnvelope, &text) == LAUFEY_WEBVIEW_OK);
  EXPECT(text == R"({"a":1})");
  EXPECT(ParseWebViewEvalEnvelope(
             R"({"ok":false,"kind":"error","message":"Error: x"})", &text) ==
         LAUFEY_WEBVIEW_SCRIPT_ERROR);
  EXPECT(text == "Error: x");
  EXPECT(ParseWebViewEvalEnvelope(
             R"({"ok":false,"kind":"not_serializable","message":"a function"})",
             &text) == LAUFEY_WEBVIEW_NOT_SERIALIZABLE);
  EXPECT(text == "a function");
  EXPECT(ParseWebViewEvalEnvelope("2", &text) == LAUFEY_WEBVIEW_FAILED);
  EXPECT(ParseWebViewEvalEnvelope(R"({"ok":true})", &text) ==
         LAUFEY_WEBVIEW_FAILED);
  EXPECT(std::string(kWebViewSerializeFunction).rfind("(value) =>", 0) == 0);
  // The page's CSP refusing eval is told before the script runs.
  EXPECT(script.find("(0, eval)('0');") < script.find("await (0, eval)("));
  EXPECT(script.find("kind: 'eval_blocked'") != std::string::npos);
  EXPECT(ParseWebViewEvalEnvelope(
             R"({"ok":false,"kind":"eval_blocked","message":"EvalError: x"})",
             &text) == kWebViewEvalBlocked);
  EXPECT(text == "EvalError: x");
}

struct Recorded {
  uint32_t id;
  int32_t kind;
  std::string detail;
};
static std::vector<Recorded> g_events;

static void Record(void* user_data, uint32_t id, int32_t kind,
                   const char* detail) {
  EXPECT(user_data == &g_events);
  g_events.push_back({id, kind, detail});
  // A sink may call back into the registry (the lock is recursive).
  (void)WebViewSinks::Instance().Has(id);
}

static void TestRegistry() {
  WebViewSinks& r = WebViewSinks::Instance();
  r.ResetForTest();
  g_events.clear();
  uint32_t a = r.Add(7, Record, &g_events);
  uint32_t b = r.Add(7, Record, &g_events);
  uint32_t c = r.Add(8, Record, &g_events);
  EXPECT(a == 1 && b == 2 && c == 3);
  EXPECT(r.WindowOf(b) == 7 && r.WindowOf(99) == 0);
  EXPECT(r.CountForWindow(7) == 2 && r.CountForWindow(8) == 1);
  r.Emit(a, LAUFEY_WEBVIEW_EVENT_TITLE, R"({"title":"x"})");
  EXPECT(g_events.size() == 1 && g_events[0].id == a);
  EXPECT(g_events[0].kind == LAUFEY_WEBVIEW_EVENT_TITLE);
  // CLOSED exactly once, last.
  EXPECT(r.Close(a));
  EXPECT(!r.Close(a));
  r.Emit(a, LAUFEY_WEBVIEW_EVENT_TITLE, "{}");
  EXPECT(g_events.size() == 2);
  EXPECT(g_events[1].kind == LAUFEY_WEBVIEW_EVENT_CLOSED);
  EXPECT(g_events[1].detail == "{}");
  // Emitting CLOSED closes.
  r.Emit(b, LAUFEY_WEBVIEW_EVENT_CLOSED, "{}");
  EXPECT(!r.Has(b) && g_events.size() == 3);
  // Abandon: no event.
  r.Abandon(c);
  EXPECT(!r.Has(c) && g_events.size() == 3);
  // Ids are never reused; the per-window limit.
  r.ResetForTest();
  for (int i = 0; i < LAUFEY_WEBVIEW_MAX_PER_WINDOW; ++i)
    EXPECT(r.Add(1, Record, &g_events) != 0);
  EXPECT(r.Add(1, Record, &g_events) == 0);
  EXPECT(r.Add(2, Record, &g_events) != 0);
  std::vector<uint32_t> views = r.ViewsOfWindow(1);
  EXPECT(views.size() == LAUFEY_WEBVIEW_MAX_PER_WINDOW);
  EXPECT(r.Close(views[0]));
  EXPECT(r.Add(1, Record, &g_events) == LAUFEY_WEBVIEW_MAX_PER_WINDOW + 2);
}

static void TestStacking() {
  WebViewSinks& r = WebViewSinks::Instance();
  r.ResetForTest();
  uint32_t a = r.Add(1, Record, &g_events);
  uint32_t b = r.Add(1, Record, &g_events);
  uint32_t c = r.Add(1, Record, &g_events);
  uint32_t other = r.Add(2, Record, &g_events);
  // New views start on top, per window.
  EXPECT(r.ZOrderOf(a) == 0 && r.ZOrderOf(b) == 1 && r.ZOrderOf(c) == 2);
  EXPECT(r.ZOrderOf(other) == 0);
  EXPECT((r.StackOrder(1) == std::vector<uint32_t>{a, b, c}));
  EXPECT(r.Raise(a));
  EXPECT(r.ZOrderOf(a) == 3);
  EXPECT((r.StackOrder(1) == std::vector<uint32_t>{b, c, a}));
  EXPECT(r.Lower(c));
  EXPECT(r.ZOrderOf(c) == 0);
  EXPECT((r.StackOrder(1) == std::vector<uint32_t>{c, b, a}));
  // Equal z keeps creation order.
  EXPECT(r.SetZOrder(a, 1) && r.SetZOrder(c, 1));
  EXPECT((r.StackOrder(1) == std::vector<uint32_t>{a, b, c}));
  EXPECT(!r.SetZOrder(999, 1) && !r.Raise(999) && !r.Lower(999));
  // Raising the only view (or the top one) keeps it on top.
  EXPECT(r.Raise(other) && r.ZOrderOf(other) == 0);
  WebViewStateFields s;
  s.z_order = -3;
  EXPECT(WebViewStateJson(s).find(R"("zOrder":-3})") != std::string::npos);
  r.ResetForTest();
}

static void TestHandleAdditions() {
  WebViewOptions o;
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT(!o.app_context_menu && !o.clipboard_read && o.clipboard_write);
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("contextMenu":"app","clipboardRead":true,)"
               R"("clipboardWrite":false})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.app_context_menu && o.clipboard_read && !o.clipboard_write);
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("contextMenu":"custom"})",
               &o) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("clipboardRead":"yes"})",
               &o) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(WebViewFindResultJson(3, 2) == R"({"matches":3,"activeMatch":2})");
  EXPECT(WebViewFindResultJson(0, 5) == R"({"matches":0,"activeMatch":0})");
  WebViewContextMenuFields f;
  f.x = 10.5;
  f.y = 20;
  f.link_url = "https://a/";
  f.is_editable = true;
  f.media_type = "image";
  EXPECT(WebViewContextMenuJson(f) ==
         R"({"x":10.5,"y":20,"linkUrl":"https://a/","isEditable":true,)"
         R"("mediaType":"image"})");
  EXPECT(WebViewContextMenuJson(WebViewContextMenuFields{}) ==
         R"({"x":0,"y":0,"isEditable":false})");
  EXPECT(IsValidWebViewZoom(1) && IsValidWebViewZoom(0.25) &&
         IsValidWebViewZoom(5));
  EXPECT(!IsValidWebViewZoom(0.2) && !IsValidWebViewZoom(5.1) &&
         !IsValidWebViewZoom(std::numeric_limits<double>::quiet_NaN()));
  EXPECT(LAUFEY_WEBVIEW_NOT_ALLOWED == 10);
  EXPECT(LAUFEY_WEBVIEW_EVENT_FIND_RESULT == 8);
  EXPECT(LAUFEY_WEBVIEW_EVENT_CONTEXT_MENU == 9);
}

static void TestKeys() {
  EXPECT(LAUFEY_WEBVIEW_EVENT_KEY == 10);
  EXPECT(LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS == (1u << 12));
  EXPECT(LAUFEY_WEBVIEW_CAP_FORWARD_KEYS == (1u << 13));
  EXPECT(LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS == (1u << 14));
  WebViewOptions o;
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.forward_keys.empty());
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("forwardKeys":["ctrl+shift+l","Shift+Ctrl+L","F5",)"
               R"("Meta+1","CmdOrCtrl+T"]})",
               &o) == LAUFEY_WEBVIEW_OK);
#ifdef __APPLE__
  const char* cmd_t = "Super+T";
#else
  const char* cmd_t = "Ctrl+T";
#endif
  EXPECT((o.forward_keys ==
          std::vector<std::string>{"Ctrl+Shift+L", "F5", "Super+1", cmd_t}));
  for (const char* bad :
       {R"("forwardKeys":"Ctrl+L")", R"("forwardKeys":[1])",
        R"("forwardKeys":["Ctrl+Nope"])", R"("forwardKeys":["Ctrl+"])",
        R"("forwardKeys":["Ctrl+A+B"])"}) {
    std::string e;
    EXPECT(Parse(std::string(R"({"url":"https://a/","x":0,"y":0,"width":1,)"
                             R"("height":1,)") +
                     bad + "}",
                 &o, &e) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(!e.empty());
  }
  // At most 64 entries of at most 64 characters.
  std::string many = "[";
  for (int i = 0; i < 65; ++i)
    many += std::string(i ? "," : "") + "\"Ctrl+A\"";
  many += "]";
  std::vector<std::string> keys;
  std::string error;
  EXPECT(ParseWebViewForwardKeys(many, &keys, &error) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewForwardKeys("[\"Ctrl+" + std::string(60, ' ') + "A\"]",
                                 &keys, &error) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewForwardKeys("not json", &keys, &error) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewForwardKeys(R"(["Alt+F4","Ctrl+Num5"])", &keys, &error) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT((keys == std::vector<std::string>{"Alt+F4", "Ctrl+Num5"}));
  EXPECT(ParseWebViewForwardKeys("[]", &keys, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT(keys.empty());

  // A keydown (DOM code + modifiers) against the list.
  std::vector<std::string> fk = {"Ctrl+Shift+L", "F5",     "Super+1",
                                 "Ctrl+Num5",    "Ctrl+-", "Alt+Up"};
  EXPECT(WebViewKeyMatches(fk, "KeyL", false, true, false, true));
  EXPECT(!WebViewKeyMatches(fk, "KeyL", false, true, false, false));
  EXPECT(!WebViewKeyMatches(fk, "KeyL", true, true, false, true));
  EXPECT(WebViewKeyMatches(fk, "F5", false, false, false, false));
  EXPECT(WebViewKeyMatches(fk, "Digit1", false, false, true, false));
  EXPECT(!WebViewKeyMatches(fk, "Numpad1", false, false, true, false));
  EXPECT(WebViewKeyMatches(fk, "Numpad5", false, true, false, false));
  EXPECT(WebViewKeyMatches(fk, "Minus", false, true, false, false));
  EXPECT(WebViewKeyMatches(fk, "ArrowUp", true, false, false, false));
  EXPECT(!WebViewKeyMatches(fk, "ShiftLeft", false, true, false, true));
  EXPECT(!WebViewKeyMatches(fk, "Unidentified", false, false, false, false));
  EXPECT(!WebViewKeyMatches({}, "F5", false, false, false, false));
  Accelerator a;
  EXPECT(WebViewKeyAccelerator("F24", false, false, false, false, &a) &&
         CanonicalAccelerator(a) == "F24");
  EXPECT(!WebViewKeyAccelerator("F25", false, false, false, false, &a));
  EXPECT(WebViewKeyAccelerator("NumpadEnter", false, false, false, false, &a) &&
         CanonicalAccelerator(a) == "Enter");
  EXPECT(WebViewKeyAccelerator("Backquote", true, true, true, true, &a) &&
         CanonicalAccelerator(a) == "Ctrl+Alt+Shift+Super+`");
  EXPECT(WebViewKeyAccelerator("AudioVolumeMute", false, false, false, false,
                               &a) &&
         CanonicalAccelerator(a) == "VolumeMute");

  WebViewKeyFields k;
  k.key = "L";
  k.code = "KeyL";
  k.ctrl_key = true;
  k.shift_key = true;
  k.forwarded = true;
  EXPECT(WebViewKeyJson(k) ==
         R"({"type":"keydown","key":"L","code":"KeyL","altKey":false,)"
         R"("ctrlKey":true,"metaKey":false,"shiftKey":true,"repeat":false,)"
         R"("forwarded":true})");
  k.key = "\"";
  k.forwarded = false;
  k.repeat = true;
  EXPECT(WebViewKeyJson(k).find(kQuoteKeyJson) != std::string::npos);
  EXPECT(WebViewKeyJson(k).find(R"("repeat":true,"forwarded":false})") !=
         std::string::npos);
  k.type = "keyup";
  EXPECT(WebViewKeyJson(k).rfind(R"({"type":"keyup","key":)", 0) == 0);
}

static void TestKeysBeforeMenu() {
  EXPECT(LAUFEY_WEBVIEW_CAP_BLUR == (1u << 15));
  EXPECT(LAUFEY_WEBVIEW_CAP_KEY_UP == (1u << 16));
  EXPECT(LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU == (1u << 17));
  EXPECT(LAUFEY_WEBVIEW_COMMAND_BLUR == 9);
  // A leading '!' is kept on the canonical form; the rest is the syntax.
  std::vector<std::string> keys;
  std::string error;
  EXPECT(ParseWebViewForwardKeys(R"(["!ctrl+shift+w","Ctrl+Shift+W","!F5",)"
                                 R"("!F5","F6"])",
                                 &keys, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT((keys == std::vector<std::string>{"!Ctrl+Shift+W", "Ctrl+Shift+W",
                                           "!F5", "F6"}));
  for (const char* bad : {R"(["!"])", R"(["!!F5"])", R"(["!+F5"])",
                          R"(["F5!"])", R"(["Ctrl+!"])"}) {
    EXPECT(ParseWebViewForwardKeys(bad, &keys, &error) ==
           LAUFEY_WEBVIEW_INVALID);
  }
  WebViewOptions o;
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("forwardKeys":["!Alt+W"]})",
               &o) == LAUFEY_WEBVIEW_OK);
  EXPECT((o.forward_keys == std::vector<std::string>{"!Alt+W"}));

  std::vector<std::string> fk = {"!Ctrl+W", "F6"};
  // Both kinds forward; only the marked one goes before the menu.
  EXPECT(WebViewKeyMatches(fk, "KeyW", false, true, false, false));
  EXPECT(WebViewKeyMatches(fk, "F6", false, false, false, false));
  EXPECT(WebViewKeyMatchesBeforeMenu(fk, "KeyW", false, true, false, false));
  EXPECT(!WebViewKeyMatchesBeforeMenu(fk, "F6", false, false, false, false));
  EXPECT(!WebViewKeyMatchesBeforeMenu(fk, "KeyW", false, true, false, true));
  EXPECT(!WebViewKeyMatchesBeforeMenu({}, "KeyW", false, true, false, false));
}

static void TestHeldKeys() {
  WebViewHeldKeys held;
  EXPECT(held.empty());
  held.Press("Space", " ");
  held.Press("Space", " ");  // a repeat
  held.Press("F13", "F13");
  held.Press("", "x");  // no physical key: never held
  std::string key;
  EXPECT(!held.Release("KeyA", &key));
  EXPECT(held.Release("Space", &key) && key == " ");
  EXPECT(!held.Release("Space", &key));
  held.Press("KeyW", "w");
  std::vector<WebViewKeyFields> up = held.ReleaseAll();
  EXPECT(up.size() == 2 && held.empty());
  EXPECT(up[0].code == "F13" && up[1].code == "KeyW" && up[1].key == "w");
  EXPECT(std::string(up[0].type) == "keyup" && up[0].forwarded &&
         !up[0].ctrl_key && !up[0].repeat);
  EXPECT(WebViewKeyJson(up[1]) ==
         R"({"type":"keyup","key":"w","code":"KeyW","altKey":false,)"
         R"("ctrlKey":false,"metaKey":false,"shiftKey":false,"repeat":false,)"
         R"("forwarded":true})");
  EXPECT(held.ReleaseAll().empty());
}

static const char kDownloadRequestedJson[] =
    R"({"id":7,"state":"requested","url":"https://a/f?x=1",)"
    R"("filename":"evil.txt","mimeType":"text/plain","totalBytes":10,)"
    R"("receivedBytes":0})";
static const char kPermissionJson[] =
    R"({"id":3,"state":"requested","origin":"https://a.example",)"
    R"("permissions":["camera","microphone"],)"
    R"("frame":{"isMain":false,"origin":"https://b.example"}})";

static void TestAppDecidedOptions() {
  WebViewOptions o;
  std::string error;
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("downloads":"app","permissions":"app"})",
               &o, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.downloads == WebViewDownloads::kApp);
  EXPECT(o.permissions == WebViewPermissions::kApp);
  // An engine without the capability refuses the option: never its default.
  EXPECT(CheckWebViewOptionsSupported(o, LAUFEY_WEBVIEW_CAP_SUPPORTED,
                                      &error) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(error.find("downloads") != std::string::npos);
  EXPECT(CheckWebViewOptionsSupported(
             o,
             LAUFEY_WEBVIEW_CAP_SUPPORTED | LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS,
             &error) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(error.find("permissions") != std::string::npos);
  EXPECT(
      CheckWebViewOptionsSupported(o,
                                   LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS |
                                       LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS,
                                   &error) == LAUFEY_WEBVIEW_OK);
  WebViewOptions plain;
  EXPECT(CheckWebViewOptionsSupported(plain, 0, &error) == LAUFEY_WEBVIEW_OK);
  // The numbers are the ABI.
  EXPECT(LAUFEY_WEBVIEW_EVENT_DOWNLOAD == 11);
  EXPECT(LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST == 12);
  EXPECT(LAUFEY_WEBVIEW_DOWNLOAD_SAVE == 1 &&
         LAUFEY_WEBVIEW_DOWNLOAD_RESUME == 5);
  EXPECT(LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS == (1u << 18));
  EXPECT(LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE == (1u << 19));
  EXPECT(LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS == (1u << 20));
  EXPECT(LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM == (1u << 21));
  EXPECT(LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY == (1u << 22));
}

static void TestWebAuthnCapabilities() {
  const uint32_t both =
      LAUFEY_PASSKEY_PLATFORM_AUTHENTICATOR | LAUFEY_PASSKEY_SECURITY_KEYS;
  EXPECT(WebViewWebAuthnCapabilities(both, true) ==
         (LAUFEY_WEBVIEW_CAP_WEBAUTHN_PLATFORM |
          LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY));
  // webauthn.dll without Windows Hello: security keys only.
  EXPECT(WebViewWebAuthnCapabilities(LAUFEY_PASSKEY_SECURITY_KEYS, true) ==
         LAUFEY_WEBVIEW_CAP_WEBAUTHN_SECURITY_KEY);
  EXPECT(WebViewWebAuthnCapabilities(0, true) == 0);
  // An engine that refuses arbitrary RPs (WKWebView without the web-browser
  // entitlement) reports neither, whatever the OS offers.
  EXPECT(WebViewWebAuthnCapabilities(both, false) == 0);
  // The bits never touch the engine field or the other capabilities.
  EXPECT((WebViewWebAuthnCapabilities(both, true) &
          (LAUFEY_WEBVIEW_ENGINE_MASK | LAUFEY_WEBVIEW_CAP_SUPPORTED)) == 0);
}

static void TestDownloadJson() {
  WebViewDownloadFields f;
  f.id = 7;
  f.url = "https://a/f?x=1";
  f.filename = "../../evil.txt";  // only ever a bare name
  f.mime_type = "text/plain";
  f.total_bytes = 10;
  EXPECT(WebViewDownloadJson(f) == kDownloadRequestedJson);
  WebViewDownloadFields p;
  p.id = 8;
  p.state = kWebViewDownloadProgressing;
  p.url = "https://a/f";
  p.filename = "f.bin";
  p.received_bytes = 5;
  p.path = "/tmp/f.bin";
  p.paused = true;
  p.can_resume = 1;
  EXPECT(WebViewDownloadJson(p) ==
         R"({"id":8,"state":"progressing","url":"https://a/f",)"
         R"("filename":"f.bin","receivedBytes":5,"path":"/tmp/f.bin",)"
         R"("paused":true,"canResume":true})");
  p.state = kWebViewDownloadInterrupted;
  p.paused = false;
  p.can_resume = 0;
  p.reason = kWebViewDownloadReasonNetwork;
  p.received_bytes = -4;
  EXPECT(WebViewDownloadJson(p) ==
         R"({"id":8,"state":"interrupted","url":"https://a/f",)"
         R"("filename":"f.bin","receivedBytes":0,"path":"/tmp/f.bin",)"
         R"("canResume":false,"reason":"network"})");
  // "canResume" and "reason" belong to no other state.
  p.state = kWebViewDownloadCompleted;
  p.received_bytes = 9;
  EXPECT(WebViewDownloadJson(p) ==
         R"({"id":8,"state":"completed","url":"https://a/f",)"
         R"("filename":"f.bin","receivedBytes":9,"path":"/tmp/f.bin"})");
  uint32_t a = NextWebViewDownloadId();
  uint32_t b = NextWebViewDownloadId();
  EXPECT(a != 0 && b == a + 1);
}

static void TestDownloadActions() {
  using P = WebViewDownloadPhase;
  const int32_t ok = LAUFEY_WEBVIEW_OK;
  const int32_t invalid = LAUFEY_WEBVIEW_INVALID;
  EXPECT(WebViewDownloadAccepts(P::kRequested, LAUFEY_WEBVIEW_DOWNLOAD_SAVE,
                                false) == ok);
  EXPECT(WebViewDownloadAccepts(P::kRequested, LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS,
                                false) == ok);
  EXPECT(WebViewDownloadAccepts(P::kProgressing, LAUFEY_WEBVIEW_DOWNLOAD_SAVE,
                                true) == invalid);
  EXPECT(WebViewDownloadAccepts(P::kChoosing, LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS,
                                true) == invalid);
  for (P phase : {P::kRequested, P::kChoosing, P::kProgressing, P::kPaused,
                  P::kInterrupted}) {
    EXPECT(WebViewDownloadAccepts(phase, LAUFEY_WEBVIEW_DOWNLOAD_CANCEL,
                                  false) == ok);
  }
  EXPECT(WebViewDownloadAccepts(P::kDone, LAUFEY_WEBVIEW_DOWNLOAD_CANCEL,
                                true) == invalid);
  EXPECT(WebViewDownloadAccepts(P::kProgressing, LAUFEY_WEBVIEW_DOWNLOAD_PAUSE,
                                true) == ok);
  EXPECT(WebViewDownloadAccepts(P::kPaused, LAUFEY_WEBVIEW_DOWNLOAD_PAUSE,
                                true) == invalid);
  EXPECT(WebViewDownloadAccepts(P::kPaused, LAUFEY_WEBVIEW_DOWNLOAD_RESUME,
                                true) == ok);
  EXPECT(WebViewDownloadAccepts(P::kInterrupted, LAUFEY_WEBVIEW_DOWNLOAD_RESUME,
                                true) == ok);
  EXPECT(WebViewDownloadAccepts(P::kProgressing, LAUFEY_WEBVIEW_DOWNLOAD_RESUME,
                                true) == invalid);
  EXPECT(WebViewDownloadAccepts(P::kProgressing, LAUFEY_WEBVIEW_DOWNLOAD_PAUSE,
                                false) == LAUFEY_WEBVIEW_UNSUPPORTED);
  EXPECT(WebViewDownloadAccepts(P::kPaused, LAUFEY_WEBVIEW_DOWNLOAD_RESUME,
                                false) == LAUFEY_WEBVIEW_UNSUPPORTED);
  EXPECT(WebViewDownloadAccepts(P::kRequested, 0, true) == invalid);
  EXPECT(WebViewDownloadAccepts(P::kRequested, 6, true) == invalid);

  WebViewProgressThrottle t;
  EXPECT(t.Ready(1000));
  EXPECT(!t.Ready(1100));
  EXPECT(!t.Ready(1199));
  EXPECT(t.Ready(1200));
  EXPECT(!t.Ready(1201));
  // A clock that went back never mutes the download.
  EXPECT(t.Ready(10));
}

static void TestDownloadPoll() {
  WebViewDownloadPoll poll;
  EXPECT(!poll.Armed());
  EXPECT(!poll.Due(0));
  poll.Touch(1000);
  EXPECT(poll.Armed());
  EXPECT(poll.Due(1000));
  EXPECT(poll.Due(1000 + kWebViewDownloadPollGraceMs));
  // Received bytes extend it.
  poll.Touch(5000);
  EXPECT(poll.Due(1001 + kWebViewDownloadPollGraceMs));
  EXPECT(poll.Due(5000 + kWebViewDownloadPollGraceMs));
  // Past the grace it disarms itself, for good.
  EXPECT(!poll.Due(5001 + kWebViewDownloadPollGraceMs));
  EXPECT(!poll.Armed());
  EXPECT(!poll.Due(5000));
  poll.Touch(0);
  poll.Stop();
  EXPECT(!poll.Armed());
  EXPECT(!poll.Due(0));

  using P = WebViewDownloadPhase;
  using S = WebViewEngineDownloadState;
  // A completion is reported whatever the decided phase.
  for (P phase : {P::kProgressing, P::kPaused, P::kInterrupted}) {
    EXPECT(WebViewDownloadPollReports(phase, S::kCompleted, false, false));
    EXPECT(WebViewDownloadPollReports(phase, S::kCompleted, false, true));
    EXPECT(!WebViewDownloadPollReports(phase, S::kInProgress, false, false));
  }
  // Never for a download that is not decided, or already done.
  for (P phase : {P::kRequested, P::kChoosing, P::kDone}) {
    EXPECT(!WebViewDownloadPollReports(phase, S::kCompleted, false, false));
    EXPECT(!WebViewDownloadPollReports(phase, S::kInterrupted, false, false));
  }
  // An interruption once, while still progressing.
  EXPECT(WebViewDownloadPollReports(P::kProgressing, S::kInterrupted, false,
                                    false));
  EXPECT(!WebViewDownloadPollReports(P::kInterrupted, S::kInterrupted, false,
                                     false));
  EXPECT(
      !WebViewDownloadPollReports(P::kPaused, S::kInterrupted, false, false));
  // The engine's pause, or a PAUSE on its way, is not an interruption.
  EXPECT(!WebViewDownloadPollReports(P::kProgressing, S::kInterrupted, true,
                                     false));
  EXPECT(!WebViewDownloadPollReports(P::kProgressing, S::kInterrupted, false,
                                     true));
}

// A path as UTF-8, under C++17 (std::string) and C++20 (std::u8string).
static std::string PathUtf8(const std::filesystem::path& p) {
  auto u = p.u8string();
  return std::string(u.begin(), u.end());
}

static void TestDownloadPaths() {
  std::string e;
  EXPECT(IsWellFormedWebViewDownloadPath("/tmp/a.txt", false, &e));
  EXPECT(IsWellFormedWebViewDownloadPath("/tmp/\xc3\xa9.txt", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("a.txt", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("./a.txt", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("/tmp/", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("/tmp/..", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("/tmp/.", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("/tmp/a\nb", false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("/tmp/\xff", false, &e));
  EXPECT(
      !IsWellFormedWebViewDownloadPath(std::string("/tmp/a\0b", 8), false, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("/" + std::string(4096, 'a'), false,
                                          &e));
  EXPECT(IsWellFormedWebViewDownloadPath("C:\\Users\\a\\f.txt", true, &e));
  EXPECT(IsWellFormedWebViewDownloadPath("c:/Users/a/f.txt", true, &e));
  EXPECT(IsWellFormedWebViewDownloadPath("\\\\server\\share\\f.txt", true, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("C:f.txt", true, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("\\Users\\f.txt", true, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("/tmp/a.txt", true, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("C:\\Users\\a\\", true, &e));
  EXPECT(!IsWellFormedWebViewDownloadPath("C:\\Users\\..", true, &e));
  // A Windows verbatim path loses its prefix; nothing else changes.
  EXPECT(NormalizeWebViewDownloadPath("\\\\?\\C:\\a\\f.txt") == "C:\\a\\f.txt");
  EXPECT(NormalizeWebViewDownloadPath("\\\\?\\UNC\\srv\\share\\f") ==
         "\\\\srv\\share\\f");
  EXPECT(NormalizeWebViewDownloadPath("C:\\a\\f.txt") == "C:\\a\\f.txt");
  EXPECT(NormalizeWebViewDownloadPath("/tmp/f.txt") == "/tmp/f.txt");
  EXPECT(NormalizeWebViewDownloadPath("").empty());
  // The file system half: the directory must exist, the path may not be one.
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path dir =
      fs::temp_directory_path(ec) /
      ("laufey-webview-test-" + std::to_string(NextWebViewDownloadId()));
  fs::create_directories(dir, ec);
  EXPECT(!ec);
  EXPECT(IsValidWebViewDownloadPath(PathUtf8(dir / "new.bin"), &e));
  EXPECT(!IsValidWebViewDownloadPath(PathUtf8(dir), &e));
  EXPECT(!IsValidWebViewDownloadPath(PathUtf8(dir / "missing" / "x.bin"), &e));
  {
    std::ofstream f(dir / "old.bin", std::ios::binary);
    EXPECT(f.good());
  }
  EXPECT(IsValidWebViewDownloadPath(PathUtf8(dir / "old.bin"), &e));
#ifndef _WIN32
  fs::create_symlink(dir / "old.bin", dir / "link.bin", ec);
  if (!ec)
    EXPECT(!IsValidWebViewDownloadPath(PathUtf8(dir / "link.bin"), &e));
#endif
  fs::remove_all(dir, ec);
}

static void TestPermissionJson() {
  WebViewPermissionFields f;
  f.id = 3;
  f.origin = "https://a.example";
  f.permissions = {kWebViewPermissionCamera, kWebViewPermissionMicrophone};
  f.frame_is_main = 0;
  f.frame_origin = "https://b.example";
  EXPECT(WebViewPermissionRequestJson(f) == kPermissionJson);
  WebViewPermissionFields g;
  g.id = 4;
  g.origin = "https://a.example";
  g.permissions = {kWebViewPermissionGeolocation};
  EXPECT(WebViewPermissionRequestJson(g) ==
         R"({"id":4,"state":"requested","origin":"https://a.example",)"
         R"("permissions":["geolocation"]})");
  g.frame_is_main = 1;
  EXPECT(WebViewPermissionRequestJson(g) ==
         R"({"id":4,"state":"requested","origin":"https://a.example",)"
         R"("permissions":["geolocation"],"frame":{"isMain":true}})");
  EXPECT(WebViewPermissionCancelledJson(9) ==
         R"({"id":9,"state":"cancelled"})");
  uint32_t a = NextWebViewPermissionId();
  EXPECT(a != 0 && NextWebViewPermissionId() == a + 1);

  EXPECT(WebViewOriginOf("https://Example.COM/a/b?c#d") ==
         "https://example.com");
  EXPECT(WebViewOriginOf("https://example.com:443/") == "https://example.com");
  EXPECT(WebViewOriginOf("http://example.com:8080") ==
         "http://example.com:8080");
  EXPECT(WebViewOriginOf("http://example.com:80/x") == "http://example.com");
  EXPECT(WebViewOriginOf("https://user:pw@example.com/") ==
         "https://example.com");
  EXPECT(WebViewOriginOf("http://[::1]:8080/x") == "http://[::1]:8080");
  EXPECT(WebViewOriginOf("http://[::1]/x") == "http://[::1]");
  EXPECT(WebViewOriginOf("about:blank").empty());
  EXPECT(WebViewOriginOf("data:text/plain,x").empty());
  EXPECT(WebViewOriginOf("https:///x").empty());
  EXPECT(WebViewOriginOf("https://a:b1/").empty());
  EXPECT(WebViewOriginOf("").empty());
}

static const char kMenuSnapshotJson[] =
    R"([{"type":"submenu","label":"File","enabled":true,"checked":false,)"
    R"("visible":true,"submenu":[{"type":"item","label":"Open \"it\"",)"
    R"("id":"open","enabled":false,"checked":true,"visible":true,)"
    R"("accelerator":"Cmd+O"},{"type":"separator","label":"",)"
    R"("enabled":true,"checked":false,"visible":true},{"type":"item",)"
    R"("label":"Quit","role":"quit","enabled":true,"checked":false,)"
    R"("visible":false}]}])";

static void TestMenuSnapshotJson() {
  using Item = MenuSnapshotItem;
  EXPECT(MenuSnapshotJson({}) == "[]");
  Item open;
  open.label = "Open \"it\"";
  open.id = "open";
  open.enabled = false;
  open.checked = true;
  open.accelerator = "Cmd+O";
  Item sep;
  sep.type = Item::Type::kSeparator;
  Item quit;
  quit.label = "Quit";
  quit.role = "quit";
  quit.visible = false;
  Item file;
  file.type = Item::Type::kSubmenu;
  file.label = "File";
  file.children = {open, sep, quit};
  EXPECT(MenuSnapshotJson({file}) == kMenuSnapshotJson);
  EXPECT(LAUFEY_MENU_CAP_SNAPSHOT == (1u << 7));
  EXPECT(LAUFEY_MENU_KIND_APPLICATION == 0 && LAUFEY_MENU_KIND_DOCK == 1);
  // A menu that contains itself ends.
  Item deep;
  deep.type = Item::Type::kSubmenu;
  for (int i = 0; i < 40; ++i) {
    Item outer;
    outer.type = Item::Type::kSubmenu;
    outer.children = {deep};
    deep = outer;
  }
  EXPECT(MenuSnapshotJson({deep}).size() < 4096);
}

static void TestPopupWindowOption() {
  WebViewOptions o;
  std::string error;
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("allowPopups":"window"})",
               &o, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.popups == WebViewPopups::kWindow);
  EXPECT(!o.popup_window);  // internal: never parsed
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("allowPopups":"Window"})",
               &o, &error) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(error.find("window") != std::string::npos);
  EXPECT(Parse(R"({"url":"https://a/","x":0,"y":0,"width":1,"height":1,)"
               R"("allowPopups":"window"})",
               &o, &error) == LAUFEY_WEBVIEW_OK);
  // An engine without popup windows refuses it: never another policy.
  EXPECT(CheckWebViewOptionsSupported(o, LAUFEY_WEBVIEW_CAP_SUPPORTED,
                                      &error) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(error.find("allowPopups") != std::string::npos);
  EXPECT(CheckWebViewOptionsSupported(o, LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS,
                                      &error) == LAUFEY_WEBVIEW_OK);
  // The bit is outside the engine's.
  EXPECT(LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS == (1u << 28));
  EXPECT((LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS & LAUFEY_WEBVIEW_ENGINE_MASK) == 0);
}

static void TestPopupWindowGeometry() {
  WebViewPopupFeatures f;
  WebViewPopupGeometry g = WebViewPopupWindowGeometry(f);
  EXPECT(g.width == kWebViewPopupDefaultWidth &&
         g.height == kWebViewPopupDefaultHeight);
  EXPECT(!g.has_position && g.x == 0 && g.y == 0);
  f.has_width = true;
  f.width = 420.4;
  g = WebViewPopupWindowGeometry(f);
  EXPECT(g.width == 420 && g.height == kWebViewPopupDefaultHeight);
  f.has_height = true;
  f.height = 10;  // too small
  f.width = 1e9;  // too large
  g = WebViewPopupWindowGeometry(f);
  EXPECT(g.width == kWebViewPopupMaxSize && g.height == kWebViewPopupMinSize);
  f.height = std::numeric_limits<double>::quiet_NaN();
  EXPECT(WebViewPopupWindowGeometry(f).height == kWebViewPopupDefaultHeight);
  // Left without top: a position, top 0.
  f.has_x = true;
  f.x = 120.6;
  g = WebViewPopupWindowGeometry(f);
  EXPECT(g.has_position && g.x == 121 && g.y == 0);
  f.has_y = true;
  f.y = -1e12;
  g = WebViewPopupWindowGeometry(f);
  EXPECT(g.has_position && g.y == -kWebViewPopupMaxPosition);
  WebViewPopupFeatures nan_only;
  nan_only.has_x = true;
  nan_only.x = std::numeric_limits<double>::infinity();
  EXPECT(!WebViewPopupWindowGeometry(nan_only).has_position);
}

static void TestPopupWindowJson() {
  EXPECT(WebViewPopupWindowJson("https://a/\"p", 12, 34) == kPopupWindowJson);
  EXPECT(WebViewPopupClosedJson(5) == R"({"openerId":5})");
}

static void TestChromiumLinkClicks() {
  using D = WebViewChromiumDisposition;
  // No user gesture: never a tab.
  EXPECT(WebViewChromiumLinkClickDisposition(D::kBackgroundTab, false, true,
                                             false, false) == nullptr);
  // NEW_BACKGROUND_TAB is always a modifier / middle click.
  EXPECT(std::string(WebViewChromiumLinkClickDisposition(
             D::kBackgroundTab, true, false, false, false)) ==
         "background-tab");
  EXPECT(std::string(WebViewChromiumLinkClickDisposition(
             D::kBackgroundTab, true, true, true, false)) == "foreground-tab");
  // NEW_FOREGROUND_TAB: a plain target=_blank click is a popup...
  EXPECT(WebViewChromiumLinkClickDisposition(D::kForegroundTab, true, false,
                                             false, false) == nullptr);
  // ...Ctrl / Cmd without Shift too (Chromium would have said background).
  EXPECT(WebViewChromiumLinkClickDisposition(D::kForegroundTab, true, true,
                                             false, false) == nullptr);
  // ...Ctrl+Shift or middle+Shift is a foreground tab.
  EXPECT(std::string(WebViewChromiumLinkClickDisposition(
             D::kForegroundTab, true, true, true, false)) == "foreground-tab");
  EXPECT(std::string(WebViewChromiumLinkClickDisposition(
             D::kForegroundTab, true, false, true, true)) == "foreground-tab");
  // Shift alone (Chromium's new window) is not a tab.
  EXPECT(WebViewChromiumLinkClickDisposition(D::kForegroundTab, true, false,
                                             true, false) == nullptr);
  EXPECT(WebViewChromiumLinkClickDisposition(D::kOther, true, true, true,
                                             true) == nullptr);
}

static void TestPopupRegistry() {
  WebViewSinks& r = WebViewSinks::Instance();
  r.ResetForTest();
  g_events.clear();
  uint32_t opener = r.Add(1, Record, &g_events);
  EXPECT(r.AddPopup(2, 999) == 0);  // unknown opener
  uint32_t popup = r.AddPopup(2, opener);
  EXPECT(popup != 0 && r.IsPopup(popup) && !r.IsPopup(opener));
  EXPECT(r.WindowOf(popup) == 2 && r.PopupCount(opener) == 1);
  // A popup's popup reports through the same owner.
  uint32_t nested = r.AddPopup(3, popup);
  EXPECT(nested != 0 && r.PopupCount(opener) == 2);
  EXPECT(r.PopupCount(popup) == 0);
  // Its events come through the owner's sink with its own id.
  r.Emit(nested, LAUFEY_WEBVIEW_EVENT_TITLE, R"({"title":"n"})");
  EXPECT(g_events.size() == 1 && g_events[0].id == nested);
  // Its CLOSED names its opener (the user_data stays).
  EXPECT(r.Close(nested));
  EXPECT(g_events.size() == 2 && g_events[1].id == nested);
  EXPECT(g_events[1].kind == LAUFEY_WEBVIEW_EVENT_CLOSED);
  EXPECT(g_events[1].detail == WebViewPopupClosedJson(popup));
  EXPECT(r.PopupCount(opener) == 1);
  // After the owner's CLOSED nothing of its popups is sent.
  EXPECT(r.Close(opener));
  EXPECT(g_events.size() == 3 && g_events[2].detail == "{}");
  r.Emit(popup, LAUFEY_WEBVIEW_EVENT_TITLE, "{}");
  EXPECT(r.AddPopup(4, popup) == 0);
  EXPECT(r.Close(popup));  // forgotten, silently
  EXPECT(g_events.size() == 3 && !r.Has(popup));
  // The per-owner limit.
  r.ResetForTest();
  uint32_t owner = r.Add(1, Record, &g_events);
  for (size_t i = 0; i < kMaxWebViewPopupWindows; ++i) {
    EXPECT(r.CanAddPopup(owner));
    EXPECT(r.AddPopup(static_cast<uint32_t>(100 + i), owner) != 0);
  }
  EXPECT(!r.CanAddPopup(owner) && !r.CanAddPopup(999));
  EXPECT(r.AddPopup(200, owner) == 0);
  r.ResetForTest();
}

static void TestApi69FileUrls() {
  EXPECT(IsAllowedWebViewFileUrl("file:///Users/a/doc.html",
                                 "file:///Users/a/doc.html"));
  EXPECT(IsAllowedWebViewFileUrl("file:///Users/a/sub/index.html",
                                 "file:///Users/a"));
  EXPECT(IsAllowedWebViewFileUrl("file:///Users/a/sub/index.html",
                                 "file:///Users/a/"));
  EXPECT(IsAllowedWebViewFileUrl("file://localhost/Users/a/index.html",
                                 "file:///Users/a"));
  // Sibling prefix collision must be rejected.
  EXPECT(!IsAllowedWebViewFileUrl("file:///Users/alice/index.html",
                                  "file:///Users/a"));
  // Traversal, null byte, backslash, non-file schemes must be rejected.
  EXPECT(!IsAllowedWebViewFileUrl("file:///Users/a/../b/index.html",
                                  "file:///Users/a"));
  EXPECT(!IsAllowedWebViewFileUrl("file:///Users/a/%2e%2e/b/index.html",
                                  "file:///Users/a"));
  EXPECT(!IsAllowedWebViewFileUrl("file:///Users/a/foo%00bar.html",
                                  "file:///Users/a"));
  EXPECT(
      !IsAllowedWebViewFileUrl("file:///Users/a\\b.html", "file:///Users/a"));
  EXPECT(!IsAllowedWebViewFileUrl("https://example.com/a.html",
                                  "file:///Users/a"));
  EXPECT(!IsAllowedWebViewFileUrl("file:///Users/a/index.html", ""));
  // Remote host in file:// URL rejected.
  EXPECT(!IsAllowedWebViewFileUrl("file://evil.example/share/a.html",
                                  "file://evil.example/share"));
  // Navigation with file root allows http(s), about:blank, and confined
  // file://.
  EXPECT(IsAllowedWebViewNavigationWithFileRoot("https://example.com/", ""));
  EXPECT(!IsAllowedWebViewNavigationWithFileRoot("file:///Users/a/b.html", ""));
  EXPECT(IsAllowedWebViewNavigationWithFileRoot("file:///Users/a/b.html",
                                                "file:///Users/a"));
  EXPECT(!IsAllowedWebViewNavigationWithFileRoot("file:///Users/other/b.html",
                                                 "file:///Users/a"));
  EXPECT(
      IsAllowedWebViewNavigationWithFileRoot("about:blank", "file:///Users/a"));
}

static void TestApi69OptionsAndParsers() {
  WebViewOptions o;
  std::string error;
  // fileUrl requires readAccessUrl and containment.
  EXPECT(
      Parse(
          R"({"x":0,"y":0,"width":10,"height":10,"fileUrl":"file:///tmp/a.html"})",
          &o, &error) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(
      Parse(
          R"({"x":0,"y":0,"width":10,"height":10,"fileUrl":"file:///tmp/a.html","readAccessUrl":"file:///var"})",
          &o, &error) == LAUFEY_WEBVIEW_NOT_ALLOWED_URL);
  EXPECT(
      Parse(
          R"({"x":0,"y":0,"width":10,"height":10,"fileUrl":"file:///tmp/a.html","readAccessUrl":"file:///tmp","inspectable":true,"blockThirdPartyCookies":true,"globalPrivacyControl":true})",
          &o, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT(o.file_url == "file:///tmp/a.html");
  EXPECT(o.read_access_url == "file:///tmp");
  EXPECT(o.has_inspectable && o.inspectable);
  EXPECT(o.has_block_third_party_cookies && o.block_third_party_cookies);
  EXPECT(o.has_global_privacy_control && o.global_privacy_control);

  // Privacy policy parser.
  WebViewPrivacyPolicy p;
  EXPECT(ParseWebViewPrivacyPolicy(
             R"({"blockThirdPartyCookies":true,"globalPrivacyControl":false})",
             &p, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT(p.has_block_third_party_cookies && p.block_third_party_cookies);
  EXPECT(p.has_global_privacy_control && !p.global_privacy_control);
  EXPECT(ParseWebViewPrivacyPolicy(R"({"blockThirdPartyCookies":"yes"})", &p,
                                   &error) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewPrivacyPolicy("not json", &p, &error) ==
         LAUFEY_WEBVIEW_INVALID);

  // PDF options parser.
  WebViewPdfOptions pdf;
  EXPECT(ParseWebViewPdfOptions("", &pdf, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT(!pdf.landscape && pdf.print_background && pdf.scale == 1.0);
  EXPECT(
      ParseWebViewPdfOptions(
          R"({"landscape":true,"printBackground":false,"scale":1.5,"paperWidthIn":8.27,"paperHeightIn":11.69,"marginTopIn":0.5,"marginBottomIn":0.5,"marginLeftIn":0.25,"marginRightIn":0.25,"pageRanges":"1-3,5"})",
          &pdf, &error) == LAUFEY_WEBVIEW_OK);
  EXPECT(pdf.landscape && !pdf.print_background && pdf.scale == 1.5);
  EXPECT(pdf.page_ranges == "1-3,5");
  EXPECT(ParseWebViewPdfOptions(R"({"scale":0.05})", &pdf, &error) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewPdfOptions(R"({"paperWidthIn":0})", &pdf, &error) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewPdfOptions(R"({"marginTopIn":-1})", &pdf, &error) ==
         LAUFEY_WEBVIEW_INVALID);
}

static void TestApi69BuildersAndBase64() {
  const uint8_t bytes[] = {'H', 'e', 'l', 'l', 'o'};
  EXPECT(WebViewBase64Encode(bytes, sizeof(bytes)) == "SGVsbG8=");
  EXPECT(WebViewBase64Encode(nullptr, 0).empty());

  EXPECT(WebViewProcessTerminatedJson("crash", true, -11) ==
         R"({"reason":"crash","exitCode":-11})");
  EXPECT(WebViewProcessTerminatedJson("memory", false, 0) ==
         R"({"reason":"memory"})");
  EXPECT(WebViewResponsiveJson(true) == R"({"responsive":true})");
  EXPECT(WebViewResponsiveJson(false) == R"({"responsive":false})");
  EXPECT(WebViewProcessInfoJson(true, 4242, true, 1048576) ==
         R"({"pid":4242,"memoryBytes":1048576})");
  EXPECT(WebViewProcessInfoJson(false, 0, false, 0) == "{}");

  std::string sec = WebViewSecurityInfoJson(
      "secure", "TLS 1.3", "TLS_AES_256_GCM_SHA384", {}, {"AQID"});
  EXPECT(sec.find(R"("state":"secure")") != std::string::npos);
  EXPECT(sec.find(R"("protocol":"TLS 1.3")") != std::string::npos);
  EXPECT(sec.find(R"("chainDerB64":["AQID"])") != std::string::npos);

  std::string ce =
      WebViewCertErrorJson(7, "requested", "https://bad.test/", "bad.test",
                           true, {"expired", "untrusted"}, {"AQID"});
  EXPECT(ce.find(R"("id":7)") != std::string::npos);
  EXPECT(ce.find(R"("state":"requested")") != std::string::npos);
  EXPECT(ce.find(R"("host":"bad.test")") != std::string::npos);
  EXPECT(ce.find(R"("isMainFrame":true)") != std::string::npos);
  EXPECT(ce.find(R"("errors":["expired","untrusted"])") != std::string::npos);
  std::string ce_cancel =
      WebViewCertErrorJson(7, "cancelled", "", "", false, {}, {});
  EXPECT(ce_cancel == R"({"id":7,"state":"cancelled"})");

  EXPECT(LAUFEY_API_VERSION == 74);
  EXPECT(LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED == 13);
  EXPECT(LAUFEY_WEBVIEW_EVENT_RESPONSIVE == 14);
  EXPECT(LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED == 15);
  EXPECT(LAUFEY_WEBVIEW_EVENT_CERT_ERROR == 16);
  EXPECT(LAUFEY_WEBVIEW_EVENT_MEDIA_STATE == 17);
  EXPECT(LAUFEY_WEBVIEW_EVENT_CDP_EVENT == 18);
  EXPECT(LAUFEY_WEBVIEW_EVENT_EXTENSION_EVENT == 19);
  EXPECT(LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND == 20);

  WebViewMediaStateFields ms;
  ms.playing = true;
  ms.audible = true;
  ms.muted = false;
  ms.pip = true;
  ms.title = "Song";
  ms.artist = "Band";
  ms.artwork = "https://example.test/art.png";
  std::string ms_json = WebViewMediaStateJson(ms);
  EXPECT(
      ms_json ==
      R"({"playing":true,"audible":true,"muted":false,"pip":true,"title":"Song","artist":"Band","artwork":"https://example.test/art.png"})");

  EXPECT(
      WebViewCdpEventJson("Network.requestWillBeSent",
                          R"({"requestId":"1"})") ==
      R"({"method":"Network.requestWillBeSent","params":{"requestId":"1"}})");
  EXPECT(WebViewCdpEventJson("Page.loadEventFired", "") ==
         R"({"method":"Page.loadEventFired","params":{}})");

  WebViewExtensionInfoFields ext;
  ext.id = "ext-1";
  ext.name = "AdBlocker";
  ext.version = "1.0.0";
  ext.enabled = true;
  ext.partition = "webview:default";
  ext.path = "/tmp/ext";
  ext.has_popup = true;
  EXPECT(WebViewExtensionListJson({ext}).find(R"("id":"ext-1")") !=
         std::string::npos);
  EXPECT(WebViewExtensionActionEventJson("webview:default", "ext-1", "3",
                                         "Block", true)
             .find(R"("badgeText":"3")") != std::string::npos);
  EXPECT(WebViewExtensionPermissionEventJson(
             9, "webview:default", "ext-1", {"tabs"}, {"https://example.com/*"})
             .find(R"("requestId":9)") != std::string::npos);
}

void TestApi72OptionsAndParsers() {
  // 1. isolatedProcess option on create_webview.
  WebViewOptions iso;
  std::string err;
  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"isolatedProcess":true})",
          &iso, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(iso.isolated_process == true);
  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"isolatedProcess":"yes"})",
          &iso, &err) == LAUFEY_WEBVIEW_INVALID);

  // 2. WebViewProcessInfoJson with cpuPercent.
  EXPECT(WebViewProcessInfoJson(true, 1234, true, 4096, true, 12.34) ==
         R"({"pid":1234,"memoryBytes":4096,"cpuPercent":12.3})");
  EXPECT(WebViewProcessInfoJson(true, 1234, false, 0, true, -5.0) ==
         R"({"pid":1234,"cpuPercent":0.0})");
  EXPECT(WebViewSuspendedJson(true) == R"({"suspended":true})");
  EXPECT(WebViewSuspendedJson(false) == R"({"suspended":false})");

  // 3. ParseWebViewCaptureOptions.
  WebViewCaptureOptions cap;
  EXPECT(ParseWebViewCaptureOptions("{}", &cap, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(cap.format == LAUFEY_WEBVIEW_CAPTURE_PNG && !cap.full_page &&
         !cap.has_clip);
  EXPECT(
      ParseWebViewCaptureOptions(
          R"({"format":"jpeg","quality":70,"scale":2,"fullPage":true,"clip":{"x":10,"y":20,"width":300,"height":400}})",
          &cap, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(cap.format == LAUFEY_WEBVIEW_CAPTURE_JPEG && cap.quality == 70 &&
         cap.scale == 2.0 && cap.full_page && cap.has_clip &&
         cap.clip.x == 10.0 && cap.clip.y == 20.0 && cap.clip.width == 300.0 &&
         cap.clip.height == 400.0);
  EXPECT(ParseWebViewCaptureOptions(
             R"({"clip":{"x":-1,"y":0,"width":10,"height":10}})", &cap, &err) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewCaptureOptions(
             R"({"clip":{"x":0,"y":0,"width":0,"height":10}})", &cap, &err) ==
         LAUFEY_WEBVIEW_INVALID);
  EXPECT(ParseWebViewCaptureOptions(R"({"format":"tiff"})", &cap, &err) ==
         LAUFEY_WEBVIEW_INVALID);

  // 4. Cookies helpers & delete parser.
  EXPECT(CookieDomainMatches(".github.com", ""));
  EXPECT(CookieDomainMatches(".github.com", "github.com"));
  EXPECT(CookieDomainMatches("api.github.com", "github.com"));
  EXPECT(CookieDomainMatches(".github.com", "api.github.com"));
  EXPECT(!CookieDomainMatches("evilgithub.com", "github.com"));
  EXPECT(!CookieDomainMatches("other.com", "github.com"));
  EXPECT(CookieDomainEquals(".Example.COM", "example.com"));
  EXPECT(!CookieDomainEquals("a.example.com", "example.com"));

  WebViewCookieFields ck;
  ck.name = "sid";
  ck.value = "abc";
  ck.domain = ".example.com";
  ck.path = "/";
  ck.has_expires = true;
  ck.expires = 1800000000;
  ck.http_only = true;
  ck.secure = true;
  ck.same_site = "lax";
  ck.session = false;
  std::string ck_json = WebViewCookieListJson({ck});
  EXPECT(ck_json.find(R"("name":"sid")") != std::string::npos);
  EXPECT(ck_json.find(R"("httpOnly":true)") != std::string::npos);
  EXPECT(ck_json.find(R"("sameSite":"lax")") != std::string::npos);

  WebViewDeleteCookieRequest del;
  EXPECT(ParseWebViewDeleteCookie(
             R"({"name":"sid","domain":".example.com","path":"/"})", &del,
             &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(del.name == "sid" && del.domain == ".example.com" && del.path == "/");
  EXPECT(ParseWebViewDeleteCookie(R"({"name":"","domain":"example.com"})", &del,
                                  &err) == LAUFEY_WEBVIEW_INVALID);

  // 5. Now Playing & MediaCommand JSON.
  WebViewNowPlayingFields np;
  EXPECT(
      ParseWebViewNowPlaying(
          R"({"title":"Track","artist":"Artist","album":"Album","playing":true,"durationSec":180,"positionSec":42.5,"canNext":true,"canPrevious":false})",
          &np, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(np.active && np.has_title && np.title == "Track" && np.has_playing &&
         np.playing && np.has_duration && np.duration_sec == 180.0 &&
         np.has_position && np.position_sec == 42.5 && np.has_can_next &&
         np.can_next && np.has_can_previous && !np.can_previous);
  EXPECT(ParseWebViewNowPlaying("null", &np, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(!np.active);
  EXPECT(WebViewMediaCommandJson("next") == R"({"command":"next"})");
  EXPECT(WebViewMediaCommandJson("seek", true, 42.5) ==
         R"({"command":"seek","positionSec":42.5})");
}

void TestApi73AutoplayAndBackgroundColor() {
  WebViewOptions opts;
  std::string err;

  // Defaults when omitted or null.
  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(!opts.has_autoplay_policy);
  EXPECT(opts.autoplay_policy == AutoplayPolicy::Allow);
  EXPECT(!opts.has_background_color);
  EXPECT(opts.background_color.r == 0 && opts.background_color.g == 0 &&
         opts.background_color.b == 0 && opts.background_color.a == 255);

  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":null,"backgroundColor":null})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(!opts.has_autoplay_policy);
  EXPECT(!opts.has_background_color);

  // Valid autoplayPolicy values.
  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":"allow"})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(opts.has_autoplay_policy &&
         opts.autoplay_policy == AutoplayPolicy::Allow);

  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":"user-gesture"})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(opts.has_autoplay_policy &&
         opts.autoplay_policy == AutoplayPolicy::UserGesture);

  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":"no-audio"})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(opts.has_autoplay_policy &&
         opts.autoplay_policy == AutoplayPolicy::NoAudio);

  // Invalid autoplayPolicy values and wrong types.
  for (
      const char* bad_json : {
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":"deny"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":"ALLOW"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":""})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":true})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"autoplayPolicy":1})",
      }) {
    err.clear();
    EXPECT(ParseWebViewOptions(bad_json, &opts, &err) ==
           LAUFEY_WEBVIEW_INVALID);
    EXPECT(!err.empty());
  }

  // Valid backgroundColor values: #RGB, #RRGGBB, #RRGGBBAA, uppercase,
  // transparent (case-insensitive).
  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#0af"})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(opts.has_background_color && opts.background_color.r == 0x00 &&
         opts.background_color.g == 0xaa && opts.background_color.b == 0xff &&
         opts.background_color.a == 0xff);

  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#1A2b3C"})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(opts.has_background_color && opts.background_color.r == 0x1a &&
         opts.background_color.g == 0x2b && opts.background_color.b == 0x3c &&
         opts.background_color.a == 0xff);

  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#12345680"})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(opts.has_background_color && opts.background_color.r == 0x12 &&
         opts.background_color.g == 0x34 && opts.background_color.b == 0x56 &&
         opts.background_color.a == 0x80);

  EXPECT(
      ParseWebViewOptions(
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#ABCDEF00"})",
          &opts, &err) == LAUFEY_WEBVIEW_OK);
  EXPECT(opts.has_background_color && opts.background_color.r == 0xab &&
         opts.background_color.g == 0xcd && opts.background_color.b == 0xef &&
         opts.background_color.a == 0x00);

  for (const char* transparent_val :
       {"transparent", "TRANSPARENT", "Transparent"}) {
    std::string j =
        std::string(
            R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":")") +
        transparent_val + "\"}";
    EXPECT(ParseWebViewOptions(j, &opts, &err) == LAUFEY_WEBVIEW_OK);
    EXPECT(opts.has_background_color && opts.background_color.r == 0 &&
           opts.background_color.g == 0 && opts.background_color.b == 0 &&
           opts.background_color.a == 0);
  }

  // Invalid backgroundColor strings and wrong types.
  for (
      const char* bad_json : {
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":""})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"white"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":" transparent"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"transparent "})",
          R"json({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"rgb(0,0,0)"})json",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"123456"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#12"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#1234"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#12345"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#1234567"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#123456789"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":"#ggg"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":" #112233"})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":123456})",
          R"({"url":"https://example.com","x":0,"y":0,"width":400,"height":300,"backgroundColor":false})",
      }) {
    err.clear();
    EXPECT(ParseWebViewOptions(bad_json, &opts, &err) ==
           LAUFEY_WEBVIEW_INVALID);
    EXPECT(!err.empty());
  }

  // Capability bit positions.
  EXPECT(LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY == (1u << 21));
  EXPECT(LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR == (1u << 22));
  EXPECT(LAUFEY_WEBVIEW_CAP_EX_MEDIA_PLAYBACK_SUSPENSION == (1u << 23));
  EXPECT(LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL == (1u << 24));
  EXPECT(LAUFEY_WINDOW_CAP_SHOW_INACTIVE == (1u << 31));
}

int main() {
  TestAbiNumbers();
  TestMenuSnapshotJson();
  TestAppDecidedOptions();
  TestDownloadJson();
  TestWebAuthnCapabilities();
  TestDownloadActions();
  TestDownloadPoll();
  TestDownloadPaths();
  TestPermissionJson();
  TestOptionsDefaults();
  TestOptionsAll();
  TestOptionsRefused();
  TestNumbersIgnoreTheLocale();
  TestUrlsAndPartitions();
  TestEventJson();
  TestEvalEnvelope();
  TestRegistry();
  TestStacking();
  TestHandleAdditions();
  TestKeys();
  TestKeysBeforeMenu();
  TestHeldKeys();
  TestPopupWindowOption();
  TestPopupWindowGeometry();
  TestPopupWindowJson();
  TestChromiumLinkClicks();
  TestPopupRegistry();
  TestApi69FileUrls();
  TestApi69OptionsAndParsers();
  TestApi72OptionsAndParsers();
  TestApi73AutoplayAndBackgroundColor();
  TestApi69BuildersAndBase64();
  std::printf("webview_test: ok\n");
  return 0;
}
