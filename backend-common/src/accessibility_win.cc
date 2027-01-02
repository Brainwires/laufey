// Copyright 2026 the Denext authors. All rights reserved. MIT license.
//
// Windows OS accessibility settings and notifications (API 74).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "laufey_accessibility.h"

namespace laufey_common {

namespace {

bool ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* value_name,
                  DWORD* out) {
  DWORD value = 0;
  DWORD size = sizeof(value);
  LONG rc = RegGetValueW(root, subkey, value_name, RRF_RT_REG_DWORD, nullptr,
                         &value, &size);
  if (rc != ERROR_SUCCESS)
    return false;
  *out = value;
  return true;
}

}  // namespace

AccessibilitySettings WinReadAccessibilitySettings() {
  AccessibilitySettings s;

  BOOL anim = TRUE;
  if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0)) {
    s.reduce_motion = (anim == FALSE);
  }

  HIGHCONTRASTW hc = {};
  hc.cbSize = sizeof(hc);
  if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0)) {
    s.high_contrast = (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
  }

  BOOL sr = FALSE;
  if (SystemParametersInfoW(SPI_GETSCREENREADER, 0, &sr, 0)) {
    s.screen_reader = (sr != FALSE);
  }

  DWORD enable_transparency = 1;
  if (ReadRegDword(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
          L"EnableTransparency", &enable_transparency)) {
    s.reduce_transparency = (enable_transparency == 0);
  }

  DWORD cf_active = 0;
  DWORD cf_type = 0;
  if (ReadRegDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\ColorFiltering",
                   L"Active", &cf_active) &&
      cf_active != 0 &&
      ReadRegDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\ColorFiltering",
                   L"FilterType", &cf_type) &&
      (cf_type == 1 || cf_type == 2)) {
    s.inverted_colors = true;
  } else {
    DWORD mag_invert = 0;
    if (ReadRegDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\ScreenMagnifier",
                     L"Invert", &mag_invert) &&
        mag_invert != 0) {
      s.inverted_colors = true;
    }
  }

  return s;
}

bool WinGetAccessibilitySettingsJson(char** json_out) {
  if (!json_out)
    return false;
  char* copy = DupAccessibilitySettingsJson(WinReadAccessibilitySettings());
  if (!copy)
    return false;
  *json_out = copy;
  return true;
}

void WinSetAccessibilityHandler(laufey_accessibility_fn handler,
                                void* user_data) {
  StoreAccessibilityHandler(handler, user_data);
}

void WinNotifyAccessibilityMaybeChanged() {
  EmitAccessibilitySettings(WinReadAccessibilitySettings(), /*force=*/false);
}

}  // namespace laufey_common
