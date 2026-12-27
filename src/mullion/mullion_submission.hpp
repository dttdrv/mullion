#pragma once

#include "util_cpu_fence.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace mullion {

// a slot is free after its commands and references have been released, which can be later
// than publishing the results of its GPU work. submitters reserve in order, starting at one.
template <typename Slot, std::size_t Capacity>
class SubmissionRing {
  std::array<Slot, Capacity> slots_;

public:
  CpuFence retired;

  Slot &
  operator[](uint64_t seq) {
    return slots_[seq % Capacity];
  }

  void
  waitForSlot(uint64_t seq) {
    if (seq > Capacity)
      retired.wait(seq - Capacity);
  }
};

} // namespace mullion
