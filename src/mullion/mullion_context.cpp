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

#include "mullion_context.hpp"
#include "Metal.hpp"
#include "mullion_command_queue.hpp"
#include "mullion_deptrack.hpp"
#include "mullion_format.hpp"
#include "mullion_query.hpp"
#include "mullion_tessellation_templates.hpp"
#include "mullion_presenter.hpp"
#include "wsi_platform.hpp"
#include <bit>
#include <cstdint>
#include <cfloat>
#include <cmath>

namespace mullion {

ArgumentEncodingContext::ArgumentEncodingContext(CommandQueue &queue, WMT::Device device, InternalCommandLibrary &lib) :
    device_(device),
    queue_(queue),
    lib(lib),
    emulated_cmd(device, lib, *this),
    clear_rt_cmd(lib, *this),
    blit_depth_stencil_cmd(device, lib, *this),
    clear_uav_cmd(device, *this),
    mv_scale_cmd(device, lib, *this),
    tile_barrier_cmd(device, lib, *this),
    timestamp_state_(device) {
  // Metal feature set tables, "Maximum visibility query offset": 256 KB from Apple7, 65,528 B before it
  visibility_result_size_ = device.supportsFamily(WMTGPUFamilyApple7) ? 256 * 1024 : 65528 + sizeof(uint64_t);
  // the sampler of a slot that has none: "Any sampler may be set to NULL; this invokes the default state"
  // (ID3D11DeviceContext::PSSetSamplers): linear in all three, clamped, every mip, a white border
  dummy_sampler_info_.support_argument_buffers = true;
  dummy_sampler_info_.border_color = WMTSamplerBorderColorOpaqueWhite;
  dummy_sampler_info_.compare_function = WMTCompareFunctionNever;
  dummy_sampler_info_.normalized_coords = true;
  dummy_sampler_info_.r_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.s_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.t_address_mode = WMTSamplerAddressModeClampToEdge;
  dummy_sampler_info_.min_filter = WMTSamplerMinMagFilterLinear;
  dummy_sampler_info_.mag_filter = WMTSamplerMinMagFilterLinear;
  dummy_sampler_info_.mip_filter = WMTSamplerMipFilterLinear;
  dummy_sampler_info_.lod_min_clamp = 0.0f;
  dummy_sampler_info_.lod_max_clamp = FLT_MAX;
  dummy_sampler_info_.max_anisotroy = 1;
  dummy_sampler_info_.lod_average = false;
  dummy_sampler_info_.reduction_mode = WMTSamplerReductionModeWeightedAverage;
  dummy_sampler_ = device.newSamplerState(dummy_sampler_info_);
  dummy_cbuffer_host_ = wsi::aligned_malloc(65536, MULLION_PAGE_SIZE);
  dummy_cbuffer_info_.length = 65536;
  dummy_cbuffer_info_.memory.set(dummy_cbuffer_host_);
  dummy_cbuffer_info_.options = WMTResourceOptionCPUCacheModeWriteCombined | WMTResourceStorageModeShared |
                                WMTResourceHazardTrackingModeUntracked;
  dummy_cbuffer_ = device.newBuffer(dummy_cbuffer_info_);
  std::memset(dummy_cbuffer_info_.memory.get(), 0, 65536);
  so_statistics_ = new Buffer(sizeof(uint64_t) * 2 * kStreamOutputSlots, device);
  so_statistics_->rename(so_statistics_->allocate({}));
  // the scratch area is made at the first indirect draw with stream output, this size until a draw needs more
  so_scratch_budget_ = kStagingBlockSize;
  so_scratch_overflow_host_ = (uint64_t *)wsi::aligned_malloc(MULLION_PAGE_SIZE, MULLION_PAGE_SIZE);
  *so_scratch_overflow_host_ = 0;
  WMTBufferInfo overflow_info{};
  overflow_info.length = MULLION_PAGE_SIZE;
  overflow_info.memory.set(so_scratch_overflow_host_);
  overflow_info.options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
  so_scratch_overflow_ = device.newBuffer(overflow_info);
  so_scratch_overflow_va_ = overflow_info.gpu_address;
  cpu_buffer_chunks_.emplace_back();
  barrier_event_ = device_.newEvent();
  for (unsigned i = 0; i < kParityLane; i++) {
    fence_pool_[i] = device.newFence();
  }
};

ArgumentEncodingContext::~ArgumentEncodingContext() {
  wsi::aligned_free(dummy_cbuffer_host_);
  wsi::aligned_free(so_scratch_overflow_host_);
};

template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Ordinary>(uint32_t slot_mask, uint64_t argument_buffer_offset);
template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Tessellation>(uint32_t slot_mask, uint64_t argument_buffer_offset);
template void ArgumentEncodingContext::encodeVertexBuffers<PipelineKind::Geometry>(uint32_t slot_mask, uint64_t argument_buffer_offset);

template <PipelineKind kind>
void
ArgumentEncodingContext::encodeVertexBuffers(uint32_t slot_mask, uint64_t offset) {
  struct VERTEX_BUFFER_ENTRY {
    uint64_t buffer_handle;
    uint32_t stride;
    uint32_t length;
  };
  uint32_t max_slot = 32 - __builtin_clz(slot_mask);

  VERTEX_BUFFER_ENTRY *entries = getMappedArgumentBuffer<VERTEX_BUFFER_ENTRY>(offset);

  for (unsigned slot = 0, index = 0; slot < max_slot; slot++) {
    if (!(slot_mask & (1 << slot)))
      continue;
    auto &state = vbuf_[slot];
    auto &buffer = state.buffer;
    if (!buffer.ptr()) {
      entries[index].buffer_handle = 0;
      entries[index].stride = 0;
      entries[index++].length = 0;
      continue;
    }
    auto valid_length = buffer->length() > state.offset ? buffer->length() - state.offset : 0;
    auto [buffer_alloc, buffer_offset] =
        access<PipelineStage::Vertex>(buffer, state.offset, valid_length, ResourceAccess::Read);
    entries[index].buffer_handle = buffer_alloc->gpuAddress() + buffer_offset + state.offset;
    entries[index].stride = state.stride;
    entries[index++].length = valid_length;
    // FIXME: did we intended to use the whole buffer?
    makeResident<PipelineStage::Vertex, kind>(buffer.ptr());
  };
  {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
    if constexpr (kind == PipelineKind::Geometry || kind == PipelineKind::Tessellation)
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    else
      cmd.type = WMTRenderCommandSetVertexBufferOffset;
  }
}
uint64_t
ArgumentEncodingContext::indirectGeometryBound(uint32_t invocations) {
  auto bound = indirect_geometry_bound.load(std::memory_order_relaxed);
  if (invocations) {
    // the per-invocation counts alone bound how many object threadgroups the scratch can hold
    auto per_group = SM50StreamOutputScratch(1, invocations) - SM50StreamOutputScratch(1, 0);
    bound = std::max(bound, std::max(so_scratch_budget_, *so_scratch_overflow_host_) / per_group);
  }
  return bound;
}

void
ArgumentEncodingContext::encodeTessellationTemplates() {
  if (!tessellation_templates_) {
    auto &words = TessellationTemplates();
    WMTBufferInfo info{words.size() * sizeof(uint32_t), WMTResourceStorageModeShared};
    if (!(tessellation_templates_ = device_.newBuffer(info)))
      return;
    memcpy(info.memory.get(), words.data(), info.length);
  }
  auto encoder = currentEncoder();
  if (tessellation_templates_encoder_ == encoder->id)
    return;
  tessellation_templates_encoder_ = encoder->id;
  auto &use = encodeRenderCommand<wmtcmd_render_useresource>();
  use.type = WMTRenderCommandUseResource;
  use.resource = tessellation_templates_;
  use.usage = WMTResourceUsageRead;
  use.stages = WMTRenderStages(WMTRenderStageObject | WMTRenderStageMesh);
  for (auto type : {WMTRenderCommandSetObjectBuffer, WMTRenderCommandSetMeshBuffer}) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbuffer>();
    cmd.type = type;
    cmd.buffer = tessellation_templates_;
    cmd.offset = 0;
    cmd.index = SM50_BINDING_INDEX_TESSELLATION_TEMPLATES;
  }
}

std::pair<uint64_t, uint64_t>
ArgumentEncodingContext::encodeStreamOutputTargets(
    uint32_t warps, uint32_t instances, uint32_t invocations, uint32_t workloads
) {
  // the scratch area (SM50_STREAM_OUTPUT_TARGETS). an indirect draw's (no `warps`) is the GS dispatch marshal's to give.
  // a tessellated draw's counts are written before they are read
  uint64_t groups = uint64_t(warps) * instances;
  size_t scratch_bytes = !warps      ? 0
                         : workloads ? SM50StreamOutputTessellationScratch(groups, workloads, invocations)
                                     : SM50StreamOutputScratch(groups, invocations);
  auto [mapped, buffer, offset, address] =
      queue_.AllocateAddressedArgumentBuffer(seq_id_, sizeof(SM50_STREAM_OUTPUT_TARGETS) + scratch_bytes);
  auto targets = new (mapped) SM50_STREAM_OUTPUT_TARGETS{};
  memset(targets + 1, 0, warps && workloads ? SM50StreamOutputTessellationZeroed(groups, workloads) : scratch_bytes);
  targets->scratch = warps ? address + sizeof(*targets) : 0;
  auto encoder = currentRenderEncoder();
  // an indirect draw's scratch is in the context's area, which the encoder's first such draw grows by what an earlier
  // one lacked. the encoder writes it all, so encoders using it run one after another
  if (!warps && !encoder->so_scratch) {
    if (uint64_t lacked = *so_scratch_overflow_host_) {
      *so_scratch_overflow_host_ = 0;
      if (lacked > so_scratch_budget_) {
        while (so_scratch_budget_ < lacked)
          so_scratch_budget_ *= 2;
        so_scratch_ = nullptr;
        ERR("stream output from an indirect draw needed ", lacked, " bytes of scratch, more than it had: the draw "
            "was not run, and the scratch grows to ", so_scratch_budget_);
      }
    }
    if (!so_scratch_) {
      so_scratch_ = new Buffer(so_scratch_budget_, device_);
      so_scratch_->rename(so_scratch_->allocate(BufferAllocationFlag::GpuPrivate));
    }
    auto [area, area_offset] = access<PipelineStage::Vertex>(so_scratch_, 0, so_scratch_->length(), ResourceAccess::ReadWrite);
    access<PipelineStage::Geometry>(so_scratch_, 0, so_scratch_->length(), ResourceAccess::ReadWrite);
    makeResident<PipelineStage::Vertex, PipelineKind::Geometry>(so_scratch_.ptr(), true, true);
    makeResident<PipelineStage::Geometry, PipelineKind::Geometry>(so_scratch_.ptr(), true, true);
    encoder->so_scratch = area->buffer();
    encoder->so_scratch_va = area->gpuAddress() + area_offset;
    encoder->so_scratch_size = so_scratch_->length();
  }
  targets->warps = warps;
  targets->instances = instances;
  for (unsigned slot = 0; slot < kStreamOutputSlots; slot++) {
    auto &[target, filled] = so_[slot];
    if (!target.ptr())
      continue;
    auto [allocation, suboffset] = access<PipelineStage::Vertex>(target, 0, target->length(), ResourceAccess::Write);
    access<PipelineStage::Geometry>(target, 0, target->length(), ResourceAccess::Write);
    targets->address[slot] = allocation->gpuAddress() + suboffset;
    targets->size[slot] = target->length();
    auto [counter, counter_offset] = access<PipelineStage::Geometry>(filled, target);
    targets->filled[slot] = counter->gpuAddress() + counter_offset;
    makeResident<PipelineStage::Vertex, PipelineKind::Geometry>(target.ptr(), true, true);
    makeResident<PipelineStage::Geometry, PipelineKind::Geometry>(target.ptr(), true, true);
    makeResident<PipelineStage::Vertex, PipelineKind::Geometry>(filled.ptr());
    makeResident<PipelineStage::Geometry, PipelineKind::Geometry>(filled.ptr());
  }
  auto [statistics, statistics_offset] =
      access<PipelineStage::Vertex>(so_statistics_, 0, so_statistics_->length(), ResourceAccess::Write);
  access<PipelineStage::Geometry>(so_statistics_, 0, so_statistics_->length(), ResourceAccess::Write);
  for (unsigned stream = 0; stream < kStreamOutputSlots; stream++)
    targets->statistics[stream] = statistics->gpuAddress() + statistics_offset + sizeof(uint64_t) * 2 * stream;
  makeResident<PipelineStage::Vertex, PipelineKind::Geometry>(so_statistics_.ptr(), true, true);
  makeResident<PipelineStage::Geometry, PipelineKind::Geometry>(so_statistics_.ptr(), true, true);
  encoder->so_targets = buffer;
  return {offset, address};
}

template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Hull, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Domain, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Geometry, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Compute, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Vertex, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Geometry, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeConstantBuffers<PipelineStage::Pixel, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
    uint64_t argument_buffer_offset
);

template <PipelineStage stage, PipelineKind kind>
void
ArgumentEncodingContext::encodeConstantBuffers(const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT * constant_buffers, uint64_t offset) {
  uint64_t *encoded_buffer = getMappedArgumentBuffer<uint64_t, stage == PipelineStage::Compute>(offset);

  for (unsigned i = 0; i < reflection->NumConstantBuffers; i++) {
    auto &arg = constant_buffers[i];
    auto slot = 14 * unsigned(stage) + arg.SM50BindingSlot;
    switch (arg.Type) {
    case SM50BindingType::ConstantBuffer: {
      auto &cbuf = cbuf_[slot];
      // the shader reads rows below the size beside the pointer, and 0 past it (D3D11.3 7.5): a slot without a
      // buffer has none, and a buffer has those of its bound constants that lie in it (5.3.4.3)
      if (!cbuf.buffer.ptr()) {
        encoded_buffer[arg.StructurePtrOffset] = dummy_cbuffer_info_.gpu_address;
        encoded_buffer[arg.StructurePtrOffset + 1] = 0;
        makeResident<stage, kind>(dummy_cbuffer_, GetResidencyMask<kind>(stage, true, false));
        continue;
      }
      auto argbuf = cbuf.buffer;
      auto valid_length = argbuf->length() > cbuf.offset ? argbuf->length() - cbuf.offset : 0;
      auto [argbuf_alloc, argbuf_offset] = access<stage>(argbuf, cbuf.offset, valid_length, ResourceAccess::Read);
      encoded_buffer[arg.StructurePtrOffset] = argbuf_alloc->gpuAddress() + argbuf_offset + cbuf.offset;
      encoded_buffer[arg.StructurePtrOffset + 1] = std::min<uint64_t>(cbuf.length, valid_length);
      makeResident<stage, kind>(argbuf.ptr());
      break;
    }
    default:
      MULLION_UNREACHABLE
    }
  }

  if constexpr (stage == PipelineStage::Compute) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_setbufferoffset>();
    cmd.type = WMTComputeCommandSetBufferOffset;
    cmd.offset = getFinalArgumentBufferOffset<true>(offset);
    cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
  } else {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
    if constexpr (stage == PipelineStage::Vertex) {
      if constexpr (kind == PipelineKind::Geometry)
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
      else if constexpr (kind == PipelineKind::Tessellation) {
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
        cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER2;
      } else
        cmd.type = WMTRenderCommandSetVertexBufferOffset;
    } else if constexpr (stage == PipelineStage::Pixel) {
      cmd.type = WMTRenderCommandSetFragmentBufferOffset;
    } else if constexpr (stage == PipelineStage::Hull) {
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    } else if constexpr (stage == PipelineStage::Domain) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else if constexpr (stage == PipelineStage::Geometry) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
      // after a tessellator the mesh stage is the domain shader's as well, on the first bindings
      if constexpr (kind == PipelineKind::Tessellation)
        cmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER2;
    } else {
      assert(0 && "Not implemented or unreachable");
    }
  }
};

template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Hull, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Domain, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Geometry, PipelineKind::Tessellation>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Compute, PipelineKind::Ordinary>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Vertex, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Geometry, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);
template void ArgumentEncodingContext::encodeShaderResources<PipelineStage::Pixel, PipelineKind::Geometry>(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t argument_buffer_offset
);

inline uint64_t
TextureMetadata(uint32_t array_length, float min_lod) {
  return ((uint64_t)array_length << 32) | (uint64_t)std::bit_cast<uint32_t>(min_lod);
}

template <PipelineStage stage, PipelineKind kind>
void
ArgumentEncodingContext::encodeShaderResources(
    const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments, uint64_t offset
) {

  auto BindingCount = reflection->NumArguments;
  uint64_t *encoded_buffer = getMappedArgumentBuffer<uint64_t, stage == PipelineStage::Compute>(offset);
  // an unbound texture's stand-in, of the type the argument names (InternalCommandLibrary::UnboundTexture)
  auto unbound = [&](const MTL_SM50_SHADER_ARGUMENT &arg, bool write) {
    auto stand_in = lib.UnboundTexture(
        WMTTextureType((arg.Flags >> MTL_SM50_SHADER_ARGUMENT_TEXTURE_TYPE_SHIFT) & 0xf),
        SM50_SAMPLE_TYPE((arg.Flags >> MTL_SM50_SHADER_ARGUMENT_SAMPLE_TYPE_SHIFT) & 0x3), write
    );
    makeResident<stage, kind>(stand_in.texture, GetResidencyMask<kind>(stage, true, write));
    if (stand_in.backing)
      makeResident<stage, kind>(stand_in.backing, GetResidencyMask<kind>(stage, true, write));
    encoded_buffer[arg.StructurePtrOffset] = stand_in.id;
    encoded_buffer[arg.StructurePtrOffset + 1] = SM50_TEXTURE_METADATA_UNBOUND;
  };
  auto &UAVBindingSet = stage == PipelineStage::Compute ? cs_uav_ : om_uav_;

  for (unsigned i = 0; i < BindingCount; i++) {
    auto &arg = arguments[i];
    switch (arg.Type) {
    case SM50BindingType::ConstantBuffer: {
      MULLION_UNREACHABLE
    }
    case SM50BindingType::Sampler: {
      auto slot = 16 * unsigned(stage) + arg.SM50BindingSlot;
      auto &sampler = sampler_[slot].sampler;
      if (!sampler) {
        encoded_buffer[arg.StructurePtrOffset] = dummy_sampler_info_.gpu_resource_id;
        encoded_buffer[arg.StructurePtrOffset + 1] = dummy_sampler_info_.gpu_resource_id;
        encoded_buffer[arg.StructurePtrOffset + 2] = (uint64_t)std::bit_cast<uint32_t>(0.0f);
        break;
      }
      encoded_buffer[arg.StructurePtrOffset] = sampler->sampler_state_handle;
      encoded_buffer[arg.StructurePtrOffset + 1] = sampler->sampler_state_cube_handle;
      encoded_buffer[arg.StructurePtrOffset + 2] = sampler->metadata;
      break;
    }
    case SM50BindingType::SRV: {
      auto slot = 128 * unsigned(stage) + arg.SM50BindingSlot;
      auto &srv = resview_[slot];

      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_BUFFER) {
        if (srv.buffer.ptr()) {
          auto [srv_alloc, offset] = access<stage>(srv.buffer, srv.slice.byteOffset, srv.slice.byteLength, ResourceAccess::Read);
          encoded_buffer[arg.StructurePtrOffset] = srv_alloc->gpuAddress() + offset + srv.slice.byteOffset;
          encoded_buffer[arg.StructurePtrOffset + 1] = srv.slice.byteLength;
          makeResident<stage, kind>(srv.buffer.ptr());
        } else {
          // a load from a slot without a buffer reads the zeros of a slot without a constant buffer, and drops them
          encoded_buffer[arg.StructurePtrOffset] = dummy_cbuffer_info_.gpu_address;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
          makeResident<stage, kind>(dummy_cbuffer_, GetResidencyMask<kind>(stage, true, false));
        }
      } else if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE) {
        if (srv.buffer.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET);
          auto [view, first] = accessView<stage>(srv.buffer, srv.viewId, ResourceAccess::Read, srv.slice.firstElement);
          encoded_buffer[arg.StructurePtrOffset] = view.gpu_resource_id;
          encoded_buffer[arg.StructurePtrOffset + 1] = ((uint64_t)srv.slice.elementCount << 32) | first;
          makeResident<stage, kind>(view);
        } else if (srv.texture.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP);
          auto viewIdChecked = srv.texture->checkViewUseArray(srv.viewId, arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY);
          // the resource's clamp, counted from the view's first level. a clamp past the view's last level leaves it
          // none, and a fetch gives what no texture gives (D3D11.3 5.8.5)
          TextureViewKey key(viewIdChecked);
          float clamp = srv.texture->minLOD - key.mip_start;
          if (clamp > key.mip_end - key.mip_start - 1) {
            unbound(arg, false);
          } else {
            encoded_buffer[arg.StructurePtrOffset] =
                access<stage>(srv.texture, viewIdChecked, ResourceAccess::Read).gpuResourceID;
            encoded_buffer[arg.StructurePtrOffset + 1] =
                TextureMetadata(srv.texture->arrayLength(viewIdChecked), std::max(0.0f, clamp));
            if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_MULTISAMPLE)
              encoded_buffer[arg.StructurePtrOffset + 1] =
                  TextureMetadata(srv.texture->arrayLength(viewIdChecked), 0) |
                  (srv.texture->sampleCount() == 1 ? SM50_TEXTURE_MULTISAMPLE_METADATA_SINGLE : 0) |
                  (srv.texture->centered ? SM50_TEXTURE_MULTISAMPLE_METADATA_CENTERED : 0) |
                  (srv.texture->paired ? SM50_TEXTURE_MULTISAMPLE_METADATA_PAIRED : 0);
            makeResident<stage, kind>(srv.texture.ptr(), viewIdChecked);
          }
        } else {
          unbound(arg, false);
        }
      }
      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER) {
        assert(0 && "srv can not have counter associated");
      }
      break;
    }
    case SM50BindingType::UAV: {
      auto &uav = UAVBindingSet[arg.SM50BindingSlot];
      bool read = (arg.Flags >> 10) & 1, write = (arg.Flags >> 10) & 2;
      // a counter-only UAV still has a read-only buffer pointer in the argument table.
      read |= !write;
      int access_flags =  ((arg.Flags >> 10) & 3) | ResourceAccess::UAV;
      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER)
        access_flags |= ResourceAccess::ReadWrite;

      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_BUFFER) {
        if (uav.buffer.ptr()) {
          auto [uav_alloc, offset] = access<stage>(uav.buffer, uav.slice.byteOffset, uav.slice.byteLength, access_flags);
          encoded_buffer[arg.StructurePtrOffset] = uav_alloc->gpuAddress() + offset + uav.slice.byteOffset;
          encoded_buffer[arg.StructurePtrOffset + 1] = uav.slice.byteLength;
          makeResident<stage, kind>(uav.buffer.ptr(), read, write);
        } else {
          // its size of 0 drops every store and atomic, so the zeros stay
          encoded_buffer[arg.StructurePtrOffset] = dummy_cbuffer_info_.gpu_address;
          encoded_buffer[arg.StructurePtrOffset + 1] = 0;
          makeResident<stage, kind>(dummy_cbuffer_, GetResidencyMask<kind>(stage, true, false));
        }
      } else if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE) {
        if (uav.buffer.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET);
          auto [view, first] = accessView<stage>(uav.buffer, uav.viewId, access_flags, uav.slice.firstElement);
          encoded_buffer[arg.StructurePtrOffset] = view.gpu_resource_id;
          encoded_buffer[arg.StructurePtrOffset + 1] = ((uint64_t)uav.slice.elementCount << 32) | first;
          makeResident<stage, kind>(view, read, write);
        } else if (uav.texture.ptr()) {
          assert(arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP);
          auto viewIdChecked = uav.texture->checkViewUseArray(uav.viewId, arg.Flags & MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY);
          encoded_buffer[arg.StructurePtrOffset] = access<stage>(uav.texture, viewIdChecked, access_flags).gpuResourceID;
          encoded_buffer[arg.StructurePtrOffset + 1] =
              uav.w_range ? uav.w_range : TextureMetadata(uav.texture->arrayLength(viewIdChecked), 0);
          makeResident<stage, kind>(uav.texture.ptr(), viewIdChecked, read, write);
        } else {
          unbound(arg, true);
        }
      }
      if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER) {
        if (uav.counter) {
          auto [counter_alloc, offset] = access<stage>(uav.counter);
          encoded_buffer[arg.StructurePtrOffset + 2] = counter_alloc->gpuAddress() + offset;
          makeResident<stage, kind>(uav.counter.ptr());
        } else {
          /*
           * potentially cause gpu pagefault, even providing a dummy buffer doesn't improve since the returned
           * counter value is likely to be used as an index to another read/write operation.
           */
          encoded_buffer[arg.StructurePtrOffset + 2] = 0;
        }
      }
      break;
    }
    }
  }

  if constexpr (stage == PipelineStage::Compute) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_setbufferoffset>();
    cmd.type = WMTComputeCommandSetBufferOffset;
    cmd.offset = getFinalArgumentBufferOffset<true>(offset);
    cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
  } else {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setbufferoffset>();
    cmd.offset = getFinalArgumentBufferOffset(offset);
    cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
    if constexpr (stage == PipelineStage::Vertex) {
      if constexpr (kind == PipelineKind::Geometry)
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
      else if constexpr (kind == PipelineKind::Tessellation) {
        cmd.type = WMTRenderCommandSetObjectBufferOffset;
        cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE2;
      } else
        cmd.type = WMTRenderCommandSetVertexBufferOffset;
    } else if constexpr (stage == PipelineStage::Pixel) {
      cmd.type = WMTRenderCommandSetFragmentBufferOffset;
    } else if constexpr (stage == PipelineStage::Hull) {
      cmd.type = WMTRenderCommandSetObjectBufferOffset;
    } else if constexpr (stage == PipelineStage::Domain) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
    } else if constexpr (stage == PipelineStage::Geometry) {
      cmd.type = WMTRenderCommandSetMeshBufferOffset;
      if constexpr (kind == PipelineKind::Tessellation)
        cmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE2;
    } else {
      assert(0 && "Not implemented or unreachable");
    }
  }
}

CounterAllocation *
ArgumentEncodingContext::getCounterAllocation(Rc<Counter> const &counter) {
  return queue_.counter_pool.getCurrentAllocation(counter);
}

void
ArgumentEncodingContext::retainAllocation(Allocation* allocation) {
  if (allocation->checkRetained(seq_id_))
    return;
  queue_.Retain(seq_id_, allocation);
}

void
ArgumentEncodingContext::clearColor(
    Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned depthPlane, WMTClearColor color
) {
  assert(!encoder_current);
  auto encoder_info = allocate<ClearEncoderData>();
  encoder_info->type = EncoderType::Clear;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->clear_dsv = 0;
  encoder_info->color = color;
  encoder_info->depth_plane = depthPlane;
  encoder_info->format = texture->pixelFormat(viewId);
  SanitizeRTVClearColor(encoder_info->format, encoder_info->color);
  encoder_info->array_length = arrayLength;
  encoder_info->width = texture->width();
  encoder_info->height = texture->height();
  encoder_current = encoder_info;

  encoder_info->attachment = access(texture, viewId, ResourceAccess::Write);

  currentFrameStatistics().clear_pass_count++;

  endPass();
  if (texture->render_buffer)
    copyBufferRenderTarget(texture, false);
}

void
ArgumentEncodingContext::copyBufferRenderTarget(const Rc<Texture> &texture, bool load) {
  startBlitPass();
  UINT bytes = texture->width() * MTLGetTexelSize(texture->pixelFormat());
  auto [buffer, offset] = access(texture->render_buffer, texture->render_buffer_offset, bytes,
                                load ? ResourceAccess::Read : ResourceAccess::Write);
  auto image = access(texture, 0, 0, load ? ResourceAccess::Write : ResourceAccess::Read);
  if (load) {
    auto &cmd = encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
    cmd.type = WMTBlitCommandCopyFromBufferToTexture;
    cmd.src = buffer->buffer();
    cmd.src_offset = offset + texture->render_buffer_offset;
    cmd.bytes_per_row = bytes;
    cmd.bytes_per_image = bytes;
    cmd.size = {texture->width(), 1, 1};
    cmd.dst = image;
    cmd.slice = cmd.level = 0;
    cmd.origin = {};
  } else {
    auto &cmd = encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer>();
    cmd.type = WMTBlitCommandCopyFromTextureToBuffer;
    cmd.src = image;
    cmd.slice = cmd.level = 0;
    cmd.origin = {};
    cmd.size = {texture->width(), 1, 1};
    cmd.dst = buffer->buffer();
    cmd.offset = offset + texture->render_buffer_offset;
    cmd.bytes_per_row = bytes;
    cmd.bytes_per_image = bytes;
  }
  endPass();
}

void
ArgumentEncodingContext::clearDepthStencil(
    Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned flag, float depth, uint8_t stencil
) {
  assert(!encoder_current);
  if (texture->pixelFormat(viewId) == WMTPixelFormatDepth16Unorm) {
    auto code = std::lround(std::fmin(std::fmax(double(depth), 0.0), 1.0) * UINT16_MAX);
    // a Metal clear may truncate; an upper float keeps the rounded D16 code (D3D11.3 3.2.3.6).
    depth = std::nextafter(float(double(code) / UINT16_MAX), 1.0f);
  }
  auto encoder_info = allocate<ClearEncoderData>();
  encoder_info->type = EncoderType::Clear;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->clear_dsv = flag & DepthStencilPlanarFlags(texture->pixelFormat());
  encoder_info->depth_stencil = {depth, stencil};
  encoder_info->array_length = arrayLength;
  // the pass is as large as the view's level
  encoder_info->width = texture->width(viewId);
  encoder_info->height = texture->height(viewId);
  encoder_current = encoder_info;

  encoder_info->attachment = access(texture, viewId, ResourceAccess::Write);

  currentFrameStatistics().clear_pass_count++;
  
  endPass();
}

void
ArgumentEncodingContext::resolveTexture(
    Rc<Texture> &&src, TextureViewKey src_view, Rc<Texture> &&dst, TextureViewKey dst_view
) {
  assert(!encoder_current);
  auto encoder_info = allocate<ResolveEncoderData>();
  encoder_info->type = EncoderType::Resolve;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_current = encoder_info;

  encoder_info->src = access(src, src_view, ResourceAccess::Read);
  encoder_info->dst = access(dst, dst_view, ResourceAccess::Write);

  endPass();
};

void
ArgumentEncodingContext::present(
    Rc<Texture> &texture, TextureViewKey view, Rc<Presenter> &presenter, double after, Presenter::PresentState state
) {
  assert(!encoder_current);
  auto encoder_info = allocate<PresentData>();
  encoder_info->type = EncoderType::Present;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->presenter = presenter;
  encoder_info->after = after;
  encoder_info->state = std::move(state);

  encoder_current = encoder_info;
  encoder_info->backbuffer = access(texture, view, ResourceAccess::Read).texture;
  endPass();
}

void
ArgumentEncodingContext::upscale(
    Rc<Texture> &texture, TextureViewKey view, Rc<Texture> &upscaled, Rc<SpatialScaler> &scaler
) {
  assert(!encoder_current);
  auto encoder_info = allocate<SpatialUpscaleData>();
  encoder_info->type = EncoderType::SpatialUpscale;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->scaler = scaler;

  encoder_current = encoder_info;
  encoder_info->backbuffer = access(texture, view, ResourceAccess::Read).texture;
  encoder_info->upscaled = access(upscaled, upscaled->fullView, ResourceAccess::Write).texture;
  endPass();
}

void
ArgumentEncodingContext::upscaleTemporal(
    Rc<Texture> &input, Rc<Texture> &output, Rc<Texture> &depth, Rc<Texture> &motion_vector, TextureViewKey mvViewId,
    Rc<Texture> &exposure, Rc<TemporalScaler> &scaler, const WMTFXTemporalScalerProps &props
) {
  assert(!encoder_current);
  auto encoder_info = allocate<TemporalUpscaleData>();
  encoder_info->type = EncoderType::TemporalUpscale;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->scaler = scaler;
  encoder_info->props = props;

  encoder_current = encoder_info;
  encoder_info->input = access(input, input->fullView, ResourceAccess::Read).texture;
  encoder_info->depth = access(depth, depth->fullView, ResourceAccess::Read).texture;
  encoder_info->motion_vector = access(motion_vector, mvViewId, ResourceAccess::Read).texture;
  encoder_info->output = access(output, output->fullView, ResourceAccess::Write).texture;
  if (exposure) {
    encoder_info->exposure = access(exposure, exposure->fullView, ResourceAccess::Read).texture;
  }
  endPass();
}

void
ArgumentEncodingContext::signalEvent(uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<SignalEventData>();
  encoder_info->type = EncoderType::SignalEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = queue_.event;
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::signalEvent(WMT::Reference<WMT::Event> &&event, uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<SignalEventData>();
  encoder_info->type = EncoderType::SignalEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = std::move(event);
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::waitEvent(WMT::Reference<WMT::Event> &&event, uint64_t value) {
  assert(!encoder_current);
  auto encoder_info = allocate<WaitForEventData>();
  encoder_info->type = EncoderType::WaitForEvent;
  encoder_info->id = ~0ull;
  encoder_info->event = std::move(event);
  encoder_info->value = value;

  encoder_current = encoder_info;
  endPass();
}

RenderEncoderData *
ArgumentEncodingContext::startRenderPass(
    uint8_t dsv_planar_flags, uint8_t dsv_readonly_flags, uint8_t render_target_count, uint64_t encoder_argbuf_size
) {
  assert(!encoder_current);
  auto encoder_info = allocate<RenderEncoderData>();
  encoder_info->type = EncoderType::Render;
  encoder_info->encoder_id_vertex = nextEncoderId();
  encoder_info->fence_wait_vertex = {};
  encoder_info->fence_update_vertex = {encoder_info->encoder_id_vertex};
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTRenderCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  encoder_info->dsv_planar_flags = dsv_planar_flags;
  encoder_info->dsv_readonly_flags = dsv_readonly_flags;
  encoder_info->render_target_count = render_target_count;
  auto [gpu_buffer_contents, gpu_buffer_, offset] = queue_.AllocateArgumentBuffer(seq_id_, encoder_argbuf_size);
  encoder_info->allocated_argbuf = gpu_buffer_;
  encoder_info->allocated_argbuf_offset = offset;
  encoder_info->allocated_argbuf_mapping = gpu_buffer_contents;
  encoder_current = encoder_info;

  currentFrameStatistics().render_pass_count++;

  vro_state_.beginEncoder();

  return encoder_info;
}

EncoderData *
ArgumentEncodingContext::startComputePass(uint64_t encoder_argbuf_size) {
  assert(!encoder_current);
  auto encoder_info = allocate<ComputeEncoderData>();
  encoder_info->type = EncoderType::Compute;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTComputeCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  auto [gpu_buffer_contents, gpu_buffer_, offset] = queue_.AllocateArgumentBuffer(seq_id_, encoder_argbuf_size);
  encoder_info->allocated_argbuf = gpu_buffer_;
  encoder_info->allocated_argbuf_offset = offset;
  encoder_info->allocated_argbuf_mapping = gpu_buffer_contents;
  encoder_current = encoder_info;

  currentFrameStatistics().compute_pass_count++;

  return encoder_info;
}

EncoderData *
ArgumentEncodingContext::startBlitPass() {
  assert(!encoder_current);
  auto encoder_info = allocate<BlitEncoderData>();
  encoder_info->type = EncoderType::Blit;
  encoder_info->id = nextEncoderId();
  encoder_info->fence_wait = {};
  encoder_info->fence_update = {encoder_info->id};
  encoder_info->cmd_head.type = WMTBlitCommandNop;
  encoder_info->cmd_head.next.set(0);
  encoder_info->cmd_tail = (wmtcmd_base *)&encoder_info->cmd_head;
  encoder_current = encoder_info;

  currentFrameStatistics().blit_pass_count++;

  return encoder_info;
}

void
ArgumentEncodingContext::endPass() {
  assert(encoder_current);
  auto ended = encoder_current;
  encoder_last->next = encoder_current;
  encoder_last = encoder_current;

  if (encoder_current->id != ~0ull) {
    if (encoder_current->type == EncoderType::Render) {
      vro_state_.endEncoder();
      auto render_encoder = static_cast<RenderEncoderData *>(encoder_current);

      if (render_encoder->depth.attachment && !(render_encoder->dsv_readonly_flags & 1))
        access<PipelineStage::Pixel>(
            render_encoder->depth.attachment->allocation->descriptor, render_encoder->depth.attachment->key,
            ResourceAccess::Write
        );
      if (render_encoder->stencil.attachment && !(render_encoder->dsv_readonly_flags & 2))
        access<PipelineStage::Pixel>(
            render_encoder->stencil.attachment->allocation->descriptor, render_encoder->stencil.attachment->key,
            ResourceAccess::Write
        );

      render_encoder->fence_wait_vertex =
          fence_locality_.collectAndSimplifyWaits(render_encoder->fence_wait_vertex, render_encoder->encoder_id_vertex);
      encoder_current->fence_wait =
          fence_locality_.collectAndSimplifyWaits(encoder_current->fence_wait, encoder_last->id, true);
    } else {
      encoder_current->fence_wait =
          fence_locality_.collectAndSimplifyWaits(encoder_current->fence_wait, encoder_last->id);
    }
  }

  encoder_current = nullptr;
  encoder_count_++;
  if (ended->type == EncoderType::Render) {
    for (auto &color : static_cast<RenderEncoderData *>(ended)->colors) {
      if (!color.attachment)
        continue;
      auto texture = color.attachment->allocation->descriptor;
      if (texture->render_buffer)
        copyBufferRenderTarget(texture, false);
    }
  }
}

void
ArgumentEncodingContext::discardTexture(Texture *texture) {
  const TextureAllocation *allocation = texture->current();
  // a resolve just before, of the pass before it, joins that pass when the chunk is flushed
  // (checkEncoderRelation): it resolves without storing the samples then
  if (!encoder_current && encoder_last && encoder_last->type == EncoderType::Resolve) {
    auto resolve = static_cast<ResolveEncoderData *>(encoder_last);
    if (resolve->src && resolve->src->allocation == allocation)
      resolve->discards_src = true;
  }
  if (!encoder_current && encoder_last && encoder_last->type == EncoderType::Render) {
    auto pass = static_cast<RenderEncoderData *>(encoder_last);
    for (auto &color : pass->colors)
      if (color.attachment && color.attachment->allocation == allocation) {
        if (color.store_action == WMTStoreActionStore)
          color.store_action = WMTStoreActionDontCare;
        else if (color.store_action == WMTStoreActionStoreAndMultisampleResolve)
          color.store_action = WMTStoreActionMultisampleResolve;
      }
    if (pass->depth.attachment && pass->depth.attachment->allocation == allocation &&
        pass->depth.store_action == WMTStoreActionStore)
      pass->depth.store_action = WMTStoreActionDontCare;
    if (pass->stencil.attachment && pass->stencil.attachment->allocation == allocation &&
        pass->stencil.store_action == WMTStoreActionStore)
      pass->stencil.store_action = WMTStoreActionDontCare;
  }
  if (encoder_current) {
    discarded_.clear();
    return;
  }
  if (discard_last_ != encoder_last)
    discarded_.clear();
  discarded_.push_back(allocation);
  discard_last_ = encoder_last;
}

std::pair<WMT::Buffer, size_t>
ArgumentEncodingContext::allocateTempBuffer(size_t size, size_t alignment) {
  return queue_.AllocateTempBuffer(seq_id_, size, alignment);
};

AllocatedTempBufferSlice
ArgumentEncodingContext::allocateTempBuffer1(size_t size, size_t alignment) {
  return queue_.AllocateTempBuffer1(seq_id_, size, alignment);
};

void
ArgumentEncodingContext::beginVisibilityResultQuery(Rc<VisibilityResultQuery> &&query) {
  query->begin(seq_id_, vro_state_.getNextReadOffset());
  if (query->pipeline_statistics)
    pipeline_queries_.push_back(query);
  active_visibility_query_count_++;
  pending_queries_.push_back(std::move(query));
}
void
ArgumentEncodingContext::endVisibilityResultQuery(Rc<VisibilityResultQuery> &&query) {
  query->end(seq_id_, vro_state_.getNextReadOffset());
  if (query->pipeline_statistics)
    std::erase_if(pipeline_queries_, [&](auto &active) { return active.ptr() == query.ptr(); });
  assert(active_visibility_query_count_);
  active_visibility_query_count_--;
}
void
ArgumentEncodingContext::splitVisibilityResult() {
  vro_state_.getNextReadOffset();
}

void ArgumentEncodingContext::countPipelineStatistics(uint64_t vertices, uint64_t instances,
                                                      std::pair<uint32_t, uint32_t> topology, uint32_t index_stride,
                                                      uint64_t index_offset, uint32_t start, uint64_t arguments) {
  if (pipeline_queries_.empty())
    return;
  if (currentRenderEncoder()->statistics_separate_rasterization)
    return countPipelineStatistics({});
  auto [first, step] = topology;
  PipelineStatisticsDraw draw{};
  draw.vertices = vertices;
  draw.instances = instances;
  draw.first = first;
  draw.step = step;
  draw.primitives = !arguments && vertices >= first ? (vertices - first) / step + 1 : 0;
  draw.arguments = arguments;
  draw.index_stride = index_stride;
  draw.start = start + (index_stride ? index_offset / index_stride : 0);
  if (index_stride && first != step)
    draw.cut = index_stride == sizeof(uint32_t) ? UINT32_MAX : UINT16_MAX;
  countPipelineStatistics(draw);
}

static_assert(offsetof(PipelineStatisticsResult, pixels) == SM50_STATISTIC_PIXELS * sizeof(uint64_t) &&
              offsetof(PipelineStatisticsResult, gs_invocations) == SM50_STATISTIC_GS_INVOCATIONS * sizeof(uint64_t) &&
              offsetof(PipelineStatisticsResult, gs_primitives) == SM50_STATISTIC_GS_PRIMITIVES * sizeof(uint64_t) &&
              offsetof(PipelineStatisticsResult, rasterized) == SM50_STATISTIC_RASTERIZED * sizeof(uint64_t) &&
              offsetof(PipelineStatisticsResult, gs_inputs) == SM50_STATISTIC_GS_INPUTS * sizeof(uint64_t) &&
              sizeof(PipelineStatisticsResult) == SM50_STATISTIC_COUNT * sizeof(uint64_t));

void ArgumentEncodingContext::countPipelineStatistics(PipelineStatisticsDraw draw) {
  if (pipeline_queries_.empty())
    return;
  if (!statistics_page_ || statistics_offset_ + sizeof(PipelineStatisticsResult) > statistics_page_->length()) {
    statistics_page_ = new Buffer(MULLION_PAGE_SIZE, device_);
    Flags<BufferAllocationFlag> flags;
#ifdef __i386__
    flags.set(BufferAllocationFlag::CpuPlaced);
#endif
    statistics_page_->rename(statistics_page_->allocate(flags));
    statistics_offset_ = 0;
  }
  auto allocation = statistics_page_->current();
  retainAllocation(allocation);
  draw.result = allocation->gpuAddress() + statistics_offset_;
  for (auto &query : pipeline_queries_)
    query->statistics.emplace_back(statistics_page_, statistics_offset_);
  if (draw.first && draw.index_stride && ibuf_) {
    auto [indices, offset] = access<PipelineStage::Vertex>(ibuf_, 0, ibuf_->length(), ResourceAccess::Read);
    makeResident<PipelineStage::Vertex, PipelineKind::Ordinary>(ibuf_.ptr());
    draw.start -= offset / draw.index_stride;
    draw.indices = indices->gpuAddress() + offset;
    draw.index_bytes = ibuf_->length();
  }
  if (draw.cut)
    draw.threads = draw.step == 1 ? emulated_cmd.SIMDWidth() : 1;
  auto [mapped, buffer, offset] = queue_.AllocateArgumentBuffer(seq_id_, sizeof(draw));
  memcpy(mapped, &draw, sizeof(draw));
  resolveRenderPassBarrier();
  EncodePipelineStatisticsDraw(
      [&]<typename T>() -> T & { return encodeRenderCommand<T>(); }, lib.PipelineStatistics(),
      currentRenderEncoder()->last_pso, buffer, offset, allocation->buffer(), statistics_offset_,
      draw.cut ? lib.PipelineStatistics(true) : WMT::RenderPipelineState{}, draw.threads
  );
  statistics_offset_ += sizeof(PipelineStatisticsResult);
}
void
ArgumentEncodingContext::bumpVisibilityResultOffset() {
  auto render_encoder = currentRenderEncoder();
  render_encoder->use_visibility_result = render_encoder->use_visibility_result || bool(active_visibility_query_count_);

  uint64_t offset;
  if (vro_state_.tryGetNextWriteOffset(active_visibility_query_count_, offset)) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_setvisibilitymode>();
    cmd.type = WMTRenderCommandSetVisibilityMode;
    if (~offset == 0) {
      cmd.mode = WMTVisibilityResultModeDisabled;
      cmd.offset = 0;
    } else {
      cmd.mode = WMTVisibilityResultModeCounting;
      if (!render_encoder->visibility_result_count++) {
        if (visibility_result_offsets_.empty() ||
            offset - visibility_result_offsets_.back() + VisibilityResultOffsetBumpState::kVisibilitySegments >
                visibility_result_size_ / sizeof(uint64_t))
          visibility_result_offsets_.push_back(offset);
        render_encoder->visibility_result_window = visibility_result_offsets_.size() - 1;
      }
      cmd.offset = (offset - visibility_result_offsets_[render_encoder->visibility_result_window]) * sizeof(uint64_t);
    }
  }
}

FrameStatistics&
ArgumentEncodingContext::currentFrameStatistics() {
  return queue_.statistics.at(frame_id_);
}

void
ArgumentEncodingContext::sampleTimestamp(Rc<TimestampQuery> &&query) {
  assert(!encoder_current);
  if (encoder_last && encoder_last->type == EncoderType::SampleTimestamp) {
    timestamp_state_.coalesceQuery(query.ptr());
    static_cast<SampleTimestampData *>(encoder_last)->queries.push_back(std::move(query));
    return;
  }
  auto encoder_info = allocate<SampleTimestampData>();
  encoder_info->type = EncoderType::SampleTimestamp;
  encoder_info->id = ~0ull;
  encoder_info->readback_index = timestamp_state_.addQuery(query.ptr());
  encoder_info->queries = {};
  encoder_info->queries.push_back(std::move(query));

  encoder_current = encoder_info;
  endPass();
}

void
ArgumentEncodingContext::resolveComputePassBarrier() {
  assert(encoder_current);
  assert(encoder_current->type == EncoderType::Compute);
  auto &barrier_state = encoder_current->barrier_state;
  if (barrier_state.barrierSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeComputeCommand<wmtcmd_compute_memory_barrier>();
    cmd.type = WMTComputeCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    barrier_state.barrierSet = 0;
  }
}

void
ArgumentEncodingContext::resolveRenderPassBarrier() {
  assert(encoder_current);
  assert(encoder_current->type == EncoderType::Render);
  auto &barrier_state = encoder_current->barrier_state;
  if (barrier_state.barrierPreRasterAfterFragmentSet & ~intrapass_barrier_control_bits_) {
    // TODO(barrier): encoder split
    WARN("A fragment-vertex barrier is omitted");
    barrier_state.barrierSet = 0;
    barrier_state.barrierPreRasterSet = 0;
    barrier_state.barrierFragmentAfterPreRasterSet = 0;
    barrier_state.barrierPreRasterAfterFragmentSet = 0;
    return;
  }
  // Individual barriers
  if (barrier_state.barrierSet & ~intrapass_barrier_control_bits_) {
    tile_barrier_cmd.dispatch();
    barrier_state.barrierSet = 0;
  }
  if (barrier_state.barrierPreRasterSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_memory_barrier>();
    cmd.type = WMTRenderCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    cmd.stages_before = WMTRenderStagePreRaster;
    cmd.stages_after = WMTRenderStagePreRaster;
    barrier_state.barrierPreRasterSet = 0;
  }
  if (barrier_state.barrierFragmentAfterPreRasterSet & ~intrapass_barrier_control_bits_) {
    auto &cmd = encodeRenderCommand<wmtcmd_render_memory_barrier>();
    cmd.type = WMTRenderCommandMemoryBarrier;
    cmd.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
    cmd.stages_before = WMTRenderStageFragment;
    cmd.stages_after = WMTRenderStagePreRaster;
    barrier_state.barrierFragmentAfterPreRasterSet = 0;
  }
}

void
ArgumentEncodingContext::$$setEncodingContext(uint64_t seq_id, uint64_t frame_id) {
  current_buffer_chunk_ = 0;
  cpu_buffer_ = cpu_buffer_chunks_[current_buffer_chunk_].ptr;
  cpu_buffer_offset_ = 0;
  seq_id_ = seq_id;
  frame_id_ = frame_id;
}

constexpr unsigned kEncoderOptimizerThreshold = 64;

template <bool Profile>
QueryReadbacks
ArgumentEncodingContext::flushCommands(WMT::CommandBuffer cmdbuf, uint64_t seqId, uint64_t event_seq_id) {
  assert(!encoder_current);

  unsigned encoder_count = encoder_count_;
  unsigned encoder_index = 0;
  EncoderData **encoders =
      reinterpret_cast<EncoderData **>(allocate_cpu_heap(sizeof(EncoderData *) * encoder_count, alignof(EncoderData *))
      );

  {
    EncoderData *current = encoder_head.next;
    while (current) {
      encoders[encoder_index++] = current;
      current = current->next;
    }
    assert(encoder_index == encoder_count);
  }

  if (encoder_count > 1) {
    unsigned j, i, k;
    for (j = encoder_count - 2; j != ~0u; j--) {
      // TODO(fences): we don't actively move encoders other than clear and render
      if (encoders[j]->type != EncoderType::Clear && encoders[j]->type != EncoderType::Render)
        continue;
      for (k = j, i = j + 1; i < encoder_count; i++) {
        if (encoders[i]->type == EncoderType::Null)
          continue;
        if (checkEncoderRelation(encoders[k], encoders[i]) == MULLION_ENCODER_LIST_OP_SYNCHRONIZE)
          break;
        // a resolve folded into the render pass runs where the resolve was, after the encoders it waits for, which
        // the render pass moved past
        if (encoders[i]->type == EncoderType::Null)
          std::swap(encoders[k], encoders[i]), k = i;
      }
    }
  }

  if (Logger::logLevel() == LogLevel::Trace) {
    auto &statistics = currentFrameStatistics();
    TRACE("render passes: ", statistics.render_pass_count, ", merged: ", statistics.render_pass_optimized);
  }

  QueryReadbacks readbacks{};

  auto count = vro_state_.reset();
  if (count || std::any_of(pending_queries_.begin(), pending_queries_.end(), [=](auto &query) {
        return !query->statistics.empty() || !query->dispatch_statistics.empty() || query->queryEndAt() == seqId;
      })) {
    readbacks.visibility = std::make_unique<VisibilityResultReadback>(
        device_, seqId, count, pending_queries_, std::move(visibility_result_offsets_)
    );
  }
  visibility_result_offsets_.clear();
  std::erase_if(pending_queries_, [=](auto &query) -> bool { return query->queryEndAt() == seqId; });

  readbacks.timestamp = timestamp_state_.flush(cmdbuf, queue_.timestamp_samples);

  unsigned metal_encoder_count = 0;
  WMTSampleBufferAttachmentInfo timestamp_sample{};
  diag::DebugGroups groups;
  while (encoder_index) {
    auto current = encoders[encoder_count - encoder_index];
    if (diag::events)
      groups.Enter(cmdbuf, current->event_path ? current->event_path : "");
    diag::ProfileBuffer *profiled = nullptr;
    WMTSampleBufferAttachmentInfo samples{};
    if constexpr (Profile)
      samples = queue_.ProfilePass(current, profiled);
    if (readbacks.timestamp && encoder_index > 1 &&
        encoders[encoder_count - encoder_index + 1]->type == EncoderType::SampleTimestamp) {
      switch (current->type) {
      case EncoderType::Render:
      case EncoderType::Compute:
      case EncoderType::Blit:
      case EncoderType::Clear:
      case EncoderType::Resolve: {
        auto next = static_cast<SampleTimestampData *>(encoders[encoder_count - encoder_index + 1]);
        if (!samples.sample_buffer)
          samples = readbacks.timestamp->sampleBuffer(next->readback_index);
        timestamp_sample = samples;
        // D3D11.3 20.4.3 requires every preceding pass to complete, including unrelated resources.
        barrierOnQueue(cmdbuf);
        break;
      }
      default:
        break;
      }
    }
    auto scaler_boundary = [&](bool end) {
      metal_encoder_count++;
      if constexpr (Profile) {
        if (samples.sample_buffer) {
          auto boundary = samples;
          boundary.start_of_encoder_sample_index = end ? ~uint64_t(0) : samples.start_of_encoder_sample_index;
          boundary.end_of_encoder_sample_index = end ? samples.end_of_encoder_sample_index : ~uint64_t(0);
          auto encoder = cmdbuf.blitCommandEncoderWithSampleBuffers(&boundary, 1);
          // Metal does not sample an empty blit encoder (D3D11 timestamp sampling uses the same write)
          wmtcmd_blit_fillbuffer fill{};
          fill.type = WMTBlitCommandFillBuffer;
          fill.buffer = dummy_cbuffer_;
          fill.length = sizeof(uint32_t);
          encoder.encodeCommands(reinterpret_cast<const wmtcmd_blit_nop *>(&fill));
          return encoder;
        }
      }
      return cmdbuf.blitCommandEncoder();
    };
    switch (current->type) {
    case EncoderType::Render: {
      auto data = static_cast<RenderEncoderData *>(current);
      WMTRenderPassInfo render_pass_info;
      WMT::InitializeRenderPassInfo(render_pass_info);
      {
        for (unsigned i = 0; i < std::size(render_pass_info.colors); i++) {
          auto &color_data = data->colors[i];
          if (!color_data.attachment)
            continue;
          auto &color_info = render_pass_info.colors[i];
          color_info.texture = color_data.attachment.texture();
          color_info.load_action = color_data.load_action;
          color_info.store_action = color_data.store_action;
          color_info.level = color_data.level;
          color_info.slice = color_data.slice;
          color_info.depth_plane = color_data.depth_plane;
          color_info.clear_color = color_data.clear_color;
          color_info.resolve_texture = color_data.resolve_attachment.texture();
          color_info.resolve_level = color_data.resolve_level;
          color_info.resolve_slice = color_data.resolve_slice;
          color_info.resolve_depth_plane = color_data.resolve_depth_plane;
        }
        if (data->depth.attachment) {
          auto &depth_info = render_pass_info.depth;
          auto &depth_data = data->depth;
          depth_info.texture = depth_data.attachment.texture();
          depth_info.load_action = depth_data.load_action;
          depth_info.store_action = depth_data.store_action;
          depth_info.level = depth_data.level;
          depth_info.slice = depth_data.slice;
          depth_info.depth_plane = depth_data.depth_plane;
          depth_info.clear_depth = depth_data.clear_depth;
        }
        if (data->stencil.attachment) {
          auto &stencil_info = render_pass_info.stencil;
          auto &stencil_data = data->stencil;
          stencil_info.texture = stencil_data.attachment.texture();
          stencil_info.load_action = stencil_data.load_action;
          stencil_info.store_action = stencil_data.store_action;
          stencil_info.level = stencil_data.level;
          stencil_info.slice = stencil_data.slice;
          stencil_info.depth_plane = stencil_data.depth_plane;
          stencil_info.clear_stencil = stencil_data.clear_stencil;
        }
        render_pass_info.default_raster_sample_count = data->default_raster_sample_count;
        render_pass_info.programmed_samples = data->center_samples;
        render_pass_info.render_target_array_length = data->render_target_array_length;
        render_pass_info.render_target_width = data->render_target_width;
        render_pass_info.render_target_height = data->render_target_height;
      }
      if (data->use_visibility_result) {
        assert(readbacks.visibility);
        render_pass_info.visibility_buffer =
            readbacks.visibility->visibility_result_windows[data->visibility_result_window];
        // Apple7 loses counts a large pass stores; adding keeps them, and a window starts at 0 and has each of its
        // segments counted in by one pass (VisibilityResultReadback)
        render_pass_info.visibility_accumulate = true;
      }
      auto gpu_buffer_ = data->allocated_argbuf;
      auto encoder = samples.sample_buffer ? cmdbuf.renderCommandEncoder(render_pass_info, samples)
                                          : cmdbuf.renderCommandEncoder(render_pass_info);
      auto index = metal_encoder_count++;
      if (diag::errors || diag::trace_encoders) {
        unsigned draws = 0, geometry = 0, tessellation = 0;
        for (auto cmd = reinterpret_cast<const wmtcmd_base *>(&data->cmd_head); cmd;
             cmd = reinterpret_cast<const wmtcmd_base *>(cmd->next.ptr)) {
          geometry += (cmd->type >= WMTRenderCommandMullionGeometryDraw && cmd->type <= WMTRenderCommandMullionGeometryDrawIndexedIndirect) ||
                      cmd->type == WMTRenderCommandMullionMeshDraw;
          tessellation += cmd->type >= WMTRenderCommandMullionTessellationMeshDraw &&
                          cmd->type <= WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect;
          draws += cmd->type >= WMTRenderCommandDraw && cmd->type <= WMTRenderCommandDrawMeshThreadgroupsIndirect;
        }
        auto label = str::format(
            "render ", seqId, ".", index, ": ", data->render_target_width, "x", data->render_target_height, ", ",
            draws + geometry + tessellation, " draws (", geometry, " geometry, ", tessellation, " tessellation)"
        );
        if (diag::errors)
          encoder.setLabel(WMT::String::string(label.c_str(), WMTUTF8StringEncoding));
        if (diag::trace_encoders)
          Logger::info("encoder " + label);
      }
      data->fence_wait.forEach(
          data->fence_wait_vertex, // if a fence is waited pre-raster, no need to wait again at fragment
          [&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStagePreRaster); },
          [&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); }
      );
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_VERTEX_BUFFER);
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
      encoder.setVertexBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
      encoder.setFragmentBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
      encoder.setFragmentBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
      if (data->use_geometry || data->use_tessellation) {
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_VERTEX_BUFFER);
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
        if (data->use_tessellation) {
          encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER2);
          encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE2);
          encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER2);
          encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE2);
        }
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
        encoder.setObjectBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
        encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_CONSTANT_BUFFER);
        encoder.setMeshBuffer(gpu_buffer_, 0, SM50_BINDING_INDEX_ARGUMENT_TABLE);
      }
      if (data->draw_auto_marshal_tasks.size()) {
        auto task_count = data->draw_auto_marshal_tasks.size();
        struct DRAW_AUTO_MARSHAL_TASK {
          uint64_t filled;
          uint64_t draw_arguments_out;
          uint64_t warps_out;
          uint32_t offset;
          uint32_t stride;
          uint32_t vertex_count_per_warp;
          uint32_t end_of_command;
        };
        auto [mapped_task_data, task_data_buffer, task_data_buffer_offset] =
            queue_.AllocateArgumentBuffer(seq_id_, sizeof(DRAW_AUTO_MARSHAL_TASK) * task_count);
        auto tasks_data = (DRAW_AUTO_MARSHAL_TASK *)mapped_task_data;
        for (unsigned i = 0; i < task_count; i++) {
          auto &task = data->draw_auto_marshal_tasks[i];
          tasks_data[i] = {task.filled_va, task.draw_arguments_va, task.warps_va, task.offset, task.stride,
                           task.vertex_count_per_warp, i + 1 == task_count};
          encoder.useResource(task.filled_buffer, WMTResourceUsageRead, WMTRenderStageVertex);
          encoder.useResource(task.draw_arguments_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
          encoder.useResource(task.warps_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        emulated_cmd.MarshalDrawAutoArguments(encoder, task_data_buffer, task_data_buffer_offset);
        // the other marshals read these draw arguments
        encoder.memoryBarrier(WMTBarrierScopeBuffers, WMTRenderStageVertex, WMTRenderStageVertex);
      }
      if (data->gs_arg_marshal_tasks.size()) {
        auto task_count = data->gs_arg_marshal_tasks.size();
        struct GS_MARSHAL_TASK {
          uint64_t draw_args;
          uint64_t dispatch_args_out;
          uint64_t max_object_threadgroups;
          uint32_t vertex_count_per_warp;
          uint32_t end_of_command;
          uint64_t so_targets;
          uint64_t so_scratch_area;
          uint64_t so_scratch;
          uint64_t so_scratch_size;
          uint64_t so_overflow;
          uint32_t so_invocations;
          uint64_t omitted;
          uint64_t origins;
          uint32_t parts;
          uint32_t control_points;
          uint32_t patch_per_group;
          uint32_t so_workloads;
        };
        auto [mapped_task_data, task_data_buffer, task_data_buffer_offset] =
            queue_.AllocateArgumentBuffer(seq_id_, sizeof(GS_MARSHAL_TASK) * task_count);
        auto tasks_data = (GS_MARSHAL_TASK *)mapped_task_data;
        auto [omitted, omitted_buffer, omitted_offset, omitted_address] =
            queue_.AllocateAddressedArgumentBuffer(seq_id_, sizeof(uint64_t));
        *static_cast<uint64_t *>(omitted) = 0;
        readbacks.omitted.push_back(static_cast<const uint64_t *>(omitted));
        encoder.useResource(omitted_buffer, WMTResourceUsageRead | WMTResourceUsageWrite, WMTRenderStageVertex);
        // indirect draws with stream output share the encoder's scratch area (encodeStreamOutputTargets)
        if (data->so_scratch) {
          encoder.useResource(data->so_scratch, WMTResourceUsageRead | WMTResourceUsageWrite, WMTRenderStageVertex);
          encoder.useResource(so_scratch_overflow_, WMTResourceUsageRead | WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        for (unsigned i = 0; i<task_count; i++) {
          auto & task = data->gs_arg_marshal_tasks[i];
          tasks_data[i].draw_args = task.draw_arguments_va;
          tasks_data[i].dispatch_args_out = task.dispatch_arguments_va;
          tasks_data[i].max_object_threadgroups = task.max_object_threadgroups;
          tasks_data[i].vertex_count_per_warp = task.vertex_count_per_warp;
          tasks_data[i].end_of_command = 0;
          tasks_data[i].so_targets = task.so_targets_va;
          tasks_data[i].so_scratch_area = data->so_scratch_va;
          tasks_data[i].so_scratch = data->so_scratch_va;
          tasks_data[i].so_scratch_size = data->so_scratch_size;
          tasks_data[i].so_overflow = so_scratch_overflow_va_;
          tasks_data[i].so_invocations = task.so_invocations;
          tasks_data[i].omitted = omitted_address;
          tasks_data[i].origins = task.origins_va;
          tasks_data[i].parts = task.parts;
          tasks_data[i].control_points = task.control_points;
          tasks_data[i].patch_per_group = task.patch_per_group;
          tasks_data[i].so_workloads = task.so_workloads;
          encoder.useResource(task.draw_arguments, WMTResourceUsageRead, WMTRenderStageVertex);
          encoder.useResource(task.dispatch_arguments_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
          if (task.so_targets_va)
            encoder.useResource(task.so_targets_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        tasks_data[task_count - 1].end_of_command = 1;
        emulated_cmd.MarshalGSDispatchArguments(encoder, task_data_buffer, task_data_buffer_offset);
      }
      if (data->ts_arg_marshal_tasks.size()) {
        auto task_count = data->ts_arg_marshal_tasks.size();
        struct TS_MARSHAL_TASK {
          uint64_t draw_args;
          uint64_t dispatch_args_out;
          uint64_t max_object_threadgroups;
          uint16_t control_point_count;
          uint16_t patch_per_group;
          uint16_t parts;
          uint16_t end_of_command;
        };
        auto [mapped_task_data, task_data_buffer, task_data_buffer_offset] =
            queue_.AllocateArgumentBuffer(seq_id_, sizeof(TS_MARSHAL_TASK) * task_count);
        auto tasks_data = (TS_MARSHAL_TASK *)mapped_task_data;
        for (unsigned i = 0; i<task_count; i++) {
          auto & task = data->ts_arg_marshal_tasks[i];
          tasks_data[i].draw_args = task.draw_arguments_va;
          tasks_data[i].dispatch_args_out = task.dispatch_arguments_va;
          tasks_data[i].max_object_threadgroups = task.max_object_threadgroups;
          tasks_data[i].control_point_count = task.control_point_count;
          tasks_data[i].patch_per_group = task.patch_per_group;
          tasks_data[i].parts = task.parts;
          tasks_data[i].end_of_command = 0;
          encoder.useResource(task.draw_arguments, WMTResourceUsageRead, WMTRenderStageVertex);
          encoder.useResource(task.dispatch_arguments_buffer, WMTResourceUsageWrite, WMTRenderStageVertex);
        }
        tasks_data[task_count - 1].end_of_command = 1;
        emulated_cmd.MarshalTSDispatchArguments(encoder, task_data_buffer, task_data_buffer_offset);
      }
      if (data->draw_auto_marshal_tasks.size() > 0 || data->gs_arg_marshal_tasks.size() > 0 ||
          data->ts_arg_marshal_tasks.size() > 0) {
        encoder.memoryBarrier(
            WMTBarrierScopeBuffers, WMTRenderStageVertex,
            WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageObject
        );
      }
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update_vertex.forEach(
          data->fence_update, // if a fence is updated at fragment, no need to update again pre-raster
          [&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); },
          [&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStagePreRaster); }
      );
      encoder.endEncoding();
      data->~RenderEncoderData();
      break;
    }
    case EncoderType::Compute: {
      auto data = static_cast<ComputeEncoderData *>(current);
      auto encoder = samples.sample_buffer ? cmdbuf.computeCommandEncoder(samples, true)
                                          : cmdbuf.computeCommandEncoder(true);
      metal_encoder_count++;
      data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
      struct wmtcmd_compute_setbuffer setcmd;
      setcmd.type = WMTComputeCommandSetBuffer;
      setcmd.next.set(nullptr);
      setcmd.buffer = data->allocated_argbuf;
      setcmd.offset = 0;
      setcmd.index = SM50_BINDING_INDEX_CONSTANT_BUFFER;
      encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
      setcmd.index = SM50_BINDING_INDEX_ARGUMENT_TABLE;
      encoder.encodeCommands((const wmtcmd_compute_nop *)&setcmd);
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
      encoder.endEncoding();
      data->~ComputeEncoderData();
      break;
    }
    case EncoderType::Blit: {
      auto data = static_cast<BlitEncoderData *>(current);
      auto encoder = samples.sample_buffer ? cmdbuf.blitCommandEncoderWithSampleBuffers(&samples, 1)
                                          : cmdbuf.blitCommandEncoder();
      metal_encoder_count++;
      data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id]); });
      encoder.encodeCommands(&data->cmd_head);
      data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id]); });
      encoder.endEncoding();
      data->~BlitEncoderData();
      break;
    }
    case EncoderType::Present: {
      auto data = static_cast<PresentData *>(current);
      data->state.layer_props.display_sync_enabled = data->after > 0;
      auto t0 = clock::now();
      auto drawable = data->presenter->encodeCommands(
          cmdbuf, data->backbuffer, data->state,
          [&](WMT::RenderCommandEncoder encoder) {
            data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
          },
          [&](WMT::RenderCommandEncoder encoder) {
            data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
          },
          seqId, &metal_encoder_count
      );
      auto t1 = clock::now();
      currentFrameStatistics().drawable_blocking_interval += (t1 - t0);
      // without a layer, the frame goes to the window through GDI once the command buffer completes
      if (drawable && data->after > 0)
        cmdbuf.presentDrawableAfterMinimumDuration(drawable, data->after);
      else if (drawable)
        cmdbuf.presentDrawable(drawable);
      data->~PresentData();
      break;
    }
    case EncoderType::Clear: {
      auto data = static_cast<ClearEncoderData *>(current);
      {
        WMTRenderPassInfo info;
        WMT::InitializeRenderPassInfo(info);
        if (data->clear_dsv) {
          if (data->clear_dsv & 1) {
            info.depth.clear_depth = data->depth_stencil.first;
            info.depth.texture = data->attachment.texture();
            info.depth.load_action = WMTLoadActionClear;
            info.depth.store_action = WMTStoreActionStore;
          }
          if (data->clear_dsv & 2) {
            info.stencil.clear_stencil = data->depth_stencil.second;
            info.stencil.texture = data->attachment.texture();
            info.stencil.load_action = WMTLoadActionClear;
            info.stencil.store_action = WMTStoreActionStore;
          }
          info.render_target_width = data->width;
          info.render_target_height = data->height;
        } else {
          info.colors[0].clear_color = data->color;
          info.colors[0].texture = data->attachment.texture();
          info.colors[0].depth_plane = data->depth_plane;
          info.colors[0].load_action = WMTLoadActionClear;
          info.colors[0].store_action = WMTStoreActionStore;
        }
        info.render_target_array_length = data->array_length;
        auto encoder = samples.sample_buffer ? cmdbuf.renderCommandEncoder(info, samples)
                                            : cmdbuf.renderCommandEncoder(info);
        encoder.setLabel(WMT::String::string("ClearPass", WMTUTF8StringEncoding));
        auto index = metal_encoder_count++;
        if (diag::errors || diag::trace_encoders) {
          auto label = str::format(
              "clear ", seqId, ".", index, ": ", data->attachment.texture().width(), "x",
              data->attachment.texture().height(), ", 0 draws (0 geometry, 0 tessellation)"
          );
          if (diag::errors)
            encoder.setLabel(WMT::String::string(label.c_str(), WMTUTF8StringEncoding));
          if (diag::trace_encoders)
            Logger::info("encoder " + label);
        }
        data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
        data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
        encoder.endEncoding();
      }
      data->~ClearEncoderData();
      break;
    }
    case EncoderType::Resolve: {
      auto data = static_cast<ResolveEncoderData *>(current);
      {
        WMTRenderPassInfo info;
        WMT::InitializeRenderPassInfo(info);
        info.colors[0].texture = data->src.texture();
        info.colors[0].load_action = WMTLoadActionLoad;
        info.colors[0].store_action = WMTStoreActionStoreAndMultisampleResolve;
        info.colors[0].resolve_texture = data->dst.texture();

        auto encoder = samples.sample_buffer ? cmdbuf.renderCommandEncoder(info, samples)
                                            : cmdbuf.renderCommandEncoder(info);
        encoder.setLabel(WMT::String::string("ResolvePass", WMTUTF8StringEncoding));
        auto index = metal_encoder_count++;
        if (diag::errors || diag::trace_encoders) {
          auto label = str::format(
              "resolve ", seqId, ".", index, ": ", data->src.texture().width(), "x", data->src.texture().height(),
              ", 0 draws (0 geometry, 0 tessellation)"
          );
          if (diag::errors)
            encoder.setLabel(WMT::String::string(label.c_str(), WMTUTF8StringEncoding));
          if (diag::trace_encoders)
            Logger::info("encoder " + label);
        }
        data->fence_wait.forEach([&](auto id) { encoder.waitForFence(fence_pool_[id], WMTRenderStageFragment); });
        data->fence_update.forEach([&](auto id) { encoder.updateFence(fence_pool_[id], WMTRenderStageFragment); });
        encoder.endEncoding();
      }
      data->~ResolveEncoderData();
      break;
    }
    case EncoderType::SpatialUpscale: {
      auto data = static_cast<SpatialUpscaleData *>(current);

      auto begin_scaler = scaler_boundary(false);
      begin_scaler.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
      data->fence_wait.forEach([&](auto id) { begin_scaler.waitForFence(fence_pool_[id]); });
      begin_scaler.updateFence(data->scaler->fence());
      begin_scaler.endEncoding();

      cmdbuf.encodeSpatialScale(data->scaler->scaler(), data->backbuffer, data->upscaled, data->scaler->fence());

      auto end_scaler = scaler_boundary(true);
      end_scaler.waitForFence(data->scaler->fence());
      end_scaler.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
      data->fence_update.forEach([&](auto id) { end_scaler.updateFence(fence_pool_[id]); });
      end_scaler.endEncoding();

      data->~SpatialUpscaleData();
      break;
    }
    case EncoderType::SignalEvent: {
      auto data = static_cast<SignalEventData *>(current);
      cmdbuf.encodeSignalEvent(data->event, data->value);
      data->~SignalEventData();
      break;
    }
    case EncoderType::WaitForEvent: {
      auto data = static_cast<WaitForEventData *>(current);
      cmdbuf.encodeWaitForEvent(data->event, data->value);
      data->~WaitForEventData();
      break;
    }
    case EncoderType::TemporalUpscale: {
      auto data = static_cast<TemporalUpscaleData *>(current);

      auto begin_scaler = scaler_boundary(false);
      begin_scaler.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
      data->fence_wait.forEach([&](auto id) { begin_scaler.waitForFence(fence_pool_[id]); });
      begin_scaler.updateFence(data->scaler->fence());
      begin_scaler.endEncoding();

      cmdbuf.encodeTemporalScale(
          data->scaler->scaler(), data->input, data->output, data->depth, data->motion_vector, data->exposure, {},
          data->scaler->fence(), data->props
      );

      auto end_scaler = scaler_boundary(true);
      end_scaler.waitForFence(data->scaler->fence());
      end_scaler.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
      data->fence_update.forEach([&](auto id) { end_scaler.updateFence(fence_pool_[id]); });
      end_scaler.endEncoding();
      data->~TemporalUpscaleData();
      break;
    }
    case EncoderType::SampleTimestamp: {
      auto data = static_cast<SampleTimestampData *>(current);
      barrierOnQueue(cmdbuf);
      if (!timestamp_sample.sample_buffer) {
        timestamp_sample = readbacks.timestamp->sampleBuffer(data->readback_index);
        if (timestamp_sample.sample_buffer) {
          auto encoder = cmdbuf.blitCommandEncoderWithSampleBuffers(&timestamp_sample, 1);
          metal_encoder_count++;
          // an empty blit pass does not sample its counters.
          wmtcmd_blit_fillbuffer fill{};
          fill.type = WMTBlitCommandFillBuffer;
          fill.buffer = dummy_cbuffer_;
          fill.length = sizeof(uint32_t);
          MTLBlitCommandEncoder_encodeCommands(encoder, (const struct wmtcmd_base *)&fill);
          encoder.endEncoding();
          barrierOnQueue(cmdbuf);
        }
      }
      readbacks.timestamp->resolve(data->readback_index, timestamp_sample, Profile);
      timestamp_sample = {};
      data->~SampleTimestampData();
      break;
    }
    default:
      break;
    }
    if constexpr (Profile)
      if (profiled)
        profiled->passes.back().encoding = diag::Now() - profiled->passes.back().encoding;
    encoder_index--;
  }
  if (diag::events)
    groups.Enter(cmdbuf, {});
  encoder_head.next = nullptr;
  encoder_last = &encoder_head;
  // a discard is of the chunk's passes: the next chunk's start is the same list head
  discarded_.clear();
  discard_last_ = nullptr;
  encoder_count_ = 0;

  cmdbuf.encodeSignalEvent(queue_.event, event_seq_id);

  for (size_t i = cpu_buffer_chunks_.size() - 1; i > current_buffer_chunk_; i--) {
    if (++cpu_buffer_chunks_[i].underused_times > kEncodingContextCPUHeapLifetime) {
      cpu_buffer_chunks_.pop_back();
    }
  }

  return readbacks;
}

template QueryReadbacks ArgumentEncodingContext::flushCommands<false>(WMT::CommandBuffer, uint64_t, uint64_t);
template QueryReadbacks ArgumentEncodingContext::flushCommands<true>(WMT::CommandBuffer, uint64_t, uint64_t);

namespace {

bool
sameTextureSubresource(const TextureViewRef &a, const TextureViewRef &b) {
  if (a == b)
    return true;
  if (!a || !b)
    return false;
  return a->allocation == b->allocation && a->key.mip_start == b->key.mip_start && a->key.mip_end == b->key.mip_end &&
         a->key.array_start == b->key.array_start && a->key.array_end == b->key.array_end;
}

bool
clearColorCompatible(WMTPixelFormat clear_format, WMTPixelFormat render_format, const WMTClearColor &color) {
  if (clear_format == render_format)
    return true;
  if (Forget_sRGB(clear_format) != Forget_sRGB(render_format))
    return false;
  // sRGB and linear views of the same UNORM format encode identical bytes at [0, 1] RGB endpoints
  // (alpha is always linear in sRGB formats).
  auto is_endpoint = [](double c) { return c <= 0.0 || c >= 1.0; };
  return is_endpoint(color.r) && is_endpoint(color.g) && is_endpoint(color.b);
}

} // namespace

MULLION_ENCODER_LIST_OP
ArgumentEncodingContext::checkEncoderRelation(EncoderData *former, EncoderData *latter) {

  if (former->type == EncoderType::Null)
    return MULLION_ENCODER_LIST_OP_SWAP;
  if (latter->type == EncoderType::Null)
    return MULLION_ENCODER_LIST_OP_SWAP;
  if (former->type == EncoderType::SignalEvent)
    return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
  if (latter->type == EncoderType::SignalEvent)
    return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
  if (former->type == EncoderType::WaitForEvent)
    return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
  if (latter->type == EncoderType::WaitForEvent)
    return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
  if (former->type == EncoderType::SampleTimestamp)
    return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
  if (latter->type == EncoderType::SampleTimestamp)
    return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;

  while (former->type != latter->type) {
    if (former->type == EncoderType::Clear && latter->type == EncoderType::Render) {
      auto render = reinterpret_cast<RenderEncoderData *>(latter);
      auto clear = reinterpret_cast<ClearEncoderData *>(former);

      if (render->render_target_array_length != clear->array_length)
        break;

      if (clear->clear_dsv) {
        if (auto depth_attachment = isClearDepthSignatureMatched(clear, render)) {
          if (depth_attachment->load_action == WMTLoadActionLoad) {
            depth_attachment->clear_depth = clear->depth_stencil.first;
            depth_attachment->load_action = WMTLoadActionClear;
          }
          clear->clear_dsv &= ~1;
        }
        if (auto stencil_attachment = isClearStencilSignatureMatched(clear, render)) {
          if (stencil_attachment->load_action == WMTLoadActionLoad) {
            stencil_attachment->clear_stencil = clear->depth_stencil.second;
            stencil_attachment->load_action = WMTLoadActionClear;
          }
          clear->clear_dsv &= ~2;
        }
        if (clear->clear_dsv == 0) {
          render->fence_update.merge(clear->fence_update);
          render->fence_wait.merge(clear->fence_wait);
          render->fence_wait.subtract(clear->fence_update);
          currentFrameStatistics().clear_pass_optimized++;
          clear->~ClearEncoderData();
          clear->next = nullptr;
          clear->type = EncoderType::Null;
          return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
        }
      } else {
        if (auto attachment = isClearColorSignatureMatched(clear, render)) {
          if (attachment->load_action == WMTLoadActionLoad) {
            attachment->load_action = WMTLoadActionClear;
            attachment->clear_color = clear->color;
          }
          render->fence_update.merge(clear->fence_update);
          render->fence_wait.merge(clear->fence_wait);
          render->fence_wait.subtract(clear->fence_update);
          currentFrameStatistics().clear_pass_optimized++;
          clear->~ClearEncoderData();
          clear->next = nullptr;
          clear->type = EncoderType::Null;
          return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
        }
      }
      break;
    }
    if (latter->type == EncoderType::Clear && former->type == EncoderType::Render) {
      auto render = reinterpret_cast<RenderEncoderData *>(former);
      auto clear = reinterpret_cast<ClearEncoderData *>(latter);

      // DontCare can be used because it's going to be cleared anyway
      // just keep in mind DontCare != DontStore
      if (render->render_target_array_length == clear->array_length) {
        if (clear->clear_dsv) {
          if ((clear->clear_dsv & 1) && sameTextureSubresource(render->depth.attachment, clear->attachment))
            render->depth.store_action = WMTStoreActionDontCare;
          if ((clear->clear_dsv & 2) && sameTextureSubresource(render->stencil.attachment, clear->attachment))
            render->stencil.store_action = WMTStoreActionDontCare;
        } else {
          for (unsigned i = 0; i < render->render_target_count; i++) {
            auto &color = render->colors[i];
            if (color.store_action == WMTStoreActionStore && color.depth_plane == clear->depth_plane &&
                sameTextureSubresource(color.attachment, clear->attachment))
              color.store_action = WMTStoreActionDontCare;
          }
        }
      }
    }
    if (former->type == EncoderType::Render && latter->type == EncoderType::Resolve) {
      auto render = reinterpret_cast<RenderEncoderData *>(former);
      auto resolve = reinterpret_cast<ResolveEncoderData *>(latter);
      auto result = isResolveSignatureMatched(render, resolve);
      if (result.src) {
        result.src->store_action =
            resolve->discards_src ? WMTStoreActionMultisampleResolve : WMTStoreActionStoreAndMultisampleResolve;
        result.src->resolve_attachment = result.dst;
        render->fence_update.merge(resolve->fence_update);
        render->fence_wait.merge(resolve->fence_wait);
        render->fence_wait.subtract(resolve->fence_update);

        currentFrameStatistics().resolve_pass_optimized++;
        resolve->~ResolveEncoderData();
        resolve->next = nullptr;
        resolve->type = EncoderType::Null;
        return MULLION_ENCODER_LIST_OP_SWAP; // carry on (RENDER -> RESOLVE -> RESOLVE -> ...)
      }
    }
    return hasDataDependency(latter, former) ? MULLION_ENCODER_LIST_OP_SYNCHRONIZE : MULLION_ENCODER_LIST_OP_SWAP;
  }

  if (former->type == EncoderType::Clear) {
    auto c0 = reinterpret_cast<ClearEncoderData *>(former);
    auto c1 = reinterpret_cast<ClearEncoderData *>(latter);
    if (c0->array_length == c1->array_length && c0->depth_plane == c1->depth_plane &&
        sameTextureSubresource(c0->attachment, c1->attachment)) {
      if (!c0->clear_dsv && !c1->clear_dsv) {
        c1->fence_update.merge(c0->fence_update);
        c1->fence_wait.merge(c0->fence_wait);
        c1->fence_wait.subtract(c0->fence_update);
        currentFrameStatistics().clear_pass_optimized++;
        c0->~ClearEncoderData();
        c0->next = nullptr;
        c0->type = EncoderType::Null;
        return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
      }
      if (c0->clear_dsv && c1->clear_dsv) {
        c0->clear_dsv &= ~c1->clear_dsv;
        if (c0->clear_dsv == 0) {
          c1->fence_update.merge(c0->fence_update);
          c1->fence_wait.merge(c0->fence_wait);
          c1->fence_wait.subtract(c0->fence_update);
          currentFrameStatistics().clear_pass_optimized++;
          c0->~ClearEncoderData();
          c0->next = nullptr;
          c0->type = EncoderType::Null;
        }
        return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
      }
    }
  }

  if (former->type == EncoderType::Render) {
    auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
    auto r0 = reinterpret_cast<RenderEncoderData *>(former);

    // a merged pass runs latter's marshals as it begins, before former's draws, whose writes they may wait for
    if ((!r1->draw_auto_marshal_tasks.empty() || !r1->gs_arg_marshal_tasks.empty() || !r1->ts_arg_marshal_tasks.empty()) &&
        r1->fence_wait_vertex.intersectedWith(r0->fence_update_vertex))
      return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
    if (r0->visibility_result_count + r1->visibility_result_count <=
            VisibilityResultOffsetBumpState::kVisibilitySegments &&
        r0->scissors + r1->scissors <= WMT::kPassRectangles && r0->viewports + r1->viewports <= WMT::kPassRectangles &&
        (!r0->use_visibility_result || !r1->use_visibility_result ||
         r0->visibility_result_window == r1->visibility_result_window) &&
        isEncoderSignatureMatched(r0, r1) &&
        // can't merge if latter's vertex wait for former's fragment
        !r1->fence_wait_vertex.intersectedWith(r0->fence_update)) {
      for (unsigned i = 0; i < r0->render_target_count; i++) {
        auto &a0 = r0->colors[i];
        auto &a1 = r1->colors[i];
        a1.load_action = a0.load_action;
        a1.clear_color = a0.clear_color;
      }

      r1->depth.load_action = r0->depth.load_action;
      r1->depth.clear_depth = r0->depth.clear_depth;
      r1->depth.store_action = r0->depth.store_action;
      r1->stencil.load_action = r0->stencil.load_action;
      r1->stencil.clear_stencil = r0->stencil.clear_stencil;
      r1->stencil.store_action = r0->stencil.store_action;

      if (r0->use_visibility_result) {
        // a render pass begins with visibility disabled (MTLRenderCommandEncoder::setVisibilityResultMode)
        auto visibility = allocate<wmtcmd_render_setvisibilitymode>();
        visibility->type = WMTRenderCommandSetVisibilityMode;
        visibility->mode = WMTVisibilityResultModeDisabled;
        visibility->offset = 0;
        visibility->next.set(r1->cmd_head.next.get());
        r1->cmd_head.next.set(visibility);
        if ((void *)r1->cmd_tail == &r1->cmd_head)
          r1->cmd_tail = (wmtcmd_base *)visibility;
      }
      if ((void *)r0->cmd_tail != &r0->cmd_head) {
        r0->cmd_tail->next.set(r1->cmd_head.next.get());
        r1->cmd_head.next.set(r0->cmd_head.next.get());
        r0->cmd_head.next.set(nullptr);
        r0->cmd_tail = (wmtcmd_base *)&r0->cmd_head;
      }
      r1->use_tessellation = r0->use_tessellation || r1->use_tessellation;
      r1->use_geometry = r0->use_geometry || r1->use_geometry;
      std::move(
        r1->gs_arg_marshal_tasks.begin(),
        r1->gs_arg_marshal_tasks.end(),
        std::back_inserter(r0->gs_arg_marshal_tasks)
      );
      std::move(
        r1->ts_arg_marshal_tasks.begin(),
        r1->ts_arg_marshal_tasks.end(),
        std::back_inserter(r0->ts_arg_marshal_tasks)
      );
      std::move(
        r1->draw_auto_marshal_tasks.begin(),
        r1->draw_auto_marshal_tasks.end(),
        std::back_inserter(r0->draw_auto_marshal_tasks)
      );
      r1->draw_auto_marshal_tasks = std::move(r0->draw_auto_marshal_tasks);
      r1->gs_arg_marshal_tasks = std::move(r0->gs_arg_marshal_tasks);
      r1->ts_arg_marshal_tasks = std::move(r0->ts_arg_marshal_tasks);
      if (!r1->use_visibility_result)
        r1->visibility_result_window = r0->visibility_result_window;
      r1->use_visibility_result = r0->use_visibility_result || r1->use_visibility_result;
      r1->visibility_result_count += r0->visibility_result_count;
      r1->scissors += r0->scissors;
      r1->viewports += r0->viewports;

      r1->fence_update.merge(r0->fence_update);
      r1->fence_wait.merge(r0->fence_wait);
      r1->fence_wait.subtract(r0->fence_update);
      r1->fence_update_vertex.merge(r0->fence_update_vertex);
      r1->fence_wait_vertex.merge(r0->fence_wait_vertex);
      r1->fence_wait_vertex.subtract(r0->fence_update_vertex);

      // just in case
      r1->fence_wait.subtract(r0->fence_update_vertex);
      /* 
      r1->fence_wait_vertex.subtract(r0->fence_update);
      does not make sense
      */

      currentFrameStatistics().render_pass_optimized++;
      r0->~RenderEncoderData();
      r0->next = nullptr;
      r0->type = EncoderType::Null;

      return MULLION_ENCODER_LIST_OP_SYNCHRONIZE;
    }
  }

  return hasDataDependency(latter, former) ? MULLION_ENCODER_LIST_OP_SYNCHRONIZE : MULLION_ENCODER_LIST_OP_SWAP;
}

bool
ArgumentEncodingContext::hasDataDependency(EncoderData *latter, EncoderData *former) {
  if (former->type == EncoderType::Render) {
    auto r0 = reinterpret_cast<RenderEncoderData *>(former);
    FenceSet fence_wait_r0 = r0->fence_wait.unionOf(r0->fence_wait_vertex);
    FenceSet fence_update_r0 = r0->fence_update_vertex.unionOf(r0->fence_update);
    if (latter->type == EncoderType::Render) {
      auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
      FenceSet fence_wait_r1 = r1->fence_wait.unionOf(r1->fence_wait_vertex);
      FenceSet fence_update_r1 = r1->fence_update_vertex.unionOf(r1->fence_update);
      return fence_update_r0.intersectedWith(fence_wait_r1) || fence_update_r1.intersectedWith(fence_wait_r0);
    }
    return fence_update_r0.intersectedWith(latter->fence_wait) || latter->fence_update.intersectedWith(fence_wait_r0);
  }
  if (latter->type == EncoderType::Render) {
    auto r1 = reinterpret_cast<RenderEncoderData *>(latter);
    FenceSet fence_wait = r1->fence_wait.unionOf(r1->fence_wait_vertex);
    FenceSet fence_update = r1->fence_update_vertex.unionOf(r1->fence_update);
    return former->fence_update.intersectedWith(fence_wait) || fence_update.intersectedWith(former->fence_wait);
  }
  return former->fence_update.intersectedWith(latter->fence_wait) ||
         latter->fence_update.intersectedWith(former->fence_wait);
}

bool
ArgumentEncodingContext::isEncoderSignatureMatched(RenderEncoderData *r0, RenderEncoderData *r1) {
  // FIXME: it can be different?
  if (r0->render_target_count != r1->render_target_count)
    return false;
  if (r0->dsv_planar_flags != r1->dsv_planar_flags)
    return false;
  if (r0->dsv_readonly_flags != r1->dsv_readonly_flags)
    return false;
  if (r0->render_target_array_length != r1->render_target_array_length)
    return false;
  /**
  In case two encoder has different argument buffer
  It can be further optimized by inserting extra setBuffer() calls
  but let's just simplify it, as it's a rather rare case.
  */
  if (r0->allocated_argbuf != r1->allocated_argbuf)
    return false;
  if (r0->dsv_planar_flags & 1) {
    if (r0->depth.attachment != r1->depth.attachment)
      return false;
    if (r0->dsv_readonly_flags & 1) {
      if (r1->depth.load_action == WMTLoadActionClear)
        return false;
    } else {
      if (r0->depth.store_action != WMTStoreActionStore)
        return false;
      if (r1->depth.load_action != WMTLoadActionLoad)
        return false;
    }
  }
  if (r0->dsv_planar_flags & 2) {
    if (r0->stencil.attachment != r1->stencil.attachment)
      return false;
    if (r0->dsv_readonly_flags & 2) {
      if (r1->stencil.load_action == WMTLoadActionClear)
        return false;
    } else {
      if (r0->stencil.store_action != WMTStoreActionStore)
        return false;
      if (r1->stencil.load_action != WMTLoadActionLoad)
        return false;
    }
  }
  for (unsigned i = 0; i < r0->render_target_count; i++) {
    auto &a0 = r0->colors[i];
    auto &a1 = r1->colors[i];
    if (a0.attachment != a1.attachment)
      return false;
    if (a0.depth_plane != a1.depth_plane)
      return false;
    if (!a0.attachment)
      continue;
    if (a0.store_action != WMTStoreActionStore)
      return false;
    if (a1.load_action != WMTLoadActionLoad)
      return false;
  }
  return true;
}

RenderEncoderColorAttachmentData *
ArgumentEncodingContext::isClearColorSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  for (unsigned i = 0; i < render->render_target_count; i++) {
    auto &attachment = render->colors[i];
    if (attachment.depth_plane == clear->depth_plane &&
        sameTextureSubresource(attachment.attachment, clear->attachment) &&
        clearColorCompatible(clear->format, render->tile_barrier_pso_key.color_formats[i], clear->color)) {
      return &attachment;
    }
  }
  return nullptr;
}

RenderEncoderDepthAttachmentData *
ArgumentEncodingContext::isClearDepthSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  if ((clear->clear_dsv & 1) == 0)
    return nullptr;
  if (!sameTextureSubresource(render->depth.attachment, clear->attachment))
    return nullptr;
  return &render->depth;
}

RenderEncoderStencilAttachmentData *
ArgumentEncodingContext::isClearStencilSignatureMatched(ClearEncoderData *clear, RenderEncoderData *render) {
  if ((clear->clear_dsv & 2) == 0)
    return nullptr;
  if (!sameTextureSubresource(render->stencil.attachment, clear->attachment))
    return nullptr;
  return &render->stencil;
}

ArgumentEncodingContext::ResolveSignatureMatchResult
ArgumentEncodingContext::isResolveSignatureMatched(RenderEncoderData *render, ResolveEncoderData *resolve) {
  ResolveSignatureMatchResult ret{};
  for (unsigned i = 0; i < render->render_target_count; i++) {
    auto &color = render->colors[i];
    if (!color.attachment)
      continue;
    if (color.store_action != WMTStoreActionStore)
      continue;
    if (color.resolve_attachment)
      continue;
    if (color.attachment->allocation != resolve->src->allocation)
      continue;
    // the view the resolve reads, and no other of the texture: the resolve's format says how the samples are
    // averaged (an sRGB view's samples resolved as UNORM are averaged as stored), which the pass's own view would do
    // in its format
    if (color.attachment->key == resolve->src->key) {
      ret.src = &color;
      ret.dst = resolve->dst;
      break;
    };
  }
  return ret;
}

template <>
WMT::Reference<WMT::ComputePipelineState>
SimpleCommandContext<ArgumentEncodingContext>::getComputePipeline(std::string name) {
  return ctx.lib.ComputePipeline(name);
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::startComputePass() {
  ctx.startComputePass(0);
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::endPass() {
  ctx.endPass();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::startBlitPass() {
  ctx.startBlitPass()->fence_wait.set(ctx.encoder_last->id);
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeBuffer(uint32_t index, WMT::Buffer buffer, uint64_t offset) {
  ctx.encoder_current->fence_wait.set(ctx.encoder_last->id);
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  cmd.type = WMTComputeCommandSetBuffer;
  cmd.buffer = buffer;
  cmd.offset = offset;
  cmd.index = index;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputePSO(WMT::ComputePipelineState pso, WMTSize tgsize) {
  auto &setpso = ctx.encodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = pso;
  setpso.threadgroup_size = tgsize;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::dispatch(WMTSize size) {
  auto &dispatch = ctx.encodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = size;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeTexture(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, int flags
) {
  auto &dst_ = ctx.access(texture, viewId, flags);
  auto &settex = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  settex.type = WMTComputeCommandSetTexture;
  settex.texture = dst_.texture;
  settex.index = index;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeTexelBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint64_t viewId, int flags, uint64_t &first
) {
  auto [dst_, texel] = ctx.accessView(buffer, viewId, flags, first);
  first = texel;
  auto &settexbuf = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  settexbuf.type = WMTComputeCommandSetTexture;
  settexbuf.texture = dst_.texture;
  settexbuf.index = index;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setComputeBuffer(
    uint32_t index, const Rc<Buffer> &buffer, uint64_t offset, uint32_t length, int flags
) {
  auto [dst_, dst_sub_offset] = ctx.access(buffer, offset, length, flags);
  auto &setbuf = ctx.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  setbuf.type = WMTComputeCommandSetBuffer;
  setbuf.buffer = dst_->buffer();
  setbuf.index = index;
  setbuf.offset = 0; // the `offset` and `length` parameter of this function are just for (potential) hazard tracking,
                     // which we don't need here
}

template <>
void *
SimpleCommandContext<ArgumentEncodingContext>::setComputeBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setmeta.type = WMTComputeCommandSetBytes;
  void *temp = ctx.allocate_cpu_heap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::startRenderPass() {
  auto render = ctx.startRenderPass(0, 0, 0, 0);
  render->render_target_width = 16384;
  render->render_target_height = 16384;
  render->render_target_array_length = 0;
  render->default_raster_sample_count = 1;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setColorAttachment(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId, uint32_t depth_plane
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);

  encoder->colors[index].attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
  encoder->colors[index].depth_plane = depth_plane;
  encoder->colors[index].load_action = WMTLoadActionLoad;
  encoder->colors[index].store_action = WMTStoreActionStore;
  encoder->render_target_count = std::max<uint32_t>(encoder->render_target_count, index + 1);
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->textureType() == WMTTextureType3D
                                            ? (texture->depth(viewId) - depth_plane)
                                            : texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setDepthStencilAttachment(
    const Rc<Texture> &texture, uint64_t viewId, uint32_t dsv_flag
) {
  auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
  if (dsv_flag & 1) {
    encoder->depth.attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
    encoder->depth.load_action = WMTLoadActionLoad;
    encoder->depth.store_action = WMTStoreActionStore;
  }
  if (dsv_flag & 2) {
    encoder->stencil.attachment = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write);
    encoder->stencil.load_action = WMTLoadActionLoad;
    encoder->stencil.store_action = WMTStoreActionStore;
  }
  encoder->dsv_planar_flags = dsv_flag;
  encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
  encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
  encoder->render_target_array_length = texture->arrayLength(viewId);
  encoder->default_raster_sample_count = texture->sampleCount();
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setRenderPSO(WMT::RenderPipelineState pso) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setpso>();
  cmd.type = WMTRenderCommandSetPSO;
  cmd.pso = pso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setViewport(WMTViewport viewport) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setviewport>();
  cmd.type = WMTRenderCommandSetViewport;
  cmd.viewport = viewport;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setDepthStencilState(WMT::DepthStencilState dsso) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
  cmd.type = WMTRenderCommandSetDepthStencilState;
  cmd.depth_stencil_state = dsso;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setScissorRect(WMTScissorRect rect) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setscissorrect>();
  cmd.type = WMTRenderCommandSetScissorRect;
  cmd.scissor_rect = rect;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setStencilReference(uint8_t stencil_ref) {
  auto &cmd = ctx.encodeRenderCommand<wmtcmd_render_setstencilref>();
  cmd.type = WMTRenderCommandSetStencilRef;
  cmd.stencil_ref = cmd.back_stencil_ref = stencil_ref;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::setFragmentTexture(
    uint32_t index, const Rc<Texture> &texture, uint64_t viewId
) {
  auto &settex = ctx.encodeRenderCommand<wmtcmd_render_settexture>();
  settex.type = WMTRenderCommandSetFragmentTexture;
  settex.texture = ctx.access<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Read).texture;
  settex.index = index;
}

template <>
void *
SimpleCommandContext<ArgumentEncodingContext>::setFragmentBytes(uint32_t index, uint32_t length) {
  auto &setmeta = ctx.encodeRenderCommand<wmtcmd_render_setbytes>();
  setmeta.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx.allocate_cpu_heap(length, 16);
  setmeta.bytes.set(temp);
  setmeta.length = length;
  setmeta.index = index;
  return temp;
}

template <>
void
SimpleCommandContext<ArgumentEncodingContext>::draw(
    WMTPrimitiveType primitive, uint32_t vertex_start, uint32_t vertex_count, int32_t base_instance,
    uint32_t instance_count
) {
  auto &draw = ctx.encodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = primitive;
  draw.vertex_start = vertex_start;
  draw.vertex_count = vertex_count;
  draw.base_instance = base_instance;
  draw.instance_count = instance_count;
}

void
ArgumentEncodingContext::countComputePipelineStatistics(
    WMTSize groups, WMT::Buffer arguments, uint64_t arguments_offset
) {
  if (pipeline_queries_.empty())
    return;
  if (!statistics_page_ || statistics_offset_ + sizeof(PipelineStatisticsDispatch) > statistics_page_->length()) {
    statistics_page_ = new Buffer(MULLION_PAGE_SIZE, device_);
    Flags<BufferAllocationFlag> flags;
#ifdef __i386__
    flags.set(BufferAllocationFlag::CpuPlaced);
#endif
    statistics_page_->rename(statistics_page_->allocate(flags));
    statistics_offset_ = 0;
  }
  auto allocation = statistics_page_->current();
  retainAllocation(allocation);
  auto encoder = static_cast<ComputeEncoderData *>(encoder_current);
  auto size = encoder->threadgroup_size;
  auto count = reinterpret_cast<PipelineStatisticsDispatch *>(
      static_cast<char *>(allocation->mappedMemory(0)) + statistics_offset_);
  auto threads = uint64_t(size.width) * size.height * size.depth;
  *count = {threads * groups.width * groups.height * groups.depth, threads};
  for (auto &query : pipeline_queries_)
    query->dispatch_statistics.emplace_back(statistics_page_, statistics_offset_);
  auto offset = statistics_offset_;
  statistics_offset_ += sizeof(PipelineStatisticsDispatch);
  if (!arguments)
    return;
  SimpleCommandContext<ArgumentEncodingContext> ctx{*this};
  if (!dispatch_statistics_pso_)
    dispatch_statistics_pso_ = ctx.getComputePipeline("pipeline_statistics_dispatch");
  if (!dispatch_statistics_pso_)
    abort();
  ctx.setComputePSO(dispatch_statistics_pso_, {1, 1, 1});
  ctx.setComputeBuffer(kCustomBufferArgumentIndex0, allocation->buffer(), offset);
  ctx.setComputeBuffer(kCustomBufferArgumentIndex1, arguments, arguments_offset);
  ctx.dispatch({1, 1, 1});
  // the arguments may be overwritten by the application dispatch (D3D11.3 20.4.7).
  auto &barrier = encodeComputeCommand<wmtcmd_compute_memory_barrier>();
  barrier.type = WMTComputeCommandMemoryBarrier;
  barrier.scope = WMTBarrierScopeBuffers;
  ctx.setComputePSO(encoder->last_pso, size);
}

} // namespace mullion