// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The dock badge on Windows as the taskbar button's overlay icon
// (laufey_dock_badge.h): ITaskbarList3::SetOverlayIcon on the taskbar button
// of every top-level window the backends track. The windows and their
// threads are dock_progress_win.cc's: each window applies the overlay on its
// own thread with that thread's ITaskbarList3 (an apartment-threaded COM
// object), again on "TaskbarButtonCreated" (the shell drops the overlay when
// it recreates the button, and ignores a call made before the button
// exists) and on WM_DPICHANGED (the icon is drawn for the window's DPI).
//
// The icon is drawn with GDI: the text rasterised in white on a 32-bit DIB
// (ANTIALIASED_QUALITY, never ClearType), composited onto an anti-aliased
// disc by ComposeOverlayBadgePixels, and made an icon with straight alpha
// as tray_win.cc does. The taskbar keeps its own copy, so each icon is
// destroyed right after SetOverlayIcon.

#include "laufey_dock_badge.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

#include "laufey_backend_common.h"
#include "laufey_window.h"

namespace laufey_common {

namespace {

std::mutex g_mutex;
std::string g_overlay;  // the badge the overlay shows, "" for none

// ITaskbarList3 initialises: tried on a thread of its own (a clean
// single-threaded apartment, whatever the caller's thread has). Once it has
// worked it is not asked again.
bool TaskbarListInitialises() {
  static std::atomic<bool> ok{false};
  if (ok.load())
    return true;
  bool result = false;
  std::thread([&result] {
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ITaskbarList3* list = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr,
                                   CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&list))) &&
        list) {
      result = SUCCEEDED(list->HrInit());
      list->Release();
    }
    if (SUCCEEDED(init))
      CoUninitialize();
  }).join();
  if (result)
    ok.store(true);
  return result;
}

// The text in white on black, `size` x `size`: the coverage (0-255) per
// pixel, or empty when GDI fails. The largest bold Segoe UI that fits the
// disc's width, its cap height centred.
std::vector<uint8_t> RasteriseText(const std::wstring& text, int size) {
  std::vector<uint8_t> out;
  if (text.empty())
    return out;
  HDC screen = GetDC(nullptr);
  HDC dc = CreateCompatibleDC(screen);
  ReleaseDC(nullptr, screen);
  if (!dc)
    return out;
  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = size;
  bi.bmiHeader.biHeight = -size;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp || !bits) {
    if (bmp)
      DeleteObject(bmp);
    DeleteDC(dc);
    return out;
  }
  HGDIOBJ old_bmp = SelectObject(dc, bmp);
  std::memset(bits, 0, static_cast<size_t>(size) * size * 4);

  const int max_width = std::max(1, size * 14 / 16);
  const int max_height = std::max(6, size * 11 / 16);
  const int min_height = std::max(6, size * 6 / 16);
  HFONT font = nullptr;
  SIZE extent = {};
  TEXTMETRICW tm = {};
  for (int h = max_height; h >= min_height; --h) {
    HFONT f =
        CreateFontW(-h, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                    ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    if (!f)
      continue;
    HGDIOBJ prev = SelectObject(dc, f);
    GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()),
                          &extent);
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, prev);
    if (font)
      DeleteObject(font);
    font = f;
    if (extent.cx <= max_width)
      break;
  }
  if (font) {
    HGDIOBJ prev = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    SetTextAlign(dc, TA_TOP | TA_LEFT);
    // Digits stand on the baseline at about the cap height: centre that
    // band, not the line box (whose internal leading sits above it).
    int cap = tm.tmAscent - tm.tmInternalLeading;
    int x = (size - static_cast<int>(extent.cx)) / 2;
    int y = (size - cap) / 2 - tm.tmInternalLeading;
    TextOutW(dc, x, y, text.c_str(), static_cast<int>(text.size()));
    GdiFlush();
    SelectObject(dc, prev);
    DeleteObject(font);
    out.resize(static_cast<size_t>(size) * size);
    const uint8_t* p = static_cast<const uint8_t*>(bits);
    for (size_t i = 0; i < out.size(); ++i)
      out[i] = std::max({p[i * 4], p[i * 4 + 1], p[i * 4 + 2]});
  }
  SelectObject(dc, old_bmp);
  DeleteObject(bmp);
  DeleteDC(dc);
  return out;
}

}  // namespace

bool TaskbarOverlayAvailableWin(std::string* reason) {
  std::string why;
  DWORD value = 0;
  DWORD bytes = sizeof(value);
  bool present =
      RegGetValueW(HKEY_CURRENT_USER,
                   L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\"
                   L"Advanced",
                   L"TaskbarSmallIcons", RRF_RT_REG_DWORD, nullptr, &value,
                   &bytes) == ERROR_SUCCESS;
  if (SmallTaskbarButtonsHideOverlay(present, value, WinBuildNumber())) {
    why = "small taskbar buttons hide overlay icons (TaskbarSmallIcons is on)";
  } else if (!FindWindowW(L"Shell_TrayWnd", nullptr)) {
    why = "no taskbar (Shell_TrayWnd) is running";
  } else if (!TaskbarListInitialises()) {
    why = "ITaskbarList3 is unavailable";
  }
  if (reason)
    *reason = why;
  return why.empty();
}

std::string CurrentOverlayBadgeWin() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_overlay;
}

std::string SetDockBadgeWin(const std::string& badge) {
  bool overlay = !badge.empty() && TaskbarOverlayAvailableWin(nullptr);
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_overlay = overlay ? badge : std::string();
  }
  // Every window: the new overlay, or none (a badge cleared, or one that
  // falls back to the title replacing an overlay shown before).
  PostTaskbarOverlayToTrackedWindowsWin();
  return overlay ? std::string() : badge;
}

void* CreateOverlayBadgeIconWin(const OverlayBadge& badge, int size) {
  if (badge.kind == OverlayBadgeKind::kNone || size <= 0)
    return nullptr;
  std::vector<uint8_t> coverage;
  if (badge.kind == OverlayBadgeKind::kText) {
    coverage = RasteriseText(Utf8ToWide(badge.text), size);
    if (coverage.empty())
      return nullptr;  // no text drawn: no misleading empty disc
  }
  std::vector<uint32_t> pixels = ComposeOverlayBadgePixels(size, coverage);

  BITMAPV5HEADER bi = {};
  bi.bV5Size = sizeof(bi);
  bi.bV5Width = size;
  bi.bV5Height = -size;  // top-down
  bi.bV5Planes = 1;
  bi.bV5BitCount = 32;
  bi.bV5Compression = BI_BITFIELDS;
  bi.bV5RedMask = 0x00FF0000;
  bi.bV5GreenMask = 0x0000FF00;
  bi.bV5BlueMask = 0x000000FF;
  bi.bV5AlphaMask = 0xFF000000;
  ICONINFO ii = {};
  ii.fIcon = TRUE;
  HDC hdc = GetDC(nullptr);
  void* bits = nullptr;
  ii.hbmColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi),
                                 DIB_RGB_COLORS, &bits, nullptr, 0);
  ReleaseDC(nullptr, hdc);
  if (ii.hbmColor && bits)
    std::memcpy(bits, pixels.data(), pixels.size() * sizeof(uint32_t));
  ii.hbmMask = CreateBitmap(size, size, 1, 1, nullptr);
  HICON icon = nullptr;
  if (ii.hbmColor && bits && ii.hbmMask)
    icon = CreateIconIndirect(&ii);
  if (ii.hbmColor)
    DeleteObject(ii.hbmColor);
  if (ii.hbmMask)
    DeleteObject(ii.hbmMask);
  return icon;
}

void ApplyTaskbarOverlayWin(void* hwnd_ptr, void* taskbar_list) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  auto* list = static_cast<ITaskbarList3*>(taskbar_list);
  if (!hwnd || !list)
    return;
  OverlayBadge plan = PlanOverlayBadge(CurrentOverlayBadgeWin());
  if (plan.kind == OverlayBadgeKind::kNone) {
    list->SetOverlayIcon(hwnd, nullptr, nullptr);
    return;
  }
  HICON icon = static_cast<HICON>(CreateOverlayBadgeIconWin(
      plan, OverlayBadgeSizeForDpi(GetDpiForWindow(hwnd))));
  if (!icon) {
    list->SetOverlayIcon(hwnd, nullptr, nullptr);  // never a stale count
    return;
  }
  std::wstring description = Utf8ToWide(plan.description);
  list->SetOverlayIcon(hwnd, icon, description.c_str());
  DestroyIcon(icon);  // the taskbar keeps a copy
}

}  // namespace laufey_common
