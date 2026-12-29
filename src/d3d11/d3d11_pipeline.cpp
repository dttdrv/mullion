/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "Metal.hpp"
#include "airconv_public.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "config/config.hpp"
#include "d3d11_device.hpp"
#include "d3d11_pipeline.hpp"
#include "d3d11_shader.hpp"
#include "log/log.hpp"
#include "tessellation_limits.hpp"

namespace mullion {

// the tables each draw or dispatch writes to the argument ring once, which Metal may read ahead of a shader
constexpr uint32_t kImmutableTables =
    (1u << SM50_BINDING_INDEX_CONSTANT_BUFFER) | (1u << SM50_BINDING_INDEX_ARGUMENT_TABLE) |
    (1u << SM50_BINDING_INDEX_VERTEX_BUFFER) | (1u << SM50_BINDING_INDEX_CONSTANT_BUFFER2) |
    (1u << SM50_BINDING_INDEX_ARGUMENT_TABLE2);

// a target-independent rasterizer passes on hulls, a thread of a mesh threadgroup each of their points, but for a
// pixel shader that reads its inputs at each vertex, which needs a triangle's three corners: one grown triangle then.
// a point is always its square's hull
static ShaderVariantConservative
Conservative(const MTL_GRAPHICS_PIPELINE_DESC &desc) {
  if (!desc.ForcedSamples)
    return {};
  auto &ps = desc.PixelShader->reflection().PixelShader;
  return {
      true, desc.InputPrimitive == microsoft::D3D10_SB_PRIMITIVE_POINT || !ps.VertexValues, bool(ps.Barycentrics),
      ps.FlatInputs, ps.NoPerspectiveInputs
  };
}

MTLCompiledGraphicsPipeline::MTLCompiledGraphicsPipeline(
    MTLD3D11Device *device, const MTL_GRAPHICS_PIPELINE_DESC &desc
) :
    description(desc),
    device_(device),
    targets_(desc.NumColorAttachments),
    rasterizes_(desc.RasterizationEnabled) {
  using Kind = MTL_GRAPHICS_PIPELINE_DESC::Kind;
  auto kind = desc.kind();
  if (kind != Kind::Vertex && rasterizes_ && !desc.PixelShader)
    targets_ = 0;
  if (desc.PixelShader)
    ChoosePixel();
  switch (kind) {
  case Kind::Vertex:
    first_[0] = desc.VertexShader->get_shader(ShaderVariantVertex{
        desc.InputLayout, desc.GSPassthrough, !desc.RasterizationEnabled, desc.ClipDistances != 0});
    break;
  case Kind::Geometry:
    ChooseGeometry();
    break;
  case Kind::Tessellation:
    ChooseTessellation();
    break;
  }
}

void
MTLCompiledGraphicsPipeline::ChoosePixel() {
  auto &desc = description;
  auto &shader = desc.PixelShader->reflection().PixelShader;
  bool depth = desc.DepthStencilFormat != WMTPixelFormatInvalid;
  ShaderVariantPixel variant{
      .sample_mask = desc.SampleMask,
      .dual_source_blending = desc.BlendState->IsDualSourceBlending(),
      .pipeline_statistics = desc.PipelineStatistics,
      .alpha_to_coverage = desc.BlendState->IsAlphaToCoverage(),
      .centered_samples = desc.CenteredSamples,
      .single_raster_sample = desc.SingleRasterSample,
      .paired_samples = uint8_t(desc.PairedSamples ? desc.SampleCount : 0),
      .clip_distances = desc.ClipDistances,
      .unorm24_depth = desc.DepthUnorm24
  };
  // Metal drops the texture and typed buffer stores of a shader with early tests at more than one sample. they change
  // nothing without a test, unless samples go later, which an occlusion query would no longer count
  variant.late_tests = shader.EarlyTests && desc.SampleCount > 1 && !depth && !shader.Discards &&
                       !shader.HasCoverageOutput && !variant.alpha_to_coverage &&
                       !(~variant.sample_mask & ((1ull << desc.SampleCount) - 1));
  if (desc.kind() == MTL_GRAPHICS_PIPELINE_DESC::Kind::Geometry) {
    variant.forced_samples = desc.ForcedSamples;
    variant.forced_hull = Conservative(desc).hull;
    variant.diamond_lines = desc.DiamondLines;
    variant.depth_bias = desc.DepthBias;
  }
  variant.disable_depth_output =
      !depth || !PixelShaderMayWriteDepth(shader, variant.forced_samples != 0, variant.diamond_lines);
  pixel_ = desc.PixelShader->get_pixel_shader(
      variant, {desc.ColorAttachmentFormats, targets_}, desc.BlendState, desc.PixelSamplerEmulations
  );
}

void
MTLCompiledGraphicsPipeline::ChooseGeometry() {
  // the mesh stage is the geometry shader's, or without one a variant of the vertex shader, whose primitives are then
  // the topology's
  static_assert(
      WMTPrimitiveTopologyClassPoint == (int)microsoft::D3D10_SB_PRIMITIVE_POINT &&
      WMTPrimitiveTopologyClassLine == (int)microsoft::D3D10_SB_PRIMITIVE_LINE &&
      WMTPrimitiveTopologyClassTriangle == (int)microsoft::D3D10_SB_PRIMITIVE_TRIANGLE
  );
  auto &desc = description;
  auto conservative = Conservative(desc);
  auto geometry = desc.GeometryShader ? &desc.GeometryShader->reflection().GeometryShader : nullptr;
  uint32_t instances = geometry ? geometry->InstanceCount : 1;
  compiled_.primitives = CompiledGraphicsPipeline::Geometry{
      .instances = instances,
      .mesh_instances = geometry ? instances : desc.PassThrough,
      // a geometry shader's invocations share mesh threadgroups where its pipeline rasterizes them as they are
      .mesh_invocations = geometry ? SM50GeometryMeshInvocations(
                                         geometry->MeshInvocations, desc.DiamondLines || desc.DepthBias, desc.SOLayout
                                     )
                          : conservative.hull ? SM50_CONSERVATIVE_HULL_POINTS
                                              : 1
  };
  rasterizes_ = rasterizes_ && (geometry || desc.PassThrough);
  for (bool counting : {false, true}) {
    if (counting && !desc.SOLayout)
      break;
    // the counting pass draws nothing
    ShaderVariantStreamOutput so{
        desc.SOLayout,
        counting,
        desc.InputPrimitive,
        desc.PassThrough && !counting,
        desc.QuadLines && !counting,
        desc.DiamondLines && !counting,
        desc.DepthBias && !counting
    };
    first_[counting] = desc.VertexShader->get_shader(ShaderVariantGeometryVertex{
        desc.InputLayout, desc.GeometryShader, desc.IndexBufferFormat, desc.GSStripTopology, so});
    mesh_[counting] =
        (geometry ? desc.GeometryShader : desc.VertexShader)
            ->get_shader(ShaderVariantGeometry{
                desc.VertexShader, desc.GSStripTopology, so, desc.PipelineStatistics, desc.ClipDistances != 0,
                counting ? ShaderVariantConservative{} : conservative});
  }
}

// the vertex-hull and domain shaders, for what the device says a mesh grid may have, and how many object threadgroups
// then share a patch group's mesh threadgroups
void
MTLCompiledGraphicsPipeline::ChooseTessellation() {
  auto &desc = description;
  auto &hull = desc.HullShader->reflection();
  // what a vertex of the domain shader's takes of a mesh, and the largest factor, which only the configuration lowers
  uint32_t vertex_size = desc.DomainShader->reflection().PostTessellator.MeshVertexSize;
  uint32_t factor_limit = UINT32_MAX;
  if (uint32_t configured = Config::getInstance().getOption<int32_t>("d3d11.maxTessFactor", 0u);
      configured >= 4 && configured <= 64)
    factor_limit = configured;
  uint32_t mesh_threadgroups = device_->GetMullionDevice().maxMeshThreadgroups();
  auto partitioning = microsoft::D3D11_SB_TESSELLATOR_PARTITIONING(hull.Tessellator.Partition);
  auto domain = microsoft::D3D11_SB_TESSELLATOR_DOMAIN(hull.Tessellator.Domain);
  auto factor = dxbc::get_final_factor(hull.Tessellator.MaxFactor, partitioning, factor_limit).second;
  auto workloads = dxbc::get_max_potential_workload_count(factor, domain, partitioning) * (32 / hull.ThreadsPerPatch);
  // a geometry shader runs in the mesh stage after the domain shader, a threadgroup for each primitive; stream output
  // runs the domain shader in one's place (dxbc::tessellation_geometry)
  auto geometry = desc.GeometryShader ? &desc.GeometryShader->reflection().GeometryShader : nullptr;
  auto instances = geometry ? geometry->InstanceCount : 1;
  auto pieces = geometry || desc.SOLayout
                    ? dxbc::get_max_workload_vertices(factor, domain)
                    : dxbc::tessellation_pieces(
                          factor, domain,
                          microsoft::D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE(hull.Tessellator.OutputPrimitive), vertex_size
                      ).count;
  CompiledGraphicsPipeline::Tessellation primitives{
      .control_point_outputs = hull.NumOutputElement,
      .threads_per_patch = hull.ThreadsPerPatch,
      .parts = dxbc::tessellation_grids(workloads, pieces, instances, mesh_threadgroups).parts,
  };
  if (desc.SOLayout) {
    primitives.so_workloads = workloads;
    primitives.so_invocations = !geometry || geometry->FixedEmits ? 0 : pieces * instances;
  }
  compiled_.primitives = primitives;
  for (bool counting : {false, true}) {
    if (counting && !desc.SOLayout)
      break;
    ShaderVariantStreamOutput so{desc.SOLayout, counting};
    first_[counting] = desc.HullShader->get_shader(ShaderVariantTessellationVertexHull{
        desc.InputLayout, desc.VertexShader, desc.IndexBufferFormat, factor_limit, vertex_size, desc.GeometryShader,
        mesh_threadgroups, so});
    mesh_[counting] = desc.DomainShader->get_shader(ShaderVariantTessellationDomain{
        desc.HullShader, factor_limit, vertex_size, counting || !desc.RasterizationEnabled, desc.GeometryShader,
        mesh_threadgroups, !counting && desc.ClipDistances != 0, so});
  }
}

const CompiledGraphicsPipeline &
MTLCompiledGraphicsPipeline::Get(bool statistics) {
  if (statistics && !description.PipelineStatistics &&
      (description.PixelShader ||
       (description.GeometryShader && description.kind() == MTL_GRAPHICS_PIPELINE_DESC::Kind::Geometry))) {
    auto desc = description;
    desc.PipelineStatistics = true;
    return device_->GraphicsPipeline(desc)->Get(true);
  }
  WaitDone();
  return compiled_;
}

// what the rasterizer and the targets take, in a vertex or mesh pipeline's description
template <typename Info>
void
MTLCompiledGraphicsPipeline::Rasterize(Info &info, WMT::Function pixel) const {
  auto &desc = description;
  if (rasterizes_)
    info.fragment_function = pixel;
  info.rasterization_enabled = rasterizes_;
  info.immutable_fragment_buffers = kImmutableTables;
  for (unsigned i = 0; i < targets_; i++)
    if (desc.ColorAttachmentFormats[i] != WMTPixelFormatInvalid)
      info.colors[i].pixel_format = desc.ColorAttachmentFormats[i];
  if (desc.DepthStencilFormat != WMTPixelFormatInvalid)
    info.depth_pixel_format = desc.DepthStencilFormat;
  if (DepthStencilPlanarFlags(desc.DepthStencilFormat) & 2)
    info.stencil_pixel_format = desc.DepthStencilFormat;
  desc.BlendState->SetupMetalPipelineDescriptor(
      (WMTRenderPipelineBlendInfo *)&info, targets_,
      desc.PixelShader ? desc.PixelShader->reflection().PSValidRenderTargets : 0
  );
  // explicit shader coverage disables alpha to coverage (D3D11.3 17.18)
  if (desc.PixelShader && desc.PixelShader->reflection().PixelShader.HasCoverageOutput)
    info.alpha_to_coverage_enabled = false;
  info.raster_sample_count = desc.SampleCount;
}

ThreadpoolWork *
MTLCompiledGraphicsPipeline::RunThreadpoolWork() {
  auto tessellation = std::holds_alternative<CompiledGraphicsPipeline::Tessellation>(compiled_.primitives);
  if (tessellation && !device_->GetMullionDevice().queue().argument_encoding_ctx.prepareTessellationTemplates())
    return this;

  std::array<MTL_COMPILED_SHADER, 5> functions{};
  auto &[first, mesh, pixel, counting_first, counting_mesh] = functions;
  CompiledShader *shaders[] = {first_[0], mesh_[0], pixel_, first_[1], mesh_[1]};
  for (unsigned i = 0; i < functions.size(); i++) {
    if (!shaders[i])
      continue;
    if (!shaders[i]->GetShader(&functions[i]))
      return shaders[i];
    if (!functions[i].Function) {
      ERR("Failed to create a graphics pipeline: a shader of it is invalid");
      return this;
    }
  }

  auto make = [&](const auto &info) {
    WMT::Reference<WMT::Error> err;
    auto state = device_->GetMTLDevice().newRenderPipelineState(info, err);
    if (!state)
      ERR("Failed to create a graphics pipeline: ", err.description().getUTF8String());
    return state;
  };

  if (!mesh_[0]) {
    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);
    info.vertex_function = first.Function;
    info.input_primitive_topology = description.TopologyClass;
    info.immutable_vertex_buffers = kImmutableTables;
    Rasterize(info, pixel.Function);
    compiled_.state = make(info);
    return this;
  }

  WMTMeshRenderPipelineInfo info;
  WMT::InitializeMeshRenderPipelineInfo(info);
  info.object_function = first.Function;
  info.mesh_function = mesh.Function;
  info.immutable_object_buffers = kImmutableTables;
  info.immutable_mesh_buffers = kImmutableTables;
  if (tessellation) {
    info.mesh_tgsize_is_multiple_of_sgwidth = true;
    // 32 threads
    info.object_tgsize_is_multiple_of_sgwidth = true;
  } else {
    info.payload_memory_length = SM50GeometryPayloadSize(
        description.GeometryShader ? description.GeometryShader->reflection().GeometryShader.Primitive
                                   : description.InputPrimitive,
        description.GSStripTopology, description.VertexShader->reflection().NumOutputElement
    );
  }
  Rasterize(info, pixel.Function);
  auto state = make(info);
  if (state && counting_first.Function) {
    // stream output's counting pass draws nothing
    info.object_function = counting_first.Function;
    info.mesh_function = counting_mesh.Function;
    info.fragment_function = {};
    info.rasterization_enabled = false;
    // without it the pipeline cannot stream out: it fails as a whole, as D3D12's does
    if (!(compiled_.counting = make(info)))
      return this;
  }
  compiled_.state = std::move(state);
  return this;
}

MTLCompiledComputePipeline::MTLCompiledComputePipeline(MTLD3D11Device *device, ManagedShader shader) :
    device_(device),
    shader_(shader->get_shader(ShaderVariantDefault{})) {
  auto &size = shader->reflection().ThreadgroupSize;
  whole_simd_groups_ = size[0] * size[1] * size[2] % 32 == 0;
}

WMT::ComputePipelineState
MTLCompiledComputePipeline::Get() {
  WaitDone();
  return state_;
}

ThreadpoolWork *
MTLCompiledComputePipeline::RunThreadpoolWork() {
  MTL_COMPILED_SHADER shader;
  if (!shader_->GetShader(&shader))
    return shader_;

  WMTComputePipelineInfo info;
  WMT::InitializeComputePipelineInfo(info);
  info.compute_function = shader.Function;
  info.tgsize_is_multiple_of_sgwidth = whole_simd_groups_;
  info.immutable_buffers = kImmutableTables;
  WMT::Reference<WMT::Error> err;
  state_ = device_->GetMTLDevice().newComputePipelineState(info, err);
  if (!state_)
    ERR("Failed to create a compute pipeline: ", err.description().getUTF8String());
  return this;
}

} // namespace mullion
