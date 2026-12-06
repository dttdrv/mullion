// contract: WMTOcclusionState provides lock-free occlusion queries and monotonic timed waits
// that wake all waiting threads immediately when visibility returns or the host is released.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "unix/mullion_occlusion.h"

namespace {
using Clock = std::chrono::steady_clock;
int failures = 0;
void check(const char *name, bool cond) {
  if (!cond) { std::fprintf(stderr, "FAIL %s\n", name); failures++; }
}
int64_t ms_since(Clock::time_point a) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - a).count();
}
} // namespace

int main() {
  // 1. Initial state + occluded timeout (0ms immediate, 50ms waits >= ~35ms).
  {
    WMTOcclusionState s;
    WMTOcclusionStateInit(&s);
    auto t0 = Clock::now();
    check("initial_state", !WMTOcclusionStateIsOccluded(&s) && WMTOcclusionStateWaitUntilVisible(&s, 1000));
    check("initial_immediate", ms_since(t0) < 50);
    check("set_occluded", !WMTOcclusionStateSet(&s, true) && WMTOcclusionStateIsOccluded(&s));
    t0 = Clock::now();
    check("wait0_false", !WMTOcclusionStateWaitUntilVisible(&s, 0) && ms_since(t0) < 50);
    t0 = Clock::now();
    check("wait50_false", !WMTOcclusionStateWaitUntilVisible(&s, 50) && ms_since(t0) >= 35);
    WMTOcclusionStateDestroy(&s);
  }

  // 2. Single-waiter and multi-waiter broadcast wake on unocclusion.
  for (int n : {1, 4}) {
    WMTOcclusionState s;
    WMTOcclusionStateInit(&s);
    WMTOcclusionStateSet(&s, true);
    std::atomic<int> ready{0};
    std::vector<uint8_t> res(n, 0);
    std::vector<int64_t> lag(n, 0);
    std::atomic<int64_t> wake_ns{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < n; ++i)
      waiters.emplace_back([&, i] {
        ready.fetch_add(1, std::memory_order_release);
        res[i] = WMTOcclusionStateWaitUntilVisible(&s, 2000) ? 1 : 0;
        lag[i] = std::chrono::duration_cast<std::chrono::milliseconds>(
                     Clock::now().time_since_epoch() - std::chrono::nanoseconds(wake_ns.load(std::memory_order_acquire))
                 ).count();
      });
    while (ready.load(std::memory_order_acquire) < n) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    wake_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(),
                  std::memory_order_release);
    check(n == 1 ? "wake_prev_true" : "broadcast_prev_true", WMTOcclusionStateSet(&s, false));
    for (auto &t : waiters) t.join();
    for (int i = 0; i < n; ++i)
      check(n == 1 ? "wake_ok" : "broadcast_ok", res[i] != 0 && lag[i] < 300);
    WMTOcclusionStateDestroy(&s);
  }

  // 3. Release wakes blocked waiters immediately; subsequent waits return immediately.
  {
    WMTOcclusionState s;
    WMTOcclusionStateInit(&s);
    WMTOcclusionStateSet(&s, true);
    std::atomic<bool> ready{false}, res{true};
    Clock::time_point done;
    std::thread waiter([&] {
      ready.store(true, std::memory_order_release);
      res.store(WMTOcclusionStateWaitUntilVisible(&s, 2000), std::memory_order_release);
      done = Clock::now();
    });
    while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto rel = Clock::now();
    check("release_before", !WMTOcclusionStateIsReleased(&s));
    WMTOcclusionStateRelease(&s);
    check("release_after", WMTOcclusionStateIsReleased(&s));
    waiter.join();
    check("release_wake", !res.load(std::memory_order_acquire) &&
                          std::chrono::duration_cast<std::chrono::milliseconds>(done - rel).count() < 300);
    auto t1 = Clock::now();
    check("release_subsequent", !WMTOcclusionStateWaitUntilVisible(&s, 2000) && ms_since(t1) < 50);
    WMTOcclusionStateDestroy(&s);
  }

  // 4. Multi-threaded rapid toggle + wait stress (and idempotent Set transitions).
  {
    WMTOcclusionState s;
    WMTOcclusionStateInit(&s);
    check("idempotent_set", !WMTOcclusionStateSet(&s, false) && !WMTOcclusionStateSet(&s, true) &&
                                WMTOcclusionStateSet(&s, true) && WMTOcclusionStateSet(&s, false) &&
                                !WMTOcclusionStateSet(&s, false));
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> waits{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 4; ++i)
      waiters.emplace_back([&] {
        while (!stop.load(std::memory_order_acquire)) {
          (void)WMTOcclusionStateIsOccluded(&s);
          (void)WMTOcclusionStateWaitUntilVisible(&s, 5);
          waits.fetch_add(1, std::memory_order_relaxed);
        }
      });
    std::thread flipper([&] {
      for (int i = 0; i < 200; ++i) {
        WMTOcclusionStateSet(&s, true);
        if ((i & 7) == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        else std::this_thread::yield();
        WMTOcclusionStateSet(&s, false);
        std::this_thread::yield();
      }
      stop.store(true, std::memory_order_release);
      WMTOcclusionStateSet(&s, false);
    });
    flipper.join();
    for (auto &t : waiters) t.join();
    check("stress_waits", waits.load(std::memory_order_relaxed) > 0 && !WMTOcclusionStateIsOccluded(&s));
    WMTOcclusionStateDestroy(&s);
  }

  // 5. Release before async observer attachment skips observation and leaves state non-blocking.
  {
    WMTOcclusionState s;
    WMTOcclusionStateInit(&s);
    WMTOcclusionStateRelease(&s);
    check("release_before_observe", WMTOcclusionStateIsReleased(&s) && !WMTOcclusionStateIsOccluded(&s));
    auto t0 = Clock::now();
    check("release_before_observe_wait", WMTOcclusionStateWaitUntilVisible(&s, 2000) && ms_since(t0) < 50);
    WMTOcclusionStateDestroy(&s);
  }

  if (failures) return 1;
  std::puts("window_occlusion: all cases passed");
  return 0;
}
