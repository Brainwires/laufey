// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator's engine-independent half: argument checks,
// encodings, the OS answers mapped onto the results, and the C ABI entry
// points. See laufey_platform_authenticator.h.

#include "laufey_platform_authenticator.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>

#include "laufey_notifications.h"
#include "laufey_passkey.h"

namespace laufey_common {

namespace {

constexpr char kKeyNamePrefix[] = "laufey-key|";

bool TagChar(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

char* Dup(const std::string& s) {
  char* out = static_cast<char*>(std::malloc(s.size() + 1));
  if (out)
    std::memcpy(out, s.c_str(), s.size() + 1);
  return out;
}

void SetOut(char** out, const std::string& s) {
  if (out)
    *out = s.empty() ? nullptr : Dup(s);
}

int32_t Answer(KeyStatus status, const std::string& reason, char** reason_out) {
  if (reason_out)
    *reason_out =
        (status == KeyStatus::kOk || reason.empty()) ? nullptr : Dup(reason);
  return static_cast<int32_t>(status);
}

// An INTEGER's content octets for an unsigned big-endian value: leading
// zeros dropped, one 0x00 put back when the top bit is set.
std::vector<uint8_t> DerUnsigned(const uint8_t* p, size_t n) {
  size_t i = 0;
  while (i + 1 < n && p[i] == 0)
    ++i;
  std::vector<uint8_t> out;
  if (p[i] & 0x80)
    out.push_back(0);
  out.insert(out.end(), p + i, p + n);
  return out;
}

bool AllZero(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (p[i])
      return false;
  return true;
}

// One INTEGER at `*pos`, as 32 big-endian bytes appended to `out`.
bool ReadDerUnsigned(const std::vector<uint8_t>& der, size_t* pos,
                     std::vector<uint8_t>* out) {
  size_t i = *pos;
  if (i + 2 > der.size() || der[i] != 0x02)
    return false;
  size_t len = der[i + 1];
  i += 2;
  if (len == 0 || len > 33 || i + len > der.size())
    return false;
  const uint8_t* v = der.data() + i;
  *pos = i + len;
  if (v[0] & 0x80)
    return false;  // negative
  if (len > 1 && v[0] == 0 && !(v[1] & 0x80))
    return false;  // not minimal
  if (len > 1 && v[0] == 0) {
    ++v;
    --len;
  }
  if (len > 32 || AllZero(v, len))
    return false;  // too large, or zero
  out->insert(out->end(), 32 - len, 0);
  out->insert(out->end(), v, v + len);
  return true;
}

UserVerificationOutcome Outcome(UserVerification r, std::string why) {
  UserVerificationOutcome o;
  o.result = r;
  o.reason = r == UserVerification::kVerified ? "" : std::move(why);
  return o;
}

}  // namespace

const char* KeyProtectionName(KeyProtection p) {
  switch (p) {
    case KeyProtection::kSecureEnclave:
      return "secure-enclave";
    case KeyProtection::kTpm:
      return "tpm";
    case KeyProtection::kSoftware:
      return "software";
  }
  return "software";
}

const char* KeyUserVerificationName(KeyUserVerification v) {
  switch (v) {
    case KeyUserVerification::kNone:
      return "none";
    case KeyUserVerification::kOs:
      return "os";
    case KeyUserVerification::kApp:
      return "app";
  }
  return "none";
}

uint32_t UserVerificationTimeout(uint32_t timeout_ms) {
  if (timeout_ms == 0)
    return kUserVerificationDefaultTimeoutMs;
  return std::min(timeout_ms, kUserVerificationMaxTimeoutMs);
}

// --- Arguments
// -----------------------------------------------------------------

bool ValidKeyTagPrefix(const std::string& prefix, std::string* why) {
  if (prefix.size() > LAUFEY_KEY_MAX_TAG_BYTES) {
    *why = "the tag is longer than " +
           std::to_string(LAUFEY_KEY_MAX_TAG_BYTES) + " bytes";
    return false;
  }
  for (char c : prefix) {
    if (!TagChar(c)) {
      *why = "a tag may hold only A-Z a-z 0-9 . _ -";
      return false;
    }
  }
  return true;
}

bool ValidKeyTag(const std::string& tag, std::string* why) {
  if (tag.empty()) {
    *why = "the tag is empty";
    return false;
  }
  return ValidKeyTagPrefix(tag, why);
}

bool ValidPolkitActionId(const std::string& action, std::string* why) {
  bool ok = !action.empty() && action.size() <= 255 && action.front() != '.' &&
            action.back() != '.' && action.find('.') != std::string::npos;
  for (char c : action) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
          c == '-'))
      ok = false;
  }
  if (!ok)
    *why =
        "the polkit action id must be like com.example.app.verify "
        "(a-z 0-9 . -)";
  return ok;
}

std::string PlatformKeyName(const std::string& app_id, const std::string& tag,
                            bool require_user_verification) {
  return std::string(kKeyNamePrefix) + app_id + "|" +
         (require_user_verification ? "u" : "n") + "|" + tag;
}

bool ParsePlatformKeyName(const std::string& app_id, const std::string& name,
                          std::string* tag, bool* require_user_verification) {
  std::string head = std::string(kKeyNamePrefix) + app_id + "|";
  if (name.compare(0, head.size(), head) != 0 || name.size() < head.size() + 2)
    return false;
  char uv = name[head.size()];
  if ((uv != 'u' && uv != 'n') || name[head.size() + 1] != '|')
    return false;
  std::string t = name.substr(head.size() + 2);
  std::string why;
  if (!ValidKeyTag(t, &why))
    return false;
  *tag = t;
  *require_user_verification = uv == 'u';
  return true;
}

// --- Encodings
// -------------------------------------------------------------------

bool IsP256Point(const std::vector<uint8_t>& point) {
  return point.size() == 65 && point[0] == 0x04;
}

std::vector<uint8_t> CoseEs256PublicKey(const std::vector<uint8_t>& point) {
  if (!IsP256Point(point))
    return {};
  std::vector<uint8_t> out = {
      0xa5,              // map(5)
      0x01, 0x02,        // 1 (kty): 2 (EC2)
      0x03, 0x26,        // 3 (alg): -7 (ES256)
      0x20, 0x01,        // -1 (crv): 1 (P-256)
      0x21, 0x58, 0x20,  // -2 (x): bytes(32)
  };
  out.insert(out.end(), point.begin() + 1, point.begin() + 33);
  out.insert(out.end(), {0x22, 0x58, 0x20});  // -3 (y): bytes(32)
  out.insert(out.end(), point.begin() + 33, point.end());
  return out;
}

std::vector<uint8_t> EcdsaRawToDer(const std::vector<uint8_t>& raw) {
  if (raw.size() != 64 || AllZero(raw.data(), 32) ||
      AllZero(raw.data() + 32, 32))
    return {};
  std::vector<uint8_t> r = DerUnsigned(raw.data(), 32);
  std::vector<uint8_t> s = DerUnsigned(raw.data() + 32, 32);
  std::vector<uint8_t> out = {0x30,
                              static_cast<uint8_t>(4 + r.size() + s.size()),
                              0x02, static_cast<uint8_t>(r.size())};
  out.insert(out.end(), r.begin(), r.end());
  out.push_back(0x02);
  out.push_back(static_cast<uint8_t>(s.size()));
  out.insert(out.end(), s.begin(), s.end());
  return out;
}

bool EcdsaDerToRaw(const std::vector<uint8_t>& der, std::vector<uint8_t>* raw) {
  // At most 2 + 2 * (2 + 33) bytes: the length is always the short form.
  if (der.size() < 8 || der.size() > 72 || der[0] != 0x30 ||
      der[1] != der.size() - 2)
    return false;
  std::vector<uint8_t> out;
  size_t pos = 2;
  if (!ReadDerUnsigned(der, &pos, &out) || !ReadDerUnsigned(der, &pos, &out) ||
      pos != der.size())
    return false;
  *raw = std::move(out);
  return true;
}

std::string PlatformKeyJson(const PlatformKey& key) {
  std::string out = "{\"tag\":" + JsonQuote(key.tag);
  out += ",\"protection\":\"";
  out += KeyProtectionName(key.protection);
  out += "\",\"userVerification\":\"";
  out += KeyUserVerificationName(key.user_verification);
  out += "\",\"algorithm\":-7,\"publicKey\":\"" +
         Base64UrlEncode(key.public_key) + "\",\"cosePublicKey\":\"" +
         Base64UrlEncode(CoseEs256PublicKey(key.public_key)) + "\"}";
  return out;
}

std::string PlatformKeyListJson(std::vector<PlatformKey> keys) {
  std::sort(
      keys.begin(), keys.end(),
      [](const PlatformKey& a, const PlatformKey& b) { return a.tag < b.tag; });
  std::string out = "[";
  for (size_t i = 0; i < keys.size(); ++i) {
    if (i)
      out += ",";
    out += PlatformKeyJson(keys[i]);
  }
  return out + "]";
}

void WipeSecret(std::string* s) {
  volatile char* p = s->empty() ? nullptr : &(*s)[0];
  for (size_t i = 0; i < s->size(); ++i)
    p[i] = 0;
  s->clear();
}

void WipeSecret(std::vector<uint8_t>* v) {
  volatile uint8_t* p = v->data();
  for (size_t i = 0; i < v->size(); ++i)
    p[i] = 0;
  v->clear();
}

// --- The OS answers, mapped
// -------------------------------------------------------

UserVerificationOutcome UserVerificationFromLaError(long code,
                                                    const std::string& what) {
  auto with = [&](const char* fallback) {
    return what.empty() ? std::string(fallback) : what;
  };
  switch (code) {
    case 0:
      return Outcome(UserVerification::kVerified, "");
    case -2:  // LAErrorUserCancel
    case -3:  // LAErrorUserFallback (no fallback button is offered)
    case -4:  // LAErrorSystemCancel (another app came forward)
    case -9:  // LAErrorAppCancel (the timeout invalidated the context)
      return Outcome(UserVerification::kCancelled,
                     with("the user dismissed the verification"));
    case -5:     // LAErrorPasscodeNotSet
    case -6:     // LAErrorBiometryNotAvailable
    case -7:     // LAErrorBiometryNotEnrolled
    case -8:     // LAErrorBiometryLockout
    case -11:    // LAErrorCompanionNotAvailable
    case -12:    // LAErrorBiometryNotPaired
    case -13:    // LAErrorBiometryDisconnected
    case -1004:  // LAErrorNotInteractive
      return Outcome(UserVerification::kUnavailable,
                     with("this Mac can't verify the user now"));
    case -1:  // LAErrorAuthenticationFailed
      return Outcome(UserVerification::kFailed,
                     with("the user couldn't be verified"));
    default:  // LAErrorInvalidContext, LAErrorInvalidDimensions, unknown
      return Outcome(UserVerification::kFailed,
                     what.empty() ? "LocalAuthentication failed (error " +
                                        std::to_string(code) + ")"
                                  : what);
  }
}

UserVerificationOutcome UserVerificationFromWindowsAvailability(int value) {
  switch (value) {
    case 0:  // Available
      return Outcome(UserVerification::kVerified, "");
    case 1:  // DeviceNotPresent
      return Outcome(UserVerification::kUnavailable,
                     "no Windows Hello device (camera, fingerprint reader or "
                     "PIN) is present");
    case 2:  // NotConfiguredForUser
      return Outcome(UserVerification::kUnavailable,
                     "Windows Hello isn't set up for this user (Settings > "
                     "Accounts > Sign-in options)");
    case 3:  // DisabledByPolicy
      return Outcome(UserVerification::kUnavailable,
                     "Windows Hello is turned off by policy");
    case 4:  // DeviceBusy
      return Outcome(UserVerification::kUnavailable,
                     "the Windows Hello device is busy");
    default:
      return Outcome(UserVerification::kUnavailable,
                     "Windows Hello answered an unknown availability (" +
                         std::to_string(value) + ")");
  }
}

UserVerificationOutcome UserVerificationFromWindowsResult(int value) {
  switch (value) {
    case 0:  // Verified
      return Outcome(UserVerification::kVerified, "");
    case 5:  // RetriesExhausted
      return Outcome(UserVerification::kFailed,
                     "the user couldn't be verified (too many attempts)");
    case 6:  // Canceled
      return Outcome(UserVerification::kCancelled,
                     "the user dismissed the verification");
    case 1:  // DeviceNotPresent
    case 2:  // NotConfiguredForUser
    case 3:  // DisabledByPolicy
    case 4:  // DeviceBusy
      return UserVerificationFromWindowsAvailability(value);
    default:
      return Outcome(UserVerification::kFailed,
                     "Windows Hello answered an unknown result (" +
                         std::to_string(value) + ")");
  }
}

UserVerificationOutcome UserVerificationFromPolkit(const PolkitAnswer& a,
                                                   const std::string& action) {
  if (a.timed_out)
    return Outcome(UserVerification::kCancelled,
                   "the user didn't answer polkit's prompt in time");
  if (!a.replied) {
    const std::string& e = a.dbus_error;
    if (e == "org.freedesktop.DBus.Error.ServiceUnknown" ||
        e == "org.freedesktop.DBus.Error.NameHasNoOwner" ||
        e == "org.freedesktop.DBus.Error.SpawnFailed")
      return Outcome(UserVerification::kUnavailable,
                     "polkit isn't running (install polkit, or start "
                     "polkit.service)");
    if (e == "org.freedesktop.PolicyKit1.Error.Cancelled")
      return Outcome(UserVerification::kCancelled,
                     "the polkit check was cancelled");
    if (e == "org.freedesktop.PolicyKit1.Error.Failed" &&
        a.message.find("not registered") != std::string::npos)
      return Outcome(UserVerification::kUnavailable,
                     "the polkit action " + action +
                         " isn't installed (a .policy file in "
                         "/usr/share/polkit-1/actions)");
    if (e.empty())
      return Outcome(UserVerification::kUnavailable,
                     a.message.empty() ? "no D-Bus system bus" : a.message);
    return Outcome(UserVerification::kFailed,
                   "polkit refused the check (" + e +
                       (a.message.empty() ? "" : ": " + a.message) + ")");
  }
  if (a.authorized)
    return Outcome(UserVerification::kVerified, "");
  if (a.dismissed)
    return Outcome(UserVerification::kCancelled,
                   "the user dismissed polkit's prompt");
  if (a.challenge)
    return Outcome(UserVerification::kUnavailable,
                   "no polkit authentication agent runs in this session");
  return Outcome(UserVerification::kFailed,
                 "polkit didn't authorize " + action +
                     " (a wrong password, or the action's policy says no)");
}

bool ParseProcStatStartTime(const std::string& stat, uint64_t* start_time) {
  // "<pid> (<comm>) <state> <ppid> ...": the comm may hold anything, so
  // count fields after its last ')'. starttime is field 22, the 20th after.
  size_t close = stat.rfind(')');
  if (close == std::string::npos || stat.find('(') > close)
    return false;
  size_t pos = close + 1;
  for (int field = 3; field <= 22; ++field) {
    while (pos < stat.size() && stat[pos] == ' ')
      ++pos;
    size_t end = stat.find_first_of(" \n", pos);
    if (end == std::string::npos)
      end = stat.size();
    if (end == pos)
      return false;
    if (field == 22) {
      uint64_t v = 0;
      for (size_t i = pos; i < end; ++i) {
        char c = stat[i];
        if (c < '0' || c > '9' || v > (UINT64_MAX - 9) / 10)
          return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
      }
      *start_time = v;
      return true;
    }
    pos = end;
  }
  return false;
}

KeyStatus KeyStatusFromUserVerification(const UserVerificationOutcome& o) {
  switch (o.result) {
    case UserVerification::kVerified:
      return KeyStatus::kOk;
    case UserVerification::kCancelled:
      return KeyStatus::kCancelled;
    case UserVerification::kUnavailable:
      return KeyStatus::kUnavailable;
    case UserVerification::kFailed:
      // Not verified: as far as the signature goes, the user said no.
      return KeyStatus::kCancelled;
  }
  return KeyStatus::kFailed;
}

// --- The C ABI entry points
// ----------------------------------------------------------

uint32_t AuthenticatorCapabilitiesForAbi(char** reason) {
  std::string why;
  uint32_t caps = PlatformAuthenticatorCapabilities(&why);
  SetOut(reason, why);
  return caps;
}

void VerifyUserWindowNotFound(uint32_t window_id,
                              laufey_user_verification_fn callback,
                              void* user_data) {
  if (!callback)
    return;
  std::string why = "window " + std::to_string(window_id) + " not found";
  callback(user_data, LAUFEY_USER_VERIFICATION_FAILED, why.c_str());
}

int32_t KeySignWindowNotFound(uint32_t window_id, char** signature_b64url,
                              char** reason) {
  SetOut(signature_b64url, "");
  return Answer(KeyStatus::kFailed,
                "window " + std::to_string(window_id) + " not found", reason);
}

void VerifyUserForAbi(void* native_window, const char* reason,
                      const char* polkit_action, uint32_t timeout_ms,
                      laufey_user_verification_fn callback, void* user_data) {
  if (!callback)
    return;
  std::string text = reason ? reason : "";
  std::string action = polkit_action ? polkit_action : "";
  std::string why;
  if (text.empty()) {
    callback(user_data, LAUFEY_USER_VERIFICATION_FAILED,
             "the reason must not be empty");
    return;
  }
  if (!action.empty() && !ValidPolkitActionId(action, &why)) {
    callback(user_data, LAUFEY_USER_VERIFICATION_FAILED, why.c_str());
    return;
  }
  uint32_t timeout = UserVerificationTimeout(timeout_ms);
  // The OS calls block while the prompt is up: a thread of its own, which
  // answers exactly once.
  std::thread([native_window, text, action, timeout, callback, user_data] {
    UserVerificationOutcome o =
        VerifyUserBlocking(native_window, text, action, timeout);
    callback(
        user_data, static_cast<int32_t>(o.result),
        o.result == UserVerification::kVerified ? nullptr : o.reason.c_str());
  }).detach();
}

int32_t KeyCreateForAbi(const char* tag, uint32_t flags, char** key_json,
                        char** reason) {
  SetOut(key_json, "");
  std::string t = tag ? tag : "";
  std::string why;
  if (!ValidKeyTag(t, &why))
    return Answer(KeyStatus::kFailed, why, reason);
  if (flags &
      ~(LAUFEY_KEY_REQUIRE_USER_VERIFICATION | LAUFEY_KEY_HARDWARE_ONLY))
    return Answer(KeyStatus::kFailed, "unknown key flags", reason);
  PlatformKey key;
  KeyStatus status = PlatformKeyCreate(t, flags, &key, &why);
  if (status == KeyStatus::kOk)
    SetOut(key_json, PlatformKeyJson(key));
  return Answer(status, why, reason);
}

int32_t KeySignForAbi(void* native_window, const char* tag,
                      const char* data_b64url, uint32_t format,
                      const char* prompt, const char* polkit_action,
                      uint32_t timeout_ms, char** signature_b64url,
                      char** reason) {
  SetOut(signature_b64url, "");
  std::string t = tag ? tag : "";
  std::string action = polkit_action ? polkit_action : "";
  std::string why;
  if (!ValidKeyTag(t, &why))
    return Answer(KeyStatus::kFailed, why, reason);
  if (format != LAUFEY_KEY_SIGNATURE_DER && format != LAUFEY_KEY_SIGNATURE_RAW)
    return Answer(KeyStatus::kFailed, "unknown signature format", reason);
  if (!action.empty() && !ValidPolkitActionId(action, &why))
    return Answer(KeyStatus::kFailed, why, reason);
  std::string encoded = data_b64url ? data_b64url : "";
  // 4 characters per 3 bytes: anything longer can't decode into the limit.
  if (encoded.size() > (LAUFEY_KEY_MAX_SIGN_BYTES + 2) / 3 * 4)
    return Answer(KeyStatus::kFailed, "the data is too long", reason);
  std::vector<uint8_t> data;
  if (!Base64UrlDecode(encoded, &data))
    return Answer(KeyStatus::kFailed, "the data isn't base64url", reason);
  if (data.empty())
    return Answer(KeyStatus::kFailed, "the data is empty", reason);
  if (data.size() > LAUFEY_KEY_MAX_SIGN_BYTES)
    return Answer(KeyStatus::kFailed, "the data is too long", reason);
  std::string text = prompt && *prompt ? prompt : "Use your passkey";
  std::vector<uint8_t> der;
  KeyStatus status =
      PlatformKeySign(native_window, t, data, text, action,
                      UserVerificationTimeout(timeout_ms), &der, &why);
  if (status != KeyStatus::kOk)
    return Answer(status, why, reason);
  std::vector<uint8_t> raw;
  if (!EcdsaDerToRaw(der, &raw))
    return Answer(KeyStatus::kFailed, "the OS returned a malformed signature",
                  reason);
  SetOut(signature_b64url,
         Base64UrlEncode(format == LAUFEY_KEY_SIGNATURE_RAW ? raw : der));
  return Answer(KeyStatus::kOk, "", reason);
}

int32_t KeyGetForAbi(const char* tag, char** key_json, char** reason) {
  SetOut(key_json, "");
  std::string t = tag ? tag : "";
  std::string why;
  if (!ValidKeyTag(t, &why))
    return Answer(KeyStatus::kFailed, why, reason);
  PlatformKey key;
  KeyStatus status = PlatformKeyGet(t, &key, &why);
  if (status == KeyStatus::kOk)
    SetOut(key_json, PlatformKeyJson(key));
  return Answer(status, why, reason);
}

int32_t KeyDeleteForAbi(const char* tag, char** reason) {
  std::string t = tag ? tag : "";
  std::string why;
  if (!ValidKeyTag(t, &why))
    return Answer(KeyStatus::kFailed, why, reason);
  return Answer(PlatformKeyDelete(t, &why), why, reason);
}

int32_t KeyListForAbi(const char* tag_prefix, char** keys_json, char** reason) {
  SetOut(keys_json, "");
  std::string prefix = tag_prefix ? tag_prefix : "";
  std::string why;
  if (!ValidKeyTagPrefix(prefix, &why))
    return Answer(KeyStatus::kFailed, why, reason);
  std::vector<PlatformKey> keys;
  KeyStatus status = PlatformKeyList(prefix, &keys, &why);
  if (status == KeyStatus::kOk)
    SetOut(keys_json, PlatformKeyListJson(std::move(keys)));
  return Answer(status, why, reason);
}

}  // namespace laufey_common
