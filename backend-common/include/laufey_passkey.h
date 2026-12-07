// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Passkeys (WebAuthn ceremonies through the OS platform authenticator), the
// shared half behind the C ABI's passkey_capabilities / passkey_request
// (API >= 37). See docs/passkeys.md.
//
// The wire contract is deliberately the one of `@clerk/electron-passkeys`:
// options go in as WebAuthn JSON with base64url binary fields, and every
// request resolves with one JSON envelope,
//
//   {"ok":true,"credential":{...}}
//   {"ok":false,"error":{"code":"cancelled"|"invalid_rp"|"not_supported"|
//                                "timeout"|"unknown","message":"..."}}
//
// This file holds everything that is not an OS call: the strict options
// parser, base64url, the envelope / clientDataJSON writers, the app-wide
// "one ceremony at a time" slot and the exactly-once completion. The OS
// halves are PasskeyStartMac (passkey_mac.mm), PasskeyStartWin
// (passkey_win.cc) and PasskeyStartLinux (passkey_linux.cc: security keys
// through libwebauthn; Linux has no platform authenticator API).
//
// Nothing here logs: challenges, user handles and credentials never reach
// stderr, and error messages name fields, never their values.

#ifndef LAUFEY_PASSKEY_H_
#define LAUFEY_PASSKEY_H_

#include <laufey.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "laufey_launch_config.h"
#include "laufey_passkey_rp_id.h"

// Must live outside any namespace (see laufey_backend_common.h).
#if defined(__APPLE__) && defined(__OBJC__)
@class NSError;
#endif

namespace laufey_common {

// --- Limits -----------------------------------------------------------------

// Largest options document accepted (bytes, before parsing).
constexpr size_t kPasskeyMaxOptionsBytes = LAUFEY_PASSKEY_MAX_OPTIONS_BYTES;
// Entries in excludeCredentials / allowCredentials.
constexpr size_t kPasskeyMaxCredentials = 256;
// Entries in pubKeyCredParams.
constexpr size_t kPasskeyMaxAlgorithms = 64;
// Entries in one descriptor's transports.
constexpr size_t kPasskeyMaxTransports = 16;
// A user handle is 1..64 bytes (WebAuthn L3 5.4.3).
constexpr size_t kPasskeyMaxUserIdBytes = 64;
// A credential id is at most 1023 bytes (WebAuthn L3 6.1).
constexpr size_t kPasskeyMaxCredentialIdBytes = 1023;
// `timeout` is clamped into this range (milliseconds).
constexpr uint32_t kPasskeyMinTimeoutMs = 1000;
constexpr uint32_t kPasskeyMaxTimeoutMs = 600000;
// The timeout used where the OS needs one and the options carry none
// (Windows; matches @clerk/electron-passkeys).
constexpr uint32_t kPasskeyDefaultTimeoutMs = 60000;
// A canceller installed with a repeat interval (Windows: an
// early WebAuthNCancelCurrentOperation is dropped) runs again this often
// until the OS operation ends, for at most kPasskeyCancelRepeatLimitMs. An
// operation that still hasn't ended by then gives up its slot: the request
// was answered already (Abort), and an OS call that ignores every cancel
// must not refuse every later request with "already in progress".
constexpr uint32_t kPasskeyCancelRepeatMs = 250;
constexpr uint32_t kPasskeyCancelRepeatLimitMs = 60000;

// --- Error codes (the @clerk/electron-passkeys set) --------------------------

constexpr const char kPasskeyCancelled[] = "cancelled";
constexpr const char kPasskeyInvalidRp[] = "invalid_rp";
constexpr const char kPasskeyNotSupported[] = "not_supported";
constexpr const char kPasskeyTimeout[] = "timeout";
constexpr const char kPasskeyUnknown[] = "unknown";

// Message of the error a request gets while another one is in progress.
constexpr const char kPasskeyBusyMessage[] =
    "a passkey request is already in progress";

struct PasskeyError {
  std::string code;
  std::string message;
};

// --- Parsed options ---------------------------------------------------------

struct PasskeyCredentialDescriptor {
  std::vector<uint8_t> id;
  // Known WebAuthn transport strings only ("usb", "nfc", "ble", "internal",
  // "hybrid", "smart-card"); unknown ones are dropped.
  std::vector<std::string> transports;
};

// PublicKeyCredentialCreationOptions as @clerk/electron serializes them.
// Optional strings are empty when absent; enumerations are empty when absent
// or not a value this version knows (WebAuthn: unknown values are ignored).
struct PasskeyCreationOptions {
  std::string rp_id;
  std::string rp_name;
  std::vector<uint8_t> user_id;
  std::string user_name;
  std::string user_display_name;
  std::vector<uint8_t> challenge;
  // The challenge re-encoded canonically (for a clientDataJSON we build).
  std::string challenge_b64url;
  // COSE algorithms of the "public-key" pubKeyCredParams entries, in order.
  // Empty when the options list none (the platform picks its defaults).
  std::vector<int32_t> algorithms;
  bool has_timeout = false;
  uint32_t timeout_ms = 0;  // clamped to [kPasskeyMinTimeoutMs, Max]
  std::string authenticator_attachment;  // "platform" | "cross-platform"
  // "discouraged" | "preferred" | "required"; from residentKey, else from
  // requireResidentKey (WebAuthn L3 5.4.4).
  std::string resident_key;
  std::string user_verification;  // "required" | "preferred" | "discouraged"
  std::string attestation;  // "none" | "indirect" | "direct" | "enterprise"
  std::vector<PasskeyCredentialDescriptor> exclude_credentials;
};

// PublicKeyCredentialRequestOptions as @clerk/electron serializes them.
struct PasskeyRequestOptions {
  std::string rp_id;
  std::vector<uint8_t> challenge;
  std::string challenge_b64url;
  bool has_timeout = false;
  uint32_t timeout_ms = 0;
  std::string user_verification;
  std::vector<PasskeyCredentialDescriptor> allow_credentials;
};

// Parse `json` (already checked for size and UTF-8 by PasskeyBegin, but these
// check again so they can be used on their own). On failure fill `error`
// (code invalid_rp for a missing / malformed RP ID, unknown otherwise) and
// return false.
bool ParsePasskeyCreationOptions(const std::string& json,
                                 PasskeyCreationOptions* out,
                                 PasskeyError* error);
bool ParsePasskeyRequestOptions(const std::string& json,
                                PasskeyRequestOptions* out,
                                PasskeyError* error);

// IsValidPasskeyRpId (the RP ID rule) is in laufey_passkey_rp_id.h.

// The RP ID rule of a caller that decides it itself instead of
// IsValidPasskeyRpId: the web view WebAuthn bridge (laufey_webauthn_bridge.h),
// which defaults it to the calling document's effective domain and checks a
// given one against that domain and the Public Suffix List. `present`: the
// options name an RP ID (rp.id / rpId), `given` its value. Returns the RP ID
// to use in `rp_id`, or false with `error` filled (code invalid_rp).
using PasskeyRpIdResolver =
    std::function<bool(bool present, const std::string& given,
                       std::string* rp_id, PasskeyError* error)>;
bool ParsePasskeyCreationOptions(const std::string& json,
                                 PasskeyCreationOptions* out,
                                 PasskeyError* error,
                                 const PasskeyRpIdResolver& resolve_rp_id);
bool ParsePasskeyRequestOptions(const std::string& json,
                                PasskeyRequestOptions* out, PasskeyError* error,
                                const PasskeyRpIdResolver& resolve_rp_id);

// base64url without padding. Decoding accepts up to two trailing '=' and
// rejects any other character, a length of 1 mod 4, and non-zero trailing
// bits (non-canonical input).
std::string Base64UrlEncode(const uint8_t* data, size_t len);
std::string Base64UrlEncode(const std::vector<uint8_t>& data);
bool Base64UrlDecode(const std::string& in, std::vector<uint8_t>* out);

// --- Results ----------------------------------------------------------------

struct PasskeyRegistrationResult {
  std::vector<uint8_t> credential_id;
  std::vector<uint8_t> client_data_json;
  std::vector<uint8_t> attestation_object;
  // "platform" | "cross-platform"; empty leaves it out (the reader sees null).
  std::string attachment;
  std::vector<std::string> transports;
};

struct PasskeyAssertionResult {
  std::vector<uint8_t> credential_id;
  std::vector<uint8_t> client_data_json;
  std::vector<uint8_t> authenticator_data;
  std::vector<uint8_t> signature;
  // Empty leaves "userHandle" out (non-discoverable credentials).
  std::vector<uint8_t> user_handle;
  std::string attachment;
};

// The envelopes. Strings are made valid UTF-8 first (SanitizeUtf8 of
// laufey_single_instance.h: invalid bytes become U+FFFD, NULs are dropped).
std::string PasskeyRegistrationEnvelope(const PasskeyRegistrationResult& r);
std::string PasskeyAssertionEnvelope(const PasskeyAssertionResult& r);
std::string PasskeyErrorEnvelope(const std::string& code,
                                 const std::string& message);

// The clientDataJSON a client that is not a browser builds for the OS to
// hash (Windows): WebAuthn L3 5.8.1 member order (type, challenge, origin,
// crossOrigin), origin "https://<rp_id>". `type` is "webauthn.create" or
// "webauthn.get". `rp_id` must have passed IsValidPasskeyRpId.
std::string BuildPasskeyClientDataJson(const char* type,
                                       const std::string& challenge_b64url,
                                       const std::string& rp_id);

// --- Ceremonies -------------------------------------------------------------

// One in-flight request. Created by PasskeyBegin, which also gives it the
// app-wide slot: until Finish runs, every other request is refused with
// kPasskeyBusyMessage. Thread-safe.
class PasskeyCeremony : public std::enable_shared_from_this<PasskeyCeremony> {
 public:
  PasskeyCeremony(uint32_t kind, laufey_passkey_result_fn callback,
                  void* user_data);
  ~PasskeyCeremony();
  PasskeyCeremony(const PasskeyCeremony&) = delete;
  PasskeyCeremony& operator=(const PasskeyCeremony&) = delete;

  uint32_t kind() const {
    return kind_;
  }
  bool is_create() const {
    return kind_ == LAUFEY_PASSKEY_CREATE;
  }
  PasskeyCreationOptions& creation() {
    return creation_;
  }
  PasskeyRequestOptions& request() {
    return request_;
  }
  // The options' timeout, if any (clamped).
  bool has_timeout() const;
  uint32_t timeout_ms() const;

  // The OS operation has ended (or never started): release the slot, then
  // deliver `envelope` unless a result was already delivered (Abort). Call
  // exactly once; later calls are ignored.
  void Finish(const std::string& envelope);
  // Deliver an error now, without waiting for the OS: run the canceller so
  // the OS operation ends, and keep the slot until Finish. No-op once a
  // result was delivered.
  void Abort(const char* code, const std::string& message);
  // How to cancel the OS operation (called from Abort, on whatever thread
  // aborts). Installed after an Abort, it runs at once. With `repeat_ms` 0
  // it runs once. Otherwise it runs again every `repeat_ms`, from a thread
  // of its own, until Finish (or kPasskeyCancelRepeatLimitMs): for an OS
  // that silently drops a cancel which arrives before the operation is
  // registered, and then never ends it (Windows WebAuthn).
  void SetCanceller(std::function<void()> cancel, uint32_t repeat_ms = 0);
  // The native window the ceremony is anchored to (NSWindow* / HWND), for
  // PasskeyWindowClosing.
  void SetWindowKey(const void* key);
  const void* window_key() const;
  // Abort with `timeout` after `ms` unless a result was delivered first. One
  // short-lived thread per call; it holds a reference until it wakes.
  void StartTimeout(uint32_t ms);

  bool delivered() const;
  bool finished() const;

 private:
  void Deliver(const std::string& envelope);
  // Runs `cancel` now and, with `repeat_ms`, again until Finish.
  void RunCanceller(std::function<void()> cancel, uint32_t repeat_ms);

  const uint32_t kind_;
  const laufey_passkey_result_fn callback_;
  void* const user_data_;
  PasskeyCreationOptions creation_;
  PasskeyRequestOptions request_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool delivered_ = false;  // the callback ran (or is running)
  bool finished_ = false;   // the OS operation ended; slot released
  bool aborted_ = false;
  bool cancel_ran_ = false;
  std::function<void()> canceller_;
  uint32_t cancel_repeat_ms_ = 0;
  const void* window_key_ = nullptr;
};

// Validate a request and take the app-wide slot. On any failure (NULL or
// oversized options, not UTF-8, unknown kind, malformed options, an RP ID
// the launch file's "passkeyRpIds" doesn't list, another request in
// progress) the error envelope is delivered through `callback`
// synchronously, on the calling thread, and nullptr is returned. A NULL
// `callback` makes the call a no-op (returns nullptr).
std::shared_ptr<PasskeyCeremony> PasskeyBegin(uint32_t kind,
                                              const char* options_json,
                                              laufey_passkey_result_fn callback,
                                              void* user_data);

// Whether `rp_id` is one of `allowed` (the launch file's "passkeyRpIds"),
// ignoring ASCII case.
bool IsPasskeyRpIdAllowed(const std::string& rp_id,
                          const std::vector<std::string>& allowed);

// The relying parties a launch file pins for PasskeyBegin: its
// "passkeyRpIds" when it has the key; else, in a "strictPolicy" file, none
// (an empty list: every ceremony is refused, fail closed); else null (any RP
// ID the parser accepts, the stock default).
const std::vector<std::string>* PasskeyRpIdPin(const LaunchConfig& launch);

// PasskeyBegin with the app's relying parties given, for tests: with
// `allowed_rp_ids` non-null, a ceremony whose RP ID (rp.id / rpId) is not in
// it is refused with invalid_rp before it takes the slot or reaches the OS;
// null allows any. PasskeyBegin passes PasskeyRpIdPin(ProcessLaunchConfig()).
std::shared_ptr<PasskeyCeremony> PasskeyBeginWithRpIds(
    uint32_t kind, const char* options_json, laufey_passkey_result_fn callback,
    void* user_data, const std::vector<std::string>* allowed_rp_ids);

// PasskeyBegin for the web view WebAuthn bridge: the RP ID comes from
// `resolve_rp_id` (never the passkeyRpIds pin, which binds the app's own
// API, whose origin is https://<rpId>; the bridge's origin is the calling
// document's). Same slot, same synchronous error delivery.
std::shared_ptr<PasskeyCeremony> PasskeyBeginForWebAuthnBridge(
    uint32_t kind, const char* options_json, laufey_passkey_result_fn callback,
    void* user_data, const PasskeyRpIdResolver& resolve_rp_id);

// Deliver an error envelope without a ceremony (e.g. not_supported on a
// platform without a passkey API). No-op for a NULL callback.
void PasskeyReportError(laufey_passkey_result_fn callback, void* user_data,
                        const char* code, const std::string& message);

// The not_supported answer of a backend / platform without passkeys.
void PasskeyReportNotSupported(laufey_passkey_result_fn callback,
                               void* user_data);

// A native window is closing: if the request in progress is anchored to it,
// abort it with `cancelled`. Backends call this from their window teardown.
void PasskeyWindowClosing(const void* window_key);

// The app is quitting (quit()): the request in progress, whatever window it
// is anchored to, is aborted with `cancelled`, which cancels its OS
// operation, so an OS dialog (Windows Security) doesn't stay on screen
// after the app. Any thread.
void PasskeyAppQuitting();

// Test-only: whether a ceremony holds the app-wide slot.
bool PasskeyBusyForTesting();
// Replaces kPasskeyCancelRepeatLimitMs (0 restores it). Tests only.
void SetPasskeyCancelRepeatLimitForTesting(uint32_t ms);

#ifdef __APPLE__
// LAUFEY_PASSKEY_* capability flags: both on macOS 12+ (the platform and
// security-key providers share the OS sheet), 0 before.
uint32_t PasskeyCapabilitiesMac();
// Whether this process is signed with the managed entitlement
// com.apple.developer.web-browser.public-key-credential (macOS 13.3+), which
// lets WebKit (WKWebView) and AuthenticationServices run WebAuthn for any
// relying party, not only the app's associated domains. Read once from the
// process's own signature (SecTask), then cached. Any thread.
bool HasWebBrowserPublicKeyCredentialEntitlement();
// Run the ceremony through ASAuthorizationController. MAIN THREAD ONLY.
// `ns_window` is the NSWindow* (bridged, not retained) to anchor the sheet
// to, or nullptr for the app's key / main / first visible window. Always
// ends with ceremony->Finish.
void PasskeyStartMac(std::shared_ptr<PasskeyCeremony> ceremony,
                     void* ns_window);
// The web view WebAuthn bridge's ceremony (laufey_webauthn_session.h's
// fallthrough): as PasskeyStartMac, for a ceremony from
// PasskeyBeginForWebAuthnBridge, timed out after `timeout_ms`. With
// PasskeyMacBridgeAnyOrigin the client data names `origin` (the calling
// document's, from the engine; AuthenticationServices' web-browser
// providers); without it the OS names "https://<rpId>" itself, so a document
// of any other origin is refused (unknown). The OS serializes clientDataJSON
// either way: the caller checks it (WebAuthnPageResponseFromOsEnvelope).
// MAIN THREAD (hops there otherwise). Always ends with ceremony->Finish.
void PasskeyStartMacForWebAuthnBridge(std::shared_ptr<PasskeyCeremony> ceremony,
                                      const std::string& origin,
                                      uint32_t timeout_ms, void* ns_window);
// Whether the bridge's ceremonies may name any origin: macOS 13.5+ and
// HasWebBrowserPublicKeyCredentialEntitlement. Any thread.
bool PasskeyMacBridgeAnyOrigin();
#ifdef __OBJC__
// How an ASAuthorizationController error becomes an envelope error:
// Canceled -> cancelled; a failure whose text says the app is not associated
// with the domain -> invalid_rp; NotHandled / NotInteractive ->
// not_supported; a timeout -> timeout; anything else -> unknown. The message
// is the error's localizedDescription. Exposed for tests.
PasskeyError MapAuthorizationErrorMac(NSError* error);
#endif
#endif

#ifdef __linux__
// Linux: security keys (USB / HID) through libwebauthn, in
// liblaufey_webauthn.so beside the backend (passkey_linux.cc,
// webauthn-linux/). LAUFEY_PASSKEY_SECURITY_KEYS when the library loads and
// can list HID devices (with or without a key plugged in), else 0 with why
// in `reason`. Any thread.
uint32_t PasskeyCapabilitiesLinux(std::string* reason = nullptr);
// Runs the ceremony in the library (its own thread); the user is asked to
// insert / touch the key and for its PIN in GTK dialogs, transient for
// `gtk_window` (a GtkWindow*, or null: CEF). `window_key` (may be null) is
// what the backend passes to PasskeyWindowClosing for the anchor window.
// Any thread. Always ends with ceremony->Finish.
void PasskeyStartLinux(std::shared_ptr<PasskeyCeremony> ceremony,
                       void* gtk_window, const void* window_key);

// The web view WebAuthn bridge's ceremony (laufey_webauthn_bridge.h): as
// PasskeyStartLinux, for a ceremony from PasskeyBeginForWebAuthnBridge, but
// clientDataJSON names `origin` (the calling document's serialized origin,
// from the engine, already checked with CheckWebAuthnCaller), the timeout is
// ClampWebAuthnBridgeTimeout's, and a result whose clientDataJSON is not
// BuildWebAuthnClientDataJson's, byte for byte, is refused. A library without
// the bridge's entry point answers not_supported.
void PasskeyStartLinuxForWebAuthnBridge(
    std::shared_ptr<PasskeyCeremony> ceremony, const std::string& origin,
    void* gtk_window, const void* window_key);
// Whether the loaded library has the bridge's entry point.
bool PasskeyLinuxBridgeAvailable();
// The bridge's envelope for the library's result document: a credential in
// WebAuthnCredentialEnvelope's form (laufey_webauthn_bridge.h), refused
// unless its clientDataJSON is `client_data_json` and it passes
// ValidateWebAuthnCredential for `rp_id`; an error carrying
// "domException":"InvalidStateError" when the library names it.
std::string PasskeyLinuxBridgeEnvelope(bool create, const std::string& result,
                                       const std::string& rp_id,
                                       const std::string& client_data_json);

// The pieces, exposed for tests: the canonical options documents the
// library gets (WebAuthn JSON, built from the parsed options; `timeout_ms`
// the ceremony's), whether an allow list can be met by a USB key (an entry
// without transports, or one naming "usb"), and the envelope for the
// library's result document.
std::string PasskeyLinuxCreationJson(const PasskeyCreationOptions& options,
                                     uint32_t timeout_ms);
std::string PasskeyLinuxRequestJson(const PasskeyRequestOptions& options,
                                    uint32_t timeout_ms);
bool PasskeyLinuxReachable(const std::vector<PasskeyCredentialDescriptor>& list,
                           std::string* why);
std::string PasskeyLinuxEnvelope(bool create, const std::string& result_json);

// Tests: the UI requests answered by the test instead of GTK dialogs
// (`pin`'s reply must be called once; null cancels), and the library loaded
// from `path` instead of the backend's directory.
struct PasskeyLinuxUi {
  std::function<void(uint32_t status)> status;
  std::function<void(int32_t attempts_left,
                     std::function<void(const char* pin)> reply)>
      pin;
  std::function<void()> closed;
};
void SetPasskeyLinuxUiForTesting(const PasskeyLinuxUi* ui);
void SetPasskeyLinuxLibraryForTesting(const std::string& path);
// The loaded library's dlopen() handle (null when it isn't loaded).
void* PasskeyLinuxLibraryHandleForTesting();
// liblaufey_webauthn.so's dlopen() handle for its other entry points (the
// platform authenticator's software keys), loaded on first use; null with
// why in `error` when it isn't there.
void* PasskeyLinuxLibraryHandle(std::string* error);
#endif

#ifdef _WIN32
// LAUFEY_PASSKEY_* capability flags from webauthn.dll: SECURITY_KEYS when the
// API is present, PLATFORM_AUTHENTICATOR when Windows Hello is available.
uint32_t PasskeyCapabilitiesWin();
// Run the ceremony through webauthn.dll on a worker thread (the calls block
// while the OS dialog is up). Any thread. `hwnd` (HWND) owns the dialog; if
// NULL, the foreground window when it belongs to this process, else the
// first visible top-level window of the process. Always ends
// with ceremony->Finish.
void PasskeyStartWin(std::shared_ptr<PasskeyCeremony> ceremony, void* hwnd);
// The web view WebAuthn bridge's ceremony (laufey_webauthn_session.h's
// fallthrough): as PasskeyStartWin, for a ceremony from
// PasskeyBeginForWebAuthnBridge, with `client_data_json` (the bridge's
// BuildWebAuthnClientDataJson bytes, naming the calling document's origin)
// as the bytes the OS hashes and returns, timed out after `timeout_ms`.
// Any thread. Always ends with ceremony->Finish.
void PasskeyStartWinForWebAuthnBridge(std::shared_ptr<PasskeyCeremony> ceremony,
                                      const std::string& client_data_json,
                                      uint32_t timeout_ms, void* hwnd);
#endif

}  // namespace laufey_common

#endif  // LAUFEY_PASSKEY_H_
