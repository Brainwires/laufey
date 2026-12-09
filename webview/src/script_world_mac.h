// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// What laufey's WKWebView page bridges (the autofill hook, FedCM, the
// WebAuthn bridge) share: a script world of their own with a reply message
// handler and its scripts, the engine's facts about a frame (its origin, the
// main frame's committed document) and the Public Suffix List WebKit uses.
// Objective-C++ only. Main thread only, unless said otherwise.

#ifndef LAUFEY_SCRIPT_WORLD_MAC_H_
#define LAUFEY_SCRIPT_WORLD_MAC_H_

#import <Foundation/Foundation.h>
#import <WebKit/WebKit.h>

#include <string>

namespace laufey_world_mac {

std::string Utf8(NSString* s);
// `s` as an NSString, `fallback` when it isn't valid UTF-8.
NSString* NSFromUtf8(const std::string& s, NSString* fallback);

// The HTML serialization of a frame's security origin ("null" when opaque).
// WebKit reports a scheme's default port as 0, and an opaque origin with no
// protocol.
std::string FrameOrigin(WKSecurityOrigin* origin);

// The origin of the document the view's main frame shows (its URL's), or ""
// without one.
std::string CommittedOrigin(WKWebView* view);

// The Public Suffix List WebKit itself uses (CFNetwork's
// _CFHostIsDomainTopLevel, looked up at run time; without it every domain
// counts as one). Any single label is a public suffix (the list's "*" rule).
// Any thread.
bool IsPublicSuffix(const std::string& domain);

// Registers `handler` as the reply message handler `handler_name` in the
// content world `world_name`, and adds `world_source` to that world at
// document start (the main frame only, or every frame), plus `page_source`
// (nil: none) to the page world at document start, main frame only.
void InstallWorld(WKWebView* view, id<WKScriptMessageHandlerWithReply> handler,
                  NSString* world_name, NSString* handler_name,
                  NSString* world_source, BOOL world_main_frame_only,
                  NSString* page_source) API_AVAILABLE(macos(11.0));

// Removes the handler InstallWorld registered (scripts stay until the
// controller's owner goes; they find no handler and do nothing).
void RemoveWorld(WKWebView* view, NSString* world_name, NSString* handler_name)
    API_AVAILABLE(macos(11.0));

}  // namespace laufey_world_mac

#endif  // LAUFEY_SCRIPT_WORLD_MAC_H_
