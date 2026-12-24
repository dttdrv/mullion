#pragma once

namespace mullion {

// a released texture can still be resident in the pool. after giving that memory back, check the working set
// again: other allocations may have changed it since the first attempt
template <typename Admit, typename Allocate, typename Drain>
auto
AllocateHeap(Admit admit, Allocate allocate, Drain drain) {
  auto attempt = [&]() -> decltype(allocate()) {
    if (!admit())
      return {};
    return allocate();
  };
  auto heap = attempt();
  if (!heap) {
    drain();
    heap = attempt();
  }
  return heap;
}

} // namespace mullion
