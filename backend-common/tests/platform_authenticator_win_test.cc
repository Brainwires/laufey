// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator on Windows (platform_authenticator_win.cc),
// headless and without a prompt:
//   - NCrypt keys: made in the TPM when the capabilities say there is one
//     (else software), refused a second time (EXISTS), read back, listed by
//     prefix, used (each signature verified with BCrypt against the key's
//     public point, DER and raw), and deleted;
//   - LAUFEY_KEY_HARDWARE_ONLY without a TPM is UNAVAILABLE, with why;
//   - a key needing user verification is laufey's to gate ("app"); it is
//     made and deleted, never used (that would show Windows Hello);
//   - the capabilities ask Windows Hello whether it could verify, which
//     shows nothing.
// Exits 77 (skipped) where the Software Key Storage Provider can't make a
// key (a session without a user profile) unless LAUFEY_KEYS_TEST_REQUIRE=1.

#include "laufey_platform_authenticator.h"

#include <windows.h>

#include <bcrypt.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "laufey_notifications.h"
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

std::string Member(const std::string& json, const std::string& name) {
  std::string key = "\"" + name + "\":\"";
  size_t at = json.find(key);
  if (at == std::string::npos)
    return "";
  at += key.size();
  return json.substr(at, json.find('"', at) - at);
}

// Verifies the raw r || s over SHA-256(data) with the SEC1 point.
bool Verifies(const std::vector<uint8_t>& point,
              const std::vector<uint8_t>& data,
              const std::vector<uint8_t>& raw) {
  if (point.size() != 65 || raw.size() != 64)
    return false;
  BCRYPT_ALG_HANDLE alg = nullptr;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr,
                                  0) != 0)
    return false;
  std::vector<uint8_t> blob(sizeof(BCRYPT_ECCKEY_BLOB));
  auto* header = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(blob.data());
  header->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
  header->cbKey = 32;
  blob.insert(blob.end(), point.begin() + 1, point.end());
  BCRYPT_KEY_HANDLE key = nullptr;
  bool ok = false;
  if (BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key,
                          blob.data(), static_cast<ULONG>(blob.size()),
                          0) == 0) {
    std::string digest = Sha256Digest(std::string(data.begin(), data.end()));
    std::vector<uint8_t> sig = raw;
    ok = BCryptVerifySignature(key, nullptr,
                               reinterpret_cast<PUCHAR>(&digest[0]),
                               static_cast<ULONG>(digest.size()), sig.data(),
                               static_cast<ULONG>(sig.size()), 0) == 0;
    BCryptDestroyKey(key);
  }
  BCryptCloseAlgorithmProvider(alg, 0);
  return ok;
}

}  // namespace

int main() {
  const std::string prefix =
      "laufey-test-" + std::to_string(GetCurrentProcessId()) + "-";
  const std::string tag = prefix + "a";
  const std::string uv_tag = prefix + "uv";
  bool require = std::getenv("LAUFEY_KEYS_TEST_REQUIRE") &&
                 std::strcmp(std::getenv("LAUFEY_KEYS_TEST_REQUIRE"), "1") == 0;

  // --- Capabilities (nothing shown)
  // -------------------------------------------
  char* reason = nullptr;
  uint32_t caps = AuthenticatorCapabilitiesForAbi(&reason);
  std::string why = Take(reason);
  EXPECT(caps & LAUFEY_AUTHENTICATOR_CAP_KEYS);
  EXPECT(!(caps & LAUFEY_AUTHENTICATOR_CAP_KEYS_SECURE_ENCLAVE));
  EXPECT(!(caps & LAUFEY_AUTHENTICATOR_CAP_KEYS_BOUND_USER_VERIFICATION));
  bool tpm = caps & LAUFEY_AUTHENTICATOR_CAP_KEYS_TPM;
  if (!(caps & LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION))
    EXPECT(!why.empty());  // Windows Hello says why it can't
  std::printf("capabilities 0x%x (%s)\n", caps, why.c_str());

  // --- A key
  // -------------------------------------------------------------------
  char* json = nullptr;
  int32_t st = KeyCreateForAbi(tag.c_str(), 0, &json, &reason);
  if (st != LAUFEY_KEY_OK) {
    std::string r = Take(reason);
    if (!require) {
      std::printf(
          "laufey_platform_authenticator_win_test: no key storage "
          "here (%s), skipped\n",
          r.c_str());
      return 77;
    }
    std::fprintf(stderr, "key_create: %d %s\n", st, r.c_str());
    return 1;
  }
  std::string doc = Take(json);
  EXPECT(Member(doc, "tag") == tag);
  EXPECT(Member(doc, "protection") == (tpm ? "tpm" : "software"));
  EXPECT(Member(doc, "userVerification") == "none");
  std::vector<uint8_t> point, cose;
  EXPECT(Base64UrlDecode(Member(doc, "publicKey"), &point) &&
         IsP256Point(point));
  EXPECT(Base64UrlDecode(Member(doc, "cosePublicKey"), &cose) &&
         cose == CoseEs256PublicKey(point));
  EXPECT(KeyCreateForAbi(tag.c_str(), 0, &json, &reason) == LAUFEY_KEY_EXISTS);
  Take(reason);
  EXPECT(KeyGetForAbi(tag.c_str(), &json, &reason) == LAUFEY_KEY_OK);
  EXPECT(Take(json) == doc);

  if (!tpm) {
    EXPECT(KeyCreateForAbi((prefix + "hw").c_str(), LAUFEY_KEY_HARDWARE_ONLY,
                           &json, &reason) == LAUFEY_KEY_UNAVAILABLE);
    EXPECT(json == nullptr && Contains(Take(reason), "TPM"));
  }

  // --- Signatures
  // ----------------------------------------------------------------
  std::vector<uint8_t> data = {'a', 'u', 't', 'h', 0, 1, 2, 3};
  std::string data64 = Base64UrlEncode(data);
  char* sig = nullptr;
  EXPECT(KeySignForAbi(nullptr, tag.c_str(), data64.c_str(),
                       LAUFEY_KEY_SIGNATURE_DER, "", nullptr, 0, &sig,
                       &reason) == LAUFEY_KEY_OK);
  std::vector<uint8_t> der, raw;
  EXPECT(Base64UrlDecode(Take(sig), &der) && EcdsaDerToRaw(der, &raw));
  EXPECT(Verifies(point, data, raw));
  std::vector<uint8_t> other = data;
  other[0] ^= 1;
  EXPECT(!Verifies(point, other, raw));
  EXPECT(KeySignForAbi(nullptr, tag.c_str(), data64.c_str(),
                       LAUFEY_KEY_SIGNATURE_RAW, "", nullptr, 0, &sig,
                       &reason) == LAUFEY_KEY_OK);
  EXPECT(Base64UrlDecode(Take(sig), &raw) && raw.size() == 64);
  EXPECT(Verifies(point, data, raw));

  // --- A key laufey gates ("app")
  // ---------------------------------------------------
  EXPECT(KeyCreateForAbi(uv_tag.c_str(), LAUFEY_KEY_REQUIRE_USER_VERIFICATION,
                         &json, &reason) == LAUFEY_KEY_OK);
  EXPECT(Member(Take(json), "userVerification") == "app");

  // --- Listing
  // ------------------------------------------------------------------------
  char* list = nullptr;
  EXPECT(KeyListForAbi(prefix.c_str(), &list, &reason) == LAUFEY_KEY_OK);
  std::string keys = Take(list);
  size_t a = keys.find("\"tag\":\"" + tag + "\"");
  size_t b = keys.find("\"tag\":\"" + uv_tag + "\"");
  EXPECT(a != std::string::npos && b != std::string::npos && a < b);
  EXPECT(KeyListForAbi((prefix + "zzz").c_str(), &list, &reason) ==
         LAUFEY_KEY_OK);
  EXPECT(Take(list) == "[]");

  // --- Deletion
  // -------------------------------------------------------------------------
  EXPECT(KeyDeleteForAbi(tag.c_str(), &reason) == LAUFEY_KEY_OK);
  EXPECT(KeyDeleteForAbi(uv_tag.c_str(), &reason) == LAUFEY_KEY_OK);
  EXPECT(KeyGetForAbi(tag.c_str(), &json, &reason) == LAUFEY_KEY_NOT_FOUND);
  EXPECT(json == nullptr);
  Take(reason);
  EXPECT(KeyDeleteForAbi(tag.c_str(), &reason) == LAUFEY_KEY_NOT_FOUND);
  Take(reason);
  EXPECT(KeyListForAbi(prefix.c_str(), &list, &reason) == LAUFEY_KEY_OK);
  EXPECT(Take(list) == "[]");

  std::printf("laufey_platform_authenticator_win_test: ok\n");
  return 0;
}
