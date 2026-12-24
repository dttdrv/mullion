#pragma once
#include <algorithm>
#include <cstdint>

namespace mullion::memory {

// the budget at macOS's memory pressure (1 normal, 2 warning, 4 critical), from what it is at normal pressure: the
// limit, or the share MULLION_BUDGET_FACTOR gives if less. at warning pressure at most three quarters of it and
// capped by 3/4 of current GPU allocations plus what macOS still has available (down to half of normal), so residency
// managers actively evict when free RAM is exhausted; at critical pressure at most half of normal and capped by half
// of current GPU allocations plus available (down to a quarter of normal). every level scales monotonically so the
// budget never rises with pressure
inline uint64_t
BudgetAt(uint64_t limit, uint64_t share, uint64_t pressure, uint64_t allocated, uint64_t available) {
  auto sat_add = [](uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; };
  const uint64_t full = std::min(limit, share);
  if (pressure < 2)
    return full;
  const uint64_t warning = std::max(full / 2, std::min(full / 4 * 3, sat_add(allocated / 4 * 3, available)));
  if (pressure >= 4)
    return std::min(warning, std::max(full / 4, std::min(full / 2, sat_add(allocated / 2, available))));
  return warning;
}

} // namespace mullion::memory
