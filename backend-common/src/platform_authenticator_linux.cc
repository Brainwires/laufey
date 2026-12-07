// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator on Linux (API 64). See
// laufey_platform_authenticator.h.
//
// User verification: polkit's org.freedesktop.PolicyKit1.Authority
// CheckAuthorization on the system bus, for an action the app installs
// (/usr/share/polkit-1/actions/<id>.policy, `auth_self` for the active
// session, so the session's authentication agent asks the user for their own
// password or fingerprint), with AllowUserInteraction and this process as
// the subject (unix-process: pid, start time, uid). The reason goes in the
// details as `laufey.reason`, which the action's <message> shows when it says
// `$(laufey.reason)`; polkit refuses "polkit."-prefixed details (such as
// polkit.message) from callers that aren't root or the action's owner. On a
// private connection to the system bus (never the shared one, whose loss
// would end the process). No agent, no polkit, no system bus or an action
// that isn't installed are "unavailable", with why. The timeout cancels the
// check (CancelCheckAuthorization), which closes the agent's dialog.
//
// Keys: software keys (Linux has no TPM requirement, and laufey adds none).
// The P-256 scalar is made, used and turned into its public point by
// liblaufey_webauthn.so (RustCrypto's p256, which the library carries for
// security keys anyway; RFC 6979 deterministic signatures), and sealed in
// the Secret Service through the secure store (laufey_secret_store.h: the
// app's own items, never a plaintext fallback): service
// `laufey.platform-keys`, account `key:<tag>`, the value
// {"v":1,"d":<scalar, base64url>,"uv":<bool>}. The scalar is in this
// process's memory only while a call uses it, and wiped after. Listing reads
// an index item (account `index`, a JSON array of tags) kept beside the keys:
// the Secret Service can't list an app's items without the unlocked
// keyring's attributes, and the secure store has no listing. An index entry
// whose key is gone is dropped by the next listing. A key needing user
// verification gets the polkit check above before each signature ("app"),
// with the signature's `polkit_action`.

#include "laufey_platform_authenticator.h"

#include <dlfcn.h>
#include <gio/gio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "json_reader.h"
#include "laufey_passkey.h"
#include "laufey_secret_store.h"
#include "laufey_webauthn_abi.h"

namespace laufey_common {

namespace {

using json::JsonReader;
using json::JsonValue;

constexpr char kPolkitName[] = "org.freedesktop.PolicyKit1";
constexpr char kPolkitPath[] = "/org/freedesktop/PolicyKit1/Authority";
constexpr char kPolkitInterface[] = "org.freedesktop.PolicyKit1.Authority";
// CheckAuthorization's AllowUserInteraction flag.
constexpr guint32 kAllowUserInteraction = 1;
// Calls that answer at once (no prompt).
constexpr int kQuickTimeoutMs = 3000;

constexpr char kKeyService[] = "laufey.platform-keys";
constexpr char kIndexAccount[] = "index";

std::mutex g_polkit_mutex;
std::string g_polkit_address;  // tests
std::atomic<uint64_t> g_cancellation{0};

// --- polkit
// -----------------------------------------------------------------------

// A private connection to the system bus (or the test's bus); null with
// `why`.
GDBusConnection* PolkitBus(std::string* why) {
  std::string address;
  {
    std::lock_guard<std::mutex> lock(g_polkit_mutex);
    address = g_polkit_address;
  }
  GError* error = nullptr;
  if (address.empty()) {
    gchar* system =
        g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
    if (system) {
      address = system;
      g_free(system);
    }
  }
  GDBusConnection* bus = nullptr;
  if (!address.empty()) {
    g_clear_error(&error);
    bus = g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(
            G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
            G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &error);
  }
  if (!bus) {
    *why = "no D-Bus system bus";
    if (error)
      *why += std::string(" (") + error->message + ")";
  }
  g_clear_error(&error);
  return bus;
}

void CloseBus(GDBusConnection* bus) {
  g_dbus_connection_close_sync(bus, nullptr, nullptr);
  g_object_unref(bus);
}

// Whether polkit's authority answers, or can be started, on `bus`.
bool PolkitPresent(GDBusConnection* bus) {
  for (const char* method : {"NameHasOwner", "ListActivatableNames"}) {
    bool has_owner = std::string(method) == "NameHasOwner";
    GVariant* r = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", method,
        has_owner ? g_variant_new("(s)", kPolkitName) : nullptr,
        G_VARIANT_TYPE(has_owner ? "(b)" : "(as)"), G_DBUS_CALL_FLAGS_NONE,
        kQuickTimeoutMs, nullptr, nullptr);
    if (!r)
      continue;
    bool found = false;
    if (has_owner) {
      gboolean owned = FALSE;
      g_variant_get(r, "(b)", &owned);
      found = owned;
    } else {
      GVariantIter* names = nullptr;
      const gchar* name = nullptr;
      g_variant_get(r, "(as)", &names);
      while (g_variant_iter_next(names, "&s", &name))
        found = found || std::string(name) == kPolkitName;
      g_variant_iter_free(names);
    }
    g_variant_unref(r);
    if (found)
      return true;
  }
  return false;
}

uint64_t OwnStartTime() {
  std::ifstream in("/proc/self/stat");
  std::stringstream text;
  text << in.rdbuf();
  uint64_t start = 0;
  ParseProcStatStartTime(text.str(), &start);
  return start;
}

PolkitAnswer CheckAuthorization(GDBusConnection* bus, const std::string& action,
                                const std::string& reason,
                                uint32_t timeout_ms) {
  PolkitAnswer answer;
  GVariantBuilder subject;
  g_variant_builder_init(&subject, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&subject, "{sv}", "pid",
                        g_variant_new_uint32(static_cast<guint32>(getpid())));
  g_variant_builder_add(&subject, "{sv}", "start-time",
                        g_variant_new_uint64(OwnStartTime()));
  g_variant_builder_add(&subject, "{sv}", "uid",
                        g_variant_new_int32(static_cast<gint32>(getuid())));
  GVariantBuilder details;
  g_variant_builder_init(&details, G_VARIANT_TYPE("a{ss}"));
  g_variant_builder_add(&details, "{ss}", "laufey.reason", reason.c_str());
  std::string cancellation = "laufey-" + std::to_string(getpid()) + "-" +
                             std::to_string(++g_cancellation);
  GError* error = nullptr;
  GVariant* r = g_dbus_connection_call_sync(
      bus, kPolkitName, kPolkitPath, kPolkitInterface, "CheckAuthorization",
      g_variant_new("((sa{sv})sa{ss}us)", "unix-process", &subject,
                    action.c_str(), &details, kAllowUserInteraction,
                    cancellation.c_str()),
      G_VARIANT_TYPE("((bba{ss}))"), G_DBUS_CALL_FLAGS_NONE,
      static_cast<int>(timeout_ms), nullptr, &error);
  if (r) {
    gboolean authorized = FALSE, challenge = FALSE;
    GVariant* result_details = nullptr;
    g_variant_get(r, "((bb@a{ss}))", &authorized, &challenge, &result_details);
    answer.replied = true;
    answer.authorized = authorized;
    answer.challenge = challenge;
    const gchar* dismissed = nullptr;
    if (result_details &&
        g_variant_lookup(result_details, "polkit.dismissed", "&s", &dismissed))
      answer.dismissed = dismissed && std::string(dismissed) == "true";
    if (result_details)
      g_variant_unref(result_details);
    g_variant_unref(r);
    return answer;
  }
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) {
    answer.timed_out = true;
    // Closes the agent's dialog.
    GVariant* c = g_dbus_connection_call_sync(
        bus, kPolkitName, kPolkitPath, kPolkitInterface,
        "CancelCheckAuthorization", g_variant_new("(s)", cancellation.c_str()),
        nullptr, G_DBUS_CALL_FLAGS_NONE, kQuickTimeoutMs, nullptr, nullptr);
    if (c)
      g_variant_unref(c);
  } else if (error) {
    gchar* name = g_dbus_error_get_remote_error(error);
    if (name) {
      answer.dbus_error = name;
      g_free(name);
      g_dbus_error_strip_remote_error(error);
    }
    answer.message = error->message;
  }
  g_clear_error(&error);
  return answer;
}

// --- The library's P-256
// ------------------------------------------------------------

struct P256 {
  laufey_webauthn_p256_generate_fn generate = nullptr;
  laufey_webauthn_p256_public_fn public_key = nullptr;
  laufey_webauthn_p256_sign_fn sign = nullptr;
  std::string error;
};

P256 LoadP256() {
  P256 p;
  void* handle = PasskeyLinuxLibraryHandle(&p.error);
  if (!handle) {
    if (p.error.empty())
      p.error = std::string(LAUFEY_WEBAUTHN_LIBRARY) + " can't be loaded";
    return p;
  }
  p.generate = reinterpret_cast<laufey_webauthn_p256_generate_fn>(
      dlsym(handle, "laufey_webauthn_p256_generate"));
  p.public_key = reinterpret_cast<laufey_webauthn_p256_public_fn>(
      dlsym(handle, "laufey_webauthn_p256_public"));
  p.sign = reinterpret_cast<laufey_webauthn_p256_sign_fn>(
      dlsym(handle, "laufey_webauthn_p256_sign"));
  if (!p.generate || !p.public_key || !p.sign) {
    p.error = std::string(LAUFEY_WEBAUTHN_LIBRARY) +
              " is older than this backend (no software keys)";
    p.generate = nullptr;
  }
  return p;
}

// --- The store
// ----------------------------------------------------------------------

std::mutex g_store_mutex;  // the index's read-modify-write, and the override
const SoftKeyStore* g_store_override = nullptr;

int StoreLookup(const std::string& account, std::string* value,
                std::string* reason) {
  if (g_store_override)
    return g_store_override->lookup(account, value, reason);
  return static_cast<int>(SecretLookup(kKeyService, account, 0, value, reason));
}

int StoreWrite(const std::string& account, const std::string& label,
               const std::string& value, std::string* reason) {
  if (g_store_override)
    return g_store_override->store(account, label, value, reason);
  return static_cast<int>(
      SecretStore(kKeyService, account, label, value, 0, reason));
}

int StoreRemove(const std::string& account, std::string* reason) {
  if (g_store_override)
    return g_store_override->remove(account, reason);
  return static_cast<int>(SecretDelete(kKeyService, account, 0, reason));
}

KeyStatus FromSecret(int status) {
  switch (static_cast<SecretStatus>(status)) {
    case SecretStatus::kOk:
      return KeyStatus::kOk;
    case SecretStatus::kNotFound:
      return KeyStatus::kNotFound;
    case SecretStatus::kUnavailable:
      return KeyStatus::kUnavailable;
    case SecretStatus::kFailed:
      return KeyStatus::kFailed;
  }
  return KeyStatus::kFailed;
}

std::string Account(const std::string& tag) {
  return "key:" + tag;
}

struct Sealed {
  std::vector<uint8_t> scalar;  // 32 bytes; wiped by the owner
  bool require_user_verification = false;
};

bool ParseSealed(const std::string& text, Sealed* out) {
  JsonValue root;
  std::string error;
  if (!JsonReader(text).ParseDocument(&root, &error) ||
      root.type != JsonValue::Type::kObject)
    return false;
  bool have_d = false, have_v = false;
  for (auto& [name, value] : root.object) {
    if (name == "v") {
      have_v = value.type == JsonValue::Type::kNumber && value.is_integer &&
               value.integer == 1;
    } else if (name == "d" && value.type == JsonValue::Type::kString) {
      have_d = Base64UrlDecode(value.string, &out->scalar) &&
               out->scalar.size() == 32;
      WipeSecret(&value.string);
    } else if (name == "uv" && value.type == JsonValue::Type::kBool) {
      out->require_user_verification = value.boolean;
    }
  }
  if (!have_d || !have_v) {
    WipeSecret(&out->scalar);
    return false;
  }
  return true;
}

// The key `tag`, unsealed. kNotFound / kUnavailable / kFailed with `reason`.
KeyStatus Unseal(const std::string& tag, Sealed* out, std::string* reason) {
  std::string text;
  KeyStatus st = FromSecret(StoreLookup(Account(tag), &text, reason));
  if (st == KeyStatus::kNotFound)
    *reason = "no key with this tag";
  if (st != KeyStatus::kOk)
    return st;
  bool ok = ParseSealed(text, out);
  WipeSecret(&text);
  if (!ok) {
    *reason = "the stored key is malformed";
    return KeyStatus::kFailed;
  }
  return KeyStatus::kOk;
}

// The index's tags (empty when there is none yet).
KeyStatus ReadIndex(std::vector<std::string>* tags, std::string* reason) {
  std::string text;
  KeyStatus st = FromSecret(StoreLookup(kIndexAccount, &text, reason));
  if (st == KeyStatus::kNotFound) {
    reason->clear();
    return KeyStatus::kOk;
  }
  if (st != KeyStatus::kOk)
    return st;
  JsonValue root;
  std::string error, why;
  if (!JsonReader(text).ParseDocument(&root, &error) ||
      root.type != JsonValue::Type::kArray)
    return KeyStatus::kOk;  // rebuilt from what is added next
  for (const JsonValue& v : root.array) {
    if (v.type == JsonValue::Type::kString && ValidKeyTag(v.string, &why))
      tags->push_back(v.string);
  }
  return KeyStatus::kOk;
}

KeyStatus WriteIndex(const std::vector<std::string>& tags,
                     std::string* reason) {
  std::set<std::string> unique(tags.begin(), tags.end());
  std::string text = "[";
  for (const std::string& t : unique)
    text +=
        (text.size() > 1 ? ",\"" : "\"") + t + "\"";  // tag charset: no escapes
  text += "]";
  return FromSecret(
      StoreWrite(kIndexAccount, "laufey platform keys (index)", text, reason));
}

KeyStatus PublicOf(const P256& p256, const Sealed& sealed,
                   std::vector<uint8_t>* point, std::string* reason) {
  point->assign(65, 0);
  if (!p256.public_key(sealed.scalar.data(), point->data()) ||
      !IsP256Point(*point)) {
    *reason = "the stored key isn't a P-256 key";
    return KeyStatus::kFailed;
  }
  return KeyStatus::kOk;
}

PlatformKey KeyOf(const std::string& tag, const Sealed& sealed) {
  PlatformKey key;
  key.tag = tag;
  key.protection = KeyProtection::kSoftware;
  key.user_verification = sealed.require_user_verification
                              ? KeyUserVerification::kApp
                              : KeyUserVerification::kNone;
  return key;
}

}  // namespace

void SetSoftKeyStoreForTesting(const SoftKeyStore* store) {
  std::lock_guard<std::mutex> lock(g_store_mutex);
  g_store_override = store;
}

void SetPolkitBusAddressForTesting(const char* address) {
  std::lock_guard<std::mutex> lock(g_polkit_mutex);
  g_polkit_address = address ? address : "";
}

uint32_t PlatformAuthenticatorCapabilities(std::string* reason) {
  uint32_t caps = 0;
  std::string why;
  if (GDBusConnection* bus = PolkitBus(&why)) {
    if (PolkitPresent(bus))
      caps |= LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION;
    else
      why = "polkit isn't running (install polkit, or start polkit.service)";
    CloseBus(bus);
  }
  P256 p256 = LoadP256();
  if (p256.generate)
    caps |= LAUFEY_AUTHENTICATOR_CAP_KEYS;
  else
    why += (why.empty() ? "" : "; ") + p256.error;
  why += std::string(why.empty() ? "" : "; ") +
         "keys are software keys sealed in the Secret Service (no hardware "
         "key store on Linux)";
  *reason = why;
  return caps;
}

UserVerificationOutcome VerifyUserBlocking(void* /*native_window*/,
                                           const std::string& reason,
                                           const std::string& polkit_action,
                                           uint32_t timeout_ms) {
  UserVerificationOutcome o;
  std::string why;
  if (polkit_action.empty()) {
    o.result = UserVerification::kUnavailable;
    o.reason =
        "no polkit action id: on Linux the app names the polkit "
        "action (its .policy file) that verifies the user";
    return o;
  }
  if (!ValidPolkitActionId(polkit_action, &why)) {
    o.result = UserVerification::kFailed;
    o.reason = why;
    return o;
  }
  GDBusConnection* bus = PolkitBus(&why);
  if (!bus) {
    o.result = UserVerification::kUnavailable;
    o.reason = why;
    return o;
  }
  PolkitAnswer answer =
      CheckAuthorization(bus, polkit_action, reason, timeout_ms);
  CloseBus(bus);
  return UserVerificationFromPolkit(answer, polkit_action);
}

KeyStatus PlatformKeyCreate(const std::string& tag, uint32_t flags,
                            PlatformKey* key, std::string* reason) {
  if (flags & LAUFEY_KEY_HARDWARE_ONLY) {
    *reason =
        "Linux has no hardware key store laufey uses (keys are "
        "software keys sealed in the Secret Service)";
    return KeyStatus::kUnavailable;
  }
  P256 p256 = LoadP256();
  if (!p256.generate) {
    *reason = p256.error;
    return KeyStatus::kUnavailable;
  }
  std::lock_guard<std::mutex> lock(g_store_mutex);
  std::string existing;
  KeyStatus st = FromSecret(StoreLookup(Account(tag), &existing, reason));
  WipeSecret(&existing);
  if (st == KeyStatus::kOk) {
    *reason = "a key with this tag exists";
    return KeyStatus::kExists;
  }
  if (st != KeyStatus::kNotFound)
    return st;
  reason->clear();
  std::vector<std::string> tags;
  st = ReadIndex(&tags, reason);
  if (st != KeyStatus::kOk)
    return st;

  Sealed sealed;
  sealed.scalar.assign(32, 0);
  sealed.require_user_verification =
      flags & LAUFEY_KEY_REQUIRE_USER_VERIFICATION;
  *key = KeyOf(tag, sealed);
  key->public_key.assign(65, 0);
  if (!p256.generate(sealed.scalar.data(), key->public_key.data()) ||
      !IsP256Point(key->public_key)) {
    WipeSecret(&sealed.scalar);
    *reason = "the key can't be made";
    return KeyStatus::kFailed;
  }
  std::string d = Base64UrlEncode(sealed.scalar);
  WipeSecret(&sealed.scalar);
  std::string value = "{\"v\":1,\"d\":\"" + d + "\",\"uv\":" +
                      (sealed.require_user_verification ? "true" : "false") +
                      "}";
  WipeSecret(&d);
  st = FromSecret(
      StoreWrite(Account(tag), "laufey platform key " + tag, value, reason));
  WipeSecret(&value);
  if (st != KeyStatus::kOk)
    return st;
  tags.push_back(tag);
  st = WriteIndex(tags, reason);
  if (st != KeyStatus::kOk) {
    // Unlisted is unusable to the app: take the key back out.
    std::string ignored;
    StoreRemove(Account(tag), &ignored);
    return st;
  }
  return KeyStatus::kOk;
}

KeyStatus PlatformKeySign(void* native_window, const std::string& tag,
                          const std::vector<uint8_t>& data,
                          const std::string& prompt,
                          const std::string& polkit_action, uint32_t timeout_ms,
                          std::vector<uint8_t>* der, std::string* reason) {
  P256 p256 = LoadP256();
  if (!p256.generate) {
    *reason = p256.error;
    return KeyStatus::kUnavailable;
  }
  Sealed sealed;
  KeyStatus st;
  {
    std::lock_guard<std::mutex> lock(g_store_mutex);
    st = Unseal(tag, &sealed, reason);
  }
  if (st != KeyStatus::kOk)
    return st;
  if (sealed.require_user_verification) {
    UserVerificationOutcome o =
        VerifyUserBlocking(native_window, prompt, polkit_action, timeout_ms);
    st = KeyStatusFromUserVerification(o);
    if (st != KeyStatus::kOk) {
      WipeSecret(&sealed.scalar);
      *reason = o.reason;
      return st;
    }
  }
  der->assign(72, 0);
  size_t len = der->size();
  bool ok = p256.sign(sealed.scalar.data(), data.data(), data.size(),
                      der->data(), &len) != 0;
  WipeSecret(&sealed.scalar);
  if (!ok || len > der->size()) {
    der->clear();
    *reason = "the signature failed";
    return KeyStatus::kFailed;
  }
  der->resize(len);
  return KeyStatus::kOk;
}

KeyStatus PlatformKeyGet(const std::string& tag, PlatformKey* key,
                         std::string* reason) {
  P256 p256 = LoadP256();
  if (!p256.generate) {
    *reason = p256.error;
    return KeyStatus::kUnavailable;
  }
  Sealed sealed;
  KeyStatus st;
  {
    std::lock_guard<std::mutex> lock(g_store_mutex);
    st = Unseal(tag, &sealed, reason);
  }
  if (st != KeyStatus::kOk)
    return st;
  *key = KeyOf(tag, sealed);
  st = PublicOf(p256, sealed, &key->public_key, reason);
  WipeSecret(&sealed.scalar);
  return st;
}

KeyStatus PlatformKeyDelete(const std::string& tag, std::string* reason) {
  std::lock_guard<std::mutex> lock(g_store_mutex);
  std::string existing;
  KeyStatus st = FromSecret(StoreLookup(Account(tag), &existing, reason));
  WipeSecret(&existing);
  if (st == KeyStatus::kNotFound)
    *reason = "no key with this tag";
  if (st != KeyStatus::kOk)
    return st;
  st = FromSecret(StoreRemove(Account(tag), reason));
  if (st != KeyStatus::kOk)
    return st;
  std::vector<std::string> tags;
  std::string ignored;
  if (ReadIndex(&tags, &ignored) == KeyStatus::kOk) {
    tags.erase(std::remove(tags.begin(), tags.end(), tag), tags.end());
    WriteIndex(tags, &ignored);  // a stale entry is dropped by a listing
  }
  return KeyStatus::kOk;
}

KeyStatus PlatformKeyList(const std::string& prefix,
                          std::vector<PlatformKey>* keys, std::string* reason) {
  P256 p256 = LoadP256();
  if (!p256.generate) {
    *reason = p256.error;
    return KeyStatus::kUnavailable;
  }
  std::lock_guard<std::mutex> lock(g_store_mutex);
  std::vector<std::string> tags;
  KeyStatus st = ReadIndex(&tags, reason);
  if (st != KeyStatus::kOk)
    return st;
  std::vector<std::string> kept;
  for (const std::string& tag : tags) {
    Sealed sealed;
    std::string why;
    st = Unseal(tag, &sealed, &why);
    if (st == KeyStatus::kNotFound)
      continue;  // gone: dropped from the index below
    kept.push_back(tag);
    if (st == KeyStatus::kFailed)
      continue;  // malformed: not a key this app can use
    if (st != KeyStatus::kOk) {
      *reason = why;
      return st;
    }
    if (tag.compare(0, prefix.size(), prefix) == 0) {
      PlatformKey key = KeyOf(tag, sealed);
      if (PublicOf(p256, sealed, &key.public_key, &why) == KeyStatus::kOk)
        keys->push_back(std::move(key));
    }
    WipeSecret(&sealed.scalar);
  }
  if (kept.size() != tags.size()) {
    std::string ignored;
    WriteIndex(kept, &ignored);
  }
  return KeyStatus::kOk;
}

}  // namespace laufey_common
