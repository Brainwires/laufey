// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The browser checks of the web view WebAuthn bridge. See
// laufey_webauthn_bridge.h and docs/webviews.md ("WebAuthn").

#include "laufey_webauthn_bridge.h"

#include <string>
#include <utility>

#include "laufey_bridge_origin.h"
#include "laufey_passkey_rp_id.h"

namespace laufey_common {

namespace {

bool EndsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsIpv4(const std::string& host) {
  int parts = 0;
  size_t i = 0;
  while (i <= host.size()) {
    size_t start = i;
    int value = 0;
    while (i < host.size() && host[i] >= '0' && host[i] <= '9') {
      value = value * 10 + (host[i] - '0');
      if (value > 255 || i - start >= 3)
        return false;
      ++i;
    }
    if (i == start)
      return false;
    ++parts;
    if (i == host.size())
      break;
    if (host[i] != '.')
      return false;
    ++i;
  }
  return parts == 4;
}

bool IsIpv6(const std::string& host) {
  if (host.size() < 4 || host.front() != '[' || host.back() != ']')
    return false;
  for (size_t i = 1; i + 1 < host.size(); ++i) {
    char c = host[i];
    bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == ':' ||
              c == '.';
    if (!ok)
      return false;
  }
  return true;
}

// The longest dot-aligned suffix of `host` (host itself included) that is a
// public suffix; empty when none is.
std::string PublicSuffixOf(const std::string& host,
                           const WebAuthnPublicSuffixFn& is_public) {
  size_t pos = 0;
  while (true) {
    std::string suffix = host.substr(pos);
    if (is_public(suffix))
      return suffix;
    size_t dot = host.find('.', pos);
    if (dot == std::string::npos)
      return std::string();
    pos = dot + 1;
  }
}

bool IsChallengeChar(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool IsSerializedOriginChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
         c == '-' || c == ':' || c == '[' || c == ']';
}

}  // namespace

const char* WebAuthnDomErrorName(WebAuthnDomError error) {
  switch (error) {
    case WebAuthnDomError::kNone:
      return "";
    case WebAuthnDomError::kNotAllowed:
      return "NotAllowedError";
    case WebAuthnDomError::kSecurity:
      return "SecurityError";
    case WebAuthnDomError::kNotSupported:
      return "NotSupportedError";
    case WebAuthnDomError::kInvalidState:
      return "InvalidStateError";
    case WebAuthnDomError::kAbort:
      return "AbortError";
    case WebAuthnDomError::kType:
      return "TypeError";
  }
  return "NotAllowedError";
}

WebAuthnDomError WebAuthnDomErrorForEnvelope(const std::string& code,
                                             const std::string& dom_exception) {
  if (dom_exception == "InvalidStateError")
    return WebAuthnDomError::kInvalidState;
  if (code == kPasskeyInvalidRp)
    return WebAuthnDomError::kSecurity;
  if (code == kPasskeyNotSupported)
    return WebAuthnDomError::kNotSupported;
  // cancelled, timeout, unknown, and anything new: WebAuthn tells the page
  // no more than NotAllowedError.
  return WebAuthnDomError::kNotAllowed;
}

WebAuthnDomError WebAuthnDomErrorForParse(const PasskeyError& error) {
  if (error.code == kPasskeyInvalidRp)
    return WebAuthnDomError::kSecurity;
  if (error.code == kPasskeyNotSupported)
    return WebAuthnDomError::kNotSupported;
  return WebAuthnDomError::kType;
}

std::string WebAuthnCallerOrigin(const WebAuthnCaller& caller) {
  if (caller.opaque)
    return kOpaqueOrigin;
  return SerializeOrigin(caller.scheme, caller.host, caller.port);
}

bool IsWebAuthnIpHost(const std::string& host) {
  return IsIpv4(host) || IsIpv6(host);
}

bool IsWebAuthnSecureOrigin(const std::string& scheme,
                            const std::string& host) {
  if (host.empty())
    return false;
  if (scheme == "https")
    return true;
  if (scheme != "http")
    return false;
  if (host == "localhost" || EndsWith(host, ".localhost") || host == "[::1]")
    return true;
  return IsIpv4(host) && host.compare(0, 4, "127.") == 0;
}

WebAuthnDomError CheckWebAuthnCaller(const WebAuthnCaller& caller,
                                     std::string* why) {
  std::string origin = WebAuthnCallerOrigin(caller);
  if (origin == kOpaqueOrigin) {
    if (why)
      *why = "the document's origin is opaque";
    return WebAuthnDomError::kNotAllowed;
  }
  if (!IsWebAuthnSecureOrigin(caller.scheme, caller.host)) {
    if (why)
      *why = "the document is not a secure context";
    return WebAuthnDomError::kSecurity;
  }
  if (!caller.top_frame && caller.top_origin != origin) {
    if (why)
      *why = "a cross-origin frame may not use WebAuthn";
    return WebAuthnDomError::kNotAllowed;
  }
  return WebAuthnDomError::kNone;
}

WebAuthnDomError ResolveWebAuthnRpId(const std::string& host, bool present,
                                     const std::string& given,
                                     const WebAuthnPublicSuffixFn& is_public,
                                     std::string* rp_id, std::string* why) {
  auto refuse = [why](const char* reason) {
    if (why)
      *why = reason;
    return WebAuthnDomError::kSecurity;
  };
  rp_id->clear();
  if (host.empty())
    return refuse("the document has no host");
  if (IsWebAuthnIpHost(host)) {
    // An IP address is its own effective domain; nothing else matches it.
    if (present && given != host)
      return refuse("the RP ID must be the document's IP address");
    *rp_id = host;
    return WebAuthnDomError::kNone;
  }
  if (!IsValidPasskeyRpId(host))
    return refuse("the document's host is not a valid domain");
  if (!present) {
    *rp_id = host;
    return WebAuthnDomError::kNone;
  }
  if (!IsValidPasskeyRpId(given))
    return refuse("the RP ID is not a valid lowercase ASCII domain");
  if (given == host) {
    *rp_id = given;
    return WebAuthnDomError::kNone;
  }
  if (!EndsWith(host, "." + given))
    return refuse("the RP ID is not the document's domain or a parent of it");
  if (!is_public)
    return refuse("no Public Suffix List to check the RP ID against");
  // HTML's "is a registrable domain suffix of": not a public suffix itself,
  // and not inside the host's public suffix (e.g. "s3.amazonaws.com" for a
  // host under "bucket.s3.amazonaws.com" when that whole name is a suffix).
  if (is_public(given))
    return refuse("the RP ID is a public suffix");
  std::string host_suffix = PublicSuffixOf(host, is_public);
  if (!host_suffix.empty() &&
      (host_suffix == given || EndsWith(host_suffix, "." + given))) {
    return refuse("the RP ID is inside the document's public suffix");
  }
  *rp_id = given;
  return WebAuthnDomError::kNone;
}

PasskeyRpIdResolver WebAuthnRpIdResolver(const std::string& host,
                                         WebAuthnPublicSuffixFn is_public) {
  return [host, is_public = std::move(is_public)](
             bool present, const std::string& given, std::string* rp_id,
             PasskeyError* error) {
    std::string why;
    if (ResolveWebAuthnRpId(host, present, given, is_public, rp_id, &why) ==
        WebAuthnDomError::kNone) {
      return true;
    }
    error->code = kPasskeyInvalidRp;
    error->message = why;
    return false;
  };
}

std::string BuildWebAuthnClientDataJson(const std::string& type,
                                        const std::string& challenge_b64url,
                                        const std::string& origin) {
  if (type != "webauthn.create" && type != "webauthn.get")
    return std::string();
  if (challenge_b64url.empty())
    return std::string();
  for (char c : challenge_b64url) {
    if (!IsChallengeChar(c))
      return std::string();
  }
  size_t sep = origin.find("://");
  std::string scheme = sep == std::string::npos ? "" : origin.substr(0, sep);
  if ((scheme != "https" && scheme != "http") || origin.size() == sep + 3)
    return std::string();
  for (size_t i = sep + 3; i < origin.size(); ++i) {
    if (!IsSerializedOriginChar(origin[i]))
      return std::string();
  }
  return "{\"type\":\"" + type + "\",\"challenge\":\"" + challenge_b64url +
         "\",\"origin\":\"" + origin + "\",\"crossOrigin\":false}";
}

uint32_t ClampWebAuthnBridgeTimeout(bool has_timeout, uint32_t timeout_ms) {
  if (!has_timeout)
    return kWebAuthnBridgeDefaultTimeoutMs;
  if (timeout_ms < kWebAuthnBridgeMinTimeoutMs)
    return kWebAuthnBridgeMinTimeoutMs;
  if (timeout_ms > kWebAuthnBridgeMaxTimeoutMs)
    return kWebAuthnBridgeMaxTimeoutMs;
  return timeout_ms;
}

}  // namespace laufey_common
