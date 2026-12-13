// A committed buffer can outlive a diagnostic warning. Only an explicit
// timeout of the same, still pending buffer may remove the device.
#include "../../src/d3d12/d3d12_queue_watch.hpp"
#include <cstdio>

namespace {
using namespace std::chrono_literals;
using namespace mullion;

struct Clock {
  static inline std::chrono::milliseconds time{};
  static auto now() { return time; }
};

int failures = 0;
void check(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  }
}

struct Queue {
  int warnings = 0, polls = 0;
  bool changed = false;

  bool run(std::chrono::milliseconds timeout,
           std::chrono::milliseconds progress = 60s, bool pending = true,
           bool advance_during_poll = false) {
    Clock::time = 0ms;
    return GpuWaitExpired<Clock>(
        10s, timeout, [&] { return changed; },
        [&](auto delay) {
          // Spurious wakeups, including one just before each deadline.
          Clock::time += delay > 1ms ? delay - 1ms : delay;
          changed = Clock::time >= progress;
        },
        [&] { ++warnings; },
        [&] {
          ++polls;
          changed = advance_during_poll;
          return pending;
        });
  }
};
} // namespace

int main() {
  for (auto setting :
       {"", "0", "-1", "10s", " 20", "4294967295", "4294967296"}) {
    Queue queue;
    check(!queue.run(GpuTimeout(setting, false)) && queue.warnings == 1 &&
              !queue.polls,
          "warning only");
  }
  check(GpuTimeout("20000", true) == 0ms, "queue disables timeouts");
  auto timeout = GpuTimeout("20000", false);
  check(timeout == 20s, "milliseconds");
  Queue stuck;
  check(stuck.run(timeout) && stuck.warnings == 1 && stuck.polls == 1 &&
            Clock::time == 20s,
        "RE2: scheduled at 10 s, still pending at the absolute deadline");
  Queue early;
  check(early.run(2s) && !early.warnings && Clock::time == 2s,
        "shorter timeout than warning");
  Queue same;
  check(same.run(10s) && !same.warnings && Clock::time == 10s,
        "coincident deadlines");
  Queue complete;
  check(!complete.run(timeout, 9999ms) && !complete.warnings && !complete.polls,
        "completion before warning");
  Queue next;
  check(!next.run(timeout, 20s) && next.warnings == 1 && !next.polls,
        "sequence changed at deadline");
  Queue late;
  check(!late.run(timeout, 60s, false) && late.polls == 1,
        "Metal already completed or failed");
  Queue race;
  check(!race.run(timeout, 60s, true, true) && race.polls == 1,
        "slot reused during Metal status read");
  Queue stopping;
  stopping.changed = true;
  check(!stopping.run(timeout) && !stopping.warnings && !stopping.polls &&
            Clock::time == 0ms,
        "stop");
  std::printf("queue_watch: %d failures\n", failures);
  return failures != 0;
}
