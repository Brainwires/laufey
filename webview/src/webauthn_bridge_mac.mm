// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The WebAuthn provider hook for WKWebView pages. See webauthn_bridge_mac.h.

#include "webauthn_bridge_mac.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#import <objc/runtime.h>

#include <dlfcn.h>

#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "laufey_bridge_origin.h"
#include "laufey_passkey.h"
#include "laufey_webauthn_bridge.h"
#include "laufey_webauthn_provider.h"
#include "laufey_webauthn_session.h"
#include "webauthn_bridge_js.h"

namespace {

using laufey_common::WebAuthnDomError;

NSString* const kWorldName = @"laufey-webauthn";

// The associated object that holds a view's bridge.
char kBridgeKey;

std::string Utf8(NSString* s) {
  const char* utf8 = s.UTF8String;
  return utf8 ? std::string(utf8) : std::string();
}

NSString* NS(const std::string& s) {
  NSString* out = [[NSString alloc] initWithBytes:s.data()
                                           length:s.size()
                                         encoding:NSUTF8StringEncoding];
  return out ?: @"";
}

// The HTML serialization of a frame's security origin. WebKit reports a
// scheme's default port as 0, and an opaque origin with no protocol.
std::string OriginOf(WKSecurityOrigin* origin) {
  if (!origin || origin.protocol.length == 0)
    return laufey_common::kOpaqueOrigin;
  return laufey_common::SerializeOrigin(
      Utf8(origin.protocol), Utf8(origin.host),
      origin.port > 0 ? static_cast<int>(origin.port) : -1);
}

// The Public Suffix List WebKit itself uses (CFNetwork's
// _CFHostIsDomainTopLevel, looked up at run time; without it every domain
// counts as one, so only the document's own host can be the RP ID). Any
// single label is a public suffix (the list's "*" rule).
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

// --- The fallthrough: AuthenticationServices
// --------------------------------

struct FallthroughTicket {
  bool create = false;
  std::string rp_id;
  std::string client_data_json;
  std::function<void(const std::string&)> done;
};

// The ceremony's envelope, exactly once (any thread).
void OnFallthroughEnvelope(void* user_data, const char* envelope) {
  std::unique_ptr<FallthroughTicket> t(
      static_cast<FallthroughTicket*>(user_data));
  // AuthenticationServices serializes clientDataJSON itself.
  t->done(laufey_common::WebAuthnPageResponseFromOsEnvelope(
      t->create, envelope ? envelope : "", t->rp_id, t->client_data_json,
      true));
}

std::function<void()> StartFallthrough(
    NSWindow* window, const laufey_common::WebAuthnFallthrough& f,
    std::function<void(const std::string&)> done) {
  auto* ticket = new FallthroughTicket{f.create, f.rp_id, f.client_data_json,
                                       std::move(done)};
  auto ceremony = laufey_common::PasskeyBeginForWebAuthnBridge(
      f.create ? LAUFEY_PASSKEY_CREATE : LAUFEY_PASSKEY_GET,
      f.public_key_json.c_str(), OnFallthroughEnvelope, ticket,
      laufey_common::WebAuthnRpIdResolver(f.host, IsPublicSuffix));
  // Refused up front (busy, say): the ticket has the answer and is gone.
  if (!ceremony)
    return nullptr;
  std::weak_ptr<laufey_common::PasskeyCeremony> weak = ceremony;
  laufey_common::PasskeyStartMacForWebAuthnBridge(
      ceremony, f.origin, f.timeout_ms, (__bridge void*)window);
  return [weak] {
    if (auto c = weak.lock())
      c->Abort(laufey_common::kPasskeyCancelled, "the request ended");
  };
}

}  // namespace

API_AVAILABLE(macos(11.0))
@interface LaufeyWebAuthnBridge : NSObject <WKScriptMessageHandlerWithReply>
@property(nonatomic, weak) WKWebView* view;
@property(nonatomic, assign) BOOL injected;
- (instancetype)initWithView:(WKWebView*)view
                    windowId:(uint32_t)windowId
                   webviewId:(uint32_t)webviewId;
- (void)inject;
- (void)documentChanging;
- (void)detach;
@end

static NSHashTable* AllBridges() {
  static NSHashTable* table = [NSHashTable weakObjectsHashTable];
  return table;
}

@implementation LaufeyWebAuthnBridge {
  std::shared_ptr<laufey_common::WebAuthnSession> _session;
}

- (instancetype)initWithView:(WKWebView*)view
                    windowId:(uint32_t)windowId
                   webviewId:(uint32_t)webviewId {
  if ((self = [super init])) {
    _view = view;
    __weak WKWebView* weak_view = view;
    laufey_common::WebAuthnSessionHost host;
    host.post = [](std::function<void()> task) {
      dispatch_async(dispatch_get_main_queue(), ^{
        task();
      });
    };
    host.start_timer = [](uint32_t ms, std::function<void()> fire) {
      auto cancelled = std::make_shared<bool>(false);
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                   static_cast<int64_t>(ms) * NSEC_PER_MSEC),
                     dispatch_get_main_queue(), ^{
                       if (!*cancelled)
                         fire();
                     });
      return std::function<void()>([cancelled] { *cancelled = true; });
    };
    host.is_public = IsPublicSuffix;
    host.fallthrough = [weak_view](
                           const laufey_common::WebAuthnFallthrough& f,
                           std::function<void(const std::string&)> done) {
      WKWebView* v = weak_view;
      return StartFallthrough(v.window, f, std::move(done));
    };
    // The OS platform authenticator answers any RP only for a browser.
    host.fallthrough_platform = laufey_common::PasskeyMacBridgeAnyOrigin() &&
                                (laufey_common::PasskeyCapabilitiesMac() &
                                 LAUFEY_PASSKEY_PLATFORM_AUTHENTICATOR);
    _session = laufey_common::WebAuthnSession::Create(std::move(host), windowId,
                                                      webviewId);
  }
  return self;
}

- (void)inject {
  WKWebView* view = self.view;
  if (self.injected || !view || !_session)
    return;
  self.injected = YES;
  WKUserContentController* ucc = view.configuration.userContentController;
  WKContentWorld* world = [WKContentWorld worldWithName:kWorldName];
  [ucc addScriptMessageHandlerWithReply:self
                           contentWorld:world
                                   name:@(laufey_webauthn_gtk::
                                              kWebAuthnHandler)];
  // The glue: the bridge's own world, the main frame only.
  [ucc addUserScript:
           [[WKUserScript alloc]
                 initWithSource:@(laufey_webauthn_gtk::kWebAuthnGlueJs)
                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
               forMainFrameOnly:YES
                 inContentWorld:world]];
  // The page's navigator.credentials: the page world, the main frame only.
  [ucc addUserScript:
           [[WKUserScript alloc]
                 initWithSource:@(laufey_webauthn_gtk::kWebAuthnShimJs)
                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
               forMainFrameOnly:YES
                 inContentWorld:[WKContentWorld pageWorld]]];
}

- (void)documentChanging {
  if (_session)
    _session->DocumentChanging("the page is navigating");
}

- (void)detach {
  if (_session) {
    _session->Close();
    _session.reset();
  }
  WKWebView* view = self.view;
  if (self.injected && view) {
    [view.configuration.userContentController
        removeScriptMessageHandlerForName:
            @(laufey_webauthn_gtk::kWebAuthnHandler)
                             contentWorld:[WKContentWorld
                                              worldWithName:kWorldName]];
  }
  self.injected = NO;
}

- (void)userContentController:(WKUserContentController*)controller
      didReceiveScriptMessage:(WKScriptMessage*)message
                 replyHandler:
                     (void (^)(id _Nullable reply,
                               NSString* _Nullable error))replyHandler {
  std::string failed = laufey_common::WebAuthnPageErrorJson(
      WebAuthnDomError::kNotAllowed, "the request failed");
  // The handler exists only in the bridge's world, whose only script runs in
  // the main frame; these are the engine's own facts, checked anyway.
  WKFrameInfo* frame = message.frameInfo;
  WKWebView* view = self.view;
  if (!_session || !view || message.webView != view || !frame ||
      !frame.isMainFrame || ![message.world.name isEqualToString:kWorldName] ||
      ![message.body isKindOfClass:[NSString class]]) {
    replyHandler(NS(failed), nil);
    return;
  }
  std::string text = Utf8((NSString*)message.body);
  if (text.empty()) {
    replyHandler(NS(failed), nil);
    return;
  }
  _session->HandleMessage(
      text, OriginOf(frame.securityOrigin),
      [replyHandler](const std::string& json) { replyHandler(NS(json), nil); });
}

@end

namespace laufey_webauthn_mac {

namespace {

LaufeyWebAuthnBridge* BridgeOf(void* web_view) API_AVAILABLE(macos(11.0)) {
  WKWebView* view = (__bridge WKWebView*)web_view;
  return view ? objc_getAssociatedObject(view, &kBridgeKey) : nil;
}

}  // namespace

void Attach(void* web_view, uint32_t window_id, uint32_t webview_id) {
  if (@available(macOS 11.0, *)) {
    WKWebView* view = (__bridge WKWebView*)web_view;
    if (!view || BridgeOf(web_view))
      return;
    LaufeyWebAuthnBridge* bridge =
        [[LaufeyWebAuthnBridge alloc] initWithView:view
                                          windowId:window_id
                                         webviewId:webview_id];
    objc_setAssociatedObject(view, &kBridgeKey, bridge,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [AllBridges() addObject:bridge];
    if (laufey_common::HasWebAuthnProvider())
      [bridge inject];
  }
}

void Detach(void* web_view) {
  if (@available(macOS 11.0, *)) {
    LaufeyWebAuthnBridge* bridge = BridgeOf(web_view);
    if (!bridge)
      return;
    [bridge detach];
    [AllBridges() removeObject:bridge];
    objc_setAssociatedObject((__bridge WKWebView*)web_view, &kBridgeKey, nil,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  }
}

void DocumentChanging(void* web_view) {
  if (@available(macOS 11.0, *)) {
    [BridgeOf(web_view) documentChanging];
  }
}

void SetProvider(laufey_webauthn_provider_fn handler, void* user_data,
                 uint32_t flags) {
  laufey_common::SetWebAuthnProvider(handler, user_data, flags);
  if (!handler)
    return;
  // Views attached while there was none get the scripts now (their next
  // document).
  dispatch_async(dispatch_get_main_queue(), ^{
    if (@available(macOS 11.0, *)) {
      for (LaufeyWebAuthnBridge* bridge in AllBridges().allObjects)
        [bridge inject];
    }
  });
}

int32_t Respond(uint64_t id, const char* response_json) {
  return laufey_common::RespondWebAuthnProvider(id, response_json);
}

uint32_t Capabilities() {
  if (@available(macOS 11.0, *))
    return LAUFEY_WEBVIEW_CAP_WEBAUTHN_PROVIDER;
  return 0;
}

}  // namespace laufey_webauthn_mac
