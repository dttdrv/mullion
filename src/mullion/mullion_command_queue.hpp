/*
 * Copyright 2026 Feifan He for CodeWeavers
 * Copyright 2026 Marc-Aurel Zent for CodeWeavers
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
#include "mullion_allocation.hpp"
#include "mullion_capture.hpp"
#include "mullion_command.hpp"
#include "mullion_command_list.hpp"
#include "mullion_context.hpp"
#include "mullion_diag.hpp"
#include "mullion_counter.hpp"
#include "mullion_query.hpp"
#include "mullion_resource_initializer.hpp"
#include "mullion_ring_bump_allocator.hpp"
#include "mullion_statistics.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include "util_cpu_fence.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace mullion {

template <typename T> class moveonly_list {
public:
  moveonly_list(T *storage, size_t size) : storage(storage), size_(size) {
    for (unsigned i = 0; i < size_; i++) {
      new (storage + i) T();
    }
  }

  moveonly_list(const moveonly_list &copy) = delete;
  moveonly_list(moveonly_list &&move) {
    storage = move.storage;
    move.storage = nullptr;
    size_ = move.size_;
    move.size_ = 0;
  };

  ~moveonly_list() {
    for (unsigned i = 0; i < size_; i++) {
      storage[i].~T();
    }
  };

  T &
  operator[](int index) {
    return storage[index];
  }

  std::span<T>
  span() const {
    return std::span<T>(storage, size_);
  }

  T *
  data() const {
    return storage;
  }

  size_t
  size() const {
    return size_;
  }

private:
  T *storage;
  size_t size_;
};

constexpr uint32_t kCommandChunkCount = 32;

class CommandQueue;

class CommandChunk {
public:
  CommandChunk(const CommandChunk &) = delete; // delete copy constructor

  void *
  allocate_cpu_heap(size_t size, size_t alignment);

  template <CommandWithContext<ArgumentEncodingContext> F>
  void
  emitcc(F &&func) {
    list_enc.record(*this, std::forward<F>(func));
  }

  void
  encode(WMT::CommandBuffer cmdbuf, ArgumentEncodingContext &enc, const bool &cancelled) {
    enc.$$setEncodingContext(chunk_id);
#ifdef MULLION_DEBUG
    auto t0 = clock::now();
#endif
    list_enc.execute(enc);
    if (cancelled)
      return;
    attached_cmdbuf = cmdbuf;
#ifdef MULLION_DEBUG
    auto t1 = clock::now();
#endif
    readback = diag::profile ? enc.flushCommands<true>(cmdbuf, chunk_id, chunk_event_id)
                            : enc.flushCommands<false>(cmdbuf, chunk_id, chunk_event_id);
#ifdef MULLION_DEBUG
    enc.frame.command_buffer_count++;
    enc.frame.encode_prepare_interval += t1 - t0;
    enc.frame.encode_flush_interval += clock::now() - t1;
#endif
    if (signal_frame_latency_fence_ != ~0ull) {
#ifdef MULLION_DEBUG
      enc.history.push(enc.frame);
#endif
      enc.frame = {};
    }
  };

  uint64_t chunk_id;
  uint64_t chunk_event_id;
  uint64_t frame_;
  uint64_t signal_frame_latency_fence_;
  std::function<void()> completed;
  QueryReadbacks readback;
  uint64_t resource_initializer_event_id;

private:
  CommandQueue *queue;
  WMT::Reference<WMT::CommandBuffer> attached_cmdbuf;
  
  CommandList<ArgumentEncodingContext> list_enc;
  AllocationRefTracking ref_tracker;

  friend class CommandQueue;

public:
  CommandChunk() {}

  void
  reset() noexcept {
    signal_frame_latency_fence_ = ~0ull;
    completed = {};
    readback = {};
    list_enc.reset();
    ref_tracker.clear();
    attached_cmdbuf = nullptr;
  }
};

class CommandQueue {

private:
  void CommitChunkInternal(CommandChunk &chunk, uint64_t seq);

  uint32_t EncodingThread();

  uint32_t WaitForFinishThread();

  CpuFence ready_for_encode{1}; // we start from 1, so 0 is always coherent
  CpuFence ready_for_commit{1};
  std::atomic<uint64_t> committing_event_{0};
  uint64_t observed_event_ = 0;
  // the GPU has finished a chunk, and its results are published
  CpuFence cpu_coherent;
  // the chunk's commands are destroyed too, with the references they held: its slot and their memory are free
  CpuFence retired_;
  CpuFence frame_latency_fence_;
  // the frame's present has its drawable
  CpuFence encoded_frame_;
  std::atomic_bool stopped;
  std::atomic_bool draining_ = false;
  uint64_t drain_last_seq_ = 0;
  bool encoding_cancelled_ = false;

  std::array<CommandChunk, kCommandChunkCount> chunks;
  uint64_t encoder_seq = 1;
  uint64_t frame_count = 0;
  uint64_t awaited_until_frame_ = 0;
  // DXGI's default (IDXGIDevice1::SetMaximumFrameLatency)
  static constexpr uint32_t kDefaultLatency = 3;
  std::atomic_uint32_t max_latency_{kDefaultLatency};

  struct ProfileQueue {
    static inline std::atomic_uint64_t queues{0};
    std::string id = str::format("d3d11:", ++queues);
    std::array<diag::ProfileBuffer, kCommandChunkCount> buffers;
  };
  std::unique_ptr<ProfileQueue> profile_ = diag::profile ? std::make_unique<ProfileQueue>() : nullptr;

  mullion::thread encodeThread;
  mullion::thread finishThread;
  WMT::Device device;
  WMT::Reference<WMT::CommandQueue> commandQueue;

  obj_handle_t shared_event_listener;
  mullion::thread event_listener_thread;

  friend class CommandChunk;
  uint64_t
  GetNextEncoderId() {
    return encoder_seq++;
  }

  RingBumpState<StagingBufferBlockAllocator, kCommandChunkGPUHeapSize> staging_allocator;
  RingBumpState<GpuPrivateBufferBlockAllocator> copy_temp_allocator;
  RingBumpState<StagingBufferBlockAllocator, kCommandChunkGPUHeapSize> argbuf_allocator;
  HostCommandHeap<kCommandChunkCPUHeapSize> cpu_command_allocator;
  RingBumpState<HostBufferBlockAllocator, 0x1000 /* 4kB */, mullion::null_mutex> reftracker_storage_allocator;
  CaptureState capture_state;

public:
  InternalCommandLibrary cmd_library;
  ArgumentEncodingContext argument_encoding_ctx;
  WMT::Reference<WMT::SharedEvent> event;
  std::uint64_t current_event_seq_id = 0;
#ifdef MULLION_DEBUG
  RecordingStatistics recording;
#endif
  ResourceInitializer initializer;
  CounterPool counter_pool;
  diag::TimestampSamples timestamp_samples;

  CommandQueue(WMT::Device device);

  ~CommandQueue();

  std::function<void()> device_failed;

  void Shutdown();
  void StopEncoding();

  void WaitSharedEvent(WMT::SharedEvent event, uint64_t value) {
    while (event.signaledValue() < value) {
      if (stopped.load(std::memory_order_acquire) || draining_.load(std::memory_order_acquire)) {
        encoding_cancelled_ = true;
        return;
      }
      event.waitUntilSignaledValue(value, 100);
    }
  }

  void OnCompletion(uint64_t seq, std::function<void()> &&action) {
    auto &completed = chunks[seq % kCommandChunkCount].completed;
    completed = [previous = std::move(completed), action = std::move(action)] {
      if (previous)
        previous();
      action();
    };
  }


  CommandChunk *
  CurrentChunk() {
    return &chunks[CurrentSeqId() % kCommandChunkCount];
  };

  uint64_t
  CoherentSeqId() {
    return cpu_coherent.signaledValue();
  };

  uint64_t
  CurrentSeqId() {
    return ready_for_encode.signaledValue(std::memory_order_relaxed);
  };

  uint64_t
  GetNextEventSeqId() {
    return ++current_event_seq_id;
  };

  uint64_t
  GetCurrentEventSeqId() {
    return current_event_seq_id;
  };


  // immediate context only. a value still being encoded cannot have reached Metal yet.
  bool
  EventSignaled(uint64_t value) {
    if (value <= observed_event_)
      return true;
    if (value > committing_event_.load(std::memory_order_relaxed))
      return false;
    observed_event_ = event.signaledValue();
    return value <= observed_event_;
  }

  obj_handle_t GetSharedEventListener() {
    return shared_event_listener;
  }

  /**
  This is not thread-safe!
  CurrentChunk & CommitCurrentChunk should be called on the same thread

  */
  void CommitCurrentChunk();

  WMTSampleBufferAttachmentInfo ProfilePass(EncoderData *pass, diag::ProfileBuffer *&buffer);

  uint64_t CurrentFrameSeq() {
    return frame_count + 1;
  }

  struct FrameBoundary {
    uint64_t done, encoded;
  };

  // the frames that have to be done and encoded before the Present of the one being recorded returns. taken under the
  // recording lock, as a later Present must not move this thread's wait.
  // the GPU is done with a frame of a sync interval before the display shows it. a layer has three drawables, one on
  // the display, so a frame is shown by the time the second after it has its own. the frame being recorded is never
  // waited for, which would add its encoding to its caller's time
  FrameBoundary PresentBoundary(bool synchronized) const {
    const auto frame = frame_count + 1, limit = uint64_t(GetMaxLatency());
    if (frame <= limit)
      return {};
    const auto target = frame - limit;
    return {target, synchronized ? std::min(target + 2, frame - 1) : 0};
  }

  void EndFrame() {
    ++frame_count;
  }

  bool FrameReached(FrameBoundary target) const {
    return frame_latency_fence_.signaledValue() >= target.done && encoded_frame_.signaledValue() >= target.encoded;
  }

  void WaitForFrame(FrameBoundary target) {
    if (FrameReached(target))
      return;
    auto began = diag::profile ? diag::Now() : 0;
    encoded_frame_.wait(target.encoded);
    frame_latency_fence_.wait(target.done);
    if (began)
      diag::Waited("latency", began);
  }

  uint32_t GetMaxLatency() const { return max_latency_.load(std::memory_order_relaxed); }

  void SetMaxLatency(uint32_t value) {
    max_latency_.store(value ? value : kDefaultLatency, std::memory_order_relaxed);
  }

  // the application waited for results of the GPU. called, as Starved, by the thread that records
  void
  GPUAwaited() {
    awaited_until_frame_ = CurrentFrameSeq() + 1;
  }

  // whether the GPU has finished all it was given while an application that waits for it, in this frame or the one
  // before, still records: what is recorded by now would shorten the next wait
  bool
  Starved() {
    return CurrentFrameSeq() <= awaited_until_frame_ && CoherentSeqId() + 1 == CurrentSeqId();
  }

  void
  WaitCPUFence(uint64_t seq) {
    if (cpu_coherent.signaledValue() >= seq)
      return;
    GPUAwaited();
    auto began = diag::profile ? diag::Now() : 0;
    cpu_coherent.wait(seq);
    if (began)
      diag::Waited("cpu", began);
  };

  // as WaitCPUFence, until the chunk holds no reference to what it used
  void
  WaitRetired(uint64_t seq) {
    WaitCPUFence(seq);
    retired_.wait(seq);
  }

  UploadSlice
  AllocateStagingBuffer(size_t size, size_t alignment) {
    auto [block, offset] = staging_allocator.allocate(CurrentSeqId(), cpu_coherent.signaledValue(), size, alignment);
    return block.slice(offset);
  }

  std::pair<WMT::Buffer, uint64_t>
  AllocateTempBuffer(uint64_t seq, size_t size, size_t alignment) {
    auto [block, offset] = copy_temp_allocator.allocate(seq, cpu_coherent.signaledValue(), size, alignment);
    return {block.buffer, offset};
  }

  AllocatedTempBufferSlice
  AllocateTempBuffer1(uint64_t seq, size_t size, size_t alignment) {
    auto [block, offset] = copy_temp_allocator.allocate(seq, cpu_coherent.signaledValue(), size, alignment);
    return {block.buffer, offset, block.gpu_address};
  }

  UploadSlice
  AllocateArgumentBuffer(uint64_t seq, size_t size) {
    auto [block, offset] = argbuf_allocator.allocate(seq, cpu_coherent.signaledValue(), size, 64);
    return block.slice(offset);
  }

  // an argument buffer the GPU reaches by address too: its mapping, buffer, offset and GPU address
  std::tuple<void *, WMT::Buffer, uint64_t, uint64_t>
  AllocateAddressedArgumentBuffer(uint64_t seq, size_t size) {
    auto [block, offset] = argbuf_allocator.allocate(seq, cpu_coherent.signaledValue(), size, 64);
    return {ptr_add(block.pages.get(), offset), block.buffer, offset, block.gpu_address + offset};
  }

  void *
  AllocateCommandData(size_t size, size_t alignment) {
    return cpu_command_allocator.allocate(size, alignment, [this] {
      return std::pair{CurrentSeqId(), retired_.signaledValue()};
    });
  }

  void Retain(uint64_t seq, Allocation *allocation);
};

inline void *
CommandChunk::allocate_cpu_heap(size_t size, size_t alignment) {
  return queue->AllocateCommandData(size, alignment);
}

} // namespace mullion
