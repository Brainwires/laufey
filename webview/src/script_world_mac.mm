// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The WKWebView page bridges' shared plumbing. See script_world_mac.h.

#include "script_world_mac.h"

#include <dlfcn.h>

#include "laufey_bridge_origin.h"

namespace laufey_world_mac {

std::string Utf8(NSString* s) {
  const char* utf8 = s.UTF8String;
  return utf8 ? std::string(utf8) : std::string();
}

NSString* NSFromUtf8(const std::string& s, NSString* fallback) {
  NSString* out = [[NSString alloc] initWithBytes:s.data()
                                           length:s.size()
                                         encoding:NSUTF8StringEncoding];
  return out ?: fallback;
}

std::string FrameOrigin(WKSecurityOrigin* origin) {
  if (!origin || origin.protocol.length == 0)
    return laufey_common::kOpaqueOrigin;
  return laufey_common::SerializeOrigin(
      Utf8(origin.protocol), Utf8(origin.host),
      origin.port > 0 ? static_cast<int>(origin.port) : -1);
}

std::string CommittedOrigin(WKWebView* view) {
  NSString* url = view.URL.absoluteString;
  return url ? laufey_common::OriginOfUrl(Utf8(url)) : std::string();
}

bool IsPublicSuffix(const std::string& domain) {
  using TopLevelFn = Boolean (*)(CFStringRef);
  static TopLevelFn top_level = reinterpret_cast<TopLevelFn>(
      dlsym(RTLD_DEFAULT, "_CFHostIsDomainTopLevel"));
  if (domain.empty() || domain.find('.') == std::string::npos || !top_level)
    return true;
  CFStringRef cf = CFStringCreateWithBytes(
      kCFAllocatorDefault, reinterpret_cast<const UInt8*>(domain.data()),
      static_cast<CFIndex>(domain.size()), kCFStringEncodingUTF8, false);
  if (!cf)
    return true;
  bool result = top_level(cf);
  CFRelease(cf);
  return result;
}

void InstallWorld(WKWebView* view, id<WKScriptMessageHandlerWithReply> handler,
                  NSString* world_name, NSString* handler_name,
                  NSString* world_source, BOOL world_main_frame_only,
                  NSString* page_source) {
  WKUserContentController* ucc = view.configuration.userContentController;
  WKContentWorld* world = [WKContentWorld worldWithName:world_name];
  [ucc addScriptMessageHandlerWithReply:handler
                           contentWorld:world
                                   name:handler_name];
  [ucc addUserScript:
           [[WKUserScript alloc]
                 initWithSource:world_source
                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
               forMainFrameOnly:world_main_frame_only
                 inContentWorld:world]];
  if (page_source) {
    [ucc addUserScript:
             [[WKUserScript alloc]
                   initWithSource:page_source
                    injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                 forMainFrameOnly:YES
                   inContentWorld:[WKContentWorld pageWorld]]];
  }
}

void RemoveWorld(WKWebView* view, NSString* world_name,
                 NSString* handler_name) {
  [view.configuration.userContentController
      removeScriptMessageHandlerForName:handler_name
                           contentWorld:[WKContentWorld
                                            worldWithName:world_name]];
}

}  // namespace laufey_world_mac
