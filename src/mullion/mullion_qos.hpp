#pragma once
#include "log/log.hpp"
#include "util_env.hpp"
#include "thread.hpp"
#include "winemetal.h"
#include <atomic>

namespace mullion::qos {

// Mullion's threads' macOS quality of service: the threads that encode, submit and wait for the GPU user-interactive,
// and those that compile pipelines utility, so a burst of compiles takes the CPU from no frame (WWDC 2023 "Reduce
// shader compilation stutter"). a Wine that maps Windows priorities to macOS (server/thread.c: stock Wine 11.13,
// CrossOver 26) applies Mach policies to every thread it starts, and macOS then refuses a QoS class
// (pthread_set_qos_class_self_np gives EPERM): there the threads' Windows priorities govern. the class is set where Wine
// leaves the scheduling to macOS
inline void
Set(uint32_t level) {
  static std::atomic<bool> told{false};
  if (!WMTSetThreadQoS(level) && !told.exchange(true))
    DEBUG("thread QoS: Wine sets this process's thread scheduling, its priorities stand");
}

// leave the submitting thread a core
inline uint32_t
CompileLimit() {
  const auto cores = thread::hardware_concurrency();
  return cores > 1 ? cores - 1 : 1;
}

inline void
Compile() {
  Set(1);
}

// a compile nothing waits for (DeferredPipeline's background queue): background, below the compiles draws wait for
inline void
Background() {
  Set(0);
}

inline void
Render() {
  Set(3);
}

} // namespace mullion::qos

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

template <typename Wait>
inline void
Time(Wait &&wait) {
  if (!Enabled())
    return wait();
  auto start = std::chrono::steady_clock::now();
  wait();
  Waited(std::chrono::steady_clock::now() - start);
}

} // namespace mullion::pipeline_waits
