#pragma once
// where Metal's rasterizer does not follow Direct3D's rules, the mesh stage passes on other primitives and the pixel
// shader tests them (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA): which draws need it, in Direct3D 11 and 12 alike
#include "airconv_public.h"
#include "d3dcommon.h"
#include "dxgiformat.h"
#include <algorithm>
#include <cstdint>

namespace mullion {

struct RasterDraw {
  // null without one
  const MTL_PIXEL_SHADER_REFLECTION *pixel = nullptr;
  // the geometry shader whose strips are rasterized as it emits them: not after a tessellator, nor with stream output
  const MTL_GEOMETRY_SHADER_REFLECTION *geometry = nullptr;
  // of the vertex shader's vertices. undefined where another stage gives the rasterizer its primitives
  uint32_t primitive = D3D_PRIMITIVE_UNDEFINED;
  uint32_t samples = 1, forced_samples = 0;
  bool wireframe = false, multisample = false;
  SM50_TRIANGLE_BIAS bias = SM50_TRIANGLE_BIAS_NATIVE;
};

// with depth clip off, moving a D24 viewport also moves Metal's clamp. Metal's float unit misses a primitive
// behind the near plane where the largest absolute z still counts (D3D11.3 15.10).
inline SM50_TRIANGLE_BIAS
MeshDepthBias(bool depth_clip, bool depth_bias, bool slope_bias, DXGI_FORMAT depth, bool dynamic = false) {
  if (depth == DXGI_FORMAT_UNKNOWN)
    return dynamic || depth_bias || slope_bias ? SM50_TRIANGLE_BIAS_PIXEL : SM50_TRIANGLE_BIAS_NATIVE;
  if (!depth_clip && (depth_bias || dynamic) && depth != DXGI_FORMAT_D16_UNORM)
    return SM50_TRIANGLE_BIAS_POSITION;
  return SM50_TRIANGLE_BIAS_NATIVE;
}
template <typename Rasterizer>
inline SM50_TRIANGLE_BIAS
MeshDepthBias(const Rasterizer &rs, DXGI_FORMAT depth, bool dynamic = false) {
  return MeshDepthBias(rs.DepthClipEnable, rs.DepthBias, rs.SlopeScaledDepthBias != 0, depth, dynamic);
}

struct MeshRaster {
  // MultisampleEnable's lines are quadrilaterals (D3D11.3 15.14.1) on a target of more than one sample: the rasterizer
  // description's remarks give the line flags to multisampled targets, so a single sample's lines are aliased
  bool quad_lines = false;
  // aliased lines, and wireframe triangles' edges, follow the diamond rule (D3D11.3 3.4.3, 15.13): Metal's own lines
  // break their ties and interpolate otherwise. the pixel shader tests the rule and writes the depth, so one that
  // forces early tests keeps Metal's lines
  bool diamond_lines = false;
  SM50_TRIANGLE_BIAS biased_triangles = SM50_TRIANGLE_BIAS_NATIVE;
  bool operator==(const MeshRaster &) const = default;
};

inline MeshRaster
ChooseMeshRaster(const RasterDraw &draw) {
  const auto *gs = draw.geometry;
  const bool lines = gs ? gs->OutputTopology == uint32_t(D3D_PRIMITIVE_TOPOLOGY_LINESTRIP)
                        : draw.primitive == D3D_PRIMITIVE_LINE || draw.primitive == D3D_PRIMITIVE_LINE_ADJ;
  const bool triangles = gs ? gs->OutputTopology == uint32_t(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP)
                            : draw.primitive == D3D_PRIMITIVE_TRIANGLE || draw.primitive == D3D_PRIMITIVE_TRIANGLE_ADJ;
  const bool multisampled = draw.multisample && std::max(draw.samples, draw.forced_samples) > 1;
  auto bias = draw.bias;
  if (!triangles || draw.wireframe || (gs && !gs->ConservativeFits) ||
      (bias == SM50_TRIANGLE_BIAS_PIXEL && (!draw.pixel || !draw.pixel->PositionDepth)) ||
      (bias == SM50_TRIANGLE_BIAS_POSITION && draw.pixel && draw.pixel->DepthOutput && !draw.pixel->PositionDepth))
    bias = SM50_TRIANGLE_BIAS_NATIVE;
  return {
      .quad_lines = !gs && lines && multisampled,
      .diamond_lines = draw.pixel && !draw.pixel->EarlyTests && (!gs || gs->DiamondFits) &&
                       ((lines && !multisampled) || (triangles && draw.wireframe)),
      .biased_triangles = bias
  };
}

// the forced samples of a target-independent rasterizer, 0 for none: the mesh stage covers each candidate pixel once
// and the pixel shader tests the samples (D3D11.3 3.5.6). without a target (`targets`) Metal's own samples do where it
// rasterizes that many (`rasterizes`). where it has not even pairs of them, a pipeline that can (`grows`) also grows
// each triangle of a quadrilateral line, and each a geometry shader emits where they fit
inline uint32_t
TargetIndependentSamples(const RasterDraw &draw, bool targets, bool rasterizes, bool grows = false) {
  if (draw.forced_samples <= 1 || draw.samples > 1 || draw.wireframe || !draw.pixel)
    return 0;
  if (draw.primitive != D3D_PRIMITIVE_TRIANGLE && draw.primitive != D3D_PRIMITIVE_POINT) {
    // a geometry shader folded into the vertex stage has no mesh to grow triangles in
    const bool fits = draw.geometry ? draw.geometry->GSPassThrough == ~0u && draw.geometry->ConservativeFits
                                    : ChooseMeshRaster(draw).quad_lines;
    return grows && fits ? draw.forced_samples : 0;
  }
  // past the guard band Metal clips a triangle into pieces. SV_Coverage needs their combined mask
  const bool coverage = draw.primitive == D3D_PRIMITIVE_TRIANGLE && draw.pixel->HasCoverageInput;
  return targets || coverage || !rasterizes ? draw.forced_samples : 0;
}

} // namespace mullion
