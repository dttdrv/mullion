#pragma once

#include "mullion_pass.hpp"
#include <span>

namespace mullion {

// the lists of waits and initial buffer bindings belong to this execution, including on simultaneous replays.
template <CommandModel Model> class RenderPassCommands {
  wmtcmd_render_setlabel head_{{WMTRenderCommandNop}};
  WMTMemoryPointer *tail_ = &head_.command.next;
  std::span<wmtcmd_render_fence_op> fences_;
  std::span<wmtcmd_render_setbuffer> bindings_;

  void
  Append(auto &next) {
    tail_->set(&next);
    tail_ = &next.next;
  }

  template <typename T>
  void
  Append(std::span<T> &slots, T op) {
    Append(slots.front() = op);
    slots = slots.subspan(1);
  }

public:
  RenderPassCommands(std::span<wmtcmd_render_fence_op> fences, std::span<wmtcmd_render_setbuffer> bindings) :
      fences_(fences), bindings_(bindings) {}
  RenderPassCommands(const RenderPassCommands &) = delete;

  void
  Label(WMT::String label) {
    head_.command.type = WMTRenderCommandSetLabel;
    head_.label = label;
  }

  void
  Wait(WMT::Fence fence, WMTRenderStages stage) {
    Append(fences_, {WMTRenderCommandWaitForFence, {}, {}, fence.handle, stage});
  }

  void
  Bind(WMTRenderCommandType type, WMT::Buffer buffer, uint8_t index) {
    Append(bindings_, {.type = type, .buffer = buffer, .index = index});
  }

  void
  Update(WMT::Fence fence, WMTRenderStages stage) {
    Append(fences_, {WMTRenderCommandUpdateFence, {}, {}, fence.handle, stage});
  }

  template <typename T>
  void
  Prepare(auto &context, T op) requires(Model == CommandModel::Implicit) {
    static_assert(std::same_as<decltype(T::type), WMTRenderCommandType>);
    Append(*new (context.AllocateCPUHeap(sizeof(T), alignof(T))) T(op));
  }

  const wmtcmd_render_nop *
  Before(wmtcmd_render_nop *draws) {
    tail_->set(draws);
    return &head_.command;
  }

  bool
  Encode(auto buffer, const WMTRenderPassInfo &info, WMTSampleBufferAttachmentInfo &sample, WMT::Fence update = {}) const {
    const auto encode = std::same_as<decltype(buffer), WMT::Metal4CommandBuffer>
                            ? MTL4CommandBuffer_encodeRenderPass : MTLCommandBuffer_encodeRenderPass;
    return encode(buffer, &info, sample.sample_buffer ? &sample : nullptr, &head_.command, update);
  }

  void
  SingleUse(auto &first, WMTMemoryPointer &last)
    requires(Model == CommandModel::Implicit)
  {
    tail_->set(&first);
    tail_ = &last;
    assert(!tail_->get());
  }

  // only the implicit context owns the tail of a single-use pass.
  void
  Finish(RenderEncoderData &pass, const auto &pool) requires(Model == CommandModel::Implicit) {
    SingleUse(pass.cmd_head, pass.cmd_tail->next);
    pass.fence_update_vertex.forEach(
        pass.fence_update, [&](auto id) { Update(pool[id], WMTRenderStageFragment); },
        [&](auto id) { Update(pool[id], WMTRenderStagePreRaster); }
    );
  }
};

// Metal 4 blits wait and signal across all compute encoder stages.
template <typename Buffer, typename Pass>
using ComputeFenceOp = std::conditional_t<
    std::is_same_v<Buffer, WMT::CommandBuffer> && std::is_same_v<Pass, BlitEncoderData>, wmtcmd_blit_fence_op,
    wmtcmd_compute_fence_op>;

template <CommandModel Model, typename Buffer, typename Pass, size_t N>
inline void
EncodeComputePass(
    Buffer buffer, WMTSampleBufferAttachmentInfo &sample, Pass &pass, std::span<wmtcmd_compute_setbuffer> bindings,
    std::array<ComputeFenceOp<Buffer, Pass>, N> &ops, auto waits, auto updates,
    WMT::String label = {}, bool concurrent = true
) {
  constexpr bool copy = std::is_same_v<Pass, BlitEncoderData>;
  constexpr bool metal4 = std::is_same_v<Buffer, WMT::Metal4CommandBuffer>;
  static_assert(copy || std::is_same_v<Pass, ComputeEncoderData>);
  // a label, waits, bindings, the recorded body and signals
  WMTConstMemoryPointer heads[5];
  uint32_t kinds[std::size(heads)], count = 0;
  auto add = [&](const void *head, WMTMetal4Stream kind = WMTMetal4Compute) {
    heads[count].set(head);
    if constexpr (metal4)
      kinds[count] = kind;
    ++count;
  };
  wmtcmd_compute_setlabel name;
  if constexpr (!copy) {
    if (label) {
      name = {.type = WMTComputeCommandSetLabel, .label = label};
      add(&name);
    }
  }
  unsigned used = 0;
  auto fences = [&](auto each, auto type) {
    auto first = used;
    each([&](WMT::Fence fence) {
      assert(used < N);
      auto &op = ops[used];
      op = {.type = type, .fence = fence.handle};
      if (used > first)
        ops[used - 1].next.set(&op);
      ++used;
    });
    if (used != first)
      add(&ops[first]);
  };
  if constexpr (copy && !metal4)
    fences(waits, WMTBlitCommandWaitForFence);
  else
    fences(waits, WMTComputeCommandWaitForFence);
  if (!bindings.empty())
    add(bindings.data());
  add(&pass.cmd_head, copy ? WMTMetal4Blit : WMTMetal4Compute);
  auto body = count;
  if constexpr (copy && !metal4)
    fences(updates, WMTBlitCommandUpdateFence);
  else
    fences(updates, WMTComputeCommandUpdateFence);

  auto samples = sample.sample_buffer ? &sample : nullptr;
  if constexpr (metal4) {
    bool segment = Model == CommandModel::Explicit && count == body;
    MTL4CommandBuffer_encodeComputePass(buffer, samples, heads, kinds, count, segment);
  } else {
    WMTComputePassInfo info{
        .buffer = buffer, .samples = {.ptr = samples}, .heads = {.ptr = heads},
        .type = copy ? WMTBlitPass : concurrent ? WMTConcurrentCompute : WMTSerialCompute, .count = count
    };
    MTLCommandBuffer_encodeComputePass(&info);
  }
}

inline WMTRenderPassInfo
BuildRenderPassInfo(const RenderEncoderData &pass) {
  WMTRenderPassInfo info;
  WMT::InitializeRenderPassInfo(info);
  auto attach = [](const auto &source, auto &target) {
    target.texture = source.attachment.texture();
    target.load_action = source.load_action;
    target.store_action = source.store_action;
    target.level = source.level;
    target.slice = source.slice;
    target.depth_plane = source.depth_plane;
  };
  for (unsigned i = 0; i < pass.colors.size(); ++i) {
    const auto &color = pass.colors[i];
    if (!color.attachment)
      continue;
    auto &target = info.colors[i];
    attach(color, target);
    target.clear_color = color.clear_color;
    target.resolve_texture = color.resolve_attachment.texture();
    target.resolve_level = color.resolve_level;
    target.resolve_slice = color.resolve_slice;
    target.resolve_depth_plane = color.resolve_depth_plane;
  }
  if (pass.depth.attachment) {
    attach(pass.depth, info.depth);
    info.depth.clear_depth = pass.depth.clear_depth;
  }
  if (pass.stencil.attachment) {
    attach(pass.stencil, info.stencil);
    info.stencil.clear_stencil = pass.stencil.clear_stencil;
  }
  info.default_raster_sample_count = pass.default_raster_sample_count;
  info.render_target_array_length = pass.render_target_array_length;
  info.render_target_width = pass.render_target_width;
  info.render_target_height = pass.render_target_height;
  return info;
}

inline WMTRenderPassInfo
BuildRenderPassInfo(const ResolveEncoderData &pass) {
  WMTRenderPassInfo info;
  WMT::InitializeRenderPassInfo(info);
  auto &color = info.colors[0];
  color.texture = pass.src.texture();
  color.load_action = WMTLoadActionLoad;
  color.store_action = pass.discards_src ? WMTStoreActionMultisampleResolve : WMTStoreActionStoreAndMultisampleResolve;
  color.resolve_texture = pass.dst.texture();
  return info;
}

inline WMTRenderPassInfo
BuildRenderPassInfo(const ClearEncoderData &pass) {
  WMTRenderPassInfo info;
  WMT::InitializeRenderPassInfo(info);
  auto clear = [&](auto &target) {
    target.texture = pass.attachment.texture();
    target.load_action = WMTLoadActionClear;
    target.store_action = WMTStoreActionStore;
  };
  if (pass.clear_dsv) {
    if (pass.clear_dsv & 1) {
      clear(info.depth);
      info.depth.clear_depth = pass.depth_stencil.first;
    }
    if (pass.clear_dsv & 2) {
      clear(info.stencil);
      info.stencil.clear_stencil = pass.depth_stencil.second;
    }
    info.render_target_width = pass.width;
    info.render_target_height = pass.height;
  } else {
    clear(info.colors[0]);
    info.colors[0].clear_color = pass.color;
    info.colors[0].depth_plane = pass.depth_plane;
  }
  info.render_target_array_length = pass.array_length;
  return info;
}

// a clear or a resolve: its attachments do all its work, in the fragment stage
template <CommandModel Model>
inline bool
EncodeAttachmentPass(
    auto buffer, const WMTRenderPassInfo &info, WMTSampleBufferAttachmentInfo &samples, WMT::String label,
    std::span<wmtcmd_render_fence_op> ops, auto waits, auto updates
) {
  RenderPassCommands<Model> batch(ops, {});
  batch.Label(label);
  waits([&](WMT::Fence fence) { batch.Wait(fence, WMTRenderStageFragment); });
  updates([&](WMT::Fence fence) { batch.Update(fence, WMTRenderStageFragment); });
  return batch.Encode(buffer, info, samples);
}

// MetalFX orders itself by its own fence alone: an encoder before it hands over what it waits for, one after it
// signals what waits for it
inline void
EncodeScaler(WMT::Fence fence, auto boundary, auto waits, auto updates, auto scale) {
  auto begin = boundary(false);
  begin.setLabel(WMT::String::string("BeginScaler", WMTUTF8StringEncoding));
  waits([&](WMT::Fence wait) { begin.waitForFence(wait); });
  begin.updateFence(fence);
  begin.endEncoding();
  scale();
  auto end = boundary(true);
  end.setLabel(WMT::String::string("EndScaler", WMTUTF8StringEncoding));
  end.waitForFence(fence);
  updates([&](WMT::Fence update) { end.updateFence(update); });
  end.endEncoding();
}

} // namespace mullion
