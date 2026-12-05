// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The portable half of the Windows taskbar overlay badge
// (laufey_dock_badge.h): what is drawn for a badge, its accessible
// description, the disc's pixels and the small-buttons rule. No OS API, so
// it is tested everywhere (tests/dock_badge_test.cc).

#include "laufey_dock_badge.h"

#include <algorithm>

namespace laufey_common {

namespace {

bool AllDigits(const std::string& s) {
  if (s.empty())
    return false;
  for (unsigned char c : s)
    if (c < '0' || c > '9')
      return false;
  return true;
}

// Code points in UTF-8 text (continuation bytes not counted).
size_t CodePoints(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xC0) != 0x80)
      ++n;
  return n;
}

}  // namespace

OverlayBadge PlanOverlayBadge(const std::string& badge) {
  OverlayBadge out;
  if (badge.empty())
    return out;
  if (AllDigits(badge)) {
    size_t first = badge.find_first_not_of('0');
    std::string count = first == std::string::npos ? "0" : badge.substr(first);
    out.kind = OverlayBadgeKind::kText;
    if (count.size() > 2) {
      out.text = "99+";
      out.description = "More than 99 notifications";
    } else {
      out.text = count;
      out.description =
          count + (count == "1" ? " notification" : " notifications");
    }
    return out;
  }
  out.kind =
      CodePoints(badge) <= 2 ? OverlayBadgeKind::kText : OverlayBadgeKind::kDot;
  if (out.kind == OverlayBadgeKind::kText)
    out.text = badge;
  out.description = badge;
  return out;
}

bool SmallTaskbarButtonsHideOverlay(bool value_present, uint32_t value,
                                    uint32_t os_build) {
  // Windows 11's taskbar ignores TaskbarSmallIcons (a value left over from
  // Windows 10 stays in the registry).
  if (os_build >= 22000)
    return false;
  return value_present && value == 1;
}

int OverlayBadgeSizeForDpi(uint32_t dpi) {
  if (dpi == 0)
    dpi = 96;
  int size = static_cast<int>((16u * dpi + 48u) / 96u);  // rounded
  return std::max(16, size);
}

std::vector<uint32_t> ComposeOverlayBadgePixels(
    int size, const std::vector<uint8_t>& text_coverage) {
  if (size <= 0)
    return {};
  std::vector<uint32_t> px(static_cast<size_t>(size) * size, 0);
  const bool has_text =
      text_coverage.size() == static_cast<size_t>(size) * size;
  const double r = size / 2.0;
  const double cx = size / 2.0, cy = size / 2.0;
  constexpr int kSub = 4;  // 4x4 samples per pixel for the disc's edge
  const uint32_t fr = (kOverlayBadgeColor >> 16) & 0xFF;
  const uint32_t fg = (kOverlayBadgeColor >> 8) & 0xFF;
  const uint32_t fb = kOverlayBadgeColor & 0xFF;
  for (int y = 0; y < size; ++y) {
    for (int x = 0; x < size; ++x) {
      int inside = 0;
      for (int sy = 0; sy < kSub; ++sy) {
        for (int sx = 0; sx < kSub; ++sx) {
          double dx = x + (sx + 0.5) / kSub - cx;
          double dy = y + (sy + 0.5) / kSub - cy;
          if (dx * dx + dy * dy <= r * r)
            ++inside;
        }
      }
      if (!inside)
        continue;
      uint32_t a = (inside * 255 + (kSub * kSub) / 2) / (kSub * kSub);
      uint32_t t =
          has_text ? text_coverage[static_cast<size_t>(y) * size + x] : 0;
      // White over the fill by the text's coverage (straight alpha: the
      // disc's coverage is the alpha, the text only changes the colour).
      uint32_t cr = (fr * (255 - t) + 255 * t + 127) / 255;
      uint32_t cg = (fg * (255 - t) + 255 * t + 127) / 255;
      uint32_t cb = (fb * (255 - t) + 255 * t + 127) / 255;
      px[static_cast<size_t>(y) * size + x] =
          (a << 24) | (cr << 16) | (cg << 8) | cb;
    }
  }
  return px;
}

}  // namespace laufey_common
