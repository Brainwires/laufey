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

#include <cstdint>
#include <functional>
#include <string>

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

}  // namespace laufey_common

#endif  // LAUFEY_WEBAUTHN_BRIDGE_H_
