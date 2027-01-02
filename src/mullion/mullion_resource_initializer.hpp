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
#include "mullion_api.hpp"
#include "Metal.hpp"
#include "mullion_buffer.hpp"
#include "mullion_context.hpp"
#include "mullion_ring_bump_allocator.hpp"
#include "mullion_submission.hpp"
#include "mullion_texture.hpp"
#include <cstddef>
#include <memory>
#include <new>

namespace mullion {

constexpr size_t kResourceInitializerCpuCommandHeapSize = 0x100000; // 1MB
constexpr size_t kResourceInitializerGpuUploadHeapSize = 0x2000000; // 32MB
constexpr size_t kResourceInitializerGpuUploadHeapAlignment = 256;

class ResourceInitializer {
public:
  MULLION_API ResourceInitializer(WMT::Device device);
  MULLION_API ~ResourceInitializer();

  MULLION_API uint64_t initWithZero(const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level);
  MULLION_API uint64_t initWithData(
      const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, const void *data,
      size_t row_pitch, size_t depth_pitch, uint32_t format_flags
  );

  /*
   * Flush pending works and return the event id to wait
   * 0 may be returned, meaning no work to wait
   */
  MULLION_API uint64_t flushToWait();

  MULLION_API bool wait(uint64_t seq_id);

  WMT::Event
  event() {
    return upload_->event;
  }

private:
  struct UploadQueue {
    explicit UploadQueue(WMT::Device device);
    WMT::Reference<WMT::Fence> fence;
    WMT::Reference<WMT::SharedEvent> event;
    SubmissionQueue submit;
    std::array<WMT::Reference<WMT::Metal4CommandBuffer>, kCommandChunkCount> pending{};
    RingBumpState<StagingBufferBlockAllocator, kResourceInitializerGpuUploadHeapSize, null_mutex> staging;
    alignas(std::max_align_t) std::byte commands[kResourceInitializerCpuCommandHeapSize];
  };

  uint64_t flushInternal();
  void retire(uint64_t through);

  uint64_t initDepthStencilWithData(
      const Texture *texture, TextureAllocation *allocation, uint32_t slice, uint32_t level, const void *data,
      size_t row_pitch, bool is_d24s8
  );

  struct ClearRenderPassInfo {
    WMTRenderPassInfo info;
    ClearRenderPassInfo *next;
  };

  class CommandTransaction {
  public:
    explicit CommandTransaction(ResourceInitializer &owner) :
        owner_(owner),
        saved_blit_tail_(owner.blit_cmd_tail),
        saved_clear_tail_(owner.clear_render_pass_tail) {}

    ~CommandTransaction() {
      if (!committed_) {
        saved_blit_tail_->next.set(nullptr);
        owner_.blit_cmd_tail = saved_blit_tail_;
        saved_clear_tail_->next = nullptr;
        owner_.clear_render_pass_tail = saved_clear_tail_;
      }
    }

    CommandTransaction(const CommandTransaction &) = delete;
    CommandTransaction &operator=(const CommandTransaction &) = delete;

    void commit() noexcept { committed_ = true; }

  private:
    ResourceInitializer &owner_;
    wmtcmd_base *saved_blit_tail_;
    ClearRenderPassInfo *saved_clear_tail_;
    bool committed_ = false;
  };

  template <typename Fn>
  uint64_t retryWithFlush(Fn &&fn) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (!upload_)
      upload_ = std::make_unique<UploadQueue>(device_);
    if (!fn()) {
      flushInternal();
      if (!fn())
        throw std::bad_alloc();
    }
    return current_seq_id_;
  }

  bool
  idle() {
    if (blit_cmd_head.next.ptr)
      return false;
    if (clear_render_pass_head.next)
      return false;
    return true;
  }

  void reset();

  void encode(WMT::Metal4CommandBuffer cmdbuf);

  template <typename T>
  T *
  allocateCpuHeap() {
    constexpr size_t size = sizeof(T);
    constexpr size_t alignment = alignof(T);
    size_t adjustment = align_forward_adjustment((void *)cpu_command_heap_offset, alignment);
    auto aligned = cpu_command_heap_offset + adjustment;
    if (aligned + size > kResourceInitializerCpuCommandHeapSize)
      return nullptr;
    cpu_command_heap_offset = aligned + size;
    return reinterpret_cast<T *>(upload_->commands + aligned);
  }

  template <typename T>
  bool
  allocateBlit(T **p) {
    if (auto ptr = (wmtcmd_base *)allocateCpuHeap<T>()) {
      ptr->type = WMTBlitCommandNop;
      blit_cmd_tail->next.set(ptr);
      blit_cmd_tail = ptr;
      ptr->next.set(nullptr);
      *p = (T *)ptr;
      return true;
    }
    return false;
  }

  bool
  allocateClear(WMTRenderPassInfo **p) {
    if (auto ptr = allocateCpuHeap<ClearRenderPassInfo>()) {
      clear_render_pass_tail->next = ptr;
      clear_render_pass_tail = ptr;
      ptr->next = nullptr;
      WMT::InitializeRenderPassInfo(ptr->info);
      *p = &ptr->info;
      return true;
    }
    return false;
  }

  void *allocateUpload(wmtcmd_blit_copy_from_buffer_to_texture &copy, size_t size);

  void allocateZeroBuffer(size_t size);

  bool retainAllocation(Allocation *allocation);

  uint64_t current_seq_id_ = 1;
  uint64_t retired_ = 0;
  bool failed_ = false;
  WMT::Device device_;
  std::unique_ptr<UploadQueue> upload_;
  struct ZeroCopy {
    wmtcmd_blit_copy_from_buffer_to_texture copy;
    ZeroCopy *previous;
  };
  ZeroCopy *zero_copies_;
  WMT::Reference<WMT::Buffer> zero_buffer_;
  size_t zero_buffer_size_ = 0;
  mullion::mutex mutex_;

  size_t cpu_command_heap_offset;

  wmtcmd_blit_nop blit_cmd_head;
  wmtcmd_base *blit_cmd_tail;

  ClearRenderPassInfo clear_render_pass_head;
  ClearRenderPassInfo *clear_render_pass_tail;

  AllocationRefTracking ref_tracker;
};

} // namespace mullion