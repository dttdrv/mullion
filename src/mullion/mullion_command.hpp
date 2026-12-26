#pragma once

#include "Metal.hpp"
#include "../airconv/airconv_public.h"
#include "d3d12.h"
#include "mullion_buffer.hpp"
#include "mullion_command_constants.hpp"
#include "mullion_format.hpp"
#include "mullion_texture.hpp"
#include "rc/util_rc_ptr.hpp"
#include "util_env.hpp"
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <span>
#include <unordered_map>

namespace mullion {

// binds a draw's counters, which a kernel zeroed before the pass; the first draw of a block makes the buffer resident.
// `bind(type, buffer, offset)` sets a buffer at SM50_BINDING_INDEX_PIPELINE_STATISTICS, and the mesh stage gets it only
// where the pipeline has one (`mesh`): a draw's counters cost a command less without
template <typename Emit, typename Bind>
void EncodePipelineStatisticsBinding(Emit emit, Bind bind, obj_handle_t buffer, uint64_t offset, bool first_in_block,
                                     bool mesh) {
  if (first_in_block) {
    auto &resource = emit.template operator()<wmtcmd_render_useresource>();
    resource.type = WMTRenderCommandUseResource;
    resource.resource = buffer;
    resource.usage = WMTResourceUsageRead | WMTResourceUsageWrite;
    resource.stages = WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageFragment;
  }
  bind(WMTRenderCommandSetFragmentBuffer, buffer, offset);
  if (mesh)
    bind(WMTRenderCommandSetMeshBuffer, buffer, offset);
}

template <typename Emit>
void EncodePipelineStatisticsDraw(Emit emit, WMT::RenderPipelineState count, WMT::RenderPipelineState restore,
                                  WMT::Buffer arguments, uint64_t offset, WMT::Buffer result, uint64_t result_offset,
                                  WMT::RenderPipelineState scan = {}, uint32_t scanners = 0) {
  auto &resource = emit.template operator()<wmtcmd_render_useresource>();
  resource.type = WMTRenderCommandUseResource;
  resource.resource = result;
  resource.usage = WMTResourceUsageRead | WMTResourceUsageWrite;
  resource.stages = WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageFragment;
  auto &pipeline = emit.template operator()<wmtcmd_render_setpso>();
  pipeline.type = WMTRenderCommandSetPSO;
  pipeline.pso = count;
  auto &input = emit.template operator()<wmtcmd_render_setbuffer>();
  input.type = WMTRenderCommandSetVertexBuffer;
  input.buffer = arguments;
  input.offset = offset;
  input.index = kCustomBufferArgumentIndex0;
  auto &draw = emit.template operator()<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = WMTPrimitiveTypePoint;
  draw.vertex_start = draw.base_instance = 0;
  draw.vertex_count = draw.instance_count = 1;
  auto &zeroed = emit.template operator()<wmtcmd_render_memory_barrier>();
  zeroed.type = WMTRenderCommandMemoryBarrier;
  zeroed.scope = WMTBarrierScopeBuffers;
  zeroed.stages_after = WMTRenderStageVertex;
  zeroed.stages_before = WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageFragment;
  if (scan) {
    auto &strip_pipeline = emit.template operator()<wmtcmd_render_setpso>();
    strip_pipeline.type = WMTRenderCommandSetPSO;
    strip_pipeline.pso = scan;
    auto &strips = emit.template operator()<wmtcmd_render_draw>();
    strips.type = WMTRenderCommandDraw;
    strips.primitive_type = WMTPrimitiveTypePoint;
    strips.vertex_start = strips.base_instance = 0;
    strips.vertex_count = scanners;
    strips.instance_count = 1;
  }
  auto &pixel = emit.template operator()<wmtcmd_render_setbuffer>();
  pixel.type = WMTRenderCommandSetFragmentBuffer;
  pixel.buffer = result;
  pixel.offset = result_offset;
  pixel.index = SM50_BINDING_INDEX_PIPELINE_STATISTICS;
  auto &geometry = emit.template operator()<wmtcmd_render_setbuffer>();
  geometry.type = WMTRenderCommandSetMeshBuffer;
  geometry.buffer = result;
  geometry.offset = result_offset;
  geometry.index = SM50_BINDING_INDEX_PIPELINE_STATISTICS;
  auto &previous = emit.template operator()<wmtcmd_render_setpso>();
  previous.type = WMTRenderCommandSetPSO;
  previous.pso = restore;
}

// Metal clips a triangle that reaches 1.5 past its viewport's center, in normalized coordinates, into pieces, and on
// their seams runs a pixel shader once for each piece. D3D allows that (D3D11.3 15.4), but applications draw past the
// viewport as if it never happened, a full-screen triangle reaches 3. so Metal's viewports are made larger about their
// centers, and the stage before the rasterizer multiplies x and y by the inverse (SM50_BINDING_INDEX_RASTER_SCALE):
// positions land on the same pixels, and the cut moves out by the factor. a cut past that of the largest viewport, a
// whole target of `largest` pixels, loses the depth plane (#72; an M5 Pro keeps it exact up to the cut of its own
// largest, 32768 pixels). Use a power of two to keep scaling exact, bounded by that cut and by four: the smallest
// power of two that keeps a full-screen triangle (extent 3) strictly inside the 1.5 guard band. Growing a tiny
// viewport to the maximum needlessly loses depth precision when clipping primitives that cross w=0.
// Returns the clip-space transform that preserves screen positions.
struct ViewportTransform {
  float scale_x = 1, scale_y = 1, bias_x = 0, bias_y = 0;
};

inline ViewportTransform
EnlargeViewports(std::span<WMTViewport> viewports, double largest) {
  constexpr double cut = 1.5;
  double reach = INFINITY;
  for (auto &v : viewports)
    for (auto [origin, size] : {std::pair{v.originX, v.width}, std::pair{v.originY, v.height}})
      if (size > 0)
        reach = std::min(reach, (largest - std::abs(2 * origin + size - largest) / cut) / size);
  if (std::isfinite(reach) && reach >= 1) {
    double factor = std::min(4.0, std::exp2(std::floor(std::log2(reach))));
    for (auto &v : viewports) {
      v.originX -= (factor - 1) * v.width / 2, v.originY -= (factor - 1) * v.height / 2;
      v.width *= factor, v.height *= factor;
    }
    float inv = float(1 / factor);
    return {inv, inv, 0.0f, 0.0f};
  }
  // Every viewport shares one clip-space transform. Remapping a large viewport can push a
  // smaller one's visible vertices past Metal's guard band. Only remap an axis shared by
  // all nonempty viewports, including copies of viewport 0 used for out-of-range indices.
  ViewportTransform transform{};
  auto remap = [&](double WMTViewport::*origin, double WMTViewport::*size, double sign, float &scale, float &bias) {
    const WMTViewport *common = nullptr;
    for (const auto &v : viewports) {
      if (!v.width || !v.height)
        continue;
      if (v.*size <= largest || (common && (v.*origin != common->*origin || v.*size != common->*size)))
        return;
      common = &v;
    }
    if (!common)
      return;
    scale = float(common->*size / largest);
    bias = float(sign * (2 * common->*origin + common->*size - largest) / largest);
    for (auto &v : viewports) {
      if (v.width && v.height) {
        v.*origin = 0;
        v.*size = largest;
      }
    }
  };
  remap(&WMTViewport::originX, &WMTViewport::width, 1.0, transform.scale_x, transform.bias_x);
  remap(&WMTViewport::originY, &WMTViewport::height, -1.0, transform.scale_y, transform.bias_y);
  return transform;
}

// the unit DepthBias counts of a depth stencil view's format, SM50_CONSERVATIVE_VIEWPORTS' bias: a UNORM format's least
// value above 0, or 0 for a floating point format, whose unit is 2^(exponent of the primitive's largest |z| - 23)
// (D3D11.3 15.10). with no depth stencil view 15.10 takes the UNORM formula and names no r (Vulkan's is poison): the
// float one is used, as z reaches the pixel shader as a float (16.3.1), a choice no reference settles
inline float
DepthBiasUnit(DXGI_FORMAT format) {
  switch (format) {
  case DXGI_FORMAT_D16_UNORM:
  case DXGI_FORMAT_R16_TYPELESS:
  case DXGI_FORMAT_R16_UNORM:
    return float(1.0 / 65535);
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
  case DXGI_FORMAT_R24G8_TYPELESS:
  case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    return float(1.0 / 16777215);
  default:
    return 0;
  }
}

// how a depth attachment's format takes Direct3D's depth bias (D3D11.3 15.10) on Metal, as measured on an M5 Pro
// (setDepthBias read back per format): Depth32Float takes it by the same float formula; Depth16Unorm adds one unit
// more toward DepthBias's sign, or up for a slope scale alone, unless the clamp limits the bias; D24, kept in
// Depth32Float, wants the UNORM unit, which Metal has no state for
enum class DepthBiasFormat : uint8_t { Float, Unorm16, Unorm24 };

inline DepthBiasFormat
DepthBiasFormatOf(DXGI_FORMAT format) {
  switch (format) {
  case DXGI_FORMAT_D16_UNORM:
    return DepthBiasFormat::Unorm16;
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return DepthBiasFormat::Unorm24;
  default:
    return DepthBiasFormat::Float;
  }
}

inline float
ClearDepthValue(DXGI_FORMAT format, float depth) {
  if (format != DXGI_FORMAT_D16_UNORM && format != DXGI_FORMAT_D24_UNORM_S8_UINT)
    return depth < FLT_MIN ? 0.0f : std::min(depth, 1.0f);
  auto maximum = format == DXGI_FORMAT_D16_UNORM ? UINT16_MAX : kD24UnormMax;
  auto code = std::lround(std::fmin(std::fmax(double(depth), 0.0), 1.0) * maximum);
  auto rounded = float(double(code) / maximum);
  // a Metal clear may truncate. the next float keeps the rounded D16 code (D3D11.3 3.2.3.6).
  return format == DXGI_FORMAT_D16_UNORM ? std::nextafter(rounded, 1.0f) : rounded;
}

// what Metal is given for a depth bias. `offset` is added to the viewports' depth range: D24's constant bias with depth
// clip on, which Metal places exactly as float32(z + DepthBias * r) since it takes the range in double
struct MetalDepthBias {
  float bias = 0, slope = 0, clamp = 0, offset = 0;
  bool operator==(const MetalDepthBias &) const = default;
};

// `biased` is false where points or lines rasterize, which take no depth bias (15.10); Metal biases only triangles.
// `clamped` where Metal clamps depth to the viewports' range rather than clipping it (depth clip off)
inline MetalDepthBias
ToMetalDepthBias(float bias, float slope, float clamp, DepthBiasFormat format, bool biased, bool clamped) {
  if (!biased)
    return {};
  // D3D12's constant is a float. a NaN one makes the bias NaN whatever the slope, which a clamp replaces (3.1's min)
  // and which otherwise clamps to MinDepth; an infinite one passes any finite bias. each becomes the largest finite
  // constant of its sign, which Metal and the viewports' range take as they would the infinite one, where an infinite
  // range would not be finite (d3d12_depth_bias_dynamic)
  if (std::isnan(bias)) {
    bias = clamp != 0 ? std::copysign(FLT_MAX, clamp) : -FLT_MAX;
    slope = 0;
  }
  bias = std::fmin(std::fmax(bias, -FLT_MAX), FLT_MAX);
  // a denormal in state "may or may not be flushed" (D3D11.3 3.1); Metal's D16 takes even one as a slope
  if (std::fpclassify(slope) == FP_SUBNORMAL)
    slope = 0;
  // an infinite or NaN slope scale makes the bias NaN on a flat primitive (inf * 0), and z + NaN clamps to MinDepth
  // under 3.1's min and max. Metal writes 1 there, but its clamp keeps NaN out as D3D's does: with no clamp asked
  // for, the most negative one stands for none, which no finite bias reaches
  auto none = [&](float c) { return c == 0 && !std::isfinite(slope) ? -FLT_MAX : c; };
  switch (format) {
  case DepthBiasFormat::Float:
    return {bias, slope, none(clamp)};
  case DepthBiasFormat::Unorm16: {
    // Metal's unit more toward sign(bias) follows the sign of what it is given, so it is given one unit less; a bias
    // of one unit or less keeps a sliver of its sign. a slope scale alone keeps Metal's unit up: there is no value
    // that cancels it
    float given = std::abs(bias) > 1 ? bias - std::copysign(1.0f, bias)
                  : std::abs(bias) >= 0.5f ? std::copysign(0x1p-8f, bias)
                                            : 0;
    return {given, slope, none(clamp)};
  }
  case DepthBiasFormat::Unorm24: {
    // in clamp mode Metal clamps to the depth range the offset moved and not to [0, 1]: a range of [128, 129] stores
    // 128 (probes/vprange.swift, lanes/2026-11-30-depth), as it clamps a written depth to it. such a pipeline takes the
    // constant as a float format does, whose unit follows the primitive's largest depth: D24's in [0.5, 1), half of it
    // at 0.25, twice at 1, and none at 0. in clip mode a written depth stays where it is (logs/written.log)
    if (clamped)
      return {bias, slope, none(clamp)};
    // r: "the minimum representable value > 0 in the depth buffer format, converted to float32", the product in
    // float32 (15.10). the clamp applies to constant and slope together: min(c, br + sm) = br + min(c - br, sm)
    const float r = 1.0f / float(kD24UnormMax);
    float offset = bias * r;
    if (clamp > 0 || clamp < 0) {
      float rest = clamp - offset;
      if (clamp > 0 ? rest > 0 : rest < 0)
        return {0, slope, rest, offset};
      // the constant alone passes the clamp: a slope that only adds to it in the clamp's direction (or NaN, which the
      // clamp takes) leaves the clamp itself. one against it would need min(rest, sm) with rest past zero, which
      // Metal's clamp has no form for
      if (!(clamp > 0 ? slope < 0 : slope > 0))
        return {0, 0, 0, clamp};
      return {0, slope, 0, offset};
    }
    return {0, slope, none(0), offset};
  }
  }
  return {};
}

// what a line drawn as triangles keeps of the rasterizer state, which those of SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's
// quad_lines are: a line is not culled, filled or biased, and faces front (D3D11.3 15.10, 15.13, 15.14)
template <typename State>
inline void
RasterizeAsLines(State &state) {
  state.fill_mode = WMTTriangleFillModeFill;
  state.cull_mode = WMTCullModeNone;
  state.depth_bias = state.scole_scale = state.depth_bias_clamp = 0;
  state.winding = WMTWindingCounterClockwise;
}

// the target the pixel shader blends itself (SM50_SHADER_BLEND), with Metal's blending off for it, where Metal's
// blender keeps other results than D3D's: a UINT target's logic op (D3D11.3 17.7), which Metal offers only
// privately and saturates where D3D keeps the channel's bits. a float target's blending is Metal's blender's,
// which costs the pixel shader no read of its target and keeps the tile's own blending, at the price of D3D's
// NaNs and signed zeros through the weights (17.5: Metal's rewritten equation drops a Zero weight's product,
// folds a weight both sides share, and reverse subtracts complementary weights into -0). `desc` is a D3D11 or
// D3D12 render target blend description, whose members and values agree

template <typename Desc>
inline SM50_SHADER_BLEND
ShaderBlend(WMTColorAttachmentBlendInfo &color, const Desc &desc, bool logic) {
  // a format without alpha reads its destination alpha as 1 into the blender (D3D11.3 19.3.4), where Metal reads the
  // channel it stores the format with; SourceAlphaSaturated is min(As, 1 - Ad) for color and 1 for alpha
  if (GET_SWIZZLE_ALPHA(color.pixel_format) == WMTTextureSwizzleOne)
    for (auto [factor, saturated] : {std::pair{&color.src_rgb_blend_factor, WMTBlendFactorZero},
                                     {&color.dst_rgb_blend_factor, WMTBlendFactorZero},
                                     {&color.src_alpha_blend_factor, WMTBlendFactorOne},
                                     {&color.dst_alpha_blend_factor, WMTBlendFactorOne}})
      *factor = *factor == WMTBlendFactorDestinationAlpha             ? WMTBlendFactorOne
                : *factor == WMTBlendFactorOneMinusDestinationAlpha ? WMTBlendFactorZero
                : *factor == WMTBlendFactorSourceAlphaSaturated     ? saturated
                                                                    : *factor;
  SM50_SHADER_BLEND blend{};
  auto format = WMTPixelFormat(ORIGINAL_FORMAT(color.pixel_format));
  bool integer = IsIntegerFormat(format);
  if (logic && integer) {
    WMTClearColor high{FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX};
    SanitizeRTVClearColor(format, high);
    blend.logic = true;
    blend.logic_op = desc.LogicOp;
    for (auto [bits, value] : {std::pair{&blend.bits[0], high.r}, {&blend.bits[1], high.g}, {&blend.bits[2], high.b},
                               {&blend.bits[3], high.a}})
      *bits = std::bit_width(uint64_t(value));
  } else {
    // a float target blends on Metal's blender (see above)
    return blend;
  }
  color.blending_enabled = false;
  return blend;
}

struct TileBarrierPSOKey {
  WMTPixelFormat color_formats[8];
  unsigned raster_sample_count;
};
} // namespace mullion

namespace std {
template <> struct hash<mullion::TileBarrierPSOKey> {
  size_t
  operator()(const mullion::TileBarrierPSOKey &v) const noexcept {
    constexpr size_t binsize = sizeof(v);
    return std::hash<string_view>{}({reinterpret_cast<const char *>(&v), binsize});
  };
};

template <> struct equal_to<mullion::TileBarrierPSOKey> {
  bool
  operator()(const mullion::TileBarrierPSOKey &x, const mullion::TileBarrierPSOKey &y) const {
    constexpr size_t binsize = sizeof(x);
    return std::string_view({reinterpret_cast<const char *>(&x), binsize}) ==
           std::string_view({reinterpret_cast<const char *>(&y), binsize});
  }
};
}; // namespace std

namespace mullion {

class ArgumentEncodingContext;

WMT::Reference<WMT::Buffer> NewTessellationTemplates(WMT::Device device);

class InternalCommandLibrary {
public:
  InternalCommandLibrary(WMT::Device device);

  WMT::Library
  getLibrary() {
    return library_;
  }
  WMT::RenderPipelineState PipelineStatistics(bool scan = false);
  // zeroes a stream output draw's scratch inside its render pass (zero_words)
  WMT::RenderPipelineState ZeroWords();
  // copies a one-pass stream output draw's filled sizes to its scratch inside its render pass, a slot a vertex
  // (stream_output_snapshot, SM50StreamOutputSinglePass)
  WMT::RenderPipelineState StreamOutputSnapshot();
  // the kernel `name` as a compute pipeline, made once for the device
  WMT::Reference<WMT::ComputePipelineState> ComputePipeline(const std::string &name);
  // the pipeline that draws a clear's rectangles into a target of `format` and `sample_count`, or with `resolve` a
  // resolve's (vs_clear_rt with fs_clear_rt_* or fs_resolve_*), made once for the device; none when Metal makes none.
  // `dsv_flag` has the planes written of a depth stencil target, depth 1 and stencil 2, and is 0 for a color target
  WMT::RenderPipelineState ClearPipeline(WMTPixelFormat format, uint32_t sample_count, uint32_t dsv_flag, bool resolve);
  // the pipeline that draws a writable multisample texture's planes into its samples, through a view of `format`
  // (vs_clear_rt with fs_planes_to_samples), made once for the device
  WMT::RenderPipelineState PlanesPipeline(WMTPixelFormat format, uint32_t sample_count);
  // stencil-only clear pipeline compatible with an already-open render pass's attachment formats (color write mask 0)
  WMT::RenderPipelineState InPassStencilClearPipeline(
      const std::array<WMTPixelFormat, 8> &color_formats, WMTPixelFormat depth_format, WMTPixelFormat stencil_format,
      uint32_t sample_count
  );
  // the depth stencil state such a pipeline writes the planes of `dsv_flag` with: depth always, stencil replaced
  WMT::DepthStencilState ClearDepthStencilState(uint32_t dsv_flag);

  // a texture of `type` that a shader reads and writes as `sample`, bound in place of an unbound one: Metal leaves a
  // null texture's functions undefined. its metadata carries SM50_TEXTURE_METADATA_UNBOUND, and the shader drops what
  // it answers. `fresh` is set when it was made by this call, and `backing` is a texture buffer's buffer
  struct StandIn {
    WMT::Texture texture;
    uint64_t id;
    WMT::Buffer backing;
    bool fresh;
    bool kept; // in D3D11's residency set (heartbeat::Kept)
  };
  StandIn UnboundTexture(WMTTextureType type, SM50_SAMPLE_TYPE sample, bool write);

private:
  // a vertex function that runs without rasterizing, made when first used
  WMT::RenderPipelineState VertexPipeline(WMT::Reference<WMT::RenderPipelineState> &pipeline, const char *name);

  WMT::Reference<WMT::Library> library_;
  WMT::Device device_;
  mullion::mutex pipelines_mutex_;
  WMT::Reference<WMT::RenderPipelineState> pipeline_statistics_draw_[2], zero_words_, stream_output_snapshot_;
  std::unordered_map<std::string, WMT::Reference<WMT::ComputePipelineState>> compute_pipelines_;
  // every thread that records a clear or a resolve reads these, and one of them makes each
  mullion::mutex clear_mutex_;
  std::unordered_map<uint64_t, WMT::Reference<WMT::RenderPipelineState>> clear_pipelines_;
  struct InPassStencilClearKey {
    std::array<WMTPixelFormat, 8> colors;
    WMTPixelFormat depth;
    WMTPixelFormat stencil;
    uint32_t sample_count;
    bool operator==(const InPassStencilClearKey &) const = default;
  };
  struct InPassStencilClearKeyHash {
    size_t operator()(const InPassStencilClearKey &k) const noexcept {
      size_t h = std::hash<uint32_t>{}(k.sample_count);
      h ^= std::hash<uint32_t>{}(uint32_t(k.depth)) + 0x9e3779b9 + (h << 6) + (h >> 2);
      h ^= std::hash<uint32_t>{}(uint32_t(k.stencil)) + 0x9e3779b9 + (h << 6) + (h >> 2);
      for (auto f : k.colors)
        h ^= std::hash<uint32_t>{}(uint32_t(f)) + 0x9e3779b9 + (h << 6) + (h >> 2);
      return h;
    }
  };
  std::unordered_map<InPassStencilClearKey, WMT::Reference<WMT::RenderPipelineState>, InPassStencilClearKeyHash>
      in_pass_stencil_clear_pipelines_;
  WMT::Reference<WMT::DepthStencilState> clear_depth_stencil_states_[4];
  struct Unbound {
    WMT::Reference<WMT::Texture> texture;
    uint64_t id;
    WMT::Reference<WMT::Buffer> backing;
    heartbeat::Kept kept;
  };
  std::unordered_map<uint32_t, Unbound> unbound_textures_;
};

class EmulatedCommandContext {
  friend class CommandQueue;
public:
  EmulatedCommandContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx);

  void
  ClearBufferUint(
      WMT::Buffer buffer, uint64_t byte_offset, uint64_t elements_uint, const std::array<uint32_t, 4> &value
  ) {
    setComputePipelineState(clear_buffer_uint_pipeline, {32, 1, 1});
    setComputeBuffer(buffer, byte_offset, 0);
    setComputeBytes(value.data(), 16, 1);
    setComputeBytes(&elements_uint, 4, 2);
    dispatchThreads({elements_uint, 1, 1});
  }

  void CopyUint(WMT::Buffer src, uint64_t src_offset, WMT::Buffer dst, uint64_t dst_offset);

  void
  ClearTextureBufferUint(WMT::Texture texture, uint32_t offset, uint32_t size, const std::array<uint32_t, 4> &value) {
    setComputePipelineState(clear_texture_buffer_uint_pipeline, {32, 1, 1});
    setComputeTexture(texture, 0);
    struct CLEAR_UINT_DATA {
      const std::array<uint32_t, 4> value;
      uint32_t offset;
      uint32_t size;
      uint32_t padding[2];
    } data {value, offset, size};
    setComputeBytes(&data, sizeof(data), 1);
    dispatchThreads({size, 1, 1});
  }

  void
  ClearBufferFloat(
      WMT::Buffer buffer, uint64_t byte_offset, uint64_t elements_uint, const std::array<float, 4> &value
  ) {
    // just reinterpret float as uint
    setComputePipelineState(clear_buffer_uint_pipeline, {32, 1, 1});
    setComputeBuffer(buffer, byte_offset, 0);
    setComputeBytes(value.data(), 16, 1);
    setComputeBytes(&elements_uint, 4, 2);
    dispatchThreads({elements_uint, 1, 1});
  }

  void
  ClearTextureBufferFloat(WMT::Texture texture, uint32_t offset, uint32_t size, const std::array<float, 4> &value) {
    setComputePipelineState(clear_texture_buffer_float_pipeline, {32, 1, 1});
    struct CLEAR_FLOAT_DATA {
      const std::array<float, 4> value;
      uint32_t offset;
      uint32_t size;
      uint32_t padding[2];
    } data {value, offset, size};
    setComputeTexture(texture, 0);
    setComputeBytes(&data, sizeof(data), 1);
    dispatchThreads({size, 1, 1});
  }

  void
  ClearTexture2DUint(WMT::Texture texture, const std::array<uint32_t, 4> &value) {
    setComputePipelineState(clear_texture_2d_uint_pipeline, {8, 4, 1});
    setComputeTexture(texture, 0);
    setComputeBytes(value.data(), 16, 1);
    dispatchThreads({texture.width(), texture.height(), 1});
  }

  void
  ClearTexture2DFloat(WMT::Texture texture, const std::array<float, 4> &value) {
    setComputePipelineState(clear_texture_2d_float_pipeline, {8, 4, 1});
    setComputeTexture(texture, 0);
    setComputeBytes(value.data(), 16, 1);
    dispatchThreads({texture.width(), texture.height(), 1});
  }

  void
  ClearTexture2DArrayUint(WMT::Texture texture, const std::array<uint32_t, 4> &value) {
    setComputePipelineState(clear_texture_2d_array_uint_pipeline, {8, 4, 1});
    setComputeTexture(texture, 0);
    setComputeBytes(value.data(), 16, 1);
    dispatchThreads({texture.width(), texture.height(), texture.arrayLength()});
  }

  void
  ClearTexture2DArrayFloat(WMT::Texture texture, const std::array<float, 4> &value) {
    setComputePipelineState(clear_texture_2d_array_float_pipeline, {8, 4, 1});
    setComputeTexture(texture, 0);
    setComputeBytes(value.data(), 16, 1);
    dispatchThreads({texture.width(), texture.height(), texture.arrayLength()});
  }

  void
  ClearTexture3DFloat(
      WMT::Texture texture, const std::array<float, 4> &value, uint32_t firstSlice, uint32_t sliceCount
  ) {
    setComputePipelineState(clear_texture_3d_float_pipeline, {8, 4, 1});
    setComputeTexture(texture, 0);
    setComputeBytes(value.data(), 16, 1);
    setComputeBytes(&firstSlice, sizeof(firstSlice), 2);
    dispatchThreads({texture.width(), texture.height(), sliceCount});
  }

  void
  ClearTexture3DUint(
      WMT::Texture texture, const std::array<uint32_t, 4> &value, uint32_t firstSlice, uint32_t sliceCount
  ) {
    setComputePipelineState(clear_texture_3d_uint_pipeline, {8, 4, 1});
    setComputeTexture(texture, 0);
    setComputeBytes(value.data(), 16, 1);
    setComputeBytes(&firstSlice, sizeof(firstSlice), 2);
    dispatchThreads({texture.width(), texture.height(), sliceCount});
  }

  void
  MarshalGSDispatchArguments(WMT::RenderCommandEncoder encoder, WMT::Buffer commands, uint32_t commands_offset) {
    encoder.setRenderPipelineState(gs_draw_arguments_marshal);
    encoder.setVertexBuffer(commands, commands_offset, kCustomBufferArgumentIndex0);
    encoder.drawPrimitives(WMTPrimitiveTypePoint, 0, 1);
    encoder.setVertexBuffer({}, 0, kCustomBufferArgumentIndex0);
  }

  void
  MarshalDrawAutoArguments(WMT::RenderCommandEncoder encoder, WMT::Buffer commands, uint32_t commands_offset) {
    encoder.setRenderPipelineState(draw_auto_arguments_marshal);
    encoder.setVertexBuffer(commands, commands_offset, kCustomBufferArgumentIndex0);
    encoder.drawPrimitives(WMTPrimitiveTypePoint, 0, 1);
    encoder.setVertexBuffer({}, 0, kCustomBufferArgumentIndex0);
  }

  void
  MarshalTSDispatchArguments(WMT::RenderCommandEncoder encoder, WMT::Buffer commands, uint32_t commands_offset) {
    encoder.setRenderPipelineState(ts_draw_arguments_marshal);
    encoder.setVertexBuffer(commands, commands_offset, kCustomBufferArgumentIndex0);
    encoder.drawPrimitives(WMTPrimitiveTypePoint, 0, 1);
    encoder.setVertexBuffer({}, 0, kCustomBufferArgumentIndex0);
  }

  uint32_t SIMDWidth() const { return clear_buffer_uint_pipeline.threadExecutionWidth(); }

private:
  void setComputePipelineState(WMT::ComputePipelineState state, const WMTSize &threadgroup_size);

  void dispatchThreads(const WMTSize &grid_size);

  void setComputeBuffer(WMT::Buffer buffer, uint64_t offset, uint8_t index);

  void setComputeTexture(WMT::Texture texture, uint8_t index);

  void setComputeBytes(const void *buf, uint64_t length, uint8_t index);

  ArgumentEncodingContext &ctx;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_1d_uint_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_1d_array_uint_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_2d_uint_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_2d_array_uint_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_3d_uint_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_buffer_uint_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_buffer_uint_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_1d_float_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_1d_array_float_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_2d_float_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_2d_array_float_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_3d_float_pipeline;
  WMT::Reference<WMT::ComputePipelineState> clear_texture_buffer_float_pipeline;

  WMT::Reference<WMT::RenderPipelineState> gs_draw_arguments_marshal;
  WMT::Reference<WMT::RenderPipelineState> ts_draw_arguments_marshal;
  WMT::Reference<WMT::RenderPipelineState> draw_auto_arguments_marshal;
};

class DepthStencilBlitContext {

public:
  DepthStencilBlitContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx);

  void copyFromBuffer(
      const Rc<Buffer> &src, uint64_t src_offset, uint64_t src_length, uint32_t bytes_per_row, uint32_t bytes_per_image,
      const Rc<Texture> &depth_stencil, uint32_t level, uint32_t slice, bool from_d24s8
  );

  void copyFromTexture(
      const Rc<Texture> &depth_stencil, uint32_t level, uint32_t slice, const Rc<Buffer> &dst, uint64_t dst_offset,
      uint64_t dst_length, uint32_t bytes_per_row, uint32_t bytes_per_image, bool to_d24s8
  );

private:
  ArgumentEncodingContext &ctx_;
  WMT::Device device_;
  WMT::Reference<WMT::DepthStencilState> depth_stencil_state_;
  WMT::Reference<WMT::RenderPipelineState> pso_copy_d24s8_;
  WMT::Reference<WMT::RenderPipelineState> pso_copy_d32s8_;
  WMT::Reference<WMT::ComputePipelineState> pso_copy_to_buffer_d24s8_;
  WMT::Reference<WMT::ComputePipelineState> pso_copy_to_buffer_d32s8_;
};

class MTLFXMVScaleContext {
public:
  MTLFXMVScaleContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx);

  void dispatch(
      const Rc<Texture> &dilated, TextureViewKey view_dilated, const Rc<Texture> &downscaled,
      TextureViewKey view_downscaled, float mv_scale_x, float mv_scale_y
  );

private:
  ArgumentEncodingContext &ctx_;
  WMT::Device device_;
  WMT::Reference<WMT::ComputePipelineState> pso_downscale_dilated_mv_;
};

constexpr auto kBarrierTileSize = 16;

class TileBarrierContext {
public:
  TileBarrierContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx);

  // what a dispatch takes of WMT::kPassRectangles: one, and all scissors again for the draw after it
  static constexpr uint32_t kScissors = 1 + SM50_VIEWPORTS;

  void dispatch();

private:
  WMT::RenderPipelineState getPSO(TileBarrierPSOKey &format);

  ArgumentEncodingContext &ctx_;
  WMT::Device device_;
  WMT::Reference<WMT::Function> tile_function_;
  std::unordered_map<TileBarrierPSOKey, WMT::Reference<WMT::RenderPipelineState>> psos_;
};

} // namespace mullion