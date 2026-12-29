#pragma once

#include "Metal.hpp"
#include "d3d11_device.hpp"
#include "d3d11_input_layout.hpp"
#include "d3d11_shader.hpp"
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
  // the lines it passes on are quadrilaterals, or its lines and wireframe triangles' edges follow the diamond rule
  // (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA), and its triangles take the depth bias in the mesh stage
  bool QuadLines;
  bool DiamondLines;
  bool DepthBias;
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
    state.add(v.QuadLines);
    state.add(v.DiamondLines);
    state.add(v.DepthBias);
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
           (x.TopologyClass == y.TopologyClass) &&
           (x.RasterizationEnabled == y.RasterizationEnabled) &&
           (x.GSStripTopology == y.GSStripTopology) &&
           (x.SampleCount == y.SampleCount) &&
           (x.IndexBufferFormat == y.IndexBufferFormat) &&
           (x.SampleMask == y.SampleMask) && (x.CenteredSamples == y.CenteredSamples) &&
           (x.SingleRasterSample == y.SingleRasterSample) && (x.PairedSamples == y.PairedSamples) &&
           (x.ClipDistances == y.ClipDistances) &&
           (x.GSPassthrough == y.GSPassthrough) && (x.SOLayout == y.SOLayout) &&
           (x.InputPrimitive == y.InputPrimitive) && (x.PassThrough == y.PassThrough) && (x.QuadLines == y.QuadLines) &&
           (x.DiamondLines == y.DiamondLines) && (x.DepthBias == y.DepthBias) && (x.ForcedSamples == y.ForcedSamples) &&
           (x.PipelineStatistics == y.PipelineStatistics) && (x.PixelSamplerEmulations == y.PixelSamplerEmulations);
  }
};
} // namespace std

namespace mullion {

struct CompiledGraphicsPipeline {
  struct Geometry {
    uint32_t instances;
    // the mesh threadgroups an object threadgroup starts for each primitive: the geometry shader's instances, 1 when
    // the mesh stage only passes primitives on, 0 when it starts none (stream output alone)
    uint32_t mesh_instances;
    // the geometry shader invocations each mesh threadgroup runs, a thread each (SM50GeometryMeshInvocations)
    uint32_t mesh_invocations;
  };
  struct Tessellation {
    uint32_t control_point_outputs;
    uint32_t threads_per_patch;
    // the object threadgroups that share a patch group's mesh threadgroups (tessellation_parts)
    uint32_t parts;
    // with stream output, the workloads per object threadgroup and invocations per workload
    // (SM50StreamOutputTessellationScratch)
    uint32_t so_workloads, so_invocations;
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

  void ChooseVertex();
  void ChooseGeometry();
  void ChooseTessellation();
  void ChoosePixel();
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
