// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The autofill hook for WebKitGTK pages. See autofill_bridge_linux.h.

#include "autofill_bridge_linux.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "autofill_bridge_js.h"
#include "laufey_autofill.h"
#include "laufey_bridge_origin.h"
#include "laufey_io.h"  // GtkRunAsync
#include "script_world_linux.h"

namespace laufey_autofill_gtk {

#if WEBKIT_CHECK_VERSION(2, 40, 0)

namespace {

using laufey_autofill::kAutofillHandler;
using laufey_autofill::kAutofillJs;
using laufey_autofill::kAutofillWorld;

struct Bridge {
  WebKitWebView* view = nullptr;
  WebKitUserContentManager* content_manager = nullptr;  // ref'd
  uint32_t window_id = 0;
  uint32_t webview_id = 0;
  bool has_partition = false;
  std::string partition;
  uint64_t owner = 0;
  bool injected = false;
  bool alive = true;
  // The top frame's committed document ("" before one).
  std::string committed;
  gulong message_handler = 0;
};

std::vector<std::weak_ptr<Bridge>>& Bridges() {
  static auto* v = new std::vector<std::weak_ptr<Bridge>>();
  return *v;
}

constexpr char kHolderKey[] = "laufey-autofill-bridge";

void ReplyNull(WebKitScriptMessageReply* reply, JSCContext* context) {
  laufey_world_gtk::ReplyNow(reply, context, "null");
}

gboolean OnMessage(WebKitUserContentManager*, JSCValue* value,
                   WebKitScriptMessageReply* reply, gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  std::shared_ptr<Bridge> b = *holder;
  JSCContext* context = jsc_value_get_context(value);
  if (!b->alive || !jsc_value_is_string(value) ||
      !laufey_common::HasAutofillHandler()) {
    ReplyNull(reply, context);
    return TRUE;
  }
  gchar* raw = jsc_value_to_string(value);
  std::string text = raw ? raw : "";
  g_free(raw);
  laufey_common::AutofillMessage msg;
  std::string why;
  if (!laufey_common::ParseAutofillMessage(text, &msg, &why)) {
    laufey_common::AutofillTrace(why.c_str());
    ReplyNull(reply, context);
    return TRUE;
  }
  // The document: the script's own origin must be the one the top frame
  // committed (the script runs only where every ancestor is same-origin).
  if (b->committed.empty() || b->committed == laufey_common::kOpaqueOrigin ||
      msg.origin != b->committed || !msg.same_origin_with_ancestors) {
    laufey_common::AutofillTrace("a document that isn't the one shown");
    ReplyNull(reply, context);
    return TRUE;
  }
  laufey_common::AutofillSource source;
  source.window_id = b->window_id;
  source.webview_id = b->webview_id;
  source.has_partition = b->has_partition;
  source.partition = b->partition;
  source.origin = b->committed;
  source.top_origin = b->committed;
  source.same_origin_with_ancestors = true;
  // Answered exactly once on the GTK thread ("null" if dropped).
  auto pending =
      std::make_shared<laufey_world_gtk::ScriptReply>(reply, context, "null");
  uint64_t id = laufey_common::DeliverAutofillEvent(
      b->owner, source, msg, [pending](const std::string* page) {
        std::string text = page ? *page : std::string("null");
        // The reply's objects live on the GTK thread (inline when there).
        laufey_common::GtkRunAsync([pending, text] { pending->Send(text); });
      });
  if (id == 0)
    pending->Send("null");  // no handler any more: nothing delivered
  return TRUE;
}

void OnLoadChanged(WebKitWebView* view, WebKitLoadEvent event, gpointer data) {
  if (event != WEBKIT_LOAD_COMMITTED)
    return;
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  // Another document: the old one's events are dropped.
  laufey_common::WithdrawAutofillEvents(b->owner);
  b->committed = laufey_world_gtk::CommittedOrigin(view);
}

void OnWebProcessTerminated(WebKitWebView*, WebKitWebProcessTerminationReason,
                            gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  laufey_common::WithdrawAutofillEvents(b->owner);
  b->committed.clear();
}

void Teardown(gpointer data) {
  auto* holder = static_cast<std::shared_ptr<Bridge>*>(data);
  Bridge* b = holder->get();
  b->alive = false;
  laufey_common::WithdrawAutofillEvents(b->owner);
  if (b->injected) {
    laufey_world_gtk::RemoveWorld(b->content_manager, kAutofillHandler,
                                  kAutofillWorld, b->message_handler);
  }
  g_object_unref(b->content_manager);
  delete holder;
}

void Inject(const std::shared_ptr<Bridge>& b, std::shared_ptr<Bridge>* holder) {
  if (b->injected || !b->alive)
    return;
  b->injected = true;
  // The hook's own world, every frame; messages name no frame here, so the
  // script skips frames with a cross-origin ancestor.
  std::string source = std::string(kAutofillJs) + "(false);";
  b->message_handler = laufey_world_gtk::InstallWorld(
      b->content_manager, kAutofillHandler, kAutofillWorld, source.c_str(),
      WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES, nullptr, G_CALLBACK(OnMessage),
      holder);
}

}  // namespace

void Attach(WebKitWebView* view, WebKitUserContentManager* content_manager,
            uint32_t window_id, uint32_t webview_id, const char* partition) {
  auto b = std::make_shared<Bridge>();
  b->view = view;
  b->content_manager =
      WEBKIT_USER_CONTENT_MANAGER(g_object_ref(content_manager));
  b->window_id = window_id;
  b->webview_id = webview_id;
  b->has_partition = partition != nullptr;
  b->partition = partition ? partition : "";
  b->owner = laufey_common::NewAutofillOwner();
  auto* holder = new std::shared_ptr<Bridge>(b);
  g_object_set_data_full(G_OBJECT(view), kHolderKey, holder, Teardown);
  g_signal_connect(view, "load-changed", G_CALLBACK(OnLoadChanged), holder);
  g_signal_connect(view, "web-process-terminated",
                   G_CALLBACK(OnWebProcessTerminated), holder);
  auto& all = Bridges();
  std::vector<std::weak_ptr<Bridge>> live;
  for (auto& w : all) {
    if (!w.expired())
      live.push_back(w);
  }
  live.push_back(b);
  all.swap(live);
  if (laufey_common::HasAutofillHandler())
    Inject(b, holder);
}

void SetHandler(laufey_autofill_fn handler, void* user_data) {
  laufey_common::SetAutofillHandler(handler, user_data);
  if (!handler)
    return;
  // Views attached while there was none get the script now (their next
  // document).
  laufey_common::GtkRunAsync([] {
    auto& all = Bridges();
    std::vector<std::weak_ptr<Bridge>> live;
    for (auto& w : all) {
      auto b = w.lock();
      if (!b || !b->alive)
        continue;
      live.push_back(b);
      auto* holder = static_cast<std::shared_ptr<Bridge>*>(
          g_object_get_data(G_OBJECT(b->view), kHolderKey));
      if (holder)
        Inject(b, holder);
    }
    all.swap(live);
  });
}

int32_t Respond(uint64_t id, const char* answer_json) {
  return laufey_common::RespondAutofill(id, answer_json);
}

uint32_t Capabilities() {
  return LAUFEY_AUTOFILL_CAP_ISOLATED_WORLD |
         LAUFEY_AUTOFILL_CAP_SAME_ORIGIN_FRAMES;
}

#else  // WebKitGTK before 2.40: no script message replies, no hook.

void Attach(WebKitWebView*, WebKitUserContentManager*, uint32_t, uint32_t,
            const char*) {}
void SetHandler(laufey_autofill_fn handler, void* user_data) {
  laufey_common::SetAutofillHandler(handler, user_data);
}
int32_t Respond(uint64_t id, const char* answer_json) {
  return laufey_common::RespondAutofill(id, answer_json);
}
uint32_t Capabilities() {
  return 0;
}

#endif

}  // namespace laufey_autofill_gtk
