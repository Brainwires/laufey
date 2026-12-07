// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The platform authenticator on Linux (platform_authenticator_linux.cc):
//   - polkit, against a mock org.freedesktop.PolicyKit1 authority on a
//     private bus (GTestDBus): no authority ("polkit isn't running"), each
//     answer (authorized, dismissed, no agent, refused, an action that isn't
//     installed) mapped, the subject (unix-process: this pid, its start
//     time, its uid), the flags (AllowUserInteraction) and the reason in the
//     details as laufey.reason, a check nobody answers cancelled after the
//     timeout (CancelCheckAuthorization with the check's id), no action id
//     "unavailable", verify_user's asynchronous answer;
//   - software keys, through liblaufey_webauthn.so (LAUFEY_TEST_WEBAUTHN_
//     LIBRARY) in an in-memory store standing in for the Secret Service:
//     made, refused a second time, read back, listed (sorted, by prefix,
//     a stale index entry dropped), signed with (DER and raw, deterministic),
//     gated by polkit for a key needing user verification, deleted; a store
//     that can't answer, a malformed item, LAUFEY_KEY_HARDWARE_ONLY.
// Exits 77 (skipped) without dbus-daemon; the key part is skipped without
// LAUFEY_TEST_WEBAUTHN_LIBRARY unless LAUFEY_TEST_REQUIRE_WEBAUTHN=1.

#include "laufey_platform_authenticator.h"

#include <gio/gio.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "laufey_passkey.h"
#include "laufey_secret_store.h"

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

const char kXml[] =
    "<node>"
    " <interface name='org.freedesktop.PolicyKit1.Authority'>"
    "  <method name='CheckAuthorization'>"
    "   <arg type='(sa{sv})' name='subject' direction='in'/>"
    "   <arg type='s' name='action_id' direction='in'/>"
    "   <arg type='a{ss}' name='details' direction='in'/>"
    "   <arg type='u' name='flags' direction='in'/>"
    "   <arg type='s' name='cancellation_id' direction='in'/>"
    "   <arg type='(bba{ss})' name='result' direction='out'/>"
    "  </method>"
    "  <method name='CancelCheckAuthorization'>"
    "   <arg type='s' name='cancellation_id' direction='in'/>"
    "  </method>"
    " </interface>"
    "</node>";

// What the mock saw.
struct Seen {
  std::mutex mutex;
  std::string kind, action, reason, cancellation, cancelled;
  guint32 pid = 0, flags = 0;
  guint64 start_time = 0;
  gint32 uid = -1;
  int checks = 0;
  GDBusMethodInvocation* hanging = nullptr;
};
Seen g_seen;

GDBusConnection* g_conn = nullptr;

GVariant* Result(bool authorized, bool challenge, const char* detail) {
  GVariantBuilder details;
  g_variant_builder_init(&details, G_VARIANT_TYPE("a{ss}"));
  if (detail)
    g_variant_builder_add(&details, "{ss}", detail, "true");
  return g_variant_new("((bba{ss}))", authorized, challenge, &details);
}

void CallMethod(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                const gchar* method, GVariant* params,
                GDBusMethodInvocation* invocation, gpointer) {
  if (std::strcmp(method, "CancelCheckAuthorization") == 0) {
    const gchar* id = nullptr;
    g_variant_get(params, "(&s)", &id);
    GDBusMethodInvocation* hanging = nullptr;
    {
      std::lock_guard<std::mutex> lock(g_seen.mutex);
      g_seen.cancelled = id;
      hanging = g_seen.hanging;
      g_seen.hanging = nullptr;
    }
    if (hanging) {
      g_dbus_method_invocation_return_dbus_error(
          hanging, "org.freedesktop.PolicyKit1.Error.Cancelled", "cancelled");
    }
    g_dbus_method_invocation_return_value(invocation, nullptr);
    return;
  }
  const gchar* kind = nullptr;
  GVariant* subject_details = nullptr;
  const gchar* action = nullptr;
  GVariant* details = nullptr;
  guint32 flags = 0;
  const gchar* cancellation = nullptr;
  g_variant_get(params, "((&s@a{sv})&s@a{ss}u&s)", &kind, &subject_details,
                &action, &details, &flags, &cancellation);
  std::string act = action;
  {
    std::lock_guard<std::mutex> lock(g_seen.mutex);
    g_seen.checks++;
    g_seen.kind = kind;
    g_seen.action = act;
    g_seen.flags = flags;
    g_seen.cancellation = cancellation;
    g_variant_lookup(subject_details, "pid", "u", &g_seen.pid);
    g_variant_lookup(subject_details, "start-time", "t", &g_seen.start_time);
    g_variant_lookup(subject_details, "uid", "i", &g_seen.uid);
    const gchar* reason = nullptr;
    g_seen.reason =
        g_variant_lookup(details, "laufey.reason", "&s", &reason) ? reason : "";
  }
  g_variant_unref(subject_details);
  g_variant_unref(details);
  if (act == "dev.laufey.test.yes") {
    g_dbus_method_invocation_return_value(invocation,
                                          Result(true, false, nullptr));
  } else if (act == "dev.laufey.test.dismiss") {
    g_dbus_method_invocation_return_value(
        invocation, Result(false, false, "polkit.dismissed"));
  } else if (act == "dev.laufey.test.noagent") {
    g_dbus_method_invocation_return_value(invocation,
                                          Result(false, true, nullptr));
  } else if (act == "dev.laufey.test.no") {
    g_dbus_method_invocation_return_value(invocation,
                                          Result(false, false, nullptr));
  } else if (act == "dev.laufey.test.hang") {
    std::lock_guard<std::mutex> lock(g_seen.mutex);
    g_seen.hanging = invocation;  // answered by CancelCheckAuthorization
  } else {
    std::string message = "Action " + act + " is not registered";
    g_dbus_method_invocation_return_dbus_error(
        invocation, "org.freedesktop.PolicyKit1.Error.Failed", message.c_str());
  }
}

const GDBusInterfaceVTable kVTable = {CallMethod, nullptr, nullptr, {}};

void RequestName(const char* name) {
  GVariant* r = g_dbus_connection_call_sync(
      g_conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", name, 0u),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr);
  EXPECT(r);
  g_variant_unref(r);
}

bool WaitFor(const std::function<bool()>& done, int ms = 5000) {
  for (int i = 0; i < ms / 10; ++i) {
    if (done())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return done();
}

bool Contains(const std::string& s, const char* part) {
  return s.find(part) != std::string::npos;
}

std::string Take(char* s) {
  std::string out = s ? s : "";
  std::free(s);
  return out;
}

UserVerificationOutcome Verify(const char* action, uint32_t timeout = 5000) {
  return VerifyUserBlocking(nullptr, "Sign in to example.com", action, timeout);
}

void TestPolkit(const std::string& address) {
  SetPolkitBusAddressForTesting(address.c_str());

  // No authority on the bus yet (nor an activatable one).
  UserVerificationOutcome o = Verify("dev.laufey.test.yes");
  EXPECT(o.result == UserVerification::kUnavailable);
  EXPECT(Contains(o.reason, "polkit isn't running"));
  std::string why;
  EXPECT(!(PlatformAuthenticatorCapabilities(&why) &
           LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION));
  EXPECT(Contains(why, "polkit"));

  // The mock authority.
  GError* error = nullptr;
  g_conn = g_dbus_connection_new_for_address_sync(
      address.c_str(),
      static_cast<GDBusConnectionFlags>(
          G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, nullptr, &error);
  EXPECT(g_conn);
  GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(kXml, &error);
  EXPECT(info);
  std::atomic<bool> ready{false};
  std::thread([&] {
    GMainContext* ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    EXPECT(g_dbus_connection_register_object(
               g_conn, "/org/freedesktop/PolicyKit1/Authority",
               g_dbus_node_info_lookup_interface(
                   info, "org.freedesktop.PolicyKit1.Authority"),
               &kVTable, nullptr, nullptr, &error) != 0);
    ready = true;
    g_main_loop_run(g_main_loop_new(ctx, FALSE));
  }).detach();
  EXPECT(WaitFor([&] { return ready.load(); }));
  RequestName("org.freedesktop.PolicyKit1");
  EXPECT(PlatformAuthenticatorCapabilities(&why) &
         LAUFEY_AUTHENTICATOR_CAP_USER_VERIFICATION);

  // Authorized, and what the authority was asked.
  o = Verify("dev.laufey.test.yes");
  EXPECT(o.result == UserVerification::kVerified && o.reason.empty());
  {
    std::lock_guard<std::mutex> lock(g_seen.mutex);
    EXPECT(g_seen.kind == "unix-process");
    EXPECT(g_seen.pid == static_cast<guint32>(getpid()));
    EXPECT(g_seen.uid == static_cast<gint32>(getuid()));
    EXPECT(g_seen.start_time > 0);
    EXPECT(g_seen.flags == 1);  // AllowUserInteraction
    EXPECT(g_seen.action == "dev.laufey.test.yes");
    EXPECT(g_seen.reason == "Sign in to example.com");
    EXPECT(Contains(g_seen.cancellation, "laufey-"));
  }

  o = Verify("dev.laufey.test.dismiss");
  EXPECT(o.result == UserVerification::kCancelled);
  o = Verify("dev.laufey.test.noagent");
  EXPECT(o.result == UserVerification::kUnavailable &&
         Contains(o.reason, "agent"));
  o = Verify("dev.laufey.test.no");
  EXPECT(o.result == UserVerification::kFailed &&
         Contains(o.reason, "dev.laufey.test.no"));
  o = Verify("dev.laufey.test.missing");
  EXPECT(o.result == UserVerification::kUnavailable &&
         Contains(o.reason, "isn't installed"));

  // Nobody answers: cancelled after the timeout, the check withdrawn.
  auto start = std::chrono::steady_clock::now();
  o = Verify("dev.laufey.test.hang", 300);
  EXPECT(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
  EXPECT(o.result == UserVerification::kCancelled);
  EXPECT(WaitFor([] {
    std::lock_guard<std::mutex> lock(g_seen.mutex);
    return !g_seen.cancelled.empty();
  }));
  {
    std::lock_guard<std::mutex> lock(g_seen.mutex);
    EXPECT(g_seen.cancelled == g_seen.cancellation);
  }

  // No action id: nothing to ask.
  int before = g_seen.checks;
  o = Verify("");
  EXPECT(o.result == UserVerification::kUnavailable &&
         Contains(o.reason, "polkit action"));
  EXPECT(g_seen.checks == before);

  // verify_user: answered once, from its own thread.
  struct Answer {
    std::atomic<int> calls{0};
    int32_t result = -1;
  } answer;
  VerifyUserForAbi(
      nullptr, "Sign in", "dev.laufey.test.yes", 2000,
      [](void* data, int32_t result, const char* reason) {
        auto* a = static_cast<Answer*>(data);
        EXPECT(reason == nullptr);
        a->result = result;
        a->calls++;
      },
      &answer);
  EXPECT(WaitFor([&] { return answer.calls.load() == 1; }));
  EXPECT(answer.result == LAUFEY_USER_VERIFICATION_VERIFIED);
}

// --- Software keys
// ----------------------------------------------------------------

std::map<std::string, std::string> g_items;
bool g_store_down = false;

SoftKeyStore MemoryStore() {
  SoftKeyStore s;
  s.lookup = [](const std::string& account, std::string* value,
                std::string* reason) {
    if (g_store_down) {
      *reason = "the keyring is locked";
      return static_cast<int>(SecretStatus::kUnavailable);
    }
    auto it = g_items.find(account);
    if (it == g_items.end())
      return static_cast<int>(SecretStatus::kNotFound);
    *value = it->second;
    return static_cast<int>(SecretStatus::kOk);
  };
  s.store = [](const std::string& account, const std::string&,
               const std::string& value, std::string* reason) {
    if (g_store_down) {
      *reason = "the keyring is locked";
      return static_cast<int>(SecretStatus::kUnavailable);
    }
    g_items[account] = value;
    return static_cast<int>(SecretStatus::kOk);
  };
  s.remove = [](const std::string& account, std::string*) {
    g_items.erase(account);
    return static_cast<int>(SecretStatus::kOk);
  };
  return s;
}

std::string Member(const std::string& json, const std::string& name) {
  std::string key = "\"" + name + "\":\"";
  size_t at = json.find(key);
  if (at == std::string::npos)
    return "";
  at += key.size();
  return json.substr(at, json.find('"', at) - at);
}

std::string Sign(const char* tag, const std::string& data64, uint32_t format,
                 const char* action, int32_t expect) {
  char* sig = nullptr;
  char* reason = nullptr;
  int32_t st = KeySignForAbi(nullptr, tag, data64.c_str(), format, "Sign in",
                             action, 2000, &sig, &reason);
  if (st != expect) {
    std::fprintf(stderr, "key_sign: %d (%s)\n", st, reason ? reason : "");
    EXPECT(st == expect);
  }
  Take(reason);
  return Take(sig);
}

void TestKeys(bool polkit) {
  static SoftKeyStore store = MemoryStore();
  SetSoftKeyStoreForTesting(&store);
  char* json = nullptr;
  char* reason = nullptr;

  std::string why;
  EXPECT(PlatformAuthenticatorCapabilities(&why) &
         LAUFEY_AUTHENTICATOR_CAP_KEYS);
  EXPECT(Contains(why, "software keys"));

  EXPECT(KeyCreateForAbi("site.b", 0, &json, &reason) == LAUFEY_KEY_OK);
  std::string doc = Take(json);
  EXPECT(Member(doc, "protection") == "software");
  EXPECT(Member(doc, "userVerification") == "none");
  std::vector<uint8_t> point, cose;
  EXPECT(Base64UrlDecode(Member(doc, "publicKey"), &point) &&
         IsP256Point(point));
  EXPECT(Base64UrlDecode(Member(doc, "cosePublicKey"), &cose) &&
         cose == CoseEs256PublicKey(point));
  // Sealed: the scalar, not the point; listed in the index.
  EXPECT(Contains(g_items["key:site.b"], "\"d\":\""));
  EXPECT(!Contains(g_items["key:site.b"], Member(doc, "publicKey").c_str()));
  EXPECT(g_items["index"] == "[\"site.b\"]");

  EXPECT(KeyCreateForAbi("site.b", 0, &json, &reason) == LAUFEY_KEY_EXISTS);
  Take(reason);
  EXPECT(KeyCreateForAbi("site.hw", LAUFEY_KEY_HARDWARE_ONLY, &json, &reason) ==
         LAUFEY_KEY_UNAVAILABLE);
  EXPECT(Contains(Take(reason), "no hardware key store"));
  EXPECT(KeyGetForAbi("site.b", &json, &reason) == LAUFEY_KEY_OK);
  EXPECT(Take(json) == doc);

  // Signatures: deterministic (RFC 6979), DER and its raw form agree.
  std::string data64 = Base64UrlEncode(std::vector<uint8_t>{1, 2, 3, 4, 5});
  std::string der64 =
      Sign("site.b", data64, LAUFEY_KEY_SIGNATURE_DER, nullptr, LAUFEY_KEY_OK);
  std::vector<uint8_t> der, raw, from_der;
  EXPECT(Base64UrlDecode(der64, &der) && EcdsaDerToRaw(der, &from_der));
  EXPECT(Sign("site.b", data64, LAUFEY_KEY_SIGNATURE_DER, nullptr,
              LAUFEY_KEY_OK) == der64);
  EXPECT(Base64UrlDecode(Sign("site.b", data64, LAUFEY_KEY_SIGNATURE_RAW,
                              nullptr, LAUFEY_KEY_OK),
                         &raw) &&
         raw == from_der);
  std::string other64 = Base64UrlEncode(std::vector<uint8_t>{1, 2, 3, 4, 6});
  EXPECT(Sign("site.b", other64, LAUFEY_KEY_SIGNATURE_DER, nullptr,
              LAUFEY_KEY_OK) != der64);

  // A key laufey gates with polkit.
  EXPECT(KeyCreateForAbi("site.a", LAUFEY_KEY_REQUIRE_USER_VERIFICATION, &json,
                         &reason) == LAUFEY_KEY_OK);
  EXPECT(Member(Take(json), "userVerification") == "app");
  Sign("site.a", data64, LAUFEY_KEY_SIGNATURE_DER, nullptr,
       LAUFEY_KEY_UNAVAILABLE);  // no polkit action
  if (polkit) {
    EXPECT(!Sign("site.a", data64, LAUFEY_KEY_SIGNATURE_DER,
                 "dev.laufey.test.yes", LAUFEY_KEY_OK)
                .empty());
    EXPECT(Sign("site.a", data64, LAUFEY_KEY_SIGNATURE_DER,
                "dev.laufey.test.dismiss", LAUFEY_KEY_CANCELLED)
               .empty());
    Sign("site.a", data64, LAUFEY_KEY_SIGNATURE_DER, "dev.laufey.test.no",
         LAUFEY_KEY_CANCELLED);
  }

  // Listing: sorted, by prefix, a stale index entry dropped.
  EXPECT(KeyCreateForAbi("other", 0, &json, &reason) == LAUFEY_KEY_OK);
  Take(json);
  char* list = nullptr;
  EXPECT(KeyListForAbi("site.", &list, &reason) == LAUFEY_KEY_OK);
  std::string keys = Take(list);
  EXPECT(keys.find("\"tag\":\"site.a\"") < keys.find("\"tag\":\"site.b\""));
  EXPECT(!Contains(keys, "\"tag\":\"other\""));
  g_items.erase("key:other");
  EXPECT(KeyListForAbi("", &list, &reason) == LAUFEY_KEY_OK);
  EXPECT(!Contains(Take(list), "\"tag\":\"other\""));
  EXPECT(g_items["index"] == "[\"site.a\",\"site.b\"]");

  // A malformed item: refused, and left out of a listing.
  g_items["key:bad"] = "{\"v\":1,\"d\":\"short\"}";
  g_items["index"] = "[\"bad\",\"site.a\",\"site.b\"]";
  EXPECT(KeyGetForAbi("bad", &json, &reason) == LAUFEY_KEY_FAILED);
  EXPECT(Contains(Take(reason), "malformed"));
  EXPECT(KeyListForAbi("", &list, &reason) == LAUFEY_KEY_OK);
  EXPECT(!Contains(Take(list), "\"tag\":\"bad\""));

  // A store that can't answer: never "not found".
  g_store_down = true;
  EXPECT(KeyCreateForAbi("site.c", 0, &json, &reason) ==
         LAUFEY_KEY_UNAVAILABLE);
  EXPECT(Take(reason) == "the keyring is locked");
  EXPECT(KeyGetForAbi("site.b", &json, &reason) == LAUFEY_KEY_UNAVAILABLE);
  Take(reason);
  EXPECT(KeyListForAbi("", &list, &reason) == LAUFEY_KEY_UNAVAILABLE);
  Take(reason);
  g_store_down = false;

  // Deletion.
  EXPECT(KeyDeleteForAbi("site.b", &reason) == LAUFEY_KEY_OK);
  EXPECT(KeyDeleteForAbi("site.b", &reason) == LAUFEY_KEY_NOT_FOUND);
  Take(reason);
  EXPECT(KeyGetForAbi("site.b", &json, &reason) == LAUFEY_KEY_NOT_FOUND);
  Take(reason);
  Sign("site.b", data64, LAUFEY_KEY_SIGNATURE_DER, nullptr,
       LAUFEY_KEY_NOT_FOUND);
  EXPECT(!Contains(g_items["index"], "site.b"));
  EXPECT(g_items.count("key:site.b") == 0);
  SetSoftKeyStoreForTesting(nullptr);
}

}  // namespace

int main() {
  bool polkit = false;
  gchar* daemon = g_find_program_in_path("dbus-daemon");
  GTestDBus* bus = nullptr;
  if (daemon) {
    g_free(daemon);
    bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(bus);
    TestPolkit(g_test_dbus_get_bus_address(bus));
    polkit = true;
    std::printf("polkit: ok\n");
  } else {
    std::printf("polkit skipped: no dbus-daemon\n");
  }

  const char* library = std::getenv("LAUFEY_TEST_WEBAUTHN_LIBRARY");
  bool require =
      std::getenv("LAUFEY_TEST_REQUIRE_WEBAUTHN") &&
      std::strcmp(std::getenv("LAUFEY_TEST_REQUIRE_WEBAUTHN"), "1") == 0;
  if (library && *library) {
    SetPasskeyLinuxLibraryForTesting(library);
    TestKeys(polkit);
    std::printf("software keys: ok\n");
  } else if (require) {
    std::fprintf(stderr, "LAUFEY_TEST_WEBAUTHN_LIBRARY is not set\n");
    return 1;
  } else {
    std::printf("software keys skipped: no LAUFEY_TEST_WEBAUTHN_LIBRARY\n");
    if (!polkit)
      return 77;
  }
  std::printf("laufey_platform_authenticator_linux_test: ok\n");
  std::fflush(stdout);
  // The mock's thread still runs its loop: leave without tearing it down.
  std::_Exit(0);
}
