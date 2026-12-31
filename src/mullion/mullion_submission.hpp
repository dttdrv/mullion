#pragma once

#include "Metal.hpp"
#include "util_cpu_fence.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace mullion {

constexpr uint32_t kCommandChunkCount = 32;

class SubmissionQueue {
  // borrowed from the device or the allocation heartbeat. only the submitter changes membership.
  WMT::ResidencySet resident_;

  // borrowed while recording. Metal retains both objects when it starts each buffer.
  struct Timeline {
    WMT::Fence fence;
    WMT::SharedEvent event;
    WMTMetal4BindingLayout bindings;
  };
  Timeline timeline_;

public:
  WMT::Reference<WMT::MTL4CommandQueue> queue;

  void
  Create(WMT::Device device, WMT::Fence fence, WMT::SharedEvent event, WMTMetal4BindingLayout bindings) {
    queue = device.newMTL4CommandQueue();
    timeline_ = {fence, event, bindings};
  }

  WMT::Reference<WMT::Metal4CommandBuffer>
  Begin(uint64_t value) {
    return queue.newCommandBuffer(timeline_.fence, timeline_.event, value, timeline_.bindings);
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
