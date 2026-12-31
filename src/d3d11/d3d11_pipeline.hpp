#pragma once

#include "Metal.hpp"
#include "d3d11_device.hpp"
#include "d3d11_input_layout.hpp"
#include "d3d11_shader.hpp"
#include "mullion_raster.hpp"
#include "mullion_tessellation.hpp"
#include "d3d11_state_object.hpp"
#include "util_hash.hpp"
#include <array>
#include <variant>

struct MTL_GRAPHICS_PIPELINE_DESC {
  ManagedShader VertexShader;
  ManagedShader HullShader;
  ManagedShader DomainShader;
  ManagedShader GeometryShader;
  ManagedShader PixelShader;
  IMTLD3D11BlendState *BlendState;
  ManagedInputLayout InputLayout;
  IMTLD3D11StreamOutputLayout *SOLayout;
  UINT NumColorAttachments;
  WMTPixelFormat ColorAttachmentFormats[8];
  WMTPixelFormat DepthStencilFormat;
  // the pixel shader writes depth to D24_UNORM_S8_UINT, which Metal keeps as 32-bit float: it rounds it to 24 bits
  bool DepthUnorm24;
  // its depth and stencil tests run after it (PixelShaderTestsLate)
  bool LateTests;
  WMTPrimitiveTopologyClass TopologyClass;
  bool RasterizationEnabled;
  uint8_t SampleCount;
  bool GSStripTopology;
  SM50_INDEX_BUFFER_FORMAT IndexBufferFormat;
  uint32_t SampleMask;
  // the render targets' samples all lie at the pixel center (D3D11_CENTER_MULTISAMPLE_PATTERN)
  bool CenteredSamples;
  // one sample rasterizes for multisampled targets (ForcedSampleCount 1)
  bool SingleRasterSample;
  // each raster sample stands for two of D3D's (RasterSampleCount)
  bool PairedSamples;
  // the last pre-raster stage's clip distances, which the pixel shader tests (SM50_SHADER_PSO_PIXEL_SHADER_DATA)
  uint32_t ClipDistances;
  uint32_t GSPassthrough;
  // a geometry pipeline without a geometry shader: its input primitive (D3D10_SB_PRIMITIVE), and whether the mesh
  // stage passes the vertex shader's primitives on to the rasterizer; without that it only streams output
  uint32_t InputPrimitive;
  bool PassThrough;
  // what the mesh stage does of the rasterizer's work
  mullion::MeshRaster Mesh;
  // a target-independent rasterizer's forced sample count, whose primitives the mesh stage passes on conservatively
  // (SM50_SHADER_PSO_PIXEL_SHADER_DATA's forced_samples); 0 for none
  uint32_t ForcedSamples;
  bool PipelineStatistics = false;
  uint32_t PixelSamplerEmulations = mullion::Shader::kPixelSamplerEmulations;

  // what makes the primitives. Metal's vertex stage takes neither tessellation nor a geometry shader that does more
  // than pass its triangle on, nor what only a mesh stage does to a vertex shader's primitives
  enum class Kind { Vertex, Geometry, Tessellation };
  Kind
  kind() const {
    if (HullShader)
      return Kind::Tessellation;
    return (GeometryShader && GSPassthrough == ~0u) || SOLayout || PassThrough ? Kind::Geometry : Kind::Vertex;
  }
};

namespace std {
template <> struct hash<MTL_GRAPHICS_PIPELINE_DESC> {
  size_t operator()(const MTL_GRAPHICS_PIPELINE_DESC &v) const noexcept {
    mullion::HashState state;
    state.add((size_t)v.VertexShader);
    state.add((size_t)v.PixelShader);
    state.add((size_t)v.HullShader);
    state.add((size_t)v.DomainShader);
    state.add((size_t)v.GeometryShader);
    state.add((size_t)v.InputLayout);
    // the blending the pipeline takes of its state, which states made apart share (IMTLD3D11BlendState::PipelineHash)
    state.add(v.BlendState ? v.BlendState->PipelineHash(v.NumColorAttachments) : 0);
    state.add((size_t)v.DepthStencilFormat);
    state.add(v.DepthUnorm24);
    state.add(v.LateTests);
    state.add((size_t)v.TopologyClass);
    state.add((size_t)v.IndexBufferFormat);
    state.add((size_t)v.GSStripTopology);
    state.add((size_t)v.SampleMask);
    state.add(v.CenteredSamples);
    state.add(v.SingleRasterSample);
    state.add(v.PairedSamples);
    state.add(v.ClipDistances);
    state.add((size_t)v.GSPassthrough);
    state.add((size_t)v.SOLayout);
    state.add((size_t)v.InputPrimitive);
    state.add((size_t)v.PassThrough);
    state.add(v.Mesh.quad_lines);
    state.add(v.Mesh.diamond_lines);
    state.add(v.Mesh.biased_triangles);
    state.add(v.ForcedSamples);
    state.add(v.PipelineStatistics);
    state.add(v.PixelSamplerEmulations);
    state.add((size_t)v.SampleCount);
    state.add((size_t)v.NumColorAttachments);
    for (unsigned i = 0; i < v.NumColorAttachments; i++) {
      state.add(v.ColorAttachmentFormats[i]);
    }
    return state;
  };
};
template <> struct equal_to<MTL_GRAPHICS_PIPELINE_DESC> {
  bool operator()(const MTL_GRAPHICS_PIPELINE_DESC &x,
                  const MTL_GRAPHICS_PIPELINE_DESC &y) const {
    if (x.NumColorAttachments != y.NumColorAttachments)
      return false;
    for (unsigned i = 0; i < x.NumColorAttachments; i++) {
      if (x.ColorAttachmentFormats[i] != y.ColorAttachmentFormats[i])
        return false;
    }
    if (x.BlendState != y.BlendState &&
        (!x.BlendState || !y.BlendState || !x.BlendState->PipelineEqual(y.BlendState, x.NumColorAttachments)))
      return false;
    return (x.VertexShader == y.VertexShader) &&
           (x.PixelShader == y.PixelShader) && (x.HullShader == y.HullShader) &&
           (x.DomainShader == y.DomainShader) && 
           (x.GeometryShader == y.GeometryShader) &&
           (x.InputLayout == y.InputLayout) &&
           (x.DepthStencilFormat == y.DepthStencilFormat) && (x.DepthUnorm24 == y.DepthUnorm24) &&
           (x.LateTests == y.LateTests) &&
           (x.TopologyClass == y.TopologyClass) &&
           (x.RasterizationEnabled == y.RasterizationEnabled) &&
           (x.GSStripTopology == y.GSStripTopology) &&
           (x.SampleCount == y.SampleCount) &&
           (x.IndexBufferFormat == y.IndexBufferFormat) &&
           (x.SampleMask == y.SampleMask) && (x.CenteredSamples == y.CenteredSamples) &&
           (x.SingleRasterSample == y.SingleRasterSample) && (x.PairedSamples == y.PairedSamples) &&
           (x.ClipDistances == y.ClipDistances) &&
           (x.GSPassthrough == y.GSPassthrough) && (x.SOLayout == y.SOLayout) &&
           (x.InputPrimitive == y.InputPrimitive) && (x.PassThrough == y.PassThrough) && (x.Mesh == y.Mesh) &&
           (x.ForcedSamples == y.ForcedSamples) &&
           (x.PipelineStatistics == y.PipelineStatistics) && (x.PixelSamplerEmulations == y.PixelSamplerEmulations);
  }
};
} // namespace std

namespace mullion {

inline void
HashColorAttachments(Sha1HashState &hash, const WMTColorAttachmentBlendInfo (&colors)[8]) {
  for (const auto &color : colors) {
    hash.update(color.pixel_format);
    hash.update(color.write_mask);
    hash.update(color.blending_enabled);
    if (color.blending_enabled) {
      hash.update(color.rgb_blend_operation);
      hash.update(color.alpha_blend_operation);
      hash.update(color.src_rgb_blend_factor);
      hash.update(color.dst_rgb_blend_factor);
      hash.update(color.src_alpha_blend_factor);
      hash.update(color.dst_alpha_blend_factor);
    }
  }
}

inline Sha1Digest
HashRenderPipelineInfo(
    const WMTRenderPipelineInfo &info, const Sha1Digest &vertex_hash, const Sha1Digest *fragment_hash
) {
  static constexpr char kTag[] = "D3D11_GFX";
  Sha1HashState hash;
  hash.update(kTag, sizeof(kTag));
  hash.update(vertex_hash);
  const bool has_fragment = fragment_hash != nullptr;
  hash.update(has_fragment);
  if (fragment_hash)
    hash.update(*fragment_hash);
  HashColorAttachments(hash, info.colors);
  hash.update(info.alpha_to_coverage_enabled);
  hash.update(info.logic_operation_enabled);
  hash.update(info.logic_operation);
  hash.update(info.rasterization_enabled);
  hash.update(info.raster_sample_count);
  hash.update(info.depth_pixel_format);
  hash.update(info.stencil_pixel_format);
  hash.update(info.immutable_vertex_buffers);
  hash.update(info.immutable_fragment_buffers);
  hash.update(info.input_primitive_topology);
  hash.update(info.support_indirect_command_buffers);
  return hash.final();
}

inline Sha1Digest
HashMeshRenderPipelineInfo(
    const WMTMeshRenderPipelineInfo &info, const Sha1Digest &object_hash, const Sha1Digest &mesh_hash,
    const Sha1Digest *fragment_hash
) {
  static constexpr char kTag[] = "D3D11_MESH";
  Sha1HashState hash;
  hash.update(kTag, sizeof(kTag));
  hash.update(object_hash);
  hash.update(mesh_hash);
  const bool has_fragment = fragment_hash != nullptr;
  hash.update(has_fragment);
  if (fragment_hash)
    hash.update(*fragment_hash);
  HashColorAttachments(hash, info.colors);
  hash.update(info.alpha_to_coverage_enabled);
  hash.update(info.logic_operation_enabled);
  hash.update(info.logic_operation);
  hash.update(info.rasterization_enabled);
  hash.update(info.raster_sample_count);
  hash.update(info.depth_pixel_format);
  hash.update(info.stencil_pixel_format);
  hash.update(info.immutable_object_buffers);
  hash.update(info.immutable_mesh_buffers);
  hash.update(info.immutable_fragment_buffers);
  hash.update(info.payload_memory_length);
  hash.update(info.mesh_tgsize_is_multiple_of_sgwidth);
  hash.update(info.object_tgsize_is_multiple_of_sgwidth);
  hash.update(info.support_indirect_command_buffers);
  return hash.final();
}

inline Sha1Digest
HashComputePipelineInfo(const WMTComputePipelineInfo &info, const Sha1Digest &compute_hash) {
  static constexpr char kTag[] = "D3D11_CS";
  Sha1HashState hash;
  hash.update(kTag, sizeof(kTag));
  hash.update(compute_hash);
  hash.update(info.support_indirect_command_buffers);
  hash.update(info.tgsize_is_multiple_of_sgwidth);
  hash.update(info.immutable_buffers);
  hash.update(info.max_total_threads_per_threadgroup);
  return hash.final();
}

struct CompiledGraphicsPipeline {
  struct Geometry {
    uint32_t instances;
    // the mesh threadgroups an object threadgroup starts for each primitive: the geometry shader's instances, 1 when
    // the mesh stage only passes primitives on, 0 when it starts none (stream output alone)
    uint32_t mesh_instances;
    // the geometry shader invocations each mesh threadgroup runs, a thread each (SM50GeometryMeshInvocations)
    uint32_t mesh_invocations;
  };
  // null where Metal made none: the draws with it are left out
  WMT::Reference<WMT::RenderPipelineState> state;
  // with stream output, the pass that counts before `state` writes
  WMT::Reference<WMT::RenderPipelineState> counting;
  std::variant<std::monostate, Geometry, Tessellation> primitives;
};

class MTLCompiledGraphicsPipeline final : public ThreadpoolWork {
public:
  // the cache's key, which outlives the pipeline
  const MTL_GRAPHICS_PIPELINE_DESC &description;

  MTLCompiledGraphicsPipeline(MTLD3D11Device *device, const MTL_GRAPHICS_PIPELINE_DESC &desc);

  // waits until it is made. `statistics`: the pipeline whose shaders count for a pipeline statistics query
  const CompiledGraphicsPipeline &Get(bool statistics);

  ThreadpoolWork *RunThreadpoolWork() final;

private:
  // a stage's shader, and with stream output its counting pass's
  using Shaders = std::array<CompiledShader *, 2>;

  void ChooseGeometry();
  void ChooseTessellation();
  void ChoosePixel();
  AlphaToCoverage Coverage() const;
  template <typename Info> void Rasterize(Info &info, WMT::Function pixel) const;

  MTLD3D11Device *device_;
  // the vertex stage, or the object and mesh stages
  Shaders first_{}, mesh_{};
  CompiledShader *pixel_ = nullptr;
  // a rasterizing mesh pipeline without a pixel shader writes no targets
  UINT targets_;
  bool rasterizes_;
  CompiledGraphicsPipeline compiled_;
};

class MTLCompiledComputePipeline final : public ThreadpoolWork {
public:
  MTLCompiledComputePipeline(MTLD3D11Device *device, ManagedShader shader);

  WMT::ComputePipelineState Get();

  ThreadpoolWork *RunThreadpoolWork() final;

private:
  MTLD3D11Device *device_;
  CompiledShader *shader_;
  bool whole_simd_groups_;
  WMT::Reference<WMT::ComputePipelineState> state_;
};

} // namespace mullion
