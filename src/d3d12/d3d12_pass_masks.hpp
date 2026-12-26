#pragma once
#include <atomic>
#include <cstdint>

namespace mullion {

// Keeping extra attachments avoids storing and loading the pass's targets. Each additional mask costs a Metal
// pipeline per set of formats, even for a pipeline that never writes a color. Keep the first eight per pipeline
// (the nonempty subsets of three targets fit), then start a pass with just the targets the draw needs. The slots
// only go from empty to occupied; command lists sharing a pipeline publish no other data through them.
class PassMasks {
  std::atomic<uint16_t> extra_[8]{};

public:
  bool
  Keep(uint32_t present, uint32_t needed) {
    if (present == needed)
      return true;
    if (needed & ~present)
      return false;
    for (auto &slot : extra_) {
      auto mask = slot.load(std::memory_order_relaxed);
      if (!mask && slot.compare_exchange_strong(mask, uint16_t(present), std::memory_order_relaxed))
        return true;
      if (mask == present)
        return true;
    }
    return false;
  }
};

} // namespace mullion
