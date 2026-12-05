#pragma once
#include <algorithm>
#include <cstdint>

namespace mullion::memory {

// the budget at macOS's memory pressure (1 normal, 2 warning, 4 critical), from what it is at normal pressure: the
// limit, or the share MULLION_BUDGET_FACTOR gives if less. at warning pressure three quarters of it, and no more than
// what the device holds plus what macOS can still give without paging; at critical half of it. every level scales
// from the normal one, so the budget never rises with the pressure
inline uint64_t
BudgetAt(uint64_t limit, uint64_t share, uint64_t pressure, uint64_t allocated, uint64_t available) {
  const uint64_t full = std::min(limit, share);
  if (pressure >= 4)
    return full / 2;
  if (pressure >= 2)
    return std::max(full / 2, std::min(full / 4 * 3, allocated + available));
  return full;
}

} // namespace mullion::memory
