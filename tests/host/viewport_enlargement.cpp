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
      {"oversized second viewport leaves the first visible", {{0, 0, 32, 32, 0, 1}, {-32, 0, 32767, 32, 0, 1}}, 1.0},
      {"oversized first viewport leaves the second visible", {{0, -32, 32, 32767, 0, 1}, {0, 0, 32, 32, 0, 1}}, 1.0},
      {"different origins cannot share a bias", {{-32, 0, 32767, 32, 0, 1}, {0, 0, 32767, 32, 0, 1}}, 1.0},
      {"zero-sized viewport stays at 1x", {{0, 0, 0, 0, 0, 1}}, 1.0},
  };
  unsigned wrong = 0;
  for (const auto &c : cases) {
    auto vps = c.viewports;
    auto [sx, sy, bx, by] = mullion::EnlargeViewports(vps, largest);
    float want_inv = float(1.0 / c.expected_factor);
    if (sx != want_inv || sy != want_inv || bx != 0.0f || by != 0.0f) {
      printf("wrong (%s): transform=(%g,%g,%g,%g), want=(%g,%g,0,0)\n", c.name, sx, sy, bx, by, want_inv, want_inv);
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
  const Case oversized[] = {
      {"oversized width at negative origin", {{-32, 0, 32767, 32, 0, 1}}, 0},
      {"oversized height at negative origin", {{0, -32, 32, 32767, 0, 1}}, 0},
      {"maximum extent at minimum origin", {{-32768, -32768, 65535, 65535, 0, 1}}, 0},
      {"shared oversized width", {{-32, 0, 32767, 32, 0, 1}, {-32, 8, 32767, 16, 0, 1}}, 0},
  };
  for (const auto &c : oversized) {
    auto vps = c.viewports;
    auto [sx, sy, bx, by] = mullion::EnlargeViewports(vps, largest);
    for (size_t i = 0; i < vps.size(); i++) {
      const auto &orig = c.viewports[i], &got = vps[i];
      if (got.width > largest + 1e-6 || got.height > largest + 1e-6) {
        printf("wrong (%s)[%zu]: remapped size (%gx%g) exceeds %g\n", c.name, i, got.width, got.height, largest);
        wrong++;
      }
      for (double ndc_x : {-1.0, 0.0, 1.0})
        for (double ndc_y : {-1.0, 0.0, 1.0}) {
          double want_x = orig.originX + (ndc_x * 0.5 + 0.5) * orig.width;
          double want_y = orig.originY + (-ndc_y * 0.5 + 0.5) * orig.height;
          double got_x = got.originX + ((ndc_x * sx + bx) * 0.5 + 0.5) * got.width;
          double got_y = got.originY + (-(ndc_y * sy + by) * 0.5 + 0.5) * got.height;
          if (std::abs(got_x - want_x) > 1e-3 || std::abs(got_y - want_y) > 1e-3) {
            printf("wrong (%s)[%zu] at (%g,%g): screen (%g,%g), want (%g,%g)\n", c.name, i, ndc_x, ndc_y, got_x,
                   got_y, want_x, want_y);
            wrong++;
          }
        }
    }
  }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
