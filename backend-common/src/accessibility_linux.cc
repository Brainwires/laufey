// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// Linux OS accessibility settings and notifications (API 74) via GtkSettings
// and optional GNOME GSettings schemas.

#include "laufey_accessibility.h"

#include <gio/gio.h>

#include <algorithm>
#include <cctype>
#include <string>

#include "laufey_gtk.h"

namespace laufey_common {

namespace {

bool g_linux_a11y_installed = false;
GSettings* g_a11y_interface = nullptr;
GSettings* g_a11y_apps = nullptr;
GSettings* g_a11y_magnifier = nullptr;

bool ContainsCaseInsensitive(const std::string& haystack,
                             const std::string& needle) {
  if (needle.empty() || haystack.size() < needle.size())
    return false;
  auto it = std::search(haystack.begin(), haystack.end(), needle.begin(),
                        needle.end(), [](char a, char b) {
                          return std::tolower(static_cast<unsigned char>(a)) ==
                                 std::tolower(static_cast<unsigned char>(b));
                        });
  return it != haystack.end();
}

bool ReadGSettingsBool(const char* schema_id, const char* key, bool* out) {
  GSettingsSchemaSource* source = g_settings_schema_source_get_default();
  if (!source)
    return false;
  GSettingsSchema* schema =
      g_settings_schema_source_lookup(source, schema_id, TRUE);
  if (!schema)
    return false;
  bool ok = false;
  if (g_settings_schema_has_key(schema, key)) {
    GSettings* gs = g_settings_new_full(schema, nullptr, nullptr);
    if (gs) {
      *out = g_settings_get_boolean(gs, key) != FALSE;
      g_object_unref(gs);
      ok = true;
    }
  }
  g_settings_schema_unref(schema);
  return ok;
}

void OnGtkSettingChanged(GObject* /*obj*/, GParamSpec* /*pspec*/,
                         gpointer /*user_data*/) {
  LinuxNotifyAccessibilityMaybeChanged();
}

void OnGSettingsChanged(GSettings* /*settings*/, gchar* /*key*/,
                        gpointer /*user_data*/) {
  LinuxNotifyAccessibilityMaybeChanged();
}

GSettings* WatchGSettingsSchema(const char* schema_id) {
  GSettingsSchemaSource* source = g_settings_schema_source_get_default();
  if (!source)
    return nullptr;
  GSettingsSchema* schema =
      g_settings_schema_source_lookup(source, schema_id, TRUE);
  if (!schema)
    return nullptr;
  GSettings* gs = g_settings_new_full(schema, nullptr, nullptr);
  g_settings_schema_unref(schema);
  if (gs) {
    g_signal_connect(gs, "changed", G_CALLBACK(OnGSettingsChanged), nullptr);
  }
  return gs;
}

}  // namespace

AccessibilitySettings LinuxReadAccessibilitySettings() {
  AccessibilitySettings s;
  if (GtkSettings* settings = gtk_settings_get_default()) {
    gboolean enable_anim = TRUE;
    g_object_get(settings, "gtk-enable-animations", &enable_anim, nullptr);
    s.reduce_motion = (enable_anim == FALSE);

    gchar* theme_name = nullptr;
    g_object_get(settings, "gtk-theme-name", &theme_name, nullptr);
    if (theme_name) {
      std::string theme(theme_name);
      if (ContainsCaseInsensitive(theme, "highcontrast") ||
          ContainsCaseInsensitive(theme, "high-contrast")) {
        s.high_contrast = true;
      }
      g_free(theme_name);
    }
  }

  bool hc = false;
  if (ReadGSettingsBool("org.gnome.desktop.a11y.interface", "high-contrast",
                        &hc) &&
      hc) {
    s.high_contrast = true;
  }

  bool sr = false;
  if (ReadGSettingsBool("org.gnome.desktop.a11y.applications",
                        "screen-reader-enabled", &sr)) {
    s.screen_reader = sr;
  }

  bool inv = false;
  if (ReadGSettingsBool("org.gnome.desktop.a11y.magnifier", "invert-lightness",
                        &inv)) {
    s.inverted_colors = inv;
  }

  return s;
}

void LinuxInstallAccessibilityWatcher() {
  if (g_linux_a11y_installed)
    return;
  g_linux_a11y_installed = true;
  if (GtkSettings* settings = gtk_settings_get_default()) {
    g_signal_connect(settings, "notify::gtk-enable-animations",
                     G_CALLBACK(OnGtkSettingChanged), nullptr);
    g_signal_connect(settings, "notify::gtk-theme-name",
                     G_CALLBACK(OnGtkSettingChanged), nullptr);
  }
  g_a11y_interface = WatchGSettingsSchema("org.gnome.desktop.a11y.interface");
  g_a11y_apps = WatchGSettingsSchema("org.gnome.desktop.a11y.applications");
  g_a11y_magnifier = WatchGSettingsSchema("org.gnome.desktop.a11y.magnifier");
}

void LinuxNotifyAccessibilityMaybeChanged() {
  EmitAccessibilitySettings(LinuxReadAccessibilitySettings(), /*force=*/false);
}

}  // namespace laufey_common
