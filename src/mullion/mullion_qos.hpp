#pragma once
#include "util_env.hpp"
#include "winemetal.h"

namespace mullion::qos {

// Mullion sets its threads' macOS quality of service itself, which Wine's thread priorities do not reach: the threads
// that encode, submit and wait for the GPU are user-interactive, and those that compile pipelines utility
// (MULLION_THREAD_QOS=background: background; 0 leaves them as Wine makes them), so a burst of compiles takes the CPU
// from no frame. Apple's
// shader-compilation guidance removed a hitch by this alone (WWDC 2023 "Reduce shader compilation stutter")
inline const std::string &
Mode() {
  static const std::string mode = [] {
    auto value = env::getEnvVar("MULLION_THREAD_QOS");
    return value.empty() ? std::string("1") : value;
  }();
  return mode;
}

inline void
Compile() {
  if (Mode() == "1")
    WMTSetThreadQoS(1);
  else if (Mode() == "background")
    WMTSetThreadQoS(0);
}

// a compile nothing waits for (DeferredPipeline's background queue): background, below the compiles draws wait for
inline void
Background() {
  if (Mode() == "1" || Mode() == "background")
    WMTSetThreadQoS(0);
}

inline void
Render() {
  if (Mode() == "1" || Mode() == "background")
    WMTSetThreadQoS(3);
}

} // namespace mullion::qos

#include "log/log.hpp"
#include <atomic>
#include <chrono>

namespace mullion::pipeline_waits {

// MULLION_PIPELINE_WAITS=1 counts the draws and dispatches that wait for their pipeline's compile (D3D12's
// DeferredPipeline, D3D11's compile threads), and every 10 s writes how many waited, for how long in all and at most,
// to the log: the measure of compile stutter, a cold cache against a warm one
inline bool
Enabled() {
  static const bool on = env::getEnvVar("MULLION_PIPELINE_WAITS") == "1";
  return on;
}

inline void
Waited(std::chrono::steady_clock::duration took) {
  static std::atomic<uint64_t> count{0}, total_us{0}, max_us{0}, all_count{0}, all_us{0};
  static std::atomic<int64_t> since{0};
  uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(took).count();
  count++, total_us += us, all_count++, all_us += us;
  for (uint64_t seen = max_us.load(); us > seen && !max_us.compare_exchange_weak(seen, us);)
    ;
  int64_t now = std::chrono::steady_clock::now().time_since_epoch().count(), last = since.load();
  if (!last) {
    since.compare_exchange_strong(last, now);
    return;
  }
  if (now - last >= std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(10)).count() &&
      since.compare_exchange_strong(last, now)) {
    uint64_t n = count.exchange(0), t = total_us.exchange(0), m = max_us.exchange(0);
    WARN("pipeline waits: ", n, " in the last 10 s, ", t / 1000, " ms in all, the longest ", m / 1000, " ms; ",
         all_count.load(), " since the start, ", all_us.load() / 1000, " ms");
  }
}

// times `wait` when it is not done yet (`done`), as one pipeline wait
template <typename Done, typename Wait>
inline void
Time(Done &&done, Wait &&wait) {
  if (!Enabled() || done()) {
    wait();
    return;
  }
  auto start = std::chrono::steady_clock::now();
  wait();
  Waited(std::chrono::steady_clock::now() - start);
}

} // namespace mullion::pipeline_waits
