// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// What laufey's WebKitGTK page bridges (the autofill hook, FedCM, the
// WebAuthn bridge) share: a script world of their own with a reply message
// handler and its scripts, a message's reply answered exactly once, the
// origin the top frame committed and the Public Suffix List. GTK thread
// only, unless said otherwise.

#ifndef LAUFEY_SCRIPT_WORLD_LINUX_H_
#define LAUFEY_SCRIPT_WORLD_LINUX_H_

#include "laufey_gtk.h"
#if LAUFEY_GTK4
#include <webkit/webkit.h>
#else
#include <webkit2/webkit2.h>
#endif

#include <string>

namespace laufey_world_gtk {

// Whether `domain` is a public suffix: libsoup's list, plus its "*" rule
// (any single label, an unknown TLD, "localhost"). Any thread.
bool IsPublicSuffix(const char* domain);

// The origin of the document the view's top frame shows (its URI's), or
// "null" without one. Read it at WEBKIT_LOAD_COMMITTED: before that the URI
// may already name a pending navigation's target.
std::string CommittedOrigin(WebKitWebView* view);

#if WEBKIT_CHECK_VERSION(2, 40, 0)

// Answers `reply` with the string `text` now.
void ReplyNow(WebKitScriptMessageReply* reply, JSCContext* context,
              const std::string& text);

// A message's reply kept for later: answered exactly once on the GTK thread,
// with `fallback` if it is dropped unanswered.
class ScriptReply {
 public:
  ScriptReply(WebKitScriptMessageReply* reply, JSCContext* context,
              std::string fallback);
  ~ScriptReply();
  ScriptReply(const ScriptReply&) = delete;
  ScriptReply& operator=(const ScriptReply&) = delete;
  void Send(const std::string& text);

 private:
  WebKitScriptMessageReply* reply_;  // ref'd
  JSCContext* context_;              // ref'd
  std::string fallback_;
  bool done_ = false;
};

// Connects `on_message` (a script-message-with-reply-received handler) for
// `handler`, registers the handler in `world` and adds `world_source` to
// that world at document start (`frames`), plus `page_source` (nullptr:
// none) to the page's world at document start in the top frame. Returns the
// signal handler id for RemoveWorld.
gulong InstallWorld(WebKitUserContentManager* content_manager,
                    const char* handler, const char* world,
                    const char* world_source,
                    WebKitUserContentInjectedFrames frames,
                    const char* page_source, GCallback on_message,
                    gpointer data);

// Undoes InstallWorld's handler (its scripts stay, finding no handler).
void RemoveWorld(WebKitUserContentManager* content_manager, const char* handler,
                 const char* world, gulong signal_id);

#endif

}  // namespace laufey_world_gtk

#endif  // LAUFEY_SCRIPT_WORLD_LINUX_H_
