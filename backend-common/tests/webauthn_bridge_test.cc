// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Unit tests for laufey_webauthn_bridge.h, the browser checks of the web view
// WebAuthn bridge: the RP ID rule against a fixed public suffix table (and,
// on Linux when libpsl.so.5 is installed, against the real list), the
// clientDataJSON bytes, base64url, secure contexts, frames, the DOMException
// names, the timeout clamp and the options parser with the bridge's RP ID
// rule. Plain asserts, no framework; no engine or OS API.

#include "laufey_webauthn_bridge.h"

#include <atomic>
#include <thread>

#include "../src/json_reader.h"
#include "laufey_notifications.h"
#include "laufey_webauthn_provider.h"

#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#if defined(__linux__)
#include <dlfcn.h>
#endif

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

// A few rules of the Public Suffix List, ICANN and private, with its "*"
// rule: any single label is a public suffix.
bool FakePublicSuffix(const std::string& domain) {
  static const std::set<std::string> kRules = {
      "co.uk", "github.io", "s3.amazonaws.com", "blogspot.com", "xn--p1ai"};
  if (kRules.count(domain))
    return true;
  return domain.find('.') == std::string::npos;
}

bool Allowed(const std::string& host, const char* rp_id,
             WebAuthnPublicSuffixFn psl = FakePublicSuffix) {
  std::string out, why;
  WebAuthnDomError e = ResolveWebAuthnRpId(host, rp_id != nullptr,
                                           rp_id ? rp_id : "", psl, &out, &why);
  if (e == WebAuthnDomError::kNone) {
    EXPECT(why.empty());
    EXPECT(out == (rp_id ? std::string(rp_id) : host));
    return true;
  }
  EXPECT(e == WebAuthnDomError::kSecurity);
  EXPECT(!why.empty());
  EXPECT(out.empty());
  return false;
}

void TestRpIdRule(const WebAuthnPublicSuffixFn& psl) {
  // The default is the document's host.
  EXPECT(Allowed("accounts.google.com", nullptr, psl));
  EXPECT(Allowed("localhost", nullptr, psl));
  // Equal, or a registrable parent.
  EXPECT(Allowed("accounts.google.com", "accounts.google.com", psl));
  EXPECT(Allowed("accounts.google.com", "google.com", psl));
  EXPECT(Allowed("a.b.example.co.uk", "example.co.uk", psl));
  EXPECT(Allowed("a.b.example.co.uk", "b.example.co.uk", psl));
  EXPECT(Allowed("me.github.io", "me.github.io", psl));
  // A public suffix never, however the host is spelled.
  EXPECT(!Allowed("accounts.google.com", "com", psl));
  EXPECT(!Allowed("a.example.co.uk", "co.uk", psl));
  EXPECT(!Allowed("a.example.co.uk", "uk", psl));
  EXPECT(!Allowed("me.github.io", "github.io", psl));
  EXPECT(!Allowed("evil.github.io", "github.io", psl));
  EXPECT(!Allowed("app.localhost", "localhost", psl));
  // Not a parent: another site, a label that only ends the same way, a
  // child of the host.
  EXPECT(!Allowed("accounts.google.com", "evil.com", psl));
  EXPECT(!Allowed("notgoogle.com", "google.com", psl));
  EXPECT(!Allowed("google.com", "accounts.google.com", psl));
  EXPECT(!Allowed("google.com", "", psl));
  // Compared exactly: uppercase, a trailing dot, a Unicode name don't match
  // the engine's lowercase A-label host.
  EXPECT(!Allowed("accounts.google.com", "Google.com", psl));
  EXPECT(!Allowed("accounts.google.com", "GOOGLE.COM", psl));
  EXPECT(!Allowed("accounts.google.com", "google.com.", psl));
  EXPECT(!Allowed("xn--bcher-kva.de",
                  "b\xC3\xBC"
                  "cher.de",
                  psl));
  EXPECT(Allowed("xn--bcher-kva.de", "xn--bcher-kva.de", psl));
  EXPECT(Allowed("shop.xn--bcher-kva.de", "xn--bcher-kva.de", psl));
  EXPECT(!Allowed("xn--80aswg.xn--p1ai", "xn--p1ai", psl));
  EXPECT(Allowed("www.xn--80aswg.xn--p1ai", "xn--80aswg.xn--p1ai", psl));
  // IP addresses are their own effective domain: nothing else matches.
  EXPECT(Allowed("192.168.1.10", nullptr, psl));
  EXPECT(Allowed("192.168.1.10", "192.168.1.10", psl));
  EXPECT(!Allowed("192.168.1.10", "168.1.10", psl));
  EXPECT(!Allowed("192.168.1.10", "10", psl));
  EXPECT(!Allowed("192.168.1.10", "example.com", psl));
  EXPECT(Allowed("[::1]", nullptr, psl));
  EXPECT(Allowed("[::1]", "[::1]", psl));
  EXPECT(!Allowed("[::1]", "::1", psl));
  EXPECT(!Allowed("[2001:db8::1]", "db8::1", psl));
  // A host that isn't a domain (an engine never gives one, but fail
  // closed): an invalid IPv4, an underscore, an empty host.
  EXPECT(!Allowed("999.1.1.1", nullptr, psl));
  EXPECT(!Allowed("a_b.example.com", nullptr, psl));
  EXPECT(!Allowed("", nullptr, psl));
}

void TestRpIdRuleSpecifics() {
  // Inside the host's public suffix although not one itself: refused
  // (HTML's "is a registrable domain suffix of", step 3).
  EXPECT(!Allowed("bucket.s3.amazonaws.com", "amazonaws.com"));
  EXPECT(Allowed("x.bucket.s3.amazonaws.com", "bucket.s3.amazonaws.com"));
  // No list: only the host itself.
  EXPECT(Allowed("a.example.com", nullptr, nullptr));
  EXPECT(Allowed("a.example.com", "a.example.com", nullptr));
  EXPECT(!Allowed("a.example.com", "example.com", nullptr));
}

void TestClientData() {
  // Byte for byte (WebAuthn L3 5.8.1.2: type, challenge, origin,
  // crossOrigin).
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "AAECAwQFBgcICQoLDA0ODw",
                                     "https://accounts.google.com") ==
         "{\"type\":\"webauthn.get\",\"challenge\":\"AAECAwQFBgcICQoLDA0ODw\","
         "\"origin\":\"https://accounts.google.com\",\"crossOrigin\":false}");
  EXPECT(BuildWebAuthnClientDataJson("webauthn.create", "_-8",
                                     "http://localhost:3000") ==
         "{\"type\":\"webauthn.create\",\"challenge\":\"_-8\",\"origin\":"
         "\"http://localhost:3000\",\"crossOrigin\":false}");
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "AA", "https://[::1]:8443")
             .find("\"origin\":\"https://[::1]:8443\"") != std::string::npos);
  // Nothing that would need escaping, no other type, no opaque origin.
  EXPECT(BuildWebAuthnClientDataJson("payment.get", "AA", "https://a.com")
             .empty());
  EXPECT(
      BuildWebAuthnClientDataJson("webauthn.get", "", "https://a.com").empty());
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "A=", "https://a.com")
             .empty());
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "A\"", "https://a.com")
             .empty());
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "AA", "null").empty());
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "AA", "https://").empty());
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "AA", "https://a\".com")
             .empty());
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "AA", "https://A.com")
             .empty());
  EXPECT(
      BuildWebAuthnClientDataJson("webauthn.get", "AA", "myapp://app").empty());
  EXPECT(BuildWebAuthnClientDataJson("webauthn.get", "AA", "https://a.com/x")
             .empty());

  // The challenge goes in as the parser re-encodes it (canonical base64url,
  // no padding).
  std::vector<uint8_t> bytes;
  EXPECT(Base64UrlDecode("AAECAwQFBgcICQoLDA0ODw==", &bytes));
  EXPECT(Base64UrlEncode(bytes) == "AAECAwQFBgcICQoLDA0ODw");
  const uint8_t edge[] = {0xfb, 0xff, 0xbf};
  EXPECT(Base64UrlEncode(edge, 3) == "-_-_");
  EXPECT(Base64UrlEncode(edge, 2) == "-_8");
  EXPECT(Base64UrlEncode(edge, 1) == "-w");
  EXPECT(!Base64UrlDecode("-_-/", &bytes));
  EXPECT(!Base64UrlDecode("-x", &bytes));  // non-zero trailing bits
  EXPECT(!Base64UrlDecode("A", &bytes));
}

WebAuthnCaller Caller(const char* scheme, const char* host, int port = -1) {
  WebAuthnCaller c;
  c.scheme = scheme;
  c.host = host;
  c.port = port;
  return c;
}

void TestCallers() {
  std::string why;
  EXPECT(WebAuthnCallerOrigin(Caller("https", "a.com")) == "https://a.com");
  EXPECT(WebAuthnCallerOrigin(Caller("https", "a.com", 443)) ==
         "https://a.com");
  EXPECT(WebAuthnCallerOrigin(Caller("https", "a.com", 8443)) ==
         "https://a.com:8443");
  EXPECT(CheckWebAuthnCaller(Caller("https", "a.com"), &why) ==
         WebAuthnDomError::kNone);
  // Secure contexts: https anywhere, http on loopback only.
  EXPECT(IsWebAuthnSecureOrigin("https", "example.com"));
  EXPECT(IsWebAuthnSecureOrigin("http", "localhost"));
  EXPECT(IsWebAuthnSecureOrigin("http", "app.localhost"));
  EXPECT(IsWebAuthnSecureOrigin("http", "127.0.0.1"));
  EXPECT(IsWebAuthnSecureOrigin("http", "127.10.20.30"));
  EXPECT(IsWebAuthnSecureOrigin("http", "[::1]"));
  EXPECT(!IsWebAuthnSecureOrigin("http", "example.com"));
  EXPECT(!IsWebAuthnSecureOrigin("http", "128.0.0.1"));
  EXPECT(!IsWebAuthnSecureOrigin("http", "localhost.example.com"));
  EXPECT(!IsWebAuthnSecureOrigin("http", "[::2]"));
  EXPECT(!IsWebAuthnSecureOrigin("myapp", "app"));
  EXPECT(!IsWebAuthnSecureOrigin("file", ""));
  EXPECT(!IsWebAuthnSecureOrigin("https", ""));
  EXPECT(CheckWebAuthnCaller(Caller("http", "example.com"), &why) ==
         WebAuthnDomError::kSecurity);
  EXPECT(CheckWebAuthnCaller(Caller("myapp", "app"), &why) ==
         WebAuthnDomError::kSecurity);
  // Opaque origins (a sandboxed document, data:): NotAllowedError.
  WebAuthnCaller sandboxed = Caller("https", "a.com");
  sandboxed.opaque = true;
  EXPECT(CheckWebAuthnCaller(sandboxed, &why) == WebAuthnDomError::kNotAllowed);
  EXPECT(CheckWebAuthnCaller(Caller("data", ""), &why) ==
         WebAuthnDomError::kNotAllowed);
  // Frames: same-origin ones may, cross-origin ones may not (phase 1).
  WebAuthnCaller frame = Caller("https", "a.com");
  frame.top_frame = false;
  frame.top_origin = "https://a.com";
  EXPECT(CheckWebAuthnCaller(frame, &why) == WebAuthnDomError::kNone);
  frame.top_origin = "https://b.com";
  EXPECT(CheckWebAuthnCaller(frame, &why) == WebAuthnDomError::kNotAllowed);
  frame.top_origin = "https://a.com:8443";
  EXPECT(CheckWebAuthnCaller(frame, &why) == WebAuthnDomError::kNotAllowed);
  frame.top_origin = "";
  EXPECT(CheckWebAuthnCaller(frame, &why) == WebAuthnDomError::kNotAllowed);
  frame.top_origin = "null";
  EXPECT(CheckWebAuthnCaller(frame, &why) == WebAuthnDomError::kNotAllowed);
}

void TestDomExceptions() {
  EXPECT(std::string(WebAuthnDomErrorName(WebAuthnDomError::kNotAllowed)) ==
         "NotAllowedError");
  EXPECT(std::string(WebAuthnDomErrorName(WebAuthnDomError::kSecurity)) ==
         "SecurityError");
  EXPECT(std::string(WebAuthnDomErrorName(WebAuthnDomError::kNotSupported)) ==
         "NotSupportedError");
  EXPECT(std::string(WebAuthnDomErrorName(WebAuthnDomError::kInvalidState)) ==
         "InvalidStateError");
  EXPECT(std::string(WebAuthnDomErrorName(WebAuthnDomError::kAbort)) ==
         "AbortError");
  EXPECT(std::string(WebAuthnDomErrorName(WebAuthnDomError::kType)) ==
         "TypeError");
  EXPECT(std::string(WebAuthnDomErrorName(WebAuthnDomError::kNone)).empty());
  EXPECT(WebAuthnDomErrorForEnvelope("cancelled", "") ==
         WebAuthnDomError::kNotAllowed);
  EXPECT(WebAuthnDomErrorForEnvelope("timeout", "") ==
         WebAuthnDomError::kNotAllowed);
  EXPECT(WebAuthnDomErrorForEnvelope("unknown", "") ==
         WebAuthnDomError::kNotAllowed);
  EXPECT(WebAuthnDomErrorForEnvelope("something-new", "") ==
         WebAuthnDomError::kNotAllowed);
  EXPECT(WebAuthnDomErrorForEnvelope("invalid_rp", "") ==
         WebAuthnDomError::kSecurity);
  EXPECT(WebAuthnDomErrorForEnvelope("not_supported", "") ==
         WebAuthnDomError::kNotSupported);
  EXPECT(WebAuthnDomErrorForEnvelope("unknown", "InvalidStateError") ==
         WebAuthnDomError::kInvalidState);
  // Only names the bridge knows count.
  EXPECT(WebAuthnDomErrorForEnvelope("unknown", "SyntaxError") ==
         WebAuthnDomError::kNotAllowed);
  PasskeyError e;
  e.code = "invalid_rp";
  EXPECT(WebAuthnDomErrorForParse(e) == WebAuthnDomError::kSecurity);
  e.code = "not_supported";
  EXPECT(WebAuthnDomErrorForParse(e) == WebAuthnDomError::kNotSupported);
  e.code = "unknown";
  EXPECT(WebAuthnDomErrorForParse(e) == WebAuthnDomError::kType);
}

void TestTimeout() {
  EXPECT(ClampWebAuthnBridgeTimeout(false, 0) == 120000);
  EXPECT(ClampWebAuthnBridgeTimeout(true, 1000) == 30000);
  EXPECT(ClampWebAuthnBridgeTimeout(true, 29999) == 30000);
  EXPECT(ClampWebAuthnBridgeTimeout(true, 60000) == 60000);
  EXPECT(ClampWebAuthnBridgeTimeout(true, 300001) == 300000);
  EXPECT(ClampWebAuthnBridgeTimeout(true, 600000) == 300000);
}

void TestParserRule() {
  PasskeyRpIdResolver rule =
      WebAuthnRpIdResolver("accounts.google.com", FakePublicSuffix);
  PasskeyRequestOptions get;
  PasskeyError error;
  // No rpId: the document's host.
  EXPECT(ParsePasskeyRequestOptions(R"({"challenge":"AAEC"})", &get, &error,
                                    rule));
  EXPECT(get.rp_id == "accounts.google.com");
  EXPECT(ParsePasskeyRequestOptions(
      R"({"challenge":"AAEC","rpId":"google.com"})", &get, &error, rule));
  EXPECT(get.rp_id == "google.com");
  EXPECT(!ParsePasskeyRequestOptions(
      R"({"challenge":"AAEC","rpId":"evil.com"})", &get, &error, rule));
  EXPECT(error.code == "invalid_rp");
  EXPECT(WebAuthnDomErrorForParse(error) == WebAuthnDomError::kSecurity);
  EXPECT(!ParsePasskeyRequestOptions(R"({"challenge":"AAEC","rpId":"com"})",
                                     &get, &error, rule));
  EXPECT(error.code == "invalid_rp");
  EXPECT(!ParsePasskeyRequestOptions(R"({"challenge":"AAEC","rpId":7})", &get,
                                     &error, rule));
  EXPECT(WebAuthnDomErrorForParse(error) == WebAuthnDomError::kType);
  EXPECT(!ParsePasskeyRequestOptions(R"({"rpId":"google.com"})", &get, &error,
                                     rule));
  EXPECT(WebAuthnDomErrorForParse(error) == WebAuthnDomError::kType);

  PasskeyCreationOptions create;
  const char* kCreate =
      R"({"rp":{"name":"Google"},"user":{"id":"dQ","name":"a","displayName":"A"},"challenge":"AAEC","pubKeyCredParams":[{"type":"public-key","alg":-7}]})";
  EXPECT(ParsePasskeyCreationOptions(kCreate, &create, &error, rule));
  EXPECT(create.rp_id == "accounts.google.com");
  EXPECT(!ParsePasskeyCreationOptions(
      R"({"rp":{"id":"co.uk"},"user":{"id":"dQ"},"challenge":"AAEC"})", &create,
      &error, rule));
  EXPECT(error.code == "invalid_rp");
  // An IP host works through the parser (IsValidPasskeyRpId would refuse
  // it; the bridge's rule decides).
  PasskeyRpIdResolver ip = WebAuthnRpIdResolver("10.0.0.2", FakePublicSuffix);
  EXPECT(
      ParsePasskeyRequestOptions(R"({"challenge":"AAEC"})", &get, &error, ip));
  EXPECT(get.rp_id == "10.0.0.2");
  // The app's own parser is unchanged: rpId required, IsValidPasskeyRpId.
  EXPECT(!ParsePasskeyRequestOptions(R"({"challenge":"AAEC"})", &get, &error));
  EXPECT(error.code == "invalid_rp");
}

struct Answer {
  int calls = 0;
  std::string envelope;
};

void OnAnswer(void* user_data, const char* envelope) {
  auto* a = static_cast<Answer*>(user_data);
  a->calls++;
  a->envelope = envelope ? envelope : "";
}

void TestBegin() {
  Answer a;
  // Never without a rule.
  EXPECT(!PasskeyBeginForWebAuthnBridge(LAUFEY_PASSKEY_GET,
                                        R"({"challenge":"AAEC"})", OnAnswer, &a,
                                        PasskeyRpIdResolver()));
  EXPECT(a.calls == 1);
  EXPECT(a.envelope.find("invalid_rp") != std::string::npos);
  // A refused RP ID never takes the slot.
  a = Answer();
  EXPECT(!PasskeyBeginForWebAuthnBridge(
      LAUFEY_PASSKEY_GET, R"({"challenge":"AAEC","rpId":"evil.com"})", OnAnswer,
      &a, WebAuthnRpIdResolver("a.example.com", FakePublicSuffix)));
  EXPECT(a.calls == 1);
  EXPECT(a.envelope.find("invalid_rp") != std::string::npos);
  EXPECT(!PasskeyBusyForTesting());
  // An accepted one does, and the app's own API waits for it.
  a = Answer();
  auto ceremony = PasskeyBeginForWebAuthnBridge(
      LAUFEY_PASSKEY_GET, R"({"challenge":"AAEC","rpId":"example.com"})",
      OnAnswer, &a, WebAuthnRpIdResolver("a.example.com", FakePublicSuffix));
  EXPECT(ceremony);
  EXPECT(ceremony->request().rp_id == "example.com");
  EXPECT(PasskeyBusyForTesting());
  Answer other;
  EXPECT(!PasskeyBegin(LAUFEY_PASSKEY_GET,
                       R"({"challenge":"AAEC","rpId":"example.com"})", OnAnswer,
                       &other));
  EXPECT(other.envelope.find(kPasskeyBusyMessage) != std::string::npos);
  ceremony->Finish(PasskeyErrorEnvelope(kPasskeyCancelled, "done"));
  EXPECT(!PasskeyBusyForTesting());
  EXPECT(a.calls == 1);
}

bool Has(const std::string& s, const std::string& part) {
  return s.find(part) != std::string::npos;
}

std::string B64(const std::string& s) {
  return Base64UrlEncode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

// Authenticator data for `rp_id` with `flags` (and nothing after the
// counter: the attested credential data isn't parsed).
std::string AuthData(const std::string& rp_id, uint8_t flags) {
  return Sha256Digest(rp_id) + std::string(1, static_cast<char>(flags)) +
         std::string(4, '\0');
}

void TestPageRequests() {
  WebAuthnPageRequest r;
  std::string why;
  EXPECT(ParseWebAuthnPageRequest(
      R"({"op":"get","id":3,"origin":"https://a.com","mediation":"conditional","publicKey":{"challenge":"AAEC","extensions":{"prf":{"eval":{"first":"AQ"}}},"hints":["security-key",7]}})",
      &r, &why));
  EXPECT(r.op == "get" && r.id == 3 && r.origin == "https://a.com");
  EXPECT(r.mediation == "conditional");
  EXPECT(r.extensions_json == R"({"prf":{"eval":{"first":"AQ"}}})");
  EXPECT(r.hints_json == R"(["security-key"])");
  EXPECT(Has(r.public_key_json, R"("challenge":"AAEC")"));
  EXPECT(ParseWebAuthnPageRequest(
      R"({"op":"get","id":1,"mediation":"telepathy","publicKey":{}})", &r,
      &why));
  EXPECT(r.mediation.empty());
  // Numbers pass through as the shortest text that reads back the same.
  EXPECT(ParseWebAuthnPageRequest(
      R"({"op":"get","id":2,"publicKey":{"challenge":"AA","extensions":{"a":0.1,"b":-2.5e-7,"c":1e21,"d":0.30000000000000004}}})",
      &r, &why));
  EXPECT(r.extensions_json ==
         R"({"a":0.1,"b":-2.5e-07,"c":1e+21,"d":0.30000000000000004})");
  EXPECT(ParseWebAuthnPageRequest(R"({"op":"cancel","id":4})", &r, &why));
  EXPECT(r.op == "cancel" && r.id == 4);
  EXPECT(!ParseWebAuthnPageRequest(R"({"op":"steal","id":1})", &r, &why));
  EXPECT(!ParseWebAuthnPageRequest(R"({"op":"get","id":-1,"publicKey":{}})", &r,
                                   &why));
  EXPECT(!ParseWebAuthnPageRequest(R"({"op":"get","id":1.5,"publicKey":{}})",
                                   &r, &why));
  EXPECT(!ParseWebAuthnPageRequest(R"({"op":"get","id":1})", &r, &why));
  EXPECT(!ParseWebAuthnPageRequest(
      R"({"op":"get","id":1,"publicKey":{"extensions":[]}})", &r, &why));
  EXPECT(!ParseWebAuthnPageRequest("[]", &r, &why));
  EXPECT(!ParseWebAuthnPageRequest(
      std::string(kWebAuthnMaxPageMessageBytes + 1, ' '), &r, &why));
}

void TestPageResponses() {
  std::string e = WebAuthnPageErrorJson(WebAuthnDomError::kSecurity, "why");
  EXPECT(e == R"({"ok":false,"name":"SecurityError","message":"why"})");
  EXPECT(Has(WebAuthnPageErrorJson(WebAuthnDomError::kNone, ""),
             "NotAllowedError"));
  EXPECT(Has(WebAuthnPageResponseFromEnvelope(
                 PasskeyErrorEnvelope("invalid_rp", "nope")),
             R"("name":"SecurityError","message":"nope")"));
  EXPECT(Has(
      WebAuthnPageResponseFromEnvelope(
          R"({"ok":false,"error":{"code":"unknown","message":"x","domException":"InvalidStateError"}})"),
      "InvalidStateError"));
  EXPECT(Has(WebAuthnPageResponseFromEnvelope("garbage"), "NotAllowedError"));
  std::string ok = R"({"ok":true,"credential":{"id":"AQ"}})";
  EXPECT(WebAuthnPageResponseFromEnvelope(ok) == ok);
}

const char kCd[] =
    R"({"type":"webauthn.get","challenge":"AAEC","origin":"https://a.example.com","crossOrigin":false})";

std::string GetAnswer(const std::string& auth, const std::string& extra = "",
                      const std::string& client_data = "") {
  std::string cd = client_data.empty()
                       ? ""
                       : R"("clientDataJSON":")" + B64(client_data) + "\",";
  return R"({"type":"credential","credential":{"id":"AQID","rawId":"AQID","type":"public-key","authenticatorAttachment":"platform","response":{)" +
         cd + R"("authenticatorData":")" + B64(auth) +
         R"(","signature":"MEUC","userHandle":"dXNlcg"})" + extra + "}}";
}

void TestProviderAnswers() {
  const std::string rp = "example.com";
  WebAuthnProviderAnswer a = ParseWebAuthnProviderAnswer(
      false,
      GetAnswer(AuthData(rp, 0x05),
                R"(,"clientExtensionResults":{"prf":{"enabled":true}})", kCd),
      rp, kCd);
  EXPECT(a.kind == WebAuthnProviderAnswer::Kind::kCredential);
  // The clientDataJSON is the one built here; the response is complete.
  EXPECT(Has(a.envelope, "\"clientDataJSON\":\"" + B64(kCd) + "\""));
  EXPECT(Has(a.envelope, R"("userHandle":"dXNlcg")"));
  EXPECT(Has(a.envelope, R"("authenticatorAttachment":"platform")"));
  EXPECT(
      Has(a.envelope, R"("clientExtensionResults":{"prf":{"enabled":true}})"));
  // Without a clientDataJSON of its own: ours goes in.
  a = ParseWebAuthnProviderAnswer(false, GetAnswer(AuthData(rp, 1)), rp, kCd);
  EXPECT(a.kind == WebAuthnProviderAnswer::Kind::kCredential);
  EXPECT(Has(a.envelope, B64(kCd)));
  // Refused: other clientData bytes, another RP's authenticator data, no
  // user presence, an id that isn't rawId, a long user handle, garbage.
  auto refused = [&](const std::string& answer) {
    WebAuthnProviderAnswer x =
        ParseWebAuthnProviderAnswer(false, answer, rp, kCd);
    return x.kind == WebAuthnProviderAnswer::Kind::kError &&
           x.error == WebAuthnDomError::kNotAllowed && x.envelope.empty();
  };
  std::string other_cd = kCd;
  other_cd.replace(other_cd.find("a.example.com"), 13, "evil.test.com");
  EXPECT(refused(GetAnswer(AuthData(rp, 1), "", other_cd)));
  EXPECT(refused(GetAnswer(AuthData("evil.com", 1))));
  EXPECT(refused(GetAnswer(AuthData(rp, 0x04))));
  EXPECT(refused(GetAnswer(std::string(36, 'x'))));
  std::string bad_id = GetAnswer(AuthData(rp, 1));
  bad_id.replace(bad_id.find(R"("id":"AQID")"), 11, R"("id":"AQIE")");
  EXPECT(refused(bad_id));
  std::string long_handle = GetAnswer(AuthData(rp, 1));
  long_handle.replace(long_handle.find("dXNlcg"), 6, B64(std::string(65, 'u')));
  EXPECT(refused(long_handle));
  std::string no_sig = GetAnswer(AuthData(rp, 1));
  no_sig.replace(no_sig.find(R"("signature":"MEUC",)"), 19, "");
  EXPECT(refused(no_sig));
  EXPECT(refused(R"({"type":"credential"})"));
  EXPECT(refused(R"({"type":"what"})"));
  EXPECT(refused("nope"));
  std::string not_pk = GetAnswer(AuthData(rp, 1));
  not_pk.replace(not_pk.find(R"("type":"public-key")"), 19,
                 R"("type":"password")");
  EXPECT(refused(not_pk));

  // Registration: attested credential data flagged, an attestation object,
  // the algorithm; transports filtered to known ones.
  const std::string create_cd = BuildWebAuthnClientDataJson(
      "webauthn.create", "AAEC", "https://a.example.com");
  std::string reg =
      R"({"type":"credential","credential":{"rawId":"AQID","response":{"authenticatorData":")" +
      B64(AuthData(rp, 0x45)) +
      R"(","attestationObject":"o2NmbXRkbm9uZQ","publicKey":"MFkw","publicKeyAlgorithm":-7,"transports":["internal","warp"]}}})";
  a = ParseWebAuthnProviderAnswer(true, reg, rp, create_cd);
  EXPECT(a.kind == WebAuthnProviderAnswer::Kind::kCredential);
  EXPECT(Has(a.envelope, R"("publicKeyAlgorithm":-7)"));
  EXPECT(Has(a.envelope, R"("transports":["internal"])"));
  EXPECT(Has(a.envelope, R"("publicKey":"MFkw")"));
  EXPECT(Has(a.envelope, R"("clientExtensionResults":{})"));
  std::string no_at = reg;
  no_at.replace(no_at.find(B64(AuthData(rp, 0x45))),
                B64(AuthData(rp, 0x45)).size(), B64(AuthData(rp, 0x05)));
  EXPECT(ParseWebAuthnProviderAnswer(true, no_at, rp, create_cd).kind ==
         WebAuthnProviderAnswer::Kind::kError);
  std::string no_alg = reg;
  no_alg.replace(no_alg.find(R"(,"publicKeyAlgorithm":-7)"), 24, "");
  EXPECT(ParseWebAuthnProviderAnswer(true, no_alg, rp, create_cd).kind ==
         WebAuthnProviderAnswer::Kind::kError);

  // Errors keep a known name; anything else is NotAllowedError.
  a = ParseWebAuthnProviderAnswer(
      true, R"({"type":"error","name":"InvalidStateError","message":"m"})", rp,
      kCd);
  EXPECT(a.kind == WebAuthnProviderAnswer::Kind::kError);
  EXPECT(a.error == WebAuthnDomError::kInvalidState && a.message == "m");
  a = ParseWebAuthnProviderAnswer(
      true, R"({"type":"error","name":"QuotaExceededError"})", rp, kCd);
  EXPECT(a.error == WebAuthnDomError::kNotAllowed);
  a = ParseWebAuthnProviderAnswer(
      true, R"({"type":"error","name":"ConstraintError"})", rp, kCd);
  EXPECT(a.error == WebAuthnDomError::kConstraint);
  a = ParseWebAuthnProviderAnswer(true, R"({"type":"fallthrough"})", rp, kCd);
  EXPECT(a.kind == WebAuthnProviderAnswer::Kind::kFallthrough);
}

void TestProviderEvents() {
  WebAuthnProviderContext ctx;
  ctx.origin = "https://a.example.com";
  ctx.top_origin = ctx.origin;
  ctx.rp_id = "example.com";
  ctx.client_data_json = kCd;
  ctx.mediation = "conditional";
  ctx.timeout_ms = 120000;
  ctx.window_id = 2;
  ctx.webview_id = 5;
  ctx.extensions_json = R"({"credProps":true})";
  PasskeyRequestOptions get;
  PasskeyError error;
  EXPECT(ParsePasskeyRequestOptions(
      R"({"challenge":"AAEC","rpId":"example.com","userVerification":"required","allowCredentials":[{"type":"public-key","id":"AQID","transports":["internal"]}]})",
      &get, &error));
  std::string e = WebAuthnProviderGetEvent(9, ctx, get);
  laufey_common::json::JsonValue v;
  std::string err;
  EXPECT(laufey_common::json::JsonReader(e).ParseDocument(&v, &err));
  for (
      const char* part :
      {R"("id":9)", R"("kind":"get")", R"("origin":"https://a.example.com")",
       R"("topOrigin":"https://a.example.com")",
       R"("sameOriginWithAncestors":true)", R"("rpId":"example.com")",
       R"("mediation":"conditional")", R"("timeout":120000)", R"("windowId":2)",
       R"("webviewId":5)", R"("userVerification":"required")",
       R"("allowCredentials":[{"type":"public-key","id":"AQID","transports":["internal"]}])",
       R"("extensions":{"credProps":true})"}) {
    EXPECT(Has(e, part));
  }
  EXPECT(Has(e, "\"clientDataJSON\":\"" + B64(kCd) + "\""));
  EXPECT(Has(e, "\"clientDataHash\":\"" + B64(Sha256Digest(kCd)) + "\""));
  PasskeyCreationOptions create;
  EXPECT(ParsePasskeyCreationOptions(
      R"({"rp":{"id":"example.com","name":"Ex"},"user":{"id":"dQ","name":"ada","displayName":"Ada"},"challenge":"AAEC","authenticatorSelection":{"residentKey":"required","authenticatorAttachment":"platform"},"excludeCredentials":[{"id":"AQ"}]})",
      &create, &error));
  ctx.mediation.clear();
  ctx.extensions_json.clear();
  e = WebAuthnProviderCreateEvent(10, ctx, create);
  EXPECT(laufey_common::json::JsonReader(e).ParseDocument(&v, &err));
  for (
      const char* part :
      {R"("kind":"create")", R"("mediation":"optional")",
       R"("rp":{"id":"example.com","name":"Ex"})",
       R"("user":{"id":"dQ","name":"ada","displayName":"Ada"})",
       R"("pubKeyCredParams":[{"type":"public-key","alg":-7},{"type":"public-key","alg":-257}])",
       R"("excludeCredentials":[{"type":"public-key","id":"AQ"}])",
       R"("authenticatorAttachment":"platform")",
       R"("residentKey":"required","requireResidentKey":true)",
       R"("attestation":"none")"}) {
    EXPECT(Has(e, part));
  }
  EXPECT(!Has(e, "extensions"));
}

struct Host {
  std::atomic<int> requests{0}, cancels{0};
  std::string last_event;
  uint64_t last_id = 0;
};

void OnProviderEvent(void* user_data, uint32_t kind, const char* json) {
  auto* h = static_cast<Host*>(user_data);
  if (kind == LAUFEY_WEBAUTHN_PROVIDER_REQUEST)
    h->requests++;
  else if (kind == LAUFEY_WEBAUTHN_PROVIDER_CANCEL)
    h->cancels++;
  h->last_event = json;
}

void TestProviderRegistry() {
  // No provider: nothing delivered (the caller falls through).
  EXPECT(!HasWebAuthnProvider());
  EXPECT(StartWebAuthnProviderRequest(
             [](uint64_t) { return std::string("{}"); },
             [](const std::string&) { EXPECT(false); }) == 0);
  Host host;
  SetWebAuthnProvider(OnProviderEvent, &host,
                      LAUFEY_WEBAUTHN_PROVIDER_PLATFORM);
  EXPECT(HasWebAuthnProvider());
  EXPECT(WebAuthnProviderFlags() == LAUFEY_WEBAUTHN_PROVIDER_PLATFORM);
  std::string answer;
  int answers = 0;
  uint64_t id = StartWebAuthnProviderRequest(
      [](uint64_t id) { return "{\"id\":" + std::to_string(id) + "}"; },
      [&](const std::string& r) {
        answer = r;
        answers++;
      });
  EXPECT(id != 0 && host.requests == 1);
  EXPECT(host.last_event == "{\"id\":" + std::to_string(id) + "}");
  EXPECT(RespondWebAuthnProvider(id, nullptr) == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondWebAuthnProvider(id, "[1]") == LAUFEY_WEBVIEW_INVALID);
  EXPECT(RespondWebAuthnProvider(id + 1, "{}") == LAUFEY_WEBVIEW_INVALID);
  // Answered from another thread, once.
  std::thread([id] {
    EXPECT(RespondWebAuthnProvider(id, R"({"type":"fallthrough"})") ==
           LAUFEY_WEBVIEW_OK);
  }).join();
  EXPECT(answers == 1 && answer == R"({"type":"fallthrough"})");
  EXPECT(RespondWebAuthnProvider(id, R"({"type":"fallthrough"})") ==
         LAUFEY_WEBVIEW_INVALID);
  // Cancelled: a CANCEL event, never an answer.
  id = StartWebAuthnProviderRequest([](uint64_t) { return std::string("{}"); },
                                    [&](const std::string&) { answers++; });
  CancelWebAuthnProviderRequest(id);
  EXPECT(host.cancels == 1);
  EXPECT(host.last_event == "{\"id\":" + std::to_string(id) + "}");
  CancelWebAuthnProviderRequest(id);  // once only
  EXPECT(host.cancels == 1);
  EXPECT(RespondWebAuthnProvider(id, "{}") == LAUFEY_WEBVIEW_INVALID);
  EXPECT(answers == 1);
  // Removing the provider answers what is pending with NotAllowedError.
  id = StartWebAuthnProviderRequest([](uint64_t) { return std::string("{}"); },
                                    [&](const std::string& r) {
                                      answer = r;
                                      answers++;
                                    });
  SetWebAuthnProvider(nullptr, nullptr, 0);
  EXPECT(answers == 2 && Has(answer, "NotAllowedError"));
  EXPECT(!HasWebAuthnProvider() && WebAuthnProviderFlags() == 0);
  EXPECT(PendingWebAuthnProviderRequestsForTesting() == 0);
}

#if defined(__linux__)
// The real list, through libpsl (what libsoup reads), when installed.
typedef const void* (*PslBuiltinFn)();
typedef int (*PslIsPublicSuffix2Fn)(const void*, const char*, int);

bool TestRealPublicSuffixList() {
  void* lib = dlopen("libpsl.so.5", RTLD_NOW | RTLD_LOCAL);
  if (!lib)
    return false;
  auto builtin = reinterpret_cast<PslBuiltinFn>(dlsym(lib, "psl_builtin"));
  auto is_public = reinterpret_cast<PslIsPublicSuffix2Fn>(
      dlsym(lib, "psl_is_public_suffix2"));
  if (!builtin || !is_public || !builtin())
    return false;
  const void* psl = builtin();
  // PSL_TYPE_ANY (ICANN and private rules, the "*" rule kept).
  WebAuthnPublicSuffixFn fn = [psl, is_public](const std::string& d) {
    return is_public(psl, d.c_str(), 3) != 0;
  };
  TestRpIdRule(fn);
  EXPECT(fn("co.uk") && fn("github.io") && fn("com"));
  EXPECT(!fn("google.com") && !fn("example.co.uk"));
  return true;
}
#endif

}  // namespace

int main() {
  TestRpIdRule(FakePublicSuffix);
  TestRpIdRuleSpecifics();
  TestClientData();
  TestCallers();
  TestDomExceptions();
  TestTimeout();
  TestParserRule();
  TestBegin();
  TestPageRequests();
  TestPageResponses();
  TestProviderAnswers();
  TestProviderEvents();
  TestProviderRegistry();
#if defined(__linux__)
  if (TestRealPublicSuffixList())
    std::printf("the real Public Suffix List (libpsl): ok\n");
  else
    std::printf("libpsl.so.5 not installed: the real list skipped\n");
#endif
  std::printf("laufey_webauthn_bridge_test: ok\n");
  return 0;
}
