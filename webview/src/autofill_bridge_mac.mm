// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The autofill hook for WKWebView pages. See autofill_bridge_mac.h.

#include "autofill_bridge_mac.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#import <objc/runtime.h>

#include <memory>
#include <string>
#include <utility>

#include "autofill_bridge_js.h"
#include "laufey_autofill.h"
#include "laufey_bridge_origin.h"

namespace {

// laufey_autofill::kAutofillWorld and kAutofillHandler.
NSString* const kWorldName = @"laufey-autofill";
NSString* const kHandlerName = @"laufeyAutofill";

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
  return out ?: @"null";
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

}  // namespace

API_AVAILABLE(macos(11.0))
@interface LaufeyAutofillBridge : NSObject <WKScriptMessageHandlerWithReply>
@property(nonatomic, weak) WKWebView* view;
@property(nonatomic, assign) BOOL injected;
- (instancetype)initWithView:(WKWebView*)view
                    windowId:(uint32_t)windowId
                   webviewId:(uint32_t)webviewId
                   partition:(const char*)partition;
- (void)inject;
- (void)documentCommitted;
- (void)detach;
@end

static NSHashTable* AllBridges() {
  static NSHashTable* table = [NSHashTable weakObjectsHashTable];
  return table;
}

@implementation LaufeyAutofillBridge {
  uint32_t _windowId;
  uint32_t _webviewId;
  bool _hasPartition;
  std::string _partition;
  uint64_t _owner;
  // The origin of the document the main frame committed ("" before one).
  std::string _committed;
}

- (instancetype)initWithView:(WKWebView*)view
                    windowId:(uint32_t)windowId
                   webviewId:(uint32_t)webviewId
                   partition:(const char*)partition {
  if ((self = [super init])) {
    _view = view;
    _windowId = windowId;
    _webviewId = webviewId;
    _hasPartition = partition != nullptr;
    _partition = partition ? partition : "";
    _owner = laufey_common::NewAutofillOwner();
  }
  return self;
}

- (void)inject {
  WKWebView* view = self.view;
  if (self.injected || !view)
    return;
  self.injected = YES;
  WKUserContentController* ucc = view.configuration.userContentController;
  WKContentWorld* world = [WKContentWorld worldWithName:kWorldName];
  [ucc addScriptMessageHandlerWithReply:self
                           contentWorld:world
                                   name:kHandlerName];
  // The hook's own world, every frame; WebKit names each message's frame,
  // so cross-origin frames run it too.
  NSString* source =
      [@(laufey_autofill::kAutofillJs) stringByAppendingString:@"(true);"];
  [ucc addUserScript:
           [[WKUserScript alloc]
                 initWithSource:source
                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
               forMainFrameOnly:NO
                 inContentWorld:world]];
}

- (void)documentCommitted {
  laufey_common::WithdrawAutofillEvents(_owner);
  WKWebView* view = self.view;
  NSString* url = view.URL.absoluteString;
  _committed = url ? laufey_common::OriginOfUrl(Utf8(url)) : std::string();
}

- (void)detach {
  laufey_common::WithdrawAutofillEvents(_owner);
  _committed.clear();
  WKWebView* view = self.view;
  if (self.injected && view) {
    [view.configuration.userContentController
        removeScriptMessageHandlerForName:kHandlerName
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
  // The handler exists only in the hook's world, whose only script is
  // laufey's; these are the engine's own facts, checked anyway.
  WKFrameInfo* frame = message.frameInfo;
  WKWebView* view = self.view;
  if (!view || message.webView != view || !frame ||
      ![message.world.name isEqualToString:kWorldName] ||
      ![message.body isKindOfClass:[NSString class]] ||
      !laufey_common::HasAutofillHandler()) {
    replyHandler(@"null", nil);
    return;
  }
  laufey_common::AutofillMessage msg;
  std::string why;
  if (!laufey_common::ParseAutofillMessage(Utf8((NSString*)message.body), &msg,
                                           &why)) {
    laufey_common::AutofillTrace(why.c_str());
    replyHandler(@"null", nil);
    return;
  }
  laufey_common::AutofillSource source;
  source.window_id = _windowId;
  source.webview_id = _webviewId;
  source.has_partition = _hasPartition;
  source.partition = _partition;
  source.origin = OriginOf(frame.securityOrigin);
  // The script's own origin must be the engine's: an opaque document, or
  // one the script misreads, is refused.
  if (source.origin == laufey_common::kOpaqueOrigin ||
      source.origin != msg.origin) {
    laufey_common::AutofillTrace("a frame's origin is opaque or not its own");
    replyHandler(@"null", nil);
    return;
  }
  if (frame.isMainFrame) {
    source.top_origin = source.origin;
    source.same_origin_with_ancestors = true;
  } else {
    if (_committed.empty() || _committed == laufey_common::kOpaqueOrigin) {
      laufey_common::AutofillTrace("a sub-frame of an unknown top document");
      replyHandler(@"null", nil);
      return;
    }
    source.top_origin = _committed;
    source.same_origin_with_ancestors =
        source.origin == _committed && msg.same_origin_with_ancestors;
  }
  // The reply handler, exactly once: the answer, or null when the event is
  // dropped or wants none. WebKit drops it once the document is gone.
  auto reply = std::make_shared<bool>(false);
  void (^handler)(id, NSString*) = [replyHandler copy];
  uint64_t id = laufey_common::DeliverAutofillEvent(
      _owner, source, msg, [handler, reply](const std::string* page) {
        NSString* text = page ? NS(*page) : @"null";
        dispatch_async(dispatch_get_main_queue(), ^{
          if (*reply)
            return;
          *reply = true;
          handler(text, nil);
        });
      });
  if (id == 0)
    replyHandler(@"null", nil);  // no handler any more: nothing delivered
}

@end

namespace laufey_autofill_mac {

namespace {

LaufeyAutofillBridge* BridgeOf(void* web_view) API_AVAILABLE(macos(11.0)) {
  WKWebView* view = (__bridge WKWebView*)web_view;
  return view ? objc_getAssociatedObject(view, &kBridgeKey) : nil;
}

}  // namespace

void Attach(void* web_view, uint32_t window_id, uint32_t webview_id,
            const char* partition) {
  if (@available(macOS 11.0, *)) {
    WKWebView* view = (__bridge WKWebView*)web_view;
    if (!view || BridgeOf(web_view))
      return;
    LaufeyAutofillBridge* bridge =
        [[LaufeyAutofillBridge alloc] initWithView:view
                                          windowId:window_id
                                         webviewId:webview_id
                                         partition:partition];
    objc_setAssociatedObject(view, &kBridgeKey, bridge,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [AllBridges() addObject:bridge];
    if (laufey_common::HasAutofillHandler())
      [bridge inject];
  }
}

void Detach(void* web_view) {
  if (@available(macOS 11.0, *)) {
    LaufeyAutofillBridge* bridge = BridgeOf(web_view);
    if (!bridge)
      return;
    [bridge detach];
    [AllBridges() removeObject:bridge];
    objc_setAssociatedObject((__bridge WKWebView*)web_view, &kBridgeKey, nil,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  }
}

void DocumentCommitted(void* web_view) {
  if (@available(macOS 11.0, *)) {
    [BridgeOf(web_view) documentCommitted];
  }
}

void SetHandler(laufey_autofill_fn handler, void* user_data) {
  laufey_common::SetAutofillHandler(handler, user_data);
  if (!handler)
    return;
  // Views attached while there was none get the script now (their next
  // document).
  dispatch_async(dispatch_get_main_queue(), ^{
    if (@available(macOS 11.0, *)) {
      for (LaufeyAutofillBridge* bridge in AllBridges().allObjects)
        [bridge inject];
    }
  });
}

int32_t Respond(uint64_t id, const char* answer_json) {
  return laufey_common::RespondAutofill(id, answer_json);
}

uint32_t Capabilities() {
  if (@available(macOS 11.0, *)) {
    return LAUFEY_AUTOFILL_CAP_ISOLATED_WORLD |
           LAUFEY_AUTOFILL_CAP_SAME_ORIGIN_FRAMES |
           LAUFEY_AUTOFILL_CAP_CROSS_ORIGIN_FRAMES;
  }
  return 0;
}

}  // namespace laufey_autofill_mac
