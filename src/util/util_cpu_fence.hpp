#pragma once
#include "winemetal.h"
#include <atomic>
#include <cstdint>
#include <mutex>

namespace mullion {

// std::atomic::wait while `value` holds `old`, without the clock read when it no longer does: libc++'s wait reads
// high_resolution_clock before it first looks at the value (__libcpp_thread_poll_with_backoff), and that clock is a
// system call in Wine on macOS (QueryPerformanceCounter: hundreds of ns, and the dispatcher's register saves). the
// encoding thread waits so for each pipeline it sets, which a pipeline compiled long ago never needs
template <typename T, typename U>
inline void
wait_while(const std::atomic<T> &value, U old, std::memory_order order = std::memory_order_seq_cst) {
  if (value.load(order) == T(old))
    value.wait(T(old), order);
}

// contended waits compare the same word on the host without using Wine's per-thread alerts.
class CpuMutex {
  enum State : uint64_t { Free, Held, Contended };
  static_assert(sizeof(std::atomic<State>) == sizeof(uint64_t) && std::atomic<State>::is_always_lock_free);
  alignas(8) std::atomic<State> state_{Free};

public:
  void lock() {
    auto expected = Free;
    if (state_.compare_exchange_strong(expected, Held, std::memory_order_acquire, std::memory_order_relaxed))
      return;
    while (state_.exchange(Contended, std::memory_order_acquire) != Free)
      WMTWaitForCPUValue(&state_, Contended);
  }

  void unlock() {
    if (state_.exchange(Free, std::memory_order_release) == Contended)
      WMTWakeCPUWaiters(&state_);
  }
};

// first use can race on the same guest wait as a mutex, including the guard of a local static.
class CpuOnce {
  CpuMutex mutex_;
  std::atomic<bool> done_{false};

public:
  template <typename Initialize>
  void operator()(Initialize initialize) {
    if (done_.load(std::memory_order_acquire))
      return;
    std::lock_guard lock(mutex_);
    if (!done_.load(std::memory_order_relaxed)) {
      initialize();
      done_.store(true, std::memory_order_release);
    }
  }
};

class CpuFence {
public:
  explicit CpuFence(uint64_t initial = 0) : value_(initial) {}

  void wait(uint64_t target) {
    if (signaledValue() >= target)
      return;
    // either the producer sees the waiter, or the waiter sees the new sequence. the kernel compares
    // that same sequence when it parks, without going through the guest's per-thread alert.
    waiters_.fetch_add(1);
    for (auto current = value_.load(); current < target; current = value_.load())
      WMTWaitForCPUValue(&value_, current);
    waiters_.fetch_sub(1, std::memory_order_release);
  }

  void advance() {
    value_.fetch_add(1);
    wake();
  }

  void signal(uint64_t value) {
    auto current = value_.load(std::memory_order_relaxed);
    do {
      if (value <= current)
        return;
    } while (!value_.compare_exchange_weak(current, value, std::memory_order_seq_cst, std::memory_order_relaxed));
    wake();
  }

  uint64_t signaledValue(std::memory_order order = std::memory_order_acquire) const {
    return value_.load(order);
  }

private:
  void wake() {
    if (waiters_.load())
      WMTWakeCPUWaiters(&value_);
  }

  static_assert(sizeof(std::atomic_uint64_t) == sizeof(uint64_t) && std::atomic_uint64_t::is_always_lock_free);
  alignas(8) std::atomic_uint64_t value_;
  std::atomic_uint32_t waiters_{0};
};
} // namespace mullion
