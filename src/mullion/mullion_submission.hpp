#pragma once

#include "Metal.hpp"
#include "util_cpu_fence.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace mullion {

template <bool Metal4>
class SubmissionQueue {
  // borrowed from the device or the allocation heartbeat. only the submitter changes membership.
  WMT::ResidencySet resident_;

public:
  using Queue = std::conditional_t<Metal4, WMT::MTL4CommandQueue, WMT::CommandQueue>;
  using Buffer = std::conditional_t<Metal4, WMT::Metal4CommandBuffer, WMT::CommandBuffer>;
  WMT::Reference<Queue> queue;

  void
  Create(WMT::Device device, uint64_t capacity) {
    if constexpr (Metal4)
      queue = device.newMTL4CommandQueue();
    else
      queue = device.newCommandQueue(capacity);
  }

  // transient heap sets stay on their individual buffers. Metal may enumerate those heaps on reuse.
  void
  SetDeviceResidency(WMT::ResidencySet set) {
    if (set == resident_)
      return;
    if (resident_)
      MTLCommandQueue_removeResidencySet(queue, resident_);
    if (set)
      MTLCommandQueue_addResidencySet(queue, set);
    resident_ = set;
  }
};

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
