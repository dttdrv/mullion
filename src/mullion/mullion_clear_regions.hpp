#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace mullion {

struct ClearRect {
  uint32_t x, y, width, height;
};

// an empty list selects the whole view. a listed rectangle clipped away selects nothing.
template <typename Rect, typename Fn>
void
ForEachClearRect(std::span<const Rect> rects, uint32_t width, uint32_t height, Fn &&fn) {
  if (rects.empty()) {
    if (width && height)
      fn(ClearRect{0, 0, width, height});
    return;
  }
  for (auto &rect : rects) {
    auto x = std::max<int64_t>(rect.left, 0), y = std::max<int64_t>(rect.top, 0);
    auto w = std::min<int64_t>(rect.right, width) - x, h = std::min<int64_t>(rect.bottom, height) - y;
    if (w > 0 && h > 0)
      fn(ClearRect{uint32_t(x), uint32_t(y), uint32_t(w), uint32_t(h)});
  }
}

struct TexelClearRange {
  uint64_t first;
  uint32_t count;

  template <typename Rect, typename Fn>
  void
  forEach(std::span<const Rect> rects, Fn &&fn) const {
    ForEachClearRect(rects, count, 1, [&](ClearRect area) {
      fn(TexelClearRange{first + area.x, area.width});
    });
  }
};

struct ClearBytes {
  uint64_t offset;
  uint32_t length;
};

// the descriptor's 32-bit bound keeps only complete elements. the stride still comes from the view.
constexpr uint32_t
BufferViewBytes(uint32_t elements, uint32_t stride) {
  uint64_t bytes = uint64_t(elements) * stride;
  return bytes <= UINT32_MAX ? uint32_t(bytes) : UINT32_MAX / stride * stride;
}

struct BufferClearRange {
  uint64_t byteOffset;
  uint32_t byteLength, byteStride;

  static constexpr BufferClearRange
  fromElements(uint64_t first, uint32_t count, uint32_t stride) {
    return {first * stride, BufferViewBytes(count, stride), stride};
  }

  template <typename Rect, typename Fn>
  void
  forEach(std::span<const Rect> rects, Fn &&fn) const {
    if (!byteStride)
      return;
    ForEachClearRect(rects, byteLength / byteStride, 1, [&](ClearRect area) {
      fn(ClearBytes{byteOffset + uint64_t(area.x) * byteStride, area.width * byteStride});
    });
  }
};

} // namespace mullion
