// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// FedCM's browser role, engine-independent. See laufey_fedcm.h.
//
// The pipeline follows the FedCM spec (https://w3c-fedid.github.io/FedCM/):
// the well-known file (skipped for a same-site RP), the config, the accounts,
// the client metadata, the host's chooser, the ID assertion. Everything that
// fails before the chooser is the same NetworkError after a random delay.

#include "laufey_fedcm.h"

#include <algorithm>
#include <set>
#include <utility>

#include "json_reader.h"
#include "laufey_single_instance.h"  // SanitizeUtf8

namespace laufey_common {

namespace {

using json::JsonReader;
using json::JsonValue;

// --- Small helpers -----------------------------------------------------------

char LowerChar(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string Lower(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s)
    out.push_back(LowerChar(c));
  return out;
}

bool IsDigitChar(char c) {
  return c >= '0' && c <= '9';
}

std::string Trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t'))
    ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t'))
    --e;
  return s.substr(b, e - b);
}

// `s` as a JSON string literal; invalid UTF-8 replaced first.
void AppendJsonString(std::string* out, const std::string& raw) {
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
      case '\n':
        out->append("\\n");
        break;
      case '\r':
        out->append("\\r");
        break;
      case '\t':
        out->append("\\t");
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

void AppendMember(std::string* out, const char* key, const std::string& v) {
  out->push_back(',');
  AppendJsonString(out, key);
  out->push_back(':');
  AppendJsonString(out, v);
}

void AppendStringArray(std::string* out, const char* key,
                       const std::vector<std::string>& values) {
  out->push_back(',');
  AppendJsonString(out, key);
  out->append(":[");
  for (size_t i = 0; i < values.size(); ++i) {
    if (i)
      out->push_back(',');
    AppendJsonString(out, values[i]);
  }
  out->push_back(']');
}

// The member `key` of object `obj` (the last one, as JSON.parse keeps), or
// null.
const JsonValue* Member(const JsonValue& obj, const char* key) {
  if (obj.type != JsonValue::Type::kObject)
    return nullptr;
  const JsonValue* found = nullptr;
  for (const auto& [k, v] : obj.object) {
    if (k == key)
      found = &v;
  }
  return found;
}

// A string member: true with `out` set when present as a string of at most
// `max` bytes; false when absent. `bad` set when present but not such a
// string.
bool StringMember(const JsonValue& obj, const char* key, size_t max,
                  std::string* out, bool* bad) {
  const JsonValue* v = Member(obj, key);
  if (!v)
    return false;
  if (v->type != JsonValue::Type::kString || v->string.size() > max) {
    *bad = true;
    return false;
  }
  *out = v->string;
  return true;
}

bool ParseJson(const std::string& text, JsonValue* out) {
  std::string error;
  return JsonReader(text).ParseDocument(out, &error);
}

// --- URLs --------------------------------------------------------------------

bool IsUrlChar(char c) {
  unsigned char u = static_cast<unsigned char>(c);
  if (u <= 0x20 || u >= 0x7f)
    return false;
  return c != '\\' && c != '"' && c != '<' && c != '>' && c != '`' &&
         c != '{' && c != '}' && c != '|' && c != '^';
}

bool IsLoopbackHost(const std::string& host) {
  if (host == "localhost" || host == "[::1]")
    return true;
  const std::string suffix = ".localhost";
  if (host.size() > suffix.size() &&
      host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0)
    return true;
  return host.compare(0, 4, "127.") == 0 && IsFedcmIpHost(host);
}

bool IsIpv4(const std::string& host) {
  int parts = 0;
  size_t i = 0;
  while (i <= host.size()) {
    size_t j = host.find('.', i);
    if (j == std::string::npos)
      j = host.size();
    size_t len = j - i;
    if (len == 0 || len > 3)
      return false;
    int v = 0;
    for (size_t k = i; k < j; ++k) {
      if (!IsDigitChar(host[k]))
        return false;
      v = v * 10 + (host[k] - '0');
    }
    if (v > 255)
      return false;
    ++parts;
    i = j + 1;
    if (j == host.size())
      break;
  }
  return parts == 4;
}

// A lowercase domain of LDH labels (no empty label, no leading / trailing
// hyphen), or an IP literal.
bool IsValidHost(const std::string& host) {
  if (host.empty() || host.size() > 253)
    return false;
  if (host[0] == '[') {
    if (host.size() < 4 || host.back() != ']')
      return false;
    for (size_t i = 1; i + 1 < host.size(); ++i) {
      char c = host[i];
      bool ok = IsDigitChar(c) || (c >= 'a' && c <= 'f') || c == ':' ||
                c == '.';
      if (!ok)
        return false;
    }
    return host.find(':') != std::string::npos;
  }
  size_t start = 0;
  for (size_t i = 0; i <= host.size(); ++i) {
    if (i == host.size() || host[i] == '.') {
      size_t len = i - start;
      if (len == 0 || len > 63)
        return false;
      if (host[start] == '-' || host[i - 1] == '-')
        return false;
      start = i + 1;
      continue;
    }
    char c = host[i];
    if (!((c >= 'a' && c <= 'z') || IsDigitChar(c) || c == '-'))
      return false;
  }
  return true;
}

int DefaultPortFor(const std::string& scheme) {
  return scheme == "https" ? 443 : scheme == "http" ? 80 : -1;
}

// RFC 3986 5.2.4.
std::string RemoveDotSegments(const std::string& path) {
  std::vector<std::string> out;
  size_t i = 1;  // path starts with '/'
  bool trailing_slash = false;
  while (i <= path.size()) {
    size_t j = path.find('/', i);
    if (j == std::string::npos)
      j = path.size();
    std::string seg = path.substr(i, j - i);
    std::string lseg = Lower(seg);
    bool last = j == path.size();
    if (seg == "." || lseg == "%2e") {
      trailing_slash = last;
    } else if (seg == ".." || lseg == ".%2e" || lseg == "%2e." ||
               lseg == "%2e%2e") {
      if (!out.empty())
        out.pop_back();
      trailing_slash = last;
    } else {
      out.push_back(seg);
      trailing_slash = false;
    }
    if (last)
      break;
    i = j + 1;
  }
  std::string result;
  for (const auto& seg : out)
    result += "/" + seg;
  if (result.empty() || trailing_slash)
    result += "/";
  return result;
}

// Splits "authority" (between "//" and the path) into host and port.
bool ParseAuthority(const std::string& authority, std::string* host,
                    int* port) {
  if (authority.empty() || authority.find('@') != std::string::npos)
    return false;
  std::string h, p;
  if (authority[0] == '[') {
    size_t close = authority.find(']');
    if (close == std::string::npos)
      return false;
    h = authority.substr(0, close + 1);
    std::string rest = authority.substr(close + 1);
    if (!rest.empty()) {
      if (rest[0] != ':')
        return false;
      p = rest.substr(1);
    }
  } else {
    size_t colon = authority.find(':');
    h = authority.substr(0, colon);
    if (colon != std::string::npos)
      p = authority.substr(colon + 1);
  }
  h = Lower(h);
  // A trailing dot names the same host; drop it so comparisons hold.
  if (!h.empty() && h.back() == '.' && h[0] != '[')
    h.pop_back();
  if (!IsValidHost(h))
    return false;
  *port = -1;
  if (!p.empty()) {
    if (p.size() > 5)
      return false;
    int v = 0;
    for (char c : p) {
      if (!IsDigitChar(c))
        return false;
      v = v * 10 + (c - '0');
    }
    if (v > 65535)
      return false;
    *port = v;
  }
  *host = h;
  return true;
}

}  // namespace

const char* FedcmErrorName(FedcmError error) {
  switch (error) {
    case FedcmError::kNone:
      return "";
    case FedcmError::kNetwork:
      return "NetworkError";
    case FedcmError::kNotAllowed:
      return "NotAllowedError";
    case FedcmError::kNotSupported:
      return "NotSupportedError";
    case FedcmError::kAbort:
      return "AbortError";
    case FedcmError::kIdentityCredential:
      return "IdentityCredentialError";
    case FedcmError::kType:
      return "TypeError";
  }
  return "NotAllowedError";
}

std::string FedcmUrl::Origin() const {
  std::string o = scheme + "://" + host;
  if (port >= 0 && port != DefaultPortFor(scheme))
    o += ":" + std::to_string(port);
  return o;
}

std::string FedcmUrl::Spec() const {
  return Origin() + path + query;
}

bool IsFedcmIpHost(const std::string& host) {
  return (!host.empty() && host[0] == '[') || IsIpv4(host);
}

bool ParseFedcmUrl(const std::string& text, const FedcmUrl* base,
                   bool allow_insecure_loopback, FedcmUrl* out) {
  if (text.empty() || text.size() > kFedcmMaxUrlBytes)
    return false;
  for (char c : text) {
    if (!IsUrlChar(c) && c != '#')
      return false;
  }
  std::string rest = text.substr(0, text.find('#'));
  FedcmUrl url;

  // Absolute: a scheme before any '/', '?'.
  size_t colon = rest.find(':');
  size_t first_delim = rest.find_first_of("/?");
  bool absolute = colon != std::string::npos && colon > 0 &&
                  (first_delim == std::string::npos || colon < first_delim);
  std::string path_and_query;
  if (rest.empty()) {
    // "#fragment" alone: the base itself.
    if (!base)
      return false;
    url = *base;
    path_and_query = base->path + base->query;
  } else if (absolute) {
    url.scheme = Lower(rest.substr(0, colon));
    if (rest.compare(colon + 1, 2, "//") != 0)
      return false;
    size_t start = colon + 3;
    size_t end = rest.find_first_of("/?", start);
    std::string authority = rest.substr(
        start, end == std::string::npos ? std::string::npos : end - start);
    if (!ParseAuthority(authority, &url.host, &url.port))
      return false;
    path_and_query = end == std::string::npos ? "/" : rest.substr(end);
  } else {
    if (!base)
      return false;
    url.scheme = base->scheme;
    if (rest.compare(0, 2, "//") == 0) {
      size_t end = rest.find_first_of("/?", 2);
      std::string authority = rest.substr(
          2, end == std::string::npos ? std::string::npos : end - 2);
      if (!ParseAuthority(authority, &url.host, &url.port))
        return false;
      path_and_query = end == std::string::npos ? "/" : rest.substr(end);
    } else {
      url.host = base->host;
      url.port = base->port;
      if (rest[0] == '/') {
        path_and_query = rest;
      } else if (rest[0] == '?') {
        path_and_query = base->path + rest;
      } else {
        std::string dir = base->path.substr(0, base->path.rfind('/') + 1);
        path_and_query = dir + rest;
      }
    }
  }
  if (path_and_query.empty() || path_and_query[0] == '?')
    path_and_query = "/" + path_and_query;
  size_t q = path_and_query.find('?');
  url.path = RemoveDotSegments(path_and_query.substr(0, q));
  url.query = q == std::string::npos ? "" : path_and_query.substr(q);

  if (url.scheme == "https") {
    // ok
  } else if (url.scheme == "http" && allow_insecure_loopback &&
             IsLoopbackHost(url.host)) {
    // tests only
  } else {
    return false;
  }
  if (url.port == DefaultPortFor(url.scheme))
    url.port = -1;
  *out = url;
  return true;
}

std::string FedcmRegistrableDomain(const std::string& host,
                                   const WebAuthnPublicSuffixFn& is_public) {
  if (!is_public || host.empty() || IsFedcmIpHost(host))
    return "";
  // Longest suffix first: the first public one is the public suffix; the
  // registrable domain is it plus the label before.
  size_t prev = std::string::npos;  // start of the previous (longer) suffix
  size_t start = 0;
  for (;;) {
    std::string suffix = host.substr(start);
    if (is_public(suffix))
      return prev == std::string::npos ? "" : host.substr(prev);
    size_t dot = host.find('.', start);
    if (dot == std::string::npos)
      return "";  // the list's "*" rule makes this unreachable
    prev = start;
    start = dot + 1;
  }
}

bool FedcmSameSite(const std::string& origin_a, const std::string& origin_b,
                   const WebAuthnPublicSuffixFn& is_public) {
  FedcmUrl a, b;
  // Origins of secure contexts (https, http on loopback).
  if (!ParseFedcmUrl(origin_a, nullptr, true, &a) ||
      !ParseFedcmUrl(origin_b, nullptr, true, &b))
    return false;
  if (a.scheme != b.scheme)
    return false;
  std::string ra = FedcmRegistrableDomain(a.host, is_public);
  std::string rb = FedcmRegistrableDomain(b.host, is_public);
  if (ra.empty() || rb.empty())
    return ra.empty() && rb.empty() && a.host == b.host;
  return ra == rb;
}

bool IsFedcmJsonMimeType(const std::string& content_type) {
  std::string essence = Lower(Trim(content_type.substr(
      0, content_type.find(';'))));
  if (essence == "application/json" || essence == "text/json")
    return true;
  size_t slash = essence.find('/');
  if (slash == std::string::npos || slash == 0)
    return false;
  const std::string suffix = "+json";
  return essence.size() > slash + 1 + suffix.size() &&
         essence.compare(essence.size() - suffix.size(), suffix.size(),
                         suffix) == 0;
}

std::string FedcmFormEncode(const std::string& value) {
  static const char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : value) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '*' || c == '-' || c == '.' ||
        c == '_') {
      out.push_back(static_cast<char>(c));
    } else if (c == ' ') {
      out.push_back('+');
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0xF]);
    }
  }
  return out;
}

// --- The page's request ------------------------------------------------------

FedcmError ParseFedcmRequest(const std::string& json,
                             bool allow_insecure_loopback, FedcmRequest* out,
                             std::string* why) {
  auto type_error = [why](const std::string& what) {
    *why = what;
    return FedcmError::kType;
  };
  if (json.size() > kFedcmMaxRequestBytes)
    return type_error("the request is too large");
  JsonValue root;
  if (!ParseJson(json, &root) || root.type != JsonValue::Type::kObject)
    return type_error("the request is not a JSON object");
  FedcmRequest r;
  bool bad = false;

  const JsonValue* providers = Member(root, "providers");
  if (!providers || providers->type != JsonValue::Type::kArray ||
      providers->array.empty())
    return type_error("identity.providers must be a non-empty array");
  if (providers->array.size() > 1) {
    *why = "only one identity provider per request is supported";
    return FedcmError::kNotSupported;
  }
  const JsonValue& p = providers->array[0];
  if (p.type != JsonValue::Type::kObject)
    return type_error("a provider must be an object");

  std::string config;
  if (!StringMember(p, "configURL", kFedcmMaxUrlBytes, &config, &bad) ||
      !ParseFedcmUrl(config, nullptr, allow_insecure_loopback, &r.config_url))
    return type_error("configURL must be an https URL");
  if (!StringMember(p, "clientId", kFedcmMaxStringBytes, &r.client_id, &bad) ||
      r.client_id.empty())
    return type_error("clientId must be a non-empty string");
  r.has_nonce = StringMember(p, "nonce", kFedcmMaxStringBytes, &r.nonce, &bad);
  StringMember(p, "loginHint", kFedcmMaxStringBytes, &r.login_hint, &bad);
  StringMember(p, "domainHint", kFedcmMaxStringBytes, &r.domain_hint, &bad);
  if (bad)
    return type_error("nonce, loginHint and domainHint must be short strings");
  r.has_params =
      StringMember(p, "params", kFedcmMaxParamsBytes, &r.params_json, &bad);
  if (bad)
    return type_error("params must serialize to at most 4 KiB of JSON");
  if (r.has_params) {
    JsonValue params;
    if (!ParseJson(r.params_json, &params))
      return type_error("params must be JSON");
  }

  std::string mode;
  if (StringMember(root, "mode", 16, &mode, &bad)) {
    if (mode == "passive" || mode == "widget")
      r.mode = "passive";
    else if (mode == "active" || mode == "button")
      r.mode = "active";
    else
      return type_error("unknown mode");
  }
  std::string context;
  if (StringMember(root, "context", 16, &context, &bad)) {
    if (context != "signin" && context != "signup" && context != "use" &&
        context != "continue")
      return type_error("unknown context");
    r.context = context;
  }
  std::string mediation;
  if (StringMember(root, "mediation", 16, &mediation, &bad)) {
    if (mediation == "conditional") {
      *why = "conditional mediation is not supported for identity";
      return FedcmError::kNotSupported;
    }
    if (mediation != "optional" && mediation != "required" &&
        mediation != "silent")
      return type_error("unknown mediation");
    r.mediation = mediation;
  }
  if (bad)
    return type_error("mode, context and mediation must be strings");
  *out = r;
  return FedcmError::kNone;
}

FedcmError CheckFedcmCaller(const FedcmCaller& caller,
                            const FedcmRequest& request, std::string* why) {
  // https, or http on a loopback host (a secure context too), serialized
  // exactly as an origin.
  FedcmUrl origin;
  bool secure = ParseFedcmUrl(caller.origin, nullptr, true, &origin) &&
                IsWebAuthnSecureOrigin(origin.scheme, origin.host);
  if (!secure || origin.Origin() != caller.origin) {
    *why = "FedCM needs a secure, non-opaque origin";
    return FedcmError::kNotAllowed;
  }
  if (!caller.top_frame && caller.top_origin != caller.origin) {
    *why = "FedCM is not available in cross-origin frames";
    return FedcmError::kNotAllowed;
  }
  if (request.mode == "active" && !caller.user_activation) {
    *why = "mode \"active\" needs transient user activation";
    return FedcmError::kNotAllowed;
  }
  return FedcmError::kNone;
}

// --- Page answers ------------------------------------------------------------

std::string FedcmPageErrorJson(FedcmError error, const std::string& message) {
  std::string out = "{\"ok\":false";
  AppendMember(&out, "name", FedcmErrorName(error));
  AppendMember(&out, "message", message);
  out.push_back('}');
  return out;
}

std::string FedcmIdentityCredentialErrorJson(const std::string& code,
                                             const std::string& url) {
  std::string out = "{\"ok\":false";
  AppendMember(&out, "name", "IdentityCredentialError");
  AppendMember(&out, "message", "the identity provider returned an error");
  AppendMember(&out, "code", code);
  AppendMember(&out, "url", url);
  out.push_back('}');
  return out;
}

std::string FedcmPageCredentialJson(const std::string& token,
                                    const std::string& config_url) {
  std::string out = "{\"ok\":true,\"credential\":{\"token\":";
  AppendJsonString(&out, token);
  out.append(",\"isAutoSelected\":false");
  AppendMember(&out, "configURL", config_url);
  out.append("}}");
  return out;
}

// --- Answers -----------------------------------------------------------------

const char kFedcmWithdrawnAnswer[] = "{\"withdrawn\":true}";

FedcmAnswer ParseFedcmAnswer(const std::string& json, bool signin_needed,
                             const std::vector<std::string>& account_ids) {
  FedcmAnswer answer;
  JsonValue root;
  if (!ParseJson(json, &root) || root.type != JsonValue::Type::kObject)
    return answer;
  auto is_true = [&](const char* key) {
    const JsonValue* v = Member(root, key);
    return v && v->type == JsonValue::Type::kBool && v->boolean;
  };
  const JsonValue* account = Member(root, "accountId");
  int kinds = (account ? 1 : 0) + (is_true("cancel") ? 1 : 0) +
              (is_true("retry") ? 1 : 0) + (is_true("withdrawn") ? 1 : 0);
  if (kinds != 1)
    return answer;
  if (is_true("withdrawn")) {
    answer.kind = FedcmAnswer::Kind::kWithdrawn;
  } else if (is_true("cancel")) {
    answer.kind = FedcmAnswer::Kind::kCancel;
  } else if (is_true("retry")) {
    if (signin_needed)
      answer.kind = FedcmAnswer::Kind::kRetry;
  } else if (!signin_needed && account->type == JsonValue::Type::kString) {
    for (const auto& id : account_ids) {
      if (id == account->string) {
        answer.kind = FedcmAnswer::Kind::kAccount;
        answer.account_id = id;
        break;
      }
    }
    const JsonValue* shown = Member(root, "disclosureTextShown");
    if (shown) {
      if (shown->type != JsonValue::Type::kBool)
        return FedcmAnswer();
      answer.disclosure_text_shown = shown->boolean;
    }
  }
  return answer;
}

// --- The session -------------------------------------------------------------

namespace {

struct FedcmAccount {
  std::string id, name, email, tel, username, given_name, picture_url;
  bool returning = false;
  std::vector<std::string> login_hints, domain_hints;
};

struct FedcmConfig {
  FedcmUrl accounts, id_assertion, login;
  bool has_client_metadata = false;
  FedcmUrl client_metadata;
  std::string name, icon_url, brand_color, account_label;
};

}  // namespace

class FedcmSession : public std::enable_shared_from_this<FedcmSession> {
 public:
  FedcmSession(FedcmEnv env, FedcmCaller caller, FedcmRequest request,
               FedcmDone done)
      : env_(std::move(env)),
        caller_(std::move(caller)),
        request_(std::move(request)),
        done_(std::move(done)) {}

  void Start() {
    if (request_.mediation == "silent") {
      // Phase 1 never re-authenticates without the user, so a silent request
      // can't succeed: the same failure as any other before the chooser.
      FailBeforeChooser();
      return;
    }
    std::string config_origin = request_.config_url.Origin();
    if (FedcmSameSite(caller_.origin, config_origin, env_.is_public)) {
      // FedCM: the well-known check gives no privacy for a same-site IdP.
      FetchConfig();
      return;
    }
    FetchWellKnown();
  }

  void Abort(FedcmError error, const std::string& message) {
    Finish(FedcmPageErrorJson(error, message));
  }

  bool finished() const { return finished_; }

 private:
  // --- Fetching -------------------------------------------------------------

  using Next = std::function<void(const FedcmHttpResponse&)>;

  // Every IdP request goes out here: the fixed headers first.
  void Fetch(const std::string& method, const FedcmUrl& url, bool credentialed,
             bool with_origin, const std::string& body, const char* mode,
             Next next) {
    FedcmHttpRequest req;
    req.method = method;
    req.url = url.Spec();
    req.credentialed = credentialed;
    req.follow_redirects = false;
    req.timeout_ms = kFedcmFetchTimeoutMs;
    req.max_body_bytes = kFedcmMaxResponseBytes;
    req.headers.emplace_back("Accept", "application/json");
    req.headers.emplace_back("Sec-Fetch-Dest", "webidentity");
    req.headers.emplace_back("Sec-Fetch-Mode", mode);
    if (with_origin)
      req.headers.emplace_back("Origin", caller_.origin);
    if (method == "POST") {
      req.headers.emplace_back("Content-Type",
                               "application/x-www-form-urlencoded");
      req.body = body;
    }
    uint64_t seq = ++fetch_seq_;
    pending_next_ = std::move(next);
    std::weak_ptr<FedcmSession> weak = shared_from_this();
    env_.post_delayed(req.timeout_ms, [weak, seq] {
      if (auto self = weak.lock()) {
        FedcmHttpResponse timeout;
        timeout.result = FedcmHttpResponse::Result::kTimeout;
        self->CompleteFetch(seq, std::move(timeout));
      }
    });
    env_.http->Fetch(req, [weak, seq](FedcmHttpResponse response) {
      if (auto self = weak.lock())
        self->CompleteFetch(seq, std::move(response));
    });
  }

  void CompleteFetch(uint64_t seq, FedcmHttpResponse response) {
    if (finished_ || failing_ || seq != fetch_seq_ || !pending_next_)
      return;
    Next next = std::move(pending_next_);
    pending_next_ = nullptr;
    next(response);
  }

  // The response's header `name`, repeated ones joined with ", " (as Fetch
  // combines them).
  static std::string Header(const FedcmHttpResponse& r, const char* name,
                            bool* present) {
    std::string lname = Lower(name), value;
    *present = false;
    for (const auto& [k, v] : r.headers) {
      if (Lower(k) != lname)
        continue;
      if (*present)
        value += ", ";
      value += Trim(v);
      *present = true;
    }
    return value;
  }

  // A response the pipeline can read: no transport failure, no redirect, a
  // 2xx status, at most 1 MiB, a JSON MIME type, a JSON document.
  static bool JsonBody(const FedcmHttpResponse& r, JsonValue* out) {
    if (r.result != FedcmHttpResponse::Result::kOk)
      return false;
    if (r.status < 200 || r.status > 299)
      return false;
    if (r.body.size() > kFedcmMaxResponseBytes)
      return false;
    bool present = false;
    std::string type = Header(r, "Content-Type", &present);
    if (!present || !IsFedcmJsonMimeType(type))
      return false;
    return ParseJson(r.body, out);
  }

  // --- Steps -----------------------------------------------------------------

  void FetchWellKnown() {
    std::string site =
        FedcmRegistrableDomain(request_.config_url.host, env_.is_public);
    FedcmUrl root;
    root.scheme = request_.config_url.scheme;
    if (site.empty()) {
      // An IP address, or a host that is a public suffix itself: its own
      // root (and port, for the loopback fixture).
      root.host = request_.config_url.host;
      root.port = request_.config_url.port;
    } else {
      root.host = site;
    }
    root.path = "/.well-known/web-identity";
    Fetch("GET", root, false, false, "", "no-cors",
          [this](const FedcmHttpResponse& r) { OnWellKnown(r); });
  }

  void OnWellKnown(const FedcmHttpResponse& r) {
    JsonValue doc;
    if (!JsonBody(r, &doc) || doc.type != JsonValue::Type::kObject)
      return FailBeforeChooser();
    bool bad = false;
    std::string accounts, login;
    bool has_accounts =
        StringMember(doc, "accounts_endpoint", kFedcmMaxUrlBytes, &accounts,
                     &bad);
    bool has_login =
        StringMember(doc, "login_url", kFedcmMaxUrlBytes, &login, &bad);
    if (has_accounts && has_login && !bad) {
      // The current spec: a well-known file naming both endpoints allows any
      // config that uses exactly them.
      FedcmUrl a, l;
      if (!ResolveEndpoint(accounts, &a) || !ResolveEndpoint(login, &l))
        return FailBeforeChooser();
      well_known_accounts_ = a.Spec();
      well_known_login_ = l.Spec();
      well_known_by_endpoints_ = true;
      FetchConfig();
      return;
    }
    const JsonValue* urls = Member(doc, "provider_urls");
    if (!urls || urls->type != JsonValue::Type::kArray ||
        urls->array.size() != 1 ||
        urls->array[0].type != JsonValue::Type::kString)
      return FailBeforeChooser();
    FedcmUrl listed;
    if (!ParseFedcmUrl(urls->array[0].string, &request_.config_url,
                       env_.allow_insecure_loopback, &listed) ||
        listed.Spec() != request_.config_url.Spec())
      return FailBeforeChooser();
    FetchConfig();
  }

  // An endpoint named by the config (or the well-known file): relative to the
  // configURL and same-origin with it (FedCM's "compute the manifest URL").
  bool ResolveEndpoint(const std::string& text, FedcmUrl* out) {
    FedcmUrl url;
    if (!ParseFedcmUrl(text, &request_.config_url,
                       env_.allow_insecure_loopback, &url))
      return false;
    if (url.Origin() != request_.config_url.Origin())
      return false;
    *out = url;
    return true;
  }

  void FetchConfig() {
    Fetch("GET", request_.config_url, false, false, "", "no-cors",
          [this](const FedcmHttpResponse& r) { OnConfig(r); });
  }

  void OnConfig(const FedcmHttpResponse& r) {
    JsonValue doc;
    if (!JsonBody(r, &doc) || doc.type != JsonValue::Type::kObject)
      return FailBeforeChooser();
    bool bad = false;
    std::string accounts, assertion, login;
    if (!StringMember(doc, "accounts_endpoint", kFedcmMaxUrlBytes, &accounts,
                      &bad) ||
        !StringMember(doc, "id_assertion_endpoint", kFedcmMaxUrlBytes,
                      &assertion, &bad) ||
        !StringMember(doc, "login_url", kFedcmMaxUrlBytes, &login, &bad) ||
        !ResolveEndpoint(accounts, &config_.accounts) ||
        !ResolveEndpoint(assertion, &config_.id_assertion) ||
        !ResolveEndpoint(login, &config_.login))
      return FailBeforeChooser();
    if (well_known_by_endpoints_ &&
        (config_.accounts.Spec() != well_known_accounts_ ||
         config_.login.Spec() != well_known_login_))
      return FailBeforeChooser();
    // Optional: an unusable one is left out.
    std::string metadata;
    bool metadata_bad = false;
    if (StringMember(doc, "client_metadata_endpoint", kFedcmMaxUrlBytes,
                     &metadata, &metadata_bad) &&
        ResolveEndpoint(metadata, &config_.client_metadata))
      config_.has_client_metadata = true;
    bool label_bad = false;
    StringMember(doc, "account_label", kFedcmMaxFieldBytes,
                 &config_.account_label, &label_bad);
    const JsonValue* branding = Member(doc, "branding");
    if (branding && branding->type == JsonValue::Type::kObject) {
      bool ignored = false;
      StringMember(*branding, "name", kFedcmMaxFieldBytes, &config_.name,
                   &ignored);
      StringMember(*branding, "background_color", 64, &config_.brand_color,
                   &ignored);
      const JsonValue* icons = Member(*branding, "icons");
      if (icons && icons->type == JsonValue::Type::kArray) {
        for (const auto& icon : icons->array) {
          std::string url;
          FedcmUrl parsed;
          if (StringMember(icon, "url", kFedcmMaxUrlBytes, &url, &ignored) &&
              ParseFedcmUrl(url, &request_.config_url,
                            env_.allow_insecure_loopback, &parsed)) {
            config_.icon_url = parsed.Spec();
            break;
          }
        }
      }
    }
    FetchAccounts();
  }

  void FetchAccounts() {
    // Credentialed (the IdP's cookies), without an Origin or the client id:
    // the IdP must not learn the RP before the user consents.
    Fetch("GET", config_.accounts, true, false, "", "no-cors",
          [this](const FedcmHttpResponse& r) { OnAccounts(r); });
  }

  static bool StringList(const JsonValue& obj, const char* key,
                         std::vector<std::string>* out) {
    const JsonValue* v = Member(obj, key);
    if (!v)
      return true;
    if (v->type != JsonValue::Type::kArray || v->array.size() > 64)
      return false;
    for (const auto& item : v->array) {
      if (item.type != JsonValue::Type::kString ||
          item.string.size() > kFedcmMaxFieldBytes)
        return false;
      out->push_back(item.string);
    }
    return true;
  }

  static bool Contains(const std::vector<std::string>& v,
                       const std::string& s) {
    for (const auto& item : v) {
      if (item == s)
        return true;
    }
    return false;
  }

  void OnAccounts(const FedcmHttpResponse& r) {
    JsonValue doc;
    if (!JsonBody(r, &doc) || doc.type != JsonValue::Type::kObject)
      return FailBeforeChooser();
    const JsonValue* list = Member(doc, "accounts");
    if (!list || list->type != JsonValue::Type::kArray ||
        list->array.size() > kFedcmMaxAccounts)
      return FailBeforeChooser();
    std::vector<FedcmAccount> accounts;
    std::set<std::string> ids;
    for (const auto& item : list->array) {
      if (item.type != JsonValue::Type::kObject)
        return FailBeforeChooser();
      FedcmAccount a;
      bool bad = false;
      if (!StringMember(item, "id", kFedcmMaxFieldBytes, &a.id, &bad) ||
          a.id.empty() || !ids.insert(a.id).second)
        return FailBeforeChooser();
      StringMember(item, "name", kFedcmMaxFieldBytes, &a.name, &bad);
      StringMember(item, "email", kFedcmMaxFieldBytes, &a.email, &bad);
      StringMember(item, "tel", kFedcmMaxFieldBytes, &a.tel, &bad);
      StringMember(item, "username", kFedcmMaxFieldBytes, &a.username, &bad);
      StringMember(item, "given_name", kFedcmMaxFieldBytes, &a.given_name,
                   &bad);
      std::string picture;
      if (StringMember(item, "picture", kFedcmMaxUrlBytes, &picture, &bad)) {
        FedcmUrl url;
        // Shown by the host only; an unusable one is left out.
        if (ParseFedcmUrl(picture, &config_.accounts,
                          env_.allow_insecure_loopback, &url))
          a.picture_url = url.Spec();
      }
      std::vector<std::string> approved, labels;
      if (bad || !StringList(item, "approved_clients", &approved) ||
          !StringList(item, "login_hints", &a.login_hints) ||
          !StringList(item, "domain_hints", &a.domain_hints) ||
          !StringList(item, "label_hints", &labels))
        return FailBeforeChooser();
      // Displayable: something to show (FedCM: any of these).
      if (a.name.empty() && a.email.empty() && a.tel.empty() &&
          a.username.empty())
        return FailBeforeChooser();
      a.returning = Contains(approved, request_.client_id);
      // The page's and the config's filters.
      if (!request_.login_hint.empty() &&
          !Contains(a.login_hints, request_.login_hint))
        continue;
      if (!request_.domain_hint.empty()) {
        if (request_.domain_hint == "any") {
          if (a.domain_hints.empty())
            continue;
        } else if (!Contains(a.domain_hints, request_.domain_hint)) {
          continue;
        }
      }
      if (!config_.account_label.empty() &&
          !Contains(labels, config_.account_label))
        continue;
      accounts.push_back(std::move(a));
    }
    accounts_ = std::move(accounts);
    if (accounts_.empty()) {
      AskHost(true);
      return;
    }
    if (config_.has_client_metadata && !metadata_fetched_) {
      FetchClientMetadata();
      return;
    }
    AskHost(false);
  }

  void FetchClientMetadata() {
    metadata_fetched_ = true;
    FedcmUrl url = config_.client_metadata;
    std::string q = "client_id=" + FedcmFormEncode(request_.client_id);
    if (!caller_.top_origin.empty() &&
        !FedcmSameSite(caller_.origin, caller_.top_origin, env_.is_public))
      q += "&top_level_origin=" + FedcmFormEncode(caller_.top_origin);
    url.query = url.query.empty() ? "?" + q : url.query + "&" + q;
    Fetch("GET", url, false, true, "", "no-cors",
          [this](const FedcmHttpResponse& r) { OnClientMetadata(r); });
  }

  void OnClientMetadata(const FedcmHttpResponse& r) {
    // Not needed to sign in: a failure leaves the links out.
    JsonValue doc;
    if (JsonBody(r, &doc) && doc.type == JsonValue::Type::kObject) {
      bool ignored = false;
      std::string privacy, terms;
      FedcmUrl url;
      if (StringMember(doc, "privacy_policy_url", kFedcmMaxUrlBytes, &privacy,
                       &ignored) &&
          ParseFedcmUrl(privacy, nullptr, false, &url))
        privacy_url_ = url.Spec();
      if (StringMember(doc, "terms_of_service_url", kFedcmMaxUrlBytes, &terms,
                       &ignored) &&
          ParseFedcmUrl(terms, nullptr, false, &url))
        terms_url_ = url.Spec();
    }
    AskHost(false);
  }

  // --- The host --------------------------------------------------------------

  std::string LoginUrlForHost() const {
    FedcmUrl url = config_.login;
    std::string q;
    if (!request_.login_hint.empty())
      q += "login_hint=" + FedcmFormEncode(request_.login_hint);
    if (!request_.domain_hint.empty())
      q += (q.empty() ? "" : "&") + std::string("domain_hint=") +
           FedcmFormEncode(request_.domain_hint);
    if (!q.empty())
      url.query = url.query.empty() ? "?" + q : url.query + "&" + q;
    return url.Spec();
  }

  std::string BuildEvent(uint64_t id, bool signin_needed) const {
    std::string out = "{\"id\":" + std::to_string(id);
    AppendMember(&out, "kind", signin_needed ? "signin-needed" : "choose");
    out += ",\"webviewId\":" + std::to_string(caller_.webview_id);
    out += ",\"windowId\":" + std::to_string(caller_.window_id);
    AppendMember(&out, "partition", caller_.partition);
    out += ",\"rp\":{\"origin\":";
    AppendJsonString(&out, caller_.origin);
    AppendMember(&out, "topOrigin",
                 caller_.top_origin.empty() ? caller_.origin
                                            : caller_.top_origin);
    out += "},\"idp\":{\"configURL\":";
    AppendJsonString(&out, request_.config_url.Spec());
    AppendMember(&out, "origin", request_.config_url.Origin());
    if (!config_.name.empty())
      AppendMember(&out, "name", config_.name);
    if (!config_.icon_url.empty())
      AppendMember(&out, "iconUrl", config_.icon_url);
    if (!config_.brand_color.empty())
      AppendMember(&out, "brandColor", config_.brand_color);
    if (!terms_url_.empty())
      AppendMember(&out, "termsUrl", terms_url_);
    if (!privacy_url_.empty())
      AppendMember(&out, "privacyUrl", privacy_url_);
    out.push_back('}');
    AppendMember(&out, "mode", request_.mode);
    AppendMember(&out, "context", request_.context);
    if (signin_needed) {
      AppendMember(&out, "loginUrl", LoginUrlForHost());
      out += retried_ ? ",\"canRetry\":false" : ",\"canRetry\":true";
    } else {
      out += ",\"accounts\":[";
      for (size_t i = 0; i < accounts_.size(); ++i) {
        const FedcmAccount& a = accounts_[i];
        if (i)
          out.push_back(',');
        out += "{\"id\":";
        AppendJsonString(&out, a.id);
        if (!a.name.empty())
          AppendMember(&out, "name", a.name);
        if (!a.email.empty())
          AppendMember(&out, "email", a.email);
        if (!a.tel.empty())
          AppendMember(&out, "tel", a.tel);
        if (!a.username.empty())
          AppendMember(&out, "username", a.username);
        if (!a.given_name.empty())
          AppendMember(&out, "givenName", a.given_name);
        if (!a.picture_url.empty())
          AppendMember(&out, "pictureUrl", a.picture_url);
        out += a.returning ? ",\"returning\":true" : ",\"returning\":false";
        if (!a.login_hints.empty())
          AppendStringArray(&out, "loginHints", a.login_hints);
        if (!a.domain_hints.empty())
          AppendStringArray(&out, "domainHints", a.domain_hints);
        out.push_back('}');
      }
      out.push_back(']');
    }
    out.push_back('}');
    return out;
  }

  void AskHost(bool signin_needed) {
    // One retry: the second signin-needed takes only a cancel.
    bool can_retry = signin_needed && !retried_;
    std::vector<std::string> ids;
    for (const auto& a : accounts_)
      ids.push_back(a.id);
    std::weak_ptr<FedcmSession> weak = shared_from_this();
    FedcmEnv env = env_;
    host_id_ = StartFedcmHostRequest(
        [this, signin_needed](uint64_t id) {
          return BuildEvent(id, signin_needed);
        },
        [signin_needed, can_retry, ids](const std::string& answer) {
          FedcmAnswer::Kind kind =
              ParseFedcmAnswer(answer, signin_needed, ids).kind;
          return kind != FedcmAnswer::Kind::kInvalid &&
                 kind != FedcmAnswer::Kind::kWithdrawn &&
                 (kind != FedcmAnswer::Kind::kRetry || can_retry);
        },
        [weak, env, signin_needed, ids](const std::string& answer) {
          // Any thread: back to the session's.
          FedcmAnswer parsed = ParseFedcmAnswer(answer, signin_needed, ids);
          env.post_delayed(0, [weak, parsed] {
            if (auto self = weak.lock())
              self->OnHostAnswer(parsed);
          });
        });
    if (host_id_ == 0) {
      Finish(FedcmPageErrorJson(FedcmError::kNotAllowed,
                                "no FedCM handler is registered"));
    }
  }

  void OnHostAnswer(const FedcmAnswer& answer) {
    if (finished_)
      return;
    host_id_ = 0;
    switch (answer.kind) {
      case FedcmAnswer::Kind::kAccount:
        FetchAssertion(answer);
        return;
      case FedcmAnswer::Kind::kRetry:
        if (!retried_) {
          retried_ = true;
          FetchAccounts();
          return;
        }
        break;
      case FedcmAnswer::Kind::kWithdrawn:
        Finish(FedcmPageErrorJson(FedcmError::kNotAllowed,
                                  "the FedCM handler was removed"));
        return;
      case FedcmAnswer::Kind::kCancel:
      case FedcmAnswer::Kind::kInvalid:
        break;
    }
    if (answer.kind == FedcmAnswer::Kind::kRetry) {
      // A second signin-needed after the one retry.
      Finish(FedcmPageErrorJson(FedcmError::kNetwork,
                                "Error retrieving a token."));
      return;
    }
    Finish(FedcmPageErrorJson(FedcmError::kNotAllowed,
                              "the user cancelled the request"));
  }

  // --- The ID assertion ------------------------------------------------------

  void FetchAssertion(const FedcmAnswer& answer) {
    std::string body = "client_id=" + FedcmFormEncode(request_.client_id);
    if (request_.has_nonce)
      body += "&nonce=" + FedcmFormEncode(request_.nonce);
    body += "&account_id=" + FedcmFormEncode(answer.account_id);
    body += std::string("&disclosure_text_shown=") +
            (answer.disclosure_text_shown ? "true" : "false");
    body += "&is_auto_selected=false";
    if (request_.has_params)
      body += "&params=" + FedcmFormEncode(request_.params_json);
    Fetch("POST", config_.id_assertion, true, true, body, "cors",
          [this](const FedcmHttpResponse& r) { OnAssertion(r); });
  }

  void OnAssertion(const FedcmHttpResponse& r) {
    const std::string kFailed = "Error retrieving a token.";
    if (r.result != FedcmHttpResponse::Result::kOk ||
        (r.status >= 300 && r.status <= 399) ||
        r.body.size() > kFedcmMaxResponseBytes)
      return Finish(FedcmPageErrorJson(FedcmError::kNetwork, kFailed));
    // CORS (credentialed): the exact origin, never "*", and credentials.
    bool has_acao = false, has_acac = false;
    std::string acao = Header(r, "Access-Control-Allow-Origin", &has_acao);
    std::string acac =
        Header(r, "Access-Control-Allow-Credentials", &has_acac);
    if (!has_acao || acao != caller_.origin || !has_acac || acac != "true")
      return Finish(FedcmPageErrorJson(FedcmError::kNetwork, kFailed));

    JsonValue doc;
    bool parsed = false;
    {
      bool present = false;
      std::string type = Header(r, "Content-Type", &present);
      parsed = present && IsFedcmJsonMimeType(type) &&
               ParseJson(r.body, &doc) &&
               doc.type == JsonValue::Type::kObject;
    }
    const JsonValue* error = parsed ? Member(doc, "error") : nullptr;
    if (error) {
      std::string code, url_text, url;
      bool ignored = false;
      if (error->type == JsonValue::Type::kObject) {
        StringMember(*error, "code", kFedcmMaxFieldBytes, &code, &ignored);
        FedcmUrl u;
        // Kept only when same-site with the endpoint and trustworthy.
        if (StringMember(*error, "url", kFedcmMaxUrlBytes, &url_text,
                         &ignored) &&
            ParseFedcmUrl(url_text, &config_.id_assertion,
                          env_.allow_insecure_loopback, &u) &&
            FedcmSameSite(u.Origin(), config_.id_assertion.Origin(),
                          env_.is_public))
          url = u.Spec();
      }
      return Finish(FedcmIdentityCredentialErrorJson(code, url));
    }
    if (r.status < 200 || r.status > 299) {
      return Finish(FedcmIdentityCredentialErrorJson(
          r.status >= 500 ? "server_error" : "", ""));
    }
    if (!parsed)
      return Finish(FedcmPageErrorJson(FedcmError::kNetwork, kFailed));
    const JsonValue* token = Member(doc, "token");
    if (token && token->type == JsonValue::Type::kString &&
        !token->string.empty())
      return Finish(
          FedcmPageCredentialJson(token->string, request_.config_url.Spec()));
    // continue_on (the button flow's popup) is phase 2.
    return Finish(FedcmPageErrorJson(FedcmError::kNetwork, kFailed));
  }

  // --- Ending ----------------------------------------------------------------

  // Any failure before the chooser: the same NetworkError, after a random
  // delay, so the page can't tell which step failed or how fast.
  void FailBeforeChooser() {
    if (finished_ || failing_)
      return;
    failing_ = true;
    pending_next_ = nullptr;
    uint32_t span = kFedcmMaxRejectionDelayMs - kFedcmMinRejectionDelayMs;
    uint32_t delay = kFedcmMinRejectionDelayMs + env_.random() % (span + 1);
    std::weak_ptr<FedcmSession> weak = shared_from_this();
    env_.post_delayed(delay, [weak] {
      if (auto self = weak.lock())
        self->Finish(FedcmPageErrorJson(FedcmError::kNetwork,
                                        "Error retrieving a token."));
    });
  }

  void Finish(const std::string& page_response) {
    if (finished_)
      return;
    finished_ = true;
    pending_next_ = nullptr;
    if (host_id_) {
      uint64_t id = host_id_;
      host_id_ = 0;
      CancelFedcmHostRequest(id);
    }
    FedcmDone done = std::move(done_);
    done_ = nullptr;
    if (done)
      done(page_response);
  }

  FedcmEnv env_;
  FedcmCaller caller_;
  FedcmRequest request_;
  FedcmDone done_;
  FedcmConfig config_;
  std::vector<FedcmAccount> accounts_;
  std::string well_known_accounts_, well_known_login_;
  bool well_known_by_endpoints_ = false;
  std::string terms_url_, privacy_url_;
  uint64_t fetch_seq_ = 0;
  Next pending_next_;
  uint64_t host_id_ = 0;
  bool retried_ = false;
  bool metadata_fetched_ = false;
  bool failing_ = false;
  bool finished_ = false;
};

// --- Cookies and page messages -----------------------------------------------

std::string FedcmCookieHeader(const std::vector<FedcmCookie>& cookies,
                              const FedcmUrl& url, int64_t now_ms) {
  bool secure_ok = url.scheme == "https" || IsLoopbackHost(url.host);
  std::vector<const FedcmCookie*> sent;
  for (const auto& c : cookies) {
    if (c.name.empty() && c.value.empty())
      continue;
    if (!c.cross_site)
      continue;
    if (c.expires_ms != 0 && c.expires_ms <= now_ms)
      continue;
    if (c.secure && !secure_ok)
      continue;
    // Domain (RFC 6265 5.1.3): host-only exactly; else the domain or a
    // subdomain of it, never on an IP address.
    std::string domain = Lower(c.domain);
    if (!domain.empty() && domain[0] == '.')
      domain.erase(0, 1);
    if (domain.empty())
      continue;
    if (c.host_only || IsFedcmIpHost(url.host)) {
      if (url.host != domain)
        continue;
    } else if (url.host != domain &&
               !(url.host.size() > domain.size() &&
                 url.host.compare(url.host.size() - domain.size(),
                                  domain.size(), domain) == 0 &&
                 url.host[url.host.size() - domain.size() - 1] == '.')) {
      continue;
    }
    // Path (5.1.4).
    const std::string p = c.path.empty() ? std::string("/") : c.path;
    if (url.path != p &&
        !(url.path.compare(0, p.size(), p) == 0 &&
          (p.back() == '/' || url.path[p.size()] == '/')))
      continue;
    // Never anything that would split the header.
    bool clean = true;
    for (char ch : c.name + c.value) {
      if (ch == ';' || ch == '\r' || ch == '\n' || ch == '\0')
        clean = false;
    }
    if (clean)
      sent.push_back(&c);
  }
  std::stable_sort(sent.begin(), sent.end(),
                   [](const FedcmCookie* a, const FedcmCookie* b) {
                     return a->path.size() > b->path.size();
                   });
  std::string header;
  for (const FedcmCookie* c : sent) {
    if (!header.empty())
      header += "; ";
    header += c->name.empty() ? c->value : c->name + "=" + c->value;
  }
  return header;
}

bool ParseFedcmPageMessage(const std::string& text, FedcmPageMessage* out) {
  if (text.size() > kFedcmMaxPageMessageBytes)
    return false;
  JsonValue root;
  if (!ParseJson(text, &root) || root.type != JsonValue::Type::kObject)
    return false;
  FedcmPageMessage m;
  bool bad = false;
  if (!StringMember(root, "op", 16, &m.op, &bad) ||
      (m.op != "get" && m.op != "abort"))
    return false;
  const JsonValue* id = Member(root, "id");
  if (!id || id->type != JsonValue::Type::kNumber || !id->is_integer ||
      id->integer < 0)
    return false;
  m.id = static_cast<uint64_t>(id->integer);
  if (!StringMember(root, "origin", kFedcmMaxUrlBytes, &m.origin, &bad))
    return false;
  const JsonValue* activation = Member(root, "userActivation");
  if (activation) {
    if (activation->type != JsonValue::Type::kBool)
      return false;
    m.user_activation = activation->boolean;
  }
  if (m.op == "get" && !StringMember(root, "request", kFedcmMaxRequestBytes,
                                     &m.request_json, &bad))
    return false;
  *out = m;
  return true;
}

// --- The view ----------------------------------------------------------------

struct FedcmView::Slot {
  std::shared_ptr<FedcmSession> session;
};

FedcmView::FedcmView(FedcmEnv env)
    : env_(std::move(env)), slot_(std::make_shared<Slot>()) {}

FedcmView::~FedcmView() {
  Close();
}

void FedcmView::Request(const FedcmCaller& caller,
                        const std::string& request_json, FedcmDone done) {
  if (!done)
    return;
  if (slot_->session) {
    done(FedcmPageErrorJson(FedcmError::kNotAllowed,
                            "only one FedCM request may be pending"));
    return;
  }
  if (!env_.http || !env_.post_delayed || !env_.random || !env_.is_public) {
    done(FedcmPageErrorJson(FedcmError::kNotAllowed,
                            "FedCM is not available here"));
    return;
  }
  FedcmRequest request;
  std::string why;
  FedcmError error = ParseFedcmRequest(request_json,
                                       env_.allow_insecure_loopback, &request,
                                       &why);
  if (error == FedcmError::kNone)
    error = CheckFedcmCaller(caller, request, &why);
  if (error == FedcmError::kNone && !HasFedcmHandler()) {
    error = FedcmError::kNotAllowed;
    why = "no FedCM handler is registered";
  }
  if (error != FedcmError::kNone) {
    done(FedcmPageErrorJson(error, why));
    return;
  }
  std::weak_ptr<Slot> weak_slot = slot_;
  auto session = std::make_shared<FedcmSession>(
      env_, caller, request,
      [weak_slot, done](const std::string& response) {
        if (auto slot = weak_slot.lock())
          slot->session.reset();
        done(response);
      });
  slot_->session = session;
  session->Start();
}

void FedcmView::HandlePageMessage(const std::string& text,
                                  const std::string& engine_origin,
                                  FedcmCaller frame, FedcmDone reply) {
  if (!reply)
    return;
  FedcmPageMessage msg;
  if (!ParseFedcmPageMessage(text, &msg)) {
    reply(FedcmPageErrorJson(FedcmError::kNotAllowed, "the request failed"));
    return;
  }
  // The engine says which document asks; the glue's own reading must agree.
  if (engine_origin.empty() || engine_origin == "null" ||
      msg.origin != engine_origin) {
    reply(FedcmPageErrorJson(FedcmError::kNotAllowed,
                             "the requesting document is not the one shown"));
    return;
  }
  if (msg.op == "abort") {
    if (HasPendingRequest() && page_id_ == msg.id)
      AbortPending(FedcmError::kAbort, "The operation was aborted.");
    reply("{}");
    return;
  }
  frame.origin = engine_origin;
  frame.top_origin = engine_origin;  // the top frame
  frame.top_frame = true;
  frame.user_activation = msg.user_activation;
  if (!HasPendingRequest())
    page_id_ = msg.id;
  Request(frame, msg.request_json, std::move(reply));
}

void FedcmView::AbortPending(FedcmError error, const std::string& message) {
  if (auto session = slot_->session)
    session->Abort(error, message);
}

void FedcmView::Close() {
  if (auto session = slot_->session)
    session->Abort(FedcmError::kNotAllowed, "the web view was closed");
  slot_->session.reset();
}

bool FedcmView::HasPendingRequest() const {
  return slot_->session != nullptr;
}

}  // namespace laufey_common
