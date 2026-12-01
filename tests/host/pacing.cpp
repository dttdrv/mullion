// a display mode's frame duration paced on the screen's refreshes (PaceToScreen), held to what it is for: a frame
// waits for the first of the screen's refreshes at or after its duration, so it is shown for the refreshes its
// duration reaches. paced, it is shown for the whole refreshes inside the duration, at least one, and never for longer
// than the duration asked; a duration of whole refreshes, one under a refresh, and every one where the rate is
// unknown are kept as they are. every sync interval of 1 to 4 of every mode rate from 24 to 240 Hz, on every screen
// rate from 24 to 360 Hz, and the rates that are not rates.
#include "../../src/mullion/mullion_pacing.hpp"
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>

int
main() {
  unsigned failures = 0, checks = 0;
  auto expect = [&](bool ok, double duration, double rate, double paced, const char *what) {
    checks++;
    if (!ok && failures++ < 16)
      printf("duration %.9f s at %.3f Hz: %.9f s, %s\n", duration, rate, paced, what);
  };
  // the refreshes a frame of `duration` is shown for: the first refresh at or after it ends the frame
  auto shown = [](double duration, double rate) { return std::ceil(duration * rate - 1e-6); };
  for (int mode = 24; mode <= 240; mode++)
    for (int interval = 1; interval <= 4; interval++)
      for (int screen = 24; screen <= 360; screen++) {
        const double duration = double(interval) / mode, rate = screen, paced = mullion::PaceToScreen(duration, rate);
        const double refreshes = duration * rate;
        expect(paced <= duration, duration, rate, paced, "longer than asked");
        if (refreshes < 1 || std::abs(refreshes - std::round(refreshes)) < 0.01)
          expect(paced == duration, duration, rate, paced, "changed, though under a refresh or of whole refreshes");
        else
          expect(shown(paced, rate) == std::floor(refreshes), duration, rate, paced,
                 "not shown for the whole refreshes inside the duration");
      }
  const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
  for (double rate : {0.0, -60.0, 23.9, nan, inf})
    expect(mullion::PaceToScreen(1.0 / 60, rate) == 1.0 / 60, 1.0 / 60, rate, mullion::PaceToScreen(1.0 / 60, rate),
           "changed where the screen's rate is unknown");
  for (double duration : {0.0, -1.0, inf}) {
    double paced = mullion::PaceToScreen(duration, 144);
    expect(paced == duration, duration, 144, paced, "changed a duration that is none");
  }
  // the case it was written for: a 60 Hz mode on a 144 Hz screen, two refreshes and not three
  expect(shown(mullion::PaceToScreen(1.0 / 60, 144), 144) == 2, 1.0 / 60, 144, mullion::PaceToScreen(1.0 / 60, 144),
         "a 60 Hz mode on a 144 Hz screen is not two refreshes");
  printf("%s: %u of %u checks wrong\n", failures ? "failed" : "passed", failures, checks);
  return failures != 0;
}
