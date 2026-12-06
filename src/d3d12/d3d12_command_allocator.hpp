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

#include "d3d12_pageable.hpp"
#include <deque>
#include "airconv_ray.h"
#include "mullion_command_clear.hpp"
#include "mullion_command_feedback.hpp"
#include "mullion_ring_bump_allocator.hpp"

namespace mullion {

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

struct IndirectComputeCommandData {
  uint64_t cmd_buf;
  uint64_t max_count;
  uint64_t max_count_buffer;
  uint64_t argument_buffer;
  uint64_t static_samplers;
  uint64_t rootsig_qwords;
  uint32_t rootsig_qwords_stride;
  uint32_t tgsize_x;
  uint32_t tgsize_y;
  uint32_t tgsize_z;
  uint64_t rays;
  uint32_t ray_flags;
  uint64_t statistics;
  WMTIndirectCommandBufferExecutionRange execution_range;
  uint64_t dispatches;
  // the list's root arguments, where the signature changes some: the resolver copies them to each command it runs
  // (rootsig_qwords) before the command's own, zero otherwise
  uint64_t rootsig_base;
};

// what a command signature's resolver makes of an indirect DispatchRays command: the arguments of the pipeline's
// kernel, and the threadgroups Metal runs for it, none for a command past the count
struct IndirectRays {
  SM50_RAY_DISPATCH dispatch;
  uint32_t threadgroups[3];
};

// a command of a tessellated, geometry or mesh ExecuteIndirect on a GPU without mesh commands in indirect command
// buffers (they come with Apple9): what its object stage reads, laid out as a direct draw's TessellationInputs and
// arguments are, and the threadgroups of its draw. the resolver writes it. with stream output, `zero` is the draw of
// its scratch's words to zero (zero_words)
struct IndirectMeshDraw {
  D3D12_INDEX_BUFFER_VIEW view;
  alignas(16) uint32_t control_points;
  alignas(16) uint32_t arguments[sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) / sizeof(uint32_t)];
  uint32_t threadgroups[3];
  uint32_t zero[sizeof(D3D12_DRAW_ARGUMENTS) / sizeof(uint32_t)];
};

struct IndirectRenderCommandData {
  uint64_t cmd_buf;
  uint64_t max_count;
  uint64_t max_count_buffer;
  uint64_t argument_buffer;
  uint64_t static_samplers;
  uint64_t rootsig_qwords;
  uint32_t rootsig_qwords_stride;
  uint32_t primitive_type;
  uint64_t vertex_buffer;
  uint64_t index_buffer;
  DXGI_FORMAT index_buffer_format;
  uint32_t vertex_argbuf_stride;
  // tessellation: the command list's TessellationInputs (index buffer view and patch size) the object stage reads, the
  // patch's control points, and the threads a patch takes. threads_per_patch is zero for ordinary pipelines
  uint64_t index_buffer_view;
  uint32_t control_points;
  uint32_t threads_per_patch;
  // the object threadgroups that share a patch group's mesh threadgroups (tessellation_parts)
  uint32_t tessellation_parts;
  // a geometry pipeline: the threads of its object threadgroups and the vertices each starts (get_gs_vertex_count),
  // zero for other pipelines. the object stage reads the index buffer view as under tessellation
  uint32_t geometry_threads;
  uint32_t geometry_increment;
  // the most object threadgroups a command of a geometry pipeline may have (get_gs_max_object_threadgroups); a
  // command with more draws nothing
  uint32_t geometry_max_warps;
  // a mesh shader pipeline: its amplification and mesh shaders' threadgroup sizes, zero for other pipelines
  uint32_t object_threads[3];
  uint32_t mesh_threads[3];
  // the vertex buffer slots the pipeline's input layout uses, which the vertex buffer table has entries for
  uint32_t vertex_slots;
  // the bound index buffer view's size in bytes: a command draws no indices past it
  uint32_t index_buffer_size;
  // MULLION_D3D12_GPU_ERRORS: where the resolver keeps the largest numbers its commands ask for (kMostWords words)
  uint64_t most;
  // where the resolver leaves the most object threadgroups of a geometry command it left out
  uint64_t omitted;
  // the commands' IndirectMeshDraws, where the resolver writes those instead of commands; zero otherwise
  uint64_t draws;
  // an indexed command of an ordinary pipeline draws the indices the view has, then, in up to kIndexedCommands - 1
  // extra commands (extras_claimed), for the indices past it, as many of these zero indices of 16 bits (D3D11.3 8.19.2:
  // "the return is 0"), `zero_count` at most; and the same again where the byte address wraps back to the view's
  // start (8.19.1)
  uint64_t zeros;
  uint32_t zero_count;
  uint64_t pixel_statistics;
  // the pass's SM50_BINDING_INDEX_DEPTH_RANGES and SM50_BINDING_INDEX_RASTER_SCALE, and a view instanced draw's
  // SM50_BINDING_INDEX_VIEW_INSTANCE, zero without views
  uint64_t depth_ranges, raster_scale, view_instance;
  uint64_t statistics;
  // with stream output, each command's SM50_STREAM_OUTPUT_TARGETS, whose grid the resolver fills in, zero otherwise;
  // the scratch area they share and the geometry invocations of an object threadgroup, which bound a command's grid,
  // after a tessellator those of each of its workloads (SM50StreamOutputTessellationScratch), zero otherwise; and a
  // word for each command, the scratch it needed when it had not that much
  uint64_t so_targets;
  uint64_t so_scratch_size;
  uint32_t so_invocations, so_workloads;
  uint64_t so_lacked;
  uint32_t statistics_first, statistics_step, statistics_cut, statistics_cuts;
  WMTIndirectCommandBufferExecutionRange execution_range;
  // the extra commands indexed draws have claimed so far, past the draws: indices past the view or after the address
  // wraps; and the resolver's threads that have finished
  uint32_t extras_claimed, extras_done;
  // the list's root arguments and its vertex buffer table, where the signature changes some of either: the resolver
  // copies them to each command it runs (rootsig_qwords, vertex_buffer) before the command's own, zero otherwise
  uint64_t rootsig_base, vertex_base;
};
// where the resolver's own declarations of the two have these (mullion_compute_command_data and
// mullion_render_command_data, d3d12_command_signature.cpp), which Metal lays out as its compiler does
static_assert(offsetof(IndirectComputeCommandData, rootsig_base) == 104 && sizeof(IndirectComputeCommandData) == 112);
static_assert(
    offsetof(IndirectRenderCommandData, rootsig_base) == 288 &&
    offsetof(IndirectRenderCommandData, vertex_base) == 296 && sizeof(IndirectRenderCommandData) == 304
);

constexpr unsigned kIndexedCommands = 4;

// the most commands of an ExecuteIndirect that the list draws one by one where their arguments are: more of them go
// into an indirect command buffer, which Metal runs with one call
constexpr unsigned kIndirectDrawsInPlace = 24;

// the words of IndirectRenderCommandData::most: five numbers of the commands and how many commands there were
constexpr unsigned kMostWords = 6;

struct GPURecording;
struct GPUListRecords;
struct GPURecordChecks;
struct GPURecordTotals;
std::shared_ptr<GPURecordTotals> CreateGPURecordTotals();
void SnapshotGPURecords(
    const GPUListRecords *List, EncoderData *Pass, const std::string &Label, std::shared_ptr<GPURecordChecks> &Checks
);
void CompareGPURecords(const std::shared_ptr<GPURecordChecks> &Checks, const std::shared_ptr<GPURecordTotals> &Totals);
void ReportGPURecords(const std::shared_ptr<GPURecordTotals> &Totals);

class MTLD3D12CommandAllocatorImpl : public MTLD3D12Pageable<MTLD3D12CommandAllocator> {
  friend class MTLD3D12GraphicsCommandListImpl;
  friend struct SimpleCommandContext<MTLD3D12CommandAllocatorImpl>;

  D3D12_COMMAND_LIST_TYPE type_;
  GPURecording *records_ = nullptr;

  // where in an arena the lists record next, in the runs the allocator holds of it: the first `taken` are those the
  // lists recorded into since the last Reset, the last of them the one they record in, and the rest are kept from
  // earlier recordings for the lists to go on in. `used` is the Reset a run was last recorded into before
  struct Cursor {
    size_t offset = 0, end = 0, taken = 0;
    struct Kept {
      RecordingArena::Run run;
      uint64_t used;
    };
    std::vector<Kept> runs;
  };
  // an allocator records about as much after each Reset, so it keeps its runs across one: taking each from the
  // device's arena again is a search under the lock every recording thread shares. a new run is as large as all
  // the allocator holds, up to kMostRun, so a long list takes few while an allocator of short lists holds a block
  // (a title with a list per thread, pass and frame has hundreds of allocators in one arena). a run no list
  // recorded into for kIdleResets Resets goes back to the device, for its other allocators
  static constexpr size_t kMostRun = size_t(4) << 20;
  static constexpr uint64_t kIdleResets = 50;
  uint64_t resets_ = 0;
  // the device's arenas (RecordingArena): commands, and what the GPU reads
  void *cpu_heap_ = nullptr;
  Cursor cpu_cursor_;
  // a list asked for more than a heap has: it fails when it is closed
  bool exhausted_ = false;
  std::deque<std::vector<char>> spill_;

  WMT::Reference<WMT::Buffer> gpu_heap_buffer_;
  void *gpu_heap_ = nullptr;
  Cursor gpu_cursor_;
  uint64_t gpu_heap_buffer_address_, gpu_heap_buffer_length_ = 0;
  // what the GPU reads of the arguments arena at first: a buffer of it this long, twice as long each time it fills
  static constexpr size_t kFirstArguments = size_t(16) << 20;
  // the buffers over the arguments (MTLD3D12Device::recording), each covering those before it: as many as there can
  // be, and where each is. a barrier makes what the GPU wrote through one visible through that one, not through the
  // others ("Flushes caches to ensure that aliased virtual addresses are memory consistent" is
  // MTL4VisibilityOptions' resourceAlias, which the passes' barriers do not ask for)
  static constexpr unsigned kArgumentsViews = std::bit_width(RecordingArena::kSize / kFirstArguments);
  struct ArgumentsView {
    uint64_t address, length;
  };
  unsigned ArgumentsViews(ArgumentsView (&views)[kArgumentsViews]);
  // the buffer over the arguments an address was made in, and where in it. the list records into the device's last,
  // which a longer one follows in the middle of a command (GrowArguments): an address made before that stays the
  // earlier buffer's, and is bound and read through that one
  std::pair<obj_handle_t, uint64_t> ArgumentsAt(uint64_t Address);
  // a Metal buffer over the arguments arena's first `Length` bytes, the device's last (under its recording lock)
  bool NewArgumentsBuffer(size_t Length);
  // hands out twice what the arguments arena did when it had `Seen` bytes, with a buffer over it: false where it
  // hands out all of it
  bool GrowArguments(size_t Seen);
  // records into the device's last buffer over the arguments arena, which covers all that is handed out of it
  void TakeLastArgumentsBuffer();
  // the scratch area the recording list's indirect stream output commands share, one after another, at an offset in
  // the GPU heap; no size until the first
  uint64_t so_scratch_offset_ = 0, so_scratch_size_ = 0;

  EncoderData *encoder_last;
  EncoderData *encoder_current;
  // the open render pass that a Settle follows once it ends (SettleAround)
  EncoderData *settle_after_ = nullptr;
  size_t encoder_count_;
public:
  // the recording list's open events, which the passes it begins carry
  const char *event = nullptr;
private:

  // a list keeps its root's address until the queue has committed it, while later lists add roots
  std::deque<EncoderData> encoder_lists_;

  // ExecuteIndirect's indirect command buffers: those the lists use, then, once the allocator is reset, a pool to take
  // them from again. a game can run thousands each frame, and Metal makes each slowly (AcquireICB). what the pool
  // still holds at the next reset, and both when the allocator is destroyed, go to the device's
  using PooledICB = MTLD3D12Device::IndirectCommandBuffers::Pooled;
  small_vector<PooledICB, 4> icb_;
  std::unordered_multimap<uint64_t, PooledICB> icb_pool_;
  WMT::IndirectCommandBuffer AcquireICB(WMTIndirectCommandBufferInfo &info, uint64_t count, WMTResourceOptions options);
  uint64_t visibility_address_ = 0;
  size_t visibility_used_ = kVisibilityWindow;
  // the acceleration structures the lists' commands name, some of them replaced at their addresses since
  std::vector<std::shared_ptr<AccelerationStructure>> acceleration_structures_;
  // and the inputs they kept, which a rebuilt structure replaces
  std::vector<std::shared_ptr<const AccelerationStructureInputs>> acceleration_structure_inputs_;

  WMT::Reference<WMT::ComputePipelineState> d24_copy_pso_[2];
  RGB32Copy<MTLD3D12CommandAllocatorImpl> rgb32_copy_{*this};
  ClearUAV<MTLD3D12CommandAllocatorImpl> clear_uav_;
  // a UAV clear joins the open compute pass, behind and before memory barriers, instead of a pass of its own
  // (startComputePass, endPass)
  bool share_compute_ = false;
  std::vector<Rc<Buffer>> sparse_clear_texels_;
  WMT::Reference<WMT::ComputePipelineState> sparse_clear_pso_;
  TranscodeFeedback<MTLD3D12CommandAllocatorImpl> transcode_feedback_;
  ClearRTV<MTLD3D12CommandAllocatorImpl> clear_rtv_;

  // the buffers of copies that go through bytes, the lists' in the last, after `temp_offset_`; and how much the lists
  // took of them since the allocator's Reset (Initialize)
  struct TempBuffer {
    WMT::Reference<WMT::Buffer> buffer;
    uint64_t length;
  };
  std::vector<TempBuffer> temp_buffers_;
  uint64_t temp_offset_ = 0, temp_used_ = 0;

public:
  bool
  CopyD24(bool to_float, WMT::Buffer src, uint64_t src_offset, UINT src_pitch, WMT::Buffer dst,
          uint64_t dst_offset, UINT dst_pitch, WMTSize size);
  // a writable multisample texture's `count` slices from `first`: its planes drawn into its samples (`to_samples`), or
  // its samples read into its planes (MTLD3D12Texture::MakePlanes)
  void SyncPlanes(const Rc<Texture> &texture, UINT first, UINT count, bool to_samples);

  template <typename T>
  void
  ClearSparseTexelBuffer(
      const std::array<T, 4> &color, Buffer *buffer, BufferViewKey view, const BufferSlice &slice,
      UINT RectCount, const D3D12_RECT *pRects
  ) {
    auto texel = Rc(new Buffer(sizeof(color), device_->GetMTLDevice()));
    texel->rename(texel->allocate({}));
    SimpleCommandContext<MTLD3D12CommandAllocatorImpl> ctx{*this};
    if (!sparse_clear_pso_)
      sparse_clear_pso_ = ctx.getComputePipeline("cs_clear_sparse_tbuffer");
    if (!texel->current()->buffer() || !sparse_clear_pso_) {
      exhausted_ = true;
      return;
    }
    auto format = buffer->pixelFormat(view);
    auto texel_view = texel->createView({format, true});
    clear_uav_.begin(color, texel.ptr(), texel_view);
    clear_uav_.clear(0, 0, 1, 1);
    clear_uav_.end();
    sparse_clear_texels_.push_back(texel);

    ctx.startComputePass();
    ctx.setComputePSO(sparse_clear_pso_, {sparse_clear_pso_.threadExecutionWidth(), 1, 1});
    ctx.setComputeBuffer(0, Rc<Buffer>(buffer), 0, buffer->length(), ResourceAccess::Write);
    ctx.setComputeBuffer(2, texel, 0, MTLGetTexelSize(format), ResourceAccess::Read);
    for (UINT i = 0; i < (RectCount ? RectCount : 1); i++) {
      uint64_t left = 0, right = slice.elementCount;
      if (RectCount) {
        auto rect = pRects[i];
        left = std::max<int64_t>(rect.left, 0);
        right = std::max<int64_t>(std::min<int64_t>(rect.right, slice.elementCount), 0);
        if (rect.top >= 1 || rect.bottom <= 0)
          continue;
      }
      if (right <= left)
        continue;
      SparseTexelClear meta{(slice.firstElement + left) * MTLGetTexelSize(format), MTLGetTexelSize(format)};
      memcpy(ctx.setComputeBytes(1, sizeof(meta)), &meta, sizeof(meta));
      ctx.dispatch({right - left, 1, 1});
    }
    ctx.endPass();
  }

  MTLD3D12CommandAllocatorImpl(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type);

  ~MTLD3D12CommandAllocatorImpl();

  // ends what the lists recorded, and gives the runs no list recorded into for `Idle` Resets back to the device
  void ReleaseRuns(uint64_t Idle);
  // the next counter of the current render pass for a draw's statistics, from a block the pass zeroes before it runs
  struct StatisticsSlot {
    obj_handle_t buffer;
    uint64_t offset, address;
    bool first_in_block;
  };
  StatisticsSlot NextStatisticsSlot();
  // zeroes the pass's statistics counters, one kernel for each block, before the pass
  void FinishStatistics(RenderEncoderData *Render);
  void Discard(EncoderData *Root);
  // what the lists recorded and what their passes use, taken out of the allocator for the queues to keep while
  // lists they were given are still to complete (Reset)
  struct Retired;
  void Retire();

  HRESULT
  Initialize();

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject);

  HRESULT STDMETHODCALLTYPE Reset();

  HRESULT STDMETHODCALLTYPE CreateCommandList(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
      void **ppCommandList
  );

  void
  InvalidateCurrentPass() {
    if (!encoder_current)
      return;
    if (encoder_current->type == EncoderType::Render && static_cast<RenderEncoderData *>(encoder_current)->statistics)
      FinishStatistics(static_cast<RenderEncoderData *>(encoder_current));
    encoder_last->next = encoder_current;
    encoder_last = encoder_current;
    encoder_count_++;
    if (std::exchange(settle_after_, nullptr) == encoder_current)
      Link(EncoderType::Settle);
    encoder_current = nullptr;
  }

  // the open render pass keeps going past an aliasing barrier while a reserved buffer exists: what the queue encodes
  // for one (EncoderType::Settle) goes before the pass, ordering the work before it before all of its draws, and after
  // it, ordering what it stores before the work after it
  void
  SettleAround() {
    if (settle_after_ == encoder_current)
      return;
    Link(EncoderType::Settle);
    settle_after_ = encoder_current;
  }

  HRESULT
  StartRecord(EncoderData **pStartEncoder) {
    if (encoder_last)
      return FAIL(E_INVALIDARG);
    *pStartEncoder = encoder_last = &encoder_lists_.emplace_back(EncoderType::Null, nullptr);
    // a list's start orders nothing: the lists of one ExecuteCommandLists may overlap, each call's work follows all of
    // the call before (MTLD3D12CommandQueue's Commit), and a list ends with what orders the next where it must (Close)
    encoder_last->overlap = PassOverlap::Independent;
    settle_after_ = nullptr;
    so_scratch_size_ = 0;
    event = nullptr;
    return S_OK;
  }

  HRESULT
  EndRecord(size_t *pEncoderCount) {
    if (!encoder_last)
      return FAIL(E_FAIL);
    if (encoder_current)
      InvalidateCurrentPass();
    encoder_last = nullptr;
    *pEncoderCount = encoder_count_;
    encoder_count_ = 0;
    return exhausted_ ? FAIL(E_OUTOFMEMORY) : S_OK;
  }

  // where in an arena `Length` bytes are: after the cursor, or in the next run with room for them when the cursor's
  // has none: one the allocator kept, else a new one of the arena's. an arena without room ends the list (EndRecord,
  // and Close cuts what it recorded off): what it records from then on goes to memory of the allocator's own, which
  // no list holds, each allocation its own until Reset: a pass's commands are linked into the pass as they come, so
  // one in the pass's memory would overwrite it
  [[gnu::noinline]] size_t
  AllocateSlow(RecordingArena &arena, Cursor &cursor, size_t Length, size_t Alignment) {
    auto kept = std::find_if(cursor.runs.begin() + cursor.taken, cursor.runs.end(), [&](auto &unused) {
      return unused.run.length >= Length;
    });
    if (kept == cursor.runs.end()) {
      size_t held = 0;
      for (auto &has : cursor.runs)
        held += has.run.length;
      // a run starts at a block, which is aligned for anything recorded
      auto run = arena.Acquire(std::max(Length, std::min(held, kMostRun)));
      // an arena without that much in one piece may still have what is asked for
      if (!run && held > Length)
        run = arena.Acquire(Length);
      // what the GPU reads grows, and a list goes on in a buffer that covers its new run (GrowArguments)
      if (&arena == &device_->recording.arguments) {
        for (size_t seen = arena.Usable(); !run && GrowArguments(seen); seen = arena.Usable())
          run = arena.Acquire(Length);
        if (run && run->offset + run->length > gpu_heap_buffer_length_)
          TakeLastArgumentsBuffer();
      }
      if (!run) {
        if (!std::exchange(exhausted_, true))
          ERR("CommandAllocator: the recording arena has no room for ", Length, " bytes more; the list is cut off");
        spill_.emplace_back(Length + Alignment);
        auto at = (size_t)spill_.back().data();
        return at + align_forward_adjustment((void *)at, Alignment) - (size_t)arena.base;
      }
      kept = cursor.runs.insert(cursor.runs.end(), {*run, resets_});
    }
    std::iter_swap(kept, cursor.runs.begin() + cursor.taken);
    auto &run = cursor.runs[cursor.taken++].run;
    size_t aligned = run.offset;
    cursor.end = run.offset + run.length;
    cursor.offset = aligned + Length;
    return aligned;
  }

  inline size_t
  AllocateFast(RecordingArena &arena, Cursor &cursor, size_t Length, size_t Alignment) {
    size_t aligned = (cursor.offset + Alignment - 1) & ~(Alignment - 1);
    if (likely(aligned <= cursor.end && Length <= cursor.end - aligned)) {
      cursor.offset = aligned + Length;
      return aligned;
    }
    return AllocateSlow(arena, cursor, Length, Alignment);
  }

  std::optional<size_t>
  Allocate(RecordingArena &arena, Cursor &cursor, size_t Length, size_t Alignment) {
    return AllocateFast(arena, cursor, Length, Alignment);
  }

  void *
  AllocateCPUHeap(size_t Length, size_t Alignment) {
    return ptr_add(cpu_heap_, AllocateFast(device_->recording.commands, cpu_cursor_, Length, Alignment));
  }

  // what logs call a pass: one count for every kind, as a profile's target names its pass by it
  static inline std::atomic<uint64_t> passes_;

  // a pass of no commands of `type` after the last, before the open pass
  void
  Link(EncoderType type) {
    auto p = new (AllocateCPUHeap(sizeof(EncoderData), alignof(EncoderData))) EncoderData();
    p->type = type;
    p->id = ++passes_;
    p->event_path = event;
    encoder_last->next = p;
    encoder_last = p;
    encoder_count_++;
  }

  template <typename T>
  T *
  AllocatePass() {
    auto p = (new (AllocateCPUHeap(sizeof(T), alignof(T))) T());
    p->id = ++passes_;
    p->event_path = event;
    encoder_current = p;
    return p;
  };

  template <typename T>
  T *
  AllocateCommandData(size_t Count) {
    return (T *)AllocateCPUHeap(sizeof(T) * Count, alignof(T));
  };

  template <typename cmd_struct>
  cmd_struct &
  EncodeRenderCommand() {
    assert(encoder_current->type == EncoderType::Render);
    auto encoder = static_cast<RenderEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)AllocateCPUHeap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    encoder->commands++;
    return *storage;
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeBeforeRender() {
    assert(encoder_current->type == EncoderType::Render);
    auto encoder = static_cast<RenderEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)AllocateCPUHeap(sizeof(cmd_struct), 16);
    encoder->before_tail->next.set(storage);
    encoder->before_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    encoder->commands++;
    return *storage;
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeBlitCommand() {
    assert(encoder_current->type == EncoderType::Blit);
    auto encoder = static_cast<BlitEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)AllocateCPUHeap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    encoder->commands++;
    return *storage;
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeComputeCommand() {
    assert(encoder_current->type == EncoderType::Compute);
    auto encoder = static_cast<ComputeEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)AllocateCPUHeap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    encoder->commands++;
    return *storage;
  }

  // the dispatches of a pass run unordered: those after this see what those before it wrote
  void
  OrderDispatches() {
    auto &barrier = EncodeComputeCommand<wmtcmd_compute_memory_barrier>();
    barrier.type = WMTComputeCommandMemoryBarrier;
    barrier.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeAccelerationStructureCommand() {
    assert(encoder_current->type == EncoderType::AccelerationStructure);
    auto encoder = static_cast<AccelerationStructureEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)AllocateCPUHeap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    return *storage;
  }

  void RecordGPUHeap(
      const void *Bytes, size_t Length, const char *Kind, size_t WrittenOffset = 0, size_t WrittenLength = 0,
      EncoderData *Pass = nullptr
  );
  void ExcludeGPUWrite(const void *Bytes, size_t Offset, size_t Length);
  const GPUListRecords *GPURecordsFor(EncoderData *Root);

  std::tuple<void *, size_t>
  AllocateGPUHeap(size_t Length, size_t Alignment) {
    auto at = Length ? Allocate(device_->recording.arguments, gpu_cursor_, Length, Alignment) : std::nullopt;
    return {at ? ptr_add(gpu_heap_, *at) : nullptr, at.value_or(0)};
  }

  // a render pass stores the counts of its first 4096 counting segments; later ones it adds to what the buffer held,
  // and far ones it does not write (measured on an Apple10 GPU; Apple documents the offset's limit alone, "Maximum
  // visibility query offset" in the Metal feature set tables). so occlusion queries count in windows of that many
  // slots, each a buffer, and a pass counts in one window: the window's buffer, the next slot's GPU address, and
  // its offset in the window. without a window the list fails when it is closed
  static constexpr size_t kVisibilitySegments = 4096;
  static constexpr size_t kVisibilityWindow = (1 + kVisibilitySegments) * sizeof(uint64_t);
  struct VisibilityWindow : WMT::Reference<WMT::Buffer> {
    uint64_t address = 0;
    void *counts = nullptr;
  };
  std::vector<VisibilityWindow> visibility_;
  // the windows the lists before the last Reset counted in, which the next lists count in again: a title with
  // occlusion queries would otherwise have Metal make a buffer for each window of each allocator in every frame. no
  // more than the last lists took are kept
  std::vector<VisibilityWindow> visibility_kept_;
  // the depth bounds test of a GPU without one: buffers of the samples in the bounds, a byte for each pixel
  // (SM50_BINDING_INDEX_DEPTH_BOUNDS_SAMPLES), the last at least as large as asked for, which the lists' passes use one
  // after another
  std::vector<WMT::Reference<WMT::Buffer>> depth_bounds_samples_;
  uint64_t depth_bounds_length_ = 0;
  WMT::Buffer
  DepthBoundsSamples(uint64_t length) {
    if (depth_bounds_samples_.empty() || depth_bounds_length_ < length) {
      depth_bounds_length_ = length;
      WMTBufferInfo info;
      info.memory.set(nullptr);
      info.length = length;
      info.options = WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked;
      depth_bounds_samples_.push_back(device_->GetMTLDevice().newBuffer(info));
      exhausted_ |= !depth_bounds_samples_.back();
    }
    return depth_bounds_samples_.back();
  }
  std::tuple<WMT::Buffer, uint64_t, size_t>
  VisibilitySlot() {
    if (visibility_used_ == kVisibilityWindow) {
      if (!visibility_kept_.empty()) {
        visibility_.push_back(std::move(visibility_kept_.back()));
        visibility_kept_.pop_back();
        // as a new buffer is: a pass that does not run (predication) stores no counts, and its queries count nothing
        memset(visibility_.back().counts, 0, kVisibilityWindow);
      } else {
        WMTBufferInfo info;
        info.memory.set(nullptr);
        info.length = kVisibilityWindow;
        info.options = WMTResourceHazardTrackingModeUntracked;
        visibility_.push_back({device_->GetMTLDevice().newBuffer(info), info.gpu_address, info.memory.get()});
        // the passes add to the slots (visibility_accumulate)
        if (visibility_.back().counts)
          memset(visibility_.back().counts, 0, kVisibilityWindow);
      }
      exhausted_ |= !visibility_.back();
      visibility_address_ = visibility_.back().address;
      // offset 0 is the one counting is turned off at, and a pass takes an offset once
      visibility_used_ = sizeof(uint64_t);
    }
    auto used = std::exchange(visibility_used_, visibility_used_ + sizeof(uint64_t));
    return {visibility_.back(), visibility_address_ + used, used};
  }

  // a buffer without room is followed by one twice as large, or as large as asked: few for many copies
  std::tuple<WMT::Buffer, uint64_t>
  AllocateTempBuffer(size_t Size, size_t Alignment) {
    uint64_t at = align(temp_offset_, Alignment);
    if (temp_buffers_.empty() || at + Size > temp_buffers_.back().length) {
      WMTBufferInfo info;
      info.memory.set(nullptr);
      info.length = std::max<uint64_t>(Size, temp_buffers_.empty() ? 0 : 2 * temp_buffers_.back().length);
      info.options = WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModePrivate;
      auto buffer = device_->GetMTLDevice().newBuffer(info);
      if (!buffer) {
        exhausted_ = true;
        return {};
      }
      temp_buffers_.push_back({std::move(buffer), info.length});
      at = 0;
    }
    temp_offset_ = at + Size;
    temp_used_ += Size;
    return {temp_buffers_.back().buffer, at};
  }

  IndirectComputeCommandData *EncodeComputeResolver(MTLD3D12CommandSignature *pCmdSig, size_t MaxCount);
  IndirectComputeCommandData *EncodeIndirectComputeCommand(MTLD3D12CommandSignature *pCmdSig, MTLD3D12ComputePipelineState *pPSO, size_t MaxCount);

  // `Pipeline` is the variant of pPSO that the commands draw with
  IndirectRenderCommandData *EncodeIndirectRenderCommand(
      MTLD3D12CommandSignature *pCmdSig, MTLD3D12GraphicsPipelineState *pPSO, WMT::RenderPipelineState Pipeline,
      size_t MaxCount, bool tessellation, bool statistics_cuts, bool runs_max_count
  );
};

} // namespace mullion
