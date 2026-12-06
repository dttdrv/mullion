#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace mullion {

// Shared per-factory window association flags accessed by both MTLDXGIFactory
// and SwapChainWindowHook without creating a COM reference from the hook back
// to the factory.
template <typename WindowKey, typename Mutex = std::mutex>
class WindowAssociationFlagsTable {
public:
  void set(WindowKey window, uint32_t value) {
    std::lock_guard<Mutex> lock(mutex_);
    if (window)
      flags_[window] = value;
    else
      flags_.clear();
  }

  uint32_t get(WindowKey window) const {
    std::lock_guard<Mutex> lock(mutex_);
    auto it = flags_.find(window);
    return it != flags_.end() ? it->second : 0u;
  }

  static constexpr bool allowsAltEnter(uint32_t flags, uint32_t no_window_changes, uint32_t no_alt_enter) {
    return (flags & (no_window_changes | no_alt_enter)) == 0;
  }

private:
  mutable Mutex mutex_;
  std::unordered_map<WindowKey, uint32_t> flags_;
};

} // namespace mullion
