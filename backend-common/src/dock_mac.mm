// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// App-scoped macOS dock primitives. All run on the main queue because
// NSApp / NSDockTile interactions must happen on main.

#include "laufey_backend_common.h"
#include "laufey_dock_progress.h"

#import <AppKit/AppKit.h>

#include <cmath>

// The Dock tile while a progress bar shows (laufey_dock_progress.h): the app
// icon, then the bar along the bottom. The badge (setBadgeLabel) is drawn by
// the Dock over the content view, so it keeps showing. The tile is a
// snapshot: it is redrawn only on -[NSDockTile display].
@interface LaufeyDockProgressView : NSView
@property(nonatomic) int progressState;
@property(nonatomic) double progressValue;
// INDETERMINATE: where the moving segment is, 0..1.
@property(nonatomic) double phase;
@end

@implementation LaufeyDockProgressView

- (void)drawRect:(NSRect)dirtyRect {
  NSRect b = self.bounds;
  [[NSApp applicationIconImage] drawInRect:b
                                  fromRect:NSZeroRect
                                 operation:NSCompositingOperationSourceOver
                                  fraction:1.0];
  // Inset like the Dock's icon artwork, near the bottom edge.
  CGFloat height = MAX(4.0, round(NSHeight(b) * 0.1));
  NSRect track = NSMakeRect(NSMinX(b) + round(NSWidth(b) * 0.12),
                            NSMinY(b) + round(NSHeight(b) * 0.1),
                            round(NSWidth(b) * 0.76), height);
  CGFloat radius = height / 2;
  [[NSColor colorWithWhite:0 alpha:0.6] setFill];
  [[NSBezierPath bezierPathWithRoundedRect:track xRadius:radius
                                   yRadius:radius] fill];
  NSRect fill = NSInsetRect(track, 1, 1);
  if (self.progressState == LAUFEY_DOCK_PROGRESS_INDETERMINATE) {
    CGFloat segment = round(NSWidth(fill) * 0.3);
    fill.origin.x += (NSWidth(fill) - segment) * self.phase;
    fill.size.width = segment;
  } else {
    fill.size.width = NSWidth(fill) * self.progressValue;
  }
  if (NSWidth(fill) <= 0)
    return;
  NSColor* color = [NSColor systemBlueColor];
  if (self.progressState == LAUFEY_DOCK_PROGRESS_ERROR)
    color = [NSColor systemRedColor];
  else if (self.progressState == LAUFEY_DOCK_PROGRESS_PAUSED)
    color = [NSColor systemYellowColor];
  [color setFill];
  CGFloat inner = NSHeight(fill) / 2;
  [[NSBezierPath bezierPathWithRoundedRect:fill xRadius:inner
                                   yRadius:inner] fill];
}

@end

namespace laufey_common {

void SetDockBadgeMac(const char* badge_or_null) {
  NSString* ns = (badge_or_null && *badge_or_null)
                     ? [NSString stringWithUTF8String:badge_or_null]
                     : nil;
  dispatch_async(dispatch_get_main_queue(), ^{
    NSDockTile* tile = [NSApp dockTile];
    [tile setBadgeLabel:ns];
    [tile display];
  });
}

namespace {
// Main queue only.
LaufeyDockProgressView* g_progress_view = nil;
NSTimer* g_progress_timer = nil;
// The indeterminate segment's position over a back-and-forth cycle, 0..2.
double g_progress_cycle = 0;
}  // namespace

void SetDockProgressMac(const DockProgress& progress) {
  DockProgress p = progress;
  dispatch_async(dispatch_get_main_queue(), ^{
    NSDockTile* tile = [NSApp dockTile];
    bool indeterminate = p.state == LAUFEY_DOCK_PROGRESS_INDETERMINATE;
    if (!indeterminate && g_progress_timer) {
      [g_progress_timer invalidate];
      g_progress_timer = nil;
    }
    if (p.state == LAUFEY_DOCK_PROGRESS_NONE) {
      // The plain icon again (the badge stays).
      g_progress_view = nil;
      [tile setContentView:nil];
      [tile display];
      return;
    }
    if (!g_progress_view) {
      NSSize size = [tile size];
      g_progress_view = [[LaufeyDockProgressView alloc]
          initWithFrame:NSMakeRect(0, 0, size.width, size.height)];
    }
    g_progress_view.progressState = p.state;
    g_progress_view.progressValue = p.value;
    if ([tile contentView] != g_progress_view)
      [tile setContentView:g_progress_view];
    if (indeterminate && !g_progress_timer) {
      // The tile is a snapshot: move the segment ten times a second.
      g_progress_cycle = 0;
      g_progress_timer = [NSTimer
          timerWithTimeInterval:0.1
                        repeats:YES
                          block:^(NSTimer*) {
                            g_progress_cycle =
                                fmod(g_progress_cycle + 0.05, 2.0);
                            g_progress_view.phase = g_progress_cycle <= 1
                                                        ? g_progress_cycle
                                                        : 2 - g_progress_cycle;
                            [[NSApp dockTile] display];
                          }];
      [[NSRunLoop mainRunLoop] addTimer:g_progress_timer
                                forMode:NSRunLoopCommonModes];
    }
    [tile display];
  });
}

void BounceDockMac(int type) {
  NSRequestUserAttentionType t = (type == LAUFEY_DOCK_BOUNCE_CRITICAL)
                                     ? NSCriticalRequest
                                     : NSInformationalRequest;
  dispatch_async(dispatch_get_main_queue(), ^{
    [NSApp requestUserAttention:t];
  });
}

void SetDockVisibleMac(bool visible) {
  NSApplicationActivationPolicy policy =
      visible ? NSApplicationActivationPolicyRegular
              : NSApplicationActivationPolicyAccessory;
  dispatch_async(dispatch_get_main_queue(), ^{
    [NSApp setActivationPolicy:policy];
  });
}

// --- Dock menu + reopen handler storage (read by each backend's AppDelegate)

namespace {
NSMenu* g_dock_menu = nil;
laufey_dock_reopen_fn g_dock_reopen_fn = nullptr;
void* g_dock_reopen_data = nullptr;
}  // namespace

void SetDockMenuMac(NSMenu* menu) {
  g_dock_menu = menu;
}

NSMenu* GetDockMenuMac() {
  return g_dock_menu;
}

void SetDockReopenHandlerMac(laufey_dock_reopen_fn handler, void* user_data) {
  g_dock_reopen_fn = handler;
  g_dock_reopen_data = user_data;
}

void FireDockReopenMac(bool has_visible_windows) {
  if (g_dock_reopen_fn) {
    g_dock_reopen_fn(g_dock_reopen_data, has_visible_windows);
  }
}

}  // namespace laufey_common
