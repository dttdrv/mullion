#pragma once

#include "Metal.hpp"
#include "d3d11_device.hpp"
#include "d3d11_input_layout.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_state_object.hpp"
#include "util_hash.hpp"

// the tables each draw or dispatch writes to the argument ring once, which Metal may read ahead of a shader
constexpr uint32_t kImmutableTables =
    (1u << SM50_BINDING_INDEX_CONSTANT_BUFFER) | (1u << SM50_BINDING_INDEX_ARGUMENT_TABLE) |
    (1u << SM50_BINDING_INDEX_VERTEX_BUFFER) | (1u << SM50_BINDING_INDEX_CONSTANT_BUFFER2) |
    (1u << SM50_BINDING_INDEX_ARGUMENT_TABLE2);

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
};

struct MTL_COMPUTE_PIPELINE_DESC {
  ManagedShader ComputeShader;
};

struct MTL_COMPILED_GRAPHICS_PIPELINE {
  WMT::RenderPipelineState PipelineState;
  // with stream output: the pass that counts before PipelineState writes, and the geometry shader's instances
  WMT::RenderPipelineState StreamOutputCount;
  uint32_t GeometryInstances;
  // the mesh threadgroups an object threadgroup starts for each primitive: the geometry shader's instances, 1 when
  // the mesh stage only passes primitives on, 0 when it starts none (stream output alone)
  uint32_t MeshInstances;
  // the geometry shader invocations each mesh threadgroup runs, a thread each (SM50GeometryMeshInvocations); 0 is one
  uint32_t MeshInvocations;
};

struct MTL_COMPILED_COMPUTE_PIPELINE {
  WMT::ComputePipelineState PipelineState;
};

struct MTL_COMPILED_TESSELLATION_MESH_PIPELINE {
  WMT::RenderPipelineState PipelineState;
  uint32_t NumControlPointOutputElement;
  uint32_t ThreadsPerPatch;
  // the object threadgroups that share a patch group's mesh threadgroups (tessellation_parts)
  uint32_t Parts;
  // with stream output its counting pass, and its workloads per object threadgroup and invocations per workload
  // (SM50StreamOutputTessellationScratch)
  WMT::RenderPipelineState StreamOutputCount;
  uint32_t SOWorkloads;
  uint32_t SOInvocations;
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

class MTLCompiledGraphicsPipeline : public ThreadpoolWork {
public:
  /**
  NOTE: the current thread is blocked if it's not ready
   */
  const MTL_GRAPHICS_PIPELINE_DESC *description;
  virtual void GetPipeline(MTL_COMPILED_GRAPHICS_PIPELINE *pGraphicsPipeline, bool statistics = false) = 0;
};

class MTLCompiledComputePipeline : public ThreadpoolWork {
public:
  virtual void GetPipeline(MTL_COMPILED_COMPUTE_PIPELINE *pComputePipeline) = 0;
};

class MTLCompiledGeometryPipeline : public ThreadpoolWork {
public:
  const MTL_GRAPHICS_PIPELINE_DESC *description;
  virtual void GetPipeline(MTL_COMPILED_GRAPHICS_PIPELINE *pGeometryPipeline, bool statistics = false) = 0;
};

class MTLCompiledTessellationMeshPipeline : public ThreadpoolWork {
public:
  const MTL_GRAPHICS_PIPELINE_DESC *description;
  virtual void GetPipeline(MTL_COMPILED_TESSELLATION_MESH_PIPELINE *pTessellationPipeline, bool statistics = false) = 0;
};

// what the three graphics pipelines share past their vertex stages: the targets' formats, the pixel shader's variant
// of them, and how a Metal pipeline description takes them. `targetless`: a rasterizing pipeline without a pixel
// shader writes no targets. `adjust` adds a pipeline's own emulations to the pixel shader's variant
struct PipelineTargets {
  UINT num_rtvs;
  WMTPixelFormat rtv_formats[8] = {};
  WMTPixelFormat depth_stencil_format;
  IMTLD3D11BlendState *blend;
  UINT sample_count;
  // explicit shader coverage disables alpha to coverage (D3D11.3 17.18)
  bool coverage_output;
  CompiledShader *PixelShader = nullptr;
  UINT ps_valid_render_targets = 0;

  template <typename Adjust = void (*)(ShaderVariantPixel &)>
  PipelineTargets(const MTL_GRAPHICS_PIPELINE_DESC *pDesc, bool targetless, Adjust adjust = [](ShaderVariantPixel &) {}) :
      num_rtvs(targetless ? 0 : pDesc->NumColorAttachments),
      depth_stencil_format(pDesc->DepthStencilFormat),
      blend(pDesc->BlendState),
      sample_count(pDesc->SampleCount),
      coverage_output(pDesc->PixelShader && pDesc->PixelShader->reflection().PixelShader.HasCoverageOutput) {
    for (unsigned i = 0; i < num_rtvs; i++)
      rtv_formats[i] = pDesc->ColorAttachmentFormats[i];
    if (!pDesc->PixelShader)
      return;
    ShaderVariantPixel variant{
        .sample_mask = pDesc->SampleMask,
        .dual_source_blending = pDesc->BlendState->IsDualSourceBlending(),
        .disable_depth_output = depth_stencil_format == WMTPixelFormatInvalid,
        .pipeline_statistics = pDesc->PipelineStatistics,
        .alpha_to_coverage = pDesc->BlendState->IsAlphaToCoverage(),
        .centered_samples = pDesc->CenteredSamples,
        .single_raster_sample = pDesc->SingleRasterSample,
        .paired_samples = uint8_t(pDesc->PairedSamples ? pDesc->SampleCount : 0),
        .clip_distances = pDesc->ClipDistances,
        .unorm24_depth = pDesc->DepthUnorm24
    };
    // Metal drops the texture and typed buffer stores of a shader with early tests at more than one sample. they change
    // nothing without a test, unless samples go later, which an occlusion query would no longer count
    auto &shader = pDesc->PixelShader->reflection().PixelShader;
    variant.late_tests = shader.EarlyTests && sample_count > 1 && depth_stencil_format == WMTPixelFormatInvalid &&
                         !shader.Discards && !coverage_output && !variant.alpha_to_coverage &&
                         !(~variant.sample_mask & ((1ull << sample_count) - 1));
    adjust(variant);
    PixelShader =
        pDesc->PixelShader->get_pixel_shader(variant, {rtv_formats, num_rtvs}, pDesc->BlendState, pDesc->PixelSamplerEmulations);
    ps_valid_render_targets = pDesc->PixelShader->reflection().PSValidRenderTargets;
  }

  // the targets' formats, blending and sample count, in a render or mesh pipeline's description
  template <typename Info>
  void
  Fill(Info &info) const {
    for (unsigned i = 0; i < num_rtvs; i++)
      if (rtv_formats[i] != WMTPixelFormatInvalid)
        info.colors[i].pixel_format = rtv_formats[i];
    if (depth_stencil_format != WMTPixelFormatInvalid)
      info.depth_pixel_format = depth_stencil_format;
    if (DepthStencilPlanarFlags(depth_stencil_format) & 2)
      info.stencil_pixel_format = depth_stencil_format;
    if (blend)
      blend->SetupMetalPipelineDescriptor((WMTRenderPipelineBlendInfo *)&info, num_rtvs, ps_valid_render_targets);
    if (coverage_output)
      info.alpha_to_coverage_enabled = false;
    info.raster_sample_count = sample_count;
  }
};

std::unique_ptr<MTLCompiledGraphicsPipeline>
CreateGraphicsPipeline(MTLD3D11Device *pDevice, MTL_GRAPHICS_PIPELINE_DESC *pDesc);

std::unique_ptr<MTLCompiledComputePipeline> CreateComputePipeline(MTLD3D11Device *pDevice, ManagedShader ComputeShader);

std::unique_ptr<MTLCompiledGeometryPipeline>
CreateGeometryPipeline(MTLD3D11Device *pDevice, MTL_GRAPHICS_PIPELINE_DESC *pDesc);

std::unique_ptr<MTLCompiledTessellationMeshPipeline>
CreateTessellationMeshPipeline(MTLD3D11Device *pDevice, MTL_GRAPHICS_PIPELINE_DESC *pDesc);

}; // namespace mullion