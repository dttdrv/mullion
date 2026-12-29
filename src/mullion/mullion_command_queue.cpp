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

#include "mullion_command_queue.hpp"
#include "util_cpu_fence.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_memory.hpp"
#include "Metal.hpp"
#include "mullion_statistics.hpp"
#include "util_env.hpp"
#include "util_win32_compat.h"
#include <atomic>
#include "mullion_qos.hpp"

namespace mullion {

WMTSampleBufferAttachmentInfo
CommandQueue::ProfilePass(EncoderData *pass, diag::ProfileBuffer *&profiled) {
  auto &buffer = profile_->buffers[argument_encoding_ctx.currentSeqId() % kCommandChunkCount];
  buffer.presents += pass->type == EncoderType::Present;
  buffer.timestamps += pass->type == EncoderType::SampleTimestamp;
  const char *kind = pass->type == EncoderType::Render            ? "Render"
                     : pass->type == EncoderType::Compute         ? "Compute"
                     : pass->type == EncoderType::Blit            ? "Blit"
                     : pass->type == EncoderType::Clear           ? "Clear"
                     : pass->type == EncoderType::Resolve         ? "Resolve"
                     : pass->type == EncoderType::SpatialUpscale  ? "SpatialUpscale"
                     : pass->type == EncoderType::TemporalUpscale ? "TemporalUpscale"
                                                                  : nullptr;
  if (!kind)
    return {};
  auto seq = pass->id;
  std::string runs, targets;
  auto target = [&](const char *binding, unsigned slot, WMT::Texture texture, unsigned level, unsigned slice) {
    if (texture)
      targets +=
          diag::Line("target", profile_->id, argument_encoding_ctx.currentSeqId(), seq, binding, slot, texture.handle,
                     texture.width(), texture.height(), uint64_t(texture.pixelFormat()), level, slice);
  };
  auto run = [&](uint64_t pipeline) {
    if (!runs.empty())
      runs += '|';
    runs += str::format("Render:", pipeline, "*1*1*0");
  };
  if (pass->type == EncoderType::Render) {
    auto data = static_cast<RenderEncoderData *>(pass);
    for (unsigned i = 0; i < data->colors.size(); i++) {
      auto &color = data->colors[i];
      target("color", i, color.attachment.texture(), color.level, color.slice);
      target("resolve", i, color.resolve_attachment.texture(), color.resolve_level, color.resolve_slice);
    }
    target("depth", 0, data->depth.attachment.texture(), data->depth.level, data->depth.slice);
    target("stencil", 0, data->stencil.attachment.texture(), data->stencil.level, data->stencil.slice);
    auto &commands = argument_encoding_ctx.emulated_cmd;
    if (!data->draw_auto_marshals.empty())
      run(commands.draw_auto_arguments_marshal);
    if (!data->mesh_dispatch_marshals.empty())
      run(commands.mesh_dispatch_marshal);
    auto drawn = diag::PipelineRuns(data->cmd_head, [](uint64_t pipeline) {
      return str::format("Render:", pipeline);
    });
    if (!runs.empty() && !drawn.empty())
      runs += '|';
    runs += drawn;
  } else if (pass->type == EncoderType::Compute) {
    runs = diag::PipelineRuns(static_cast<ComputeEncoderData *>(pass)->cmd_head, [](uint64_t pipeline) {
      return str::format("Compute:", pipeline);
    });
  } else if (pass->type == EncoderType::Clear) {
    auto data = static_cast<ClearEncoderData *>(pass);
    target(data->clear_dsv ? "depth-stencil" : "color", 0, data->attachment.texture(), 0, 0);
  } else if (pass->type == EncoderType::Resolve) {
    auto data = static_cast<ResolveEncoderData *>(pass);
    target("color", 0, data->src.texture(), 0, 0);
    target("resolve", 0, data->dst.texture(), 0, 0);
  } else if (pass->type == EncoderType::SpatialUpscale) {
    auto data = static_cast<SpatialUpscaleData *>(pass);
    target("input", 0, data->backbuffer, 0, 0);
    target("output", 0, data->upscaled, 0, 0);
  } else if (pass->type == EncoderType::TemporalUpscale) {
    auto data = static_cast<TemporalUpscaleData *>(pass);
    target("input", 0, data->input, 0, 0);
    target("output", 0, data->output, 0, 0);
    target("depth", 0, data->depth, 0, 0);
    target("motion", 0, data->motion_vector, 0, 0);
    target("exposure", 0, data->exposure, 0, 0);
  }
  const uint32_t count = pass->type == EncoderType::Render ? WMTRenderTimestampSamples : WMTTimestampSamplesPerStage;
  // a fresh page only helps if the pass fits an empty one. a failed take leaves an empty
  // page for the rest of this submission, even when the first capacity probe failed.
  if (buffer.samples.empty() ||
      (count <= timestamp_samples.limit && count > timestamp_samples.limit - buffer.samples.back().used))
    buffer.samples.push_back({timestamp_samples.Take(device, false, usesMetal4())});
  // a failed rollover for a render pass can leave room for a shorter pass on the preceding page
  auto page = buffer.samples.size() - 1;
  if (page && !buffer.samples.back().buffer)
    --page;
  auto &samples = buffer.samples[page];
  uint32_t first = ~0u;
  WMTSampleBufferAttachmentInfo attachment{};
  if (samples.buffer && count <= timestamp_samples.limit - samples.used) {
    first = samples.used;
    samples.used += count;
    attachment = {samples.buffer, first, first + count - 1};
  }
  buffer.passes.push_back(
      {seq, diag::Now(), kind, std::move(runs), std::move(targets), uint32_t(page), first, count,
       pass->event_path ? pass->event_path : ""});
  profiled = &buffer;
  return attachment;
}

CommandQueue::CommandQueue(WMT::Device device) :
    device(device),
    shared_event_listener(SharedEventListener_create()),
    event_listener_thread([this]() { SharedEventListener_start(this->shared_event_listener); }),
    staging_allocator(device),
    copy_temp_allocator({device, WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModePrivate}),
    argbuf_allocator(device),
    reftracker_storage_allocator({}),
    cmd_library(device),
    argument_encoding_ctx(*this, device, cmd_library),
    initializer(device),
    counter_pool(device) {
  for (unsigned i = 0; i < kCommandChunkCount; i++) {
    auto &chunk = chunks[i];
    chunk.queue = this;
    chunk.reset();
  };
  event = device.newSharedEvent();
  auto frequency = env::getEnvVar("MULLION_D3D11_METAL4") == "1" && device.supportsFamily(WMTGPUFamilyMetal4)
                       ? MTLDevice_queryTimestampFrequency(device)
                       : 0;
  if (frequency) {
    auto &backend = backend_.emplace<Metal4>();
    backend.fence = device.newFence();
    backend.frequency = frequency;
    // the two texture slots are for the presenter's own passes
    backend.Create(device, backend.fence, event, {kCustomBufferArgumentIndex0 + 1, 2, 0, WMTMetal4SeparateRaster});
  } else {
    std::get<Metal3>(backend_).Create(device, kCommandChunkCount);
  }
  std::visit(
      [this](auto &backend) {
        encodeThread = mullion::thread([this, &backend] { EncodingThread(backend); });
        finishThread = mullion::thread([this, &backend] { WaitForFinishThread(backend); });
      },
      backend_
  );
}

WMT::Metal4CommandBuffer
CommandQueue::SplitMetal4(uint64_t seq, AsyncPresenter::Write &present) {
  auto &backend = std::get<Metal4>(backend_);
  auto &attached = backend.buffers[seq % kCommandChunkCount];
  if (profile_) {
    auto &buffer = profile_->buffers[seq % kCommandChunkCount];
    if (buffer.earlier.empty())
      device.sampleTimestamps(buffer.cpu_begin, buffer.gpu_begin);
    buffer.earlier.push_back({diag::Now(), attached});
  }
  backend.SetDeviceResidency(argument_encoding_ctx.uses_residency_set ? heartbeat::Settle(false) : WMT::ResidencySet{});
  // a rejected segment has no completion feedback, and only the last buffer reaches the finish thread
  auto segment = MTL4CommandBuffer_commitSegment(attached);
  if (!segment.committed) {
    if (device_failed)
      device_failed();
    ERR("Device error in chunk ", seq, ": ", attached.error().description().getUTF8String());
  }
  if (present) {
    if (segment.committed)
      present->publish(backend.queue);
    present.reset();
  }
  attached = WMT::Reference<WMT::Metal4CommandBuffer>(segment.next);
  return attached;
}

CommandQueue::~CommandQueue() {
  Shutdown();
}

void
CommandQueue::StopEncoding() {
  drain_last_seq_ = CurrentSeqId() - 1;
  draining_.store(true, std::memory_order_release);
  ready_for_encode.advance();
  encodeThread.join();
}

void
CommandQueue::Shutdown() {
  if (stopped.load())
    return;
  // after StopEncoding a cancelled wait and the chunks behind it have no completion callback.
  auto next = draining_.load() ? ready_for_commit.signaledValue() : CurrentSeqId();
  // at process exit the queue's threads have ended before a DLL releases its objects
  const bool exiting = this_thread::isInModuleDetachment();
  if (!exiting)
    WaitCPUFence(next - 1);
  if (stopped.exchange(true))
    return;
  TRACE("Destructing command queue");
  ready_for_encode.advance();
  ready_for_commit.advance();
  if (!exiting)
    SharedEventListener_destroy(shared_event_listener);
  if (encodeThread.joinable())
    encodeThread.join();
  finishThread.join();
  for (unsigned i = 0; i < kCommandChunkCount; i++) {
    auto &chunk = chunks[i];
    chunk.reset();
  };
  std::visit([](auto &backend) { backend.buffers = {}; }, backend_);
  event_listener_thread.join();
  TRACE("Destructed command queue");
}

void
CommandQueue::CommitCurrentChunk() {
  auto began = profile_ ? diag::Now() : 0;
  auto chunk_id = CurrentSeqId();
  auto &chunk = chunks[chunk_id];
  chunk.chunk_id = chunk_id;
  chunk.chunk_event_id = GetNextEventSeqId();
  chunk.frame_ = frame_count;
  chunk.resource_initializer_event_id = initializer.flushToWait();
  if (profile_) {
    profile_->buffers[chunk_id % kCommandChunkCount].submitted = began;
    if (chunk.signal_frame_latency_fence_ != ~0ull)
      diag::Frame(device, profile_->id, chunk_id);
  }
  ready_for_encode.advance();

  // the next recording reuses the slot one ring behind it, after the completion thread has reset it.
  auto completed = chunks.retired.signaledValue();
  if (chunk_id - completed >= kCommandChunkCount) {
#ifdef MULLION_DEBUG
    auto start = clock::now();
#endif
    chunks.waitForSlot(chunk_id + 1);
#ifdef MULLION_DEBUG
    recording.commit_interval += clock::now() - start;
#endif
    completed = chunks.retired.signaledValue();
  }
  cpu_command_allocator.free_blocks(completed);
  if (profile_)
    diag::Write(diag::Line("span", "execute", chunk_id, GetCurrentThreadId(), began, diag::Now() - began));
}

template <typename Backend>
void
CommandQueue::EncodingThread(Backend &backend) {
  env::setThreadName("mullion-encode-thread");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  qos::Render();
  for (uint64_t seq = 1; !stopped.load(); ++seq) {
    ready_for_encode.wait(seq + 1);
    if (stopped.load() || (draining_.load(std::memory_order_acquire) && seq > drain_last_seq_))
      break;
    auto pool = WMT::MakeAutoreleasePool();
    auto &chunk = chunks[seq];
    capture_state.frame(device, chunk.frame_);
    auto &cmdbuf = backend.buffers[seq % kCommandChunkCount];
    if constexpr (std::same_as<Backend, Metal4>)
      if (chunk.resource_initializer_event_id)
        backend.queue.waitForEvent(initializer.event(), chunk.resource_initializer_event_id);
    cmdbuf = backend.Begin(chunk.chunk_event_id);
    if constexpr (std::same_as<Backend, Metal3>)
      if (chunk.resource_initializer_event_id)
        cmdbuf.encodeWaitForEvent(initializer.event(), chunk.resource_initializer_event_id);
    // past the budget, encoders name what they use so macOS can page out the rest
    const bool resident = device.currentAllocatedSize() <= memory::Budget(device);
    argument_encoding_ctx.uses_residency_set = resident;
    auto began = profile_ ? diag::Now() : 0;
    AsyncPresenter::Write present;
    chunk.encode(cmdbuf, argument_encoding_ctx, encoding_cancelled_, present);
    if (encoding_cancelled_ || stopped.load(std::memory_order_acquire))
      break;
    if (profile_) {
      diag::Write(diag::Line("span", "encode", seq, GetCurrentThreadId(), began, diag::Now() - began));
      auto &buffer = profile_->buffers[seq % kCommandChunkCount];
      if (buffer.earlier.empty())
        device.sampleTimestamps(buffer.cpu_begin, buffer.gpu_begin);
      buffer.committed = diag::Now();
    }
    backend.SetDeviceResidency(resident ? heartbeat::Settle(false) : WMT::ResidencySet{});
    committing_event_.store(chunk.chunk_event_id, std::memory_order_relaxed);
    FLIGHT_HEAVY(
        Gpu, "context queue %p: chunk %llu of frame %llu commits as %#llx", this, seq, chunk.frame_, cmdbuf.handle
    );
    if constexpr (std::same_as<Backend, Metal4>)
      MTL4CommandBuffer_commitAndSignal(cmdbuf);
    else
      MTLCommandBuffer_commitAndSignal(cmdbuf, event, chunk.chunk_event_id);
    heartbeat::Submitted();
    if (present && AsyncPresenter::committed(cmdbuf.status()))
      present->publish(backend.queue);
    ready_for_commit.advance();
  }
  TRACE("encoder thread gracefully terminates");
}

template <typename Backend>
void
CommandQueue::WaitForFinishThread(Backend &backend) {
  env::setThreadName("mullion-finish-thread");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  qos::Render();
  uint64_t errors = 0;
  for (uint64_t internal_seq = 1; !stopped.load(); ++internal_seq) {
    ready_for_commit.wait(internal_seq + 1);
    if (stopped.load())
      break;
    auto &chunk = chunks[internal_seq];
    // the chunk's work is done once its event says so, some 10 us before Metal calls the buffer completed, which only
    // the GPU times and the counter samples need
    auto cmdbuf = std::move(backend.buffers[internal_seq % kCommandChunkCount]);
    if (profile_ || chunk.readback.timestamp)
      cmdbuf.waitUntilCompleted();
    else if constexpr (std::same_as<Backend, Metal4>)
      cmdbuf.waitForGPU();
    else
      cmdbuf.waitUntilSignaled(event, chunk.chunk_event_id);
    auto completed = profile_ ? diag::Now() : 0;
    auto settle = [&, frame = chunk.frame_](WMTCommandBufferStatus status) {
      FLIGHT_HEAVY(Gpu, "context queue %p: chunk %llu completes, status %llu", this, internal_seq, uint64_t(status));
      if (status == WMTCommandBufferStatusError) {
        if (device_failed)
          device_failed();
        ERR("Device error at frame ", frame, ": ", cmdbuf.error().description().getUTF8String());
        // the first: Metal fails the command buffers after a fault too
        static std::atomic_flag dumped;
        if (!dumped.test_and_set(std::memory_order_relaxed))
          WMTFlightDump("a command buffer error");
      }
      if constexpr (std::same_as<Backend, Metal3>) {
        if (auto logs = cmdbuf.logs()) {
          for (auto &log : logs.elements())
            ERR("Frame ", frame, ": ", log.description().getUTF8String());
        }
      }
    };
    const auto status = cmdbuf.status();
    if (status > WMTCommandBufferStatusScheduled)
      settle(status);

    if (chunk.readback.timestamp)
      chunk.readback.timestamp->completed = status != WMTCommandBufferStatusError;

    if (profile_) {
      auto &buffer = profile_->buffers[internal_seq % kCommandChunkCount];
      uint64_t cpu_end, gpu_end;
      device.sampleTimestamps(cpu_end, gpu_end);
      std::vector<std::vector<uint64_t>> clocks;
      for (auto &samples : buffer.samples) {
        auto &clock = clocks.emplace_back(samples.used, ~uint64_t(0));
        if (samples.used)
          samples.buffer.resolveCounterRange(0, samples.used, clock.data(), clock.size() * sizeof(uint64_t));
      }
      auto lines = diag::Line("cmdbuf", profile_->id, internal_seq, buffer.committed, completed,
                              cmdbuf.gpuStartTime(), cmdbuf.gpuEndTime(),
                              buffer.submitted, buffer.passes.size(), buffer.presents, buffer.timestamps);
      for (auto &[committed, commands] : buffer.earlier) {
        lines += diag::Line(
            "segment", profile_->id, internal_seq, committed, commands.gpuStartTime(), commands.gpuEndTime()
        );
      }
      lines += diag::Line(
          "calibration", profile_->id, internal_seq, buffer.cpu_begin, buffer.gpu_begin, cpu_end, gpu_end
      );
      for (auto &pass : buffer.passes) {
        auto line = diag::Line("pass", profile_->id, internal_seq, pass.id, pass.kind, pass.encoding, pass.runs);
        line.pop_back();
        for (uint32_t i = 0; i < pass.count; i++) {
          auto time = pass.first == ~0u ? UINT64_MAX : clocks[pass.buffer][pass.first + i];
          line += str::format('\t', diag::TimestampSamples::Nanoseconds(time, backend.frequency));
        }
        lines += line + '\n' + pass.targets;
        if (!pass.event.empty())
          lines += diag::Line("event", profile_->id, internal_seq, pass.id, pass.event);
      }
      diag::Write(lines);
      chunk.readback.timestamp.reset();
      for (auto &samples : buffer.samples)
        if (samples.buffer)
          timestamp_samples.Return(std::move(samples.buffer));
      buffer = {};
    }

    uint64_t omitted = 0;
    for (auto word : chunk.readback.omitted)
      omitted = std::max(omitted, *word);
    if (omitted) {
      auto &bound = argument_encoding_ctx.indirect_geometry_bound;
      bound.store(std::max(bound.load(std::memory_order_relaxed), omitted), std::memory_order_relaxed);
      WARN("Omitted indirect mesh draw (GS) because of too many object threadgroups (", omitted,
           "); later indirect draws reserve parts for this many");
    }
    if (chunk.completed)
      chunk.completed();
    if (chunk.signal_frame_latency_fence_ != ~0ull)
      frame_latency_fence_.signal(chunk.signal_frame_latency_fence_);

    // a query ended in the chunk has its result by the time a map of what the chunk wrote returns
    chunk.readback = {};
    cpu_coherent.signal(internal_seq);

    chunk.reset();
    chunks.retired.advance();

    staging_allocator.free_blocks(internal_seq);
    copy_temp_allocator.free_blocks(internal_seq);
    argbuf_allocator.free_blocks(internal_seq);

    if (status <= WMTCommandBufferStatusScheduled) {
      cmdbuf.waitUntilCompleted();
      settle(cmdbuf.status());
    }
    if constexpr (std::same_as<Backend, Metal4>) {
      auto reported = backend.queue.feedbackCounts().errors;
      if (reported > std::exchange(errors, reported) && cmdbuf.status() != WMTCommandBufferStatusError) {
        if (device_failed)
          device_failed();
        ERR("Device error before chunk ", internal_seq, ", reported late");
      }
    }
  }
  TRACE("finishing thread gracefully terminates");
}

void CommandQueue::Retain(uint64_t seq, Allocation* allocation) {
  auto &chunk = chunks[seq];
  auto &tracker = chunk.ref_tracker;
  constexpr size_t block_size = decltype(reftracker_storage_allocator)::block_size;
  while (unlikely(!tracker.track(allocation))) {
    auto [temp_buffer, _] = reftracker_storage_allocator.allocate(seq, chunks.retired.signaledValue(), block_size, 1);
    tracker.addStorage(temp_buffer.get(), block_size);
  }
};

} // namespace mullion
