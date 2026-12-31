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
  // A geometry shader and a quadrilateral line grow their triangles separately, without a hull.
  bool hull = !desc.GeometryShader && !desc.Mesh.quad_lines &&
              (desc.InputPrimitive == microsoft::D3D10_SB_PRIMITIVE_POINT || !ps.VertexValues);
  return {true, hull, bool(ps.Barycentrics), ps.FlatInputs, ps.NoPerspectiveInputs};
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
  std::span formats{desc.ColorAttachmentFormats, targets_};
  ShaderVariantPixel variant{
      .omitted_sampler_emulations = mullion::Shader::kPixelSamplerEmulations & ~desc.PixelSamplerEmulations
  };
  auto &state = variant.state;
  state.sample_mask = desc.SampleMask;
  state.dual_source_blending = desc.BlendState->IsDualSourceBlending();
  std::ranges::copy(PixelShaderOutputFormats(shader, formats, state.dual_source_blending), state.pixel_formats);
  state.pipeline_statistics = desc.PipelineStatistics;
  state.alpha_to_coverage = Coverage() == AlphaToCoverage::PixelShader;
  state.centered_samples = desc.CenteredSamples;
  state.single_raster_sample = desc.SingleRasterSample;
  state.paired_samples = desc.PairedSamples ? desc.SampleCount : 0;
  state.clip_distances = desc.ClipDistances;
  state.unorm24_depth = desc.DepthUnorm24;
  state.late_tests = desc.LateTests;
  if (desc.kind() == MTL_GRAPHICS_PIPELINE_DESC::Kind::Geometry) {
    state.forced_samples = desc.ForcedSamples;
    state.conservative = desc.ForcedSamples != 0;
    state.conservative_hull = Conservative(desc).hull;
    state.diamond_lines = desc.Mesh.diamond_lines;
    state.depth_bias = desc.Mesh.biased_triangles;
  }
  state.disable_depth_output = !depth || !PixelShaderMayWriteDepth(shader, state.conservative, state.diamond_lines);
  WMTRenderPipelineBlendInfo targets{};
  for (unsigned i = 0; i < formats.size(); i++)
    targets.colors[i].pixel_format = formats[i];
  state.blend = desc.BlendState->SetupMetalPipelineDescriptor(&targets, formats.size(), shader.ValidRenderTargets);
  pixel_ = desc.PixelShader->get_shader(variant);
}

AlphaToCoverage
MTLCompiledGraphicsPipeline::Coverage() const {
  auto &desc = description;
  return ChooseAlphaToCoverage(
      desc.BlendState->IsAlphaToCoverage(),
      desc.PixelShader ? desc.PixelShader->reflection().PixelShader : MTL_PIXEL_SHADER_REFLECTION{},
      targets_ ? desc.ColorAttachmentFormats[0] : WMTPixelFormatInvalid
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
                                         geometry->MeshInvocations,
                                         conservative.on || desc.Mesh.diamond_lines || desc.Mesh.biased_triangles, desc.SOLayout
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
        desc.Mesh.quad_lines && !counting,
        desc.Mesh.diamond_lines && !counting,
        desc.Mesh.biased_triangles && !counting
    };
    auto raster = counting ? ShaderVariantConservative{} : conservative;
    first_[counting] = desc.VertexShader->get_shader(ShaderVariantGeometryVertex{
        desc.InputLayout, desc.GeometryShader, desc.IndexBufferFormat, desc.GSStripTopology, so, raster.on});
    mesh_[counting] =
        (geometry ? desc.GeometryShader : desc.VertexShader)
            ->get_shader(ShaderVariantGeometry{
                desc.VertexShader, desc.GSStripTopology, so, desc.PipelineStatistics, desc.ClipDistances != 0,
                raster});
  }
}

// the vertex-hull and domain shaders, for what the device says a mesh grid may have, and how many object threadgroups
// then share a patch group's mesh threadgroups
void
MTLCompiledGraphicsPipeline::ChooseTessellation() {
  auto &desc = description;
  auto &hull = desc.HullShader->reflection();
  // every factor there is, which only the configuration lowers, and what a vertex of the domain shader's takes of a mesh
  SM50_SHADER_PSO_TESSELLATOR_DATA stages{};
  stages.max_potential_tess_factor = UINT32_MAX;
  if (uint32_t configured = Config::getInstance().getOption<int32_t>("d3d11.maxTessFactor", 0u);
      configured >= 4 && configured <= 64)
    stages.max_potential_tess_factor = configured;
  stages.mesh_vertex_size = desc.DomainShader->reflection().PostTessellator.MeshVertexSize;
  stages.max_mesh_threadgroups = device_->GetMullionDevice().maxMeshThreadgroups();
  compiled_.primitives = CutTessellation(
      hull, stages, desc.GeometryShader ? &desc.GeometryShader->reflection().GeometryShader : nullptr, desc.SOLayout
  );
  for (bool counting : {false, true}) {
    if (counting && !desc.SOLayout)
      break;
    ShaderVariantStreamOutput so{desc.SOLayout, counting};
    first_[counting] = desc.HullShader->get_shader(ShaderVariantTessellationVertexHull{
        desc.InputLayout, desc.VertexShader, desc.IndexBufferFormat, stages.max_potential_tess_factor,
        stages.mesh_vertex_size, desc.GeometryShader, stages.max_mesh_threadgroups, so});
    mesh_[counting] = desc.DomainShader->get_shader(ShaderVariantTessellationDomain{
        desc.HullShader, stages.max_potential_tess_factor, stages.mesh_vertex_size,
        counting || !desc.RasterizationEnabled, desc.GeometryShader, stages.max_mesh_threadgroups,
        !counting && desc.ClipDistances != 0, so});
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
  info.alpha_to_coverage_enabled = Coverage() == AlphaToCoverage::Metal;
  info.raster_sample_count = desc.SampleCount;
}

ThreadpoolWork *
MTLCompiledGraphicsPipeline::RunThreadpoolWork() {
  auto tessellation = std::holds_alternative<Tessellation>(compiled_.primitives);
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

  auto make_render = [&](const WMTRenderPipelineInfo &info, const Sha1Digest &archive_key) {
    WMT::Reference<WMT::Error> err;
    auto state = device_->NewRenderPipelineState(info, archive_key, err);
    if (!state)
      ERR("Failed to create a graphics pipeline: ", err.description().getUTF8String());
    return state;
  };

  auto make_mesh = [&](const WMTMeshRenderPipelineInfo &info, const Sha1Digest &archive_key) {
    WMT::Reference<WMT::Error> err;
    auto state = device_->NewMeshRenderPipelineState(info, archive_key, err);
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
    auto archive_key = HashRenderPipelineInfo(info, first.Hash, info.fragment_function ? &pixel.Hash : nullptr);
    compiled_.state = make_render(info, archive_key);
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
  auto archive_key =
      HashMeshRenderPipelineInfo(info, first.Hash, mesh.Hash, info.fragment_function ? &pixel.Hash : nullptr);
  auto state = make_mesh(info, archive_key);
  if (state && counting_first.Function) {
    // stream output's counting pass draws nothing
    info.object_function = counting_first.Function;
    info.mesh_function = counting_mesh.Function;
    info.fragment_function = {};
    info.rasterization_enabled = false;
    auto counting_key = HashMeshRenderPipelineInfo(info, counting_first.Hash, counting_mesh.Hash, nullptr);
    // without it the pipeline cannot stream out: it fails as a whole, as D3D12's does
    if (!(compiled_.counting = make_mesh(info, counting_key)))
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
  auto archive_key = HashComputePipelineInfo(info, shader.Hash);
  state_ = device_->NewComputePipelineState(info, archive_key, err);
  if (!state_)
    ERR("Failed to create a compute pipeline: ", err.description().getUTF8String());
  return this;
}

} // namespace mullion
