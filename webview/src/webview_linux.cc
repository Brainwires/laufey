// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.

// GTK 4 + WebKitGTK 6.0 by default, GTK 3 + webkit2gtk-4.1 with
// LAUFEY_GTK=3 (the same engine on the older toolkit): one source,
// laufey_gtk.h. The GTK 4 parts are in `#if LAUFEY_GTK4` blocks.
#include "laufey_gtk.h"
#include <gtk/gtkunixprint.h>
#include <gdk/gdkkeysyms.h>

#include "runtime_loader.h"
#include "laufey_window.h"
#include "laufey_accessibility.h"
#include "laufey_window_blur.h"
#include "laufey_backend_common.h"
#include "laufey_dock_progress.h"
#include "laufey_media_capture.h"
#include "laufey_will_navigate.h"
#include "laufey_title_options.h"
#include "laufey_inspector_close_guard.h"
#include "laufey_io.h"
#include "laufey_message_dialog.h"
#include "laufey_platform_features.h"
#include "laufey_launch_config.h"
#include "laufey_menu.h"
#include "laufey_menu_snapshot.h"
#include "laufey_notifications.h"
#include "laufey_system.h"
#include "laufey_single_instance.h"
#include "laufey_bridge_origin.h"
#include "laufey_committed_origin.h"
#include "autofill_bridge_linux.h"
#include "fedcm_bridge_linux.h"
#include "webauthn_bridge_linux.h"
#include "laufey_downloads.h"
#include "laufey_navigation_guard.h"
#include "laufey_json.h"
#include "laufey_scheme_body_stream.h"
#include "laufey_scheme_cancel.h"
#include "laufey_scheme_registry.h"
#include "laufey_ui_tasks.h"
#include "laufey_passkey.h"
#include "init_script.h"
#include "child_webview_linux.h"
#include "scheme_download.h"
#if LAUFEY_GTK4
#include <webkit/webkit.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif
// X11: through laufey_window.h's X11* calls (window_x11_gtk4_linux.cc), not
// gdk/x11/gdkx.h, which pulls in Xlib, whose `Bool` macro breaks
// laufey::Value::Bool.
#else
#include <webkit2/webkit2.h>
#include <JavaScriptCore/JavaScript.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif
#ifdef GDK_WINDOWING_X11
// Not gdk/gdkx.h: it pulls in Xlib, whose `Bool` macro breaks
// laufey::Value::Bool.
extern "C" unsigned long gdk_x11_window_get_xid(GdkWindow* window);
#endif
#endif

#include <errno.h>
#include <sys/random.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>

// Runs `fn` synchronously on the GTK main thread (inline when already
// there). Through the UI task dispatcher (laufey_ui_tasks.h), so a call never
// outlives the loop: false when `fn` did not run because the loop had ended,
// and the caller answers with its defaults.
template <typename F>
static bool gtk_invoke_sync(F&& fn) {
  if (g_main_context_is_owner(g_main_context_default())) {
    fn();
    return true;
  }
  return laufey_common::RunOnUiThreadAndWait(fn);
}

// Runs `script` in the page (its main world). WebKitGTK 6.0 has only
// webkit_web_view_evaluate_javascript, 4.1's webkit_web_view_run_javascript
// under its newer name; the finish calls differ (on_execute_js_finished).
static void LaufeyRunJs(WebKitWebView* view, const char* script,
                        GAsyncReadyCallback callback, gpointer data) {
#if LAUFEY_GTK4
  webkit_web_view_evaluate_javascript(view, script, -1, nullptr, nullptr,
                                      nullptr, callback, data);
#else
  webkit_web_view_run_javascript(view, script, nullptr, callback, data);
#endif
}

// The UI loop. GTK 4 has no gtk_main: the same default GLib main context is
// run by a loop of ours (WebKitGTKBackend::Run).
#if LAUFEY_GTK4
static GMainLoop* g_ui_loop = nullptr;
static void LaufeyMainQuit() {
  if (g_ui_loop && g_main_loop_is_running(g_ui_loop))
    g_main_loop_quit(g_ui_loop);
}
#else
static void LaufeyMainQuit() {
  gtk_main_quit();
}
#endif

namespace keyboard {

// GDK → W3C key/code lives in backend-common
// (laufey_common::GdkKeyvalToKey / GdkKeycodeToCode).
inline std::string GdkKeyvalToKey(guint keyval) {
  return laufey_common::GdkKeyvalToKey(keyval);
}
inline std::string GdkKeycodeToCode(guint16 hardware_keycode) {
  return laufey_common::GdkKeycodeToCode(hardware_keycode);
}

uint32_t GdkModifiersToLaufey(guint state) {
  uint32_t modifiers = 0;
  if (state & GDK_SHIFT_MASK)
    modifiers |= LAUFEY_MOD_SHIFT;
  if (state & GDK_CONTROL_MASK)
    modifiers |= LAUFEY_MOD_CONTROL;
#if LAUFEY_GTK4
  if (state & GDK_ALT_MASK)
    modifiers |= LAUFEY_MOD_ALT;
  if (state & (GDK_SUPER_MASK | GDK_META_MASK))
    modifiers |= LAUFEY_MOD_META;
#else
  if (state & GDK_MOD1_MASK)
    modifiers |= LAUFEY_MOD_ALT;
  if (state & GDK_MOD4_MASK)
    modifiers |= LAUFEY_MOD_META;
#endif
  return modifiers;
}

}  // namespace keyboard

// GtkWidget → laufey_id mapping for event routing
static std::map<GtkWidget*, uint32_t> g_widget_to_laufey_id;
static std::mutex g_widget_mutex;

static uint32_t LaufeyIdForWidget(GtkWidget* widget) {
  if (!widget)
    return 0;
  // Walk up to find the toplevel window
#if LAUFEY_GTK4
  GtkWidget* toplevel = laufey_gtk::ToplevelOf(widget);
#else
  GtkWidget* toplevel = gtk_widget_get_toplevel(widget);
#endif
  std::lock_guard<std::mutex> lock(g_widget_mutex);
  auto it = g_widget_to_laufey_id.find(toplevel);
  return it != g_widget_to_laufey_id.end() ? it->second : 0;
}

static void RegisterWidget(GtkWidget* widget, uint32_t window_id) {
  std::lock_guard<std::mutex> lock(g_widget_mutex);
  g_widget_to_laufey_id[widget] = window_id;
}

static void UnregisterWidget(GtkWidget* widget) {
  std::lock_guard<std::mutex> lock(g_widget_mutex);
  g_widget_to_laufey_id.erase(widget);
}

// DevTools: WebKitGTK opens the inspector in two steps, and a close before
// the web process answers a show() doesn't stop that answer from opening it
// again (WebInspectorUIProxy::connect and openLocalInspectorFrontend). Each
// inspector carries an InspectorCloseGuard (laufey_inspector_close_guard.h)
// fed with the API's opens and closes and the engine's "attach" /
// "open-window" / "closed" signals: a close holds for a while, the inspector
// reads as closed meanwhile, and every open the engine reports in that time is
// closed again. GTK thread.
namespace {

using laufey_common::InspectorCloseGuard;

InspectorCloseGuard* InspectorGuardOf(WebKitWebInspector* inspector) {
  return static_cast<InspectorCloseGuard*>(
      g_object_get_data(G_OBJECT(inspector), "laufey-inspector-state"));
}

gboolean OnInspectorShown(WebKitWebInspector* inspector, gpointer) {
  InspectorCloseGuard* guard = InspectorGuardOf(inspector);
  if (!guard || !guard->EngineShown(g_get_monotonic_time()))
    return FALSE;  // WebKit attaches it / opens its window as usual.
  // Not from inside WebKit's own open: once it has returned (still held:
  // an open_devtools meanwhile ends the close). It reads as closed meanwhile.
  g_idle_add(
      [](gpointer data) -> gboolean {
        auto* insp = static_cast<WebKitWebInspector*>(data);
        if (InspectorCloseGuard* g = InspectorGuardOf(insp)) {
          if (g->Closing(g_get_monotonic_time()))
            webkit_web_inspector_close(insp);
        }
        g_object_unref(insp);
        return G_SOURCE_REMOVE;
      },
      g_object_ref(inspector));
  return FALSE;
}

void OnInspectorClosed(WebKitWebInspector* inspector, gpointer) {
  if (InspectorCloseGuard* guard = InspectorGuardOf(inspector))
    guard->EngineClosed();
}

void TrackInspector(WebKitWebView* webview) {
  WebKitWebInspector* inspector = webkit_web_view_get_inspector(webview);
  g_object_set_data_full(
      G_OBJECT(inspector), "laufey-inspector-state", new InspectorCloseGuard(),
      [](gpointer data) { delete static_cast<InspectorCloseGuard*>(data); });
  g_signal_connect(inspector, "attach", G_CALLBACK(OnInspectorShown), nullptr);
  g_signal_connect(inspector, "open-window", G_CALLBACK(OnInspectorShown),
                   nullptr);
  g_signal_connect(inspector, "closed", G_CALLBACK(OnInspectorClosed), nullptr);
}

}  // namespace

// Per-window state
struct LinuxWindowState {
  uint32_t window_id;
  GtkWidget* window;
  GtkWidget* vbox;  // container for menu bar + webview
  // Holds the page webview (its main child) and the window's child web views
  // (API 58), laid over the page.
  GtkWidget* overlay = nullptr;
  GtkWidget* menu_bar;  // per-window menu bar (nullptr = none)
#if !LAUFEY_GTK4
  // The menu bar's accelerators, bound on the window (nullptr = none).
  // (GTK 4: a shortcut controller the menu bar's builder keeps.)
  GtkAccelGroup* accel_group = nullptr;
#endif
  WebKitWebView* webview;
  WebKitUserContentManager* content_manager;
  // GTK has no getter for the input shape region, so remember what we set.
  bool click_passthrough = false;
  // The secret the bridge script of this window's top frame sends with every
  // call (see BridgeToken). Fixed for the window's life.
  std::string bridge_token;
  // The origin of the document the top frame committed, and the calls held
  // while a navigation is pending (laufey_committed_origin.h): a call's
  // origin is never read from the web view's moving URI.
  laufey_common::CommittedOriginGate committed;
};

// Track the click_count from press events for use in the corresponding release.
static int32_t g_last_click_count = 1;

#if !LAUFEY_GTK4  // GTK 3: the window's "*-event" signals. GTK 4 is below.

static gboolean on_button_event(GtkWidget* widget, GdkEventButton* event,
                                gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  // Clicks, moves, scrolls and crossings inside a child web view are its
  // page's (API 58), never the window's.
  if (laufey_child_webview_linux::OwnsWidget(
          gtk_get_event_widget(reinterpret_cast<GdkEvent*>(event))) ||
      laufey_child_webview_linux::OwnsPointerEvent(widget, event))
    return FALSE;

  int state;
  int32_t click_count;

  switch (event->type) {
    case GDK_BUTTON_PRESS:
      state = LAUFEY_MOUSE_PRESSED;
      click_count = 1;
      break;
    case GDK_2BUTTON_PRESS:
      state = LAUFEY_MOUSE_PRESSED;
      click_count = 2;
      break;
    case GDK_3BUTTON_PRESS:
      state = LAUFEY_MOUSE_PRESSED;
      click_count = 2;
      break;
    case GDK_BUTTON_RELEASE:
      state = LAUFEY_MOUSE_RELEASED;
      click_count = g_last_click_count;
      break;
    default:
      return FALSE;
  }

  if (state == LAUFEY_MOUSE_PRESSED) {
    g_last_click_count = click_count;
  }

  int button;
  switch (event->button) {
    case 1:
      button = LAUFEY_MOUSE_BUTTON_LEFT;
      break;
    case 2:
      button = LAUFEY_MOUSE_BUTTON_MIDDLE;
      break;
    case 3:
      button = LAUFEY_MOUSE_BUTTON_RIGHT;
      break;
    case 8:
      button = LAUFEY_MOUSE_BUTTON_BACK;
      break;
    case 9:
      button = LAUFEY_MOUSE_BUTTON_FORWARD;
      break;
    default:
      button = static_cast<int>(event->button);
      break;
  }
  uint32_t modifiers = keyboard::GdkModifiersToLaufey(event->state);

  RuntimeLoader::GetInstance()->DispatchMouseClickEvent(
      wid, state, button, event->x, event->y, modifiers, click_count);

  return FALSE;
}

static gboolean on_motion_event(GtkWidget* widget, GdkEventMotion* event,
                                gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  // Clicks, moves, scrolls and crossings inside a child web view are its
  // page's (API 58), never the window's.
  if (laufey_child_webview_linux::OwnsWidget(
          gtk_get_event_widget(reinterpret_cast<GdkEvent*>(event))) ||
      laufey_child_webview_linux::OwnsPointerEvent(widget, event))
    return FALSE;
  uint32_t modifiers = keyboard::GdkModifiersToLaufey(event->state);
  RuntimeLoader::GetInstance()->DispatchMouseMoveEvent(wid, event->x, event->y,
                                                       modifiers);
  return FALSE;
}

static gboolean on_scroll_event(GtkWidget* widget, GdkEventScroll* event,
                                gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  // Clicks, moves, scrolls and crossings inside a child web view are its
  // page's (API 58), never the window's.
  if (laufey_child_webview_linux::OwnsWidget(
          gtk_get_event_widget(reinterpret_cast<GdkEvent*>(event))) ||
      laufey_child_webview_linux::OwnsPointerEvent(widget, event))
    return FALSE;

  double delta_x = 0, delta_y = 0;
  int32_t delta_mode = LAUFEY_WHEEL_DELTA_LINE;

  switch (event->direction) {
    case GDK_SCROLL_UP:
      delta_y = -1.0;
      break;
    case GDK_SCROLL_DOWN:
      delta_y = 1.0;
      break;
    case GDK_SCROLL_LEFT:
      delta_x = -1.0;
      break;
    case GDK_SCROLL_RIGHT:
      delta_x = 1.0;
      break;
    case GDK_SCROLL_SMOOTH:
      gdk_event_get_scroll_deltas((GdkEvent*)event, &delta_x, &delta_y);
      delta_mode = LAUFEY_WHEEL_DELTA_PIXEL;
      break;
  }

  uint32_t modifiers = keyboard::GdkModifiersToLaufey(event->state);
  RuntimeLoader::GetInstance()->DispatchWheelEvent(
      wid, delta_x, delta_y, event->x, event->y, modifiers, delta_mode);
  return FALSE;
}

static gboolean on_enter_notify_event(GtkWidget* widget,
                                      GdkEventCrossing* event,
                                      gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  uint32_t modifiers = keyboard::GdkModifiersToLaufey(event->state);
  RuntimeLoader::GetInstance()->DispatchCursorEnterLeaveEvent(
      wid, 1, event->x, event->y, modifiers);
  return FALSE;
}

static gboolean on_leave_notify_event(GtkWidget* widget,
                                      GdkEventCrossing* event,
                                      gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  uint32_t modifiers = keyboard::GdkModifiersToLaufey(event->state);
  RuntimeLoader::GetInstance()->DispatchCursorEnterLeaveEvent(
      wid, 0, event->x, event->y, modifiers);
  return FALSE;
}

static gboolean on_focus_in_event(GtkWidget* widget, GdkEventFocus* event,
                                  gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  RuntimeLoader::GetInstance()->DispatchFocusedEvent(wid, 1);
  return FALSE;
}

static gboolean on_focus_out_event(GtkWidget* widget, GdkEventFocus* event,
                                   gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  RuntimeLoader::GetInstance()->DispatchFocusedEvent(wid, 0);
  return FALSE;
}

#endif  // !LAUFEY_GTK4

// --- File drags over a web view (API >= 39) --------------------------------
//
// The handlers are connected to the WebKitWebView with g_signal_connect, so
// they run before WebKitWebViewBase's own (RUN_LAST class handlers) and only
// observe: each returns FALSE / doesn't stop the emission, and WebKit handles
// the drag for the page exactly as before. The paths come from the
// text/uri-list data WebKit itself requests when a drag enters (requesting it
// again here would hand WebKit a reply it didn't ask for), so ENTER waits for
// that data and carries the paths. GTK emits drag-leave right before
// drag-drop, so LEAVE is deferred to an idle callback that the drop cancels.
// WebKit's answer decides whether the drop happens at all: a page that
// refuses file drops (dropEffect "none") hides them from the runtime too.

namespace {

struct GtkFileDrag {
  bool active = false;   // a uri-list drag is over the view
  bool entered = false;  // ENTER was dispatched (the data had arrived)
  std::vector<std::string> paths;
  double x = 0, y = 0;
  guint leave_idle = 0;
};

// Keyed by window id; UI thread only.
std::map<uint32_t, GtkFileDrag> g_file_drags;

#if !LAUFEY_GTK4
bool DragHasUris(GdkDragContext* ctx) {
  GdkAtom uri_list = gdk_atom_intern_static_string("text/uri-list");
  for (GList* l = gdk_drag_context_list_targets(ctx); l; l = l->next) {
    if (GDK_POINTER_TO_ATOM(l->data) == uri_list)
      return true;
  }
  return false;
}
#endif

void EndFileDrag(uint32_t wid, bool send_leave) {
  auto it = g_file_drags.find(wid);
  if (it == g_file_drags.end())
    return;
  GtkFileDrag d = std::move(it->second);
  g_file_drags.erase(it);
  if (d.leave_idle)
    g_source_remove(d.leave_idle);
  if (send_leave && d.entered)
    laufey_common::DispatchFileDrop(wid, LAUFEY_DRAG_LEAVE, d.x, d.y, {}, 0);
}

#if !LAUFEY_GTK4  // GTK 3: the web view's "drag-*" signals

gboolean on_file_drag_motion(GtkWidget*, GdkDragContext* ctx, gint x, gint y,
                             guint, gpointer user_data) {
  if (!DragHasUris(ctx))
    return FALSE;
  uint32_t wid = GPOINTER_TO_UINT(user_data);
  GtkFileDrag& d = g_file_drags[wid];
  if (d.leave_idle) {
    g_source_remove(d.leave_idle);
    d.leave_idle = 0;
  }
  bool moved = !d.active || d.x != x || d.y != y;
  d.active = true;
  d.x = x;
  d.y = y;
  if (d.entered && moved)
    laufey_common::DispatchFileDrop(wid, LAUFEY_DRAG_OVER, x, y, d.paths,
                                    d.paths.size());
  return FALSE;
}

void on_file_drag_data_received(GtkWidget*, GdkDragContext* ctx, gint, gint,
                                GtkSelectionData* data, guint, guint,
                                gpointer user_data) {
  uint32_t wid = GPOINTER_TO_UINT(user_data);
  auto it = g_file_drags.find(wid);
  if (it == g_file_drags.end() || !it->second.active || !data)
    return;
  if (gtk_selection_data_get_target(data) !=
      gdk_atom_intern_static_string("text/uri-list"))
    return;
  GtkFileDrag& d = it->second;
  d.paths.clear();
  if (gchar** uris = gtk_selection_data_get_uris(data)) {
    for (gchar** u = uris; *u; u++) {
      if (gchar* path = g_filename_from_uri(*u, nullptr, nullptr)) {
        if (d.paths.size() < LAUFEY_MAX_DROP_PATHS &&
            g_utf8_validate(path, -1, nullptr))
          d.paths.emplace_back(path);
        g_free(path);
      }
    }
    g_strfreev(uris);
  }
  if (!d.entered && !d.paths.empty()) {
    d.entered = true;
    laufey_common::DispatchFileDrop(wid, LAUFEY_DRAG_ENTER, d.x, d.y, d.paths,
                                    d.paths.size());
  }
  (void)ctx;
}

void on_file_drag_leave(GtkWidget*, GdkDragContext*, guint,
                        gpointer user_data) {
  uint32_t wid = GPOINTER_TO_UINT(user_data);
  auto it = g_file_drags.find(wid);
  if (it == g_file_drags.end() || it->second.leave_idle)
    return;
  it->second.leave_idle = g_idle_add(
      [](gpointer data) -> gboolean {
        uint32_t id = GPOINTER_TO_UINT(data);
        auto found = g_file_drags.find(id);
        if (found != g_file_drags.end())
          found->second.leave_idle = 0;
        EndFileDrag(id, true);
        return G_SOURCE_REMOVE;
      },
      GUINT_TO_POINTER(wid));
}

gboolean on_file_drag_drop(GtkWidget*, GdkDragContext* ctx, gint x, gint y,
                           guint, gpointer user_data) {
  if (!DragHasUris(ctx))
    return FALSE;
  uint32_t wid = GPOINTER_TO_UINT(user_data);
  std::vector<std::string> paths;
  auto it = g_file_drags.find(wid);
  if (it != g_file_drags.end())
    paths = it->second.paths;
  EndFileDrag(wid, false);
  laufey_common::DispatchFileDrop(wid, LAUFEY_DRAG_DROP, x, y, paths,
                                  paths.size());
  return FALSE;
}

#else  // GTK 4

// GTK 4: a GtkDropControllerMotion on the web view reports a drag entering,
// moving and leaving (it only observes; the web view's own drop target still
// handles the drag for the page), and the drop itself is seen as the
// GDK_DROP_START event on its way to that drop target (a legacy controller
// in the capture phase, which never stops it). The paths are read from the
// GdkDrop as a file list when the drag enters. As in GTK 3, a drop only
// arrives when the page accepted the drag.

bool DropHasFiles(GdkDrop* drop) {
  if (!drop)
    return false;
  GdkContentFormats* formats = gdk_drop_get_formats(drop);
  return gdk_content_formats_contain_gtype(formats, GDK_TYPE_FILE_LIST) ||
         gdk_content_formats_contain_mime_type(formats, "text/uri-list");
}

void OnDropFilesRead(GObject* source, GAsyncResult* result, gpointer data) {
  uint32_t wid = GPOINTER_TO_UINT(data);
  const GValue* value =
      gdk_drop_read_value_finish(GDK_DROP(source), result, nullptr);
  auto it = g_file_drags.find(wid);
  if (!value || it == g_file_drags.end() || !it->second.active)
    return;
  GtkFileDrag& d = it->second;
  d.paths.clear();
  GSList* files = gdk_file_list_get_files(
      static_cast<GdkFileList*>(g_value_get_boxed(value)));
  for (GSList* l = files; l; l = l->next) {
    if (gchar* path = g_file_get_path(G_FILE(l->data))) {
      if (d.paths.size() < LAUFEY_MAX_DROP_PATHS &&
          g_utf8_validate(path, -1, nullptr))
        d.paths.emplace_back(path);
      g_free(path);
    }
  }
  g_slist_free(files);
  if (!d.entered && !d.paths.empty()) {
    d.entered = true;
    laufey_common::DispatchFileDrop(wid, LAUFEY_DRAG_ENTER, d.x, d.y, d.paths,
                                    d.paths.size());
  }
}

void FileDragMoved(GtkDropControllerMotion* controller, double x, double y,
                   uint32_t wid, bool entering) {
  GdkDrop* drop = gtk_drop_controller_motion_get_drop(controller);
  if (!DropHasFiles(drop))
    return;
  GtkFileDrag& d = g_file_drags[wid];
  if (d.leave_idle) {
    g_source_remove(d.leave_idle);
    d.leave_idle = 0;
  }
  bool first = !d.active;
  bool moved = first || d.x != x || d.y != y;
  d.active = true;
  d.x = x;
  d.y = y;
  if (first || entering) {
    if (!d.entered) {
      gdk_drop_read_value_async(drop, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT,
                                nullptr, OnDropFilesRead,
                                GUINT_TO_POINTER(wid));
    }
    return;
  }
  if (d.entered && moved)
    laufey_common::DispatchFileDrop(wid, LAUFEY_DRAG_OVER, x, y, d.paths,
                                    d.paths.size());
}

void on_file_drag_enter4(GtkDropControllerMotion* controller, double x,
                         double y, gpointer user_data) {
  FileDragMoved(controller, x, y, GPOINTER_TO_UINT(user_data), true);
}

void on_file_drag_motion4(GtkDropControllerMotion* controller, double x,
                          double y, gpointer user_data) {
  FileDragMoved(controller, x, y, GPOINTER_TO_UINT(user_data), false);
}

void on_file_drag_leave4(GtkDropControllerMotion*, gpointer user_data) {
  uint32_t wid = GPOINTER_TO_UINT(user_data);
  auto it = g_file_drags.find(wid);
  if (it == g_file_drags.end() || it->second.leave_idle)
    return;
  // Deferred, as in GTK 3: a drop ends the drag over the view too, and the
  // drop cancels this.
  it->second.leave_idle = g_idle_add(
      [](gpointer data) -> gboolean {
        uint32_t id = GPOINTER_TO_UINT(data);
        auto found = g_file_drags.find(id);
        if (found != g_file_drags.end())
          found->second.leave_idle = 0;
        EndFileDrag(id, true);
        return G_SOURCE_REMOVE;
      },
      GUINT_TO_POINTER(wid));
}

gboolean on_file_drop_event4(GtkEventControllerLegacy* controller,
                             GdkEvent* event, gpointer user_data) {
  if (gdk_event_get_event_type(event) != GDK_DROP_START ||
      !DropHasFiles(gdk_dnd_event_get_drop(event)))
    return FALSE;
  uint32_t wid = GPOINTER_TO_UINT(user_data);
  std::vector<std::string> paths;
  double x = 0, y = 0;
  auto it = g_file_drags.find(wid);
  if (it != g_file_drags.end()) {
    paths = it->second.paths;
    x = it->second.x;
    y = it->second.y;
  }
  (void)controller;
  EndFileDrag(wid, false);
  laufey_common::DispatchFileDrop(wid, LAUFEY_DRAG_DROP, x, y, paths,
                                  paths.size());
  return FALSE;
}

// Connects the observers above to a window's page web view.
void WatchFileDrags4(GtkWidget* webview, uint32_t wid) {
  GtkEventController* motion = gtk_drop_controller_motion_new();
  g_signal_connect(motion, "enter", G_CALLBACK(on_file_drag_enter4),
                   GUINT_TO_POINTER(wid));
  g_signal_connect(motion, "motion", G_CALLBACK(on_file_drag_motion4),
                   GUINT_TO_POINTER(wid));
  g_signal_connect(motion, "leave", G_CALLBACK(on_file_drag_leave4),
                   GUINT_TO_POINTER(wid));
  gtk_widget_add_controller(webview, motion);
  GtkEventController* legacy = gtk_event_controller_legacy_new();
  gtk_event_controller_set_propagation_phase(legacy, GTK_PHASE_CAPTURE);
  g_signal_connect(legacy, "event", G_CALLBACK(on_file_drop_event4),
                   GUINT_TO_POINTER(wid));
  gtk_widget_add_controller(webview, legacy);
}

#endif  // LAUFEY_GTK4

}  // namespace

#if LAUFEY_GTK4

// --- Window input and geometry, GTK 4 ----------------------------------------
//
// GTK 4 has no "*-event" signals: event controllers on the window report
// what they reported. Keys in the capture phase (GTK 3's window signals ran
// before the focused widget saw a key); the pointer in the bubble phase (a
// GTK 3 window got a pointer event only when the widget under the pointer
// left it unhandled). Pointer positions are in the page web view's
// coordinates, as GTK 3 reported them (in the web view's own GdkWindow).

// The window's page web view (a GtkWidget*), and its last pointer position.
static const char kPageViewKey[] = "laufey-page-view";

static void LaufeyToPagePoint(GtkWidget* window, double wx, double wy,
                              double* x, double* y) {
  *x = wx;
  *y = wy;
  auto* page = static_cast<GtkWidget*>(
      g_object_get_data(G_OBJECT(window), kPageViewKey));
  if (page)
    gtk_widget_translate_coordinates(window, page, wx, wy, x, y);
}

// An event's position in the page web view.
static bool LaufeyEventPagePoint(GtkWidget* window, GdkEvent* event, double* x,
                                 double* y) {
  double sx = 0, sy = 0;
  if (!event || !gdk_event_get_position(event, &sx, &sy))
    return false;
  // Surface to window widget coordinates (the client-side shadow and title
  // bar, if GTK draws them).
  double nx = 0, ny = 0;
  gtk_native_get_surface_transform(GTK_NATIVE(window), &nx, &ny);
  LaufeyToPagePoint(window, sx - nx, sy - ny, x, y);
  return true;
}

static gboolean on_window_button_event4(GtkEventControllerLegacy* controller,
                                        GdkEvent* event, gpointer) {
  GdkEventType type = gdk_event_get_event_type(event);
  if (type != GDK_BUTTON_PRESS && type != GDK_BUTTON_RELEASE)
    return FALSE;
  GtkWidget* window =
      gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return FALSE;
  // Clicks, moves, scrolls and crossings inside a child web view are its
  // page's (API 58), never the window's.
  if (laufey_child_webview_linux::OwnsPointerEvent(window, event))
    return FALSE;
  double x = 0, y = 0;
  LaufeyEventPagePoint(window, event, &x, &y);
  guint gdk_button = gdk_button_event_get_button(event);

  // GDK 4 has no double-click events: a press of the same button within the
  // desktop's double-click time and distance of the last one is one.
  static guint32 last_time = 0;
  static guint last_button = 0;
  static double last_x = 0, last_y = 0;
  int state;
  int32_t click_count;
  if (type == GDK_BUTTON_PRESS) {
    state = LAUFEY_MOUSE_PRESSED;
    gint double_ms = 400, double_px = 5;
    g_object_get(gtk_widget_get_settings(window), "gtk-double-click-time",
                 &double_ms, "gtk-double-click-distance", &double_px, nullptr);
    guint32 now = gdk_event_get_time(event);
    bool again = last_time != 0 && gdk_button == last_button &&
                 now - last_time <= static_cast<guint32>(double_ms) &&
                 std::abs(x - last_x) <= double_px &&
                 std::abs(y - last_y) <= double_px;
    click_count = again ? 2 : 1;
    // The press after a double click starts over.
    last_time = again ? 0 : now;
    last_button = gdk_button;
    last_x = x;
    last_y = y;
    g_last_click_count = click_count;
  } else {
    state = LAUFEY_MOUSE_RELEASED;
    click_count = g_last_click_count;
  }

  int button;
  switch (gdk_button) {
    case 1:
      button = LAUFEY_MOUSE_BUTTON_LEFT;
      break;
    case 2:
      button = LAUFEY_MOUSE_BUTTON_MIDDLE;
      break;
    case 3:
      button = LAUFEY_MOUSE_BUTTON_RIGHT;
      break;
    case 8:
      button = LAUFEY_MOUSE_BUTTON_BACK;
      break;
    case 9:
      button = LAUFEY_MOUSE_BUTTON_FORWARD;
      break;
    default:
      button = static_cast<int>(gdk_button);
      break;
  }
  uint32_t modifiers =
      keyboard::GdkModifiersToLaufey(gdk_event_get_modifier_state(event));
  RuntimeLoader::GetInstance()->DispatchMouseClickEvent(
      wid, state, button, x, y, modifiers, click_count);
  return FALSE;
}

static uint32_t LaufeyControllerModifiers(GtkEventController* controller) {
  return keyboard::GdkModifiersToLaufey(
      gtk_event_controller_get_current_event_state(controller));
}

static void on_window_motion4(GtkEventControllerMotion* controller, double wx,
                              double wy, gpointer) {
  GtkEventController* c = GTK_EVENT_CONTROLLER(controller);
  GtkWidget* window = gtk_event_controller_get_widget(c);
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return;
  if (laufey_child_webview_linux::OwnsPointerEvent(
          window, gtk_event_controller_get_current_event(c)))
    return;
  double x = 0, y = 0;
  LaufeyToPagePoint(window, wx, wy, &x, &y);
  RuntimeLoader::GetInstance()->DispatchMouseMoveEvent(
      wid, x, y, LaufeyControllerModifiers(c));
}

static void on_window_enter4(GtkEventControllerMotion* controller, double wx,
                             double wy, gpointer) {
  GtkEventController* c = GTK_EVENT_CONTROLLER(controller);
  GtkWidget* window = gtk_event_controller_get_widget(c);
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return;
  double x = 0, y = 0;
  LaufeyToPagePoint(window, wx, wy, &x, &y);
  RuntimeLoader::GetInstance()->DispatchCursorEnterLeaveEvent(
      wid, 1, x, y, LaufeyControllerModifiers(c));
}

static void on_window_leave4(GtkEventControllerMotion* controller, gpointer) {
  GtkEventController* c = GTK_EVENT_CONTROLLER(controller);
  GtkWidget* window = gtk_event_controller_get_widget(c);
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return;
  // GTK 4's leave carries no position: where the pointer left from.
  double x = 0, y = 0;
  LaufeyEventPagePoint(window, gtk_event_controller_get_current_event(c), &x,
                       &y);
  RuntimeLoader::GetInstance()->DispatchCursorEnterLeaveEvent(
      wid, 0, x, y, LaufeyControllerModifiers(c));
}

static gboolean on_window_scroll4(GtkEventControllerScroll* controller,
                                  double dx, double dy, gpointer) {
  GtkEventController* c = GTK_EVENT_CONTROLLER(controller);
  GtkWidget* window = gtk_event_controller_get_widget(c);
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return FALSE;
  GdkEvent* event = gtk_event_controller_get_current_event(c);
  if (laufey_child_webview_linux::OwnsPointerEvent(window, event))
    return FALSE;
  // A wheel's clicks are lines; a touchpad's deltas are pixels.
  int32_t delta_mode =
      gtk_event_controller_scroll_get_unit(controller) == GDK_SCROLL_UNIT_WHEEL
          ? LAUFEY_WHEEL_DELTA_LINE
          : LAUFEY_WHEEL_DELTA_PIXEL;
  double x = 0, y = 0;
  LaufeyEventPagePoint(window, event, &x, &y);
  RuntimeLoader::GetInstance()->DispatchWheelEvent(
      wid, dx, dy, x, y, LaufeyControllerModifiers(c), delta_mode);
  return FALSE;
}

// Both key signals. True (a press only) when a child web view took the key.
static bool LaufeyWindowKey4(GtkEventControllerKey* controller, guint keyval,
                             guint keycode, GdkModifierType state,
                             bool pressed) {
  GtkWidget* window =
      gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return false;
  // A key in a child web view is its page's (API 58), never the window's:
  // its "forwardKeys" go to the app from here (before the menu's
  // accelerators), everything else from the view's own handlers.
  GtkWidget* focus = gtk_window_get_focus(GTK_WINDOW(window));
  if (laufey_child_webview_linux::OwnsWidget(focus)) {
    if (!pressed)
      return false;
    laufey_child_webview_linux::KeyPress press = {
        keyval, keycode, static_cast<guint>(state),
        gtk_event_controller_get_current_event_time(
            GTK_EVENT_CONTROLLER(controller))};
    return laufey_child_webview_linux::TakeKeyBeforeMenu(focus, &press);
  }
  std::string key = keyboard::GdkKeyvalToKey(keyval);
  std::string code = keyboard::GdkKeycodeToCode(static_cast<guint16>(keycode));
  RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
      wid, pressed ? LAUFEY_KEY_PRESSED : LAUFEY_KEY_RELEASED, key.c_str(),
      code.c_str(), keyboard::GdkModifiersToLaufey(state), false);
  return false;
}

static gboolean on_window_key_pressed4(GtkEventControllerKey* controller,
                                       guint keyval, guint keycode,
                                       GdkModifierType state, gpointer) {
  return LaufeyWindowKey4(controller, keyval, keycode, state, true) ? TRUE
                                                                    : FALSE;
}

static void on_window_key_released4(GtkEventControllerKey* controller,
                                    guint keyval, guint keycode,
                                    GdkModifierType state, gpointer) {
  LaufeyWindowKey4(controller, keyval, keycode, state, false);
}

static void on_window_active4(GObject* window, GParamSpec*, gpointer) {
  uint32_t wid = LaufeyIdForWidget(GTK_WIDGET(window));
  if (wid == 0)
    return;
  RuntimeLoader::GetInstance()->DispatchFocusedEvent(
      wid, gtk_window_is_active(GTK_WINDOW(window)) ? 1 : 0);
}

// The window's position as get_window_position reports it: the frame's on
// X11, (0, 0) on Wayland (which tells a client nothing of where it is).
static void LaufeyWindowPosition(GtkWidget* window, int* x, int* y) {
  *x = 0;
  *y = 0;
  if (!laufey_common::X11GetFramePosition(window, x, y)) {
    // Not on screen yet: where it was asked to go.
    laufey_common::X11WantedPosition(window, x, y);
  }
}

// GTK 3's "configure-event", in two halves: the content's size (the
// content box's allocation) and, on X11, the frame's position.
static void LaufeyNoteGeometry(GtkWidget* window, uint32_t wid) {
  laufey_common::Bounds b;
  LaufeyWindowPosition(window, &b.x, &b.y);
  laufey_gtk::WindowContentSize(GTK_WINDOW(window), &b.width, &b.height);
  laufey_common::NoteWindowGeometry(
      wid, b, laufey_common::LastReportedWindowState(wid) == 0,
      laufey_common::MonotonicMs());
}

static void LaufeyApplySizeHints(GtkWidget* window,
                                 const laufey_common::SizeConstraints& c);

// A maximum size where the window system has none to give (Wayland; X11 has
// the window manager hold it, X11SetMaxSize): a window larger than its
// maximum is asked back into it. Run whenever the window may have been given
// a size: at every allocation of its content and at every layout of its
// surface (on_surface_layout4). Both, because a compositor's configure for
// the old size can arrive after the window was resized into a new maximum,
// and GTK 4 then takes the configure's size without allocating anything
// anew (the content already has that size).
//
// A compositor that won't have it (a tiled window) is asked three times for
// one size, then left alone until the size changes: no loop.
static void LaufeyEnforceMaxSize4(GtkWidget* window) {
  uint32_t wid = LaufeyIdForWidget(window);
  GObject* object = G_OBJECT(window);
  if (wid == 0 || g_object_get_data(object, "laufey-max-pending") ||
      laufey_common::LastReportedWindowState(wid) != 0)
    return;
  int width = 0, height = 0;
  laufey_gtk::WindowContentSize(GTK_WINDOW(window), &width, &height);
  int w = width, h = height;
  if (!laufey_common::ClampSize(laufey_common::GetSizeConstraints(wid), &w,
                                &h) ||
      (w >= width && h >= height)) {
    g_object_set_data(object, "laufey-max-tries", nullptr);
    return;
  }
  // Tries for this oversized size.
  int tries = GPOINTER_TO_INT(g_object_get_data(object, "laufey-max-tries"));
  if (GPOINTER_TO_INT(g_object_get_data(object, "laufey-max-from-w")) !=
          width ||
      GPOINTER_TO_INT(g_object_get_data(object, "laufey-max-from-h")) != height)
    tries = 0;
  if (tries >= 3)
    return;
  g_object_set_data(object, "laufey-max-tries", GINT_TO_POINTER(tries + 1));
  g_object_set_data(object, "laufey-max-from-w", GINT_TO_POINTER(width));
  g_object_set_data(object, "laufey-max-from-h", GINT_TO_POINTER(height));
  g_object_set_data(object, "laufey-max-pending", GINT_TO_POINTER(1));
  g_object_set_data(object, "laufey-max-w", GINT_TO_POINTER(w));
  g_object_set_data(object, "laufey-max-h", GINT_TO_POINTER(h));
  // Not from inside GTK's layout.
  g_idle_add_full(
      G_PRIORITY_DEFAULT_IDLE,
      [](gpointer data) -> gboolean {
        auto* win = static_cast<GtkWidget*>(data);
        GObject* o = G_OBJECT(win);
        g_object_set_data(o, "laufey-max-pending", nullptr);
        int mw = GPOINTER_TO_INT(g_object_get_data(o, "laufey-max-w"));
        int mh = GPOINTER_TO_INT(g_object_get_data(o, "laufey-max-h"));
        // Asked for even when it is the default size already: GTK compares,
        // so set another size first.
        gtk_window_set_default_size(GTK_WINDOW(win), mw, mh + 1);
        gtk_window_set_default_size(GTK_WINDOW(win), mw, mh);
        return G_SOURCE_REMOVE;
      },
      g_object_ref(window), g_object_unref);
}

static void on_surface_layout4(GdkSurface*, int, int, gpointer data) {
  LaufeyEnforceMaxSize4(GTK_WIDGET(data));
}

static void on_window_content_size4(GtkWidget* window, int width, int height) {
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return;
  // Each size once (GTK allocates again for other reasons).
  GObject* object = G_OBJECT(window);
  if (GPOINTER_TO_INT(g_object_get_data(object, "laufey-width")) != width ||
      GPOINTER_TO_INT(g_object_get_data(object, "laufey-height")) != height) {
    g_object_set_data(object, "laufey-width", GINT_TO_POINTER(width));
    g_object_set_data(object, "laufey-height", GINT_TO_POINTER(height));
    RuntimeLoader::GetInstance()->DispatchResizeEvent(wid, width, height);
    LaufeyNoteGeometry(window, wid);
  }
  LaufeyEnforceMaxSize4(window);
}

static void on_window_moved4(GtkWidget* window, int x, int y) {
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return;
  RuntimeLoader::GetInstance()->DispatchMoveEvent(wid, x, y);
  LaufeyNoteGeometry(window, wid);
}

// GDK toplevel state bits to LAUFEY_WINDOW_STATE_*.
static uint32_t LaufeyStateFromGdk(GdkToplevelState s) {
  uint32_t state = 0;
  if (s & GDK_TOPLEVEL_STATE_FULLSCREEN)
    state |= LAUFEY_WINDOW_STATE_FULLSCREEN;
  else if (s & GDK_TOPLEVEL_STATE_MAXIMIZED)
    state |= LAUFEY_WINDOW_STATE_MAXIMIZED;
  if (s & GDK_TOPLEVEL_STATE_MINIMIZED)
    state |= LAUFEY_WINDOW_STATE_MINIMIZED;
  return state;
}

// The state of a window's toplevel surface; 0 for one that isn't realized.
static GdkToplevelState LaufeyToplevelState(GtkWidget* window) {
  GdkSurface* surface = laufey_gtk::SurfaceOf(window);
  return surface && GDK_IS_TOPLEVEL(surface)
             ? gdk_toplevel_get_state(GDK_TOPLEVEL(surface))
             : static_cast<GdkToplevelState>(0);
}

static void LaufeyReapplySizeHints(GtkWidget* window);

static void on_toplevel_state4(GdkToplevel* toplevel, GParamSpec*,
                               gpointer data) {
  GtkWidget* window = GTK_WIDGET(data);
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0)
    return;
  uint32_t state = LaufeyStateFromGdk(gdk_toplevel_get_state(toplevel));
  if (state != 0 && laufey_common::LastReportedWindowState(wid) == 0)
    laufey_common::NoteWindowLeftNormal(wid, laufey_common::MonotonicMs());
  bool was_normal = laufey_common::LastReportedWindowState(wid) == 0;
  laufey_common::ReportWindowState(wid, state);
  // Back to normal: the geometry it has now is a candidate for the normal
  // bounds from this moment. Nothing else says so when the window comes back
  // where it was (from minimized: no move, no resize, so no geometry event),
  // and leaving the normal state dropped the candidate there was; without
  // this the bounds committed before stayed, however old.
  if (state == 0 && !was_normal)
    LaufeyNoteGeometry(window, wid);
}

// The surface exists from realize to unrealize: its state is watched for
// that long (the handler goes with the surface).
static void on_window_realize_state4(GtkWidget* window, gpointer) {
  GdkSurface* surface = laufey_gtk::SurfaceOf(window);
  if (surface && GDK_IS_TOPLEVEL(surface)) {
    g_signal_connect(surface, "notify::state", G_CALLBACK(on_toplevel_state4),
                     window);
    // After GTK's own handler has taken the new size.
    g_signal_connect_after(surface, "layout", G_CALLBACK(on_surface_layout4),
                           window);
  }
}

// Every controller and signal above, on a new window.
static void LaufeyWatchWindow4(GtkWidget* window, GtkWidget* content_box) {
  GtkEventController* keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(on_window_key_pressed4),
                   nullptr);
  g_signal_connect(keys, "key-released", G_CALLBACK(on_window_key_released4),
                   nullptr);
  gtk_widget_add_controller(window, keys);

  GtkEventController* buttons = gtk_event_controller_legacy_new();
  g_signal_connect(buttons, "event", G_CALLBACK(on_window_button_event4),
                   nullptr);
  gtk_widget_add_controller(window, buttons);

  GtkEventController* motion = gtk_event_controller_motion_new();
  g_signal_connect(motion, "motion", G_CALLBACK(on_window_motion4), nullptr);
  g_signal_connect(motion, "enter", G_CALLBACK(on_window_enter4), nullptr);
  g_signal_connect(motion, "leave", G_CALLBACK(on_window_leave4), nullptr);
  gtk_widget_add_controller(window, motion);

  GtkEventController* scroll =
      gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  g_signal_connect(scroll, "scroll", G_CALLBACK(on_window_scroll4), nullptr);
  gtk_widget_add_controller(window, scroll);

  g_signal_connect(window, "notify::is-active", G_CALLBACK(on_window_active4),
                   nullptr);
  g_signal_connect_after(window, "realize",
                         G_CALLBACK(on_window_realize_state4), nullptr);
  laufey_common::LinuxContentBoxOnSize(
      content_box, [window](int width, int height) {
        on_window_content_size4(window, width, height);
      });
  laufey_common::X11WatchToplevelMoves(
      window, [window](int x, int y) { on_window_moved4(window, x, y); });
}

#else  // GTK 3

static gboolean on_configure_event(GtkWidget* widget, GdkEventConfigure* event,
                                   gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  RuntimeLoader::GetInstance()->DispatchResizeEvent(wid, event->width,
                                                    event->height);
  RuntimeLoader::GetInstance()->DispatchMoveEvent(wid, event->x, event->y);
  // Normal-bounds tracker (API 38), in the get_window_position /
  // get_window_size convention.
  laufey_common::Bounds b;
  gtk_window_get_position(GTK_WINDOW(widget), &b.x, &b.y);
  gtk_window_get_size(GTK_WINDOW(widget), &b.width, &b.height);
  laufey_common::NoteWindowGeometry(
      wid, b, laufey_common::LastReportedWindowState(wid) == 0,
      laufey_common::MonotonicMs());
  return FALSE;
}

// GDK window state bits to LAUFEY_WINDOW_STATE_*.
static uint32_t LaufeyStateFromGdk(GdkWindowState s) {
  uint32_t state = 0;
  if (s & GDK_WINDOW_STATE_FULLSCREEN)
    state |= LAUFEY_WINDOW_STATE_FULLSCREEN;
  else if (s & GDK_WINDOW_STATE_MAXIMIZED)
    state |= LAUFEY_WINDOW_STATE_MAXIMIZED;
  if (s & GDK_WINDOW_STATE_ICONIFIED)
    state |= LAUFEY_WINDOW_STATE_MINIMIZED;
  return state;
}

static gboolean on_window_state_event(GtkWidget* widget,
                                      GdkEventWindowState* event,
                                      gpointer /*user_data*/) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  uint32_t state = LaufeyStateFromGdk(event->new_window_state);
  if (state != 0 && laufey_common::LastReportedWindowState(wid) == 0)
    laufey_common::NoteWindowLeftNormal(wid, laufey_common::MonotonicMs());
  laufey_common::ReportWindowState(wid, state);
  return FALSE;
}

#endif  // LAUFEY_GTK4

// Display ids: GDK has no stable monitor id, so hash what identifies the
// panel (manufacturer, model) plus its index among identical ones.
static int64_t LaufeyMonitorId(GdkDisplay* display, GdkMonitor* monitor) {
  const char* make = gdk_monitor_get_manufacturer(monitor);
  const char* model = gdk_monitor_get_model(monitor);
  std::string key = std::string(make ? make : "") + "/" + (model ? model : "");
  int same = 0;
  int n = laufey_gtk::MonitorCount(display);
  for (int i = 0; i < n; ++i) {
    GdkMonitor* other = laufey_gtk::MonitorAt(display, i);
    if (other == monitor)
      break;
    const char* omake = gdk_monitor_get_manufacturer(other);
    const char* omodel = gdk_monitor_get_model(other);
    if (std::string(omake ? omake : "") + "/" + (omodel ? omodel : "") == key)
      ++same;
  }
  key += "#" + std::to_string(same);
  return laufey_common::HashDisplayName(key.data(), key.size());
}

static bool LaufeyIsWaylandDisplay(GdkDisplay* display) {
  return display &&
         g_strcmp0(G_OBJECT_TYPE_NAME(display), "GdkWaylandDisplay") == 0;
}

// Sets `window`'s geometry hints from its size constraints. GTK thread.
//
// The constraints are for the content. GTK 3 hands geometry hints to GDK as
// they are, and GDK's Wayland backend takes them as the size of the whole
// client-side-decorated surface (it only subtracts the shadow margins), so
// under CSD (GNOME) the title bar and shadows came out of the content: a
// maximum of 820x620 left 730x482 of content. Add what the decorations take
// (the surface's frame extents less the content size; zero with server-side
// decorations, and on X11 where the hints are the client area's). That
// depends on the window's state (the shadow goes away when maximized or
// tiled and comes back when floating) and is unknown before the window is
// realized, so the hints are set again on realize and on every state change.
//
// GTK 4 has no geometry hints. The minimum is the content box's size
// request, which GTK holds on every window system; the maximum is the
// window manager's on X11 (X11SetMaxSize) and, where the window system has
// none to give (Wayland), enforced after the fact (on_window_content_size4).
static void LaufeyApplySizeHints(GtkWidget* window,
                                 const laufey_common::SizeConstraints& c) {
#if LAUFEY_GTK4
  if (GtkWidget* content = gtk_window_get_child(GTK_WINDOW(window))) {
    gtk_widget_set_size_request(content, c.min_width > 0 ? c.min_width : -1,
                                c.min_height > 0 ? c.min_height : -1);
  }
  laufey_common::X11SetMaxSize(window, c.max_width, c.max_height);
#else
  int extra_w = 0, extra_h = 0;
  GdkWindow* gw = gtk_widget_get_window(window);
  if (gw && LaufeyIsWaylandDisplay(gdk_window_get_display(gw))) {
    GdkRectangle frame = {0, 0, 0, 0};
    gdk_window_get_frame_extents(gw, &frame);
    int cw = 0, ch = 0;
    gtk_window_get_size(GTK_WINDOW(window), &cw, &ch);
    if (cw > 0 && ch > 0) {
      extra_w = std::max(0, frame.width - cw);
      extra_h = std::max(0, frame.height - ch);
    }
  }
  GdkGeometry geometry = {};
  int mask = 0;
  if (c.min_width > 0 || c.min_height > 0) {
    geometry.min_width = c.min_width > 0 ? c.min_width + extra_w : 0;
    geometry.min_height = c.min_height > 0 ? c.min_height + extra_h : 0;
    mask |= GDK_HINT_MIN_SIZE;
  }
  if (c.max_width > 0 || c.max_height > 0) {
    geometry.max_width = c.max_width > 0 ? c.max_width + extra_w : G_MAXSHORT;
    geometry.max_height =
        c.max_height > 0 ? c.max_height + extra_h : G_MAXSHORT;
    mask |= GDK_HINT_MAX_SIZE;
  }
  gtk_window_set_geometry_hints(GTK_WINDOW(window), nullptr,
                                mask ? &geometry : nullptr,
                                static_cast<GdkWindowHints>(mask));
#endif
}

// Sets the hints again for a window that has constraints (realize, and
// after a state change).
static void LaufeyReapplySizeHints(GtkWidget* window) {
  uint32_t wid = LaufeyIdForWidget(window);
  if (wid == 0 || !gtk_widget_get_realized(window))
    return;
  laufey_common::SizeConstraints c = laufey_common::GetSizeConstraints(wid);
  if (c.min_width > 0 || c.min_height > 0 || c.max_width > 0 ||
      c.max_height > 0)
    LaufeyApplySizeHints(window, c);
}

static void on_window_realize_size_hints(GtkWidget* widget, gpointer) {
  LaufeyReapplySizeHints(widget);
}

#if !LAUFEY_GTK4
static gboolean on_window_state_size_hints(GtkWidget* widget,
                                           GdkEventWindowState*, gpointer) {
  // After GTK has restyled the decorations for the new state (the shadow
  // margins are only right from the next main loop iteration on).
  g_idle_add(
      [](gpointer data) -> gboolean {
        auto* window = static_cast<GtkWidget*>(data);
        LaufeyReapplySizeHints(window);
        g_object_unref(window);
        return G_SOURCE_REMOVE;
      },
      g_object_ref(widget));
  return FALSE;
}
#endif

static void on_display_monitors_changed() {
  laufey_common::NotifyDisplayChanged();
}

static void LaufeyWatchMonitor(GdkMonitor* monitor) {
#if !LAUFEY_GTK4
  // (GDK 4 has no work area property; its change is a geometry change of
  // the X11 monitor.)
  g_signal_connect(monitor, "notify::workarea",
                   G_CALLBACK(+[](GObject*, GParamSpec*, gpointer) {
                     on_display_monitors_changed();
                   }),
                   nullptr);
#endif
  g_signal_connect(monitor, "notify::scale-factor",
                   G_CALLBACK(+[](GObject*, GParamSpec*, gpointer) {
                     on_display_monitors_changed();
                   }),
                   nullptr);
  g_signal_connect(monitor, "notify::geometry",
                   G_CALLBACK(+[](GObject*, GParamSpec*, gpointer) {
                     on_display_monitors_changed();
                   }),
                   nullptr);
}

// The web context every webview (and every URI scheme registration) uses.
// With a per-app data dir (LAUFEY_DATA_DIR / LAUFEY_APP_ID) this is an owned
// context whose website data (localStorage, IndexedDB, caches) lives under
// <dir>/WebKitGTK/{data,cache} and whose cookies persist to
// <dir>/WebKitGTK/data/cookies.sqlite. Otherwise it is the default context, as
// before (data under the prgname in the XDG dirs, cookies not persisted). GTK
// main thread only.
#if LAUFEY_GTK4
// WebKitGTK 6.0 split the context: custom schemes stay on the WebKitWebContext
// (the default one), and the data (where it is kept, cookies, downloads) is a
// WebKitNetworkSession, which every web view is created with.
static WebKitWebContext* LaufeyWebContext() {
  return webkit_web_context_get_default();
}

static WebKitNetworkSession* LaufeyNetworkSession() {
  static WebKitNetworkSession* session = [] {
    std::string root = laufey_common::AppDataSubdir("WebKitGTK");
    if (root.empty()) {
      return webkit_network_session_get_default();
    }
    std::string data_dir = laufey_common::JoinPath(root, "data");
    std::string cache_dir = laufey_common::JoinPath(root, "cache");
    if (!laufey_common::EnsureDirectory(data_dir) ||
        !laufey_common::EnsureDirectory(cache_dir)) {
      std::cerr << "laufey: could not create web data directory \"" << root
                << "\"; web data will not be persisted per app" << std::endl;
      return webkit_network_session_get_default();
    }
    WebKitNetworkSession* owned =
        webkit_network_session_new(data_dir.c_str(), cache_dir.c_str());
    std::string cookies = laufey_common::JoinPath(data_dir, "cookies.sqlite");
    webkit_cookie_manager_set_persistent_storage(
        webkit_network_session_get_cookie_manager(owned), cookies.c_str(),
        WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    return owned;  // owned for the life of the process
  }();
  return session;
}

static WebKitWebsiteDataManager* LaufeyWebsiteDataManager() {
  return webkit_network_session_get_website_data_manager(
      LaufeyNetworkSession());
}
#else
static WebKitWebContext* LaufeyWebContext() {
  static WebKitWebContext* ctx = [] {
    std::string root = laufey_common::AppDataSubdir("WebKitGTK");
    if (root.empty()) {
      return webkit_web_context_get_default();
    }
    std::string data_dir = laufey_common::JoinPath(root, "data");
    std::string cache_dir = laufey_common::JoinPath(root, "cache");
    if (!laufey_common::EnsureDirectory(data_dir) ||
        !laufey_common::EnsureDirectory(cache_dir)) {
      std::cerr << "laufey: could not create web data directory \"" << root
                << "\"; web data will not be persisted per app" << std::endl;
      return webkit_web_context_get_default();
    }
    WebKitWebsiteDataManager* manager = webkit_website_data_manager_new(
        "base-data-directory", data_dir.c_str(), "base-cache-directory",
        cache_dir.c_str(), nullptr);
    WebKitWebContext* context =
        webkit_web_context_new_with_website_data_manager(manager);
    std::string cookies = laufey_common::JoinPath(data_dir, "cookies.sqlite");
    webkit_cookie_manager_set_persistent_storage(
        webkit_website_data_manager_get_cookie_manager(manager),
        cookies.c_str(), WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    g_object_unref(manager);  // the context keeps its own reference
    return context;           // owned for the life of the process
  }();
  return ctx;
}

static WebKitWebsiteDataManager* LaufeyWebsiteDataManager() {
  return webkit_web_context_get_website_data_manager(LaufeyWebContext());
}
#endif

// A streamed fetch() body must reach the page as it arrives. WebKitGTK reads
// a custom-scheme response in 8 KiB pieces (WebKitURISchemeRequest.cpp,
// gReadBufferSize), one didReceiveData each, and with WebCore's byte-stream
// fetch source (the ReadableByteStreamFetchSource feature, on by default)
// a piece that arrives while the page isn't pulling is stashed in the body's
// consumer (FetchResponse::Loader::didReceiveData), and the next pull doesn't
// take it (FetchBodySource::pull only marks the source pulling): it waits for
// the NEXT piece or the end of the body. So a write of 8201 bytes reached the
// page as 8192, the 9-byte tail only with the following write. WebKit fixed
// this upstream (https://bugs.webkit.org/show_bug.cgi?id=322545, 319981@main:
// pull() calls feedStream()), in no WebKitGTK release yet. The non-byte
// source does feed the stream on pull, so turn the byte source off. The same
// change set removed the feature flag, so this does nothing on a WebKit that
// has the fix. The cost: a fetch body is not a byte stream, so
// res.body.getReader({ mode: "byob" }) throws (default readers, text(),
// arrayBuffer() etc. are unaffected; new ReadableStream({ type: "bytes" })
// still works).
static void DisableByteStreamFetchSource(WebKitSettings* settings) {
#if WEBKIT_CHECK_VERSION(2, 42, 0)
  WebKitFeatureList* features = webkit_settings_get_all_features();
  for (gsize i = 0; i < webkit_feature_list_get_length(features); ++i) {
    WebKitFeature* feature = webkit_feature_list_get(features, i);
    const char* id = webkit_feature_get_identifier(feature);
    if (id && std::strcmp(id, "ReadableByteStreamFetchSource") == 0) {
      webkit_settings_set_feature_enabled(settings, feature, FALSE);
      break;
    }
  }
  webkit_feature_list_unref(features);
#else
  (void)settings;
#endif
}

// WebRTC (RTCPeerConnection; docs/media-capture.md#webrtc). WebKitGTK leaves
// it off; laufey turns it on in a process whose launch file has
// "mediaCapture" (laufey_common::ProcessEnablesWebRtc), the apps that use the
// devices, and leaves it off elsewhere: it is a network path the page's CSP
// doesn't govern. It grants nothing: a peer connection reaches the microphone
// or camera only through getUserMedia, decided in on_permission_request. The
// property is WebKitGTK 2.38's, so it is looked up rather than called (an
// older WebKitGTK keeps working, without WebRTC), and it does nothing in a
// WebKitGTK built without WebRTC (ENABLE_WEB_RTC, USE_GSTREAMER_WEBRTC), as
// distributions build it. The host's own addresses stay out of ICE
// candidates as WebKit keeps them out, which WebKit does by default: host
// candidates are left out until the page has a capture grant
// (ICECandidateFiltering) and named by mDNS (WebRTCMDNSICECandidates). Each
// is set where the engine has it, so a changed default can't turn it off.
static void SetFeatureIfPresent(WebKitSettings* settings, const char* id,
                                gboolean enabled) {
#if WEBKIT_CHECK_VERSION(2, 42, 0)
  WebKitFeatureList* features = webkit_settings_get_all_features();
  for (gsize i = 0; i < webkit_feature_list_get_length(features); ++i) {
    WebKitFeature* feature = webkit_feature_list_get(features, i);
    const char* fid = webkit_feature_get_identifier(feature);
    if (fid && std::strcmp(fid, id) == 0) {
      webkit_settings_set_feature_enabled(settings, feature, enabled);
      break;
    }
  }
  webkit_feature_list_unref(features);
#else
  (void)settings;
  (void)id;
  (void)enabled;
#endif
}

static void EnableWebRtc(WebKitSettings* settings) {
  if (!laufey_common::ProcessEnablesWebRtc())
    return;
  if (!g_object_class_find_property(G_OBJECT_GET_CLASS(settings),
                                    "enable-webrtc"))
    return;
  g_object_set(settings, "enable-webrtc", TRUE, nullptr);
  SetFeatureIfPresent(settings, "ICECandidateFiltering", TRUE);
  SetFeatureIfPresent(settings, "WebRTCMDNSICECandidates", TRUE);
}

// Fired as a navigation progresses through its load states. We only care about
// WEBKIT_LOAD_FINISHED, which signals the document and subresources have loaded
// (and the web process has content to composite). The window_id is passed
// directly as user_data because this signal is on the WebKitWebView, not the
// toplevel registered with LaufeyIdForWidget.
// Hands `uri` to the OS browser (GIO), unless the open-external capture
// test hook records it instead (laufey_navigation_guard.h). The caller has
// already checked the URL (IsAllowedExternalLinkUrl). GTK thread.
static void LaufeyLaunchInBrowser(const char* uri) {
  if (!uri || laufey_common::ExternalOpenCapture::Instance().Capture(uri))
    return;
  g_app_info_launch_default_for_uri(uri, nullptr, nullptr);
}

// The navigation guard (API 48, laufey_navigation_guard.h). WebKitGTK's
// navigation policy decision says nothing of the frame it targets, and
// sub-frames are the page's CSP's business, so the guard decides on the
// main frame's response instead (webkit_response_policy_decision_is_main_
// frame_main_resource, WebKitGTK 2.40): a refused one is ignored, so nothing
// from it commits or runs (the engine has already sent its request), and an
// http(s) destination opens in the OS browser. With a will-navigate handler
// set, a navigation of a document with no child frames is decided at its
// navigation action instead (HoldNavigationAction). The response's URI is the
// final one, after any redirect. Older WebKitGTK falls back to stopping the
// main frame's load as it starts or redirects.
static bool GuardRefuses(uint32_t wid, const char* uri) {
  if (!uri)
    return false;
  laufey_common::NavigationDecision decision =
      laufey_common::NavigationGuard::Instance().Decide(wid, uri);
  if (decision == laufey_common::NavigationDecision::kAllow)
    return false;
  std::string refused(uri);
  laufey_common::LogGuardedNavigation(refused, decision);
  if (decision == laufey_common::NavigationDecision::kOpenInBrowser)
    LaufeyLaunchInBrowser(refused.c_str());
  return true;
}

#if WEBKIT_CHECK_VERSION(2, 40, 0)
static bool SaveSchemeResponseIfDownload(uint32_t wid,
                                         WebKitResponsePolicyDecision* decision,
                                         WebKitURIResponse* response,
                                         const char* uri);
#endif

// The origin of the document the window's top frame committed, or "" while
// a navigation is pending (CommittedOriginGate::AttributableOrigin; defined
// after the backend). GTK thread.
static std::string TopFrameAttributableOrigin(uint32_t window_id);

// getUserMedia (API 53, laufey_media_capture.h). WebKitGTK names neither
// the asking frame nor its origin (WebKitUserMediaPermissionRequest keeps
// none, through 2.52), so the top-level document's origin is the one
// checked; a sub-frame only gets this far when that document delegates
// the device to it (Permissions Policy, allow="microphone"), as WebKit
// enforces before asking. That origin is the one the top frame committed,
// never the web view's URI (which already names a pending navigation's
// target while the old document still runs and can still ask): a request
// made while a navigation is pending is refused. Screen capture is refused.
// Every other permission keeps WebKit's default (refused). The request is
// answered exactly once, on the GTK thread.
static gboolean on_permission_request(WebKitWebView* webview,
                                      WebKitPermissionRequest* request,
                                      gpointer user_data) {
  if (!WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(request))
    return FALSE;
  auto* media = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(request);
  uint32_t kinds = 0;
  if (webkit_user_media_permission_is_for_audio_device(media))
    kinds |= LAUFEY_MEDIA_CAPTURE_MICROPHONE;
  if (webkit_user_media_permission_is_for_video_device(media))
    kinds |= LAUFEY_MEDIA_CAPTURE_CAMERA;
#if WEBKIT_CHECK_VERSION(2, 34, 0)
  if (webkit_user_media_permission_is_for_display_device(media))
    kinds |= laufey_common::kMediaCaptureOther;
#endif
  uint32_t wid = static_cast<uint32_t>(GPOINTER_TO_UINT(user_data));
  std::string origin = TopFrameAttributableOrigin(wid);
  if (origin.empty()) {
    webkit_permission_request_deny(request);
    return TRUE;
  }
  g_object_ref(request);
  g_object_ref(webview);
  laufey_common::MediaCaptureRequests::Instance().Request(
      wid, origin, origin, kinds, [request, webview, wid, origin](bool allow) {
        struct Answer {
          WebKitPermissionRequest* request;
          WebKitWebView* webview;
          uint32_t wid;
          std::string origin;
          bool allow;
        };
        // Runs at once on the GTK thread, else is queued to it. A grant
        // stands only while the window's committed top-level document is
        // still of the origin the request was made for, with no navigation
        // pending.
        g_main_context_invoke_full(
            nullptr, G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
              auto* answer = static_cast<Answer*>(data);
              std::string current = laufey_common::kOpaqueOrigin;
              if (answer->allow) {
                std::string now = TopFrameAttributableOrigin(answer->wid);
                if (!now.empty())
                  current = now;
              }
              if (laufey_common::MediaCaptureGrantStands(
                      answer->allow, answer->origin, current))
                webkit_permission_request_allow(answer->request);
              else
                webkit_permission_request_deny(answer->request);
              return G_SOURCE_REMOVE;
            },
            new Answer{request, webview, wid, origin, allow},
            [](gpointer data) {
              auto* answer = static_cast<Answer*>(data);
              g_object_unref(answer->request);
              g_object_unref(answer->webview);
              delete answer;
            });
      });
  return TRUE;
}

#if WEBKIT_CHECK_VERSION(2, 40, 0)
// Will-navigate (API 56) at the navigation action. WebKit starts a top-level
// load as soon as its navigation action is used, and from then until the
// load commits or is cancelled the page's own loads fail (a fetch in flight:
// "Load failed"; a new one: "access control checks"). Holding the decision
// until the main frame's response, where WebKitGTK first says which frame a
// navigation targets, would leave a page whose navigation the embedder
// refuses without the loads it made meanwhile. So the navigation action is
// held instead, before anything starts, whenever it can only be the main
// frame's: WebKitGTK's navigation action names no frame, but a document with
// no child frames (`window.length` 0, read in an isolated world the page's
// scripts cannot shadow it in) has no sub-frame to navigate. Then the
// embedder is asked there and the guard decides there; the decision is
// recorded for the response (WillNavigateRequests::RecordDecided). A
// document with frames, a redirect, a reload or history navigation, a
// same-document one and the embedder's own load keep the response-time
// decision.

// The isolated script world the frame count is read in.
static constexpr char kFrameCountWorld[] = "laufey-will-navigate";
// How long the frame count may take (a page busy in a long script) before
// the navigation is left to its response instead.
static constexpr guint kFrameCountTimeoutMs = 1000;

struct HeldNavigationAction {
  WebKitPolicyDecision* decision;  // a reference
  uint32_t wid;
  std::string url;
  GCancellable* cancellable;  // a reference
  guint timeout_id;
};

// The embedder's answer for a navigation held at its action, on the GTK
// thread: REFUSE cancels it (nothing opens in the browser), DEFAULT lets the
// guard decide now, ALLOW loads it. A load that goes ahead is recorded, so
// its response is not asked again.
static void AnswerNavigationAction(WebKitPolicyDecision* decision, uint32_t wid,
                                   const std::string& url, uint32_t answer) {
  if (answer == LAUFEY_NAVIGATION_REFUSE ||
      (answer != LAUFEY_NAVIGATION_ALLOW && GuardRefuses(wid, url.c_str()))) {
    webkit_policy_decision_ignore(decision);
    return;
  }
  laufey_common::WillNavigateRequests::Instance().RecordDecided(wid, url,
                                                                answer);
  webkit_policy_decision_use(decision);
}

static gboolean OnFrameCountTimeout(gpointer data) {
  auto* held = static_cast<HeldNavigationAction*>(data);
  held->timeout_id = 0;
  g_cancellable_cancel(held->cancellable);
  return G_SOURCE_REMOVE;
}

static void OnFrameCount(GObject* source, GAsyncResult* result, gpointer data) {
  std::unique_ptr<HeldNavigationAction> held(
      static_cast<HeldNavigationAction*>(data));
  if (held->timeout_id != 0)
    g_source_remove(held->timeout_id);
  g_object_unref(held->cancellable);
  GError* error = nullptr;
  JSCValue* value = webkit_web_view_evaluate_javascript_finish(
      WEBKIT_WEB_VIEW(source), result, &error);
  bool main_frame =
      value && jsc_value_is_number(value) && jsc_value_to_double(value) == 0;
  if (value)
    g_object_unref(value);
  g_clear_error(&error);
  WebKitPolicyDecision* decision = held->decision;
  if (main_frame) {
    uint32_t wid = held->wid;
    std::string url = held->url;
    // WebKitGTK says neither how the navigation started nor which document
    // started it: kind OTHER, no initiator.
    auto start = laufey_common::WillNavigateRequests::Instance().Ask(
        wid, url, "", LAUFEY_NAVIGATION_KIND_OTHER,
        [decision, wid, url](uint32_t answer) {
          struct Answer {
            WebKitPolicyDecision* decision;
            uint32_t wid;
            std::string url;
            uint32_t answer;
          };
          g_main_context_invoke_full(
              nullptr, G_PRIORITY_DEFAULT,
              [](gpointer data) -> gboolean {
                auto* a = static_cast<Answer*>(data);
                AnswerNavigationAction(a->decision, a->wid, a->url, a->answer);
                return G_SOURCE_REMOVE;
              },
              new Answer{decision, wid, url, answer},
              [](gpointer data) {
                auto* a = static_cast<Answer*>(data);
                g_object_unref(a->decision);
                delete a;
              });
        });
    if (start == laufey_common::WillNavigateStart::kAsked)
      return;  // the reply owns the reference
  }
  // A document with frames (or no answer, or the handler cleared meanwhile):
  // the main frame's response decides, as without this.
  webkit_policy_decision_use(decision);
  g_object_unref(decision);
}

// Holds a navigation action to ask the embedder before the load starts, when
// it may be the main frame's (see above). False: decided as before.
static bool HoldNavigationAction(WebKitWebView* webview,
                                 WebKitPolicyDecision* decision, uint32_t wid) {
  auto& will = laufey_common::WillNavigateRequests::Instance();
  if (wid == 0 || !will.HandlerSet())
    return false;
  WebKitNavigationAction* action =
      webkit_navigation_policy_decision_get_navigation_action(
          WEBKIT_NAVIGATION_POLICY_DECISION(decision));
  if (!action || webkit_navigation_action_is_redirect(action))
    return false;
  switch (webkit_navigation_action_get_navigation_type(action)) {
    case WEBKIT_NAVIGATION_TYPE_BACK_FORWARD:
    case WEBKIT_NAVIGATION_TYPE_RELOAD:
    case WEBKIT_NAVIGATION_TYPE_FORM_RESUBMITTED:
      return false;
    default:
      break;
  }
  WebKitURIRequest* request = webkit_navigation_action_get_request(action);
  const char* uri = request ? webkit_uri_request_get_uri(request) : nullptr;
  if (!uri)
    return false;
  std::string url(uri);
  if (!laufey_common::WillNavigateReported(url) ||
      will.IsEmbedderNavigation(wid, url))
    return false;
  // A fragment of the current document is a same-document navigation (no
  // response follows; never reported).
  const char* current = webkit_web_view_get_uri(webview);
  if (current && url.find('#') != std::string::npos) {
    std::string here(current);
    if (url.substr(0, url.find('#')) == here.substr(0, here.find('#')))
      return false;
  }
  auto* held =
      new HeldNavigationAction{WEBKIT_POLICY_DECISION(g_object_ref(decision)),
                               wid, url, g_cancellable_new(), 0};
  held->timeout_id =
      g_timeout_add(kFrameCountTimeoutMs, OnFrameCountTimeout, held);
  webkit_web_view_evaluate_javascript(webview, "window.length", -1,
                                      kFrameCountWorld, nullptr,
                                      held->cancellable, OnFrameCount, held);
  return true;
}
#endif

static gboolean on_decide_policy(WebKitWebView* webview,
                                 WebKitPolicyDecision* decision,
                                 WebKitPolicyDecisionType type,
                                 gpointer user_data) {
#if WEBKIT_CHECK_VERSION(2, 40, 0)
  uint32_t wid = static_cast<uint32_t>(GPOINTER_TO_UINT(user_data));
  if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
    return HoldNavigationAction(webview, decision, wid) ? TRUE : FALSE;
  if (type != WEBKIT_POLICY_DECISION_TYPE_RESPONSE)
    return FALSE;
  auto* response_decision = WEBKIT_RESPONSE_POLICY_DECISION(decision);
  WebKitURIResponse* response =
      webkit_response_policy_decision_get_response(response_decision);
  const char* uri = response ? webkit_uri_response_get_uri(response) : nullptr;
  bool main_resource =
      wid != 0 && webkit_response_policy_decision_is_main_frame_main_resource(
                      response_decision);
  auto& will = laufey_common::WillNavigateRequests::Instance();
  // Decided at its navigation action (HoldNavigationAction): ALLOW skips the
  // guard, DEFAULT has the guard decide again (the same URL: it lets it
  // through again).
  uint32_t decided = LAUFEY_NAVIGATION_DEFAULT;
  bool decided_early =
      main_resource && uri && will.TakeDecided(wid, uri, &decided);
  // Will-navigate (API 56), where the guard decides: the main frame's
  // response, held (WebKit lets the decision come later) until the embedder
  // answers, when it was not decided at its navigation action (a document
  // with frames, a redirect, a history navigation). WebKitGTK says neither
  // how the navigation started nor which document started it: kind OTHER,
  // no initiator.
  if (main_resource && uri && !decided_early) {
    std::string url(uri);
    if (!will.TakeEmbedderNavigation(wid, url) && will.HandlerSet() &&
        laufey_common::WillNavigateReported(url)) {
      g_object_ref(decision);
      auto start = will.Ask(
          wid, url, "", LAUFEY_NAVIGATION_KIND_OTHER,
          [decision, wid, url](uint32_t answer) {
            struct Held {
              WebKitPolicyDecision* decision;
              uint32_t wid;
              std::string url;
              uint32_t answer;
            };
            g_main_context_invoke_full(
                nullptr, G_PRIORITY_DEFAULT,
                [](gpointer data) -> gboolean {
                  auto* held = static_cast<Held*>(data);
                  auto* rd = WEBKIT_RESPONSE_POLICY_DECISION(held->decision);
                  WebKitURIResponse* r =
                      webkit_response_policy_decision_get_response(rd);
                  bool ignore = false;
                  if (held->answer == LAUFEY_NAVIGATION_REFUSE)
                    ignore = true;
                  else if (held->answer == LAUFEY_NAVIGATION_DEFAULT)
                    ignore = GuardRefuses(held->wid, held->url.c_str());
                  if (!ignore && r &&
                      SaveSchemeResponseIfDownload(held->wid, rd, r,
                                                   held->url.c_str()))
                    ignore = true;
                  if (ignore)
                    webkit_policy_decision_ignore(held->decision);
                  else
                    webkit_policy_decision_use(held->decision);
                  return G_SOURCE_REMOVE;
                },
                new Held{decision, wid, url, answer},
                [](gpointer data) {
                  auto* held = static_cast<Held*>(data);
                  g_object_unref(held->decision);
                  delete held;
                });
          });
      if (start == laufey_common::WillNavigateStart::kAsked)
        return TRUE;
      g_object_unref(decision);
    }
  }
  if (main_resource && decided != LAUFEY_NAVIGATION_ALLOW &&
      GuardRefuses(wid, uri)) {
    webkit_policy_decision_ignore(decision);
    return TRUE;
  }
  // A download from the app's own scheme, in any frame (scheme_download.h).
  if (wid != 0 && uri &&
      SaveSchemeResponseIfDownload(wid, response_decision, response, uri)) {
    webkit_policy_decision_ignore(decision);
    return TRUE;
  }
  return FALSE;
#else
  (void)webview;
  (void)decision;
  (void)type;
  (void)user_data;
  return FALSE;
#endif
}

#if !WEBKIT_CHECK_VERSION(2, 40, 0)
static void GuardMainFrameLoad(WebKitWebView* webview, uint32_t wid) {
  if (GuardRefuses(wid, webkit_web_view_get_uri(webview)))
    webkit_web_view_stop_loading(webview);
}
#endif

// WebKitGTKBackend::OnMainFrameLoad (defined after the backend).
static void NoteMainFrameLoad(uint32_t window_id, WebKitLoadEvent event,
                              const char* uri);

static void on_load_changed(WebKitWebView* webview, WebKitLoadEvent load_event,
                            gpointer user_data) {
  uint32_t wid = static_cast<uint32_t>(GPOINTER_TO_UINT(user_data));
  if (wid == 0) {
    return;
  }
  // First: the bridge's committed origin follows the main frame's loads.
  NoteMainFrameLoad(wid, load_event, webkit_web_view_get_uri(webview));
#if !WEBKIT_CHECK_VERSION(2, 40, 0)
  if (load_event == WEBKIT_LOAD_STARTED ||
      load_event == WEBKIT_LOAD_REDIRECTED) {
    GuardMainFrameLoad(webview, wid);
    return;
  }
#else
  (void)webview;
#endif
  if (load_event == WEBKIT_LOAD_COMMITTED) {
    // The main frame committed another document (load-changed doesn't fire
    // for a same-document navigation): a microphone / camera request the old
    // document waits on is refused (laufey_media_capture.h), and a bridge
    // call it made is never answered into the new one.
    laufey_common::MediaCaptureRequests::Instance().ForgetDocument(wid);
    RuntimeLoader::GetInstance()->ForgetJsCallsOfDocument(wid);
    return;
  }
  if (load_event != WEBKIT_LOAD_FINISHED) {
    return;
  }
  RuntimeLoader::GetInstance()->DispatchPageLoadEvent(wid);
}

// Fired when the page requests a new webview (`target="_blank"` or
// `window.open()`). These never reach the Navigation API interceptor, so route
// http(s) destinations to the OS browser and create no new webview.
// `target="_blank"` / `window.open()`: no popup web view; an http(s)
// destination opens in the OS browser when a user action started the request
// (laufey_external_links.h). WebKitGTK's own popup blocker
// (javascript-can-open-windows-automatically, off by default) already drops
// most requests without one; the gesture check here covers the rest.
static WebKitWebView* on_create(WebKitWebView* /*webview*/,
                                WebKitNavigationAction* navigation_action,
                                gpointer /*user_data*/) {
  WebKitURIRequest* req =
      webkit_navigation_action_get_request(navigation_action);
  const char* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
  if (!uri)
    return nullptr;
  bool gesture = webkit_navigation_action_is_user_gesture(navigation_action);
  switch (DecideLaufeyPopup(uri, gesture)) {
    case LaufeyPopupDecision::kOpenInBrowser:
      LaufeyLaunchInBrowser(uri);
      break;
    case LaufeyPopupDecision::kBlockedNoGesture:
      std::cerr << "laufey: not opening " << uri
                << " in the browser: the page asked without a user gesture"
                << std::endl;
      break;
    case LaufeyPopupDecision::kIgnored:
      break;
  }
  return nullptr;
}

#if !LAUFEY_GTK4  // GTK 4: LaufeyWindowKey4
static gboolean on_key_event(GtkWidget* widget, GdkEventKey* event,
                             gpointer user_data) {
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0)
    return FALSE;
  // Keys typed into a child web view are its page's (API 58): never the
  // window's keyboard events. Its forwarded / unhandled keys reach the
  // embedder as the view's KEY events.
  if (GTK_IS_WINDOW(widget)) {
    GtkWidget* focus = gtk_window_get_focus(GTK_WINDOW(widget));
    if (laufey_child_webview_linux::OwnsWidget(focus)) {
      // A forwardKeys entry marked '!' goes before the window's
      // accelerators, which GtkWindow activates after this handler.
      return laufey_child_webview_linux::TakeKeyBeforeMenu(focus, event)
                 ? TRUE
                 : FALSE;
    }
  }

  int state =
      (event->type == GDK_KEY_PRESS) ? LAUFEY_KEY_PRESSED : LAUFEY_KEY_RELEASED;
  std::string key = keyboard::GdkKeyvalToKey(event->keyval);
  std::string code = keyboard::GdkKeycodeToCode(event->hardware_keycode);
  uint32_t modifiers = keyboard::GdkModifiersToLaufey(event->state);

  RuntimeLoader::GetInstance()->DispatchKeyboardEvent(
      wid, state, key.c_str(), code.c_str(), modifiers, false);

  return FALSE;
}
#endif

// ============================================================================
// WebKitGTK Backend
// ============================================================================

class WebKitGTKBackend : public LaufeyBackend {
 public:
  WebKitGTKBackend();
  ~WebKitGTKBackend() override;

  void CreateWindow(uint32_t window_id, int width, int height) override;
  void CreateWindowEx(uint32_t window_id, int width, int height,
                      uint32_t flags) override;
  bool CreateChildWindow(uint32_t window_id, uint32_t parent_window_id,
                         int width, int height, uint32_t flags) override;
  void CloseWindow(uint32_t window_id) override;

  void Navigate(uint32_t window_id, const std::string& url) override;
  void OpenExternalURL(const std::string& url) override;
  void SetTitle(uint32_t window_id, const std::string& title) override;
  void ExecuteJs(uint32_t window_id, const std::string& script,
                 laufey_js_result_fn callback, void* callback_data) override;
  void Quit() override;
  void SetWindowSize(uint32_t window_id, int width, int height) override;
  void GetWindowSize(uint32_t window_id, int* width, int* height) override;
  void GetWindowOuterSize(uint32_t window_id, int* width, int* height) override;
  double GetWindowScaleFactor(uint32_t window_id) override;
  void SetWindowPosition(uint32_t window_id, int x, int y) override;
  // Drag and drop, file dialogs, rich clipboard (API >= 39).
  void SetFileDropHandler(laufey_file_drop_fn handler,
                          void* user_data) override {
    laufey_common::SetFileDropHandler(handler, user_data);
  }
  bool TestTriggerFileDrop(uint32_t window_id, int phase, double x, double y,
                           const char* const* paths, size_t count) override {
    // The OS path dispatches on the GTK thread; so does the hook.
    bool delivered = false;
    gtk_invoke_sync([&] {
      delivered = laufey_common::TestTriggerFileDrop(window_id, phase, x, y,
                                                     paths, count);
    });
    return delivered;
  }
  void StartFileDrag(uint32_t window_id, const char* const* paths, size_t count,
                     const uint8_t* icon_png, size_t icon_len,
                     laufey_drag_result_fn callback, void* user_data) override;
  uint32_t ShowFileDialog(uint32_t window_id,
                          const laufey_file_dialog_options_t* options,
                          laufey_file_dialog_result_fn callback,
                          void* user_data) override;
  uint32_t ShowMessageDialog(uint32_t window_id,
                             const laufey_message_dialog_options_t* options,
                             laufey_message_dialog_result_fn callback,
                             void* user_data) override;
  bool CancelFileDialog(uint32_t dialog_id) override {
    return laufey_common::CancelFileDialogLinux(dialog_id);
  }
  bool TestFileDialogRespond(int action, const char* path) override {
    return laufey_common::TestFileDialogRespondLinux(action, path);
  }
  uint32_t ClipboardCapabilities() override {
    return laufey_common::ClipboardCapabilitiesLinux(/*gtk_has_windows=*/true);
  }
  char* ReadClipboardHtml() override {
    return laufey_common::ClipboardReadHtmlLinux();
  }
  bool WriteClipboardHtml(const std::string& html,
                          const char* text_or_null) override {
    return laufey_common::ClipboardWriteHtmlLinux(html, text_or_null);
  }
  uint8_t* ReadClipboardImage(size_t* len_out) override {
    return laufey_common::ClipboardReadImageLinux(len_out);
  }
  bool WriteClipboardImage(const uint8_t* png, size_t len) override {
    return laufey_common::ClipboardWriteImageLinux(png, len);
  }
  char* ReadClipboardFormats() override {
    return laufey_common::ClipboardReadFormatsLinux();
  }
  void SetClipboardChangeHandler(laufey_clipboard_change_fn handler,
                                 void* user_data) override {
    laufey_common::SetClipboardChangeHandler(handler, user_data);
  }

  // Global shortcuts, launch at login, DevTools (API >= 40). The X11 /
  // portal shortcut platform is installed on first use.
  static void EnsureShortcuts() {
    static std::once_flag once;
    std::call_once(once, [] {
      laufey_common::InstallShortcutPlatform(
          laufey_common::CreateShortcutPlatformLinux());
    });
  }
  uint32_t SystemCapabilities() override {
    EnsureShortcuts();
    uint32_t caps =
        laufey_common::ShortcutCapabilities() | LAUFEY_SYSTEM_CAP_DEVTOOLS;
    if (laufey_common::GetLaunchAtLogin() != LAUFEY_LOGIN_ITEM_NOT_SUPPORTED)
      caps |= LAUFEY_SYSTEM_CAP_LAUNCH_AT_LOGIN;
    return caps;
  }
  void SetShortcutHandler(laufey_shortcut_fn handler,
                          void* user_data) override {
    laufey_common::SetShortcutHandler(handler, user_data);
  }
  void RegisterShortcut(const char* accelerator,
                        laufey_shortcut_result_fn callback,
                        void* user_data) override {
    EnsureShortcuts();
    laufey_common::RegisterShortcut(accelerator, callback, user_data);
  }
  bool UnregisterShortcut(const char* accelerator) override {
    return laufey_common::UnregisterShortcut(accelerator);
  }
  void UnregisterAllShortcuts() override {
    laufey_common::UnregisterAllShortcuts();
  }
  char* ListShortcuts() override {
    return laufey_common::ListShortcuts();
  }
  char* PlatformFeatures() override {
    return laufey_common::PlatformFeaturesJsonForAbi();
  }
  char* CanonicalizeAccelerator(const char* accelerator) override {
    return laufey_common::CanonicalizeAccelerator(accelerator);
  }
  bool TestTriggerShortcut(const char* accelerator) override {
    return laufey_common::TestTriggerShortcut(accelerator);
  }
  int GetLaunchAtLogin() override {
    return laufey_common::GetLaunchAtLogin();
  }
  int SetLaunchAtLogin(bool enabled, std::string* error) override {
    return laufey_common::SetLaunchAtLogin(enabled, error);
  }
  void CloseDevTools(uint32_t window_id) override;
  bool IsDevToolsOpen(uint32_t window_id) override;
  bool IsDevToolsEnabled(uint32_t window_id) override;

  // Window state, constraints and screens (API >= 38). No title bar styles:
  // GTK has no API for them (see docs/window-management.md), so those keep
  // the base class's "false". The only backdrop is the compositor's blur.
  uint32_t WindowCapabilities() override;
  // Passkeys: security keys through libwebauthn (passkey_linux.cc).
  // The page WebAuthn provider hook (API 63; webauthn_bridge_linux.h).
  void SetWebAuthnProvider(laufey_webauthn_provider_fn handler, void* user_data,
                           uint32_t flags) override {
    laufey_webauthn_gtk::SetProvider(handler, user_data, flags);
  }
  int32_t WebAuthnProviderRespond(uint64_t id, const char* json) override {
    return laufey_webauthn_gtk::Respond(id, json);
  }
  // The autofill hook (API 67; autofill_bridge_linux.h).
  uint32_t AutofillCapabilities() override {
    return laufey_autofill_gtk::Capabilities();
  }
  void SetAutofillHandler(laufey_autofill_fn handler,
                          void* user_data) override {
    laufey_autofill_gtk::SetHandler(handler, user_data);
  }
  int32_t AutofillRespond(uint64_t id, const char* json) override {
    return laufey_autofill_gtk::Respond(id, json);
  }
  // FedCM, the browser role (API 68; fedcm_bridge_linux.h).
  uint32_t FedcmCapabilities() override {
    return laufey_fedcm_gtk::Capabilities();
  }
  void SetFedcmHandler(laufey_fedcm_handler_fn handler,
                       void* user_data) override {
    laufey_fedcm_gtk::SetHandler(handler, user_data);
  }
  int32_t FedcmRespond(uint64_t id, const char* json) override {
    return laufey_fedcm_gtk::Respond(id, json);
  }

  uint32_t PasskeyCapabilities() override {
    return laufey_common::PasskeyCapabilitiesLinux();
  }
  void PasskeyRequest(uint32_t window_id, uint32_t kind,
                      const char* options_json,
                      laufey_passkey_result_fn callback,
                      void* user_data) override;
  // KWin's blur (LAUFEY_BACKDROP_BLUR, and ACRYLIC as the same blur) where
  // the compositor offers it; see laufey_window_blur.h.
  bool SetWindowTitleVisibility(uint32_t window_id, int visibility) override;
  bool SetWindowBackdrop(uint32_t window_id, int backdrop,
                         int material) override;
  void SetWindowState(uint32_t window_id, int action) override;
  uint32_t GetWindowState(uint32_t window_id) override;
  void SetWindowStateHandler(laufey_window_state_fn handler,
                             void* user_data) override {
    laufey_common::SetWindowStateHandler(handler, user_data);
  }
  void SetWindowSizeConstraints(uint32_t window_id, int min_width,
                                int min_height, int max_width,
                                int max_height) override;
  void GetWindowSizeConstraints(uint32_t window_id, int* min_width,
                                int* min_height, int* max_width,
                                int* max_height) override;
  size_t GetScreens(laufey_screen_t* out, size_t capacity) override;
  int64_t GetWindowScreen(uint32_t window_id) override;
  size_t GetWindowZOrder(uint32_t* out, size_t capacity) override;
  bool GetPointerState(laufey_pointer_state_t* out) override;
  // Every realized window as laufey_common::NativeWindow (its XID), and the
  // GDK scale (X pixels per GDK unit). Empty off X11. GTK thread.
  std::vector<laufey_common::NativeWindow> NativeX11Windows(int* scale);
  void SetDisplayChangedHandler(laufey_display_changed_fn handler,
                                void* user_data) override;
  bool GetWindowNormalBounds(uint32_t window_id, int* x, int* y, int* width,
                             int* height) override;
  void SetQuitOnLastWindowClosed(bool quit) override {
    laufey_common::SetQuitOnLastWindowClosed(quit);
  }
  void GetWindowPosition(uint32_t window_id, int* x, int* y) override;
  void GetWindowInnerPosition(uint32_t window_id, int* x, int* y) override;
  void SetResizable(uint32_t window_id, bool resizable) override;
  bool IsResizable(uint32_t window_id) override;
  void SetAlwaysOnTop(uint32_t window_id, bool always_on_top) override;
  bool IsAlwaysOnTop(uint32_t window_id) override;
  void SetWindowOpacity(uint32_t window_id, double opacity) override;
  double GetWindowOpacity(uint32_t window_id) override;
  void SetClickPassthrough(uint32_t window_id, bool enabled) override;
  bool IsClickPassthrough(uint32_t window_id) override;
  // Overlay windows (API 50; overlay_linux.cc).
  uint32_t OverlayCapabilities() override;
  void SetInputRegion(uint32_t window_id,
                      const laufey_common::InputRegion& region) override;
  bool SetSkipTaskbar(uint32_t window_id, bool skip) override;
  bool SetVisibleOnAllWorkspaces(uint32_t window_id, bool visible,
                                 bool full_screen) override;
  bool SetWindowLevel(uint32_t window_id, int32_t level) override;
  void SetTrayEventHandler(uint32_t tray_id, laufey_tray_event_fn handler,
                           void* user_data) override {
    laufey_common::SetTrayEventHandlerLinux(tray_id, handler, user_data);
  }
  uint32_t TrayCapabilities() override {
    return laufey_common::TrayCapabilitiesLinux();
  }
  bool PopUpTrayMenu(uint32_t /*tray_id*/) override {
    return false;
  }
  bool IsVisible(uint32_t window_id) override;
  void Show(uint32_t window_id) override;
  void Hide(uint32_t window_id) override;
  void Focus(uint32_t window_id) override;
  bool PostUiTask(void (*task)(void*), void* data) override;
  void SetSecondInstanceHandler(laufey_second_instance_fn handler,
                                void* user_data) override {
    laufey_common::SetSecondInstanceHandler(handler, user_data);
  }

  void InvokeJsCallback(uint32_t window_id, uint64_t callback_id,
                        laufey::ValuePtr args) override;
  void ReleaseJsCallback(uint32_t window_id, uint64_t callback_id) override;
  void RespondToJsCall(uint32_t window_id, uint64_t call_id,
                       laufey::ValuePtr result,
                       laufey::ValuePtr error) override;

  void Run() override;
  void FlushWebStorage() override;

  void RegisterSchemeHandler(const std::string& scheme) override;

  void SetApplicationMenu(uint32_t window_id, laufey_value_t* menu_template,
                          const laufey_backend_api_t* api,
                          laufey_menu_click_fn on_click,
                          void* on_click_data) override;

  void ShowContextMenu(uint32_t window_id, int x, int y,
                       laufey_value_t* menu_template,
                       const laufey_backend_api_t* api,
                       laufey_menu_click_fn on_click,
                       void* on_click_data) override;

  void OpenDevTools(uint32_t window_id) override;

  void PrintToPdf(uint32_t window_id, laufey_pdf_result_fn callback,
                  void* callback_data) override;
  // The print job itself, on GTK's "Print to File" printer `printer` (found
  // by PrintToPdf). GTK thread.
  void PrintToPdfOn(uint32_t window_id, const std::string& printer,
                    laufey_pdf_result_fn callback, void* callback_data);

  int ShowDialog(uint32_t window_id, int dialog_type, const std::string& title,
                 const std::string& message, const std::string& default_value,
                 char** out_input_value) override;

  char* ReadClipboardText() override {
    return laufey_common::ClipboardReadTextLinux();
  }
  void WriteClipboardText(const std::string& text) override {
    laufey_common::ClipboardWriteTextLinux(text);
  }

  void BounceDock(int type) override;
  void SetDockBadge(const char* badge_or_null) override;
  // The launcher's progress, where a dock reads LauncherEntry.
  void SetDockProgress(double progress, int state) override {
    laufey_common::SetDockProgress(progress, state);
  }

  uint32_t CreateTrayIcon() override;
  void DestroyTrayIcon(uint32_t tray_id) override;
  void SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                   size_t len) override;
  void SetTrayTooltip(uint32_t tray_id, const char* tooltip_or_null) override;
  void SetTrayMenu(uint32_t tray_id, laufey_value_t* menu_template,
                   const laufey_backend_api_t* api,
                   laufey_menu_click_fn on_click, void* on_click_data) override;
  void SetTrayClickHandler(uint32_t tray_id, laufey_tray_click_fn handler,
                           void* user_data) override;

  uint32_t ShowNotification(laufey_value_t* options,
                            const laufey_backend_api_t* api,
                            laufey_notification_event_fn on_event,
                            void* user_data) override;
  void CloseNotification(uint32_t notification_id) override;

  // Granted when a notification server is on the session bus; no prompt.
  void QueryPermission(int kind, laufey_permission_callback_fn cb,
                       void* user_data) override {
    laufey_common::QueryNotificationPermission(kind, cb, user_data);
  }
  void RequestPermission(int kind, laufey_permission_callback_fn cb,
                         void* user_data) override {
    laufey_common::RequestNotificationPermission(kind, cb, user_data);
  }

  // Notifications and menus (API >= 41): backend-common.
  uint32_t NotificationCapabilities() override {
    return laufey_common::NotificationCapabilities();
  }
  void SetNotificationResponseHandler(laufey_notification_response_fn handler,
                                      void* user_data) override {
    laufey_common::SetNotificationResponseHandler(handler, user_data);
  }
  void ListScheduledNotifications(laufey_notification_list_fn cb,
                                  void* user_data) override {
    laufey_common::ListScheduledNotifications(cb, user_data);
  }
  void CancelNotification(const char* tag) override {
    laufey_common::CancelNotification(tag);
  }
  bool TestNotificationRespond(const char* tag,
                               const char* action_id) override {
    return laufey_common::TestNotificationRespond(tag, action_id);
  }
  uint32_t MenuCapabilities() override {
#if LAUFEY_GTK4
    // GTK 4's menus are GMenuModels, which carry no tooltip and no
    // destructive style, and GTK 4 draws no icon beside a label
    // (menu_gtk4_linux.cc).
    return LAUFEY_MENU_CAP_APP_MENU | LAUFEY_MENU_CAP_ACCELERATORS |
           LAUFEY_MENU_CAP_CONTEXT_MENU | LAUFEY_MENU_CAP_CONTEXT_CLOSED |
           LAUFEY_MENU_CAP_SNAPSHOT;
#else
    return LAUFEY_MENU_CAP_APP_MENU | LAUFEY_MENU_CAP_ACCELERATORS |
           LAUFEY_MENU_CAP_CONTEXT_MENU | LAUFEY_MENU_CAP_CONTEXT_CLOSED |
           LAUFEY_MENU_CAP_ICONS | LAUFEY_MENU_CAP_TOOLTIPS |
           LAUFEY_MENU_CAP_DESTRUCTIVE | LAUFEY_MENU_CAP_SNAPSHOT;
#endif
  }
  // menu_snapshot (API 59): the window's GtkMenuBar as it is now.
  std::string MenuSnapshot(int32_t kind, uint32_t id) override;
  void ShowContextMenuEx(uint32_t window_id, int x, int y,
                         laufey_value_t* menu_template,
                         const laufey_backend_api_t* api,
                         laufey_menu_click_fn on_click, void* on_click_data,
                         laufey_menu_closed_fn on_closed,
                         void* on_closed_data) override;
  bool TestDismissContextMenu() override {
    return laufey_common::DismissOpenContextMenu();
  }
  bool TestTriggerMenuAccelerator(uint32_t window_id,
                                  const char* accelerator) override;
  // Child web views (API 58): child_webview_linux.cc, on the GTK thread.
  uint32_t WebViewCapabilities() override {
    return laufey_child_webview_linux::Capabilities();
  }
  uint32_t CreateWebView(uint32_t window_id, const std::string& options_json,
                         laufey_webview_event_fn on_event, void* user_data,
                         int32_t* status_out) override;
  bool WebViewSetBounds(uint32_t webview_id, double x, double y, double width,
                        double height) override;
  bool WebViewSetVisible(uint32_t webview_id, bool visible) override;
  int32_t WebViewNavigate(uint32_t webview_id, const std::string& url) override;
  bool WebViewCommand(uint32_t webview_id, int32_t command) override;
  std::string WebViewState(uint32_t webview_id) override;
  void WebViewEvaluate(uint32_t webview_id, const std::string& script,
                       laufey_webview_eval_fn callback,
                       void* user_data) override;
  void WebViewCapture(uint32_t webview_id, int32_t format, int32_t quality,
                      double scale, laufey_webview_capture_fn callback,
                      void* user_data) override;
  bool WebViewClose(uint32_t webview_id) override;
  bool WebViewSetForwardKeys(uint32_t webview_id,
                             const std::vector<std::string>& keys) override;
  int32_t WebViewDownloadControl(uint32_t webview_id, uint32_t download_id,
                                 int32_t action,
                                 const std::string& path) override;
  int32_t WebViewPermissionRespond(uint32_t webview_id, uint32_t request_id,
                                   bool allow) override;
  void WebViewClearData(const laufey_common::WebViewClearRequest& request,
                        laufey_webview_clear_data_fn done,
                        void* user_data) override;
  uint32_t WebViewContentRuleActions() override {
    return laufey_child_webview_linux::ContentRuleActions();
  }
  bool WebViewContentRulesUseMatcher() override {
    return false;
  }
  void WebViewContentRulesInstall(
      const std::string& identifier,
      std::shared_ptr<const laufey_common::ContentRuleList> list,
      const std::string& json,
      std::shared_ptr<laufey_common::ContentRulesAnswer> answer) override;
  void WebViewContentRulesRemove(
      const std::string& identifier,
      std::shared_ptr<laufey_common::ContentRulesAnswer> answer) override;
  void WebViewContentRulesApply() override {
    gtk_invoke_sync([] { laufey_child_webview_linux::ApplyContentRules(); });
  }
  bool WebViewRestack(uint32_t window_id,
                      const std::vector<uint32_t>& bottom_to_top) override;
  int32_t WebViewOpenDevTools(uint32_t webview_id) override;
  bool WebViewPrint(uint32_t webview_id) override;
  uint32_t WebViewCapabilitiesEx() override {
    return laufey_child_webview_linux::CapabilitiesEx();
  }
  int32_t WebViewLoadFile(uint32_t webview_id, const std::string& file_url,
                          const std::string& read_access_url) override;
  int32_t WebViewGetSecurityInfo(uint32_t webview_id,
                                 laufey_webview_eval_fn callback,
                                 void* user_data) override;
  int32_t WebViewCertErrorRespond(uint32_t webview_id, uint64_t request_id,
                                  bool allow) override;
  int32_t WebViewTerminateProcess(uint32_t webview_id) override;
  int32_t WebViewGetProcessInfo(uint32_t webview_id,
                                laufey_webview_eval_fn callback,
                                void* user_data) override;
  int32_t WebViewSetPrivacyPolicy(
      const std::string& partition,
      const laufey_common::WebViewPrivacyPolicy& policy,
      laufey_webview_eval_fn callback, void* user_data) override;
  int32_t WebViewSetInspectable(uint32_t webview_id, bool inspectable) override;
  int32_t WebViewIsInspectable(uint32_t webview_id) override;
  int32_t WebViewPrintToPdf(uint32_t webview_id,
                            const laufey_common::WebViewPdfOptions& opts,
                            laufey_webview_capture_fn callback,
                            void* user_data) override;
  int32_t WebViewSetMuted(uint32_t webview_id, bool muted) override;
  int32_t WebViewIsMuted(uint32_t webview_id) override;
  int32_t WebViewGetMediaState(uint32_t webview_id,
                               laufey_webview_eval_fn callback,
                               void* user_data) override;
  int32_t WebViewSetSuspended(uint32_t webview_id, bool suspended,
                              laufey_webview_eval_fn callback,
                              void* user_data) override;
  int32_t WebViewIsSuspended(uint32_t webview_id) override;
  int32_t WebViewCaptureEx(uint32_t webview_id,
                           const laufey_common::WebViewCaptureOptions& opts,
                           laufey_webview_capture_fn callback,
                           void* user_data) override;
  int32_t WebViewListCookies(const std::string& partition,
                             const std::string& domain,
                             laufey_webview_eval_fn callback,
                             void* user_data) override;
  int32_t WebViewDeleteCookie(
      const std::string& partition,
      const laufey_common::WebViewDeleteCookieRequest& req,
      laufey_webview_eval_fn callback, void* user_data) override;
  int32_t WebViewSetNowPlaying(
      uint32_t webview_id,
      const laufey_common::WebViewNowPlayingFields& meta) override;
  void ShowWindowInactive(uint32_t window_id) override;
  bool IsAppActive() override;
  void SetAppActivationHandler(laufey_app_activation_fn handler,
                               void* user_data) override;
  int32_t WindowDownloadUrl(uint32_t window_id, const std::string& url,
                            const std::string& options_json) override;
  int32_t WebViewDownloadUrl(uint32_t webview_id, const std::string& url,
                             const std::string& options_json) override;
  bool GetAccessibilitySettings(char** json_out) override;
  void SetAccessibilityHandler(laufey_accessibility_fn handler,
                               void* user_data) override;
  // Recomputes app-active state across all top-level windows (GTK thread).
  void UpdateAppActiveOnGtkThread();

  void HandleJsMessage(uint32_t window_id, const char* json);
  // The window's committed top-level origin, "" while a navigation is
  // pending or for an unknown window (TopFrameAttributableOrigin).
  std::string AttributableOrigin(uint32_t window_id);
  // The window's top frame started / committed / ended a load: the bridge's
  // committed origin (CommittedOriginGate). `uri` is the web view's URI.
  void OnMainFrameLoad(uint32_t window_id, WebKitLoadEvent event,
                       const char* uri);

  // Drops the state of a window GTK destroyed on its own (the user closed it:
  // delete-event fell through to GTK's default handler). CloseWindow() drops
  // the state itself and never reaches this. GTK thread.
  void ForgetDestroyedWindow(uint32_t window_id);

 private:
  LinuxWindowState* GetWindow(uint32_t window_id);
  bool CreateWindowInternal(uint32_t window_id, uint32_t parent_window_id,
                            int width, int height, uint32_t flags);

  std::map<uint32_t, LinuxWindowState> windows_;
  std::mutex windows_mutex_;

  std::mutex app_active_mutex_;
  laufey_app_activation_fn app_active_handler_ = nullptr;
  void* app_active_user_data_ = nullptr;
  int last_app_active_ = -1;

  // Set once the first web view exists; a RegisterSchemeHandler after that
  // point breaks the (cross-backend) ordering contract and warns.
  std::atomic<bool> any_web_view_created_{false};
};

// Static instance pointer for GTK callbacks
static WebKitGTKBackend* g_gtk_backend = nullptr;

static void NoteMainFrameLoad(uint32_t window_id, WebKitLoadEvent event,
                              const char* uri) {
  if (g_gtk_backend)
    g_gtk_backend->OnMainFrameLoad(window_id, event, uri);
}

static std::string TopFrameAttributableOrigin(uint32_t window_id) {
  return g_gtk_backend ? g_gtk_backend->AttributableOrigin(window_id)
                       : std::string();
}

// GtkWidget → window_id mapping for script message routing
static std::map<WebKitUserContentManager*, uint32_t>
    g_content_manager_to_laufey_id;

// A random 128-bit token, as hex: the proof that a bridge message comes from
// the window's top frame.
//
// WebKitGTK's script-message-received signal names no frame, and the message
// handler object (window.webkit.messageHandlers.laufey) exists in every frame
// of the page, cross-origin iframes included, although the bridge script is
// injected into the top frame only. So the top frame's bridge script holds a
// per-window token in its closure, captured at document start before any page
// script runs, and sends it with every call; a message without the window's
// token is dropped. No other frame can read the closure.
//
// Nor does the signal name the sending document. Its origin is the one the
// top frame committed (recorded at WEBKIT_LOAD_COMMITTED, never the web
// view's URI, which already names a navigation's target while the old
// document still runs), and the bridge script reports its own document's
// origin, captured at document start: a call is accepted only when the two
// are equal and no navigation is pending (laufey_committed_origin.h).
static std::string NewBridgeToken() {
  unsigned char bytes[16];
  size_t got = 0;
  while (got < sizeof(bytes)) {
    ssize_t n = getrandom(bytes + got, sizeof(bytes) - got, 0);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    got += static_cast<size_t>(n);
  }
  if (got < sizeof(bytes)) {
    // getrandom is missing (a pre-3.17 kernel): read the device instead.
    FILE* f = std::fopen("/dev/urandom", "rb");
    got = f ? std::fread(bytes, 1, sizeof(bytes), f) : 0;
    if (f)
      std::fclose(f);
    if (got != sizeof(bytes)) {
      std::cerr << "laufey: no random source for the bridge token; the bridge "
                   "is disabled"
                << std::endl;
      return std::string();
    }
  }
  static const char kHex[] = "0123456789abcdef";
  std::string token;
  for (unsigned char b : bytes) {
    token.push_back(kHex[b >> 4]);
    token.push_back(kHex[b & 0xF]);
  }
  return token;
}

// WebKitGTK 6.0 hands the handler the message's JSCValue itself; 4.1 a
// WebKitJavascriptResult holding it.
#if LAUFEY_GTK4
static void on_script_message(WebKitUserContentManager* manager,
                              JSCValue* value, gpointer user_data) {
#else
static void on_script_message(WebKitUserContentManager* manager,
                              WebKitJavascriptResult* js_result,
                              gpointer user_data) {
#endif
  auto it = g_content_manager_to_laufey_id.find(manager);
  uint32_t wid = (it != g_content_manager_to_laufey_id.end()) ? it->second : 0;

#if !LAUFEY_GTK4
  JSCValue* value = webkit_javascript_result_get_js_value(js_result);
#endif
  if (jsc_value_is_string(value)) {
    gchar* str = jsc_value_to_string(value);
    if (g_gtk_backend) {
      g_gtk_backend->HandleJsMessage(wid, str);
    }
    g_free(str);
  }
}

// "destroy" fires only after the widget is already being torn down -- too
// late to veto anything, so it's just final cleanup. The close-requested
// dispatch (and any veto) happens earlier, from "delete-event" below.
//
// A window CloseWindow() closes is unregistered (and its state dropped) before
// gtk_widget_destroy, so `wid` is 0 here for it -- which also keeps this
// handler from taking windows_mutex_, which CloseWindow holds while it
// destroys. A window the user closed still has its id: its state goes here,
// or every later call naming it would reach the destroyed widgets.
static void LaufeyUnregisterScriptHandler(WebKitUserContentManager* manager) {
#if LAUFEY_GTK4
  webkit_user_content_manager_unregister_script_message_handler(
      manager, "laufey", nullptr);
#else
  webkit_user_content_manager_unregister_script_message_handler(manager,
                                                                "laufey");
#endif
}

static void on_window_destroy(GtkWidget* widget, gpointer user_data) {
  // A passkey request anchored to this window ends with it (`cancelled`).
  laufey_common::PasskeyWindowClosing(widget);
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid > 0) {
    // Its child web views close with it (each fires CLOSED), while their
    // widgets still exist.
    laufey_child_webview_linux::CloseAllForWindow(wid);
    // Lock order windows_mutex_ -> g_widget_mutex: the two are taken one
    // after the other here, never nested.
    if (g_gtk_backend)
      g_gtk_backend->ForgetDestroyedWindow(wid);
    UnregisterWidget(widget);
    laufey_common::ForgetWindow(wid);
    // A microphone / camera request it waits on is refused.
    laufey_common::MediaCaptureRequests::Instance().ForgetWindow(wid);
    laufey_common::WillNavigateRequests::Instance().ForgetWindow(wid);
  }
  // If no more windows, quit -- unless the app keeps running without one
  // (set_quit_on_last_window_closed(false)); quit() ends it anyway.
  {
    std::lock_guard<std::mutex> lock(g_widget_mutex);
    if (g_widget_to_laufey_id.empty() &&
        laufey_common::ShouldEndLoopAfterLastWindow()) {
      LaufeyMainQuit();
    }
  }
}

// "delete-event" fires when the user requests a close (e.g. clicks the
// titlebar close button) and, unlike "destroy", can veto it: returning TRUE
// blocks GTK's default handler from calling gtk_widget_destroy. A registered
// handler always defers (returns TRUE here); no handler falls through to
// the unchanged default flow (proceeds to destroy, which fires
// on_window_destroy above).
// GTK 3's "delete-event" / GTK 4's "close-request": TRUE keeps the window.
#if LAUFEY_GTK4
static gboolean on_window_delete_event(GtkWidget* widget, gpointer user_data) {
#else
static gboolean on_window_delete_event(GtkWidget* widget, GdkEvent* event,
                                       gpointer user_data) {
#endif
  uint32_t wid = LaufeyIdForWidget(widget);
  if (wid == 0) {
    return FALSE;
  }
  bool proceed = RuntimeLoader::GetInstance()->DispatchCloseRequestedEvent(wid);
  return proceed ? FALSE : TRUE;
}

// --- Downloads --------------------------------------------------------------
// A webview has no download UI of its own: when a page triggers one (an
// `<a download>` click, a `Content-Disposition: attachment` response, a blob
// export) the host decides where the bytes go (docs/downloads.md). The
// download policy decides whether to ask at all (laufey_downloads.h: the
// app's origins only, a few prompts a window at a time); the backend's save
// dialog (one file dialog at a time: the portal's, or GTK's) decides where;
// dismissing it cancels the download.

static WebKitGTKBackend* g_gtk_backend_for_downloads = nullptr;

// The download's URI before and after redirects (either may be null).
static void DownloadUris(WebKitDownload* download, const char** original,
                         const char** final_uri) {
  WebKitURIRequest* request = webkit_download_get_request(download);
  *original = request ? webkit_uri_request_get_uri(request) : nullptr;
  WebKitURIResponse* response = webkit_download_get_response(download);
  *final_uri = response ? webkit_uri_response_get_uri(response) : nullptr;
  if (!*final_uri)
    *final_uri = *original;
}

// decide-destination, handled asynchronously (WebKitGTK 2.40+: returning
// TRUE without a destination holds the download until one is set or it is
// cancelled).
static gboolean on_download_decide_destination(WebKitDownload* download,
                                               const gchar* suggested_filename,
                                               gpointer /*user_data*/) {
  WebKitWebView* view = webkit_download_get_web_view(download);
  uint32_t wid = view ? LaufeyIdForWidget(GTK_WIDGET(view)) : 0;
  const char* original = nullptr;
  const char* final_uri = nullptr;
  DownloadUris(download, &original, &final_uri);
  laufey_common::DownloadPolicy& policy =
      laufey_common::DownloadPolicy::Instance();
  laufey_common::DownloadDecision decision =
      laufey_common::DownloadDecision::kForeignOrigin;
  std::string url = final_uri ? final_uri : "";
  if (wid == 0 || !g_gtk_backend_for_downloads || !final_uri) {
    // No laufey window (or nothing to check): refuse.
  } else if (original && !policy.OriginAllowed(wid, original, "")) {
    url = original;
  } else {
    decision = policy.Decide(wid, url, "");
  }
  if (decision != laufey_common::DownloadDecision::kAsk) {
    laufey_common::LogRefusedDownload(url, decision);
    webkit_download_cancel(download);
    return TRUE;
  }

#if !WEBKIT_CHECK_VERSION(2, 40, 0)
  // An older WebKitGTK can't wait for the dialog's answer: refuse rather
  // than save unasked.
  std::cerr << "laufey: not downloading " << url
            << ": needs WebKitGTK 2.40 or later to ask where" << std::endl;
  webkit_download_cancel(download);
  return TRUE;
#endif

  g_object_ref(download);
  WebKitGTKBackend* backend = g_gtk_backend_for_downloads;
  laufey_common::AskDownloadDestination(
      suggested_filename ? suggested_filename : "",
      [backend, wid](const laufey_file_dialog_options_t* options,
                     laufey_file_dialog_result_fn callback, void* user_data) {
        return backend->ShowFileDialog(wid, options, callback, user_data);
      },
      [download](std::string path) {
        laufey_common::GtkRunAsync([download, path] {
          if (path.empty()) {
            webkit_download_cancel(download);
          } else {
            webkit_download_set_destination(download, path.c_str());
            // The dialog asked before replacing a file; WebKit refuses to
            // replace one unless told.
            webkit_download_set_allow_overwrite(download, TRUE);
          }
          g_object_unref(download);
        });
      });
  return TRUE;
}

static laufey_common::DownloadDialogShow GtkDownloadDialog(uint32_t wid) {
  WebKitGTKBackend* backend = g_gtk_backend_for_downloads;
  if (!backend)
    return nullptr;
  return
      [backend, wid](const laufey_file_dialog_options_t* options,
                     laufey_file_dialog_result_fn callback, void* user_data) {
        return backend->ShowFileDialog(wid, options, callback, user_data);
      };
}

static void GtkPost(std::function<void()> fn) {
  laufey_common::GtkRunAsync(std::move(fn));
}

static std::string FlatRequestHeaders(WebKitURIRequest* request) {
  std::vector<std::pair<std::string, std::string>> headers;
  SoupMessageHeaders* soup =
      request ? webkit_uri_request_get_http_headers(request) : nullptr;
  if (soup) {
    SoupMessageHeadersIter it;
    soup_message_headers_iter_init(&it, soup);
    const char* name;
    const char* value;
    while (soup_message_headers_iter_next(&it, &name, &value))
      headers.emplace_back(name, value);
  }
  return LaufeyFlattenHeaders(headers);
}

#if WEBKIT_CHECK_VERSION(2, 40, 0)
// A response from the app's own scheme that is a download (an attachment,
// or a type the view can't show) never gets saved by WebKit
// (scheme_download.h): when `uri` is one, save it here and return true (the
// caller ignores the navigation).
static bool SaveSchemeResponseIfDownload(uint32_t wid,
                                         WebKitResponsePolicyDecision* decision,
                                         WebKitURIResponse* response,
                                         const char* uri) {
  std::string url(uri);
  if (!laufey_common::IsAppSchemeUrl(url))
    return false;
  // The headers as the app's handler sent them; WebKit's copy of a scheme
  // response may not carry them.
  laufey_common::SchemeResponseNotes::Note note;
  bool noted = laufey_common::SchemeResponseNotes::Instance().Find(url, &note);
  std::string disposition = note.disposition;
  if (!noted) {
    SoupMessageHeaders* headers =
        webkit_uri_response_get_http_headers(response);
    const char* value =
        headers ? soup_message_headers_get_one(headers, "Content-Disposition")
                : nullptr;
    if (value)
      disposition = value;
  }
  if (!laufey_common::IsAttachmentDisposition(disposition) &&
      webkit_response_policy_decision_is_mime_type_supported(decision))
    return false;
  WebKitURIRequest* request =
      webkit_response_policy_decision_get_request(decision);
  std::string method = note.method;
  std::string flat = note.flat_request_headers;
  if (!noted) {
    const char* m =
        request ? webkit_uri_request_get_http_method(request) : nullptr;
    method = m ? m : "GET";
    flat = FlatRequestHeaders(request);
  }
  const char* engine_name =
      webkit_uri_response_get_suggested_filename(response);
  laufey_webview::StartSchemeDownload(
      wid, url, "", method, flat,
      laufey_common::SchemeDownloadName(url, disposition,
                                        engine_name ? engine_name : ""),
      GtkDownloadDialog(wid), GtkPost);
  return true;
}
#endif

// "download-started" of the WebKitWebContext (4.1) or the
// WebKitNetworkSession (6.0).
static void on_download_started(gpointer /*context_or_session*/,
                                WebKitDownload* download,
                                gpointer /*user_data*/) {
  // A download link to the app's own scheme: WebKit's download of it never
  // starts (scheme_download.h), so laufey saves it.
  WebKitURIRequest* request = webkit_download_get_request(download);
  const char* uri = request ? webkit_uri_request_get_uri(request) : nullptr;
  if (uri && laufey_common::IsAppSchemeUrl(uri)) {
    WebKitWebView* view = webkit_download_get_web_view(download);
    uint32_t wid = view ? LaufeyIdForWidget(GTK_WIDGET(view)) : 0;
    std::string url(uri);
    const char* method = webkit_uri_request_get_http_method(request);
    std::string flat = FlatRequestHeaders(request);
    webkit_download_cancel(download);
    laufey_webview::StartSchemeDownload(wid, url, "", method ? method : "GET",
                                        flat, "", GtkDownloadDialog(wid),
                                        GtkPost);
    return;
  }
  // The destination is set from this download's `decide-destination`
  // (which carries the suggested filename); without a handler WebKitGTK
  // would save it into the Downloads folder unasked.
  g_signal_connect(download, "decide-destination",
                   G_CALLBACK(on_download_decide_destination), nullptr);
}

WebKitGTKBackend::WebKitGTKBackend() {
  g_gtk_backend = this;
  g_gtk_backend_for_downloads = this;
  // "allowPopups": "window": a popup's view finds its new window's overlay.
  laufey_child_webview_linux::SetOverlayLookup(
      [this](uint32_t window_id) -> GtkWidget* {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        LinuxWindowState* state = GetWindow(window_id);
        return state ? state->overlay : nullptr;
      });
}

WebKitGTKBackend::~WebKitGTKBackend() {
  std::lock_guard<std::mutex> lock(windows_mutex_);
  for (auto& [wid, state] : windows_) {
    LaufeyUnregisterScriptHandler(state.content_manager);
    g_content_manager_to_laufey_id.erase(state.content_manager);
    UnregisterWidget(state.window);
  }
  windows_.clear();
  g_gtk_backend = nullptr;
}

void WebKitGTKBackend::ForgetDestroyedWindow(uint32_t window_id) {
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    LaufeyUnregisterScriptHandler(state->content_manager);
    g_content_manager_to_laufey_id.erase(state->content_manager);
    windows_.erase(window_id);
    laufey_common::LinuxForgetOverlayWindow(window_id);
  }
  UpdateAppActiveOnGtkThread();
}

static void on_window_app_active(GObject* /*window*/, GParamSpec*, gpointer) {
  if (g_gtk_backend)
    g_gtk_backend->UpdateAppActiveOnGtkThread();
}

LinuxWindowState* WebKitGTKBackend::GetWindow(uint32_t window_id) {
  auto it = windows_.find(window_id);
  return it != windows_.end() ? &it->second : nullptr;
}

static gboolean on_script_dialog(WebKitWebView* webview,
                                 WebKitScriptDialog* dialog,
                                 gpointer user_data) {
  WebKitScriptDialogType type = webkit_script_dialog_get_dialog_type(dialog);
  const gchar* message = webkit_script_dialog_get_message(dialog);

  GtkWidget* toplevel = laufey_gtk::ToplevelOf(GTK_WIDGET(webview));
  GtkWindow* parent =
      toplevel && GTK_IS_WINDOW(toplevel) ? GTK_WINDOW(toplevel) : nullptr;

  if (type == WEBKIT_SCRIPT_DIALOG_ALERT) {
    GtkWidget* dlg =
        gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
                               GTK_BUTTONS_OK, "%s", message);
    laufey_common::RunGtkDialog(dlg);
    laufey_gtk::DestroyWindow(dlg);
    webkit_script_dialog_confirm_set_confirmed(dialog, TRUE);
    return TRUE;
  }

  if (type == WEBKIT_SCRIPT_DIALOG_CONFIRM) {
    GtkWidget* dlg =
        gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                               GTK_BUTTONS_OK_CANCEL, "%s", message);
    gint result = laufey_common::RunGtkDialog(dlg);
    laufey_gtk::DestroyWindow(dlg);
    webkit_script_dialog_confirm_set_confirmed(dialog,
                                               result == GTK_RESPONSE_OK);
    return TRUE;
  }

  if (type == WEBKIT_SCRIPT_DIALOG_PROMPT) {
    GtkWidget* dlg =
        gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                               GTK_BUTTONS_OK_CANCEL, "%s", message);
    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* entry = gtk_entry_new();
    const gchar* default_text =
        webkit_script_dialog_prompt_get_default_text(dialog);
    if (default_text) {
      laufey_gtk::SetEntryText(entry, default_text);
    }
    laufey_gtk::BoxAdd(content, entry);
    gtk_widget_set_visible(entry, TRUE);
    gint result = laufey_common::RunGtkDialog(dlg);
    if (result == GTK_RESPONSE_OK) {
      webkit_script_dialog_prompt_set_text(dialog,
                                           laufey_gtk::EntryText(entry));
    }
    webkit_script_dialog_confirm_set_confirmed(dialog,
                                               result == GTK_RESPONSE_OK);
    laufey_gtk::DestroyWindow(dlg);
    return TRUE;
  }

  return FALSE;
}

// --- System dark-mode (prefers-color-scheme) sync ---------------------------
// WebKitGTK derives the CSS `prefers-color-scheme` media feature from the GTK
// `gtk-application-prefer-dark-theme` setting. Plain GTK apps default to light,
// so pages never observe the user's system preference (issue #21). Mirror the
// xdg-desktop-portal `org.freedesktop.appearance` color-scheme into that GTK
// setting and keep it live via the portal's SettingChanged signal.
static void apply_color_scheme(guint32 scheme) {
  // 0 = no preference, 1 = prefer dark, 2 = prefer light.
  GtkSettings* settings = gtk_settings_get_default();
  if (settings) {
    g_object_set(settings, "gtk-application-prefer-dark-theme",
                 scheme == 1 ? TRUE : FALSE, nullptr);
  }
}

static void on_portal_setting_changed(GDBusConnection* /*conn*/,
                                      const gchar* /*sender*/,
                                      const gchar* /*object_path*/,
                                      const gchar* /*interface*/,
                                      const gchar* /*signal*/,
                                      GVariant* parameters, gpointer /*data*/) {
  const gchar* ns = nullptr;
  const gchar* key = nullptr;
  GVariant* value = nullptr;
  g_variant_get(parameters, "(&s&sv)", &ns, &key, &value);
  if (ns && key && g_strcmp0(ns, "org.freedesktop.appearance") == 0 &&
      g_strcmp0(key, "color-scheme") == 0 && value &&
      g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)) {
    apply_color_scheme(g_variant_get_uint32(value));
  }
  if (value) {
    g_variant_unref(value);
  }
}

static void init_dark_theme_sync() {
  GError* error = nullptr;
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
  if (!bus) {
    if (error) {
      g_error_free(error);
    }
    return;
  }

  // Initial read of the current color-scheme. Returns (v); the value may be
  // wrapped one or more times in a variant depending on the portal backend.
  GVariant* reply = g_dbus_connection_call_sync(
      bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.Settings", "Read",
      g_variant_new("(ss)", "org.freedesktop.appearance", "color-scheme"),
      G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &error);
  if (reply) {
    GVariant* cur = nullptr;
    g_variant_get(reply, "(v)", &cur);
    while (cur && g_variant_is_of_type(cur, G_VARIANT_TYPE_VARIANT)) {
      GVariant* next = g_variant_get_variant(cur);
      g_variant_unref(cur);
      cur = next;
    }
    if (cur && g_variant_is_of_type(cur, G_VARIANT_TYPE_UINT32)) {
      apply_color_scheme(g_variant_get_uint32(cur));
    }
    if (cur) {
      g_variant_unref(cur);
    }
    g_variant_unref(reply);
  } else if (error) {
    // Portal unavailable (e.g. no xdg-desktop-portal); leave GTK default.
    g_error_free(error);
  }

  // Live updates. `bus` is intentionally kept alive for the process lifetime so
  // the subscription stays active.
  g_dbus_connection_signal_subscribe(
      bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Settings",
      "SettingChanged", "/org/freedesktop/portal/desktop", nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE, on_portal_setting_changed, nullptr, nullptr);
}

// --- Backdrop: KWin's blur (laufey_window_blur.h) ---
//
// The blur shows only through what the window leaves transparent: while it
// is on, the window paints no background of its own (app-paintable) and the
// web view's background is clear, so the page's own transparent regions show
// the blurred desktop. On X11 that needs the window's RGBA visual, chosen
// before it is realized: only a window created with
// LAUFEY_WINDOW_FLAG_TRANSPARENT can show it there. GTK thread throughout.

static const char kTransparentKey[] = "laufey-transparent";
static const char kBlurWantedKey[] = "laufey-blur";
static const char kBlurProxyKey[] = "laufey-blur-proxy";

static bool LaufeyIsX11Display(GdkDisplay* display) {
  return display &&
         g_strcmp0(G_OBJECT_TYPE_NAME(display), "GdkX11Display") == 0;
}

// Whether the compositor of `display` blurs behind windows now.
static bool LaufeyBlurAvailable(GdkDisplay* display) {
#ifdef GDK_WINDOWING_WAYLAND
  if (display && GDK_IS_WAYLAND_DISPLAY(display))
    return laufey_common::KwinBlurWaylandAvailable(
        gdk_wayland_display_get_wl_display(display));
#endif
#ifdef GDK_WINDOWING_X11
  if (display && LaufeyIsX11Display(display))
    return laufey_common::KwinBlurX11Available();
#endif
  (void)display;
  return false;
}

// Asks the compositor to blur behind `window` (on) or to stop. A window
// that has no surface yet (unrealized, or unmapped on Wayland) counts as
// done: "map" applies the blur it wants.
static bool LaufeyApplyBlur(GtkWidget* window, bool on) {
  LaufeyGdkSurface* gw = laufey_gtk::SurfaceOf(window);
  if (!gw)
    return true;
#if LAUFEY_GTK4
  GdkDisplay* display = gdk_surface_get_display(gw);
#else
  GdkDisplay* display = gdk_window_get_display(gw);
#endif
#ifdef GDK_WINDOWING_WAYLAND
  if (GDK_IS_WAYLAND_DISPLAY(display)) {
    auto* proxy = static_cast<wl_proxy*>(
        g_object_get_data(G_OBJECT(window), kBlurProxyKey));
#if LAUFEY_GTK4
    wl_surface* surface = gdk_wayland_surface_get_wl_surface(gw);
#else
    wl_surface* surface = gdk_wayland_window_get_wl_surface(gw);
#endif
    bool ok = true;
    if (surface) {
      ok = laufey_common::KwinBlurWaylandSet(
          gdk_wayland_display_get_wl_display(display), surface, &proxy, on);
    } else {
      laufey_common::KwinBlurWaylandForget(&proxy);
    }
    g_object_set_data(G_OBJECT(window), kBlurProxyKey, proxy);
    return ok;
  }
#endif
#ifdef GDK_WINDOWING_X11
  if (LaufeyIsX11Display(display)) {
    return laufey_common::KwinBlurX11Set(
#if LAUFEY_GTK4
        static_cast<uint32_t>(laufey_common::X11ToplevelXid(window)), on);
#else
        static_cast<uint32_t>(gdk_x11_window_get_xid(gw)), on);
#endif
  }
#endif
  (void)display;
  return !on;
}

static void on_window_map_blur(GtkWidget* window, gpointer) {
  if (!g_object_get_data(G_OBJECT(window), kBlurWantedKey))
    return;
  LaufeyApplyBlur(window, true);
  // The blur applies with the surface's next commit.
  gtk_widget_queue_draw(window);
}

static void on_window_unmap_blur(GtkWidget* window, gpointer) {
  auto* proxy = static_cast<wl_proxy*>(
      g_object_get_data(G_OBJECT(window), kBlurProxyKey));
  if (!proxy)
    return;
  laufey_common::KwinBlurWaylandForget(&proxy);
  g_object_set_data(G_OBJECT(window), kBlurProxyKey, nullptr);
}

// The window paints its own background again (unless it was created
// transparent), and so does the web view.
// Whether the window paints no background of its own, so what the page
// leaves transparent shows the desktop. GTK 3: app-paintable. GTK 4 has no
// such switch (and every window has an alpha channel): a style class whose
// rule takes the theme's window background away.
static void LaufeySetWindowClear(GtkWidget* window, bool clear) {
#if LAUFEY_GTK4
  static bool installed = false;
  if (!installed) {
    installed = true;
    GtkCssProvider* provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(
        provider,
        "window.laufey-clear { background-color: transparent;"
        " background-image: none; }",
        -1);
    gtk_style_context_add_provider_for_display(
        gtk_widget_get_display(window), GTK_STYLE_PROVIDER(provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
  }
  if (clear)
    gtk_widget_add_css_class(window, "laufey-clear");
  else
    gtk_widget_remove_css_class(window, "laufey-clear");
#else
  gtk_widget_set_app_paintable(window, clear ? TRUE : FALSE);
#endif
}

static void LaufeyRestoreOpaque(GtkWidget* window, WebKitWebView* webview) {
  if (g_object_get_data(G_OBJECT(window), kTransparentKey))
    return;
  LaufeySetWindowClear(window, false);
  GdkRGBA white = {1.0, 1.0, 1.0, 1.0};
  webkit_web_view_set_background_color(webview, &white);
}

void WebKitGTKBackend::CreateWindow(uint32_t window_id, int width, int height) {
  CreateWindowEx(window_id, width, height, 0);
}

void WebKitGTKBackend::CreateWindowEx(uint32_t window_id, int width, int height,
                                      uint32_t flags) {
  CreateWindowInternal(window_id, 0, width, height, flags);
}

bool WebKitGTKBackend::CreateChildWindow(uint32_t window_id,
                                         uint32_t parent_window_id, int width,
                                         int height, uint32_t flags) {
  if (parent_window_id == 0 || parent_window_id == window_id)
    return false;
  return CreateWindowInternal(window_id, parent_window_id, width, height,
                              flags);
}

bool WebKitGTKBackend::CreateWindowInternal(uint32_t window_id,
                                            uint32_t parent_window_id,
                                            int width, int height,
                                            uint32_t flags) {
  bool created = false;
  gtk_invoke_sync([&] {
    static std::once_flag dark_theme_once;
    std::call_once(dark_theme_once, init_dark_theme_sync);

    GtkWidget* parent_window = nullptr;
    if (parent_window_id != 0) {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* parent = GetWindow(parent_window_id);
      if (!parent || !parent->window)
        return;
      parent_window = parent->window;
    }

#if LAUFEY_GTK4
    GtkWidget* window = gtk_window_new();
#else
    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
#endif
    if (parent_window) {
      // Attach above parent (X11 WM_TRANSIENT_FOR / Wayland xdg_toplevel
      // set_parent) and close cleanly when the parent is destroyed.
      gtk_window_set_transient_for(GTK_WINDOW(window),
                                   GTK_WINDOW(parent_window));
      gtk_window_set_destroy_with_parent(GTK_WINDOW(window), TRUE);
    }
    if (flags & LAUFEY_WINDOW_FLAG_OVERLAY) {
      // A wlr-layer-shell overlay surface where the compositor has one (API
      // 50); an ordinary window elsewhere. Before the window is realized.
      laufey_common::LayerShellInitOverlay(
          window, (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) != 0);
    }
    if (flags & LAUFEY_WINDOW_FLAG_FRAMELESS) {
      gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
      laufey_common::LinuxWatchFramelessDecorations(window);
    }
    bool transparent = (flags & LAUFEY_WINDOW_FLAG_TRANSPARENT) != 0;
    if (transparent) {
      // Give the toplevel an RGBA visual (must be set before realization) so
      // the compositor blends the window's alpha. Requires a compositing WM.
      // (GTK 4 gives every toplevel one.)
#if !LAUFEY_GTK4
      GdkScreen* screen = gtk_widget_get_screen(window);
      GdkVisual* rgba = gdk_screen_get_rgba_visual(screen);
      if (rgba) {
        gtk_widget_set_visual(window, rgba);
      }
#endif
      LaufeySetWindowClear(window, true);
      g_object_set_data(G_OBJECT(window), kTransparentKey, GINT_TO_POINTER(1));
    }
    // A blur set while the window is unmapped is applied when it maps; GTK
    // destroys a Wayland window's surface (and its blur) when it unmaps.
    g_signal_connect_after(window, "map", G_CALLBACK(on_window_map_blur),
                           nullptr);
    g_signal_connect(window, "unmap", G_CALLBACK(on_window_unmap_blur),
                     nullptr);
    if (flags & LAUFEY_WINDOW_FLAG_NO_ACTIVATE) {
      // Treat as a utility/panel window: out of taskbar & pager, and don't
      // grab focus when shown (the GTK equivalent of a non-activating panel).
#if LAUFEY_GTK4
      // GTK 4 has no window type or focus-on-map hints: on X11 the same is
      // asked of the window manager once the window has its X window
      // (nothing on Wayland, where GTK 3's hints did nothing either).
      g_signal_connect_after(window, "realize",
                             G_CALLBACK(+[](GtkWidget* w, gpointer) {
                               laufey_common::X11SetUtilityWindow(w);
                             }),
                             nullptr);
      laufey_common::X11SetSkipTaskbar(window, true);
#else
      gtk_window_set_type_hint(GTK_WINDOW(window),
                               GDK_WINDOW_TYPE_HINT_UTILITY);
      gtk_window_set_skip_taskbar_hint(GTK_WINDOW(window), TRUE);
      gtk_window_set_skip_pager_hint(GTK_WINDOW(window), TRUE);
      gtk_window_set_focus_on_map(GTK_WINDOW(window), FALSE);
#endif
    }
    gtk_window_set_default_size(GTK_WINDOW(window), width, height);
    g_signal_connect(window, "destroy", G_CALLBACK(on_window_destroy), nullptr);
    g_signal_connect(window, "notify::is-active",
                     G_CALLBACK(on_window_app_active), nullptr);
#if LAUFEY_GTK4
    // The input and geometry handlers are connected once the content box
    // exists (LaufeyWatchWindow4, below).
    g_signal_connect(window, "close-request",
                     G_CALLBACK(on_window_delete_event), nullptr);
    g_signal_connect_after(window, "realize",
                           G_CALLBACK(on_window_realize_size_hints), nullptr);
    // LAUFEY_APP_ICON, on X11 (main_linux.cc). After GTK maps the window
    // too: it sets the icon of its own (none) as it realizes one.
    g_signal_connect_after(window, "map",
                           G_CALLBACK(+[](GtkWidget* w, gpointer) {
                             laufey_common::X11ApplyDefaultIcon(w);
                           }),
                           nullptr);
#else
    g_signal_connect(window, "delete-event", G_CALLBACK(on_window_delete_event),
                     nullptr);
    g_signal_connect(window, "key-press-event", G_CALLBACK(on_key_event),
                     nullptr);
    g_signal_connect(window, "key-release-event", G_CALLBACK(on_key_event),
                     nullptr);
    g_signal_connect(window, "button-press-event", G_CALLBACK(on_button_event),
                     nullptr);
    g_signal_connect(window, "button-release-event",
                     G_CALLBACK(on_button_event), nullptr);
    gtk_widget_add_events(window, GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK |
                                      GDK_SMOOTH_SCROLL_MASK |
                                      GDK_ENTER_NOTIFY_MASK |
                                      GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(window, "motion-notify-event", G_CALLBACK(on_motion_event),
                     nullptr);
    g_signal_connect(window, "scroll-event", G_CALLBACK(on_scroll_event),
                     nullptr);
    g_signal_connect(window, "enter-notify-event",
                     G_CALLBACK(on_enter_notify_event), nullptr);
    g_signal_connect(window, "leave-notify-event",
                     G_CALLBACK(on_leave_notify_event), nullptr);
    g_signal_connect(window, "focus-in-event", G_CALLBACK(on_focus_in_event),
                     nullptr);
    g_signal_connect(window, "focus-out-event", G_CALLBACK(on_focus_out_event),
                     nullptr);
    g_signal_connect(window, "window-state-event",
                     G_CALLBACK(on_window_state_event), nullptr);
    // The size constraints' hints depend on the decorations: set again once
    // they are known, and whenever they change with the window's state.
    g_signal_connect_after(window, "realize",
                           G_CALLBACK(on_window_realize_size_hints), nullptr);
    g_signal_connect(window, "window-state-event",
                     G_CALLBACK(on_window_state_size_hints), nullptr);
    g_signal_connect(window, "configure-event", G_CALLBACK(on_configure_event),
                     nullptr);
#endif

    RegisterWidget(window, window_id);

    WebKitUserContentManager* content_manager =
        webkit_user_content_manager_new();
    g_signal_connect(content_manager, "script-message-received::laufey",
                     G_CALLBACK(on_script_message), nullptr);
#if LAUFEY_GTK4
    webkit_user_content_manager_register_script_message_handler(
        content_manager, "laufey", nullptr);
#else
    webkit_user_content_manager_register_script_message_handler(content_manager,
                                                                "laufey");
#endif
    g_content_manager_to_laufey_id[content_manager] = window_id;

#if LAUFEY_GTK4
    WebKitWebView* webview = WEBKIT_WEB_VIEW(
        g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", LaufeyWebContext(),
                     "network-session", LaufeyNetworkSession(),
                     "user-content-manager", content_manager, nullptr));
#else
    WebKitWebView* webview = WEBKIT_WEB_VIEW(
        g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", LaufeyWebContext(),
                     "user-content-manager", content_manager, nullptr));
#endif
    any_web_view_created_.store(true);
    // WebAuthn for the window's top frame (webauthn_bridge_linux.h).
    laufey_webauthn_gtk::Attach(webview, content_manager, window_id, 0);
    // The autofill hook (API 67; autofill_bridge_linux.h): no partition.
    laufey_autofill_gtk::Attach(webview, content_manager, window_id, 0,
                                nullptr);
    // FedCM, the browser role (API 68; fedcm_bridge_linux.h): no partition.
    laufey_fedcm_gtk::Attach(webview, content_manager, window_id, 0, nullptr);

    g_signal_connect(webview, "script-dialog", G_CALLBACK(on_script_dialog),
                     nullptr);
    g_signal_connect(webview, "load-changed", G_CALLBACK(on_load_changed),
                     GUINT_TO_POINTER(window_id));
    g_signal_connect(webview, "create", G_CALLBACK(on_create), nullptr);
    g_signal_connect(webview, "decide-policy", G_CALLBACK(on_decide_policy),
                     GUINT_TO_POINTER(window_id));
    g_signal_connect(webview, "permission-request",
                     G_CALLBACK(on_permission_request),
                     GUINT_TO_POINTER(window_id));
#if LAUFEY_GTK4
    WatchFileDrags4(GTK_WIDGET(webview), window_id);
#else
    g_signal_connect(webview, "drag-motion", G_CALLBACK(on_file_drag_motion),
                     GUINT_TO_POINTER(window_id));
    g_signal_connect(webview, "drag-data-received",
                     G_CALLBACK(on_file_drag_data_received),
                     GUINT_TO_POINTER(window_id));
    g_signal_connect(webview, "drag-leave", G_CALLBACK(on_file_drag_leave),
                     GUINT_TO_POINTER(window_id));
    g_signal_connect(webview, "drag-drop", G_CALLBACK(on_file_drag_drop),
                     GUINT_TO_POINTER(window_id));
#endif

    // Downloads get the platform save dialog (see on_download_started). The
    // bridge is installed once per WebKit context; every window shares the
    // default context, and connecting per window would stack one handler —
    // and one dialog per download — per window.
    static std::once_flag download_bridge_once;
    std::call_once(download_bridge_once, [webview] {
#if LAUFEY_GTK4
      (void)webview;
      g_signal_connect(LaufeyNetworkSession(), "download-started",
                       G_CALLBACK(on_download_started), nullptr);
#else
      g_signal_connect(webkit_web_view_get_context(webview), "download-started",
                       G_CALLBACK(on_download_started), nullptr);
#endif
    });

    WebKitSettings* wk_settings = webkit_web_view_get_settings(webview);
    // DevTools (API 40): the inspector, its context-menu item and its
    // shortcut exist only with developer extras on, which follows
    // LAUFEY_INSPECTABLE / "inspectable" (default on).
    webkit_settings_set_enable_developer_extras(
        wk_settings, laufey_common::LaunchInspectable() ? TRUE : FALSE);
    TrackInspector(webview);
    DisableByteStreamFetchSource(wk_settings);
    // getUserMedia exists (WebKitGTK leaves it off); who may capture is
    // on_permission_request's decision, refused by default. The e2e battery's
    // stand-in devices only under the test hook.
    webkit_settings_set_enable_media_stream(wk_settings, TRUE);
    if (laufey_common::MockCaptureDevicesForTests())
      webkit_settings_set_enable_mock_capture_devices(wk_settings, TRUE);
    EnableWebRtc(wk_settings);

    if (transparent) {
      // Let the page's own alpha show through the webview (any region the
      // document leaves transparent composites against the desktop).
      GdkRGBA clear = {0.0, 0.0, 0.0, 0.0};
      webkit_web_view_set_background_color(webview, &clear);
    }

    // The top frame's bridge script captures the handler, JSON.stringify and
    // the window's token before any page script runs; every call carries the
    // token, and HandleJsMessage drops a message without it (a sub-frame's).
    std::string bridge_token = NewBridgeToken();
    std::string initScript = BuildInitScript(
        RuntimeLoader::GetInstance()->GetJsNamespace(),
        "__laufeyPost(__laufeyStringify({\n"
        "            token: __laufeyToken,\n"
        "            origin: __laufeyOrigin,\n"
        "            callId: callId,\n"
        "            method: path.join('.'),\n"
        "            args: processedArgs\n"
        "          }));",
        "  const __laufeyHandler = window.webkit.messageHandlers.laufey;\n"
        "  const __laufeyPost = "
        "__laufeyHandler.postMessage.bind(__laufeyHandler);\n"
        "  const __laufeyStringify = JSON.stringify;\n"
        "  const __laufeyToken = '" +
            bridge_token +
            "';\n"
            // The document's own origin, read before any page script runs
            // (HandleJsMessage compares it with the committed one).
            "  const __laufeyOrigin = String(self.origin);\n",
        RuntimeLoader::GetInstance()->BridgeGuardJs());
    // Inject the bridge into the top frame only. Cross-origin/sub frames must
    // not inherit it; otherwise embedded content could invoke bindings running
    // with the host process's permissions. Matches the macOS/iOS
    // forMainFrameOnly:YES behavior. The handler object itself is visible to
    // every frame, which is what the token is for.
    WebKitUserScript* script = webkit_user_script_new(
        initScript.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
    webkit_user_content_manager_add_script(content_manager, script);
    webkit_user_script_unref(script);

    // Its natural size is its minimum: a page's content height (the web
    // view's natural height) never grows a non-resizable window.
    GtkWidget* vbox =
        static_cast<GtkWidget*>(laufey_common::LinuxNewContentBox());
    laufey_gtk::SetWindowChild(window, vbox);
    // The page is the overlay's main child (its size request is the page's);
    // child web views (API 58) are overlay children above it.
    GtkWidget* overlay = gtk_overlay_new();
#if LAUFEY_GTK4
    gtk_overlay_set_child(GTK_OVERLAY(overlay), GTK_WIDGET(webview));
    g_object_set_data(G_OBJECT(window), kPageViewKey, webview);
    LaufeyWatchWindow4(window, vbox);
#else
    gtk_container_add(GTK_CONTAINER(overlay), GTK_WIDGET(webview));
#endif
    laufey_gtk::BoxAppend(vbox, overlay, true);

    LinuxWindowState state;
    state.window_id = window_id;
    state.window = window;
    state.vbox = vbox;
    state.overlay = overlay;
    state.menu_bar = nullptr;
    state.webview = webview;
    state.content_manager = content_manager;
    state.bridge_token = bridge_token;

    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      windows_[window_id] = state;
    }

    // A hidden window is created but not mapped; the embedder reveals it later
    // (typically from a page-load handler) so the empty initial frame is never
    // shown. The load state machine still advances while unmapped, so the
    // page-load event fires regardless.
    if (!(flags & LAUFEY_WINDOW_FLAG_HIDDEN)) {
      laufey_gtk::ShowAll(window);
    }
    created = true;
  });
  return created;
}

void WebKitGTKBackend::CloseWindow(uint32_t window_id) {
  gtk_invoke_sync([&] {
    // Its child web views close first (each fires CLOSED), outside the lock.
    laufey_child_webview_linux::CloseAllForWindow(window_id);
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      LaufeyUnregisterScriptHandler(state->content_manager);
      g_content_manager_to_laufey_id.erase(state->content_manager);
      UnregisterWidget(state->window);
      laufey_common::ForgetWindow(window_id);
      laufey_gtk::DestroyWindow(state->window);
      windows_.erase(window_id);
    }
  });
}

// --- Child web views (API 58) ---

uint32_t WebKitGTKBackend::CreateWebView(uint32_t window_id,
                                         const std::string& options_json,
                                         laufey_webview_event_fn on_event,
                                         void* user_data, int32_t* status_out) {
  laufey_common::WebViewOptions options;
  std::string error;
  int32_t status =
      laufey_common::ParseWebViewOptions(options_json, &options, &error);
  // "downloads": "app" / "permissions": "app" (API 59) are refused where the
  // engine can't hand them to the app.
  if (status == LAUFEY_WEBVIEW_OK) {
    status = laufey_common::CheckWebViewOptionsSupported(
        options, WebViewCapabilities(), &error);
  }
  if (status != LAUFEY_WEBVIEW_OK) {
    *status_out = status;
    return 0;
  }
  uint32_t id = 0;
  int32_t result = LAUFEY_WEBVIEW_NO_WINDOW;
  bool ran = gtk_invoke_sync([&] {
    GtkWidget* overlay = nullptr;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (LinuxWindowState* state = GetWindow(window_id))
        overlay = state->overlay;
    }
    if (!overlay) {
      result = LAUFEY_WEBVIEW_NO_WINDOW;
      return;
    }
    id = laufey_child_webview_linux::Create(window_id, overlay, options,
                                            on_event, user_data, &result);
  });
  *status_out = ran ? result : LAUFEY_WEBVIEW_FAILED;
  return ran ? id : 0;
}

bool WebKitGTKBackend::WebViewSetBounds(uint32_t webview_id, double x, double y,
                                        double width, double height) {
  bool ok = false;
  gtk_invoke_sync([&] {
    ok = laufey_child_webview_linux::SetBounds(webview_id, x, y, width, height);
  });
  return ok;
}

bool WebKitGTKBackend::WebViewSetVisible(uint32_t webview_id, bool visible) {
  bool ok = false;
  gtk_invoke_sync([&] {
    ok = laufey_child_webview_linux::SetVisible(webview_id, visible);
  });
  return ok;
}

int32_t WebKitGTKBackend::WebViewNavigate(uint32_t webview_id,
                                          const std::string& url) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync(
      [&] { status = laufey_child_webview_linux::Navigate(webview_id, url); });
  return status;
}

bool WebKitGTKBackend::WebViewCommand(uint32_t webview_id, int32_t command) {
  bool ok = false;
  gtk_invoke_sync(
      [&] { ok = laufey_child_webview_linux::Command(webview_id, command); });
  return ok;
}

std::string WebKitGTKBackend::WebViewState(uint32_t webview_id) {
  std::string state;
  gtk_invoke_sync(
      [&] { state = laufey_child_webview_linux::State(webview_id); });
  return state;
}

void WebKitGTKBackend::WebViewEvaluate(uint32_t webview_id,
                                       const std::string& script,
                                       laufey_webview_eval_fn callback,
                                       void* user_data) {
  // Starts it on the GTK thread; the callback fires once, from there.
  bool ran = gtk_invoke_sync([&] {
    laufey_child_webview_linux::Evaluate(webview_id, script, callback,
                                         user_data);
  });
  if (!ran)
    callback(user_data, LAUFEY_WEBVIEW_FAILED, "the event loop has ended");
}

bool WebKitGTKBackend::WebViewRestack(
    uint32_t /*window_id*/, const std::vector<uint32_t>& bottom_to_top) {
  bool ok = false;
  gtk_invoke_sync(
      [&] { ok = laufey_child_webview_linux::Restack(bottom_to_top); });
  return ok;
}

void WebKitGTKBackend::WebViewCapture(uint32_t webview_id, int32_t format,
                                      int32_t quality, double scale,
                                      laufey_webview_capture_fn callback,
                                      void* user_data) {
  bool ran = gtk_invoke_sync([&] {
    laufey_child_webview_linux::Capture(webview_id, format, quality, scale,
                                        callback, user_data);
  });
  if (!ran)
    callback(user_data, LAUFEY_WEBVIEW_FAILED, nullptr, 0,
             "the event loop has ended");
}

bool WebKitGTKBackend::WebViewClose(uint32_t webview_id) {
  bool ok = false;
  gtk_invoke_sync([&] { ok = laufey_child_webview_linux::Close(webview_id); });
  return ok;
}

bool WebKitGTKBackend::WebViewSetForwardKeys(
    uint32_t webview_id, const std::vector<std::string>& keys) {
  bool ok = false;
  gtk_invoke_sync([&] {
    ok = laufey_child_webview_linux::SetForwardKeys(webview_id, keys);
  });
  return ok;
}

int32_t WebKitGTKBackend::WebViewDownloadControl(uint32_t webview_id,
                                                 uint32_t download_id,
                                                 int32_t action,
                                                 const std::string& path) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::DownloadControl(
        webview_id, download_id, action, path);
  });
  return status;
}

int32_t WebKitGTKBackend::WebViewPermissionRespond(uint32_t webview_id,
                                                   uint32_t request_id,
                                                   bool allow) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::PermissionRespond(webview_id,
                                                           request_id, allow);
  });
  return status;
}

void WebKitGTKBackend::WebViewClearData(
    const laufey_common::WebViewClearRequest& request,
    laufey_webview_clear_data_fn done, void* user_data) {
  // Starts it on the GTK thread; `done` fires once, from there.
  bool ran = gtk_invoke_sync(
      [&] { laufey_child_webview_linux::ClearData(request, done, user_data); });
  if (!ran)
    done(user_data, LAUFEY_WEBVIEW_FAILED, 0, "the event loop has ended");
}

int32_t WebKitGTKBackend::WebViewOpenDevTools(uint32_t webview_id) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync(
      [&] { status = laufey_child_webview_linux::OpenDevTools(webview_id); });
  return status;
}

bool WebKitGTKBackend::WebViewPrint(uint32_t webview_id) {
  bool ok = false;
  gtk_invoke_sync([&] { ok = laufey_child_webview_linux::Print(webview_id); });
  return ok;
}

int32_t WebKitGTKBackend::WebViewLoadFile(uint32_t webview_id,
                                          const std::string& file_url,
                                          const std::string& read_access_url) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::LoadFile(webview_id, file_url,
                                                  read_access_url);
  });
  return status;
}

int32_t WebKitGTKBackend::WebViewGetSecurityInfo(
    uint32_t webview_id, laufey_webview_eval_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::GetSecurityInfo(webview_id, callback,
                                                         user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewCertErrorRespond(uint32_t webview_id,
                                                  uint64_t request_id,
                                                  bool allow) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::CertErrorRespond(webview_id,
                                                          request_id, allow);
  });
  return status;
}

int32_t WebKitGTKBackend::WebViewTerminateProcess(uint32_t webview_id) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::TerminateProcess(webview_id);
  });
  return status;
}

int32_t WebKitGTKBackend::WebViewGetProcessInfo(uint32_t webview_id,
                                                laufey_webview_eval_fn callback,
                                                void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::GetProcessInfo(webview_id, callback,
                                                        user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewSetPrivacyPolicy(
    const std::string& partition,
    const laufey_common::WebViewPrivacyPolicy& policy,
    laufey_webview_eval_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_FAILED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::SetPrivacyPolicy(partition, policy,
                                                          callback, user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewSetInspectable(uint32_t webview_id,
                                                bool inspectable) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status =
        laufey_child_webview_linux::SetInspectable(webview_id, inspectable);
  });
  return status;
}

int32_t WebKitGTKBackend::WebViewIsInspectable(uint32_t webview_id) {
  int32_t res = -1;
  gtk_invoke_sync(
      [&] { res = laufey_child_webview_linux::IsInspectable(webview_id); });
  return res;
}

int32_t WebKitGTKBackend::WebViewPrintToPdf(
    uint32_t webview_id, const laufey_common::WebViewPdfOptions& opts,
    laufey_webview_capture_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::PrintToPdf(webview_id, opts, callback,
                                                    user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewSetMuted(uint32_t webview_id, bool muted) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::SetMuted(webview_id, muted);
  });
  return status;
}

int32_t WebKitGTKBackend::WebViewIsMuted(uint32_t webview_id) {
  int32_t res = -1;
  gtk_invoke_sync(
      [&] { res = laufey_child_webview_linux::IsMuted(webview_id); });
  return res;
}

int32_t WebKitGTKBackend::WebViewGetMediaState(uint32_t webview_id,
                                               laufey_webview_eval_fn callback,
                                               void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::GetMediaState(webview_id, callback,
                                                       user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewSetSuspended(uint32_t webview_id,
                                              bool suspended,
                                              laufey_webview_eval_fn callback,
                                              void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::SetSuspended(webview_id, suspended,
                                                      callback, user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewIsSuspended(uint32_t webview_id) {
  int32_t res = -1;
  gtk_invoke_sync(
      [&] { res = laufey_child_webview_linux::IsSuspended(webview_id); });
  return res;
}

int32_t WebKitGTKBackend::WebViewCaptureEx(
    uint32_t webview_id, const laufey_common::WebViewCaptureOptions& opts,
    laufey_webview_capture_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::CaptureEx(webview_id, opts, callback,
                                                   user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewListCookies(const std::string& partition,
                                             const std::string& domain,
                                             laufey_webview_eval_fn callback,
                                             void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::ListCookies(partition, domain,
                                                     callback, user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewDeleteCookie(
    const std::string& partition,
    const laufey_common::WebViewDeleteCookieRequest& req,
    laufey_webview_eval_fn callback, void* user_data) {
  int32_t status = LAUFEY_WEBVIEW_UNSUPPORTED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::DeleteCookie(partition, req, callback,
                                                      user_data);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

int32_t WebKitGTKBackend::WebViewSetNowPlaying(
    uint32_t webview_id, const laufey_common::WebViewNowPlayingFields& meta) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  bool ran = gtk_invoke_sync([&] {
    status = laufey_child_webview_linux::SetNowPlaying(webview_id, meta);
  });
  return ran ? status : LAUFEY_WEBVIEW_FAILED;
}

// API 66: WebKitGTK compiles the JSON laufey validated; the list is
// installed (ContentRules) and applied on the GTK thread, then answered.
void WebKitGTKBackend::WebViewContentRulesInstall(
    const std::string& identifier,
    std::shared_ptr<const laufey_common::ContentRuleList> list,
    const std::string& json,
    std::shared_ptr<laufey_common::ContentRulesAnswer> answer) {
  bool ran = gtk_invoke_sync([&] {
    std::string id = identifier;
    laufey_child_webview_linux::CompileContentRules(
        identifier, json,
        [id, list, answer](int32_t status, const std::string& error) {
          if (status != LAUFEY_WEBVIEW_OK) {
            answer->Fail(status, error);
            return;
          }
          if (!laufey_common::FinishContentRulesAdd(
                  id, list, laufey_child_webview_linux::ContentRuleActions(),
                  answer,
                  [] { laufey_child_webview_linux::ApplyContentRules(); }))
            // A new list over the limit: never applied, dropped again.
            laufey_child_webview_linux::RemoveContentRules(id);
        });
  });
  if (!ran)
    answer->Fail(LAUFEY_WEBVIEW_FAILED, "the event loop has ended");
}

void WebKitGTKBackend::WebViewContentRulesRemove(
    const std::string& identifier,
    std::shared_ptr<laufey_common::ContentRulesAnswer> answer) {
  gtk_invoke_sync(
      [&] { laufey_child_webview_linux::RemoveContentRules(identifier); });
  // Off every view either way (ContentRules no longer has it).
  answer->Ok();
}

void WebKitGTKBackend::Navigate(uint32_t window_id, const std::string& url) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      webkit_web_view_load_uri(state->webview, url.c_str());
    }
  });
}

void WebKitGTKBackend::OpenExternalURL(const std::string& url) {
  gtk_invoke_sync([&] { LaufeyLaunchInBrowser(url.c_str()); });
}

void WebKitGTKBackend::SetTitle(uint32_t window_id, const std::string& title) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      gtk_window_set_title(GTK_WINDOW(state->window), title.c_str());
    }
  });
}

struct ExecuteJsCallbackData {
  laufey_js_result_fn callback;
  void* user_data;
};

static void on_execute_js_finished(GObject* source, GAsyncResult* result,
                                   gpointer user_data) {
  auto* cb_data = static_cast<ExecuteJsCallbackData*>(user_data);

  GError* error = nullptr;
#if LAUFEY_GTK4
  // 6.0: the value itself (a reference), no result object around it.
  JSCValue* js_result = webkit_web_view_evaluate_javascript_finish(
      WEBKIT_WEB_VIEW(source), result, &error);
#else
  WebKitJavascriptResult* js_result = webkit_web_view_run_javascript_finish(
      WEBKIT_WEB_VIEW(source), result, &error);
#endif

  if (error) {
    auto errVal = laufey::Value::String(error->message);
    laufey_value errLaufey(errVal);
    cb_data->callback(nullptr, &errLaufey, cb_data->user_data);
    g_error_free(error);
  } else if (js_result) {
#if LAUFEY_GTK4
    JSCValue* value = js_result;
#else
    JSCValue* value = webkit_javascript_result_get_js_value(js_result);
#endif
    if (jsc_value_is_null(value) || jsc_value_is_undefined(value)) {
      cb_data->callback(nullptr, nullptr, cb_data->user_data);
    } else if (jsc_value_is_boolean(value)) {
      auto val = laufey::Value::Bool(jsc_value_to_boolean(value));
      laufey_value laufey(val);
      cb_data->callback(&laufey, nullptr, cb_data->user_data);
    } else if (jsc_value_is_number(value)) {
      double d = jsc_value_to_double(value);
      if (d == (int)d && d >= INT_MIN && d <= INT_MAX) {
        auto val = laufey::Value::Int((int)d);
        laufey_value laufey(val);
        cb_data->callback(&laufey, nullptr, cb_data->user_data);
      } else {
        auto val = laufey::Value::Double(d);
        laufey_value laufey(val);
        cb_data->callback(&laufey, nullptr, cb_data->user_data);
      }
    } else if (jsc_value_is_string(value)) {
      gchar* str = jsc_value_to_string(value);
      auto val = laufey::Value::String(str);
      laufey_value laufey(val);
      cb_data->callback(&laufey, nullptr, cb_data->user_data);
      g_free(str);
    } else {
      // For objects/arrays, serialize to JSON and parse
      gchar* json = jsc_value_to_json(value, 0);
      if (json) {
        auto val = json::ParseJson(json);
        if (!val)
          val = laufey::Value::Null();
        laufey_value laufey(val);
        cb_data->callback(&laufey, nullptr, cb_data->user_data);
        g_free(json);
      } else {
        cb_data->callback(nullptr, nullptr, cb_data->user_data);
      }
    }
#if LAUFEY_GTK4
    g_object_unref(js_result);
#else
    webkit_javascript_result_unref(js_result);
#endif
  } else {
    cb_data->callback(nullptr, nullptr, cb_data->user_data);
  }

  delete cb_data;
}

void WebKitGTKBackend::ExecuteJs(uint32_t window_id, const std::string& script,
                                 laufey_js_result_fn callback,
                                 void* callback_data) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state) {
      if (callback)
        callback(nullptr, nullptr, callback_data);
      return;
    }
    if (!callback) {
      LaufeyRunJs(state->webview, script.c_str(), nullptr, nullptr);
    } else {
      auto* cb_data = new ExecuteJsCallbackData{callback, callback_data};
      LaufeyRunJs(state->webview, script.c_str(), on_execute_js_finished,
                  cb_data);
    }
  });
}

void WebKitGTKBackend::Quit() {
  laufey_common::MarkQuitting();
  // A passkey dialog still open ends with the app (`cancelled`): the OS
  // operation is cancelled before the windows go, so its dialog doesn't
  // outlive the app.
  laufey_common::PasskeyAppQuitting();
  // A GTK modal (an alert, a script dialog) is a nested loop on the GTK
  // thread that would keep gtk_main from returning until someone dismissed
  // it: end it, as a cancel.
  laufey_common::CancelGtkDialogsForQuit();
  g_idle_add(
      [](gpointer) -> gboolean {
        LaufeyMainQuit();
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

void WebKitGTKBackend::SetWindowSize(uint32_t window_id, int width,
                                     int height) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      int w = width, h = height;
      laufey_common::ClampSizeForWindow(window_id, &w, &h);
      laufey_common::LinuxResizeWindow(state->window, w, h);
    }
  });
}

double WebKitGTKBackend::GetWindowScaleFactor(uint32_t window_id) {
  int scale = 1;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      scale = gtk_widget_get_scale_factor(GTK_WIDGET(state->window));
    }
  });
  return scale > 0 ? (double)scale : 1.0;
}

void WebKitGTKBackend::GetWindowSize(uint32_t window_id, int* width,
                                     int* height) {
  int w = 0, h = 0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      laufey_gtk::WindowContentSize(GTK_WINDOW(state->window), &w, &h);
    }
  });
  if (width)
    *width = w;
  if (height)
    *height = h;
}

void WebKitGTKBackend::GetWindowOuterSize(uint32_t window_id, int* width,
                                          int* height) {
  int w = 0, h = 0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
#if LAUFEY_GTK4
      // X11: the window manager's frame. Elsewhere the surface (with GTK's
      // own title bar and shadow, as GTK 3's frame extents had them).
      GdkSurface* gw = laufey_gtk::SurfaceOf(state->window);
      if (laufey_common::X11GetFrameRect(state->window, nullptr, nullptr, &w,
                                         &h)) {
      } else if (gw && gtk_window_get_decorated(GTK_WINDOW(state->window)) &&
                 gtk_widget_get_width(state->window) > 0) {
        // (Once the window has been laid out: a surface has a placeholder
        // size before. A window with no decorations is its content.)
        w = gdk_surface_get_width(gw);
        h = gdk_surface_get_height(gw);
      } else {
        laufey_gtk::WindowContentSize(GTK_WINDOW(state->window), &w, &h);
      }
#else
      GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(state->window));
      if (gw) {
        GdkRectangle ext = {0, 0, 0, 0};
        gdk_window_get_frame_extents(gw, &ext);
        w = ext.width;
        h = ext.height;
      } else {
        gtk_window_get_size(GTK_WINDOW(state->window), &w, &h);
      }
#endif
    }
  });
  if (width)
    *width = w;
  if (height)
    *height = h;
}

void WebKitGTKBackend::SetWindowPosition(uint32_t window_id, int x, int y) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && !laufey_common::LayerShellMove(state->window, x, y)) {
#if LAUFEY_GTK4
      laufey_common::X11MoveToplevel(state->window, x, y);
#else
      gtk_window_move(GTK_WINDOW(state->window), x, y);
#endif
    }
  });
}

void WebKitGTKBackend::GetWindowInnerPosition(uint32_t window_id, int* x,
                                              int* y) {
  int wx = 0, wy = 0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && state->webview) {
#if LAUFEY_GTK4
      // The X window's corner on the screen, plus where the web view is in
      // it (below a menu bar).
      if (laufey_common::X11GetClientPosition(state->window, &wx, &wy)) {
        double nx = 0, ny = 0, vx = 0, vy = 0;
        gtk_native_get_surface_transform(GTK_NATIVE(state->window), &nx, &ny);
        gtk_widget_translate_coordinates(GTK_WIDGET(state->webview),
                                         state->window, 0, 0, &vx, &vy);
        wx += static_cast<int>(nx + vx);
        wy += static_cast<int>(ny + vy);
      }
#else
      GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(state->webview));
      if (gw)
        gdk_window_get_origin(gw, &wx, &wy);
#endif
    }
  });
  if (x)
    *x = wx;
  if (y)
    *y = wy;
}

void WebKitGTKBackend::GetWindowPosition(uint32_t window_id, int* x, int* y) {
  int wx = 0, wy = 0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && !laufey_common::LayerShellPosition(state->window, &wx, &wy)) {
#if LAUFEY_GTK4
      LaufeyWindowPosition(state->window, &wx, &wy);
#else
      gtk_window_get_position(GTK_WINDOW(state->window), &wx, &wy);
#endif
    }
  });
  if (x)
    *x = wx;
  if (y)
    *y = wy;
}

// --- Window state, constraints and screens (API >= 38) ---

// --- Title visibility (API 57) ----------------------------------------------
//
// GTK3 draws a window's title bar itself (client-side decorations) on
// Wayland unless the compositor prefers server-side ones (KWin's
// server-decoration protocol), and on X11 only with GTK_CSD=1. Such a window
// gets an internal GtkHeaderBar (style class "titlebar") when it is realized,
// and GTK keeps that bar's title in step with gtk_window_set_title. Hiding the
// title gives the bar an empty custom title widget: the buttons, the drag
// area and the window's title (taskbar, alt-tab, the shell's window list)
// stay. A window the window manager decorates has no such bar, and the
// request is refused there (never faked by switching it to client-side
// decorations, which would change its frame, buttons and shadow).

#if LAUFEY_GTK4
// The header bar GTK draws as `window`'s title bar, or NULL when the window
// manager draws it (or the window is undecorated). GTK 4 adds it as a child
// of the window (style class "titlebar") when a client-decorated window is
// realized. GTK thread; `window` must be realized.
static GtkHeaderBar* LaufeyClientTitlebar(GtkWidget* window) {
  if (!gtk_window_get_decorated(GTK_WINDOW(window)))
    return nullptr;
  if (!gtk_widget_has_css_class(window, "csd") &&
      !gtk_widget_has_css_class(window, "solid-csd"))
    return nullptr;
  for (GtkWidget* child = gtk_widget_get_first_child(window); child;
       child = gtk_widget_get_next_sibling(child)) {
    if (GTK_IS_HEADER_BAR(child) && gtk_widget_has_css_class(child, "titlebar"))
      return GTK_HEADER_BAR(child);
  }
  return nullptr;
}

static void LaufeySetTitlebarTitleWidget(GtkHeaderBar* bar, GtkWidget* title) {
  gtk_header_bar_set_title_widget(bar, title);
}
#else
static void LaufeyFindTitlebar(GtkWidget* widget, gpointer data) {
  GtkWidget** found = static_cast<GtkWidget**>(data);
  if (*found || !GTK_IS_HEADER_BAR(widget))
    return;
  if (gtk_style_context_has_class(gtk_widget_get_style_context(widget),
                                  GTK_STYLE_CLASS_TITLEBAR))
    *found = widget;
}

// The header bar GTK draws as `window`'s title bar, or NULL when the window
// manager draws it (or the window is undecorated). GTK thread; `window` must
// be realized.
static GtkHeaderBar* LaufeyClientTitlebar(GtkWidget* window) {
  if (!gtk_window_get_decorated(GTK_WINDOW(window)))
    return nullptr;
  GtkStyleContext* ctx = gtk_widget_get_style_context(window);
  if (!gtk_style_context_has_class(ctx, "csd") &&
      !gtk_style_context_has_class(ctx, "solid-csd"))
    return nullptr;
  GtkWidget* found = nullptr;
  // Internal children included: GTK's own title bar is one.
  gtk_container_forall(GTK_CONTAINER(window), LaufeyFindTitlebar, &found);
  return found ? GTK_HEADER_BAR(found) : nullptr;
}

static void LaufeySetTitlebarTitleWidget(GtkHeaderBar* bar, GtkWidget* title) {
  gtk_header_bar_set_custom_title(bar, title);
}
#endif

// Whether an ordinary window of this process gets a title bar GTK draws:
// probed once on a window that is realized but never mapped (nothing is
// shown). The decoration mode is the display's and does not change while the
// app runs. GTK thread.
static bool LaufeyClientTitlebarsProbe() {
  static int probed = -1;
  if (probed < 0) {
#if LAUFEY_GTK4
    GtkWidget* probe = gtk_window_new();
#else
    GtkWidget* probe = gtk_window_new(GTK_WINDOW_TOPLEVEL);
#endif
    gtk_widget_realize(probe);
    probed = LaufeyClientTitlebar(probe) != nullptr ? 1 : 0;
    laufey_gtk::DestroyWindow(probe);
  }
  return probed == 1;
}

bool WebKitGTKBackend::SetWindowTitleVisibility(uint32_t window_id,
                                                int visibility) {
  if (!laufey_common::IsTitleVisibility(visibility))
    return false;
  bool ok = false;
  gtk_invoke_sync([&] {
    GtkWidget* window = nullptr;
    {
      // Not held while GTK works: realizing emits signals whose handlers
      // may look windows up. The window is destroyed on this thread only.
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    }
    if (!window)
      return;
    bool frameless = !gtk_window_get_decorated(GTK_WINDOW(window));
    if (frameless)
      return;
    // GTK adds its title bar when the window is realized; realizing does
    // not show the window.
    if (!gtk_widget_get_realized(window))
      gtk_widget_realize(window);
    GtkHeaderBar* bar = LaufeyClientTitlebar(window);
    if (visibility == LAUFEY_TITLE_VISIBLE) {
      // The bar shows the window's title again; nothing to undo under the
      // window manager's decorations.
      if (bar)
        LaufeySetTitlebarTitleWidget(bar, nullptr);
      ok = true;
      return;
    }
    if (!laufey_common::LinuxShouldTryHideTitle(bar != nullptr, frameless))
      return;
    GtkWidget* blank = gtk_label_new(nullptr);
    gtk_widget_set_visible(blank, TRUE);
    LaufeySetTitlebarTitleWidget(bar, blank);
    ok = true;
  });
  return ok;
}

uint32_t WebKitGTKBackend::WindowCapabilities() {
  uint32_t caps = LAUFEY_WINDOW_CAP_STATE | LAUFEY_WINDOW_CAP_STATE_EVENTS |
                  LAUFEY_WINDOW_CAP_SIZE_CONSTRAINTS |
                  LAUFEY_WINDOW_CAP_SCREENS | LAUFEY_WINDOW_CAP_DISPLAY_EVENTS |
                  LAUFEY_WINDOW_CAP_NORMAL_BOUNDS |
                  LAUFEY_WINDOW_CAP_KEEP_ALIVE;
  bool wayland = false;
  gtk_invoke_sync(
      [&] { wayland = LaufeyIsWaylandDisplay(gdk_display_get_default()); });
  // Wayland clients can't place their windows, so childWindow (which requires
  // both positioning and z-order above the parent) is reported on X11 only.
  if (!wayland)
    caps |= LAUFEY_WINDOW_CAP_SET_POSITION | LAUFEY_WINDOW_CAP_CHILD_WINDOW;
  // API 60: the X server tells the stacking order and the pointer; a
  // Wayland compositor tells a client neither.
  if (!wayland && laufey_common::LinuxX11StackingAvailable())
    caps |= LAUFEY_WINDOW_CAP_Z_ORDER | LAUFEY_WINDOW_CAP_POINTER_STATE;
  // Drag and drop and file dialogs (API >= 39). Drag-out uses the window as
  // the drag source, so it works on X11 and Wayland alike.
  caps |= LAUFEY_WINDOW_CAP_FILE_DROP |
          LAUFEY_WINDOW_CAP_FILE_DROP_ENTER_PATHS |
          LAUFEY_WINDOW_CAP_FILE_DRAG_OUT | LAUFEY_WINDOW_CAP_FILE_DIALOGS |
          LAUFEY_WINDOW_CAP_FILE_DIALOG_MODAL;
  // Message dialogs (API 54): transient for the window, or app-modal.
  caps |= LAUFEY_WINDOW_CAP_MESSAGE_DIALOGS;
  // KWin's blur, probed now (the Blur effect can be turned on and off).
  bool blur = false;
  gtk_invoke_sync(
      [&] { blur = LaufeyBlurAvailable(gdk_display_get_default()); });
  if (blur)
    caps |=
        LAUFEY_WINDOW_CAP_BACKDROP_BLUR | LAUFEY_WINDOW_CAP_BACKDROP_ACRYLIC;
  // API 57: only where GTK draws the title bars (client-side decorations).
  bool client_titlebars = false;
  gtk_invoke_sync([&] { client_titlebars = LaufeyClientTitlebarsProbe(); });
  if (client_titlebars)
    caps |= LAUFEY_WINDOW_CAP_TITLE_HIDDEN;
  // API 74: show_window_inactive (focus-on-map=FALSE on GTK 3, X11 user time
  // 0 / visible without present on GTK 4).
  caps |= LAUFEY_WINDOW_CAP_SHOW_INACTIVE;
  return caps;
}

void WebKitGTKBackend::PasskeyRequest(uint32_t window_id, uint32_t kind,
                                      const char* options_json,
                                      laufey_passkey_result_fn callback,
                                      void* user_data) {
  // Any thread. Refusals (no library, invalid options, busy) answer here,
  // synchronously; a started ceremony resolves its window on the GTK thread
  // and then runs on the library's own thread (PasskeyStartLinux).
  if (!callback)
    return;
  if (laufey_common::PasskeyCapabilitiesLinux() == 0) {
    laufey_common::PasskeyReportNotSupported(callback, user_data);
    return;
  }
  std::shared_ptr<laufey_common::PasskeyCeremony> ceremony =
      laufey_common::PasskeyBegin(kind, options_json, callback, user_data);
  if (!ceremony)
    return;
  gtk_invoke_sync([&] {
    GtkWidget* window = nullptr;
    if (window_id != 0) {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = state->window;
    } else {
      // The focused window, else the first one.
      std::lock_guard<std::mutex> lock(windows_mutex_);
      for (auto& [id, state] : windows_) {
        if (!window || gtk_window_is_active(GTK_WINDOW(state.window)))
          window = state.window;
      }
    }
    if (window_id != 0 && !window) {
      ceremony->Finish(laufey_common::PasskeyErrorEnvelope(
          laufey_common::kPasskeyUnknown,
          "window " + std::to_string(window_id) + " not found"));
      return;
    }
    laufey_common::PasskeyStartLinux(ceremony, window, window);
  });
}

bool WebKitGTKBackend::SetWindowBackdrop(uint32_t window_id, int backdrop,
                                         int /*material*/) {
  bool result = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    GtkWidget* window = state->window;
    bool wanted =
        g_object_get_data(G_OBJECT(window), kBlurWantedKey) != nullptr;
    if (backdrop == LAUFEY_BACKDROP_NONE) {
      if (wanted) {
        g_object_set_data(G_OBJECT(window), kBlurWantedKey, nullptr);
        LaufeyApplyBlur(window, false);
        LaufeyRestoreOpaque(window, state->webview);
        gtk_widget_queue_resize(window);
        gtk_widget_queue_draw(window);
      }
      result = true;
      return;
    }
    if (backdrop != LAUFEY_BACKDROP_BLUR && backdrop != LAUFEY_BACKDROP_ACRYLIC)
      return;
    GdkDisplay* display = gtk_widget_get_display(window);
    if (!LaufeyBlurAvailable(display))
      return;
#if LAUFEY_GTK4
    // X11 blends a window's alpha only with an RGBA visual, which GTK 4
    // gives every toplevel where the display has one.
    if (LaufeyIsX11Display(display) && !gdk_display_is_rgba(display))
      return;
#elif defined(GDK_WINDOWING_X11)
    // X11 blends a window's alpha only with an RGBA visual.
    if (LaufeyIsX11Display(display) &&
        gtk_widget_get_visual(window) !=
            gdk_screen_get_rgba_visual(gtk_widget_get_screen(window)))
      return;
#endif
    LaufeySetWindowClear(window, true);
    GdkRGBA clear = {0.0, 0.0, 0.0, 0.0};
    webkit_web_view_set_background_color(state->webview, &clear);
    if (!LaufeyApplyBlur(window, true)) {
      LaufeyRestoreOpaque(window, state->webview);
      return;
    }
    g_object_set_data(G_OBJECT(window), kBlurWantedKey, GINT_TO_POINTER(1));
    // The opaque region follows app-paintable on the next allocation; the
    // blur applies with the surface's next commit.
    gtk_widget_queue_resize(window);
    gtk_widget_queue_draw(window);
    result = true;
  });
  return result;
}

void WebKitGTKBackend::StartFileDrag(uint32_t window_id,
                                     const char* const* paths, size_t count,
                                     const uint8_t* icon_png, size_t icon_len,
                                     laufey_drag_result_fn callback,
                                     void* user_data) {
  auto* req = new laufey_common::DragOutRequest();
  req->callback = callback;
  req->user_data = user_data;
  bool known = false;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    known = GetWindow(window_id) != nullptr;
  }
  if (!known || !laufey_common::ValidateDragPaths(paths, count, &req->paths)) {
    req->Finish(LAUFEY_DRAG_RESULT_FAILED);
    delete req;
    return;
  }
  if (icon_png && icon_len > 0)
    req->icon_png.assign(icon_png, icon_png + icon_len);
  // The window is looked up again on the GTK thread; if it closed in between
  // there is no source and the drag fails there.
  laufey_common::StartFileDragLinux(
      [this, window_id]() -> void* {
        std::lock_guard<std::mutex> lock(windows_mutex_);
        auto* state = GetWindow(window_id);
        return state ? state->window : nullptr;
      },
      req);
}

uint32_t WebKitGTKBackend::ShowFileDialog(
    uint32_t window_id, const laufey_file_dialog_options_t* options,
    laufey_file_dialog_result_fn callback, void* user_data) {
  laufey_common::ParentResolver parent;
  if (window_id != 0) {
    parent = [this, window_id]() -> void* {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      return state ? state->window : nullptr;
    };
  }
  return laufey_common::ShowFileDialogLinux(std::move(parent), options,
                                            callback, user_data);
}

uint32_t WebKitGTKBackend::ShowMessageDialog(
    uint32_t window_id, const laufey_message_dialog_options_t* options,
    laufey_message_dialog_result_fn callback, void* user_data) {
  laufey_common::ParentResolver parent;
  if (window_id != 0) {
    parent = [this, window_id]() -> void* {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      return state ? state->window : nullptr;
    };
  }
  return laufey_common::ShowMessageDialogLinux(std::move(parent), options,
                                               callback, user_data);
}

void WebKitGTKBackend::SetWindowState(uint32_t window_id, int action) {
  gtk_invoke_sync([&] {
    GtkWindow* window = nullptr;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      if (auto* state = GetWindow(window_id))
        window = GTK_WINDOW(state->window);
    }
    if (!window)
      return;
    switch (action) {
      case LAUFEY_WINDOW_ACTION_MAXIMIZE:
        gtk_window_maximize(window);
        break;
      case LAUFEY_WINDOW_ACTION_UNMAXIMIZE:
        gtk_window_unmaximize(window);
        break;
      case LAUFEY_WINDOW_ACTION_MINIMIZE:
#if LAUFEY_GTK4
        gtk_window_minimize(window);
#else
        gtk_window_iconify(window);
#endif
        break;
      case LAUFEY_WINDOW_ACTION_RESTORE:
#if LAUFEY_GTK4
        gtk_window_unminimize(window);
#else
        gtk_window_deiconify(window);
#endif
        break;
      case LAUFEY_WINDOW_ACTION_ENTER_FULLSCREEN:
        gtk_window_fullscreen(window);
        break;
      case LAUFEY_WINDOW_ACTION_LEAVE_FULLSCREEN:
        gtk_window_unfullscreen(window);
        break;
      default:
        break;
    }
  });
}

uint32_t WebKitGTKBackend::GetWindowState(uint32_t window_id) {
  uint32_t result = 0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
#if LAUFEY_GTK4
    result = LaufeyStateFromGdk(LaufeyToplevelState(state->window));
#else
    GdkWindow* gw = gtk_widget_get_window(state->window);
    if (gw)
      result = LaufeyStateFromGdk(gdk_window_get_state(gw));
#endif
  });
  return result;
}

void WebKitGTKBackend::SetWindowSizeConstraints(uint32_t window_id,
                                                int min_width, int min_height,
                                                int max_width, int max_height) {
  laufey_common::SizeConstraints c = laufey_common::SetSizeConstraints(
      window_id, min_width, min_height, max_width, max_height);
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    LaufeyApplySizeHints(state->window, c);
    int w = 0, h = 0;
    laufey_gtk::WindowContentSize(GTK_WINDOW(state->window), &w, &h);
    if (laufey_common::ClampSize(c, &w, &h)) {
      laufey_common::LinuxResizeWindow(state->window, w, h);
#if LAUFEY_GTK4
      // (Held against a late configure for the old size by
      // LaufeyEnforceMaxSize4, at the surface's next layouts.)
      g_object_set_data(G_OBJECT(state->window), "laufey-max-tries", nullptr);
#endif
    }
  });
}

void WebKitGTKBackend::GetWindowSizeConstraints(uint32_t window_id,
                                                int* min_width, int* min_height,
                                                int* max_width,
                                                int* max_height) {
  laufey_common::SizeConstraints c =
      laufey_common::GetSizeConstraints(window_id);
  if (min_width)
    *min_width = c.min_width;
  if (min_height)
    *min_height = c.min_height;
  if (max_width)
    *max_width = c.max_width;
  if (max_height)
    *max_height = c.max_height;
}

size_t WebKitGTKBackend::GetScreens(laufey_screen_t* out, size_t capacity) {
  std::vector<laufey_screen_t> screens;
  gtk_invoke_sync([&] {
    GdkDisplay* display = gdk_display_get_default();
    if (!display)
      return;
    int n = laufey_gtk::MonitorCount(display);
    bool any_primary = false;
    for (int i = 0; i < n; ++i) {
      GdkMonitor* m = laufey_gtk::MonitorAt(display, i);
      if (!m)
        continue;
      laufey_screen_t s = {};
      s.id = LaufeyMonitorId(display, m);
      GdkRectangle g, w;
      gdk_monitor_get_geometry(m, &g);
#if LAUFEY_GTK4
      // GDK 4 knows a work area only on X11; elsewhere the whole monitor
      // (GDK 3's Wayland backend answered the same).
      w = g;
      laufey_common::X11MonitorWorkarea(m, &w.x, &w.y, &w.width, &w.height);
#else
      gdk_monitor_get_workarea(m, &w);
#endif
      s.x = g.x;
      s.y = g.y;
      s.width = g.width;
      s.height = g.height;
      s.work_x = w.x;
      s.work_y = w.y;
      s.work_width = w.width;
      s.work_height = w.height;
      s.scale_factor = gdk_monitor_get_scale_factor(m);
#if LAUFEY_GTK4
      s.is_primary = laufey_common::X11MonitorIsPrimary(m);
#else
      s.is_primary = gdk_monitor_is_primary(m);
#endif
      any_primary |= s.is_primary;
      screens.push_back(s);
    }
    // Wayland has no primary monitor; the first one stands in for it.
    if (!any_primary && !screens.empty())
      screens[0].is_primary = true;
    std::stable_partition(
        screens.begin(), screens.end(),
        [](const laufey_screen_t& s) { return s.is_primary; });
  });
  return laufey_common::CopyScreens(screens, out, capacity);
}

int64_t WebKitGTKBackend::GetWindowScreen(uint32_t window_id) {
  int64_t result = 0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    LaufeyGdkSurface* gw = laufey_gtk::SurfaceOf(state->window);
    GdkDisplay* display = gdk_display_get_default();
    if (!gw || !display)
      return;
#if LAUFEY_GTK4
    GdkMonitor* m = gdk_display_get_monitor_at_surface(display, gw);
#else
    GdkMonitor* m = gdk_display_get_monitor_at_window(display, gw);
#endif
    if (m)
      result = LaufeyMonitorId(display, m);
  });
  return result;
}

std::vector<laufey_common::NativeWindow> WebKitGTKBackend::NativeX11Windows(
    int* scale) {
  std::vector<laufey_common::NativeWindow> windows;
  *scale = 1;
#ifdef GDK_WINDOWING_X11
  GdkDisplay* display = gdk_display_get_default();
  if (!display || LaufeyIsWaylandDisplay(display))
    return windows;
  std::lock_guard<std::mutex> lock(windows_mutex_);
  for (auto& entry : windows_) {
    LaufeyGdkSurface* gw = entry.second.window
                               ? laufey_gtk::SurfaceOf(entry.second.window)
                               : nullptr;
    if (!gw)
      continue;
    // One scale for the whole X screen (GDK's X11 backend has no
    // per-monitor scale).
    laufey_common::NativeWindow w;
    w.id = entry.first;
#if LAUFEY_GTK4
    *scale = std::max(1, gdk_surface_get_scale_factor(gw));
    w.handle = static_cast<uintptr_t>(
        laufey_common::X11ToplevelXid(entry.second.window));
#else
    *scale = std::max(1, gdk_window_get_scale_factor(gw));
    w.handle = static_cast<uintptr_t>(gdk_x11_window_get_xid(gw));
#endif
    windows.push_back(w);
  }
#endif
  return windows;
}

size_t WebKitGTKBackend::GetWindowZOrder(uint32_t* out, size_t capacity) {
  std::vector<laufey_common::NativeWindow> windows;
  int scale = 1;
  gtk_invoke_sync([&] { windows = NativeX11Windows(&scale); });
  return laufey_common::CopyWindowIds(
      laufey_common::LinuxX11WindowZOrder(windows), out, capacity);
}

bool WebKitGTKBackend::GetPointerState(laufey_pointer_state_t* out) {
  std::vector<laufey_common::NativeWindow> windows;
  int scale = 1;
  bool x11 = false;
  gtk_invoke_sync([&] {
    GdkDisplay* display = gdk_display_get_default();
    x11 = display && !LaufeyIsWaylandDisplay(display);
    windows = NativeX11Windows(&scale);
    if (windows.empty() && display) {
      // No window yet: the scale of the primary monitor.
#if LAUFEY_GTK4
      GdkMonitor* m = laufey_gtk::MonitorAt(display, 0);
#else
      GdkMonitor* m = gdk_display_get_primary_monitor(display);
      if (!m)
        m = gdk_display_get_monitor(display, 0);
#endif
      if (m)
        scale = std::max(1, gdk_monitor_get_scale_factor(m));
    }
  });
  if (!x11)
    return false;
  laufey_pointer_state_t state = {};
  if (!laufey_common::LinuxX11PointerState(windows, &state))
    return false;
  // X pixels to GDK units, as gtk_window_get_position reports a window.
  state.x /= scale;
  state.y /= scale;
  *out = state;
  return true;
}

void WebKitGTKBackend::SetDisplayChangedHandler(
    laufey_display_changed_fn handler, void* user_data) {
  laufey_common::SetDisplayChangedHandler(handler, user_data);
  if (!handler)
    return;
  gtk_invoke_sync([] {
    static bool installed = false;
    if (installed)
      return;
    installed = true;
    GdkDisplay* display = gdk_display_get_default();
    if (!display)
      return;
    int n = laufey_gtk::MonitorCount(display);
    for (int i = 0; i < n; ++i)
      LaufeyWatchMonitor(laufey_gtk::MonitorAt(display, i));
#if LAUFEY_GTK4
    // GDK 4's monitors are a list model: added and removed with
    // "items-changed".
    g_signal_connect(gdk_display_get_monitors(display), "items-changed",
                     G_CALLBACK(+[](GListModel* list, guint position,
                                    guint /*removed*/, guint added, gpointer) {
                       for (guint i = position; i < position + added; ++i) {
                         gpointer item = g_list_model_get_item(list, i);
                         if (item) {
                           LaufeyWatchMonitor(GDK_MONITOR(item));
                           g_object_unref(item);
                         }
                       }
                       on_display_monitors_changed();
                     }),
                     nullptr);
#else
    g_signal_connect(display, "monitor-added",
                     G_CALLBACK(+[](GdkDisplay*, GdkMonitor* m, gpointer) {
                       LaufeyWatchMonitor(m);
                       on_display_monitors_changed();
                     }),
                     nullptr);
    g_signal_connect(display, "monitor-removed",
                     G_CALLBACK(+[](GdkDisplay*, GdkMonitor*, gpointer) {
                       on_display_monitors_changed();
                     }),
                     nullptr);
#endif
  });
}

bool WebKitGTKBackend::GetWindowNormalBounds(uint32_t window_id, int* x, int* y,
                                             int* width, int* height) {
  bool found = false;
  laufey_common::Bounds b;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    found = true;
    uint32_t s = 0;
#if LAUFEY_GTK4
    s = LaufeyStateFromGdk(LaufeyToplevelState(state->window));
    if (s != 0 && laufey_common::GetCommittedNormalBounds(window_id, &b))
      return;
    LaufeyWindowPosition(state->window, &b.x, &b.y);
#else
    if (GdkWindow* gw = gtk_widget_get_window(state->window))
      s = LaufeyStateFromGdk(gdk_window_get_state(gw));
    if (s != 0 && laufey_common::GetCommittedNormalBounds(window_id, &b))
      return;
    gtk_window_get_position(GTK_WINDOW(state->window), &b.x, &b.y);
#endif
    laufey_gtk::WindowContentSize(GTK_WINDOW(state->window), &b.width,
                                  &b.height);
  });
  if (!found)
    return false;
  if (x)
    *x = b.x;
  if (y)
    *y = b.y;
  if (width)
    *width = b.width;
  if (height)
    *height = b.height;
  return true;
}

void WebKitGTKBackend::SetResizable(uint32_t window_id, bool resizable) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      laufey_common::LinuxSetResizable(state->window, resizable);
    }
  });
}

bool WebKitGTKBackend::IsResizable(uint32_t window_id) {
  bool result = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = gtk_window_get_resizable(GTK_WINDOW(state->window)) != FALSE;
    }
  });
  return result;
}

void WebKitGTKBackend::SetAlwaysOnTop(uint32_t window_id, bool always_on_top) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
#if LAUFEY_GTK4
      // GTK 4 has no keep-above: asked of the X11 window manager (nothing on
      // Wayland, where GTK 3's hint did nothing either).
      laufey_common::X11SetKeepAbove(state->window, always_on_top);
#else
      gtk_window_set_keep_above(GTK_WINDOW(state->window), always_on_top);
#endif
    }
  });
}

bool WebKitGTKBackend::IsAlwaysOnTop(uint32_t window_id) {
  bool result = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
#if LAUFEY_GTK4
      // As GTK 3 read it: the window manager's state of a window on screen.
      result = gtk_widget_get_mapped(state->window) &&
               laufey_common::X11IsKeepAbove(state->window);
#else
      GdkWindow* gdk_window = gtk_widget_get_window(state->window);
      if (gdk_window) {
        GdkWindowState wstate = gdk_window_get_state(gdk_window);
        result = (wstate & GDK_WINDOW_STATE_ABOVE) != 0;
      }
#endif
    }
  });
  return result;
}

void WebKitGTKBackend::SetWindowOpacity(uint32_t window_id, double opacity) {
  if (opacity < 0.0)
    opacity = 0.0;
  if (opacity > 1.0)
    opacity = 1.0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      gtk_widget_set_opacity(state->window, opacity);
    }
  });
}

double WebKitGTKBackend::GetWindowOpacity(uint32_t window_id) {
  double result = 1.0;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = gtk_widget_get_opacity(state->window);
    }
  });
  return result;
}

void WebKitGTKBackend::SetClickPassthrough(uint32_t window_id, bool enabled) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    // An empty input shape: pointer events fall through to whatever is
    // beneath. Best-effort under a reparenting X11 window manager (the WM
    // frame may still catch clicks), so pair it with a frameless window.
    // Kept apart from an input region (API 50): turning passthrough off
    // restores the region, not the whole window.
    laufey_common::LinuxSetClickPassthrough(window_id, state->window, nullptr,
                                            enabled, 1.0);
    state->click_passthrough = enabled;
  });
}

bool WebKitGTKBackend::IsClickPassthrough(uint32_t window_id) {
  bool result = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = state->click_passthrough;
    }
  });
  return result;
}

// --- Overlay windows (API 50) ---

uint32_t WebKitGTKBackend::OverlayCapabilities() {
  uint32_t caps = LAUFEY_OVERLAY_CAP_CLICK_PASSTHROUGH |
                  LAUFEY_OVERLAY_CAP_INPUT_REGION |
                  LAUFEY_OVERLAY_CAP_WINDOW_LEVELS;
  gtk_invoke_sync([&] {
#if LAUFEY_GTK4
    GdkDisplay* display = gdk_display_get_default();
    if (display && gdk_display_is_composited(display))
      caps |= LAUFEY_OVERLAY_CAP_TRANSPARENT;
#else
    GdkScreen* screen = gdk_screen_get_default();
    if (screen && gdk_screen_is_composited(screen))
      caps |= LAUFEY_OVERLAY_CAP_TRANSPARENT;
#endif
    if (!laufey_common::LinuxIsWayland()) {
      caps |= LAUFEY_OVERLAY_CAP_SKIP_TASKBAR |
              LAUFEY_OVERLAY_CAP_ALL_WORKSPACES |
              LAUFEY_OVERLAY_CAP_NON_ACTIVATING;
    } else if (laufey_common::LayerShellAvailable()) {
      // On Wayland the utility type hint, skip-taskbar and focus-on-map are
      // no-ops (KWin and Mutter focus a NO_ACTIVATE toplevel when it maps):
      // only a layer surface (LAUFEY_WINDOW_FLAG_OVERLAY, keyboard none) is
      // non-activating, so the capability goes with layer-shell.
      caps |= LAUFEY_OVERLAY_CAP_LAYER_SHELL |
              LAUFEY_OVERLAY_CAP_LAYER_EDGE_ANCHOR |
              LAUFEY_OVERLAY_CAP_NON_ACTIVATING;
    }
  });
  return caps;
}

void WebKitGTKBackend::SetInputRegion(
    uint32_t window_id, const laufey_common::InputRegion& region) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      laufey_common::LinuxSetInputRegion(window_id, state->window, nullptr,
                                         region, 1.0);
  });
}

bool WebKitGTKBackend::SetSkipTaskbar(uint32_t window_id, bool skip) {
  bool ok = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      ok = laufey_common::LinuxSetSkipTaskbar(state->window, skip);
  });
  return ok;
}

bool WebKitGTKBackend::SetVisibleOnAllWorkspaces(uint32_t window_id,
                                                 bool visible,
                                                 bool /*full_screen*/) {
  bool ok = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id)) {
      // A layer surface is on every workspace already.
      ok =
          laufey_common::LayerShellIsLayerWindow(state->window) ||
          laufey_common::LinuxSetVisibleOnAllWorkspaces(state->window, visible);
    }
  });
  return ok;
}

bool WebKitGTKBackend::SetWindowLevel(uint32_t window_id, int32_t level) {
  bool ok = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      ok = laufey_common::LinuxSetWindowLevel(state->window, level);
  });
  return ok;
}

bool WebKitGTKBackend::IsVisible(uint32_t window_id) {
  bool result = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      result = gtk_widget_get_visible(state->window) != FALSE;
    }
  });
  return result;
}

void WebKitGTKBackend::Show(uint32_t window_id) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      laufey_gtk::ShowAll(state->window);
    }
  });
}

void WebKitGTKBackend::ShowWindowInactive(uint32_t window_id) {
  gtk_invoke_sync([&] {
    GtkWidget* win = nullptr;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state)
        win = state->window;
    }
    if (!win)
      return;
#if LAUFEY_GTK4
    if (!gtk_widget_get_realized(win))
      gtk_widget_realize(win);
    laufey_common::X11SetNoFocusOnMap(win);
    gtk_widget_set_visible(win, TRUE);
#else
    gboolean prev = gtk_window_get_focus_on_map(GTK_WINDOW(win));
    gtk_window_set_focus_on_map(GTK_WINDOW(win), FALSE);
    laufey_gtk::ShowAll(win);
    gtk_window_set_focus_on_map(GTK_WINDOW(win), prev);
#endif
  });
}

void WebKitGTKBackend::UpdateAppActiveOnGtkThread() {
  bool any_active = false;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    for (const auto& [wid, state] : windows_) {
      if (state.window && gtk_window_is_active(GTK_WINDOW(state.window))) {
        any_active = true;
        break;
      }
    }
  }
  laufey_app_activation_fn handler = nullptr;
  void* user_data = nullptr;
  {
    std::lock_guard<std::mutex> lock(app_active_mutex_);
    int next = any_active ? 1 : 0;
    if (last_app_active_ == next)
      return;
    last_app_active_ = next;
    handler = app_active_handler_;
    user_data = app_active_user_data_;
  }
  if (handler)
    handler(any_active, user_data);
}

bool WebKitGTKBackend::IsAppActive() {
  bool any_active = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    for (const auto& [wid, state] : windows_) {
      if (state.window && gtk_window_is_active(GTK_WINDOW(state.window))) {
        any_active = true;
        break;
      }
    }
  });
  return any_active;
}

void WebKitGTKBackend::SetAppActivationHandler(laufey_app_activation_fn handler,
                                               void* user_data) {
  std::lock_guard<std::mutex> lock(app_active_mutex_);
  app_active_handler_ = handler;
  app_active_user_data_ = handler ? user_data : nullptr;
  if (!handler)
    last_app_active_ = -1;
}

int32_t WebKitGTKBackend::WindowDownloadUrl(
    uint32_t window_id, const std::string& url,
    const std::string& /*options_json*/) {
  int32_t status = LAUFEY_WEBVIEW_NO_WINDOW;
  gtk_invoke_sync([&] {
    WebKitWebView* view = nullptr;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state && state->webview)
        view = WEBKIT_WEB_VIEW(state->webview);
    }
    if (!view)
      return;
    laufey_common::DownloadPolicy::Instance().NoteEmbedderDownload(window_id,
                                                                   url);
    WebKitDownload* dl = webkit_web_view_download_uri(view, url.c_str());
    if (!dl) {
      status = LAUFEY_WEBVIEW_FAILED;
      return;
    }
    g_object_unref(dl);
    status = LAUFEY_WEBVIEW_OK;
  });
  return status;
}

int32_t WebKitGTKBackend::WebViewDownloadUrl(uint32_t webview_id,
                                             const std::string& url,
                                             const std::string& options_json) {
  int32_t status = LAUFEY_WEBVIEW_CLOSED;
  gtk_invoke_sync([&] {
    status =
        laufey_child_webview_linux::DownloadUrl(webview_id, url, options_json);
  });
  return status;
}

bool WebKitGTKBackend::GetAccessibilitySettings(char** json_out) {
  if (!json_out)
    return false;
  laufey_common::AccessibilitySettings s;
  gtk_invoke_sync([&] { s = laufey_common::LinuxReadAccessibilitySettings(); });
  char* copy = laufey_common::DupAccessibilitySettingsJson(s);
  if (!copy)
    return false;
  *json_out = copy;
  return true;
}

void WebKitGTKBackend::SetAccessibilityHandler(laufey_accessibility_fn handler,
                                               void* user_data) {
  if (laufey_common::StoreAccessibilityHandler(handler, user_data)) {
    gtk_invoke_sync([] { laufey_common::LinuxInstallAccessibilityWatcher(); });
  }
}

void WebKitGTKBackend::Hide(uint32_t window_id) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      gtk_widget_set_visible(state->window, FALSE);
    }
  });
}

void WebKitGTKBackend::Focus(uint32_t window_id) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      gtk_widget_set_visible(state->window, TRUE);
      gtk_window_present(GTK_WINDOW(state->window));
    }
  });
}

bool WebKitGTKBackend::PostUiTask(void (*task)(void*), void* data) {
  struct TaskData {
    void (*task)(void*);
    void* data;
  };
  auto* td = new TaskData{task, data};
  g_idle_add(
      [](gpointer data) -> gboolean {
        auto* td = static_cast<TaskData*>(data);
        td->task(td->data);
        delete td;
        return G_SOURCE_REMOVE;
      },
      td);
  return true;
}

void WebKitGTKBackend::InvokeJsCallback(uint32_t window_id,
                                        uint64_t callback_id,
                                        laufey::ValuePtr args) {
  std::string argsJson = json::Serialize(args);
  std::string script = BuildInvokeCallbackScript(callback_id, argsJson);
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (window_id == 0) {
      for (auto& [wid, state] : windows_) {
        LaufeyRunJs(state.webview, script.c_str(), nullptr, nullptr);
      }
    } else {
      auto* state = GetWindow(window_id);
      if (state) {
        LaufeyRunJs(state->webview, script.c_str(), nullptr, nullptr);
      }
    }
  });
}

void WebKitGTKBackend::ReleaseJsCallback(uint32_t window_id,
                                         uint64_t callback_id) {
  std::string script = BuildReleaseCallbackScript(callback_id);
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (window_id == 0) {
      for (auto& [wid, state] : windows_) {
        LaufeyRunJs(state.webview, script.c_str(), nullptr, nullptr);
      }
    } else {
      auto* state = GetWindow(window_id);
      if (state) {
        LaufeyRunJs(state->webview, script.c_str(), nullptr, nullptr);
      }
    }
  });
}

void WebKitGTKBackend::RespondToJsCall(uint32_t window_id, uint64_t call_id,
                                       laufey::ValuePtr result,
                                       laufey::ValuePtr error) {
  std::string resultJson = json::Serialize(result);
  std::string errorJson =
      (error && !error->IsNull()) ? json::Serialize(error) : "null";
  std::string script =
      BuildRespondScript(call_id, resultJson, errorJson, errorJson != "null");
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state) {
      LaufeyRunJs(state->webview, script.c_str(), nullptr, nullptr);
    }
  });
}

void WebKitGTKBackend::Run() {
#if LAUFEY_GTK4
  g_ui_loop = g_main_loop_new(nullptr, FALSE);
  g_main_loop_run(g_ui_loop);
#else
  gtk_main();
#endif
}

// How long the flush may hold the end of the app, and how long WebKit keeps a
// localStorage transaction open after a write (SQLiteStorageArea's
// transactionDuration, 500 ms) plus a margin.
static constexpr gint64 kFlushWebStorageUs = 2 * G_USEC_PER_SEC;
static constexpr gint64 kLocalStorageCommitUs = 600 * 1000;

namespace {

struct FetchDone {
  std::atomic<bool> done{false};
};

void OnLocalStorageFetched(GObject* source, GAsyncResult* result,
                           gpointer data) {
  GError* error = nullptr;
  GList* records = webkit_website_data_manager_fetch_finish(
      WEBKIT_WEBSITE_DATA_MANAGER(source), result, &error);
  g_list_free_full(records,
                   reinterpret_cast<GDestroyNotify>(webkit_website_data_unref));
  if (error)
    g_error_free(error);
  static_cast<FetchDone*>(data)->done.store(true);
}

// Runs the default main context until `until` (monotonic, us) or `done`.
void RunMainContextUntil(gint64 until, const std::atomic<bool>* done) {
  while ((!done || !done->load()) && g_get_monotonic_time() < until) {
    if (!g_main_context_iteration(nullptr, FALSE))
      g_usleep(5000);
  }
}

// One localStorage fetch, to its answer or `deadline`. The network process
// runs it on its storage queue, after every write queued there before it.
bool FetchLocalStorage(WebKitWebsiteDataManager* manager, gint64 deadline) {
  // Heap-held: should the deadline pass first, the answer still has somewhere
  // to land (leaked then).
  auto* state = new FetchDone();
  webkit_website_data_manager_fetch(manager, WEBKIT_WEBSITE_DATA_LOCAL_STORAGE,
                                    nullptr, OnLocalStorageFetched, state);
  RunMainContextUntil(deadline, &state->done);
  bool done = state->done.load();
  if (done)
    delete state;
  return done;
}

}  // namespace

// WebKitGTK writes localStorage from its network process, in an SQLite
// transaction it commits 500 ms after the first write (SQLiteStorageArea), and
// its API has no call that commits it. The process does commit when this one
// closes its connection, but only after this process is gone, so a launch
// right after can read the previous value. So: a fetch of the localStorage
// records, which the network process answers from its storage queue after the
// writes queued before it (each of which armed its commit by then); the commit
// time; and a second fetch, queued behind that commit.
void WebKitGTKBackend::FlushWebStorage() {
  if (!any_web_view_created_.load())
    return;
  WebKitWebsiteDataManager* manager = LaufeyWebsiteDataManager();
  if (!manager)
    return;
  gint64 deadline = g_get_monotonic_time() + kFlushWebStorageUs;
  bool done = FetchLocalStorage(manager, deadline);
  if (done) {
    RunMainContextUntil(
        std::min(deadline, g_get_monotonic_time() + kLocalStorageCommitUs),
        nullptr);
    done = FetchLocalStorage(manager, deadline);
  }
  if (!done) {
    std::cerr << "laufey: localStorage was not confirmed written within "
              << kFlushWebStorageUs / G_USEC_PER_SEC << " s of the app ending"
              << std::endl;
  }
}

// Whether `a` and `b` are equal, in time that depends only on their lengths.
static bool TokensEqual(const std::string& a, const std::string& b) {
  if (a.size() != b.size())
    return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i)
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

void WebKitGTKBackend::HandleJsMessage(uint32_t window_id,
                                       const char* jsonStr) {
  laufey::ValuePtr msg = json::ParseJson(jsonStr);
  if (!msg || !msg->IsDict())
    return;

  const auto& dict = msg->GetDict();

  // Only the window's top-frame bridge script knows its token (see
  // NewBridgeToken); a sub-frame posting to the handler directly does not.
  // The token proves the top frame; its origin is the one the top frame
  // committed, and must be the one the script reports (CommittedOriginGate).
  std::string expected;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    if (auto* state = GetWindow(window_id))
      expected = state->bridge_token;
  }
  auto tokenIt = dict.find("token");
  if (expected.empty() || tokenIt == dict.end() ||
      !tokenIt->second->IsString() ||
      !TokensEqual(tokenIt->second->GetString(), expected)) {
    return;
  }
  auto originIt = dict.find("origin");
  std::string reported = originIt != dict.end() && originIt->second->IsString()
                             ? originIt->second->GetString()
                             : std::string();
  std::string origin;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    // Held while a navigation is pending (OnMainFrameLoad hands it back if
    // the load ends without committing); dropped from any other document.
    if (state->committed.Decide(reported, jsonStr, &origin) !=
        laufey_common::CommittedOriginGate::Decision::kAccept) {
      return;
    }
  }

  auto callIdIt = dict.find("callId");
  auto methodIt = dict.find("method");
  auto argsIt = dict.find("args");

  if (callIdIt == dict.end() || methodIt == dict.end())
    return;

  // The page's own number for the call, echoed back with the answer. A
  // number the bridge script can't have made (negative, fractional, past
  // 2^53) is not a call.
  uint64_t call_id = 0;
  if (callIdIt->second->IsInt() && callIdIt->second->GetInt() >= 0) {
    call_id = static_cast<uint64_t>(callIdIt->second->GetInt());
  } else if (callIdIt->second->IsDouble()) {
    double d = callIdIt->second->GetDouble();
    if (!(d >= 0 && d <= 9007199254740992.0) ||
        d != static_cast<double>(static_cast<uint64_t>(d)))
      return;
    call_id = static_cast<uint64_t>(d);
  } else {
    return;
  }

  std::string method =
      methodIt->second->IsString() ? methodIt->second->GetString() : "";
  laufey::ValuePtr args =
      (argsIt != dict.end()) ? argsIt->second : laufey::Value::List();

  RuntimeLoader::GetInstance()->OnJsCall(window_id, call_id, method, args,
                                         origin);
}

std::string WebKitGTKBackend::AttributableOrigin(uint32_t window_id) {
  std::lock_guard<std::mutex> lock(windows_mutex_);
  auto* state = GetWindow(window_id);
  return state ? state->committed.AttributableOrigin() : std::string();
}

void WebKitGTKBackend::OnMainFrameLoad(uint32_t window_id,
                                       WebKitLoadEvent event, const char* uri) {
  std::vector<std::string> released;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state)
      return;
    switch (event) {
      case WEBKIT_LOAD_STARTED:
        state->committed.LoadStarted();
        break;
      case WEBKIT_LOAD_REDIRECTED:
        break;
      case WEBKIT_LOAD_COMMITTED:
        // At commit the URI is the committed document's.
        state->committed.Committed(uri ? laufey_common::OriginOfUrl(uri)
                                       : laufey_common::kOpaqueOrigin);
        break;
      case WEBKIT_LOAD_FINISHED:
        // Also after a failed load (WebKitGTK emits FINISHED after
        // load-failed): calls held meanwhile are the shown document's.
        released = state->committed.LoadSettled();
        break;
    }
  }
  for (const std::string& message : released)
    HandleJsMessage(window_id, message.c_str());
}

// ============================================================================
// Application Menu / Context Menu
// ============================================================================
//
// Menu construction lives in backend-common
// (laufey_common::BuildGtkMenuFromValue).

void WebKitGTKBackend::SetApplicationMenu(uint32_t window_id,
                                          laufey_value_t* menu_template,
                                          const laufey_backend_api_t* api,
                                          laufey_menu_click_fn on_click,
                                          void* on_click_data) {
  if (!menu_template)
    return;
  std::vector<laufey_common::MenuEntry> entries =
      laufey_common::ParseMenuTemplate(menu_template, api, false);
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !state->vbox)
      return;

#if LAUFEY_GTK4
    // Remove the old menu bar and its accelerators.
    if (state->menu_bar) {
      laufey_common::RemoveGtkMenuBar(state->window, state->menu_bar);
      laufey_gtk::BoxRemove(state->vbox, state->menu_bar);
      state->menu_bar = nullptr;
    }
    if (entries.empty())
      return;
    // Its accelerators are bound on the window, ahead of the focused widget
    // (the web view), as a native menu bar's.
    GtkWidget* menu_bar = laufey_common::BuildGtkMenuBar(
        state->window, entries, window_id, on_click, on_click_data);
    // At the top (before the web view).
    laufey_gtk::BoxPrepend(state->vbox, menu_bar);
    state->menu_bar = menu_bar;
#else
    // Remove the old menu bar and its accelerators.
    if (state->menu_bar) {
      gtk_container_remove(GTK_CONTAINER(state->vbox), state->menu_bar);
      state->menu_bar = nullptr;
    }
    if (state->accel_group) {
      gtk_window_remove_accel_group(GTK_WINDOW(state->window),
                                    state->accel_group);
      g_object_unref(state->accel_group);
      state->accel_group = nullptr;
    }
    if (entries.empty())
      return;

    // GtkWindow runs accelerators before the focused widget (the web view)
    // sees the key, as a native menu bar's.
    GtkAccelGroup* group = gtk_accel_group_new();
    gtk_window_add_accel_group(GTK_WINDOW(state->window), group);
    state->accel_group = group;
    GtkWidget* menu_bar = laufey_common::BuildGtkMenuFromEntries(
        entries, window_id, on_click, on_click_data, true, group);
    // Pack menu bar at the top (before the webview)
    gtk_box_pack_start(GTK_BOX(state->vbox), menu_bar, FALSE, FALSE, 0);
    gtk_box_reorder_child(GTK_BOX(state->vbox), menu_bar, 0);
    state->menu_bar = menu_bar;
    gtk_widget_show_all(menu_bar);
#endif
  });
}

// menu_snapshot (API 59): the items of a GtkMenuShell as GTK holds them
// now. The id, role and accelerator text come from what the builder
// (backend-common menu_linux.cc) attached to each item: GTK keeps no id, and
// its accelerators are keyvals, not laufey's canonical spelling. The keys
// are menu_linux.cc's.
static constexpr const char kGtkMenuItemIdKey[] = "laufey-menu-id";
static constexpr const char kGtkMenuItemRoleKey[] = "laufey-menu-role";
static constexpr const char kGtkMenuItemAcceleratorKey[] =
    "laufey-menu-accelerator";

#if !LAUFEY_GTK4  // GTK 4: laufey_common::SnapshotGtkMenuBar
static void SnapshotGtkMenu(GtkWidget* shell,
                            std::vector<laufey_common::MenuSnapshotItem>* out,
                            int depth) {
  if (!shell || !GTK_IS_CONTAINER(shell) || depth > 16)
    return;
  GList* children = gtk_container_get_children(GTK_CONTAINER(shell));
  for (GList* l = children; l; l = l->next) {
    GtkWidget* widget = GTK_WIDGET(l->data);
    if (!GTK_IS_MENU_ITEM(widget))
      continue;
    laufey_common::MenuSnapshotItem item;
    item.enabled = gtk_widget_get_sensitive(widget);
    item.visible = gtk_widget_get_visible(widget);
    if (GTK_IS_SEPARATOR_MENU_ITEM(widget)) {
      item.type = laufey_common::MenuSnapshotItem::Type::kSeparator;
      out->push_back(std::move(item));
      continue;
    }
    GtkMenuItem* menu_item = GTK_MENU_ITEM(widget);
    // The label's displayed text: without markup (a destructive item's red)
    // or a mnemonic's underscore.
    GtkWidget* child = gtk_bin_get_child(GTK_BIN(widget));
    if (child && GTK_IS_LABEL(child)) {
      const char* text = gtk_label_get_text(GTK_LABEL(child));
      item.label = text ? text : "";
    } else if (const char* label = gtk_menu_item_get_label(menu_item)) {
      std::string text = label;
      if (gtk_menu_item_get_use_underline(menu_item)) {
        std::string plain;
        for (size_t i = 0; i < text.size(); ++i) {
          if (text[i] == '_' && i + 1 < text.size())
            ++i;
          plain.push_back(text[i]);
        }
        text = plain;
      }
      item.label = text;
    }
    item.checked = GTK_IS_CHECK_MENU_ITEM(widget) &&
                   gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(widget));
    auto data = [widget](const char* key) {
      const char* value =
          static_cast<const char*>(g_object_get_data(G_OBJECT(widget), key));
      return std::string(value ? value : "");
    };
    item.id = data(kGtkMenuItemIdKey);
    item.role = data(kGtkMenuItemRoleKey);
    item.accelerator = data(kGtkMenuItemAcceleratorKey);
    if (GtkWidget* submenu = gtk_menu_item_get_submenu(menu_item)) {
      item.type = laufey_common::MenuSnapshotItem::Type::kSubmenu;
      SnapshotGtkMenu(submenu, &item.children, depth + 1);
    }
    out->push_back(std::move(item));
  }
  g_list_free(children);
}
#endif

std::string WebKitGTKBackend::MenuSnapshot(int32_t kind, uint32_t id) {
  if (kind != LAUFEY_MENU_KIND_APPLICATION)
    return std::string();
  std::string json;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(id);
    if (!state || !state->menu_bar)
      return;
#if LAUFEY_GTK4
    std::vector<laufey_common::MenuSnapshotItem> items =
        laufey_common::SnapshotGtkMenuBar(state->menu_bar);
#else
    std::vector<laufey_common::MenuSnapshotItem> items;
    SnapshotGtkMenu(state->menu_bar, &items, 0);
#endif
    json = laufey_common::MenuSnapshotJson(items);
  });
  return json;
}

void WebKitGTKBackend::ShowContextMenu(uint32_t window_id, int x, int y,
                                       laufey_value_t* menu_template,
                                       const laufey_backend_api_t* api,
                                       laufey_menu_click_fn on_click,
                                       void* on_click_data) {
  if (!menu_template)
    return;
  ShowContextMenuEx(window_id, x, y, menu_template, api, on_click,
                    on_click_data, nullptr, nullptr);
}

void WebKitGTKBackend::ShowContextMenuEx(uint32_t window_id, int x, int y,
                                         laufey_value_t* menu_template,
                                         const laufey_backend_api_t* api,
                                         laufey_menu_click_fn on_click,
                                         void* on_click_data,
                                         laufey_menu_closed_fn on_closed,
                                         void* on_closed_data) {
  // Parsed here: the template is the caller's only for this call.
  auto entries = std::make_shared<std::vector<laufey_common::MenuEntry>>(
      laufey_common::ParseMenuTemplate(menu_template, api, false));
  laufey_common::GtkRunAsync([this, window_id, x, y, entries, on_click,
                              on_click_data, on_closed, on_closed_data] {
    GtkWidget* anchor = nullptr;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state)
        anchor = state->webview ? GTK_WIDGET(state->webview) : state->window;
    }
    laufey_common::ShowGtkContextMenu(anchor, x, y, *entries, window_id,
                                      on_click, on_click_data, on_closed,
                                      on_closed_data);
  });
}

bool WebKitGTKBackend::TestTriggerMenuAccelerator(uint32_t window_id,
                                                  const char* accelerator) {
  bool fired = false;
  gtk_invoke_sync([&] {
    GtkWidget* window = nullptr;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      if (state)
        window = state->window;
    }
    fired = laufey_common::TestTriggerMenuAcceleratorGtk(window, accelerator);
  });
  return fired;
}

// ============================================================================
// DevTools
// ============================================================================

void WebKitGTKBackend::OpenDevTools(uint32_t window_id) {
  if (!laufey_common::LaunchInspectable())
    return;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && state->webview) {
      WebKitWebInspector* inspector =
          webkit_web_view_get_inspector(state->webview);
      if (InspectorCloseGuard* guard = InspectorGuardOf(inspector))
        guard->ApiOpen(g_get_monotonic_time());
      webkit_web_inspector_show(inspector);
    }
  });
}

void WebKitGTKBackend::CloseDevTools(uint32_t window_id) {
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !state->webview)
      return;
    WebKitWebInspector* inspector =
        webkit_web_view_get_inspector(state->webview);
    // A show() may still be answered (an open moments ago, or one still
    // opening): hold the close, so whatever opens next is closed again.
    if (InspectorCloseGuard* guard = InspectorGuardOf(inspector))
      guard->ApiClose(g_get_monotonic_time(),
                      webkit_web_inspector_get_web_view(inspector) != nullptr);
    webkit_web_inspector_close(inspector);
  });
}

bool WebKitGTKBackend::IsDevToolsOpen(uint32_t window_id) {
  bool open = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (!state || !state->webview)
      return;
    // The inspector's own web view exists while it is shown (attached or in
    // its window) or opening, and is dropped when it closes. While a close
    // holds it reads as closed, whatever the engine reopens meanwhile.
    WebKitWebInspector* inspector =
        webkit_web_view_get_inspector(state->webview);
    bool page = webkit_web_inspector_get_web_view(inspector) != nullptr;
    InspectorCloseGuard* guard = InspectorGuardOf(inspector);
    open = guard ? guard->ReadsOpen(g_get_monotonic_time(), page) : page;
  });
  return open;
}

bool WebKitGTKBackend::IsDevToolsEnabled(uint32_t window_id) {
  if (window_id == 0)
    return laufey_common::LaunchInspectable();
  bool enabled = false;
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state && state->webview) {
      enabled = webkit_settings_get_enable_developer_extras(
                    webkit_web_view_get_settings(state->webview)) != FALSE;
    }
  });
  return enabled;
}

// WebKitGTK has no in-memory PDF API; WebKitPrintOperation only writes to a
// GtkPrintSettings output URI, and the write happens in the separate
// WebKitWebProcess -- so the target must be a real filesystem path that
// process can open by name (an fd owned by this UI process, e.g. a memfd's
// /proc/self/fd/N, would resolve against the web process's own fd table and
// name the wrong file or none at all). We print into a private temp file,
// read the bytes back, and delete it; the capi layer owns writing the
// caller's requested output path.
struct PdfPrintData {
  laufey_pdf_result_fn callback;
  void* callback_data;
  std::string output_path;  // temp file the print job writes into
  bool has_error = false;
  std::string error_message;
};

static void on_pdf_print_failed(WebKitPrintOperation* /*op*/, GError* error,
                                gpointer user_data) {
  auto* d = static_cast<PdfPrintData*>(user_data);
  d->has_error = true;
  d->error_message = error && error->message ? error->message : "print failed";
}

static void on_pdf_print_finished(WebKitPrintOperation* op,
                                  gpointer user_data) {
  auto* d = static_cast<PdfPrintData*>(user_data);
  if (d->has_error) {
    d->callback(nullptr, 0, d->error_message.c_str(), d->callback_data);
  } else {
    gchar* contents = nullptr;
    gsize length = 0;
    GError* read_error = nullptr;
    if (g_file_get_contents(d->output_path.c_str(), &contents, &length,
                            &read_error)) {
      d->callback(length ? reinterpret_cast<const uint8_t*>(contents) : nullptr,
                  length, nullptr, d->callback_data);
      g_free(contents);
    } else {
      d->callback(nullptr, 0,
                  read_error && read_error->message ? read_error->message
                                                    : "failed to read PDF",
                  d->callback_data);
    }
    if (read_error)
      g_error_free(read_error);
  }
  unlink(d->output_path.c_str());
  g_object_unref(op);
  delete d;
}

// WebKitPrintOperation prints without a dialog to the printer the settings
// name, and with none named, to the default printer: "Printer not found" on
// a machine with no default printer (no CUPS queue at all, the usual
// desktop). So the job names GTK's "Print to File" printer, which GTK's own
// file print backend (part of libgtk-3) always provides. Its name is
// translated, so it is found by its backend's type, which isn't.
//
// The search has a deadline (kPdfPrinterSearchTimeoutMs): a print backend
// that never finishes listing (a hung CUPS) would otherwise hold the result
// back for good. Whichever of the deadline and the search's end comes first
// settles the callback; the other only releases its reference. Both run on
// the GTK thread, so the struct needs no lock.
static constexpr guint kPdfPrinterSearchTimeoutMs = 10000;

struct PdfPrinterSearch {
  uint32_t window_id;
  laufey_pdf_result_fn callback;
  void* callback_data;
  std::string printer;   // the file printer's name, once found
  bool settled = false;  // the callback has been called (or handed on)
  guint timeout_id = 0;  // the deadline's GSource, while it is pending
  int refs = 2;          // the search's end + the deadline
};

static void pdf_printer_search_unref(PdfPrinterSearch* search) {
  if (--search->refs == 0)
    delete search;
}

// The deadline. GTK thread.
static gboolean file_printer_search_timeout(gpointer data) {
  auto* search = static_cast<PdfPrinterSearch*>(data);
  search->timeout_id = 0;
  if (!search->settled) {
    search->settled = true;
    search->callback(nullptr, 0,
                     "timed out after 10 s looking up GTK's \"Print to "
                     "File\" printer (a print backend did not finish "
                     "listing its printers)",
                     search->callback_data);
  }
  pdf_printer_search_unref(search);
  return G_SOURCE_REMOVE;
}

static gboolean find_file_printer(GtkPrinter* printer, gpointer data) {
  auto* search = static_cast<PdfPrinterSearch*>(data);
  if (search->settled)
    return TRUE;  // the deadline passed: stop listing
  GtkPrintBackend* backend = gtk_printer_get_backend(printer);
  if (!backend ||
      g_strcmp0(G_OBJECT_TYPE_NAME(backend), "GtkPrintBackendFile") != 0)
    return FALSE;
  search->printer = gtk_printer_get_name(printer);
  return TRUE;  // stop: the search ends (file_printer_search_done)
}

// The end of the printer search, found or not (GTK calls it exactly once).
// GTK thread.
static void file_printer_search_done(gpointer data) {
  auto* search = static_cast<PdfPrinterSearch*>(data);
  if (search->timeout_id) {
    g_source_remove(search->timeout_id);
    search->timeout_id = 0;
    pdf_printer_search_unref(search);  // the deadline's reference
  }
  if (!search->settled) {
    search->settled = true;
    if (search->printer.empty()) {
      search->callback(nullptr, 0,
                       "no \"Print to File\" printer: GTK's file print "
                       "backend (printbackends/libprintbackend-file.so, part "
                       "of libgtk-3) is not installed",
                       search->callback_data);
    } else if (g_gtk_backend) {
      g_gtk_backend->PrintToPdfOn(search->window_id, search->printer,
                                  search->callback, search->callback_data);
    } else {
      search->callback(nullptr, 0, "backend is gone", search->callback_data);
    }
  }
  pdf_printer_search_unref(search);  // the search's own reference
}

void WebKitGTKBackend::PrintToPdf(uint32_t window_id,
                                  laufey_pdf_result_fn callback,
                                  void* callback_data) {
  if (!callback)
    return;
  gtk_invoke_sync([&] {
    // The callback is a user FnOnce that may re-enter backend APIs taking
    // windows_mutex_ (non-recursive), so it is never called under the lock:
    // the lookup only records whether the window exists.
    bool found;
    {
      std::lock_guard<std::mutex> lock(windows_mutex_);
      auto* state = GetWindow(window_id);
      found = state && state->webview;
    }
    if (!found) {
      callback(nullptr, 0, "window not found", callback_data);
      return;
    }
    // Asynchronous: GTK lists the printers it already knows at once (the
    // file printer among them, which ends the search there), and a slow
    // backend (CUPS) never holds up this thread. The deadline settles the
    // callback if the search never ends.
    auto* search =
        new PdfPrinterSearch{window_id, callback, callback_data, std::string()};
    search->timeout_id = g_timeout_add(kPdfPrinterSearchTimeoutMs,
                                       file_printer_search_timeout, search);
    gtk_enumerate_printers(find_file_printer, search, file_printer_search_done,
                           FALSE);
  });
}

void WebKitGTKBackend::PrintToPdfOn(uint32_t window_id,
                                    const std::string& printer,
                                    laufey_pdf_result_fn callback,
                                    void* callback_data) {
  // Scope the lock to the lookup only: the callback is an arbitrary user
  // FnOnce that may re-enter backend APIs taking this same non-recursive
  // mutex on this thread (the "failed" signal can fire synchronously from
  // webkit_print_operation_print below). Using the webview after unlock is
  // safe because window teardown also runs on this (main) thread. The window
  // is looked up again: it may have closed during the printer search.
  WebKitWebView* webview = nullptr;
  {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    auto* state = GetWindow(window_id);
    if (state)
      webview = state->webview;
  }
  if (!webview) {
    callback(nullptr, 0, "window not found", callback_data);
    return;
  }
  // WebKitGTK crashes in webkit_print_operation_print on a web view that has
  // never been asked to load anything (no URI: its web process hasn't
  // started; seen with 2.50 on Ubuntu 22.04). Once a load has been asked
  // for, even one still in flight, it prints (a blank page until the load
  // commits), so only that state is refused.
  if (!webkit_web_view_get_uri(webview)) {
    callback(nullptr, 0, "nothing has been loaded in the window yet",
             callback_data);
    return;
  }

  // Private (0600, unpredictable name) temp file for the print output;
  // close the fd right away -- the web process opens the file by path.
  gchar* tmp_path = nullptr;
  GError* tmp_error = nullptr;
  int tmp_fd = g_file_open_tmp("laufey-pdf-XXXXXX", &tmp_path, &tmp_error);
  if (tmp_fd < 0) {
    callback(nullptr, 0,
             tmp_error && tmp_error->message ? tmp_error->message
                                             : "failed to create temp file",
             callback_data);
    if (tmp_error)
      g_error_free(tmp_error);
    return;
  }
  close(tmp_fd);

  auto* d = new PdfPrintData{callback, callback_data, tmp_path, false, ""};
  gchar* uri = g_filename_to_uri(tmp_path, nullptr, nullptr);
  g_free(tmp_path);
  if (!uri) {
    // Cannot happen for g_file_open_tmp's absolute path, but stay safe.
    callback(nullptr, 0, "invalid temp file path", callback_data);
    unlink(d->output_path.c_str());
    delete d;
    return;
  }

  GtkPrintSettings* settings = gtk_print_settings_new();
  gtk_print_settings_set_printer(settings, printer.c_str());
  gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_OUTPUT_URI, uri);
  gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_OUTPUT_FILE_FORMAT,
                         "pdf");
  g_free(uri);

  WebKitPrintOperation* op = webkit_print_operation_new(webview);
  webkit_print_operation_set_print_settings(op, settings);
  g_object_unref(settings);

  // "finished" is WebKitPrintOperation's guaranteed completion signal: it is
  // emitted for every terminated operation, and always AFTER "failed" when an
  // error occurred (WebKit forwards GtkPrintOperation's always-emitted "done"
  // signal). So on_pdf_print_finished is the single owner of invoking the
  // callback, deleting the temp file, unref-ing `op`, and freeing `d` -- the
  // same "completion callback always fires" contract the macOS backend
  // relies on. "failed" only records the error for that handler to report.
  g_signal_connect(op, "failed", G_CALLBACK(on_pdf_print_failed), d);
  g_signal_connect(op, "finished", G_CALLBACK(on_pdf_print_finished), d);

  webkit_print_operation_print(op);
}

// ============================================================================
// Dialog
// ============================================================================

int WebKitGTKBackend::ShowDialog(uint32_t /*window_id*/, int dialog_type,
                                 const std::string& title,
                                 const std::string& message,
                                 const std::string& default_value,
                                 char** out_input_value) {
  // Native modal must run on the GTK main thread. gtk_invoke_sync blocks the
  // calling (runtime) thread until the modal's nested loop returns on main.
  int result = 0;
  gtk_invoke_sync([&] {
    result = laufey_common::ShowDialogLinux(dialog_type, title, message,
                                            default_value, out_input_value);
  });
  return result;
}

// ============================================================================
// Dock / taskbar (Linux — X11 urgency hint)
// ============================================================================

void WebKitGTKBackend::BounceDock(int /*type*/) {
  // X11 urgency hint is binary (no informational vs critical). Set it on
  // every LAUFEY window; the WM surfaces attention (flash the taskbar button,
  // highlight the window in overview, etc.).
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> lock(windows_mutex_);
    for (auto& [wid, state] : windows_) {
      if (!state.window)
        continue;
#if LAUFEY_GTK4
      laufey_common::X11SetUrgent(state.window, true);
#else
      gtk_window_set_urgency_hint(GTK_WINDOW(state.window), TRUE);
#endif
    }
  });
}

// Badge: the launcher's count where a dock reads LauncherEntry
// (laufey_common::SetLauncherEntryBadge), else a title prefix (the
// saved-titles map lives in laufey_common::ApplyTitlePrefixBadge).
void WebKitGTKBackend::SetDockBadge(const char* badge_or_null) {
  std::string badge =
      (badge_or_null && *badge_or_null) ? std::string(badge_or_null) : "";
  if (laufey_common::SetLauncherEntryBadge(badge))
    badge.clear();  // the launcher shows it: no title prefix
  gtk_invoke_sync([&] {
    std::lock_guard<std::mutex> wlock(windows_mutex_);
    for (auto& [wid, state] : windows_) {
      if (!state.window)
        continue;
      GtkWindow* gw = GTK_WINDOW(state.window);
      const char* current = gtk_window_get_title(gw);
      std::string next = laufey_common::ApplyTitlePrefixBadge(
          wid, current ? std::string(current) : std::string(), badge);
      gtk_window_set_title(gw, next.c_str());
    }
  });
}

// ============================================================================
// Tray / status bar (Linux) — libappindicator if available
// ============================================================================

// Thin trampolines over backend-common/src/tray_linux.cc.

uint32_t WebKitGTKBackend::CreateTrayIcon() {
  return laufey_common::CreateTrayIconLinux();
}
void WebKitGTKBackend::DestroyTrayIcon(uint32_t tray_id) {
  laufey_common::DestroyTrayIconLinux(tray_id);
}
void WebKitGTKBackend::SetTrayIcon(uint32_t tray_id, const void* png_bytes,
                                   size_t len) {
  laufey_common::SetTrayIconLinux(tray_id, png_bytes, len);
}
void WebKitGTKBackend::SetTrayTooltip(uint32_t tray_id,
                                      const char* tooltip_or_null) {
  laufey_common::SetTrayTooltipLinux(tray_id, tooltip_or_null);
}
void WebKitGTKBackend::SetTrayMenu(uint32_t tray_id,
                                   laufey_value_t* menu_template,
                                   const laufey_backend_api_t* api,
                                   laufey_menu_click_fn on_click,
                                   void* on_click_data) {
  laufey_common::SetTrayMenuLinux(tray_id, menu_template, api, on_click,
                                  on_click_data);
}
void WebKitGTKBackend::SetTrayClickHandler(uint32_t tray_id,
                                           laufey_tray_click_fn handler,
                                           void* user_data) {
  laufey_common::SetTrayClickHandlerLinux(tray_id, handler, user_data);
}

// ============================================================================
// Notifications (WebKitGTK Linux)
// ============================================================================
//
// Thin trampolines over backend-common (laufey_notifications.h: the
// org.freedesktop.Notifications D-Bus client).

uint32_t WebKitGTKBackend::ShowNotification(
    laufey_value_t* options, const laufey_backend_api_t* api,
    laufey_notification_event_fn on_event, void* user_data) {
  laufey_common::NotificationOptions opts =
      laufey_common::ParseNotificationOptions(options, api);
  return laufey_common::ShowNotification(opts, on_event, user_data);
}

void WebKitGTKBackend::CloseNotification(uint32_t notification_id) {
  laufey_common::CloseNotification(notification_id);
}

// ============================================================================
// Custom URL scheme handling (in-process transport)
// ============================================================================
//
// Serves "app" and every scheme the embedder registered through
// register_scheme_handler. Each one is registered on the default
// WebKitWebContext as secure (isSecureContext, crypto.subtle) and CORS-enabled
// (a page on another origin may fetch it with CORS headers); with a host in
// the URL WebKit gives it a `<scheme>://<host>` origin and per-origin storage.

namespace {

// Exchange wrapping a WebKitURISchemeRequest. The response body is a
// laufey_common::SchemeBodyWriter's stream, handed to WebKit (on the GTK main
// thread) with the head: the runtime's writes append to it and return at
// once, whatever WebKit has read so far, and WebKit reads it from the GTK
// main loop. (A pipe used to sit here: its write blocked the runtime's event
// loop whenever 64 KiB were unread.) A page that stops reading makes the
// next write fail; a body that grows past kSchemeBodyMaxQueued unread fails
// the response, as on WebView2.
//
// The request body is buffered before the exchange is created (see
// OnAppSchemeRequest), so ReadRequestBody is a non-blocking copy, as on the
// other backends.
class LinuxSchemeExchange : public SchemeExchangeBase {
 public:
  LinuxSchemeExchange(WebKitURISchemeRequest* request,
                      std::vector<uint8_t> request_body)
      : request_(WEBKIT_URI_SCHEME_REQUEST(g_object_ref(request))),
        request_body_(std::move(request_body)),
        body_(std::make_shared<laufey_common::SchemeBodyWriter>()),
        gate_(std::make_shared<laufey_common::SchemeCancelGate>()) {
    // WebKit let the body stream go before it ended: the page aborted the
    // request (or the document / window went away). WebKitGTK says nothing
    // about a request cancelled before its head was sent, so a cancel is
    // only seen once the head is.
    std::shared_ptr<laufey_common::SchemeCancelGate> gate = gate_;
    LinuxSchemeExchange* self = this;
    body_->SetReaderGoneHandler([gate, self] {
      gate->Cancel(
          [self] { RuntimeLoader::GetInstance()->DispatchSchemeCancel(self); });
    });
  }

  ~LinuxSchemeExchange() override {
    body_->End();
    if (request_)
      g_object_unref(request_);
  }

  intptr_t ReadRequestBody(uint8_t* buf, size_t cap) override {
    if (cap == 0)
      return 0;
    size_t remaining = request_body_.size() - req_cursor_;
    if (remaining == 0)
      return 0;
    size_t n = std::min(cap, remaining);
    memcpy(buf, request_body_.data() + req_cursor_, n);
    req_cursor_ += n;
    return static_cast<intptr_t>(n);
  }

  void Begin(int status, const char* headers, size_t headers_len) override {
    began_ = true;
    auto* d = new BeginData;
    d->request = WEBKIT_URI_SCHEME_REQUEST(g_object_ref(request_));
    d->body = body_;
    d->status = status;
    d->headers = LaufeyParseFlatHeaders(headers, headers_len);
    g_idle_add(BeginOnMain, d);
  }

  // Never blocks (see the class comment).
  intptr_t WriteResponse(const uint8_t* buf, size_t len) override {
    return body_->Write(buf, len);
  }

  void Finish() override {
    // No on_cancel from now on (and one in progress has returned).
    gate_->Finish();
    body_->End();  // EOF for WebKit, after what was written
    if (!began_) {
      // Finished without a head: no response, so the request fails (it was
      // never finished at all, which left the page's request pending).
      g_idle_add(FailOnMain, g_object_ref(request_));
    }
    delete this;
  }

 private:
  struct BeginData {
    WebKitURISchemeRequest* request;
    // Shared: the exchange may finish before this runs.
    std::shared_ptr<laufey_common::SchemeBodyWriter> body;
    int status;
    std::vector<std::pair<std::string, std::string>> headers;
  };

  static gboolean FailOnMain(gpointer data) {
    auto* request = static_cast<WebKitURISchemeRequest*>(data);
    GError* error =
        g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                            "the scheme handler finished without a response");
    webkit_uri_scheme_request_finish_error(request, error);
    g_error_free(error);
    g_object_unref(request);
    return G_SOURCE_REMOVE;
  }

  static gboolean BeginOnMain(gpointer data) {
    auto* d = static_cast<BeginData*>(data);
    // On the GTK main thread: WebKit reads the stream from this context.
    GInputStream* stream = d->body->CreateStream();
    WebKitURISchemeResponse* resp = webkit_uri_scheme_response_new(stream, -1);
    webkit_uri_scheme_response_set_status(resp, d->status, nullptr);
    SoupMessageHeaders* hdrs =
        soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
    for (const auto& [k, v] : d->headers) {
      soup_message_headers_append(hdrs, k.c_str(), v.c_str());
      // WebKit takes the response's MIME type from the content type set on
      // the WebKitURISchemeResponse, not from the HTTP header list. Without
      // it the type is empty, the default response policy treats the
      // navigation as a download, and the load fails with "Frame load
      // interrupted" — so mirror the Content-Type header into it.
      if (g_ascii_strcasecmp(k.c_str(), "content-type") == 0) {
        webkit_uri_scheme_response_set_content_type(resp, v.c_str());
      }
    }
    // set_http_headers takes ownership of `hdrs`.
    webkit_uri_scheme_response_set_http_headers(resp, hdrs);
    // For the navigation's response policy (a download from the app's
    // scheme, scheme_download.h), which WebKit asks once it has this.
    if (const char* uri = webkit_uri_scheme_request_get_uri(d->request))
      laufey_common::SchemeResponseNotes::Instance().NoteResponse(uri,
                                                                  d->headers);
    webkit_uri_scheme_request_finish_with_response(d->request, resp);
    g_object_unref(resp);
    // WebKit holds the stream now; when it lets go (the load ended or was
    // cancelled) the stream closes and the next write fails.
    g_object_unref(stream);
    g_object_unref(d->request);
    delete d;
    return G_SOURCE_REMOVE;
  }

  WebKitURISchemeRequest* request_;
  std::vector<uint8_t> request_body_;
  size_t req_cursor_ = 0;
  std::shared_ptr<laufey_common::SchemeBodyWriter> body_;
  std::shared_ptr<laufey_common::SchemeCancelGate> gate_;
  // Begin and Finish come from the runtime's thread, in that order.
  bool began_ = false;
};

// A scheme request whose body is still being read (see OnAppSchemeRequest).
struct PendingSchemeRequest {
  WebKitURISchemeRequest* request;  // owned reference
  std::string method;
  std::string uri;
  std::string flat_headers;
  std::vector<uint8_t> body;
};

// Hand a request (with its complete body) to the runtime. Takes `pending`.
void DispatchPendingSchemeRequest(PendingSchemeRequest* pending) {
  // window_id is unused by the desktop bridge (it serves a single named
  // channel), so 0 is fine.
  auto* exchange =
      new LinuxSchemeExchange(pending->request, std::move(pending->body));
  RuntimeLoader::GetInstance()->DispatchSchemeRequest(
      0, exchange, pending->method, pending->uri, pending->flat_headers);
  g_object_unref(pending->request);
  delete pending;
}

#if WEBKIT_CHECK_VERSION(2, 40, 0)
// Bytes requested per asynchronous read of a request body.
constexpr gsize kSchemeBodyChunk = 256 * 1024;

void ReadSchemeRequestBodyChunk(GInputStream* body,
                                PendingSchemeRequest* pending);

// Completion of one body read, on the GTK main thread: append the chunk and
// read on, dispatch at end of stream, or fail the request on a read error
// (forwarding a truncated body would be worse than failing the fetch).
void OnSchemeRequestBodyChunk(GObject* source, GAsyncResult* result,
                              gpointer data) {
  GInputStream* body = G_INPUT_STREAM(source);
  auto* pending = static_cast<PendingSchemeRequest*>(data);
  GError* error = nullptr;
  GBytes* chunk = g_input_stream_read_bytes_finish(body, result, &error);
  if (!chunk) {
    std::cerr << "laufey: failed to read the request body of "
              << pending->method << " " << pending->uri << ": "
              << (error ? error->message : "unknown error") << std::endl;
    if (error) {
      webkit_uri_scheme_request_finish_error(pending->request, error);
      g_error_free(error);
    } else {
      GError* fallback = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                             "failed to read the request body");
      webkit_uri_scheme_request_finish_error(pending->request, fallback);
      g_error_free(fallback);
    }
    g_object_unref(pending->request);
    delete pending;
    g_object_unref(body);
    return;
  }
  gsize size = 0;
  const auto* bytes =
      static_cast<const uint8_t*>(g_bytes_get_data(chunk, &size));
  if (size == 0) {
    // End of stream.
    g_bytes_unref(chunk);
    g_object_unref(body);
    DispatchPendingSchemeRequest(pending);
    return;
  }
  if (!laufey_common::RequestBodyFits(pending->body.size(), size)) {
    // Past the cap the request fails (the page's fetch rejects) without
    // reaching the runtime, rather than the whole body being held.
    std::cerr << "laufey: the request body of " << pending->method << " "
              << pending->uri << " is larger than "
              << (laufey_common::kMaxRequestBodyBytes >> 20)
              << " MiB; failing the request" << std::endl;
    GError* too_large =
        g_error_new_literal(G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE,
                            "the request body is too large");
    webkit_uri_scheme_request_finish_error(pending->request, too_large);
    g_error_free(too_large);
    g_bytes_unref(chunk);
    g_object_unref(pending->request);
    delete pending;
    g_object_unref(body);
    return;
  }
  pending->body.insert(pending->body.end(), bytes, bytes + size);
  g_bytes_unref(chunk);
  ReadSchemeRequestBodyChunk(body, pending);
}

void ReadSchemeRequestBodyChunk(GInputStream* body,
                                PendingSchemeRequest* pending) {
  g_input_stream_read_bytes_async(body, kSchemeBodyChunk, G_PRIORITY_DEFAULT,
                                  nullptr, OnSchemeRequestBodyChunk, pending);
}
#endif  // WEBKIT_CHECK_VERSION(2, 40, 0)

// Runs on the GTK main thread. The request body (POST/PUT/PATCH from the page)
// is exposed by WebKitGTK >= 2.40 as a GInputStream; it is read to the end
// with asynchronous reads — never blocking the main loop — and the request is
// dispatched to the runtime once it is complete, so ReadRequestBody is a plain
// copy (the WKWebView, WebView2 and CEF backends buffer the body up front
// too). A request without a body (NULL stream) is dispatched at once. Built
// against WebKitGTK < 2.40, which has no body accessor, every request is
// forwarded with an empty body.
void OnAppSchemeRequest(WebKitURISchemeRequest* request, gpointer) {
  const char* uri = webkit_uri_scheme_request_get_uri(request);
  const char* method = webkit_uri_scheme_request_get_http_method(request);
  std::vector<std::pair<std::string, std::string>> headers;
  SoupMessageHeaders* req_headers =
      webkit_uri_scheme_request_get_http_headers(request);
  if (req_headers) {
    SoupMessageHeadersIter it;
    soup_message_headers_iter_init(&it, req_headers);
    const char* name;
    const char* value;
    while (soup_message_headers_iter_next(&it, &name, &value)) {
      headers.emplace_back(name, value);
    }
  }
  auto* pending = new PendingSchemeRequest;
  pending->request = WEBKIT_URI_SCHEME_REQUEST(g_object_ref(request));
  pending->method = method ? method : "GET";
  pending->uri = uri ? uri : "";
  pending->flat_headers = LaufeyFlattenHeaders(headers);
  laufey_common::SchemeResponseNotes::Instance().NoteRequest(
      pending->uri, pending->method, pending->flat_headers);
#if WEBKIT_CHECK_VERSION(2, 40, 0)
  // (transfer full), NULL when the request has no body.
  if (GInputStream* body = webkit_uri_scheme_request_get_http_body(request)) {
    ReadSchemeRequestBodyChunk(body, pending);
    return;
  }
#endif
  DispatchPendingSchemeRequest(pending);
}

}  // namespace

void WebKitGTKBackend::RegisterSchemeHandler(const std::string& scheme) {
  if (!laufey_common::IsValidSchemeName(scheme)) {
    std::cerr << "laufey: ignoring invalid URL scheme name \"" << scheme
              << "\" passed to register_scheme_handler" << std::endl;
    return;
  }
  std::string normalized = laufey_common::NormalizeSchemeName(scheme);
  bool added = laufey_common::SchemeRegistry::GetInstance()->Add(normalized);
  if (added && any_web_view_created_.load()) {
    // WebKitGTK applies the registration to existing web views too (the
    // schemes live on the shared web context), but the other engines do not;
    // flag the portability hazard.
    std::cerr << "laufey: scheme \"" << normalized
              << "\" was registered after a window was created; WebKitGTK "
                 "serves it, but other backends will not (register schemes "
                 "before the first window)"
              << std::endl;
  }

  // Register on the web context shared by all webviews (LaufeyWebContext).
  // Must run on the GTK main thread; the runtime calls this from its own
  // thread. Window creation is queued on the same main loop, so a scheme
  // registered before the first CreateWindow is installed before that window's
  // web view exists.
  g_idle_add(
      [](gpointer) -> gboolean {
        // Main thread only. Install every registered scheme that isn't yet
        // known to WebKit — the built-in "app" included, so it is served
        // whether or not the runtime registered it by name (as the other
        // backends do). Each name is registered exactly once; a second
        // registration of the same name is an error.
        static std::set<std::string> installed;
        WebKitWebContext* ctx = LaufeyWebContext();
        WebKitSecurityManager* sm =
            webkit_web_context_get_security_manager(ctx);
        for (const std::string& s :
             laufey_common::SchemeRegistry::GetInstance()->Snapshot()) {
          if (!installed.insert(s).second) {
            continue;
          }
          webkit_web_context_register_uri_scheme(
              ctx, s.c_str(), OnAppSchemeRequest, nullptr, nullptr);
          webkit_security_manager_register_uri_scheme_as_secure(sm, s.c_str());
          webkit_security_manager_register_uri_scheme_as_cors_enabled(
              sm, s.c_str());
        }
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

// ============================================================================
// Factory Function
// ============================================================================

LaufeyBackend* CreateLaufeyBackend() {
  return new WebKitGTKBackend();
}
