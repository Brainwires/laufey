// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The browser checks of the web view WebAuthn bridge. See
// laufey_webauthn_bridge.h and docs/webviews.md ("WebAuthn").

#include "laufey_webauthn_bridge.h"

#include <cmath>
#include <initializer_list>
#include <locale>
#include <sstream>
#include <string>
#include <utility>

#include "json_reader.h"
#include "laufey_bridge_origin.h"
#include "laufey_notifications.h"  // Sha256Digest
#include "laufey_passkey_rp_id.h"
#include "laufey_single_instance.h"  // SanitizeUtf8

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

using json::JsonReader;
using json::JsonValue;

// --- JSON out
// --------------------------------------------------------------------

void AppendString(std::string* out, const std::string& raw) {
  std::string s = SanitizeUtf8(raw);
  out->push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        out->append("\\\"");
        break;
      case '\\':
        out->append("\\\\");
        break;
      default:
        if (c < 0x20) {
          static const char kHex[] = "0123456789abcdef";
          out->append("\\u00");
          out->push_back(kHex[c >> 4]);
          out->push_back(kHex[c & 0xF]);
        } else {
          out->push_back(static_cast<char>(c));
        }
    }
  }
  out->push_back('"');
}

void AppendMember(std::string* out, bool* first, const char* name) {
  if (!*first)
    out->push_back(',');
  *first = false;
  AppendString(out, name);
  out->push_back(':');
}

void AppendStringMember(std::string* out, bool* first, const char* name,
                        const std::string& value) {
  AppendMember(out, first, name);
  AppendString(out, value);
}

void AppendB64Member(std::string* out, bool* first, const char* name,
                     const std::vector<uint8_t>& bytes) {
  AppendStringMember(out, first, name, Base64UrlEncode(bytes));
}

void AppendStrings(std::string* out, const std::vector<std::string>& list) {
  out->push_back('[');
  for (size_t i = 0; i < list.size(); ++i) {
    if (i)
      out->push_back(',');
    AppendString(out, list[i]);
  }
  out->push_back(']');
}

// A finite double as JSON: the shortest of 15, 16 and 17 significant digits
// that reads back as the same value, with the C locale's decimal point
// whatever the process's locale (a GTK process calls setlocale()).
// std::to_chars would do it, but for doubles it needs macOS 13.3, past the
// webview backend's deployment target.
std::string NumberText(double d) {
  std::string text;
  for (int precision : {15, 16, 17}) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.precision(precision);
    os << d;
    text = os.str();
    std::istringstream is(text);
    is.imbue(std::locale::classic());
    double back = 0;
    if ((is >> back) && back == d)
      break;
  }
  return text;
}

// A parsed value written back (numbers locale-independent).
void AppendValue(std::string* out, const JsonValue& v) {
  switch (v.type) {
    case JsonValue::Type::kNull:
      out->append("null");
      return;
    case JsonValue::Type::kBool:
      out->append(v.boolean ? "true" : "false");
      return;
    case JsonValue::Type::kNumber: {
      if (v.is_integer) {
        out->append(std::to_string(v.integer));
        return;
      }
      if (!std::isfinite(v.number)) {
        out->append("null");
        return;
      }
      out->append(NumberText(v.number));
      return;
    }
    case JsonValue::Type::kString:
      AppendString(out, v.string);
      return;
    case JsonValue::Type::kArray:
      out->push_back('[');
      for (size_t i = 0; i < v.array.size(); ++i) {
        if (i)
          out->push_back(',');
        AppendValue(out, v.array[i]);
      }
      out->push_back(']');
      return;
    case JsonValue::Type::kObject: {
      out->push_back('{');
      bool first = true;
      for (const auto& [k, m] : v.object) {
        AppendMember(out, &first, k.c_str());
        AppendValue(out, m);
      }
      out->push_back('}');
      return;
    }
  }
}

std::string ValueText(const JsonValue& v) {
  std::string out;
  AppendValue(&out, v);
  return out;
}

const JsonValue* Find(const JsonValue& object, const char* name) {
  if (object.type != JsonValue::Type::kObject)
    return nullptr;
  for (const auto& [k, v] : object.object) {
    if (k == name)
      return v.type == JsonValue::Type::kNull ? nullptr : &v;
  }
  return nullptr;
}

std::string StringOf(const JsonValue& object, const char* name) {
  const JsonValue* v = Find(object, name);
  return v && v->type == JsonValue::Type::kString ? v->string : std::string();
}

// A base64url member: absent is fine (false, `present` false), present must
// decode.
bool BytesOf(const JsonValue& object, const char* name,
             std::vector<uint8_t>* out, bool* present) {
  out->clear();
  const JsonValue* v = Find(object, name);
  *present = v != nullptr;
  if (!v)
    return true;
  return v->type == JsonValue::Type::kString && Base64UrlDecode(v->string, out);
}

bool Parse(const std::string& text, JsonValue* root) {
  std::string error;
  return JsonReader(text).ParseDocument(root, &error) &&
         root->type == JsonValue::Type::kObject;
}

constexpr size_t kMaxBlob = 65536;
constexpr size_t kMaxExtensionResults = 16384;
constexpr const char* kKnownTransports[] = {"usb",      "nfc",    "ble",
                                            "internal", "hybrid", "smart-card"};

void AppendDescriptors(std::string* out,
                       const std::vector<PasskeyCredentialDescriptor>& list) {
  out->push_back('[');
  for (size_t i = 0; i < list.size(); ++i) {
    if (i)
      out->push_back(',');
    out->append("{\"type\":\"public-key\",\"id\":");
    AppendString(out, Base64UrlEncode(list[i].id));
    if (!list[i].transports.empty()) {
      out->append(",\"transports\":");
      AppendStrings(out, list[i].transports);
    }
    out->push_back('}');
  }
  out->push_back(']');
}

void AppendEventHead(std::string* out, uint64_t id, const char* kind,
                     const WebAuthnProviderContext& ctx) {
  bool first = true;
  out->push_back('{');
  AppendMember(out, &first, "id");
  out->append(std::to_string(id));
  AppendStringMember(out, &first, "kind", kind);
  AppendStringMember(out, &first, "origin", ctx.origin);
  AppendStringMember(out, &first, "topOrigin", ctx.top_origin);
  AppendMember(out, &first, "sameOriginWithAncestors");
  out->append(ctx.top_origin == ctx.origin ? "true" : "false");
  AppendStringMember(out, &first, "rpId", ctx.rp_id);
  std::vector<uint8_t> cd(ctx.client_data_json.begin(),
                          ctx.client_data_json.end());
  AppendB64Member(out, &first, "clientDataJSON", cd);
  std::string hash = Sha256Digest(ctx.client_data_json);
  AppendB64Member(out, &first, "clientDataHash",
                  std::vector<uint8_t>(hash.begin(), hash.end()));
  AppendStringMember(out, &first, "mediation",
                     ctx.mediation.empty() ? "optional" : ctx.mediation);
  AppendMember(out, &first, "timeout");
  out->append(std::to_string(ctx.timeout_ms));
  AppendMember(out, &first, "windowId");
  out->append(std::to_string(ctx.window_id));
  AppendMember(out, &first, "webviewId");
  out->append(std::to_string(ctx.webview_id));
}

// Options members both kinds may carry as the page gave them.
void AppendPassThrough(std::string* out, const WebAuthnProviderContext& ctx) {
  if (!ctx.extensions_json.empty()) {
    out->append(",\"extensions\":");
    out->append(ctx.extensions_json);
  }
  if (!ctx.hints_json.empty()) {
    out->append(",\"hints\":");
    out->append(ctx.hints_json);
  }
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
    case WebAuthnDomError::kConstraint:
      return "ConstraintError";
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

namespace laufey_common {

bool ParseWebAuthnPageRequest(const std::string& message,
                              WebAuthnPageRequest* out, std::string* why) {
  *out = WebAuthnPageRequest();
  auto fail = [why](const char* reason) {
    if (why)
      *why = reason;
    return false;
  };
  if (message.size() > kWebAuthnMaxPageMessageBytes)
    return fail("the request is too large");
  JsonValue root;
  if (!Parse(message, &root))
    return fail("the request is not a JSON object");
  out->op = StringOf(root, "op");
  if (out->op != "create" && out->op != "get" && out->op != "cancel" &&
      out->op != "capabilities") {
    return fail("unknown request");
  }
  const JsonValue* id = Find(root, "id");
  if (!id || id->type != JsonValue::Type::kNumber || !id->is_integer ||
      id->integer < 0 || id->integer > (int64_t{1} << 53)) {
    return fail("the request has no id");
  }
  out->id = static_cast<uint64_t>(id->integer);
  out->origin = StringOf(root, "origin");
  if (out->op == "cancel" || out->op == "capabilities")
    return true;
  out->mediation = StringOf(root, "mediation");
  if (!out->mediation.empty() && out->mediation != "optional" &&
      out->mediation != "conditional" && out->mediation != "required" &&
      out->mediation != "silent") {
    out->mediation.clear();  // an unknown value: WebAuthn ignores it
  }
  const JsonValue* pk = Find(root, "publicKey");
  if (!pk || pk->type != JsonValue::Type::kObject)
    return fail("the request has no publicKey options");
  out->public_key_json = ValueText(*pk);
  if (const JsonValue* ext = Find(*pk, "extensions")) {
    if (ext->type != JsonValue::Type::kObject)
      return fail("extensions must be an object");
    out->extensions_json = ValueText(*ext);
  }
  if (const JsonValue* hints = Find(*pk, "hints")) {
    if (hints->type != JsonValue::Type::kArray)
      return fail("hints must be an array");
    JsonValue strings;
    strings.type = JsonValue::Type::kArray;
    for (const JsonValue& h : hints->array) {
      if (h.type == JsonValue::Type::kString)
        strings.array.push_back(h);
    }
    out->hints_json = ValueText(strings);
  }
  return true;
}

std::string WebAuthnPageErrorJson(WebAuthnDomError error,
                                  const std::string& message) {
  if (error == WebAuthnDomError::kNone)
    error = WebAuthnDomError::kNotAllowed;
  std::string out = "{";
  bool first = true;
  AppendMember(&out, &first, "ok");
  out.append("false");
  AppendStringMember(&out, &first, "name", WebAuthnDomErrorName(error));
  AppendStringMember(&out, &first, "message", message);
  out.push_back('}');
  return out;
}

std::string WebAuthnPageResponseFromEnvelope(const std::string& envelope) {
  JsonValue root;
  if (!Parse(envelope, &root))
    return WebAuthnPageErrorJson(WebAuthnDomError::kNotAllowed,
                                 "the request failed");
  const JsonValue* ok = Find(root, "ok");
  if (ok && ok->type == JsonValue::Type::kBool && ok->boolean &&
      Find(root, "credential")) {
    return envelope;
  }
  const JsonValue* error = Find(root, "error");
  std::string code, message, name;
  if (error) {
    code = StringOf(*error, "code");
    message = StringOf(*error, "message");
    name = StringOf(*error, "domException");
  }
  return WebAuthnPageErrorJson(
      WebAuthnDomErrorForEnvelope(code, name),
      message.empty() ? "the request failed" : message);
}

bool ValidateWebAuthnCredential(bool create, const std::string& rp_id,
                                WebAuthnCredentialParts* p, std::string* why) {
  auto fail = [why](const char* reason) {
    if (why)
      *why = reason;
    return false;
  };
  if (p->raw_id.empty() || p->raw_id.size() > kPasskeyMaxCredentialIdBytes)
    return fail("the credential id is missing or too long");
  if (p->authenticator_data.size() < 37 ||
      p->authenticator_data.size() > kMaxBlob) {
    return fail("the authenticator data is missing or malformed");
  }
  std::string hash = Sha256Digest(rp_id);
  if (hash.size() != 32 ||
      std::string(p->authenticator_data.begin(),
                  p->authenticator_data.begin() + 32) != hash) {
    return fail("the authenticator data is for another RP ID");
  }
  uint8_t flags = p->authenticator_data[32];
  if (!(flags & 0x01))
    return fail("the authenticator data has no user presence");
  if (create) {
    if (!(flags & 0x40))
      return fail("the authenticator data has no attested credential");
    if (p->attestation_object.empty() ||
        p->attestation_object.size() > kMaxBlob) {
      return fail("the attestation object is missing or too large");
    }
    if (!p->has_public_key_algorithm)
      return fail("the public key algorithm is missing");
    if (p->public_key.size() > kMaxBlob)
      return fail("the public key is too large");
  } else {
    if (p->signature.empty() || p->signature.size() > kMaxBlob)
      return fail("the signature is missing or too large");
    if (p->user_handle.size() > kPasskeyMaxUserIdBytes)
      return fail("the user handle is too long");
  }
  if (!p->attachment.empty() && p->attachment != "platform" &&
      p->attachment != "cross-platform") {
    return fail("the attachment is not platform or cross-platform");
  }
  std::vector<std::string> known;
  for (const std::string& t : p->transports) {
    for (const char* k : kKnownTransports) {
      if (t == k) {
        known.push_back(t);
        break;
      }
    }
  }
  p->transports = std::move(known);
  if (p->extension_results_json.empty())
    p->extension_results_json = "{}";
  if (p->extension_results_json.size() > kMaxExtensionResults)
    return fail("the extension results are too large");
  return true;
}

std::string WebAuthnCredentialEnvelope(bool create,
                                       const WebAuthnCredentialParts& p,
                                       const std::string& client_data_json) {
  std::string out = "{\"ok\":true,\"credential\":{";
  bool first = true;
  std::string id = Base64UrlEncode(p.raw_id);
  AppendStringMember(&out, &first, "id", id);
  AppendStringMember(&out, &first, "rawId", id);
  AppendStringMember(&out, &first, "type", "public-key");
  if (!p.attachment.empty())
    AppendStringMember(&out, &first, "authenticatorAttachment", p.attachment);
  AppendMember(&out, &first, "response");
  out.push_back('{');
  bool r = true;
  AppendB64Member(
      &out, &r, "clientDataJSON",
      std::vector<uint8_t>(client_data_json.begin(), client_data_json.end()));
  AppendB64Member(&out, &r, "authenticatorData", p.authenticator_data);
  if (create) {
    AppendB64Member(&out, &r, "attestationObject", p.attestation_object);
    if (!p.public_key.empty())
      AppendB64Member(&out, &r, "publicKey", p.public_key);
    AppendMember(&out, &r, "publicKeyAlgorithm");
    out.append(std::to_string(p.public_key_algorithm));
    AppendMember(&out, &r, "transports");
    AppendStrings(&out, p.transports);
  } else {
    AppendB64Member(&out, &r, "signature", p.signature);
    if (!p.user_handle.empty())
      AppendB64Member(&out, &r, "userHandle", p.user_handle);
  }
  out.push_back('}');
  AppendMember(&out, &first, "clientExtensionResults");
  out.append(p.extension_results_json.empty() ? "{}"
                                              : p.extension_results_json);
  out.append("}}");
  return out;
}

bool WebAuthnCredentialPartsFromLibrary(bool create, const std::string& doc,
                                        WebAuthnCredentialParts* p,
                                        std::string* client_data_b64url,
                                        std::string* why) {
  *p = WebAuthnCredentialParts();
  JsonValue root;
  if (!Parse(doc, &root)) {
    if (why)
      *why = "the security key library answered nonsense";
    return false;
  }
  bool present = false;
  bool ok =
      BytesOf(root, "credentialId", &p->raw_id, &present) &&
      BytesOf(root, "authenticatorData", &p->authenticator_data, &present);
  if (create) {
    ok = ok &&
         BytesOf(root, "attestationObject", &p->attestation_object, &present) &&
         BytesOf(root, "publicKey", &p->public_key, &present);
    const JsonValue* alg = Find(root, "publicKeyAlgorithm");
    if (alg && alg->type == JsonValue::Type::kNumber && alg->is_integer) {
      p->has_public_key_algorithm = true;
      p->public_key_algorithm = alg->integer;
    }
    if (const JsonValue* t = Find(root, "transports")) {
      if (t->type == JsonValue::Type::kArray) {
        for (const JsonValue& v : t->array) {
          if (v.type == JsonValue::Type::kString)
            p->transports.push_back(v.string);
        }
      }
    }
    if (p->transports.empty())
      p->transports.push_back("usb");
  } else {
    ok = ok && BytesOf(root, "signature", &p->signature, &present) &&
         BytesOf(root, "userHandle", &p->user_handle, &present);
  }
  if (const JsonValue* ext = Find(root, "clientExtensionResults")) {
    if (ext->type == JsonValue::Type::kObject)
      p->extension_results_json = ValueText(*ext);
  }
  p->attachment = StringOf(root, "attachment");
  if (p->attachment.empty())
    p->attachment = "cross-platform";
  if (client_data_b64url)
    *client_data_b64url = StringOf(root, "clientDataJSON");
  if (!ok && why)
    *why = "the security key's answer is malformed";
  return ok;
}

std::string WebAuthnProviderCreateEvent(uint64_t id,
                                        const WebAuthnProviderContext& ctx,
                                        const PasskeyCreationOptions& o) {
  std::string out;
  AppendEventHead(&out, id, "create", ctx);
  out.append(",\"options\":{\"rp\":{");
  bool first = true;
  AppendStringMember(&out, &first, "id", o.rp_id);
  AppendStringMember(&out, &first, "name", o.rp_name);
  out.append("},\"user\":{");
  first = true;
  AppendB64Member(&out, &first, "id", o.user_id);
  AppendStringMember(&out, &first, "name", o.user_name);
  AppendStringMember(&out, &first, "displayName", o.user_display_name);
  out.append("},\"challenge\":");
  AppendString(&out, o.challenge_b64url);
  out.append(",\"pubKeyCredParams\":[");
  std::vector<int32_t> algorithms = o.algorithms;
  if (algorithms.empty())
    algorithms = {-7, -257};  // WebAuthn's defaults
  for (size_t i = 0; i < algorithms.size(); ++i) {
    if (i)
      out.push_back(',');
    out.append("{\"type\":\"public-key\",\"alg\":" +
               std::to_string(algorithms[i]) + "}");
  }
  out.append("],\"timeout\":" + std::to_string(ctx.timeout_ms));
  out.append(",\"excludeCredentials\":");
  AppendDescriptors(&out, o.exclude_credentials);
  out.append(",\"authenticatorSelection\":{");
  first = true;
  if (!o.authenticator_attachment.empty()) {
    AppendStringMember(&out, &first, "authenticatorAttachment",
                       o.authenticator_attachment);
  }
  std::string resident =
      o.resident_key.empty() ? "discouraged" : o.resident_key;
  AppendStringMember(&out, &first, "residentKey", resident);
  AppendMember(&out, &first, "requireResidentKey");
  out.append(resident == "required" ? "true" : "false");
  AppendStringMember(
      &out, &first, "userVerification",
      o.user_verification.empty() ? "preferred" : o.user_verification);
  out.append("},\"attestation\":");
  AppendString(&out, o.attestation.empty() ? "none" : o.attestation);
  AppendPassThrough(&out, ctx);
  out.append("}}");
  return out;
}

std::string WebAuthnProviderGetEvent(uint64_t id,
                                     const WebAuthnProviderContext& ctx,
                                     const PasskeyRequestOptions& o) {
  std::string out;
  AppendEventHead(&out, id, "get", ctx);
  out.append(",\"options\":{\"challenge\":");
  AppendString(&out, o.challenge_b64url);
  out.append(",\"timeout\":" + std::to_string(ctx.timeout_ms));
  out.append(",\"rpId\":");
  AppendString(&out, o.rp_id);
  out.append(",\"allowCredentials\":");
  AppendDescriptors(&out, o.allow_credentials);
  out.append(",\"userVerification\":");
  AppendString(&out,
               o.user_verification.empty() ? "preferred" : o.user_verification);
  AppendPassThrough(&out, ctx);
  out.append("}}");
  return out;
}

WebAuthnProviderAnswer ParseWebAuthnProviderAnswer(
    bool create, const std::string& text, const std::string& rp_id,
    const std::string& client_data_json) {
  WebAuthnProviderAnswer a;
  auto refuse = [&a](const std::string& why) {
    a.kind = WebAuthnProviderAnswer::Kind::kError;
    a.error = WebAuthnDomError::kNotAllowed;
    a.message = "the WebAuthn provider's answer was refused: " + why;
    return a;
  };
  JsonValue root;
  if (!Parse(text, &root))
    return refuse("not a JSON object");
  std::string type = StringOf(root, "type");
  if (type == "fallthrough") {
    a.kind = WebAuthnProviderAnswer::Kind::kFallthrough;
    return a;
  }
  if (type == "error") {
    a.kind = WebAuthnProviderAnswer::Kind::kError;
    std::string name = StringOf(root, "name");
    a.error = WebAuthnDomError::kNotAllowed;
    for (WebAuthnDomError e :
         {WebAuthnDomError::kNotAllowed, WebAuthnDomError::kInvalidState,
          WebAuthnDomError::kNotSupported, WebAuthnDomError::kSecurity,
          WebAuthnDomError::kAbort, WebAuthnDomError::kConstraint}) {
      if (name == WebAuthnDomErrorName(e))
        a.error = e;
    }
    a.message = StringOf(root, "message");
    if (a.message.size() > 512)
      a.message.resize(512);
    if (a.message.empty())
      a.message = "the request was refused";
    return a;
  }
  if (type != "credential")
    return refuse("unknown type");
  const JsonValue* cred = Find(root, "credential");
  if (!cred || cred->type != JsonValue::Type::kObject)
    return refuse("no credential");
  const JsonValue* response = Find(*cred, "response");
  if (!response || response->type != JsonValue::Type::kObject)
    return refuse("no response");
  std::string t = StringOf(*cred, "type");
  if (Find(*cred, "type") && t != "public-key")
    return refuse("not a public-key credential");
  WebAuthnCredentialParts p;
  bool present = false;
  if (!BytesOf(*cred, "rawId", &p.raw_id, &present) || !present)
    return refuse("rawId");
  if (Find(*cred, "id") && StringOf(*cred, "id") != Base64UrlEncode(p.raw_id))
    return refuse("id is not rawId");
  std::vector<uint8_t> their_client_data;
  if (!BytesOf(*response, "clientDataJSON", &their_client_data, &present))
    return refuse("clientDataJSON");
  if (present && std::string(their_client_data.begin(),
                             their_client_data.end()) != client_data_json) {
    return refuse("clientDataJSON is not the one the request carried");
  }
  if (!BytesOf(*response, "authenticatorData", &p.authenticator_data,
               &present)) {
    return refuse("authenticatorData");
  }
  if (create) {
    if (!BytesOf(*response, "attestationObject", &p.attestation_object,
                 &present) ||
        !BytesOf(*response, "publicKey", &p.public_key, &present)) {
      return refuse("attestationObject / publicKey");
    }
    const JsonValue* alg = Find(*response, "publicKeyAlgorithm");
    if (alg && alg->type == JsonValue::Type::kNumber && alg->is_integer &&
        alg->integer >= INT32_MIN && alg->integer <= INT32_MAX) {
      p.has_public_key_algorithm = true;
      p.public_key_algorithm = alg->integer;
    }
    if (const JsonValue* tr = Find(*response, "transports")) {
      if (tr->type != JsonValue::Type::kArray)
        return refuse("transports");
      for (const JsonValue& v : tr->array) {
        if (v.type == JsonValue::Type::kString)
          p.transports.push_back(v.string);
      }
    }
  } else {
    if (!BytesOf(*response, "signature", &p.signature, &present) ||
        !BytesOf(*response, "userHandle", &p.user_handle, &present)) {
      return refuse("signature / userHandle");
    }
  }
  p.attachment = StringOf(*cred, "authenticatorAttachment");
  if (const JsonValue* ext = Find(*cred, "clientExtensionResults")) {
    if (ext->type != JsonValue::Type::kObject)
      return refuse("clientExtensionResults");
    p.extension_results_json = ValueText(*ext);
  }
  std::string why;
  if (!ValidateWebAuthnCredential(create, rp_id, &p, &why))
    return refuse(why);
  a.kind = WebAuthnProviderAnswer::Kind::kCredential;
  a.envelope = WebAuthnCredentialEnvelope(create, p, client_data_json);
  return a;
}

// --- An OS authenticator's answer
// ---------------------------------------------

namespace {

// A definite-length CBOR reader over a byte range (RFC 8949), just enough
// for attestation objects and COSE keys.
class CborReader {
 public:
  CborReader(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}

  // The next item's major type and argument; false at the end or on an
  // indefinite length or a reserved additional-information value.
  bool Head(int* major, uint64_t* arg) {
    if (p_ >= end_)
      return false;
    uint8_t ib = *p_++;
    *major = ib >> 5;
    uint8_t ai = ib & 0x1f;
    if (ai < 24) {
      *arg = ai;
      return true;
    }
    size_t n = ai == 24 ? 1 : ai == 25 ? 2 : ai == 26 ? 4 : ai == 27 ? 8 : 0;
    if (n == 0 || static_cast<size_t>(end_ - p_) < n)
      return false;
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i)
      v = (v << 8) | *p_++;
    *arg = v;
    return true;
  }

  // The bytes of a byte / text string whose head was just read.
  bool Bytes(uint64_t len, const uint8_t** out) {
    if (len > static_cast<uint64_t>(end_ - p_))
      return false;
    *out = p_;
    p_ += len;
    return true;
  }

  // Skips one whole item.
  bool Skip(int depth) {
    if (depth > 16)
      return false;
    int major = 0;
    uint64_t arg = 0;
    if (!Head(&major, &arg))
      return false;
    const uint8_t* ignored = nullptr;
    switch (major) {
      case 0:
      case 1:
      case 7:  // simple values and floats: the argument was all of it
        return true;
      case 2:
      case 3:
        return Bytes(arg, &ignored);
      case 4:
        for (uint64_t i = 0; i < arg; ++i) {
          if (!Skip(depth + 1))
            return false;
        }
        return true;
      case 5:
        for (uint64_t i = 0; i < arg; ++i) {
          if (!Skip(depth + 1) || !Skip(depth + 1))
            return false;
        }
        return true;
      case 6:
        return Skip(depth + 1);
    }
    return false;
  }

  size_t remaining() const {
    return static_cast<size_t>(end_ - p_);
  }

 private:
  const uint8_t* p_;
  const uint8_t* end_;
};

constexpr size_t kMaxClientDataBytes = 4096;

}  // namespace

bool WebAuthnAuthDataFromAttestationObject(
    const std::vector<uint8_t>& attestation_object,
    std::vector<uint8_t>* auth_data) {
  auth_data->clear();
  CborReader r(attestation_object.data(), attestation_object.size());
  int major = 0;
  uint64_t pairs = 0;
  if (!r.Head(&major, &pairs) || major != 5)
    return false;
  bool found = false;
  for (uint64_t i = 0; i < pairs; ++i) {
    uint64_t len = 0;
    const uint8_t* key = nullptr;
    if (!r.Head(&major, &len) || major != 3 || !r.Bytes(len, &key))
      return false;
    if (std::string(reinterpret_cast<const char*>(key), len) == "authData") {
      const uint8_t* value = nullptr;
      if (found || !r.Head(&major, &len) || major != 2 || !r.Bytes(len, &value))
        return false;
      auth_data->assign(value, value + len);
      found = true;
    } else if (!r.Skip(0)) {
      return false;
    }
  }
  if (!found || r.remaining() != 0) {
    auth_data->clear();
    return false;
  }
  return true;
}

bool WebAuthnAttestedCredential(const std::vector<uint8_t>& auth_data,
                                std::vector<uint8_t>* credential_id,
                                int64_t* algorithm) {
  credential_id->clear();
  // rpIdHash (32), flags (1), signCount (4), aaguid (16), length (2).
  if (auth_data.size() < 55 || !(auth_data[32] & 0x40))
    return false;
  size_t len = (static_cast<size_t>(auth_data[53]) << 8) | auth_data[54];
  if (len == 0 || len > kPasskeyMaxCredentialIdBytes ||
      auth_data.size() < 55 + len) {
    return false;
  }
  CborReader r(auth_data.data() + 55 + len, auth_data.size() - 55 - len);
  int major = 0;
  uint64_t pairs = 0;
  if (!r.Head(&major, &pairs) || major != 5)
    return false;
  bool found = false;
  for (uint64_t i = 0; i < pairs; ++i) {
    uint64_t label = 0;
    if (!r.Head(&major, &label))
      return false;
    if (major == 0 && label == 3) {
      uint64_t value = 0;
      if (found || !r.Head(&major, &value) || (major != 0 && major != 1) ||
          value > static_cast<uint64_t>(INT32_MAX)) {
        return false;
      }
      *algorithm = major == 0 ? static_cast<int64_t>(value)
                              : -1 - static_cast<int64_t>(value);
      found = true;
    } else if (major == 2 || major == 3) {
      const uint8_t* ignored = nullptr;
      if (!r.Bytes(label, &ignored) || !r.Skip(0))
        return false;
    } else if (major > 1 || !r.Skip(0)) {
      return false;
    }
  }
  if (!found)
    return false;
  credential_id->assign(auth_data.begin() + 55, auth_data.begin() + 55 + len);
  return true;
}

bool WebAuthnClientDataMatches(const std::string& theirs,
                               const std::string& ours) {
  if (theirs == ours)
    return true;
  if (theirs.size() > kMaxClientDataBytes)
    return false;
  JsonValue mine, other;
  if (!Parse(ours, &mine) || !Parse(theirs, &other))
    return false;
  bool type = false, challenge = false, origin = false, cross = false;
  for (const auto& [name, value] : other.object) {
    bool* seen = nullptr;
    if (name == "type" || name == "challenge" || name == "origin") {
      seen = name == "type"        ? &type
             : name == "challenge" ? &challenge
                                   : &origin;
      if (value.type != JsonValue::Type::kString ||
          value.string != StringOf(mine, name.c_str())) {
        return false;
      }
    } else if (name == "crossOrigin") {
      seen = &cross;
      if (value.type != JsonValue::Type::kBool || value.boolean)
        return false;
    } else {
      return false;  // topOrigin, or anything we didn't ask for
    }
    if (*seen)
      return false;  // a member twice: readers disagree on which counts
    *seen = true;
  }
  return type && challenge && origin;
}

std::string WebAuthnPageResponseFromOsEnvelope(
    bool create, const std::string& envelope, const std::string& rp_id,
    const std::string& client_data_json, bool os_serializes_client_data) {
  auto refuse = [](const std::string& why) {
    return WebAuthnPageErrorJson(
        WebAuthnDomError::kNotAllowed,
        "the authenticator's answer was refused: " + why);
  };
  JsonValue root;
  if (!Parse(envelope, &root))
    return WebAuthnPageResponseFromEnvelope(envelope);
  const JsonValue* ok = Find(root, "ok");
  const JsonValue* cred = Find(root, "credential");
  if (!ok || ok->type != JsonValue::Type::kBool || !ok->boolean || !cred)
    return WebAuthnPageResponseFromEnvelope(envelope);
  if (cred->type != JsonValue::Type::kObject)
    return refuse("no credential");
  const JsonValue* response = Find(*cred, "response");
  if (!response || response->type != JsonValue::Type::kObject)
    return refuse("no response");
  WebAuthnCredentialParts p;
  bool present = false;
  if (!BytesOf(*cred, "rawId", &p.raw_id, &present) || !present)
    return refuse("rawId");
  std::vector<uint8_t> cd;
  if (!BytesOf(*response, "clientDataJSON", &cd, &present) || !present)
    return refuse("clientDataJSON");
  std::string theirs(cd.begin(), cd.end());
  if (theirs != client_data_json &&
      !(os_serializes_client_data &&
        WebAuthnClientDataMatches(theirs, client_data_json))) {
    return refuse("clientDataJSON is not the one the request carried");
  }
  if (create) {
    if (!BytesOf(*response, "attestationObject", &p.attestation_object,
                 &present) ||
        !present) {
      return refuse("attestationObject");
    }
    std::vector<uint8_t> attested_id;
    if (!WebAuthnAuthDataFromAttestationObject(p.attestation_object,
                                               &p.authenticator_data) ||
        !WebAuthnAttestedCredential(p.authenticator_data, &attested_id,
                                    &p.public_key_algorithm)) {
      return refuse("the attestation object is malformed");
    }
    if (attested_id != p.raw_id)
      return refuse("the attested credential is not rawId");
    p.has_public_key_algorithm = true;
    if (const JsonValue* tr = Find(*response, "transports")) {
      if (tr->type == JsonValue::Type::kArray) {
        for (const JsonValue& v : tr->array) {
          if (v.type == JsonValue::Type::kString)
            p.transports.push_back(v.string);
        }
      }
    }
  } else {
    if (!BytesOf(*response, "authenticatorData", &p.authenticator_data,
                 &present) ||
        !BytesOf(*response, "signature", &p.signature, &present) ||
        !BytesOf(*response, "userHandle", &p.user_handle, &present)) {
      return refuse("authenticatorData / signature / userHandle");
    }
  }
  p.attachment = StringOf(*cred, "authenticatorAttachment");
  std::string why;
  if (!ValidateWebAuthnCredential(create, rp_id, &p, &why))
    return refuse(why);
  return WebAuthnCredentialEnvelope(create, p, theirs);
}

}  // namespace laufey_common
