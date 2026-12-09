// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// FedCM for WKWebView pages. See fedcm_bridge_mac.h.

#include "fedcm_bridge_mac.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#import <objc/runtime.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fedcm_bridge_js.h"
#include "laufey_bridge_origin.h"
#include "laufey_fedcm.h"
#include "script_world_mac.h"

using laufey_common::FedcmFetchDone;
using laufey_common::FedcmHttpRequest;
using laufey_common::FedcmHttpResponse;

// --- One IdP request
// ----------------------------------------------------------

// The delegate of one request's own NSURLSession: refuses redirects, caps
// the body, hands the response to the main thread exactly once.
@interface LaufeyFedcmFetch : NSObject <NSURLSessionDataDelegate>
- (instancetype)initWithMaxBytes:(size_t)maxBytes done:(FedcmFetchDone)done;
@end

@implementation LaufeyFedcmFetch {
  size_t _maxBytes;
  FedcmFetchDone _done;
  NSMutableData* _body;
  NSHTTPURLResponse* _response;
  BOOL _tooLarge;
}

- (instancetype)initWithMaxBytes:(size_t)maxBytes done:(FedcmFetchDone)done {
  if ((self = [super init])) {
    _maxBytes = maxBytes;
    _done = std::move(done);
    _body = [NSMutableData data];
  }
  return self;
}

// FedCM's fetches use redirect mode "error": the 3xx itself is the response
// (the core refuses it).
- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completionHandler {
  completionHandler(nil);
}

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:
         (void (^)(NSURLSessionResponseDisposition))completionHandler {
  if ([response isKindOfClass:[NSHTTPURLResponse class]])
    _response = (NSHTTPURLResponse*)response;
  completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveData:(NSData*)data {
  if (_tooLarge)
    return;
  if (_body.length + data.length > _maxBytes) {
    _tooLarge = YES;
    [dataTask cancel];
    return;
  }
  [_body appendData:data];
}

- (void)URLSession:(NSURLSession*)session
                    task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error {
  FedcmHttpResponse r;
  if (_tooLarge) {
    r.result = FedcmHttpResponse::Result::kTooLarge;
  } else if (error) {
    r.result = [error.domain isEqualToString:NSURLErrorDomain] &&
                       error.code == NSURLErrorTimedOut
                   ? FedcmHttpResponse::Result::kTimeout
                   : FedcmHttpResponse::Result::kNetworkError;
  } else if (!_response) {
    r.result = FedcmHttpResponse::Result::kNetworkError;
  } else {
    r.result = FedcmHttpResponse::Result::kOk;
    r.status = static_cast<int>(_response.statusCode);
    auto* headers = &r.headers;
    [_response.allHeaderFields
        enumerateKeysAndObjectsUsingBlock:^(id key, id value, BOOL*) {
          if ([key isKindOfClass:[NSString class]] &&
              [value isKindOfClass:[NSString class]]) {
            headers->emplace_back(laufey_world_mac::Utf8(key),
                                  laufey_world_mac::Utf8(value));
          }
        }];
    r.body.assign(static_cast<const char*>(_body.bytes), _body.length);
  }
  [session finishTasksAndInvalidate];
  FedcmFetchDone done = std::move(_done);
  _done = nullptr;
  if (!done)
    return;
  // The core runs on the main thread.
  dispatch_async(dispatch_get_main_queue(), ^{
    done(r);
  });
}

@end

namespace {

// The view's own data store's cookies as the core's.
std::vector<laufey_common::FedcmCookie> CookiesOf(
    NSArray<NSHTTPCookie*>* cookies) {
  std::vector<laufey_common::FedcmCookie> out;
  for (NSHTTPCookie* c in cookies) {
    laufey_common::FedcmCookie f;
    f.name = laufey_world_mac::Utf8(c.name);
    f.value = laufey_world_mac::Utf8(c.value);
    std::string domain = laufey_world_mac::Utf8(c.domain);
    // NSHTTPCookie keeps a Domain attribute's leading dot; a host-only
    // cookie's domain is its host.
    f.host_only = domain.empty() || domain[0] != '.';
    f.domain = domain;
    f.path = c.path.length ? laufey_world_mac::Utf8(c.path) : "/";
    f.secure = c.isSecure;
    if (c.expiresDate) {
      f.expires_ms =
          static_cast<int64_t>(c.expiresDate.timeIntervalSince1970 * 1000.0);
      if (f.expires_ms == 0)
        f.expires_ms = 1;  // the epoch itself: long expired
    }
    // WebKit sends a cookie cross-site unless it says Lax or Strict.
    if (@available(macOS 10.15, *))
      f.cross_site = c.sameSitePolicy == nil;
    else
      f.cross_site = true;
    out.push_back(std::move(f));
  }
  return out;
}

void StartFetch(const FedcmHttpRequest& req, const std::string& cookie,
                FedcmFetchDone done) {
  NSURL* url = [NSURL
      URLWithString:laufey_world_mac::NSFromUtf8(req.url, @"about:invalid")];
  if (!url) {
    dispatch_async(dispatch_get_main_queue(), ^{
      done(FedcmHttpResponse());
    });
    return;
  }
  NSTimeInterval timeout = req.timeout_ms / 1000.0;
  NSURLSessionConfiguration* config =
      [NSURLSessionConfiguration ephemeralSessionConfiguration];
  config.HTTPCookieStorage = nil;
  config.HTTPShouldSetCookies = NO;
  config.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
  config.URLCache = nil;
  config.URLCredentialStorage = nil;
  config.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
  config.timeoutIntervalForRequest = timeout;
  config.timeoutIntervalForResource = timeout;
  LaufeyFedcmFetch* fetch =
      [[LaufeyFedcmFetch alloc] initWithMaxBytes:req.max_body_bytes
                                            done:std::move(done)];
  NSURLSession* session = [NSURLSession sessionWithConfiguration:config
                                                        delegate:fetch
                                                   delegateQueue:nil];
  NSMutableURLRequest* request = [NSMutableURLRequest
       requestWithURL:url
          cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
      timeoutInterval:timeout];
  request.HTTPMethod = laufey_world_mac::NSFromUtf8(req.method, @"GET");
  request.HTTPShouldHandleCookies = NO;
  for (const auto& [name, value] : req.headers) {
    [request setValue:laufey_world_mac::NSFromUtf8(value, @"")
        forHTTPHeaderField:laufey_world_mac::NSFromUtf8(name, @"X-Invalid")];
  }
  if (!cookie.empty()) {
    [request setValue:laufey_world_mac::NSFromUtf8(cookie, @"")
        forHTTPHeaderField:@"Cookie"];
  }
  if (req.method == "POST") {
    request.HTTPBody = [NSData dataWithBytes:req.body.data()
                                      length:req.body.size()];
  }
  [[session dataTaskWithRequest:request] resume];
}

// The engine's FedcmHttp: the view's data store for cookies.
class MacFedcmHttp : public laufey_common::FedcmHttp {
 public:
  explicit MacFedcmHttp(WKWebsiteDataStore* store) : store_(store) {}

  void Fetch(const FedcmHttpRequest& request, FedcmFetchDone done) override {
    if (!request.credentialed) {
      StartFetch(request, "", std::move(done));
      return;
    }
    laufey_common::FedcmUrl url;
    WKHTTPCookieStore* cookies = store_.httpCookieStore;
    if (!cookies ||
        !laufey_common::ParseFedcmUrl(request.url, nullptr, true, &url)) {
      StartFetch(request, "", std::move(done));
      return;
    }
    FedcmHttpRequest copy = request;
    auto held = std::make_shared<FedcmFetchDone>(std::move(done));
    // Every cookie of the store, matched to the URL by FedcmCookieHeader (not
    // by WebKit): a Secure cookie for an http loopback IdP (an e2e fixture)
    // is therefore found, unlike WebKitGTK's per-URL lookup
    // (fedcm_bridge_linux.cc).
    [cookies getAllCookies:^(NSArray<NSHTTPCookie*>* all) {
      int64_t now =
          static_cast<int64_t>([NSDate date].timeIntervalSince1970 * 1000.0);
      std::string header =
          laufey_common::FedcmCookieHeader(CookiesOf(all), url, now);
      StartFetch(copy, header, std::move(*held));
    }];
  }

 private:
  WKWebsiteDataStore* store_;
};

laufey_common::FedcmEnv EnvFor(WKWebView* view) {
  laufey_common::FedcmEnv env;
  env.http =
      std::make_shared<MacFedcmHttp>(view.configuration.websiteDataStore);
  env.post_delayed = [](uint32_t ms, std::function<void()> task) {
    auto held = std::make_shared<std::function<void()>>(std::move(task));
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 static_cast<int64_t>(ms) *
                                     static_cast<int64_t>(NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
                     (*held)();
                   });
  };
  env.random = [] { return arc4random(); };
  env.is_public = laufey_world_mac::IsPublicSuffix;
  return env;
}

NSString* const kWorldName = @"laufey-fedcm";  // laufey_fedcm_js::kFedcmWorld

// The associated object that holds a view's bridge.
char kBridgeKey;

}  // namespace

API_AVAILABLE(macos(11.0))
@interface LaufeyFedcmBridge : NSObject <WKScriptMessageHandlerWithReply>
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

@implementation LaufeyFedcmBridge {
  std::unique_ptr<laufey_common::FedcmView> _fedcm;
  laufey_common::FedcmCaller _frame;  // the view's names
}

- (instancetype)initWithView:(WKWebView*)view
                    windowId:(uint32_t)windowId
                   webviewId:(uint32_t)webviewId
                   partition:(const char*)partition {
  if ((self = [super init])) {
    _view = view;
    _frame.window_id = windowId;
    _frame.webview_id = webviewId;
    _frame.partition = partition ? partition : "";
    _fedcm = std::make_unique<laufey_common::FedcmView>(EnvFor(view));
  }
  return self;
}

- (void)inject {
  WKWebView* view = self.view;
  if (self.injected || !view || !_fedcm)
    return;
  self.injected = YES;
  // The glue in laufey's FedCM world and the shim in the page's, both the
  // main frame only.
  laufey_world_mac::InstallWorld(
      view, self, kWorldName, @(laufey_fedcm_js::kFedcmHandler),
      @(laufey_fedcm_js::kFedcmGlueJs), YES, @(laufey_fedcm_js::kFedcmShimJs));
}

- (void)documentCommitted {
  if (_fedcm)
    _fedcm->AbortPending(laufey_common::FedcmError::kAbort,
                         "The page navigated.");
}

- (void)detach {
  if (_fedcm) {
    _fedcm->Close();
    _fedcm.reset();
  }
  WKWebView* view = self.view;
  if (self.injected && view) {
    laufey_world_mac::RemoveWorld(view, kWorldName,
                                  @(laufey_fedcm_js::kFedcmHandler));
  }
  self.injected = NO;
}

- (void)userContentController:(WKUserContentController*)controller
      didReceiveScriptMessage:(WKScriptMessage*)message
                 replyHandler:
                     (void (^)(id _Nullable reply,
                               NSString* _Nullable error))replyHandler {
  std::string refused = laufey_common::FedcmPageErrorJson(
      laufey_common::FedcmError::kNotAllowed, "the request failed");
  // The handler exists only in laufey's FedCM world, whose only script runs
  // in the main frame; these are the engine's own facts, checked anyway.
  WKFrameInfo* frame = message.frameInfo;
  WKWebView* view = self.view;
  if (!_fedcm || !view || message.webView != view || !frame ||
      !frame.isMainFrame || ![message.world.name isEqualToString:kWorldName] ||
      ![message.body isKindOfClass:[NSString class]]) {
    replyHandler(laufey_world_mac::NSFromUtf8(refused, @""), nil);
    return;
  }
  void (^handler)(id, NSString*) = [replyHandler copy];
  _fedcm->HandlePageMessage(laufey_world_mac::Utf8((NSString*)message.body),
                            laufey_world_mac::FrameOrigin(frame.securityOrigin),
                            _frame, [handler](const std::string& json) {
                              handler(laufey_world_mac::NSFromUtf8(json, @""),
                                      nil);
                            });
}

@end

namespace laufey_fedcm_mac {

namespace {

LaufeyFedcmBridge* BridgeOf(void* web_view) API_AVAILABLE(macos(11.0)) {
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
    LaufeyFedcmBridge* bridge =
        [[LaufeyFedcmBridge alloc] initWithView:view
                                       windowId:window_id
                                      webviewId:webview_id
                                      partition:partition];
    objc_setAssociatedObject(view, &kBridgeKey, bridge,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [AllBridges() addObject:bridge];
    if (laufey_common::HasFedcmHandler())
      [bridge inject];
  }
}

void Detach(void* web_view) {
  if (@available(macOS 11.0, *)) {
    LaufeyFedcmBridge* bridge = BridgeOf(web_view);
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

void SetHandler(laufey_fedcm_handler_fn handler, void* user_data) {
  laufey_common::SetFedcmHandler(handler, user_data);
  if (!handler)
    return;
  // Views attached while there was none get the scripts now (their next
  // document).
  dispatch_async(dispatch_get_main_queue(), ^{
    if (@available(macOS 11.0, *)) {
      for (LaufeyFedcmBridge* bridge in AllBridges().allObjects)
        [bridge inject];
    }
  });
}

int32_t Respond(uint64_t id, const char* answer_json) {
  return laufey_common::RespondFedcm(id, answer_json);
}

uint32_t Capabilities() {
  if (@available(macOS 11.0, *))
    return LAUFEY_FEDCM_ISOLATED;
  return LAUFEY_FEDCM_UNSUPPORTED;
}

}  // namespace laufey_fedcm_mac
