// contract: WMTDisplayCache caches per-display gamut/refresh rate and secondary display IDs across threads,
// invalidates on reconfiguration/profile change, rejects stale writes from superseded generations, and evicts when full.
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

#include "unix/display_cache.h"

namespace {
std::atomic<int> failures{0};
void expect(bool cond, const char *msg) {
  if (!cond) { (void)std::fprintf(stderr, "FAIL: %s\n", msg); failures.fetch_add(1, std::memory_order_relaxed); }
}
WMTDisplayCachedProperties make_props(double hz, float rx) {
  return {{rx, 0.33f}, {0.15f, 0.06f}, {0.30f, 0.60f}, {0.3127f, 0.3290f}, hz};
}
bool eq(const WMTDisplayCachedProperties &a, const WMTDisplayCachedProperties &b) {
  return std::memcmp(&a, &b, sizeof(a)) == 0;
}
} // namespace

int main() {
  // 1. Hit/miss, invalidation, and stale-write rejection.
  {
    WMTDisplayCache c;
    WMTDisplayCacheInit(&c);
    WMTDisplayCachedProperties out{};
    uint64_t g1 = 0, g2 = 0;
    expect(!WMTDisplayCacheLookup(&c, 1, &out, &g1) && g1 == 1, "initial miss + gen 1");
    const auto p1 = make_props(60.0, 0.64f), p2 = make_props(120.0, 0.68f);
    WMTDisplayCacheStore(&c, 1, g1, &p1);
    expect(WMTDisplayCacheLookup(&c, 1, &out, nullptr) && eq(out, p1), "cached props hit");
    WMTDisplayCacheInvalidate(&c);
    expect(!WMTDisplayCacheLookup(&c, 1, &out, nullptr), "miss after invalidate");
    WMTDisplayCacheStore(&c, 1, g1, &p1); // stale generation rejected
    expect(!WMTDisplayCacheLookup(&c, 1, &out, &g2) && g2 == g1 + 1, "stale write rejected");
    WMTDisplayCacheStore(&c, 1, g2, &p2);
    expect(WMTDisplayCacheLookup(&c, 1, &out, nullptr) && eq(out, p2), "fresh write hits");
    WMTDisplayCacheDestroy(&c);
  }

  // 2. Secondary display ID (including negative 0), invalidation, and stale-write rejection.
  {
    WMTDisplayCache c;
    WMTDisplayCacheInit(&c);
    uint32_t id = 999;
    uint64_t g1 = 0, g2 = 0;
    expect(!WMTDisplayCacheLookupSecondary(&c, &id, &g1), "secondary initial miss");
    WMTDisplayCacheStoreSecondary(&c, g1, 0);
    expect(WMTDisplayCacheLookupSecondary(&c, &id, nullptr) && id == 0, "secondary cached zero");
    WMTDisplayCacheInvalidate(&c);
    WMTDisplayCacheStoreSecondary(&c, g1, 42);
    expect(!WMTDisplayCacheLookupSecondary(&c, &id, &g2), "secondary stale store ignored");
    WMTDisplayCacheStoreSecondary(&c, g2, 42);
    expect(WMTDisplayCacheLookupSecondary(&c, &id, nullptr) && id == 42, "secondary updated");
    WMTDisplayCacheDestroy(&c);
  }

  // 3. 16-entry eviction and in-place update.
  {
    WMTDisplayCache c;
    WMTDisplayCacheInit(&c);
    for (uint32_t i = 1; i <= WMT_DISPLAY_CACHE_CAPACITY; i++) {
      const auto p = make_props(60.0 + i, 0.6f);
      WMTDisplayCacheStore(&c, i, 1, &p);
    }
    const auto p17 = make_props(144.0, 0.67f), p2 = make_props(240.0, 0.69f);
    WMTDisplayCacheStore(&c, 17, 1, &p17);
    WMTDisplayCachedProperties out{};
    expect(!WMTDisplayCacheLookup(&c, 1, &out, nullptr), "oldest evicted");
    expect(WMTDisplayCacheLookup(&c, 17, &out, nullptr) && eq(out, p17), "display 17 stored");
    expect(WMTDisplayCacheLookup(&c, 2, &out, nullptr) && out.refresh_rate == 62.0, "display 2 retained");
    WMTDisplayCacheStore(&c, 2, 1, &p2);
    expect(WMTDisplayCacheLookup(&c, 2, &out, nullptr) && eq(out, p2), "in-place update");
    WMTDisplayCacheDestroy(&c);
  }

  // 4. Multi-threaded lookup/store/secondary + concurrent invalidation stress.
  {
    WMTDisplayCache c;
    WMTDisplayCacheInit(&c);
    std::atomic<bool> stop{false};
    std::array<std::thread, 6> threads{};
    for (size_t t = 0; t < threads.size(); t++) {
      threads[t] = std::thread([&c, t]() {
        for (int i = 0; i < 4000; i++) {
          const uint32_t d = static_cast<uint32_t>((static_cast<int>(t) + i) % 20) + 1;
          WMTDisplayCachedProperties out{};
          uint64_t g = 0;
          if (!WMTDisplayCacheLookup(&c, d, &out, &g)) {
            const auto p = make_props(60.0 + d, 0.64f);
            WMTDisplayCacheStore(&c, d, g, &p);
          } else {
            expect(out.refresh_rate == 60.0 + d, "no torn read");
          }
          uint32_t sec = 0;
          uint64_t sg = 0;
          if (!WMTDisplayCacheLookupSecondary(&c, &sec, &sg)) WMTDisplayCacheStoreSecondary(&c, sg, 2);
        }
      });
    }
    std::thread inv([&] { while (!stop.load(std::memory_order_relaxed)) { WMTDisplayCacheInvalidate(&c); std::this_thread::yield(); } });
    for (auto &th : threads) th.join();
    stop.store(true, std::memory_order_relaxed);
    inv.join();
    WMTDisplayCacheDestroy(&c);
  }

  if (failures.load(std::memory_order_relaxed) == 0) (void)std::printf("PASS: host_display_cache\n");
  return failures.load(std::memory_order_relaxed) ? 1 : 0;
}
