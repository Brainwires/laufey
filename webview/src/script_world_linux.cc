// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The WebKitGTK page bridges' shared plumbing. See script_world_linux.h.

#include "script_world_linux.h"

#include <libsoup/soup.h>

#include <cstring>
#include <utility>

#include "laufey_bridge_origin.h"

namespace laufey_world_gtk {

bool IsPublicSuffix(const char* domain) {
  if (!domain || !*domain)
    return true;
  // The list's "*" rule, which libsoup leaves out: any single label (an
  // unknown TLD, "localhost") is a public suffix.
  if (!std::strchr(domain, '.'))
    return true;
  return soup_tld_domain_is_public_suffix(domain);
}

std::string CommittedOrigin(WebKitWebView* view) {
  const char* uri = webkit_web_view_get_uri(view);
  return uri ? laufey_common::OriginOfUrl(uri) : laufey_common::kOpaqueOrigin;
}

#if WEBKIT_CHECK_VERSION(2, 40, 0)

void ReplyNow(WebKitScriptMessageReply* reply, JSCContext* context,
              const std::string& text) {
  JSCValue* value = jsc_value_new_string(context, text.c_str());
  webkit_script_message_reply_return_value(reply, value);
  g_object_unref(value);
}

ScriptReply::ScriptReply(WebKitScriptMessageReply* reply, JSCContext* context,
                         std::string fallback)
    : reply_(webkit_script_message_reply_ref(reply)),
      context_(JSC_CONTEXT(g_object_ref(context))),
      fallback_(std::move(fallback)) {}

ScriptReply::~ScriptReply() {
  if (!done_)
    Send(fallback_);
  webkit_script_message_reply_unref(reply_);
  g_object_unref(context_);
}

void ScriptReply::Send(const std::string& text) {
  if (done_)
    return;
  done_ = true;
  ReplyNow(reply_, context_, text);
}

gulong InstallWorld(WebKitUserContentManager* content_manager,
                    const char* handler, const char* world,
                    const char* world_source,
                    WebKitUserContentInjectedFrames frames,
                    const char* page_source, GCallback on_message,
                    gpointer data) {
  std::string signal =
      std::string("script-message-with-reply-received::") + handler;
  gulong id =
      g_signal_connect(content_manager, signal.c_str(), on_message, data);
  webkit_user_content_manager_register_script_message_handler_with_reply(
      content_manager, handler, world);
  WebKitUserScript* glue = webkit_user_script_new_for_world(
      world_source, frames, WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, world,
      nullptr, nullptr);
  webkit_user_content_manager_add_script(content_manager, glue);
  webkit_user_script_unref(glue);
  if (page_source) {
    WebKitUserScript* page = webkit_user_script_new(
        page_source, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
    webkit_user_content_manager_add_script(content_manager, page);
    webkit_user_script_unref(page);
  }
  return id;
}

void RemoveWorld(WebKitUserContentManager* content_manager, const char* handler,
                 const char* world, gulong signal_id) {
  if (signal_id)
    g_signal_handler_disconnect(content_manager, signal_id);
#if LAUFEY_GTK4
  webkit_user_content_manager_unregister_script_message_handler(content_manager,
                                                                handler, world);
#else
  webkit_user_content_manager_unregister_script_message_handler_in_world(
      content_manager, handler, world);
#endif
}

#endif

}  // namespace laufey_world_gtk
