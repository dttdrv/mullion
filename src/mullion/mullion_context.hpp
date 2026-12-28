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

#pragma once

#include "Metal.hpp"
#include "mullion_buffer.hpp"
#include "mullion_command.hpp"
#include "mullion_command_clear.hpp"
#include "mullion_counter.hpp"
#include "mullion_pass.hpp"
#include "mullion_query.hpp"
#include "mullion_presenter.hpp"
#include "mullion_residency.hpp"
#include "mullion_ring_bump_allocator.hpp"
#include "mullion_sampler.hpp"
#include "mullion_scaler.hpp"
#include "mullion_statistics.hpp"
#include "mullion_texture.hpp"
#include "log/log.hpp"
#include "rc/util_rc_ptr.hpp"
#include "../airconv/airconv_public.h"
#include <atomic>
#include <bit>
#include <cassert>
#include <limits>
#include <mutex>
#include <span>

#define MULLION_UNREACHABLE __builtin_unreachable();

namespace mullion {

constexpr size_t kCommandChunkCPUHeapSize = 0x400000;
constexpr size_t kCommandChunkGPUHeapSize = 0x400000;
constexpr size_t kEncodingContextCPUHeapSize = 0x100000;
constexpr size_t kEncodingContextCPUHeapLifetime = 600;

constexpr auto kIntrapassControlBitIgnoreUAVWaW = 1ull << 1;

inline std::size_t
align_forward_adjustment(const void *const ptr, const std::size_t &alignment) noexcept {
  const auto iptr = reinterpret_cast<std::uintptr_t>(ptr);
  const auto aligned = (iptr - 1u + alignment) & -alignment;
  return aligned - iptr;
}

inline void *
ptr_add(const void *const p, const std::uintptr_t &amount) noexcept {
  return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(p) + amount);
}

constexpr unsigned kStages = unsigned(PipelineStage::Compute) + 1;
constexpr unsigned kSamplerBindings = std::numeric_limits<decltype(MTL_SHADER_REFLECTION::SamplerSlotMask)>::digits;
constexpr unsigned kSRVBindings = std::numeric_limits<decltype(MTL_SHADER_REFLECTION::SRVSlotMaskLo)>::digits +
                                  std::numeric_limits<decltype(MTL_SHADER_REFLECTION::SRVSlotMaskHi)>::digits;
constexpr unsigned kUAVBindings = std::numeric_limits<decltype(MTL_SHADER_REFLECTION::UAVSlotMask)>::digits;
constexpr unsigned kStreamOutputSlots = 4;

// recorded vertex and constant bindings borrow the buffer: the pass that records them holds it
struct VertexBufferBinding {
  Buffer *buffer;
  unsigned offset;
  unsigned stride;
};

// vertex fetch and indirect commands index the packed table by the number of lower slots in the layout.
struct alignas(16) VertexBufferEntry {
  uint64_t buffer_handle;
  uint32_t stride;
  uint32_t length;

  static constexpr size_t
  table_size(uint32_t slots) {
    return sizeof(VertexBufferEntry) * std::popcount(slots);
  }
};

// a recorded binding names the buffer, not the allocation a prior discard gave it
struct ConstantBufferBinding {
  Buffer *buffer;
  unsigned first;
  unsigned count;
};

struct ResourceViewBinding {
  uint64_t viewId;
  Rc<Buffer> buffer;
  Rc<Texture> texture;
  BufferSlice slice;
};

struct ResourceViewUpdate {
  PipelineStage stage;
  unsigned slot;
  ResourceViewBinding binding;
};

struct UnorderedAccessViewBinding : ResourceViewBinding {
  Rc<Counter> counter;
  uint64_t w_range;
};

// a stream output target and its filled size, which the next draw appends at
struct StreamOutputBinding {
  Rc<Buffer> buffer;
  Rc<Counter> filled;
};

class AsyncPresenter;

struct PresentData : EncoderData {
  WMT::Reference<WMT::Texture> backbuffer;
  Rc<Presenter> presenter;
  Rc<AsyncPresenter> async_presenter;
  uint32_t sync_interval;
  double after;
  Presenter::PresentState state;
};

struct SpatialUpscaleData : EncoderData {
  WMT::Reference<WMT::Texture> backbuffer;
  WMT::Reference<WMT::Texture> upscaled;
  Rc<SpatialScaler> scaler;
};

struct SignalEventData : EncoderData {
  WMT::Reference<WMT::Event> event;
  uint64_t value;
};

struct WaitForEventData : EncoderData {
  WMT::Reference<WMT::Event> event;
  uint64_t value;
};

struct SampleTimestampData: EncoderData {
  uint64_t readback_index;
};

struct TemporalUpscaleData : EncoderData {
  WMT::Reference<WMT::Texture> input;
  WMT::Reference<WMT::Texture> output;
  WMT::Reference<WMT::Texture> depth;
  WMT::Reference<WMT::Texture> motion_vector;
  WMT::Reference<WMT::Texture> exposure;
  Rc<TemporalScaler> scaler;
  WMTFXTemporalScalerProps props;
};

template <PipelineKind kind>
constexpr MULLION_RESOURCE_RESIDENCY
GetResidencyMask(PipelineStage type, bool read, bool write) {
  switch (type) {
  case PipelineStage::Vertex:
    if constexpr (kind == PipelineKind::Tessellation)
      return (read ? MULLION_RESOURCE_RESIDENCY_OBJECT_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
             (write ? MULLION_RESOURCE_RESIDENCY_OBJECT_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
    else if constexpr (kind == PipelineKind::Geometry)
      return (read ? MULLION_RESOURCE_RESIDENCY_OBJECT_GS_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
             (write ? MULLION_RESOURCE_RESIDENCY_OBJECT_GS_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
    else
      return (read ? MULLION_RESOURCE_RESIDENCY_VERTEX_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
             (write ? MULLION_RESOURCE_RESIDENCY_VERTEX_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Pixel:
    return (read ? MULLION_RESOURCE_RESIDENCY_FRAGMENT_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
           (write ? MULLION_RESOURCE_RESIDENCY_FRAGMENT_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Hull:
    return (read ? MULLION_RESOURCE_RESIDENCY_OBJECT_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
           (write ? MULLION_RESOURCE_RESIDENCY_OBJECT_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Geometry:
    return (read ? MULLION_RESOURCE_RESIDENCY_MESH_GS_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
           (write ? MULLION_RESOURCE_RESIDENCY_MESH_GS_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Domain:
    return (read ? MULLION_RESOURCE_RESIDENCY_MESH_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
           (write ? MULLION_RESOURCE_RESIDENCY_MESH_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Compute:
    return (read ? MULLION_RESOURCE_RESIDENCY_READ : MULLION_RESOURCE_RESIDENCY_NULL) |
           (write ? MULLION_RESOURCE_RESIDENCY_WRITE : MULLION_RESOURCE_RESIDENCY_NULL);
  }
  MULLION_UNREACHABLE;
}

enum MULLION_ENCODER_LIST_OP {
  MULLION_ENCODER_LIST_OP_SWAP = 0,
  MULLION_ENCODER_LIST_OP_SYNCHRONIZE = 1,
};

class CommandQueue;

struct AllocatedTempBufferSlice {
  WMT::Buffer gpu_buffer;
  uint64_t offset;
  uint64_t gpu_address;
};

inline void
AppendBufferOffset(auto &heap, EncoderData *current, WMTRenderStages stage, uint8_t index, uint64_t offset) {
  assert(current->type == EncoderType::Render);
  auto pass = static_cast<RenderEncoderData *>(current);
  auto tail = pass->cmd_tail;
  auto moves = tail->type == WMTRenderCommandSetBufferOffsets
                   ? reinterpret_cast<wmtcmd_render_setbufferoffsets *>(tail)
                   : nullptr;
  if (!moves || moves->count == std::size(moves->slots)) {
    moves = &AppendCommand<wmtcmd_render_setbufferoffsets>(pass->cmd_tail, heap);
    moves->type = WMTRenderCommandSetBufferOffsets;
    moves->count = 0;
    ++pass->commands;
  }
  moves->slots[moves->count] = {stage, index};
  moves->offsets[moves->count++] = offset;
}

inline void
AppendDirectDraw(
    auto &heap, RenderEncoderData *pass, void *base, RecordingRange &space, WMTPrimitiveType primitive, WMTDirectDraw draw
) {
  // only the last allocation in the current block can grow. the pass may already have crossed a block boundary.
  auto tail = pass->cmd_tail;
  if (tail->type == WMTRenderCommandSetBufferOffsets) {
    auto moves = reinterpret_cast<wmtcmd_render_setbufferoffsets *>(tail);
    static_assert(alignof(WMTDirectDraw) <= alignof(wmtcmd_render_setbufferoffsets));
    if (space.offset >= sizeof(*moves) && ptr_add(base, space.offset - sizeof(*moves)) == moves &&
        space.take(sizeof(draw), alignof(WMTDirectDraw))) {
      memcpy(moves + 1, &draw, sizeof(draw));
      moves->type = WMTRenderCommandDrawWithOffsets;
      moves->primitive_type = primitive;
      return;
    }
  }
  auto &cmd = AppendCommand<wmtcmd_render_draw>(pass->cmd_tail, heap);
  cmd.type = WMTRenderCommandDraw;
  cmd.primitive_type = primitive;
  cmd.vertex_start = draw.vertex_start;
  cmd.vertex_count = draw.vertex_count;
  cmd.base_instance = draw.base_instance;
  cmd.instance_count = draw.instance_count;
}

class ArgumentEncodingContext {
  friend struct PassRecorder<ArgumentEncodingContext>;
  template <typename Command, typename Context>
  friend Command &RecordCommand(Context &ctx, decltype(Command::type) type);
  static constexpr CommandModel command_model = CommandModel::Implicit;
private:
  // before the commands below, which make their pipelines from it as they are constructed
  WMT::Device device_;
  CommandQueue &queue_;
  template <PipelineStage stage> void track(GenericAccessTracker &tracker, int flags);

public:
  template <PipelineStage stage>
  void
  trackBuffer(BufferAllocation *allocation, int flags) {
    retainAllocation(allocation);
    if (allocation->flags().test(BufferAllocationFlag::GpuReadonly))
      return;
    auto &tracker = allocation->fenceTrackers[allocation->currentSuballocation()];
    track<stage>(tracker, flags);
  }

public:
  template<PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Buffer *buffer, uint64_t offset, unsigned length, int flags) {
    auto allocation = buffer->current();
    trackBuffer<stage>(allocation, flags);
    return {allocation, allocation->currentSuballocationOffset()};
  }

  template<PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Buffer> const &buffer, uint64_t offset, unsigned length, int flags) {
    return access<stage>(buffer.ptr(), offset, length, flags);
  }

  template<PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferView &, uint64_t>
  accessView(Rc<Buffer> const &buffer, uint64_t viewId, int flags, uint64_t first) {
    auto allocation = buffer->current();
    trackBuffer<stage>(allocation, flags);
    auto texel = first + allocation->currentSuballocationOffset(buffer->view_(viewId, allocation).suballocation_texel);
    return buffer->view_(viewId, allocation, texel);
  }

  template<PipelineStage stage = PipelineStage::Compute>
  WMT::Texture
  access(Rc<Texture> const &texture, unsigned level, unsigned slice, int flags) {
    auto allocation = texture->current();
    retainAllocation(allocation);
    if (!allocation->flags().test(TextureAllocationFlag::GpuReadonly)) {
      if (likely(allocation->flags().test(TextureAllocationFlag::ShaderReadonly))) {
        track<stage>(allocation->fenceTrackers[0], flags);
      } else {
        auto &tracker = allocation->fenceTrackers[slice * allocation->descriptor->miplevelCount() + level];
        track<stage>(tracker, flags);
      }
    }
    return allocation->texture();
  }

  template<PipelineStage stage = PipelineStage::Compute>
  TextureView &
  access(Rc<Texture> const &texture, uint64_t viewId, int flags) {
    assert(viewId);
    auto &view = texture->view(viewId);
    trackTexture<stage>(view, flags);
    return view;
  }

  template <PipelineStage stage>
  void
  trackTexture(TextureView &view, int flags) {
    auto allocation = view.allocation;
    retainAllocation(allocation);
    if (allocation->flags().test(TextureAllocationFlag::GpuReadonly))
      return;
    forEachTracker(view, [&](auto &tracker) { track<stage>(tracker, flags); });
  }

  template <typename Fn>
  static void
  forEachTracker(TextureView &view, Fn &&fn) {
    auto allocation = view.allocation;
    if (likely(allocation->flags().test(TextureAllocationFlag::ShaderReadonly)))
      return fn(allocation->fenceTrackers[0]);
    const auto &key = view.key;
    for (unsigned slice = key.array_start; slice < key.array_end; slice++)
      for (unsigned level = key.mip_start; level < key.mip_end; level++)
        fn(allocation->fenceTrackers[slice * key.mip_count + level]);
  }

  CounterAllocation *getCounterAllocation(Rc<Counter> const &counter);

  template <PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Counter> const &counter, Rc<Buffer> const &buffer_to_synchronize) {
    auto allocation = getCounterAllocation(counter);
    retainAllocation(allocation);
    trackBuffer<stage>(buffer_to_synchronize->current(), ResourceAccess::Read);
    return {allocation->buffer(), allocation->offset()};
  }

  template <PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Counter> const &counter) {
    auto allocation = getCounterAllocation(counter);
    retainAllocation(allocation);
    return {allocation->buffer(), allocation->offset()};
  }

  template <PipelineStage stage>
  void
  bindSampler(unsigned slot, Sampler *sampler) {
    sampler_[unsigned(stage)][slot] = sampler;
  }

  void
  bindViews(std::span<const ResourceViewUpdate> changes) {
    for (auto &change : changes)
      resview_[unsigned(change.stage)][change.slot] = &change.binding;
  }

  template <PipelineStage stage>
  void
  bindOutputBuffer(unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, Rc<Counter> &&counter, BufferSlice slice) {
    static_assert(stage == PipelineStage::Compute || stage == PipelineStage::Pixel);
    auto &outputs = stage == PipelineStage::Compute ? cs_uav_ : om_uav_;
    outputs[slot] = {{viewId, std::move(buffer), {}, slice}, std::move(counter), 0};
  }

  template <PipelineStage stage>
  void
  bindOutputTexture(unsigned slot, Rc<Texture> &&texture, uint64_t viewId, uint64_t w_range) {
    static_assert(stage == PipelineStage::Compute || stage == PipelineStage::Pixel);
    auto &outputs = stage == PipelineStage::Compute ? cs_uav_ : om_uav_;
    outputs[slot] = {{viewId, {}, std::move(texture), {}}, {}, w_range};
  }

  void bindStreamOutputBuffer(unsigned slot, Rc<Buffer> &&buffer, Rc<Counter> &&filled) {
    so_[slot] = {std::move(buffer), std::move(filled)};
  }

  // a geometry pipeline's draw with stream output (SM50_STREAM_OUTPUT_TARGETS): `draw` encodes it, and it runs twice,
  // once counting each geometry invocation's primitives (at most `invocations` per object threadgroup) and, after a
  // barrier, again writing them. no `warps` is an indirect draw's, whose object threadgroups and scratch the GS
  // dispatch marshal sets. a tessellated draw's object threadgroups have `workloads` each, of `invocations` each.
  // returns the targets' GPU address
  template <typename Draw>
  uint64_t
  encodeStreamOutputDraw(uint32_t warps, uint32_t instances, uint32_t invocations, Draw &&draw, uint32_t workloads = 0) {
    auto encoder = currentRenderEncoder();
    auto [offset, address] = encodeStreamOutputTargets(warps, instances, invocations, workloads);
    for (auto type : {WMTRenderCommandSetObjectBuffer, WMTRenderCommandSetMeshBuffer}) {
      auto &cmd = RecordCommand<wmtcmd_render_setbuffer>(*this, type);
      cmd.buffer = encoder->so_targets;
      cmd.offset = offset;
      cmd.index = SM50_BINDING_INDEX_STREAM_OUTPUT0;
    }
    auto pass = [&](WMT::RenderPipelineState pso, WMTRenderStages written_before) {
      auto &set = RecordCommand<wmtcmd_render_setpso>(*this, WMTRenderCommandSetPSO);
      set.pso = pso;
      draw();
      auto &barrier = RecordCommand<wmtcmd_render_memory_barrier>(*this, WMTRenderCommandMemoryBarrier);
      barrier.scope = WMTBarrierScopeBuffers;
      // a tessellated draw's object stage writes the filled sizes
      barrier.stages_after = WMTRenderStagePreRaster;
      barrier.stages_before = written_before;
    };
    pass(encoder->so_count_pso, WMTRenderStagePreRaster);
    // the next draw may read what this one wrote, as vertices or filled sizes
    pass(encoder->last_pso, WMTRenderStages(WMTRenderStagePreRaster | WMTRenderStageFragment));
    return address;
  }

  void
  bindIndexBuffer(Rc<Buffer> &&buffer) {
    ibuf_ = std::move(buffer);
  }

  std::pair<WMT::Buffer, uint64_t>
  currentIndexBuffer() {
    // because of indirect draw, we can't predicate the accessed buffer range
    auto [ibuf_alloc, offset] = access<PipelineStage::Vertex>(ibuf_, 0, ibuf_->length(), ResourceAccess::Read);
    return {ibuf_alloc->buffer(), offset};
  };

  void clearState() {
    ibuf_ = {};
    sampler_ = {{}};
    resview_ = {{}};
    om_uav_ = {{}};
    cs_uav_ = {{}};
    so_ = {{}};
  }

  template <PipelineStage stage, PipelineKind kind>
  void encodeBufferOffset(uint64_t offset, unsigned index, unsigned index2);
  template <PipelineKind kind>
  void encodeVertexBuffers(std::span<const VertexBufferBinding> bindings, uint64_t argument_buffer_offset);
  template <PipelineStage stage, PipelineKind kind>
  void encodeConstantBuffers(
      std::span<const ConstantBufferBinding> bindings, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
      uint64_t argument_buffer_offset
  );
  template <PipelineStage stage, PipelineKind kind>
  void encodeShaderResources(
      const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments,
      uint64_t argument_buffer_offset
  );
  // the targets' offset in the encoder's `so_targets`, and their GPU address
  std::pair<uint64_t, uint64_t>
  encodeStreamOutputTargets(uint32_t warps, uint32_t instances, uint32_t invocations, uint32_t workloads);
  // made by the first tessellation pipeline's worker, bound once per render pass
  bool prepareTessellationTemplates();
  void encodeTessellationTemplates();
  mullion::mutex tessellation_templates_lock_;
  WMT::Reference<WMT::Buffer> tessellation_templates_;
  uint64_t tessellation_templates_encoder_ = ~0ull;

  // per stream, the primitives stream output has written and those it would have with room (D3D11_QUERY_DATA_SO_STATISTICS),
  // counted on by every draw; a query is the difference between two copies of it
  const Rc<Buffer> &
  streamOutputStatistics() {
    return so_statistics_;
  }

  void retainAllocation(Allocation* allocation);

  // the chunk's command buffer uses D3D11's residency set (mullion_heartbeat.hpp): encoders name only what is not in it
  bool uses_residency_set = false;
  bool resident(bool kept) const { return uses_residency_set && kept; }

  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(WMT::Resource resource, MULLION_RESOURCE_RESIDENCY requested) {
    if constexpr (stage == PipelineStage::Compute) {
      auto &cmd = RecordCommand<wmtcmd_compute_useresource>(*this, WMTComputeCommandUseResource);
      cmd.resource = resource;
      cmd.usage = GetUsageFromResidencyMask(requested);
    } else {
      auto &cmd = RecordCommand<wmtcmd_render_useresource>(*this, WMTRenderCommandUseResource);
      cmd.resource = resource;
      cmd.usage = GetUsageFromResidencyMask(requested);
      cmd.stages = GetStagesFromResidencyMask(requested);
    }
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(BufferAllocation *allocation, bool read, bool write) {
    if (resident(allocation->kept()))
      return;
    MULLION_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    if (CheckResourceResidency(allocation->residencyState, currentEncoder()->id, requested))
      makeResident<stage, kind>(allocation->buffer(), requested);
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Counter *counter) {
    makeResident<stage, kind>(getCounterAllocation(counter)->buffer(), true, true);
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Buffer *buffer, bool read = true, bool write = false) {
    makeResident<stage, kind>(buffer->current(), read, write);
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Buffer *buffer, BufferView &view, bool read, bool write) {
    if (resident(buffer->current()->kept()))
      return;
    MULLION_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    if (CheckResourceResidency(view.residency, currentEncoder()->id, requested))
      makeResident<stage, kind>(view.texture, requested);
  }
  template <PipelineStage stage, PipelineKind kind, typename View>
  void encodeResourceView(const MTL_SM50_SHADER_ARGUMENT &arg, const View &binding, uint64_t *entry);

  void
  drawPrimitives(WMTPrimitiveType primitive, WMTDirectDraw draw) {
    AppendDirectDraw(*this, currentRenderEncoder(), cpu_buffer_, cpu_space_, primitive, draw);
  }

  std::atomic_uint64_t indirect_geometry_bound{1};
  uint64_t indirectGeometryBound(uint32_t invocations);

  void
  encodeGSDispatchArgumentsMarshal(
      WMT::Buffer draw_args, uint64_t draw_args_resource_id, uint32_t draw_args_offset, uint32_t vertex_count_per_warp,
      WMT::Buffer dispatch_args, uint64_t dispatch_args_resource_id, uint32_t write_offset, uint64_t max_object_threadgroups,
      uint32_t parts, uint64_t origins_va, uint64_t so_targets_va = 0, uint32_t so_invocations = 0,
      uint32_t control_points = 0, uint32_t patch_per_group = 0, uint32_t so_workloads = 0
  ) {
    assert(encoder_current->type == EncoderType::Render);
    auto data = static_cast<RenderEncoderData *>(encoder_current);
    data->gs_arg_marshal_tasks.push_back(
        {draw_args, draw_args_resource_id + draw_args_offset, max_object_threadgroups, dispatch_args,
         dispatch_args_resource_id + write_offset, vertex_count_per_warp, parts, origins_va,
         so_targets_va ? data->so_targets : WMT::Buffer{}, so_targets_va, so_invocations, control_points,
         patch_per_group, so_workloads}
    );
  }

  void
  encodeDrawAutoArgumentsMarshal(DrawAutoArgumentsMarshal &&task) {
    assert(encoder_current->type == EncoderType::Render);
    static_cast<RenderEncoderData *>(encoder_current)->draw_auto_marshal_tasks.push_back(std::move(task));
  }

  void
  encodeTSDispatchArgumentsMarshal(
      WMT::Buffer draw_args, uint64_t draw_args_resource_id, uint32_t draw_args_offset, uint32_t control_point_count,
      uint32_t patch_per_group, uint32_t parts, WMT::Buffer dispatch_args, uint64_t dispatch_args_resource_id,
      uint32_t write_offset, uint64_t max_object_threadgroups
  ) {
    assert(encoder_current->type == EncoderType::Render);
    auto data = static_cast<RenderEncoderData *>(encoder_current);
    data->ts_arg_marshal_tasks.push_back(
        {draw_args, draw_args_resource_id + draw_args_offset, max_object_threadgroups, dispatch_args,
         dispatch_args_resource_id + write_offset, control_point_count, patch_per_group, parts}
    );
  }

  template <typename T>
  T *
  allocate() {
    auto data = new (AllocateCPUHeap(sizeof(T), alignof(T))) T();
    if constexpr (std::is_base_of_v<EncoderData, T>)
      if (!events.empty())
        data->event_path = strcpy(static_cast<char *>(AllocateCPUHeap(events.size() + 1, 1)), events.c_str());
    return data;
  };

  // the path of the application's open events, which the passes begun in them carry; it outlives a chunk, so each
  // pass carries a copy in the chunk's memory
  std::string events;

  void present(
      Rc<Texture> &texture, TextureViewKey view, Rc<Presenter> &presenter, double after, Presenter::PresentState state,
      const Rc<AsyncPresenter> &async_presenter, uint32_t sync_interval
  );
  void copyBufferRenderTarget(const Rc<Texture> &texture, bool load);

  void upscale(Rc<Texture> &texture, TextureViewKey view, Rc<Texture> &upscaled, Rc<SpatialScaler> &scaler);

  void upscaleTemporal(
      Rc<Texture> &input, Rc<Texture> &output, Rc<Texture> &depth, Rc<Texture> &motion_vector, TextureViewKey mvViewId,
      Rc<Texture> &exposure, Rc<TemporalScaler> &scaler, const WMTFXTemporalScalerProps &props
  );

  void signalEvent(uint64_t value);
  void signalEvent(WMT::Reference<WMT::Event> &&event, uint64_t value);
  void waitEvent(WMT::Reference<WMT::Event> &&event, uint64_t value);

  uint64_t
  nextEncoderId() {
    return encoder_id_++;
  };

  void clearColor(
      Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned depthPlane, WMTClearColor color
  );
  void clearDepthStencil(
      Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned flag, float depth, uint8_t stencil
  );
  void resolveTexture(Rc<Texture> &&src, TextureViewKey src_view, Rc<Texture> &&dst, TextureViewKey dst_view);

  RenderEncoderData *startRenderPass(
      uint8_t dsv_planar_flags, uint8_t dsv_readonly_flags, uint8_t render_target_count, uint64_t argument_buffer_size
  );
  EncoderData *startComputePass(uint64_t argument_buffer_size);
  EncoderData *startBlitPass();

  void endPass();
  // DiscardResource or DiscardView of a whole texture (D3D11): the render pass that drew it last, with no encoder
  // after it, stores none of it (a 4x target resolved there resolves without its samples), and the next pass loads none
  // of it while no encoder came between (discarded)
  void discardTexture(Texture *texture);
  bool discarded(const TextureAllocation *allocation) const {
    return !discarded_.empty() && discard_last_ == encoder_last &&
           std::find(discarded_.begin(), discarded_.end(), allocation) != discarded_.end();
  }

  constexpr EncoderData *
  currentEncoder() {
    assert(encoder_current);
    return encoder_current;
  }

  constexpr uint64_t
  currentEncoderId() {
    assert(encoder_current);
    return encoder_current->id;
  }

  constexpr RenderEncoderData *
  currentRenderEncoder() {
    assert(encoder_current && encoder_current->type == EncoderType::Render);
    return static_cast<RenderEncoderData *>(encoder_current);
  }

  void *
  AllocateCPUHeap(size_t size, size_t alignment) {
    if (auto at = cpu_space_.take(size, alignment))
      return ptr_add(cpu_buffer_, *at);
    if (++current_buffer_chunk_ == cpu_buffer_chunks_.size())
      cpu_buffer_chunks_.push_back({std::max(size, kEncodingContextCPUHeapSize)});
    auto &block = cpu_buffer_chunks_[current_buffer_chunk_];
    if (size > block.capacity)
      block = chunk{size};
    block.underused_times = 0;
    cpu_space_ = {size, block.capacity};
    cpu_buffer_ = block.ptr.get();
    return cpu_buffer_;
  }

  template <typename T, bool ComputeCommandEncoder = false>
  T *
  getMappedArgumentBuffer(size_t offset) {
    if constexpr (ComputeCommandEncoder)
      return reinterpret_cast<T *>(
          (char *)static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf_mapping + offset
      );
    return reinterpret_cast<T *>(
        (char *)static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf_mapping + offset
    );
  }

  template <bool ComputeCommandEncoder = false>
  uint64_t
  getFinalArgumentBufferOffset(size_t offset) {
    if constexpr (ComputeCommandEncoder)
      return static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf_offset + offset;
    return static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf_offset + offset;
  }

  template <bool ComputeCommandEncoder = false>
  WMT::Buffer
  getFinalArgumentBuffer() {
    if constexpr (ComputeCommandEncoder)
      return static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf;
    return static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf;
  }

  std::pair<WMT::Buffer , size_t> allocateTempBuffer(size_t size, size_t alignment);
  
  AllocatedTempBufferSlice allocateTempBuffer1(size_t size, size_t alignment);

  template <bool Profile, typename CommandBuffer>
  QueryReadbacks flushCommands(CommandBuffer cmdbuf, uint64_t seqId);

  uint64_t currentSeqId() {return seq_id_;}


  CommandQueue& queue() { return queue_;}

  void
  $$setEncodingContext(uint64_t seq_id);

  void bumpVisibilityResultOffset();
  void beginVisibilityResultQuery(Rc<VisibilityResultQuery> &&query);
  void endVisibilityResultQuery(Rc<VisibilityResultQuery> &&query);
  // the next draw counts in a segment of its own, not in the one the draws before it counted in
  void splitVisibilityResult();
  bool pipelineStatisticsActive() const { return !pipeline_queries_.empty(); }
  void countPipelineStatistics(PipelineStatisticsDraw draw);
  void countComputePipelineStatistics(WMTSize groups, WMT::Buffer arguments = {}, uint64_t arguments_offset = 0);
  void countPipelineStatistics(uint64_t vertices, uint64_t instances, std::pair<uint32_t, uint32_t> topology,
                               uint32_t index_stride = 0, uint64_t index_offset = 0, uint32_t start = 0,
                               uint64_t arguments = 0);
  // while the region of a deferred command list whose predicate skips its operations is replayed
  bool skips_predicated = false;

  Rc<VisibilityResultQuery> *deferred_visibility_queries = nullptr;
  Rc<TimestampQuery> *deferred_timestamp_queries = nullptr;
  void sampleTimestamp(Rc<TimestampQuery> &&query);

  void barrierOnQueue(WMT::Metal4CommandBuffer cmdbuf) {
    cmdbuf.orderAliases();
    // no encoder may follow it in this command buffer
    barrier_carried_ = true;
  }
  void barrierOnQueue(WMT::CommandBuffer cmdbuf) {
    barrier_index_++;
    cmdbuf.encodeSignalEvent(barrier_event_, barrier_index_);
    cmdbuf.encodeWaitForEvent(barrier_event_, barrier_index_);
  };

  void resolveComputePassBarrier();

  void resolveRenderPassBarrier();

  FrameStatistics frame;
#ifdef MULLION_DEBUG
  FrameHistory history;
#endif

  void
  setIntrapassBarrierControl(uint64_t control_bits) {
    intrapass_barrier_control_bits_ = control_bits;
  }

  ArgumentEncodingContext(CommandQueue &queue, WMT::Device device, InternalCommandLibrary &lib);

  uint32_t tess_num_output_control_point_element;
  uint32_t tess_threads_per_patch;
  // the object threadgroups that share a patch group's mesh threadgroups (tessellation_parts)
  uint32_t tess_parts;
  // the arguments of the last DrawAuto, which a second draw of it reads again
  AllocatedTempBufferSlice draw_auto_arguments;

  InternalCommandLibrary &lib;
  RGB32Copy<ArgumentEncodingContext> rgb32_copy_cmd{*this};
  EmulatedCommandContext emulated_cmd;
  ClearRTV<ArgumentEncodingContext> clear_rt_cmd;
  DepthStencilBlitContext blit_depth_stencil_cmd;
  ClearUAV<ArgumentEncodingContext> clear_uav_cmd;
  MTLFXMVScaleContext mv_scale_cmd;
  TileBarrierContext tile_barrier_cmd;

private:
  void dropOverwrittenStores(const ClearEncoderData &clear, TextureView &view);
  MULLION_ENCODER_LIST_OP checkEncoderRelation(EncoderData* former, EncoderData* latter);
  bool hasDataDependency(EncoderData* from, EncoderData* to);
  bool isEncoderSignatureMatched(RenderEncoderData* former, RenderEncoderData* latter);
  RenderEncoderColorAttachmentData *isClearColorSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);
  RenderEncoderDepthAttachmentData *isClearDepthSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);
  RenderEncoderStencilAttachmentData *isClearStencilSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);

  class ResolveSignatureMatchResult {
  public:
    RenderEncoderColorAttachmentData *src{};
    TextureViewRef dst{};
  };
  ResolveSignatureMatchResult isResolveSignatureMatched(RenderEncoderData *former, ResolveEncoderData *latter);

  Rc<Buffer> ibuf_;

  // the device keeps every sampler it made
  std::array<std::array<Sampler *, kSamplerBindings>, kStages> sampler_{};
  // borrowed from the commands until flush. the first use in a pass records every shader slot, including nulls.
  std::array<std::array<const ResourceViewBinding *, kSRVBindings>, kStages> resview_{};

  std::array<UnorderedAccessViewBinding, kUAVBindings> om_uav_;
  std::array<UnorderedAccessViewBinding, kUAVBindings> cs_uav_;

  std::array<StreamOutputBinding, kStreamOutputSlots> so_;
  Rc<Buffer> so_statistics_;
  // the scratch area render encoders' indirect draws with stream output share, one encoder after another, and the most
  // one needed that it did not have, which the GS dispatch marshal leaves for a later encoder to grow it by
  Rc<Buffer> so_scratch_;
  uint64_t so_scratch_budget_;
  BufferPages so_scratch_overflow_host_;
  WMT::Reference<WMT::Buffer> so_scratch_overflow_;
  uint64_t so_scratch_overflow_va_;
  uint64_t &
  scratchOverflow() const {
    return *static_cast<uint64_t *>(so_scratch_overflow_host_.get());
  }

  WMT::Reference<WMT::SamplerState> dummy_sampler_;
  WMTSamplerInfo dummy_sampler_info_;
  Rc<Buffer> dummy_cbuffer_;

  EncoderData encoder_head = {EncoderType::Null, nullptr, ~0ull};
  EncoderData *encoder_last = &encoder_head;
  EncoderData *encoder_current = nullptr;
  std::vector<const TextureAllocation *> discarded_;
  const EncoderData *discard_last_ = nullptr;
  unsigned encoder_count_ = 0;
  
  uint64_t encoder_id_ = kParityLane; // actually important to not start from 0
  std::array<WMT::Reference<WMT::Fence>, kParityLane> fence_pool_;
  union {
    std::array<wmtcmd_render_fence_op, 2 * kParityLane> render_fences_;
    std::array<wmtcmd_compute_fence_op, 2 * kParityLane> compute_fences_;
    std::array<wmtcmd_blit_fence_op, 2 * kParityLane> blit_fences_;
  };
  FenceLocalityCheck fence_locality_;

  uint64_t seq_id_;

  struct chunk {
    size_t capacity = kEncodingContextCPUHeapSize;
    HostBufferBlockAllocator::Block ptr = HostBufferBlockAllocator::allocate(capacity);
    size_t underused_times = 0;
  };
  std::vector<chunk> cpu_buffer_chunks_;
  uint32_t current_buffer_chunk_ = 0;
  void *cpu_buffer_;
  RecordingRange cpu_space_;

  VisibilityResultOffsetBumpState vro_state_;
  std::vector<Rc<VisibilityResultQuery>> ended_queries_;
  std::vector<Rc<VisibilityResultQuery>> occlusion_queries_;
  std::vector<Rc<VisibilityResultQuery>> pipeline_queries_;
  Rc<Buffer> statistics_page_;
  uint32_t statistics_offset_ = 0;
  WMT::ComputePipelineState statisticsDispatchPipeline();
  WMT::Reference<WMT::ComputePipelineState> dispatch_statistics_pso_;
  uint64_t visibility_result_size_;
  std::vector<uint64_t> visibility_result_offsets_;
  std::vector<uint64_t> pixel_segments_;
  TimestampQueryState timestamp_state_;

  WMT::Reference<WMT::Event> barrier_event_;
  uint64_t barrier_index_ = 0;
  bool barrier_carried_ = false;

  uint64_t intrapass_barrier_control_bits_ = 0;
};

template <PipelineStage stage>
inline void
ArgumentEncodingContext::track(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentRenderEncoder();
  auto id = current_encoder->encoder_id_vertex;
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusivePreRaster(
        id, current_encoder->fence_wait_vertex, barrier_state, flags & ResourceAccess::UAV
    );
  else
    tracker.accessSharedPreRaster(id, current_encoder->fence_wait_vertex, barrier_state);
}

template <>
inline void
ArgumentEncodingContext::track<PipelineStage::Compute>(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentEncoder();
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusive(
        currentEncoderId(), current_encoder->fence_wait, barrier_state, flags & ResourceAccess::UAV
    );
  else
    tracker.accessShared(currentEncoderId(), current_encoder->fence_wait, barrier_state);
}

template <>
inline void
ArgumentEncodingContext::track<PipelineStage::Pixel>(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentRenderEncoder();
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  auto &waits =
      flags & ResourceAccess::Attachment ? current_encoder->fence_wait : current_encoder->fence_wait_shader;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusiveFragment(currentEncoderId(), waits, barrier_state, flags & ResourceAccess::UAV);
  else
    tracker.accessSharedFragment(currentEncoderId(), waits, barrier_state);
}

} // namespace mullion
