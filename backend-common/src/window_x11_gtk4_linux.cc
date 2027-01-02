// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// GTK 4 on X11: what GTK 3 wrapped and GTK 4 dropped, asked of the X server
// over GDK's own connection; see laufey_window.h. A toplevel's position
// (gtk_window_get_position / gtk_window_move / the "configure-event"
// position), its frame, and the EWMH hints (keep above, sticky, the utility
// window type, a maximum size). Wayland has none of these, in GTK 3 either.
//
// Xlib's macros (Bool, None, Status) stay in this file.

#include "laufey_gtk.h"
#include "laufey_window.h"

#include <gdk/x11/gdkx.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace laufey_common {

namespace {

constexpr long kNetWmStateRemove = 0;
constexpr long kNetWmStateAdd = 1;

struct X11Ref {
  GdkDisplay* display = nullptr;
  Display* xdisplay = nullptr;
  GdkSurface* surface = nullptr;
  Window xid = 0;
  Window root = 0;
  int scale = 1;
  explicit operator bool() const {
    return xid != 0;
  }
};

X11Ref RefOf(void* gtk_window) {
  X11Ref ref;
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window))
    return ref;
  GtkWidget* widget = GTK_WIDGET(gtk_window);
  if (!gtk_widget_get_realized(widget))
    return ref;
  GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(widget));
  if (!surface || !GDK_IS_X11_SURFACE(surface))
    return ref;
  ref.display = gdk_surface_get_display(surface);
  ref.xdisplay = gdk_x11_display_get_xdisplay(ref.display);
  ref.surface = surface;
  ref.xid = gdk_x11_surface_get_xid(surface);
  ref.root = gdk_x11_display_get_xrootwindow(ref.display);
  ref.scale = std::max(1, gdk_surface_get_scale_factor(surface));
  return ref;
}

Atom AtomOf(const X11Ref& ref, const char* name) {
  return gdk_x11_get_xatom_by_name_for_display(ref.display, name);
}

// Runs `fn` with X errors ignored: the window may be going away.
template <typename F>
void Trapped(const X11Ref& ref, F&& fn) {
  gdk_x11_display_error_trap_push(ref.display);
  fn();
  gdk_x11_display_error_trap_pop_ignored(ref.display);
}

// What was asked of a window, to apply once it is mapped (the window
// manager reads _NET_WM_STATE requests and moves only for a window it
// manages, and GDK writes the property itself when it maps one) and again
// whenever it is mapped anew.
struct X11Wanted {
  bool have_position = false;
  // The position was given to the window manager at the first map.
  bool placed = false;
  int x = 0, y = 0;
  bool have_above = false, above = false;
  bool have_sticky = false, sticky = false;
  bool have_skip_taskbar = false, skip_taskbar = false;
  int max_width = 0, max_height = 0;
  gulong map_handler = 0;
  // The last frame position reported to `moved`.
  bool reported = false;
  int reported_x = 0, reported_y = 0;
  guint report_idle = 0;
  GtkWidget* window = nullptr;
  std::function<void(int, int)> moved;
};

constexpr char kWantedKey[] = "laufey-x11-wanted";

X11Wanted* WantedOf(void* gtk_window, bool create) {
  auto* wanted = static_cast<X11Wanted*>(
      g_object_get_data(G_OBJECT(gtk_window), kWantedKey));
  if (!wanted && create) {
    wanted = new X11Wanted();
    wanted->window = GTK_WIDGET(gtk_window);
    g_object_set_data_full(G_OBJECT(gtk_window), kWantedKey, wanted,
                           [](gpointer data) {
                             auto* w = static_cast<X11Wanted*>(data);
                             if (w->report_idle)
                               g_source_remove(w->report_idle);
                             delete w;
                           });
  }
  return wanted;
}

void SendWmState(const X11Ref& ref, bool add, const char* state) {
  XClientMessageEvent ev = {};
  ev.type = ClientMessage;
  ev.window = ref.xid;
  ev.message_type = AtomOf(ref, "_NET_WM_STATE");
  ev.format = 32;
  ev.data.l[0] = add ? kNetWmStateAdd : kNetWmStateRemove;
  ev.data.l[1] = static_cast<long>(AtomOf(ref, state));
  ev.data.l[2] = 0;
  ev.data.l[3] = 1;  // source: a normal application
  Trapped(ref, [&] {
    XSendEvent(ref.xdisplay, ref.root, False,
               SubstructureRedirectMask | SubstructureNotifyMask,
               reinterpret_cast<XEvent*>(&ev));
  });
}

bool HasWmState(const X11Ref& ref, const char* state) {
  Atom wanted = AtomOf(ref, state);
  Atom type = 0;
  int format = 0;
  unsigned long count = 0, after = 0;
  unsigned char* data = nullptr;
  bool found = false;
  Trapped(ref, [&] {
    if (XGetWindowProperty(ref.xdisplay, ref.xid, AtomOf(ref, "_NET_WM_STATE"),
                           0, 64, False, XA_ATOM, &type, &format, &count,
                           &after, &data) == Success &&
        data && type == XA_ATOM && format == 32) {
      const Atom* atoms = reinterpret_cast<const Atom*>(data);
      for (unsigned long i = 0; i < count; i++)
        found = found || atoms[i] == wanted;
    }
  });
  if (data)
    XFree(data);
  return found;
}

// The window manager's frame around the client window, in X pixels (zeros
// with no reparenting window manager, or before it has said).
void FrameExtents(const X11Ref& ref, long* left, long* right, long* top,
                  long* bottom) {
  *left = *right = *top = *bottom = 0;
  Atom type = 0;
  int format = 0;
  unsigned long count = 0, after = 0;
  unsigned char* data = nullptr;
  Trapped(ref, [&] {
    if (XGetWindowProperty(ref.xdisplay, ref.xid,
                           AtomOf(ref, "_NET_FRAME_EXTENTS"), 0, 4, False,
                           XA_CARDINAL, &type, &format, &count, &after,
                           &data) == Success &&
        data && type == XA_CARDINAL && format == 32 && count == 4) {
      const long* v = reinterpret_cast<const long*>(data);
      *left = v[0];
      *right = v[1];
      *top = v[2];
      *bottom = v[3];
    }
  });
  if (data)
    XFree(data);
}

// The client window's origin on the root and its size, in X pixels.
bool ClientRect(const X11Ref& ref, int* x, int* y, int* width, int* height) {
  bool ok = false;
  Trapped(ref, [&] {
    Window child = 0, geometry_root = 0;
    int gx = 0, gy = 0;
    unsigned int w = 0, h = 0, border = 0, depth = 0;
    if (XGetGeometry(ref.xdisplay, ref.xid, &geometry_root, &gx, &gy, &w, &h,
                     &border, &depth) &&
        XTranslateCoordinates(ref.xdisplay, ref.xid, ref.root, 0, 0, x, y,
                              &child)) {
      *width = static_cast<int>(w);
      *height = static_cast<int>(h);
      ok = true;
    }
  });
  return ok;
}

void ApplyMaxSize(const X11Ref& ref, const X11Wanted& wanted) {
  XSizeHints hints = {};
  long supplied = 0;
  bool have = false;
  Trapped(ref, [&] {
    have = XGetWMNormalHints(ref.xdisplay, ref.xid, &hints, &supplied) != 0;
  });
  if (!have)
    hints.flags = 0;
  bool want = wanted.max_width > 0 || wanted.max_height > 0;
  // GDK sets a maximum of its own only for a window that isn't resizable
  // (equal to the minimum): leave that one alone.
  if ((hints.flags & PMaxSize) && (hints.flags & PMinSize) &&
      hints.max_width == hints.min_width &&
      hints.max_height == hints.min_height) {
    return;
  }
  int max_w = wanted.max_width > 0 ? wanted.max_width * ref.scale : 32767;
  int max_h = wanted.max_height > 0 ? wanted.max_height * ref.scale : 32767;
  if (want) {
    if ((hints.flags & PMaxSize) && hints.max_width == max_w &&
        hints.max_height == max_h)
      return;
    hints.flags |= PMaxSize;
    hints.max_width = max_w;
    hints.max_height = max_h;
  } else {
    if (!(hints.flags & PMaxSize))
      return;
    hints.flags &= ~PMaxSize;
  }
  Trapped(ref, [&] { XSetWMNormalHints(ref.xdisplay, ref.xid, &hints); });
}

void ApplyWanted(void* gtk_window) {
  X11Wanted* wanted = WantedOf(gtk_window, false);
  X11Ref ref = RefOf(gtk_window);
  if (!wanted || !ref)
    return;
  if (wanted->have_above)
    SendWmState(ref, wanted->above, "_NET_WM_STATE_ABOVE");
  if (wanted->have_sticky)
    SendWmState(ref, wanted->sticky, "_NET_WM_STATE_STICKY");
  if (wanted->have_skip_taskbar) {
    gdk_x11_surface_set_skip_taskbar_hint(ref.surface, wanted->skip_taskbar);
    gdk_x11_surface_set_skip_pager_hint(ref.surface, wanted->skip_taskbar);
  }
  // Only at the first map: a later one (a restore from minimized) brings
  // the window back where the window manager has it, and a move since then
  // was made on the mapped window.
  if (wanted->have_position && !wanted->placed) {
    wanted->placed = true;
    // This runs right after GDK mapped the window, before the window manager
    // has managed it: the position goes in as the user's (USPosition, as
    // GTK 3's gtk_window_move before a show did), so the window manager maps
    // the window there instead of placing it and seeing it moved afterwards.
    XSizeHints hints = {};
    long supplied = 0;
    bool have = false;
    Trapped(ref, [&] {
      have = XGetWMNormalHints(ref.xdisplay, ref.xid, &hints, &supplied) != 0;
    });
    if (!have)
      hints.flags = 0;
    hints.flags |= USPosition | PPosition;
    hints.x = wanted->x * ref.scale;
    hints.y = wanted->y * ref.scale;
    Trapped(ref, [&] {
      XSetWMNormalHints(ref.xdisplay, ref.xid, &hints);
      XMoveWindow(ref.xdisplay, ref.xid, wanted->x * ref.scale,
                  wanted->y * ref.scale);
    });
  }
  if (wanted->max_width > 0 || wanted->max_height > 0)
    ApplyMaxSize(ref, *wanted);
}

void OnMapped(GtkWidget* window, gpointer) {
  ApplyWanted(window);
}

X11Wanted* WantedWithMapHandler(void* gtk_window) {
  X11Wanted* wanted = WantedOf(gtk_window, true);
  if (!wanted->map_handler) {
    // After GTK's own handler, which is what maps the surface (and writes
    // _NET_WM_STATE and WM_NORMAL_HINTS for it).
    wanted->map_handler = g_signal_connect_after(G_OBJECT(gtk_window), "map",
                                                 G_CALLBACK(OnMapped), nullptr);
    // A window hidden and shown again is placed anew by the window manager.
    g_signal_connect(G_OBJECT(gtk_window), "hide",
                     G_CALLBACK(+[](GtkWidget* w, gpointer) {
                       if (X11Wanted* x = WantedOf(w, false))
                         x->placed = false;
                     }),
                     nullptr);
  }
  return wanted;
}

// --- Moves and the hints GDK rewrites ----------------------------------------

// The toplevels being watched, by X window. GTK thread.
std::map<Window, GtkWidget*>& Watched() {
  static auto* map = new std::map<Window, GtkWidget*>();
  return *map;
}

gboolean ReportMove(gpointer data) {
  GtkWidget* window = GTK_WIDGET(data);
  X11Wanted* wanted = WantedOf(window, false);
  if (!wanted)
    return G_SOURCE_REMOVE;
  wanted->report_idle = 0;
  int x = 0, y = 0;
  if (!X11GetFramePosition(window, &x, &y))
    return G_SOURCE_REMOVE;
  if (wanted->reported && wanted->reported_x == x && wanted->reported_y == y)
    return G_SOURCE_REMOVE;
  wanted->reported = true;
  wanted->reported_x = x;
  wanted->reported_y = y;
  if (wanted->moved) {
    // A copy: the callback may close the window.
    auto moved = wanted->moved;
    moved(x, y);
  }
  return G_SOURCE_REMOVE;
}

gboolean OnXEvent(GdkDisplay*, gpointer xevent, gpointer) {
  const XEvent* ev = static_cast<const XEvent*>(xevent);
  if (ev->type == ConfigureNotify) {
    auto it = Watched().find(ev->xconfigure.window);
    if (it != Watched().end()) {
      X11Wanted* wanted = WantedOf(it->second, false);
      // The position is read once the event is handled: a reparenting
      // window manager's event carries the place in its frame, not on the
      // screen, and several arrive for one move.
      if (wanted && !wanted->report_idle)
        wanted->report_idle = g_idle_add(ReportMove, it->second);
    }
  } else if (ev->type == PropertyNotify &&
             ev->xproperty.atom == XA_WM_NORMAL_HINTS) {
    auto it = Watched().find(ev->xproperty.window);
    if (it != Watched().end()) {
      X11Wanted* wanted = WantedOf(it->second, false);
      X11Ref ref = RefOf(it->second);
      // GDK writes the size hints again with every layout, without the
      // maximum: put it back (ApplyMaxSize writes only when it differs, so
      // this ends after one round).
      if (wanted && ref && (wanted->max_width > 0 || wanted->max_height > 0))
        ApplyMaxSize(ref, *wanted);
    }
  }
  return GDK_EVENT_PROPAGATE;
}

void OnWatchedUnrealize(GtkWidget* window, gpointer) {
  auto& watched = Watched();
  for (auto it = watched.begin(); it != watched.end();) {
    if (it->second == window)
      it = watched.erase(it);
    else
      ++it;
  }
}

void Watch(void* gtk_window) {
  X11Ref ref = RefOf(gtk_window);
  if (!ref)
    return;
  static GdkDisplay* connected = nullptr;
  if (connected != ref.display) {
    connected = ref.display;
    g_signal_connect(ref.display, "xevent", G_CALLBACK(OnXEvent), nullptr);
  }
  if (Watched().emplace(ref.xid, GTK_WIDGET(gtk_window)).second) {
    g_signal_connect(G_OBJECT(gtk_window), "unrealize",
                     G_CALLBACK(OnWatchedUnrealize), nullptr);
  }
}

void OnWatchRealize(GtkWidget* window, gpointer) {
  Watch(window);
}

void WatchWhenRealized(void* gtk_window) {
  GObject* object = G_OBJECT(gtk_window);
  if (g_object_get_data(object, "laufey-x11-watch"))
    return;
  g_object_set_data(object, "laufey-x11-watch", GINT_TO_POINTER(1));
  g_signal_connect_after(object, "realize", G_CALLBACK(OnWatchRealize),
                         nullptr);
  if (gtk_widget_get_realized(GTK_WIDGET(gtk_window)))
    Watch(gtk_window);
}

bool DisplayIsX11() {
  GdkDisplay* display = gdk_display_get_default();
  return display && GDK_IS_X11_DISPLAY(display);
}

}  // namespace

bool X11IsToplevel(void* gtk_window) {
  return static_cast<bool>(RefOf(gtk_window));
}

unsigned long X11ToplevelXid(void* gtk_window) {
  return RefOf(gtk_window).xid;
}

bool X11GetFrameRect(void* gtk_window, int* x, int* y, int* width,
                     int* height) {
  X11Ref ref = RefOf(gtk_window);
  if (!ref)
    return false;
  int cx = 0, cy = 0, cw = 0, ch = 0;
  if (!ClientRect(ref, &cx, &cy, &cw, &ch))
    return false;
  long left = 0, right = 0, top = 0, bottom = 0;
  FrameExtents(ref, &left, &right, &top, &bottom);
  if (x)
    *x = static_cast<int>(std::floor(double(cx - left) / ref.scale));
  if (y)
    *y = static_cast<int>(std::floor(double(cy - top) / ref.scale));
  if (width)
    *width = static_cast<int>(std::ceil(double(cw + left + right) / ref.scale));
  if (height)
    *height =
        static_cast<int>(std::ceil(double(ch + top + bottom) / ref.scale));
  return true;
}

bool X11GetFramePosition(void* gtk_window, int* x, int* y) {
  return X11GetFrameRect(gtk_window, x, y, nullptr, nullptr);
}

bool X11GetClientPosition(void* gtk_window, int* x, int* y) {
  X11Ref ref = RefOf(gtk_window);
  if (!ref)
    return false;
  int cx = 0, cy = 0, cw = 0, ch = 0;
  if (!ClientRect(ref, &cx, &cy, &cw, &ch))
    return false;
  if (x)
    *x = cx / ref.scale;
  if (y)
    *y = cy / ref.scale;
  return true;
}

bool X11MoveToplevel(void* gtk_window, int x, int y) {
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window) || !DisplayIsX11())
    return false;
  X11Wanted* wanted = WantedWithMapHandler(gtk_window);
  wanted->have_position = true;
  wanted->x = x;
  wanted->y = y;
  X11Ref ref = RefOf(gtk_window);
  if (ref && gtk_widget_get_mapped(GTK_WIDGET(gtk_window))) {
    Trapped(ref, [&] {
      XMoveWindow(ref.xdisplay, ref.xid, x * ref.scale, y * ref.scale);
    });
  }
  return true;
}

bool X11WantedPosition(void* gtk_window, int* x, int* y) {
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window))
    return false;
  X11Wanted* wanted = WantedOf(gtk_window, false);
  if (!wanted || !wanted->have_position)
    return false;
  *x = wanted->x;
  *y = wanted->y;
  return true;
}

bool X11SetKeepAbove(void* gtk_window, bool above) {
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window) || !DisplayIsX11())
    return false;
  X11Wanted* wanted = WantedWithMapHandler(gtk_window);
  wanted->have_above = true;
  wanted->above = above;
  X11Ref ref = RefOf(gtk_window);
  if (ref && gtk_widget_get_mapped(GTK_WIDGET(gtk_window)))
    SendWmState(ref, above, "_NET_WM_STATE_ABOVE");
  return true;
}

bool X11IsKeepAbove(void* gtk_window) {
  X11Ref ref = RefOf(gtk_window);
  if (ref && gtk_widget_get_mapped(GTK_WIDGET(gtk_window)))
    return HasWmState(ref, "_NET_WM_STATE_ABOVE");
  // Not on screen yet: what it will be mapped with.
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window))
    return false;
  X11Wanted* wanted = WantedOf(gtk_window, false);
  return wanted && wanted->have_above && wanted->above;
}

bool X11SetSticky(void* gtk_window, bool sticky) {
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window) || !DisplayIsX11())
    return false;
  X11Wanted* wanted = WantedWithMapHandler(gtk_window);
  wanted->have_sticky = true;
  wanted->sticky = sticky;
  X11Ref ref = RefOf(gtk_window);
  if (ref && gtk_widget_get_mapped(GTK_WIDGET(gtk_window)))
    SendWmState(ref, sticky, "_NET_WM_STATE_STICKY");
  return true;
}

bool X11SetSkipTaskbar(void* gtk_window, bool skip) {
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window) || !DisplayIsX11())
    return false;
  X11Wanted* wanted = WantedWithMapHandler(gtk_window);
  wanted->have_skip_taskbar = true;
  wanted->skip_taskbar = skip;
  X11Ref ref = RefOf(gtk_window);
  if (ref) {
    gdk_x11_surface_set_skip_taskbar_hint(ref.surface, skip);
    gdk_x11_surface_set_skip_pager_hint(ref.surface, skip);
  }
  return true;
}

bool X11SetUrgent(void* gtk_window, bool urgent) {
  X11Ref ref = RefOf(gtk_window);
  if (!ref)
    return false;
  gdk_x11_surface_set_urgency_hint(ref.surface, urgent);
  return true;
}

bool X11SetUtilityWindow(void* gtk_window) {
  X11Ref ref = RefOf(gtk_window);
  if (!ref)
    return false;
  Atom type = AtomOf(ref, "_NET_WM_WINDOW_TYPE_UTILITY");
  Trapped(ref, [&] {
    XChangeProperty(ref.xdisplay, ref.xid, AtomOf(ref, "_NET_WM_WINDOW_TYPE"),
                    XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&type), 1);
  });
  // _NET_WM_USER_TIME 0: the window manager doesn't focus it when it maps
  // (GTK 3's gtk_window_set_focus_on_map(FALSE)).
  gdk_x11_surface_set_user_time(ref.surface, 0);
  return true;
}

bool X11SetNoFocusOnMap(void* gtk_window) {
  X11Ref ref = RefOf(gtk_window);
  if (!ref)
    return false;
  gdk_x11_surface_set_user_time(ref.surface, 0);
  return true;
}

bool X11SetMaxSize(void* gtk_window, int max_width, int max_height) {
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window) || !DisplayIsX11())
    return false;
  X11Wanted* wanted = WantedWithMapHandler(gtk_window);
  wanted->max_width = std::max(0, max_width);
  wanted->max_height = std::max(0, max_height);
  WatchWhenRealized(gtk_window);
  X11Ref ref = RefOf(gtk_window);
  if (ref)
    ApplyMaxSize(ref, *wanted);
  return true;
}

void X11WatchToplevelMoves(void* gtk_window,
                           std::function<void(int, int)> moved) {
  if (!gtk_window || !GTK_IS_WINDOW(gtk_window) || !DisplayIsX11())
    return;
  X11Wanted* wanted = WantedOf(gtk_window, true);
  wanted->moved = std::move(moved);
  WatchWhenRealized(gtk_window);
}

bool X11MonitorWorkarea(void* gdk_monitor, int* x, int* y, int* width,
                        int* height) {
  if (!gdk_monitor || !GDK_IS_X11_MONITOR(gdk_monitor))
    return false;
  GdkRectangle area = {0, 0, 0, 0};
  gdk_x11_monitor_get_workarea(GDK_MONITOR(gdk_monitor), &area);
  if (area.width <= 0 || area.height <= 0)
    return false;
  *x = area.x;
  *y = area.y;
  *width = area.width;
  *height = area.height;
  return true;
}

bool X11MonitorIsPrimary(void* gdk_monitor) {
  if (!gdk_monitor || !GDK_IS_X11_MONITOR(gdk_monitor))
    return false;
  GdkMonitor* monitor = GDK_MONITOR(gdk_monitor);
  return gdk_x11_display_get_primary_monitor(
             gdk_monitor_get_display(monitor)) == monitor;
}

namespace {

// The default icon as _NET_WM_ICON data: width, height, then ARGB pixels,
// one long each (the property's format-32 layout on every architecture).
std::vector<unsigned long>& DefaultIcon() {
  static auto* icon = new std::vector<unsigned long>();
  return *icon;
}

}  // namespace

bool X11SetDefaultIconFromFile(const char* path, std::string* error) {
  GError* gerror = nullptr;
  GdkPixbuf* pixbuf = gdk_pixbuf_new_from_file(path, &gerror);
  if (!pixbuf) {
    if (error)
      *error = gerror && gerror->message ? gerror->message : "unreadable";
    g_clear_error(&gerror);
    return false;
  }
  int width = gdk_pixbuf_get_width(pixbuf);
  int height = gdk_pixbuf_get_height(pixbuf);
  int channels = gdk_pixbuf_get_n_channels(pixbuf);
  int stride = gdk_pixbuf_get_rowstride(pixbuf);
  const guchar* pixels = gdk_pixbuf_read_pixels(pixbuf);
  std::vector<unsigned long>& icon = DefaultIcon();
  icon.clear();
  if (pixels && width > 0 && height > 0 && channels >= 3 &&
      gdk_pixbuf_get_bits_per_sample(pixbuf) == 8) {
    icon.reserve(2 + static_cast<size_t>(width) * height);
    icon.push_back(static_cast<unsigned long>(width));
    icon.push_back(static_cast<unsigned long>(height));
    for (int y = 0; y < height; y++) {
      const guchar* p = pixels + static_cast<size_t>(y) * stride;
      for (int x = 0; x < width; x++, p += channels) {
        unsigned long a = channels >= 4 ? p[3] : 0xFF;
        icon.push_back((a << 24) | (static_cast<unsigned long>(p[0]) << 16) |
                       (static_cast<unsigned long>(p[1]) << 8) | p[2]);
      }
    }
  }
  g_object_unref(pixbuf);
  return !icon.empty();
}

void X11ApplyDefaultIcon(void* gtk_window) {
  const std::vector<unsigned long>& icon = DefaultIcon();
  X11Ref ref = RefOf(gtk_window);
  if (icon.empty() || !ref)
    return;
  Trapped(ref, [&] {
    XChangeProperty(ref.xdisplay, ref.xid, AtomOf(ref, "_NET_WM_ICON"),
                    XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(icon.data()),
                    static_cast<int>(icon.size()));
  });
}

}  // namespace laufey_common
