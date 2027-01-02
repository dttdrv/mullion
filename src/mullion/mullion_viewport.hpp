#pragma once

#include "mullion_command.hpp"
#include "../airconv/airconv_public.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <tuple>

namespace mullion {

// the viewports a primitive chooses from, those `set` out of the SM50_VIEWPORTS there may be (D3D11.3 15.8.1), in a
// pass of `width` by `height` pixels. one that is not set is of no size (15.6): nothing is drawn through it, which an
// empty scissor says to Metal, whatever viewport it has there. with none set at all Metal has its one, which covers
// the pass with the range 0 to 1
template <typename Viewport> struct Viewports {
  std::span<const Viewport> set;
  uint32_t width, height;
  bool fixed_viewport;

  // Metal takes as many scissors as it has viewports
  uint32_t
  count() const {
    return fixed_viewport && set.size() <= 1 ? 1 : SM50_VIEWPORTS;
  }

  Viewport
  operator[](uint32_t i) const {
    return set.empty() ? Viewport{0, 0, float(width), float(height), 0, 1} : set[i < set.size() ? i : 0];
  }

  // those that differ: an index past the ones set takes the first
  uint32_t
  distinct() const {
    return std::max<size_t>(set.size(), 1);
  }

  // in clip mode Metal limits biased depth to [0,1] instead of this viewport (D3D11.3 15.6). if the whole clipped
  // interval reaches one endpoint, the viewport transform can supply it without changing clipping or early depth.
  // only when no shader reads the unclamped z, and for every viewport since Metal takes one bias for all of them.
  static MetalDepthBias
  ClipBias(std::span<const Viewport> views, DepthBiasFormat format, MetalDepthBias b) {
    float constant = format == DepthBiasFormat::Unorm24 ? b.offset : b.bias;
    if (!constant || views.empty() || (views.size() == 1 && views[0].MinDepth == 0 && views[0].MaxDepth == 1) ||
        !std::isfinite(b.slope) || (constant > 0 ? b.slope < 0 : b.slope > 0))
      return b;
    bool subrange = false;
    for (auto &v : views) {
      subrange |= v.MinDepth != 0 || v.MaxDepth != 1;
      float bound = constant;
      if (format == DepthBiasFormat::Float) {
        // the smallest possible unit is at MinDepth. a subnormal unit flushes before multiplication.
        uint32_t exponent = std::bit_cast<uint32_t>(v.MinDepth) >> 23;
        if (exponent <= 23 || v.MinDepth <= 0)
          return b;
        bound *= std::bit_cast<float>((exponent - 23) << 23);
      } else if (format == DepthBiasFormat::Unorm16) {
        // Metal adds a unit toward the sign, so its argument is a conservative lower bound.
        bound *= 1.0f / UINT16_MAX;
      }
      if (format != DepthBiasFormat::Unorm24) {
        if (b.clamp > 0)
          bound = std::min(b.clamp, bound);
        else if (b.clamp < 0)
          bound = std::max(b.clamp, bound);
      }
      if (constant > 0 ? v.MinDepth + bound < v.MaxDepth : v.MaxDepth + bound > v.MinDepth)
        return b;
    }
    if (!subrange)
      return b;
    return {.endpoint = constant > 0 ? MetalDepthBias::Endpoint::Maximum : MetalDepthBias::Endpoint::Minimum};
  }

  // Metal's, with depth ranges moved by the bias (ToMetalDepthBias, ClipBias), and what the
  // stage before the rasterizer does to its positions for them. `largest` is the API's largest target
  ViewportTransform
  ToMetal(std::span<WMTViewport> metal, MetalDepthBias bias, uint32_t largest) const {
    const auto converted = metal.first(distinct());
    for (uint32_t i = 0; i < converted.size(); i++) {
      auto v = (*this)[i];
      if (bias.endpoint == MetalDepthBias::Endpoint::Minimum)
        v.MaxDepth = v.MinDepth;
      else if (bias.endpoint == MetalDepthBias::Endpoint::Maximum)
        v.MinDepth = v.MaxDepth;
      double offset = bias.offset;
      converted[i] = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth + offset, v.MaxDepth + offset};
    }
    auto transform = set.empty() ? ViewportTransform{} : EnlargeViewports(converted, largest);
    std::ranges::fill(metal.subspan(converted.size()), converted[0]);
    return transform;
  }

  // two values of each viewport a primitive may choose
  void
  WritePairs(float *words, float Viewport::*x, float Viewport::*y) const {
    const auto n = distinct();
    for (uint32_t i = 0; i < n; i++)
      words[2 * i] = (*this)[i].*x, words[2 * i + 1] = (*this)[i].*y;
    const float first[] = {(*this)[0].*x, (*this)[0].*y};
    for (uint32_t i = n; i < SM50_VIEWPORTS; i++)
      words[2 * i] = first[0], words[2 * i + 1] = first[1];
  }

  // SM50_BINDING_INDEX_DEPTH_RANGES up to SM50_SAMPLE_PATTERN
  void
  WriteDepthRanges(float *words) const {
    WritePairs(words, &Viewport::MinDepth, &Viewport::MaxDepth);
  }

  // SM50_BINDING_INDEX_RASTER_SCALE up to SM50_RASTER_SCALE_MESH_ORIGIN
  void
  WriteRasterScale(float *words, const ViewportTransform &transform) const {
    words[0] = transform.scale_x;
    WritePairs(words + 1, &Viewport::Width, &Viewport::Height);
    std::ranges::copy(
        std::array{transform.scale_y, transform.bias_x, transform.bias_y}, words + SM50_RASTER_SCALE_TRANSFORM
    );
  }

  // Metal wants scissors within the pass. a viewport scissors to the pixels its floored extents hold (D3D11.3 15.6.1),
  // and before feature level 11_0 to the pixels whose centers it holds (`centers`): Windows draws the last column of a
  // viewport at x -0.4 there and not from 11_0 (Wine's test_negative_viewports). a scissor that is not set is empty
  // (15.7)
  void
  ToMetalScissors(std::span<WMTScissorRect> metal, std::span<const RECT> scissors, bool centers) const {
    auto range = [centers](float origin, float size, LONG low, LONG high, uint32_t limit) {
      auto edge = [centers](float x) { return LONG(centers ? std::ceil(x - 0.5f) : std::floor(x)); };
      LONG first = std::clamp(std::max(low, edge(origin)), LONG(0), LONG(limit));
      return std::pair{uint32_t(first), uint32_t(std::clamp(std::min(high, edge(origin + size)), first, LONG(limit)) - first)};
    };
    std::ranges::fill(metal, WMTScissorRect{});
    for (uint32_t i = 0; i < std::min({metal.size(), set.size(), scissors.size()}); i++) {
      auto &v = set[i];
      auto &s = scissors[i];
      std::tie(metal[i].x, metal[i].width) = range(v.TopLeftX, v.Width, s.left, s.right, width);
      std::tie(metal[i].y, metal[i].height) = range(v.TopLeftY, v.Height, s.top, s.bottom, height);
    }
  }

  // what a mesh stage that clips, faces, culls and biases its primitives itself takes of the rasterizer's state.
  // `bias` is Direct3D's own, its constant, slope, clamp and unit: Metal's is fitted to a depth attachment's format
  void
  WriteConservative(
      SM50_CONSERVATIVE_VIEWPORTS &data, bool clips, WMTWinding winding, WMTCullMode cull, std::span<const float, 4> bias
  ) const {
    data = {};
    for (uint32_t i = 0; i < SM50_VIEWPORTS; i++) {
      auto v = (*this)[i];
      std::ranges::copy(std::array{v.TopLeftX, v.TopLeftY, v.Width, v.Height}, data.viewports[i]);
      std::ranges::copy(std::array{v.MinDepth, v.MaxDepth}, data.depths[i]);
    }
    static_assert(WMTCullModeNone == 0 && WMTCullModeFront == 1 && WMTCullModeBack == 2);
    data.state[0] = clips;
    data.state[1] = winding == WMTWindingCounterClockwise;
    data.state[2] = cull;
    std::ranges::copy(bias, data.bias);
  }
};

} // namespace mullion
