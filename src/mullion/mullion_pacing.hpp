#pragma once
#include <cmath>

namespace mullion {

// how long a frame of a swap chain's sync interval is shown for at least (presentDrawableAfterMinimumDuration), given
// that of the display mode's refreshes it is and the screen's refresh rate: a mode Wine emulates (MetalSharp's MetalFX
// display) leaves the screen at its own refresh, on which a frame waits for the first refresh after its duration, so
// 1/60 s on a 144 Hz screen is three refreshes and 48 frames a second. a duration of more than one of the screen's
// refreshes that they do not divide is the whole refreshes in it; any other is kept (it is never made longer), as is
// every one where the rate is unknown
inline double
PaceToScreen(double duration, double screen_rate) {
  if (!(duration > 0) || !std::isfinite(duration) || !(screen_rate >= 24) || !std::isfinite(screen_rate))
    return duration;
  double refreshes = duration * screen_rate;
  if (refreshes < 1 || std::abs(refreshes - std::round(refreshes)) < 0.01)
    return duration;
  return std::floor(refreshes) / screen_rate;
}

} // namespace mullion
