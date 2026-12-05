// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Unit tests for laufey_webauthn_bridge.h, the browser checks of the web view
// WebAuthn bridge: the RP ID rule against a fixed public suffix table (and,
// on Linux when libpsl.so.5 is installed, against the real list), the
// clientDataJSON bytes, base64url, secure contexts, frames, the DOMException
// names, the timeout clamp and the options parser with the bridge's RP ID
// rule. Plain asserts, no framework; no engine or OS API.

#include "laufey_webauthn_bridge.h"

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
#if defined(__linux__)
  if (TestRealPublicSuffixList())
    std::printf("the real Public Suffix List (libpsl): ok\n");
  else
    std::printf("libpsl.so.5 not installed: the real list skipped\n");
#endif
  std::printf("laufey_webauthn_bridge_test: ok\n");
  return 0;
}
