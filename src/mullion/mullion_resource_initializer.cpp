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

ResourceInitializer::ResourceInitializer(WMT::Device device) :
    device_(device),
    uploads_(
        {device,
         WMTResourceStorageModeShared | WMTResourceCPUCacheModeWriteCombined | WMTResourceHazardTrackingModeUntracked}
    ) {
  upload_queue_ = device.newCommandQueue(kResourceInitializerChunks);
  upload_queue_event_ = device.newSharedEvent();

  cpu_command_heap = malloc(kResourceInitializerCpuCommandHeapSize);
  reset();
}

ResourceInitializer::~ResourceInitializer() {
  // a committed blit retains its Metal buffer, but not the pages the upload ring owns.
  const auto submitted = current_seq_id_ - 1;
  if (cached_coherent_seq_id < submitted && !wait(submitted))
    ERR("Texture upload ", submitted, " did not complete before device teardown");
  ref_tracker.clear();
  free(cpu_command_heap);
}

uint64_t
ResourceInitializer::initWithZero(BufferAllocation *buffer, uint64_t offset, uint64_t length) {
  return retryWithFlush([&] {
    CommandTransaction tx(*this);
    if (!retainAllocation(buffer))
      return false;
    wmtcmd_blit_fillbuffer *fill = nullptr;
    if (!allocateBlit(&fill))
      return false;
    fill->type = WMTBlitCommandFillBuffer;
    fill->buffer = buffer->buffer();
    fill->offset = offset;
    fill->length = length;
    fill->value = 0;
    tx.commit();
    return true;
  });
}

uint64_t
ResourceInitializer::initDepthStencilWithZero(
    const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, uint32_t dsv_planar
) {
  auto width_sub = std::max(1u, texture->width() >> level);
  auto height_sub = std::max(1u, texture->height() >> level);

  return retryWithFlush([&] {
    CommandTransaction tx(*this);
    if (!retainAllocation(allocation))
      return false;
    WMTRenderPassInfo *info = nullptr;
    if (!allocateClear(&info))
      return false;

    info->render_target_array_length = 0;
    info->render_target_width = width_sub;
    info->render_target_height = height_sub;
    if (dsv_planar & 1) {
      info->depth.texture = allocation->texture();
      info->depth.clear_depth = 0;
      info->depth.load_action = WMTLoadActionClear;
      info->depth.store_action = WMTStoreActionStore;
      info->depth.slice = slice;
      info->depth.level = level;
    }
    if (dsv_planar & 2) {
      info->stencil.texture = allocation->texture();
      info->stencil.clear_stencil = 0;
      info->stencil.load_action = WMTLoadActionClear;
      info->stencil.store_action = WMTStoreActionStore;
      info->stencil.slice = slice;
      info->stencil.level = level;
    }

    tx.commit();
    return true;
  });
}

uint64_t
ResourceInitializer::initRenderTargetWithZero(
    const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level
) {
  auto width_sub = std::max(1u, texture->width() >> level);
  auto height_sub = std::max(1u, texture->height() >> level);

  return retryWithFlush([&] {
    CommandTransaction tx(*this);
    if (!retainAllocation(allocation))
      return false;
    WMTRenderPassInfo *info = nullptr;
    if (!allocateClear(&info))
      return false;

    info->render_target_array_length = texture->textureType() == WMTTextureType3D ? (texture->depth() >> level) : 0;
    info->render_target_width = width_sub;
    info->render_target_height = height_sub;
    info->colors[0].texture = allocation->texture();
    info->colors[0].load_action = WMTLoadActionClear;
    info->colors[0].clear_color = {0, 0, 0, 0};
    info->colors[0].store_action = WMTStoreActionStore;
    info->colors[0].slice = slice;
    info->colors[0].level = level;

    tx.commit();
    return true;
  });
}

uint64_t
ResourceInitializer::initWithZero(
    const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level
) {
  if (auto dsv_planar = DepthStencilPlanarFlags(texture->pixelFormat())) {
    return initDepthStencilWithZero(texture, allocation, slice, level, dsv_planar);
  }
  if (texture->usage() & WMTTextureUsageRenderTarget) {
    return initRenderTargetWithZero(texture, allocation, slice, level);
  }

  auto width_sub = std::max(1u, texture->width() >> level);
  auto height_sub = std::max(1u, texture->height() >> level);
  auto depth_sub = std::max(1u, texture->depth() >> level);

  auto block_size = 1u;

  switch (texture->pixelFormat()) {
  case WMTPixelFormatBC1_RGBA:
  case WMTPixelFormatBC1_RGBA_sRGB:
  case WMTPixelFormatBC2_RGBA:
  case WMTPixelFormatBC2_RGBA_sRGB:
  case WMTPixelFormatBC3_RGBA:
  case WMTPixelFormatBC3_RGBA_sRGB:
  case WMTPixelFormatBC4_RSnorm:
  case WMTPixelFormatBC4_RUnorm:
  case WMTPixelFormatBC5_RGUnorm:
  case WMTPixelFormatBC5_RGSnorm:
  case WMTPixelFormatBC6H_RGBUfloat:
  case WMTPixelFormatBC6H_RGBFloat:
  case WMTPixelFormatBC7_RGBAUnorm:
  case WMTPixelFormatBC7_RGBAUnorm_sRGB:
    block_size = 4u;
    break;
  default:
    break;
  }

  bool is_3d_tex = texture->textureType() == WMTTextureType3D;
  // a multisampled texel is its samples
  size_t texel_size = MTLGetTexelSize(texture->pixelFormat()) * texture->sampleCount();
  size_t bytes_per_row_needed = texel_size * align(width_sub, block_size) / block_size;
  size_t bytes_per_image_needed = bytes_per_row_needed * align(height_sub, block_size) / block_size;
  size_t total_bytes_needed = bytes_per_image_needed * depth_sub;

  return retryWithFlush([&] {
    WMT::Buffer zero = allocateZeroBuffer(total_bytes_needed);
    if (!zero)
      return false;
    CommandTransaction tx(*this);
    if (!retainAllocation(allocation))
      return false;
    wmtcmd_blit_copy_from_buffer_to_texture *copy = nullptr;
    if (!allocateBlit(&copy))
      return false;

    copy->type = WMTBlitCommandCopyFromBufferToTexture;
    copy->options = WMTBlitOptionNone;
    copy->src = zero;
    copy->src_offset = 0;
    copy->bytes_per_row = bytes_per_row_needed;
    copy->bytes_per_image = is_3d_tex ? bytes_per_image_needed : 0;
    copy->size = {width_sub, height_sub, depth_sub};
    copy->dst = allocation->texture();
    copy->slice = slice;
    copy->level = level;
    copy->origin = {0, 0, 0};
    tx.commit();
    return true;
  });
}

uint64_t
ResourceInitializer::initWithData(
    const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, const void *data,
    size_t row_pitch, size_t depth_pitch, uint32_t format_flags
) {
  auto width_sub = std::max(1u, texture->width() >> level);
  auto height_sub = std::max(1u, texture->height() >> level);
  auto depth_sub = std::max(1u, texture->depth() >> level);

  auto block_size = 1u;

  switch (texture->pixelFormat()) {
  case WMTPixelFormatBC1_RGBA:
  case WMTPixelFormatBC1_RGBA_sRGB:
  case WMTPixelFormatBC2_RGBA:
  case WMTPixelFormatBC2_RGBA_sRGB:
  case WMTPixelFormatBC3_RGBA:
  case WMTPixelFormatBC3_RGBA_sRGB:
  case WMTPixelFormatBC4_RSnorm:
  case WMTPixelFormatBC4_RUnorm:
  case WMTPixelFormatBC5_RGUnorm:
  case WMTPixelFormatBC5_RGSnorm:
  case WMTPixelFormatBC6H_RGBUfloat:
  case WMTPixelFormatBC6H_RGBFloat:
  case WMTPixelFormatBC7_RGBAUnorm:
  case WMTPixelFormatBC7_RGBAUnorm_sRGB:
    block_size = 4u;
    break;
  case WMTPixelFormatDepth32Float_Stencil8:
    return initDepthStencilWithData(
        texture, allocation, slice, level, data, row_pitch, (format_flags & MTL_DXGI_FORMAT_EMULATED_D24)
    );
  default:
    break;
  }

  bool is_1d_tex = (texture->textureType() == WMTTextureType1D) || (texture->textureType() == WMTTextureType1DArray);
  bool is_3d_tex = texture->textureType() == WMTTextureType3D;
  size_t texel_size = MTLGetTexelSize(texture->pixelFormat());
  size_t bytes_per_row_needed = texel_size * align(width_sub, block_size) / block_size;
  // pitches advance the source. even a zero pitch repeats a whole row or slice (D3D11.3, 5.5).
  const size_t bytes_per_row_increment = is_1d_tex ? bytes_per_row_needed : row_pitch;
  const size_t rows = align(height_sub, block_size) / block_size;
  size_t bytes_per_image_needed, total_bytes_needed;
  if (__builtin_mul_overflow(bytes_per_row_needed, rows, &bytes_per_image_needed) ||
      __builtin_mul_overflow(bytes_per_image_needed, depth_sub, &total_bytes_needed))
    throw std::bad_alloc();
  const size_t bytes_per_image_increment = is_3d_tex ? depth_pitch : bytes_per_image_needed;

  return retryWithFlush([&] {
    CommandTransaction tx(*this);
    wmtcmd_blit_copy_from_buffer_to_texture *copy = nullptr;
    if (!allocateBlit(&copy))
      return false;

    auto *upload = static_cast<uint8_t *>(allocateUpload(*copy, total_bytes_needed));
    if (!retainAllocation(allocation))
      return false;
    for (auto depth = 0u; depth < depth_sub; depth++) {
      auto *dst = upload + depth * bytes_per_image_needed;
      auto *src = static_cast<const uint8_t *>(data) + depth * bytes_per_image_increment;
      if (format_flags & MTL_DXGI_FORMAT_EMULATED_RGB32) {
        for (size_t row = 0; row < rows; row++)
          CopyRGB32(dst + row * bytes_per_row_needed, src + row * bytes_per_row_increment, width_sub, true);
      } else if (bytes_per_row_increment != bytes_per_row_needed) {
        for (size_t row = 0; row < rows; row++)
          memcpy(dst + row * bytes_per_row_needed, src + row * bytes_per_row_increment, bytes_per_row_needed);
      } else {
        memcpy(dst, src, bytes_per_image_needed);
      }
    }

    copy->type = WMTBlitCommandCopyFromBufferToTexture;
    copy->options = WMTBlitOptionNone;
    copy->bytes_per_row = bytes_per_row_needed;
    copy->bytes_per_image = is_3d_tex ? bytes_per_image_needed : 0;
    copy->size = {width_sub, height_sub, depth_sub};
    copy->dst = allocation->texture();
    copy->slice = slice;
    copy->level = level;
    copy->origin = {0, 0, 0};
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
    depth_copy->type = WMTBlitCommandCopyFromBufferToTexture;
    depth_copy->bytes_per_row = depth_bytes_per_row;
    depth_copy->bytes_per_image = 0;
    depth_copy->size = {width_sub, height_sub, 1};
    depth_copy->dst = allocation->texture();
    depth_copy->slice = slice;
    depth_copy->level = level;
    depth_copy->origin = {0, 0, 0};
    depth_copy->options = WMTBlitOptionDepthFromDepthStencil;

    stencil_copy->type = WMTBlitCommandCopyFromBufferToTexture;
    stencil_copy->bytes_per_row = stencil_bytes_per_row;
    stencil_copy->bytes_per_image = 0;
    stencil_copy->size = {width_sub, height_sub, 1};
    stencil_copy->dst = allocation->texture();
    stencil_copy->slice = slice;
    stencil_copy->level = level;
    stencil_copy->origin = {0, 0, 0};
    stencil_copy->options = WMTBlitOptionStencilFromDepthStencil;

    tx.commit();
    return true;
  });
}

std::uint64_t
ResourceInitializer::flushInternal() {
  auto pool = WMT::MakeAutoreleasePool();

  auto seq_id = current_seq_id_++;
  auto cmdbuf = upload_queue_.commandBuffer();
  encode(cmdbuf);
  cmdbuf.encodeSignalEvent(upload_queue_event_, seq_id);
  cmdbuf.commit();
  reset();
  cached_coherent_seq_id = upload_queue_event_.signaledValue();
  uploads_.free_blocks(cached_coherent_seq_id);
  return seq_id;
}

uint64_t
ResourceInitializer::flushToWait() {
  std::lock_guard<mullion::mutex> lock(mutex_);

  if (idle()) {
    uploads_.free_blocks(cached_coherent_seq_id);
    if (cached_coherent_seq_id == current_seq_id_ - 1)
      return 0;
    cached_coherent_seq_id = upload_queue_event_.signaledValue();
    if (cached_coherent_seq_id == current_seq_id_ - 1)
      return 0;
    return current_seq_id_ - 1;
  }

  return flushInternal();
}

void
ResourceInitializer::reset() {
  cpu_command_heap_offset = 0;

  clear_render_pass_head.next = nullptr;
  clear_render_pass_tail = &clear_render_pass_head;

  blit_cmd_head.type = WMTBlitCommandNop;
  blit_cmd_head.next.set(nullptr);
  blit_cmd_tail = (wmtcmd_base *)&blit_cmd_head;

  ref_tracker.clear();
}

void
ResourceInitializer::encode(WMT::CommandBuffer cmdbuf) {

  auto clear_pass = clear_render_pass_head.next;
  while (clear_pass) {
    auto r = cmdbuf.renderCommandEncoder(clear_pass->info);
    r.endEncoding();
    clear_pass = clear_pass->next;
  }

  if (blit_cmd_head.next.ptr) {
    auto b = cmdbuf.blitCommandEncoder();
    b.encodeCommands(&blit_cmd_head);
    b.endEncoding();
  }
}

void *
ResourceInitializer::allocateUpload(wmtcmd_blit_copy_from_buffer_to_texture &copy, size_t size) {
  auto [block, offset] =
      uploads_.allocate(current_seq_id_, cached_coherent_seq_id, size, kResourceInitializerGpuUploadHeapAlignment);
  copy.src = block.buffer;
  copy.src_offset = offset;
  return ptr_add(block.pages.get(), offset);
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

WMT::Buffer
ResourceInitializer::allocateZeroBuffer(size_t size) {
  if (zero_buffer_size_ < size) {
    // queued copies hold the old buffer's handle until the blits have been submitted
    if (zero_buffer_ && blit_cmd_head.next.ptr)
      return {};

    CommandTransaction tx(*this);
    wmtcmd_blit_fillbuffer *fill = nullptr;
    if (!allocateBlit(&fill)) {
      return {};
    }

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

    fill->type = WMTBlitCommandFillBuffer;
    fill->buffer = zero_buffer_;
    fill->length = size;
    fill->offset = 0;
    fill->value = 0;
    tx.commit();
  }
  return zero_buffer_;
}

} // namespace mullion