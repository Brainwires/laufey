// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// Unit tests for laufey_platform_authenticator.h's engine-independent half:
// tags, polkit action ids and key names; the COSE public key and ECDSA's DER
// and raw forms; the key documents; LocalAuthentication's, Windows Hello's
// and polkit's answers mapped onto the results; /proc/<pid>/stat's start
// time; and the C ABI's argument checks, which answer before any OS call.
// Plain asserts, no framework; no OS API is called.

#include "laufey_platform_authenticator.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "laufey_passkey.h"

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

std::vector<uint8_t> Bytes(std::initializer_list<int> list) {
  std::vector<uint8_t> out;
  for (int b : list)
    out.push_back(static_cast<uint8_t>(b));
  return out;
}

// A point: 0x04, X = 0x01..0x20, Y = 0x21..0x40.
std::vector<uint8_t> Point() {
  std::vector<uint8_t> p = {0x04};
  for (int i = 1; i <= 64; ++i)
    p.push_back(static_cast<uint8_t>(i));
  return p;
}

std::string Take(char* s) {
  std::string out = s ? s : "";
  std::free(s);
  return out;
}

bool Contains(const std::string& s, const char* part) {
  return s.find(part) != std::string::npos;
}

void TestTagsAndNames() {
  std::string why;
  EXPECT(ValidKeyTag("a", &why));
  EXPECT(ValidKeyTag("site.example_com-1", &why));
  EXPECT(ValidKeyTag(std::string(LAUFEY_KEY_MAX_TAG_BYTES, 'x'), &why));
  EXPECT(!ValidKeyTag("", &why) && Contains(why, "empty"));
  EXPECT(!ValidKeyTag(std::string(LAUFEY_KEY_MAX_TAG_BYTES + 1, 'x'), &why));
  for (const char* bad : {"a|b", "a b", "a/b", "a:b", "\xc3\xa9", "a\nb"})
    EXPECT(!ValidKeyTag(bad, &why));
  EXPECT(ValidKeyTagPrefix("", &why));
  EXPECT(ValidKeyTagPrefix("site.", &why));
  EXPECT(!ValidKeyTagPrefix("site|", &why));

  EXPECT(ValidPolkitActionId("com.example.app.verify", &why));
  EXPECT(ValidPolkitActionId("dev.laufey.test-1", &why));
  for (const char* bad :
       {"", "noperiod", ".com.example", "com.example.", "Com.Example.verify",
        "com.example.ver_ify", "com.example verify"})
    EXPECT(!ValidPolkitActionId(bad, &why));
  EXPECT(!ValidPolkitActionId("a." + std::string(254, 'b'), &why));

  EXPECT(PlatformKeyName("dev.app", "k1", false) == "laufey-key|dev.app|n|k1");
  EXPECT(PlatformKeyName("", "k1", true) == "laufey-key||u|k1");
  std::string tag;
  bool uv = false;
  EXPECT(ParsePlatformKeyName("dev.app", "laufey-key|dev.app|u|k1", &tag, &uv));
  EXPECT(tag == "k1" && uv);
  EXPECT(ParsePlatformKeyName("", "laufey-key||n|k.2", &tag, &uv));
  EXPECT(tag == "k.2" && !uv);
  // Another app's, another kind of item, malformed.
  EXPECT(
      !ParsePlatformKeyName("dev.app", "laufey-key|dev.other|n|k", &tag, &uv));
  EXPECT(
      !ParsePlatformKeyName("dev.app", "laufey-key|dev.app.x|n|k", &tag, &uv));
  EXPECT(!ParsePlatformKeyName("", "laufey-key|dev.app|n|k", &tag, &uv));
  EXPECT(!ParsePlatformKeyName("dev.app", "laufey-key|dev.app|x|k", &tag, &uv));
  EXPECT(!ParsePlatformKeyName("dev.app", "laufey-key|dev.app|n|", &tag, &uv));
  EXPECT(!ParsePlatformKeyName("dev.app", "laufey-key|dev.app|n", &tag, &uv));
  EXPECT(!ParsePlatformKeyName("dev.app", "laufey-key|dev.app|nk", &tag, &uv));
  EXPECT(
      !ParsePlatformKeyName("dev.app", "laufey-key|dev.app|n|a|b", &tag, &uv));
  EXPECT(!ParsePlatformKeyName("dev.app", "com.apple.something", &tag, &uv));
}

void TestCose() {
  std::vector<uint8_t> point = Point();
  EXPECT(IsP256Point(point));
  std::vector<uint8_t> cose = CoseEs256PublicKey(point);
  EXPECT(cose.size() == 77);
  std::vector<uint8_t> head =
      Bytes({0xa5, 0x01, 0x02, 0x03, 0x26, 0x20, 0x01, 0x21, 0x58, 0x20});
  EXPECT(std::equal(head.begin(), head.end(), cose.begin()));
  EXPECT(std::equal(point.begin() + 1, point.begin() + 33, cose.begin() + 10));
  EXPECT(cose[42] == 0x22 && cose[43] == 0x58 && cose[44] == 0x20);
  EXPECT(std::equal(point.begin() + 33, point.end(), cose.begin() + 45));

  std::vector<uint8_t> compressed(point.begin(), point.begin() + 33);
  compressed[0] = 0x02;
  EXPECT(!IsP256Point(compressed) && CoseEs256PublicKey(compressed).empty());
  std::vector<uint8_t> wrong = point;
  wrong[0] = 0x05;
  EXPECT(!IsP256Point(wrong) && CoseEs256PublicKey(wrong).empty());
  EXPECT(CoseEs256PublicKey({}).empty());
}

void TestDer() {
  // r with its top bit set (0x00 put in front), s with leading zeros
  // (dropped).
  std::vector<uint8_t> raw(64, 0);
  for (int i = 0; i < 32; ++i)
    raw[i] = static_cast<uint8_t>(0x80 + i);
  raw[62] = 0x01;
  raw[63] = 0x02;
  std::vector<uint8_t> der = EcdsaRawToDer(raw);
  std::vector<uint8_t> expect = {0x30, 4 + 33 + 2, 0x02, 33, 0x00};
  expect.insert(expect.end(), raw.begin(), raw.begin() + 32);
  expect.insert(expect.end(), {0x02, 0x02, 0x01, 0x02});
  EXPECT(der == expect);
  std::vector<uint8_t> back;
  EXPECT(EcdsaDerToRaw(der, &back) && back == raw);

  // Both 32 bytes with the top bit clear: no padding, 70 bytes.
  std::vector<uint8_t> plain(64, 0x11);
  der = EcdsaRawToDer(plain);
  EXPECT(der.size() == 2 + 2 * 34 && der[1] == 68 && der[3] == 32);
  EXPECT(EcdsaDerToRaw(der, &back) && back == plain);
  // Both with the top bit set: the longest, 72 bytes.
  std::vector<uint8_t> high(64, 0xff);
  der = EcdsaRawToDer(high);
  EXPECT(der.size() == 72);
  EXPECT(EcdsaDerToRaw(der, &back) && back == high);

  // Raw input that isn't a signature.
  EXPECT(EcdsaRawToDer(std::vector<uint8_t>(63, 1)).empty());
  std::vector<uint8_t> zero_r(64, 1);
  std::fill(zero_r.begin(), zero_r.begin() + 32, 0);
  EXPECT(EcdsaRawToDer(zero_r).empty());

  // DER that isn't strict.
  std::vector<uint8_t> ok =
      Bytes({0x30, 0x06, 0x02, 0x01, 0x05, 0x02, 0x01, 0x07});
  EXPECT(EcdsaDerToRaw(ok, &back) && back.size() == 64 && back[31] == 5 &&
         back[63] == 7);
  auto bad = [&](std::vector<uint8_t> d) { return !EcdsaDerToRaw(d, &back); };
  EXPECT(bad({}));
  EXPECT(bad(Bytes({0x31, 0x06, 0x02, 0x01, 0x05, 0x02, 0x01, 0x07})));
  EXPECT(bad(Bytes({0x30, 0x07, 0x02, 0x01, 0x05, 0x02, 0x01, 0x07})));
  // Trailing bytes after the sequence.
  EXPECT(bad(Bytes({0x30, 0x06, 0x02, 0x01, 0x05, 0x02, 0x01, 0x07, 0x00})));
  // Trailing bytes inside it.
  EXPECT(bad(Bytes({0x30, 0x07, 0x02, 0x01, 0x05, 0x02, 0x01, 0x07, 0x00})));
  // Negative, non-minimal, zero, an empty integer, another tag.
  EXPECT(bad(Bytes({0x30, 0x06, 0x02, 0x01, 0x85, 0x02, 0x01, 0x07})));
  EXPECT(bad(Bytes({0x30, 0x07, 0x02, 0x02, 0x00, 0x05, 0x02, 0x01, 0x07})));
  EXPECT(bad(Bytes({0x30, 0x06, 0x02, 0x01, 0x00, 0x02, 0x01, 0x07})));
  EXPECT(bad(Bytes({0x30, 0x06, 0x02, 0x00, 0x02, 0x01, 0x07, 0x00})));
  EXPECT(bad(Bytes({0x30, 0x06, 0x04, 0x01, 0x05, 0x02, 0x01, 0x07})));
  // The long length form, which a P-256 signature never needs.
  EXPECT(bad(Bytes({0x30, 0x81, 0x06, 0x02, 0x01, 0x05, 0x02, 0x01, 0x07})));
  // An integer of 33 significant bytes.
  std::vector<uint8_t> big = {0x30, 2 + 34 + 3, 0x02, 34, 0x00};
  big.insert(big.end(), 33, 0x80);
  big.insert(big.end(), {0x02, 0x01, 0x07});
  EXPECT(bad(big));
  // An integer running past the end.
  EXPECT(bad(Bytes({0x30, 0x06, 0x02, 0x01, 0x05, 0x02, 0x05, 0x07})));
}

void TestDocuments() {
  PlatformKey key;
  key.tag = "site.example";
  key.protection = KeyProtection::kSecureEnclave;
  key.user_verification = KeyUserVerification::kOs;
  key.public_key = Point();
  std::string json = PlatformKeyJson(key);
  EXPECT(json ==
         "{\"tag\":\"site.example\",\"protection\":\"secure-enclave\","
         "\"userVerification\":\"os\",\"algorithm\":-7,"
         "\"publicKey\":\"" +
             Base64UrlEncode(Point()) + "\",\"cosePublicKey\":\"" +
             Base64UrlEncode(CoseEs256PublicKey(Point())) + "\"}");
  EXPECT(std::string(KeyProtectionName(KeyProtection::kTpm)) == "tpm");
  EXPECT(std::string(KeyProtectionName(KeyProtection::kSoftware)) ==
         "software");
  EXPECT(std::string(KeyUserVerificationName(KeyUserVerification::kApp)) ==
         "app");
  EXPECT(std::string(KeyUserVerificationName(KeyUserVerification::kNone)) ==
         "none");

  PlatformKey b = key, a = key;
  b.tag = "b";
  a.tag = "a";
  std::string list = PlatformKeyListJson({b, a});
  EXPECT(list.front() == '[' && list.back() == ']');
  EXPECT(list.find("\"tag\":\"a\"") < list.find("\"tag\":\"b\""));
  EXPECT(PlatformKeyListJson({}) == "[]");

  std::string secret = "scalar";
  WipeSecret(&secret);
  EXPECT(secret.empty());
  std::vector<uint8_t> bytes(32, 7);
  WipeSecret(&bytes);
  EXPECT(bytes.empty());
}

void TestMappings() {
  using UV = UserVerification;
  EXPECT(UserVerificationFromLaError(0, "").result == UV::kVerified);
  EXPECT(UserVerificationFromLaError(0, "").reason.empty());
  for (long c : {-2L, -3L, -4L, -9L})
    EXPECT(UserVerificationFromLaError(c, "").result == UV::kCancelled);
  for (long c : {-5L, -6L, -7L, -8L, -11L, -12L, -13L, -1004L})
    EXPECT(UserVerificationFromLaError(c, "").result == UV::kUnavailable);
  for (long c : {-1L, -10L, -14L, -77L})
    EXPECT(UserVerificationFromLaError(c, "").result == UV::kFailed);
  EXPECT(UserVerificationFromLaError(-2, "Canceled by user.").reason ==
         "Canceled by user.");
  EXPECT(Contains(UserVerificationFromLaError(-77, "").reason, "-77"));

  EXPECT(UserVerificationFromWindowsAvailability(0).result == UV::kVerified);
  for (int v : {1, 2, 3, 4, 9}) {
    UserVerificationOutcome o = UserVerificationFromWindowsAvailability(v);
    EXPECT(o.result == UV::kUnavailable && !o.reason.empty());
  }
  EXPECT(Contains(UserVerificationFromWindowsAvailability(2).reason,
                  "isn't set up"));
  EXPECT(UserVerificationFromWindowsResult(0).result == UV::kVerified);
  EXPECT(UserVerificationFromWindowsResult(6).result == UV::kCancelled);
  EXPECT(UserVerificationFromWindowsResult(5).result == UV::kFailed);
  for (int v : {1, 2, 3, 4})
    EXPECT(UserVerificationFromWindowsResult(v).result == UV::kUnavailable);
  EXPECT(UserVerificationFromWindowsResult(42).result == UV::kFailed);

  const std::string action = "com.example.app.verify";
  PolkitAnswer a;
  a.replied = true;
  a.authorized = true;
  EXPECT(UserVerificationFromPolkit(a, action).result == UV::kVerified);
  a.authorized = false;
  a.dismissed = true;
  a.challenge = true;  // dismissed wins
  EXPECT(UserVerificationFromPolkit(a, action).result == UV::kCancelled);
  a.dismissed = false;
  UserVerificationOutcome o = UserVerificationFromPolkit(a, action);
  EXPECT(o.result == UV::kUnavailable && Contains(o.reason, "agent"));
  a.challenge = false;
  o = UserVerificationFromPolkit(a, action);
  EXPECT(o.result == UV::kFailed && Contains(o.reason, action.c_str()));

  PolkitAnswer e;
  e.timed_out = true;
  EXPECT(UserVerificationFromPolkit(e, action).result == UV::kCancelled);
  e = PolkitAnswer();
  for (const char* name : {"org.freedesktop.DBus.Error.ServiceUnknown",
                           "org.freedesktop.DBus.Error.NameHasNoOwner",
                           "org.freedesktop.DBus.Error.SpawnFailed"}) {
    e.dbus_error = name;
    o = UserVerificationFromPolkit(e, action);
    EXPECT(o.result == UV::kUnavailable && Contains(o.reason, "polkit"));
  }
  e.dbus_error = "org.freedesktop.PolicyKit1.Error.Failed";
  e.message = "Action com.example.app.verify is not registered";
  o = UserVerificationFromPolkit(e, action);
  EXPECT(o.result == UV::kUnavailable && Contains(o.reason, "isn't installed"));
  e.message = "something else";
  EXPECT(UserVerificationFromPolkit(e, action).result == UV::kFailed);
  e.dbus_error = "org.freedesktop.PolicyKit1.Error.Cancelled";
  EXPECT(UserVerificationFromPolkit(e, action).result == UV::kCancelled);
  e.dbus_error = "";
  e.message = "";
  o = UserVerificationFromPolkit(e, action);
  EXPECT(o.result == UV::kUnavailable && Contains(o.reason, "system bus"));

  UserVerificationOutcome v;
  v.result = UV::kVerified;
  EXPECT(KeyStatusFromUserVerification(v) == KeyStatus::kOk);
  v.result = UV::kCancelled;
  EXPECT(KeyStatusFromUserVerification(v) == KeyStatus::kCancelled);
  v.result = UV::kFailed;
  EXPECT(KeyStatusFromUserVerification(v) == KeyStatus::kCancelled);
  v.result = UV::kUnavailable;
  EXPECT(KeyStatusFromUserVerification(v) == KeyStatus::kUnavailable);

  EXPECT(UserVerificationTimeout(0) == kUserVerificationDefaultTimeoutMs);
  EXPECT(UserVerificationTimeout(5000) == 5000);
  EXPECT(UserVerificationTimeout(UINT32_MAX) == kUserVerificationMaxTimeoutMs);
}

void TestProcStat() {
  uint64_t t = 0;
  // Fields 3..21 after the comm, then starttime (22).
  std::string tail =
      " S 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 987654 19 20\n";
  EXPECT(ParseProcStatStartTime("42 (laufey)" + tail, &t) && t == 987654);
  // A comm with spaces and parentheses.
  EXPECT(ParseProcStatStartTime("42 (a) (b c) d)" + tail, &t) && t == 987654);
  EXPECT(!ParseProcStatStartTime("42 laufey" + tail, &t));
  EXPECT(!ParseProcStatStartTime("42 (laufey) S 1 2 3", &t));
  EXPECT(!ParseProcStatStartTime(
      "42 (laufey) S 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 9x 19", &t));
  EXPECT(!ParseProcStatStartTime(
      "42 (x) S 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 "
      "99999999999999999999999 19",
      &t));
}

struct Answered {
  std::atomic<int> calls{0};
  int32_t result = -1;
  std::string reason;
};

void OnVerified(void* user_data, int32_t result, const char* reason) {
  auto* a = static_cast<Answered*>(user_data);
  a->result = result;
  a->reason = reason ? reason : "";
  a->calls++;
}

void TestAbiArguments() {
  char* out = reinterpret_cast<char*>(1);
  char* reason = nullptr;
  // Each refusal answers before any OS call.
  EXPECT(KeyCreateForAbi("", 0, &out, &reason) == LAUFEY_KEY_FAILED);
  EXPECT(out == nullptr && Contains(Take(reason), "empty"));
  EXPECT(KeyCreateForAbi(nullptr, 0, nullptr, nullptr) == LAUFEY_KEY_FAILED);
  EXPECT(KeyCreateForAbi("k", 1u << 7, &out, &reason) == LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "flags"));

  auto sign = [&](const char* tag, const char* data, uint32_t format,
                  const char* action) {
    out = reinterpret_cast<char*>(1);
    return KeySignForAbi(nullptr, tag, data, format, "p", action, 0, &out,
                         &reason);
  };
  EXPECT(sign("a b", "ZGF0YQ", LAUFEY_KEY_SIGNATURE_DER, nullptr) ==
         LAUFEY_KEY_FAILED);
  EXPECT(out == nullptr);
  Take(reason);
  EXPECT(sign("k", "ZGF0YQ", 7, nullptr) == LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "format"));
  EXPECT(sign("k", "ZGF0YQ", LAUFEY_KEY_SIGNATURE_RAW, "Not.Valid") ==
         LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "polkit"));
  EXPECT(sign("k", "not base64!", LAUFEY_KEY_SIGNATURE_DER, nullptr) ==
         LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "base64url"));
  EXPECT(sign("k", "", LAUFEY_KEY_SIGNATURE_DER, nullptr) == LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "empty"));
  EXPECT(sign("k", nullptr, LAUFEY_KEY_SIGNATURE_DER, nullptr) ==
         LAUFEY_KEY_FAILED);
  Take(reason);
  std::string huge = Base64UrlEncode(
      std::vector<uint8_t>(LAUFEY_KEY_MAX_SIGN_BYTES + 1, 0x41));
  EXPECT(sign("k", huge.c_str(), LAUFEY_KEY_SIGNATURE_DER, nullptr) ==
         LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "too long"));
  std::string longer(1 << 20, 'A');
  EXPECT(sign("k", longer.c_str(), LAUFEY_KEY_SIGNATURE_DER, nullptr) ==
         LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "too long"));

  EXPECT(KeyGetForAbi("", &out, &reason) == LAUFEY_KEY_FAILED);
  EXPECT(out == nullptr);
  Take(reason);
  EXPECT(KeyDeleteForAbi("x|y", &reason) == LAUFEY_KEY_FAILED);
  Take(reason);
  EXPECT(KeyListForAbi("x y", &out, &reason) == LAUFEY_KEY_FAILED);
  EXPECT(out == nullptr);
  Take(reason);

  out = reinterpret_cast<char*>(1);
  EXPECT(KeySignWindowNotFound(9, &out, &reason) == LAUFEY_KEY_FAILED);
  EXPECT(out == nullptr && Take(reason) == "window 9 not found");

  // verify_user: refusals answer synchronously, exactly once.
  Answered empty;
  VerifyUserForAbi(nullptr, "", nullptr, 0, OnVerified, &empty);
  EXPECT(empty.calls == 1 && empty.result == LAUFEY_USER_VERIFICATION_FAILED);
  EXPECT(Contains(empty.reason, "reason"));
  Answered bad_action;
  VerifyUserForAbi(nullptr, "Sign in", "BAD", 0, OnVerified, &bad_action);
  EXPECT(bad_action.calls == 1 &&
         bad_action.result == LAUFEY_USER_VERIFICATION_FAILED);
  Answered no_window;
  VerifyUserWindowNotFound(4, OnVerified, &no_window);
  EXPECT(no_window.calls == 1 &&
         no_window.result == LAUFEY_USER_VERIFICATION_FAILED &&
         no_window.reason == "window 4 not found");
  // A NULL callback is a no-op.
  VerifyUserForAbi(nullptr, "", nullptr, 0, nullptr, nullptr);
  VerifyUserWindowNotFound(4, nullptr, nullptr);
}

}  // namespace

int main() {
  TestTagsAndNames();
  TestCose();
  TestDer();
  TestDocuments();
  TestMappings();
  TestProcStat();
  TestAbiArguments();
  std::printf("laufey_platform_authenticator_test: ok\n");
  return 0;
}
