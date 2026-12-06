#pragma once

#include "Metal.hpp"
#include "winemetal.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <windows.h>

namespace mullion {

// where a window's client area is (WMTWindowPlacement), in pixels no DPI awareness has scaled
inline WMTWindowPlacement
windowPlacement(HWND hWindow) {
  auto awareness = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  auto top_level = GetAncestor(hWindow, GA_ROOT);
  RECT client{}, around{}, win_rect{};
  GetClientRect(hWindow, &client);
  GetClientRect(top_level, &around);
  GetWindowRect(top_level, &win_rect);
  MapWindowPoints(hWindow, top_level, reinterpret_cast<POINT *>(&client), 2);
  WMTWindowPlacement placement{
      (uint64_t)(uintptr_t)top_level,
      client.left,
      client.top,
      client.right - client.left,
      client.bottom - client.top,
      around.right,
      around.bottom,
      win_rect.right - win_rect.left,
      win_rect.bottom - win_rect.top,
      (uint32_t)GetSystemMetrics(SM_CXSCREEN),
      (uint32_t)GetSystemMetrics(SM_CYSCREEN),
  };
  SetThreadDpiAwarenessContext(awareness);
  return placement;
}

// keeps a Metal view where its window's client area is, for a Wine whose views do not follow their windows
class WindowFollower {
public:
  // the placement to make the window's view with
  WMTWindowPlacement
  placement(HWND hWindow) {
    return placement_ = windowPlacement(hWindow);
  }
  // after the view is made, and before each frame is presented
  void
  follow(HWND hWindow, WMT::Object view, bool created = false) {
    if (created)
      follows_ = view && WMT::SetMetalViewPlacement(view, placement_);
    if (!follows_)
      return;
    if (IsIconic(hWindow))
      return;
    auto now = windowPlacement(hWindow);
    if (now.width <= 0 || now.height <= 0)
      return;
    if (!memcmp(&now, &placement_, sizeof(now)))
      return;
    placement_ = now;
    WMT::SetMetalViewPlacement(view, now);
  }

private:
  WMTWindowPlacement placement_{};
  bool follows_ = false;
};

inline uint32_t
occludedPresentIntervalMs(double refresh_rate_hz) {
  if (!(refresh_rate_hz >= 1.0 && refresh_rate_hz <= 1000.0))
    return 16;
  return std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(1000.0 / refresh_rate_hz)), 1u, 100u);
}

inline bool
isWindowPropOccluded(HWND hWindow) {
  if (!hWindow)
    return false;
  HWND top_level = GetAncestor(hWindow, GA_ROOT);
  return GetPropW(top_level ? top_level : hWindow, L"__wine_mac_occluded") != nullptr;
}

inline bool
isWindowOccluded(HWND hWindow, WMT::Object view, bool minimized) {
  if (minimized)
    return true;
  if (view)
    return WMT::IsMetalViewOccluded(view);
  return isWindowPropOccluded(hWindow);
}

inline void
waitWindowVisible(HWND hWindow, WMT::Object view, uint32_t timeout_ms) {
  if (view && WMT::IsMetalViewOccluded(view)) {
    WMT::WaitMetalViewVisible(view, timeout_ms);
    return;
  }
  for (uint32_t waited = 0; waited < timeout_ms;) {
    bool occluded = view ? WMT::IsMetalViewOccluded(view) : isWindowPropOccluded(hWindow);
    if ((!hWindow || !IsIconic(hWindow)) && !occluded)
      break;
    uint32_t step = std::min<uint32_t>(timeout_ms - waited, 4);
    Sleep(step);
    waited += step;
  }
}

} // namespace mullion
