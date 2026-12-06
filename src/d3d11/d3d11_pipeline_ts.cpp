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
#include "util_cpu_fence.hpp"
#include "airconv_public.h"
#include "tessellation_limits.hpp"
#include "mullion_tessellation_templates.hpp"
#include "config/config.hpp"
#include "d3d11_device.hpp"
#include "d3d11_pipeline.hpp"
#include "d3d11_shader.hpp"
#include "log/log.hpp"

namespace mullion {

class MTLCompiledTessellationPipelineImpl: public MTLCompiledTessellationMeshPipeline {
public:
  MTLCompiledTessellationPipelineImpl(MTLD3D11Device *pDevice,
                                  const MTL_GRAPHICS_PIPELINE_DESC *pDesc)
      : num_rtvs(pDesc->NumColorAttachments),
        depth_stencil_format(pDesc->DepthStencilFormat), device_(pDevice),
        pBlendState(pDesc->BlendState),
        RasterizationEnabled(pDesc->RasterizationEnabled),
        SampleCount(pDesc->SampleCount), desc(*pDesc) {
    if (pDesc->RasterizationEnabled && !pDesc->PixelShader)
      num_rtvs = 0;
    uint32_t unorm_output_reg_mask = 0;
    for (unsigned i = 0; i < num_rtvs; i++) {
      rtv_formats[i] = pDesc->ColorAttachmentFormats[i];
      unorm_output_reg_mask |= (uint32_t(IsUnorm8RenderTargetFormat(
                                    pDesc->ColorAttachmentFormats[i]))
                                << i);
    }

    hull_reflection = pDesc->HullShader->reflection();
    auto &domain_reflection = pDesc->DomainShader->reflection();
    // what a vertex of the domain shader's takes of a mesh, and the largest factor, which only the configuration
    // lowers
    mesh_vertex_size = domain_reflection.PostTessellator.MeshVertexSize;
    max_potential_factor = UINT32_MAX;
    if (uint32_t tess_factor_config = Config::getInstance().getOption<int32_t>("d3d11.maxTessFactor", 0u);
        tess_factor_config >= 4 && tess_factor_config <= 64)
      max_potential_factor = tess_factor_config;

    GetTessellationShaders();
    if (pDesc->PixelShader) {
      PixelShader = pDesc->PixelShader->get_pixel_shader(
          ShaderVariantPixel{
              .sample_mask = pDesc->SampleMask,
              .dual_source_blending = pDesc->BlendState->IsDualSourceBlending(),
              .disable_depth_output = depth_stencil_format == WMTPixelFormatInvalid,
              .unorm_output_reg_mask = unorm_output_reg_mask,
              .pipeline_statistics = pDesc->PipelineStatistics,
              .alpha_to_coverage = pDesc->BlendState->IsAlphaToCoverage(),
              .centered_samples = pDesc->CenteredSamples,
              .single_raster_sample = pDesc->SingleRasterSample,
              .paired_samples = pDesc->PairedSamples,
              .clip_distances = pDesc->ClipDistances,
              .unorm24_depth = pDesc->DepthUnorm24
          },
          {rtv_formats, num_rtvs}, pDesc->BlendState, pDesc->PixelMinMaxFiltering
      );
      ps_valid_render_targets = pDesc->PixelShader->reflection().PSValidRenderTargets;
    } else {
      PixelShader = nullptr;
      ps_valid_render_targets = 0;
    }
  }

  // the vertex-hull and domain shaders, for what the device says a mesh grid may have, and how many object
  // threadgroups then share a patch group's mesh threadgroups
  void GetTessellationShaders() {
    max_mesh_threadgroups = device_->GetMullionDevice().maxMeshThreadgroups();
    // the tessellation templates its draws read, made now rather than at the first draw
    TessellationTemplates();
    auto partitioning = microsoft::D3D11_SB_TESSELLATOR_PARTITIONING(hull_reflection.Tessellator.Partition);
    auto domain = microsoft::D3D11_SB_TESSELLATOR_DOMAIN(hull_reflection.Tessellator.Domain);
    auto factor = dxbc::get_final_factor(hull_reflection.Tessellator.MaxFactor, partitioning, max_potential_factor).second;
    auto workloads = dxbc::get_max_potential_workload_count(factor, domain, partitioning) * (32 / hull_reflection.ThreadsPerPatch);
    // a geometry shader runs in the mesh stage after the domain shader, a threadgroup for each primitive; stream output
    // runs the domain shader in one's place (dxbc::tessellation_geometry)
    auto instances = desc.GeometryShader ? desc.GeometryShader->reflection().GeometryShader.InstanceCount : 1;
    auto pieces = desc.GeometryShader || desc.SOLayout
                      ? dxbc::get_max_workload_vertices(factor, domain)
                      : dxbc::tessellation_pieces(
                            factor, domain,
                            microsoft::D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE(hull_reflection.Tessellator.OutputPrimitive),
                            mesh_vertex_size
                        ).count;
    parts = dxbc::tessellation_grids(workloads, pieces, instances, max_mesh_threadgroups).parts;
    if (desc.SOLayout) {
      so_workloads = workloads;
      so_invocations =
          !desc.GeometryShader || desc.GeometryShader->reflection().GeometryShader.FixedEmits ? 0 : pieces * instances;
    }
    for (bool counting : {false, true}) {
      if (counting && !desc.SOLayout)
        break;
      ShaderVariantStreamOutput so{desc.SOLayout, counting};
      VertexHullShader[counting] = desc.HullShader->get_shader(ShaderVariantTessellationVertexHull{
          desc.InputLayout, desc.VertexShader, desc.IndexBufferFormat, max_potential_factor, mesh_vertex_size,
          desc.GeometryShader, max_mesh_threadgroups, so});
      DomainShader[counting] = desc.DomainShader->get_shader(ShaderVariantTessellationDomain{
          desc.HullShader, max_potential_factor, mesh_vertex_size, counting || !desc.RasterizationEnabled,
          desc.GeometryShader, max_mesh_threadgroups, !counting && desc.ClipDistances != 0, so});
    }
  }

  void GetPipeline(MTL_COMPILED_TESSELLATION_MESH_PIPELINE *pPipeline, bool statistics) final {
    if (statistics && description->PixelShader && !description->PipelineStatistics) {
      auto desc = *description;
      desc.PipelineStatistics = true;
      MTLCompiledTessellationMeshPipeline *pipeline;
      device_->CreateTessellationMeshPipeline(&desc, &pipeline);
      return pipeline->GetPipeline(pPipeline);
    }
    wait_while(ready_, false, std::memory_order_acquire);
    *pPipeline = {state_rasterization_, hull_reflection.NumOutputElement, hull_reflection.ThreadsPerPatch, parts,
                  state_counting_, so_workloads, so_invocations};
  }

  ThreadpoolWork *RunThreadpoolWork() {

    WMT::Reference<WMT::Error> err;
    MTL_COMPILED_SHADER vhs[2] = {}, ds[2] = {}, ps;

    for (int counting = 0; counting < 2 && VertexHullShader[counting]; counting++) {
      if (!VertexHullShader[counting]->GetShader(&vhs[counting])) {
        return VertexHullShader[counting];
      }
      if (!vhs[counting].Function) {
        ERR("Failed to create tess-mesh PSO: Invalid vertex-hull shader.");
        return this;
      }
      if (!DomainShader[counting]->GetShader(&ds[counting])) {
        return DomainShader[counting];
      }
      if (!ds[counting].Function) {
        ERR("Failed to create tess-mesh PSO: Invalid domain shader.");
        return this;
      }
    }
    if (PixelShader) {
      if (!PixelShader->GetShader(&ps)) {
        return PixelShader;
      }
      if (!ps.Function) {
        ERR("Failed to create mesh PSO: Invalid pixel shader.");
        return this;
      }
    }

    WMTMeshRenderPipelineInfo info;
    WMT::InitializeMeshRenderPipelineInfo(info);

    info.object_function = vhs[0].Function;
    info.mesh_function = ds[0].Function;
    info.payload_memory_length = 0;

    // HACK for AMDGPU: always reserve all payload capability
    if (!device_->GetMTLDevice().supportsFamily(WMTGPUFamilyApple7))
      info.payload_memory_length = 16384;

    info.immutable_object_buffers =
        (1 << 16) | (1 << 21) | (1 << 27) | (1 << 28) | (1 << 29) | (1 << 30);
    info.immutable_mesh_buffers = (1 << 29) | (1 << 30);
    info.immutable_fragment_buffers = (1 << 29) | (1 << 30);

    if (PixelShader) {
      info.fragment_function = ps.Function;
    }
    info.rasterization_enabled = RasterizationEnabled;

    for (unsigned i = 0; i < num_rtvs; i++) {
      if (rtv_formats[i] == WMTPixelFormatInvalid)
        continue;
      info.colors[i].pixel_format = rtv_formats[i];
    }

    if (depth_stencil_format != WMTPixelFormatInvalid) {
      info.depth_pixel_format = depth_stencil_format;
    }
    if (DepthStencilPlanarFlags(depth_stencil_format) & 2) {
      info.stencil_pixel_format = depth_stencil_format;
    }

    if (pBlendState) {
      pBlendState->SetupMetalPipelineDescriptor(
          (WMTRenderPipelineBlendInfo *)&info, num_rtvs, ps_valid_render_targets);
    }
    // explicit shader coverage disables A2C (D3D11.3 17.18)
    if (description->PixelShader && description->PixelShader->reflection().PixelShader.HasCoverageOutput)
      info.alpha_to_coverage_enabled = false;

    info.raster_sample_count = SampleCount;
    // so far it's a fixed constant
    info.mesh_tgsize_is_multiple_of_sgwidth = true;
    // total threads is 32
    // FIXME: might be different on AMD GPU, if it's ever supported
    info.object_tgsize_is_multiple_of_sgwidth = true;

    state_rasterization_ = device_->GetMTLDevice().newRenderPipelineState(info, err);
    if (state_rasterization_ == nullptr) {
      ERR("Failed to create tessellation raster PSO: ",
          err.description().getUTF8String());
      return this;
    }
    if (vhs[1].Function) {
      // stream output's counting pass draws nothing
      info.object_function = vhs[1].Function;
      info.mesh_function = ds[1].Function;
      info.fragment_function = {};
      info.rasterization_enabled = false;
      state_counting_ = device_->GetMTLDevice().newRenderPipelineState(info, err);
      // without its counting pass the pipeline cannot stream out: it fails as a whole, as D3D12's does
      if (state_counting_ == nullptr) {
        ERR("Failed to create tessellation counting PSO: ", err.description().getUTF8String());
        state_rasterization_ = nullptr;
      }
    }

    return this;
  }

  bool GetIsDone() { return ready_; }

  void SetIsDone(bool state) {
    ready_.store(state);
    ready_.notify_all();
  }

private:
  UINT num_rtvs;
  UINT ps_valid_render_targets;
  WMTPixelFormat rtv_formats[8];
  WMTPixelFormat depth_stencil_format;
  MTLD3D11Device *device_;
  std::atomic_bool ready_;
  IMTLD3D11BlendState *pBlendState;
  WMT::Reference<WMT::RenderPipelineState> state_rasterization_;
  // with stream output, its counting pass
  WMT::Reference<WMT::RenderPipelineState> state_counting_;
  uint32_t so_workloads = 0, so_invocations = 0;
  bool RasterizationEnabled;
  UINT SampleCount;

  MTL_SHADER_REFLECTION hull_reflection;

  MTL_GRAPHICS_PIPELINE_DESC desc;
  uint32_t max_potential_factor;
  uint32_t mesh_vertex_size;
  uint32_t max_mesh_threadgroups;
  uint32_t parts;
  // the pipeline's, and with stream output [1] its counting pass's
  CompiledShader *VertexHullShader[2] = {};
  CompiledShader *PixelShader;
  CompiledShader *DomainShader[2] = {};
};

std::unique_ptr<MTLCompiledTessellationMeshPipeline>
CreateTessellationMeshPipeline(MTLD3D11Device *pDevice,
                               MTL_GRAPHICS_PIPELINE_DESC *pDesc) {
  return std::make_unique<MTLCompiledTessellationPipelineImpl>(pDevice, pDesc);
}

} // namespace mullion