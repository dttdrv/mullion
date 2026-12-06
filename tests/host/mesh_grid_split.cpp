// contract: a mesh or amplification (object) threadgroup grid split past its group limit (including Apple8's 65536
// object-group cap) partitions [0, x) x [0, y) x [0, z) into disjoint boxes of whole slices, whole rows, or parts of a
// row, each with at most `limit` groups, and never splits or overflows when the grid fits or has a zero dimension.
#include "../../src/mullion/mullion_geometry.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

static unsigned
check_case(uint32_t x, uint32_t y, uint32_t z, uint64_t limit, bool expect_split, bool verify_cells) {
  auto g = mullion::split_mesh_grid(x, y, z, limit);
  if (g.split != expect_split) {
    printf("wrong: split_mesh_grid(%u, %u, %u, %llu) split=%d expected=%d\n", x, y, z, (unsigned long long)limit,
           int(g.split), int(expect_split));
    return 1;
  }
  if (!g.split) {
    if (g.width != x || g.rows != y || g.slices != z) {
      printf("wrong: unsplit (%u, %u, %u, %llu) returned (%llu, %llu, %llu)\n", x, y, z, (unsigned long long)limit,
             (unsigned long long)g.width, (unsigned long long)g.rows, (unsigned long long)g.slices);
      return 1;
    }
    return 0;
  }
  if (!g.width || !g.rows || !g.slices || g.width > x || g.rows > y || g.slices > z ||
      g.width > limit || g.rows > limit / g.width || g.slices > limit / (g.width * g.rows)) {
    printf("wrong: invalid box (%llu, %llu, %llu) for (%u, %u, %u) limit=%llu\n", (unsigned long long)g.width,
           (unsigned long long)g.rows, (unsigned long long)g.slices, x, y, z, (unsigned long long)limit);
    return 1;
  }
  if (!verify_cells)
    return 0;

  uint64_t gx = x, gy = y, gz = z;
  uint64_t expected_total = gx * gy * gz;
  uint64_t covered = 0;
  std::vector<uint8_t> seen;
  if (expected_total <= 200000)
    seen.assign(size_t(expected_total), 0);

  for (uint64_t k = 0; k < gz; k += g.slices)
    for (uint64_t j = 0; j < gy; j += g.rows)
      for (uint64_t i = 0; i < gx; i += g.width) {
        uint64_t cx = std::min(g.width, gx - i);
        uint64_t cy = std::min(g.rows, gy - j);
        uint64_t cz = std::min(g.slices, gz - k);
        uint64_t groups = cx * cy * cz;
        if (!groups || groups > limit) {
          printf("wrong: chunk (%llu,%llu,%llu)+(%llu,%llu,%llu) has %llu groups > limit %llu\n",
                 (unsigned long long)i, (unsigned long long)j, (unsigned long long)k, (unsigned long long)cx,
                 (unsigned long long)cy, (unsigned long long)cz, (unsigned long long)groups, (unsigned long long)limit);
          return 1;
        }
        covered += groups;
        if (!seen.empty()) {
          for (uint64_t dz = 0; dz < cz; dz++)
            for (uint64_t dy = 0; dy < cy; dy++)
              for (uint64_t dx = 0; dx < cx; dx++) {
                size_t idx = size_t(((k + dz) * gy + (j + dy)) * gx + (i + dx));
                if (seen[idx]) {
                  printf("wrong: duplicate cell (%llu,%llu,%llu) in (%u,%u,%u) limit=%llu\n",
                         (unsigned long long)(i + dx), (unsigned long long)(j + dy), (unsigned long long)(k + dz),
                         x, y, z, (unsigned long long)limit);
                  return 1;
                }
                seen[idx] = 1;
              }
        }
      }

  if (covered != expected_total) {
    printf("wrong: covered %llu != %llu for (%u,%u,%u) limit=%llu\n", (unsigned long long)covered,
           (unsigned long long)expected_total, x, y, z, (unsigned long long)limit);
    return 1;
  }
  if (!seen.empty() && std::any_of(seen.begin(), seen.end(), [](uint8_t v) { return v != 1; })) {
    printf("wrong: uncovered cell in (%u,%u,%u) limit=%llu\n", x, y, z, (unsigned long long)limit);
    return 1;
  }
  return 0;
}

int
main() {
  unsigned wrong = 0, checked = 0;
  constexpr uint64_t kObj = mullion::kMaxObjectGridGroups;
  static_assert(kObj == 65536ull);

  struct Case {
    uint32_t x, y, z;
    uint64_t limit;
    bool split;
    bool verify_cells;
  };
  const Case cases[] = {
      // zero-dimension and unlimited grids never split
      {0, 0, 0, kObj, false, false},
      {0, 100, 100, kObj, false, false},
      {100, 0, 100, kObj, false, false},
      {100, 100, 0, kObj, false, false},
      {65536, 65536, 1, 0, false, false},
      // exact boundary fits in one draw
      {1, 1, 1, 1, false, false},
      {65536, 1, 1, kObj, false, false},
      {1, 65536, 1, kObj, false, false},
      {1, 1, 65536, kObj, false, false},
      {256, 256, 1, kObj, false, false},
      {64, 32, 32, kObj, false, false},
      {1024, 1, 1, 1024, false, false},
      {1048575, 1, 1, 1048575, false, false},
      // object grids past 65536 groups split cleanly across slices, rows, or parts of a row
      {65537, 1, 1, kObj, true, true},
      {1, 65537, 1, kObj, true, true},
      {1, 1, 65537, kObj, true, true},
      {256, 257, 1, kObj, true, true},
      {64, 32, 33, kObj, true, true},
      {300, 300, 2, kObj, true, true},
      {1000, 70, 2, kObj, true, true},
      {70000, 2, 1, kObj, true, true},
      // mesh limits (Apple8 1024, Apple9 2^20 - 1, small odd limits)
      {1025, 1, 1, 1024, true, true},
      {33, 33, 3, 1024, true, true},
      {17, 13, 11, 7, true, true},
      {5, 7, 9, 1, true, true},
      {2048, 512, 2, 1048575, true, false},
      // large uint32_t grids must not overflow uint64_t multiplication
      {UINT32_MAX, 1, 1, kObj, true, false},
      {UINT32_MAX, UINT32_MAX, 1, kObj, true, false},
      {65536, 65536, 65536, kObj, true, false},
      {100000, 100000, 100000, kObj, true, false},
  };
  for (const auto &c : cases) {
    checked++;
    wrong += check_case(c.x, c.y, c.z, c.limit, c.split, c.verify_cells);
  }
  printf("%s: %u wrong results of %u grids\n", wrong ? "failed" : "passed", wrong, checked);
  return wrong != 0;
}
