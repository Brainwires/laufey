// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// GTK 4 menus from a menu template: the GTK 4 build's menu_linux.cc. GTK 4
// has no GtkMenu, GtkMenuItem or GtkAccelGroup. A menu is a GMenuModel shown
// by a GtkPopoverMenuBar (the application menu) or a GtkPopoverMenu (a
// context menu), each item an action of a GSimpleActionGroup inserted on
// that widget, and the menu bar's accelerators are shortcuts of a
// GtkShortcutController on the window, in the capture phase: they run before
// the focused widget (the web view) sees the key, as GTK 3's GtkAccelGroup
// did. Tray menus are not built here: a GTK 4 tray is a StatusNotifierItem,
// whose menu is D-Bus's (tray_sni_linux.cc).
//
// What a GMenuModel can't carry, GTK 4 doesn't draw: an item's tooltip, a
// destructive item's red label, and an icon beside a label (GTK 4's menus
// draw an icon only for an item with no label). The backend's
// menu_capabilities leaves those bits out.

#include "laufey_gtk.h"

#include "laufey_backend_common.h"
#include "laufey_io.h"
#include "laufey_menu.h"
#include "laufey_menu_snapshot.h"

#include <memory>
#include <string>
#include <vector>

namespace laufey_common {

namespace {

// The action group's prefix on the menu widget ("laufeymenu.i3").
constexpr char kActionPrefix[] = "laufeymenu";
// A BuiltMenu on its menu bar / popover, and a window's menu bar.
constexpr char kBuiltKey[] = "laufey-built-menu";
constexpr char kWindowBarKey[] = "laufey-menu-bar";

struct ItemAction {
  laufey_menu_click_fn on_click;
  void* on_click_data;
  uint32_t window_id;
  std::string key;
};

// One item as menu_snapshot (API 59) reports it. `action` names the item's
// action, whose enabled and checked states are read when the snapshot is
// taken: they are what GTK draws.
struct SnapshotNode {
  MenuSnapshotItem item;
  std::string action;
  std::vector<SnapshotNode> children;
};

struct BoundAccelerator {
  guint key;
  GdkModifierType mods;
  std::string action;
};

struct BuiltMenu {
  GMenu* model = nullptr;
  GSimpleActionGroup* actions = nullptr;
  std::vector<SnapshotNode> snapshot;
  // The enabled items' accelerators (bound on the window for a menu bar).
  std::vector<BoundAccelerator> accelerators;
  // The window's shortcut controller for them (a menu bar's; borrowed, the
  // window owns it).
  GtkEventController* shortcuts = nullptr;
  int next_action = 0;

  ~BuiltMenu() {
    if (model)
      g_object_unref(model);
    if (actions)
      g_object_unref(actions);
  }
};

void OnItemActivate(GSimpleAction*, GVariant*, gpointer user_data) {
  // laufey models `checked` as a static property: a stateful action whose
  // "activate" has a handler keeps its state, so the checkmark stays as the
  // app set it (as on macOS and Windows).
  auto* data = static_cast<ItemAction*>(user_data);
  if (data->on_click)
    data->on_click(data->on_click_data, data->window_id, data->key.c_str());
}

void DestroyItemAction(gpointer user_data, GClosure*) {
  delete static_cast<ItemAction*>(user_data);
}

GdkModifierType GdkModsFor(const Accelerator& a) {
  int mods = 0;
  if (a.mods & kModCtrl)
    mods |= GDK_CONTROL_MASK;
  if (a.mods & kModAlt)
    mods |= GDK_ALT_MASK;
  if (a.mods & kModShift)
    mods |= GDK_SHIFT_MASK;
  if (a.mods & kModSuper)
    mods |= GDK_SUPER_MASK;
  return static_cast<GdkModifierType>(mods);
}

const char* RoleLabel(const std::string& role) {
  if (RoleIs(role, "quit"))
    return "Quit";
  if (RoleIs(role, "copy"))
    return "Copy";
  if (RoleIs(role, "paste"))
    return "Paste";
  if (RoleIs(role, "cut"))
    return "Cut";
  if (RoleIs(role, "selectall"))
    return "Select All";
  if (RoleIs(role, "undo"))
    return "Undo";
  if (RoleIs(role, "redo"))
    return "Redo";
  if (RoleIs(role, "minimize"))
    return "Minimize";
  if (RoleIs(role, "close"))
    return "Close";
  if (RoleIs(role, "about"))
    return "About";
  if (RoleIs(role, "togglefullscreen"))
    return "Toggle Full Screen";
  return nullptr;
}

// A GMenu label reads "_" as a mnemonic mark; laufey's labels are literal.
std::string LiteralLabel(const std::string& label) {
  std::string out;
  out.reserve(label.size());
  for (char c : label) {
    if (c == '_')
      out.push_back('_');
    out.push_back(c);
  }
  return out;
}

// Adds the action of a clickable item and returns its name ("i3").
std::string AddAction(BuiltMenu* built, uint32_t window_id,
                      laufey_menu_click_fn on_click, void* on_click_data,
                      const std::string& key, bool enabled, bool checked) {
  std::string name = "i" + std::to_string(built->next_action++);
  GSimpleAction* action =
      checked ? g_simple_action_new_stateful(name.c_str(), nullptr,
                                             g_variant_new_boolean(TRUE))
              : g_simple_action_new(name.c_str(), nullptr);
  g_simple_action_set_enabled(action, enabled);
  g_signal_connect_data(action, "activate", G_CALLBACK(OnItemActivate),
                        new ItemAction{on_click, on_click_data, window_id, key},
                        DestroyItemAction, static_cast<GConnectFlags>(0));
  g_action_map_add_action(G_ACTION_MAP(built->actions), G_ACTION(action));
  g_object_unref(action);
  return name;
}

GMenuItem* NewModelItem(const std::string& label, const std::string& action) {
  std::string detailed = std::string(kActionPrefix) + "." + action;
  return g_menu_item_new(LiteralLabel(label).c_str(), detailed.c_str());
}

// One level of a menu. A GMenuModel has no separator item: a separator ends
// a section, and GTK draws a line between sections. `bar_level` is the menu
// bar itself, which is a flat row.
GMenu* BuildLevel(BuiltMenu* built, const std::vector<MenuEntry>& entries,
                  uint32_t window_id, laufey_menu_click_fn on_click,
                  void* on_click_data, bool bar_level, bool bind_accelerators,
                  std::vector<SnapshotNode>* snapshot) {
  GMenu* level = g_menu_new();
  GMenu* section = nullptr;  // borrowed: `level` holds it
  auto target = [&]() -> GMenu* {
    if (bar_level)
      return level;
    if (!section) {
      section = g_menu_new();
      g_menu_append_section(level, nullptr, G_MENU_MODEL(section));
      g_object_unref(section);
    }
    return section;
  };
  for (const MenuEntry& e : entries) {
    SnapshotNode node;
    switch (e.kind) {
      case MenuEntry::Kind::kSeparator:
        section = nullptr;
        node.item.type = MenuSnapshotItem::Type::kSeparator;
        break;
      case MenuEntry::Kind::kRole: {
        // GTK has no built-in role concept: map roles to labels and forward
        // the role as the item id.
        const char* label =
            e.label.empty() ? RoleLabel(e.role) : e.label.c_str();
        if (!label)
          continue;
        node.action = AddAction(built, window_id, on_click, on_click_data,
                                e.role, true, false);
        node.item.label = label;
        node.item.role = e.role;
        GMenuItem* item = NewModelItem(label, node.action);
        g_menu_append_item(target(), item);
        g_object_unref(item);
        break;
      }
      case MenuEntry::Kind::kSubmenu: {
        node.item.type = MenuSnapshotItem::Type::kSubmenu;
        node.item.label = e.label;
        GMenu* submenu =
            BuildLevel(built, e.children, window_id, on_click, on_click_data,
                       false, bind_accelerators, &node.children);
        g_menu_append_submenu(target(), LiteralLabel(e.label).c_str(),
                              G_MENU_MODEL(submenu));
        g_object_unref(submenu);
        break;
      }
      case MenuEntry::Kind::kItem: {
        const std::string& key = e.ClickKey();
        node.action = AddAction(built, window_id, on_click, on_click_data, key,
                                e.enabled, e.checked);
        RegisterMenuClick(key, on_click, on_click_data, window_id);
        node.item.label = e.label;
        node.item.id = e.id;
        GMenuItem* item = NewModelItem(e.label, node.action);
        guint keyval = e.has_accel ? AcceleratorKeysym(e.accel) : 0;
        if (keyval) {
          node.item.accelerator = AcceleratorDisplayText(e.accel);
          GdkModifierType mods = GdkModsFor(e.accel);
          // Shown beside the label; bound on the window only for an enabled
          // item of the menu bar (a context menu's is shown only).
          gchar* accel = gtk_accelerator_name(keyval, mods);
          g_menu_item_set_attribute(item, "accel", "s", accel);
          g_free(accel);
          if (bind_accelerators && e.enabled &&
              gtk_accelerator_valid(keyval, mods)) {
            built->accelerators.push_back({keyval, mods, node.action});
          }
        }
        g_menu_append_item(target(), item);
        g_object_unref(item);
        break;
      }
    }
    snapshot->push_back(std::move(node));
  }
  return level;
}

std::unique_ptr<BuiltMenu> Build(const std::vector<MenuEntry>& entries,
                                 uint32_t window_id,
                                 laufey_menu_click_fn on_click,
                                 void* on_click_data, bool is_menu_bar) {
  auto built = std::make_unique<BuiltMenu>();
  built->actions = g_simple_action_group_new();
  built->model =
      BuildLevel(built.get(), entries, window_id, on_click, on_click_data,
                 is_menu_bar, is_menu_bar, &built->snapshot);
  return built;
}

void DestroyBuiltMenu(gpointer data) {
  delete static_cast<BuiltMenu*>(data);
}

BuiltMenu* BuiltOf(GtkWidget* widget) {
  return widget ? static_cast<BuiltMenu*>(
                      g_object_get_data(G_OBJECT(widget), kBuiltKey))
                : nullptr;
}

// --- Accelerators
// -------------------------------------------------------------

struct ShortcutTarget {
  GSimpleActionGroup* actions;  // a reference
  std::string action;
};

gboolean OnShortcut(GtkWidget*, GVariant*, gpointer user_data) {
  auto* target = static_cast<ShortcutTarget*>(user_data);
  GActionGroup* group = G_ACTION_GROUP(target->actions);
  if (!g_action_group_get_action_enabled(group, target->action.c_str()))
    return FALSE;  // the key goes on to the page
  g_action_group_activate_action(group, target->action.c_str(), nullptr);
  return TRUE;
}

void DestroyShortcutTarget(gpointer data) {
  auto* target = static_cast<ShortcutTarget*>(data);
  g_object_unref(target->actions);
  delete target;
}

void BindAccelerators(GtkWidget* window, BuiltMenu* built) {
  if (built->accelerators.empty())
    return;
  GtkEventController* controller = gtk_shortcut_controller_new();
  // Before the focused widget: a menu bar's key wins over the page's.
  gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_CAPTURE);
  for (const BoundAccelerator& a : built->accelerators) {
    auto* target = new ShortcutTarget{
        G_SIMPLE_ACTION_GROUP(g_object_ref(built->actions)), a.action};
    gtk_shortcut_controller_add_shortcut(
        GTK_SHORTCUT_CONTROLLER(controller),
        gtk_shortcut_new(gtk_keyval_trigger_new(a.key, a.mods),
                         gtk_callback_action_new(OnShortcut, target,
                                                 DestroyShortcutTarget)));
  }
  gtk_widget_add_controller(window, controller);  // the window owns it
  built->shortcuts = controller;
}

// --- menu_snapshot
// ------------------------------------------------------------

void SnapshotLevel(const BuiltMenu& built, const std::vector<SnapshotNode>& in,
                   std::vector<MenuSnapshotItem>* out) {
  GActionGroup* group = G_ACTION_GROUP(built.actions);
  for (const SnapshotNode& node : in) {
    MenuSnapshotItem item = node.item;
    if (!node.action.empty()) {
      item.enabled =
          g_action_group_get_action_enabled(group, node.action.c_str());
      if (GVariant* state =
              g_action_group_get_action_state(group, node.action.c_str())) {
        item.checked = g_variant_is_of_type(state, G_VARIANT_TYPE_BOOLEAN) &&
                       g_variant_get_boolean(state);
        g_variant_unref(state);
      }
    }
    SnapshotLevel(built, node.children, &item.children);
    out->push_back(std::move(item));
  }
}

// --- Context menus
// --------------------------------------------------------------

struct ContextMenuState {
  uint64_t session = 0;
  GtkWidget* popover = nullptr;  // weak: nulled when it is finalized
  // The widget the popover is a child of, until that widget is destroyed,
  // and the handler watching for it.
  GtkWidget* parent = nullptr;
  gulong parent_destroy_id = 0;
  bool ended = false;
  ~ContextMenuState() {
    if (popover)
      g_object_remove_weak_pointer(G_OBJECT(popover),
                                   reinterpret_cast<gpointer*>(&popover));
  }
};
using ContextMenuStatePtr = std::shared_ptr<ContextMenuState>;

// GTK thread only.
void FinishContextMenu(const ContextMenuStatePtr& state) {
  if (state->ended)
    return;
  state->ended = true;
  // After the item's "activate": the popover closes as the item is chosen,
  // so the close callback waits for an idle.
  g_idle_add_full(
      G_PRIORITY_DEFAULT_IDLE,
      [](gpointer data) -> gboolean {
        auto* s = static_cast<ContextMenuStatePtr*>(data);
        EndContextMenu((*s)->session);
        if ((*s)->parent && (*s)->parent_destroy_id) {
          g_signal_handler_disconnect((*s)->parent, (*s)->parent_destroy_id);
          (*s)->parent_destroy_id = 0;
        }
        if (GtkWidget* popover = (*s)->popover) {
          if (gtk_widget_get_parent(popover))
            gtk_widget_unparent(popover);
        }
        return G_SOURCE_REMOVE;
      },
      new ContextMenuStatePtr(state),
      [](gpointer data) { delete static_cast<ContextMenuStatePtr*>(data); });
}

void DestroyStatePtr(gpointer data, GClosure*) {
  delete static_cast<ContextMenuStatePtr*>(data);
}

}  // namespace

GtkWidget* BuildGtkMenuBar(GtkWidget* window,
                           const std::vector<MenuEntry>& entries,
                           uint32_t window_id, laufey_menu_click_fn on_click,
                           void* on_click_data) {
  std::unique_ptr<BuiltMenu> built =
      Build(entries, window_id, on_click, on_click_data, true);
  GtkWidget* bar =
      gtk_popover_menu_bar_new_from_model(G_MENU_MODEL(built->model));
  gtk_widget_insert_action_group(bar, kActionPrefix,
                                 G_ACTION_GROUP(built->actions));
  if (window) {
    BindAccelerators(window, built.get());
    g_object_set_data(G_OBJECT(window), kWindowBarKey, bar);
  }
  g_object_set_data_full(G_OBJECT(bar), kBuiltKey, built.release(),
                         DestroyBuiltMenu);
  return bar;
}

void RemoveGtkMenuBar(GtkWidget* window, GtkWidget* menu_bar) {
  if (!window)
    return;
  BuiltMenu* built = BuiltOf(menu_bar);
  if (built && built->shortcuts) {
    gtk_widget_remove_controller(window, built->shortcuts);
    built->shortcuts = nullptr;
  }
  if (g_object_get_data(G_OBJECT(window), kWindowBarKey) == menu_bar)
    g_object_set_data(G_OBJECT(window), kWindowBarKey, nullptr);
}

std::vector<MenuSnapshotItem> SnapshotGtkMenuBar(GtkWidget* menu_bar) {
  std::vector<MenuSnapshotItem> items;
  if (BuiltMenu* built = BuiltOf(menu_bar))
    SnapshotLevel(*built, built->snapshot, &items);
  return items;
}

void ShowGtkContextMenu(GtkWidget* relative_to, int x, int y,
                        const std::vector<MenuEntry>& entries,
                        uint32_t window_id, laufey_menu_click_fn on_click,
                        void* on_click_data, laufey_menu_closed_fn on_closed,
                        void* on_closed_data) {
  GtkWidget* toplevel = laufey_gtk::ToplevelOf(relative_to);
  if (!toplevel || !gtk_widget_get_mapped(relative_to) || entries.empty()) {
    FireContextMenuClosedNow(window_id, on_closed, on_closed_data);
    return;
  }
  std::unique_ptr<BuiltMenu> built =
      Build(entries, window_id, on_click, on_click_data, false);
  GtkWidget* popover =
      gtk_popover_menu_new_from_model(G_MENU_MODEL(built->model));
  gtk_widget_insert_action_group(popover, kActionPrefix,
                                 G_ACTION_GROUP(built->actions));
  g_object_set_data_full(G_OBJECT(popover), kBuiltKey, built.release(),
                         DestroyBuiltMenu);
  // A child of the widget the point is in (the web view, which presents its
  // popover children as it does its own context menu), placed at the point
  // rather than at the pointer: show_context_menu may come from a keyboard
  // shortcut or a timer, with no pointer event to anchor to.
  gtk_widget_set_parent(popover, relative_to);
  GdkRectangle rect = {x, y, 1, 1};
  gtk_popover_set_pointing_to(GTK_POPOVER(popover), &rect);
  gtk_popover_set_has_arrow(GTK_POPOVER(popover), FALSE);
  gtk_popover_set_position(GTK_POPOVER(popover), GTK_POS_BOTTOM);
  gtk_widget_set_halign(popover, GTK_ALIGN_START);

  auto state = std::make_shared<ContextMenuState>();
  state->popover = popover;
  g_object_add_weak_pointer(G_OBJECT(popover),
                            reinterpret_cast<gpointer*>(&state->popover));
  state->session =
      BeginContextMenu(window_id, on_closed, on_closed_data, [state] {
        GtkRunAsync([state] {
          if (!state->ended && state->popover)
            gtk_popover_popdown(GTK_POPOVER(state->popover));
        });
      });
  g_signal_connect_data(
      popover, "closed", G_CALLBACK(+[](GtkPopover*, gpointer data) {
        FinishContextMenu(*static_cast<ContextMenuStatePtr*>(data));
      }),
      new ContextMenuStatePtr(state), DestroyStatePtr,
      static_cast<GConnectFlags>(0));
  // The web view going away with the menu still up: the popover leaves with
  // it (a widget may not be finalized with children).
  state->parent = relative_to;
  state->parent_destroy_id = g_signal_connect_data(
      relative_to, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer data) {
        auto& s = *static_cast<ContextMenuStatePtr*>(data);
        s->parent = nullptr;
        s->parent_destroy_id = 0;
        if (s->popover && gtk_widget_get_parent(s->popover))
          gtk_widget_unparent(s->popover);
        FinishContextMenu(s);
      }),
      new ContextMenuStatePtr(state), DestroyStatePtr,
      static_cast<GConnectFlags>(0));
  gtk_popover_popup(GTK_POPOVER(popover));
  // A popup GTK refused never closes.
  if (!gtk_widget_get_visible(popover))
    FinishContextMenu(state);
}

bool TestTriggerMenuAcceleratorGtk(GtkWidget* window, const char* accelerator) {
  if (!window || !accelerator)
    return false;
  Accelerator accel;
  if (!ParseAccelerator(accelerator, false, &accel, nullptr))
    return false;
  guint key = AcceleratorKeysym(accel);
  if (!key)
    return false;
  GdkModifierType mods = GdkModsFor(accel);
  BuiltMenu* built =
      BuiltOf(GTK_WIDGET(g_object_get_data(G_OBJECT(window), kWindowBarKey)));
  if (!built || !built->shortcuts)
    return false;
  // What the window's shortcut controller runs for the key press.
  GActionGroup* group = G_ACTION_GROUP(built->actions);
  for (const BoundAccelerator& a : built->accelerators) {
    if (gdk_keyval_to_lower(a.key) != gdk_keyval_to_lower(key) ||
        a.mods != mods)
      continue;
    if (!g_action_group_get_action_enabled(group, a.action.c_str()))
      return false;
    g_action_group_activate_action(group, a.action.c_str(), nullptr);
    return true;
  }
  return false;
}

}  // namespace laufey_common
