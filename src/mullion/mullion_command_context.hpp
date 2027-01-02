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
#include <cstdlib>
#include <cstring>
#include "mullion_buffer.hpp"
#include "mullion_command_constants.hpp"
#include "mullion_pass.hpp"
#include "mullion_texture.hpp"
#include "log/log.hpp"

namespace mullion {

struct ComputeKernel {
  const char *name;
  WMT::ComputePipelineState pipeline{};
};

template <typename Context> struct PassRecorder {
  Context &ctx;
  static constexpr CommandModel command_model = Context::command_model;

  WMT::ComputePipelineState getComputePipeline(std::string name);
  void startComputePass();
  void endPass();
  void startBlitPass();
  void startRenderPass();

  [[nodiscard]] bool
  startComputePass(ComputeKernel &kernel, WMTSize group) {
    if (!kernel.pipeline) {
      kernel.pipeline = getComputePipeline(kernel.name);
      if (!kernel.pipeline) {
        ERR("Failed to create compute pipeline ", kernel.name);
        if constexpr (Context::command_model == CommandModel::Implicit) {
          if (auto &failed = ctx.queue().device_failed)
            failed();
        } else {
          ctx.exhausted_ = true;
        }
        return false;
      }
    }
    startComputePass();
    setComputePSO(kernel.pipeline, group);
    return true;
  }

  void
  waitForPreviousPass() {
    if constexpr (Context::command_model == CommandModel::Implicit) {
      assert(ctx.encoder_last->id != ~0ull);
      ctx.encoder_current->fence_wait.set(ctx.encoder_last->id);
    }
  }

  void
  setComputeBuffer(
      uint32_t index, WMT::Buffer buffer, uint64_t offset, WMTComputeCommandType type = WMTComputeCommandSetBuffer
  ) {
    auto &cmd = RecordCommand<wmtcmd_compute_setbuffer>(ctx, type);
    cmd.buffer = buffer;
    cmd.offset = offset;
    cmd.index = index;
  }

  template <typename Type>
  Type
  pipelineCommand(Type resident, Type local) const {
    if constexpr (Context::command_model == CommandModel::Implicit)
      return ctx.uses_residency_set ? resident : local;
    return resident;
  }

  void
  setComputePSO(WMT::ComputePipelineState pso, WMTSize tgsize) {
    auto type = pipelineCommand(WMTComputeCommandSetPSO, WMTComputeCommandSetLocalPSO);
    auto &setpso = RecordCommand<wmtcmd_compute_setpso>(ctx, type);
    setpso.pso = pso;
    setpso.threadgroup_size = tgsize;
  }

  void
  dispatch(WMTSize size, WMTComputeCommandType type = WMTComputeCommandDispatchThreads) {
    auto &dispatch = RecordCommand<wmtcmd_compute_dispatch>(ctx, type);
    dispatch.size = size;
  }

  void
  setComputeTexture(uint32_t index, WMT::Texture texture) {
    auto &settex = RecordCommand<wmtcmd_compute_settexture>(ctx, WMTComputeCommandSetTexture);
    settex.texture = texture;
    settex.index = index;
  }

  void
  setComputeTexture(uint32_t index, const Rc<Texture> &texture, uint64_t viewId, int flags) {
    setComputeTexture(index, textureView<PipelineStage::Compute>(texture, viewId, flags).texture);
  }

  // binds the window of the view that holds texel `first`, which becomes that texel's index in it
  void
  setComputeTexelBuffer(uint32_t index, const Rc<Buffer> &buffer, uint64_t viewId, int flags, uint64_t &first) {
    auto [view, texel] = [&] {
      if constexpr (Context::command_model == CommandModel::Implicit)
        return ctx.accessView(buffer, viewId, flags, first);
      else
        return buffer->view_(viewId, buffer->current(), first);
    }();
    first = texel;
    setComputeTexture(index, view.texture);
  }

  void
  setComputeBuffer(uint32_t index, const Rc<Buffer> &buffer, uint64_t offset, uint32_t length, int flags) {
    auto [allocation, base] = [&] {
      if constexpr (Context::command_model == CommandModel::Implicit)
        return ctx.access(buffer, offset, length, flags);
      else
        return std::pair{buffer->current(), uint64_t(0)};
    }();
    auto &setbuf = RecordCommand<wmtcmd_compute_setbuffer>(ctx, WMTComputeCommandSetBuffer);
    setbuf.buffer = allocation->buffer();
    setbuf.index = index;
    setbuf.offset = base + offset;
  }

  void *
  setComputeBytes(uint32_t index, uint32_t length) {
    auto &setmeta = RecordCommand<wmtcmd_compute_setbytes>(ctx, WMTComputeCommandSetBytes);
    void *temp = ctx.AllocateCPUHeap(length, 16);
    setmeta.bytes.set(temp);
    setmeta.length = length;
    setmeta.index = index;
    return temp;
  }

  template <typename Bytes>
  void
  setComputeConstants(uint32_t index, const Bytes &bytes) {
    memcpy(setComputeBytes(index, uint32_t(sizeof(bytes))), &bytes, sizeof(bytes));
  }

  // attachments have one array length and sample count. color slots are contiguous.
  void
  setColorAttachment(uint32_t index, const Rc<Texture> &texture, uint64_t viewId, uint32_t depth_plane) {
    auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);

    encoder->colors[index].attachment =
        textureView<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write | ResourceAccess::Attachment);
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

  void
  setDepthStencilAttachment(const Rc<Texture> &texture, uint64_t viewId, uint32_t dsv_flag) {
    auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
    if (dsv_flag & 1) {
      encoder->depth.attachment =
          textureView<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write | ResourceAccess::Attachment);
      encoder->depth.load_action = WMTLoadActionLoad;
      encoder->depth.store_action = WMTStoreActionStore;
    }
    if (dsv_flag & 2) {
      encoder->stencil.attachment =
          textureView<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Write | ResourceAccess::Attachment);
      encoder->stencil.load_action = WMTLoadActionLoad;
      encoder->stencil.store_action = WMTStoreActionStore;
    }
    encoder->dsv_planar_flags = dsv_flag;
    encoder->render_target_width = std::min<uint32_t>(encoder->render_target_width, texture->width(viewId));
    encoder->render_target_height = std::min<uint32_t>(encoder->render_target_height, texture->height(viewId));
    encoder->render_target_array_length = texture->arrayLength(viewId);
    encoder->default_raster_sample_count = texture->sampleCount();
  }

  wmtcmd_render_setpso &
  setRenderPSO(WMT::RenderPipelineState pso) {
    auto type = pipelineCommand(WMTRenderCommandSetPSO, WMTRenderCommandSetLocalPSO);
    auto &cmd = RecordCommand<wmtcmd_render_setpso>(ctx, type);
    cmd.pso = pso;
    return cmd;
  }

  void
  setViewport(WMTViewport viewport) {
    auto &cmd = RecordCommand<wmtcmd_render_setviewport>(ctx, WMTRenderCommandSetViewport);
    cmd.viewport = viewport;
  }

  void
  setDepthStencilState(WMT::DepthStencilState dsso) {
    auto &cmd = RecordCommand<wmtcmd_render_setdepthstencilstate>(ctx, WMTRenderCommandSetDepthStencilState);
    cmd.depth_stencil_state = dsso;
  }

  void
  setScissorRect(WMTScissorRect rect) {
    if constexpr (Context::command_model == CommandModel::Explicit) {
      auto encoder = static_cast<RenderEncoderData *>(ctx.encoder_current);
      rect.x = std::min<uint64_t>(rect.x, encoder->render_target_width);
      rect.y = std::min<uint64_t>(rect.y, encoder->render_target_height);
      rect.width = std::min<uint64_t>(rect.width, encoder->render_target_width - rect.x);
      rect.height = std::min<uint64_t>(rect.height, encoder->render_target_height - rect.y);
    }
    auto &cmd = RecordCommand<wmtcmd_render_setscissorrect>(ctx, WMTRenderCommandSetScissorRect);
    cmd.scissor_rect = rect;
  }

  void
  setBlendFactor(std::span<const float, 4> factor) {
    auto &cmd = RecordCommand<wmtcmd_render_setblendcolor>(ctx, WMTRenderCommandSetBlendFactor);
    cmd.red = factor[0];
    cmd.green = factor[1];
    cmd.blue = factor[2];
    cmd.alpha = factor[3];
  }

  void
  setStencilReference(uint8_t front, uint8_t back) {
    auto &cmd = RecordCommand<wmtcmd_render_setstencilref>(ctx, WMTRenderCommandSetStencilRef);
    cmd.stencil_ref = front;
    cmd.back_stencil_ref = back;
  }

  void
  setFragmentTexture(uint32_t index, const Rc<Texture> &texture, uint64_t viewId) {
    auto &settex = RecordCommand<wmtcmd_render_settexture>(ctx, WMTRenderCommandSetFragmentTexture);
    settex.texture = textureView<PipelineStage::Pixel>(texture, viewId, ResourceAccess::Read).texture;
    settex.index = index;
  }

  void *
  setFragmentBytes(uint32_t index, uint32_t length) {
    auto &setmeta = RecordCommand<wmtcmd_render_setbytes>(ctx, WMTRenderCommandSetFragmentBytes);
    void *temp = ctx.AllocateCPUHeap(length, 16);
    setmeta.bytes.set(temp);
    setmeta.length = length;
    setmeta.index = index;
    return temp;
  }

  void
  draw(
      WMTPrimitiveType primitive, uint32_t vertex_start, uint32_t vertex_count, int32_t base_instance,
      uint32_t instance_count
  ) {
    auto &draw = RecordCommand<wmtcmd_render_draw>(ctx, WMTRenderCommandDraw);
    draw.primitive_type = primitive;
    draw.vertex_start = vertex_start;
    draw.vertex_count = vertex_count;
    draw.base_instance = base_instance;
    draw.instance_count = instance_count;
  }

private:
  template <PipelineStage stage>
  TextureView &
  textureView(const Rc<Texture> &texture, uint64_t viewId, int flags) {
    if constexpr (Context::command_model == CommandModel::Implicit)
      return ctx.template access<stage>(texture, viewId, flags);
    else
      return texture->view(viewId);
  }
};

template <typename Context, WMTComputeCommandType Staging = WMTComputeCommandSetBuffer> class RGB32Copy {
public:
  RGB32Copy(Context &ctx) : ctx_(ctx) {}

  void run(bool expand, WMT::Buffer src, uint64_t src_offset, WMT::Buffer dst, uint64_t dst_offset,
           RGB32CopyLayout layout, WMTSize size) {
    auto &pso = pipelines_[expand];
    if (!pso) {
      pso = ctx_.getComputePipeline(expand ? "cs_expand_rgb32" : "cs_pack_rgb32");
      if (!pso) {
        ERR("Failed to create RGB32 transfer pipeline");
        abort();
      }
    }
    ctx_.endPass();
    ctx_.startComputePass();
    ctx_.waitForPreviousPass();
    ctx_.setComputePSO(pso, {pso.threadExecutionWidth(), 1, 1});
    ctx_.setComputeBuffer(0, src, src_offset, expand ? WMTComputeCommandSetBuffer : Staging);
    ctx_.setComputeBuffer(1, dst, dst_offset, expand ? Staging : WMTComputeCommandSetBuffer);
    memcpy(ctx_.setComputeBytes(2, sizeof(layout)), &layout, sizeof(layout));
    ctx_.dispatch(size);
    ctx_.endPass();
    ctx_.startBlitPass();
    ctx_.waitForPreviousPass();
  }

private:
  PassRecorder<Context> ctx_;
  WMT::ComputePipelineState pipelines_[2];
};

} // namespace mullion
