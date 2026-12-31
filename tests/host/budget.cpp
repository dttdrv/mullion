// contract: the budget DXGI reports (QueryVideoMemoryInfo) is lowered as macOS's memory pressure rises, as Windows
// lowers a budget so a game shrinks its pools before the system pages ("the OS ... will reduce the budget as needed",
// Microsoft, "Residency" in the Direct3D 12 programming guide), and never raised by it. every working set, budget
// factor (MULLION_BUDGET_FACTOR's 0.25 to 0.95, as mullion_memory.cpp makes its share), memory held and memory free
// gives a budget at warning pressure no larger than at normal pressure, one at critical pressure no larger than at
// warning, and none larger than the share the factor gives
#include "../../src/mullion/mullion_budget.hpp"
#include <cstdio>

int
main() {
  unsigned wrong = 0, checked = 0;
  for (uint64_t working_set : {uint64_t(0), uint64_t(1) << 20, (uint64_t(16) << 30) / 3 * 2, uint64_t(96) << 30})
    for (uint64_t factor = 2500; factor <= 9500; factor += 500)
      for (uint64_t allocated : {uint64_t(0), working_set / 4, working_set, working_set * 2})
        for (uint64_t available : {uint64_t(0), working_set / 8, working_set}) {
          const uint64_t limit = working_set / 20 * 19;
          const uint64_t share = factor == 9500 ? limit : working_set / 10000 * factor;
          uint64_t normal = mullion::memory::BudgetAt(limit, share, 1, allocated, available);
          uint64_t warning = mullion::memory::BudgetAt(limit, share, 2, allocated, available);
          uint64_t critical = mullion::memory::BudgetAt(limit, share, 4, allocated, available);
          checked++;
          if (normal > share || warning > normal || critical > warning) {
            if (wrong++ < 8)
              printf("working set %llu, factor %llu, allocated %llu, available %llu: %llu, %llu, %llu\n",
                     (unsigned long long)working_set, (unsigned long long)factor, (unsigned long long)allocated,
                     (unsigned long long)available, (unsigned long long)normal, (unsigned long long)warning,
                     (unsigned long long)critical);
          }
        }
  // Under warning/critical pressure on a 16 GiB Mac with zero available RAM and high GPU usage, the reported budget
  // must drop below current GPU allocations so residency managers actively evict instead of assuming headroom.
  {
    const uint64_t ws = (uint64_t(16) << 30) / 3 * 2;
    const uint64_t limit = ws / 20 * 19;
    const uint64_t share = ws / 10000 * 4500;
    const uint64_t allocated = uint64_t(3600) << 20;
    const uint64_t warning = mullion::memory::BudgetAt(limit, share, 2, allocated, 0);
    const uint64_t critical = mullion::memory::BudgetAt(limit, share, 4, allocated, 0);
    checked++;
    if (!(warning < allocated && critical < warning)) {
      wrong++;
      printf("16 GiB pressure contraction failed: allocated=%llu warning=%llu critical=%llu\n",
             (unsigned long long)allocated, (unsigned long long)warning, (unsigned long long)critical);
    }
  }
  printf("%s: %u of %u checks wrong\n", wrong ? "failed" : "passed", wrong, checked);
  return wrong ? 1 : 0;
}
