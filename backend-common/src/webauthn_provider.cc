// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The app's WebAuthn provider registry. See laufey_webauthn_provider.h.

#include "laufey_webauthn_provider.h"

#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "json_reader.h"

namespace laufey_common {

namespace {

struct Registry {
  std::mutex mutex;
  laufey_webauthn_provider_fn handler = nullptr;
  void* user_data = nullptr;
  uint32_t flags = 0;
  uint64_t next_id = 1;
  std::map<uint64_t, std::function<void(const std::string&)>> pending;
};

Registry& R() {
  static Registry* r = new Registry();  // never freed: any thread, any time
  return *r;
}

constexpr char kWithdrawn[] =
    "{\"type\":\"error\",\"name\":\"NotAllowedError\","
    "\"message\":\"the WebAuthn provider was removed\"}";

}  // namespace

void SetWebAuthnProvider(laufey_webauthn_provider_fn handler, void* user_data,
                         uint32_t flags) {
  std::vector<std::function<void(const std::string&)>> orphaned;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    R().handler = handler;
    R().user_data = handler ? user_data : nullptr;
    R().flags = handler ? flags : 0;
    if (!handler) {
      for (auto& [id, fn] : R().pending)
        orphaned.push_back(std::move(fn));
      R().pending.clear();
    }
  }
  for (auto& fn : orphaned)
    fn(kWithdrawn);
}

bool HasWebAuthnProvider() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().handler != nullptr;
}

uint32_t WebAuthnProviderFlags() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().handler ? R().flags : 0;
}

uint64_t StartWebAuthnProviderRequest(
    const std::function<std::string(uint64_t id)>& build_event,
    std::function<void(const std::string& response_json)> on_answer) {
  laufey_webauthn_provider_fn handler;
  void* user_data;
  uint64_t id;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    if (!R().handler)
      return 0;
    handler = R().handler;
    user_data = R().user_data;
    id = R().next_id++;
    R().pending[id] = std::move(on_answer);
  }
  std::string event = build_event(id);
  handler(user_data, LAUFEY_WEBAUTHN_PROVIDER_REQUEST, event.c_str());
  return id;
}

void CancelWebAuthnProviderRequest(uint64_t id) {
  laufey_webauthn_provider_fn handler = nullptr;
  void* user_data = nullptr;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    if (R().pending.erase(id) == 0)
      return;
    handler = R().handler;
    user_data = R().user_data;
  }
  if (handler) {
    std::string event = "{\"id\":" + std::to_string(id) + "}";
    handler(user_data, LAUFEY_WEBAUTHN_PROVIDER_CANCEL, event.c_str());
  }
}

int32_t RespondWebAuthnProvider(uint64_t id, const char* response_json) {
  if (!response_json)
    return LAUFEY_WEBVIEW_INVALID;
  std::string text(response_json);
  json::JsonValue root;
  std::string error;
  if (!json::JsonReader(text).ParseDocument(&root, &error) ||
      root.type != json::JsonValue::Type::kObject) {
    return LAUFEY_WEBVIEW_INVALID;
  }
  std::function<void(const std::string&)> on_answer;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    auto it = R().pending.find(id);
    if (it == R().pending.end())
      return LAUFEY_WEBVIEW_INVALID;
    on_answer = std::move(it->second);
    R().pending.erase(it);
  }
  on_answer(text);
  return LAUFEY_WEBVIEW_OK;
}

size_t PendingWebAuthnProviderRequestsForTesting() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().pending.size();
}

}  // namespace laufey_common
