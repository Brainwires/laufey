// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// GTK 3 and GTK 4 from one source (CMake's LAUFEY_GTK; see
// backend-common/CMakeLists.txt). The WebKitGTK backend builds against GTK 4
// and WebKitGTK 6.0 by default and against GTK 3 and webkit2gtk-4.1 for
// distributions without WebKitGTK 6.0; the CEF backend is always GTK 3
// (Chromium's own toolkit). Include this instead of <gtk/gtk.h>.
//
// Here: LAUFEY_GTK4, and the calls that differ only in spelling between the
// two (a toplevel's surface, a container's child, an entry's text, the
// monitor list). Where GTK 4 is built differently the code is in
// `#if LAUFEY_GTK4` blocks or in a file of its own: menus
// (menu_gtk4_linux.cc: GMenuModel and GtkPopoverMenu for GtkMenu), input
// (event controllers for the "*-event" signals), drag and drop (GdkDrag /
// GdkDrop), the clipboard (GdkClipboard), and what GTK 4 no longer wraps of
// X11 (window_x11_gtk4_linux.cc: a toplevel's position and its EWMH hints).
//
// Header-only. GTK thread, like GTK itself.

#ifndef LAUFEY_GTK_H_
#define LAUFEY_GTK_H_

#include <gtk/gtk.h>

#if GTK_MAJOR_VERSION >= 4
#define LAUFEY_GTK4 1
#else
#define LAUFEY_GTK4 0
#endif

#if LAUFEY_GTK4
// A toplevel's window-system surface: GdkSurface in GTK 4, GdkWindow in 3.
typedef GdkSurface LaufeyGdkSurface;
#else
typedef GdkWindow LaufeyGdkSurface;
#endif

namespace laufey_gtk {

// Whether `display` is GDK's Wayland / X11 backend, by type name: no
// windowing header (gdkx.h pulls in Xlib, whose macros break other code).
inline bool IsWaylandDisplay(GdkDisplay* display) {
  return display &&
         g_strcmp0(G_OBJECT_TYPE_NAME(display), "GdkWaylandDisplay") == 0;
}
inline bool IsX11Display(GdkDisplay* display) {
  return display &&
         g_strcmp0(G_OBJECT_TYPE_NAME(display), "GdkX11Display") == 0;
}

// gtk_init_check without arguments (GTK 4 takes none).
inline bool InitCheck() {
#if LAUFEY_GTK4
  return gtk_init_check();
#else
  return gtk_init_check(nullptr, nullptr);
#endif
}

// Runs the default main context until nothing is pending.
inline void DrainEvents() {
  while (g_main_context_pending(nullptr))
    g_main_context_iteration(nullptr, FALSE);
}

// The surface of a realized widget's toplevel, or NULL.
inline LaufeyGdkSurface* SurfaceOf(GtkWidget* widget) {
  if (!widget)
    return nullptr;
#if LAUFEY_GTK4
  GtkNative* native = gtk_widget_get_native(widget);
  return native ? gtk_native_get_surface(native) : nullptr;
#else
  return gtk_widget_get_window(widget);
#endif
}

// The toplevel a widget is in (the widget itself when it is one), or NULL
// for a widget in no window.
inline GtkWidget* ToplevelOf(GtkWidget* widget) {
  if (!widget)
    return nullptr;
#if LAUFEY_GTK4
  GtkRoot* root = gtk_widget_get_root(widget);
  return root ? GTK_WIDGET(root) : nullptr;
#else
  GtkWidget* top = gtk_widget_get_toplevel(widget);
  return top && gtk_widget_is_toplevel(top) ? top : nullptr;
#endif
}

// Destroys a toplevel (a window or a dialog).
inline void DestroyWindow(GtkWidget* window) {
  if (!window)
    return;
#if LAUFEY_GTK4
  gtk_window_destroy(GTK_WINDOW(window));
#else
  gtk_widget_destroy(window);
#endif
}

// Shows a toplevel and everything in it. GTK 4 widgets are visible unless
// hidden, so only the toplevel needs showing there.
inline void ShowAll(GtkWidget* window) {
#if LAUFEY_GTK4
  gtk_widget_set_visible(window, TRUE);
#else
  gtk_widget_show_all(window);
#endif
}

// Sets a window's only child.
inline void SetWindowChild(GtkWidget* window, GtkWidget* child) {
#if LAUFEY_GTK4
  gtk_window_set_child(GTK_WINDOW(window), child);
#else
  gtk_container_add(GTK_CONTAINER(window), child);
#endif
}

// Appends to a vertical box (a GtkBox, or the window's content box, which
// in GTK 4 is a widget with a layout of its own: laufey_window.h);
// `expand` gives the child the box's spare height (the web view in the
// window's column). GTK 4: a box's children are its widget children.
inline void BoxAppend(GtkWidget* box, GtkWidget* child, bool expand = false) {
#if LAUFEY_GTK4
  if (expand)
    gtk_widget_set_vexpand(child, TRUE);
  gtk_widget_insert_before(child, box, nullptr);
#else
  gtk_box_pack_start(GTK_BOX(box), child, expand, expand, 0);
#endif
}

// Puts `child` first in such a box (a menu bar above the web view).
inline void BoxPrepend(GtkWidget* box, GtkWidget* child) {
#if LAUFEY_GTK4
  gtk_widget_insert_after(child, box, nullptr);
#else
  gtk_box_pack_start(GTK_BOX(box), child, FALSE, FALSE, 0);
  gtk_box_reorder_child(GTK_BOX(box), child, 0);
#endif
}

// Takes `child` out of such a box (dropping the box's reference).
inline void BoxRemove(GtkWidget* box, GtkWidget* child) {
#if LAUFEY_GTK4
  (void)box;
  gtk_widget_unparent(child);
#else
  gtk_container_remove(GTK_CONTAINER(box), child);
#endif
}

// Adds to a GtkBox as gtk_container_add does (GTK 3), at the end.
inline void BoxAdd(GtkWidget* box, GtkWidget* child) {
#if LAUFEY_GTK4
  gtk_widget_insert_before(child, box, nullptr);
#else
  gtk_container_add(GTK_CONTAINER(box), child);
#endif
}

inline const char* EntryText(GtkWidget* entry) {
#if LAUFEY_GTK4
  return gtk_editable_get_text(GTK_EDITABLE(entry));
#else
  return gtk_entry_get_text(GTK_ENTRY(entry));
#endif
}

inline void SetEntryText(GtkWidget* entry, const char* text) {
#if LAUFEY_GTK4
  gtk_editable_set_text(GTK_EDITABLE(entry), text ? text : "");
#else
  gtk_entry_set_text(GTK_ENTRY(entry), text ? text : "");
#endif
}

// The size of a window's content (what gtk_window_get_size answers in GTK 3:
// without the client-side title bar and shadows). GTK 4 has no such call;
// there it is the allocation of the window's child, and before the first
// allocation the default size the window was given.
inline void WindowContentSize(GtkWindow* window, int* width, int* height) {
  int w = 0, h = 0;
#if LAUFEY_GTK4
  GtkWidget* child = gtk_window_get_child(window);
  if (child && gtk_widget_get_width(child) > 0 &&
      gtk_widget_get_height(child) > 0) {
    w = gtk_widget_get_width(child);
    h = gtk_widget_get_height(child);
  } else {
    gtk_window_get_default_size(window, &w, &h);
  }
#else
  gtk_window_get_size(window, &w, &h);
#endif
  if (width)
    *width = w;
  if (height)
    *height = h;
}

// The display's monitors, by index.
inline int MonitorCount(GdkDisplay* display) {
#if LAUFEY_GTK4
  return static_cast<int>(
      g_list_model_get_n_items(gdk_display_get_monitors(display)));
#else
  return gdk_display_get_n_monitors(display);
#endif
}

// Borrowed: valid while the monitor is connected.
inline GdkMonitor* MonitorAt(GdkDisplay* display, int index) {
#if LAUFEY_GTK4
  if (index < 0)
    return nullptr;
  gpointer item = g_list_model_get_item(gdk_display_get_monitors(display),
                                        static_cast<guint>(index));
  if (!item)
    return nullptr;
  // The list keeps its own reference.
  g_object_unref(item);
  return GDK_MONITOR(item);
#else
  return gdk_display_get_monitor(display, index);
#endif
}

}  // namespace laufey_gtk

#endif  // LAUFEY_GTK_H_
