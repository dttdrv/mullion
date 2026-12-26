// A pass that lacks a target a pipeline writes must end. Keeping one with more targets saves a store and a load,
// but each such mask needs a Metal pipeline (d3d12_attachments). Bound those masks, keeping the ones in use.
#include "d3d12_pass_masks.hpp"
#include <array>
#include <cstdio>
#include <thread>

int
main() {
  unsigned wrong = 0;
  mullion::PassMasks masks;
  // Eight colors, depth and stencil. A missing attachment never consumes an optional mask, nor does an exact fit.
  for (unsigned mask = 0; mask < 1024; ++mask) {
    wrong += !masks.Keep(mask, mask);
    if (mask != 1023)
      wrong += masks.Keep(mask, 1023);
  }
  // Every subset of two colors and depth can share the first pipeline's pass, including a depth-only pipeline.
  for (unsigned i = 0; i < 8; ++i)
    wrong += !masks.Keep(0x103, (i & 3) | ((i & 4) << 6));
  unsigned joined = 0;
  for (unsigned mask = 1; mask < 1024; ++mask)
    joined += masks.Keep(mask, 0);
  wrong += joined != 8;
  wrong += !masks.Keep(0x103, 1) || masks.Keep(0x203, 1) || !masks.Keep(0x203, 0x203);

  // Command lists can concurrently use the same pipeline. A mask stays admitted once a list can use it.
  mullion::PassMasks concurrent;
  std::array<std::thread, 8> recorders;
  std::array<std::array<bool, 256>, 8> admitted{};
  for (unsigned i = 0; i < recorders.size(); ++i)
    recorders[i] = std::thread([&, i] {
      for (unsigned j = 0; j < 256; ++j) {
        unsigned mask = (i * 32 + j) % 256;
        admitted[i][mask] = concurrent.Keep(0x100 | mask, 0x100);
      }
    });
  for (auto &thread : recorders)
    thread.join();
  unsigned shared = 0;
  for (unsigned mask = 0; mask < 256; ++mask) {
    bool keep = concurrent.Keep(0x100 | mask, 0x100);
    shared += keep && mask;
    for (auto &row : admitted)
      wrong += row[mask] != keep;
  }
  wrong += shared != 8;
  printf("%s: %u optional pass masks, %u concurrent, %u wrong results\n", wrong ? "failed" : "passed", joined, shared,
         wrong);
  return !!wrong;
}
