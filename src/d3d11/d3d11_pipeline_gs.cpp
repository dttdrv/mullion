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
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "d3d11_device.hpp"
#include "d3d11_pipeline.hpp"
#include "log/log.hpp"

namespace mullion {

// a target-independent rasterizer passes on hulls, a thread of a mesh threadgroup each of their points, but for a
// pixel shader that reads its inputs at each vertex, which needs a triangle's three corners: one grown triangle then.
// a point is always its square's hull
static ShaderVariantConservative
Conservative(const MTL_GRAPHICS_PIPELINE_DESC *pDesc) {
  if (!pDesc->ForcedSamples)
    return {};
  auto &ps = pDesc->PixelShader->reflection().PixelShader;
  return {
      true, pDesc->InputPrimitive == microsoft::D3D10_SB_PRIMITIVE_POINT || !ps.VertexValues, bool(ps.Barycentrics),
      ps.FlatInputs, ps.NoPerspectiveInputs
  };
}

class MTLCompiledGeometryPipelineImpl
    : public MTLCompiledGeometryPipeline {
public:
  MTLCompiledGeometryPipelineImpl(MTLD3D11Device *pDevice,
                              const MTL_GRAPHICS_PIPELINE_DESC *pDesc)
      : targets(
            pDesc, pDesc->RasterizationEnabled && !pDesc->PixelShader,
            [pDesc](ShaderVariantPixel &variant) {
              variant.forced_samples = pDesc->ForcedSamples;
              variant.forced_hull = Conservative(pDesc).hull;
              variant.diamond_lines = pDesc->DiamondLines;
              variant.depth_bias = pDesc->DepthBias;
            }
        ),
        device_(pDevice), RasterizationEnabled(pDesc->RasterizationEnabled) {
    // the mesh stage is the geometry shader's, or for stream output alone a variant of the vertex shader, whose
    // primitives are then the topology's
    static_assert(
        WMTPrimitiveTopologyClassPoint == (int)microsoft::D3D10_SB_PRIMITIVE_POINT &&
        WMTPrimitiveTopologyClassLine == (int)microsoft::D3D10_SB_PRIMITIVE_LINE &&
        WMTPrimitiveTopologyClassTriangle == (int)microsoft::D3D10_SB_PRIMITIVE_TRIANGLE
    );
    auto owner = pDesc->GeometryShader ? pDesc->GeometryShader : pDesc->VertexShader;
    auto conservative = Conservative(pDesc);
    GeometryInstances = pDesc->GeometryShader ? pDesc->GeometryShader->reflection().GeometryShader.InstanceCount : 1;
    MeshInstances = pDesc->GeometryShader ? GeometryInstances : pDesc->PassThrough;
    // a geometry shader's invocations share mesh threadgroups where its pipeline rasterizes them as they are
    MeshInvocations = pDesc->GeometryShader ? SM50GeometryMeshInvocations(
                                                  pDesc->GeometryShader->reflection().GeometryShader.MeshInvocations,
                                                  pDesc->DiamondLines || pDesc->DepthBias, pDesc->SOLayout != nullptr
                                              )
                      : conservative.hull ? SM50_CONSERVATIVE_HULL_POINTS
                                          : 1;
    RasterizationEnabled = RasterizationEnabled && (pDesc->GeometryShader || pDesc->PassThrough);
    for (bool counting : {false, true}) {
      if (counting && !pDesc->SOLayout)
        break;
      // the counting pass draws nothing
      ShaderVariantStreamOutput so{
          pDesc->SOLayout,
          counting,
          pDesc->InputPrimitive,
          pDesc->PassThrough && !counting,
          pDesc->QuadLines && !counting,
          pDesc->DiamondLines && !counting,
          pDesc->DepthBias && !counting
      };
      VertexShader[counting] = pDesc->VertexShader->get_shader(ShaderVariantGeometryVertex{
          pDesc->InputLayout, pDesc->GeometryShader, pDesc->IndexBufferFormat, pDesc->GSStripTopology, so});
      GeometryShader[counting] =
          owner->get_shader(ShaderVariantGeometry{
          pDesc->VertexShader, pDesc->GSStripTopology, so, pDesc->PipelineStatistics, pDesc->ClipDistances != 0,
          counting ? ShaderVariantConservative{} : conservative});
    }

  }

  void GetPipeline(MTL_COMPILED_GRAPHICS_PIPELINE *pPipeline, bool statistics) final {
    if (statistics && (description->PixelShader || description->GeometryShader) && !description->PipelineStatistics) {
      auto desc = *description;
      desc.PipelineStatistics = true;
      MTLCompiledGeometryPipeline *pipeline;
      device_->CreateGeometryPipeline(&desc, &pipeline);
      return pipeline->GetPipeline(pPipeline);
    }
    wait_while(ready_, false, std::memory_order_acquire);
    *pPipeline = {state_mesh_[0], state_mesh_[1], GeometryInstances, MeshInstances, MeshInvocations};
  }

  ThreadpoolWork *RunThreadpoolWork() {

    WMT::Reference<WMT::Error> err;
    MTL_COMPILED_SHADER vs[2] = {}, gs[2] = {}, ps;

    for (int counting = 0; counting < 2 && VertexShader[counting]; counting++) {
      if (!VertexShader[counting]->GetShader(&vs[counting])) {
        return VertexShader[counting];
      }
      if (!vs[counting].Function) {
        ERR("Failed to create mesh PSO: Invalid vertex shader.");
        return this;
      }
      if (!GeometryShader[counting]->GetShader(&gs[counting])) {
        return GeometryShader[counting];
      }
      if (!gs[counting].Function) {
        ERR("Failed to create mesh PSO: Invalid geometry shader.");
        return this;
      }
    }
    if (targets.PixelShader) {
      if (!targets.PixelShader->GetShader(&ps)) {
        return targets.PixelShader;
      }
      if (!ps.Function) {
        ERR("Failed to create mesh PSO: Invalid pixel shader.");
        return this;
      }
    }

    WMTMeshRenderPipelineInfo info;
    WMT::InitializeMeshRenderPipelineInfo(info);

    info.object_function = vs[0].Function;
    info.mesh_function = gs[0].Function;
    info.payload_memory_length = SM50GeometryPayloadSize(description->VertexShader->reflection().NumOutputElement);

    info.immutable_object_buffers = (1 << 16)  | (1 << 21) | (1 << 29) | (1 << 30);
    info.immutable_mesh_buffers = (1 << 29) | (1 << 30);
    info.immutable_fragment_buffers = (1 << 29) | (1 << 30);

    if (targets.PixelShader && RasterizationEnabled) {
      info.fragment_function = ps.Function;
    }
    info.rasterization_enabled = RasterizationEnabled;

    targets.Fill(info);

    state_mesh_[0] = device_->GetMTLDevice().newRenderPipelineState(info, err);

    if (state_mesh_[0] == nullptr) {
      ERR("Failed to create mesh PSO: ", err.description().getUTF8String());
      return this;
    }
    if (vs[1].Function) {
      // stream output's counting pass draws nothing
      info.object_function = vs[1].Function;
      info.mesh_function = gs[1].Function;
      info.fragment_function = {};
      info.rasterization_enabled = false;
      state_mesh_[1] = device_->GetMTLDevice().newRenderPipelineState(info, err);
      if (state_mesh_[1] == nullptr)
        ERR("Failed to create mesh PSO: ", err.description().getUTF8String());
    }
    return this;
  }

  bool GetIsDone() { return ready_; }

  void SetIsDone(bool state) {
    ready_.store(state);
    ready_.notify_all();
  }

private:
  PipelineTargets targets;
  MTLD3D11Device *device_;
  std::atomic_bool ready_;
  // the pipeline, and with stream output [1] its counting pass
  WMT::Reference<WMT::RenderPipelineState> state_mesh_[2];
  bool RasterizationEnabled;
  uint32_t GeometryInstances;
  uint32_t MeshInstances;
  uint32_t MeshInvocations;

  CompiledShader *VertexShader[2] = {};
  CompiledShader *GeometryShader[2] = {};
};

std::unique_ptr<MTLCompiledGeometryPipeline>
CreateGeometryPipeline(MTLD3D11Device *pDevice,
                       MTL_GRAPHICS_PIPELINE_DESC *pDesc) {
  return std::make_unique<MTLCompiledGeometryPipelineImpl>(pDevice, pDesc);
}

} // namespace mullion