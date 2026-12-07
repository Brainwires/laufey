// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator on macOS (platform_authenticator_mac.mm), headless
// and without a prompt: this unsigned test has no keychain access group, so
//   - its keys are software keys in the login keychain: made (never
//     extractable), refused a second time (EXISTS), read back, listed by
//     prefix, used (each signature verified with Security.framework against
//     the key's public point, DER and raw), and deleted;
//   - a Secure Enclave key (LAUFEY_KEY_HARDWARE_ONLY) is UNAVAILABLE, naming
//     the keychain access group, never an obscure failure;
//   - a key needing user verification is laufey's to gate ("app"); it is
//     made and deleted, never used (that would ask the user);
//   - the capabilities name keys and no Secure Enclave keys, and asking
//     LocalAuthentication whether it could verify the user prompts no one.
// Exits 77 (skipped) when the login keychain can't hold a key here (a CI
// session without one) unless LAUFEY_KEYS_TEST_REQUIRE=1.

#include "laufey_platform_authenticator.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "laufey_launch_config.h"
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

std::string Take(char* s) {
  std::string out = s ? s : "";
  std::free(s);
  return out;
}

bool Contains(const std::string& s, const char* part) {
  return s.find(part) != std::string::npos;
}

// A member of a key document (the documents are flat, no escapes).
std::string Member(const std::string& json, const std::string& name) {
  std::string key = "\"" + name + "\":\"";
  size_t at = json.find(key);
  if (at == std::string::npos)
    return "";
  at += key.size();
  return json.substr(at, json.find('"', at) - at);
}

// Verifies `der` over `data` with the SEC1 point, as a relying party would.
bool Verifies(const std::vector<uint8_t>& point,
              const std::vector<uint8_t>& data,
              const std::vector<uint8_t>& der) {
  NSDictionary* attrs = @{
    (id)kSecAttrKeyType : (id)kSecAttrKeyTypeECSECPrimeRandom,
    (id)kSecAttrKeyClass : (id)kSecAttrKeyClassPublic,
    (id)kSecAttrKeySizeInBits : @256,
  };
  SecKeyRef pub = SecKeyCreateWithData(
      (__bridge CFDataRef)[NSData dataWithBytes:point.data()
                                         length:point.size()],
      (__bridge CFDictionaryRef)attrs, nullptr);
  if (!pub)
    return false;
  bool ok = SecKeyVerifySignature(
      pub, kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
      (__bridge CFDataRef)[NSData dataWithBytes:data.data() length:data.size()],
      (__bridge CFDataRef)[NSData dataWithBytes:der.data() length:der.size()],
      nullptr);
  CFRelease(pub);
  return ok;
}

}  // namespace

int main() {
  @autoreleasepool {
    SetPlatformKeysLoginKeychainForTesting(true);
    const std::string prefix = "laufey-test-" + std::to_string(getpid()) + "-";
    const std::string tag = prefix + "a";
    const std::string uv_tag = prefix + "uv";
    bool require =
        std::getenv("LAUFEY_KEYS_TEST_REQUIRE") &&
        std::strcmp(std::getenv("LAUFEY_KEYS_TEST_REQUIRE"), "1") == 0;

    // --- Capabilities (no prompt) -------------------------------------------
    char* reason = nullptr;
    uint32_t caps = AuthenticatorCapabilitiesForAbi(&reason);
    std::string why = Take(reason);
    EXPECT(caps & LAUFEY_AUTHENTICATOR_CAP_KEYS);
    EXPECT(!(caps & LAUFEY_AUTHENTICATOR_CAP_KEYS_SECURE_ENCLAVE));
    EXPECT(!(caps & LAUFEY_AUTHENTICATOR_CAP_KEYS_BOUND_USER_VERIFICATION));
    EXPECT(!(caps & LAUFEY_AUTHENTICATOR_CAP_KEYS_TPM));
    EXPECT(Contains(why, "keychain access group"));
    std::printf("capabilities 0x%x (%s)\n", caps, why.c_str());

    // --- A software key
    // --------------------------------------------------------
    char* json = nullptr;
    int32_t st = KeyCreateForAbi(tag.c_str(), 0, &json, &reason);
    if (st != LAUFEY_KEY_OK) {
      std::string r = Take(reason);
      if (!require) {
        std::printf("laufey_platform_authenticator_mac_test: no login "
                    "keychain here (%s), skipped\n",
                    r.c_str());
        return 77;
      }
      std::fprintf(stderr, "key_create: %d %s\n", st, r.c_str());
      return 1;
    }
    std::string doc = Take(json);
    EXPECT(Member(doc, "tag") == tag);
    EXPECT(Member(doc, "protection") == "software");
    EXPECT(Member(doc, "userVerification") == "none");
    EXPECT(Contains(doc, "\"algorithm\":-7"));
    std::vector<uint8_t> point, cose;
    EXPECT(Base64UrlDecode(Member(doc, "publicKey"), &point));
    EXPECT(IsP256Point(point));
    EXPECT(Base64UrlDecode(Member(doc, "cosePublicKey"), &cose));
    EXPECT(cose == CoseEs256PublicKey(point));

    EXPECT(KeyCreateForAbi(tag.c_str(), 0, &json, &reason) ==
           LAUFEY_KEY_EXISTS);
    EXPECT(json == nullptr);
    Take(reason);

    // --- The Secure Enclave, refused with why --------------------------------
    EXPECT(KeyCreateForAbi((prefix + "se").c_str(), LAUFEY_KEY_HARDWARE_ONLY,
                           &json, &reason) == LAUFEY_KEY_UNAVAILABLE);
    EXPECT(json == nullptr);
    EXPECT(Contains(Take(reason), "keychain access group"));

    EXPECT(KeyGetForAbi(tag.c_str(), &json, &reason) == LAUFEY_KEY_OK);
    EXPECT(Take(json) == doc && reason == nullptr);

    // The key is the keychain item named for its tag. (The login keychain
    // doesn't hold kSecAttrIsExtractable against the app that made the key:
    // SecKeyCopyExternalRepresentation answers its bytes, so nothing here
    // claims otherwise; Secure Enclave keys are the ones that never leave.)
    NSDictionary* query = @{
      (id)kSecClass : (id)kSecClassKey,
      (id)kSecAttrKeyClass : (id)kSecAttrKeyClassPrivate,
      (id)kSecAttrApplicationTag : [[NSString
          stringWithUTF8String:PlatformKeyName(LaunchAppId(), tag, false)
                                   .c_str()]
          dataUsingEncoding:NSUTF8StringEncoding],
      (id)kSecReturnRef : @YES,
    };
    CFTypeRef ref = nullptr;
    EXPECT(SecItemCopyMatching((__bridge CFDictionaryRef)query, &ref) ==
           errSecSuccess);
    CFRelease(ref);

    // --- Signatures
    // --------------------------------------------------------------
    std::vector<uint8_t> data = {'a', 'u', 't', 'h', 0, 1, 2, 3};
    std::string data64 = Base64UrlEncode(data);
    char* sig = nullptr;
    EXPECT(KeySignForAbi(nullptr, tag.c_str(), data64.c_str(),
                         LAUFEY_KEY_SIGNATURE_DER, "Use your passkey", nullptr,
                         0, &sig, &reason) == LAUFEY_KEY_OK);
    std::vector<uint8_t> der, raw;
    EXPECT(Base64UrlDecode(Take(sig), &der));
    EXPECT(Verifies(point, data, der));
    std::vector<uint8_t> other = data;
    other[0] ^= 1;
    EXPECT(!Verifies(point, other, der));
    EXPECT(KeySignForAbi(nullptr, tag.c_str(), data64.c_str(),
                         LAUFEY_KEY_SIGNATURE_RAW, "", nullptr, 0, &sig,
                         &reason) == LAUFEY_KEY_OK);
    EXPECT(Base64UrlDecode(Take(sig), &raw) && raw.size() == 64);
    EXPECT(Verifies(point, data, EcdsaRawToDer(raw)));

    // --- A key laufey gates ("app")
    // -----------------------------------------------
    EXPECT(KeyCreateForAbi(uv_tag.c_str(), LAUFEY_KEY_REQUIRE_USER_VERIFICATION,
                           &json, &reason) == LAUFEY_KEY_OK);
    doc = Take(json);
    EXPECT(Member(doc, "userVerification") == "app");

    // --- Listing
    // ---------------------------------------------------------------------
    char* list = nullptr;
    EXPECT(KeyListForAbi(prefix.c_str(), &list, &reason) == LAUFEY_KEY_OK);
    std::string keys = Take(list);
    EXPECT(keys.find("\"tag\":\"" + tag + "\"") <
           keys.find("\"tag\":\"" + uv_tag + "\""));
    EXPECT(keys.find("\"tag\":\"" + uv_tag + "\"") != std::string::npos);
    EXPECT(KeyListForAbi((prefix + "zzz").c_str(), &list, &reason) ==
           LAUFEY_KEY_OK);
    EXPECT(Take(list) == "[]");

    // --- Deletion
    // ----------------------------------------------------------------------
    EXPECT(KeyDeleteForAbi(tag.c_str(), &reason) == LAUFEY_KEY_OK);
    EXPECT(KeyDeleteForAbi(uv_tag.c_str(), &reason) == LAUFEY_KEY_OK);
    EXPECT(KeyGetForAbi(tag.c_str(), &json, &reason) == LAUFEY_KEY_NOT_FOUND);
    EXPECT(json == nullptr && Contains(Take(reason), "no key"));
    EXPECT(KeyDeleteForAbi(tag.c_str(), &reason) == LAUFEY_KEY_NOT_FOUND);
    Take(reason);
    EXPECT(KeySignForAbi(nullptr, tag.c_str(), data64.c_str(),
                         LAUFEY_KEY_SIGNATURE_DER, "", nullptr, 0, &sig,
                         &reason) == LAUFEY_KEY_NOT_FOUND);
    EXPECT(sig == nullptr);
    Take(reason);
    EXPECT(KeyListForAbi(prefix.c_str(), &list, &reason) == LAUFEY_KEY_OK);
    EXPECT(Take(list) == "[]");

    std::printf("laufey_platform_authenticator_mac_test: ok\n");
    return 0;
  }
}
