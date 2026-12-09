// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// laufey_fedcm.h: FedCM's browser role without an engine. The request's
// validation, URLs and the Public Suffix List's eTLD+1 (a fixed table), the
// fetch pipeline over a fake HTTP client (each step's headers, credential
// mode and Origin; redirects, CORS, size caps, same-origin endpoints, the
// well-known file, hints), the host's answers (once, only offered accounts,
// signin-needed and its one retry, the handler removed), and the random delay
// before any failure ahead of the chooser.

#include "laufey_fedcm.h"

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <utility>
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

namespace {

// --- Fixtures ----------
//
// At file scope: MSVC rejects a raw string holding \" inside a macro's
// arguments.

constexpr char kConfigUrl[] = "https://accounts.idp.example/fedcm.json";
constexpr char kWellKnownUrl[] = "https://idp.example/.well-known/web-identity";
constexpr char kAccountsUrl[] = "https://accounts.idp.example/accounts";
constexpr char kMetaUrl[] =
    "https://accounts.idp.example/meta?client_id=rp1";
constexpr char kAssertUrl[] = "https://accounts.idp.example/assert";
constexpr char kRp[] = "https://rp.example";

constexpr char kRequest[] =
    R"({"providers":[{"configURL":"https://accounts.idp.example/fedcm.json",)"
    R"("clientId":"rp1","nonce":"n1","params":"{\"a\":1}"}]})";
constexpr char kRequestLoginHint[] =
    R"({"providers":[{"configURL":"https://accounts.idp.example/fedcm.json",)"
    R"("clientId":"rp1","loginHint":"ann"}]})";
constexpr char kRequestDomainAny[] =
    R"({"providers":[{"configURL":"https://accounts.idp.example/fedcm.json",)"
    R"("clientId":"rp1","domainHint":"any"}]})";
constexpr char kRequestDomainNone[] =
    R"({"providers":[{"configURL":"https://accounts.idp.example/fedcm.json",)"
    R"("clientId":"rp1","loginHint":"zed","domainHint":"z.example"}]})";
constexpr char kRequestActive[] =
    R"({"providers":[{"configURL":"https://accounts.idp.example/fedcm.json",)"
    R"("clientId":"rp1"}],"mode":"active"})";
constexpr char kRequestSilent[] =
    R"({"providers":[{"configURL":"https://accounts.idp.example/fedcm.json",)"
    R"("clientId":"rp1"}],"mediation":"silent"})";

constexpr char kWellKnown[] =
    R"({"provider_urls":["https://accounts.idp.example/fedcm.json"]})";
constexpr char kWellKnownOther[] =
    R"({"provider_urls":["https://accounts.idp.example/other.json"]})";
constexpr char kWellKnownTwo[] =
    R"({"provider_urls":["https://accounts.idp.example/fedcm.json",)"
    R"("https://accounts.idp.example/b.json"]})";
constexpr char kWellKnownEndpoints[] =
    R"({"provider_urls":[],)"
    R"("accounts_endpoint":"https://accounts.idp.example/accounts",)"
    R"("login_url":"https://accounts.idp.example/login"})";
constexpr char kWellKnownEndpointsMismatch[] =
    R"({"accounts_endpoint":"https://accounts.idp.example/accounts2",)"
    R"("login_url":"https://accounts.idp.example/login"})";

constexpr char kConfig[] =
    R"({"accounts_endpoint":"/accounts","id_assertion_endpoint":"assert",)"
    R"("login_url":"/login","client_metadata_endpoint":"/meta",)"
    R"("branding":{"name":"IdP","background_color":"#123456",)"
    R"("icons":[{"url":"https://cdn.idp.example/i.png","size":32}]}})";
constexpr char kConfigCrossOrigin[] =
    R"({"accounts_endpoint":"https://evil.example/accounts",)"
    R"("id_assertion_endpoint":"/assert","login_url":"/login"})";
constexpr char kConfigNoLogin[] =
    R"({"accounts_endpoint":"/accounts","id_assertion_endpoint":"/assert"})";

constexpr char kAccounts[] =
    R"({"accounts":[{"id":"1","name":"Ann","email":"ann@x.example",)"
    R"("approved_clients":["rp1"],"login_hints":["ann"],)"
    R"("domain_hints":["x.example"]},)"
    R"({"id":"2","email":"bob@y.example"}]})";
constexpr char kAccountsEmpty[] = R"({"accounts":[]})";
constexpr char kAccountsUndisplayable[] = R"({"accounts":[{"id":"1"}]})";
constexpr char kAccountsDuplicate[] =
    R"({"accounts":[{"id":"1","name":"A"},{"id":"1","name":"B"}]})";

constexpr char kMeta[] =
    R"({"privacy_policy_url":"https://rp.example/p",)"
    R"("terms_of_service_url":"https://rp.example/t"})";

constexpr char kToken[] = R"({"token":"tok"})";
constexpr char kAssertError[] =
    R"({"error":{"code":"invalid_request","url":"/why"}})";
constexpr char kAssertErrorCrossSite[] =
    R"({"error":{"code":"x","url":"https://evil.example/why"}})";
constexpr char kAssertContinue[] =
    R"({"continue_on":"https://accounts.idp.example/more"})";

constexpr char kExpectedAssertionBody[] =
    "client_id=rp1&nonce=n1&account_id=1&disclosure_text_shown=false"
    "&is_auto_selected=false&params=%7B%22a%22%3A1%7D";
constexpr char kExpectedCredential[] =
    R"({"ok":true,"credential":{"token":"tok","isAutoSelected":false,)"
    R"("configURL":"https://accounts.idp.example/fedcm.json"}})";
constexpr char kExpectedChooseTail[] =
    R"(,"kind":"choose","webviewId":7,"windowId":3,"partition":"p1",)"
    R"("rp":{"origin":"https://rp.example","topOrigin":"https://rp.example"},)"
    R"("idp":{"configURL":"https://accounts.idp.example/fedcm.json",)"
    R"("origin":"https://accounts.idp.example","name":"IdP",)"
    R"("iconUrl":"https://cdn.idp.example/i.png","brandColor":"#123456",)"
    R"("termsUrl":"https://rp.example/t","privacyUrl":"https://rp.example/p"},)"
    R"("mode":"passive","context":"signin",)"
    R"("accounts":[{"id":"1","name":"Ann","email":"ann@x.example",)"
    R"("returning":true,"loginHints":["ann"],"domainHints":["x.example"]},)"
    R"({"id":"2","email":"bob@y.example","returning":false}]})";
constexpr char kExpectedIdError[] =
    R"({"ok":false,"name":"IdentityCredentialError",)"
    R"("message":"the identity provider returned an error",)"
    R"("code":"invalid_request","url":"https://accounts.idp.example/why"})";
constexpr char kExpectedLoginUrlMember[] =
    R"("loginUrl":"https://accounts.idp.example/login?login_hint=zed)"
    R"(&domain_hint=z.example","canRetry":true)";

constexpr char kAnswerAccount1[] = R"({"accountId":"1"})";
constexpr char kAnswerAccount9[] = R"({"accountId":"9"})";
constexpr char kAnswerCancel[] = R"({"cancel":true})";
constexpr char kAnswerRetry[] = R"({"retry":true})";
constexpr char kAnswerWithdrawn[] = R"({"withdrawn":true})";
constexpr char kAnswerTwo[] = R"({"accountId":"1","cancel":true})";
constexpr char kAnswerShown[] =
    R"({"accountId":"2","disclosureTextShown":true})";

// A few Public Suffix List rules, with its "*" rule (any single label).
bool FakePublicSuffix(const std::string& domain) {
  if (domain.find('.') == std::string::npos)
    return true;
  return domain == "co.uk" || domain == "github.io";
}

// --- The fake engine --------------------------------------------------------

struct FakeHttp : FedcmHttp {
  struct Sent {
    FedcmHttpRequest request;
    FedcmFetchDone done;
  };
  std::vector<Sent> sent;
  std::map<std::string, FedcmHttpResponse> replies;  // by URL
  std::function<void(std::function<void()>)> post;

  void Fetch(const FedcmHttpRequest& request, FedcmFetchDone done) override {
    sent.push_back({request, done});
    auto it = replies.find(request.url);
    if (it == replies.end())
      return;  // never answers (the timeout's test)
    FedcmHttpResponse reply = it->second;
    post([done, reply] { done(reply); });
  }
};

struct World {
  std::shared_ptr<FakeHttp> http = std::make_shared<FakeHttp>();
  uint64_t now = 0;
  uint64_t seq = 0;
  struct Task {
    uint64_t due, seq;
    std::function<void()> fn;
  };
  std::vector<Task> tasks;
  uint32_t random_value = 2500;

  World() {
    http->post = [this](std::function<void()> fn) {
      tasks.push_back({now, ++seq, std::move(fn)});
    };
  }

  FedcmEnv Env() {
    FedcmEnv env;
    env.http = http;
    env.post_delayed = [this](uint32_t ms, std::function<void()> fn) {
      tasks.push_back({now + ms, ++seq, std::move(fn)});
    };
    env.random = [this] { return random_value; };
    env.is_public = FakePublicSuffix;
    return env;
  }

  // Runs every task due by now (and those they post), in order.
  void Run() {
    for (;;) {
      size_t best = tasks.size();
      for (size_t i = 0; i < tasks.size(); ++i) {
        if (tasks[i].due > now)
          continue;
        if (best == tasks.size() || tasks[i].due < tasks[best].due ||
            (tasks[i].due == tasks[best].due &&
             tasks[i].seq < tasks[best].seq))
          best = i;
      }
      if (best == tasks.size())
        return;
      auto fn = std::move(tasks[best].fn);
      tasks.erase(tasks.begin() + static_cast<std::ptrdiff_t>(best));
      fn();
    }
  }

  void Advance(uint64_t ms) {
    uint64_t until = now + ms;
    while (now < until) {
      ++now;
      Run();
    }
  }

  void Reply(const std::string& url, const std::string& body, int status = 200,
             const char* type = "application/json") {
    FedcmHttpResponse r;
    r.result = FedcmHttpResponse::Result::kOk;
    r.status = status;
    if (type)
      r.headers.emplace_back("Content-Type", type);
    r.body = body;
    http->replies[url] = r;
  }

  void ReplyAssertion(const std::string& body, const char* acao = kRp,
                      const char* acac = "true", int status = 200) {
    Reply(kAssertUrl, body, status);
    auto& r = http->replies[kAssertUrl];
    if (acao)
      r.headers.emplace_back("access-control-allow-origin", acao);
    if (acac)
      r.headers.emplace_back("Access-Control-Allow-Credentials", acac);
  }

  // The standard IdP: every step answers.
  void StandardIdp() {
    Reply(kWellKnownUrl, kWellKnown);
    Reply(kConfigUrl, kConfig);
    Reply(kAccountsUrl, kAccounts);
    Reply(kMetaUrl, kMeta);
    ReplyAssertion(kToken);
  }

  const FedcmHttpRequest* Sent(const std::string& url_prefix) const {
    for (const auto& s : http->sent) {
      if (s.request.url.compare(0, url_prefix.size(), url_prefix) == 0)
        return &s.request;
    }
    return nullptr;
  }
};

std::string HeaderOf(const FedcmHttpRequest& r, const std::string& name,
                     bool* present) {
  *present = false;
  for (const auto& [k, v] : r.headers) {
    std::string lk;
    for (char c : k)
      lk.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (lk == name) {
      *present = true;
      return v;
    }
  }
  return "";
}

// Every IdP request: webidentity, JSON, no Referer, no redirects, the caps.
void ExpectCommon(const FedcmHttpRequest& r) {
  bool p = false;
  EXPECT(HeaderOf(r, "sec-fetch-dest", &p) == "webidentity" && p);
  EXPECT(HeaderOf(r, "accept", &p) == "application/json" && p);
  HeaderOf(r, "referer", &p);
  EXPECT(!p);
  HeaderOf(r, "cookie", &p);
  EXPECT(!p);  // the engine adds cookies, never the core
  EXPECT(!r.follow_redirects);
  EXPECT(r.timeout_ms == 10000);
  EXPECT(r.max_body_bytes == 1048576);
}

bool HasOrigin(const FedcmHttpRequest& r, std::string* value) {
  bool p = false;
  *value = HeaderOf(r, "origin", &p);
  return p;
}

// --- The host ----------------------------------------------------------------

struct HostEvent {
  uint32_t kind;
  std::string json;
};
std::vector<HostEvent> g_events;

void Handler(void*, uint32_t kind, const char* json) {
  g_events.push_back({kind, json});
}

uint64_t IdOf(const std::string& json) {
  return std::strtoull(json.c_str() + 6, nullptr, 10);  // {"id":
}

uint64_t LastRequestId() {
  for (size_t i = g_events.size(); i-- > 0;) {
    if (g_events[i].kind == LAUFEY_FEDCM_EVENT_REQUEST)
      return IdOf(g_events[i].json);
  }
  return 0;
}

const std::string& LastRequestJson() {
  for (size_t i = g_events.size(); i-- > 0;) {
    if (g_events[i].kind == LAUFEY_FEDCM_EVENT_REQUEST)
      return g_events[i].json;
  }
  static const std::string kNone;
  return kNone;
}

bool Has(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

FedcmCaller Rp() {
  FedcmCaller c;
  c.origin = kRp;
  c.top_origin = kRp;
  c.top_frame = true;
  c.user_activation = true;
  c.window_id = 3;
  c.webview_id = 7;
  c.partition = "p1";
  return c;
}

struct Outcome {
  int calls = 0;
  std::string json;
};

FedcmDone Into(Outcome* o) {
  return [o](const std::string& json) {
    ++o->calls;
    o->json = json;
  };
}

bool IsError(const Outcome& o, const char* name) {
  return o.calls == 1 &&
         Has(o.json, std::string("\"name\":\"") + name + "\"") &&
         Has(o.json, "\"ok\":false");
}

// --- Tests -------------------------------------------------------------------

void TestUrls() {
  FedcmUrl u;
  EXPECT(ParseFedcmUrl("HTTPS://Accounts.IdP.example:443/a/./b/../c?x=1#f",
                       nullptr, false, &u));
  EXPECT(u.Spec() == "https://accounts.idp.example/a/c?x=1");
  EXPECT(u.Origin() == "https://accounts.idp.example");
  EXPECT(ParseFedcmUrl("https://idp.example:8443", nullptr, false, &u));
  EXPECT(u.Spec() == "https://idp.example:8443/");
  FedcmUrl base;
  EXPECT(ParseFedcmUrl(kConfigUrl, nullptr, false, &base));
  EXPECT(ParseFedcmUrl("/accounts", &base, false, &u) &&
         u.Spec() == kAccountsUrl);
  EXPECT(ParseFedcmUrl("assert", &base, false, &u) && u.Spec() == kAssertUrl);
  EXPECT(ParseFedcmUrl("//other.example/x", &base, false, &u) &&
         u.Spec() == "https://other.example/x");
  EXPECT(ParseFedcmUrl("?q", &base, false, &u) &&
         u.Spec() == "https://accounts.idp.example/fedcm.json?q");
  for (const char* bad :
       {"", "http://idp.example/", "ftp://idp.example/",
        "https://user@idp.example/", "https://idp.example/a b",
        "https://idp.example/a\\b", "https://-bad.example/",
        "https://idp.example:99999/", "https://idp..example/",
        "javascript:alert(1)", "https://idp.example/\xc3\xa9", "/relative"}) {
    EXPECT(!ParseFedcmUrl(bad, nullptr, false, &u));
  }
  // http only on loopback, only when allowed (the e2e fixture).
  EXPECT(!ParseFedcmUrl("http://127.0.0.1:8080/c", nullptr, false, &u));
  EXPECT(ParseFedcmUrl("http://127.0.0.1:8080/c", nullptr, true, &u));
  EXPECT(ParseFedcmUrl("http://idp.localhost/c", nullptr, true, &u));
  EXPECT(!ParseFedcmUrl("http://idp.example/c", nullptr, true, &u));

  // eTLD+1 from the Public Suffix List function.
  EXPECT(FedcmRegistrableDomain("accounts.idp.example", FakePublicSuffix) ==
         "idp.example");
  EXPECT(FedcmRegistrableDomain("a.b.example.co.uk", FakePublicSuffix) ==
         "example.co.uk");
  EXPECT(FedcmRegistrableDomain("me.github.io", FakePublicSuffix) ==
         "me.github.io");
  EXPECT(FedcmRegistrableDomain("github.io", FakePublicSuffix).empty());
  EXPECT(FedcmRegistrableDomain("com", FakePublicSuffix).empty());
  EXPECT(FedcmRegistrableDomain("127.0.0.1", FakePublicSuffix).empty());
  EXPECT(FedcmRegistrableDomain("idp.example", nullptr).empty());
  EXPECT(FedcmSameSite("https://www.idp.example",
                       "https://accounts.idp.example", FakePublicSuffix));
  EXPECT(!FedcmSameSite("https://a.github.io", "https://b.github.io",
                        FakePublicSuffix));
  EXPECT(!FedcmSameSite("https://rp.example", "https://idp.example",
                        FakePublicSuffix));

  EXPECT(IsFedcmJsonMimeType("application/json; charset=utf-8"));
  EXPECT(IsFedcmJsonMimeType("Text/JSON"));
  EXPECT(IsFedcmJsonMimeType("application/ld+json"));
  EXPECT(!IsFedcmJsonMimeType("text/html"));
  EXPECT(!IsFedcmJsonMimeType("application/jsonp"));
  EXPECT(!IsFedcmJsonMimeType("+json"));
  EXPECT(FedcmFormEncode("a b&c=d/\xc3\xa9") == "a+b%26c%3Dd%2F%C3%A9");
}

void TestRequestValidation() {
  FedcmRequest r;
  std::string why;
  EXPECT(ParseFedcmRequest(kRequest, false, &r, &why) == FedcmError::kNone);
  EXPECT(r.config_url.Spec() == kConfigUrl && r.client_id == "rp1" &&
         r.has_nonce && r.nonce == "n1" && r.has_params &&
         r.params_json == "{\"a\":1}" && r.mode == "passive" &&
         r.context == "signin");
  std::string long_string(257, 'x');
  std::string long_params(4097, ' ');
  struct Case {
    std::string json;
    FedcmError error;
  };
  std::vector<Case> cases = {
      {"[]", FedcmError::kType},
      {"{}", FedcmError::kType},
      {R"({"providers":[]})", FedcmError::kType},
      {R"({"providers":[1]})", FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x"},)"
       R"({"configURL":"https://b.example/c","clientId":"y"}]})",
       FedcmError::kNotSupported},
      {R"({"providers":[{"configURL":"http://a.example/c","clientId":"x"}]})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":""}]})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c"}]})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x",)"
       R"("nonce":")" + long_string + R"("}]})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x",)"
       R"("loginHint":7}]})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x",)"
       R"("params":"not json"}]})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x",)"
       R"("params":")" + long_params + R"(1"}]})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x"}],)"
       R"("mode":"popup"})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x"}],)"
       R"("context":"login"})",
       FedcmError::kType},
      {R"({"providers":[{"configURL":"https://a.example/c","clientId":"x"}],)"
       R"("mediation":"conditional"})",
       FedcmError::kNotSupported},
      {std::string(kFedcmMaxRequestBytes + 1, ' '), FedcmError::kType},
  };
  for (const auto& c : cases) {
    FedcmRequest scratch;
    EXPECT(ParseFedcmRequest(c.json, false, &scratch, &why) == c.error);
  }
  EXPECT(ParseFedcmRequest(kRequestActive, false, &r, &why) ==
         FedcmError::kNone);
  EXPECT(r.mode == "active");

  // The caller: the engine's origin.
  FedcmCaller c = Rp();
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNone);
  c.user_activation = false;
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNotAllowed);
  EXPECT(ParseFedcmRequest(kRequest, false, &r, &why) == FedcmError::kNone);
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNone);  // passive
  c.origin = "null";
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNotAllowed);
  c.origin = "http://rp.example";
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNotAllowed);
  c.origin = "http://localhost:3000";
  c.top_origin = c.origin;
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNone);
  c = Rp();
  c.top_frame = false;
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNone);  // same origin
  c.top_origin = "https://top.example";
  EXPECT(CheckFedcmCaller(c, r, &why) == FedcmError::kNotAllowed);
}

void TestHappyPath() {
  World w;
  w.StandardIdp();
  FedcmView view(w.Env());
  Outcome o;
  view.Request(Rp(), kRequest, Into(&o));
  EXPECT(o.calls == 0 && view.HasPendingRequest());
  w.Run();

  // Well-known: uncredentialed, no Origin, at the eTLD+1.
  const FedcmHttpRequest* wk = w.Sent(kWellKnownUrl);
  EXPECT(wk && wk->method == "GET" && !wk->credentialed);
  ExpectCommon(*wk);
  std::string origin;
  EXPECT(!HasOrigin(*wk, &origin));
  // Config: uncredentialed, no Origin.
  const FedcmHttpRequest* config = w.Sent(kConfigUrl);
  EXPECT(config && config->method == "GET" && !config->credentialed);
  ExpectCommon(*config);
  EXPECT(!HasOrigin(*config, &origin));
  // Accounts: credentialed, no Origin, no client id anywhere.
  const FedcmHttpRequest* accounts = w.Sent(kAccountsUrl);
  EXPECT(accounts && accounts->method == "GET" && accounts->credentialed);
  ExpectCommon(*accounts);
  EXPECT(!HasOrigin(*accounts, &origin));
  EXPECT(!Has(accounts->url, "rp1") && accounts->body.empty());
  // Client metadata: uncredentialed, Origin = RP, ?client_id= (same-site
  // with the top frame: no top_level_origin).
  const FedcmHttpRequest* meta = w.Sent("https://accounts.idp.example/meta");
  EXPECT(meta && meta->url == kMetaUrl && !meta->credentialed);
  ExpectCommon(*meta);
  EXPECT(HasOrigin(*meta, &origin) && origin == kRp);
  // Order: well-known, config, accounts, metadata; nothing else yet.
  EXPECT(w.http->sent.size() == 4);
  EXPECT(w.http->sent[0].request.url == kWellKnownUrl);
  EXPECT(w.http->sent[2].request.url == kAccountsUrl);

  // The chooser.
  EXPECT(g_events.size() >= 1);
  const std::string& event = LastRequestJson();
  uint64_t id = LastRequestId();
  EXPECT(id != 0);
  EXPECT(event.substr(event.find(',')) == kExpectedChooseTail);
  EXPECT(o.calls == 0);

  EXPECT(RespondFedcm(id, kAnswerAccount1) == LAUFEY_WEBVIEW_OK);
  // Answered once only.
  EXPECT(RespondFedcm(id, kAnswerAccount1) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(PendingFedcmHostRequestsForTesting() == 0);
  w.Run();

  // ID assertion: POST, credentialed, Origin = RP, form body.
  const FedcmHttpRequest* assertion = w.Sent(kAssertUrl);
  EXPECT(assertion && assertion->method == "POST" && assertion->credentialed);
  ExpectCommon(*assertion);
  EXPECT(HasOrigin(*assertion, &origin) && origin == kRp);
  bool p = false;
  EXPECT(HeaderOf(*assertion, "content-type", &p) ==
             "application/x-www-form-urlencoded" &&
         p);
  EXPECT(assertion->body == kExpectedAssertionBody);
  EXPECT(o.calls == 1 && o.json == kExpectedCredential);
  EXPECT(!view.HasPendingRequest());
}

// Runs the standard IdP up to the chooser; returns its request id.
uint64_t ToChooser(World* w, FedcmView* view, Outcome* o,
                   const char* request = kRequest) {
  view->Request(Rp(), request, Into(o));
  w->Run();
  return LastRequestId();
}

void TestAnswers() {
  {
    // An account the chooser didn't offer, malformed answers, retry on a
    // chooser: refused and still pending; then a cancel.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o);
    EXPECT(RespondFedcm(id, kAnswerAccount9) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id, kAnswerRetry) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id, kAnswerTwo) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id, kAnswerWithdrawn) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id, "[]") == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id, nullptr) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id + 1000, kAnswerAccount1) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(PendingFedcmHostRequestsForTesting() == 1);
    EXPECT(RespondFedcm(id, kAnswerCancel) == LAUFEY_WEBVIEW_OK);
    w.Run();
    EXPECT(IsError(o, "NotAllowedError"));
    EXPECT(!w.Sent(kAssertUrl));
  }
  {
    // disclosureTextShown reaches the body.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o);
    EXPECT(RespondFedcm(id, kAnswerShown) == LAUFEY_WEBVIEW_OK);
    w.Run();
    const FedcmHttpRequest* a = w.Sent(kAssertUrl);
    EXPECT(a && Has(a->body, "account_id=2&disclosure_text_shown=true"));
  }
  {
    // ParseFedcmAnswer directly.
    std::vector<std::string> ids = {"1", "2"};
    EXPECT(ParseFedcmAnswer(kAnswerAccount1, false, ids).kind ==
           FedcmAnswer::Kind::kAccount);
    EXPECT(ParseFedcmAnswer(kAnswerAccount1, true, ids).kind ==
           FedcmAnswer::Kind::kInvalid);
    EXPECT(ParseFedcmAnswer(kAnswerRetry, true, ids).kind ==
           FedcmAnswer::Kind::kRetry);
    EXPECT(ParseFedcmAnswer(kAnswerCancel, true, ids).kind ==
           FedcmAnswer::Kind::kCancel);
    EXPECT(ParseFedcmAnswer(kFedcmWithdrawnAnswer, false, ids).kind ==
           FedcmAnswer::Kind::kWithdrawn);
    EXPECT(ParseFedcmAnswer(R"({"cancel":false})", false, ids).kind ==
           FedcmAnswer::Kind::kInvalid);
  }
}

// A failure before the chooser: NetworkError, only after the random delay.
void ExpectDelayedNetworkError(World* w, const Outcome& o) {
  w->Run();
  EXPECT(o.calls == 0);
  w->Advance(w->random_value - 1);
  EXPECT(o.calls == 0);
  w->Advance(1);
  EXPECT(IsError(o, "NetworkError"));
}

void TestFailuresBeforeTheChooser() {
  size_t events_before = g_events.size();
  // Each case changes the standard IdP; the page sees the same thing.
  std::vector<std::function<void(World*)>> breakages = {
      // A redirect, as a status or as the client's refusal.
      [](World* w) { w->Reply(kWellKnownUrl, "", 302, nullptr); },
      [](World* w) {
        w->http->replies[kConfigUrl].result =
            FedcmHttpResponse::Result::kRedirect;
      },
      // Too large, either way.
      [](World* w) {
        w->Reply(kConfigUrl, std::string(kFedcmMaxResponseBytes + 1, ' '));
      },
      [](World* w) {
        w->http->replies[kAccountsUrl].result =
            FedcmHttpResponse::Result::kTooLarge;
      },
      // Not JSON.
      [](World* w) { w->Reply(kConfigUrl, kConfig, 200, "text/html"); },
      [](World* w) { w->Reply(kConfigUrl, kConfig, 200, nullptr); },
      [](World* w) { w->Reply(kAccountsUrl, "{", 200); },
      // A failed status.
      [](World* w) { w->Reply(kAccountsUrl, kAccounts, 500); },
      // The well-known file doesn't list the config.
      [](World* w) { w->Reply(kWellKnownUrl, kWellKnownOther); },
      [](World* w) { w->Reply(kWellKnownUrl, kWellKnownTwo); },
      [](World* w) { w->Reply(kWellKnownUrl, kWellKnownEndpointsMismatch); },
      // Endpoints: same-origin with the config, all required present.
      [](World* w) { w->Reply(kConfigUrl, kConfigCrossOrigin); },
      [](World* w) { w->Reply(kConfigUrl, kConfigNoLogin); },
      // Accounts nobody can show, or two with one id.
      [](World* w) { w->Reply(kAccountsUrl, kAccountsUndisplayable); },
      [](World* w) { w->Reply(kAccountsUrl, kAccountsDuplicate); },
      // A network error.
      [](World* w) {
        w->http->replies[kConfigUrl].result =
            FedcmHttpResponse::Result::kNetworkError;
      },
  };
  for (size_t i = 0; i < breakages.size(); ++i) {
    World w;
    w.StandardIdp();
    w.random_value = static_cast<uint32_t>(1000 + i * 37);
    breakages[i](&w);
    FedcmView view(w.Env());
    Outcome o;
    view.Request(Rp(), kRequest, Into(&o));
    ExpectDelayedNetworkError(&w, o);
    EXPECT(!w.Sent(kAssertUrl));
    EXPECT(!view.HasPendingRequest());
  }
  // The host was never asked.
  EXPECT(g_events.size() == events_before);

  {
    // The cross-origin endpoint is never fetched.
    World w;
    w.StandardIdp();
    w.Reply(kConfigUrl, kConfigCrossOrigin);
    FedcmView view(w.Env());
    Outcome o;
    view.Request(Rp(), kRequest, Into(&o));
    ExpectDelayedNetworkError(&w, o);
    EXPECT(!w.Sent("https://evil.example"));
    EXPECT(!w.Sent(kAccountsUrl));
  }
  {
    // A request that never answers: the core's own 10 s deadline.
    World w;
    w.StandardIdp();
    w.http->replies.erase(kConfigUrl);
    FedcmView view(w.Env());
    Outcome o;
    view.Request(Rp(), kRequest, Into(&o));
    w.Run();
    w.Advance(kFedcmFetchTimeoutMs - 1);
    EXPECT(o.calls == 0 && !w.Sent(kAccountsUrl));
    w.Advance(1);  // timed out: now the delay
    ExpectDelayedNetworkError(&w, o);
    // A late answer changes nothing.
    w.http->sent.back().done(FedcmHttpResponse());
    w.Run();
    EXPECT(o.calls == 1);
  }
  {
    // mediation "silent": phase 1 never re-authenticates on its own.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    view.Request(Rp(), kRequestSilent, Into(&o));
    ExpectDelayedNetworkError(&w, o);
    EXPECT(w.http->sent.empty());
  }
  {
    // The delay is the random source's, within [min, max].
    World w;
    w.StandardIdp();
    w.Reply(kWellKnownUrl, "", 404);
    w.random_value = 4000000000u;
    FedcmView view(w.Env());
    Outcome o;
    view.Request(Rp(), kRequest, Into(&o));
    w.Run();
    uint32_t expected =
        kFedcmMinRejectionDelayMs +
        4000000000u %
            (kFedcmMaxRejectionDelayMs - kFedcmMinRejectionDelayMs + 1);
    w.Advance(expected - 1);
    EXPECT(o.calls == 0);
    w.Advance(1);
    EXPECT(IsError(o, "NetworkError"));
  }
}

void TestWellKnown() {
  {
    // The accounts_endpoint + login_url form (current spec).
    World w;
    w.StandardIdp();
    w.Reply(kWellKnownUrl, kWellKnownEndpoints);
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o);
    EXPECT(id != 0 && o.calls == 0 && w.Sent(kAccountsUrl));
    EXPECT(RespondFedcm(id, kAnswerCancel) == LAUFEY_WEBVIEW_OK);
    w.Run();
  }
  {
    // A same-site RP skips the well-known file.
    World w;
    w.StandardIdp();
    w.http->replies.erase(kWellKnownUrl);
    FedcmView view(w.Env());
    Outcome o;
    FedcmCaller c = Rp();
    c.origin = "https://www.idp.example";
    c.top_origin = c.origin;
    view.Request(c, kRequest, Into(&o));
    w.Run();
    EXPECT(!w.Sent(kWellKnownUrl));
    EXPECT(w.http->sent[0].request.url == kConfigUrl);
    uint64_t id = LastRequestId();
    EXPECT(id != 0 && o.calls == 0);
    EXPECT(RespondFedcm(id, kAnswerCancel) == LAUFEY_WEBVIEW_OK);
    w.Run();
  }
}

void TestHints() {
  {
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o, kRequestLoginHint);
    const std::string& e = LastRequestJson();
    EXPECT(Has(e, "\"id\":\"1\"") && !Has(e, "\"id\":\"2\""));
    // Account 2 was filtered out: not answerable.
    EXPECT(RespondFedcm(id, R"({"accountId":"2"})") == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id, kAnswerCancel) == LAUFEY_WEBVIEW_OK);
    w.Run();
  }
  {
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o, kRequestDomainAny);
    const std::string& e = LastRequestJson();
    EXPECT(Has(e, "\"id\":\"1\"") && !Has(e, "\"id\":\"2\""));
    EXPECT(RespondFedcm(id, kAnswerCancel) == LAUFEY_WEBVIEW_OK);
    w.Run();
  }
}

void TestSigninNeeded() {
  {
    // Nobody matches the hints: signin-needed with the login URL, no
    // client metadata fetched; a retry refetches the accounts once.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o, kRequestDomainNone);
    const std::string& e = LastRequestJson();
    EXPECT(Has(e, "\"kind\":\"signin-needed\""));
    EXPECT(Has(e, kExpectedLoginUrlMember));
    EXPECT(!Has(e, "\"accounts\""));
    EXPECT(!w.Sent("https://accounts.idp.example/meta"));
    EXPECT(RespondFedcm(id, kAnswerAccount1) == LAUFEY_WEBVIEW_INVALID);
    size_t sent = w.http->sent.size();
    // The user signs in: now an account matches.
    w.Reply(kAccountsUrl,
            R"({"accounts":[{"id":"3","name":"Zed","login_hints":["zed"],)"
            R"("domain_hints":["z.example"]}]})");
    EXPECT(RespondFedcm(id, kAnswerRetry) == LAUFEY_WEBVIEW_OK);
    w.Run();
    EXPECT(w.http->sent.size() > sent);
    EXPECT(w.http->sent[sent].request.url == kAccountsUrl &&
           w.http->sent[sent].request.credentialed);
    uint64_t id2 = LastRequestId();
    EXPECT(id2 != id && Has(LastRequestJson(), "\"kind\":\"choose\""));
    EXPECT(RespondFedcm(id2, R"({"accountId":"3"})") == LAUFEY_WEBVIEW_OK);
    w.Run();
    EXPECT(o.calls == 1 && o.json == kExpectedCredential);
  }
  {
    // Still nobody after the retry: one more signin-needed, which takes
    // only a cancel.
    World w;
    w.StandardIdp();
    w.Reply(kAccountsUrl, kAccountsEmpty);
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o);
    EXPECT(Has(LastRequestJson(), "\"canRetry\":true"));
    EXPECT(RespondFedcm(id, kAnswerRetry) == LAUFEY_WEBVIEW_OK);
    w.Run();
    uint64_t id2 = LastRequestId();
    EXPECT(id2 != id && Has(LastRequestJson(), "\"kind\":\"signin-needed\""));
    EXPECT(Has(LastRequestJson(), "\"canRetry\":false"));
    EXPECT(RespondFedcm(id2, kAnswerRetry) == LAUFEY_WEBVIEW_INVALID);
    EXPECT(RespondFedcm(id2, kAnswerCancel) == LAUFEY_WEBVIEW_OK);
    w.Run();
    EXPECT(IsError(o, "NotAllowedError"));
  }
}

void TestAssertion() {
  struct Case {
    std::function<void(World*)> setup;
    const char* error;  // nullptr: kExpectedIdError
  };
  std::vector<Case> cases = {
      // CORS: "*", another origin, no credentials flag, none at all.
      {[](World* w) { w->ReplyAssertion(kToken, "*"); }, "NetworkError"},
      {[](World* w) { w->ReplyAssertion(kToken, "https://other.example"); },
       "NetworkError"},
      {[](World* w) { w->ReplyAssertion(kToken, kRp, nullptr); },
       "NetworkError"},
      {[](World* w) { w->ReplyAssertion(kToken, kRp, "TRUE"); },
       "NetworkError"},
      {[](World* w) { w->ReplyAssertion(kToken, nullptr, nullptr); },
       "NetworkError"},
      // Redirect refused.
      {[](World* w) { w->ReplyAssertion(kToken, kRp, "true", 307); },
       "NetworkError"},
      // continue_on is phase 2; an empty token is no token.
      {[](World* w) { w->ReplyAssertion(kAssertContinue); }, "NetworkError"},
      {[](World* w) { w->ReplyAssertion(R"({"token":""})"); }, "NetworkError"},
      // The IdP's error.
      {[](World* w) { w->ReplyAssertion(kAssertError, kRp, "true", 400); },
       nullptr},
  };
  for (const auto& c : cases) {
    World w;
    w.StandardIdp();
    c.setup(&w);
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o);
    EXPECT(RespondFedcm(id, kAnswerAccount1) == LAUFEY_WEBVIEW_OK);
    w.Run();
    // After the chooser: no delay.
    if (c.error)
      EXPECT(IsError(o, c.error));
    else
      EXPECT(o.calls == 1 && o.json == kExpectedIdError);
  }
  {
    // An error URL on another site is dropped; a 5xx is server_error.
    World w;
    w.StandardIdp();
    w.ReplyAssertion(kAssertErrorCrossSite);
    FedcmView view(w.Env());
    Outcome o;
    EXPECT(RespondFedcm(ToChooser(&w, &view, &o), kAnswerAccount1) ==
           LAUFEY_WEBVIEW_OK);
    w.Run();
    EXPECT(IsError(o, "IdentityCredentialError"));
    EXPECT(Has(o.json, "\"url\":\"\"") && Has(o.json, "\"code\":\"x\""));

    World w2;
    w2.StandardIdp();
    w2.ReplyAssertion("oops", kRp, "true", 503);
    FedcmView view2(w2.Env());
    Outcome o2;
    EXPECT(RespondFedcm(ToChooser(&w2, &view2, &o2), kAnswerAccount1) ==
           LAUFEY_WEBVIEW_OK);
    w2.Run();
    EXPECT(IsError(o2, "IdentityCredentialError") &&
           Has(o2.json, "\"code\":\"server_error\""));
  }
}

void TestLifecycle() {
  {
    // One pending request per view.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o1, o2;
    view.Request(Rp(), kRequest, Into(&o1));
    view.Request(Rp(), kRequest, Into(&o2));
    EXPECT(o1.calls == 0 && IsError(o2, "NotAllowedError"));
    w.Run();
    EXPECT(RespondFedcm(LastRequestId(), kAnswerCancel) == LAUFEY_WEBVIEW_OK);
    w.Run();
    EXPECT(IsError(o1, "NotAllowedError"));
    // A new one may start now.
    Outcome o3;
    view.Request(Rp(), kRequest, Into(&o3));
    EXPECT(view.HasPendingRequest());
    view.Close();
    EXPECT(IsError(o3, "NotAllowedError"));
  }
  {
    // The view closes while the host chooses: NotAllowedError and a CANCEL.
    World w;
    w.StandardIdp();
    auto view = std::make_unique<FedcmView>(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, view.get(), &o);
    size_t before = g_events.size();
    view.reset();
    EXPECT(IsError(o, "NotAllowedError"));
    EXPECT(g_events.size() == before + 1 &&
           g_events.back().kind == LAUFEY_FEDCM_EVENT_CANCEL &&
           IdOf(g_events.back().json) == id);
    EXPECT(RespondFedcm(id, kAnswerAccount1) == LAUFEY_WEBVIEW_INVALID);
    w.Run();
    EXPECT(o.calls == 1);
  }
  {
    // The page aborts: AbortError, a CANCEL, no assertion.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o);
    view.AbortPending(FedcmError::kAbort, "aborted");
    EXPECT(IsError(o, "AbortError"));
    EXPECT(g_events.back().kind == LAUFEY_FEDCM_EVENT_CANCEL &&
           IdOf(g_events.back().json) == id);
    EXPECT(PendingFedcmHostRequestsForTesting() == 0);
    EXPECT(!view.HasPendingRequest());
  }
  {
    // Aborted during a fetch: the late response is ignored.
    World w;
    w.StandardIdp();
    w.http->replies.erase(kConfigUrl);
    FedcmView view(w.Env());
    Outcome o;
    view.Request(Rp(), kRequest, Into(&o));
    w.Run();
    view.AbortPending(FedcmError::kAbort, "aborted");
    EXPECT(IsError(o, "AbortError"));
    FedcmHttpResponse late;
    late.result = FedcmHttpResponse::Result::kOk;
    late.status = 200;
    late.headers.emplace_back("Content-Type", "application/json");
    late.body = kConfig;
    w.http->sent.back().done(late);
    w.Advance(kFedcmFetchTimeoutMs + kFedcmMaxRejectionDelayMs + 1);
    EXPECT(o.calls == 1 && !w.Sent(kAccountsUrl));
  }
  {
    // The handler removed while the host chooses: NotAllowedError.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o;
    uint64_t id = ToChooser(&w, &view, &o);
    SetFedcmHandler(nullptr, nullptr);
    EXPECT(PendingFedcmHostRequestsForTesting() == 0);
    w.Run();
    EXPECT(IsError(o, "NotAllowedError"));
    EXPECT(RespondFedcm(id, kAnswerAccount1) == LAUFEY_WEBVIEW_INVALID);
    // Without a handler nothing is fetched.
    Outcome o2;
    size_t sent = w.http->sent.size();
    view.Request(Rp(), kRequest, Into(&o2));
    EXPECT(IsError(o2, "NotAllowedError") && w.http->sent.size() == sent);
    SetFedcmHandler(Handler, nullptr);
  }
  {
    // A caller or request that fails the checks: rejected at once, nothing
    // fetched.
    World w;
    w.StandardIdp();
    FedcmView view(w.Env());
    Outcome o1, o2, o3;
    FedcmCaller c = Rp();
    c.top_frame = false;
    c.top_origin = "https://top.example";
    view.Request(c, kRequest, Into(&o1));
    EXPECT(IsError(o1, "NotAllowedError"));
    c = Rp();
    c.user_activation = false;
    view.Request(c, kRequestActive, Into(&o2));
    EXPECT(IsError(o2, "NotAllowedError"));
    view.Request(Rp(), "{}", Into(&o3));
    EXPECT(IsError(o3, "TypeError"));
    EXPECT(w.http->sent.empty());
  }
  {
    // An environment missing a piece fails closed.
    World w;
    FedcmEnv env = w.Env();
    env.is_public = nullptr;
    FedcmView view(env);
    Outcome o;
    view.Request(Rp(), kRequest, Into(&o));
    EXPECT(IsError(o, "NotAllowedError") && w.http->sent.empty());
  }
}

// The glue's message, at file scope (\" in raw strings).
constexpr char kGlueGet[] =
    R"({"op":"get","id":5,"origin":"https://rp.example",)"
    R"("userActivation":false,"request":"{\"providers\":[{\"configURL\":)"
    R"(\"https://accounts.idp.example/fedcm.json\",\"clientId\":\"rp1\"}]}"})";
constexpr char kGlueGetActive[] =
    R"({"op":"get","id":6,"origin":"https://rp.example",)"
    R"("userActivation":true,"request":"{\"providers\":[{\"configURL\":)"
    R"(\"https://accounts.idp.example/fedcm.json\",\"clientId\":\"rp1\"}],)"
    R"(\"mode\":\"active\"}"})";
constexpr char kGlueGetInactive[] =
    R"({"op":"get","id":7,"origin":"https://rp.example",)"
    R"("userActivation":false,"request":"{\"providers\":[{\"configURL\":)"
    R"(\"https://accounts.idp.example/fedcm.json\",\"clientId\":\"rp1\"}],)"
    R"(\"mode\":\"active\"}"})";
constexpr char kGlueAbort5[] =
    R"({"op":"abort","id":5,"origin":"https://rp.example"})";
constexpr char kGlueAbort9[] =
    R"({"op":"abort","id":9,"origin":"https://rp.example"})";

void TestPageMessages() {
  FedcmPageMessage m;
  EXPECT(ParseFedcmPageMessage(kGlueGet, &m));
  EXPECT(m.op == "get" && m.id == 5 && m.origin == kRp && !m.user_activation);
  EXPECT(Has(m.request_json, "\"clientId\":\"rp1\""));
  EXPECT(ParseFedcmPageMessage(kGlueAbort5, &m) && m.op == "abort");
  for (const char* bad :
       {"", "[]", R"({"op":"create","id":1,"origin":"x"})",
        R"({"op":"get","id":1,"origin":"x"})", R"({"op":"abort","id":-1,)"
                                                R"("origin":"x"})",
        R"({"op":"abort","id":1})",
        R"({"op":"abort","id":1,"origin":"x","userActivation":1})"}) {
    FedcmPageMessage scratch;
    EXPECT(!ParseFedcmPageMessage(bad, &scratch));
  }

  World w;
  w.StandardIdp();
  FedcmView view(w.Env());
  FedcmCaller frame;
  frame.window_id = 3;
  frame.webview_id = 7;
  frame.partition = "p1";
  // The engine's origin must be the glue's, and not opaque.
  Outcome o1, o2;
  view.HandlePageMessage(kGlueGet, "https://other.example", frame, Into(&o1));
  EXPECT(IsError(o1, "NotAllowedError"));
  view.HandlePageMessage(kGlueGet, "null", frame, Into(&o2));
  EXPECT(IsError(o2, "NotAllowedError"));
  EXPECT(w.http->sent.empty());
  // Activation comes from the glue's message (read in its world).
  Outcome o3;
  view.HandlePageMessage(kGlueGetInactive, kRp, frame, Into(&o3));
  EXPECT(IsError(o3, "NotAllowedError"));
  Outcome o4;
  view.HandlePageMessage(kGlueGetActive, kRp, frame, Into(&o4));
  EXPECT(view.HasPendingRequest());
  view.Close();
  EXPECT(IsError(o4, "NotAllowedError"));
  // A request, an abort of another id (ignored), then of its own.
  Outcome o5, a9, a5;
  view.HandlePageMessage(kGlueGet, kRp, frame, Into(&o5));
  w.Run();
  EXPECT(Has(LastRequestJson(), "\"windowId\":3") &&
         Has(LastRequestJson(), "\"partition\":\"p1\""));
  view.HandlePageMessage(kGlueAbort9, kRp, frame, Into(&a9));
  EXPECT(a9.calls == 1 && a9.json == "{}" && o5.calls == 0);
  view.HandlePageMessage(kGlueAbort5, kRp, frame, Into(&a5));
  EXPECT(a5.calls == 1 && IsError(o5, "AbortError"));
  EXPECT(g_events.back().kind == LAUFEY_FEDCM_EVENT_CANCEL);
}

void TestCookies() {
  FedcmUrl url;
  EXPECT(ParseFedcmUrl("https://accounts.idp.example/fedcm/accounts", nullptr,
                       false, &url));
  auto cookie = [](const char* name, const char* domain, bool host_only,
                   const char* path) {
    FedcmCookie c;
    c.name = name;
    c.value = "v";
    c.domain = domain;
    c.host_only = host_only;
    c.path = path;
    c.cross_site = true;
    return c;
  };
  std::vector<FedcmCookie> jar = {
      cookie("a", ".idp.example", false, "/"),
      cookie("b", "accounts.idp.example", true, "/fedcm"),
      cookie("c", "idp.example", true, "/"),        // host-only elsewhere
      cookie("d", ".other.example", false, "/"),    // another domain
      cookie("e", ".idp.example", false, "/fed"),   // not a path prefix
      cookie("f", ".dp.example", false, "/"),       // not dot-aligned
      cookie("g", ".idp.example", false, "/fedcm/accounts"),
  };
  FedcmCookie lax = cookie("lax", ".idp.example", false, "/");
  lax.cross_site = false;
  jar.push_back(lax);
  FedcmCookie old = cookie("old", ".idp.example", false, "/");
  old.expires_ms = 1000;
  jar.push_back(old);
  FedcmCookie later = cookie("later", ".idp.example", false, "/");
  later.expires_ms = 5000;
  jar.push_back(later);
  FedcmCookie secure = cookie("s", ".idp.example", false, "/");
  secure.secure = true;
  jar.push_back(secure);
  EXPECT(FedcmCookieHeader(jar, url, 2000) ==
         "g=v; b=v; a=v; later=v; s=v");
  // Secure cookies only over https (or loopback); nothing at all elsewhere.
  FedcmUrl http;
  EXPECT(ParseFedcmUrl("http://127.0.0.1:8080/a", nullptr, true, &http));
  FedcmCookie ip = cookie("ip", "127.0.0.1", true, "/");
  FedcmCookie ip_secure = ip;
  ip_secure.name = "ips";
  ip_secure.secure = true;
  FedcmCookie ip_domain = cookie("ipd", ".0.0.1", false, "/");
  EXPECT(FedcmCookieHeader({ip, ip_secure, ip_domain}, http, 0) ==
         "ip=v; ips=v");
  FedcmCookie split = cookie("x", ".idp.example", false, "/");
  split.value = "1; y=2";
  EXPECT(FedcmCookieHeader({split}, url, 0).empty());
}

}  // namespace

int main() {
  TestUrls();
  TestRequestValidation();
  SetFedcmHandler(Handler, nullptr);
  EXPECT(HasFedcmHandler());
  TestHappyPath();
  TestAnswers();
  TestFailuresBeforeTheChooser();
  TestWellKnown();
  TestHints();
  TestSigninNeeded();
  TestAssertion();
  TestLifecycle();
  TestPageMessages();
  TestCookies();
  SetFedcmHandler(nullptr, nullptr);
  EXPECT(!HasFedcmHandler());
  std::printf("fedcm_test: ok\n");
  return 0;
}
