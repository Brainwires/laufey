// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// macOS window state, size constraints, screens, title bar, traffic lights
// and vibrancy on an NSWindow, shared by the WKWebView and CEF backends. See
// laufey_window.h.

#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <set>

#include "laufey_backdrop_options.h"
#include "laufey_hidden_window_mac.h"
#include "laufey_launch_config.h"
#include "laufey_title_options.h"
#include "laufey_ui_tasks.h"
#include "laufey_window.h"

namespace laufey_common {

namespace {

CGFloat PrimaryScreenHeight() {
  NSScreen* primary = [[NSScreen screens] firstObject];
  return primary ? primary.frame.size.height : 0;
}

// Cocoa's bottom-left global rect to the top-left space anchored to the
// primary screen that get_window_position uses.
NSRect FlipRect(NSRect r) {
  r.origin.y = PrimaryScreenHeight() - r.origin.y - r.size.height;
  return r;
}

bool IsFullscreen(NSWindow* w) {
  return (w.styleMask & NSWindowStyleMaskFullScreen) != 0;
}

bool LogicalFullscreen(NSWindow* w);

uint32_t StateOf(NSWindow* w) {
  uint32_t state = 0;
  if (LogicalFullscreen(w)) {
    state |= LAUFEY_WINDOW_STATE_FULLSCREEN;
  } else if ((w.styleMask & NSWindowStyleMaskTitled) &&
             (w.styleMask & NSWindowStyleMaskResizable)) {
    if ([w isZoomed])
      state |= LAUFEY_WINDOW_STATE_MAXIMIZED;
  } else if (NSScreen* screen = w.screen) {
    // A borderless window has no zoom button, and -isZoomed is meaningless
    // there; it is maximized when it fills the visible frame.
    if (NSEqualRects(w.frame, screen.visibleFrame))
      state |= LAUFEY_WINDOW_STATE_MAXIMIZED;
  }
  if ([w isMiniaturized])
    state |= LAUFEY_WINDOW_STATE_MINIMIZED;
  return state;
}

// --- Per-window watch state ---

struct Watch {
  uint32_t window_id = 0;
  NSMutableArray* observers = nil;
  // The custom traffic-light position (set_window_traffic_light_position):
  // the close button's top-left, in points from the window's top-left.
  bool has_traffic_light = false;
  int traffic_x = 0;
  int traffic_y = 0;
  // While it is applied: the frame-change observers on the title bar's views
  // (AppKit lays them out again on its own passes) and on the window, and
  // the views they watch (AppKit may build new ones).
  NSMutableArray* traffic_observers = nil;
  __weak NSView* traffic_container = nil;
  __weak NSView* traffic_close = nil;
  // AppKit's own layout from before the first override (the container's
  // height and each button's origin in its superview), put back on reset
  // and before a title bar change.
  bool has_traffic_defaults = false;
  CGFloat traffic_default_height = 0;
  NSPoint traffic_default_origins[3] = {};
  // Frame + style before a borderless "maximize" (no zoom button to undo
  // it), so unmaximize can put it back.
  bool has_borderless_restore = false;
  NSRect borderless_restore;
  // A fullscreen Space transition in progress: AppKit sets the fullscreen
  // style bit when it starts, refuses a toggle until it ends ("not in
  // fullscreen state"), and only then is the change done. +1 entering, -1
  // leaving, 0 none.
  int fs_transition = 0;
  // An enter / leave requested during a transition, applied when it ends.
  int pending_fs_action = 0;
  // The title bar style, title visibility and toolbar style (API 57), so
  // each setter can compose the other two (laufey_title_options.h).
  TitleOptions title;
};

std::mutex g_watch_mutex;
std::map<void*, Watch> g_watches;

Watch* FindWatch(NSWindow* w) {
  auto it = g_watches.find((__bridge void*)w);
  return it == g_watches.end() ? nullptr : &it->second;
}

// Fullscreen as the state API reports it: the style bit, except that a
// transition counts as done only when AppKit says it ended.
bool LogicalFullscreen(NSWindow* w) {
  int transition = 0;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    if (Watch* watch = FindWatch(w))
      transition = watch->fs_transition;
  }
  if (transition > 0)
    return false;
  if (transition < 0)
    return true;
  return IsFullscreen(w);
}

// Records a transition starting (+1 / -1) or ending (0). Returns the action
// queued during it when it ends (0 if none).
int SetFullscreenTransition(NSWindow* w, int transition) {
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch* watch = FindWatch(w);
    if (!watch)
      return 0;
    watch->fs_transition = transition;
    if (transition == 0) {
      int pending = watch->pending_fs_action;
      watch->pending_fs_action = 0;
      return pending;
    }
  }
  // A transition that never ends (AppKit only tells the window's delegate
  // about a failed one) must not freeze the state: give up after 5 s.
  __weak NSWindow* weak = w;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                 dispatch_get_main_queue(), ^{
                   NSWindow* strong = weak;
                   if (!strong)
                     return;
                   std::lock_guard<std::mutex> lock(g_watch_mutex);
                   if (Watch* watch = FindWatch(strong)) {
                     if (watch->fs_transition == transition) {
                       watch->fs_transition = 0;
                       watch->pending_fs_action = 0;
                     }
                   }
                 });
  return 0;
}

// Whether a fullscreen Space transition is running.
bool InFullscreenTransition(NSWindow* w) {
  std::lock_guard<std::mutex> lock(g_watch_mutex);
  Watch* watch = FindWatch(w);
  return watch && watch->fs_transition != 0;
}

void ReportAndTrack(NSWindow* w, uint32_t window_id) {
  uint32_t state = StateOf(w);
  // The frames of a fullscreen transition (the window growing into its
  // Space, or shrinking out of it) are not normal bounds, though the state
  // still reads normal until the transition ends: noting them made the
  // fullscreen frame the "normal bounds" once it had rested long enough.
  bool normal = state == 0 && !IsFullscreen(w) && !InFullscreenTransition(w);
  int64_t now = MonotonicMs();
  if (!normal && LastReportedWindowState(window_id) == 0)
    NoteWindowLeftNormal(window_id, now);
  NoteWindowGeometry(window_id, MacWindowBounds((__bridge void*)w), normal,
                     now);
  ReportWindowState(window_id, state);
}

// --- Custom traffic-light position ---
//
// Mirrors Electron's trafficLightPosition (WindowButtonsProxy -redraw): the
// buttons live in the title bar view (NSTitlebarView) inside the title bar
// container (NSTitlebarContainerView), pinned to the window's top. For a
// position (x, y) the container is y + button height + y tall, so the
// buttons sit y below the window's top with the same margin under them, and
// each button's origin is set explicitly (x + i * AppKit's spacing). AppKit
// lays the title bar out again on its own passes (a resize, a title, toolbar
// or appearance change, key / main changes, leaving full screen), resetting
// the container's height and the buttons' origins, so the views' frame
// changes and the window's notifications apply the position again. Only for
// a title bar the content extends under (NSWindowStyleMaskFullSizeContentView:
// HIDDEN, HIDDEN_INSET, LAUFEY_WINDOW_FLAG_TRANSPARENT_TITLEBAR); a normal
// title bar keeps the system's layout, and AppKit owns the buttons in full
// screen.

// Main thread only: set while the buttons are being placed, so the frame
// changes that posts don't place them again.
bool g_placing_traffic_lights = false;

NSArray<NSButton*>* TrafficLightButtons(NSWindow* w) {
  NSButton* close = [w standardWindowButton:NSWindowCloseButton];
  NSButton* mini = [w standardWindowButton:NSWindowMiniaturizeButton];
  NSButton* zoom = [w standardWindowButton:NSWindowZoomButton];
  if (!close || !mini || !zoom || !close.superview.superview)
    return nil;
  return @[ close, mini, zoom ];
}

// Whether a custom position applies to the window as it is now.
bool TrafficLightsPlaceable(NSWindow* w) {
  return (w.styleMask & NSWindowStyleMaskTitled) &&
         (w.styleMask & NSWindowStyleMaskFullSizeContentView) &&
         !IsFullscreen(w) && !InFullscreenTransition(w);
}

void SetFrameIfChanged(NSView* view, NSRect frame) {
  if (!NSEqualRects(view.frame, frame))
    [view setFrame:frame];
}

void SetOriginIfChanged(NSView* view, NSPoint origin) {
  if (!NSEqualPoints(view.frame.origin, origin))
    [view setFrameOrigin:origin];
}

// Stops following AppKit's layout passes: the observers go, and AppKit's own
// layout is put back when it was recorded (`restore`). The window's watch
// keeps the requested position.
void UnplaceTrafficLights(NSWindow* w, bool restore) {
  NSMutableArray* observers = nil;
  bool has_defaults = false;
  CGFloat default_height = 0;
  NSPoint default_origins[3] = {};
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch* watch = FindWatch(w);
    if (!watch)
      return;
    observers = watch->traffic_observers;
    watch->traffic_observers = nil;
    watch->traffic_container = nil;
    watch->traffic_close = nil;
    has_defaults = watch->has_traffic_defaults;
    default_height = watch->traffic_default_height;
    for (int i = 0; i < 3; ++i)
      default_origins[i] = watch->traffic_default_origins[i];
    watch->has_traffic_defaults = false;
  }
  for (id obs in observers)
    [[NSNotificationCenter defaultCenter] removeObserver:obs];
  NSArray<NSButton*>* buttons = TrafficLightButtons(w);
  if (!restore || !has_defaults || !buttons || IsFullscreen(w))
    return;
  NSView* container = buttons[0].superview.superview;
  g_placing_traffic_lights = true;
  NSRect frame = container.frame;
  frame.size.height = default_height;
  frame.origin.y = NSHeight(w.frame) - default_height;
  SetFrameIfChanged(container, frame);
  for (NSUInteger i = 0; i < buttons.count; ++i)
    SetOriginIfChanged(buttons[i], default_origins[i]);
  g_placing_traffic_lights = false;
  [container setNeedsLayout:YES];
  [buttons[0].superview setNeedsLayout:YES];
}

void ReapplyTrafficLightsSoon(NSWindow* w);

// Watches the title bar's views and the window for AppKit's layout passes
// (once per set of views: AppKit may build new ones, e.g. for a toolbar).
void FollowTitlebarLayout(NSWindow* w, NSArray<NSButton*>* buttons) {
  NSView* bar = buttons[0].superview;
  NSView* container = bar.superview;
  NSMutableArray* old_observers = nil;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch* watch = FindWatch(w);
    if (!watch)
      return;
    if (watch->traffic_observers && watch->traffic_container == container &&
        watch->traffic_close == buttons[0])
      return;
    old_observers = watch->traffic_observers;
    watch->traffic_observers = nil;
  }
  NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
  for (id obs in old_observers)
    [nc removeObserver:obs];
  NSMutableArray* observers = [NSMutableArray array];
  __weak NSWindow* weak = w;
  // A view moved or resized by AppKit's layout: place the buttons again at
  // once, before it draws, and once more after the pass: this notification
  // arrives inside AppKit's layout (a title change), which can move a button
  // again after it (the zoom button, on macOS 15 x64).
  void (^relayout)(NSNotification*) = ^(NSNotification*) {
    if (g_placing_traffic_lights)
      return;
    NSWindow* strong = weak;
    if (!strong)
      return;
    MacReapplyTrafficLightPosition((__bridge void*)strong);
    ReapplyTrafficLightsSoon(strong);
  };
  NSMutableArray<NSView*>* views =
      [NSMutableArray arrayWithObjects:container, bar, nil];
  [views addObjectsFromArray:buttons];
  for (NSView* view in views) {
    [observers addObject:[nc addObserverForName:NSViewFrameDidChangeNotification
                                         object:view
                                          queue:nil
                                     usingBlock:relayout]];
  }
  // Window changes after which AppKit lays the title bar out (now or on its
  // next pass): place them now and once that pass has run.
  void (^window_changed)(NSNotification*) = ^(NSNotification*) {
    NSWindow* strong = weak;
    if (!strong)
      return;
    MacReapplyTrafficLightPosition((__bridge void*)strong);
    ReapplyTrafficLightsSoon(strong);
  };
  for (NSNotificationName name in @[
         NSWindowDidResizeNotification, NSWindowDidEndLiveResizeNotification,
         NSWindowDidExitFullScreenNotification,
         NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification,
         NSWindowDidBecomeMainNotification, NSWindowDidResignMainNotification,
         NSWindowDidChangeBackingPropertiesNotification,
         NSWindowDidChangeScreenNotification
       ]) {
    [observers addObject:[nc addObserverForName:name
                                         object:w
                                          queue:nil
                                     usingBlock:window_changed]];
  }
  bool installed = false;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    if (Watch* watch = FindWatch(w)) {
      if (!watch->traffic_observers) {
        watch->traffic_observers = observers;
        watch->traffic_container = container;
        watch->traffic_close = buttons[0];
        installed = true;
      }
    }
  }
  if (!installed) {
    for (id obs in observers)
      [nc removeObserver:obs];
  }
}

// Places the buttons so the close button's top-left is (x, y) points from
// the window's top-left (see above). Records AppKit's own layout first.
void ApplyTrafficLights(NSWindow* w, int x, int y) {
  NSArray<NSButton*>* buttons = TrafficLightButtons(w);
  if (!buttons)
    return;
  NSButton* close = buttons[0];
  NSView* bar = close.superview;
  NSView* container = bar.superview;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch& watch = g_watches[(__bridge void*)w];
    if (!watch.has_traffic_defaults) {
      watch.has_traffic_defaults = true;
      watch.traffic_default_height = NSHeight(container.frame);
      for (NSUInteger i = 0; i < buttons.count; ++i)
        watch.traffic_default_origins[i] = buttons[i].frame.origin;
    }
  }
  CGFloat window_height = NSHeight(w.frame);
  CGFloat button_height = NSHeight(close.frame);
  // Each button keeps its own offset from the close button in AppKit's
  // layout, recorded before the first override: the gaps are not uniform on
  // every macOS (the zoom button's differs), and a re-apply during AppKit's
  // layout pass can find the buttons half-moved, so the current frames are
  // never read for it.
  CGFloat offset[3] = {0, 0, 0};
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch& watch = g_watches[(__bridge void*)w];
    for (NSUInteger i = 1; i < 3; ++i)
      offset[i] = watch.traffic_default_origins[i].x -
                  watch.traffic_default_origins[0].x;
  }
  if (offset[1] <= 0 || offset[2] <= offset[1]) {
    for (NSUInteger i = 1; i < 3; ++i)
      offset[i] = NSMinX(buttons[i].frame) - NSMinX(close.frame);
  }
  g_placing_traffic_lights = true;
  NSRect frame = container.frame;
  frame.size.height = y + button_height + y;
  frame.origin.y = window_height - frame.size.height;
  SetFrameIfChanged(container, frame);
  for (NSUInteger i = 0; i < buttons.count; ++i) {
    // The button's top-left in window coordinates (bottom-left origin), in
    // the title bar view's: right whether or not it is flipped or has
    // caught up with the container yet (its frame change places them again).
    NSPoint top_left =
        [bar convertPoint:NSMakePoint(x + offset[i], window_height - y)
                 fromView:nil];
    NSPoint origin = top_left;
    if (!bar.isFlipped)
      origin.y -= button_height;
    SetOriginIfChanged(buttons[i], origin);
  }
  g_placing_traffic_lights = false;
  FollowTitlebarLayout(w, buttons);
}

// Windows with a deferred re-apply queued (main thread only): at most one per
// window, so AppKit moving a button again after each one can't spin the
// main queue.
std::set<void*>& PendingTrafficReapply() {
  static std::set<void*> pending;
  return pending;
}

void ReapplyTrafficLightsSoon(NSWindow* w) {
  void* key = (__bridge void*)w;
  if (!PendingTrafficReapply().insert(key).second)
    return;
  __weak NSWindow* weak = w;
  dispatch_async(dispatch_get_main_queue(), ^{
    PendingTrafficReapply().erase(key);
    NSWindow* strong = weak;
    if (strong)
      MacReapplyTrafficLightPosition((__bridge void*)strong);
  });
}

const char kEffectViewKey = 0;
const char kDrewBackgroundKey = 0;
// The window's own opacity / background colour while rounded corners made it
// clear (set_window_backdrop_ex), to put back when they go.
const char kRoundedOpaqueKey = 0;
const char kRoundedBackgroundKey = 0;

bool IsKnownMaterial(int m) {
  switch (m) {
    case LAUFEY_VIBRANCY_TITLEBAR:
    case LAUFEY_VIBRANCY_SELECTION:
    case LAUFEY_VIBRANCY_MENU:
    case LAUFEY_VIBRANCY_POPOVER:
    case LAUFEY_VIBRANCY_SIDEBAR:
    case LAUFEY_VIBRANCY_HEADER_VIEW:
    case LAUFEY_VIBRANCY_SHEET:
    case LAUFEY_VIBRANCY_WINDOW_BACKGROUND:
    case LAUFEY_VIBRANCY_HUD:
    case LAUFEY_VIBRANCY_FULLSCREEN_UI:
    case LAUFEY_VIBRANCY_TOOLTIP:
    case LAUFEY_VIBRANCY_CONTENT_BACKGROUND:
    case LAUFEY_VIBRANCY_UNDER_WINDOW_BACKGROUND:
    case LAUFEY_VIBRANCY_UNDER_PAGE_BACKGROUND:
      return true;
    default:
      return false;
  }
}

// A resizable rounded rectangle for NSVisualEffectView.maskImage: the corners
// keep `radius` and the middle stretches, so the mask follows the window as
// it resizes (the standard way to round vibrancy; a layer cornerRadius on
// the effect view itself breaks its blur).
NSImage* RoundedMaskImage(CGFloat radius) {
  CGFloat edge = 2 * radius + 1;
  NSImage* image =
      [NSImage imageWithSize:NSMakeSize(edge, edge)
                     flipped:NO
              drawingHandler:^BOOL(NSRect rect) {
                [[NSColor blackColor] setFill];
                [[NSBezierPath bezierPathWithRoundedRect:rect
                                                 xRadius:radius
                                                 yRadius:radius] fill];
                return YES;
              }];
  image.capInsets = NSEdgeInsetsMake(radius, radius, radius, radius);
  image.resizingMode = NSImageResizingModeStretch;
  return image;
}

// Rounds (radius > 0) or squares (radius <= 0) the effect view's mask and
// the web view's layer, then has AppKit recompute the window's shadow from
// the new shape (now and once the layers have drawn).
void ApplyBackdropCorners(NSWindow* w, NSVisualEffectView* effect, NSView* web,
                          CGFloat radius) {
  bool round = radius > 0;
  if (effect)
    effect.maskImage = round ? RoundedMaskImage(radius) : nil;
  // The corners outside the mask must show what is behind the window, so an
  // opaque window turns clear while rounded (and back after).
  NSNumber* saved_opaque = objc_getAssociatedObject(w, &kRoundedOpaqueKey);
  if (round && !saved_opaque) {
    objc_setAssociatedObject(w, &kRoundedOpaqueKey, @(w.opaque),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(w, &kRoundedBackgroundKey, w.backgroundColor,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    w.opaque = NO;
    w.backgroundColor = [NSColor clearColor];
  } else if (!round && saved_opaque) {
    w.opaque = saved_opaque.boolValue;
    NSColor* background = objc_getAssociatedObject(w, &kRoundedBackgroundKey);
    if (background)
      w.backgroundColor = background;
    objc_setAssociatedObject(w, &kRoundedOpaqueKey, nil,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(w, &kRoundedBackgroundKey, nil,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  }
  if (round)
    web.wantsLayer = YES;
  if (web.layer) {
    web.layer.cornerRadius = round ? radius : 0;
    web.layer.masksToBounds = round ? YES : NO;
  }
  [w invalidateShadow];
  __weak NSWindow* weak = w;
  dispatch_async(dispatch_get_main_queue(), ^{
    [weak invalidateShadow];
  });
}

bool g_display_watcher_installed = false;

}  // namespace

void MacSetWindowState(void* nswindow, int action) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  // A window hidden by keeping it ordered in, invisible (an unthrottled one,
  // laufey_hidden_window_mac.h), takes neither: in full screen it would be an
  // empty Space of its own, minimized a Dock tile that opens to nothing. It
  // stays hidden, as it is; show() first.
  if ((action == LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN ||
       action == LAUFEY_WINDOW_ACTION_MINIMIZE) &&
      MacIsInvisiblyHidden(nswindow))
    return;
  switch (action) {
    case LAUFEY_WINDOW_ACTION_MAXIMIZE:
      if ([w isMiniaturized])
        [w deminiaturize:nil];
      if (IsFullscreen(w))
        break;
      if ((w.styleMask & NSWindowStyleMaskTitled) &&
          (w.styleMask & NSWindowStyleMaskResizable)) {
        if (![w isZoomed])
          [w zoom:nil];
      } else if (NSScreen* screen = w.screen ?: [NSScreen mainScreen]) {
        {
          std::lock_guard<std::mutex> lock(g_watch_mutex);
          if (Watch* watch = FindWatch(w)) {
            if (!NSEqualRects(w.frame, screen.visibleFrame)) {
              watch->has_borderless_restore = true;
              watch->borderless_restore = w.frame;
            }
          }
        }
        // Outside the lock: -setFrame: posts the resize notification
        // synchronously, and its observer takes the lock.
        [w setFrame:screen.visibleFrame display:YES];
      }
      break;
    case LAUFEY_WINDOW_ACTION_UNMAXIMIZE:
      if (IsFullscreen(w))
        break;
      if ((w.styleMask & NSWindowStyleMaskTitled) &&
          (w.styleMask & NSWindowStyleMaskResizable)) {
        if ([w isZoomed])
          [w zoom:nil];
      } else {
        NSRect restore = NSZeroRect;
        {
          std::lock_guard<std::mutex> lock(g_watch_mutex);
          if (Watch* watch = FindWatch(w)) {
            if (watch->has_borderless_restore) {
              restore = watch->borderless_restore;
              watch->has_borderless_restore = false;
            }
          }
        }
        if (!NSIsEmptyRect(restore))
          [w setFrame:restore display:YES];
      }
      break;
    case LAUFEY_WINDOW_ACTION_MINIMIZE:
      if (![w isMiniaturized]) {
        // A borderless window has no miniaturize button and -miniaturize:
        // refuses without the style bit; it doesn't change how it looks.
        if (!(w.styleMask & NSWindowStyleMaskMiniaturizable))
          w.styleMask |= NSWindowStyleMaskMiniaturizable;
        [w miniaturize:nil];
      }
      break;
    case LAUFEY_WINDOW_ACTION_RESTORE:
      if ([w isMiniaturized])
        [w deminiaturize:nil];
      break;
    case LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN:
    case LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN: {
      bool enter = action == LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN;
      {
        std::lock_guard<std::mutex> lock(g_watch_mutex);
        Watch* watch = FindWatch(w);
        if (watch && watch->fs_transition != 0) {
          // AppKit ignores a toggle mid-transition; do it when it ends.
          watch->pending_fs_action = action;
          break;
        }
      }
      if (enter == IsFullscreen(w))
        break;
      if (enter)
        w.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
      [w toggleFullScreen:nil];
      break;
    }
    default:
      break;
  }
}

uint32_t MacGetWindowState(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  return w ? StateOf(w) : 0;
}

void MacApplySizeConstraints(void* nswindow, const SizeConstraints& c) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  w.contentMinSize = NSMakeSize(c.min_width, c.min_height);
  w.contentMaxSize = NSMakeSize(c.max_width > 0 ? c.max_width : FLT_MAX,
                                c.max_height > 0 ? c.max_height : FLT_MAX);
  // -setContentSize: and -setFrame: ignore the constraints; bring a window
  // that is now outside them back in.
  NSRect content = [w contentRectForFrameRect:w.frame];
  int width = static_cast<int>(content.size.width);
  int height = static_cast<int>(content.size.height);
  if (!IsFullscreen(w) && ClampSize(c, &width, &height)) {
    // Keep the top-left corner where it is.
    NSRect frame = w.frame;
    CGFloat top = NSMaxY(frame);
    [w setContentSize:NSMakeSize(width, height)];
    NSRect after = w.frame;
    [w setFrameOrigin:NSMakePoint(after.origin.x, top - after.size.height)];
  }
}

Bounds MacWindowBounds(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  Bounds b;
  if (!w)
    return b;
  NSRect frame = w.frame;
  NSRect content = [w contentRectForFrameRect:frame];
  b.x = static_cast<int>(frame.origin.x);
  b.y = static_cast<int>(PrimaryScreenHeight() - frame.origin.y -
                         frame.size.height);
  b.width = static_cast<int>(content.size.width);
  b.height = static_cast<int>(content.size.height);
  return b;
}

bool MacFrameAroundContent(void* nswindow, int* width, int* height) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w || IsFullscreen(w))
    return false;
  NSRect frame = w.frame;
  NSRect content = [w contentRectForFrameRect:frame];
  if (width)
    *width = static_cast<int>(std::lround(
        std::max<CGFloat>(0, frame.size.width - content.size.width)));
  if (height)
    *height = static_cast<int>(std::lround(
        std::max<CGFloat>(0, frame.size.height - content.size.height)));
  return true;
}

void MacWatchWindowState(void* nswindow, uint32_t window_id) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
  NSMutableArray* observers = [NSMutableArray array];
  __weak NSWindow* weak = w;
  void (^report)(NSNotification*) = ^(NSNotification*) {
    NSWindow* strong = weak;
    if (strong)
      ReportAndTrack(strong, window_id);
  };
  void (^report_and_relayout)(NSNotification*) = ^(NSNotification*) {
    NSWindow* strong = weak;
    if (!strong)
      return;
    ReportAndTrack(strong, window_id);
    MacReapplyTrafficLightPosition((__bridge void*)strong);
  };
  for (NSNotificationName name in @[
         NSWindowDidMiniaturizeNotification,
         NSWindowDidDeminiaturizeNotification, NSWindowDidMoveNotification
       ]) {
    [observers addObject:[nc addObserverForName:name
                                         object:w
                                          queue:nil
                                     usingBlock:report]];
  }
  for (NSNotificationName name in @[
         NSWindowDidResizeNotification, NSWindowDidEndLiveResizeNotification,
         NSWindowDidBecomeKeyNotification
       ]) {
    [observers addObject:[nc addObserverForName:name
                                         object:w
                                          queue:nil
                                     usingBlock:report_and_relayout]];
  }
  // Fullscreen is announced before the frame changes: the frame now is the
  // one to come back to.
  [observers
      addObject:[nc addObserverForName:NSWindowWillEnterFullScreenNotification
                                object:w
                                 queue:nil
                            usingBlock:^(NSNotification*) {
                              NSWindow* strong = weak;
                              if (!strong)
                                return;
                              SetFullscreenTransition(strong, 1);
                              if ([strong isZoomed])
                                return;
                              CommitNormalBounds(
                                  window_id,
                                  MacWindowBounds((__bridge void*)strong));
                            }]];
  [observers
      addObject:[nc addObserverForName:NSWindowWillExitFullScreenNotification
                                object:w
                                 queue:nil
                            usingBlock:^(NSNotification*) {
                              NSWindow* strong = weak;
                              if (strong)
                                SetFullscreenTransition(strong, -1);
                            }]];
  // A transition ends (or fails): report the state it reached and apply an
  // enter / leave requested meanwhile.
  void (^transition_ended)(NSNotification*) = ^(NSNotification*) {
    NSWindow* strong = weak;
    if (!strong)
      return;
    int pending = SetFullscreenTransition(strong, 0);
    ReportAndTrack(strong, window_id);
    MacReapplyTrafficLightPosition((__bridge void*)strong);
    if (pending != 0) {
      dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow* again = weak;
        if (again)
          MacSetWindowState((__bridge void*)again, pending);
      });
    }
  };
  for (NSNotificationName name in @[
         NSWindowDidEnterFullScreenNotification,
         NSWindowDidExitFullScreenNotification
       ]) {
    [observers addObject:[nc addObserverForName:name
                                         object:w
                                          queue:nil
                                     usingBlock:transition_ended]];
  }
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch& watch = g_watches[nswindow];
    for (id obs in watch.observers)
      [nc removeObserver:obs];
    watch.window_id = window_id;
    watch.observers = observers;
  }
  // Seed the state and the normal bounds.
  NoteWindowGeometry(window_id, MacWindowBounds(nswindow), StateOf(w) == 0,
                     MonotonicMs());
  ReportWindowState(window_id, StateOf(w));
}

void MacUnwatchWindowState(void* nswindow) {
  NSMutableArray* observers = nil;
  NSMutableArray* traffic_observers = nil;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    auto it = g_watches.find(nswindow);
    if (it == g_watches.end())
      return;
    observers = it->second.observers;
    traffic_observers = it->second.traffic_observers;
    g_watches.erase(it);
  }
  for (id obs in observers)
    [[NSNotificationCenter defaultCenter] removeObserver:obs];
  for (id obs in traffic_observers)
    [[NSNotificationCenter defaultCenter] removeObserver:obs];
}

void MacObserveWindowStateChanges(void* nswindow, uint32_t window_id,
                                  void (*on_change)(uint32_t window_id)) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w || !on_change)
    return;
  NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
  NSMutableArray* observers = [NSMutableArray array];
  __weak NSWindow* weak = w;
  void (^changed)(NSNotification*) = ^(NSNotification*) {
    NSWindow* strong = weak;
    if (!strong)
      return;
    on_change(window_id);
    MacReapplyTrafficLightPosition((__bridge void*)strong);
  };
  for (NSNotificationName name in @[
         NSWindowDidMiniaturizeNotification,
         NSWindowDidDeminiaturizeNotification, NSWindowDidMoveNotification,
         NSWindowDidResizeNotification, NSWindowDidEndLiveResizeNotification,
         NSWindowDidEnterFullScreenNotification,
         NSWindowDidExitFullScreenNotification, NSWindowDidBecomeKeyNotification
       ]) {
    [observers addObject:[nc addObserverForName:name
                                         object:w
                                          queue:nil
                                     usingBlock:changed]];
  }
  std::lock_guard<std::mutex> lock(g_watch_mutex);
  Watch& watch = g_watches[nswindow];
  for (id obs in watch.observers)
    [nc removeObserver:obs];
  watch.window_id = window_id;
  watch.observers = observers;
}

void MacApplyContentSizeConstraints(void* nswindow, const SizeConstraints& c) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  w.contentMinSize = NSMakeSize(c.min_width, c.min_height);
  w.contentMaxSize = NSMakeSize(c.max_width > 0 ? c.max_width : FLT_MAX,
                                c.max_height > 0 ? c.max_height : FLT_MAX);
}

std::vector<laufey_screen_t> MacGetScreens() {
  __block std::vector<laufey_screen_t> result;
  RunOnMainSync(^{
    NSArray<NSScreen*>* screens = [NSScreen screens];
    for (NSUInteger i = 0; i < screens.count; ++i) {
      NSScreen* s = screens[i];
      laufey_screen_t out = {};
      NSNumber* number = s.deviceDescription[@"NSScreenNumber"];
      out.id = number ? static_cast<int64_t>(number.unsignedIntValue)
                      : static_cast<int64_t>(i + 1);
      NSRect frame = FlipRect(s.frame);
      NSRect work = FlipRect(s.visibleFrame);
      out.x = static_cast<int32_t>(frame.origin.x);
      out.y = static_cast<int32_t>(frame.origin.y);
      out.width = static_cast<int32_t>(frame.size.width);
      out.height = static_cast<int32_t>(frame.size.height);
      out.work_x = static_cast<int32_t>(work.origin.x);
      out.work_y = static_cast<int32_t>(work.origin.y);
      out.work_width = static_cast<int32_t>(work.size.width);
      out.work_height = static_cast<int32_t>(work.size.height);
      out.scale_factor = s.backingScaleFactor;
      // [NSScreen screens][0] is the screen with the menu bar, whose
      // origin is the global origin: the primary display.
      out.is_primary = i == 0;
      result.push_back(out);
    }
  });
  return result;
}

int64_t MacScreenForWindow(void* nswindow) {
  __block int64_t id = 0;
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return 0;
  RunOnMainSync(^{
    NSScreen* s = w.screen;
    NSNumber* number = s.deviceDescription[@"NSScreenNumber"];
    if (number)
      id = static_cast<int64_t>(number.unsignedIntValue);
  });
  return id;
}

void MacInstallDisplayWatcher() {
  RunOnMainSync(^{
    if (g_display_watcher_installed)
      return;
    g_display_watcher_installed = true;
    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSApplicationDidChangeScreenParametersNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification*) {
                  NotifyDisplayChanged();
                }];
  });
}

namespace {

// The title options last applied to `w` (defaults for a window never styled).
TitleOptions TitleOptionsOf(NSWindow* w) {
  std::lock_guard<std::mutex> lock(g_watch_mutex);
  Watch* watch = FindWatch(w);
  return watch ? watch->title : TitleOptions();
}

// Applies compatible title options to a titled window and records them.
void ApplyTitleOptions(NSWindow* w, const TitleOptions& options) {
  MacTitleChrome chrome = MacTitleChromeFor(options);
  // A custom traffic-light position: AppKit's layout back first, so the new
  // chrome's own layout is the one recorded (and restored) next.
  bool placed = false;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch* watch = FindWatch(w);
    placed = watch && watch->has_traffic_light;
  }
  if (placed)
    UnplaceTrafficLights(w, true);
  if (chrome.full_size_content)
    w.styleMask |= NSWindowStyleMaskFullSizeContentView;
  else
    w.styleMask &= ~NSWindowStyleMaskFullSizeContentView;
  w.titlebarAppearsTransparent = chrome.transparent_titlebar ? YES : NO;
  w.titleVisibility =
      chrome.title_hidden ? NSWindowTitleHidden : NSWindowTitleVisible;
  if (chrome.has_toolbar) {
    // An empty toolbar: it only lays the title bar out (taller for
    // HIDDEN_INSET, the title in the toolbar's bar for the toolbar styles).
    // Kept across calls so AppKit doesn't re-lay the bar out for nothing.
    if (!w.toolbar ||
        ![w.toolbar.identifier isEqualToString:@"laufeyTitleToolbar"]) {
      NSToolbar* toolbar =
          [[NSToolbar alloc] initWithIdentifier:@"laufeyTitleToolbar"];
      toolbar.showsBaselineSeparator = NO;
      w.toolbar = toolbar;
    }
  } else {
    w.toolbar = nil;
  }
  if (@available(macOS 11.0, *)) {
    w.toolbarStyle = static_cast<NSWindowToolbarStyle>(chrome.ns_toolbar_style);
  }
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    g_watches[(__bridge void*)w].title = options;
  }
  if (placed) {
    // Lay the new title bar out now, then place the buttons in it (and
    // again after AppKit's next pass, should it lay it out once more).
    [w.contentView.superview layoutSubtreeIfNeeded];
    MacReapplyTrafficLightPosition((__bridge void*)w);
    ReapplyTrafficLightsSoon(w);
  }
}

}  // namespace

bool MacSetTitlebarStyle(void* nswindow, int style) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w || !(w.styleMask & NSWindowStyleMaskTitled))
    return false;
  TitleOptions next;
  // HIDDEN is refused while a toolbar style is set (laufey.h, API 57).
  if (!WithTitlebarStyle(TitleOptionsOf(w), style, &next))
    return false;
  ApplyTitleOptions(w, next);
  return true;
}

void MacNoteTitlebarStyle(void* nswindow, int style) {
  if (!nswindow || !IsTitlebarStyle(style))
    return;
  std::lock_guard<std::mutex> lock(g_watch_mutex);
  g_watches[nswindow].title.titlebar_style = style;
}

bool MacToolbarStyleAvailable() {
  if (@available(macOS 11.0, *))
    return true;
  return false;
}

bool MacSetTitleVisibility(void* nswindow, int visibility) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w || !(w.styleMask & NSWindowStyleMaskTitled))
    return false;
  TitleOptions next;
  if (!WithTitleVisibility(TitleOptionsOf(w), visibility, &next))
    return false;
  ApplyTitleOptions(w, next);
  return true;
}

bool MacSetToolbarStyle(void* nswindow, int style) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w || !(w.styleMask & NSWindowStyleMaskTitled) ||
      !MacToolbarStyleAvailable())
    return false;
  TitleOptions next;
  if (!WithToolbarStyle(TitleOptionsOf(w), style, &next))
    return false;
  ApplyTitleOptions(w, next);
  return true;
}

bool MacSetTrafficLightPosition(void* nswindow, int x, int y) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w || !(w.styleMask & NSWindowStyleMaskTitled))
    return false;
  bool reset = x < 0 || y < 0;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    Watch& watch = g_watches[nswindow];
    watch.has_traffic_light = !reset;
    watch.traffic_x = reset ? 0 : x;
    watch.traffic_y = reset ? 0 : y;
  }
  if (reset) {
    // AppKit's own layout back, then let it lay the title bar out again.
    UnplaceTrafficLights(w, true);
    NSString* title = w.title;
    w.title = @"";
    w.title = title ?: @"";
    [w.contentView setNeedsLayout:YES];
    return true;
  }
  // Recorded either way: a normal title bar (or full screen) keeps the
  // system's layout until the content extends under the title bar again.
  MacReapplyTrafficLightPosition(nswindow);
  return true;
}

void MacReapplyTrafficLightPosition(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w || g_placing_traffic_lights || !TrafficLightsPlaceable(w))
    return;
  int x = 0, y = 0;
  {
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    auto it = g_watches.find(nswindow);
    if (it == g_watches.end() || !it->second.has_traffic_light)
      return;
    x = it->second.traffic_x;
    y = it->second.traffic_y;
  }
  ApplyTrafficLights(w, x, y);
}

bool MacSetVibrancy(void* nswindow, void* webview, int backdrop, int material) {
  return MacSetVibrancyEx(nswindow, webview, backdrop, material,
                          LAUFEY_VIBRANCY_STATE_FOLLOWS_WINDOW, -1);
}

bool MacSetVibrancyEx(void* nswindow, void* webview, int backdrop, int material,
                      int state, double corner_radius) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  NSView* web = (__bridge NSView*)webview;
  if (!w || !web)
    return false;
  NSVisualEffectView* effect = objc_getAssociatedObject(w, &kEffectViewKey);
  if (backdrop == LAUFEY_BACKDROP_NONE) {
    if (!effect)
      return true;
    // The corners go with the backdrop.
    ApplyBackdropCorners(w, effect, web, 0);
    [web removeFromSuperview];
    [w setContentView:web];
    [w makeFirstResponder:web];
    objc_setAssociatedObject(w, &kEffectViewKey, nil,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    NSNumber* drew = objc_getAssociatedObject(w, &kDrewBackgroundKey);
    if (drew && drew.boolValue) {
      @try {
        [web setValue:@YES forKey:@"drawsBackground"];
      } @catch (NSException*) {
      }
    }
    return true;
  }
  if (backdrop != LAUFEY_BACKDROP_VIBRANCY || !IsKnownMaterial(material))
    return false;
  if (!effect) {
    NSNumber* drew = @YES;
    @try {
      id value = [web valueForKey:@"drawsBackground"];
      if ([value isKindOfClass:[NSNumber class]])
        drew = value;
    } @catch (NSException*) {
    }
    objc_setAssociatedObject(w, &kDrewBackgroundKey, drew,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    NSView* content = w.contentView;
    effect = [[NSVisualEffectView alloc] initWithFrame:content.frame];
    effect.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    effect.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    effect.state = NSVisualEffectStateFollowsWindowActiveState;
    [web removeFromSuperview];
    [w setContentView:effect];
    web.frame = effect.bounds;
    web.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [effect addSubview:web];
    [w makeFirstResponder:web];
    objc_setAssociatedObject(w, &kEffectViewKey, effect,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    @try {
      [web setValue:@NO forKey:@"drawsBackground"];
    } @catch (NSException*) {
    }
  }
  effect.material = static_cast<NSVisualEffectMaterial>(material);
  // FollowsWindowActiveState shows the flat inactive material in a window
  // that is not key, which a never-key overlay never is; Active blurs always.
  effect.state =
      static_cast<NSVisualEffectState>(NormalizeVibrancyState(state));
  // The radius is clamped to the window as it is now; the mask image
  // stretches with later resizes.
  NSSize size = effect.bounds.size;
  double radius =
      ClampBackdropCornerRadius(corner_radius, size.width, size.height);
  ApplyBackdropCorners(w, effect, web, radius > 0 ? radius : 0);
  return true;
}

bool ShouldQuitAfterLastWindowMac() {
  if (IsQuitting())
    return true;
  if ([NSApp activationPolicy] == NSApplicationActivationPolicyAccessory)
    return false;
  return QuitOnLastWindowClosed();
}

void MacRevealWindowAtLaunch(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  // Main thread only, so a plain flag is enough.
  static bool revealed = false;
  if (revealed) {
    [w makeKeyAndOrderFront:nil];
    return;
  }
  revealed = true;
  // A headless launch never takes the focus: the window comes forward
  // without the app's activation.
  if (LaunchHeadless()) {
    [w orderFrontRegardless];
    return;
  }
  if (@available(macOS 14.0, *)) {
    [NSApp activate];
  } else {
    [NSApp activateIgnoringOtherApps:YES];
  }
  [w makeKeyAndOrderFront:nil];
  // makeKeyAndOrderFront: orders the window front among this app's windows
  // only; while the app is inactive that is still behind the active app.
  [w orderFrontRegardless];
}

namespace {
const char kNonActivatingKey = 0;
}  // namespace
}  // namespace laufey_common

// Declared so the selector is known here; LaufeyPanel (webview_macos.mm)
// implements it.
@interface NSObject (LaufeyPanelKey)
- (void)setLaufeyAllowKey:(BOOL)allow;
@end

namespace laufey_common {

void MacMarkNonActivatingWindow(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  objc_setAssociatedObject(w, &kNonActivatingKey, @YES,
                           OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

bool MacIsNonActivatingWindow(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return false;
  if ([w styleMask] & NSWindowStyleMaskNonactivatingPanel)
    return true;
  return objc_getAssociatedObject(w, &kNonActivatingKey) != nil;
}

void MacShowWithoutActivating(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  // -orderWindow:relativeTo: is the ordering primitive a window class may
  // override to follow its own visibility (Chromium's does);
  // -orderFrontRegardless then puts it in front of its level's windows while
  // another app is active. Neither makes the window key.
  [w orderWindow:NSWindowAbove relativeTo:0];
  [w orderFrontRegardless];
}

void MacOrderFrontInactive(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  [w orderFront:nil];
}

namespace {

std::mutex g_mac_app_active_mutex;
laufey_app_activation_fn g_mac_app_active_handler = nullptr;
void* g_mac_app_active_user_data = nullptr;
id g_mac_did_become_active_obs = nil;
id g_mac_did_resign_active_obs = nil;

void EmitMacAppActivation(bool active) {
  laufey_app_activation_fn handler = nullptr;
  void* user_data = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_mac_app_active_mutex);
    handler = g_mac_app_active_handler;
    user_data = g_mac_app_active_user_data;
  }
  if (handler)
    handler(active, user_data);
}

void UpdateMacAppActivationObservers(bool enabled) {
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      std::lock_guard<std::mutex> lock(g_mac_app_active_mutex);
      NSNotificationCenter* center = [NSNotificationCenter defaultCenter];
      if (!enabled) {
        if (g_mac_did_become_active_obs) {
          [center removeObserver:g_mac_did_become_active_obs];
          g_mac_did_become_active_obs = nil;
        }
        if (g_mac_did_resign_active_obs) {
          [center removeObserver:g_mac_did_resign_active_obs];
          g_mac_did_resign_active_obs = nil;
        }
        return;
      }
      if (!g_mac_did_become_active_obs) {
        g_mac_did_become_active_obs =
            [center addObserverForName:NSApplicationDidBecomeActiveNotification
                                object:nil
                                 queue:[NSOperationQueue mainQueue]
                            usingBlock:^(NSNotification*) {
                              EmitMacAppActivation(true);
                            }];
      }
      if (!g_mac_did_resign_active_obs) {
        g_mac_did_resign_active_obs =
            [center addObserverForName:NSApplicationDidResignActiveNotification
                                object:nil
                                 queue:[NSOperationQueue mainQueue]
                            usingBlock:^(NSNotification*) {
                              EmitMacAppActivation(false);
                            }];
      }
    }
  });
}

}  // namespace

bool MacIsAppActive() {
  __block bool active = false;
  RunOnMainSync(^{
    active = NSApp != nil && [NSApp isActive] != NO;
  });
  return active;
}

void MacSetAppActivationHandler(laufey_app_activation_fn handler,
                                void* user_data) {
  {
    std::lock_guard<std::mutex> lock(g_mac_app_active_mutex);
    g_mac_app_active_handler = handler;
    g_mac_app_active_user_data = handler ? user_data : nullptr;
  }
  UpdateMacAppActivationObservers(handler != nullptr);
}

void MacFocusWindow(void* nswindow) {
  NSWindow* w = (__bridge NSWindow*)nswindow;
  if (!w)
    return;
  if (!MacIsNonActivatingWindow(nswindow)) {
    // Never through the activation policy: see laufey_window.h.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
  }
  // A frameless panel may only become key on an explicit focus (the WebView
  // backend's LaufeyPanel).
  if ([w respondsToSelector:@selector(setLaufeyAllowKey:)])
    [w setValue:@YES forKey:@"laufeyAllowKey"];
  [w makeKeyAndOrderFront:nil];
  // In front of the active app's windows even when the activation is
  // declined (makeKeyAndOrderFront: orders within this app only).
  [w orderFrontRegardless];
}

// --- Window stacking and the pointer (API 60) -------------------------------

std::vector<uint32_t> MacWindowZOrder(
    const std::vector<NativeWindow>& windows) {
  // The app's on-screen windows on the active Space, front to back. (Not
  // -[NSApplication orderedWindows], which is the scripting list and leaves
  // out panels: a non-activating window is a panel.)
  std::vector<uintptr_t> stacking;
  for (NSNumber* number in [NSWindow windowNumbersWithOptions:0])
    stacking.push_back(static_cast<uintptr_t>(number.integerValue));
  return StackedWindowIds(stacking, windows, [](const NativeWindow& w) {
    NSWindow* window = (__bridge NSWindow*)reinterpret_cast<void*>(w.handle);
    NSInteger number = window ? window.windowNumber : 0;
    return number > 0 ? static_cast<uintptr_t>(number) : uintptr_t{0};
  });
}

void MacPointerState(const std::vector<NativeWindow>& windows,
                     laufey_pointer_state_t* out) {
  NSPoint p = [NSEvent mouseLocation];
  out->x = static_cast<int32_t>(std::floor(p.x));
  // Cocoa's y grows upwards from the primary screen's bottom edge.
  out->y = static_cast<int32_t>(std::floor(PrimaryScreenHeight() - p.y));
  // Bit 0 left, bit 1 right, bit 2 middle: the DOM's `buttons` order. AppKit
  // reports the buttons as the user has them (a swapped mouse is swapped
  // before it gets here).
  NSUInteger pressed = [NSEvent pressedMouseButtons];
  out->buttons = 0;
  if (pressed & (1u << 0))
    out->buttons |= LAUFEY_POINTER_BUTTON_PRIMARY;
  if (pressed & (1u << 1))
    out->buttons |= LAUFEY_POINTER_BUTTON_SECONDARY;
  if (pressed & (1u << 2))
    out->buttons |= LAUFEY_POINTER_BUTTON_AUXILIARY;
  // The window of any application a mouse-down here would go to.
  NSInteger top = [NSWindow windowNumberAtPoint:p
                    belowWindowWithWindowNumber:0];
  out->window_id = 0;
  if (top <= 0)
    return;
  // One of ours, or a child window of one (a sheet, an attached panel):
  // its parent chain leads to the app window the user sees it as part of.
  NSWindow* hit = [NSApp windowWithWindowNumber:top];
  for (int depth = 0; hit && depth < 8; ++depth) {
    for (const NativeWindow& w : windows) {
      if ((__bridge NSWindow*)reinterpret_cast<void*>(w.handle) == hit) {
        out->window_id = w.id;
        return;
      }
    }
    hit = hit.sheetParent ?: hit.parentWindow;
  }
}

}  // namespace laufey_common
