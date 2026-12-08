// Copyright 2026 Brainwires. All rights reserved. MIT license.
//
// The default web browser on macOS (API 65): LaunchServices through
// NSWorkspace. The status compares the app NSWorkspace would open an http /
// https URL with against the running bundle. Setting uses
// setDefaultApplicationAtURL:toOpenURLsWithScheme: (macOS 12+), for which
// the system asks the user to confirm ("Do you want to change your default
// web browser?"); earlier systems use LSSetDefaultHandlerForURLScheme.
// LaunchServices offers an app as a browser only when its Info.plist claims
// http and https (CFBundleURLTypes) and HTML documents (CFBundleDocumentTypes
// with public.html), so without them the status's canSet is false. See
// docs/default-browser.md.

#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>

#include <memory>
#include <mutex>

#include "laufey_default_browser.h"

namespace laufey_common {

namespace {

bool InAppBundle() {
  NSBundle* bundle = [NSBundle mainBundle];
  return bundle.bundleIdentifier.length > 0 &&
         [bundle.bundlePath.pathExtension isEqualToString:@"app"];
}

// Whether `app` (an application's URL) is this bundle.
bool IsThisApp(NSURL* app) {
  if (!app)
    return false;
  NSBundle* main = [NSBundle mainBundle];
  NSString* ours = main.bundleIdentifier;
  NSString* theirs = [NSBundle bundleWithURL:app].bundleIdentifier;
  if (ours.length > 0 && theirs.length > 0)
    return [ours caseInsensitiveCompare:theirs] == NSOrderedSame;
  return [app.URLByStandardizingPath.URLByResolvingSymlinksInPath
      isEqual:main.bundleURL.URLByStandardizingPath
                  .URLByResolvingSymlinksInPath];
}

// Whether LaunchServices sends `scheme` URLs to this app.
bool HandlesScheme(NSString* scheme) {
  NSURL* probe =
      [NSURL URLWithString:[scheme stringByAppendingString:@"://example.com/"]];
  NSURL* app = [[NSWorkspace sharedWorkspace] URLForApplicationToOpenURL:probe];
  if (app)
    return IsThisApp(app);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  CFStringRef handler =
      LSCopyDefaultHandlerForURLScheme((__bridge CFStringRef)scheme);
#pragma clang diagnostic pop
  if (!handler)
    return false;
  NSString* ours = [NSBundle mainBundle].bundleIdentifier;
  bool same = ours.length > 0 &&
              [ours caseInsensitiveCompare:(__bridge NSString*)handler] ==
                  NSOrderedSame;
  CFRelease(handler);
  return same;
}

// What the bundle's Info.plist lacks for LaunchServices to take it as a
// browser: the http / https URL schemes and the public.html document type.
std::vector<std::string> MissingDeclarations() {
  NSDictionary* info = [NSBundle mainBundle].infoDictionary;
  bool http = false, https = false, html = false;
  id url_types = info[@"CFBundleURLTypes"];
  if ([url_types isKindOfClass:[NSArray class]]) {
    for (id type in (NSArray*)url_types) {
      if (![type isKindOfClass:[NSDictionary class]])
        continue;
      id schemes = ((NSDictionary*)type)[@"CFBundleURLSchemes"];
      if (![schemes isKindOfClass:[NSArray class]])
        continue;
      for (id s in (NSArray*)schemes) {
        if (![s isKindOfClass:[NSString class]])
          continue;
        NSString* lower = [(NSString*)s lowercaseString];
        http = http || [lower isEqualToString:@"http"];
        https = https || [lower isEqualToString:@"https"];
      }
    }
  }
  id doc_types = info[@"CFBundleDocumentTypes"];
  if ([doc_types isKindOfClass:[NSArray class]]) {
    for (id type in (NSArray*)doc_types) {
      if (![type isKindOfClass:[NSDictionary class]])
        continue;
      id utis = ((NSDictionary*)type)[@"LSItemContentTypes"];
      if (![utis isKindOfClass:[NSArray class]])
        continue;
      for (id u in (NSArray*)utis) {
        if ([u isKindOfClass:[NSString class]] &&
            [(NSString*)u isEqualToString:@"public.html"])
          html = true;
      }
    }
  }
  std::vector<std::string> missing;
  if (!http)
    missing.push_back("the http URL scheme (CFBundleURLTypes)");
  if (!https)
    missing.push_back("the https URL scheme (CFBundleURLTypes)");
  if (!html)
    missing.push_back("the public.html document type (CFBundleDocumentTypes)");
  return missing;
}

std::string ErrorText(NSError* error) {
  NSString* text = error.localizedDescription ?: @"unknown error";
  return std::string(text.UTF8String ?: "unknown error") + " (" +
         (error.domain.UTF8String ?: "") + " " +
         std::to_string(static_cast<long>(error.code)) + ")";
}

bool IsCancel(NSError* error) {
  if ([error.domain isEqualToString:NSCocoaErrorDomain] &&
      error.code == NSUserCancelledError)
    return true;
  if ([error.domain isEqualToString:NSOSStatusErrorDomain] &&
      error.code == userCanceledErr)
    return true;
  return false;
}

using Done = std::function<void(int32_t, const DefaultBrowserStatus&)>;

// Reports once the attempt is over: OK when the app now handles both
// schemes, else DECLINED / FAILED by the error (or DECLINED without one:
// the OS left the default as it was).
void Finish(const Done& done, NSError* error) {
  DefaultBrowserStatus status;
  ReadDefaultBrowserStatus(&status);
  if (status.http && status.https) {
    status.reason.clear();
    done(LAUFEY_DEFAULT_BROWSER_OK, status);
  } else if (error && !IsCancel(error)) {
    status.reason = "LaunchServices refused: " + ErrorText(error);
    done(LAUFEY_DEFAULT_BROWSER_FAILED, status);
  } else {
    status.reason = "the user kept the current default browser";
    done(LAUFEY_DEFAULT_BROWSER_DECLINED, status);
  }
}

}  // namespace

bool ReadDefaultBrowserStatus(DefaultBrowserStatus* out) {
  @autoreleasepool {
    *out = DefaultBrowserStatus();
    out->http = HandlesScheme(@"http");
    out->https = HandlesScheme(@"https");
    if (!InAppBundle()) {
      out->reason =
          "the app isn't running from an app bundle (no bundle identifier)";
      return true;
    }
    std::vector<std::string> missing = MissingDeclarations();
    if (!missing.empty()) {
      out->reason = "the app's Info.plist doesn't declare " +
                    JoinWithAnd(missing) +
                    ", which macOS requires of a default browser";
      return true;
    }
    out->can_set = true;
    return true;
  }
}

void SetDefaultBrowserPlatform(Done done) {
  @autoreleasepool {
    DefaultBrowserStatus status;
    ReadDefaultBrowserStatus(&status);
    if (status.http && status.https) {
      done(LAUFEY_DEFAULT_BROWSER_OK, status);
      return;
    }
    if (!status.can_set) {
      done(LAUFEY_DEFAULT_BROWSER_NOT_SUPPORTED, status);
      return;
    }
    NSBundle* main = [NSBundle mainBundle];
    if (@available(macOS 12.0, *)) {
      NSWorkspace* ws = [NSWorkspace sharedWorkspace];
      NSURL* bundle_url = main.bundleURL;
      auto shared = std::make_shared<Done>(std::move(done));
      // http first: changing it is what the system confirms with the user,
      // and the system usually moves https with it. https is asked for
      // separately when it didn't follow.
      [ws setDefaultApplicationAtURL:bundle_url
                toOpenURLsWithScheme:@"http"
                   completionHandler:^(NSError* error) {
                     if (error) {
                       Finish(*shared, error);
                       return;
                     }
                     if (HandlesScheme(@"https")) {
                       Finish(*shared, nil);
                       return;
                     }
                     // The shared workspace again (a singleton): capturing
                     // `ws` here would hold it from its own handler.
                     [[NSWorkspace sharedWorkspace]
                         setDefaultApplicationAtURL:bundle_url
                               toOpenURLsWithScheme:@"https"
                                  completionHandler:^(NSError* error2) {
                                    Finish(*shared, error2);
                                  }];
                   }];
      return;
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CFStringRef id_ref = (__bridge CFStringRef)main.bundleIdentifier;
    OSStatus st = LSSetDefaultHandlerForURLScheme(CFSTR("http"), id_ref);
    if (st == noErr)
      st = LSSetDefaultHandlerForURLScheme(CFSTR("https"), id_ref);
#pragma clang diagnostic pop
    NSError* error = st == noErr
                         ? nil
                         : [NSError errorWithDomain:NSOSStatusErrorDomain
                                               code:st
                                           userInfo:nil];
    Finish(done, error);
  }
}

}  // namespace laufey_common
