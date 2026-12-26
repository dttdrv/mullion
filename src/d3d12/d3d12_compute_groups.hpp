#pragma once
#include <algorithm>
#include <cstdint>

namespace mullion {

// the threadgroups of `threads` each GPU core keeps at once for a compute dispatch whose threadgroups wait for one
// another (MTLD3D12Device::GroupsAtOnce). a coherent loop that keeps per-thread state across a group barrier can stall
// on Apple9 (before Apple10) with more than 512 threads per core (d3d12_residency_live, DXBC and DXIL on M4 Pro), so
// its budget is capped there; a loop that only reads globally coherent memory, or a shader that only takes locks, keeps
// the larger part (#437). a group of 1024 threads still gets one per core: the division rounds down and the least is 1.
inline uint64_t
GroupsPerCore(
    uint64_t max_threads_per_threadgroup, uint64_t threads, bool groups_state_across_barrier, bool apple9,
    bool apple10
) {
  uint64_t budget = max_threads_per_threadgroup;
  if (groups_state_across_barrier && apple9 && !apple10)
    budget = std::min<uint64_t>(budget, 512);
  return std::max<uint64_t>(threads ? budget / threads : 1, 1);
}

} // namespace mullion
