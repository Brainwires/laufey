// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The WebAuthn provider hook for WebView2 pages. See webauthn_bridge_win.h.

#include "webauthn_bridge_win.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "laufey_backend_common.h"  // Utf8ToWide, WideToUtf8
#include "laufey_bridge_origin.h"
#include "laufey_passkey.h"
#include "laufey_webauthn_bridge.h"
#include "laufey_webauthn_provider.h"
#include "laufey_webauthn_session.h"
#include "webauthn_bridge_js.h"

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace laufey_webauthn_win {

namespace {

using laufey_common::WebAuthnDomError;
using CoTaskString = std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)>;

// A request: "__laufeyWebAuthn:<the glue's document token>:<JSON>".
constexpr wchar_t kMessagePrefix[] = L"__laufeyWebAuthn:";
constexpr size_t kTokenChars = 32;

// The page-world glue: the WebView2 counterpart of webauthn_bridge_js.h's
// kWebAuthnGlueJs, speaking the same DOM-element protocol with the shim.
// WebView2 has no isolated worlds, so it captures every builtin it uses
// before any page script runs. It posts each request with its document's
// self.origin and a random token of its own, and takes an answer
// ({"__laufeyWebAuthn":{"doc","id","r"}}, PostWebMessageAsJson) only when it
// names that token, keeping it from the page's own message listeners.
constexpr char kGlueJs[] = R"JS((function () {
  'use strict';
  if (!self.isSecureContext) return;
  const wv = self.chrome && self.chrome.webview;
  if (!wv || typeof wv.postMessage !== 'function') return;
  const apply = Reflect.apply;
  const post = wv.postMessage;
  const listen = wv.addEventListener;
  const parse = JSON.parse;
  const stringify = JSON.stringify;
  const getAttribute = Element.prototype.getAttribute;
  const setAttribute = Element.prototype.setAttribute;
  const removeAttribute = Element.prototype.removeAttribute;
  const addEventListener = EventTarget.prototype.addEventListener;
  const removeEventListener = EventTarget.prototype.removeEventListener;
  const dispatchEvent = EventTarget.prototype.dispatchEvent;
  const stopImmediatePropagation = Event.prototype.stopImmediatePropagation;
  const Ev = Event;
  const doc = document;
  const KEY = '__laufeyWebAuthn';
  const ORIGIN = String(self.origin);
  const bytes = new Uint8Array(16);
  self.crypto.getRandomValues(bytes);
  let DOC = '';
  for (let i = 0; i < bytes.length; i++) DOC += (bytes[i] < 16 ? '0' : '') + bytes[i].toString(16);
  let node = null;
  function answer(id, text) {
    apply(setAttribute, node, ['data-response-' + id, text]);
    apply(dispatchEvent, node, [new Ev('laufey-webauthn-response')]);
  }
  apply(listen, wv, ['message', function (e) {
    const d = e.data;
    const m = d && typeof d === 'object' ? d[KEY] : undefined;
    if (!m || typeof m !== 'object') return;
    apply(stopImmediatePropagation, e, []);
    if (m.doc !== DOC || !node || typeof m.id !== 'number') return;
    answer(m.id, stringify(m.r));
  }]);
  function onRequest() {
    const text = apply(getAttribute, node, ['data-request']);
    apply(removeAttribute, node, ['data-request']);
    if (text === null) return;
    let msg;
    try { msg = parse(text); } catch (e) { return; }
    if (!msg || typeof msg !== 'object' || typeof msg.id !== 'number') return;
    msg.origin = ORIGIN;
    apply(post, wv, [KEY + ':' + DOC + ':' + stringify(msg)]);
  }
  function onShim(e) {
    const n = e.relatedTarget;
    if (node || !n || n.nodeType !== 1 || n.isConnected) return;
    node = n;
    apply(removeEventListener, doc, ['laufey-webauthn-shim', onShim, true]);
    apply(addEventListener, node, ['laufey-webauthn-request', onRequest]);
  }
  apply(addEventListener, doc, ['laufey-webauthn-shim', onShim, true]);
  apply(dispatchEvent, doc, [new Ev('laufey-webauthn-glue')]);
})();
)JS";

// The glue, then the shim, in the top-level document only (WebView2 runs a
// document-created script in every frame).
std::wstring ScriptSource() {
  std::string script = "(function () {\n  if (self !== self.top) return;\n";
  script += kGlueJs;
  script += laufey_webauthn_gtk::kWebAuthnShimJs;
  script += "})();\n";
  return laufey_common::Utf8ToWide(script);
}

std::mutex& PostMutex() {
  static auto* m = new std::mutex();
  return *m;
}

std::function<void(std::function<void()>)>& PostFn() {
  static auto* f = new std::function<void(std::function<void()>)>();
  return *f;
}

// Queues `task` on the UI thread (dropped before Init / after the loop).
void Post(std::function<void()> task) {
  std::function<void(std::function<void()>)> post;
  {
    std::lock_guard<std::mutex> lock(PostMutex());
    post = PostFn();
  }
  if (post)
    post(std::move(task));
}

// `fire` on the UI thread after `ms`, unless cancelled first (from the UI
// thread). One short-lived thread per timer; a cancel wakes it at once.
std::function<void()> StartTimer(uint32_t ms, std::function<void()> fire) {
  struct Timer {
    std::mutex mutex;
    std::condition_variable cv;
    bool cancelled = false;
  };
  auto timer = std::make_shared<Timer>();
  std::thread([timer, ms, fire] {
    {
      std::unique_lock<std::mutex> lock(timer->mutex);
      if (timer->cv.wait_for(lock, std::chrono::milliseconds(ms),
                             [&] { return timer->cancelled; })) {
        return;
      }
    }
    Post([timer, fire] {
      bool cancelled = false;
      {
        std::lock_guard<std::mutex> lock(timer->mutex);
        cancelled = timer->cancelled;
      }
      if (!cancelled)
        fire();
    });
  }).detach();
  return [timer] {
    {
      std::lock_guard<std::mutex> lock(timer->mutex);
      timer->cancelled = true;
    }
    timer->cv.notify_all();
  };
}

// No Public Suffix List on Windows: every domain counts as one, so only the
// document's own host can be the RP ID (ResolveWebAuthnRpId fails closed).
bool NoPublicSuffixList(const std::string&) {
  return true;
}

// --- The fallthrough: webauthn.dll
// ------------------------------------------

struct FallthroughTicket {
  bool create = false;
  std::string rp_id;
  std::string client_data_json;
  std::function<void(const std::string&)> done;
};

// The ceremony's envelope, exactly once (any thread). webauthn.dll hashes
// and returns the bridge's own clientDataJSON: byte for byte.
void OnFallthroughEnvelope(void* user_data, const char* envelope) {
  std::unique_ptr<FallthroughTicket> t(
      static_cast<FallthroughTicket*>(user_data));
  t->done(laufey_common::WebAuthnPageResponseFromOsEnvelope(
      t->create, envelope ? envelope : "", t->rp_id, t->client_data_json,
      false));
}

std::function<void()> StartFallthrough(
    HWND owner, const laufey_common::WebAuthnFallthrough& f,
    std::function<void(const std::string&)> done) {
  auto* ticket = new FallthroughTicket{f.create, f.rp_id, f.client_data_json,
                                       std::move(done)};
  auto ceremony = laufey_common::PasskeyBeginForWebAuthnBridge(
      f.create ? LAUFEY_PASSKEY_CREATE : LAUFEY_PASSKEY_GET,
      f.public_key_json.c_str(), OnFallthroughEnvelope, ticket,
      laufey_common::WebAuthnRpIdResolver(f.host, NoPublicSuffixList));
  // Refused up front (busy, say): the ticket has the answer and is gone.
  if (!ceremony)
    return nullptr;
  std::weak_ptr<laufey_common::PasskeyCeremony> weak = ceremony;
  laufey_common::PasskeyStartWinForWebAuthnBridge(ceremony, f.client_data_json,
                                                  f.timeout_ms, owner);
  return [weak] {
    if (auto c = weak.lock())
      c->Abort(laufey_common::kPasskeyCancelled, "the request ended");
  };
}

// --- The views
// ----------------------------------------------------------------

struct Bridge {
  ComPtr<ICoreWebView2> webview;
  uint32_t window_id = 0;
  uint32_t webview_id = 0;
  bool enable_web_messages = false;
  bool injected = false;
  std::shared_ptr<laufey_common::WebAuthnSession> session;
  EventRegistrationToken message_token = {};
  EventRegistrationToken starting_token = {};
  EventRegistrationToken loading_token = {};
  EventRegistrationToken failed_token = {};
};

using Key = std::pair<uint32_t, uint32_t>;

// UI thread only.
std::map<Key, std::shared_ptr<Bridge>>& Bridges() {
  static auto* bridges = new std::map<Key, std::shared_ptr<Bridge>>();
  return *bridges;
}

std::shared_ptr<Bridge> Find(const Key& key) {
  auto it = Bridges().find(key);
  return it == Bridges().end() ? nullptr : it->second;
}

void Inject(Bridge* b) {
  if (b->injected || !b->webview || !b->session)
    return;
  b->injected = true;
  if (b->enable_web_messages) {
    ComPtr<ICoreWebView2Settings> settings;
    if (SUCCEEDED(b->webview->get_Settings(&settings)) && settings)
      settings->put_IsWebMessageEnabled(TRUE);
  }
  std::wstring script = ScriptSource();
  b->webview->AddScriptToExecuteOnDocumentCreated(script.c_str(), nullptr);
}

void DocumentChanging(const Key& key, const char* why) {
  auto b = Find(key);
  if (b && b->session)
    b->session->DocumentChanging(why);
}

bool IsTokenChar(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

HRESULT OnMessage(const Key& key, ICoreWebView2* sender,
                  ICoreWebView2WebMessageReceivedEventArgs* args) {
  LPWSTR raw = nullptr;
  if (FAILED(args->TryGetWebMessageAsString(&raw)) || !raw)
    return S_OK;  // not a string: not the bridge's
  CoTaskString message(raw, CoTaskMemFree);
  if (!IsBridgeMessage(raw))
    return S_OK;
  auto b = Find(key);
  if (!b || !b->session || !b->injected)
    return S_OK;
  std::string text = laufey_common::WideToUtf8(raw + wcslen(kMessagePrefix));
  if (text.size() <= kTokenChars || text[kTokenChars] != ':')
    return S_OK;
  std::string token = text.substr(0, kTokenChars);
  for (char c : token) {
    if (!IsTokenChar(c))
      return S_OK;
  }
  std::string json = text.substr(kTokenChars + 1);
  // The page's own number for the request, to address the answer.
  laufey_common::WebAuthnPageRequest request;
  if (!laufey_common::ParseWebAuthnPageRequest(json, &request, nullptr))
    return S_OK;
  // The sending document's URI, from WebView2; it must be the WebView's
  // current top-level document. Anything else counts as opaque (refused).
  LPWSTR source_raw = nullptr;
  LPWSTR top_raw = nullptr;
  args->get_Source(&source_raw);
  CoTaskString source(source_raw, CoTaskMemFree);
  sender->get_Source(&top_raw);
  CoTaskString top(top_raw, CoTaskMemFree);
  std::string origin = laufey_common::kOpaqueOrigin;
  if (source_raw && top_raw && wcscmp(source_raw, top_raw) == 0)
    origin = laufey_common::OriginOfUrl(laufey_common::WideToUtf8(source_raw));
  std::weak_ptr<Bridge> weak = b;
  uint64_t id = request.id;
  b->session->HandleMessage(
      json, origin, [weak, token, id](const std::string& page_json) {
        auto bridge = weak.lock();
        if (!bridge || !bridge->webview)
          return;
        std::string out = "{\"__laufeyWebAuthn\":{\"doc\":\"" + token +
                          "\",\"id\":" + std::to_string(id) +
                          ",\"r\":" + page_json + "}}";
        bridge->webview->PostWebMessageAsJson(
            laufey_common::Utf8ToWide(out).c_str());
      });
  return S_OK;
}

}  // namespace

void Init(std::function<void(std::function<void()> task)> post_ui) {
  std::lock_guard<std::mutex> lock(PostMutex());
  PostFn() = std::move(post_ui);
}

void Attach(ICoreWebView2* webview, HWND owner, uint32_t window_id,
            uint32_t webview_id, bool enable_web_messages) {
  if (!webview)
    return;
  Key key(window_id, webview_id);
  Detach(window_id, webview_id);
  auto b = std::make_shared<Bridge>();
  b->webview = webview;
  b->window_id = window_id;
  b->webview_id = webview_id;
  b->enable_web_messages = enable_web_messages;

  laufey_common::WebAuthnSessionHost host;
  host.post = Post;
  host.start_timer = StartTimer;
  host.is_public = NoPublicSuffixList;
  host.fallthrough = [owner](const laufey_common::WebAuthnFallthrough& f,
                             std::function<void(const std::string&)> done) {
    return StartFallthrough(owner, f, std::move(done));
  };
  host.fallthrough_platform = (laufey_common::PasskeyCapabilitiesWin() &
                               LAUFEY_PASSKEY_PLATFORM_AUTHENTICATOR) != 0;
  b->session = laufey_common::WebAuthnSession::Create(std::move(host),
                                                      window_id, webview_id);

  webview->add_WebMessageReceived(
      Callback<ICoreWebView2WebMessageReceivedEventHandler>(
          [key](ICoreWebView2* sender,
                ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
            // A message the page wrote must never end the app.
            try {
              return OnMessage(key, sender, args);
            } catch (...) {
              return S_OK;
            }
          })
          .Get(),
      &b->message_token);
  // A main-frame navigation the guard didn't cancel (when it ran first), a
  // commit and a lost renderer end the ceremony.
  webview->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [key](ICoreWebView2*,
                ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            BOOL cancel = FALSE;
            args->get_Cancel(&cancel);
            if (!cancel)
              DocumentChanging(key, "the page is navigating");
            return S_OK;
          })
          .Get(),
      &b->starting_token);
  webview->add_ContentLoading(
      Callback<ICoreWebView2ContentLoadingEventHandler>(
          [key](ICoreWebView2*,
                ICoreWebView2ContentLoadingEventArgs*) -> HRESULT {
            DocumentChanging(key, "the page changed");
            return S_OK;
          })
          .Get(),
      &b->loading_token);
  webview->add_ProcessFailed(
      Callback<ICoreWebView2ProcessFailedEventHandler>(
          [key](ICoreWebView2*,
                ICoreWebView2ProcessFailedEventArgs*) -> HRESULT {
            DocumentChanging(key, "the page's process ended");
            return S_OK;
          })
          .Get(),
      &b->failed_token);

  Bridges()[key] = b;
  if (laufey_common::HasWebAuthnProvider())
    Inject(b.get());
}

void Detach(uint32_t window_id, uint32_t webview_id) {
  auto it = Bridges().find(Key(window_id, webview_id));
  if (it == Bridges().end())
    return;
  std::shared_ptr<Bridge> b = it->second;
  Bridges().erase(it);
  if (b->session) {
    b->session->Close();
    b->session.reset();
  }
  if (b->webview) {
    b->webview->remove_WebMessageReceived(b->message_token);
    b->webview->remove_NavigationStarting(b->starting_token);
    b->webview->remove_ContentLoading(b->loading_token);
    b->webview->remove_ProcessFailed(b->failed_token);
    b->webview.Reset();
  }
}

bool IsBridgeMessage(const wchar_t* message) {
  return message &&
         wcsncmp(message, kMessagePrefix, wcslen(kMessagePrefix)) == 0;
}

void SetProvider(laufey_webauthn_provider_fn handler, void* user_data,
                 uint32_t flags) {
  laufey_common::SetWebAuthnProvider(handler, user_data, flags);
  if (!handler)
    return;
  // Views attached while there was none get the script now (their next
  // document).
  Post([] {
    for (auto& kv : Bridges())
      Inject(kv.second.get());
  });
}

int32_t Respond(uint64_t id, const char* response_json) {
  return laufey_common::RespondWebAuthnProvider(id, response_json);
}

uint32_t Capabilities() {
  return LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER;
}

}  // namespace laufey_webauthn_win
