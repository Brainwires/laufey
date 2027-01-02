// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// Child web views on WKWebView (API 58); see child_webview_mac.h and
// docs/webviews.md.
//
// Each view is its own WKWebView with a fresh WKWebViewConfiguration: no
// "laufey" script message handler, no init script, no custom-scheme
// handlers, and a website data store of its own (a persistent store per
// partition name on macOS 14+, else a non-persistent one per name), never
// the default store the app's page uses. It is a subview of the window's
// page WKWebView, so it draws above the page and moves with the window; the
// window's navigation guard and will-navigate handler belong to the page
// view's delegate and never see it.
//
// Page-world scripts (WebKit tells the embedder neither): the console shim,
// the context-menu listener ("contextMenu"; it calls preventDefault under
// "app") and, unless both are allowed, the clipboard shim ("clipboardRead" /
// "clipboardWrite"). The page can see, fake or get around them; see
// docs/webviews.md. Find counts matches over document.body.innerText in a
// content world of its own (WebKit's find answers only found / not found).
//
// Keys (LaufeyChildWebView): while the view is the first responder, a key
// event goes to the "forwardKeys" entries marked '!' first, then to the app's
// main menu (performKeyEquivalent:), then to the other "forwardKeys", then to
// the page. A forwarded keydown's keyup is taken by a local keyUp monitor
// (AppKit sends no keyUp: while Command is down, and the focus may have moved
// by then), or released when the view loses the focus or the app is
// deactivated. A keydown the page did not handle comes
// back from WebKit as the same NSEvent, re-sent through NSApp (WebViewImpl::
// doneWithKeyEvent); seeing it a second time is how an unhandled key is told.
// A left mouse-down makes the view the first responder (FOCUS) before WebKit
// gets the click, and acceptsFirstMouse: lets the click through to the page
// in an inactive window. Hiding a focused view (and BLUR) makes the page view
// the first responder: FOCUS false with its "reason", and no activation.
//
// Content blocking (API 66): each rule list is compiled by
// WKContentRuleListStore (a store under the app data directory, else the
// default one) from the JSON laufey validated, and a view's
// WKUserContentController holds the WKContentRuleLists ContentRules assigns
// it (ApplyContentRules swaps them when an assignment or a list changes). A
// view with allowed sites holds variants of its lists, compiled on demand:
// the JSON with a trailing if-domain "ignore-previous-rules" on those sites
// (ContentRulesWithAllowedSites). No blocked count: WebKit tells the
// embedder nothing per blocked request (public API).
//
// Evaluate runs WebViewEvalScript through callAsyncJavaScript in a content
// world of its own. A page whose CSP refuses eval (it does in every world)
// answers eval_blocked before anything ran; the script then runs through
// evaluateJavaScript:inFrame:inContentWorld:, which no page CSP restricts
// and which returns a classic script's completion value (not awaited).

#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>
#import <MediaPlayer/MediaPlayer.h>
#import <Security/Security.h>
#import <WebKit/WebKit.h>
#import <libproc.h>
#import <mach/mach_time.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <signal.h>

#include "child_webview_mac.h"
#include "autofill_bridge_mac.h"
#include "fedcm_bridge_mac.h"
#include "webauthn_bridge_mac.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "laufey_backend_common.h"
#include "laufey_content_rules.h"
#include "laufey_downloads.h"
#include "laufey_launch_config.h"
#include "laufey_navigation_guard.h"
#include "laufey_passkey.h"
#include "laufey_webview_clear.h"
#include "laufey_window.h"

using laufey_common::WebViewOptions;
using laufey_common::WebViewSinks;

@class LaufeyChildWebViewDelegate;

@interface LaufeyChildWebView : WKWebView
@property(nonatomic, assign) uint32_t laufeyViewId;
// The last keydown seen (WebKit re-sends an unhandled one as this object)
// and whether it was reported as unhandled.
@property(nonatomic, strong) NSEvent* laufeyKeyEvent;
@property(nonatomic, assign) BOOL laufeyKeyReported;
@end

namespace {

struct ChildView {
  uint32_t id = 0;
  uint32_t window_id = 0;
  LaufeyChildWebView* view = nil;
  LaufeyChildWebViewDelegate* delegate = nil;
  WebViewOptions options;
  const char* load = "complete";
  laufey_common::WebViewBounds bounds;
  bool visible = true;
  bool focused = false;
  // Why laufey is moving the focus out of the view (kWebViewFocusHidden /
  // kWebViewFocusBlur), for the FOCUS event that follows; else nullptr.
  const char* focus_reason = nullptr;
  // Forwarded keydowns whose keyup goes to the app too.
  laufey_common::WebViewHeldKeys held_keys;
  // The last URL event, so the KVO bursts of a navigation send it once.
  std::string sent_url;
  bool sent_back = false;
  bool sent_forward = false;
  bool url_flush_pending = false;
  // Console events this second (a page can't flood the embedder).
  int64_t console_second = 0;
  int console_count = 0;
  int64_t context_second = 0;
  int context_count = 0;
  // Find: the last text (repeating it moves on), the active match as
  // counted here, and a generation stop_find bumps so late answers drop.
  std::string find_text;
  bool find_match_case = false;
  int find_active = 0;
  uint64_t find_gen = 0;
  // Content blocking (API 66): the lists the view's user content controller
  // holds, as RuleLists() names with the generation they were added at
  // ("" for none), so an unchanged view is left alone.
  std::string content_rules;
  // API 69 state.
  std::string allowed_file_root;
  bool inspectable = false;
  bool terminating = false;
  bool responsive = true;
  bool heartbeat_in_flight = false;
  int missed_heartbeats = 0;
  NSTimer* heartbeat_timer = nil;
  bool cert_bypassed = false;
  std::vector<std::string> last_cert_errors;
  bool gpc_applied = false;
  WKUserScript* gpc_script = nil;
  // API 71 Wave 2: media / PiP / Now Playing state.
  bool media_playing = false;
  bool media_audible = false;
  bool media_muted = false;
  bool media_pip = false;
  std::string media_title;
  std::string media_artist;
  std::string media_artwork;
  std::string last_media_json;
  // API 72 state: tab suspension & PID CPU delta sampling.
  bool suspended = false;
  uint32_t last_cpu_pid = 0;
  uint64_t last_cpu_ns = 0;
  std::chrono::steady_clock::time_point last_cpu_wall;
  bool has_cpu_sample = false;
  double last_cpu_percent = 0.0;
  // HTML5 element fullscreen state (WKWebView.fullscreenState on macOS 13+).
  bool in_element_fullscreen = false;
  bool observing_fullscreen_state = false;
};

void ClearNowPlayingIfOwned(uint32_t view_id);

struct PartitionPrivacyState {
  bool block_third_party_cookies = false;
  bool global_privacy_control = false;
};

std::map<std::string, PartitionPrivacyState>& PartitionPrivacy() {
  static auto* m = new std::map<std::string, PartitionPrivacyState>();
  return *m;
}

WKContentRuleList* __strong& Internal3pCookiesRuleList() {
  static WKContentRuleList* list = nil;
  return list;
}

std::string Utf8(NSString* s);
NSString* NS(const std::string& s);
void EmitMediaStateIfChanged(ChildView* v, bool force = false);
void UpdateNowPlayingForActiveView();
void AttachExtensionControllerToConfig(WKWebViewConfiguration* config,
                                       const std::string& partition);
void NotifyExtensionTabOpened(uint32_t view_id, const std::string& partition);
void NotifyExtensionTabClosed(uint32_t view_id, const std::string& partition);

bool EffectiveBlock3pCookies(const ChildView& v) {
  if (v.options.has_block_third_party_cookies)
    return v.options.block_third_party_cookies;
  auto it = PartitionPrivacy().find(v.options.partition);
  return it != PartitionPrivacy().end() && it->second.block_third_party_cookies;
}

bool EffectiveGpc(const ChildView& v) {
  if (v.options.has_global_privacy_control)
    return v.options.global_privacy_control;
  auto it = PartitionPrivacy().find(v.options.partition);
  return it != PartitionPrivacy().end() && it->second.global_privacy_control;
}

struct PendingCertError {
  uint64_t id = 0;
  uint32_t view_id = 0;
  SecTrustRef trust = nullptr;
  void (^completion)(NSURLSessionAuthChallengeDisposition,
                     NSURLCredential*) = nil;
};

std::map<uint64_t, PendingCertError>& PendingCertErrors() {
  static auto* m = new std::map<uint64_t, PendingCertError>();
  return *m;
}

uint64_t NextCertErrorId() {
  static uint64_t next = 1;
  return next++;
}

size_t CountPendingCertErrorsForView(uint32_t view_id) {
  size_t n = 0;
  for (const auto& [_, p] : PendingCertErrors()) {
    if (p.view_id == view_id)
      ++n;
  }
  return n;
}

void CancelPendingCertErrorsOfView(uint32_t view_id) {
  std::vector<PendingCertError> to_cancel;
  auto& m = PendingCertErrors();
  for (auto it = m.begin(); it != m.end();) {
    if (it->second.view_id == view_id) {
      to_cancel.push_back(std::move(it->second));
      it = m.erase(it);
    } else {
      ++it;
    }
  }
  for (auto& p : to_cancel) {
    if (p.completion)
      p.completion(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
    if (p.trust)
      CFRelease(p.trust);
    WebViewSinks::Instance().Emit(view_id, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
                                  laufey_common::WebViewCertErrorJson(
                                      p.id, "cancelled", "", "", true, {}, {}));
  }
}

std::vector<std::string> ExtractTrustChainB64(SecTrustRef trust) {
  std::vector<std::string> out;
  if (!trust)
    return out;
  if (@available(macOS 12.0, *)) {
    CFArrayRef chain = SecTrustCopyCertificateChain(trust);
    if (chain) {
      CFIndex count = CFArrayGetCount(chain);
      for (CFIndex i = 0; i < count; ++i) {
        SecCertificateRef cert =
            (SecCertificateRef)CFArrayGetValueAtIndex(chain, i);
        if (!cert)
          continue;
        CFDataRef der = SecCertificateCopyData(cert);
        if (der) {
          out.push_back(laufey_common::WebViewBase64Encode(
              CFDataGetBytePtr(der),
              static_cast<size_t>(CFDataGetLength(der))));
          CFRelease(der);
        }
      }
      CFRelease(chain);
    }
  } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CFIndex count = SecTrustGetCertificateCount(trust);
    for (CFIndex i = 0; i < count; ++i) {
      SecCertificateRef cert = SecTrustGetCertificateAtIndex(trust, i);
      if (!cert)
        continue;
      CFDataRef der = SecCertificateCopyData(cert);
      if (der) {
        out.push_back(laufey_common::WebViewBase64Encode(
            CFDataGetBytePtr(der), static_cast<size_t>(CFDataGetLength(der))));
        CFRelease(der);
      }
    }
#pragma clang diagnostic pop
  }
  return out;
}

std::vector<std::string> ClassifyTrustError(CFErrorRef cf_err) {
  std::vector<std::string> errs;
  if (!cf_err)
    return errs;
  CFIndex code = CFErrorGetCode(cf_err);
  NSString* desc =
      ((__bridge NSError*)cf_err).localizedDescription.lowercaseString ?: @"";
  if ([desc containsString:@"expired"] || code == errSecCertificateExpired)
    errs.push_back("expired");
  if ([desc containsString:@"not yet valid"] ||
      code == errSecCertificateNotValidYet)
    errs.push_back("not-yet-valid");
  if ([desc containsString:@"host"] || [desc containsString:@"name"] ||
      code == errSecHostNameMismatch)
    errs.push_back("hostname-mismatch");
  if ([desc containsString:@"revoked"] || code == errSecCertificateRevoked)
    errs.push_back("revoked");
  if ([desc containsString:@"self-signed"] ||
      [desc containsString:@"not trusted"] || code == errSecNotTrusted ||
      code == errSecCreateChainFailed)
    errs.push_back("untrusted-root");
  if (errs.empty())
    errs.push_back("invalid");
  return errs;
}

std::string BuildSecurityJsonForView(ChildView* v) {
  std::string url = v && v->view ? Utf8(v->view.URL.absoluteString) : "";
  if (url.rfind("https://", 0) == 0 || url.rfind("HTTPS://", 0) == 0) {
    SecTrustRef trust = v->view.serverTrust;
    std::vector<std::string> chain = ExtractTrustChainB64(trust);
    const char* state = v->cert_bypassed ? "broken" : "secure";
    return laufey_common::WebViewSecurityInfoJson(
        state, "", "",
        v->cert_bypassed ? v->last_cert_errors : std::vector<std::string>{},
        chain);
  }
  if (url.rfind("http://", 0) == 0 || url.rfind("HTTP://", 0) == 0) {
    return laufey_common::WebViewSecurityInfoJson("insecure", "", "", {}, {});
  }
  return laufey_common::WebViewSecurityInfoJson("neutral", "", "", {}, {});
}

void ApplyGpcTo(ChildView* v) {
  if (!v || !v->view)
    return;
  bool want = EffectiveGpc(*v);
  if (want == v->gpc_applied)
    return;
  WKUserContentController* controller =
      v->view.configuration.userContentController;
  if (want) {
    WKUserScript* script = [[WKUserScript alloc]
          initWithSource:NS(laufey_common::kWebViewGpcScript)
           injectionTime:WKUserScriptInjectionTimeAtDocumentStart
        forMainFrameOnly:NO];
    [controller addUserScript:script];
    v->gpc_script = script;
    v->gpc_applied = true;
  } else {
    // WKUserContentController has no removeUserScript: — preserve all other
    // user scripts and re-add them without v->gpc_script.
    NSArray<WKUserScript*>* existing = [controller.userScripts copy];
    [controller removeAllUserScripts];
    for (WKUserScript* s in existing) {
      if (s != v->gpc_script)
        [controller addUserScript:s];
    }
    v->gpc_script = nil;
    v->gpc_applied = false;
  }
}

// Main thread only.
std::map<uint32_t, ChildView>& Views() {
  static auto* views = new std::map<uint32_t, ChildView>();
  return *views;
}

ChildView* Find(uint32_t id) {
  auto it = Views().find(id);
  return it == Views().end() ? nullptr : &it->second;
}

std::string Utf8(NSString* s) {
  return s ? std::string(s.UTF8String ?: "") : std::string();
}

NSString* NS(const std::string& s) {
  return [NSString stringWithUTF8String:s.c_str()] ?: @"";
}

constexpr int kConsolePerSecond = 200;
constexpr size_t kConsoleMaxBytes = 16 * 1024;
NSString* const kConsoleHandler = @"__laufeyWebViewConsole";

// Page-world shim: WKWebView reports no console messages to the embedder.
// The page can see (and post to) this handler; it carries console text only.
NSString* const kConsoleShim =
    @"(() => {"
     " const h = window.webkit && window.webkit.messageHandlers &&"
     "  window.webkit.messageHandlers.__laufeyWebViewConsole;"
     " if (!h) return;"
     " const text = (args) => Array.prototype.map.call(args, (a) => {"
     "  if (typeof a === 'string') return a;"
     "  try { const s = JSON.stringify(a); return s === undefined ? String(a) "
     ": s; }"
     "  catch (_) { return String(a); } }).join(' ');"
     " for (const level of ['log', 'info', 'warn', 'error', 'debug']) {"
     "  const orig = console[level];"
     "  console[level] = function (...args) {"
     "   try { h.postMessage({ level, message: text(args) }); } catch (_) {}"
     "   return orig.apply(this, args);"
     "  };"
     " }"
     " window.addEventListener('error', (e) => {"
     "  try { h.postMessage({ level: 'error', message: String(e.message),"
     "   source: String(e.filename || ''), line: e.lineno | 0 }); } catch (_) "
     "{}"
     " });"
     "})();";

constexpr int kContextMenuPerSecond = 20;
constexpr size_t kContextFieldMaxBytes = 16 * 1024;
NSString* const kContextMenuHandler = @"__laufeyWebViewContextMenu";
NSString* const kMediaStateHandler = @"__laufeyWebViewMediaState";

// Wave 2 media state observer shim: tracks <video>/<audio> playback, PiP, and
// MediaSession metadata and posts snapshots to the host.
NSString* const kMediaStateShim =
    @"(() => {"
     " const h = window.webkit && window.webkit.messageHandlers &&"
     "  window.webkit.messageHandlers.__laufeyWebViewMediaState;"
     " if (!h) return;"
     " let timer = null;"
     " const collect = () => {"
     "  timer = null;"
     "  let playing = false, audible = false, pip = false;"
     "  const els = document.querySelectorAll('video,audio');"
     "  for (const el of els) {"
     "   if (!el.paused && !el.ended && el.readyState > 0) {"
     "    playing = true;"
     "    if (!el.muted && el.volume > 0) audible = true;"
     "   }"
     "   if (document.pictureInPictureElement === el ||"
     "       (typeof el.webkitPresentationMode === 'string' &&"
     "        el.webkitPresentationMode === 'picture-in-picture')) {"
     "    pip = true;"
     "   }"
     "  }"
     "  const md = navigator.mediaSession && navigator.mediaSession.metadata;"
     "  const art = md && Array.isArray(md.artwork) && md.artwork.length > 0"
     "   ? String(md.artwork[0].src || '') : '';"
     "  try { h.postMessage({"
     "   playing, audible, pip,"
     "   title: md && md.title ? String(md.title) : '',"
     "   artist: md && md.artist ? String(md.artist) : '',"
     "   artwork: art"
     "  }); } catch (_) {}"
     " };"
     " const schedule = () => { if (!timer) timer = setTimeout(collect, 80); };"
     " for (const ev of ['play','pause','ended','volumechange',"
     "  'enterpictureinpicture','leavepictureinpicture',"
     "  'webkitpresentationmodechanged']) {"
     "  document.addEventListener(ev, schedule, true);"
     " }"
     " if (navigator.mediaSession) {"
     "  try {"
     "   const proto = Object.getPrototypeOf(navigator.mediaSession);"
     "   const desc = proto && Object.getOwnPropertyDescriptor(proto, "
     "'metadata');"
     "   if (desc && desc.set && desc.configurable) {"
     "    Object.defineProperty(navigator.mediaSession, 'metadata', {"
     "     configurable: true,"
     "     get: function() { return desc.get ? desc.get.call(this) : null; },"
     "     set: function(v) { desc.set.call(this, v); schedule(); }"
     "    });"
     "   }"
     "  } catch (_) {}"
     " }"
     "})();";

// Page-world context-menu listener: a capture-phase `contextmenu` listener on
// window, added before any page script, posts what was under the pointer;
// called with `true` it also cancels the engine's menu ("contextMenu":
// "app"). It runs in every frame (so "app" covers subframes) and posts from
// the top frame only (a subframe's coordinates are not the view's). The page
// can see the handler and post to it, and can cancel the menu itself.
NSString* const kContextMenuShim =
    @"((APP) => {"
     " const h = window.webkit && window.webkit.messageHandlers &&"
     "  window.webkit.messageHandlers.__laufeyWebViewContextMenu;"
     " if (!h) return;"
     " const post = h.postMessage.bind(h);"
     " const plain = new Set(['button', 'checkbox', 'radio', 'submit',"
     "  'reset', 'image', 'file', 'color', 'range', 'hidden']);"
     " const media = { img: 'image', video: 'video', audio: 'audio',"
     "  canvas: 'canvas', embed: 'plugin', object: 'plugin' };"
     " window.addEventListener('contextmenu', (e) => {"
     "  if (APP) e.preventDefault();"
     "  if (!e.isTrusted || window !== window.top) return;"
     "  try {"
     "   const p = e.composedPath ? e.composedPath()[0] : e.target;"
     "   const t = p instanceof Element ? p : (p && p.parentElement);"
     "   const a = t ? t.closest('a[href]') : null;"
     "   const m = t ? t.closest('img,video,audio,canvas,embed,object') : null;"
     "   const tag = m ? m.localName : '';"
     "   const input = t ? t.closest('input,textarea') : null;"
     "   const field = !!input && (input.localName === 'textarea' ||"
     "    !plain.has(input.type));"
     "   let sel = window.getSelection ? String(window.getSelection()) : '';"
     "   if (!sel && field && input.type !== 'password' &&"
     "    typeof input.selectionStart === 'number')"
     "    sel = input.value.slice(input.selectionStart, input.selectionEnd);"
     "   post({ x: e.clientX, y: e.clientY,"
     "    linkUrl: a && typeof a.href === 'string' ? a.href : '',"
     "    imageUrl: tag === 'img' ? String(m.currentSrc || m.src || '') : '',"
     "    selectionText: sel.slice(0, 16384),"
     "    isEditable: field || !!(t && t.isContentEditable),"
     "    mediaType: media[tag] || '' });"
     "  } catch (_) {}"
     " }, true);"
     "})";

// Page-world clipboard shim, in every frame, run with (canRead, canWrite):
// refuses navigator.clipboard reads and / or writes, and for writes also
// document.execCommand('copy' / 'cut') and the page's own copy / cut
// handlers (the user's own copy of a selection still works). Best effort:
// a frame the script does not reach (or a page that finds another way) is
// not covered.
NSString* const kClipboardShim =
    @"((READ, WRITE) => {"
     " const deny = function () { return Promise.reject(new DOMException("
     "  'The web view does not allow this.', 'NotAllowedError')); };"
     " const fix = (o, k, value) => { try { Object.defineProperty(o, k,"
     "  { value, configurable: false, writable: false }); } catch (_) {} };"
     " const C = window.Clipboard && window.Clipboard.prototype;"
     " if (!READ && C) { fix(C, 'read', deny); fix(C, 'readText', deny); }"
     " if (WRITE) return;"
     " if (C) { fix(C, 'write', deny); fix(C, 'writeText', deny); }"
     " const D = window.Document && window.Document.prototype;"
     " const exec = D && D.execCommand;"
     " if (exec) fix(D, 'execCommand', function (command, ...rest) {"
     "  const c = String(command).toLowerCase();"
     "  if (c === 'copy' || c === 'cut') return false;"
     "  return exec.call(this, command, ...rest); });"
     " for (const type of ['copy', 'cut'])"
     "  window.addEventListener(type, (e) => e.stopImmediatePropagation(),"
     "   true);"
     "})";

// Counts `text` in the page's visible text (an approximation of WebKit's
// find; see docs/webviews.md). callAsyncJavaScript's arguments: text,
// matchCase.
NSString* const kFindCountScript =
    @"const body = document.body;"
     " if (!body) return 0;"
     " let hay = String(body.innerText || ''), needle = String(text);"
     " if (!matchCase) { hay = hay.toLowerCase(); needle ="
     " needle.toLowerCase(); }"
     " if (!needle) return 0;"
     " let n = 0;"
     " for (let i = hay.indexOf(needle); i !== -1 && n < 1000000;"
     "  i = hay.indexOf(needle, i + needle.length)) n++;"
     " return n;";

// The first `max` bytes of `s`, cut at a UTF-8 character boundary.
std::string Truncated(std::string s, size_t max) {
  if (s.size() <= max)
    return s;
  size_t end = max;
  while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80)
    --end;
  s.resize(end);
  return s;
}

// The view's _WKInspector (private; what Safari's Develop menu drives), or
// nil.
id InspectorOf(WKWebView* webview) {
  @try {
    return [webview valueForKey:@"_inspector"];
  } @catch (NSException*) {
    return nil;
  }
}

// WKNavigationAction.buttonNumber is a button mask on macOS (WebKit's
// WebEventFactory::toNSButtonNumber: left 1, right 2, middle 4), not
// NSEvent.buttonNumber's index.
constexpr NSInteger kMiddleButtonMask = 1 << 2;

void Emit(uint32_t id, int32_t kind, const std::string& detail) {
  WebViewSinks::Instance().Emit(id, kind, detail);
}

// --- Downloads and permission requests the app decides (API 59) -----------
//
// "downloads": "app": each WKDownload of the view gets an id and a record
// here; its DOWNLOAD events tell the app, which answers through
// DownloadControl. "permissions": "app": each capture request WebKit raises
// waits here for PermissionRespond. Main thread only.

struct AppDownload {
  uint32_t id = 0;
  uint32_t view_id = 0;
  NSObject* download = nil;  // WKDownload (macOS 11.3+)
  // WebKit's decideDestination handler, held while the app decides.
  void (^decide)(NSURL*) = nil;
  // True once "requested" went out (until then the app does not know the id).
  bool announced = false;
  laufey_common::WebViewDownloadPhase phase =
      laufey_common::WebViewDownloadPhase::kRequested;
  std::string url;
  std::string filename;
  std::string mime_type;
  std::string path;
  int64_t total_bytes = -1;
  int64_t received_bytes = 0;
  laufey_common::WebViewProgressThrottle throttle;
  NSTimer* poll = nil;
  NSSavePanel* panel = nil;  // SAVE_AS: the sheet that is up
};

std::map<uint32_t, AppDownload>& AppDownloads() {
  static auto* downloads = new std::map<uint32_t, AppDownload>();
  return *downloads;
}

AppDownload* FindAppDownload(uint32_t download_id) {
  auto it = AppDownloads().find(download_id);
  return it == AppDownloads().end() ? nullptr : &it->second;
}

AppDownload* FindAppDownloadFor(NSObject* download) {
  for (auto& kv : AppDownloads()) {
    if (kv.second.download == download)
      return &kv.second;
  }
  return nullptr;
}

int64_t NowMs() {
  return static_cast<int64_t>([NSProcessInfo processInfo].systemUptime * 1000);
}

laufey_common::WebViewDownloadFields DownloadFields(const AppDownload& d,
                                                    const char* state) {
  laufey_common::WebViewDownloadFields f;
  f.id = d.id;
  f.state = state;
  f.url = d.url;
  f.filename = d.filename;
  f.mime_type = d.mime_type;
  f.total_bytes = d.total_bytes;
  f.received_bytes = d.received_bytes;
  f.path = d.path;
  return f;
}

void EmitDownload(const AppDownload& d, const char* state,
                  const char* reason = nullptr) {
  laufey_common::WebViewDownloadFields f = DownloadFields(d, state);
  if (std::strcmp(state, laufey_common::kWebViewDownloadInterrupted) == 0) {
    f.reason = reason;
    f.can_resume = 0;  // WKDownload can't be resumed in place
  }
  Emit(d.view_id, LAUFEY_WEBVIEW_EVENT_DOWNLOAD,
       laufey_common::WebViewDownloadJson(f));
}

// Removes what a download that did not complete left at its path: only a
// regular file, never a directory or a link.
void RemovePartialFile(const std::string& path) {
  if (path.empty())
    return;
  NSString* ns = [NSString stringWithUTF8String:path.c_str()];
  if (!ns)
    return;
  NSDictionary* attrs =
      [[NSFileManager defaultManager] attributesOfItemAtPath:ns error:nil];
  if ([attrs[NSFileType] isEqualToString:NSFileTypeRegular])
    [[NSFileManager defaultManager] removeItemAtPath:ns error:nil];
}

// Forgets a download after its last event. The record is gone when this
// returns: late WebKit callbacks for it find nothing.
void ForgetAppDownload(uint32_t download_id) {
  auto it = AppDownloads().find(download_id);
  if (it == AppDownloads().end())
    return;
  [it->second.poll invalidate];
  if (@available(macOS 11.3, *))
    [(WKDownload*)it->second.download setDelegate:nil];
  AppDownloads().erase(it);
}

size_t WaitingAppDownloads(uint32_t view_id) {
  size_t n = 0;
  for (const auto& kv : AppDownloads()) {
    const AppDownload& d = kv.second;
    if (d.view_id == view_id && d.announced &&
        (d.phase == laufey_common::WebViewDownloadPhase::kRequested ||
         d.phase == laufey_common::WebViewDownloadPhase::kChoosing))
      ++n;
  }
  return n;
}

// "progressing" from the download's NSProgress, at the throttle's pace.
void PollAppDownload(uint32_t download_id) {
  AppDownload* d = FindAppDownload(download_id);
  if (!d || d->phase != laufey_common::WebViewDownloadPhase::kProgressing)
    return;
  if (@available(macOS 11.3, *)) {
    NSProgress* progress = [(WKDownload*)d->download progress];
    int64_t received = progress.completedUnitCount;
    int64_t total = progress.totalUnitCount;
    if (total > 0)
      d->total_bytes = total;
    if (received == d->received_bytes || received < 0)
      return;
    d->received_bytes = received;
    if (d->throttle.Ready(NowMs()))
      EmitDownload(*d, laufey_common::kWebViewDownloadProgressing);
  }
}

// The app chose `path` (SAVE, or the save panel's answer): WebKit refuses to
// write over a file, so an existing regular file goes first.
void StartAppDownload(AppDownload* d, const std::string& path) {
  RemovePartialFile(path);
  d->path = path;
  d->phase = laufey_common::WebViewDownloadPhase::kProgressing;
  void (^decide)(NSURL*) = d->decide;
  d->decide = nil;
  uint32_t download_id = d->id;
  d->poll = [NSTimer
      timerWithTimeInterval:laufey_common::kWebViewDownloadProgressIntervalMs /
                            1000.0
                    repeats:YES
                      block:^(NSTimer*) {
                        PollAppDownload(download_id);
                      }];
  [[NSRunLoop mainRunLoop] addTimer:d->poll forMode:NSRunLoopCommonModes];
  d->throttle.Ready(NowMs());
  EmitDownload(*d, laufey_common::kWebViewDownloadProgressing);
  if (decide)
    decide(
        [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]]);
}

// Cancels a download in any phase and sends its "cancelled" (the last
// event), leaving nothing at its path.
void CancelAppDownload(uint32_t download_id) {
  AppDownload* d = FindAppDownload(download_id);
  if (!d)
    return;
  AppDownload copy = *d;
  bool announced = d->announced;
  ForgetAppDownload(download_id);
  if (copy.decide) {
    // Not decided yet: no destination cancels it in WebKit.
    copy.decide(nil);
  } else if (@available(macOS 11.3, *)) {
    std::string path = copy.path;
    [(WKDownload*)copy.download cancel:^(NSData*) {
      RemovePartialFile(path);
    }];
  }
  if (copy.panel) {
    NSWindow* sheet_parent = copy.panel.sheetParent;
    if (sheet_parent)
      [sheet_parent endSheet:copy.panel returnCode:NSModalResponseCancel];
    else
      [copy.panel cancel:nil];
  }
  if (announced)
    EmitDownload(copy, laufey_common::kWebViewDownloadCancelled);
}

void CancelAppDownloadsOfView(uint32_t view_id) {
  std::vector<uint32_t> ids;
  for (const auto& kv : AppDownloads()) {
    if (kv.second.view_id == view_id)
      ids.push_back(kv.first);
  }
  for (uint32_t download_id : ids)
    CancelAppDownload(download_id);
}

// What WebKit said went wrong, as an "interrupted" reason; nullptr for a
// cancellation.
const char* DownloadFailureReason(NSError* error) {
  if (!error)
    return laufey_common::kWebViewDownloadReasonFailed;
  if ([error.domain isEqualToString:NSURLErrorDomain]) {
    switch (error.code) {
      case NSURLErrorCancelled:
        return nullptr;
      case NSURLErrorCannotCreateFile:
      case NSURLErrorCannotOpenFile:
      case NSURLErrorCannotCloseFile:
      case NSURLErrorCannotWriteToFile:
      case NSURLErrorCannotRemoveFile:
      case NSURLErrorCannotMoveFile:
        return laufey_common::kWebViewDownloadReasonFile;
      case NSURLErrorBadServerResponse:
      case NSURLErrorHTTPTooManyRedirects:
      case NSURLErrorUserAuthenticationRequired:
      case NSURLErrorZeroByteResource:
        return laufey_common::kWebViewDownloadReasonServer;
      default:
        return laufey_common::kWebViewDownloadReasonNetwork;
    }
  }
  if ([error.domain isEqualToString:NSCocoaErrorDomain] ||
      [error.domain isEqualToString:NSPOSIXErrorDomain])
    return laufey_common::kWebViewDownloadReasonFile;
  return laufey_common::kWebViewDownloadReasonFailed;
}

struct AppPermission {
  uint32_t id = 0;
  uint32_t view_id = 0;
  void (^decide)(BOOL allow) = nil;
};

std::map<uint32_t, AppPermission>& AppPermissions() {
  static auto* permissions = new std::map<uint32_t, AppPermission>();
  return *permissions;
}

size_t WaitingAppPermissions(uint32_t view_id) {
  size_t n = 0;
  for (const auto& kv : AppPermissions()) {
    if (kv.second.view_id == view_id)
      ++n;
  }
  return n;
}

// Refuses every request of the view that is still waiting and reports each
// as cancelled: its page is going away (a new main-frame navigation, the
// view closing).
void CancelAppPermissionsOfView(uint32_t view_id) {
  std::vector<AppPermission> gone;
  for (auto it = AppPermissions().begin(); it != AppPermissions().end();) {
    if (it->second.view_id == view_id) {
      gone.push_back(it->second);
      it = AppPermissions().erase(it);
    } else {
      ++it;
    }
  }
  for (const AppPermission& p : gone) {
    if (p.decide)
      p.decide(NO);
    Emit(view_id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
         laufey_common::WebViewPermissionCancelledJson(p.id));
  }
}

// "scheme://host[:port]" of a WKSecurityOrigin, through WebViewOriginOf.
std::string SecurityOriginString(WKSecurityOrigin* origin) {
  if (!origin || origin.host.length == 0)
    return std::string();
  std::string url = std::string(origin.protocol.UTF8String ?: "") + "://" +
                    std::string(origin.host.UTF8String ?: "");
  if (origin.port > 0)
    url += ":" + std::to_string(origin.port);
  return laufey_common::WebViewOriginOf(url);
}

void SetLoad(ChildView* v, const char* state, const std::string& url,
             const char* code = nullptr, const std::string& message = "") {
  v->load = state;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_LOAD,
       laufey_common::WebViewLoadJson(state, url, code, message));
}

// Sends the URL event when the URL or the history edges changed; KVO reports
// URL, canGoBack and canGoForward one by one, so it waits for the burst.
void ScheduleUrlEvent(uint32_t id) {
  ChildView* v = Find(id);
  if (!v || v->url_flush_pending)
    return;
  v->url_flush_pending = true;
  dispatch_async(dispatch_get_main_queue(), ^{
    ChildView* view = Find(id);
    if (!view)
      return;
    view->url_flush_pending = false;
    std::string url = Utf8(view->view.URL.absoluteString);
    bool back = view->view.canGoBack;
    bool forward = view->view.canGoForward;
    if (url == view->sent_url && back == view->sent_back &&
        forward == view->sent_forward)
      return;
    view->sent_url = url;
    view->sent_back = back;
    view->sent_forward = forward;
    Emit(id, LAUFEY_WEBVIEW_EVENT_URL,
         laufey_common::WebViewUrlJson(url, back, forward));
  });
}

void OpenInBrowser(const std::string& url) {
  if (!laufey_common::IsAllowedWebViewUrl(url))
    return;
  if (laufey_common::ExternalOpenCapture::Instance().Capture(url))
    return;
  NSURL* nsurl = [NSURL URLWithString:NS(url)];
  if (nsurl)
    [[NSWorkspace sharedWorkspace] openURL:nsurl];
}

// The engine-neutral error code of a failed load, or nullptr for a load that
// ended without failing (a stop, a navigation replaced by another, a
// download, a navigation this view refused).
const char* LoadErrorCode(NSError* error) {
  if ([error.domain isEqualToString:NSURLErrorDomain]) {
    switch (error.code) {
      case NSURLErrorCancelled:
        return nullptr;
      case NSURLErrorCannotFindHost:
      case NSURLErrorDNSLookupFailed:
        return "dns";
      case NSURLErrorTimedOut:
      case NSURLErrorCannotConnectToHost:
      case NSURLErrorNetworkConnectionLost:
      case NSURLErrorNotConnectedToInternet:
      case NSURLErrorInternationalRoamingOff:
      case NSURLErrorDataNotAllowed:
        return "network";
      case NSURLErrorSecureConnectionFailed:
      case NSURLErrorServerCertificateHasBadDate:
      case NSURLErrorServerCertificateUntrusted:
      case NSURLErrorServerCertificateHasUnknownRoot:
      case NSURLErrorServerCertificateNotYetValid:
      case NSURLErrorClientCertificateRejected:
      case NSURLErrorClientCertificateRequired:
        return "tls";
      case NSURLErrorAppTransportSecurityRequiresSecureConnection:
        return "blocked";
      default:
        return "failed";
    }
  }
  if ([error.domain isEqualToString:@"WebKitErrorDomain"]) {
    // 102: frame load interrupted by a policy change (a refused navigation,
    // a download); 204: plug-in handled the load.
    if (error.code == 102 || error.code == 204)
      return nullptr;
    if (error.code == 103)  // blocked by content filtering / a URL policy
      return "blocked";
  }
  return "failed";
}

// Data stores by partition name: one WKWebsiteDataStore per name, so views
// with the same partition share cookies and storage.
NSMutableDictionary<NSString*, WKWebsiteDataStore*>* Stores() {
  static NSMutableDictionary* stores = [NSMutableDictionary dictionary];
  return stores;
}

bool HasPersistentStores() {
  if (@available(macOS 14.0, *))
    return true;
  return false;
}

WKWebsiteDataStore* StoreFor(const std::string& partition) {
  NSString* key = NS(partition);
  WKWebsiteDataStore* store = Stores()[key];
  if (store)
    return store;
  if (!laufey_common::IsEphemeralPartition(partition)) {
    if (@available(macOS 14.0, *)) {
      NSUUID* uuid = [[NSUUID alloc]
          initWithUUIDString:NS(laufey_common::PartitionUuidString(partition))];
      if (uuid)
        store = [WKWebsiteDataStore dataStoreForIdentifier:uuid];
    }
  }
  if (!store)
    store = [WKWebsiteDataStore nonPersistentDataStore];
  Stores()[key] = store;
  return store;
}

// --- Clearing a partition's browsing data (API 65) -------------------------

// The WKWebsiteDataStore types of `kinds`. Storage is every type the store
// knows (allWebsiteDataTypes, which grows with WebKit) but the cookie, cache
// and service worker ones, so new kinds of site storage are cleared too.
NSSet<NSString*>* ClearDataTypes(uint32_t kinds) {
  NSSet<NSString*>* cookies = [NSSet setWithObject:WKWebsiteDataTypeCookies];
  NSSet<NSString*>* cache =
      [NSSet setWithObjects:WKWebsiteDataTypeDiskCache,
                            WKWebsiteDataTypeMemoryCache, nil];
  // The Cache API's storage is WebKit's "fetch cache".
  NSSet<NSString*>* workers =
      [NSSet setWithObjects:WKWebsiteDataTypeServiceWorkerRegistrations,
                            WKWebsiteDataTypeFetchCache, nil];
  NSMutableSet<NSString*>* types = [NSMutableSet set];
  if (kinds & LAUFEY_WEBVIEW_CLEAR_COOKIES)
    [types unionSet:cookies];
  if (kinds & LAUFEY_WEBVIEW_CLEAR_CACHE)
    [types unionSet:cache];
  if (kinds & LAUFEY_WEBVIEW_CLEAR_SERVICE_WORKERS)
    [types unionSet:workers];
  if (kinds & LAUFEY_WEBVIEW_CLEAR_STORAGE) {
    NSMutableSet<NSString*>* rest =
        [[WKWebsiteDataStore allWebsiteDataTypes] mutableCopy];
    [rest minusSet:cookies];
    [rest minusSet:cache];
    [rest minusSet:workers];
    [types unionSet:rest];
  }
  return types;
}

// --- Content blocking (API 66) ---------------------------------------------

// The compiled lists (main thread only): an installed list under its
// identifier, and its variant for a view's allowed sites under
// "<identifier>#<ContentAllowedSitesKey>" (the list plus an
// ignore-previous-rules rule on those sites).
NSMutableDictionary<NSString*, WKContentRuleList*>* RuleLists() {
  static NSMutableDictionary* lists = [NSMutableDictionary dictionary];
  return lists;
}

// Each installed list's JSON, for its variants.
std::map<std::string, std::string>& RuleSources() {
  static auto* sources = new std::map<std::string, std::string>();
  return *sources;
}

// The variants being compiled.
std::set<std::string>& PendingVariants() {
  static auto* pending = new std::set<std::string>();
  return *pending;
}

// Bumped whenever a list object is replaced or dropped: views re-apply.
uint64_t g_rules_generation = 0;

// The store's identifier for a RuleLists() name.
NSString* RuleStoreIdentifier(const std::string& name) {
  std::string id = name;
  std::replace(id.begin(), id.end(), '#', '.');
  return NS("laufey-content-rules." + id);
}

// A store of laufey's own under the app data directory (its files are
// replaced or removed with their lists), else WebKit's default store.
WKContentRuleListStore* RuleStore() {
  static WKContentRuleListStore* store = nil;
  if (!store) {
    std::string dir = laufey_common::AppDataSubdir("ContentRuleLists");
    if (!dir.empty())
      store = [WKContentRuleListStore
          storeWithURL:[NSURL fileURLWithPath:NS(dir) isDirectory:YES]];
    if (!store)
      store = [WKContentRuleListStore defaultStore];
  }
  return store;
}

// Compiles `source` as RuleLists() name `name`; `then(list, error)` on the
// main thread.
void CompileNamed(const std::string& name, const std::string& source,
                  std::function<void(WKContentRuleList*, NSError*)> then) {
  NSString* text = [[NSString alloc] initWithBytes:source.data()
                                            length:source.size()
                                          encoding:NSUTF8StringEncoding];
  auto done =
      std::make_shared<std::function<void(WKContentRuleList*, NSError*)>>(
          std::move(then));
  if (!text) {
    (*done)(nil, nil);
    return;
  }
  [RuleStore() compileContentRuleListForIdentifier:RuleStoreIdentifier(name)
                            encodedContentRuleList:text
                                 completionHandler:^(WKContentRuleList* list,
                                                     NSError* error) {
                                   if ([NSThread isMainThread]) {
                                     (*done)(list, error);
                                     return;
                                   }
                                   dispatch_async(dispatch_get_main_queue(), ^{
                                     (*done)(list, error);
                                   });
                                 }];
}

// Drops RuleLists() name `name` and its store entry.
void DropNamed(const std::string& name) {
  if (!RuleLists()[NS(name)])
    return;
  [RuleLists() removeObjectForKey:NS(name)];
  ++g_rules_generation;
  [RuleStore() removeContentRuleListForIdentifier:RuleStoreIdentifier(name)
                                completionHandler:^(NSError*){
                                }];
}

// Drops the allowed-site variants of `identifier`.
void DropVariants(const std::string& identifier) {
  std::string prefix = identifier + "#";
  std::vector<std::string> names;
  for (NSString* key in RuleLists()) {
    std::string name = Utf8(key);
    if (name.compare(0, prefix.size(), prefix) == 0)
      names.push_back(name);
  }
  for (const std::string& name : names)
    DropNamed(name);
}

void ApplyAll();

// The variant of `identifier` for `sites` (`key` their name): compiled once,
// then every view applies again.
void CompileVariant(const std::string& identifier, const std::string& key,
                    const std::vector<std::string>& sites) {
  std::string name = identifier + "#" + key;
  auto source = RuleSources().find(identifier);
  if (source == RuleSources().end() || PendingVariants().count(name))
    return;
  PendingVariants().insert(name);
  CompileNamed(
      name, laufey_common::ContentRulesWithAllowedSites(source->second, sites),
      [name, identifier](WKContentRuleList* list, NSError* error) {
        PendingVariants().erase(name);
        // The list may have been replaced or removed meanwhile: that drops
        // its variants, and a stale one must not come back.
        if (list && RuleSources().count(identifier)) {
          RuleLists()[NS(name)] = list;
          ++g_rules_generation;
        } else if (error) {
          std::cerr << "laufey: WebKit could not compile a rule list for a "
                       "web view's allowed sites: "
                    << Utf8(error.localizedDescription) << std::endl;
        }
        ApplyAll();
      });
}

// The view's user content controller holds the lists ContentRules assigns
// it now, in order: for a view with allowed sites, their variants (until a
// variant is compiled, the list itself).
void ApplyContentRulesTo(ChildView* v) {
  laufey_common::ContentRules& rules = laufey_common::ContentRules::Instance();
  std::vector<std::string> ids = rules.IdentifiersFor(v->id);
  std::vector<std::string> sites;
  std::string key;
  if (!ids.empty()) {
    sites = rules.AllowedSitesFor(v->id);
    key = laufey_common::ContentAllowedSitesKey(sites);
  }
  std::vector<WKContentRuleList*> lists;
  std::string applied;
  for (const std::string& id : ids) {
    WKContentRuleList* list = nil;
    std::string name = id;
    if (!key.empty()) {
      list = RuleLists()[NS(id + "#" + key)];
      if (list)
        name = id + "#" + key;
      else
        CompileVariant(id, key, sites);
    }
    if (!list)
      list = RuleLists()[NS(id)];
    if (list) {
      lists.push_back(list);
      applied += name + "\n";
    }
  }
  if (!applied.empty())
    applied += std::to_string(g_rules_generation);
  bool block_3p = EffectiveBlock3pCookies(*v);
  WKContentRuleList* internal_3p = block_3p ? Internal3pCookiesRuleList() : nil;
  if (internal_3p) {
    lists.push_back(internal_3p);
    applied += "\n__3p";
  }
  if (applied == v->content_rules)
    return;
  WKUserContentController* controller =
      v->view.configuration.userContentController;
  [controller removeAllContentRuleLists];
  for (WKContentRuleList* list : lists)
    [controller addContentRuleList:list];
  v->content_rules = applied;
}

// Every view applies again; variants no view uses any more are dropped.
void ApplyAll() {
  std::set<std::string> used;
  for (auto& [id, v] : Views()) {
    ApplyContentRulesTo(&v);
    size_t start = 0;
    while (start < v.content_rules.size()) {
      size_t end = v.content_rules.find('\n', start);
      if (end == std::string::npos)
        break;
      used.insert(v.content_rules.substr(start, end - start));
      start = end + 1;
    }
  }
  std::vector<std::string> stale;
  for (NSString* key in RuleLists()) {
    std::string name = Utf8(key);
    if (name.find('#') != std::string::npos && !used.count(name) &&
        !PendingVariants().count(name))
      stale.push_back(name);
  }
  for (const std::string& name : stale)
    DropNamed(name);
}

// PNG / JPEG through ImageIO (no NSBitmapImageRep copy of the pixels).
NSData* EncodeImage(CGImageRef image, bool jpeg, int32_t quality) {
  NSMutableData* data = [NSMutableData data];
  CFStringRef type = jpeg ? CFSTR("public.jpeg") : CFSTR("public.png");
  CGImageDestinationRef dest = CGImageDestinationCreateWithData(
      (__bridge CFMutableDataRef)data, type, 1, nullptr);
  if (!dest)
    return nil;
  NSDictionary* props = jpeg ? @{
    (__bridge NSString*)
    kCGImageDestinationLossyCompressionQuality : @(quality / 100.0)
  }
                             : @{};
  CGImageDestinationAddImage(dest, image, (__bridge CFDictionaryRef)props);
  bool ok = CGImageDestinationFinalize(dest);
  CFRelease(dest);
  return ok ? data : nil;
}

NSRect FrameFor(NSView* parent, const laufey_common::WebViewBounds& b) {
  if (parent.isFlipped)
    return NSMakeRect(b.x, b.y, b.width, b.height);
  return NSMakeRect(b.x, NSHeight(parent.bounds) - b.y - b.height, b.width,
                    b.height);
}

bool IsInElementFullscreen(const ChildView* v) {
  if (!v || !v->view)
    return false;
  if (@available(macOS 13.0, *)) {
    if (v->view.fullscreenState != WKFullscreenStateNotInFullscreen)
      return true;
  }
  return v->in_element_fullscreen;
}

void KeepPageMovesOffChildren(NSView* page_view);

void ApplyFrame(ChildView* v) {
  if (IsInElementFullscreen(v))
    return;
  NSView* parent = v->view.superview;
  if (!parent)
    return;
  if (v->options.popup_window) {
    // A popup's view fills its window's page, and follows its size.
    v->view.frame = parent.bounds;
    v->view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    return;
  }
  v->view.frame = FrameFor(parent, v->bounds);
  // Keep the top-left corner where it is when the window resizes.
  v->view.autoresizingMask =
      NSViewMaxXMargin |
      (parent.isFlipped ? NSViewMaxYMargin : NSViewMinYMargin);
}

// Restores frame, visibility, and mouse hit-testing / cursor tracking after a
// child view exits element fullscreen or PiP, or returns to visible state.
void RefreshViewAfterMediaTransition(ChildView* v) {
  if (!v || !v->view || IsInElementFullscreen(v))
    return;
  v->view.hidden = v->suspended || !v->visible;
  ApplyFrame(v);
  if (v->visible && !v->suspended) {
    if (v->view.superview)
      KeepPageMovesOffChildren(v->view.superview);
    [v->view setNeedsLayout:YES];
    if (v->view.window)
      [v->view.window invalidateCursorRectsForView:v->view];
    [v->view setNeedsDisplay:YES];
  }
}

// The page view's own mouse moves stay off its child web views. WebKit
// hears a view's mouse moves through a tracking area whose owner is an
// object of its own (not the view), and that area covers the whole page
// view, its subviews included: over a child, the page's WebContent process
// was still told where the mouse is, worked out the cursor of the element
// under the child and set it, racing the child page's own cursor (a
// flicker). WebKit's own topmost check (newer macOS) counts a subview as
// part of the view, so it lets those moves through. Each tracking-area
// owner of the page view that takes mouseMoved: is moved to a subclass of
// its class whose mouseMoved: drops a move that hit-tests into a visible
// child (a hidden view is never hit), as WebKit drops one over a sibling
// view above it. Drags are mouseDragged: to the view the press went to, never
// a tracking area's move, so a drag from the page keeps its cursor. Main
// thread; idempotent.
NSString* const kTrackingPrefix = @"LaufeyChildAwareTracking_";

Class HostTrackingClass(Class base) {
  static auto* classes = new std::map<Class, Class>();
  auto it = classes->find(base);
  if (it != classes->end())
    return it->second;
  IMP original = class_getMethodImplementation(base, @selector(mouseMoved:));
  NSString* name =
      [kTrackingPrefix stringByAppendingString:NSStringFromClass(base)];
  Class sub = objc_allocateClassPair(base, name.UTF8String, 0);
  if (sub) {
    IMP filtered = imp_implementationWithBlock(^(id self_, NSEvent* event) {
      if (laufey_child_webview_mac::OwnsEventLocation((__bridge void*)event))
        return;
      ((void (*)(id, SEL, NSEvent*))original)(self_, @selector(mouseMoved:),
                                              event);
    });
    class_addMethod(sub, @selector(mouseMoved:), filtered, "v@:@");
    objc_registerClassPair(sub);
  }
  (*classes)[base] = sub;
  return sub;
}

void KeepPageMovesOffChildren(NSView* page_view) {
  for (NSTrackingArea* area in page_view.trackingAreas) {
    id owner = area.owner;
    if (!owner || owner == page_view ||
        !(area.options & NSTrackingMouseMoved) ||
        ![owner respondsToSelector:@selector(mouseMoved:)])
      continue;
    Class cls = object_getClass(owner);
    // Already ours, or a class someone else swapped in (KVO): leave it.
    if (cls != [owner class] ||
        [NSStringFromClass(cls) hasPrefix:kTrackingPrefix])
      continue;
    if (Class sub = HostTrackingClass(cls))
      object_setClass(owner, sub);
  }
}

// Sends the keyup of every forwarded key `v` still holds.
void ReleaseHeldKeys(ChildView* v) {
  for (const auto& f : v->held_keys.ReleaseAll())
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_KEY, laufey_common::WebViewKeyJson(f));
}

void NoteFocus(uint32_t id, bool focused) {
  ChildView* v = Find(id);
  if (!v || v->focused == focused)
    return;
  v->focused = focused;
  const char* reason = focused ? nullptr : v->focus_reason;
  if (!focused)
    ReleaseHeldKeys(v);
  Emit(id, LAUFEY_WEBVIEW_EVENT_FOCUS,
       laufey_common::WebViewFocusJson(focused, reason));
}

// The keyup monitor and the app-deactivation observer (once, process-wide):
// a held forwarded key's keyup goes to its view's app, wherever the focus is
// by then; a deactivated app releases them all (their keyups go elsewhere).
void EnsureKeyUpMonitor() {
  static bool installed = false;
  if (installed)
    return;
  installed = true;
  [NSEvent
      addLocalMonitorForEventsMatchingMask:NSEventMaskKeyUp
                                   handler:^NSEvent*(NSEvent* event) {
                                     const std::string code =
                                         laufey_common::NSEventKeyToCode(
                                             event.keyCode);
                                     for (auto& kv : Views()) {
                                       ChildView& v = kv.second;
                                       std::string key;
                                       if (v.view.window != event.window ||
                                           !v.held_keys.Release(code, &key))
                                         continue;
                                       laufey_common::WebViewKeyFields f;
                                       NSEventModifierFlags flags =
                                           event.modifierFlags;
                                       f.type = "keyup";
                                       f.key = key;
                                       f.code = code;
                                       f.alt_key =
                                           (flags &
                                            NSEventModifierFlagOption) != 0;
                                       f.ctrl_key =
                                           (flags &
                                            NSEventModifierFlagControl) != 0;
                                       f.meta_key =
                                           (flags &
                                            NSEventModifierFlagCommand) != 0;
                                       f.shift_key =
                                           (flags & NSEventModifierFlagShift) !=
                                           0;
                                       f.forwarded = true;
                                       Emit(v.id, LAUFEY_WEBVIEW_EVENT_KEY,
                                            laufey_common::WebViewKeyJson(f));
                                       return nil;
                                     }
                                     return event;
                                   }];
  [[NSNotificationCenter defaultCenter]
      addObserverForName:NSApplicationDidResignActiveNotification
                  object:nil
                   queue:[NSOperationQueue mainQueue]
              usingBlock:^(NSNotification*) {
                for (auto& kv : Views())
                  ReleaseHeldKeys(&kv.second);
              }];
}

// Gives the keyboard to the window's page (the view's superview) if the view
// has it: FOCUS false with `reason`. Never activates the app or moves a
// window.
void ReturnFocusToPage(ChildView* v, const char* reason) {
  NSResponder* responder = v->view.window.firstResponder;
  if (![responder isKindOfClass:[NSView class]] ||
      ![(NSView*)responder isDescendantOf:v->view])
    return;
  uint32_t id = v->id;
  v->focus_reason = reason;
  [v->view.window makeFirstResponder:v->view.superview];
  // makeFirstResponder: may have closed the view (a sink); look it up again.
  if (ChildView* still = Find(id)) {
    still->focus_reason = nullptr;
    // A responder inside the view resigned, not the view itself.
    if (still->focused) {
      still->focus_reason = reason;
      NoteFocus(id, false);
      if (ChildView* again = Find(id))
        again->focus_reason = nullptr;
    }
  }
}

bool IsAttachment(NSURLResponse* response) {
  if (![response isKindOfClass:[NSHTTPURLResponse class]])
    return false;
  NSDictionary* headers = [(NSHTTPURLResponse*)response allHeaderFields];
  for (NSString* key in headers) {
    if ([key caseInsensitiveCompare:@"Content-Disposition"] == NSOrderedSame) {
      NSString* value = [headers[key] lowercaseString];
      return [value hasPrefix:@"attachment"];
    }
  }
  return false;
}

}  // namespace

namespace {

// The KEY event's fields for an NSEvent keydown.
laufey_common::WebViewKeyFields KeyFields(NSEvent* event, bool forwarded) {
  NSEventModifierFlags flags = event.modifierFlags;
  laufey_common::WebViewKeyFields f;
  f.key = laufey_common::NSEventKeyToKey((__bridge void*)event);
  f.code = laufey_common::NSEventKeyToCode(event.keyCode);
  f.alt_key = (flags & NSEventModifierFlagOption) != 0;
  f.ctrl_key = (flags & NSEventModifierFlagControl) != 0;
  f.meta_key = (flags & NSEventModifierFlagCommand) != 0;
  f.shift_key = (flags & NSEventModifierFlagShift) != 0;
  f.repeat = event.isARepeat;
  f.forwarded = forwarded;
  return f;
}

}  // namespace

@implementation LaufeyChildWebView

// Whether the view (or one of its subviews) is its window's first responder.
- (BOOL)laufeyHasKeyFocus {
  NSResponder* responder = self.window.firstResponder;
  return [responder isKindOfClass:[NSView class]] &&
         [(NSView*)responder isDescendantOf:self];
}

// A keydown before the page has it: the main menu's key equivalents, then
// "forwardKeys". YES when one took it. The keydown WebKit took last
// (laufeyKeyEvent) seen again is its re-send of one the page did not handle
// (reported once).
- (BOOL)laufeyPreKeyDown:(NSEvent*)event {
  if (event.type != NSEventTypeKeyDown || ![self laufeyHasKeyFocus])
    return NO;
  if (event == self.laufeyKeyEvent) {
    if (!self.laufeyKeyReported) {
      self.laufeyKeyReported = YES;
      Emit(self.laufeyViewId, LAUFEY_WEBVIEW_EVENT_KEY,
           laufey_common::WebViewKeyJson(KeyFields(event, false)));
    }
    return NO;
  }
  laufey_common::WebViewKeyFields f = KeyFields(event, true);
  ChildView* v = Find(self.laufeyViewId);
  // '!' entries before the menu, the others after it.
  if (!v || !laufey_common::WebViewKeyMatchesBeforeMenu(
                v->options.forward_keys, f.code, f.alt_key, f.ctrl_key,
                f.meta_key, f.shift_key)) {
    if ([[NSApp mainMenu] performKeyEquivalent:event])
      return YES;
    v = Find(self.laufeyViewId);
    if (!v || !laufey_common::WebViewKeyMatches(v->options.forward_keys, f.code,
                                                f.alt_key, f.ctrl_key,
                                                f.meta_key, f.shift_key))
      return NO;
  }
  EnsureKeyUpMonitor();
  v->held_keys.Press(f.code, f.key);
  Emit(self.laufeyViewId, LAUFEY_WEBVIEW_EVENT_KEY,
       laufey_common::WebViewKeyJson(f));
  return YES;
}

// WebKit took `event` for the page (it answers later; an unhandled one comes
// back as this same object).
- (void)laufeyNoteKeyTaken:(NSEvent*)event {
  if (event.type != NSEventTypeKeyDown || event == self.laufeyKeyEvent)
    return;
  self.laufeyKeyEvent = event;
  self.laufeyKeyReported = NO;
}

- (BOOL)performKeyEquivalent:(NSEvent*)event {
  if ([self laufeyPreKeyDown:event])
    return YES;
  BOOL handled = [super performKeyEquivalent:event];
  // YES from WebKit for the first responder: the page has it.
  if (handled && [self laufeyHasKeyFocus])
    [self laufeyNoteKeyTaken:event];
  return handled;
}

- (void)keyDown:(NSEvent*)event {
  if ([self laufeyPreKeyDown:event])
    return;
  BOOL fresh = event != self.laufeyKeyEvent;
  [super keyDown:event];
  if (fresh && [self laufeyHasKeyFocus])
    [self laufeyNoteKeyTaken:event];
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event {
  return YES;
}

- (void)mouseDown:(NSEvent*)event {
  // The focus (and its FOCUS event) first, then the click goes on to the
  // page.
  if (![self laufeyHasKeyFocus])
    [self.window makeFirstResponder:self];
  [super mouseDown:event];
}

- (BOOL)becomeFirstResponder {
  BOOL ok = [super becomeFirstResponder];
  if (ok)
    NoteFocus(self.laufeyViewId, true);
  return ok;
}

- (BOOL)resignFirstResponder {
  BOOL ok = [super resignFirstResponder];
  if (ok)
    NoteFocus(self.laufeyViewId, false);
  return ok;
}

@end

API_AVAILABLE(macos(11.3))
@interface LaufeyChildDownloadDelegate : NSObject <WKDownloadDelegate>
@end

@implementation LaufeyChildDownloadDelegate

- (void)download:(WKDownload*)download
    decideDestinationUsingResponse:(NSURLResponse*)response
                 suggestedFilename:(NSString*)suggestedFilename
                 completionHandler:(void (^)(NSURL*))completionHandler {
  NSSavePanel* panel = [NSSavePanel savePanel];
  panel.nameFieldStringValue = suggestedFilename ?: @"download";
  NSWindow* window = download.webView.window;
  void (^done)(NSModalResponse) = ^(NSModalResponse result) {
    completionHandler(result == NSModalResponseOK ? panel.URL : nil);
  };
  if (window)
    [panel beginSheetModalForWindow:window completionHandler:done];
  else
    done([panel runModal]);
}

@end

// The downloads of a view created with "downloads": "app" (API 59).
API_AVAILABLE(macos(11.3))
@interface LaufeyChildAppDownloadDelegate : NSObject <WKDownloadDelegate>
@end

@implementation LaufeyChildAppDownloadDelegate

- (void)download:(WKDownload*)download
    decideDestinationUsingResponse:(NSURLResponse*)response
                 suggestedFilename:(NSString*)suggestedFilename
                 completionHandler:(void (^)(NSURL*))completionHandler {
  AppDownload* d = FindAppDownloadFor(download);
  if (!d || d->announced || !Find(d->view_id)) {
    // Its view closed, or WebKit asked twice: no destination cancels it.
    completionHandler(nil);
    return;
  }
  if (WaitingAppDownloads(d->view_id) >= LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS) {
    std::cerr << "laufey: web view " << d->view_id << " has "
              << LAUFEY_WEBVIEW_MAX_PENDING_DOWNLOADS
              << " downloads waiting for the app; cancelling one more"
              << std::endl;
    ForgetAppDownload(d->id);
    completionHandler(nil);
    return;
  }
  std::string response_url = Utf8(response.URL.absoluteString);
  if (!response_url.empty())
    d->url = response_url;
  d->filename = Utf8(suggestedFilename);
  d->mime_type = Utf8(response.MIMEType);
  if (response.expectedContentLength > 0)
    d->total_bytes = response.expectedContentLength;
  d->decide = [completionHandler copy];
  d->announced = true;
  d->phase = laufey_common::WebViewDownloadPhase::kRequested;
  EmitDownload(*d, laufey_common::kWebViewDownloadRequested);
}

- (void)downloadDidFinish:(WKDownload*)download {
  AppDownload* d = FindAppDownloadFor(download);
  if (!d)
    return;
  NSDictionary* attrs =
      [[NSFileManager defaultManager] attributesOfItemAtPath:NS(d->path)
                                                       error:nil];
  if (attrs)
    d->received_bytes = static_cast<int64_t>([attrs fileSize]);
  if (d->total_bytes < 0)
    d->total_bytes = d->received_bytes;
  AppDownload copy = *d;
  ForgetAppDownload(copy.id);
  EmitDownload(copy, laufey_common::kWebViewDownloadCompleted);
}

- (void)download:(WKDownload*)download
    didFailWithError:(NSError*)error
          resumeData:(NSData*)resumeData {
  AppDownload* d = FindAppDownloadFor(download);
  if (!d)
    return;  // cancelled by the app: its "cancelled" already went out
  AppDownload copy = *d;
  ForgetAppDownload(copy.id);
  if (copy.decide)
    copy.decide(nil);
  RemovePartialFile(copy.path);
  if (!copy.announced)
    return;
  const char* reason = DownloadFailureReason(error);
  if (reason)
    EmitDownload(copy, laufey_common::kWebViewDownloadInterrupted, reason);
  else
    EmitDownload(copy, laufey_common::kWebViewDownloadCancelled);
}

@end

namespace laufey_child_webview_mac {
// "allowPopups": "window": a popup's view in a new window, made from the
// configuration WebKit gave (so the page keeps window.opener); nil when none
// could open (a URL the view could not load, the popup limit, no window).
WKWebView* OpenPopupWindow(ChildView* opener,
                           WKWebViewConfiguration* configuration,
                           const std::string& url, WKWindowFeatures* features);
}  // namespace laufey_child_webview_mac

@interface LaufeyChildWebViewDelegate
    : NSObject <WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler>
@property(nonatomic, assign) uint32_t viewId;
@property(nonatomic, strong) id downloadDelegate;
@property(nonatomic, strong) id appDownloadDelegate;
@end

@implementation LaufeyChildWebViewDelegate

- (void)observeValueForKeyPath:(NSString*)keyPath
                      ofObject:(id)object
                        change:(NSDictionary*)change
                       context:(void*)context {
  ChildView* v = Find(self.viewId);
  if (!v)
    return;
  if ([keyPath isEqualToString:@"fullscreenState"]) {
    if (@available(macOS 13.0, *)) {
      bool now_fs = v->view.fullscreenState != WKFullscreenStateNotInFullscreen;
      bool was_fs = v->in_element_fullscreen;
      v->in_element_fullscreen = now_fs;
      if (was_fs && !now_fs) {
        RefreshViewAfterMediaTransition(v);
        // WKFullScreenWindowController can finish re-attaching and adjusting
        // the view's frame asynchronously after fullscreenState transitions to
        // NotInFullscreen; re-apply saved bounds on the next runloop turn.
        uint32_t view_id = v->id;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (ChildView* cur = Find(view_id))
            RefreshViewAfterMediaTransition(cur);
        });
      }
    }
    return;
  }
  if ([keyPath isEqualToString:@"title"]) {
    std::string title = Utf8(v->view.title);
    // A popup's window is titled after its page.
    if (v->options.popup_window)
      laufey_common::SetWebViewPopupWindowTitle(v->window_id, title);
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_TITLE,
         laufey_common::WebViewTitleJson(title));
  } else {
    ScheduleUrlEvent(v->id);
  }
}

// --- WKNavigationDelegate ---

- (void)downloadPolicyFor:(NSURL*)url
                  allowed:(void (^)(void))allowDownload
                   cancel:(void (^)(void))cancel {
  ChildView* v = Find(self.viewId);
  if (!v) {
    cancel();
    return;
  }
  switch (v->options.downloads) {
    case laufey_common::WebViewDownloads::kAsk:
    case laufey_common::WebViewDownloads::kApp:
      if (@available(macOS 11.3, *)) {
        allowDownload();
        return;
      }
      cancel();
      return;
    case laufey_common::WebViewDownloads::kBrowser:
      cancel();
      OpenInBrowser(Utf8(url.absoluteString));
      return;
    case laufey_common::WebViewDownloads::kDeny:
      cancel();
      return;
  }
}

// A navigation became a download: "ask" gets the save panel's delegate,
// "app" a record the app decides (API 59).
- (void)adoptDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  ChildView* v = Find(self.viewId);
  if (v && v->options.downloads == laufey_common::WebViewDownloads::kApp) {
    if (!self.appDownloadDelegate)
      self.appDownloadDelegate = [[LaufeyChildAppDownloadDelegate alloc] init];
    AppDownload d;
    d.id = laufey_common::NextWebViewDownloadId();
    d.view_id = v->id;
    d.download = download;
    d.url = Utf8(download.originalRequest.URL.absoluteString);
    AppDownloads()[d.id] = d;
    download.delegate = self.appDownloadDelegate;
    return;
  }
  if (!self.downloadDelegate)
    self.downloadDelegate = [[LaufeyChildDownloadDelegate alloc] init];
  download.delegate = self.downloadDelegate;
}

- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationAction:(WKNavigationAction*)action
                    decisionHandler:
                        (void (^)(WKNavigationActionPolicy))decisionHandler {
  std::string url = Utf8(action.request.URL.absoluteString);
  ChildView* v_nav = Find(self.viewId);
  if (!laufey_common::IsAllowedWebViewNavigationWithFileRoot(
          url, v_nav ? v_nav->allowed_file_root : std::string())) {
    decisionHandler(WKNavigationActionPolicyCancel);
    return;
  }
  // A link the user asked to open elsewhere (Cmd held, or the middle
  // button): nothing loads here, whatever allowPopups says; NEW_WINDOW says
  // where it should go. This comes before createWebView (a target=_blank
  // link asks this first), so such a click never reaches the popup policy.
  if (action.navigationType == WKNavigationTypeLinkActivated) {
    NSEventModifierFlags flags = action.modifierFlags;
    const char* disposition = laufey_common::WebViewLinkClickDisposition(
        (flags & NSEventModifierFlagCommand) != 0,
        (flags & NSEventModifierFlagShift) != 0,
        action.buttonNumber == kMiddleButtonMask);
    if (disposition) {
      if (ChildView* v = Find(self.viewId))
        Emit(v->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
             laufey_common::WebViewNewWindowJson(url, disposition));
      decisionHandler(WKNavigationActionPolicyCancel);
      return;
    }
  }
  if (@available(macOS 11.3, *)) {
    if (action.shouldPerformDownload) {
      [self downloadPolicyFor:action.request.URL
          allowed:^{
            decisionHandler(WKNavigationActionPolicyDownload);
          }
          cancel:^{
            decisionHandler(WKNavigationActionPolicyCancel);
          }];
      return;
    }
  }
  decisionHandler(WKNavigationActionPolicyAllow);
}

- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationResponse:(WKNavigationResponse*)response
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))
                                          decisionHandler {
  if (response.canShowMIMEType && !IsAttachment(response.response)) {
    decisionHandler(WKNavigationResponsePolicyAllow);
    return;
  }
  [self downloadPolicyFor:response.response.URL
      allowed:^{
        if (@available(macOS 11.3, *))
          decisionHandler(WKNavigationResponsePolicyDownload);
        else
          decisionHandler(WKNavigationResponsePolicyCancel);
      }
      cancel:^{
        decisionHandler(WKNavigationResponsePolicyCancel);
      }];
}

- (void)webView:(WKWebView*)webView
     navigationAction:(WKNavigationAction*)navigationAction
    didBecomeDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  [self adoptDownload:download];
}

- (void)webView:(WKWebView*)webView
    navigationResponse:(WKNavigationResponse*)navigationResponse
     didBecomeDownload:(WKDownload*)download API_AVAILABLE(macos(11.3)) {
  [self adoptDownload:download];
}

- (void)webView:(WKWebView*)webView
    didStartProvisionalNavigation:(WKNavigation*)navigation {
  // A WebAuthn ceremony of the page that may be leaving ends.
  laufey_webauthn_mac::DocumentChanging((__bridge void*)webView);
  if (ChildView* v = Find(self.viewId)) {
    // The page that asked is going away: its unanswered permission requests
    // and cert error decisions are refused.
    CancelAppPermissionsOfView(v->id);
    CancelPendingCertErrorsOfView(v->id);
    v->cert_bypassed = false;
    v->last_cert_errors.clear();
    SetLoad(v, "loading", Utf8(webView.URL.absoluteString));
  }
}

- (void)webView:(WKWebView*)webView didCommitNavigation:(WKNavigation*)nav {
  laufey_webauthn_mac::DocumentChanging((__bridge void*)webView);
  laufey_autofill_mac::DocumentCommitted((__bridge void*)webView);
  laufey_fedcm_mac::DocumentCommitted((__bridge void*)webView);
  if (ChildView* v = Find(self.viewId)) {
    SetLoad(v, "interactive", Utf8(webView.URL.absoluteString));
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_SECURITY_CHANGED,
         BuildSecurityJsonForView(v));
    // The history entry exists once the navigation commits: report the
    // edges again (KVO's burst may have come before canGoBack moved).
    ScheduleUrlEvent(v->id);
  }
}

- (void)webView:(WKWebView*)webView
    didReceiveAuthenticationChallenge:(NSURLAuthenticationChallenge*)challenge
                    completionHandler:
                        (void (^)(NSURLSessionAuthChallengeDisposition,
                                  NSURLCredential*))completionHandler {
  if (![challenge.protectionSpace.authenticationMethod
          isEqualToString:NSURLAuthenticationMethodServerTrust]) {
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
    return;
  }
  SecTrustRef trust = challenge.protectionSpace.serverTrust;
  if (!trust) {
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
    return;
  }
  CFErrorRef cf_err = nullptr;
  bool trusted = SecTrustEvaluateWithError(trust, &cf_err);
  if (trusted) {
    if (cf_err)
      CFRelease(cf_err);
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
    return;
  }
  std::vector<std::string> errors = ClassifyTrustError(cf_err);
  if (cf_err)
    CFRelease(cf_err);

  ChildView* v = Find(self.viewId);
  if (!v || CountPendingCertErrorsForView(v->id) >=
                LAUFEY_WEBVIEW_MAX_PENDING_CERT_ERRORS) {
    completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge,
                      nil);
    return;
  }
  std::vector<std::string> chain = ExtractTrustChainB64(trust);
  std::string host = Utf8(challenge.protectionSpace.host);
  std::string url = Utf8(webView.URL.absoluteString);
  if (url.empty() && !host.empty())
    url = "https://" + host + "/";
  uint64_t req_id = NextCertErrorId();
  PendingCertError pending;
  pending.id = req_id;
  pending.view_id = v->id;
  pending.trust = (SecTrustRef)CFRetain(trust);
  pending.completion = [completionHandler copy];
  PendingCertErrors()[req_id] = std::move(pending);
  v->last_cert_errors = errors;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_CERT_ERROR,
       laufey_common::WebViewCertErrorJson(req_id, "requested", url, host, true,
                                           errors, chain));
}

- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)nav {
  if (ChildView* v = Find(self.viewId)) {
    SetLoad(v, "complete", Utf8(webView.URL.absoluteString));
    ScheduleUrlEvent(v->id);
  }
}

- (void)failed:(WKWebView*)webView error:(NSError*)error {
  ChildView* v = Find(self.viewId);
  if (!v)
    return;
  const char* code = LoadErrorCode(error);
  if (!code) {
    // Stopped, replaced or refused: no "failed"; the view is not loading
    // this navigation any more.
    if (!webView.isLoading)
      v->load = "complete";
    return;
  }
  NSString* failing = error.userInfo[NSURLErrorFailingURLStringErrorKey];
  std::string url = failing ? Utf8(failing) : Utf8(webView.URL.absoluteString);
  SetLoad(v, "failed", url, code, Utf8(error.localizedDescription));
}

- (void)webView:(WKWebView*)webView
    didFailProvisionalNavigation:(WKNavigation*)navigation
                       withError:(NSError*)error {
  [self failed:webView error:error];
}

- (void)webView:(WKWebView*)webView
    didFailNavigation:(WKNavigation*)navigation
            withError:(NSError*)error {
  [self failed:webView error:error];
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView*)webView {
  laufey_webauthn_mac::DocumentChanging((__bridge void*)webView);
  laufey_autofill_mac::DocumentCommitted((__bridge void*)webView);
  laufey_fedcm_mac::DocumentCommitted((__bridge void*)webView);
  if (ChildView* v = Find(self.viewId)) {
    const char* reason = v->terminating ? "killed" : "crash";
    v->terminating = false;
    v->responsive = true;
    v->missed_heartbeats = 0;
    v->heartbeat_in_flight = false;
    CancelPendingCertErrorsOfView(v->id);
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_PROCESS_TERMINATED,
         laufey_common::WebViewProcessTerminatedJson(reason, false, 0));
    SetLoad(v, "failed", Utf8(webView.URL.absoluteString), "failed",
            "the page's web content process ended");
  }
}

// --- WKUIDelegate ---

- (WKWebView*)webView:(WKWebView*)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)action
                    windowFeatures:(WKWindowFeatures*)features {
  ChildView* v = Find(self.viewId);
  if (!v)
    return nil;
  std::string url = Utf8(action.request.URL.absoluteString);
  if (url.empty())
    url = "about:blank";
  bool popup = features.width != nil || features.height != nil ||
               features.x != nil || features.y != nil;
  switch (v->options.popups) {
    case laufey_common::WebViewPopups::kSameView:
      if (laufey_common::IsAllowedWebViewUrl(url))
        [webView loadRequest:action.request];
      break;
    case laufey_common::WebViewPopups::kBrowser:
      OpenInBrowser(url);
      break;
    case laufey_common::WebViewPopups::kWindow:
      // A view of its own in a new window: WebKit loads the request there,
      // and the page keeps window.opener.
      if (WKWebView* opened = laufey_child_webview_mac::OpenPopupWindow(
              v, configuration, url, features))
        return opened;
      [[fallthrough]];  // none could open: refused as under "deny"
    case laufey_common::WebViewPopups::kDeny:
      if (ChildView* still = Find(self.viewId))
        Emit(still->id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
             laufey_common::WebViewNewWindowJson(url, popup));
      break;
  }
  return nil;  // no second web view: the page's window.open() gets null
}

// The page called window.close(): a popup's view closes with its window
// (WebKit asks only of a view a script opened).
- (void)webViewDidClose:(WKWebView*)webView {
  ChildView* v = Find(self.viewId);
  if (!v || !v->options.popup_window)
    return;
  uint32_t id = v->id;
  // Not inside the view's own delegate call: from the queue.
  dispatch_async(dispatch_get_main_queue(), ^{
    laufey_child_webview_mac::Close(id);
  });
}

- (void)webView:(WKWebView*)webView
    requestMediaCapturePermissionForOrigin:(WKSecurityOrigin*)origin
                          initiatedByFrame:(WKFrameInfo*)frame
                                      type:(WKMediaCaptureType)type
                           decisionHandler:
                               (void (^)(WKPermissionDecision))decisionHandler
    API_AVAILABLE(macos(12.0)) {
  ChildView* v = Find(self.viewId);
  if (v && v->options.permissions == laufey_common::WebViewPermissions::kApp) {
    // The app answers (API 59); WebKit's own prompt never shows.
    if (WaitingAppPermissions(v->id) >=
        LAUFEY_WEBVIEW_MAX_PENDING_PERMISSIONS) {
      decisionHandler(WKPermissionDecisionDeny);
      return;
    }
    laufey_common::WebViewPermissionFields f;
    f.id = laufey_common::NextWebViewPermissionId();
    f.origin = SecurityOriginString(origin);
    switch (type) {
      case WKMediaCaptureTypeCamera:
        f.permissions = {laufey_common::kWebViewPermissionCamera};
        break;
      case WKMediaCaptureTypeMicrophone:
        f.permissions = {laufey_common::kWebViewPermissionMicrophone};
        break;
      case WKMediaCaptureTypeCameraAndMicrophone:
        f.permissions = {laufey_common::kWebViewPermissionCamera,
                         laufey_common::kWebViewPermissionMicrophone};
        break;
      default:
        decisionHandler(WKPermissionDecisionDeny);
        return;
    }
    if (frame) {
      f.frame_is_main = frame.isMainFrame ? 1 : 0;
      f.frame_origin = SecurityOriginString(frame.securityOrigin);
    }
    AppPermission p;
    p.id = f.id;
    p.view_id = v->id;
    p.decide = ^(BOOL allow) {
      decisionHandler(allow ? WKPermissionDecisionGrant
                            : WKPermissionDecisionDeny);
    };
    AppPermissions()[p.id] = p;
    Emit(v->id, LAUFEY_WEBVIEW_EVENT_PERMISSION_REQUEST,
         laufey_common::WebViewPermissionRequestJson(f));
    return;
  }
  bool ask =
      v && v->options.permissions == laufey_common::WebViewPermissions::kAsk;
  decisionHandler(ask ? WKPermissionDecisionPrompt : WKPermissionDecisionDeny);
}

- (void)alertFor:(WKWebView*)webView
         message:(NSString*)message
         buttons:(NSArray<NSString*>*)buttons
           input:(NSString*)input
            done:(void (^)(NSModalResponse, NSString*))done {
  NSAlert* alert = [[NSAlert alloc] init];
  alert.messageText = webView.URL.host ?: @"";
  alert.informativeText = message ?: @"";
  for (NSString* b in buttons)
    [alert addButtonWithTitle:b];
  NSTextField* field = nil;
  if (input) {
    field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 300, 24)];
    field.stringValue = input;
    alert.accessoryView = field;
  }
  NSWindow* window = webView.window;
  if (!window) {
    NSModalResponse r = [alert runModal];
    done(r, field.stringValue);
    return;
  }
  [alert beginSheetModalForWindow:window
                completionHandler:^(NSModalResponse r) {
                  done(r, field.stringValue);
                }];
}

- (void)webView:(WKWebView*)webView
    runJavaScriptAlertPanelWithMessage:(NSString*)message
                      initiatedByFrame:(WKFrameInfo*)frame
                     completionHandler:(void (^)(void))completionHandler {
  [self alertFor:webView
         message:message
         buttons:@[ @"OK" ]
           input:nil
            done:^(NSModalResponse, NSString*) {
              completionHandler();
            }];
}

- (void)webView:(WKWebView*)webView
    runJavaScriptConfirmPanelWithMessage:(NSString*)message
                        initiatedByFrame:(WKFrameInfo*)frame
                       completionHandler:(void (^)(BOOL))completionHandler {
  [self alertFor:webView
         message:message
         buttons:@[ @"OK", @"Cancel" ]
           input:nil
            done:^(NSModalResponse r, NSString*) {
              completionHandler(r == NSAlertFirstButtonReturn);
            }];
}

- (void)webView:(WKWebView*)webView
    runJavaScriptTextInputPanelWithPrompt:(NSString*)prompt
                              defaultText:(NSString*)defaultText
                         initiatedByFrame:(WKFrameInfo*)frame
                        completionHandler:
                            (void (^)(NSString*))completionHandler {
  [self alertFor:webView
         message:prompt
         buttons:@[ @"OK", @"Cancel" ]
           input:defaultText ?: @""
            done:^(NSModalResponse r, NSString* text) {
              completionHandler(r == NSAlertFirstButtonReturn ? text : nil);
            }];
}

// --- Console shim ---

- (void)userContentController:(WKUserContentController*)controller
      didReceiveScriptMessage:(WKScriptMessage*)message {
  ChildView* v = Find(self.viewId);
  if (!v || !message.frameInfo.isMainFrame ||
      ![message.body isKindOfClass:[NSDictionary class]])
    return;
  if ([message.name isEqualToString:kContextMenuHandler]) {
    [self contextMenu:v body:message.body];
    return;
  }
  if ([message.name isEqualToString:kMediaStateHandler]) {
    [self mediaState:v body:message.body];
    return;
  }
  int64_t second = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  if (second != v->console_second) {
    v->console_second = second;
    v->console_count = 0;
  }
  if (++v->console_count > kConsolePerSecond)
    return;
  NSDictionary* body = message.body;
  auto str = [&](NSString* key) {
    id value = body[key];
    return [value isKindOfClass:[NSString class]] ? Utf8(value) : std::string();
  };
  std::string level = str(@"level");
  std::string text = str(@"message");
  if (text.size() > kConsoleMaxBytes)
    text.resize(kConsoleMaxBytes);
  id line = body[@"line"];
  int line_number = [line isKindOfClass:[NSNumber class]] ? [line intValue] : 0;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_CONSOLE,
       laufey_common::WebViewConsoleJson(level.c_str(), text, str(@"source"),
                                         line_number));
}

// --- Context-menu listener ---

// The listener's message, checked field by field (the page can post to the
// handler too: anything malformed is dropped).
- (void)contextMenu:(ChildView*)v body:(NSDictionary*)body {
  int64_t second = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  if (second != v->context_second) {
    v->context_second = second;
    v->context_count = 0;
  }
  if (++v->context_count > kContextMenuPerSecond)
    return;
  id x = body[@"x"];
  id y = body[@"y"];
  id editable = body[@"isEditable"];
  if (![x isKindOfClass:[NSNumber class]] ||
      ![y isKindOfClass:[NSNumber class]] ||
      ![editable isKindOfClass:[NSNumber class]] ||
      !std::isfinite([x doubleValue]) || !std::isfinite([y doubleValue]))
    return;
  bool ok = true;
  auto str = [&](NSString* key) {
    id value = body[key];
    if (value && ![value isKindOfClass:[NSString class]]) {
      ok = false;
      return std::string();
    }
    return Truncated(Utf8(value), kContextFieldMaxBytes);
  };
  laufey_common::WebViewContextMenuFields f;
  // clientX / clientY are CSS px of the zoomed page: the view's own CSS px
  // are those times the page zoom.
  double zoom = 1;
  if (@available(macOS 11.0, *))
    zoom = v->view.pageZoom;
  f.x = [x doubleValue] * zoom;
  f.y = [y doubleValue] * zoom;
  f.link_url = str(@"linkUrl");
  f.image_url = str(@"imageUrl");
  f.selection_text = str(@"selectionText");
  f.is_editable = [editable boolValue];
  std::string media = str(@"mediaType");
  if (!ok)
    return;
  for (const char* known : {"image", "video", "audio", "canvas", "plugin"}) {
    if (media == known)
      f.media_type = known;
  }
  if (!media.empty() && !f.media_type)
    return;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_CONTEXT_MENU,
       laufey_common::WebViewContextMenuJson(f));
}

- (void)mediaState:(ChildView*)v body:(NSDictionary*)body {
  id playing = body[@"playing"];
  id audible = body[@"audible"];
  id pip = body[@"pip"];
  id title = body[@"title"];
  id artist = body[@"artist"];
  id artwork = body[@"artwork"];
  bool was_pip = v->media_pip;
  if ([playing isKindOfClass:[NSNumber class]])
    v->media_playing = [playing boolValue];
  if ([audible isKindOfClass:[NSNumber class]])
    v->media_audible = [audible boolValue];
  if ([pip isKindOfClass:[NSNumber class]])
    v->media_pip = [pip boolValue];
  if (was_pip && !v->media_pip)
    RefreshViewAfterMediaTransition(v);
  if ([title isKindOfClass:[NSString class]])
    v->media_title = Truncated(Utf8(title), 512);
  if ([artist isKindOfClass:[NSString class]])
    v->media_artist = Truncated(Utf8(artist), 512);
  if ([artwork isKindOfClass:[NSString class]])
    v->media_artwork = Truncated(Utf8(artwork), 1024);
  EmitMediaStateIfChanged(v);
  UpdateNowPlayingForActiveView();
}

@end

namespace laufey_child_webview_mac {

uint32_t Capabilities() {
  uint32_t caps =
      LAUFEY_WEBVIEW_CAP_SUPPORTED | LAUFEY_WEBVIEW_CAP_CAPTURE |
      LAUFEY_WEBVIEW_CAP_Z_ORDER |
      (LAUFEY_WEBVIEW_ENGINE_WKWEBVIEW << LAUFEY_WEBVIEW_ENGINE_SHIFT);
  // Page-world scripts (the context-menu listener, the clipboard shim).
  caps |= LAUFEY_WEBVIEW_CAP_CONTEXT_MENU | LAUFEY_WEBVIEW_CAP_CLIPBOARD;
  if (@available(macOS 11.0, *)) {
    caps |= LAUFEY_WEBVIEW_CAP_EVALUATE | LAUFEY_WEBVIEW_CAP_ZOOM |
            LAUFEY_WEBVIEW_CAP_FIND | LAUFEY_WEBVIEW_CAP_PRINT;
  }
  if ([WKWebView
          instancesRespondToSelector:NSSelectorFromString(@"_inspector")])
    caps |= LAUFEY_WEBVIEW_CAP_DEVTOOLS;
  // LaufeyChildWebView's key handling.
  caps |= LAUFEY_WEBVIEW_CAP_MENU_ACCELERATORS |
          LAUFEY_WEBVIEW_CAP_FORWARD_KEYS | LAUFEY_WEBVIEW_CAP_UNHANDLED_KEYS |
          LAUFEY_WEBVIEW_CAP_FORWARD_KEYS_BEFORE_MENU |
          LAUFEY_WEBVIEW_CAP_KEY_UP | LAUFEY_WEBVIEW_CAP_BLUR;
  if (HasPersistentStores())
    caps |= LAUFEY_WEBVIEW_CAP_PERSISTENT_PARTITIONS;
  if (@available(macOS 12.0, *)) {
    // requestMediaCapturePermissionForOrigin: the prompt, or the app's
    // answer (API 59).
    caps |= LAUFEY_WEBVIEW_CAP_PERMISSION_PROMPTS |
            LAUFEY_WEBVIEW_CAP_PERMISSION_REQUESTS;
  }
  // "allowPopups": "window": createWebViewWithConfiguration's popup view in
  // a window of its own (OpenPopupWindow).
  caps |= LAUFEY_WEBVIEW_CAP_POPUP_WINDOWS;
  // WKDownload (API 59). No LAUFEY_WEBVIEW_CAP_DOWNLOAD_PAUSE: a WKDownload
  // can only be cancelled with resume data, which resumes only where the
  // server allows ranges, so a pause could lose the download.
  if (@available(macOS 11.3, *))
    caps |= LAUFEY_WEBVIEW_CAP_DOWNLOAD_EVENTS;
  // WebAuthn for a third-party site: WebKit hands a page's ceremony to
  // AuthenticationServices' web-browser providers (clientData, macOS 13.5+),
  // which take an arbitrary RP ID only from a process signed with the
  // web-browser public-key-credential entitlement. Without it a view's page
  // can still use an RP the app's associated domains list (webcredentials:),
  // which this bit does not describe.
  if (@available(macOS 13.5, *)) {
    caps |= laufey_common::WebViewWebAuthnCapabilities(
        laufey_common::PasskeyCapabilitiesMac(),
        laufey_common::HasWebBrowserPublicKeyCredentialEntitlement());
  }
  // The app's WebAuthn provider (API 63; webauthn_bridge_mac.h), macOS 11+.
  caps |= laufey_webauthn_mac::Capabilities();
  // removeDataOfTypes:modifiedSince: on the partition's store (API 65).
  caps |= LAUFEY_WEBVIEW_CAP_CLEAR_DATA;
  // WKContentRuleListStore + WKUserContentController (API 66).
  caps |= LAUFEY_WEBVIEW_CAP_CONTENT_BLOCKING;
  return caps;
}

uint32_t ContentRuleActions() {
  // WebKit's own content blocker: every action laufey accepts.
  return LAUFEY_CONTENT_RULE_ALL;
}

void CompileContentRules(
    const std::string& identifier, const std::string& json,
    std::function<void(int32_t, const std::string&)> then) {
  auto done =
      std::make_shared<std::function<void(int32_t, const std::string&)>>(
          std::move(then));
  CompileNamed(
      identifier, json,
      [identifier, json, done](WKContentRuleList* list, NSError* error) {
        if (list) {
          // A new list: its old variants are stale (compiled again for the
          // views that need them).
          DropVariants(identifier);
          RuleLists()[NS(identifier)] = list;
          RuleSources()[identifier] = json;
          ++g_rules_generation;
          (*done)(LAUFEY_WEBVIEW_OK, "");
          return;
        }
        std::string why =
            error ? Utf8(error.localizedDescription) : std::string("not UTF-8");
        bool invalid =
            !error || ([error.domain isEqualToString:WKErrorDomain] &&
                       error.code == WKErrorContentRuleListStoreCompileFailed);
        (*done)(invalid ? LAUFEY_WEBVIEW_INVALID : LAUFEY_WEBVIEW_FAILED,
                "WebKit could not compile the rule list: " + why);
      });
}

void RemoveContentRules(const std::string& identifier,
                        std::function<void()> then) {
  RuleSources().erase(identifier);
  DropVariants(identifier);
  [RuleLists() removeObjectForKey:NS(identifier)];
  ++g_rules_generation;
  ApplyAll();
  auto done = std::make_shared<std::function<void()>>(std::move(then));
  [RuleStore()
      removeContentRuleListForIdentifier:RuleStoreIdentifier(identifier)
                       completionHandler:^(NSError*) {
                         // Off every view already: a store file left behind
                         // is replaced by the next list of that name.
                         dispatch_async(dispatch_get_main_queue(), ^{
                           (*done)();
                         });
                       }];
}

void ApplyContentRules() {
  ApplyAll();
}

namespace {

// A view's WKWebView, set up and recorded under `id` (the sink already
// added), not yet in a window. `base`: the configuration WebKit gave a popup
// (its store, process pool and opener), else a new one for the partition.
LaufeyChildWebView* MakeView(uint32_t id, uint32_t window_id,
                             WKWebViewConfiguration* base,
                             const WebViewOptions& options,
                             uint32_t opener_id) {
  WKWebViewConfiguration* config = base;
  if (!config) {
    config = [[WKWebViewConfiguration alloc] init];
    config.websiteDataStore = StoreFor(options.partition);
    if (options.isolated_process) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      config.processPool = [[WKProcessPool alloc] init];
#pragma clang diagnostic pop
    }
  } else {
    // A popup's own scripts and handlers (the opener's report to it).
    config.userContentController = [[WKUserContentController alloc] init];
  }
  LaufeyChildWebViewDelegate* delegate =
      [[LaufeyChildWebViewDelegate alloc] init];
  delegate.viewId = id;
  WKUserScript* shim = [[WKUserScript alloc]
        initWithSource:kConsoleShim
         injectionTime:WKUserScriptInjectionTimeAtDocumentStart
      forMainFrameOnly:YES];
  [config.userContentController addUserScript:shim];
  [config.userContentController addScriptMessageHandler:delegate
                                                   name:kConsoleHandler];
  NSString* menu = [kContextMenuShim
      stringByAppendingString:options.app_context_menu ? @"(true);"
                                                       : @"(false);"];
  [config.userContentController
      addUserScript:
          [[WKUserScript alloc]
                initWithSource:menu
                 injectionTime:WKUserScriptInjectionTimeAtDocumentStart
              forMainFrameOnly:NO]];
  [config.userContentController addScriptMessageHandler:delegate
                                                   name:kContextMenuHandler];
  [config.userContentController
      addUserScript:
          [[WKUserScript alloc]
                initWithSource:kMediaStateShim
                 injectionTime:WKUserScriptInjectionTimeAtDocumentStart
              forMainFrameOnly:YES]];
  [config.userContentController addScriptMessageHandler:delegate
                                                   name:kMediaStateHandler];
  @try {
    [config.preferences setValue:@YES
                          forKey:@"allowsPictureInPictureMediaPlayback"];
  } @catch (NSException*) {
  }
  if (@available(macOS 12.3, *)) {
    config.preferences.elementFullscreenEnabled = YES;
  }
  @try {
    [config.preferences setValue:@YES forKey:@"fullScreenEnabled"];
  } @catch (NSException*) {
  }
  AttachExtensionControllerToConfig(config, options.partition);
  if (!options.clipboard_read || !options.clipboard_write) {
    NSString* clip = [kClipboardShim
        stringByAppendingFormat:@"(%@, %@);",
                                options.clipboard_read ? @"true" : @"false",
                                options.clipboard_write ? @"true" : @"false"];
    [config.userContentController
        addUserScript:
            [[WKUserScript alloc]
                  initWithSource:clip
                   injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                forMainFrameOnly:NO]];
  }
  if (options.clipboard_read) {
    // Reads without WebKit's Paste callout (the private preferences wry
    // sets too; absent ones are skipped).
    for (NSString* key in
         @[ @"javaScriptCanAccessClipboard", @"DOMPasteAllowed" ]) {
      @try {
        [config.preferences setValue:@YES forKey:key];
      } @catch (NSException*) {
      }
    }
  }
  // "allowPopups": "window": only a popup a user action started opens one
  // (WebKit's default on macOS lets a page open them at will).
  if (options.popups == laufey_common::WebViewPopups::kWindow)
    config.preferences.javaScriptCanOpenWindowsAutomatically = NO;
  bool initial_inspectable = options.has_inspectable
                                 ? options.inspectable
                                 : laufey_common::LaunchInspectable();
  // Web Inspector before macOS 13.3 (`inspectable` below after it), as for
  // the window's page.
  @try {
    [config.preferences setValue:@(initial_inspectable)
                          forKey:@"developerExtrasEnabled"];
  } @catch (NSException*) {
  }

  // API 73: autoplay policy.
  if (options.has_autoplay_policy) {
    switch (options.autoplay_policy) {
      case laufey_common::AutoplayPolicy::Allow:
        config.mediaTypesRequiringUserActionForPlayback =
            WKAudiovisualMediaTypeNone;
        break;
      case laufey_common::AutoplayPolicy::UserGesture:
        config.mediaTypesRequiringUserActionForPlayback =
            WKAudiovisualMediaTypeAll;
        break;
      case laufey_common::AutoplayPolicy::NoAudio:
        config.mediaTypesRequiringUserActionForPlayback =
            WKAudiovisualMediaTypeAudio;
        break;
    }
  }

  LaufeyChildWebView* view =
      [[LaufeyChildWebView alloc] initWithFrame:NSZeroRect
                                  configuration:config];
  view.laufeyViewId = id;
  // API 73: initial background color (prevents default white flash before first
  // document commit; the page's own CSS background still renders on top).
  if (options.has_background_color) {
    const auto& c = options.background_color;
    if (c.a == 0) {
      @try {
        [view setValue:@NO forKey:@"drawsBackground"];
      } @catch (NSException*) {
      }
      if (@available(macOS 12.0, *)) {
        view.underPageBackgroundColor = [NSColor clearColor];
      }
    } else {
      NSColor* bg = [NSColor colorWithSRGBRed:c.r / 255.0
                                        green:c.g / 255.0
                                         blue:c.b / 255.0
                                        alpha:c.a / 255.0];
      @try {
        [view setValue:@NO forKey:@"drawsBackground"];
      } @catch (NSException*) {
      }
      view.wantsLayer = YES;
      view.layer.backgroundColor = bg.CGColor;
      if (@available(macOS 12.0, *)) {
        view.underPageBackgroundColor = bg;
      }
    }
  }
  // WebAuthn through the app's provider (API 63; webauthn_bridge_mac.h).
  laufey_webauthn_mac::Attach((__bridge void*)view, window_id, id);
  // The autofill hook (API 67; autofill_bridge_mac.h).
  laufey_autofill_mac::Attach((__bridge void*)view, window_id, id,
                              options.partition.c_str());
  // FedCM, the browser role (API 68; fedcm_bridge_mac.h).
  laufey_fedcm_mac::Attach((__bridge void*)view, window_id, id,
                           options.partition.c_str());
  view.navigationDelegate = delegate;
  view.UIDelegate = delegate;
  if (!options.user_agent.empty())
    view.customUserAgent = NS(options.user_agent);
  // Web Inspector follows per-view inspectability or LAUFEY_INSPECTABLE.
  if (@available(macOS 13.3, *))
    view.inspectable = initial_inspectable;
  for (NSString* key in @[ @"title", @"URL", @"canGoBack", @"canGoForward" ])
    [view addObserver:delegate forKeyPath:key options:0 context:nullptr];
  bool observing_fullscreen_state = false;
  if (@available(macOS 13.0, *)) {
    [view addObserver:delegate
           forKeyPath:@"fullscreenState"
              options:0
              context:nullptr];
    observing_fullscreen_state = true;
  }

  ChildView& v = Views()[id];
  v.id = id;
  v.window_id = window_id;
  v.view = view;
  v.delegate = delegate;
  v.options = options;
  v.bounds = options.bounds;
  v.visible = options.visible;
  v.inspectable = initial_inspectable;
  v.allowed_file_root = options.read_access_url;
  v.observing_fullscreen_state = observing_fullscreen_state;
  // Content blocking (API 66) & privacy policy (API 69) before the first load.
  laufey_common::ContentRules::Instance().NoteView(id, options.partition,
                                                   opener_id);
  ApplyGpcTo(&v);
  ApplyContentRulesTo(&v);
  NotifyExtensionTabOpened(id, options.partition);
  // Lightweight isolated-world heartbeat for hang detection (API 69).
  if (@available(macOS 11.0, *)) {
    uint32_t captured_id = id;
    v.heartbeat_timer = [NSTimer
        scheduledTimerWithTimeInterval:5.0
                               repeats:YES
                                 block:^(NSTimer* timer) {
                                   (void)timer;
                                   ChildView* cv = Find(captured_id);
                                   if (!cv || !cv->view || !cv->visible ||
                                       cv->suspended)
                                     return;
                                   if (cv->heartbeat_in_flight) {
                                     cv->missed_heartbeats++;
                                     if (cv->missed_heartbeats >= 2 &&
                                         cv->responsive) {
                                       cv->responsive = false;
                                       Emit(
                                           captured_id,
                                           LAUFEY_WEBVIEW_EVENT_RESPONSIVE,
                                           laufey_common::WebViewResponsiveJson(
                                               false));
                                     }
                                     return;
                                   }
                                   cv->heartbeat_in_flight = true;
                                   [cv->view
                                       evaluateJavaScript:@"1"
                                                  inFrame:nil
                                           inContentWorld:
                                               [WKContentWorld
                                                   worldWithName:
                                                       @"laufey-webview-"
                                                       @"heartbeat"]
                                        completionHandler:^(::id res,
                                                            NSError* err) {
                                          (void)res;
                                          (void)err;
                                          ChildView* done_v = Find(captured_id);
                                          if (!done_v)
                                            return;
                                          done_v->heartbeat_in_flight = false;
                                          done_v->missed_heartbeats = 0;
                                          if (!done_v->responsive) {
                                            done_v->responsive = true;
                                            Emit(
                                                captured_id,
                                                LAUFEY_WEBVIEW_EVENT_RESPONSIVE,
                                                laufey_common::
                                                    WebViewResponsiveJson(
                                                        true));
                                          }
                                        }];
                                 }];
  }
  return view;
}

void AddToPage(ChildView* v, NSView* page_view) {
  KeepPageMovesOffChildren(page_view);
  [page_view addSubview:v->view];
  ApplyFrame(v);
  v->view.hidden = !v->visible;
}

// The window's page WKWebView (WKWebViewBackend's), for a popup's window.
std::function<void*(uint32_t)>& PageViewLookup() {
  static auto* lookup = new std::function<void*(uint32_t)>();
  return *lookup;
}

}  // namespace

WKWebView* OpenPopupWindow(ChildView* opener,
                           WKWebViewConfiguration* configuration,
                           const std::string& url, WKWindowFeatures* features) {
  if (!laufey_common::IsAllowedWebViewNavigation(url) ||
      !WebViewSinks::Instance().CanAddPopup(opener->id) || !PageViewLookup())
    return nil;
  laufey_common::WebViewPopupFeatures f;
  f.has_x = features.x != nil;
  f.x = features.x.doubleValue;
  f.has_y = features.y != nil;
  f.y = features.y.doubleValue;
  f.has_width = features.width != nil;
  f.width = features.width.doubleValue;
  f.has_height = features.height != nil;
  f.height = features.height.doubleValue;
  uint32_t window_id = laufey_common::CreateWebViewPopupWindow(
      laufey_common::WebViewPopupWindowGeometry(f));
  if (!window_id)
    return nil;
  uint32_t opener_id = opener->id;
  uint32_t id = WebViewSinks::Instance().AddPopup(window_id, opener_id);
  if (!id) {
    laufey_common::CloseWebViewPopupWindow(window_id);
    return nil;
  }
  WebViewOptions options = opener->options;
  options.url = url;
  options.bounds = {};
  options.visible = true;
  options.popup_window = true;
  LaufeyChildWebView* view =
      MakeView(id, window_id, configuration, options, opener_id);
  Emit(opener_id, LAUFEY_WEBVIEW_EVENT_NEW_WINDOW,
       laufey_common::WebViewPopupWindowJson(url, window_id, id));
  // The window is built by a main-queue block CreateWindowEx queued: this one
  // runs after it.
  dispatch_async(dispatch_get_main_queue(), ^{
    ChildView* v = Find(id);
    if (!v)
      return;
    NSView* page = (__bridge NSView*)PageViewLookup()(window_id);
    if (!page) {
      laufey_child_webview_mac::Close(id);  // the window never opened
      return;
    }
    AddToPage(v, page);
    if (NSWindow* window = page.window)
      [window makeFirstResponder:v->view];
  });
  return view;
}

void ClearData(const laufey_common::WebViewClearRequest& request,
               laufey_webview_clear_data_fn done, void* user_data) {
  auto join =
      laufey_common::WebViewClearJoin::Create(request.kinds, done, user_data);
  join->Unsupported(LAUFEY_WEBVIEW_CLEAR_HISTORY,
                    "WebKit keeps visited links outside the website data "
                    "store, with no API to clear them");
  // WKWebView saves no passwords or form autofill: nothing to clear.
  NSSet<NSString*>* types =
      ClearDataTypes(join->Remaining() & ~LAUFEY_WEBVIEW_CLEAR_PASSWORDS);
  if (types.count == 0) {
    join->Seal();
    return;
  }
  NSDate* since =
      request.since_ms > 0
          ? [NSDate dateWithTimeIntervalSince1970:static_cast<double>(
                                                      request.since_ms) /
                                                  1000.0]
          : [NSDate distantPast];
  void (^clear)(WKWebsiteDataStore*) = ^(WKWebsiteDataStore* store) {
    join->Begin();
    [store removeDataOfTypes:types
               modifiedSince:since
           completionHandler:^{
             join->End();
           }];
  };
  std::string partition = request.partition;
  WKWebsiteDataStore* store = Stores()[NS(partition)];
  if (store) {
    clear(store);
    join->Seal();
    return;
  }
  // No store made since launch: an in-memory partition holds nothing; a
  // persistent one (macOS 14+) is opened only when it is on disk.
  if (laufey_common::IsEphemeralPartition(partition) ||
      !HasPersistentStores()) {
    join->Seal();
    return;
  }
  if (@available(macOS 14.0, *)) {
    NSUUID* uuid = [[NSUUID alloc]
        initWithUUIDString:NS(laufey_common::PartitionUuidString(partition))];
    join->Begin();
    [WKWebsiteDataStore
        fetchAllDataStoreIdentifiers:^(NSArray<NSUUID*>* identifiers) {
          void (^found)(void) = ^{
            if (uuid && [identifiers containsObject:uuid])
              clear(StoreFor(partition));
            join->End();
          };
          if ([NSThread isMainThread])
            found();
          else
            dispatch_async(dispatch_get_main_queue(), found);
        }];
  }
  join->Seal();
}

uint32_t Create(uint32_t window_id, void* page_view_ptr,
                const WebViewOptions& options, laufey_webview_event_fn on_event,
                void* user_data, int32_t* status_out) {
  NSView* page_view = (__bridge NSView*)page_view_ptr;
  if (!page_view) {
    *status_out = LAUFEY_WEBVIEW_NO_WINDOW;
    return 0;
  }
  uint32_t id = WebViewSinks::Instance().Add(window_id, on_event, user_data);
  if (!id) {
    *status_out = LAUFEY_WEBVIEW_LIMIT;
    return 0;
  }
  @autoreleasepool {
    LaufeyChildWebView* view = MakeView(id, window_id, nil, options, 0);
    AddToPage(Find(id), page_view);
    if (!options.file_url.empty()) {
      NSURL* file_ns = [NSURL URLWithString:NS(options.file_url)];
      NSURL* root_ns = [NSURL URLWithString:NS(options.read_access_url)];
      if (file_ns && root_ns)
        [view loadFileURL:file_ns allowingReadAccessToURL:root_ns];
    } else {
      NSURL* url = [NSURL URLWithString:NS(options.url)];
      if (url)
        [view loadRequest:[NSURLRequest requestWithURL:url]];
    }
  }
  *status_out = LAUFEY_WEBVIEW_OK;
  return id;
}

void SetPageViewLookup(std::function<void*(uint32_t window_id)> lookup) {
  PageViewLookup() = std::move(lookup);
}

bool SetBounds(uint32_t id, double x, double y, double width, double height) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->bounds = {x, y, width, height};  // a popup's keeps filling its window
  ApplyFrame(v);
  return true;
}

bool SetVisible(uint32_t id, bool visible) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  bool was_hidden = v->view.hidden;
  v->visible = visible;
  if (!visible) {
    // The keyboard goes back to the page (FOCUS "hidden"), not wherever
    // AppKit would move a hidden first responder's focus.
    ReturnFocusToPage(v, laufey_common::kWebViewFocusHidden);
    v = Find(id);
    if (!v)
      return false;
  }
  if (IsInElementFullscreen(v))
    return true;
  v->view.hidden = v->suspended || !visible;
  if (visible && was_hidden && !v->suspended)
    RefreshViewAfterMediaTransition(v);
  return true;
}

int32_t Navigate(uint32_t id, const std::string& url) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  NSURL* nsurl = [NSURL URLWithString:NS(url)];
  if (!nsurl)
    return LAUFEY_WEBVIEW_NOT_ALLOWED_URL;
  v->allowed_file_root.clear();
  [v->view loadRequest:[NSURLRequest requestWithURL:nsurl]];
  return LAUFEY_WEBVIEW_OK;
}

bool Command(uint32_t id, int32_t command) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  switch (command) {
    case LAUFEY_WEBVIEW_COMMAND_BACK:
      if (v->view.canGoBack)
        [v->view goBack];
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FORWARD:
      if (v->view.canGoForward)
        [v->view goForward];
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD:
      [v->view reload];
      return true;
    case LAUFEY_WEBVIEW_COMMAND_RELOAD_IGNORE_CACHE:
      [v->view reloadFromOrigin];
      return true;
    case LAUFEY_WEBVIEW_COMMAND_STOP:
      [v->view stopLoading];
      return true;
    case LAUFEY_WEBVIEW_COMMAND_FOCUS:
      if (!v->visible || !v->view.window)
        return false;
      // The keyboard goes to the key window of the active app: bring the
      // window forward and key first (as a window's focus() does), then
      // make the view its first responder.
      if (!v->view.window.isKeyWindow || !NSApp.isActive)
        laufey_common::MacFocusWindow((__bridge void*)v->view.window);
      return [v->view.window makeFirstResponder:v->view];
    case LAUFEY_WEBVIEW_COMMAND_BLUR:
      ReturnFocusToPage(v, laufey_common::kWebViewFocusBlur);
      return true;
  }
  return false;
}

std::string State(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return "";
  laufey_common::WebViewStateFields s;
  s.url = Utf8(v->view.URL.absoluteString);
  s.title = Utf8(v->view.title);
  s.load = v->load;
  s.can_go_back = v->view.canGoBack;
  s.can_go_forward = v->view.canGoForward;
  s.visible = v->visible;
  s.bounds = v->bounds;
  s.z_order = WebViewSinks::Instance().ZOrderOf(id);
  return laufey_common::WebViewStateJson(s);
}

namespace {

// evaluateJavaScript's result as JSON.stringify writes it: NSNull / nil
// null, a non-finite number null, a date its ISO string; false for anything
// else WebKit hands back.
API_AVAILABLE(macos(11.0))
id JsonSafe(id value, int depth) {
  if (depth > 256)
    return nil;
  if (!value || value == [NSNull null])
    return [NSNull null];
  if ([value isKindOfClass:[NSString class]])
    return value;
  if ([value isKindOfClass:[NSNumber class]]) {
    NSNumber* n = value;
    if (CFGetTypeID((__bridge CFTypeRef)n) == CFBooleanGetTypeID())
      return n;
    return std::isfinite(n.doubleValue) ? n : (id)[NSNull null];
  }
  if ([value isKindOfClass:[NSDate class]]) {
    NSISO8601DateFormatter* f = [[NSISO8601DateFormatter alloc] init];
    f.formatOptions = NSISO8601DateFormatWithInternetDateTime |
                      NSISO8601DateFormatWithFractionalSeconds;
    f.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
    return [f stringFromDate:value];
  }
  if ([value isKindOfClass:[NSArray class]]) {
    NSMutableArray* out = [NSMutableArray array];
    for (id item in (NSArray*)value) {
      id safe = JsonSafe(item, depth + 1);
      if (!safe)
        return nil;
      [out addObject:safe];
    }
    return out;
  }
  if ([value isKindOfClass:[NSDictionary class]]) {
    NSMutableDictionary* out = [NSMutableDictionary dictionary];
    for (id key in (NSDictionary*)value) {
      id safe = JsonSafe(((NSDictionary*)value)[key], depth + 1);
      if (!safe)
        return nil;
      out[[key description]] = safe;
    }
    return out;
  }
  return nil;
}

// The script again, for a page whose CSP refuses eval: through
// evaluateJavaScript:inFrame:inContentWorld:, which no page CSP restricts
// (WebKit runs it as the embedder's script, not through eval). Its result is
// the classic script's completion value; a promise is not awaited (WebKit
// answers "unsupported type": NOT_SERIALIZABLE).
API_AVAILABLE(macos(11.0))
void EvaluateWithoutEval(uint32_t view_id, const std::string& script,
                         WKContentWorld* world, laufey_webview_eval_fn callback,
                         void* user_data) {
  ChildView* v = Find(view_id);
  if (!v) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, "the web view is closed");
    return;
  }
  [v->view
      evaluateJavaScript:NS(script)
                 inFrame:nil
          inContentWorld:world
       completionHandler:^(id result, NSError* error) {
         if (error) {
           bool unsupported =
               [error.domain isEqualToString:WKErrorDomain] &&
               error.code == WKErrorJavaScriptResultTypeIsUnsupported;
           NSString* message = error.userInfo[@"WKJavaScriptExceptionMessage"]
                                   ?: error.localizedDescription;
           std::string text =
               unsupported ? std::string("the result has no JSON form (under "
                                         "this page's Content-Security-Policy "
                                         "a promise is not awaited)")
                           : Utf8(message);
           callback(user_data,
                    unsupported ? LAUFEY_WEBVIEW_NOT_SERIALIZABLE
                                : LAUFEY_WEBVIEW_SCRIPT_ERROR,
                    text.c_str());
           return;
         }
         id safe = JsonSafe(result, 0);
         NSData* data = nil;
         if (safe) {
           @try {
             data = [NSJSONSerialization
                 dataWithJSONObject:safe
                            options:NSJSONWritingFragmentsAllowed |
                                    NSJSONWritingWithoutEscapingSlashes
                              error:nil];
           } @catch (NSException*) {
             data = nil;
           }
         }
         if (!data) {
           callback(user_data, LAUFEY_WEBVIEW_NOT_SERIALIZABLE,
                    "the result has no JSON form");
           return;
         }
         std::string json(static_cast<const char*>(data.bytes), data.length);
         callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
       }];
}

}  // namespace

void Evaluate(uint32_t view_id, const std::string& script,
              laufey_webview_eval_fn callback, void* user_data) {
  ChildView* v = Find(view_id);
  if (!v) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, "the web view is closed");
    return;
  }
  if (@available(macOS 11.0, *)) {
    NSString* body = NS(laufey_common::WebViewEvalScript(script));
    WKContentWorld* world = [WKContentWorld worldWithName:@"laufey-webview"];
    // The block outlives the caller's string.
    std::string source = script;
    [v->view
        callAsyncJavaScript:body
                  arguments:nil
                    inFrame:nil
             inContentWorld:world
          completionHandler:^(id result, NSError* error) {
            if (error || ![result isKindOfClass:[NSString class]]) {
              std::string message =
                  error ? Utf8(error.localizedDescription)
                        : std::string("the script's result could not be "
                                      "read");
              callback(user_data, LAUFEY_WEBVIEW_SCRIPT_ERROR, message.c_str());
              return;
            }
            std::string text;
            int32_t status =
                laufey_common::ParseWebViewEvalEnvelope(Utf8(result), &text);
            if (status == laufey_common::kWebViewEvalBlocked) {
              EvaluateWithoutEval(view_id, source, world, callback, user_data);
              return;
            }
            callback(user_data, status, text.c_str());
          }];
    return;
  }
  callback(user_data, LAUFEY_WEBVIEW_UNSUPPORTED,
           "evaluate needs macOS 11 or later");
}

void Capture(uint32_t id, int32_t format, int32_t quality, double scale,
             laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v) {
    callback(user_data, LAUFEY_WEBVIEW_CLOSED, nullptr, 0,
             "the web view is closed");
    return;
  }
  WKSnapshotConfiguration* config = [[WKSnapshotConfiguration alloc] init];
  // What is on screen now: no wait for the next layer commit (the snapshot
  // pattern swaps an image in while HTML covers the view; it must be fast).
  config.afterScreenUpdates = NO;
  if (scale > 0) {
    // snapshotWidth is in points; the image is backing-scale times that.
    CGFloat backing = v->view.window ? v->view.window.backingScaleFactor : 1;
    config.snapshotWidth = @(std::max(1.0, v->bounds.width * scale / backing));
  }
  bool jpeg = format == LAUFEY_WEBVIEW_CAPTURE_JPEG;
  [v->view takeSnapshotWithConfiguration:config
                       completionHandler:^(NSImage* image, NSError* error) {
                         if (!image) {
                           std::string message =
                               error ? Utf8(error.localizedDescription)
                                     : std::string("nothing to capture");
                           callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr,
                                    0, message.c_str());
                           return;
                         }
                         CGImageRef cg = [image CGImageForProposedRect:nullptr
                                                               context:nil
                                                                 hints:nil];
                         NSData* data =
                             cg ? EncodeImage(cg, jpeg, quality) : nil;
                         if (!data) {
                           callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr,
                                    0, "the image could not be encoded");
                           return;
                         }
                         callback(user_data, LAUFEY_WEBVIEW_OK,
                                  static_cast<const uint8_t*>(data.bytes),
                                  data.length, nullptr);
                       }];
}

bool Restack(const std::vector<uint32_t>& bottom_to_top) {
  NSWindow* window = nil;
  NSResponder* responder = nil;
  for (uint32_t id : bottom_to_top) {
    ChildView* v = Find(id);
    if (!v || !v->view.superview || IsInElementFullscreen(v))
      continue;
    if (!window) {
      window = v->view.window;
      responder = window.firstResponder;
    }
    // Re-adding a subview moves it to the top of its siblings, above the
    // page's own WKWebView content and the views added before it.
    [v->view.superview addSubview:v->view
                       positioned:NSWindowAbove
                       relativeTo:nil];
  }
  // Moving the focused view out and back drops its first responder status.
  if (window && responder && window.firstResponder != responder)
    [window makeFirstResponder:responder];
  return true;
}

namespace {

bool CloseView(uint32_t id, bool close_popup_window) {
  auto it = Views().find(id);
  if (it == Views().end())
    return false;
  ChildView v = it->second;
  Views().erase(it);
  @autoreleasepool {
    if (v.heartbeat_timer) {
      [v.heartbeat_timer invalidate];
      v.heartbeat_timer = nil;
    }
    for (NSString* key in @[ @"title", @"URL", @"canGoBack", @"canGoForward" ])
      [v.view removeObserver:v.delegate forKeyPath:key];
    if (v.observing_fullscreen_state)
      [v.view removeObserver:v.delegate forKeyPath:@"fullscreenState"];
    [v.view.configuration.userContentController
        removeScriptMessageHandlerForName:kConsoleHandler];
    [v.view.configuration.userContentController
        removeScriptMessageHandlerForName:kContextMenuHandler];
    [v.view.configuration.userContentController
        removeScriptMessageHandlerForName:kMediaStateHandler];
    NotifyExtensionTabClosed(id, v.options.partition);
    ClearNowPlayingIfOwned(id);
    laufey_webauthn_mac::Detach((__bridge void*)v.view);
    laufey_autofill_mac::Detach((__bridge void*)v.view);
    laufey_fedcm_mac::Detach((__bridge void*)v.view);
    [v.view stopLoading];
    v.view.navigationDelegate = nil;
    v.view.UIDelegate = nil;
    if (v.view.window.firstResponder == v.view)
      [v.view.window makeFirstResponder:v.view.superview];
    [v.view removeFromSuperview];
  }
  // API 59 & 69: what the app was deciding ends before CLOSED.
  CancelAppDownloadsOfView(id);
  CancelAppPermissionsOfView(id);
  CancelPendingCertErrorsOfView(id);
  WebViewSinks::Instance().Close(id);
  // A popup's window goes with it, unless the window is what is closing.
  if (v.options.popup_window && close_popup_window)
    laufey_common::CloseWebViewPopupWindow(v.window_id);
  return true;
}

}  // namespace

bool Close(uint32_t id) {
  return CloseView(id, true);
}

bool SetZoom(uint32_t view_id, double factor) {
  ChildView* v = Find(view_id);
  if (!v)
    return false;
  if (@available(macOS 11.0, *)) {
    v->view.pageZoom = factor;
    return true;
  }
  return false;
}

double GetZoom(uint32_t view_id) {
  ChildView* v = Find(view_id);
  if (!v)
    return 0;
  if (@available(macOS 11.0, *))
    return v->view.pageZoom;
  return 0;
}

bool FindInPage(uint32_t view_id, const std::string& text, uint32_t flags) {
  ChildView* v = Find(view_id);
  if (!v)
    return false;
  if (@available(macOS 11.0, *)) {
    bool forward = (flags & LAUFEY_WEBVIEW_FIND_FORWARD) != 0;
    bool match_case = (flags & LAUFEY_WEBVIEW_FIND_MATCH_CASE) != 0;
    bool same = text == v->find_text && match_case == v->find_match_case;
    v->find_text = text;
    v->find_match_case = match_case;
    uint64_t gen = v->find_gen;
    NSString* needle = NS(text);
    WKFindConfiguration* config = [[WKFindConfiguration alloc] init];
    config.backwards = !forward;
    config.caseSensitive = match_case;
    config.wraps = YES;
    // WebKit selects the match and scrolls to it, and says only whether
    // there was one; the count comes from the page's text, and the active
    // match from the calls (completion handlers run in call order).
    [v->view findString:needle
        withConfiguration:config
        completionHandler:^(WKFindResult* result) {
          ChildView* view = Find(view_id);
          if (!view || view->find_gen != gen)
            return;
          if (!result.matchFound) {
            view->find_active = 0;
            Emit(view_id, LAUFEY_WEBVIEW_EVENT_FIND_RESULT,
                 laufey_common::WebViewFindResultJson(0, 0));
            return;
          }
          [view->view callAsyncJavaScript:kFindCountScript
              arguments:@{
                @"text" : needle,
                @"matchCase" : @(match_case)
              }
              inFrame:nil
              inContentWorld:[WKContentWorld
                                 worldWithName:@"laufey-webview-find"]
              completionHandler:^(id count, NSError*) {
                ChildView* cv = Find(view_id);
                if (!cv || cv->find_gen != gen)
                  return;
                // WebKit found one: at least one, whatever innerText shows.
                int matches = [count isKindOfClass:[NSNumber class]]
                                  ? std::max(1, [count intValue])
                                  : 1;
                int active = cv->find_active;
                if (!same || active < 1)
                  active = forward ? 1 : matches;
                else if (forward)
                  active = active >= matches ? 1 : active + 1;
                else
                  active = active <= 1 ? matches : active - 1;
                cv->find_active = std::min(active, matches);
                Emit(view_id, LAUFEY_WEBVIEW_EVENT_FIND_RESULT,
                     laufey_common::WebViewFindResultJson(matches,
                                                          cv->find_active));
              }];
        }];
    return true;
  }
  return false;
}

bool StopFindInPage(uint32_t view_id) {
  ChildView* v = Find(view_id);
  if (!v)
    return false;
  if (@available(macOS 11.0, *)) {
    v->find_text.clear();
    v->find_active = 0;
    ++v->find_gen;
    // The match is the page's selection: clearing it clears the highlight.
    [v->view
        evaluateJavaScript:@"window.getSelection().removeAllRanges()"
                   inFrame:nil
            inContentWorld:[WKContentWorld worldWithName:@"laufey-webview-find"]
         completionHandler:nil];
    return true;
  }
  return false;
}

int32_t OpenDevTools(uint32_t view_id) {
  ChildView* v = Find(view_id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!v->inspectable)
    return LAUFEY_WEBVIEW_NOT_ALLOWED;
  // What the window's open_devtools does (WKWebViewBackend::OpenDevTools).
  id inspector = InspectorOf(v->view);
  if (!inspector || ![inspector respondsToSelector:@selector(show)])
    return LAUFEY_WEBVIEW_UNSUPPORTED;
  [inspector performSelector:@selector(show)];
  return LAUFEY_WEBVIEW_OK;
}

bool Print(uint32_t view_id) {
  ChildView* v = Find(view_id);
  if (!v)
    return false;
  if (@available(macOS 11.0, *)) {
    NSWindow* window = v->view.window;
    if (!window || window.attachedSheet)
      return false;
    NSPrintInfo* info = [[NSPrintInfo sharedPrintInfo] copy];
    NSPrintOperation* op = [v->view printOperationWithPrintInfo:info];
    if (!op)
      return false;
    op.showsPrintPanel = YES;
    op.showsProgressPanel = YES;
    // WebKit's print view prints blank pages without a frame.
    op.view.frame = v->view.bounds;
    // A sheet on the window: returns at once, the dialog runs on its own.
    [op runOperationModalForWindow:window
                          delegate:nil
                    didRunSelector:nil
                       contextInfo:nullptr];
    return true;
  }
  return false;
}

int32_t DownloadControl(uint32_t id, uint32_t download_id, int32_t action,
                        const std::string& path) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (v->options.downloads != laufey_common::WebViewDownloads::kApp)
    return LAUFEY_WEBVIEW_UNSUPPORTED;
  AppDownload* d = FindAppDownload(download_id);
  if (!d || d->view_id != id || !d->announced)
    return LAUFEY_WEBVIEW_INVALID;
  int32_t status =
      laufey_common::WebViewDownloadAccepts(d->phase, action, false);
  if (status != LAUFEY_WEBVIEW_OK)
    return status;
  switch (action) {
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE:
      StartAppDownload(d, path);
      return LAUFEY_WEBVIEW_OK;
    case LAUFEY_WEBVIEW_DOWNLOAD_SAVE_AS: {
      // The save panel "downloads": "ask" shows, as a sheet on the window.
      d->phase = laufey_common::WebViewDownloadPhase::kChoosing;
      NSSavePanel* panel = [NSSavePanel savePanel];
      std::string name = laufey_common::SanitizeDownloadFileName(d->filename);
      panel.nameFieldStringValue = NS(name);
      d->panel = panel;
      void (^done)(NSModalResponse) = ^(NSModalResponse result) {
        AppDownload* chosen = FindAppDownload(download_id);
        if (!chosen ||
            chosen->phase != laufey_common::WebViewDownloadPhase::kChoosing)
          return;  // cancelled while the panel was up
        chosen->panel = nil;
        std::string chosen_path =
            result == NSModalResponseOK ? Utf8(panel.URL.path) : std::string();
        if (chosen_path.empty())
          CancelAppDownload(download_id);
        else
          StartAppDownload(chosen, chosen_path);
      };
      NSWindow* window = v->view.window;
      if (window)
        [panel beginSheetModalForWindow:window completionHandler:done];
      else
        [panel beginWithCompletionHandler:done];
      return LAUFEY_WEBVIEW_OK;
    }
    case LAUFEY_WEBVIEW_DOWNLOAD_CANCEL:
      CancelAppDownload(download_id);
      return LAUFEY_WEBVIEW_OK;
    default:
      return LAUFEY_WEBVIEW_INVALID;
  }
}

int32_t PermissionRespond(uint32_t id, uint32_t request_id, bool allow) {
  if (!Find(id))
    return LAUFEY_WEBVIEW_CLOSED;
  auto it = AppPermissions().find(request_id);
  if (it == AppPermissions().end() || it->second.view_id != id)
    return LAUFEY_WEBVIEW_INVALID;
  AppPermission p = it->second;
  AppPermissions().erase(it);
  if (p.decide)
    p.decide(allow ? YES : NO);
  return LAUFEY_WEBVIEW_OK;
}

bool SetForwardKeys(uint32_t id, const std::vector<std::string>& keys) {
  ChildView* v = Find(id);
  if (!v)
    return false;
  v->options.forward_keys = keys;
  return true;
}

void CloseAllForWindow(uint32_t window_id) {
  std::vector<uint32_t> ids;
  for (const auto& kv : Views()) {
    if (kv.second.window_id == window_id)
      ids.push_back(kv.first);
  }
  for (uint32_t id : ids)
    CloseView(id, false);
}

bool OwnsResponder(void* responder_ptr) {
  NSResponder* responder = (__bridge NSResponder*)responder_ptr;
  if (![responder isKindOfClass:[NSView class]])
    return false;
  for (NSView* v = (NSView*)responder; v; v = v.superview) {
    if ([v isKindOfClass:[LaufeyChildWebView class]])
      return true;
  }
  return false;
}

bool OwnsEventLocation(void* event_ptr) {
  NSEvent* event = (__bridge NSEvent*)event_ptr;
  NSView* content = event.window.contentView;
  if (!content)
    return false;
  // hitTest: takes a point in the receiver's superview's coordinates.
  NSPoint point = content.superview
                      ? [content.superview convertPoint:event.locationInWindow
                                               fromView:nil]
                      : event.locationInWindow;
  NSView* hit = [content hitTest:point];
  return hit && OwnsResponder((__bridge void*)hit);
}

// --- API 69 implementations -------------------------------------------------

uint32_t CapabilitiesEx() {
  uint32_t caps =
      LAUFEY_WEBVIEW_CAP_EX_FILE_URL | LAUFEY_WEBVIEW_CAP_EX_TLS_INFO |
      LAUFEY_WEBVIEW_CAP_EX_CERT_ERROR |
      LAUFEY_WEBVIEW_CAP_EX_PROCESS_LIFECYCLE |
      LAUFEY_WEBVIEW_CAP_EX_PROCESS_INFO |
      LAUFEY_WEBVIEW_CAP_EX_THIRD_PARTY_COOKIES | LAUFEY_WEBVIEW_CAP_EX_GPC_JS |
      LAUFEY_WEBVIEW_CAP_EX_INSPECTABLE | LAUFEY_WEBVIEW_CAP_EX_SUSPEND |
      LAUFEY_WEBVIEW_CAP_EX_CAPTURE_CLIP | LAUFEY_WEBVIEW_CAP_EX_COOKIES |
      LAUFEY_WEBVIEW_CAP_EX_ISOLATED_PROCESS |
      LAUFEY_WEBVIEW_CAP_EX_AUTOPLAY_POLICY |
      LAUFEY_WEBVIEW_CAP_EX_BACKGROUND_COLOR;
  if (@available(macOS 11.0, *)) {
    caps |= LAUFEY_WEBVIEW_CAP_EX_PROCESS_RESPONSIVE |
            LAUFEY_WEBVIEW_CAP_EX_PRINT_TO_PDF |
            LAUFEY_WEBVIEW_CAP_EX_CAPTURE_FULL_PAGE;
  }
  if (@available(macOS 11.3, *)) {
    caps |= LAUFEY_WEBVIEW_CAP_EX_DOWNLOAD_URL;
  }
  if (@available(macOS 12.0, *)) {
    caps |= LAUFEY_WEBVIEW_CAP_EX_MEDIA_PLAYBACK_SUSPENSION;
  }
  caps |= LAUFEY_WEBVIEW_CAP_EX_PICTURE_IN_PICTURE |
          LAUFEY_WEBVIEW_CAP_EX_MEDIA_CONTROLS |
          LAUFEY_WEBVIEW_CAP_EX_MEDIA_SESSION;
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    caps |= LAUFEY_WEBVIEW_CAP_EX_EXTENSIONS;
  }
#endif
  return caps;
}

int32_t LoadFile(uint32_t id, const std::string& file_url,
                 const std::string& read_access_url) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  NSURL* file_ns = [NSURL URLWithString:NS(file_url)];
  NSURL* root_ns = [NSURL URLWithString:NS(read_access_url)];
  if (!file_ns || !root_ns || !file_ns.isFileURL || !root_ns.isFileURL)
    return LAUFEY_WEBVIEW_NOT_ALLOWED_URL;
  v->allowed_file_root = read_access_url;
  [v->view loadFileURL:file_ns allowingReadAccessToURL:root_ns];
  return LAUFEY_WEBVIEW_OK;
}

int32_t GetSecurityInfo(uint32_t id, laufey_webview_eval_fn callback,
                        void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  std::string json = BuildSecurityJsonForView(v);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t CertErrorRespond(uint32_t id, uint64_t request_id, bool allow) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  auto& m = PendingCertErrors();
  auto it = m.find(request_id);
  if (it == m.end() || it->second.view_id != id)
    return LAUFEY_WEBVIEW_INVALID;
  PendingCertError p = std::move(it->second);
  m.erase(it);
  if (allow) {
    v->cert_bypassed = true;
    NSURLCredential* cred =
        p.trust ? [NSURLCredential credentialForTrust:p.trust] : nil;
    if (p.completion)
      p.completion(NSURLSessionAuthChallengeUseCredential, cred);
  } else {
    if (p.completion)
      p.completion(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
  }
  if (p.trust)
    CFRelease(p.trust);
  return LAUFEY_WEBVIEW_OK;
}

int32_t TerminateProcess(uint32_t view_id) {
  ChildView* v = Find(view_id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->terminating = true;
  SEL term_sel = NSSelectorFromString(@"_terminateWebContentProcess");
  if ([v->view respondsToSelector:term_sel]) {
    ((void (*)(id, SEL))objc_msgSend)(v->view, term_sel);
    return LAUFEY_WEBVIEW_OK;
  }
  SEL pid_sel = NSSelectorFromString(@"_webProcessIdentifier");
  if ([v->view respondsToSelector:pid_sel]) {
    pid_t pid = ((pid_t (*)(id, SEL))objc_msgSend)(v->view, pid_sel);
    if (pid > 0) {
      kill(pid, SIGKILL);
      return LAUFEY_WEBVIEW_OK;
    }
  }
  v->terminating = false;
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t GetProcessInfo(uint32_t view_id, laufey_webview_eval_fn callback,
                       void* user_data) {
  ChildView* v = Find(view_id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  bool has_pid = false;
  uint32_t pid_out = 0;
  bool has_mem = false;
  uint64_t mem_out = 0;
  bool has_cpu = false;
  double cpu_out = 0.0;
  SEL pid_sel = NSSelectorFromString(@"_webProcessIdentifier");
  if ([v->view respondsToSelector:pid_sel]) {
    pid_t pid = ((pid_t (*)(id, SEL))objc_msgSend)(v->view, pid_sel);
    if (pid > 0) {
      has_pid = true;
      pid_out = static_cast<uint32_t>(pid);
      struct rusage_info_v4 ri;
      std::memset(&ri, 0, sizeof(ri));
      if (proc_pid_rusage(pid, RUSAGE_INFO_V4,
                          reinterpret_cast<rusage_info_t*>(&ri)) == 0) {
        has_mem = true;
        mem_out = ri.ri_phys_footprint;
        mach_timebase_info_data_t tb = {0, 0};
        if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.denom > 0) {
          uint64_t ticks = ri.ri_user_time + ri.ri_system_time;
          uint64_t cpu_ns =
              static_cast<uint64_t>((static_cast<__uint128_t>(ticks) *
                                     static_cast<__uint128_t>(tb.numer)) /
                                    static_cast<__uint128_t>(tb.denom));
          auto now = std::chrono::steady_clock::now();
          if (v->has_cpu_sample && v->last_cpu_pid == pid_out) {
            auto dt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             now - v->last_cpu_wall)
                             .count();
            if (dt_ns >= 10'000'000 && cpu_ns >= v->last_cpu_ns) {
              double pct = (static_cast<double>(cpu_ns - v->last_cpu_ns) /
                            static_cast<double>(dt_ns)) *
                           100.0;
              v->last_cpu_percent = pct;
              v->last_cpu_ns = cpu_ns;
              v->last_cpu_wall = now;
            }
            has_cpu = true;
            cpu_out = v->last_cpu_percent;
          } else {
            v->last_cpu_pid = pid_out;
            v->last_cpu_ns = cpu_ns;
            v->last_cpu_wall = now;
            v->has_cpu_sample = true;
            v->last_cpu_percent = 0.0;
            has_cpu = true;
            cpu_out = 0.0;
          }
        }
      }
    }
  }
  std::string json = laufey_common::WebViewProcessInfoJson(
      has_pid, pid_out, has_mem, mem_out, has_cpu, cpu_out);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetPrivacyPolicy(const std::string& partition,
                         const laufey_common::WebViewPrivacyPolicy& policy,
                         laufey_webview_eval_fn callback, void* user_data) {
  auto& state = PartitionPrivacy()[partition];
  if (policy.has_block_third_party_cookies)
    state.block_third_party_cookies = policy.block_third_party_cookies;
  if (policy.has_global_privacy_control)
    state.global_privacy_control = policy.global_privacy_control;

  auto apply_all_in_partition = [partition]() {
    for (auto& [vid, v] : Views()) {
      if (v.options.partition == partition) {
        ApplyGpcTo(&v);
        ApplyContentRulesTo(&v);
      }
    }
  };

  if (state.block_third_party_cookies && !Internal3pCookiesRuleList()) {
    WKContentRuleListStore* store = [WKContentRuleListStore defaultStore];
    if (!store) {
      apply_all_in_partition();
      callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
      return LAUFEY_WEBVIEW_OK;
    }
    [store compileContentRuleListForIdentifier:
               NS(laufey_common::kWebView3pCookiesRuleId)
                        encodedContentRuleList:
                            NS(laufey_common::kWebViewBlock3pCookiesRuleJson)
                             completionHandler:^(WKContentRuleList* list,
                                                 NSError* error) {
                               if (list)
                                 Internal3pCookiesRuleList() = list;
                               apply_all_in_partition();
                               if (error && !list) {
                                 std::string msg =
                                     Utf8(error.localizedDescription);
                                 callback(user_data, LAUFEY_WEBVIEW_FAILED,
                                          msg.c_str());
                               } else {
                                 callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
                               }
                             }];
    return LAUFEY_WEBVIEW_OK;
  }

  apply_all_in_partition();
  callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetInspectable(uint32_t view_id, bool inspectable) {
  ChildView* v = Find(view_id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->inspectable = inspectable;
  @try {
    [v->view.configuration.preferences setValue:@(inspectable)
                                         forKey:@"developerExtrasEnabled"];
  } @catch (NSException*) {
  }
  if (@available(macOS 13.3, *))
    v->view.inspectable = inspectable;
  if (!inspectable) {
    id inspector = InspectorOf(v->view);
    if (inspector && [inspector respondsToSelector:@selector(close)])
      [inspector performSelector:@selector(close)];
  }
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsInspectable(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return -1;
  return v->inspectable ? 1 : 0;
}

int32_t PrintToPdf(uint32_t id,
                   const laufey_common::WebViewPdfOptions& /*opts*/,
                   laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (@available(macOS 11.0, *)) {
    WKPDFConfiguration* config = [[WKPDFConfiguration alloc] init];
    [v->view createPDFWithConfiguration:config
                      completionHandler:^(NSData* data, NSError* error) {
                        if (error || !data) {
                          std::string msg =
                              error ? Utf8(error.localizedDescription)
                                    : "createPDF returned no data";
                          callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                                   msg.c_str());
                          return;
                        }
                        callback(user_data, LAUFEY_WEBVIEW_OK,
                                 static_cast<const uint8_t*>(data.bytes),
                                 static_cast<size_t>(data.length), nullptr);
                      }];
    return LAUFEY_WEBVIEW_OK;
  }
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

}  // namespace laufey_child_webview_mac

// --- API 71 Wave 2: Media, PiP, Now Playing & Hardware Media Keys -----------

namespace {

bool ReadNativePlayingAudio(WKWebView* view) {
  SEL sel = NSSelectorFromString(@"_isPlayingAudio");
  if ([view respondsToSelector:sel]) {
    return ((BOOL (*)(id, SEL))objc_msgSend)(view, sel) != NO;
  }
  return false;
}

bool ReadNativePipActive(WKWebView* view) {
  SEL sel = NSSelectorFromString(@"_isPictureInPictureActive");
  if ([view respondsToSelector:sel]) {
    return ((BOOL (*)(id, SEL))objc_msgSend)(view, sel) != NO;
  }
  return false;
}

bool ReadNativeMuted(WKWebView* view, bool fallback) {
  SEL sel = NSSelectorFromString(@"_mediaMutedState");
  if ([view respondsToSelector:sel]) {
    unsigned int state = ((unsigned int (*)(id, SEL))objc_msgSend)(view, sel);
    return (state & 1u) != 0;
  }
  return fallback;
}

laufey_common::WebViewMediaStateFields BuildMediaState(ChildView* v) {
  laufey_common::WebViewMediaStateFields f;
  if (!v || !v->view)
    return f;
  bool native_audio = ReadNativePlayingAudio(v->view);
  bool native_pip = ReadNativePipActive(v->view);
  bool muted = ReadNativeMuted(v->view, v->media_muted);
  f.muted = muted;
  f.pip = v->media_pip || native_pip;
  f.playing = v->media_playing || native_audio;
  f.audible = !muted && (v->media_audible || native_audio);
  f.title = v->media_title.empty() ? Utf8(v->view.title) : v->media_title;
  f.artist = v->media_artist;
  f.artwork = v->media_artwork;
  return f;
}

void EmitMediaStateIfChanged(ChildView* v, bool force) {
  if (!v)
    return;
  std::string json = laufey_common::WebViewMediaStateJson(BuildMediaState(v));
  if (!force && json == v->last_media_json)
    return;
  v->last_media_json = json;
  Emit(v->id, LAUFEY_WEBVIEW_EVENT_MEDIA_STATE, json);
}

uint32_t g_active_media_view_id = 0;
bool g_remote_commands_installed = false;

void ClearNowPlayingIfOwned(uint32_t view_id) {
  if (g_active_media_view_id != view_id)
    return;
  g_active_media_view_id = 0;
  MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
  center.playbackState = MPNowPlayingPlaybackStateStopped;
  center.nowPlayingInfo = nil;
}

void DispatchMediaCommandToActiveView(const char* action,
                                      bool has_position = false,
                                      double position_sec = 0.0) {
  ChildView* target = Find(g_active_media_view_id);
  if (!target) {
    for (auto& kv : Views()) {
      if (kv.second.media_playing || ReadNativePlayingAudio(kv.second.view)) {
        target = &kv.second;
        g_active_media_view_id = kv.first;
        break;
      }
    }
  }
  if (!target || !target->view)
    return;
  Emit(target->id, LAUFEY_WEBVIEW_EVENT_MEDIA_COMMAND,
       laufey_common::WebViewMediaCommandJson(action, has_position,
                                              position_sec));
  if (std::strcmp(action, "play") == 0) {
    SEL sel =
        NSSelectorFromString(@"_playPredominantOrNowPlayingMediaSession:");
    if ([target->view respondsToSelector:sel]) {
      ((void (*)(id, SEL, id))objc_msgSend)(target->view, sel, nil);
      return;
    }
    [target->view evaluateJavaScript:@"document.querySelectorAll('video,audio')"
                                     @".forEach(e=>e.play().catch(()=>{}))"
                   completionHandler:nil];
  } else if (std::strcmp(action, "pause") == 0) {
    SEL sel = NSSelectorFromString(@"_pauseNowPlayingMediaSession:");
    if ([target->view respondsToSelector:sel]) {
      ((void (*)(id, SEL, id))objc_msgSend)(target->view, sel, nil);
      return;
    }
    [target->view
        evaluateJavaScript:
            @"document.querySelectorAll('video,audio').forEach(e=>e.pause())"
         completionHandler:nil];
  } else if (std::strcmp(action, "toggle") == 0) {
    if (target->media_playing || ReadNativePlayingAudio(target->view)) {
      SEL sel = NSSelectorFromString(@"_pauseNowPlayingMediaSession:");
      if ([target->view respondsToSelector:sel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(target->view, sel, nil);
      } else {
        [target->view evaluateJavaScript:@"document.querySelectorAll('video,"
                                         @"audio').forEach(e=>e.pause())"
                       completionHandler:nil];
      }
    } else {
      SEL sel =
          NSSelectorFromString(@"_playPredominantOrNowPlayingMediaSession:");
      if ([target->view respondsToSelector:sel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(target->view, sel, nil);
      } else {
        [target->view
            evaluateJavaScript:@"document.querySelectorAll('video,audio')"
                               @".forEach(e=>e.play().catch(()=>{}))"
             completionHandler:nil];
      }
    }
  } else if (std::strcmp(action, "stop") == 0) {
    [target->view
        evaluateJavaScript:@"document.querySelectorAll('video,audio').forEach("
                           @"e=>{e.pause();try{e.currentTime=0;}catch(_){}})"
         completionHandler:nil];
  } else if (std::strcmp(action, "seek") == 0 && has_position &&
             std::isfinite(position_sec)) {
    NSString* js = [NSString
        stringWithFormat:
            @"document.querySelectorAll('video,audio').forEach(e=>{if(!e."
            @"paused||e.readyState>0){try{e.currentTime=%.3f;}catch(_){}}})",
            std::max(0.0, position_sec)];
    [target->view evaluateJavaScript:js completionHandler:nil];
  }
}

void EnsureRemoteCommandCenter() {
  if (g_remote_commands_installed)
    return;
  g_remote_commands_installed = true;
  MPRemoteCommandCenter* cc = [MPRemoteCommandCenter sharedCommandCenter];
  cc.playCommand.enabled = YES;
  [cc.playCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(
                      MPRemoteCommandEvent*) {
    DispatchMediaCommandToActiveView("play");
    return MPRemoteCommandHandlerStatusSuccess;
  }];
  cc.pauseCommand.enabled = YES;
  [cc.pauseCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(
                       MPRemoteCommandEvent*) {
    DispatchMediaCommandToActiveView("pause");
    return MPRemoteCommandHandlerStatusSuccess;
  }];
  cc.togglePlayPauseCommand.enabled = YES;
  [cc.togglePlayPauseCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(
                                 MPRemoteCommandEvent*) {
    DispatchMediaCommandToActiveView("toggle");
    return MPRemoteCommandHandlerStatusSuccess;
  }];
  cc.stopCommand.enabled = YES;
  [cc.stopCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(
                      MPRemoteCommandEvent*) {
    DispatchMediaCommandToActiveView("stop");
    return MPRemoteCommandHandlerStatusSuccess;
  }];
  cc.nextTrackCommand.enabled = YES;
  [cc.nextTrackCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(
                           MPRemoteCommandEvent*) {
    DispatchMediaCommandToActiveView("next");
    return MPRemoteCommandHandlerStatusSuccess;
  }];
  cc.previousTrackCommand.enabled = YES;
  [cc.previousTrackCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(
                               MPRemoteCommandEvent*) {
    DispatchMediaCommandToActiveView("previous");
    return MPRemoteCommandHandlerStatusSuccess;
  }];
  cc.changePlaybackPositionCommand.enabled = YES;
  [cc.changePlaybackPositionCommand
      addTargetWithHandler:^MPRemoteCommandHandlerStatus(
          MPRemoteCommandEvent* event) {
        double pos = 0.0;
        if ([event
                isKindOfClass:[MPChangePlaybackPositionCommandEvent class]]) {
          pos = static_cast<MPChangePlaybackPositionCommandEvent*>(event)
                    .positionTime;
        }
        DispatchMediaCommandToActiveView("seek", true, pos);
        return MPRemoteCommandHandlerStatusSuccess;
      }];
}

void UpdateNowPlayingForActiveView() {
  ChildView* playing_view = nullptr;
  for (auto& kv : Views()) {
    if (kv.second.media_playing || ReadNativePlayingAudio(kv.second.view)) {
      playing_view = &kv.second;
      break;
    }
  }
  MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
  if (!playing_view) {
    if (g_active_media_view_id != 0) {
      g_active_media_view_id = 0;
      center.playbackState = MPNowPlayingPlaybackStateStopped;
      center.nowPlayingInfo = nil;
    }
    return;
  }
  EnsureRemoteCommandCenter();
  g_active_media_view_id = playing_view->id;
  auto ms = BuildMediaState(playing_view);
  NSMutableDictionary* info = [NSMutableDictionary dictionary];
  if (!ms.title.empty())
    info[MPMediaItemPropertyTitle] = NS(ms.title);
  if (!ms.artist.empty())
    info[MPMediaItemPropertyArtist] = NS(ms.artist);
  info[MPNowPlayingInfoPropertyPlaybackRate] = ms.playing ? @1.0 : @0.0;
  center.nowPlayingInfo = info;
  center.playbackState = ms.playing ? MPNowPlayingPlaybackStatePlaying
                                    : MPNowPlayingPlaybackStatePaused;
}

}  // namespace

// --- API 71 Wave 4: WKWebExtensionController (macOS 15.4+) ------------------

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400

@class LaufeyWebExtensionDelegate;
@class LaufeyWebExtensionWindow;

API_AVAILABLE(macos(15.4))
@interface LaufeyWebExtensionTab : NSObject <WKWebExtensionTab>
@property(nonatomic, assign) uint32_t viewId;
@property(nonatomic, weak) LaufeyWebExtensionWindow* extWindow;
@end

API_AVAILABLE(macos(15.4))
@interface LaufeyWebExtensionWindow : NSObject <WKWebExtensionWindow>
@property(nonatomic, assign) uint32_t windowId;
@property(nonatomic, copy) NSString* partition;
@end

API_AVAILABLE(macos(15.4))
@interface LaufeyWebExtensionDelegate
    : NSObject <WKWebExtensionControllerDelegate>
@property(nonatomic, copy) NSString* partition;
@end

namespace {

struct PendingExtensionPermission {
  uint64_t id = 0;
  std::function<void(bool)> resolve;
};

std::map<uint64_t, PendingExtensionPermission>& PendingExtensionPermissions() {
  static auto* m = new std::map<uint64_t, PendingExtensionPermission>();
  return *m;
}

uint64_t NextExtensionPermissionId() {
  static uint64_t next = 1;
  return next++;
}

struct API_AVAILABLE(macos(15.4)) MacExtensionEntry {
  std::string id;
  std::string name;
  std::string version;
  std::string path;
  bool enabled = true;
  bool has_popup = false;
  WKWebExtensionContext* context = nil;
};

struct API_AVAILABLE(macos(15.4)) MacExtensionPartition {
  WKWebExtensionController* controller = nil;
  LaufeyWebExtensionDelegate* delegate = nil;
  std::map<std::string, MacExtensionEntry> extensions;
  std::map<uint32_t, LaufeyWebExtensionTab*> tabs;
  std::map<uint32_t, LaufeyWebExtensionWindow*> windows;
};

API_AVAILABLE(macos(15.4))
std::map<std::string, MacExtensionPartition>& ExtensionPartitions() {
  static auto* m = new std::map<std::string, MacExtensionPartition>();
  return *m;
}

API_AVAILABLE(macos(15.4))
MacExtensionPartition& EnsureExtensionPartition(const std::string& partition) {
  auto& map = ExtensionPartitions();
  auto it = map.find(partition);
  if (it != map.end() && it->second.controller)
    return it->second;
  MacExtensionPartition& p = map[partition];
  WKWebExtensionControllerConfiguration* cfg = nil;
  if (laufey_common::IsEphemeralPartition(partition)) {
    cfg = [WKWebExtensionControllerConfiguration nonPersistentConfiguration];
  } else {
    NSUUID* uuid = [[NSUUID alloc]
        initWithUUIDString:NS(laufey_common::PartitionUuidString(partition))];
    cfg = uuid ? [WKWebExtensionControllerConfiguration
                     configurationWithIdentifier:uuid]
               : [WKWebExtensionControllerConfiguration defaultConfiguration];
  }
  cfg.defaultWebsiteDataStore = StoreFor(partition);
  p.controller = [[WKWebExtensionController alloc] initWithConfiguration:cfg];
  p.delegate = [[LaufeyWebExtensionDelegate alloc] init];
  p.delegate.partition = NS(partition);
  p.controller.delegate = p.delegate;
  return p;
}

void EmitExtensionEventToPartition(const std::string& partition,
                                   const std::string& json) {
  for (auto& kv : Views()) {
    if (kv.second.options.partition == partition) {
      Emit(kv.first, LAUFEY_WEBVIEW_EVENT_EXTENSION_EVENT, json);
    }
  }
}

API_AVAILABLE(macos(15.4))
laufey_common::WebViewExtensionInfoFields ToExtensionInfo(
    const std::string& partition, const MacExtensionEntry& e) {
  laufey_common::WebViewExtensionInfoFields f;
  f.id = e.id;
  f.name = e.name;
  f.version = e.version;
  f.enabled = e.enabled;
  f.partition = partition;
  f.path = e.path;
  f.has_popup = e.has_popup;
  return f;
}

}  // namespace

@implementation LaufeyWebExtensionTab

- (id<WKWebExtensionWindow>)windowForWebExtensionContext:
    (WKWebExtensionContext*)context {
  (void)context;
  return self.extWindow;
}

- (WKWebView*)webViewForWebExtensionContext:(WKWebExtensionContext*)context {
  (void)context;
  ChildView* v = Find(self.viewId);
  return v ? v->view : nil;
}

- (NSString*)titleForWebExtensionContext:(WKWebExtensionContext*)context {
  (void)context;
  ChildView* v = Find(self.viewId);
  return v && v->view ? v->view.title : nil;
}

- (NSURL*)urlForWebExtensionContext:(WKWebExtensionContext*)context {
  (void)context;
  ChildView* v = Find(self.viewId);
  return v && v->view ? v->view.URL : nil;
}

- (BOOL)isPlayingAudioForWebExtensionContext:(WKWebExtensionContext*)context {
  (void)context;
  ChildView* v = Find(self.viewId);
  return v ? (v->media_playing || ReadNativePlayingAudio(v->view)) : NO;
}

- (BOOL)isMutedForWebExtensionContext:(WKWebExtensionContext*)context {
  (void)context;
  ChildView* v = Find(self.viewId);
  return v ? ReadNativeMuted(v->view, v->media_muted) : NO;
}

- (void)setMuted:(BOOL)muted
    forWebExtensionContext:(WKWebExtensionContext*)context
         completionHandler:(void (^)(NSError*))completionHandler {
  (void)context;
  laufey_child_webview_mac::SetMuted(self.viewId, muted != NO);
  if (completionHandler)
    completionHandler(nil);
}

@end

@implementation LaufeyWebExtensionWindow

- (NSArray<id<WKWebExtensionTab>>*)tabsForWebExtensionContext:
    (WKWebExtensionContext*)context {
  (void)context;
  std::string part = Utf8(self.partition);
  auto it = ExtensionPartitions().find(part);
  if (it == ExtensionPartitions().end())
    return @[];
  NSMutableArray* arr = [NSMutableArray array];
  for (auto& kv : it->second.tabs) {
    ChildView* v = Find(kv.first);
    if (v && v->window_id == self.windowId)
      [arr addObject:kv.second];
  }
  return arr;
}

- (id<WKWebExtensionTab>)activeTabForWebExtensionContext:
    (WKWebExtensionContext*)context {
  NSArray* tabs = [self tabsForWebExtensionContext:context];
  for (LaufeyWebExtensionTab* t in tabs) {
    ChildView* v = Find(t.viewId);
    if (v && v->focused)
      return t;
  }
  return tabs.firstObject;
}

- (BOOL)isPrivateForWebExtensionContext:(WKWebExtensionContext*)context {
  (void)context;
  return laufey_common::IsEphemeralPartition(Utf8(self.partition)) ? YES : NO;
}

@end

@implementation LaufeyWebExtensionDelegate

- (NSArray<id<WKWebExtensionWindow>>*)
            webExtensionController:(WKWebExtensionController*)controller
    openWindowsForExtensionContext:(WKWebExtensionContext*)extensionContext {
  (void)controller;
  (void)extensionContext;
  std::string part = Utf8(self.partition);
  auto it = ExtensionPartitions().find(part);
  if (it == ExtensionPartitions().end())
    return @[];
  NSMutableArray* arr = [NSMutableArray array];
  for (auto& kv : it->second.windows)
    [arr addObject:kv.second];
  return arr;
}

- (id<WKWebExtensionWindow>)
              webExtensionController:(WKWebExtensionController*)controller
    focusedWindowForExtensionContext:(WKWebExtensionContext*)extensionContext {
  NSArray* wins = [self webExtensionController:controller
                openWindowsForExtensionContext:extensionContext];
  return wins.firstObject;
}

- (void)webExtensionController:(WKWebExtensionController*)controller
               didUpdateAction:(WKWebExtensionAction*)action
           forExtensionContext:(WKWebExtensionContext*)context {
  (void)controller;
  std::string part = Utf8(self.partition);
  std::string ext_id = Utf8(context.uniqueIdentifier);
  std::string badge = Utf8(action.badgeText);
  std::string label = Utf8(action.label);
  EmitExtensionEventToPartition(
      part, laufey_common::WebViewExtensionActionEventJson(
                part, ext_id, badge, label, action.isEnabled != NO));
}

- (void)webExtensionController:(WKWebExtensionController*)controller
          promptForPermissions:(NSSet<WKWebExtensionPermission>*)permissions
                         inTab:(id<WKWebExtensionTab>)tab
           forExtensionContext:(WKWebExtensionContext*)extensionContext
             completionHandler:(void (^)(NSSet<WKWebExtensionPermission>*,
                                         NSDate*))completionHandler {
  (void)controller;
  (void)tab;
  std::string part = Utf8(self.partition);
  std::string ext_id = Utf8(extensionContext.uniqueIdentifier);
  std::vector<std::string> perms;
  for (WKWebExtensionPermission p in permissions)
    perms.push_back(Utf8(p));
  uint64_t req_id = NextExtensionPermissionId();
  NSSet<WKWebExtensionPermission>* captured = [permissions copy];
  void (^cb)(NSSet<WKWebExtensionPermission>*, NSDate*) =
      [completionHandler copy];
  PendingExtensionPermissions()[req_id] = {
      req_id,
      [captured, cb](bool allow) { cb(allow ? captured : [NSSet set], nil); }};
  EmitExtensionEventToPartition(
      part, laufey_common::WebViewExtensionPermissionEventJson(
                req_id, part, ext_id, perms, {}));
}

- (void)webExtensionController:(WKWebExtensionController*)controller
    promptForPermissionMatchPatterns:
        (NSSet<WKWebExtensionMatchPattern*>*)matchPatterns
                               inTab:(id<WKWebExtensionTab>)tab
                 forExtensionContext:(WKWebExtensionContext*)extensionContext
                   completionHandler:
                       (void (^)(NSSet<WKWebExtensionMatchPattern*>*,
                                 NSDate*))completionHandler {
  (void)controller;
  (void)tab;
  std::string part = Utf8(self.partition);
  std::string ext_id = Utf8(extensionContext.uniqueIdentifier);
  std::vector<std::string> origins;
  for (WKWebExtensionMatchPattern* mp in matchPatterns)
    origins.push_back(Utf8(mp.string));
  uint64_t req_id = NextExtensionPermissionId();
  NSSet<WKWebExtensionMatchPattern*>* captured = [matchPatterns copy];
  void (^cb)(NSSet<WKWebExtensionMatchPattern*>*, NSDate*) =
      [completionHandler copy];
  PendingExtensionPermissions()[req_id] = {
      req_id,
      [captured, cb](bool allow) { cb(allow ? captured : [NSSet set], nil); }};
  EmitExtensionEventToPartition(
      part, laufey_common::WebViewExtensionPermissionEventJson(
                req_id, part, ext_id, {}, origins));
}

@end

#endif  // __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400

namespace {

void AttachExtensionControllerToConfig(WKWebViewConfiguration* config,
                                       const std::string& partition) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    auto& p = EnsureExtensionPartition(partition);
    config.webExtensionController = p.controller;
  }
#else
  (void)config;
  (void)partition;
#endif
}

void NotifyExtensionTabOpened(uint32_t view_id, const std::string& partition) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    ChildView* v = Find(view_id);
    if (!v)
      return;
    auto& p = EnsureExtensionPartition(partition);
    LaufeyWebExtensionWindow* win = p.windows[v->window_id];
    if (!win) {
      win = [[LaufeyWebExtensionWindow alloc] init];
      win.windowId = v->window_id;
      win.partition = NS(partition);
      p.windows[v->window_id] = win;
      [p.controller didOpenWindow:win];
    }
    LaufeyWebExtensionTab* tab = [[LaufeyWebExtensionTab alloc] init];
    tab.viewId = view_id;
    tab.extWindow = win;
    p.tabs[view_id] = tab;
    [p.controller didOpenTab:tab];
  }
#else
  (void)view_id;
  (void)partition;
#endif
}

void NotifyExtensionTabClosed(uint32_t view_id, const std::string& partition) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    auto it = ExtensionPartitions().find(partition);
    if (it == ExtensionPartitions().end())
      return;
    auto tab_it = it->second.tabs.find(view_id);
    if (tab_it != it->second.tabs.end()) {
      LaufeyWebExtensionTab* tab = tab_it->second;
      it->second.tabs.erase(tab_it);
      [it->second.controller didCloseTab:tab windowIsClosing:NO];
    }
  }
#else
  (void)view_id;
  (void)partition;
#endif
  UpdateNowPlayingForActiveView();
}

}  // namespace

namespace laufey_child_webview_mac {

int32_t SetMuted(uint32_t view_id, bool muted) {
  ChildView* v = Find(view_id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->media_muted = muted;
  SEL sel = NSSelectorFromString(@"_setPageMuted:");
  if ([v->view respondsToSelector:sel]) {
    unsigned int mask = muted ? 1u : 0u;
    ((void (*)(::id, SEL, unsigned int))objc_msgSend)(v->view, sel, mask);
  } else {
    NSString* js = muted ? @"document.querySelectorAll('video,audio').forEach("
                           @"e=>e.muted=true)"
                         : @"document.querySelectorAll('video,audio').forEach("
                           @"e=>e.muted=false)";
    [v->view evaluateJavaScript:js completionHandler:nil];
  }
  EmitMediaStateIfChanged(v, true);
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsMuted(uint32_t view_id) {
  ChildView* v = Find(view_id);
  if (!v)
    return -1;
  return ReadNativeMuted(v->view, v->media_muted) ? 1 : 0;
}

int32_t TogglePip(uint32_t view_id, laufey_webview_eval_fn callback,
                  void* user_data) {
  ChildView* v = Find(view_id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  SEL can_sel = NSSelectorFromString(@"_canTogglePictureInPicture");
  SEL toggle_sel = NSSelectorFromString(@"_togglePictureInPicture");
  if ([v->view respondsToSelector:can_sel] &&
      [v->view respondsToSelector:toggle_sel] &&
      ((BOOL (*)(::id, SEL))objc_msgSend)(v->view, can_sel)) {
    ((void (*)(::id, SEL))objc_msgSend)(v->view, toggle_sel);
    bool pip = ReadNativePipActive(v->view);
    v->media_pip = pip;
    EmitMediaStateIfChanged(v, true);
    std::string out = std::string("{\"pip\":") + (pip ? "true}" : "false}");
    callback(user_data, LAUFEY_WEBVIEW_OK, out.c_str());
    return LAUFEY_WEBVIEW_OK;
  }
  NSString* js =
      @"(async () => {"
       " if (document.pictureInPictureElement) {"
       "  await document.exitPictureInPicture();"
       "  return false;"
       " }"
       " const videos = Array.from(document.querySelectorAll('video'));"
       " const v = videos.find(x => !x.paused && x.readyState > 0) || "
       "videos[0];"
       " if (!v) return false;"
       " if (typeof v.webkitSetPresentationMode === 'function') {"
       "  const next = v.webkitPresentationMode === 'picture-in-picture' ? "
       "'inline' : 'picture-in-picture';"
       "  v.webkitSetPresentationMode(next);"
       "  return next === 'picture-in-picture';"
       " }"
       " if (typeof v.requestPictureInPicture === 'function') {"
       "  await v.requestPictureInPicture();"
       "  return true;"
       " }"
       " return false;"
       "})()";
  uint32_t captured_id = view_id;
  if (@available(macOS 11.0, *)) {
    [v->view
        callAsyncJavaScript:
            @"return await "
            @"(async () => {"
             " if (document.pictureInPictureElement) {"
             "  await document.exitPictureInPicture();"
             "  return false;"
             " }"
             " const videos = Array.from(document.querySelectorAll('video'));"
             " const v = videos.find(x => !x.paused && x.readyState > 0) || "
             "videos[0];"
             " if (!v) return false;"
             " if (typeof v.webkitSetPresentationMode === 'function') {"
             "  const next = v.webkitPresentationMode === 'picture-in-picture' "
             "? 'inline' : 'picture-in-picture';"
             "  v.webkitSetPresentationMode(next);"
             "  return next === 'picture-in-picture';"
             " }"
             " if (typeof v.requestPictureInPicture === 'function') {"
             "  await v.requestPictureInPicture();"
             "  return true;"
             " }"
             " return false;"
             "})();"
                  arguments:nil
                    inFrame:nil
             inContentWorld:[WKContentWorld pageWorld]
          completionHandler:^(::id result, NSError* error) {
            if (error) {
              std::string msg = Utf8(error.localizedDescription);
              callback(user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
              return;
            }
            bool pip = [result isKindOfClass:[NSNumber class]] &&
                       [result boolValue] != NO;
            if (ChildView* cv = Find(captured_id)) {
              cv->media_pip = pip;
              EmitMediaStateIfChanged(cv, true);
            }
            std::string out =
                std::string("{\"pip\":") + (pip ? "true}" : "false}");
            callback(user_data, LAUFEY_WEBVIEW_OK, out.c_str());
          }];
    (void)js;
    return LAUFEY_WEBVIEW_OK;
  }
  [v->view evaluateJavaScript:js
            completionHandler:^(::id result, NSError* error) {
              if (error) {
                std::string msg = Utf8(error.localizedDescription);
                callback(user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
                return;
              }
              bool pip = [result isKindOfClass:[NSNumber class]] &&
                         [result boolValue] != NO;
              if (ChildView* cv = Find(captured_id)) {
                cv->media_pip = pip;
                EmitMediaStateIfChanged(cv, true);
              }
              std::string out =
                  std::string("{\"pip\":") + (pip ? "true}" : "false}");
              callback(user_data, LAUFEY_WEBVIEW_OK, out.c_str());
            }];
  return LAUFEY_WEBVIEW_OK;
}

int32_t GetMediaState(uint32_t id, laufey_webview_eval_fn callback,
                      void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  std::string json = laufey_common::WebViewMediaStateJson(BuildMediaState(v));
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t ExtensionLoad(const std::string& partition, const std::string& path,
                      laufey_webview_eval_fn callback, void* user_data) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    NSURL* dir_url = [NSURL fileURLWithPath:NS(path) isDirectory:YES];
    if (!dir_url) {
      callback(user_data, LAUFEY_WEBVIEW_INVALID, "invalid extension path");
      return LAUFEY_WEBVIEW_INVALID;
    }
    std::string part = partition;
    std::string ext_path = path;
    [WKWebExtension
        extensionWithResourceBaseURL:dir_url
                   completionHandler:^(WKWebExtension* ext, NSError* error) {
                     if (error || !ext) {
                       std::string msg = error
                                             ? Utf8(error.localizedDescription)
                                             : "failed to load web extension";
                       callback(user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
                       return;
                     }
                     auto& p = EnsureExtensionPartition(part);
                     WKWebExtensionContext* ctx =
                         [WKWebExtensionContext contextForExtension:ext];
                     // Grant requested manifest permissions on explicit user
                     // install so unpacked extensions work immediately.
                     NSMutableDictionary* perms =
                         [NSMutableDictionary dictionary];
                     for (WKWebExtensionPermission perm in ext
                              .requestedPermissions) {
                       perms[perm] = [NSDate distantFuture];
                     }
                     if (perms.count > 0)
                       ctx.grantedPermissions = perms;
                     NSMutableDictionary* patterns =
                         [NSMutableDictionary dictionary];
                     for (WKWebExtensionMatchPattern* mp in ext
                              .requestedPermissionMatchPatterns) {
                       patterns[mp] = [NSDate distantFuture];
                     }
                     if (patterns.count > 0)
                       ctx.grantedPermissionMatchPatterns = patterns;
                     NSError* load_err = nil;
                     if (![p.controller loadExtensionContext:ctx
                                                       error:&load_err]) {
                       std::string msg =
                           load_err ? Utf8(load_err.localizedDescription)
                                    : "failed to load extension context";
                       callback(user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
                       return;
                     }
                     MacExtensionEntry entry;
                     entry.id = Utf8(ctx.uniqueIdentifier);
                     entry.name = Utf8(ext.displayName ?: @"Extension");
                     entry.version = Utf8(ext.version ?: @"0.0.0");
                     entry.path = ext_path;
                     entry.enabled = true;
                     WKWebExtensionAction* act = [ctx actionForTab:nil];
                     entry.has_popup = act && act.presentsPopup != NO;
                     entry.context = ctx;
                     p.extensions[entry.id] = entry;
                     std::string json = laufey_common::WebViewExtensionInfoJson(
                         ToExtensionInfo(part, entry));
                     callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
                   }];
    return LAUFEY_WEBVIEW_OK;
  }
#else
  (void)partition;
  (void)path;
  (void)callback;
  (void)user_data;
#endif
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t ExtensionList(const std::string& partition,
                      laufey_webview_eval_fn callback, void* user_data) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    std::vector<laufey_common::WebViewExtensionInfoFields> list;
    auto it = ExtensionPartitions().find(partition);
    if (it != ExtensionPartitions().end()) {
      for (const auto& kv : it->second.extensions) {
        list.push_back(ToExtensionInfo(partition, kv.second));
      }
    }
    std::string json = laufey_common::WebViewExtensionListJson(list);
    callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
    return LAUFEY_WEBVIEW_OK;
  }
#else
  (void)partition;
  (void)callback;
  (void)user_data;
#endif
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t ExtensionSetEnabled(const std::string& partition,
                            const std::string& extension_id, bool enabled,
                            laufey_webview_eval_fn callback, void* user_data) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    auto it = ExtensionPartitions().find(partition);
    if (it == ExtensionPartitions().end())
      return LAUFEY_WEBVIEW_INVALID;
    auto ext_it = it->second.extensions.find(extension_id);
    if (ext_it == it->second.extensions.end())
      return LAUFEY_WEBVIEW_INVALID;
    NSError* err = nil;
    if (enabled && !ext_it->second.enabled) {
      if (![it->second.controller loadExtensionContext:ext_it->second.context
                                                 error:&err]) {
        std::string msg =
            err ? Utf8(err.localizedDescription) : "failed to enable extension";
        callback(user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
        return LAUFEY_WEBVIEW_OK;
      }
      ext_it->second.enabled = true;
    } else if (!enabled && ext_it->second.enabled) {
      if (![it->second.controller unloadExtensionContext:ext_it->second.context
                                                   error:&err]) {
        std::string msg = err ? Utf8(err.localizedDescription)
                              : "failed to disable extension";
        callback(user_data, LAUFEY_WEBVIEW_FAILED, msg.c_str());
        return LAUFEY_WEBVIEW_OK;
      }
      ext_it->second.enabled = false;
    }
    callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
    return LAUFEY_WEBVIEW_OK;
  }
#else
  (void)partition;
  (void)extension_id;
  (void)enabled;
  (void)callback;
  (void)user_data;
#endif
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t ExtensionRemove(const std::string& partition,
                        const std::string& extension_id,
                        laufey_webview_eval_fn callback, void* user_data) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    auto it = ExtensionPartitions().find(partition);
    if (it == ExtensionPartitions().end())
      return LAUFEY_WEBVIEW_INVALID;
    auto ext_it = it->second.extensions.find(extension_id);
    if (ext_it == it->second.extensions.end())
      return LAUFEY_WEBVIEW_INVALID;
    if (ext_it->second.enabled) {
      NSError* err = nil;
      [it->second.controller unloadExtensionContext:ext_it->second.context
                                              error:&err];
    }
    it->second.extensions.erase(ext_it);
    callback(user_data, LAUFEY_WEBVIEW_OK, "{}");
    return LAUFEY_WEBVIEW_OK;
  }
#else
  (void)partition;
  (void)extension_id;
  (void)callback;
  (void)user_data;
#endif
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t ExtensionOpenPopup(const std::string& partition,
                           const std::string& extension_id, uint32_t view_id) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    ChildView* v = Find(view_id);
    if (!v)
      return LAUFEY_WEBVIEW_CLOSED;
    auto it = ExtensionPartitions().find(partition);
    if (it == ExtensionPartitions().end())
      return LAUFEY_WEBVIEW_INVALID;
    auto ext_it = it->second.extensions.find(extension_id);
    if (ext_it == it->second.extensions.end() || !ext_it->second.enabled)
      return LAUFEY_WEBVIEW_INVALID;
    LaufeyWebExtensionTab* tab = it->second.tabs[view_id];
    WKWebExtensionAction* action = [ext_it->second.context actionForTab:tab];
    if (!action || !action.presentsPopup)
      return LAUFEY_WEBVIEW_INVALID;
    NSPopover* popover = action.popupPopover;
    if (!popover)
      return LAUFEY_WEBVIEW_FAILED;
    NSRect anchor = NSMakeRect(v->view.bounds.size.width - 24,
                               v->view.bounds.size.height - 8, 16, 16);
    [popover showRelativeToRect:anchor
                         ofView:v->view
                  preferredEdge:NSRectEdgeMinY];
    return LAUFEY_WEBVIEW_OK;
  }
#else
  (void)partition;
  (void)extension_id;
  (void)view_id;
#endif
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t ExtensionRespondPermission(uint64_t request_id, bool allow) {
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 150400
  if (@available(macOS 15.4, *)) {
    auto& m = PendingExtensionPermissions();
    auto it = m.find(request_id);
    if (it == m.end())
      return LAUFEY_WEBVIEW_INVALID;
    auto fn = std::move(it->second.resolve);
    m.erase(it);
    if (fn)
      fn(allow);
    return LAUFEY_WEBVIEW_OK;
  }
#else
  (void)request_id;
  (void)allow;
#endif
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

// --- API 72 implementations -------------------------------------------------

namespace {

NSData* RasterizePdfToImage(NSData* pdf_data, double scale, bool jpeg,
                            int32_t quality) {
  if (!pdf_data || pdf_data.length == 0)
    return nil;
  CGDataProviderRef provider =
      CGDataProviderCreateWithCFData((__bridge CFDataRef)pdf_data);
  if (!provider)
    return nil;
  CGPDFDocumentRef doc = CGPDFDocumentCreateWithProvider(provider);
  CGDataProviderRelease(provider);
  if (!doc)
    return nil;
  CGPDFPageRef page = CGPDFDocumentGetPage(doc, 1);
  if (!page) {
    CGPDFDocumentRelease(doc);
    return nil;
  }
  CGRect media = CGPDFPageGetBoxRect(page, kCGPDFMediaBox);
  if (media.size.width <= 0 || media.size.height <= 0) {
    CGPDFDocumentRelease(doc);
    return nil;
  }
  double eff = (scale > 0.0) ? scale : 1.0;
  double raw_w = media.size.width * eff;
  double raw_h = media.size.height * eff;
  constexpr double kMaxDim = 16384.0;
  constexpr double kMaxPixels = 64.0 * 1024.0 * 1024.0;
  if (raw_w > kMaxDim || raw_h > kMaxDim) {
    double f = std::min(kMaxDim / raw_w, kMaxDim / raw_h);
    raw_w *= f;
    raw_h *= f;
  }
  if (raw_w * raw_h > kMaxPixels) {
    double f = std::sqrt(kMaxPixels / (raw_w * raw_h));
    raw_w *= f;
    raw_h *= f;
  }
  size_t pw = static_cast<size_t>(std::max<long>(1L, std::lround(raw_w)));
  size_t ph = static_cast<size_t>(std::max<long>(1L, std::lround(raw_h)));
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate(
      nullptr, pw, ph, 8, 0, cs,
      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  CGColorSpaceRelease(cs);
  if (!ctx) {
    CGPDFDocumentRelease(doc);
    return nil;
  }
  CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
  CGContextFillRect(ctx, CGRectMake(0, 0, pw, ph));
  CGContextScaleCTM(ctx, static_cast<CGFloat>(pw) / media.size.width,
                    static_cast<CGFloat>(ph) / media.size.height);
  CGContextTranslateCTM(ctx, -media.origin.x, -media.origin.y);
  CGContextDrawPDFPage(ctx, page);
  CGImageRef cg = CGBitmapContextCreateImage(ctx);
  CGContextRelease(ctx);
  CGPDFDocumentRelease(doc);
  if (!cg)
    return nil;
  NSData* out = EncodeImage(cg, jpeg, quality);
  CGImageRelease(cg);
  return out;
}

WKWebsiteDataStore* CookieStoreForPartition(const std::string& partition) {
  WKWebsiteDataStore* store = Stores()[NS(partition)];
  if (store)
    return store;
  if (laufey_common::IsEphemeralPartition(partition) || !HasPersistentStores())
    return nil;
  return StoreFor(partition);
}

}  // namespace

int32_t SetSuspended(uint32_t id, bool suspended,
                     laufey_webview_eval_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  v->suspended = suspended;
  if (suspended) {
    ReturnFocusToPage(v, laufey_common::kWebViewFocusHidden);
    v = Find(id);
    if (!v)
      return LAUFEY_WEBVIEW_CLOSED;
    v->view.hidden = YES;
  } else {
    v->view.hidden = !v->visible;
  }
  if (@available(macOS 12.0, *)) {
    [v->view setAllMediaPlaybackSuspended:suspended ? YES : NO
                        completionHandler:^{
                          std::string json =
                              laufey_common::WebViewSuspendedJson(suspended);
                          callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
                        }];
    return LAUFEY_WEBVIEW_OK;
  }
  std::string json = laufey_common::WebViewSuspendedJson(suspended);
  callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  return LAUFEY_WEBVIEW_OK;
}

int32_t IsSuspended(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return -1;
  return v->suspended ? 1 : 0;
}

int32_t CaptureEx(uint32_t id, const laufey_common::WebViewCaptureOptions& opts,
                  laufey_webview_capture_fn callback, void* user_data) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  bool jpeg = opts.format == LAUFEY_WEBVIEW_CAPTURE_JPEG;
  CGFloat backing = v->view.window ? v->view.window.backingScaleFactor : 1.0;
  bool clip_within_viewport =
      !opts.has_clip ||
      (opts.clip.x + opts.clip.width <= v->bounds.width + 1.0 &&
       opts.clip.y + opts.clip.height <= v->bounds.height + 1.0);
  if (!opts.full_page && clip_within_viewport) {
    WKSnapshotConfiguration* config = [[WKSnapshotConfiguration alloc] init];
    config.afterScreenUpdates = NO;
    if (opts.has_clip) {
      config.rect = CGRectMake(opts.clip.x, opts.clip.y, opts.clip.width,
                               opts.clip.height);
    }
    if (opts.scale > 0.0) {
      double w_pts = opts.has_clip ? opts.clip.width : v->bounds.width;
      config.snapshotWidth = @(std::max(1.0, w_pts * opts.scale / backing));
    }
    int32_t quality = opts.quality;
    [v->view takeSnapshotWithConfiguration:config
                         completionHandler:^(NSImage* image, NSError* error) {
                           if (!image) {
                             std::string msg =
                                 error ? Utf8(error.localizedDescription)
                                       : std::string("nothing to capture");
                             callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr,
                                      0, msg.c_str());
                             return;
                           }
                           CGImageRef cg = [image CGImageForProposedRect:nullptr
                                                                 context:nil
                                                                   hints:nil];
                           NSData* data =
                               cg ? EncodeImage(cg, jpeg, quality) : nil;
                           if (!data) {
                             callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr,
                                      0, "the image could not be encoded");
                             return;
                           }
                           callback(user_data, LAUFEY_WEBVIEW_OK,
                                    static_cast<const uint8_t*>(data.bytes),
                                    data.length, nullptr);
                         }];
    return LAUFEY_WEBVIEW_OK;
  }
  if (@available(macOS 11.0, *)) {
    WKPDFConfiguration* pdf_cfg = [[WKPDFConfiguration alloc] init];
    if (opts.has_clip) {
      pdf_cfg.rect = CGRectMake(opts.clip.x, opts.clip.y, opts.clip.width,
                                opts.clip.height);
    }
    double eff_scale = opts.scale > 0.0 ? opts.scale : backing;
    int32_t quality = opts.quality;
    [v->view createPDFWithConfiguration:pdf_cfg
                      completionHandler:^(NSData* pdf_data, NSError* error) {
                        if (error || !pdf_data) {
                          std::string msg =
                              error ? Utf8(error.localizedDescription)
                                    : std::string("full-page capture failed");
                          callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                                   msg.c_str());
                          return;
                        }
                        NSData* img = RasterizePdfToImage(pdf_data, eff_scale,
                                                          jpeg, quality);
                        if (!img) {
                          callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
                                   "full-page capture rasterization failed");
                          return;
                        }
                        callback(user_data, LAUFEY_WEBVIEW_OK,
                                 static_cast<const uint8_t*>(img.bytes),
                                 img.length, nullptr);
                      }];
    return LAUFEY_WEBVIEW_OK;
  }
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t ListCookies(const std::string& partition, const std::string& domain,
                    laufey_webview_eval_fn callback, void* user_data) {
  WKWebsiteDataStore* store = CookieStoreForPartition(partition);
  if (!store) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "[]");
    return LAUFEY_WEBVIEW_OK;
  }
  std::string filter = domain;
  [store.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie*>* cookies) {
    std::vector<laufey_common::WebViewCookieFields> out;
    out.reserve(cookies.count);
    for (NSHTTPCookie* c in cookies) {
      std::string cdom = Utf8(c.domain);
      if (!laufey_common::CookieDomainMatches(cdom, filter))
        continue;
      laufey_common::WebViewCookieFields f;
      f.name = Utf8(c.name);
      f.value = Utf8(c.value);
      f.domain = cdom;
      f.path = Utf8(c.path);
      f.http_only = c.isHTTPOnly != NO;
      f.secure = c.isSecure != NO;
      f.session = c.isSessionOnly != NO || c.expiresDate == nil;
      if (c.expiresDate) {
        f.has_expires = true;
        f.expires = c.expiresDate.timeIntervalSince1970;
      }
      if (@available(macOS 10.15, *)) {
        if ([c.sameSitePolicy isEqualToString:NSHTTPCookieSameSiteLax]) {
          f.same_site = "lax";
        } else if ([c.sameSitePolicy
                       isEqualToString:NSHTTPCookieSameSiteStrict]) {
          f.same_site = "strict";
        }
      }
      out.push_back(std::move(f));
    }
    std::string json = laufey_common::WebViewCookieListJson(out);
    callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
  }];
  return LAUFEY_WEBVIEW_OK;
}

int32_t DeleteCookie(const std::string& partition,
                     const laufey_common::WebViewDeleteCookieRequest& req,
                     laufey_webview_eval_fn callback, void* user_data) {
  WKWebsiteDataStore* store = CookieStoreForPartition(partition);
  if (!store) {
    callback(user_data, LAUFEY_WEBVIEW_OK, "{\"deleted\":0}");
    return LAUFEY_WEBVIEW_OK;
  }
  laufey_common::WebViewDeleteCookieRequest target = req;
  WKHTTPCookieStore* cookie_store = store.httpCookieStore;
  [cookie_store getAllCookies:^(NSArray<NSHTTPCookie*>* cookies) {
    NSMutableArray<NSHTTPCookie*>* matches = [NSMutableArray array];
    for (NSHTTPCookie* c in cookies) {
      if (Utf8(c.name) != target.name)
        continue;
      if (!laufey_common::CookieDomainEquals(Utf8(c.domain), target.domain))
        continue;
      if (!target.path.empty() && Utf8(c.path) != target.path)
        continue;
      [matches addObject:c];
    }
    if (matches.count == 0) {
      callback(user_data, LAUFEY_WEBVIEW_OK, "{\"deleted\":0}");
      return;
    }
    size_t count = matches.count;
    dispatch_group_t grp = dispatch_group_create();
    for (NSHTTPCookie* c in matches) {
      dispatch_group_enter(grp);
      [cookie_store deleteCookie:c
               completionHandler:^{
                 dispatch_group_leave(grp);
               }];
    }
    dispatch_group_notify(grp, dispatch_get_main_queue(), ^{
      std::string json = "{\"deleted\":" + std::to_string(count) + "}";
      callback(user_data, LAUFEY_WEBVIEW_OK, json.c_str());
    });
  }];
  return LAUFEY_WEBVIEW_OK;
}

int32_t SetNowPlaying(uint32_t id,
                      const laufey_common::WebViewNowPlayingFields& meta) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (!meta.active) {
    ClearNowPlayingIfOwned(id);
    return LAUFEY_WEBVIEW_OK;
  }
  EnsureRemoteCommandCenter();
  g_active_media_view_id = id;
  if (meta.has_title)
    v->media_title = meta.title;
  if (meta.has_artist)
    v->media_artist = meta.artist;
  if (meta.has_artwork)
    v->media_artwork = meta.artwork;
  auto ms = BuildMediaState(v);
  bool playing = meta.has_playing ? meta.playing : ms.playing;
  NSMutableDictionary* info = [NSMutableDictionary dictionary];
  std::string title = meta.has_title ? meta.title : ms.title;
  std::string artist = meta.has_artist ? meta.artist : ms.artist;
  if (!title.empty())
    info[MPMediaItemPropertyTitle] = NS(title);
  if (!artist.empty())
    info[MPMediaItemPropertyArtist] = NS(artist);
  if (meta.has_album && !meta.album.empty())
    info[MPMediaItemPropertyAlbumTitle] = NS(meta.album);
  if (meta.has_duration)
    info[MPMediaItemPropertyPlaybackDuration] = @(meta.duration_sec);
  if (meta.has_position)
    info[MPNowPlayingInfoPropertyElapsedPlaybackTime] = @(meta.position_sec);
  info[MPNowPlayingInfoPropertyPlaybackRate] = playing ? @1.0 : @0.0;
  MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
  center.nowPlayingInfo = info;
  center.playbackState = playing ? MPNowPlayingPlaybackStatePlaying
                                 : MPNowPlayingPlaybackStatePaused;
  MPRemoteCommandCenter* cc = [MPRemoteCommandCenter sharedCommandCenter];
  if (meta.has_can_next)
    cc.nextTrackCommand.enabled = meta.can_next ? YES : NO;
  if (meta.has_can_previous)
    cc.previousTrackCommand.enabled = meta.can_previous ? YES : NO;
  return LAUFEY_WEBVIEW_OK;
}

// --- API 73 implementations (media playback pause & suspension) --------------

int32_t PauseAllMediaPlayback(uint32_t id) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (@available(macOS 12.0, *)) {
    [v->view pauseAllMediaPlaybackWithCompletionHandler:nil];
    return LAUFEY_WEBVIEW_OK;
  }
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

int32_t SetMediaPlaybackSuspended(uint32_t id, bool suspended) {
  ChildView* v = Find(id);
  if (!v)
    return LAUFEY_WEBVIEW_CLOSED;
  if (@available(macOS 12.0, *)) {
    [v->view setAllMediaPlaybackSuspended:(suspended ? YES : NO)
                        completionHandler:nil];
    return LAUFEY_WEBVIEW_OK;
  }
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

// --- API 74 implementations (programmatic URL download) ----------------------

int32_t DownloadUrl(uint32_t id, const std::string& url,
                    const std::string& /*options_json*/) {
  ChildView* v = Find(id);
  if (!v || !v->view)
    return LAUFEY_WEBVIEW_CLOSED;
  if (@available(macOS 11.3, *)) {
    NSURL* nsurl = [NSURL URLWithString:NS(url)];
    if (!nsurl)
      return LAUFEY_WEBVIEW_INVALID;
    NSURLRequest* req = [NSURLRequest requestWithURL:nsurl];
    LaufeyChildWebViewDelegate* delegate = v->delegate;
    [v->view startDownloadUsingRequest:req
                     completionHandler:^(WKDownload* dl) {
                       if (dl && delegate) {
                         [delegate adoptDownload:dl];
                       }
                     }];
    return LAUFEY_WEBVIEW_OK;
  }
  return LAUFEY_WEBVIEW_UNSUPPORTED;
}

}  // namespace laufey_child_webview_mac
