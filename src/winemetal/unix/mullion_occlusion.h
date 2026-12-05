#pragma once

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
#include <atomic>
using wmt_atomic_bool = std::atomic<bool>;
#define WMT_OCCL_LOAD(a) ((a)->load(std::memory_order_acquire))
#define WMT_OCCL_STORE(a, v) ((a)->store((v), std::memory_order_release))
#define WMT_OCCL_XCHG(a, v) ((a)->exchange((v), std::memory_order_acq_rel))
#else
#include <stdatomic.h>
typedef _Atomic bool wmt_atomic_bool;
#define WMT_OCCL_LOAD(a) atomic_load_explicit((a), memory_order_acquire)
#define WMT_OCCL_STORE(a, v) atomic_store_explicit((a), (v), memory_order_release)
#define WMT_OCCL_XCHG(a, v) atomic_exchange_explicit((a), (v), memory_order_acq_rel)
#endif

// Lock-free macOS window occlusion state with monotonic timed wait and broadcast/teardown wake.
struct WMTOcclusionState {
  wmt_atomic_bool occluded, released;
  pthread_mutex_t wake_mutex;
  pthread_cond_t wake_cond;
};

static inline void WMTOcclusionStateInit(struct WMTOcclusionState *s) {
  WMT_OCCL_STORE(&s->occluded, false);
  WMT_OCCL_STORE(&s->released, false);
  pthread_mutex_init(&s->wake_mutex, NULL);
  pthread_cond_init(&s->wake_cond, NULL);
}
static inline void WMTOcclusionStateDestroy(struct WMTOcclusionState *s) {
  pthread_cond_destroy(&s->wake_cond);
  pthread_mutex_destroy(&s->wake_mutex);
}
static inline bool WMTOcclusionStateIsOccluded(struct WMTOcclusionState *s) { return WMT_OCCL_LOAD(&s->occluded); }
static inline bool WMTOcclusionStateIsReleased(struct WMTOcclusionState *s) { return WMT_OCCL_LOAD(&s->released); }

static inline bool WMTOcclusionStateSet(struct WMTOcclusionState *s, bool occluded) {
  pthread_mutex_lock(&s->wake_mutex);
  bool prev = WMT_OCCL_XCHG(&s->occluded, occluded);
  if (prev && !occluded) pthread_cond_broadcast(&s->wake_cond);
  pthread_mutex_unlock(&s->wake_mutex);
  return prev;
}

static inline void WMTOcclusionStateRelease(struct WMTOcclusionState *s) {
  pthread_mutex_lock(&s->wake_mutex);
  WMT_OCCL_STORE(&s->released, true);
  pthread_cond_broadcast(&s->wake_cond);
  pthread_mutex_unlock(&s->wake_mutex);
}

static inline bool WMTOcclusionStateWaitUntilVisible(struct WMTOcclusionState *s, uint32_t timeout_ms) {
  if (!WMT_OCCL_LOAD(&s->occluded)) return true;
  if (timeout_ms == 0 || WMT_OCCL_LOAD(&s->released)) return !WMT_OCCL_LOAD(&s->occluded);
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t deadline = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec + (uint64_t)timeout_ms * 1000000ULL;
  pthread_mutex_lock(&s->wake_mutex);
  while (WMT_OCCL_LOAD(&s->occluded) && !WMT_OCCL_LOAD(&s->released)) {
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    if (now >= deadline) break;
    uint64_t rem = deadline - now;
    struct timespec rel = {(time_t)(rem / 1000000000ULL), (long)(rem % 1000000000ULL)};
    if (pthread_cond_timedwait_relative_np(&s->wake_cond, &s->wake_mutex, &rel) == ETIMEDOUT) break;
  }
  bool visible = !WMT_OCCL_LOAD(&s->occluded);
  pthread_mutex_unlock(&s->wake_mutex);
  return visible;
}
#undef WMT_OCCL_LOAD
#undef WMT_OCCL_STORE
#undef WMT_OCCL_XCHG
