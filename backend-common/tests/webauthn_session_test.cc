// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// Unit tests for laufey_webauthn_session.h (one view's WebAuthn bridge, the
// engine-independent half the WKWebView and WebView2 back ends drive) and
// the OS-authenticator helpers of laufey_webauthn_bridge.h (CBOR attestation
// objects, clientDataJSON an OS serialized, the page response for an OS
// envelope). A fake host: a task queue for the UI thread, manual timers, a
// scripted fallthrough. No engine or OS API.

#include "laufey_webauthn_session.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "laufey_notifications.h"  // Sha256Digest
#include "laufey_passkey.h"
#include "laufey_webauthn_bridge.h"
#include "laufey_webauthn_provider.h"

using namespace laufey_common;

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::fflush(stderr);                                                   \
      std::_Exit(1);                                                         \
    }                                                                        \
  } while (0)

namespace {

bool Has(const std::string& s, const std::string& part) {
  return s.find(part) != std::string::npos;
}

std::string B64(const std::string& s) {
  return Base64UrlEncode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

std::vector<uint8_t> Bytes(const std::string& s) {
  return std::vector<uint8_t>(s.begin(), s.end());
}

bool FakePublicSuffix(const std::string& domain) {
  return domain == "co.uk" || domain.find('.') == std::string::npos;
}

// --- CBOR fixtures
// ----------------------------------------------------------------

std::string CborBytes(const std::string& b) {
  std::string out;
  if (b.size() < 24) {
    out.push_back(static_cast<char>(0x40 | b.size()));
  } else if (b.size() < 256) {
    out.push_back(static_cast<char>(0x58));
    out.push_back(static_cast<char>(b.size()));
  } else {
    out.push_back(static_cast<char>(0x59));
    out.push_back(static_cast<char>(b.size() >> 8));
    out.push_back(static_cast<char>(b.size() & 0xff));
  }
  return out + b;
}

std::string CborText(const std::string& t) {
  return std::string(1, static_cast<char>(0x60 | t.size())) + t;
}

// An EC2 P-256 COSE key with algorithm `alg_byte` (0x26: -7, ES256).
std::string CoseKey(char alg_byte = 0x26) {
  std::string k;
  k += static_cast<char>(0xa5);
  k += '\x01';
  k += '\x02';  // kty: EC2
  k += '\x03';
  k += alg_byte;  // alg
  k += '\x20';
  k += '\x01';  // crv: P-256
  k += '\x21';
  k += CborBytes(std::string(32, 'x'));
  k += '\x22';
  k += CborBytes(std::string(32, 'y'));
  return k;
}

// Authenticator data with attested credential data for `rp_id`.
std::string AttestedAuthData(const std::string& rp_id, const std::string& id,
                             uint8_t flags = 0x45,
                             const std::string& key = CoseKey()) {
  std::string a = Sha256Digest(rp_id);
  a += static_cast<char>(flags);
  a += std::string(4, '\0');   // counter
  a += std::string(16, '\0');  // aaguid
  a += static_cast<char>(id.size() >> 8);
  a += static_cast<char>(id.size() & 0xff);
  return a + id + key;
}

std::string AttestationObject(const std::string& auth_data) {
  std::string o;
  o += static_cast<char>(0xa3);
  o += CborText("fmt") + CborText("none");
  o += CborText("attStmt") + std::string(1, static_cast<char>(0xa0));
  o += CborText("authData") + CborBytes(auth_data);
  return o;
}

void TestCbor() {
  const std::string rp = "example.com";
  std::string auth = AttestedAuthData(rp, "\x01\x02\x03");
  std::vector<uint8_t> out;
  EXPECT(WebAuthnAuthDataFromAttestationObject(Bytes(AttestationObject(auth)),
                                               &out));
  EXPECT(out == Bytes(auth));
  std::vector<uint8_t> id;
  int64_t alg = 0;
  EXPECT(WebAuthnAttestedCredential(out, &id, &alg));
  EXPECT(id == Bytes("\x01\x02\x03") && alg == -7);
  // RS256 (-257: major 1, argument 256).
  std::string rs = CoseKey();
  rs.replace(rs.find('\x26'), 1, std::string("\x39\x01\x00", 3));
  EXPECT(WebAuthnAttestedCredential(Bytes(AttestedAuthData(rp, "a", 0x45, rs)),
                                    &id, &alg));
  EXPECT(alg == -257);
  // No attested credential flag, no algorithm, truncated, trailing bytes,
  // not a map, an indefinite length.
  EXPECT(!WebAuthnAttestedCredential(Bytes(AttestedAuthData(rp, "a", 0x05)),
                                     &id, &alg));
  std::string no_alg = CoseKey();
  no_alg[0] = static_cast<char>(0xa4);
  no_alg.erase(3, 2);
  EXPECT(!WebAuthnAttestedCredential(
      Bytes(AttestedAuthData(rp, "a", 0x45, no_alg)), &id, &alg));
  std::string cut = AttestedAuthData(rp, "a");
  cut.resize(cut.size() - 5);
  EXPECT(!WebAuthnAttestedCredential(Bytes(cut), &id, &alg));
  EXPECT(!WebAuthnAuthDataFromAttestationObject(
      Bytes(AttestationObject(auth) + "x"), &out));
  EXPECT(out.empty());
  EXPECT(!WebAuthnAuthDataFromAttestationObject(Bytes(CborBytes(auth)), &out));
  EXPECT(!WebAuthnAuthDataFromAttestationObject(Bytes("\xbf\xff"), &out));
  std::string twice = AttestationObject(auth);
  twice[0] = static_cast<char>(0xa4);
  twice += CborText("authData") + CborBytes(auth);
  EXPECT(!WebAuthnAuthDataFromAttestationObject(Bytes(twice), &out));
  // Nesting is bounded.
  std::string deep(1, static_cast<char>(0xa1));
  deep += CborText("x");
  for (int i = 0; i < 40; ++i)
    deep += static_cast<char>(0x81);
  deep += '\x00';
  std::string obj = std::string(1, static_cast<char>(0xa2)) + deep.substr(1) +
                    CborText("authData") + CborBytes(auth);
  EXPECT(!WebAuthnAuthDataFromAttestationObject(Bytes(obj), &out));
}

void TestClientDataMatches() {
  const std::string ours = BuildWebAuthnClientDataJson("webauthn.get", "AAEC",
                                                       "https://a.example.com");
  EXPECT(WebAuthnClientDataMatches(ours, ours));
  // The same members, serialized another way.
  EXPECT(WebAuthnClientDataMatches(
      R"({"challenge":"AAEC", "type":"webauthn.get","origin":"https://a.example.com"})",
      ours));
  EXPECT(WebAuthnClientDataMatches(
      R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://a.example.com","crossOrigin":false})",
      ours));
  // Anything else said.
  EXPECT(!WebAuthnClientDataMatches(
      R"({"type":"webauthn.create","challenge":"AAEC","origin":"https://a.example.com"})",
      ours));
  EXPECT(!WebAuthnClientDataMatches(
      R"({"type":"webauthn.get","challenge":"AAED","origin":"https://a.example.com"})",
      ours));
  EXPECT(!WebAuthnClientDataMatches(
      R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://example.com"})",
      ours));
  EXPECT(!WebAuthnClientDataMatches(
      R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://a.example.com","crossOrigin":true})",
      ours));
  EXPECT(!WebAuthnClientDataMatches(
      R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://a.example.com","topOrigin":"https://evil.test"})",
      ours));
  EXPECT(!WebAuthnClientDataMatches(
      R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://evil.test","origin":"https://a.example.com"})",
      ours));
  EXPECT(!WebAuthnClientDataMatches(
      R"({"type":"webauthn.get","challenge":"AAEC"})", ours));
  EXPECT(!WebAuthnClientDataMatches("nope", ours));
}

void TestOsEnvelopes() {
  const std::string rp = "example.com";
  const std::string get_cd = BuildWebAuthnClientDataJson(
      "webauthn.get", "AAEC", "https://a.example.com");
  const std::string create_cd = BuildWebAuthnClientDataJson(
      "webauthn.create", "AAEC", "https://a.example.com");
  std::string auth =
      Sha256Digest(rp) + std::string(1, '\x05') + std::string(4, '\0');
  PasskeyAssertionResult as;
  as.credential_id = Bytes("\x01\x02\x03");
  as.client_data_json = Bytes(get_cd);
  as.authenticator_data = Bytes(auth);
  as.signature = Bytes("sig");
  as.user_handle = Bytes("user");
  as.attachment = "platform";
  std::string page = WebAuthnPageResponseFromOsEnvelope(
      false, PasskeyAssertionEnvelope(as), rp, get_cd, false);
  EXPECT(Has(page, R"("ok":true)"));
  EXPECT(Has(page, "\"clientDataJSON\":\"" + B64(get_cd) + "\""));
  EXPECT(Has(page, R"("authenticatorAttachment":"platform")"));
  // The OS's own serialization: refused unless it may, then its bytes.
  const std::string os_cd =
      R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://a.example.com"})";
  as.client_data_json = Bytes(os_cd);
  EXPECT(Has(WebAuthnPageResponseFromOsEnvelope(
                 false, PasskeyAssertionEnvelope(as), rp, get_cd, false),
             "NotAllowedError"));
  page = WebAuthnPageResponseFromOsEnvelope(false, PasskeyAssertionEnvelope(as),
                                            rp, get_cd, true);
  EXPECT(Has(page, "\"clientDataJSON\":\"" + B64(os_cd) + "\""));
  as.client_data_json = Bytes(
      R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://rp.example.com"})");
  EXPECT(Has(WebAuthnPageResponseFromOsEnvelope(
                 false, PasskeyAssertionEnvelope(as), rp, get_cd, true),
             "NotAllowedError"));
  // Another RP's authenticator data.
  as.client_data_json = Bytes(get_cd);
  as.authenticator_data =
      Bytes(Sha256Digest("evil.test") + "\x05" + std::string(4, '\0'));
  EXPECT(Has(WebAuthnPageResponseFromOsEnvelope(
                 false, PasskeyAssertionEnvelope(as), rp, get_cd, false),
             "NotAllowedError"));
  // An error envelope keeps its DOMException.
  EXPECT(Has(WebAuthnPageResponseFromOsEnvelope(
                 false, PasskeyErrorEnvelope(kPasskeyInvalidRp, "no"), rp,
                 get_cd, false),
             "SecurityError"));

  // Registration: the authenticator data and algorithm from the attestation
  // object; its credential must be rawId.
  PasskeyRegistrationResult reg;
  reg.credential_id = Bytes("\x01\x02\x03");
  reg.client_data_json = Bytes(create_cd);
  reg.attestation_object =
      Bytes(AttestationObject(AttestedAuthData(rp, "\x01\x02\x03")));
  reg.attachment = "platform";
  reg.transports = {"internal", "hybrid"};
  page = WebAuthnPageResponseFromOsEnvelope(
      true, PasskeyRegistrationEnvelope(reg), rp, create_cd, false);
  EXPECT(Has(page, R"("ok":true)"));
  EXPECT(Has(page, R"("publicKeyAlgorithm":-7)"));
  EXPECT(Has(page, "\"authenticatorData\":\"" +
                       B64(AttestedAuthData(rp, "\x01\x02\x03")) + "\""));
  EXPECT(Has(page, R"("transports":["internal","hybrid"])"));
  reg.attestation_object =
      Bytes(AttestationObject(AttestedAuthData(rp, "\x09")));
  EXPECT(Has(WebAuthnPageResponseFromOsEnvelope(
                 true, PasskeyRegistrationEnvelope(reg), rp, create_cd, false),
             "NotAllowedError"));
  reg.attestation_object = Bytes("garbage");
  EXPECT(Has(WebAuthnPageResponseFromOsEnvelope(
                 true, PasskeyRegistrationEnvelope(reg), rp, create_cd, false),
             "NotAllowedError"));
}

// --- The session
// ------------------------------------------------------------------

struct FakeHost {
  std::deque<std::function<void()>> tasks;
  std::map<int, std::function<void()>> timers;
  int next_timer = 1;
  uint32_t last_timer_ms = 0;
  // The fallthrough: what it was asked, and how to answer.
  int fallthroughs = 0;
  int fallthrough_cancels = 0;
  WebAuthnFallthrough last;
  std::function<void(const std::string&)> fallthrough_done;
  bool with_fallthrough = true;

  WebAuthnSessionHost Make() {
    WebAuthnSessionHost h;
    h.post = [this](std::function<void()> task) {
      tasks.push_back(std::move(task));
    };
    h.start_timer = [this](uint32_t ms, std::function<void()> fire) {
      int id = next_timer++;
      last_timer_ms = ms;
      timers[id] = std::move(fire);
      return std::function<void()>([this, id] { timers.erase(id); });
    };
    h.is_public = FakePublicSuffix;
    if (with_fallthrough) {
      h.fallthrough = [this](const WebAuthnFallthrough& f,
                             std::function<void(const std::string&)> done) {
        fallthroughs++;
        last = f;
        fallthrough_done = std::move(done);
        return std::function<void()>([this] { fallthrough_cancels++; });
      };
    }
    return h;
  }
  void Run() {
    while (!tasks.empty()) {
      auto t = std::move(tasks.front());
      tasks.pop_front();
      t();
    }
  }
  void FireTimers() {
    auto all = std::move(timers);
    timers.clear();
    for (auto& [id, fire] : all)
      fire();
  }
};

struct Provider {
  int requests = 0;
  int cancels = 0;
  uint64_t last_id = 0;
  std::string last_event;
  // Answered from inside the handler when set.
  std::string answer_now;
};

void OnProvider(void* user_data, uint32_t kind, const char* json) {
  auto* p = static_cast<Provider*>(user_data);
  p->last_event = json;
  if (kind == LAUFEY_WEBAUTHN_PROVIDER_CANCEL) {
    p->cancels++;
    return;
  }
  p->requests++;
  const char* at = std::strstr(json, "\"id\":");
  p->last_id = at ? std::strtoull(at + 5, nullptr, 10) : 0;
  if (!p->answer_now.empty())
    RespondWebAuthnProvider(p->last_id, p->answer_now.c_str());
}

const char kOrigin[] = "https://a.example.com";

// A get request; `options` goes into publicKey.
std::string GetRequest(uint64_t id, const std::string& origin = kOrigin,
                       const std::string& options = "") {
  return R"({"op":"get","id":)" + std::to_string(id) + R"(,"origin":")" +
         origin + R"(","publicKey":{"challenge":"AAEC","rpId":"example.com")" +
         options + "}}";
}

struct Replies {
  std::vector<std::string> all;
  std::function<void(const std::string&)> Fn() {
    return [this](const std::string& r) { all.push_back(r); };
  }
};

void TestSessionChecks() {
  FakeHost host;
  auto s = WebAuthnSession::Create(host.Make(), 1, 0);
  Replies r;
  // The glue's origin must be the engine's; opaque, missing and insecure
  // origins are refused; nothing reaches an authenticator.
  s->HandleMessage(GetRequest(1, "https://evil.test"), kOrigin, r.Fn());
  s->HandleMessage(GetRequest(2, "null"), "null", r.Fn());
  s->HandleMessage(GetRequest(3), "", r.Fn());
  s->HandleMessage(GetRequest(4, "http://a.example.com"),
                   "http://a.example.com", r.Fn());
  EXPECT(r.all.size() == 4);
  EXPECT(Has(r.all[0], "NotAllowedError") && Has(r.all[1], "NotAllowedError"));
  EXPECT(Has(r.all[2], "NotAllowedError") && Has(r.all[3], "SecurityError"));
  // An RP ID the origin can't claim; malformed options.
  s->HandleMessage(
      R"({"op":"get","id":5,"origin":"https://a.example.com","publicKey":{"challenge":"AAEC","rpId":"evil.test"}})",
      kOrigin, r.Fn());
  EXPECT(Has(r.all.back(), "SecurityError"));
  s->HandleMessage(
      R"({"op":"get","id":6,"origin":"https://a.example.com","publicKey":{"challenge":"***"}})",
      kOrigin, r.Fn());
  EXPECT(Has(r.all.back(), "TypeError"));
  // Conditional mediation without a provider that offers it.
  s->HandleMessage(
      R"({"op":"get","id":7,"origin":"https://a.example.com","mediation":"conditional","publicKey":{"challenge":"AAEC"}})",
      kOrigin, r.Fn());
  EXPECT(Has(r.all.back(), "NotSupportedError"));
  EXPECT(host.fallthroughs == 0 && !s->active());
  // Capabilities: the fallthrough's platform authenticator counts.
  s->HandleMessage(R"({"op":"capabilities","id":8})", kOrigin, r.Fn());
  EXPECT(r.all.back() == R"({"ok":true,"uvpaa":false,"conditional":false})");
  FakeHost platform;
  WebAuthnSessionHost h = platform.Make();
  h.fallthrough_platform = true;
  auto p = WebAuthnSession::Create(h, 1, 0);
  p->HandleMessage(R"({"op":"capabilities","id":1})", kOrigin, r.Fn());
  EXPECT(Has(r.all.back(), R"("uvpaa":true)"));
}

void TestSessionFallthrough() {
  // No provider: the back end's authenticators, with the decided ceremony.
  FakeHost host;
  auto s = WebAuthnSession::Create(host.Make(), 1, 0);
  Replies r;
  s->HandleMessage(GetRequest(1), kOrigin, r.Fn());
  EXPECT(host.fallthroughs == 1 && s->active() && r.all.empty());
  EXPECT(host.last.origin == kOrigin && host.last.host == "a.example.com");
  EXPECT(host.last.rp_id == "example.com" && !host.last.create);
  EXPECT(host.last.client_data_json ==
         BuildWebAuthnClientDataJson("webauthn.get", "AAEC", kOrigin));
  EXPECT(host.last.timeout_ms == kWebAuthnBridgeDefaultTimeoutMs);
  // One at a time.
  s->HandleMessage(GetRequest(2), kOrigin, r.Fn());
  EXPECT(r.all.size() == 1 && Has(r.all[0], "NotAllowedError"));
  // Its answer is posted to the UI thread, then reaches the page.
  host.fallthrough_done(R"({"ok":true,"credential":{"id":"AQ"}})");
  EXPECT(r.all.size() == 1);
  host.Run();
  EXPECT(r.all.size() == 2 &&
         r.all[1] == R"({"ok":true,"credential":{"id":"AQ"}})");
  EXPECT(!s->active() && host.fallthrough_cancels == 0);
  // A late second answer is ignored.
  host.fallthrough_done("{}");
  host.Run();
  EXPECT(r.all.size() == 2);

  // A navigation ends it: NotAllowedError, the OS ceremony cancelled, its
  // late answer dropped.
  s->HandleMessage(GetRequest(3), kOrigin, r.Fn());
  s->DocumentChanging("the page is navigating");
  EXPECT(r.all.size() == 3 && Has(r.all[2], "NotAllowedError"));
  EXPECT(host.fallthrough_cancels == 1);
  host.fallthrough_done(R"({"ok":true,"credential":{}})");
  host.Run();
  EXPECT(r.all.size() == 3);
  // The page's AbortSignal: AbortError to the ceremony, {"ok":true} to the
  // cancel.
  s->HandleMessage(GetRequest(4), kOrigin, r.Fn());
  s->HandleMessage(R"({"op":"cancel","id":4})", kOrigin, r.Fn());
  EXPECT(r.all.size() == 5 && Has(r.all[3], "AbortError"));
  EXPECT(r.all[4] == R"({"ok":true})" && host.fallthrough_cancels == 2);
  // Closing drops the page's answer and refuses what comes later.
  s->HandleMessage(GetRequest(5), kOrigin, r.Fn());
  s->Close();
  EXPECT(r.all.size() == 5 && host.fallthrough_cancels == 3);
  s->HandleMessage(GetRequest(6), kOrigin, r.Fn());
  EXPECT(r.all.size() == 6 && Has(r.all[5], "NotAllowedError"));

  // Without a fallthrough: NotAllowedError.
  FakeHost none;
  none.with_fallthrough = false;
  auto n = WebAuthnSession::Create(none.Make(), 1, 0);
  n->HandleMessage(GetRequest(1), kOrigin, r.Fn());
  EXPECT(Has(r.all.back(), "NotAllowedError") && !n->active());
}

void TestSessionProvider() {
  Provider provider;
  SetWebAuthnProvider(OnProvider, &provider, LAUFEY_WEBAUTHN_PROVIDER_PLATFORM);
  FakeHost host;
  auto s = WebAuthnSession::Create(host.Make(), 3, 9);
  Replies r;
  const std::string rp = "example.com";
  const std::string cd =
      BuildWebAuthnClientDataJson("webauthn.get", "AAEC", kOrigin);

  // The event names the view and carries our clientDataJSON; the timeout
  // runs.
  s->HandleMessage(GetRequest(1, kOrigin, R"(,"timeout":45000)"), kOrigin,
                   r.Fn());
  EXPECT(provider.requests == 1);
  EXPECT(Has(provider.last_event, R"("windowId":3,"webviewId":9)"));
  EXPECT(Has(provider.last_event, "\"clientDataJSON\":\"" + B64(cd) + "\""));
  EXPECT(Has(provider.last_event, R"("origin":"https://a.example.com")"));
  EXPECT(host.timers.size() == 1 && host.last_timer_ms == 45000);
  // A credential: checked, then the page gets it with our bytes.
  std::string auth =
      Sha256Digest(rp) + std::string(1, '\x05') + std::string(4, '\0');
  std::string answer =
      R"({"type":"credential","credential":{"id":"AQID","rawId":"AQID","response":{"authenticatorData":")" +
      B64(auth) + R"(","signature":"MEUC"}}})";
  EXPECT(RespondWebAuthnProvider(provider.last_id, answer.c_str()) ==
         LAUFEY_WEBVIEW_OK);
  EXPECT(r.all.empty());
  host.Run();
  EXPECT(r.all.size() == 1 && Has(r.all[0], R"("ok":true)"));
  EXPECT(Has(r.all[0], B64(cd)));
  EXPECT(host.timers.empty() && provider.cancels == 0);

  // The timeout: NotAllowedError, CANCEL to the provider, its answer late.
  s->HandleMessage(GetRequest(2), kOrigin, r.Fn());
  uint64_t id = provider.last_id;
  EXPECT(host.last_timer_ms == kWebAuthnBridgeDefaultTimeoutMs);
  host.FireTimers();
  EXPECT(r.all.size() == 2 && Has(r.all[1], "timed out"));
  EXPECT(provider.cancels == 1);
  EXPECT(RespondWebAuthnProvider(id, answer.c_str()) == LAUFEY_WEBVIEW_INVALID);

  // Fallthrough from inside the handler: the back end's authenticators,
  // the provider's timer gone.
  provider.answer_now = R"({"type":"fallthrough"})";
  s->HandleMessage(GetRequest(3), kOrigin, r.Fn());
  host.Run();
  EXPECT(host.fallthroughs == 1 && host.timers.empty() && s->active());
  host.fallthrough_done(R"({"ok":false,"name":"NotAllowedError"})");
  host.Run();
  EXPECT(r.all.size() == 3 && !s->active());

  // An error answer keeps its name; a bad credential is NotAllowedError.
  provider.answer_now = R"({"type":"error","name":"InvalidStateError"})";
  s->HandleMessage(GetRequest(4), kOrigin, r.Fn());
  host.Run();
  EXPECT(Has(r.all.back(), "InvalidStateError"));
  provider.answer_now =
      R"({"type":"credential","credential":{"rawId":"AQID","response":{"authenticatorData":"AAAA","signature":"MEUC"}}})";
  s->HandleMessage(GetRequest(5), kOrigin, r.Fn());
  host.Run();
  EXPECT(Has(r.all.back(), "NotAllowedError"));

  // A navigation while the provider decides: CANCEL, NotAllowedError.
  provider.answer_now.clear();
  int cancels = provider.cancels;
  s->HandleMessage(GetRequest(6), kOrigin, r.Fn());
  s->DocumentChanging("the page changed");
  EXPECT(provider.cancels == cancels + 1);
  EXPECT(Has(r.all.back(), "NotAllowedError"));

  // Conditional mediation with a provider that offers it: no timer.
  SetWebAuthnProvider(OnProvider, &provider,
                      LAUFEY_WEBAUTHN_PROVIDER_CONDITIONAL);
  size_t timers = host.timers.size();
  s->HandleMessage(
      R"({"op":"get","id":7,"origin":"https://a.example.com","mediation":"conditional","publicKey":{"challenge":"AAEC"}})",
      kOrigin, r.Fn());
  EXPECT(s->active() && host.timers.size() == timers);
  EXPECT(Has(provider.last_event, R"("mediation":"conditional","timeout":0)"));
  // Removing the provider answers it (NotAllowedError) through the post.
  SetWebAuthnProvider(nullptr, nullptr, 0);
  host.Run();
  EXPECT(!s->active() && Has(r.all.back(), "NotAllowedError"));
  EXPECT(PendingWebAuthnProviderRequestsForTesting() == 0);
}

}  // namespace

int main() {
  TestCbor();
  TestClientDataMatches();
  TestOsEnvelopes();
  TestSessionChecks();
  TestSessionFallthrough();
  TestSessionProvider();
  std::printf("laufey_webauthn_session_test: ok\n");
  return 0;
}
