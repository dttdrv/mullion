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

#include "mullion_command.hpp"
#include "mullion_deptrack.hpp"
#include <concepts>
#include <vector>

namespace mullion {

enum class PipelineStage { Vertex = 0, Pixel = 1, Geometry = 2, Hull = 3, Domain = 4, Compute = 5 };

enum class PipelineKind { Ordinary, Tessellation, Geometry };

enum class EncoderType {
  Null,
  Render,
  Compute,
  Blit,
  Clear,
  Resolve,
  Present,
  SpatialUpscale,
  SignalEvent,
  TemporalUpscale,
  WaitForEvent,
  SampleTimestamp,
  ResolveTimestamps,
  Predicate,
  Later,
  // the work so far completes before what follows starts
  Settle,
  ComputeParts,
  AccelerationStructure,
  // MetalFX (IMTLD3D12CommandListExt)
  Upscale,
};
// how many kinds there are: the last one's number and one
constexpr size_t kEncoderTypes = size_t(EncoderType::Upscale) + 1;

class MTLD3D12QueryHeap;

struct Stamp {
  MTLD3D12QueryHeap *heap;
  uint32_t query;
  Stamp *next;
};

// how a pass is ordered with the passes before it (MTLD3D12CommandQueue's PassSync):
// Ordered waits for all of them; Independent, a draw's or dispatch's pass right after another with nothing that orders
// work between (a barrier, a copy, a clear, a query...), waits only for what came before that ordering point; Shared
// is an Independent render pass that draws to what an earlier one since the ordering point drew to, whose pixels
// then wait for that one's
enum class PassOverlap : uint8_t {
  Ordered,
  Independent,
  Shared,
};

struct EncoderData {
  EncoderType type;
  EncoderData *next = nullptr;
  EncoderId id;
  FenceSet fence_wait;
  FenceSet fence_update;
  EncoderBarrierState barrier_state;
  // the path of the application's events the pass began in, each name ended by diag::kEventEnd (diag::events)
  const char *event_path = nullptr;
  Stamp *stamps = nullptr;
  PassOverlap overlap = PassOverlap::Ordered;
  // the commands recorded in a pass of draws, copies or dispatches, counted as they are recorded: what encoding it
  // costs (MTLD3D12CommandQueue's Commands)
  uint32_t commands = 0;
  // an Ordered render pass whose vertex stages need nothing the group of passes just before it wrote: only its
  // fragments wait for that group, and its vertices for the one before ("a GPU can run the vertex stage of a pass
  // while the fragment stage waits until another pass updates a fence", MTLFence)
  bool late = false;
};

struct GSDispatchArgumentsMarshal {
  WMT::Reference<WMT::Buffer> draw_arguments;
  uint64_t draw_arguments_va;
  uint64_t max_object_threadgroups;
  WMT::Buffer dispatch_arguments_buffer;
  uint64_t dispatch_arguments_va;
  uint32_t vertex_count_per_warp;
  // the Metal draws the draw is encoded as, and where each one's first object threadgroup and instance go, in the
  // dispatch arguments' buffer
  uint32_t parts;
  uint64_t origins_va;
  // an indirect draw's stream output: its targets, whose scratch the marshal gives it, and its invocations per object
  // threadgroup (see MullionGSDispatchMarshal)
  WMT::Buffer so_targets_buffer;
  uint64_t so_targets_va;
  uint32_t so_invocations;
  // a tessellated draw's instead (control_points not 0): its patches' control points and patch groups, its grid's
  // `parts`, and its stream output's workloads per object threadgroup, each of `so_invocations`
  uint32_t control_points = 0, patch_per_group = 0, so_workloads = 0;
};

// see MullionDrawAutoMarshal
struct DrawAutoArgumentsMarshal {
  WMT::Buffer filled_buffer;
  uint64_t filled_va;
  WMT::Buffer draw_arguments_buffer;
  uint64_t draw_arguments_va;
  WMT::Buffer warps_buffer;
  uint64_t warps_va;
  uint32_t offset;
  uint32_t stride;
  uint32_t vertex_count_per_warp;
};

struct TSDispatchArgumentsMarshal {
  WMT::Reference<WMT::Buffer> draw_arguments;
  uint64_t draw_arguments_va;
  uint64_t max_object_threadgroups;
  WMT::Buffer dispatch_arguments_buffer;
  uint64_t dispatch_arguments_va;
  uint32_t control_point_count;
  uint32_t patch_per_group;
  uint32_t parts;
};

struct RenderEncoderColorAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  struct WMTClearColor clear_color;
  TextureViewRef resolve_attachment;
  uint16_t resolve_level;
  uint16_t resolve_slice;
  uint32_t resolve_depth_plane;
};

struct RenderEncoderDepthAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  float clear_depth;
};

struct RenderEncoderStencilAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  uint8_t clear_stencil;
};

struct RenderEncoderData : EncoderData {
  EncoderData *previous;
  RenderEncoderData *previous_write = nullptr;
  std::array<RenderEncoderColorAttachmentData, 8> colors;
  RenderEncoderDepthAttachmentData depth;
  RenderEncoderStencilAttachmentData stencil;

  // the attachments `unread` picks, given the planes each is (a color is any), are not kept past the pass
  void dropStores(auto &&unread) {
    auto drop = [&](auto &target, unsigned planes) {
      if (!target.attachment || !unread(target, planes))
        return;
      if (target.store_action == WMTStoreActionStore)
        target.store_action = WMTStoreActionDontCare;
      else if (target.store_action == WMTStoreActionStoreAndMultisampleResolve)
        target.store_action = WMTStoreActionMultisampleResolve;
    };
    for (auto &color : colors)
      drop(color, ~0u);
    drop(depth, 1);
    drop(stencil, 2);
  }

  void discard(const TextureAllocation *allocation) {
    dropStores([&](auto &target, unsigned) { return target.attachment->allocation == allocation; });
  }

  uint8_t default_raster_sample_count;
  uint8_t center_samples = 0;
  // the pass's sample pattern (WMTRenderPassInfo)
  uint8_t programmed_samples = 0;
  std::array<WMTSamplePosition, std::size(WMTRenderPassInfo{}.sample_positions)> sample_positions{};
  uint16_t render_target_array_length;
  uint32_t render_target_height;
  uint32_t render_target_width;
  // a pass without attachments begun by a draw that rasterizes nothing (MTLD3D12GraphicsPipelineState's rasterless),
  // a pixel in size: one that is 16384 by 16384 costs the GPU most of a millisecond. a draw that rasterizes begins
  // another
  bool rasterless = false;
  std::vector<DrawAutoArgumentsMarshal> draw_auto_marshal_tasks;
  std::vector<GSDispatchArgumentsMarshal> gs_arg_marshal_tasks;
  std::vector<TSDispatchArgumentsMarshal> ts_arg_marshal_tasks;
  // a pass D3D12 makes appends to these as they are (PreDraw); D3D11 sets both itself
  wmtcmd_render_nop cmd_head{WMTRenderCommandNop};
  wmtcmd_base *cmd_tail = (wmtcmd_base *)&cmd_head;
  // compute commands that run before the pass: the resolvers of its indirect commands, whose commands it then runs
  wmtcmd_compute_nop before_head{WMTComputeCommandNop};
  wmtcmd_base *before_tail = (wmtcmd_base *)&before_head;
  // the pass's draw statistics counters, in blocks the pass zeroes together before it runs (FinishStatistics)
  struct StatisticsBlock *statistics = nullptr, *statistics_last = nullptr;
  // MULLION_D3D12_GPU_ERRORS: where each of the pass's indirect commands' resolvers keeps its largest numbers
  struct Most {
    const uint32_t *words;
    const struct IndirectRenderCommandData *call;
    Most *next;
  } *most;
  // where the resolvers of the pass's indirect commands leave those they left out: for a geometry command its object
  // threadgroups, for stream output (`scratch`) the scratch bytes it needed
  struct Omitted {
    WMT::Buffer buffer;
    uint64_t offset;
    uint64_t words;
    Omitted *next;
    bool scratch = false;
  } *omitted = nullptr;
  WMT::Buffer allocated_argbuf;
  uint64_t allocated_argbuf_offset;
  uint64_t encoder_id_vertex;
  FenceSet fence_wait_vertex;
  FenceSet fence_update_vertex;
  // the part of fence_wait that fragment shaders need, not the attachments, whose order a merged pass keeps
  FenceSet fence_wait_shader;
  void *allocated_argbuf_mapping;
  uint8_t dsv_planar_flags;
  uint8_t dsv_readonly_flags;
  uint8_t render_target_count;
  bool use_visibility_result = 0;
  obj_handle_t visibility_buffer = 0; // where active occlusion queries count (D3D12)
  size_t visibility_result_window = 0;
  uint64_t visibility_result_count = 0;
  // of WMT::kPassRectangles
  uint32_t scissors = 0, viewports = 0;
  bool use_tessellation = 0;
  bool use_geometry = 0;
  // D3D12: the depth bounds test is on where the pass ends
  bool depth_bounds = false;
  TileBarrierPSOKey tile_barrier_pso_key = {};
  WMT::RenderPipelineState last_pso = {};
  bool statistics_separate_rasterization = false;
  // under a pipeline statistics query: the bound pipeline's pixel shader runs are the samples its draws leave visible,
  // the last draw was counted so, and the draws' shaders have counters to add to
  bool visible_pixels = false, counted_visible_pixels = false, statistics_bound = false;
  // and whether its primitives reach the clipper
  bool clips = true;
  // the bound geometry pipeline's stream output counting pass and geometry instances, and the last draw's targets.
  // a tessellation pipeline's counting pass, and its workloads per object threadgroup and invocations per workload
  // (SM50StreamOutputTessellationScratch)
  WMT::RenderPipelineState so_count_pso = {};
  uint32_t so_geometry_instances = 1;
  uint32_t so_workloads = 0, so_workload_invocations = 0;
  // the bound geometry pipeline's mesh threadgroups per object threadgroup and primitive (MeshInstances)
  uint32_t geometry_mesh_instances = 0;
  // and the geometry shader invocations each of them runs (MeshInvocations)
  uint32_t geometry_mesh_invocations = 1;
  WMT::Buffer so_targets = {};
  // the scratch area the encoder's indirect draws with stream output share: its buffer, GPU address and size
  WMT::Buffer so_scratch = {};
  uint64_t so_scratch_va = 0;
  uint64_t so_scratch_size = 0;
  // a clear pass's: what another clear needs to join it (JoinableClear)
  uint8_t clear_sample_count = 0;
};

struct ComputeEncoderData : EncoderData {
  wmtcmd_compute_nop cmd_head;
  wmtcmd_base *cmd_tail;
  WMT::Buffer allocated_argbuf;
  uint64_t allocated_argbuf_offset;
  void *allocated_argbuf_mapping;
  WMT::ComputePipelineState last_pso = {};
  WMTSize threadgroup_size = {};
  // it dispatches rays, whose kernel reads the sparse buffer table even when there is none
  bool rays = false;
};

struct BlitEncoderData : EncoderData {
  wmtcmd_blit_nop cmd_head;
  wmtcmd_base *cmd_tail;
};

struct ClearEncoderData : EncoderData {
  union {
    WMTClearColor color;
    std::pair<float, uint8_t> depth_stencil;
  };
  TextureViewRef attachment;
  WMTPixelFormat format = WMTPixelFormatInvalid;
  unsigned clear_dsv;
  unsigned array_length;
  unsigned depth_plane = 0;
  unsigned width;
  unsigned height;

  ClearEncoderData() {}
};

struct ResolveEncoderData : EncoderData {
  TextureViewRef src;
  TextureViewRef dst;
  // the source is discarded or cleared after with nothing reading it between: its samples are not stored
  bool discards_src = false;
  // what the destination alone waits for: a render pass in it reads or writes the texture, so it cannot resolve into it
  FenceSet dst_wait;
};

template <typename Command>
Command &
AppendCommand(wmtcmd_base *&tail, auto &heap) {
  static_assert(offsetof(Command, next) == offsetof(wmtcmd_base, next));
  auto cmd = static_cast<Command *>(heap.AllocateCPUHeap(sizeof(Command), alignof(Command)));
  cmd->next.set(nullptr);
  tail->next.set(cmd);
  tail = reinterpret_cast<wmtcmd_base *>(cmd);
  return *cmd;
}

// the implicit context consumes its passes once. reusable lists also count work for the submission scheduler.
enum class CommandModel { Implicit, Explicit };

template <typename Command, typename Context>
Command &
RecordCommand(Context &ctx, decltype(Command::type) type) {
  auto pass = ctx.encoder_current;
  using Tag = decltype(Command::type);
  auto &tail = [&]() -> wmtcmd_base *& {
    if constexpr (std::same_as<Tag, WMTRenderCommandType>) {
      assert(pass->type == EncoderType::Render);
      return static_cast<RenderEncoderData *>(pass)->cmd_tail;
    } else if constexpr (std::same_as<Tag, WMTComputeCommandType>) {
      assert(pass->type == EncoderType::Compute);
      return static_cast<ComputeEncoderData *>(pass)->cmd_tail;
    } else {
      static_assert(std::same_as<Tag, WMTBlitCommandType>);
      assert(pass->type == EncoderType::Blit);
      return static_cast<BlitEncoderData *>(pass)->cmd_tail;
    }
  }();
  auto &command = AppendCommand<Command>(tail, ctx);
  command.type = type;
  if constexpr (Context::command_model == CommandModel::Explicit)
    ++pass->commands;
  return command;
}

// bytes of a buffer from `offset`
struct BufferPlace {
  obj_handle_t buffer;
  uint64_t offset = 0;
};
// rows of texels, or of blocks, in a buffer
struct BufferTexels {
  obj_handle_t buffer;
  uint64_t offset, bytes_per_row, bytes_per_image;
};
// texels of one level of one slice, from `origin`
struct TexturePlace {
  obj_handle_t texture;
  uint32_t level = 0, slice = 0;
  WMTOrigin origin = {};
  WMTBlitOption options = WMTBlitOptionNone;
};

template <typename Context>
void
RecordCopy(
    Context &ctx, const BufferPlace &src, const BufferPlace &dst, uint64_t length,
    WMTBlitCommandType type = WMTBlitCommandCopyFromBufferToBuffer
) {
  auto &cmd = RecordCommand<wmtcmd_blit_copy_from_buffer_to_buffer>(ctx, type);
  cmd.src = src.buffer;
  cmd.src_offset = src.offset;
  cmd.dst = dst.buffer;
  cmd.dst_offset = dst.offset;
  cmd.copy_length = length;
}

template <typename Context>
void
RecordCopy(
    Context &ctx, const BufferTexels &src, const TexturePlace &dst, const WMTSize &size,
    WMTBlitCommandType type = WMTBlitCommandCopyFromBufferToTexture
) {
  auto &cmd = RecordCommand<wmtcmd_blit_copy_from_buffer_to_texture>(ctx, type);
  cmd.options = dst.options;
  cmd.src = src.buffer;
  cmd.src_offset = src.offset;
  cmd.bytes_per_row = src.bytes_per_row;
  cmd.bytes_per_image = src.bytes_per_image;
  cmd.size = size;
  cmd.dst = dst.texture;
  cmd.slice = dst.slice;
  cmd.level = dst.level;
  cmd.origin = dst.origin;
}

template <typename Context>
void
RecordCopy(
    Context &ctx, const TexturePlace &src, const BufferTexels &dst, const WMTSize &size,
    WMTBlitCommandType type = WMTBlitCommandCopyFromTextureToBuffer
) {
  auto &cmd = RecordCommand<wmtcmd_blit_copy_from_texture_to_buffer>(ctx, type);
  cmd.options = src.options;
  cmd.src = src.texture;
  cmd.slice = src.slice;
  cmd.level = src.level;
  cmd.origin = src.origin;
  cmd.size = size;
  cmd.dst = dst.buffer;
  cmd.offset = dst.offset;
  cmd.bytes_per_row = dst.bytes_per_row;
  cmd.bytes_per_image = dst.bytes_per_image;
}

template <typename Context>
wmtcmd_blit_copy_from_texture_to_texture &
RecordCopy(Context &ctx, const TexturePlace &src, const TexturePlace &dst, const WMTSize &size) {
  auto &cmd = RecordCommand<wmtcmd_blit_copy_from_texture_to_texture>(ctx, WMTBlitCommandCopyFromTextureToTexture);
  cmd.src = src.texture;
  cmd.src_slice = src.slice;
  cmd.src_level = src.level;
  cmd.src_origin = src.origin;
  cmd.src_size = size;
  cmd.dst = dst.texture;
  cmd.dst_slice = dst.slice;
  cmd.dst_level = dst.level;
  cmd.dst_origin = dst.origin;
  return cmd;
}

// binds a draw's counters, which a kernel zeroed before the pass; the first draw of a block makes the buffer resident.
// `bind(type, buffer, offset)` sets a buffer at SM50_BINDING_INDEX_PIPELINE_STATISTICS, and the mesh stage gets it only
// where the pipeline has one (`mesh`): a draw's counters cost a command less without
template <typename Context, typename Bind>
void
EncodePipelineStatisticsBinding(
    Context &ctx, Bind bind, obj_handle_t buffer, uint64_t offset, bool first_in_block, bool mesh
) {
  if (first_in_block) {
    auto &resource = RecordCommand<wmtcmd_render_useresource>(ctx, WMTRenderCommandUseResource);
    resource.resource = buffer;
    resource.usage = WMTResourceUsageRead | WMTResourceUsageWrite;
    resource.stages = WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageFragment;
  }
  bind(WMTRenderCommandSetFragmentBuffer, buffer, offset);
  if (mesh)
    bind(WMTRenderCommandSetMeshBuffer, buffer, offset);
}

template <typename Context>
void
EncodePipelineStatisticsDraw(
    Context &ctx, WMT::RenderPipelineState count, WMT::RenderPipelineState restore, WMT::Buffer arguments,
    uint64_t offset, WMT::Buffer result, uint64_t result_offset, WMT::RenderPipelineState scan = {},
    uint32_t scanners = 0
) {
  auto &resource = RecordCommand<wmtcmd_render_useresource>(ctx, WMTRenderCommandUseResource);
  resource.resource = result;
  resource.usage = WMTResourceUsageRead | WMTResourceUsageWrite;
  resource.stages = WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageFragment;
  auto &pipeline = RecordCommand<wmtcmd_render_setpso>(ctx, WMTRenderCommandSetPSO);
  pipeline.pso = count;
  auto &input = RecordCommand<wmtcmd_render_setbuffer>(ctx, WMTRenderCommandSetVertexBuffer);
  input.buffer = arguments;
  input.offset = offset;
  input.index = kCustomBufferArgumentIndex0;
  auto &draw = RecordCommand<wmtcmd_render_draw>(ctx, WMTRenderCommandDraw);
  draw.primitive_type = WMTPrimitiveTypePoint;
  draw.vertex_start = draw.base_instance = 0;
  draw.vertex_count = draw.instance_count = 1;
  auto &zeroed = RecordCommand<wmtcmd_render_memory_barrier>(ctx, WMTRenderCommandMemoryBarrier);
  zeroed.scope = WMTBarrierScopeBuffers;
  zeroed.stages_after = WMTRenderStageVertex;
  zeroed.stages_before = WMTRenderStageVertex | WMTRenderStageMesh | WMTRenderStageFragment;
  if (scan) {
    auto &strip_pipeline = RecordCommand<wmtcmd_render_setpso>(ctx, WMTRenderCommandSetPSO);
    strip_pipeline.pso = scan;
    auto &strips = RecordCommand<wmtcmd_render_draw>(ctx, WMTRenderCommandDraw);
    strips.primitive_type = WMTPrimitiveTypePoint;
    strips.vertex_start = strips.base_instance = 0;
    strips.vertex_count = scanners;
    strips.instance_count = 1;
  }
  auto &pixel = RecordCommand<wmtcmd_render_setbuffer>(ctx, WMTRenderCommandSetFragmentBuffer);
  pixel.buffer = result;
  pixel.offset = result_offset;
  pixel.index = SM50_BINDING_INDEX_PIPELINE_STATISTICS;
  auto &geometry = RecordCommand<wmtcmd_render_setbuffer>(ctx, WMTRenderCommandSetMeshBuffer);
  geometry.buffer = result;
  geometry.offset = result_offset;
  geometry.index = SM50_BINDING_INDEX_PIPELINE_STATISTICS;
  auto &previous = RecordCommand<wmtcmd_render_setpso>(ctx, WMTRenderCommandSetPSO);
  previous.pso = restore;
}

} // namespace mullion
