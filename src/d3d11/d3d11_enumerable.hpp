#pragma once
#include "d3d11_device.hpp"

namespace mullion {

struct SUBRESOURCE_ENTRY {
  uint32_t SubresourceId;
  uint32_t MipLevel;
  uint32_t ArraySlice;
};

struct SubresourceRange {
  uint32_t mips;
  uint32_t slices;

  struct Iterator {
    uint32_t mips;
    SUBRESOURCE_ENTRY entry;
    SUBRESOURCE_ENTRY &operator*() { return entry; }
    Iterator &operator++() {
      entry.SubresourceId++;
      if (++entry.MipLevel == mips) {
        entry.MipLevel = 0;
        entry.ArraySlice++;
      }
      return *this;
    }
    bool operator!=(const Iterator &o) const { return entry.ArraySlice != o.entry.ArraySlice; }
  };

  Iterator begin() const { return {mips, {0, 0, mips ? 0u : slices}}; }
  Iterator end() const { return {mips, {0, 0, slices}}; }
};

template <typename Desc>
inline SubresourceRange
EnumerateSubresources(const Desc &desc) {
  if constexpr (requires { desc.ArraySize; })
    return {desc.MipLevels, desc.ArraySize};
  else
    return {desc.MipLevels, 1u};
}

} // namespace mullion
