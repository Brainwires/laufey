// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// macOS-only unit tests for the custom traffic-light position
// (MacSetTrafficLightPosition in window_mac.mm): on a window whose content
// extends under a transparent title bar, (x, y) puts the close button's
// top-left x points from the window's left edge and y points down from its
// top edge, with the system's spacing, and keeps it there through a resize,
// a title change, AppKit's own title bar layout and a title bar style
// change; a reset puts AppKit's layout back; a normal title bar keeps the
// system's layout. Needs a window server session (a macOS runner has one).
// Run via `ctest --test-dir webview/build -R traffic_lights`.

#include "laufey_window.h"

#import <Cocoa/Cocoa.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace laufey_common;

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

static bool Near(CGFloat a, CGFloat b) {
  return std::fabs(a - b) < 0.5;
}

static NSWindow* MakeWindow(bool hidden_title_bar) {
  NSWindowStyleMask style =
      NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
      NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
  if (hidden_title_bar)
    style |= NSWindowStyleMaskFullSizeContentView;
  NSWindow* window =
      [[NSWindow alloc] initWithContentRect:NSMakeRect(40, 40, 480, 320)
                                  styleMask:style
                                    backing:NSBackingStoreBuffered
                                      defer:NO];
  window.releasedWhenClosed = NO;
  if (hidden_title_bar) {
    window.titlebarAppearsTransparent = YES;
    window.titleVisibility = NSWindowTitleHidden;
  }
  window.title = @"traffic lights";
  return window;
}

static void Spin() {
  [[NSRunLoop currentRunLoop]
      runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
}

// A button's frame in window coordinates (bottom-left origin of the frame).
static NSRect InWindow(NSWindow* window, NSWindowButton which) {
  NSButton* button = [window standardWindowButton:which];
  return [button convertRect:button.bounds toView:nil];
}

// The zoom button's left edge from the close button's in AppKit's own layout
// (not always twice the first gap), measured before the first override.
static CGFloat g_zoom_gap = 0;

static CGFloat Spacing(NSWindow* window) {
  return NSMinX(InWindow(window, NSWindowMiniaturizeButton)) -
         NSMinX(InWindow(window, NSWindowCloseButton));
}

// The close button's top-left is (x, y) from the window's top-left, the
// others keep AppKit's gaps from it, and all three share its top edge.
static int g_line = 0;
#define EXPECT_PLACED(...)     \
  do {                         \
    g_line = __LINE__;         \
    ExpectPlaced(__VA_ARGS__); \
  } while (0)

static void ExpectPlaced(NSWindow* window, int x, int y, CGFloat spacing) {
  CGFloat top = NSHeight(window.frame) - y;
  NSRect close = InWindow(window, NSWindowCloseButton);
  NSRect mini = InWindow(window, NSWindowMiniaturizeButton);
  NSRect zoom = InWindow(window, NSWindowZoomButton);
  if (!Near(NSMinX(mini), x + spacing) || !Near(NSMinX(zoom), x + g_zoom_gap)) {
    std::fprintf(stderr,
                 "buttons at x %.1f / %.1f / %.1f, wanted %d / %.1f / %.1f "
                 "(spacing %.1f; check at line %d)\n",
                 NSMinX(close), NSMinX(mini), NSMinX(zoom), x, x + spacing,
                 x + g_zoom_gap, spacing, g_line);
  }
  if (!Near(NSMinX(close), x) || !Near(NSMaxY(close), top)) {
    std::fprintf(stderr,
                 "close button at (%.1f, %.1f) from the top-left, "
                 "wanted (%d, %d); window height %.1f\n",
                 NSMinX(close), NSHeight(window.frame) - NSMaxY(close), x, y,
                 NSHeight(window.frame));
  }
  EXPECT(Near(NSMinX(close), x));
  EXPECT(Near(NSMaxY(close), top));
  EXPECT(Near(NSMinX(mini), x + spacing));
  EXPECT(Near(NSMinX(zoom), x + g_zoom_gap));
  EXPECT(Near(NSMaxY(mini), top));
  EXPECT(Near(NSMaxY(zoom), top));
  // The title bar container is y + button height + y tall, pinned to the
  // window's top.
  NSView* container =
      [window standardWindowButton:NSWindowCloseButton].superview.superview;
  EXPECT(Near(NSHeight(container.frame), 2 * y + NSHeight(close)));
  EXPECT(Near(NSMaxY(container.frame), NSHeight(window.frame)));
}

int main() {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

    // --- A hidden (transparent, full-size content) title bar ---
    NSWindow* window = MakeWindow(true);
    void* handle = (__bridge void*)window;
    MacWatchWindowState(handle, 1);
    [window orderFront:nil];
    Spin();
    NSRect system_close = InWindow(window, NSWindowCloseButton);
    CGFloat system_top = NSHeight(window.frame) - NSMaxY(system_close);
    CGFloat spacing = Spacing(window);
    EXPECT(spacing > 0);
    g_zoom_gap = NSMinX(InWindow(window, NSWindowZoomButton)) -
                 NSMinX(InWindow(window, NSWindowCloseButton));
    EXPECT(g_zoom_gap > spacing);

    EXPECT(MacSetTrafficLightPosition(handle, 12, 12));
    EXPECT_PLACED(window, 12, 12, spacing);
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);
    // Another position replaces it.
    EXPECT(MacSetTrafficLightPosition(handle, 20, 18));
    Spin();
    EXPECT_PLACED(window, 20, 18, spacing);
    EXPECT(MacSetTrafficLightPosition(handle, 12, 12));
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);

    // A resize: still (12, 12) from the new top-left.
    NSRect frame = window.frame;
    frame.size.width += 120;
    frame.size.height += 90;
    [window setFrame:frame display:YES];
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);
    frame.size.height -= 150;
    [window setFrame:frame display:YES];
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);

    // A title change and AppKit's own title bar layout pass.
    window.title = @"another title";
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);
    NSView* container =
        [window standardWindowButton:NSWindowCloseButton].superview.superview;
    [container setNeedsLayout:YES];
    [container.superview setNeedsLayout:YES];
    [container.superview layoutSubtreeIfNeeded];
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);

    // Key and main changes.
    [window makeKeyAndOrderFront:nil];
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);
    NSWindow* other = MakeWindow(false);
    [other makeKeyAndOrderFront:nil];
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);
    [window makeKeyAndOrderFront:nil];
    [other close];
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);

    // A title bar style change (HIDDEN_INSET's toolbar re-lays the bar out).
    // HIDDEN_INSET has its own AppKit layout (gaps included): measured on a
    // fresh window of that style, which laufey keeps for the buttons.
    NSWindow* inset = MakeWindow(true);
    void* inset_handle = (__bridge void*)inset;
    MacWatchWindowState(inset_handle, 3);
    EXPECT(MacSetTitlebarStyle(inset_handle, LAUFEY_TITLEBAR_HIDDEN_INSET));
    [inset orderFront:nil];
    Spin();
    CGFloat inset_spacing = Spacing(inset);
    CGFloat inset_zoom_gap = NSMinX(InWindow(inset, NSWindowZoomButton)) -
                             NSMinX(InWindow(inset, NSWindowCloseButton));
    MacUnwatchWindowState(inset_handle);
    [inset close];
    Spin();
    CGFloat zoom_gap = g_zoom_gap;
    EXPECT(MacSetTitlebarStyle(handle, LAUFEY_TITLEBAR_HIDDEN_INSET));
    Spin();
    g_zoom_gap = inset_zoom_gap;
    EXPECT_PLACED(window, 12, 12, inset_spacing);
    g_zoom_gap = zoom_gap;
    EXPECT(MacSetTitlebarStyle(handle, LAUFEY_TITLEBAR_HIDDEN));
    Spin();
    EXPECT_PLACED(window, 12, 12, spacing);

    // Reset: AppKit's layout back, at the same inset from the top.
    EXPECT(MacSetTrafficLightPosition(handle, -1, -1));
    Spin();
    NSRect back = InWindow(window, NSWindowCloseButton);
    EXPECT(Near(NSMinX(back), NSMinX(system_close)));
    EXPECT(Near(NSHeight(window.frame) - NSMaxY(back), system_top));
    // And it stays AppKit's through a resize.
    frame.size.height += 40;
    [window setFrame:frame display:YES];
    Spin();
    back = InWindow(window, NSWindowCloseButton);
    EXPECT(Near(NSMinX(back), NSMinX(system_close)));
    EXPECT(Near(NSHeight(window.frame) - NSMaxY(back), system_top));

    // --- A normal title bar keeps the system's layout ---
    NSWindow* normal = MakeWindow(false);
    void* normal_handle = (__bridge void*)normal;
    MacWatchWindowState(normal_handle, 2);
    [normal orderFront:nil];
    Spin();
    NSRect normal_close = InWindow(normal, NSWindowCloseButton);
    CGFloat normal_top = NSHeight(normal.frame) - NSMaxY(normal_close);
    EXPECT(MacSetTrafficLightPosition(normal_handle, 12, 12));
    Spin();
    NSRect still = InWindow(normal, NSWindowCloseButton);
    EXPECT(Near(NSMinX(still), NSMinX(normal_close)));
    EXPECT(Near(NSHeight(normal.frame) - NSMaxY(still), normal_top));
    // Hiding the title bar applies the recorded position.
    EXPECT(MacSetTitlebarStyle(normal_handle, LAUFEY_TITLEBAR_HIDDEN));
    Spin();
    ExpectPlaced(normal, 12, 12, Spacing(normal));
    // And the default title bar puts the system's layout back.
    EXPECT(MacSetTitlebarStyle(normal_handle, LAUFEY_TITLEBAR_DEFAULT));
    Spin();
    still = InWindow(normal, NSWindowCloseButton);
    EXPECT(Near(NSMinX(still), NSMinX(normal_close)));
    EXPECT(Near(NSHeight(normal.frame) - NSMaxY(still), normal_top));

    // An untitled window has no traffic lights.
    NSWindow* borderless =
        [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 100)
                                    styleMask:NSWindowStyleMaskBorderless
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
    borderless.releasedWhenClosed = NO;
    EXPECT(!MacSetTrafficLightPosition((__bridge void*)borderless, 12, 12));
    EXPECT(!MacSetTrafficLightPosition(nullptr, 12, 12));

    MacUnwatchWindowState(handle);
    MacUnwatchWindowState(normal_handle);
    [window close];
    [normal close];
    std::printf("traffic_lights_mac_test: ok\n");
  }
  return 0;
}
