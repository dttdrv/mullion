#pragma once

#include "mullion_pass.hpp"
#include <span>

namespace mullion {

// the lists of waits and initial buffer bindings belong to this execution, including on simultaneous replays.
template <CommandModel Model> class RenderPassCommands {
  wmtcmd_render_nop head_{WMTRenderCommandNop};
  WMTMemoryPointer *tail_ = &head_.next;
  std::span<wmtcmd_render_fence_op> fences_;
  std::span<wmtcmd_render_setbuffer> bindings_;

  template <typename T>
  void
  Append(std::span<T> &slots, T op) {
    auto &next = slots.front();
    slots = slots.subspan(1);
    next = op;
    tail_->set(&next);
    tail_ = &next.next;
  }

public:
  RenderPassCommands(std::span<wmtcmd_render_fence_op> fences, std::span<wmtcmd_render_setbuffer> bindings) :
      fences_(fences), bindings_(bindings) {}
  RenderPassCommands(const RenderPassCommands &) = delete;

  void
  Wait(WMT::Fence fence, WMTRenderStages stage) {
    Append(fences_, {WMTRenderCommandWaitForFence, {}, {}, fence.handle, stage});
  }

  void
  Bind(WMTRenderCommandType type, WMT::Buffer buffer, uint8_t index) {
    Append(bindings_, {.type = type, .buffer = buffer, .index = index});
  }

  const wmtcmd_render_nop *
  Before(wmtcmd_render_nop *draws) {
    tail_->set(draws);
    return &head_;
  }

  // only the implicit context owns the tail of a single-use pass.
  void
  Finish(RenderEncoderData &pass, const auto &pool) requires(Model == CommandModel::Implicit) {
    tail_ = &pass.cmd_tail->next;
    assert(!tail_->get());
    auto update = [&](auto id, WMTRenderStages stage) {
      Append(fences_, {WMTRenderCommandUpdateFence, {}, {}, pool[id].handle, stage});
    };
    pass.fence_update_vertex.forEach(
        pass.fence_update, [&](auto id) { update(id, WMTRenderStageFragment); },
        [&](auto id) { update(id, WMTRenderStagePreRaster); }
    );
  }
};

// Metal 4 blits wait and signal across all compute encoder stages.
template <CommandModel Model, typename Buffer, typename Pass, typename Op, size_t N>
inline void
EncodeComputePass(
    Buffer buffer, WMTSampleBufferAttachmentInfo &sample, Pass &pass, std::span<wmtcmd_compute_setbuffer> bindings,
    std::array<Op, N> &ops, auto waits, auto updates
) {
  constexpr bool copy = std::is_same_v<Pass, BlitEncoderData>;
  constexpr bool metal4 = std::is_same_v<Buffer, WMT::Metal4CommandBuffer>;
  static_assert(copy || std::is_same_v<Pass, ComputeEncoderData>);
  unsigned used = 0;
  auto fences = [&](auto type, auto each) {
    unsigned first = used;
    each([&](WMT::Fence fence) {
      assert(used < N);
      auto &op = ops[used];
      op = {.type = type, .fence = fence.handle};
      if (used > first)
        ops[used - 1].next.set(&op);
      ++used;
    });
    return std::span(ops).subspan(first, used - first);
  };
  if constexpr (metal4) {
    WMTConstMemoryPointer heads[4];
    uint32_t kinds[4], count = 0;
    auto add = [&](auto list) {
      if (!list.empty()) {
        heads[count].set(list.data());
        kinds[count++] = WMTMetal4Compute;
      }
    };
    add(fences(WMTComputeCommandWaitForFence, waits));
    add(bindings);
    heads[count].set(&pass.cmd_head);
    kinds[count++] = copy ? WMTMetal4Blit : WMTMetal4Compute;
    auto signals = fences(WMTComputeCommandUpdateFence, updates);
    add(signals);
    MTL4CommandBuffer_encodeComputePass(
        buffer, sample.sample_buffer ? &sample : nullptr, heads, kinds, count,
        Model == CommandModel::Explicit && signals.empty()
    );
  } else {
    static_assert(Model == CommandModel::Implicit);
    auto encode = [&](auto encoder, auto wait, auto signal) {
      decltype(pass.cmd_head) head{};
      auto tail = &head.next;
      auto link = [&](auto list) {
        if (!list.empty()) {
          tail->set(list.data());
          tail = &list.back().next;
        }
      };
      link(fences(wait, waits));
      link(bindings);
      tail->set(&pass.cmd_head);
      tail = &pass.cmd_tail->next;
      assert(!tail->get());
      link(fences(signal, updates));
      encoder.encodeCommands(&head);
      encoder.endEncoding();
    };
    if constexpr (copy)
      encode(sample.sample_buffer ? buffer.blitCommandEncoderWithSampleBuffers(&sample, 1) : buffer.blitCommandEncoder(),
             WMTBlitCommandWaitForFence, WMTBlitCommandUpdateFence);
    else
      encode(sample.sample_buffer ? buffer.computeCommandEncoder(sample, true) : buffer.computeCommandEncoder(true),
             WMTComputeCommandWaitForFence, WMTComputeCommandUpdateFence);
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

} // namespace mullion
