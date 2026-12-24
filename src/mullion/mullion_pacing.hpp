#pragma once
#include <algorithm>
#include <cmath>

namespace mullion {

// how often the screen a swap chain's window is on is read again (WindowScreen), in seconds: a window moves to another
// screen, and a screen changes its mode, without telling the swap chain, and a count of frames is a time that depends on
// the frame rate (64 frames are two seconds at 30 a second). a read is one call into the host, so a frame of any rate
// is paced on a screen it has been on for at most this long, and one a second moves to another at most this late
constexpr double kScreenReread = 0.25;

// whether the screen is read before this frame: at the first, and once kScreenReread has passed since the last read.
// a clock that went back (it does not, but `since` comes from two reads of it) reads too
inline bool
ScreenRereadDue(bool first, double since) {
  return first || !(since >= 0 && since < kScreenReread);
}

// a frame waits for the first of the screen's refreshes at or after its duration (presentDrawableAfterMinimumDuration),
// so a duration of whole refreshes sits on one: a refresh a little early, or a duration a little long (1/119 s for a
// mode Wine reports as 119 Hz on a 119.88 Hz screen), shows the frame a refresh later. a frame to be shown for
// `refreshes` is paced half a refresh before the last of them, so that it lands on that one
inline double
PacedRefreshes(double refreshes, double screen_rate) {
  return (refreshes - 0.5) / screen_rate;
}

// a rate to pace on: unknown where it is none (a display mode's slowest is 23.976 Hz)
inline bool
IsPacingRate(double screen_rate) {
  return screen_rate >= 23 && std::isfinite(screen_rate);
}

// the rate a screen refreshes at (WMTScreenTiming): its mode's, or where the mode gives none
// (CGDisplayModeGetRefreshRate is 0 for a display that does not sweep, as a ProMotion panel's may) the fastest it
// refreshes at; 0 unknown
inline double
ScreenRefreshRate(double mode_refresh_rate, double minimum_refresh_interval) {
  if (mode_refresh_rate > 0)
    return mode_refresh_rate;
  return minimum_refresh_interval > 0 ? 1 / minimum_refresh_interval : 0;
}

// the rate a frame's duration is paced on (PaceToScreen, PaceLimitToScreen), on a screen of `screen_rate` with the
// refresh intervals and update granularity NSScreen gives. at a fixed rate, the shortest and longest intervals are the
// same, and it is the screen's rate. a screen that varies its refresh (adaptive sync, ProMotion) updates at the next
// step of its granularity once the shortest interval has passed: the rate of those steps. with a step of 0 it updates
// as soon as a frame's duration has passed, which it does for a window in full screen (WWDC21, "Discover adaptive sync
// on macOS"): such a frame is not paced, and the rate is 0. a window that is not is composited, at the screen's rate
inline double
PacingRate(double screen_rate, double minimum_interval, double maximum_interval, double granularity, bool full_screen) {
  if (!(minimum_interval > 0) || !(maximum_interval > minimum_interval * 1.01))
    return screen_rate;
  if (granularity > 0)
    return 1 / granularity;
  return full_screen ? 0 : screen_rate;
}

// the rate of the display mode a sync interval counts the refreshes of. Wine reports the current mode's as a whole
// number (DEVMODE dmDisplayFrequency: CGDisplayModeGetRefreshRate truncated, 59 for 59.94 Hz and 119 for 119.88 Hz),
// 60 where macOS gives none, and 0 or 1 for the hardware's default. a mode within one of the screen's mode's rate is
// that mode, at its exact rate, as is any where the screen's mode gives none; one Wine emulates at another rate keeps
// its own. where neither is known, the hardware's default is taken as 60 Hz
inline double
DisplayModeRate(double reported, double mode_refresh_rate, double screen_rate) {
  bool known = reported > 1 && std::isfinite(reported);
  if (IsPacingRate(screen_rate) && (!known || !(mode_refresh_rate > 0) || std::abs(reported - mode_refresh_rate) < 1))
    return screen_rate;
  return known ? reported : 60;
}

// how long a frame of a swap chain's sync interval is shown for at least, given that of the display mode's refreshes
// it is and the screen's refresh rate. a mode Wine emulates (MetalSharp's MetalFX display) leaves the screen at its
// own refresh, on which 1/60 s is 2.4 of a 144 Hz screen's refreshes: the frame is shown for the whole refreshes in
// its duration, a hundredth of one short counting as whole, and at least one. the duration is never made longer, and
// is kept where the rate is unknown
inline double
PaceToScreen(double duration, double screen_rate) {
  if (!(duration > 0) || !std::isfinite(duration) || !IsPacingRate(screen_rate))
    return duration;
  double refreshes = std::max(std::floor(duration * screen_rate + 0.01), 1.0);
  return std::min(duration, PacedRefreshes(refreshes, screen_rate));
}

// the same for a frame rate limit's duration (d3d11.preferredMaxFrameRate), which a frame is shown for at least: the
// fewest whole refreshes that are not shorter, a hundredth of one over counting as none, so that 40 frames a second on
// a 60 Hz screen are 30
inline double
PaceLimitToScreen(double duration, double screen_rate) {
  if (!(duration > 0) || !std::isfinite(duration) || !IsPacingRate(screen_rate))
    return duration;
  return PacedRefreshes(std::max(std::ceil(duration * screen_rate - 0.01), 1.0), screen_rate);
}

} // namespace mullion
