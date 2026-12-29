// contract: D3D12_BUFFER_UAV counts structures in NumElements and bytes in StructureByteStride.
// a 32-bit descriptor bound keeps whole elements. clipping its last element must preserve the stride.
// D3D11.3 5.2.3.3 gives an empty list the whole view and an empty rectangle no pixels.
#include "../../src/mullion/mullion_clear_regions.hpp"
#include <cstdio>

int
main() {
  using namespace mullion;
  struct Rect {
    int32_t left, top, right, bottom;
  };
  unsigned wrong = 0;
  auto check = [&](bool ok, const char *what) {
    if (!ok) {
      wrong++;
      if (wrong == 1)
        printf("wrong %s\n", what);
    }
  };
  constexpr uint64_t boundary = 1ull << 32;
  // the last representable element ends at or below UINT32_MAX, less than one stride short of 4 GiB.
  for (uint32_t stride = 32; stride <= 2048; stride += 4) {
    const uint32_t count = uint32_t((boundary - 1) / stride);
    auto view = BufferClearRange::fromElements(3, count + 1, stride);
    const Rect rects[]{
        {int32_t(count - 1), 0, int32_t(count), 1},
        {int32_t(count), 0, INT32_MAX, 1},
        {0, 1, INT32_MAX, INT32_MAX},
    };
    unsigned writes = 0;
    view.forEach(std::span<const Rect>(rects), [&](ClearBytes bytes) {
      writes++;
      check(bytes.offset == (uint64_t(count) + 2) * stride && bytes.length == stride, "structured tail");
    });
    check(writes == 1, "tail guard");
  }

  auto crossing = BufferClearRange::fromElements(boundary / 4 - 1, 3, 4);
  unsigned writes = 0;
  crossing.forEach(std::span<const Rect>{}, [&](ClearBytes bytes) {
    writes++;
    check(bytes.offset == boundary - 4 && bytes.length == 12, "raw view across 4 GiB");
  });
  check(writes == 1, "whole raw view");
  const Rect cut[]{{INT32_MIN, 0, 2, 1}, {1, 0, 1, 1}, {1, 1, 2, 0}, {2, -1, INT32_MAX, 1}};
  writes = 0;
  TexelClearRange{boundary + 7, 3}.forEach(std::span<const Rect>(cut), [&](TexelClearRange texels) {
    check(texels.first == boundary + (writes ? 9 : 7) && texels.count == (writes ? 1 : 2), "typed start");
    writes++;
  });
  check(writes == 2, "empty and reversed rectangles");
  BufferClearRange::fromElements(9, 0, 12).forEach(std::span<const Rect>{}, [&](ClearBytes) {
    check(false, "zero elements");
  });

  const Rect box[]{{-2, 1, 5, 6}, {2, 2, 3, 3}, {4, 3, 8, 8}};
  unsigned covered[3][4]{};
  ForEachClearRect(std::span<const Rect>(box), 4, 3, [&](ClearRect area) {
    if (area.x >= 4 || area.y >= 3 || area.width > 4 - area.x || area.height > 3 - area.y)
      return check(false, "outside surface");
    for (unsigned y = area.y; y < area.y + area.height; y++)
      for (unsigned x = area.x; x < area.x + area.width; x++)
        covered[y][x]++;
  });
  for (int y = 0; y < 3; y++)
    for (int x = 0; x < 4; x++) {
      unsigned want = 0;
      for (auto r : box)
        want += r.left <= x && x < r.right && r.top <= y && y < r.bottom;
      check(covered[y][x] == want, "two-dimensional clipping");
    }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong != 0;
}
