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
#include "mullion_resource_initializer.hpp"
#include <cstring>
#include "mullion_format.hpp"
#include "util_math.hpp"
#include <cstdint>
#include <mutex>

namespace mullion {

ResourceInitializer::UploadQueue::UploadQueue(WMT::Device device) :
    fence(device.newFence()), event(device.newSharedEvent()), staging(device) {
  if (!fence || !event)
    throw std::bad_alloc();
  submit.Create(device, fence, event, {});
  if (!submit.queue)
    throw std::bad_alloc();
}

ResourceInitializer::ResourceInitializer(WMT::Device device) : device_(device) {
  reset();
}

ResourceInitializer::~ResourceInitializer() {
  // a committed blit retains its Metal buffer, but not the pages the upload ring owns.
  const auto submitted = current_seq_id_ - 1;
  if (retired_ < submitted && !wait(submitted))
    ERR("Texture upload ", submitted, " did not complete before device teardown");
  ref_tracker.clear();
}

// a texture's level, its texels packed: rows of texels or of a compressed format's blocks, a multisampled texel its
// samples
struct PackedLevel {
  WMTSize size;
  size_t rows, bytes_per_row, bytes_per_image, bytes;

  PackedLevel(const Texture &texture, uint32_t level) :
      size{std::max(1u, texture.width() >> level), std::max(1u, texture.height() >> level),
           std::max(1u, texture.depth() >> level)} {
    const size_t extent = BlockExtent(texture.pixelFormat());
    rows = (size.height + extent - 1) / extent;
    bytes_per_row = MTLGetTexelSize(texture.pixelFormat()) * texture.sampleCount() * ((size.width + extent - 1) / extent);
    if (__builtin_mul_overflow(bytes_per_row, rows, &bytes_per_image) ||
        __builtin_mul_overflow(bytes_per_image, size.depth, &bytes))
      throw std::bad_alloc();
  }
};

static void
CopyToLevel(
    wmtcmd_blit_copy_from_buffer_to_texture &copy, TextureAllocation *allocation, uint32_t slice, uint32_t level,
    WMTSize size, size_t bytes_per_row, size_t bytes_per_image, WMTBlitOption options = WMTBlitOptionNone
) {
  copy.type = WMTBlitCommandCopyFromBufferToTexture;
  copy.options = options;
  copy.bytes_per_row = bytes_per_row;
  copy.bytes_per_image = bytes_per_image;
  copy.size = size;
  copy.dst = allocation->texture();
  copy.slice = slice;
  copy.level = level;
  copy.origin = {0, 0, 0};
}

uint64_t
ResourceInitializer::initWithZero(
    const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level
) {
  const auto planes = DepthStencilPlanarFlags(texture->pixelFormat());
  const bool is_3d = texture->textureType() == WMTTextureType3D;
  const PackedLevel packed(*texture, level);

  if (planes || texture->usage() & WMTTextureUsageRenderTarget)
    return retryWithFlush([&] {
      CommandTransaction tx(*this);
      if (!retainAllocation(allocation))
        return false;
      WMTRenderPassInfo *info = nullptr;
      if (!allocateClear(&info))
        return false;
      auto clear = [&](auto &attachment) {
        attachment.texture = allocation->texture();
        attachment.load_action = WMTLoadActionClear;
        attachment.store_action = WMTStoreActionStore;
        attachment.slice = slice;
        attachment.level = level;
      };
      info->render_target_array_length = is_3d ? packed.size.depth : 0;
      info->render_target_width = packed.size.width;
      info->render_target_height = packed.size.height;
      if (planes & 1)
        clear(info->depth), info->depth.clear_depth = 0;
      if (planes & 2)
        clear(info->stencil), info->stencil.clear_stencil = 0;
      if (!planes)
        clear(info->colors[0]), info->colors[0].clear_color = {0, 0, 0, 0};
      tx.commit();
      return true;
    });

  return retryWithFlush([&] {
    allocateZeroBuffer(packed.bytes);
    CommandTransaction tx(*this);
    if (!retainAllocation(allocation))
      return false;
    ZeroCopy *zero = nullptr;
    if (!allocateBlit(&zero))
      return false;
    zero->copy.src_offset = 0;
    CopyToLevel(
        zero->copy, allocation, slice, level, packed.size, packed.bytes_per_row, is_3d ? packed.bytes_per_image : 0
    );
    zero->previous = zero_copies_;
    zero_copies_ = zero;
    tx.commit();
    return true;
  });
}

uint64_t
ResourceInitializer::initWithData(
    const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, const void *data,
    size_t row_pitch, size_t depth_pitch, uint32_t format_flags
) {
  if (texture->pixelFormat() == WMTPixelFormatDepth32Float_Stencil8)
    return initDepthStencilWithData(
        texture, allocation, slice, level, data, row_pitch, (format_flags & MTL_DXGI_FORMAT_EMULATED_D24)
    );

  const PackedLevel packed(*texture, level);
  const bool is_1d = texture->textureType() == WMTTextureType1D || texture->textureType() == WMTTextureType1DArray;
  const bool is_3d = texture->textureType() == WMTTextureType3D;
  // pitches advance the source. even a zero pitch repeats a whole row or slice (D3D11.3, 5.5).
  const size_t src_row = is_1d ? packed.bytes_per_row : row_pitch;
  const size_t src_image = is_3d ? depth_pitch : packed.bytes_per_image;

  return retryWithFlush([&] {
    CommandTransaction tx(*this);
    wmtcmd_blit_copy_from_buffer_to_texture *copy = nullptr;
    if (!allocateBlit(&copy))
      return false;

    auto *upload = static_cast<uint8_t *>(allocateUpload(*copy, packed.bytes));
    if (!retainAllocation(allocation))
      return false;
    for (size_t image = 0; image < packed.size.depth; image++) {
      auto *dst = upload + image * packed.bytes_per_image;
      auto *src = static_cast<const uint8_t *>(data) + image * src_image;
      if (format_flags & MTL_DXGI_FORMAT_EMULATED_RGB32) {
        for (size_t row = 0; row < packed.rows; row++)
          CopyRGB32(dst + row * packed.bytes_per_row, src + row * src_row, packed.size.width, true);
      } else {
        CopyTextureRows(dst, packed.bytes_per_row, src, src_row, packed.bytes_per_row, packed.rows);
      }
    }
    CopyToLevel(
        *copy, allocation, slice, level, packed.size, packed.bytes_per_row, is_3d ? packed.bytes_per_image : 0
    );
    tx.commit();
    return true;
  });
}

uint64_t
ResourceInitializer::initDepthStencilWithData(
    const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, const void *data,
    size_t row_pitch, bool is_d24s8
) {
  auto width_sub = std::max(1u, texture->width() >> level);
  auto height_sub = std::max(1u, texture->height() >> level);

  size_t depth_bytes_per_row = 4 * width_sub;
  size_t stencil_bytes_per_row = align(width_sub, 4u);

  size_t depth_bytes_per_image = depth_bytes_per_row * height_sub;
  size_t stencil_bytes_per_image = stencil_bytes_per_row * height_sub;

  return retryWithFlush([&] {
    CommandTransaction tx(*this);
    wmtcmd_blit_copy_from_buffer_to_texture *depth_copy = nullptr;
    if (!allocateBlit(&depth_copy))
      return false;
    wmtcmd_blit_copy_from_buffer_to_texture *stencil_copy = nullptr;
    if (!allocateBlit(&stencil_copy))
      return false;

    auto *depth_plane = static_cast<float *>(allocateUpload(*depth_copy, depth_bytes_per_image));
    auto *stencil_plane = static_cast<uint8_t *>(allocateUpload(*stencil_copy, stencil_bytes_per_image));
    if (!retainAllocation(allocation))
      return false;
    for (auto row = 0u; row < height_sub; row++) {
      auto src_data = static_cast<const uint8_t *>(ptr_add(data, row * row_pitch));
      float *depth_row = depth_plane + row * width_sub;
      uint8_t *stencil_row = stencil_plane + row * stencil_bytes_per_row;
      if (is_d24s8) {
        for (auto x = 0u; x < width_sub; x++) {
          uint32_t packed;
          memcpy(&packed, src_data + x * 4, 4);
          depth_row[x] = (float)(packed & 0xFFFFFF) / (float)(0xFFFFFF);
          stencil_row[x] = (uint8_t)(packed >> 24);
        }
      } else {
        for (auto x = 0u; x < width_sub; x++) {
          memcpy(depth_row + x, src_data + x * 8, 4);
          stencil_row[x] = src_data[x * 8 + 4];
        }
      }
    }
    const WMTSize size{width_sub, height_sub, 1};
    CopyToLevel(
        *depth_copy, allocation, slice, level, size, depth_bytes_per_row, 0, WMTBlitOptionDepthFromDepthStencil
    );
    CopyToLevel(
        *stencil_copy, allocation, slice, level, size, stencil_bytes_per_row, 0, WMTBlitOptionStencilFromDepthStencil
    );
    tx.commit();
    return true;
  });
}

std::uint64_t
ResourceInitializer::flushInternal() {
  auto pool = WMT::MakeAutoreleasePool();
  auto &pending = upload_->pending;
  retire(current_seq_id_ > pending.size() ? current_seq_id_ - pending.size() : 0);
  const auto seq = current_seq_id_++;
  auto &commands = pending[seq % pending.size()];
  commands = upload_->submit.Begin(seq);
  if (commands) {
    encode(commands);
    MTL4CommandBuffer_commitAndSignal(commands);
  } else {
    // release dependent queues even when there is no buffer to commit
    upload_->submit.queue.signalEvent(upload_->event, seq);
  }
  reset();
  return seq;
}

// an event orders the GPU queues. only feedback distinguishes a successful upload from a rejected one.
void
ResourceInitializer::retire(uint64_t through) {
  if (!upload_)
    return;
  auto &pending = upload_->pending;
  while (retired_ + 1 < current_seq_id_) {
    const auto seq = retired_ + 1;
    auto &commands = pending[seq % pending.size()];
    auto status = commands ? commands.status() : WMTCommandBufferStatusError;
    if (status <= WMTCommandBufferStatusScheduled) {
      if (seq > through)
        break;
      commands.waitUntilCompleted();
      status = commands.status();
    }
    if (status != WMTCommandBufferStatusCompleted)
      failed_ = true;
    commands = nullptr;
    retired_ = seq;
  }
  upload_->staging.free_blocks(retired_);
}

uint64_t
ResourceInitializer::flushToWait() {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (!idle())
    return flushInternal();
  retire(0);
  const auto submitted = current_seq_id_ - 1;
  return !failed_ && retired_ == submitted ? 0 : submitted;
}

bool
ResourceInitializer::wait(uint64_t seq_id) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  retire(seq_id);
  return !failed_ && seq_id <= retired_;
}

void
ResourceInitializer::reset() {
  cpu_command_heap_offset = 0;
  zero_copies_ = nullptr;

  clear_render_pass_head.next = nullptr;
  clear_render_pass_tail = &clear_render_pass_head;

  blit_cmd_head.type = WMTBlitCommandNop;
  blit_cmd_head.next.set(nullptr);
  blit_cmd_tail = (wmtcmd_base *)&blit_cmd_head;

  ref_tracker.clear();
}

void
ResourceInitializer::encode(WMT::Metal4CommandBuffer cmdbuf) {
  for (auto pass = clear_render_pass_head.next; pass; pass = pass->next)
    MTL4CommandBuffer_encodeRenderPass(cmdbuf, &pass->info, nullptr, nullptr, 0);

  if (blit_cmd_head.next.ptr) {
    // a larger texture can replace the source while earlier copies are still queued
    for (auto zero = zero_copies_; zero; zero = zero->previous)
      zero->copy.src = zero_buffer_;
    auto b = cmdbuf.blitCommandEncoder();
    b.encodeCommands(&blit_cmd_head);
    b.endEncoding();
  }
}

void *
ResourceInitializer::allocateUpload(wmtcmd_blit_copy_from_buffer_to_texture &copy, size_t size) {
  auto [block, offset] =
      upload_->staging.allocate(current_seq_id_, retired_, size, kResourceInitializerGpuUploadHeapAlignment);
  auto slice = block.slice(offset);
  copy.src = slice.buffer;
  copy.src_offset = slice.offset;
  return slice.mapped;
}

bool
ResourceInitializer::retainAllocation(Allocation *allocation) {
  constexpr size_t block_size = 0x20;
  while (unlikely(!ref_tracker.track(allocation))) {
    auto temp = allocateCpuHeap<intptr_t[block_size]>();
    if (!temp)
      return false;
    ref_tracker.addStorage(temp, block_size * sizeof(intptr_t));
  }
  return true;
}

void
ResourceInitializer::allocateZeroBuffer(size_t size) {
  if (zero_buffer_size_ < size) {
    // Metal makes a buffer filled with zeros (MTLDevice, makeBuffer(length:options:))
    WMTBufferInfo buffer_info;
    buffer_info.gpu_address = 0;
    buffer_info.length = size;
    buffer_info.memory.set(nullptr);
    buffer_info.options = WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked;
    auto buffer = device_.newBuffer(buffer_info);
    if (!buffer)
      throw std::bad_alloc();
    zero_buffer_ = std::move(buffer);
    zero_buffer_size_ = size;
  }
}

} // namespace mullion