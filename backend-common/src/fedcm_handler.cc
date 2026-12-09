// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The app's FedCM handler registry (set_fedcm_handler / fedcm_respond, API
// 68). See laufey_fedcm.h. Same shape as the WebAuthn provider's
// (webauthn_provider.cc), plus a per-request check on the answer so an
// unacceptable one is refused (LAUFEY_WEBVIEW_INVALID) and the request stays
// pending.

#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "json_reader.h"
#include "laufey_fedcm.h"

namespace laufey_common {

namespace {

struct Pending {
  std::function<bool(const std::string&)> validate;
  std::function<void(const std::string&)> on_answer;
};

struct Registry {
  std::mutex mutex;
  laufey_fedcm_handler_fn handler = nullptr;
  void* user_data = nullptr;
  uint64_t next_id = 1;
  std::map<uint64_t, Pending> pending;
};

Registry& R() {
  static Registry* r = new Registry();  // never freed: any thread, any time
  return *r;
}

}  // namespace

void SetFedcmHandler(laufey_fedcm_handler_fn handler, void* user_data) {
  std::vector<std::function<void(const std::string&)>> orphaned;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    R().handler = handler;
    R().user_data = handler ? user_data : nullptr;
    if (!handler) {
      for (auto& [id, p] : R().pending)
        orphaned.push_back(std::move(p.on_answer));
      R().pending.clear();
    }
  }
  for (auto& fn : orphaned)
    fn(kFedcmWithdrawnAnswer);
}

bool HasFedcmHandler() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().handler != nullptr;
}

uint64_t StartFedcmHostRequest(
    const std::function<std::string(uint64_t id)>& build_event,
    std::function<bool(const std::string& answer_json)> validate,
    std::function<void(const std::string& answer_json)> on_answer) {
  laufey_fedcm_handler_fn handler;
  void* user_data;
  uint64_t id;
  {
    std::lock_guard<std::mutex> lock(R().mutex);
    if (!R().handler)
      return 0;
    handler = R().handler;
    user_data = R().user_data;
    id = R().next_id++;
    R().pending[id] = Pending{std::move(validate), std::move(on_answer)};
  }
  std::string event = build_event(id);
  handler(user_data, LAUFEY_FEDCM_EVENT_REQUEST, event.c_str());
  return id;
}

void CancelFedcmHostRequest(uint64_t id) {
  laufey_fedcm_handler_fn handler = nullptr;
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
    handler(user_data, LAUFEY_FEDCM_EVENT_CANCEL, event.c_str());
  }
}

int32_t RespondFedcm(uint64_t id, const char* answer_json) {
  if (!answer_json)
    return LAUFEY_WEBVIEW_INVALID;
  std::string text(answer_json);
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
    // Decided under the lock, so two answers racing can't both pass.
    if (it->second.validate && !it->second.validate(text))
      return LAUFEY_WEBVIEW_INVALID;
    on_answer = std::move(it->second.on_answer);
    R().pending.erase(it);
  }
  on_answer(text);
  return LAUFEY_WEBVIEW_OK;
}

size_t PendingFedcmHostRequestsForTesting() {
  std::lock_guard<std::mutex> lock(R().mutex);
  return R().pending.size();
}

}  // namespace laufey_common
