// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator (API 64): the OS verifying the user and
// P-256 signing keys the OS holds, for an app that is the authenticator
// behind its WebAuthn provider (laufey_webauthn_provider.h). The C ABI's
// authenticator_capabilities / verify_user / key_create / key_sign /
// key_get / key_delete / key_list.
//
// This file holds what is not an OS call (argument checks, ECDSA's DER and
// raw forms, the COSE public key, the key documents, the OS answers mapped
// onto the results) and declares the OS halves:
//
//   - macOS (platform_authenticator_mac.mm): LocalAuthentication's
//     device-owner authentication; Secure Enclave keys in the data-protection
//     keychain (an app signed with a keychain access group), else software
//     keys there or, unsigned, in the login keychain (kept from other apps,
//     not from the app itself);
//   - Windows (platform_authenticator_win.cc): Windows Hello's
//     UserConsentVerifier owned by a window; NCrypt keys in the Microsoft
//     Platform Crypto Provider (TPM), else the Software Key Storage Provider;
//   - Linux (platform_authenticator_linux.cc): polkit's CheckAuthorization
//     of an action the app installs; software keys whose scalar is sealed in
//     the Secret Service (the secure store, laufey_secret_store.h), the
//     ECDSA arithmetic in liblaufey_webauthn.so (webauthn-linux/, RustCrypto's
//     p256, already there for security keys).
//
// Key names carry the app id (LaunchAppId) and whether every signature
// needs the user verified: `laufey-key|<app id>|<u|n>|<tag>` (the Keychain's
// application tag, the NCrypt key name; on Linux the store's items are the
// app's already). Nothing here logs: data, signatures and keys never reach
// stderr, and messages name no values.

#ifndef LAUFEY_PLATFORM_AUTHENTICATOR_H_
#define LAUFEY_PLATFORM_AUTHENTICATOR_H_

#include <laufey.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace laufey_common {

// --- Results -----------------------------------------------------------------

// The LAUFEY_USER_VERIFICATION_* results.
enum class UserVerification {
  kVerified = LAUFEY_USER_VERIFICATION_VERIFIED,
  kCancelled = LAUFEY_USER_VERIFICATION_CANCELLED,
  kUnavailable = LAUFEY_USER_VERIFICATION_UNAVAILABLE,
  kFailed = LAUFEY_USER_VERIFICATION_FAILED,
};

struct UserVerificationOutcome {
  UserVerification result = UserVerification::kFailed;
  std::string reason;  // empty for kVerified
};

// The LAUFEY_KEY_* statuses.
enum class KeyStatus {
  kOk = LAUFEY_KEY_OK,
  kNotFound = LAUFEY_KEY_NOT_FOUND,
  kUnavailable = LAUFEY_KEY_UNAVAILABLE,
  kFailed = LAUFEY_KEY_FAILED,
  kCancelled = LAUFEY_KEY_CANCELLED,
  kExists = LAUFEY_KEY_EXISTS,
};

// Where a key's private half lives.
enum class KeyProtection { kSecureEnclave, kTpm, kSoftware };
// Who makes sure the user is verified before a signature: no one, the OS
// (the key is unusable without it), or laufey (verify_user first).
enum class KeyUserVerification { kNone, kOs, kApp };

const char* KeyProtectionName(KeyProtection p);  // "secure-enclave", ...
const char* KeyUserVerificationName(KeyUserVerification v);  // "none", ...

struct PlatformKey {
  std::string tag;
  KeyProtection protection = KeyProtection::kSoftware;
  KeyUserVerification user_verification = KeyUserVerification::kNone;
  std::vector<uint8_t> public_key;  // SEC1 uncompressed: 0x04 || X || Y
};

// A user verification's default and longest wait.
constexpr uint32_t kUserVerificationDefaultTimeoutMs = 120000;
constexpr uint32_t kUserVerificationMaxTimeoutMs = 600000;
// 0 -> the default; longer -> the maximum.
uint32_t UserVerificationTimeout(uint32_t timeout_ms);

// --- Arguments
// -----------------------------------------------------------------

// 1..LAUFEY_KEY_MAX_TAG_BYTES of A-Z a-z 0-9 . _ -.
bool ValidKeyTag(const std::string& tag, std::string* why);
// "" or a valid tag's characters (key_list's prefix).
bool ValidKeyTagPrefix(const std::string& prefix, std::string* why);
// A polkit action id as polkit takes them (polkitbackendinteractiveauthority.c
// refuses others): 1..255 of a-z 0-9 . -, with a dot, not starting or
// ending with one.
bool ValidPolkitActionId(const std::string& action, std::string* why);

// The key's name in the OS store (`laufey-key|<app id>|<u|n>|<tag>`), and
// back: false for a name that isn't one of this app's keys.
std::string PlatformKeyName(const std::string& app_id, const std::string& tag,
                            bool require_user_verification);
bool ParsePlatformKeyName(const std::string& app_id, const std::string& name,
                          std::string* tag, bool* require_user_verification);

// --- Encodings
// -------------------------------------------------------------------

// A SEC1 uncompressed P-256 point's shape (65 bytes, 0x04 first). The curve
// equation isn't checked: points come from the OS or the library.
bool IsP256Point(const std::vector<uint8_t>& point);
// The point as a COSE_Key (RFC 9053, CTAP2 canonical order):
// {1: 2 (EC2), 3: -7 (ES256), -1: 1 (P-256), -2: x, -3: y}, 77 bytes;
// empty for a malformed point.
std::vector<uint8_t> CoseEs256PublicKey(const std::vector<uint8_t>& point);
// ECDSA signatures: raw r || s (64 bytes, IEEE P1363) to DER (an X9.62
// Ecdsa-Sig-Value: SEQUENCE { INTEGER r, INTEGER s }, minimal integers);
// empty for a malformed input (wrong length, r or s zero).
std::vector<uint8_t> EcdsaRawToDer(const std::vector<uint8_t>& raw);
// And back, strictly: one SEQUENCE, two positive minimally encoded
// INTEGERs of at most 32 significant bytes, nothing after it.
bool EcdsaDerToRaw(const std::vector<uint8_t>& der, std::vector<uint8_t>* raw);

// The key's document (laufey.h, key_create) and a list of them.
std::string PlatformKeyJson(const PlatformKey& key);
std::string PlatformKeyListJson(std::vector<PlatformKey> keys);  // by tag

// Overwrites secret bytes before they are freed.
void WipeSecret(std::string* s);
void WipeSecret(std::vector<uint8_t>* v);

// --- The OS answers, mapped
// -------------------------------------------------------

// LocalAuthentication's LAError codes (LAError.h; the values are fixed) and
// NSError's description.
UserVerificationOutcome UserVerificationFromLaError(long code,
                                                    const std::string& what);
// Windows.Security.Credentials.UI: UserConsentVerifierAvailability (for the
// availability check; Available is kVerified) and
// UserConsentVerificationResult.
UserVerificationOutcome UserVerificationFromWindowsAvailability(int value);
UserVerificationOutcome UserVerificationFromWindowsResult(int value);

// polkit's CheckAuthorization answer, or the D-Bus error instead of one.
struct PolkitAnswer {
  bool replied = false;  // false: `dbus_error` / `message` say why
  bool authorized = false;
  bool challenge = false;  // is_challenge: an agent would have to ask
  bool dismissed = false;  // details["polkit.dismissed"]
  bool timed_out = false;  // no answer within the timeout (cancelled then)
  std::string dbus_error;  // the error name ("" for a local failure)
  std::string message;     // the error's message
};
UserVerificationOutcome UserVerificationFromPolkit(const PolkitAnswer& answer,
                                                   const std::string& action);

// The process's start time in clock ticks since boot (field 22 of
// /proc/<pid>/stat, whose second field may hold spaces and parentheses);
// false for text that isn't a stat line. polkit's unix-process subject.
bool ParseProcStatStartTime(const std::string& stat, uint64_t* start_time);

// A user verification's result as a key operation's status (kVerified is
// kOk: go on and sign).
KeyStatus KeyStatusFromUserVerification(const UserVerificationOutcome& o);

// --- The OS halves (one per OS; elsewhere: unavailable)
// -----------------------------

// LAUFEY_AUTHENTICATOR_CAP_* bits; `reason` why user verification or
// hardware keys are missing ("" when nothing is). May block briefly.
uint32_t PlatformAuthenticatorCapabilities(std::string* reason);

// Blocks until the user verifies, dismisses, or `timeout_ms` (already
// clamped) passes. `native_window`: the HWND owning Windows Hello's dialog
// (nullptr: the app's foreground or first visible window); unused
// elsewhere. Never on the UI thread.
UserVerificationOutcome VerifyUserBlocking(void* native_window,
                                           const std::string& reason,
                                           const std::string& polkit_action,
                                           uint32_t timeout_ms);

// The key operations, arguments already checked. Block (never on the UI
// thread). `der` is the DER signature.
KeyStatus PlatformKeyCreate(const std::string& tag, uint32_t flags,
                            PlatformKey* key, std::string* reason);
KeyStatus PlatformKeySign(void* native_window, const std::string& tag,
                          const std::vector<uint8_t>& data,
                          const std::string& prompt,
                          const std::string& polkit_action, uint32_t timeout_ms,
                          std::vector<uint8_t>* der, std::string* reason);
KeyStatus PlatformKeyGet(const std::string& tag, PlatformKey* key,
                         std::string* reason);
KeyStatus PlatformKeyDelete(const std::string& tag, std::string* reason);
KeyStatus PlatformKeyList(const std::string& prefix,
                          std::vector<PlatformKey>* keys, std::string* reason);

// --- The C ABI entry points
// ----------------------------------------------------------

// laufey.h's calls with C strings: arguments checked here, the out strings
// malloc'd for string_free. `native_window` as for VerifyUserBlocking (the
// backend resolved the window id).
uint32_t AuthenticatorCapabilitiesForAbi(char** reason);
void VerifyUserForAbi(void* native_window, const char* reason,
                      const char* polkit_action, uint32_t timeout_ms,
                      laufey_user_verification_fn callback, void* user_data);
int32_t KeyCreateForAbi(const char* tag, uint32_t flags, char** key_json,
                        char** reason);
int32_t KeySignForAbi(void* native_window, const char* tag,
                      const char* data_b64url, uint32_t format,
                      const char* prompt, const char* polkit_action,
                      uint32_t timeout_ms, char** signature_b64url,
                      char** reason);
int32_t KeyGetForAbi(const char* tag, char** key_json, char** reason);
int32_t KeyDeleteForAbi(const char* tag, char** reason);
int32_t KeyListForAbi(const char* tag_prefix, char** keys_json, char** reason);

// A window id the backend couldn't resolve: the verify_user answer
// (FAILED, "window <id> not found"), synchronously.
void VerifyUserWindowNotFound(uint32_t window_id,
                              laufey_user_verification_fn callback,
                              void* user_data);
// And key_sign's answer for it: LAUFEY_KEY_FAILED, `*signature_b64url`
// NULL.
int32_t KeySignWindowNotFound(uint32_t window_id, char** signature_b64url,
                              char** reason);

// --- Tests
// --------------------------------------------------------------------------

#if defined(__linux__)
// The store a Linux software key is sealed in: the Secret Service (the
// secure store) unless a test puts its own here (nullptr restores it).
// Accounts are `key:<tag>` and `index`.
struct SoftKeyStore {
  std::function<int(const std::string& account, std::string* value,
                    std::string* reason)>
      lookup;  // a SecretStatus
  std::function<int(const std::string& account, const std::string& label,
                    const std::string& value, std::string* reason)>
      store;
  std::function<int(const std::string& account, std::string* reason)> remove;
};
void SetSoftKeyStoreForTesting(const SoftKeyStore* store);
// polkit on the bus at `address` (a test's) instead of the system bus;
// nullptr restores it.
void SetPolkitBusAddressForTesting(const char* address);
#endif

#if defined(__APPLE__)
// The login keychain for every key, as an app without a keychain access
// group has (tests are unsigned anyway; this keeps a signed test run from
// writing to the data-protection keychain).
void SetPlatformKeysLoginKeychainForTesting(bool on);
#endif

}  // namespace laufey_common

#endif  // LAUFEY_PLATFORM_AUTHENTICATOR_H_
