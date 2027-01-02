#pragma once

#include "mullion_command_queue.hpp"
#include "mullion_device.hpp"
#include "mullion_blend.hpp"
#include <unordered_set>

namespace mullion {

class ImmediateDevice final : public Device {
public:
  explicit ImmediateDevice(WMT::Device device) : Device(device), queue_(device, commands()) {}
  CommandQueue &queue() { return queue_; }

  const BlendBinding *blend(const auto &desc) try {
    std::lock_guard lock(blend_lock_);
    return &*blends_.emplace(desc).first;
  } catch (const std::bad_alloc &) {
    return nullptr;
  }

private:
  mullion::mutex blend_lock_;
  std::unordered_set<BlendBinding, BlendBinding::Hash> blends_;
  CommandQueue queue_;
};

} // namespace mullion
