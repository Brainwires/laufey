// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// laufey_dock_badge.h: the dock badge as Windows' taskbar overlay. What is
// drawn for a badge ("99+", a dot, one or two characters), the accessible
// description, the small-buttons rule, the size per DPI and the disc's
// pixels need no OS. On Windows, the icon GDI draws and the probe's answer.

#include "laufey_dock_badge.h"

#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#define EXPECT(cond)                                                         \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: EXPECT(%s) failed\n", __FILE__, __LINE__, \
                   #cond);                                                   \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

using namespace laufey_common;

static void TestPlan() {
  OverlayBadge b = PlanOverlayBadge("");
  EXPECT(b.kind == OverlayBadgeKind::kNone && b.text.empty());

  b = PlanOverlayBadge("1");
  EXPECT(b.kind == OverlayBadgeKind::kText && b.text == "1");
  EXPECT(b.description == "1 notification");
  b = PlanOverlayBadge("7");
  EXPECT(b.text == "7" && b.description == "7 notifications");
  b = PlanOverlayBadge("99");
  EXPECT(b.text == "99" && b.description == "99 notifications");
  b = PlanOverlayBadge("100");
  EXPECT(b.kind == OverlayBadgeKind::kText && b.text == "99+");
  EXPECT(b.description == "More than 99 notifications");
  // Too many digits for any integer: still "99+".
  EXPECT(PlanOverlayBadge("123456789012345678901234567890").text == "99+");
  // Leading zeros are dropped; "0" stays a count, as on macOS.
  EXPECT(PlanOverlayBadge("007").text == "7");
  EXPECT(PlanOverlayBadge("0099").text == "99");
  EXPECT(PlanOverlayBadge("00100").text == "99+");
  b = PlanOverlayBadge("0");
  EXPECT(b.text == "0" && b.description == "0 notifications");
  EXPECT(PlanOverlayBadge("000").text == "0");

  // Other text: one or two characters drawn, longer a dot.
  b = PlanOverlayBadge("!");
  EXPECT(b.kind == OverlayBadgeKind::kText && b.text == "!");
  EXPECT(b.description == "!");
  EXPECT(PlanOverlayBadge("ab").kind == OverlayBadgeKind::kText);
  EXPECT(PlanOverlayBadge("-1").kind == OverlayBadgeKind::kText);
  b = PlanOverlayBadge("new");
  EXPECT(b.kind == OverlayBadgeKind::kDot && b.text.empty());
  EXPECT(b.description == "new");
  EXPECT(PlanOverlayBadge("1.5").kind == OverlayBadgeKind::kDot);
  // Characters are code points, not bytes.
  EXPECT(PlanOverlayBadge("\xc3\xa9\xc3\xa9").kind ==
         OverlayBadgeKind::kText);                                  // "éé"
  EXPECT(PlanOverlayBadge("\xe2\x9c\x93").text == "\xe2\x9c\x93");  // "✓"
  EXPECT(PlanOverlayBadge("\xc3\xa9\xc3\xa9\xc3\xa9").kind ==
         OverlayBadgeKind::kDot);
}

static void TestSmallButtons() {
  // Windows 10: TaskbarSmallIcons = 1 hides the overlay; absent or 0 is
  // large buttons.
  EXPECT(SmallTaskbarButtonsHideOverlay(true, 1, 19045));
  EXPECT(!SmallTaskbarButtonsHideOverlay(true, 0, 19045));
  EXPECT(!SmallTaskbarButtonsHideOverlay(false, 0, 19045));
  EXPECT(!SmallTaskbarButtonsHideOverlay(true, 2, 19045));
  // Windows 11's taskbar ignores the value.
  EXPECT(!SmallTaskbarButtonsHideOverlay(true, 1, 22000));
  EXPECT(!SmallTaskbarButtonsHideOverlay(true, 1, 26100));
  // An unknown build (RtlGetVersion failed) honours the value.
  EXPECT(SmallTaskbarButtonsHideOverlay(true, 1, 0));
}

static void TestSize() {
  EXPECT(OverlayBadgeSizeForDpi(96) == 16);
  EXPECT(OverlayBadgeSizeForDpi(0) == 16);   // unknown DPI
  EXPECT(OverlayBadgeSizeForDpi(72) == 16);  // never below 16
  EXPECT(OverlayBadgeSizeForDpi(120) == 20);
  EXPECT(OverlayBadgeSizeForDpi(144) == 24);
  EXPECT(OverlayBadgeSizeForDpi(168) == 28);
  EXPECT(OverlayBadgeSizeForDpi(192) == 32);
}

static uint32_t Alpha(uint32_t px) {
  return px >> 24;
}

static void TestPixels() {
  EXPECT(ComposeOverlayBadgePixels(0, {}).empty());
  const int n = 16;
  std::vector<uint32_t> px = ComposeOverlayBadgePixels(n, {});
  EXPECT(px.size() == static_cast<size_t>(n * n));
  // The centre is the opaque fill; the corners are outside the disc.
  uint32_t centre = px[8 * n + 8];
  EXPECT(centre == (0xFF000000u | kOverlayBadgeColor));
  EXPECT(px[0] == 0 && px[n - 1] == 0 && px[(n - 1) * n] == 0 &&
         px[n * n - 1] == 0);
  // The edge is anti-aliased: some pixels are partly covered.
  int partial = 0;
  for (uint32_t p : px)
    if (Alpha(p) > 0 && Alpha(p) < 255)
      ++partial;
  EXPECT(partial > 0);
  // Symmetric about both axes.
  for (int y = 0; y < n; ++y)
    for (int x = 0; x < n; ++x) {
      EXPECT(Alpha(px[y * n + x]) == Alpha(px[y * n + (n - 1 - x)]));
      EXPECT(Alpha(px[y * n + x]) == Alpha(px[(n - 1 - y) * n + x]));
    }

  // Text coverage turns the fill white, clipped to the disc.
  std::vector<uint8_t> cov(n * n, 0);
  cov[8 * n + 8] = 255;  // full: white
  cov[8 * n + 9] = 128;  // half: between
  cov[0] = 255;          // outside the disc: stays transparent
  px = ComposeOverlayBadgePixels(n, cov);
  EXPECT(px[8 * n + 8] == 0xFFFFFFFFu);
  uint32_t half = px[8 * n + 9];
  EXPECT(Alpha(half) == 255);
  EXPECT(((half >> 16) & 0xFF) > ((kOverlayBadgeColor >> 16) & 0xFF));
  EXPECT((half & 0xFF) > (kOverlayBadgeColor & 0xFF));
  EXPECT(px[0] == 0);
  // Coverage of the wrong size is ignored (no text).
  px = ComposeOverlayBadgePixels(n, std::vector<uint8_t>(3, 255));
  EXPECT(px[8 * n + 8] == (0xFF000000u | kOverlayBadgeColor));
}

#ifdef _WIN32
// The icon GDI draws: the requested size, and for text some whitish pixels
// (the text was rasterised), none for a dot.
static void TestIconWin() {
  EXPECT(CreateOverlayBadgeIconWin(PlanOverlayBadge(""), 16) == nullptr);
  for (int size : {16, 20, 24, 32}) {
    for (const char* text : {"3", "42", "100", "ab", "hello"}) {
      OverlayBadge plan = PlanOverlayBadge(text);
      HICON icon = static_cast<HICON>(CreateOverlayBadgeIconWin(plan, size));
      EXPECT(icon != nullptr);
      ICONINFO ii = {};
      EXPECT(GetIconInfo(icon, &ii));
      BITMAP bm = {};
      EXPECT(GetObjectW(ii.hbmColor, sizeof(bm), &bm) == sizeof(bm));
      EXPECT(bm.bmWidth == size && bm.bmHeight == size);
      // Read the colour bitmap back (32-bit, top-down).
      std::vector<uint32_t> px(static_cast<size_t>(size) * size);
      BITMAPINFO bi = {};
      bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
      bi.bmiHeader.biWidth = size;
      bi.bmiHeader.biHeight = -size;
      bi.bmiHeader.biPlanes = 1;
      bi.bmiHeader.biBitCount = 32;
      bi.bmiHeader.biCompression = BI_RGB;
      HDC dc = GetDC(nullptr);
      EXPECT(GetDIBits(dc, ii.hbmColor, 0, size, px.data(), &bi,
                       DIB_RGB_COLORS) == size);
      ReleaseDC(nullptr, dc);
      // Text pixels are whitish: green well above the fill's (0x2B).
      int white = 0;
      for (uint32_t p : px)
        if (((p >> 8) & 0xFF) > 0x80)
          ++white;
      if (plan.kind == OverlayBadgeKind::kText)
        EXPECT(white > 0);
      else
        EXPECT(white == 0);
      DeleteObject(ii.hbmColor);
      DeleteObject(ii.hbmMask);
      EXPECT(DestroyIcon(icon));
    }
  }
  // The probe answers with a reason exactly when it says no.
  std::string reason;
  bool available = TaskbarOverlayAvailableWin(&reason);
  EXPECT(available == reason.empty());
  std::printf("laufey_dock_badge_test: overlay %s%s%s\n",
              available ? "available" : "unavailable", available ? "" : ": ",
              reason.c_str());
}
#endif

int main() {
  TestPlan();
  TestSmallButtons();
  TestSize();
  TestPixels();
#ifdef _WIN32
  TestIconWin();
#endif
  std::printf("laufey_dock_badge_test: ok\n");
  return 0;
}
