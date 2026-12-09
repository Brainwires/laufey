// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// FedCM in web views, the browser role (API 68): a page's
// navigator.credentials.get({ identity }) is answered by laufey, which makes
// every request to the identity provider (IdP) itself under FedCM's privacy
// rules, while the app (the browser UI) only shows the account chooser and
// answers with an account id or a cancel (set_fedcm_handler /
// fedcm_respond). See docs/webviews.md ("FedCM").
//
// This is the engine-independent core: the request's validation, the fetch
// pipeline (well-known file, config, accounts, client metadata, the host's
// chooser, the ID assertion and its CORS check), the randomized delay that
// hides which step failed, and the routing of the host's answers. An engine
// supplies an HTTP client (FedcmHttp) that attaches the requesting view's
// partition cookies to credentialed requests, a delayed-task poster, a random
// source and the Public Suffix List (the same function the WebAuthn bridge
// uses, laufey_webauthn_bridge.h), and the engine-verified origin of the
// calling document (FedcmCaller). Nothing here trusts page data for an
// origin.
//
// Pure (no engine or OS call), so every rule has unit tests
// (tests/fedcm_test.cc).

#ifndef LAUFEY_FEDCM_H_
#define LAUFEY_FEDCM_H_

#include <laufey.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "laufey_webauthn_bridge.h"

namespace laufey_common {

// --- Errors the page sees ----------------------------------------------------

enum class FedcmError {
  kNone,
  kNetwork,             // "NetworkError"
  kNotAllowed,          // "NotAllowedError"
  kNotSupported,        // "NotSupportedError"
  kAbort,               // "AbortError"
  kIdentityCredential,  // "IdentityCredentialError" (code, url)
  kType,                // a TypeError (malformed request), not a DOMException
};

// The name the page's rejection carries ("" for kNone).
const char* FedcmErrorName(FedcmError error);

// --- Limits ------------------------------------------------------------------

// The page's request (FedcmRequest): clientId, nonce, loginHint and
// domainHint at most this many bytes; params' JSON text at most 4 KiB; the
// whole message from the isolated world at most 16 KiB.
constexpr size_t kFedcmMaxStringBytes = 256;
constexpr size_t kFedcmMaxParamsBytes = 4096;
constexpr size_t kFedcmMaxRequestBytes = 16384;
// Any URL this layer parses (the configURL, an endpoint, an icon).
constexpr size_t kFedcmMaxUrlBytes = 4096;
// Every IdP request: 10 s, a 1 MiB response body.
constexpr uint32_t kFedcmFetchTimeoutMs = 10000;
constexpr size_t kFedcmMaxResponseBytes = 1u << 20;
// An accounts list longer than this is refused (as a malformed one).
constexpr size_t kFedcmMaxAccounts = 100;
// A string member of an account, the config's branding or client metadata
// longer than this makes it malformed (accounts) or is dropped (others).
constexpr size_t kFedcmMaxFieldBytes = 4096;
// A failure before the chooser rejects NetworkError after a uniformly
// random delay in [min, max] ms, whatever the step (FedCM's timing
// protection: the page must not learn which request failed, or whether the
// user has an account at the IdP).
constexpr uint32_t kFedcmMinRejectionDelayMs = 0;
constexpr uint32_t kFedcmMaxRejectionDelayMs = 10000;

// --- URLs --------------------------------------------------------------------

// An absolute URL as this layer uses it: a lowercase scheme and host, a port
// (-1: the scheme's default), a path starting with '/' (dot segments
// removed) and an optional query ("?..." included). Fragments are dropped.
// Only http(s), no userinfo, ASCII only (an internationalized host in its
// A-label form), no spaces, controls, backslashes, quotes or angle brackets.
struct FedcmUrl {
  std::string scheme;
  std::string host;  // a domain, a dotted IPv4 address or "[v6]"
  int port = -1;
  std::string path = "/";
  std::string query;  // "" or "?..."

  std::string Origin() const;  // "scheme://host[:port]"
  std::string Spec() const;    // Origin() + path + query
};

// Parses `text`, absolute or (with `base`) relative to `base` ("//host/x",
// "/x", "x", "?q"). `https` is required, or `http` on a loopback host
// (localhost, *.localhost, 127.0.0.0/8, [::1]) when
// `allow_insecure_loopback` (tests only; never set in release builds).
bool ParseFedcmUrl(const std::string& text, const FedcmUrl* base,
                   bool allow_insecure_loopback, FedcmUrl* out);

// Whether `host` (lowercase) is an IP literal (dotted IPv4, or "[...]").
bool IsFedcmIpHost(const std::string& host);

// The registrable domain (eTLD+1) of `host` under the Public Suffix List
// `is_public` (the WebAuthn bridge's function): the host's longest public
// suffix plus one label. "" for an IP address, a host that is itself a
// public suffix, or without a function (fail closed).
std::string FedcmRegistrableDomain(const std::string& host,
                                   const WebAuthnPublicSuffixFn& is_public);

// Whether two origins ("scheme://host[:port]") are same-site: the same
// scheme and the same non-empty registrable domain, or (no registrable
// domain: an IP address, a public suffix) the same host.
bool FedcmSameSite(const std::string& origin_a, const std::string& origin_b,
                   const WebAuthnPublicSuffixFn& is_public);

// Whether a MIME type (a Content-Type value) is a JSON MIME type: its
// essence application/json or text/json, or a subtype ending "+json".
bool IsFedcmJsonMimeType(const std::string& content_type);

// application/x-www-form-urlencoded byte serialization of `value` (also used
// for query values).
std::string FedcmFormEncode(const std::string& value);

// --- The page's request ------------------------------------------------------

// The isolated-world glue's message: the page's
// IdentityCredentialRequestOptions re-serialized (params already
// JSON.stringify'd there):
//   {"providers":[{"configURL":"https://...","clientId":"...",
//                  "nonce"?:"...","loginHint"?:"...","domainHint"?:"...",
//                  "params"?:"<JSON text>"}],
//    "mode"?:"passive"|"active","context"?:"signin"|"signup"|"use"|"continue",
//    "mediation"?:"optional"|"required"|"silent"|"conditional"}
// Members the schema doesn't name are ignored.
struct FedcmRequest {
  FedcmUrl config_url;
  std::string client_id;
  bool has_nonce = false;
  std::string nonce;
  std::string login_hint;   // "" when absent
  std::string domain_hint;  // "" when absent
  bool has_params = false;
  std::string params_json;  // the JSON text, as given
  std::string mode = "passive";
  std::string context = "signin";
  std::string mediation = "optional";
};

// Validates and parses the message. kNone, or the page's error with why in
// `why`: TypeError for a malformed document (no / an empty providers list, a
// configURL that isn't an https URL, a clientId that is empty, a string over
// kFedcmMaxStringBytes, params that aren't JSON text of at most
// kFedcmMaxParamsBytes, an unknown mode or context), NotSupportedError for
// more than one provider (phase 1) or mediation "conditional".
FedcmError ParseFedcmRequest(const std::string& json,
                             bool allow_insecure_loopback, FedcmRequest* out,
                             std::string* why);

// The calling document, as the ENGINE reports it (never the page).
struct FedcmCaller {
  std::string origin;      // the requesting document's serialized origin
  std::string top_origin;  // the view's top-level document's
  bool top_frame = true;
  // Transient user activation (the isolated world's
  // navigator.userActivation.isActive and the engine's gesture state, where
  // it has one). Required for mode "active".
  bool user_activation = false;
  uint32_t window_id = 0;
  uint32_t webview_id = 0;  // 0: the window's own page
  std::string partition;
};

// Whether the caller may ask at all: a secure, non-opaque origin
// (NotAllowedError otherwise), its view's top-level document or a frame of
// the same origin (a cross-origin iframe is NotAllowedError in phase 1), and
// transient activation for mode "active" (NotAllowedError).
FedcmError CheckFedcmCaller(const FedcmCaller& caller,
                            const FedcmRequest& request, std::string* why);

// --- The engine's side -------------------------------------------------------

// One request to the IdP. The core builds every header the request carries
// (`headers`); the client adds only what its transport needs (Host,
// Content-Length, Connection, Accept-Encoding) and, when `credentialed`, a
// Cookie header from the requesting view's partition cookie store for `url`
// (Secure / Domain / Path / expiry / SameSite=None respected). It never adds
// Origin, Referer or anything else, never follows a redirect (a 3xx is the
// response), never writes Set-Cookie back, stops at `max_body_bytes`
// (kTooLarge) and at `timeout_ms` (kTimeout; the core also gives up on its own
// at the same deadline).
struct FedcmHttpRequest {
  std::string method;  // "GET" | "POST"
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;  // POST only
  bool credentialed = false;
  bool follow_redirects = false;  // always false
  uint32_t timeout_ms = kFedcmFetchTimeoutMs;
  size_t max_body_bytes = kFedcmMaxResponseBytes;
};

struct FedcmHttpResponse {
  enum class Result {
    kOk,            // a response (any status)
    kNetworkError,  // DNS, TLS, connection, ...
    kRedirect,      // the client saw a redirect and refused it
    kTimeout,
    kTooLarge,
  };
  Result result = Result::kNetworkError;
  int status = 0;
  // As received (any case); repeated headers repeated.
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
};

using FedcmFetchDone = std::function<void(FedcmHttpResponse response)>;

class FedcmHttp {
 public:
  virtual ~FedcmHttp() = default;
  // Starts `request`; `done` runs exactly once, on the thread the session
  // runs on (the engine posts it there), never before Fetch returns.
  virtual void Fetch(const FedcmHttpRequest& request, FedcmFetchDone done) = 0;
};

// What a session needs from its engine. Every callback the session gets
// (fetch completions, delayed tasks) must run on one thread, the session's
// (the engine's UI thread); host answers arrive on any thread and are posted
// there with `post_delayed(0, ...)`.
struct FedcmEnv {
  std::shared_ptr<FedcmHttp> http;
  // Runs `task` on the session's thread after `delay_ms`, never inline.
  std::function<void(uint32_t delay_ms, std::function<void()> task)>
      post_delayed;
  // Uniform 32-bit random numbers (the rejection delay).
  std::function<uint32_t()> random;
  // The Public Suffix List (the WebAuthn bridge's function).
  WebAuthnPublicSuffixFn is_public;
  // http on loopback hosts for the IdP (the e2e fixture). Never in release
  // builds.
  bool allow_insecure_loopback = false;
};

// The page's answer: {"ok":true,"credential":{"token":"...",
// "isAutoSelected":false,"configURL":"..."}} or {"ok":false,"name":"...",
// "message":"..."} (IdentityCredentialError adds "code" and "url").
using FedcmDone = std::function<void(const std::string& page_response_json)>;

std::string FedcmPageErrorJson(FedcmError error, const std::string& message);
std::string FedcmIdentityCredentialErrorJson(const std::string& code,
                                             const std::string& url);
std::string FedcmPageCredentialJson(const std::string& token,
                                    const std::string& config_url);

// --- Cookies -----------------------------------------------------------------
//
// The engines read the requesting view's partition cookie store and build
// the Cookie header of a credentialed request here, the same way on each.

// One cookie from the store, as the engine reports it.
struct FedcmCookie {
  std::string name;
  std::string value;
  // The Domain attribute's domain (a leading '.' allowed), or the host that
  // set a host-only cookie.
  std::string domain;
  bool host_only = false;
  std::string path = "/";
  bool secure = false;
  // Milliseconds since the UNIX epoch; 0 for a session cookie.
  int64_t expires_ms = 0;
  // The engine would send it on a cross-site request (SameSite=None; on
  // WKWebView also an unspecified SameSite, which WebKit treats as None).
  bool cross_site = false;
};

// The Cookie header value for `url` at `now_ms` (RFC 6265 5.4): the cookies
// whose domain and path match, that aren't expired, Secure ones only for
// https (or a loopback host), and only cross-site ones (an IdP request is
// cross-site from the RP's page, as FedCM's fetches are). Longer paths
// first. "" when none.
std::string FedcmCookieHeader(const std::vector<FedcmCookie>& cookies,
                              const FedcmUrl& url, int64_t now_ms);

// --- The page's messages ----------------------------------------------------

// What laufey's isolated-world glue posts (fedcm_bridge_js.h), rebuilt
// there from the page shim's request: {"op":"get"|"abort","id":<n>,
// "origin":<the glue's self.origin>,"userActivation":<read in the glue's
// world>,"request":"<ParseFedcmRequest's document as JSON text>"}.
struct FedcmPageMessage {
  std::string op;
  uint64_t id = 0;
  std::string origin;
  bool user_activation = false;
  std::string request_json;
};
constexpr size_t kFedcmMaxPageMessageBytes = 32768;
bool ParseFedcmPageMessage(const std::string& text, FedcmPageMessage* out);

// --- One request -------------------------------------------------------------

class FedcmSession;

// One web view's FedCM state: at most one pending request (a second one
// rejects NotAllowedError, as FedCM's). Lives on the session thread.
class FedcmView {
 public:
  explicit FedcmView(FedcmEnv env);
  ~FedcmView();  // Close()
  FedcmView(const FedcmView&) = delete;
  FedcmView& operator=(const FedcmView&) = delete;

  // A page's request (`request_json`: ParseFedcmRequest's document) from
  // `caller`. `done` gets the page's answer exactly once, maybe before
  // Request returns (a refused request).
  void Request(const FedcmCaller& caller, const std::string& request_json,
               FedcmDone done);

  // A message from the glue in the view's TOP frame, whose origin the ENGINE
  // reports as `engine_origin` (WKFrameInfo's, or the origin WebKitGTK
  // committed). `frame` names the view (window_id, webview_id, partition);
  // its origin, top origin and activation are set here. The glue's own
  // origin must be the engine's, and not opaque, or `reply` gets
  // NotAllowedError. "get" starts a request (Request); "abort" ends the
  // pending one if it is that id (AbortError) and replies "{}". `reply` runs
  // exactly once.
  void HandlePageMessage(const std::string& text,
                         const std::string& engine_origin, FedcmCaller frame,
                         FedcmDone reply);

  // The pending request ends now with `error` (the page's AbortSignal:
  // kAbort; a navigation: kAbort): the host gets a CANCEL event if it was
  // asked. No-op without one.
  void AbortPending(FedcmError error, const std::string& message);

  // The view goes away: a pending request rejects NotAllowedError.
  void Close();

  bool HasPendingRequest() const;

 private:
  struct Slot;
  FedcmEnv env_;
  std::shared_ptr<Slot> slot_;
  uint64_t page_id_ = 0;  // the glue's id of the pending request
};

// --- The host's handler (set_fedcm_handler / fedcm_respond) ------------------
//
// One handler for the whole app. Set / Start / Cancel / Respond are safe from
// any thread. The handler is called without the registry's lock, on the
// thread that calls Start / Cancel (the session thread). An answer that
// passes its request's `validate` runs `on_answer` on the thread that calls
// Respond, exactly once; a request cancelled first never gets one.

// `handler` NULL removes the handler; every request it hasn't answered gets
// kFedcmWithdrawnAnswer (the page: NotAllowedError).
void SetFedcmHandler(laufey_fedcm_handler_fn handler, void* user_data);
bool HasFedcmHandler();

// The answer an unanswered request gets when the handler is removed.
extern const char kFedcmWithdrawnAnswer[];

// Delivers a REQUEST event: `build_event(id)` makes its JSON for the id the
// registry assigns. `validate(answer_json)` decides, under the registry's
// lock (it must be pure and quick), whether an answer is acceptable: a
// refused one leaves the request pending and Respond returns INVALID.
// Returns the id, or 0 without a handler (nothing delivered).
uint64_t StartFedcmHostRequest(
    const std::function<std::string(uint64_t id)>& build_event,
    std::function<bool(const std::string& answer_json)> validate,
    std::function<void(const std::string& answer_json)> on_answer);

// Forgets `id` and delivers a CANCEL event ({"id":<id>}) if it was pending.
void CancelFedcmHostRequest(uint64_t id);

// fedcm_respond: LAUFEY_WEBVIEW_OK, or LAUFEY_WEBVIEW_INVALID for a NULL
// document, one that isn't a JSON object, an id that isn't pending, or an
// answer the request refuses (an account id it didn't offer, retry on a
// chooser, ...).
int32_t RespondFedcm(uint64_t id, const char* answer_json);

size_t PendingFedcmHostRequestsForTesting();

// --- Answers -----------------------------------------------------------------

// A host answer, decided.
struct FedcmAnswer {
  enum class Kind { kInvalid, kAccount, kCancel, kRetry, kWithdrawn };
  Kind kind = Kind::kInvalid;
  std::string account_id;
  bool disclosure_text_shown = false;
};

// {"accountId":"...","disclosureTextShown"?:bool} | {"cancel":true} |
// {"retry":true} (a signin-needed request only). An account id must be one
// of `account_ids` (a choose request); anything else is kInvalid.
// kFedcmWithdrawnAnswer is kWithdrawn.
FedcmAnswer ParseFedcmAnswer(const std::string& json, bool signin_needed,
                             const std::vector<std::string>& account_ids);

}  // namespace laufey_common

#endif  // LAUFEY_FEDCM_H_
