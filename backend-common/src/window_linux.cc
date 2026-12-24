// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// GTK window size and decorations for the WebView backend (GTK 3 and
// GTK 4, laufey_gtk.h); see laufey_window.h.

#include "laufey_gtk.h"
#if !LAUFEY_GTK4 && defined(GDK_WINDOWING_WAYLAND)
#include <gdk/gdkwayland.h>
#endif

#include <functional>

#include "laufey_overlay.h"
#include "laufey_window.h"

namespace laufey_common {

namespace {

// LinuxNewContentBox's type: a column whose natural size is its minimum. A
// GtkBox in GTK 3; in GTK 4, where a GtkBox is sized by a layout manager that
// can't be subclassed (GtkBoxLayout is final), a plain widget with a layout
// manager of its own.
#if LAUFEY_GTK4
struct LaufeyContentBox {
  GtkWidget parent;
};
struct LaufeyContentBoxClass {
  GtkWidgetClass parent_class;
};

G_DEFINE_TYPE(LaufeyContentBox, laufey_content_box, GTK_TYPE_WIDGET)
#else
struct LaufeyContentBox {
  GtkBox parent;
};
struct LaufeyContentBoxClass {
  GtkBoxClass parent_class;
};

G_DEFINE_TYPE(LaufeyContentBox, laufey_content_box, GTK_TYPE_BOX)

GtkWidgetClass* ContentBoxParent() {
  return GTK_WIDGET_CLASS(laufey_content_box_parent_class);
}
#endif

#if LAUFEY_GTK4

// The size callback of a content box (LinuxContentBoxOnSize).
constexpr char kContentBoxSizeKey[] = "laufey-content-box-size";

// The content box's layout manager. A column: every child at its minimum
// height, the rest of the height shared by the children that expand (the
// web view's overlay), and a natural size equal to the minimum.
struct LaufeyColumnLayout {
  GtkLayoutManager parent;
};
struct LaufeyColumnLayoutClass {
  GtkLayoutManagerClass parent_class;
};

G_DEFINE_TYPE(LaufeyColumnLayout, laufey_column_layout, GTK_TYPE_LAYOUT_MANAGER)

void ColumnMeasure(GtkLayoutManager*, GtkWidget* widget,
                   GtkOrientation orientation, int for_size, int* minimum,
                   int* natural, int* minimum_baseline,
                   int* natural_baseline) {
  int total = 0;
  for (GtkWidget* child = gtk_widget_get_first_child(widget); child;
       child = gtk_widget_get_next_sibling(child)) {
    if (!gtk_widget_should_layout(child))
      continue;
    int child_min = 0;
    // Each child is asked for its own minimum (never height-for-width of
    // the column's: a child's minimum must not depend on its siblings').
    gtk_widget_measure(child, orientation, -1, &child_min, nullptr, nullptr,
                       nullptr);
    if (orientation == GTK_ORIENTATION_VERTICAL)
      total += child_min;
    else
      total = MAX(total, child_min);
  }
  (void)for_size;
  *minimum = total;
  *natural = total;
  *minimum_baseline = -1;
  *natural_baseline = -1;
}

void ColumnAllocate(GtkLayoutManager*, GtkWidget* widget, int width,
                    int height, int /*baseline*/) {
  int fixed = 0, expanding = 0;
  for (GtkWidget* child = gtk_widget_get_first_child(widget); child;
       child = gtk_widget_get_next_sibling(child)) {
    if (!gtk_widget_should_layout(child))
      continue;
    int child_min = 0;
    gtk_widget_measure(child, GTK_ORIENTATION_VERTICAL, width, &child_min,
                       nullptr, nullptr, nullptr);
    fixed += child_min;
    if (gtk_widget_compute_expand(child, GTK_ORIENTATION_VERTICAL))
      expanding++;
  }
  int spare = MAX(0, height - fixed);
  int y = 0;
  for (GtkWidget* child = gtk_widget_get_first_child(widget); child;
       child = gtk_widget_get_next_sibling(child)) {
    if (!gtk_widget_should_layout(child))
      continue;
    int child_height = 0;
    gtk_widget_measure(child, GTK_ORIENTATION_VERTICAL, width, &child_height,
                       nullptr, nullptr, nullptr);
    if (expanding > 0 &&
        gtk_widget_compute_expand(child, GTK_ORIENTATION_VERTICAL)) {
      int share = spare / expanding;
      spare -= share;
      expanding--;
      child_height += share;
    }
    GtkAllocation allocation = {0, y, width, child_height};
    gtk_widget_size_allocate(child, &allocation, -1);
    y += child_height;
  }
  auto* fn = static_cast<std::function<void(int, int)>*>(
      g_object_get_data(G_OBJECT(widget), kContentBoxSizeKey));
  if (fn && *fn)
    (*fn)(width, height);
}

void laufey_column_layout_class_init(LaufeyColumnLayoutClass* klass) {
  GtkLayoutManagerClass* layout = GTK_LAYOUT_MANAGER_CLASS(klass);
  layout->measure = ColumnMeasure;
  layout->allocate = ColumnAllocate;
}

void laufey_column_layout_init(LaufeyColumnLayout*) {}

// A widget with children lets go of them when it is disposed.
void ContentBoxDispose(GObject* object) {
  GtkWidget* widget = GTK_WIDGET(object);
  while (GtkWidget* child = gtk_widget_get_first_child(widget))
    gtk_widget_unparent(child);
  G_OBJECT_CLASS(laufey_content_box_parent_class)->dispose(object);
}

void laufey_content_box_class_init(LaufeyContentBoxClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = ContentBoxDispose;
}

void laufey_content_box_init(LaufeyContentBox* box) {
  gtk_widget_set_layout_manager(
      GTK_WIDGET(box), GTK_LAYOUT_MANAGER(g_object_new(
                           laufey_column_layout_get_type(), nullptr)));
}

#else  // GTK 3

void ContentBoxWidth(GtkWidget* w, gint* min, gint* nat) {
  ContentBoxParent()->get_preferred_width(w, min, nat);
  *nat = *min;
}

void ContentBoxHeight(GtkWidget* w, gint* min, gint* nat) {
  ContentBoxParent()->get_preferred_height(w, min, nat);
  *nat = *min;
}

void ContentBoxWidthForHeight(GtkWidget* w, gint height, gint* min, gint* nat) {
  ContentBoxParent()->get_preferred_width_for_height(w, height, min, nat);
  *nat = *min;
}

void ContentBoxHeightForWidth(GtkWidget* w, gint width, gint* min, gint* nat) {
  ContentBoxParent()->get_preferred_height_for_width(w, width, min, nat);
  *nat = *min;
}

void laufey_content_box_class_init(LaufeyContentBoxClass* klass) {
  GtkWidgetClass* widget = GTK_WIDGET_CLASS(klass);
  widget->get_preferred_width = ContentBoxWidth;
  widget->get_preferred_height = ContentBoxHeight;
  widget->get_preferred_width_for_height = ContentBoxWidthForHeight;
  widget->get_preferred_height_for_width = ContentBoxHeightForWidth;
}

void laufey_content_box_init(LaufeyContentBox*) {}

#endif  // LAUFEY_GTK4

#if !LAUFEY_GTK4
void OnFramelessWindowRealize(GtkWidget* widget, gpointer) {
#ifdef GDK_WINDOWING_WAYLAND
  GdkWindow* gw = gtk_widget_get_window(widget);
  if (gw && GDK_IS_WAYLAND_WINDOW(gw) && !LayerShellIsLayerWindow(widget))
    gdk_wayland_window_announce_csd(gw);
#else
  (void)widget;
#endif
}
#endif

}  // namespace

std::string LinuxGtkModulesForDisplay(const char* gtk_modules,
                                      const char* wayland_display,
                                      const char* gdk_backend) {
  std::string modules = gtk_modules ? gtk_modules : "";
  if (!wayland_display || !*wayland_display)
    return modules;
  // GDK_BACKEND is a comma list in priority order: the first entry decides.
  if (gdk_backend && *gdk_backend) {
    std::string first(gdk_backend);
    first = first.substr(0, first.find(','));
    if (first != "wayland" && first != "*")
      return modules;
  }
  std::string out;
  size_t start = 0;
  while (start <= modules.size()) {
    size_t end = modules.find_first_of(":,", start);
    if (end == std::string::npos)
      end = modules.size();
    std::string name = modules.substr(start, end - start);
    if (!name.empty() && name != "appmenu-gtk-module") {
      if (!out.empty())
        out += ':';
      out += name;
    }
    start = end + 1;
  }
  return out;
}

void* LinuxNewContentBox() {
#if LAUFEY_GTK4
  return g_object_new(laufey_content_box_get_type(), nullptr);
#else
  return g_object_new(laufey_content_box_get_type(), "orientation",
                      GTK_ORIENTATION_VERTICAL, "spacing", 0, nullptr);
#endif
}

void LinuxResizeWindow(void* gtk_window, int width, int height) {
  if (!gtk_window || width <= 0 || height <= 0)
    return;
  GtkWindow* w = GTK_WINDOW(gtk_window);
  gtk_window_set_default_size(w, width, height);
#if !LAUFEY_GTK4
  // GTK 4 has one size, the default size, which also resizes a window on
  // screen.
  gtk_window_resize(w, width, height);
#endif
}

void LinuxSetResizable(void* gtk_window, bool resizable) {
  if (!gtk_window)
    return;
  GtkWindow* w = GTK_WINDOW(gtk_window);
  if (!resizable && gtk_window_get_resizable(w)) {
    int width = 0, height = 0;
    laufey_gtk::WindowContentSize(w, &width, &height);
    if (width > 0 && height > 0)
      gtk_window_set_default_size(w, width, height);
  }
  gtk_window_set_resizable(w, resizable);
}

void LinuxWatchFramelessDecorations(void* gtk_window) {
  if (!gtk_window)
    return;
#if LAUFEY_GTK4
  // GTK 4 asks the compositor for no decorations itself for an undecorated
  // window (the same server-decoration request).
#else
  g_signal_connect_after(G_OBJECT(gtk_window), "realize",
                         G_CALLBACK(OnFramelessWindowRealize), nullptr);
#endif
}

#if LAUFEY_GTK4
void LinuxContentBoxOnSize(void* content_box,
                           std::function<void(int, int)> on_size) {
  if (!content_box)
    return;
  g_object_set_data_full(
      G_OBJECT(content_box), kContentBoxSizeKey,
      new std::function<void(int, int)>(std::move(on_size)), [](gpointer data) {
        delete static_cast<std::function<void(int, int)>*>(data);
      });
}
#endif

}  // namespace laufey_common
