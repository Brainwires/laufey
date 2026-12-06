// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The browser half of WebAuthn for engines that have none (WebKitGTK, WebKit
// bug 205350): the checks a browser makes before it lets a page use a
// credential (WebAuthn L3 5.1.3 / 5.1.4), the clientDataJSON it builds, and
// the DOMException each failure becomes. The ceremony itself is the app
// passkey path's (laufey_passkey.h: the app-wide slot, the strict options
// parser, liblaufey_webauthn.so on Linux).
//
// Nothing here trusts the page: the caller's origin is what the engine says
// the calling document's origin is (WebAuthnCaller), the RP ID is checked
// against it here, and clientDataJSON is built here from that origin and the
// parsed challenge. A page-supplied clientData is never read.
//
// Pure (no engine or OS call), so every rule has unit tests
// (tests/webauthn_bridge_test.cc). The Public Suffix List comes from the
// caller (WebKitGTK's libsoup / libpsl), as a function.

#ifndef LAUFEY_WEBAUTHN_BRIDGE_H_
#define LAUFEY_WEBAUTHN_BRIDGE_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "laufey_passkey.h"

namespace laufey_common {

// --- DOMExceptions
// -------------------------------------------------------------

enum class WebAuthnDomError {
  kNone,
  kNotAllowed,    // "NotAllowedError"
  kSecurity,      // "SecurityError"
  kNotSupported,  // "NotSupportedError"
  kInvalidState,  // "InvalidStateError"
  kAbort,         // "AbortError"
  kConstraint,    // "ConstraintError"
  kType,          // a TypeError (malformed options), not a DOMException
};

// The DOMException's name ("TypeError" for kType, "" for kNone).
const char* WebAuthnDomErrorName(WebAuthnDomError error);

// The DOMException for a failed ceremony's envelope code (laufey_passkey.h)
// and the library's "domException" member (may be empty): cancelled,
// timeout and unknown -> NotAllowedError (WebAuthn hides which: 5.1.3 step
// 21, 5.1.4 step 20), invalid_rp -> SecurityError, not_supported ->
// NotSupportedError; "InvalidStateError" from the library (an excluded
// credential) wins.
WebAuthnDomError WebAuthnDomErrorForEnvelope(const std::string& code,
                                             const std::string& dom_exception);

// The DOMException for options the parser refused: invalid_rp ->
// SecurityError, not_supported -> NotSupportedError, anything else (a
// malformed document) -> TypeError.
WebAuthnDomError WebAuthnDomErrorForParse(const PasskeyError& error);

// --- The caller
// ----------------------------------------------------------------

// The calling document, as the ENGINE reports it (never the page).
struct WebAuthnCaller {
  // The document's security origin: scheme, host (lowercase; an IPv6
  // address in brackets) and port (-1: the scheme's default). `opaque` for
  // an opaque origin (a sandboxed document, data:, about:blank's own).
  std::string scheme;
  std::string host;
  int port = -1;
  bool opaque = false;
  // Whether the document is its view's top-level document, and else the
  // top-level document's serialized origin.
  bool top_frame = true;
  std::string top_origin;
};

// The caller's serialized origin ("scheme://host[:port]"), "null" when
// opaque.
std::string WebAuthnCallerOrigin(const WebAuthnCaller& caller);

// Whether `host` is an IPv4 address (dotted quad) or a bracketed IPv6 one.
bool IsWebAuthnIpHost(const std::string& host);

// Whether a document of this origin is a secure context WebAuthn runs in:
// https, or http on a loopback host (localhost, *.localhost, 127.0.0.0/8,
// [::1]) as Secure Contexts treats it. Anything else (http elsewhere, a
// custom scheme such as the app's own) is refused in phase 1.
bool IsWebAuthnSecureOrigin(const std::string& scheme, const std::string& host);

// Whether the caller may run a ceremony at all: not opaque (NotAllowedError,
// WebAuthn 5.1.3 step 4), a secure context (SecurityError), and its view's
// top-level document or a frame of the same origin (a cross-origin iframe is
// NotAllowedError: phase 1 implements no `publickey-credentials-*`
// permissions policy). kNone when it may; else why in `why`.
WebAuthnDomError CheckWebAuthnCaller(const WebAuthnCaller& caller,
                                     std::string* why);

// --- The RP ID
// -----------------------------------------------------------------

// Whether `domain` (lowercase ASCII, no trailing dot) is a public suffix:
// "com", "co.uk", "github.io" (the list's private section counts, as in
// browsers). Unknown TLDs count as public suffixes (the list's "*" rule).
using WebAuthnPublicSuffixFn = std::function<bool(const std::string& domain)>;

// WebAuthn L3 5.1.3 step 7 / 5.1.4 step 6 for a document on `host` (the
// caller's): without an RP ID (`present` false) it is the host (its
// effective domain); a given one must equal the host, or (a domain host
// only) be a dot-aligned suffix of it that is not a public suffix; on an IP
// host it must equal the host. A given RP ID is compared exactly, as
// WebAuthn does: uppercase, a trailing dot or a Unicode (U-label) name
// doesn't match the engine's lowercase A-label host. Fails closed without a
// public suffix function. SecurityError on refusal, with why in `why`.
WebAuthnDomError ResolveWebAuthnRpId(const std::string& host, bool present,
                                     const std::string& given,
                                     const WebAuthnPublicSuffixFn& is_public,
                                     std::string* rp_id, std::string* why);

// ResolveWebAuthnRpId as the options parser's RP ID rule.
PasskeyRpIdResolver WebAuthnRpIdResolver(const std::string& host,
                                         WebAuthnPublicSuffixFn is_public);

// --- clientDataJSON and the timeout ------------------------------------------

// The clientDataJSON the bridge hashes (WebAuthn L3 5.8.1.2), byte for byte:
// {"type":<type>,"challenge":<challenge_b64url>,"origin":<origin>,
//  "crossOrigin":false}. `type` "webauthn.create" or "webauthn.get";
// `origin` a serialized origin from WebAuthnCallerOrigin. Empty when the
// type is another, or the challenge or origin holds a character that would
// need escaping (neither can: base64url, and an origin's characters).
std::string BuildWebAuthnClientDataJson(const std::string& type,
                                        const std::string& challenge_b64url,
                                        const std::string& origin);

// The ceremony's time: the options' timeout clamped into [30 s, 300 s],
// 120 s when they give none (WebAuthn leaves the range to the client).
constexpr uint32_t kWebAuthnBridgeMinTimeoutMs = 30000;
constexpr uint32_t kWebAuthnBridgeMaxTimeoutMs = 300000;
constexpr uint32_t kWebAuthnBridgeDefaultTimeoutMs = 120000;
uint32_t ClampWebAuthnBridgeTimeout(bool has_timeout, uint32_t timeout_ms);

// --- The page's requests
// ------------------------------------------------------

// A message from the bridge's isolated-world glue: {"op", "id", "origin",
// "mediation", "publicKey"}. `op` "create", "get", "cancel" (of `id`) or
// "capabilities"; `id` the page's own number for the request; `origin` the
// glue's self.origin (checked against the committed origin by the engine
// layer); `public_key_json` the publicKey options re-serialized (binary
// members base64url), and its "extensions" / "hints" members on their own
// ("" when absent).
struct WebAuthnPageRequest {
  std::string op;
  uint64_t id = 0;
  std::string origin;
  std::string mediation;  // "", "optional", "conditional", "required",
                          // "silent"
  std::string public_key_json;
  std::string extensions_json;
  std::string hints_json;
};
constexpr size_t kWebAuthnMaxPageMessageBytes = 131072;
bool ParseWebAuthnPageRequest(const std::string& message,
                              WebAuthnPageRequest* out, std::string* why);

// What the page gets back: {"ok":true,"credential":{...}} or
// {"ok":false,"name":"<DOMException or TypeError>","message":"..."}.
std::string WebAuthnPageErrorJson(WebAuthnDomError error,
                                  const std::string& message);
// A ceremony's envelope (laufey_passkey.h's, or WebAuthnCredentialEnvelope)
// as the page response: a credential passes through, an error becomes its
// DOMException (WebAuthnDomErrorForEnvelope, the envelope's "domException").
std::string WebAuthnPageResponseFromEnvelope(const std::string& envelope);

// --- Credentials
// -----------------------------------------------------------------

// A credential from an authenticator (the provider, or the security-key
// library), binary members decoded.
struct WebAuthnCredentialParts {
  std::vector<uint8_t> raw_id;
  std::vector<uint8_t> attestation_object;  // create
  std::vector<uint8_t> authenticator_data;
  std::vector<uint8_t> public_key;  // create, optional (SPKI)
  bool has_public_key_algorithm = false;
  int64_t public_key_algorithm = 0;  // create
  std::vector<std::string> transports;
  std::vector<uint8_t> signature;    // get
  std::vector<uint8_t> user_handle;  // get, optional
  std::string attachment;            // "", "platform", "cross-platform"
  std::string extension_results_json = "{}";
};

// The structural checks a credential passes before a page sees it: a raw id
// of 1..1023 bytes; authenticator data of 37+ bytes whose RP ID hash is
// SHA-256(`rp_id`), with user presence and (create) attested credential data
// flagged; create: an attestation object and a COSE algorithm; get: a
// signature, a user handle of at most 64 bytes; bounded sizes; a known
// attachment; known transports only (others dropped).
bool ValidateWebAuthnCredential(bool create, const std::string& rp_id,
                                WebAuthnCredentialParts* parts,
                                std::string* why);

// {"ok":true,"credential":{"id","rawId","type":"public-key",
//  "authenticatorAttachment","response":{"clientDataJSON",...},
//  "clientExtensionResults"}} with `client_data_json` (the bytes built here)
// as the response's clientDataJSON.
std::string WebAuthnCredentialEnvelope(bool create,
                                       const WebAuthnCredentialParts& parts,
                                       const std::string& client_data_json);

// The security-key library's result document (laufey_webauthn_abi.h:
// credentialId, authenticatorData, ... flat, base64url) as parts.
bool WebAuthnCredentialPartsFromLibrary(bool create, const std::string& doc,
                                        WebAuthnCredentialParts* parts,
                                        std::string* client_data_b64url,
                                        std::string* why);

// --- An OS authenticator's answer
// ---------------------------------------------
//
// The back ends whose fallthrough is the OS's own WebAuthn API
// (AuthenticationServices on macOS, webauthn.dll on Windows) get its answer
// as laufey_passkey.h's envelope. These turn it into the page's response,
// with the same checks a provider's credential passes.

// The authenticator data inside a CTAP2 attestation object (the CBOR map's
// "authData" byte string). Definite-length CBOR only, nested at most 16
// deep; false for anything else.
bool WebAuthnAuthDataFromAttestationObject(
    const std::vector<uint8_t>& attestation_object,
    std::vector<uint8_t>* auth_data);

// The attested credential data of authenticator data with the AT flag: the
// credential id and the COSE algorithm (the credential public key's label
// 3). False when it has none or it is malformed.
bool WebAuthnAttestedCredential(const std::vector<uint8_t>& auth_data,
                                std::vector<uint8_t>* credential_id,
                                int64_t* algorithm);

// Whether `theirs`, a clientDataJSON an OS authenticator serialized itself,
// says exactly what `ours` (BuildWebAuthnClientDataJson's) says: the same
// type, challenge and origin, crossOrigin false or absent, no topOrigin and
// no other member, no member twice. Byte-equal is always a match.
bool WebAuthnClientDataMatches(const std::string& theirs,
                               const std::string& ours);

// The page response for an OS authenticator's envelope: an error becomes its
// DOMException (WebAuthnPageResponseFromEnvelope); a credential must carry
// `client_data_json` byte for byte or, with `os_serializes_client_data` (an
// OS that builds clientDataJSON itself from the origin and challenge given,
// AuthenticationServices), a WebAuthnClientDataMatches one, whose bytes then
// go to the page (the signature covers them). The authenticator data comes
// from the attestation object for a registration (its credential id must be
// the rawId, its algorithm is publicKeyAlgorithm), and the credential must
// pass ValidateWebAuthnCredential for `rp_id`. Anything else is
// NotAllowedError.
std::string WebAuthnPageResponseFromOsEnvelope(
    bool create, const std::string& envelope, const std::string& rp_id,
    const std::string& client_data_json, bool os_serializes_client_data);

// --- The provider (laufey_webauthn_provider.h)
// ----------------------------------

// What a ceremony is, as the provider's REQUEST event names it.
struct WebAuthnProviderContext {
  std::string origin;      // the engine-verified origin
  std::string top_origin;  // the top-level document's (= origin: top frame)
  std::string rp_id;
  std::string client_data_json;  // the exact bytes to sign over (hashed)
  std::string mediation;
  uint32_t timeout_ms = 0;
  uint32_t window_id = 0;
  uint32_t webview_id = 0;      // 0: the window's own page
  std::string extensions_json;  // "" when none
  std::string hints_json;       // "" when none
};

// The REQUEST event's JSON (docs/webviews.md, "WebAuthn provider"): id,
// kind, origin, topOrigin, sameOriginWithAncestors, rpId, clientDataJSON
// (base64url of the bytes), clientDataHash (base64url SHA-256), mediation,
// timeout, windowId, webviewId, and "options": the parsed options in
// WebAuthn's JSON form (binary members base64url), extensions as given.
std::string WebAuthnProviderCreateEvent(uint64_t id,
                                        const WebAuthnProviderContext& ctx,
                                        const PasskeyCreationOptions& options);
std::string WebAuthnProviderGetEvent(uint64_t id,
                                     const WebAuthnProviderContext& ctx,
                                     const PasskeyRequestOptions& options);

// The provider's answer, decided.
struct WebAuthnProviderAnswer {
  enum class Kind { kCredential, kError, kFallthrough };
  Kind kind = Kind::kError;
  std::string envelope;  // kCredential: WebAuthnCredentialEnvelope's
  WebAuthnDomError error = WebAuthnDomError::kNotAllowed;  // kError
  std::string message;                                     // kError
};

// {"type":"credential","credential":{WebAuthn's RegistrationResponseJSON /
// AuthenticationResponseJSON}}, {"type":"error","name":..,"message":..} or
// {"type":"fallthrough"}. A credential must pass ValidateWebAuthnCredential;
// a clientDataJSON in it, if any, must be `client_data_json` byte for byte;
// an "id" must be rawId's base64url. Anything else, or an error name that
// isn't NotAllowedError, InvalidStateError, NotSupportedError,
// SecurityError, AbortError or ConstraintError, is NotAllowedError.
WebAuthnProviderAnswer ParseWebAuthnProviderAnswer(
    bool create, const std::string& json, const std::string& rp_id,
    const std::string& client_data_json);

}  // namespace laufey_common

#endif  // LAUFEY_WEBAUTHN_BRIDGE_H_
