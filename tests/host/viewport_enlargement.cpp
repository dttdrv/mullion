// contract: EnlargeViewports scales viewports by a power of two that keeps every cut within the largest viewport's
// cut, capped at 4x (the smallest power of two that keeps a full-screen triangle of extent 3 strictly inside Metal's
// 1.5x guard band without amplifying w=0 clipping depth errors on small viewports).
#include "../../src/mullion/mullion_command.hpp"
#include <cmath>
#include <cstdio>
#include <vector>

int
main() {
  constexpr double largest = 16384.0;
  constexpr double cut = 1.5;
  struct Case {
    const char *name;
    std::vector<WMTViewport> viewports;
    double expected_factor;
  };
  const Case cases[] = {
      {"tiny 64x64 viewport caps at 4x", {{0, 0, 64, 64, 0, 1}}, 4.0},
      {"small 256x256 viewport caps at 4x", {{0, 0, 256, 256, 0, 1}}, 4.0},
      {"1280x720 viewport caps at 4x", {{0, 0, 1280, 720, 0, 1}}, 4.0},
      {"off-center 64x64 viewport caps at 4x", {{1024, 512, 64, 64, 0, 1}}, 4.0},
      {"4096x4096 at origin stays at 2x", {{0, 0, 4096, 4096, 0, 1}}, 2.0},
      {"8192x8192 at origin stays at 1x", {{0, 0, 8192, 8192, 0, 1}}, 1.0},
      {"largest viewport stays at 1x", {{0, 0, largest, largest, 0, 1}}, 1.0},
      {"off-target viewport near cut limit stays at 1x", {{20400, 0, 64, 64, 0, 1}}, 1.0},
      {"mixed small and medium viewports take minimum factor",
       {{0, 0, 64, 64, 0, 1}, {0, 0, 4096, 4096, 0, 1}},
       2.0},
      {"mixed small and largest viewports stay at 1x",
       {{0, 0, 64, 64, 0, 1}, {0, 0, largest, largest, 0, 1}},
       1.0},
      {"zero-sized viewport stays at 1x", {{0, 0, 0, 0, 0, 1}}, 1.0},
  };
  unsigned wrong = 0;
  for (const auto &c : cases) {
    auto vps = c.viewports;
    float inv = mullion::EnlargeViewports(vps, largest);
    float want_inv = float(1.0 / c.expected_factor);
    if (inv != want_inv) {
      printf("wrong (%s): inverse=%g, want=%g\n", c.name, inv, want_inv);
      wrong++;
    }
    for (size_t i = 0; i < vps.size(); i++) {
      const auto &orig = c.viewports[i];
      const auto &got = vps[i];
      double want_w = orig.width * c.expected_factor, want_h = orig.height * c.expected_factor;
      double orig_cx = orig.originX + orig.width / 2, orig_cy = orig.originY + orig.height / 2;
      double got_cx = got.originX + got.width / 2, got_cy = got.originY + got.height / 2;
      if (got.width != want_w || got.height != want_h || std::abs(got_cx - orig_cx) > 1e-9 ||
          std::abs(got_cy - orig_cy) > 1e-9) {
        printf("wrong (%s)[%zu]: got (%g,%g %gx%g), want center (%g,%g) size (%gx%g)\n", c.name, i, got.originX,
               got.originY, got.width, got.height, orig_cx, orig_cy, want_w, want_h);
        wrong++;
      }
      if (orig.width > 0 && orig.height > 0 && c.expected_factor > 1.0) {
        double cut_x = std::abs(got_cx - largest / 2) + cut * (got.width / 2);
        double cut_y = std::abs(got_cy - largest / 2) + cut * (got.height / 2);
        double limit = cut * (largest / 2);
        if (cut_x > limit + 1e-6 || cut_y > limit + 1e-6) {
          printf("wrong (%s)[%zu]: enlarged cut (%g,%g) exceeds limit %g\n", c.name, i, cut_x, cut_y, limit);
          wrong++;
        }
      }
    }
  }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
