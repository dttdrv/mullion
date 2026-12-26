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

#include <deque>
#include <variant>
#include "util_cpu_fence.hpp"
#include <functional>
#include <algorithm>
#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_acceleration_structure.hpp"
#include "d3d12_command_allocator.hpp"
#include "d3d12_device.hpp"
#include "mullion_async_presenter.hpp"
#include "mullion_scaler.hpp"
#include "d3d12_pageable.hpp"
#include "dxgi_interfaces.h"
#include "dxgi_frame_latency.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include "util_svector.hpp"
#include "mullion_capture.hpp"
#include "mullion_diag.hpp"
#include "mullion_command_constants.hpp"
#include <atomic>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <limits>
#include <span>
#include <type_traits>
#include <sstream>
#include "d3d10_1.h"
#include "d3d11_4.h"
#include "mullion_qos.hpp"
#include "util_hotpatch.h"
#include <chrono>
#include <unordered_map>

namespace mullion {

constexpr auto kCommandQueueSize = 32u;
const std::string dump_frames = env::getEnvVar("MULLION_D3D12_DUMP_FRAMES"); // as d3d12_device.hpp declares it

// a pass whose every dispatch waits for the one before (a UAV barrier between each two) runs serially, where Metal
// orders the dispatches itself and a barrier costs nothing: a concurrent encoder's barriers take longer than that.
// a pass with two dispatches that may overlap, or an indirect command buffer's, stays concurrent
static bool
DispatchesOverlap(const wmtcmd_base *cmd) {
  bool unordered = false; // a dispatch since the last barrier
  for (; cmd; cmd = static_cast<const wmtcmd_base *>(cmd->next.ptr)) {
    switch (cmd->type) {
    case WMTComputeCommandDispatch:
    case WMTComputeCommandDispatchIndirect:
    case WMTComputeCommandDispatchThreads:
      if (unordered)
        return true;
      unordered = true;
      break;
    case WMTComputeCommandMemoryBarrier:
      unordered = false;
      break;
    case WMTComputeCommandExecuteCommandsInBuffer:
    case WMTComputeCommandExecuteCommandsInBufferIndirect:
    case WMTComputeCommandDispatchPart:
      return true;
    default:
      break;
    }
  }
  return false;
}

const GUID kD3D12CommandQueueDownlevelUUID = {
    0x38a8c5ef, 0x7ccb, 0x4e81, {0x91, 0x4f, 0xa6, 0xe9, 0xd0, 0x72, 0xc4, 0x94}
};

template <bool Metal4>
class MTLD3D12CommandQueueImpl : public MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory> {

  D3D12_COMMAND_QUEUE_DESC desc_;

  using MetalCommandBuffer = std::conditional_t<Metal4, WMT::Metal4CommandBuffer, WMT::CommandBuffer>;
  using MetalCommandQueue = std::conditional_t<Metal4, WMT::MTL4CommandQueue, WMT::CommandQueue>;
  WMT::Reference<MetalCommandQueue> queue_;
  // Metal 4: an event that reaches a command buffer's sequence number once its work is done, where something waits for
  // that: a Signal has the queue signal it. a signal costs the GPU some 17 us (slot_events_), so no commit does. shared
  // with a Signal behind a closed gate, which can open after the queue is gone
  struct Completion {
    WMT::Reference<MetalCommandQueue> queue;
    WMT::Reference<WMT::SharedEvent> event;
    // the highest number signaled, which only grows: a later one's signal covers those before it
    std::atomic<uint64_t> signaled = 0;
    mullion::mutex mutex;

    // once the command buffers up to `seq` are committed
    void
    Signal(uint64_t seq) {
      std::lock_guard<mullion::mutex> lock(mutex);
      if (signaled.load(std::memory_order_relaxed) >= seq)
        return;
      queue.signalEvent(event, seq);
      signaled.store(seq, std::memory_order_release);
    }
  };
  std::shared_ptr<Completion> completion_;
  // Metal 3: an aliasing barrier's command buffer signals it, and the next waits for it (CommittingScope::OrderAliases)
  WMT::Reference<WMT::SharedEvent> alias_event_;
  // Metal 3: a command buffer the CPU is likely to wait for signals its
  // slot's event with its sequence number after its work, and the completion thread waits for that, not for Metal to
  // call the buffer completed, which comes later (CommandBufferWaitingThread). an event of each slot's own: a value of
  // the slot's is the one buffer's, whatever order the queue's buffers end in. a signal costs the GPU some 17 us
  // (tests/native/completion_signal), so not every buffer has one: one that presents, and the one a Signal is
  // predicted to follow, as many command buffers after the last Signal as there were between the two before it
  // (a frame's submissions repeat). any other is waited for as before, so a wrong guess costs time, not order
  std::array<WMT::Reference<WMT::SharedEvent>, kCommandQueueSize> slot_events_;
  // under mutex_commit_: command buffers ended since the last Signal, and how many there were before it
  uint64_t ends_since_signal_ = 0, ends_between_signals_ = 0;
  // a Wait came after the last command buffer: set and cleared under mutex_commit_, read by Signal before it takes it
  std::atomic<bool> waited_ = false;
  std::atomic<uint64_t> targets_ready_ = 0;
  // under mutex_commit_: the last command buffer whose timestamps the CPU writes to a readback buffer (Following::cpu)
  uint64_t readback_seq_ = 0;
  uint64_t alias_value_ = 0;
  // Metal 4: the next command buffer's first encoder orders aliased memory too, for a barrier its command buffer ended
  // before an encoder could
  bool order_aliases_ = false;
  // Metal 4: an aliasing barrier between work of the buffer's one compute
  // encoder, which began with the last, is a barrier inside it (MTL4CommandBuffer_orderAliases), and is encoded on any
  // thread (Parallel). otherwise the next encoder begins with a barrier against all the queue's work before it
  WMT::Reference<WMT::Fence> fence_;
  // the clock of the timestamps the queue's work writes: Metal 3 samples nanoseconds, a Metal 4 counter heap ticks
  // (MTLDevice.h queryTimestampFrequency: "the frequency of the GPU timestamp in ticks per second")
  uint64_t timestamp_frequency_ = kGPUTimestampFrequency;
  static uint64_t
  Rescale(uint64_t time, uint64_t to, uint64_t from) {
    return uint64_t((unsigned __int128)time * to / from);
  }

  // a pass waits for the passes before the last ordering point before it,
  // not for those since (EncoderData::overlap). passes from one ordering point to the next are a group, each with a
  // fence of its own from one half of group_fences_, the next group's from the other: a group's passes wait for the
  // fences of the group before, and those waited for theirs. fence_ stands for all work before the last encoder that
  // updated it, which waited for every pass (WaitAll). a group has at most kGroupPasses passes
  static constexpr unsigned kGroupPasses = 8;
  std::array<WMT::Reference<WMT::Fence>, 2 * kGroupPasses> group_fences_;
  // the half of group_fences_ the current group's passes update, how many have, how many of the group before did, and
  // how many of the one before that, whose fences the current half holds until its passes update them
  unsigned group_half_ = 0, group_count_ = 0, previous_count_ = 0, older_count_ = 0;
  // the current group's passes, and how many of them are of lists before the one being encoded: a list is recorded
  // without knowing what those draw to, so its Independent passes are compared with them here. the first pass after
  // order_next_ empties the group, so none is of an earlier call, whose recording may be gone
  std::array<const EncoderData *, kGroupPasses> group_passes_{};
  unsigned inherited_count_ = 0;
  // a pass that orders itself after all before it encoded nothing (a list's first, which is no pass of Metal's): the
  // next that does is ordered in its place
  bool order_next_ = false;

  // what a pass waits for and updates: `waits` before it begins (a render pass's before its vertices), `pixels`
  // before its fragments
  struct PassSync {
    std::array<WMT::Fence, kGroupPasses + 1> waits;
    unsigned wait_count = 0;
    std::array<WMT::Fence, kGroupPasses> pixels;
    unsigned pixel_count = 0;
    WMT::Fence update;
  };

  // whether a pass's encoder surely does something: a fence update in one that Metal may leave out would leave the
  // fence's last update the older one, which a later pass would then wait for instead
  static bool
  Encodes(const EncoderData *pass) {
    switch (pass->type) {
    case EncoderType::Clear:
    case EncoderType::Render:
    case EncoderType::Resolve:
      return true;
    case EncoderType::Blit:
      return pass->stamps || static_cast<const BlitEncoderData *>(pass)->cmd_head.next.ptr;
    case EncoderType::Compute:
    case EncoderType::ComputeParts:
      return pass->stamps || static_cast<const ComputeEncoderData *>(pass)->cmd_head.next.ptr;
    default:
      return false;
    }
  }

  // whether two passes draw to or clear one texture, whichever of its subresources, as Overlap compares a list's own
  static bool
  SharesTarget(const EncoderData *a, const EncoderData *b) {
    auto draws = [](const EncoderData *pass) {
      return pass->type == EncoderType::Render || pass->type == EncoderType::Clear;
    };
    if (!draws(a) || !draws(b))
      return false;
    auto x = static_cast<const RenderEncoderData *>(a), y = static_cast<const RenderEncoderData *>(b);
    auto drawn = [&](const auto &target) {
      if (!target.attachment)
        return false;
      auto same = [&](const auto &other) {
        return other.attachment && other.attachment->allocation == target.attachment->allocation;
      };
      return std::ranges::any_of(y->colors, same) || same(y->depth) || same(y->stencil);
    };
    return std::ranges::any_of(x->colors, drawn) || drawn(x->depth) || drawn(x->stencil);
  }

  // the next pass's waits and update, in the order the passes are submitted. a pass that may do nothing (and a pass
  // of no encoder) neither waits nor updates: it has no work to order. a list's entry, the one Null pass that is
  // Independent (StartRecord), says where the list begins in the group
  PassSync
  NextSync(const EncoderData *pass) {
    PassSync sync;
    // a Metal 4 pass of compute or blit work that waits for every pass before it, as WaitAll's encoders do, is a
    // segment of the buffer's one compute encoder, which barriers order and whose end updates fence_ (closeCompute).
    // one that joins a group is an encoder of its own, as on Metal 3
    bool segment = Metal4 && pass->type != EncoderType::Render && pass->type != EncoderType::Clear &&
                   pass->type != EncoderType::Resolve;
    if (!Encodes(pass)) {
      order_next_ |= pass->overlap == PassOverlap::Ordered;
      if (pass->type == EncoderType::Null && pass->overlap == PassOverlap::Independent)
        inherited_count_ = group_count_;
      return sync;
    }
    bool ordered_next = std::exchange(order_next_, false);
    auto overlap = ordered_next ? PassOverlap::Ordered : pass->overlap;
    if (segment && (overlap == PassOverlap::Ordered || !group_count_ || group_count_ == kGroupPasses)) {
      WaitAll([&](WMT::Fence fence) { sync.waits[sync.wait_count++] = fence; });
      return sync;
    }
    sync.waits[sync.wait_count++] = fence_;
    if (overlap == PassOverlap::Ordered || !group_count_ || group_count_ == kGroupPasses) {
      overlap = PassOverlap::Ordered;
      inherited_count_ = 0;
      older_count_ = std::exchange(previous_count_, group_count_);
      group_half_ ^= 1;
      group_count_ = 0;
    }
    // a late pass's vertices and its work before it (before_head) wait for the group before the last, whose passes each
    // waited for all before them: what they read was written before a barrier that is not for pixel shading alone, so
    // before the last group
    bool late = pass->late && !ordered_next;
    for (unsigned i = 0; i < previous_count_; i++)
      (late ? sync.pixels[sync.pixel_count++] : sync.waits[sync.wait_count++]) =
          group_fences_[(group_half_ ^ 1) * kGroupPasses + i];
    for (unsigned i = 0; late && i < older_count_; i++)
      sync.waits[sync.wait_count++] = group_fences_[group_half_ * kGroupPasses + i];
    if (overlap == PassOverlap::Shared)
      for (unsigned i = 0; i < group_count_; i++)
        sync.pixels[sync.pixel_count++] = group_fences_[group_half_ * kGroupPasses + i];
    else
      for (unsigned i = 0; i < inherited_count_; i++)
        if (SharesTarget(group_passes_[i], pass))
          sync.pixels[sync.pixel_count++] = group_fences_[group_half_ * kGroupPasses + i];
    group_passes_[group_count_] = pass;
    sync.update = group_fences_[group_half_ * kGroupPasses + group_count_++];
    return sync;
  }

  // an encoder that waits for all work before it: fence_ and the current group's passes, which waited for the group
  // before. it updates fence_, which then stands for them all
  template <typename Wait>
  void
  WaitAll(Wait &&wait) {
    wait(WMT::Fence(fence_));
    for (unsigned i = 0; i < group_count_; i++)
      wait(WMT::Fence(group_fences_[group_half_ * kGroupPasses + i]));
    group_count_ = previous_count_ = older_count_ = inherited_count_ = 0;
  }
  CaptureState capture_;
  // a Signal and a timestamp resolve wait here for a command buffer the completion thread is done with
  std::shared_ptr<Reached> retired_ = std::make_shared<Reached>();

  // Metal fails a command buffer that waits for an event for more than a few seconds, and ignores the queue's
  // later ones, so no command buffer waits for a signal that is not committed: the CPU does. after Wait for a value
  // the fence has yet to reach, the work the application gives the queue is held, and a thread commits it in order
  // once the fence is there, or once a Signal to it is committed, behind a wait of the GPU's (MTLD3D12Fence::Opener)
  struct RecordedList {
    EncoderData *entry;
    Com<MTLD3D12CommandAllocator> allocator;
    bool boundary = false;

    explicit RecordedList(MTLD3D12GraphicsCommandList *list) : entry(list->entry), allocator(list->recorded_on) {
      if (allocator)
        allocator->pending++;
    }
    RecordedList(RecordedList &&) = default;
    // a queue released behind a wait can drop the list before a command buffer ever takes it
    ~RecordedList() {
      if (allocator)
        allocator->pending--;
    }
  };
  using RecordedLists = small_vector<RecordedList, 1>;
  struct Execute {
    RecordedLists lists;
    uint64_t targets;
  };
  using Releases = std::vector<std::shared_ptr<void>>;
  using HeldItem = std::variant<std::function<void()>, Execute, Releases>;
  mullion::mutex held_mutex_;
  mullion::condition_variable held_changed_;
  std::deque<HeldItem> held_;
  bool held_stop_ = false;
  const bool trace_sync_ = trace::Heavy(trace::Sync);
  uint64_t issued_ = 0; // trace ordinal under held_mutex_, including callbacks and release batches
  // a Wait's fence has the queue's later command buffers until it is there: they are encoded ahead and committed
  // in order by the signal that brings it. one gate is closed at a time, and is open only once its buffers are
  // committed, so the order is the queue's. a queue that ends behind its Wait cancels: its buffers never run
  using TileMapping = std::function<void(MetalCommandBuffer)>;
  struct Gate {
    mullion::mutex mutex;
    std::atomic<bool> closed;
    bool cancelled = false;
    std::vector<std::pair<WMT::Reference<MetalCommandBuffer>, uint64_t *>> buffers;
    // the device, whose residency set changes are committed before each command buffer
    MTLD3D12Device *device = nullptr;

    void
    Commit(MetalCommandBuffer buffer, uint64_t *committed, const TileMapping &mapping) {
      // a mapping also changes the CPU's sparse address table. subsequent lists need it before they can encode.
      if constexpr (Metal4)
        if (mapping)
          wait_while(closed, true);
      std::lock_guard<mullion::mutex> lock(mutex);
      closed ? (void)buffers.emplace_back(buffer, committed) : Run(buffer, committed, mapping);
    }

    void
    Open(bool cancel = false) {
      std::unique_lock<mullion::mutex> lock(mutex);
      cancelled |= cancel && closed;
      auto then = Release();
      lock.unlock();
      for (auto &follow : then)
        follow();
    }

    // opens the gate for the queue to wait on the GPU in the CPU's place, for a Signal's committed command buffer
    // (`wait` of its event and number): the wait goes before the buffers behind the gate, and after those before it,
    // which are committed once the gate is the queue's (Install)
    template <typename Wait>
    void
    OpenOnGPU(const MTLD3D12Fence::Following &first, Wait &&wait) {
      std::unique_lock<mullion::mutex> lock(mutex);
      if (!closed)
        return;
      signal = first;
      if (installed)
        wait(signal.event, signal.seq);
      auto then = Release();
      lock.unlock();
      for (auto &follow : then)
        follow();
    }

    // runs `follow` once the buffers behind the gate are committed: at once when it is open, never when it is
    // cancelled. what it runs may open other gates, so it runs outside the gate's lock
    template <typename Follow>
    void
    After(Follow &&follow) {
      {
        std::lock_guard<mullion::mutex> lock(mutex);
        if (cancelled)
          return;
        if (closed) {
          after.emplace_back(std::forward<Follow>(follow));
          return;
        }
      }
      follow();
    }

    bool
    Waits() {
      std::lock_guard<mullion::mutex> lock(mutex);
      return closed || signal.event;
    }

    // for the completion thread, before it retires what is behind the gate: the queue whose Signal the GPU waited for
    // has retired its own up to it, so what the CPU does for the two comes in the queues' order
    void
    Retire() {
      wait_while(closed, true);
      if (signal.retired)
        signal.retired->Wait(signal.seq);
    }

    template <typename Wait>
    void
    Install(Wait &&wait) {
      std::lock_guard<mullion::mutex> lock(mutex);
      installed = true;
      if (!closed && signal.event)
        wait(signal.event, signal.seq);
    }

    // the gate of the Wait before, with no command buffer between the two
    std::shared_ptr<Gate> before;

  private:
    // the Signal the GPU waits for in the CPU's place, written before the gate opens
    MTLD3D12Fence::Following signal;
    bool installed = false;
    std::vector<std::function<void()>> after;

    std::vector<std::function<void()>>
    Release() {
      for (auto &[buffer, committed] : std::exchange(buffers, {}))
        Run(buffer, committed);
      closed = false;
      closed.notify_all();
      return cancelled ? std::vector<std::function<void()>>{} : std::exchange(after, {});
    }

    void
    Run(MetalCommandBuffer buffer, uint64_t *committed, const TileMapping &mapping = {}) {
      if (cancelled)
        return;
      // a removed device runs nothing more (D3D12: work submitted to one is dropped): after a GPU hang or fault the
      // application goes on submitting until it sees the removal, and each command buffer can hang the GPU again,
      // which stalls the whole system's graphics. one never committed is retired as a cancelled one is
      if (device && FAILED(device->RemovedReason())) {
        FLIGHT("command buffer %#llx is dropped: the device is removed", buffer.handle);
        return;
      }
      if constexpr (Metal4)
        if (!buffer)
          return;
      if (committed)
        *committed = diag::Now();
      // another queue can map tiles while this buffer waits behind the gate
      auto tiles = device ? device->CommitResidency() : WMT::ResidencySet{};
      FLIGHT_HEAVY(Gpu, "command buffer %#llx commits", buffer.handle);
      if constexpr (Metal4) {
        // accept the mapping and its completion marker together. a failed begin still goes through commit
        // for its error feedback, without having put a mapping on the queue.
        if (mapping && !buffer.feedback().error)
          mapping(buffer);
        buffer.commit(tiles);
      } else {
        buffer.commit();
      }
    }
  };
  std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
  mullion::thread held_thread_;
  std::atomic<DWORD> held_thread_id_{0};

  // a submission's runs of passes that need nothing but a command buffer (EncodePass) are encoded by several threads
  // at once, the queue's own among them, each into a command buffer of its own, and committed in the queue's order:
  // Metal's encoding of draws is what a frame of many waits for. MULLION_D3D12_ENCODE_THREADS=1 encodes on one.
  static constexpr unsigned kMaxEncodeThreads = 8;
  // commands: a run of fewer is encoded on one thread, and a thread is given no fewer
  // (MULLION_D3D12_PARALLEL_COMMANDS, for tests: both are that number)
  static inline const uint64_t kParallelCommands = [] {
    auto set = env::getEnvVar("MULLION_D3D12_PARALLEL_COMMANDS");
    uint64_t count = 2048;
    std::from_chars(set.data(), set.data() + set.size(), count);
    return count;
  }();
  static inline const uint64_t kChunkCommands = std::min<uint64_t>(kParallelCommands, 512);
  mullion::mutex encode_mutex_;
  mullion::condition_variable encode_changed_, encoded_;
  std::deque<std::function<void()>> encode_jobs_;
  bool encode_stop_ = false;
  std::vector<mullion::thread> encode_threads_;

  static unsigned
  EncodeThreads() {
    static const unsigned threads = [] {
      auto set = env::getEnvVar("MULLION_D3D12_ENCODE_THREADS");
      unsigned count = 0;
      // a GPU capture keeps a copy of every buffer and heap the CPU writes for each command buffer that uses them, and
      // each thread encodes into a command buffer of its own: a process that may be captured encodes on one
      if (std::from_chars(set.data(), set.data() + set.size(), count).ec != std::errc{} || !count)
        count = env::getEnvVar("MTL_CAPTURE_ENABLED") == "1"
                    ? 1u
                    : std::clamp(mullion::thread::hardware_concurrency() / 2, 1u, 4u);
      return std::min(count, kMaxEncodeThreads);
    }();
    return threads;
  }

  void
  EncodeWorker() {
    env::setThreadName("mullion-encode-thread");
    std::unique_lock<mullion::mutex> lock(encode_mutex_);
    for (;;) {
      encode_changed_.wait(lock, [&] { return encode_stop_ || !encode_jobs_.empty(); });
      if (encode_stop_)
        return;
      auto job = std::move(encode_jobs_.front());
      encode_jobs_.pop_front();
      lock.unlock();
      job();
      job = {};
      lock.lock();
    }
  }

  // a pass an encoding thread takes: it needs nothing of the queue's but its command buffer's timestamps (Sample,
  // ReadBack), no resolver words read back, no wait
  static bool
  Parallel(const EncoderData *pass) {
    switch (pass->type) {
    case EncoderType::Null:
    case EncoderType::Clear:
    case EncoderType::Blit:
    case EncoderType::Compute:
    case EncoderType::Resolve:
      return true;
    case EncoderType::Render:
      return !static_cast<const RenderEncoderData *>(pass)->omitted;
    case EncoderType::ComputeParts:
      return !static_cast<const ComputePartsEncoderData *>(pass)->indirect;
    // a flag of the command buffer's, which EncodeParallel carries to the next where it ends one
    case EncoderType::Settle:
      return Metal4;
    // the CPU's copy when the command buffer completes
    case EncoderType::ResolveTimestamps:
      return static_cast<const ResolveTimestampsData *>(pass)->readback;
    default:
      return false;
    }
  }

  // an ordered or timestamped null pass at either end also prevents joining that end
  static std::pair<RenderEncoderData *, RenderEncoderData *>
  RenderEnds(EncoderData *list) {
    RenderEncoderData *first = nullptr, *last = nullptr;
    bool open = true;
    for (auto pass = list; pass; pass = pass->next) {
      if (pass->type == EncoderType::Null && pass->overlap != PassOverlap::Ordered && !pass->stamps)
        continue;
      last = pass->type == EncoderType::Render ? static_cast<RenderEncoderData *>(pass) : nullptr;
      if (open)
        first = last;
      open = false;
    }
    return {first, last};
  }

  // a render pass the next one goes on in (Continues): its encoder, the fence its end updates, and the rectangles
  // its draws have set, of WMT::kPassRectangles. ends the encoder on destruction so early exits (e.g. DEVICE_REMOVED
  // or OOM in EncodePass / EncodeParallel) never release a command encoder without endEncoding
  struct OpenPass {
    decltype(std::declval<MetalCommandBuffer &>().renderCommandEncoder(std::declval<WMTRenderPassInfo &>())) encoder{};
    WMT::Fence update;
    uint32_t scissors = 0, viewports = 0;
    // the depth bounds test is on where the last list left it
    bool depth_bounds = false;

    OpenPass() = default;
    OpenPass(const OpenPass &) = delete;
    OpenPass &operator=(const OpenPass &) = delete;

    void
    Reset() {
      encoder = {};
      update = {};
      scissors = 0;
      viewports = 0;
      depth_bounds = false;
    }

    ~OpenPass() {
      if (encoder.handle) {
        encoder.endEncoding();
        encoder = {};
      }
    }
  };

  // whether render pass `b`, a list's first, goes on in the encoder of `a`, the last of the list before, as one pass
  // of Metal's: their draws may run in order in one ("the second command list (D) may begin executing work before all
  // work from the first (C) has finished", ID3D12CommandQueue::ExecuteCommandLists), and Metal then neither stores
  // the attachments nor loads them again. so `b` is no ordering point, has the attachments `a` stores and loads them,
  // counts in the same occlusion window, and needs no timestamp of either's end. its resolvers run before the pass it
  // goes on in (EncodePass's `following`): as no ordering point is between the two, what they read was there then too
  static bool
  Continues(const RenderEncoderData *x, const RenderEncoderData *y, uint32_t scissors, uint32_t viewports) {
    if (!x || !y || y->overlap == PassOverlap::Ordered || x->stamps || y->stamps)
      return false;
    auto same = [](auto &p, auto &q) {
      return p.attachment.texture().handle == q.attachment.texture().handle &&
             (!p.attachment || (p.level == q.level && p.slice == q.slice && p.depth_plane == q.depth_plane &&
                                p.store_action == WMTStoreActionStore && q.load_action == WMTLoadActionLoad));
    };
    for (unsigned i = 0; i < x->colors.size(); i++)
      if (!same(x->colors[i], y->colors[i]) || x->colors[i].resolve_attachment || y->colors[i].resolve_attachment)
        return false;
    return same(x->depth, y->depth) && same(x->stencil, y->stencil) &&
           x->visibility_buffer == y->visibility_buffer && x->rasterless == y->rasterless &&
           x->render_target_width == y->render_target_width && x->render_target_height == y->render_target_height &&
           x->render_target_array_length == y->render_target_array_length &&
           x->default_raster_sample_count == y->default_raster_sample_count &&
           x->programmed_samples == y->programmed_samples &&
           !memcmp(x->sample_positions.data(), y->sample_positions.data(), sizeof(x->sample_positions)) &&
           scissors + y->scissors <= WMT::kPassRectangles && viewports + y->viewports <= WMT::kPassRectangles;
  }

  // indexed by the earlier list. only its last pass may prepare draws from the next list.
  struct ListJoin {
    RenderEncoderData *last;
    RenderEncoderData *next;
  };

  static std::vector<ListJoin>
  PlanJoins(const RecordedLists &lists) {
    std::vector<ListJoin> joins;
    RenderEncoderData *previous = nullptr;
    uint32_t scissors = 0, viewports = 0;
    for (size_t i = 0; i < lists.size(); i++) {
      if (lists[i].boundary)
        previous = nullptr;
      if (!previous && (i + 1 == lists.size() || lists[i + 1].boundary))
        continue;
      auto [first, last] = RenderEnds(lists[i].entry);
      bool joined = Continues(previous, first, scissors, viewports);
      if (joined) {
        if (joins.empty())
          joins.resize(lists.size() - 1);
        joins[i - 1] = {previous, first};
      }
      if (!joined || first != last)
        scissors = viewports = 0;
      if (last) {
        scissors += last->scissors;
        viewports += last->viewports;
      }
      previous = last;
    }
    return joins;
  }

  struct ParallelPass {
    EncoderData *data;
    size_t list;
  };

  // how many commands a pass has, with the one each of its lists starts with: what encoding it costs
  static uint64_t
  Commands(const EncoderData *pass) {
    switch (pass->type) {
    case EncoderType::Clear:
    case EncoderType::Render:
      return pass->commands + 2;
    case EncoderType::Blit:
    case EncoderType::Compute:
    case EncoderType::ComputeParts:
      return pass->commands + 1;
    default:
      return 1;
    }
  }

  // what the queue does and where it waits, with MULLION_LOG_LEVEL=trace: the last lines of a hang name it
  template <typename... Args>
  void
  Trace(const Args &...args) {
    if (Logger::logLevel() == LogLevel::Trace)
      TRACE(GetTickCount64(), " ms, queue ", this, " thread ", GetCurrentThreadId(), ": ", args...);
  }

  // under held_mutex_. the thread drains the queue before it sleeps again.
  void
  PushHeld(HeldItem item) {
    held_.push_back(std::move(item));
    if (trace_sync_)
      ++issued_;
    if (held_.size() != 1)
      return;
    if (!held_thread_.joinable())
      held_thread_ = mullion::thread([this] { CommitHeld(); });
    held_changed_.notify_all();
  }

  // true when the queue holds its work back: `work` is then done after what it holds, and `begin` starts holding
  template <typename Work>
  bool
  Hold(Work &&work, bool begin = false) {
    auto requested = trace_sync_ ? diag::Now() : 0;
    std::unique_lock lock(held_mutex_);
    if (held_.empty() && !begin && !gate_->closed)
      return false;
    PushHeld(std::forward<Work>(work));
    if (trace_sync_) {
      auto id = issued_, queued = diag::Now();
      lock.unlock();
      trace::Write(
          trace::Sync, str::format("queue ", this, " item ", id, " requested ", requested, " queued ", queued)
      );
    }
    return true;
  }

  bool
  Holding() {
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    return !held_.empty() || gate_->closed;
  }

  bool
  HoldsWork() final {
    // only a closed gate may need the caller to signal a fence after Present returns.
    std::lock_guard<mullion::mutex> lock(held_mutex_);
    return gate_->closed;
  }

  void
  CommitHeld() {
    env::setThreadName("mullion-held-work-thread");
    held_thread_id_ = GetCurrentThreadId();
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    for (;;) {
      held_changed_.wait(lock, [&] { return held_stop_ || !held_.empty(); });
      if (held_stop_)
        return;
      // keep the place until its work ends. nobody can append releases to the batch we took.
      auto first = trace_sync_ ? issued_ - held_.size() + 1 : 0;
      auto picked = trace_sync_ ? diag::Now() : 0;
      auto item = std::exchange(held_.front(), {});
      if (auto *work = std::get_if<Execute>(&item)) {
        // coalesce consecutive ExecuteCommandLists calls into one Metal command buffer while preserving the D3D12
        // ordering boundary between each call
        while (held_.size() > 1 && std::holds_alternative<Execute>(held_[1])) {
          auto &next = std::get<Execute>(held_[1]);
          work->targets = std::max(work->targets, next.targets);
          // an empty leading list has no pass on which the parallel encoder can order this call
          bool boundary = true;
          for (auto &list : next.lists) {
            if (boundary && list.entry) {
              list.boundary = true;
              boundary = false;
            }
            work->lists.push_back(std::move(list));
          }
          held_.pop_front(); // the consumed Execute keeps the worker's place
        }
      }
      auto last = trace_sync_ ? issued_ - held_.size() + 1 : 0;
      lock.unlock();
      Trace("held work starts");
      std::visit([&](auto &work) {
        using T = std::decay_t<decltype(work)>;
        if (trace_sync_) {
          auto start = diag::Now();
          auto describe = [&](const char *kind, size_t count) {
            trace::Write(
                trace::Sync, str::format(
                                 "queue ", this, " items ", first, "-", last, " picked ", picked, " start ", start, " ",
                                 kind, " ", count
                             )
            );
          };
          if constexpr (std::is_same_v<T, Execute>)
            describe("lists", work.lists.size());
          else if constexpr (std::is_same_v<T, Releases>)
            describe("releases", work.size());
          else
            describe("callback", 1);
        }
        if constexpr (std::is_same_v<T, Execute>) {
          auto began = profile_ ? diag::Now() : 0;
          auto count = work.lists.size();
          Commit(work.lists, work.targets);
          if (profile_)
            diag::Write(diag::Line("span", "execute", count, GetCurrentThreadId(), began, diag::Now() - began));
        } else if constexpr (std::is_same_v<T, Releases>) {
          // destruction can reenter this queue, even when the work has already completed
          std::function<void()> keeps = [kept = std::move(work)] {};
          std::lock_guard<mullion::mutex> commit(mutex_commit_);
          retired_->Expect(inflight_cmdbuf_seq_ - 1, std::move(keeps));
        } else {
          work();
        }
      }, item);
      item = {};
      if (trace_sync_)
        trace::Write(trace::Sync, str::format("queue ", this, " items ", first, "-", last, " finished ", diag::Now()));
      lock.lock();
      held_.pop_front();
      Trace("held work done, ", held_.size(), " left");
      if (held_.empty())
        held_changed_.notify_all();
    }
  }

  // the list the queue records on (LaterEncoderData), and the memory of the last build it recorded there
  Com<ID3D12CommandAllocator> own_allocator_;
  Com<ID3D12GraphicsCommandList4> own_list_;
  Com<ID3D12Resource> own_instances_;
  // top-level structures deserialized before every structure their instances name was there, which a serialized
  // structure's pointers need not be until it is used (DXR, "..._POSTBUILD_INFO_SERIALIZATION_DESC"): each is built
  // again when they are, unless something else has filled its memory by then
  struct Unresolved {
    D3D12_GPU_VIRTUAL_ADDRESS destination;
    std::shared_ptr<AccelerationStructure> structure;
    std::shared_ptr<const AccelerationStructureInputs> inputs;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS described;
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
  };
  std::vector<Unresolved> unresolved_;

  // the process's queues, for MULLION_TRACE_RESOURCE: what each has on the GPU when a tile mapping is made, and for
  // GetDeviceRemovedReason, which reads their command buffers' feedback (SettleCommandQueueFeedback)
  static inline mullion::mutex queues_mutex_;
  static inline std::vector<MTLD3D12CommandQueueImpl *> queues_;

  // command buffers whose work the GPU has finished, and whose fences are signalled, with Metal's feedback still to
  // come (the status, an error and GPU times: Metal 4's commit feedback handler gives them some milliseconds after the
  // queue's event, Metal 3's completed status comes after the slot's event): its sequence number with each. an error
  // read in one removes the device, as one read before the fences would have
  mullion::mutex feedback_mutex_;
  std::vector<std::pair<WMT::Reference<MetalCommandBuffer>, uint64_t>> unsettled_;
  // Metal 4: commit feedbacks the queue's handler has counted, as last read here
  uint64_t feedback_received_ = 0, feedback_errors_ = 0;

  // reads what feedback has come, all of it when `wait`. on Metal 4 the queue's counts say whether anything has
  // come and whether anything failed: with neither, there is nothing to read, and no buffer is waited for
  void
  SettleFeedback(bool wait) {
    std::lock_guard lock(feedback_mutex_);
    if (unsettled_.empty())
      return;
    if constexpr (Metal4) {
      auto counts = queue_.feedbackCounts();
      if (counts.received == feedback_received_ && (!wait || counts.errors == feedback_errors_))
        return;
      feedback_received_ = counts.received;
      // no new failure: what has arrived settles below, the rest is left for the next read
      if (wait && counts.errors == feedback_errors_)
        wait = false;
      feedback_errors_ = std::max(feedback_errors_, counts.errors);
    }
    std::erase_if(unsettled_, [&](auto &unsettled) {
      auto &[cmdbuf, seq] = unsettled;
      if (wait)
        cmdbuf.waitUntilCompleted();
      auto status = cmdbuf.status();
      if (status <= WMTCommandBufferStatusScheduled)
        return false;
      if (status == WMTCommandBufferStatusError) {
        // the record of its completion had no error yet
        FLIGHT_IN(Gpu, "queue %p: command buffer %llu failed, status %llu", this, seq, uint64_t(status));
        bool first = SUCCEEDED(device_->RemovedReason());
        auto line = str::format(first ? "Device error: " : "", "queue ", this, ", command buffer ", seq,
                                first ? ": " : " fails too: ", cmdbuf.error().description().getUTF8String());
        if (first)
          ERR(line);
        else
          TRACE_IN(Gpu, line);
        device_->LoseDevice();
      }
      return true;
    });
  }

public:
  friend void AgeCommandQueuePools(MTLD3D12Device *, bool);

  static void
  SettleAll(MTLD3D12Device *device) {
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    for (auto queue : queues_)
      if (queue->device_ == device)
        queue->SettleFeedback(true);
  }

  static void
  OutlastAll(MTLD3D12Device *device, const std::shared_ptr<void> &kept) {
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    for (auto queue : queues_)
      if (queue->device_ == device)
        queue->Outlast(kept);
  }

  // `kept` lives until what the queue was given before now has completed: the work held for its thread, which is
  // encoded there, and the command buffers on the GPU. the wait is the thread's, behind that work, so the caller
  // takes no lock a submission holds
  void
  Outlast(const std::shared_ptr<void> &kept) {
    std::lock_guard<mullion::mutex> lock(held_mutex_);
    if (held_.empty() && !gate_->closed && !inflight_cmdbuf_count_.load())
      return;
    // consecutive releases follow the same work and need only one wait
    if (held_.empty() || !std::holds_alternative<Releases>(held_.back()))
      PushHeld(Releases{});
    std::get<Releases>(held_.back()).push_back(kept);
  }

private:

  std::string
  QueuesInFlight() {
    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    std::string text;
    for (auto queue : queues_)
      if (queue->device_ == device_)
        text += str::format(text.empty() ? "" : ", ", queue == this ? "this " : "", queue, " ",
                            queue->inflight_cmdbuf_count_.load(), " in flight");
    return text;
  }

  // Metal 3 needs a separate Metal 4 queue for sparse operations.
  WMT::Reference<WMT::MTL4CommandQueue> mapping_queue_;
  WMT::Reference<WMT::SharedEvent> mapped_;
  uint64_t mapping_value_ = 0;

  // a resource needs a final mapping after an unmap. Metal otherwise leaves the old memory visible.
  // a buffer has a spare tile past its end. a texture can remap an existing tile to itself, or briefly
  // map its first tile when none are left. take that decision before later calls change mapped_tiles.
  struct SpareBufferTile {};
  using Settlement =
      std::variant<std::monostate, SpareBufferTile, WMTSparseTextureMapping, WMTSparseTextureMappingCopy>;

  static Settlement
  Settle(const Tiling &tiling, MTLD3D12Resource *resource) {
    if (!tiling.texture)
      return SpareBufferTile{};
    auto &mapped = resource->mapped_tiles;
    auto bound = std::find(mapped.begin(), mapped.end(), true);
    if (bound == mapped.end())
      return tiling.place(0);
    auto at = tiling.place(bound - mapped.begin());
    return WMTSparseTextureMappingCopy{at.origin, at.size, at.level, at.slice, at.origin, at.level, at.slice};
  }

  template <typename Source, typename Operation>
  void
  Map(const Tiling &tiling, MTLD3D12Resource *dst, Source *src, std::vector<Operation> operations, Settlement settle) {
    constexpr bool copy = std::is_same_v<Source, MTLD3D12Resource>;
    auto work = [this, texture = tiling.texture, dst = Com(dst), src = Com(src), pending = std::move(operations),
                 settle]() mutable {
      if (FAILED(device_->RemovedReason()))
        return;
      // prepare the spare before the gate commits residency. nothing in a mapping submitted to Metal
      // can fail for want of storage for the rest of the operation.
      WMT::Heap spare{};
      if (std::holds_alternative<SpareBufferTile>(settle) || std::holds_alternative<WMTSparseTextureMapping>(settle)) {
        spare = device_->SpareTile();
        if (!spare) {
          device_->LoseDevice(E_OUTOFMEMORY);
          return;
        }
      }
      using Range = std::conditional_t<copy, WMTSparseBufferMappingCopy, WMTSparseBufferMapping>;
      std::vector<Range> ranges;
      if (!texture) {
        ranges.reserve(pending.size());
        for (auto &op : pending) {
          if constexpr (copy)
            ranges.push_back({op.origin.x, 1, op.destination_origin.x});
          else
            ranges.push_back({op.mode, op.origin.x, op.size.width, op.heap_tile});
        }
      }
      auto update = [this, texture, dst = std::move(dst), src = std::move(src), spare, settle, ops = std::move(pending),
                     tiles = std::move(ranges)](WMT::MTL4CommandQueue queue) mutable {
        // the slot holds both owners until retirement. Metal consumes the ranges during the call.
        auto operations = std::move(ops);
        auto ranges = std::move(tiles);
        if (texture) {
          auto target = dst->texture->current()->texture();
          if constexpr (copy)
            queue.copyMappings(src->texture->current()->texture(), target, true, operations);
          else
            queue.updateMappings(target, true, src ? src->heap : WMT::Heap{}, operations);
          if (auto bound = std::get_if<WMTSparseTextureMappingCopy>(&settle))
            queue.copyMappings(target, target, true, std::array{*bound});
          if (auto tile = std::get_if<WMTSparseTextureMapping>(&settle)) {
            for (auto mode : {WMTSparseMappingModeMap, WMTSparseMappingModeUnmap}) {
              tile->mode = mode;
              queue.updateMappings(target, true, spare, std::array{*tile});
            }
          }
          return;
        }
        auto target = dst->buffer->current();
        if constexpr (copy)
          queue.copyMappings(src->buffer->current()->buffer(), target->buffer(), false, ranges);
        else
          queue.updateMappings(target->buffer(), false, src ? src->heap : WMT::Heap{}, ranges);
        if (spare)
          queue.updateMappings(
              target->buffer(), false, spare,
              std::array{WMTSparseBufferMapping{WMTSparseMappingModeMap, target->sparse_tile_count, 1, 0}}
          );
        if constexpr (copy)
          device_->CopySparseBufferMappings(src->buffer->current(), target, ranges);
        else
          device_->UpdateSparseBufferMappings(target, ranges);
      };
      auto scope = StartCommitting();
      if (!mapped_)
        mapped_ = device_->GetMTLDevice().newSharedEvent();
      if (!mapped_) {
        device_->LoseDevice(E_OUTOFMEMORY);
        return;
      }
      TRACE_IN(Resource, "queue ", this, ": tile mapping queued; queues: ", QueuesInFlight());
      if constexpr (Metal4) {
        scope.inflight->mapping = [this, update = std::move(update)](MetalCommandBuffer marker) mutable {
          // order the resource-state stage against both neighbours. each wait follows its signal on this queue.
          queue_.signalEvent(mapped_, ++mapping_value_);
          queue_.waitForEvent(mapped_, mapping_value_);
          update(queue_);
          queue_.signalEvent(mapped_, ++mapping_value_);
          marker.encodeWaitForEvent(mapped_, mapping_value_);
        };
        scope.End();
      } else {
        Trace("tile mappings: waits for the work before");
        if (!scope.Settle() || FAILED(device_->RemovedReason()))
          return;
        if (!mapping_queue_)
          mapping_queue_ = device_->GetMTLDevice().newMTL4CommandQueue();
        if (!mapping_queue_) {
          device_->LoseDevice(E_OUTOFMEMORY);
          return;
        }
        device_->CommitResidency();
        update(mapping_queue_);
        mapping_queue_.signalEvent(mapped_, ++mapping_value_);
        Trace("tile mappings: waits for mapping ", mapping_value_);
        mapped_.waitUntilSignaledValue(mapping_value_, ~0ull);
        scope.Start();
        // a capture never sees the separate mapping queue's signal and a wait on it never runs.
        static const bool capturable = env::getEnvVar("MTL_CAPTURE_ENABLED") == "1";
        if (!capturable)
          scope.inflight->cmdbuf.encodeWaitForEvent(mapped_, mapping_value_);
      }
      Trace("tile mappings: done");
    };
    Hold(
        [this, work = std::move(work)]() mutable {
          try {
            work();
          } catch (const std::bad_alloc &) {
            device_->LoseDevice(E_OUTOFMEMORY);
          }
        },
        true
    );
  }

  std::atomic_uint64_t inflight_cmdbuf_seq_ = 1;
  std::atomic_uint64_t inflight_cmdbuf_count_ = 0;
  std::atomic_uint64_t inflight_cmdbuf_stop_ = 0;

  std::shared_ptr<GPURecordTotals> record_totals_;
  std::shared_ptr<GPURecordChecks> own_checks_;

  struct InflightCommandBuffer {
    WMT::Reference<MetalCommandBuffer> cmdbuf{};
    WMT::SharedEvent target_clears{};
    WMT::Reference<WMT::Buffer> sparse_mappings{};
    std::shared_ptr<Gate> gate{};
    std::shared_ptr<GPURecordChecks> records{};
    Rc<FrameLatency> latency;
    std::function<void()> completed{};
    std::vector<std::tuple<WMT::Reference<WMT::Buffer>, std::span<const uint32_t>, bool>> omitted{};
    // the timestamp queries the command buffer samples: the device's counter sample buffer it holds until it
    // completes, and where each sample taken is with the queries it is for
    WMT::Reference<WMT::CounterSampleBuffer> samples{};
    std::vector<std::pair<uint64_t, std::vector<std::pair<Com<MTLD3D12QueryHeap>, uint32_t>>>> sampled{};
    // the resolves of timestamps into readback buffers, which the CPU does when the command buffer completes
    struct Resolve {
      Com<MTLD3D12QueryHeap> heap;
      uint32_t first, count;
      Com<ID3D12Resource> readback;
      void *to;
      // how many of the command buffer's samples were taken before it: it reads its queries as they were then
      size_t after;
    };
    std::vector<Resolve> resolves{};
    RecordedLists recorded;
    TileMapping mapping;
    // MULLION_D3D12_GPU_ERRORS: the passes with indirect commands and where their resolvers keep their largest numbers
    std::vector<std::pair<std::string, const RenderEncoderData::Most *>> most{};
    // how many encoders of each kind it has, and whether it presents: what a report of one that does not complete says
    std::array<uint16_t, kEncoderTypes> encoders{};
    // Metal 3: the buffer signals its slot's event after its work; and whether what the completion thread
    // reads of it needs Metal to have completed it, not only the GPU its work (a dumped frame reads its status)
    bool signals = false, settles = false;
    diag::DebugGroups groups{};
    std::array<uint32_t, WMTMetal4AccelerationStructure + 1> physical{};
  };

  struct ProfileBuffer {
    uint32_t samples = 0;
    uint64_t committed = 0, cpu_begin = 0, gpu_begin = 0;
    struct Pass {
      const EncoderData *pass;
      uint64_t id;
      EncoderType type;
      uint32_t first, count, last;
      uint64_t encoding;
      std::string event;
    };
    std::vector<Pass> passes;
  };
  struct ProfileQueue {
    static inline std::atomic_uint64_t queues{0};
    uint64_t id = ++queues;
    std::array<ProfileBuffer, kCommandQueueSize> buffers;
  };
  std::unique_ptr<ProfileQueue> profile_ = diag::profile ? std::make_unique<ProfileQueue>() : nullptr;
  // the path of the queue's open events, which only its held work changes and reads (BeginEvent)
  std::string queue_events_;

  std::array<InflightCommandBuffer, kCommandQueueSize> inflight_cmdbuf_pool_;
  mullion::thread inflight_cmdbuf_wait_thread_;

  // a command buffer that does not complete stops the queue with no error from Metal: a thread reports the one the
  // completion thread has waited on for StuckTime(), with what Metal says of it and what is in it. a warning: one
  // list of very many draws takes as long
  static std::chrono::milliseconds
  StuckTime() {
    // MULLION_TRACE_GPU reports a command buffer sooner: after MULLION_TRACE_GPU_HANG_MS, 2 s unless it says
    static const auto time = [] {
      if (!trace::On(trace::Gpu))
        return std::chrono::milliseconds(10'000);
      auto given = env::getEnvVar("MULLION_TRACE_GPU_HANG_MS");
      return std::chrono::milliseconds(given.empty() ? 2000 : std::max(1, std::atoi(given.c_str())));
    }();
    return time;
  }
  mullion::mutex watch_mutex_;
  mullion::condition_variable watch_changed_;
  uint64_t watched_seq_ = 0;
  std::chrono::steady_clock::time_point watch_deadline_;
  bool watch_stop_ = false;
  mullion::thread watch_thread_;

  void
  Watch() {
    env::setThreadName("mullion-cmdbuf-watch-thread");
    std::unique_lock<mullion::mutex> lock(watch_mutex_);
    while (!watch_stop_) {
      auto seq = watched_seq_;
      // a replacement buffer's deadline can only be later, so only shutdown needs to wake us
      auto delay = seq ? std::chrono::ceil<std::chrono::milliseconds>(watch_deadline_ - std::chrono::steady_clock::now())
                       : StuckTime();
      if (delay.count() > 0) {
        watch_changed_.wait_for(lock, delay);
        continue;
      }
      watched_seq_ = 0;
      auto &inflight = inflight_cmdbuf_pool_[seq % kCommandQueueSize];
      std::string encoders;
      for (auto count : inflight.encoders)
        encoders += std::to_string(count) + " ";
      WARN("command buffer ", seq, " of queue ", this, " has not completed for ", StuckTime().count(),
          " ms; Metal's status of it is ", uint64_t(inflight.cmdbuf.status()), " (2 committed, 3 scheduled); encoders by kind: ",
          encoders, inflight.latency ? "and a present" : "");
      FLIGHT_IN(Gpu, "queue %p: command buffer %llu has not completed in %lld ms, status %llu", this, seq,
             int64_t(StuckTime().count()), uint64_t(inflight.cmdbuf.status()));
      WMTFlightDump("a stuck command buffer");
    }
  }

  // the command buffer the completion thread waits on, 0 for none
  void
  Watched(uint64_t seq) {
    std::lock_guard<mullion::mutex> lock(watch_mutex_);
    watched_seq_ = seq;
    if (seq)
      watch_deadline_ = std::chrono::steady_clock::now() + StuckTime();
  }

  mullion::mutex mutex_commit_;

  void
  CommandBufferWaitingThread() {
    env::setThreadName("mullion-cmdbuf-waiting-thread");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    qos::Render();

    uint64_t internal_seq = 1;
    for (;;) {
      wait_while(inflight_cmdbuf_seq_, internal_seq, std::memory_order_acquire);
      if (inflight_cmdbuf_stop_.load() == internal_seq)
        break;
      auto &inflight = inflight_cmdbuf_pool_[internal_seq % kCommandQueueSize];

      for (auto *gate = inflight.gate.get(); gate; gate = gate->before.get())
        gate->Retire();
      // cancelled or never allocated: both backends report status zero for a null buffer
      if (inflight.cmdbuf.status() < WMTCommandBufferStatusCommitted) {
        if (inflight.latency)
          inflight.latency->release();
        inflight = {};
        retired_->Reach(internal_seq);
        inflight_cmdbuf_count_.fetch_sub(1, std::memory_order_release);
        inflight_cmdbuf_count_.notify_one();
        internal_seq++;
        continue;
      }
      Trace("waits for command buffer ", internal_seq);
      Watched(internal_seq);
      // Metal 4: the queue's event says the work is done, where a Signal had it signaled; the buffer's feedback comes
      // some 3 us later, and is what a buffer with no Signal after it yet is waited for by, and what reads it now: the
      // profile, for its GPU times, and a dumped frame, for its status
      // Metal 3: the slot's event likewise, unless what is read now needs Metal to have completed the buffer: the
      // profile's GPU times, its counter samples (resolveCounterRange), or a dumped frame's status
      if constexpr (Metal4)
        profile_ || inflight.settles || completion_->signaled.load(std::memory_order_acquire) < internal_seq
            ? inflight.cmdbuf.waitUntilCompleted()
            : inflight.cmdbuf.waitForGPU();
      else if (inflight.cmdbuf.status() <= WMTCommandBufferStatusScheduled) {
        if (profile_ || !inflight.signals || inflight.samples || inflight.settles)
          inflight.cmdbuf.waitUntilCompleted();
        else
          inflight.cmdbuf.waitUntilSignaled(slot_events_[internal_seq % kCommandQueueSize], internal_seq);
      }
      auto completed = profile_ ? diag::Now() : 0;
      Watched(0);
      Trace("command buffer ", internal_seq, " completed");
      device_->CheckAtomicLocks();
      if (inflight.target_clears && inflight.target_clears.signaledValue() == UINT64_MAX)
        device_->LoseDevice();
      if (record_totals_)
        CompareGPURecords(inflight.records, record_totals_);
      // GetDeviceRemovedReason must not consume the feedback count between observing a pending buffer and listing it.
      WMTCommandBufferStatus status;
      {
        std::lock_guard lock(feedback_mutex_);
        status = inflight.cmdbuf.status();
        if (status <= WMTCommandBufferStatusScheduled)
          unsettled_.emplace_back(inflight.cmdbuf, internal_seq);
      }
      FLIGHT_HEAVY(Gpu, "queue %p: command buffer %llu completes, status %llu", this, internal_seq, uint64_t(status));
      if (status == WMTCommandBufferStatusError) {
        // the first says why; Metal fails what follows a fault of the process's too. MULLION_TRACE_GPU has them all:
        // one Metal calls an innocent victim of a GPU recovery leaves the one at fault to another command buffer
        bool first = SUCCEEDED(device_->RemovedReason());
        if (first || trace::On(trace::Gpu)) {
          auto report = [&](const std::string &line) {
            if (first)
              ERR(line);
            else
              TRACE_IN(Gpu, line);
          };
          report(str::format(first ? "Device error: " : "", "queue ", this, ", command buffer ", internal_seq,
                             first ? ": " : " fails too: ", inflight.cmdbuf.error().description().getUTF8String()));
          for (auto &[label, most] : inflight.most)
            report(str::format("indirect commands of ", label, ": ", most->words[5], " commands of at most ",
                               most->call->max_count, most->call->max_count_buffer ? " with a count buffer" : "",
                               ", arguments at ", (void *)most->call->argument_buffer, "; the most instances ",
                               most->words[0], ", vertices or indices ", most->words[1], ", start ", most->words[2],
                               ", base vertex ", most->words[3], ", start instance ", most->words[4]));
        }
        device_->LoseDevice();
      }

      std::vector<uint64_t> clock(profile_ && profile_->buffers[internal_seq % kCommandQueueSize].samples
                                      ? device_->timestamp_samples.limit
                                      : inflight.sampled.size(),
                                  profile_ ? ~uint64_t(0) : 0);
      if (inflight.samples) {
        inflight.samples.resolveCounterRange(0, clock.size(), clock.data(), clock.size() * sizeof(uint64_t));
        device_->timestamp_samples.Return(std::move(inflight.samples));
      }
      if (profile_) {
        auto &buffer = profile_->buffers[internal_seq % kCommandQueueSize];
        uint64_t cpu_end, gpu_end;
        device_->GetMTLDevice().sampleTimestamps(cpu_end, gpu_end);
        auto lines = diag::Line("cmdbuf", profile_->id, internal_seq, buffer.committed, completed,
                                inflight.cmdbuf.gpuStartTime(), inflight.cmdbuf.gpuEndTime());
        lines += diag::Line("calibration", profile_->id, internal_seq, buffer.cpu_begin, buffer.gpu_begin, cpu_end, gpu_end);
        for (auto &pass : buffer.passes) {
          const char *kind = pass.type == EncoderType::Clear     ? "Clear"
                             : pass.type == EncoderType::Render  ? "Render"
                             : pass.type == EncoderType::Blit    ? "Blit"
                             : pass.type == EncoderType::Compute || pass.type == EncoderType::ComputeParts ? "Compute"
                             : pass.type == EncoderType::Resolve ? "Resolve"
                                                                 : "AccelerationStructure";
          std::string runs;
          auto name = [&](uint64_t pipeline) {
            auto label = device_->PassName(pass.pass, false, pipeline);
            return label.empty() ? str::format(kind, ':', pipeline) : label;
          };
          if (pass.type == EncoderType::Render)
            runs = diag::PipelineRuns(static_cast<const RenderEncoderData *>(pass.pass)->cmd_head, name);
          else if (pass.type == EncoderType::Compute)
            runs = diag::PipelineRuns(static_cast<const ComputeEncoderData *>(pass.pass)->cmd_head, name);
          else if (pass.type == EncoderType::ComputeParts) {
            // one dispatch, which the queue cuts in parts: its pipeline, the fewest parts it takes and its groups
            auto data = static_cast<const ComputePartsEncoderData *>(pass.pass);
            auto size = data->indirect ? WMTSize{data->indirect->ThreadGroupCountX, data->indirect->ThreadGroupCountY,
                                                 data->indirect->ThreadGroupCountZ}
                                       : data->size;
            uint64_t groups = size.width * size.height * size.depth;
            runs = str::format(name(reinterpret_cast<const wmtcmd_compute_setpso *>(data->cmd_head.next.ptr)->pso), '*',
                               (groups + data->at_once - 1) / data->at_once, '*', groups, "*0");
          }
          auto line = diag::Line("pass", profile_->id, internal_seq, pass.id, kind, pass.encoding, runs);
          line.pop_back();
          // the profile's clock is nanoseconds, the queries' the queue's frequency
          for (uint32_t i = 0; i < pass.count; i++) {
            auto time = pass.first == ~0u ? ~uint64_t(0) : clock[i + 1 == pass.count ? pass.last : pass.first + i];
            line += str::format('\t', time == ~uint64_t(0) ? time : Rescale(time, kGPUTimestampFrequency, timestamp_frequency_));
          }
          lines += line + '\n';
          if (!pass.event.empty())
            lines += diag::Line("event", profile_->id, internal_seq, pass.id, pass.event);
          // the attachments of a render or clear pass, as D3D11's profile has them, and how each is loaded and stored
          if (pass.type == EncoderType::Render || pass.type == EncoderType::Clear) {
            auto data = static_cast<const RenderEncoderData *>(pass.pass);
            auto target = [&](const char *binding, unsigned slot, WMT::Texture texture, unsigned level, unsigned slice,
                              WMTLoadAction load, WMTStoreAction store) {
              if (texture)
                lines += diag::Line("target", profile_->id, internal_seq, pass.id, binding, slot, texture.handle,
                                    texture.width(), texture.height(), uint64_t(texture.pixelFormat()), level, slice,
                                    texture.arrayLength(), uint32_t(load), uint32_t(store));
            };
            for (unsigned i = 0; i < data->colors.size(); i++) {
              auto &color = data->colors[i];
              target("color", i, color.attachment.texture(), color.level, color.slice, color.load_action,
                     color.store_action);
            }
            target("depth", 0, data->depth.attachment.texture(), data->depth.level, data->depth.slice,
                   data->depth.load_action, data->depth.store_action);
            target("stencil", 0, data->stencil.attachment.texture(), data->stencil.level, data->stencil.slice,
                   data->stencil.load_action, data->stencil.store_action);
          }
        }
        diag::Write(lines);
        buffer = {};
      }
      // samples and resolves in the order the lists had them: a query sampled again after a resolve is another value
      size_t read = 0;
      auto sample = [&](size_t until) {
        for (; read < until; read++)
          for (auto &[heap, query] : inflight.sampled[read].second)
            heap->timestamps[query] = clock[inflight.sampled[read].first];
      };
      for (auto &resolve : inflight.resolves) {
        sample(resolve.after);
        memcpy(resolve.to, &resolve.heap->timestamps[resolve.first], resolve.count * sizeof(uint64_t));
      }
      sample(inflight.sampled.size());
      uint32_t omitted[2] = {};
      if (status != WMTCommandBufferStatusError)
        for (auto &[buffer, words, scratch] : inflight.omitted)
          for (auto word : words)
            omitted[scratch] = std::max(omitted[scratch], word);
      if (omitted[0])
        WARN("Omitted indirect mesh draw (GS) because of too many object threadgroups (", omitted[0], ")");
      if (omitted[1]) {
        for (auto budget = device_->so_scratch_budget.load();
             omitted[1] > budget && !device_->so_scratch_budget.compare_exchange_weak(budget, omitted[1]);) {
        }
        ERR("Stream output from an indirect command needed ", omitted[1], " bytes of scratch, more than it had: the "
            "command was not run, and lists recorded from now on have that much");
      }
      if (inflight.completed)
        inflight.completed();
      if (inflight.latency)
        inflight.latency->release();

      inflight = {};
      // what feedback has come of the command buffers before, without waiting for more: this one's completion is not
      // held behind it. what is still to come is read at the next one, or by GetDeviceRemovedReason, which waits for
      // it only when the queue's counts say a buffer failed. before the fences: a command buffer keeps what it
      // used until it is settled, and an application
      // that sees its fence reached takes what it released before as given back (d3d12_copy_memory)
      SettleFeedback(false);
      retired_->Reach(internal_seq);

      inflight_cmdbuf_count_.fetch_sub(1, std::memory_order_release);
      inflight_cmdbuf_count_.notify_one();

      internal_seq++;
    }
  };

  struct CommittingScope {
    MTLD3D12CommandQueueImpl *queue;
    std::unique_lock<mullion::mutex> lock;
    InflightCommandBuffer *inflight;
    WMT::Reference<WMT::Object> pool;

    CommittingScope(MTLD3D12CommandQueueImpl *queue, std::unique_lock<mullion::mutex> lock) :
        queue(queue),
        lock(std::move(lock)) {
      Start();
    };

    // a slot is the scope's from here to its retirement: it is waited for and counted under the lock, so two
    // submitters never pass one free slot, and counted before the completion thread hears of it. `encoded` is a
    // command buffer of the queue's encoded already (Metal 3), which the slot then has
    void
    Start(WMT::Reference<MetalCommandBuffer> encoded = {}) {
      wait_while(queue->inflight_cmdbuf_count_, kCommandQueueSize, std::memory_order_acquire);
      queue->inflight_cmdbuf_count_.fetch_add(1, std::memory_order_relaxed);
      auto seq = queue->inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
      inflight = &queue->inflight_cmdbuf_pool_[seq % kCommandQueueSize];
      pool = WMT::MakeAutoreleasePool();
      if constexpr (Metal4) {
        const bool needs_alias_ordering = !encoded && queue->order_aliases_;
        inflight->cmdbuf = encoded ? std::move(encoded) : queue->NewCommandBuffer(seq);
        if (!inflight->cmdbuf)
          queue->device_->LoseDevice();
        else if (needs_alias_ordering)
          inflight->cmdbuf.orderAliases();
      } else {
        inflight->cmdbuf = encoded ? std::move(encoded) : queue->queue_.commandBuffer();
      }
      if (queue->profile_) {
        auto &buffer = queue->profile_->buffers[seq % kCommandQueueSize];
        queue->device_->GetMTLDevice().sampleTimestamps(buffer.cpu_begin, buffer.gpu_begin);
      }
    };

    bool
    PrepareTargets(uint64_t version) {
      if (!inflight->cmdbuf) {
        if constexpr (!Metal4)
          queue->device_->LoseDevice(E_OUTOFMEMORY);
        return false;
      }
      if (version <= queue->targets_ready_.load(std::memory_order_relaxed))
        return true;
      try {
        auto [event, value] = queue->device_->ClearTargets(version);
        if (value) {
          inflight->target_clears = event;
          inflight->cmdbuf.encodeWaitForEvent(event, value);
        }
        queue->targets_ready_.store(version, std::memory_order_relaxed);
        return true;
      } catch (const std::bad_alloc &) {
        queue->device_->LoseDevice(E_OUTOFMEMORY);
        return false;
      }
    }

    void
    CommitBuffer(MetalCommandBuffer ended) {
      if constexpr (!Metal4)
        if ((++queue->ends_since_signal_ == queue->ends_between_signals_ || inflight->latency)) {
          // last, after all the buffer's work; the slot is the sequence number's until it retires
          auto seq = queue->inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
          ended.encodeSignalEvent(queue->slot_events_[seq % kCommandQueueSize], seq);
          inflight->signals = true;
        }
      if (diag::events)
        inflight->groups.Enter(ended, {});
      if (diag::trace_encoders) {
        auto &counts = inflight->physical;
        uint32_t render = counts[WMTMetal4Render], compute = counts[WMTMetal4Compute], blit = counts[WMTMetal4Blit];
        if constexpr (Metal4) {
          auto feedback = ended.feedback();
          render = feedback.render_passes;
          compute = feedback.compute_passes;
          blit = 0;
        }
        Logger::info(
            str::format(
                "D3D12 encoders Metal", Metal4 ? 4 : 3, ": render=", render, " compute=", compute, " blit=", blit
            )
        );
      }
      inflight->gate->Commit(
          ended,
          queue->profile_ ? &queue->profile_->buffers[queue->inflight_cmdbuf_seq_.load() % kCommandQueueSize].committed
                          : nullptr,
          inflight->mapping
      );
      FLIGHT_HEAVY(Gpu, "queue %p: command buffer %llu is %#llx", queue, queue->inflight_cmdbuf_seq_.load(), ended.handle);
      if (!inflight->resolves.empty())
        queue->readback_seq_ = queue->inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
    }

    WMT::Reference<MetalCommandBuffer>
    End() {
      // a failed allocation still owns a slot and its lists until the preceding buffers have retired
      auto ended = inflight->cmdbuf;
      inflight->gate = queue->gate_;
      if (ended)
        CommitBuffer(ended);
      inflight = nullptr;
      queue->waited_ = false;
      queue->inflight_cmdbuf_seq_.fetch_add(1, std::memory_order_release);
      queue->inflight_cmdbuf_seq_.notify_one();
      pool = nullptr;
      return ended;
    }

    // what follows sees memory the work so far reached through aliased addresses (a reserved buffer's tiles and a
    // resource placed over the same heap memory): Metal 4 begins the next encoder with a barrier of resource-alias
    // visibility, Metal 3 ends the command buffer and starts the next behind a GPU wait on an MTLSharedEvent it
    // signals; neither waits on the CPU (d3d12_sparse_remap, d3d12_alias_submissions)
    void
    OrderAliases() {
      if constexpr (Metal4) {
        inflight->cmdbuf.orderAliases(true);
        // and again at each command buffer after it, until a pass has taken it: one that ends first, or that is only a
        // queue's wait, has no encoder to begin with the barrier
        queue->order_aliases_ = true;
      } else {
        auto value = ++queue->alias_value_;
        inflight->cmdbuf.encodeSignalEvent(queue->alias_event_, value);
        End();
        Start();
        inflight->cmdbuf.encodeWaitForEvent(queue->alias_event_, value);
      }
    }

    // ends the command buffer and waits for it, past the fence a Wait before it names: what the work so far leaves
    // in memory is then there. false when the queue ended behind that Wait
    bool
    Settle() {
      auto ended = End();
      if (!ended)
        return false;
      wait_while(queue->gate_->closed, true);
      if (ended.status() < WMTCommandBufferStatusCommitted)
        return false;
      ended.waitUntilCompleted();
      return true;
    }

    ~CommittingScope() {
      if (inflight)
        End();
    }
  };

  CommittingScope
  StartCommitting() {
    return CommittingScope(this, std::unique_lock(mutex_commit_));
  }

  // a Metal 4 command buffer for the slot of sequence number `seq`, which completion_'s event reaches after its work;
  // the global residency set is attached once at queue level (addResidencySet) rather than per command buffer
  WMT::Reference<MetalCommandBuffer>
  NewCommandBuffer(uint64_t seq) {
    return WMT::Reference<MetalCommandBuffer>(MTL4CommandBuffer_new(
        queue_, fence_, completion_->event, seq,
        {kCustomBufferArgumentIndex0 + 1, D3D12_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT,
         D3D12_COMMONSHADER_SAMPLER_SLOT_COUNT}
    ));
  }

public:
  ULONG STDMETHODCALLTYPE
  Release() override {
    auto refs = --m_refCount;
    if (!refs) {
      // a queued Present can release the queue's last reference on the thread its destructor joins
      if (held_thread_id_ == GetCurrentThreadId())
        mullion::thread([this] { ReleasePrivate(); }).detach();
      else
        ReleasePrivate();
    }
    return refs;
  }

  MTLD3D12CommandQueueImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory>(pDevice),
      inflight_cmdbuf_wait_thread_([this]() { this->CommandBufferWaitingThread(); }),
      watch_thread_([this] { Watch(); }) {}

  ~MTLD3D12CommandQueueImpl() {
    {
      std::lock_guard<mullion::mutex> lock(queues_mutex_);
      std::erase(queues_, this);
    }
    if (held_thread_.joinable()) {
      {
        std::unique_lock<mullion::mutex> lock(held_mutex_);
        // the lists given before are committed, unless the queue waits for a fence
        held_changed_.wait(lock, [&] { return held_.empty() || gate_->closed; });
        held_stop_ = true;
        held_changed_.notify_all();
        // a wait the queue will never see the end of
        gate_->Open(true);
      }
      held_thread_.join();
    }
    // the held work's encoding has ended with it
    {
      std::lock_guard<mullion::mutex> lock(encode_mutex_);
      encode_stop_ = true;
      encode_changed_.notify_all();
    }
    for (auto &thread : encode_threads_)
      thread.join();
    std::lock_guard<mullion::mutex> lock(mutex_commit_);
    // the marker first: the completion thread reads it as soon as the sequence moves
    inflight_cmdbuf_stop_.store(inflight_cmdbuf_seq_.load());
    inflight_cmdbuf_seq_.fetch_add(1);
    inflight_cmdbuf_seq_.notify_one();
    inflight_cmdbuf_wait_thread_.join();
    {
      std::lock_guard<mullion::mutex> watch(watch_mutex_);
      watch_stop_ = true;
      watch_changed_.notify_all();
    }
    watch_thread_.join();
    if (record_totals_) {
      ReportGPURecords(record_totals_);
      device_->ReportPipelineTotals();
    }
  }

  HRESULT
  Initialize(const D3D12_COMMAND_QUEUE_DESC *pDesc) {
    if (diag::errors)
      record_totals_ = CreateGPURecordTotals();
    // TODO: validate and normalize
    desc_ = *pDesc;
    desc_.NodeMask = 1; // typically 1 GPU only

    auto metal_device = device_->GetMTLDevice();
    if constexpr (Metal4) {
      queue_ = metal_device.newMTL4CommandQueue();
      completion_ = std::make_shared<Completion>();
      completion_->queue = queue_;
      completion_->event = metal_device.newSharedEvent();
      if (!completion_->event)
        return E_OUTOFMEMORY;
      timestamp_frequency_ = MTLDevice_queryTimestampFrequency(metal_device);
    } else {
      // the slots' command buffers, and those encoded ahead of them on the encoding threads
      queue_ = metal_device.newCommandQueue(kCommandQueueSize + kMaxEncodeThreads);
      alias_event_ = metal_device.newSharedEvent();
      if (!alias_event_)
        return E_OUTOFMEMORY;
      for (auto &event : slot_events_)
          if (!(event = metal_device.newSharedEvent()))
            return E_OUTOFMEMORY;
    }
    if (!queue_)
      return FAIL(E_FAIL);
    queue_.addResidencySet(device_->GetGlobalResidencySet());
    gate_->device = device_;

    fence_ = metal_device.newFence();
    for (auto &fence : group_fences_)
      if (!(fence = metal_device.newFence()))
        return E_FAIL;
    // the work before the first present is frame 0, as Present numbers the work after it
    capture_.frame(metal_device, 0);
    if (profile_) {
      UINT64 cpu, gpu;
      GetClockCalibration(&gpu, &cpu);
      diag::Write(diag::Line("clock", diag::Nanoseconds(cpu), Rescale(gpu, kGPUTimestampFrequency, timestamp_frequency_)));
    }

    std::lock_guard<mullion::mutex> lock(queues_mutex_);
    queues_.push_back(this);
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12CommandQueue)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IMTLSwapChainFactory)) {
      *ppvObject = ref_and_cast<IMTLSwapChainFactory>(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) || riid == __uuidof(ID3D11Device2) ||
        riid == __uuidof(ID3D11Device3) || riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5))
      return E_NOINTERFACE;

    if (riid == kD3D12CommandQueueDownlevelUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(ID3D12CommandQueue), riid)) {
      WARN("D3D12CommandQueue: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }

  void STDMETHODCALLTYPE UpdateTileMappings(
      ID3D12Resource *resource, UINT region_count, const D3D12_TILED_RESOURCE_COORDINATE *region_start_coordinates,
      const D3D12_TILE_REGION_SIZE *region_sizes, ID3D12Heap *heap, UINT range_count,
      const D3D12_TILE_RANGE_FLAGS *range_flags, const UINT *heap_range_offsets, const UINT *range_tile_counts,
      D3D12_TILE_MAPPING_FLAGS flags
  ) {
    if (trace::On(trace::Resource)) {
      // where the regions start, and their sizes in tiles: up to 8 of them, every one with heavy
      std::string regions;
      for (UINT region = 0; region < region_count && (region < 8 || trace::Heavy(trace::Resource)); region++)
        regions += str::format(region ? ", " : " (", region_start_coordinates ? region_start_coordinates[region].X : 0u,
                               ",", region_start_coordinates ? region_start_coordinates[region].Y : 0u, ",",
                               region_start_coordinates ? region_start_coordinates[region].Z : 0u, " subresource ",
                               region_start_coordinates ? region_start_coordinates[region].Subresource : 0u, ": ",
                               region_sizes ? region_sizes[region].NumTiles : 0u, " tiles");
      std::string ranges;
      for (UINT range = 0; range < range_count && range < 8; range++)
        ranges += str::format(range ? ", " : " (", "flags ", range_flags ? uint32_t(range_flags[range]) : 0u,
                              " heap tile ", heap_range_offsets ? heap_range_offsets[range] : 0u, ": ",
                              range_tile_counts ? range_tile_counts[range] : 0u, " tiles");
      TRACE_IN(Resource, "queue ", this, ": UpdateTileMappings of ", resource, ", ", region_count, " regions",
               regions.empty() ? "" : regions + (region_count > 8 && !trace::Heavy(trace::Resource) ? ", ...)" : ")"),
               ", ", range_count, " ranges", ranges.empty() ? "" : ranges + (range_count > 8 ? ", ...)" : ")"),
               ", heap ", heap, ", flags ", uint32_t(flags));
    }
    if (trace::Heavy(trace::Resource))
      for (UINT range = 0; range < range_count; range++)
        TRACE_IN(Resource, "  range ", range, ": flags ", range_flags ? uint32_t(range_flags[range]) : 0u, ", heap tile ",
                 heap_range_offsets ? heap_range_offsets[range] : 0u, ", tiles ",
                 range_tile_counts ? range_tile_counts[range] : 0u);
    // D3D12's regions and heap ranges, walked tile by tile together, become Metal operations over runs of tiles along
    // x with consecutive heap tiles. Metal applies them in order, so a tile named twice keeps the last mapping
    Tiling tiling(resource);
    D3D12_TILED_RESOURCE_COORDINATE coordinate{};
    D3D12_TILE_REGION_SIZE size{region_start_coordinates ? 1 : tiling.total};
    D3D12_TILE_RANGE_FLAGS range_flag = D3D12_TILE_RANGE_FLAG_NONE;
    UINT range_size = ~0u, range_offset = 0;
    std::vector<WMTSparseTextureMapping> operations;
    auto &mapped = static_cast<MTLD3D12Resource *>(resource)->mapped_tiles;
    mapped.resize(tiling.texture ? tiling.total : 0);
    for (UINT region = 0, region_tile = 0, range = 0, range_tile = 0; region < region_count && range < range_count;) {
      if (!range_tile) {
        range_flag = range_flags ? range_flags[range] : D3D12_TILE_RANGE_FLAG_NONE;
        // no counts: one range covers the regions, and several are a tile each
        range_size = range_tile_counts ? range_tile_counts[range] : range_count == 1 ? ~0u : 1;
        range_offset = heap_range_offsets ? heap_range_offsets[range] : 0;
      }
      if (!region_tile) {
        coordinate = region_start_coordinates ? region_start_coordinates[region] : coordinate;
        size = region_sizes ? region_sizes[region] : size;
      }
      if (range_flag != D3D12_TILE_RANGE_FLAG_SKIP) {
        auto tile = tiling.index(coordinate, size, region_tile);
        auto op = tiling.place(tile);
        op.mode = range_flag == D3D12_TILE_RANGE_FLAG_NULL ? WMTSparseMappingModeUnmap : WMTSparseMappingModeMap;
        if (tiling.texture)
          mapped[tile] = op.mode == WMTSparseMappingModeMap;
        op.heap_tile = range_flag == D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE ? range_offset : range_offset + range_tile;
        auto *last = operations.empty() ? nullptr : &operations.back();
        if (last && last->mode == op.mode && last->level == op.level && last->slice == op.slice &&
            last->origin.y == op.origin.y && last->origin.z == op.origin.z &&
            last->origin.x + last->size.width == op.origin.x &&
            (op.mode == WMTSparseMappingModeUnmap || last->heap_tile + last->size.width == op.heap_tile))
          last->size.width++;
        else
          operations.push_back(op);
      }
      if (++range_tile == range_size)
        range++, range_tile = 0;
      if (++region_tile == size.NumTiles)
        region++, region_tile = 0;
    }
    // a texture with all its memory has nothing to map in Metal (MTLD3D12Resource::dense_tiles)
    if (operations.empty() || static_cast<MTLD3D12Resource *>(resource)->dense_tiles)
      return;
    if (heap)
      static_cast<MTLD3D12Heap *>(heap)->PrepareTiles();
    auto dst = static_cast<MTLD3D12Resource *>(resource);
    auto settle = operations.back().mode == WMTSparseMappingModeUnmap ? Settle(tiling, dst) : Settlement{};
    Map(tiling, dst, static_cast<MTLD3D12Heap *>(heap), std::move(operations), settle);
  };

  void STDMETHODCALLTYPE CopyTileMappings(
      ID3D12Resource *dst_resource, const D3D12_TILED_RESOURCE_COORDINATE *dst_region_start_coordinate,
      ID3D12Resource *src_resource, const D3D12_TILED_RESOURCE_COORDINATE *src_region_start_coordinate,
      const D3D12_TILE_REGION_SIZE *region_size, D3D12_TILE_MAPPING_FLAGS flags
  ) {
    TRACE_IN(Resource, "queue ", this, ": CopyTileMappings from ", src_resource, " to ", dst_resource, ", ",
             region_size ? region_size->NumTiles : 0u, " tiles, flags ", uint32_t(flags));
    Tiling source(src_resource), destination(dst_resource);
    if (source.texture != destination.texture) {
      ERR("CopyTileMappings: Metal copies mappings between buffers or between textures only");
      return;
    }
    std::vector<WMTSparseTextureMappingCopy> operations;
    auto src = static_cast<MTLD3D12Resource *>(src_resource), dst = static_cast<MTLD3D12Resource *>(dst_resource);
    src->mapped_tiles.resize(source.texture ? source.total : 0);
    dst->mapped_tiles.resize(source.texture ? destination.total : 0);
    const auto mapped = src->mapped_tiles;
    bool unmaps = false;
    for (UINT n = 0; n < region_size->NumTiles; n++) {
      auto from_tile = source.index(*src_region_start_coordinate, *region_size, n);
      auto to_tile = destination.index(*dst_region_start_coordinate, *region_size, n);
      auto from = source.place(from_tile), to = destination.place(to_tile);
      operations.push_back({from.origin, from.size, from.level, from.slice, to.origin, to.level, to.slice});
      if (source.texture)
        unmaps |= !(dst->mapped_tiles[to_tile] = mapped[from_tile]);
    }
    // regions of one resource may overlap, with the result of a copy through a temporary one. Metal copies the tiles
    // in order, so a copy to later tiles goes from its last tile back, as memmove does
    if (src_resource == dst_resource && region_size->NumTiles &&
        destination.index(*dst_region_start_coordinate, *region_size, 0) >
            source.index(*src_region_start_coordinate, *region_size, 0))
      std::reverse(operations.begin(), operations.end());
    // nor between textures of which either has all its memory: such a texture keeps its own
    if (src->dense_tiles || dst->dense_tiles)
      return;
    // a copy of a tile that is not mapped unmaps; which of a buffer's are is not kept here
    auto settle = unmaps || !source.texture ? Settle(destination, dst) : Settlement{};
    Map(destination, dst, src, std::move(operations), settle);
  };

  // overlays (Streamline, capture layers, the Social Club overlay of GTA V Enhanced) detour ExecuteCommandLists
  // and Signal with MinHook, writing an x86 jump over their start. In an x86_64 process on ARM64EC that must land
  // on an x64 entry, not on ARM64 code: a hybrid patchable function gives it one, as Present and
  // ResolveSubresource have
  MULLION_HOTPATCHABLE
  void STDMETHODCALLTYPE
  ExecuteCommandLists(UINT Count, ID3D12CommandList *const *ppCommandLists) {
    if (trace_sync_)
      trace::Write(trace::Sync, str::format("queue ", this, " submit ", Count, " entered ", diag::Now()));
    device_->AgePools();
    for (UINT i = 0; i < Count; i++)
      if (static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[i])->encoder_count ==
          std::numeric_limits<size_t>::max()) {
        device_->LoseDevice(DXGI_ERROR_INVALID_CALL);
        return;
      }
    // what the lists recorded, which is theirs no longer: the application may record them again at once
    RecordedLists recorded;
    recorded.reserve(Count);
    for (UINT i = 0; i < Count; i++)
      recorded.emplace_back(static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[i]));
    Trace("ExecuteCommandLists of ", Count);
    FLIGHT_HEAVY(Sync, "queue %p: ExecuteCommandLists of %llu", this, uint64_t(Count));
    // the queue's thread encodes the lists, so the application's thread goes on recording
    Hold(Execute{std::move(recorded), device_->TargetVersion()}, true);
    Trace("ExecuteCommandLists returns");
  }

  void
  Commit(RecordedLists &recorded, uint64_t targets) {
    // "calling ExecuteCommandLists twice in succession ... guarantees that the first workload (A) finishes before the
    // second workload (B)": the call's first pass waits for all before it
    order_next_ = true;
    auto scope = StartCommitting();
    // the lists' allocators stay, and count the lists as pending, until the last command buffer of theirs completes
    struct Keeps {
      CommittingScope &scope;
      RecordedLists &lists;
      ~Keeps() { scope.inflight->recorded = std::move(lists); }
    } keeps{scope, recorded};
    if (!scope.PrepareTargets(targets))
      return;
    WMT::Reference<WMT::Buffer> sparse_mappings;
    if (device_->HasSparseBuffers()) {
      // another queue's mappings change the table, and a Wait may be for them: it is read past the Wait's fence
      if (gate_->closed)
        gate_->closed.wait(true);
      sparse_mappings = device_->SparseBufferMappingsBuffer();
      if (!sparse_mappings && device_->HasSparseBuffers()) {
        device_->LoseDevice();
        return;
      }
    }
    static const bool isolate = !env::getEnvVar("MULLION_D3D12_ISOLATE").empty();
    MetalCommandBuffer cmdbuf = scope.inflight->cmdbuf;
    auto available = [&] { return !Metal4 || cmdbuf; };
    auto restart = [&] {
      scope.Start();
      cmdbuf = scope.inflight->cmdbuf;
      return available();
    };
    uint64_t queries = 0;
    if (profile_)
      for (const auto &list : recorded)
        for (auto pass = list.entry; pass; pass = pass->next)
          queries += !!pass->stamps;
    // ends the command buffer and waits for it: what the work so far leaves in memory is then there
    auto settle = [&] {
      std::shared_ptr<GPURecordChecks> checks;
      if (record_totals_)
        checks = scope.inflight->records;
      scope.Settle();
      if (record_totals_)
        CompareGPURecords(checks, record_totals_);
      return restart();
    };
    // whether the queue has run a build or a copy into the structure at the address
    auto built = [&](D3D12_GPU_VIRTUAL_ADDRESS address) {
      auto structure = device_->LookupAccelerationStructure(address);
      return structure && structure->built;
    };
    auto resolved = [&](const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances) {
      return std::ranges::all_of(instances, [&](auto &instance) {
        return !instance.AccelerationStructure || built(instance.AccelerationStructure);
      });
    };
    // how deep in the queue's own list the passes are
    unsigned own = 0;
    auto joins = isolate || record_totals_ ? std::vector<ListJoin>{} : PlanJoins(recorded);
    const bool combine = !isolate && !profile_ && !record_totals_ && !diag::trace_encoders;
    OpenPass open;
    auto encode = [&](auto &encode, EncoderData *current, MTLD3D12CommandAllocator *allocator,
                      std::span<const ListJoin> following = {}) -> bool {
      auto records = record_totals_
                         ? static_cast<MTLD3D12CommandAllocatorImpl *>(allocator)->GPURecordsFor(current) : nullptr;
      // records commands on the queue's list, which is free once what it recorded before has run, as are that
      // recording's buffers, and encodes them here
      auto record = [&](decltype(LaterEncoderData::command) command, auto &&commands) -> HRESULT {
        HRESULT hr;
        if (own_allocator_) {
          // the queue's waits completed its last recording; the completion thread may not have compared it
          if (record_totals_)
            CompareGPURecords(own_checks_, record_totals_);
          hr = own_allocator_->Reset();
          if (FAILED(hr))
            return hr;
        } else {
          hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&own_allocator_));
          if (FAILED(hr))
            return hr;
        }
        hr = own_list_ ? own_list_->Reset(own_allocator_.ptr(), nullptr)
                       : device_->CreateCommandList(
                             0, D3D12_COMMAND_LIST_TYPE_DIRECT, own_allocator_.ptr(), nullptr, IID_PPV_ARGS(&own_list_)
                         );
        if (FAILED(hr))
          return hr;
        auto list = static_cast<MTLD3D12GraphicsCommandList *>(own_list_.ptr());
        auto &staged = list->staged_structures.emplace();
        own_instances_ = nullptr;
        hr = commands(list);
        if (HRESULT closed = list->Close(); FAILED(closed)) {
          // Reset of a list whose Close failed only repeats its error
          own_list_ = nullptr;
          // an exhausted postbuild query leaves its output untouched and the allocator reusable
          if (closed == E_OUTOFMEMORY && command == LaterEncoderData::Information) {
            ERR("CommandQueue: private postbuild information recording exhausted: ", closed);
            return S_FALSE;
          }
          return closed;
        }
        if (FAILED(hr))
          return hr;
        if (!staged.empty())
          device_->PublishAccelerationStructures(std::move(staged));
        own++;
        bool encoded = encode(encode, list->entry, static_cast<MTLD3D12CommandAllocator *>(own_allocator_.ptr()));
        if (record_totals_)
          own_checks_ = scope.inflight->records;
        own--;
        return encoded ? S_OK : E_FAIL;
      };
      // ExecuteCommandLists has already returned. never let later work read an unbuilt structure.
      auto accepted = [&](HRESULT hr) {
        if (SUCCEEDED(hr))
          return true;
        ERR("CommandQueue: private recording failed: ", hr);
        device_->LoseDevice(hr == E_OUTOFMEMORY ? hr : DXGI_ERROR_INVALID_CALL);
        return false;
      };
      auto rebuild = [&](D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &desc,
                         const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances) {
        return accepted(record(LaterEncoderData::Build, [&](MTLD3D12GraphicsCommandList *list) -> HRESULT {
          auto hr = Place(desc, instances);
          if (SUCCEEDED(hr))
            list->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
          return hr;
        }));
      };
      bool together = combine;
      const uint32_t *decided = nullptr;
      while (current) {
        // with MULLION_D3D12_ISOLATE set every pass is a command buffer that is waited for, and the trace names each:
        // the last one named is the one the GPU does not finish
        if (isolate) {
          if (!settle())
            return false;
          Trace("pass ", current->id, " of kind ", uint32_t(current->type), " starts");
        }
        // indirect dimensions and bindings are read only after their resolver has finished
        if (current->type == EncoderType::ComputeParts && static_cast<ComputePartsEncoderData *>(current)->indirect &&
            !settle())
          return false;
        if (record_totals_ && current->type != EncoderType::Render && current->type != EncoderType::Compute)
          SnapshotGPURecords(records, current, "unlabelled", scope.inflight->records);
        scope.inflight->encoders[size_t(current->type)]++;
        WMTSampleBufferAttachmentInfo attachment{};
        typename ProfileBuffer::Pass *profiled = nullptr;
        auto &pool = device_->timestamp_samples;
        // a command buffer has one buffer of samples: when it is full the next begins
        if (current->stamps && scope.inflight->samples && scope.inflight->sampled.size() == pool.limit) {
          scope.End();
          if (!restart())
            return false;
        }
        // a pass in the open encoder is in its events
        std::string event;
        if (diag::events && !open.encoder.handle)
          scope.inflight->groups.Enter(cmdbuf, event = queue_events_ + (current->event_path ? current->event_path : ""));
        if (profile_ &&
            (current->type == EncoderType::Clear || current->type == EncoderType::Render ||
             current->type == EncoderType::Blit || current->type == EncoderType::Compute ||
             current->type == EncoderType::ComputeParts ||
             current->type == EncoderType::Resolve || current->type == EncoderType::AccelerationStructure)) {
          auto &buffer = profile_->buffers[inflight_cmdbuf_seq_.load() % kCommandQueueSize];
          if (!scope.inflight->samples && buffer.passes.empty())
            scope.inflight->samples = pool.Take(device_->GetMTLDevice(), false, Metal4);
          auto count = current->type == EncoderType::Render ? WMTRenderTimestampSamples : WMTTimestampSamplesPerStage;
          uint32_t first = ~0u;
          // queries keep their slots; extra profile passes stay unsampled instead of splitting a command buffer
          if (scope.inflight->samples && !open.encoder.handle &&
              count <= pool.limit - buffer.samples -
                           std::min<uint64_t>(scope.inflight->sampled.size() + queries, pool.limit)) {
            buffer.samples += count;
            first = pool.limit - buffer.samples;
            attachment = {scope.inflight->samples, first, first + count - 1};
          }
          buffer.passes.push_back({current, current->id, current->type, first, uint32_t(count),
                                   uint32_t(attachment.end_of_encoder_sample_index), diag::Now(), event});
          profiled = &buffer.passes.back();
        }
        if (current->stamps) {
          if (profile_)
            queries--;
          Sample(*scope.inflight, current, attachment);
        }
        // what a pass of Metal's waits for and updates, in the order the passes are submitted. one of none orders the
        // next where it is Ordered (a list's end, MTLD3D12GraphicsCommandList's Close)
        PassSync sync;
        switch (current->type) {
        case EncoderType::Null:
        case EncoderType::Clear:
        case EncoderType::Render:
        case EncoderType::Blit:
        case EncoderType::Compute:
        case EncoderType::ComputeParts:
        case EncoderType::Resolve:
          // a pass that goes on in the open encoder is ordered as the one it goes on in. its list's entry still counts
          sync = open.encoder.handle && current->type != EncoderType::Null ? PassSync{} : NextSync(current);
          break;
        default:
          break;
        }
        switch (current->type) {
        case EncoderType::Null:
          break;
        case EncoderType::Clear:
        case EncoderType::Render:
        case EncoderType::Blit:
        case EncoderType::Compute:
        case EncoderType::ComputeParts:
        case EncoderType::Resolve:
          if (!EncodePass(
                  cmdbuf, current, attachment, sparse_mappings, *scope.inflight, records, sync, open,
                  unresolved_.empty() ? following : std::span<const ListJoin>{}
              ))
            return false;
          // its encoder began with an aliasing barrier the queue carried (OrderAliases)
          order_aliases_ = false;
          break;
        case EncoderType::AccelerationStructure: {
          // which structures are built is the device's, and another queue's builds change it
          wait_while(gate_->closed, true);
          auto data = static_cast<AccelerationStructureEncoderData *>(current);
          for (auto filled = data->filled; filled; filled = filled->next) {
            auto &structure = *filled->structure;
            structure.built = true;
            if (filled->kept)
              structure.inputs = filled->kept->shared_from_this();
            else if (filled->from)
              structure.inputs = filled->from->inputs;
            else
              structure.inputs = nullptr;
          }
          if (diag::trace_encoders)
            scope.inflight->physical[WMTMetal4AccelerationStructure]++;
          auto encoder = attachment.sample_buffer ? cmdbuf.accelerationStructureCommandEncoder(attachment)
                                                  : cmdbuf.accelerationStructureCommandEncoder();
          PassSync all;
          WaitAll([&](WMT::Fence fence) { all.waits[all.wait_count++] = fence; });
          encoder.waitForFences(all.waits, all.wait_count);
          encoder.encodeCommands(&data->cmd_head);
          if constexpr (!Metal4)
            encoder.updateFence(fence_);
          if constexpr (Metal4)
            encoder.endSegment();
          else
            encoder.endEncoding();
          break;
        }
        case EncoderType::Upscale: {
          // MetalFX after all the work before it, and the work after it after MetalFX: an encoder that waits for
          // the queue's fences updates the scaler's, which MetalFX waits for and updates, and one that waits for that
          // updates the queue's (as the D3D11 context's scaler boundaries)
          auto data = static_cast<UpscaleEncoderData *>(current);
          WMT::Fence scaler_fence = data->temporal   ? data->temporal->fence()
                                    : data->spatial  ? data->spatial->fence()
                                    : data->denoised ? data->denoised->fence()
                                                     : data->interpolator->fence();
          if (diag::trace_encoders)
            scope.inflight->physical[WMTMetal4Blit] += 2;
          auto begin = cmdbuf.blitCommandEncoder();
          WaitAll([&](WMT::Fence fence) { begin.waitForFence(fence); });
          begin.updateFence(scaler_fence);
          begin.endEncoding();
          if (data->temporal) {
            cmdbuf.encodeTemporalScale(
                data->temporal->scaler(), data->color, data->output, data->depth, data->motion, data->exposure,
                data->reactive, scaler_fence, data->props
            );
          } else if (data->spatial) {
            cmdbuf.encodeSpatialScale(
                data->spatial->scaler(), data->color, data->output, scaler_fence, data->content_width,
                data->content_height
            );
          } else if (data->denoised) {
            auto args = data->denoise;
            args.fence = scaler_fence.handle;
            cmdbuf.encodeDenoisedScale(data->denoised->scaler(), args);
          } else {
            auto args = data->interpolate;
            args.fence = scaler_fence.handle;
            cmdbuf.encodeFrameInterpolation(data->interpolator->interpolator(), args);
          }
          auto end = cmdbuf.blitCommandEncoder();
          end.waitForFence(scaler_fence);
          end.updateFence(WMT::Fence(fence_));
          end.endEncoding();
          break;
        }
        case EncoderType::ResolveTimestamps: {
          auto data = static_cast<ResolveTimestampsData *>(current);
          if (data->readback) {
            ReadBack(*scope.inflight, data);
            break;
          }
          // custom heaps may be read by later GPU work: the CPU writes them only after earlier work has completed
          Trace("waits for the timestamps of command buffer ", inflight_cmdbuf_seq_.load());
          if (scope.Settle())
            retired_->Wait(inflight_cmdbuf_seq_ - 1);
          WMTBufferInfo info{data->count * sizeof(uint64_t), WMTResourceStorageModeShared};
          auto staging = data->memory ? WMT::Reference<WMT::Buffer>{} : device_->GetMTLDevice().newBuffer(info);
          memcpy(data->memory ? static_cast<char *>(data->memory) + data->dst_offset : info.memory.ptr,
                 &data->heap->timestamps[data->start], data->count * sizeof(uint64_t));
          if (!restart())
            return false;
          if (data->memory)
            break;
          if (diag::trace_encoders)
            scope.inflight->physical[WMTMetal4Blit]++;
          auto encoder = cmdbuf.blitCommandEncoder();
          WaitAll([&](WMT::Fence fence) { encoder.waitForFence(fence); });
          encoder.copyFromBuffer(staging, 0, data->dst, data->dst_offset, data->count * sizeof(uint64_t));
          if constexpr (!Metal4)
            encoder.updateFence(fence_);
          if constexpr (Metal4)
            encoder.endSegment();
          else
            encoder.endEncoding();
          break;
        }
        case EncoderType::Settle:
          // an aliasing barrier once a reserved buffer exists, which orders nothing until one of its tiles was mapped
          // or two buffers over the application's memory were alive: Starfield's 300 a frame (#32) cost 36 ms of
          // command buffers on Metal 3 and 10 ms on Metal 4 with none
          if (device_->SparseTilesMapped() || device_->ImportedAliases()) {
            scope.OrderAliases();
            cmdbuf = scope.inflight->cmdbuf;
          }
          break;
        case EncoderType::Predicate: {
          // what its region's kernel decided is in memory once the command buffer with the kernel has completed
          auto data = static_cast<PredicateEncoderData *>(current);
          if (std::exchange(decided, data->skips) != data->skips && !settle())
            return false;
          if (*data->skips)
            current = data->end;
          break;
        }
        case EncoderType::Later: {
          auto data = static_cast<LaterEncoderData *>(current);
          if (data->command != LaterEncoderData::Copy ||
              data->mode != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE) {
            if (!settle())
              return false;
            // reset the private allocator and wait for its prior use once per independent run. an unresolved
            // scene may need to be rebuilt immediately after a particular mesh, so keep its boundaries.
            auto last = data;
            auto replay = [&](MTLD3D12GraphicsCommandList *list) {
              data->Record(list);
              if (together && unresolved_.empty() && data->Independent()) {
                while (last->next && last->next->type == EncoderType::Later) {
                  auto next = static_cast<LaterEncoderData *>(last->next);
                  if (next->command != data->command || next->serial != data->serial ||
                      next->barrier != data->barrier || next->event_path != data->event_path || !next->Independent())
                    break;
                  next->Record(list);
                  last = next;
                }
              }
              return S_OK;
            };
            auto hr = record(data->command, replay);
            if (hr == E_OUTOFMEMORY && last != data) {
              // an arena too small for the run may still hold each command separately
              together = false;
              last = data;
              hr = record(data->command, replay);
            }
            if (!accepted(hr))
              return false;
            current = last;
            break;
          }
          // GPU memory, read once the work so far has run
          auto read = [&](D3D12_GPU_VIRTUAL_ADDRESS address, uint64_t length) {
            uint64_t offset;
            BufferAliases aliases;
            auto allocation = device_->LookupBufferByVA(address, &offset, aliases);
            if (!allocation || length > allocation->info().length - offset) {
              ERR("CopyRaytracingAccelerationStructure: serialized data exceeds its source");
              return std::vector<char>{};
            }
            WMTBufferInfo info{length, WMTResourceStorageModeShared};
            auto staging = device_->GetMTLDevice().newBuffer(info);
            if (!staging) {
              device_->LoseDevice(E_OUTOFMEMORY);
              return std::vector<char>{};
            }
            if (diag::trace_encoders)
              scope.inflight->physical[WMTMetal4Blit]++;
            auto encoder = cmdbuf.blitCommandEncoder();
            WaitAll([&](WMT::Fence fence) { encoder.waitForFence(fence); });
            encoder.copyFromBuffer(allocation->buffer(), offset, staging, 0, length);
            if constexpr (!Metal4)
              encoder.updateFence(fence_);
            if constexpr (Metal4)
              encoder.endSegment();
            else
              encoder.endEncoding();
            if (!settle())
              return std::vector<char>{};
            auto bytes = static_cast<const char *>(info.memory.get());
            return std::vector<char>(bytes, bytes + length);
          };
          D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{};
          std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
          std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
          if (!Deserialized(data->source, data->destination, read, desc, geometries, instances)) {
            if (!available() || FAILED(device_->RemovedReason()))
              return false;
            break;
          }
          // instances of structures that are not there yet are of none until they are
          bool waits = !resolved(instances);
          auto placed = instances;
          for (auto &instance : placed)
            if (!built(instance.AccelerationStructure))
              instance.AccelerationStructure = 0;
          if (!rebuild(desc, placed))
            return false;
          if (auto structure = waits ? device_->LookupAccelerationStructure(data->destination) : nullptr)
            unresolved_.push_back({data->destination, structure, structure->inputs, desc.Inputs, std::move(instances)});
          break;
        }
        }
        if (profiled)
          profiled->encoding = diag::Now() - profiled->encoding;
        current = current->next;
        // what an application's pass has filled may be what a deserialized top-level structure waited for
        for (size_t i = 0; !own && i < unresolved_.size();) {
          auto &waiting = unresolved_[i];
          bool there = device_->LookupAccelerationStructure(waiting.destination) == waiting.structure &&
                       waiting.structure->inputs == waiting.inputs;
          if (there && !resolved(waiting.instances)) {
            i++;
            continue;
          }
          auto ready = std::move(waiting);
          unresolved_.erase(unresolved_.begin() + i);
          if (!there)
            continue;
          if (!settle())
            return false;
          D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{ready.destination, ready.described};
          if (!rebuild(desc, ready.instances))
            return false;
        }
      }
      return true;
    };
    // lists whose every pass encodes on any thread, as many as follow each other: their passes, and what they cost.
    // not with what keeps state of a slot's own (profiles, GPU records, encoder counts)
    small_vector<ParallelPass, 1> passes;
    bool parallel = EncodeThreads() > 1 && combine;
    // a run's passes with timestamps: each part samples into one buffer of samples, and the first part into the scope's
    const auto samples = device_->timestamp_samples.Limit();
    for (size_t i = 0; available() && i < recorded.size();) {
      size_t j = i;
      uint64_t commands = 0;
      size_t stamped = scope.inflight->sampled.size();
      passes.clear();
      for (; parallel && unresolved_.empty() && j < recorded.size(); j++) {
        auto first = passes.size();
        auto before = commands;
        auto pass = recorded[j].entry;
        for (; pass && Parallel(pass) && (!pass->stamps || ++stamped <= samples); pass = pass->next) {
          commands += Commands(pass);
          passes.push_back({pass, j});
        }
        if (pass) {
          commands = before;
          passes.resize(first);
          break;
        }
      }
      // a join cannot cross a run that has to be encoded separately
      auto end = parallel ? std::max(j, i + 1) : recorded.size();
      auto run = joins.empty() ? std::span<const ListJoin>{} : std::span<const ListJoin>(joins).first(end - 1);
      if (commands >= kParallelCommands && passes.size() > 1) {
        auto encoded = EncodeParallel(scope, passes, recorded, run, commands, sparse_mappings);
        if (encoded == Parts::Lost)
          return;
        if (encoded == Parts::Encoded) {
          cmdbuf = scope.inflight->cmdbuf;
          i = j;
          continue;
        }
      }
      for (; i < end; i++) {
        if (recorded[i].boundary)
          order_next_ = true;
        if (!available())
          return;
        auto following = i < run.size() ? run.subspan(i) : std::span<const ListJoin>{};
        if (!encode(encode, recorded[i].entry, recorded[i].allocator.ptr(), following))
          return;
      }
    }
  };

  // encodes a pass of draws, copies, dispatches or a resolve into `cmdbuf`: it needs nothing of the queue's but its
  // fences (`sync`), so the encoding threads run it too (EncodeParallel). false when the device is lost
  bool
  EncodePass(
      MetalCommandBuffer cmdbuf, EncoderData *current, WMTSampleBufferAttachmentInfo &attachment,
      WMT::Buffer sparse_mappings, InflightCommandBuffer &inflight, const GPUListRecords *records, const PassSync &sync,
      OpenPass &open, std::span<const ListJoin> following
  ) {
    auto wait = [&](auto &encoder) { encoder.waitForFences(sync.waits, sync.wait_count); };
    // a Metal 4 pass of compute or blit work with no fence of its own is a segment of the buffer's one compute
    // encoder (NextSync), and so is a render pass's work before it
    auto end = [&](auto &encoder) {
      if constexpr (Metal4)
        if (!sync.update.handle || current->type == EncoderType::Render || current->type == EncoderType::Clear)
          return encoder.endSegment();
      if (sync.update.handle)
        encoder.updateFence(sync.update);
      encoder.endEncoding();
    };
    switch (current->type) {
    case EncoderType::Clear:
    case EncoderType::Render: {
      auto data = static_cast<RenderEncoderData *>(current);
      bool keep = !following.empty() && following.front().last == current;
      // a pass the next goes on in leaves its encoder open, which then ends with the next's draws
      // and updates the first pass's fence
      auto draw = [&](auto &encoder, const wmtcmd_render_nop *commands) {
        encoder.encodeCommands(commands);
        open.scissors += data->scissors, open.viewports += data->viewports;
        if (keep) {
          open.depth_bounds = data->depth_bounds;
          return;
        }
        if (open.update.handle)
          encoder.updateFence(open.update, WMTRenderStageFragment);
        encoder.endEncoding();
        open.Reset();
      };
      if (open.encoder.handle) {
        // a list starts with the full depth range (OMSetDepthBounds). the prefix is local to this submission
        wmtcmd_render_setdepthtestbounds full{WMTRenderCommandSetDepthTestBounds, {}, {}, 0, 1};
        full.next.set(&data->cmd_head);
        draw(open.encoder, open.depth_bounds ? reinterpret_cast<const wmtcmd_render_nop *>(&full) : &data->cmd_head);
        break;
      }
      WMTRenderPassInfo render_pass_info;
      WMT::InitializeRenderPassInfo(render_pass_info);
      {
        for (unsigned i = 0; i < std::size(render_pass_info.colors); i++) {
          auto &color_data = data->colors[i];
          if (!color_data.attachment)
            continue;
          auto &color_info = render_pass_info.colors[i];
          color_info.texture = color_data.attachment.texture();
          color_info.load_action = color_data.load_action;
          color_info.store_action = color_data.store_action;
          color_info.level = color_data.level;
          color_info.slice = color_data.slice;
          color_info.depth_plane = color_data.depth_plane;
          color_info.clear_color = color_data.clear_color;
          color_info.resolve_texture = color_data.resolve_attachment.texture();
          color_info.resolve_level = color_data.resolve_level;
          color_info.resolve_slice = color_data.resolve_slice;
          color_info.resolve_depth_plane = color_data.resolve_depth_plane;
        }
        if (data->depth.attachment) {
          auto &depth_info = render_pass_info.depth;
          auto &depth_data = data->depth;
          depth_info.texture = depth_data.attachment.texture();
          depth_info.load_action = depth_data.load_action;
          depth_info.store_action = depth_data.store_action;
          depth_info.level = depth_data.level;
          depth_info.slice = depth_data.slice;
          depth_info.depth_plane = depth_data.depth_plane;
          depth_info.clear_depth = depth_data.clear_depth;
        }
        if (data->stencil.attachment) {
          auto &stencil_info = render_pass_info.stencil;
          auto &stencil_data = data->stencil;
          stencil_info.texture = stencil_data.attachment.texture();
          stencil_info.load_action = stencil_data.load_action;
          stencil_info.store_action = stencil_data.store_action;
          stencil_info.level = stencil_data.level;
          stencil_info.slice = stencil_data.slice;
          stencil_info.depth_plane = stencil_data.depth_plane;
          stencil_info.clear_stencil = stencil_data.clear_stencil;
        }
        render_pass_info.default_raster_sample_count = data->default_raster_sample_count;
        render_pass_info.programmed_samples = data->programmed_samples;
        std::ranges::copy(data->sample_positions, render_pass_info.sample_positions);
        render_pass_info.render_target_array_length = data->render_target_array_length;
        render_pass_info.render_target_width = data->render_target_width;
        render_pass_info.render_target_height = data->render_target_height;
        render_pass_info.visibility_buffer = data->visibility_buffer;
        // a slot is zero until the one pass that counts in it does (VisibilitySlot)
        render_pass_info.visibility_accumulate = true;
      }
      // its work before it, and that of the passes that go on in it
      auto befores = [&](auto &&each) {
        auto pass = data;
        each(pass);
        for (const auto &join : following) {
          if (join.last != pass)
            break;
          pass = join.next;
          each(pass);
        }
      };
      bool before_any = false, omitted_any = false;
      befores([&](auto pass) { before_any |= !!pass->before_head.next.get(), omitted_any |= !!pass->omitted; });
      if (before_any) {
        if (diag::trace_encoders)
          inflight.physical[WMTMetal4Compute]++;
        auto before = cmdbuf.computeCommandEncoder(true);
        wait(before);
        // a kernel before the pass reads the pass's resources as its draws do
        if (sparse_mappings) {
          inflight.sparse_mappings = sparse_mappings;
          wmtcmd_compute_setbuffer binding{};
          binding.type = WMTComputeCommandSetBuffer;
          binding.buffer = sparse_mappings;
          binding.index = kSparseBufferArgumentIndex;
          before.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&binding));
        }
        befores([&](auto pass) {
          if (pass->before_head.next.get())
            before.encodeCommands(&pass->before_head);
        });
        end(before);
        if (omitted_any) {
          size_t count = 0;
          befores([&](auto pass) {
            for (auto omitted = pass->omitted; omitted; omitted = omitted->next)
              count += omitted->words;
          });
          WMTBufferInfo info{count * sizeof(uint32_t), WMTResourceStorageModeShared};
          auto buffer = device_->GetMTLDevice().newBuffer(info);
          if (!buffer) {
            device_->LoseDevice();
            return false;
          }
          // a replay may overwrite the resolver's words before the completion thread runs
          if (diag::trace_encoders)
            inflight.physical[WMTMetal4Blit]++;
          auto copy = cmdbuf.blitCommandEncoder();
          if constexpr (!Metal4)
            if (sync.update.handle)
              copy.waitForFence(sync.update);
          size_t offset = 0;
          befores([&](auto pass) {
            for (auto omitted = pass->omitted; omitted; omitted = omitted->next) {
              copy.copyFromBuffer(omitted->buffer, omitted->offset, buffer, offset * sizeof(uint32_t), omitted->words * sizeof(uint32_t));
              inflight.omitted.emplace_back(
                  buffer, std::span(static_cast<const uint32_t *>(info.memory.get()) + offset, omitted->words),
                  omitted->scratch
              );
              offset += omitted->words;
            }
          });
          end(copy);
        }
      }
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Render]++;
      // the object and mesh stages read what earlier passes wrote as the vertex stage does. a pass that draws to what
      // one of its group drew to waits for that one's pixels before its own. the prefix is local to this submission
      std::array<wmtcmd_render_fence_op, std::tuple_size_v<decltype(sync.waits)> + 1 +
                                             std::tuple_size_v<decltype(sync.pixels)>>
          waits;
      wmtcmd_render_nop head{WMTRenderCommandNop};
      auto *tail = &head.next;
      unsigned waited = 0;
      auto wait_for = [&](WMT::Fence fence, WMTRenderStages stages) {
        auto &op = waits[waited++];
        op = {WMTRenderCommandWaitForFence, {}, {}, fence.handle, stages};
        tail->set(&op);
        tail = &op.next;
      };
      for (unsigned i = 0; i < sync.wait_count; i++)
        wait_for(sync.waits[i], WMTRenderStagePreRaster);
      if (before_any && sync.update.handle)
        wait_for(sync.update, WMTRenderStagePreRaster);
      for (unsigned i = 0; i < sync.pixel_count; i++)
        wait_for(sync.pixels[i], WMTRenderStageFragment);
      static constexpr WMTRenderCommandType stages[] = {
          WMTRenderCommandSetVertexBuffer, WMTRenderCommandSetFragmentBuffer, WMTRenderCommandSetObjectBuffer,
          WMTRenderCommandSetMeshBuffer
      };
      wmtcmd_render_setbuffer bindings[std::size(stages)];
      if (sparse_mappings) {
        inflight.sparse_mappings = sparse_mappings;
        // Metal 4 binds the vertex and fragment stages' buffers together
        for (unsigned i = Metal4; i < std::size(stages); i++) {
          auto &op = bindings[i];
          op = {.type = stages[i], .buffer = sparse_mappings, .index = kSparseBufferArgumentIndex};
          tail->set(&op);
          tail = &op.next;
        }
      }
      tail->set(&data->cmd_head);

      const bool labelled = current->type == EncoderType::Clear || record_totals_ || trace::Heavy(trace::Pass);
      if constexpr (Metal4)
        if (!keep && !labelled) {
          MTL4CommandBuffer_encodeRenderPass(
              cmdbuf, &render_pass_info, attachment.sample_buffer ? &attachment : nullptr, &head, sync.update
          );
          break;
        }
      auto encoder = attachment.sample_buffer ? cmdbuf.renderCommandEncoder(render_pass_info, attachment)
                                              : cmdbuf.renderCommandEncoder(render_pass_info);
      if (current->type == EncoderType::Clear)
        encoder.setLabel(WMT::String::string("ClearPass", WMTUTF8StringEncoding));
      else if (labelled) {
        auto label = "render " + device_->PassName(current, !profile_);
        if (trace::Heavy(trace::Pass))
          TRACE_IN(Pass, "queue ", this, ": ", label);
        if (record_totals_) {
          SnapshotGPURecords(records, current, label, inflight.records);
          for (auto most = data->most; most; most = most->next)
            inflight.most.emplace_back(label, most);
        }
        encoder.setLabel(WMT::String::string(label.c_str(), WMTUTF8StringEncoding));
      }
      open.update = sync.update;
      if (keep)
        open.encoder = encoder;
      draw(encoder, &head);
      break;
    }
    case EncoderType::Blit: {
      auto data = static_cast<BlitEncoderData *>(current);
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Blit]++;
      if constexpr (Metal4) {
        cmdbuf.encodeComputePass(
            attachment.sample_buffer ? &attachment : nullptr, sync.waits, sync.wait_count,
            std::array{std::pair<const void *, uint32_t>(&data->cmd_head, WMTMetal4Blit)}, sync.update
        );
        break;
      }
      auto encoder = attachment.sample_buffer ? cmdbuf.blitCommandEncoderWithSampleBuffers(&attachment, 1)
                                              : cmdbuf.blitCommandEncoder();
      wait(encoder);
      encoder.encodeCommands(&data->cmd_head);
      end(encoder);
      break;
    }
    case EncoderType::Compute: {
      auto data = static_cast<ComputeEncoderData *>(current);
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Compute]++;
      // Metal 4: a pass with no label is one call of the bridge's (encodeComputePass)
      if constexpr (Metal4)
        if (!record_totals_ && !trace::Heavy(trace::Pass)) {
          wmtcmd_compute_setbuffer binding{};
          bool bind = sparse_mappings || data->rays;
          if (bind) {
            inflight.sparse_mappings = sparse_mappings;
            binding.type = WMTComputeCommandSetBuffer;
            binding.buffer = sparse_mappings ? sparse_mappings.handle : device_->GetNullBufferHandle();
            binding.index = kSparseBufferArgumentIndex;
          }
          cmdbuf.encodeComputePass(
              attachment.sample_buffer ? &attachment : nullptr, sync.waits, sync.wait_count,
              std::array{std::pair<const void *, uint32_t>(bind ? &binding : nullptr, WMTMetal4Compute),
                         std::pair<const void *, uint32_t>(&data->cmd_head, WMTMetal4Compute)},
              sync.update
          );
          break;
        }
      bool concurrent = DispatchesOverlap(reinterpret_cast<const wmtcmd_base *>(&data->cmd_head));
      auto encoder = attachment.sample_buffer ? cmdbuf.computeCommandEncoder(attachment, concurrent)
                                              : cmdbuf.computeCommandEncoder(concurrent);
      if (record_totals_ || trace::Heavy(trace::Pass)) {
        auto label = "compute " + device_->PassName(current, !profile_);
        if (trace::Heavy(trace::Pass))
          TRACE_IN(Pass, "queue ", this, ": ", label);
        if (record_totals_)
          SnapshotGPURecords(records, current, label, inflight.records);
        encoder.setLabel(WMT::String::string(label.c_str(), WMTUTF8StringEncoding));
      }
      wait(encoder);
      if (sparse_mappings || data->rays) {
        inflight.sparse_mappings = sparse_mappings;
        wmtcmd_compute_setbuffer binding{};
        binding.type = WMTComputeCommandSetBuffer;
        binding.buffer = sparse_mappings ? sparse_mappings.handle : device_->GetNullBufferHandle();
        binding.index = kSparseBufferArgumentIndex;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&binding));
      }
      encoder.encodeCommands(&data->cmd_head);
      end(encoder);
      break;
    }
    case EncoderType::ComputeParts: {
      auto data = static_cast<ComputePartsEncoderData *>(current);
      auto size = data->indirect ? WMTSize{data->indirect->ThreadGroupCountX, data->indirect->ThreadGroupCountY,
                                         data->indirect->ThreadGroupCountZ} : data->size;
      const std::array<uint64_t, 3> extent{size.width, size.height, size.depth};
      auto pipeline = reinterpret_cast<const wmtcmd_compute_setpso *>(data->cmd_head.next.ptr);
      assert(pipeline->type == WMTComputeCommandSetPSO);
      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Compute]++;
      auto encoder = attachment.sample_buffer ? cmdbuf.computeCommandEncoder(attachment, true)
                                              : cmdbuf.computeCommandEncoder(true);
      wait(encoder);
      if (sparse_mappings) {
        inflight.sparse_mappings = sparse_mappings;
        wmtcmd_compute_setbuffer binding{};
        binding.type = WMTComputeCommandSetBuffer;
        binding.buffer = sparse_mappings;
        binding.index = kSparseBufferArgumentIndex;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&binding));
      }
      encoder.encodeCommands(&data->cmd_head);
      auto parts = [&](auto &parts, std::array<uint64_t, 3> origin, std::array<uint64_t, 3> size) -> void {
        if (size[0] * size[1] * size[2] > data->at_once) {
          auto axis = std::max_element(size.begin(), size.end()) - size.begin();
          auto half = size;
          half[axis] /= 2;
          parts(parts, origin, half);
          origin[axis] += half[axis];
          size[axis] -= half[axis];
          return parts(parts, origin, size);
        }
        wmtcmd_compute_dispatch_part part{};
        part.type = WMTComputeCommandDispatchPart;
        part.origin = {origin[0], origin[1], origin[2]};
        part.size = {size[0], size[1], size[2]};
        part.threadgroup_size = pipeline->threadgroup_size;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&part));
        wmtcmd_compute_memory_barrier barrier{};
        barrier.type = WMTComputeCommandMemoryBarrier;
        barrier.scope = WMTBarrierScopeBuffers | WMTBarrierScopeTextures;
        encoder.encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&barrier));
      };
      parts(parts, {}, extent);
      end(encoder);
      break;
    }
    case EncoderType::Resolve: {
      auto data = static_cast<ResolveEncoderData *>(current);

      WMTRenderPassInfo info;
      WMT::InitializeRenderPassInfo(info);
      info.colors[0].texture = data->src.texture();
      info.colors[0].load_action = WMTLoadActionLoad;
      info.colors[0].store_action = WMTStoreActionStoreAndMultisampleResolve;
      info.colors[0].resolve_texture = data->dst.texture();

      if (diag::trace_encoders)
        inflight.physical[WMTMetal4Render]++;
      auto encoder = attachment.sample_buffer ? cmdbuf.renderCommandEncoder(info, attachment)
                                              : cmdbuf.renderCommandEncoder(info);
      for (unsigned i = 0; i < sync.wait_count; i++)
        encoder.waitForFence(sync.waits[i], WMTRenderStageFragment);
      encoder.setLabel(WMT::String::string("ResolvePass", WMTUTF8StringEncoding));
      if (sync.update.handle)
        encoder.updateFence(sync.update, WMTRenderStageFragment);
      encoder.endEncoding();

      break;
    }
    case EncoderType::Settle:
      // the encoding threads' aliasing barriers (Parallel); the queue's are the scope's (OrderAliases). none while no
      // reserved buffer's tile was mapped (SparseTilesMapped) and no two buffers over the application's memory were
      // alive (ImportedAliases)
      if constexpr (Metal4)
        if (device_->SparseTilesMapped() || device_->ImportedAliases())
          cmdbuf.orderAliases(true);
      break;
    default:
      break;
    }
    return true;
  }

  // the sample of a pass's timestamps in the command buffer's samples: the slot its encoder's end writes, which the
  // completion thread gives its queries
  void
  Sample(InflightCommandBuffer &inflight, const EncoderData *pass, WMTSampleBufferAttachmentInfo &attachment) {
    if (!inflight.samples && !(inflight.samples = device_->timestamp_samples.Take(device_->GetMTLDevice(), true, Metal4))) {
      ERR("EndQuery: Metal has no counter sample buffer for a timestamp");
      return;
    }
    // the profile's sample of the pass's end is the queries' too
    if (!attachment.sample_buffer)
      attachment = {inflight.samples, ~0ull /* MTLCounterDontSample */, inflight.sampled.size()};
    auto &[slot, taken] = inflight.sampled.emplace_back();
    slot = attachment.end_of_encoder_sample_index;
    for (auto stamp = pass->stamps; stamp; stamp = stamp->next)
      taken.push_back({stamp->heap, stamp->query});
  }

  // a resolve into a readback buffer, of the queries as the command buffer's samples so far leave them
  static void
  ReadBack(InflightCommandBuffer &inflight, const ResolveTimestampsData *data) {
    inflight.resolves.push_back({data->heap, data->start, data->count, data->readback,
                                 static_cast<char *>(data->memory) + data->dst_offset, inflight.sampled.size()});
  }

  // what EncodeParallel did with a run: a run it declines is the queue's thread's to encode
  enum class Parts { Encoded, Declined, Lost };

  // encodes passes on the encoding threads, in parts of about the same cost: the first part follows what the scope's
  // command buffer has, and the scope ends with the last part's
  Parts
  EncodeParallel(
      CommittingScope &scope, std::span<const ParallelPass> passes, const RecordedLists &recorded,
      std::span<const ListJoin> joins, uint64_t commands, WMT::Buffer sparse_mappings
  ) {
    auto keeps = [&](const ParallelPass &pass) {
      return pass.list < joins.size() && joins[pass.list].last == pass.data;
    };
    auto parts = unsigned(std::min<uint64_t>({EncodeThreads(), commands / std::max<uint64_t>(kChunkCommands, 1), passes.size()}));
    // where each part begins, and the end: not inside a render pass that goes on in the next list's first, and none of
    // less than a thread is given, as beside one pass with nearly all the run's commands
    std::vector<size_t> bounds{0};
    uint64_t sum = 0, begun = 0;
    bool going = false;
    for (size_t i = 0; i + 1 < passes.size() && bounds.size() < parts; i++) {
      if (passes[i].data->type == EncoderType::Render)
        going = keeps(passes[i]);
      sum += Commands(passes[i].data);
      if (sum * parts >= commands * bounds.size() && !going && sum - begun >= kChunkCommands &&
          commands - sum >= kChunkCommands) {
        bounds.push_back(i + 1);
        begun = sum;
      }
    }
    if (bounds.size() == 1)
      return Parts::Declined;
    bounds.push_back(passes.size());
    parts = bounds.size() - 1;
    if (encode_threads_.size() + 1 < parts) {
      std::lock_guard<mullion::mutex> lock(encode_mutex_);
      while (encode_threads_.size() + 1 < parts)
        encode_threads_.emplace_back([this] { EncodeWorker(); });
    }
    // each later part's samples and resolves, which become the slot's with its command buffer. a part with
    // timestamps samples into a buffer of its own, taken without waiting: the parts hold theirs until all are encoded,
    // so one that waited could wait for another's. where none is free the queue's thread encodes the run, waiting for
    // one as it does alone
    std::vector<InflightCommandBuffer> own(parts);
    for (unsigned k = 0; k < parts; k++) {
      auto &samples = (k ? own[k] : *scope.inflight).samples;
      if (!samples &&
          std::any_of(
              passes.begin() + bounds[k], passes.begin() + bounds[k + 1], [](auto &pass) { return pass.data->stamps; }
          ) &&
          !(samples = device_->timestamp_samples.Take(device_->GetMTLDevice(), false, Metal4))) {
        for (auto &part : own)
          if (part.samples)
            device_->timestamp_samples.Return(std::move(part.samples));
        return Parts::Declined;
      }
    }
    // the passes' waits and updates are the queue's, in their order
    std::vector<PassSync> syncs;
    syncs.reserve(passes.size());
    going = false;
    for (size_t i = 0; i < passes.size(); i++) {
      auto pass = passes[i].data;
      if (auto &list = recorded[passes[i].list]; list.boundary && list.entry == pass)
        order_next_ = true;
      bool joins = going && pass->type != EncoderType::Null;
      syncs.push_back(joins || pass->type == EncoderType::ResolveTimestamps ? PassSync{} : NextSync(pass));
      if (pass->type == EncoderType::Render)
        going = keeps(passes[i]);
    }
    std::vector<WMT::Reference<MetalCommandBuffer>> buffers(parts);
    buffers[0] = scope.inflight->cmdbuf;
    // whether each part begins after an aliasing barrier that no encoder has taken yet: one a part ends with is the
    // next part's, as OrderAliases carries it to the next command buffer. the last's is the queue's after them
    std::vector<bool> carried(parts + 1);
    carried[0] = order_aliases_;
    const bool mapped = device_->SparseTilesMapped() || device_->ImportedAliases();
    for (unsigned k = 0; k < parts; k++) {
      carried[k + 1] = carried[k];
      for (auto i = bounds[k]; i < bounds[k + 1]; i++)
        if (passes[i].data->type == EncoderType::Settle)
          carried[k + 1] = carried[k + 1] || mapped;
        else if (passes[i].data->type != EncoderType::Null && passes[i].data->type != EncoderType::ResolveTimestamps)
          carried[k + 1] = false;
    }
    // a part's command buffer is the slot's after the one before, which commits it next
    for (unsigned k = 1; k < parts; k++) {
      if constexpr (Metal4) {
        buffers[k] = NewCommandBuffer(inflight_cmdbuf_seq_.load(std::memory_order_relaxed) + k);
        // each part's encoders run apart from the first part's, so each orders aliased memory itself
        if ((order_aliases_ || carried[k]) && buffers[k])
          buffers[k].orderAliases();
      } else {
        buffers[k] = queue_.commandBuffer();
      }
      if (!buffers[k]) {
        device_->LoseDevice();
        return Parts::Lost;
      }
    }
    // the parts the encoding threads have yet to finish, under the lock
    unsigned left = parts - 1;
    std::atomic<bool> lost = false;
    // the application's events open on each part's command buffer: the first part's are the slot's, and each later
    // part's become the slot's with its command buffer
    std::vector<diag::DebugGroups> groups(parts);
    auto part = [&](unsigned k) {
      auto &inflight = k ? own[k] : *scope.inflight;
      OpenPass render;
      auto &open = k ? groups[k] : scope.inflight->groups;
      for (auto i = bounds[k]; i < bounds[k + 1] && !lost; i++) {
        auto [pass, list] = passes[i];
        if (diag::events && !render.encoder.handle)
          open.Enter(buffers[k], queue_events_ + (pass->event_path ? pass->event_path : ""));
        auto following = list < joins.size() ? joins.subspan(list) : std::span<const ListJoin>{};
        WMTSampleBufferAttachmentInfo attachment{};
        if (pass->stamps)
          Sample(inflight, pass, attachment);
        if (pass->type == EncoderType::ResolveTimestamps)
          ReadBack(inflight, static_cast<const ResolveTimestampsData *>(pass));
        else if (!EncodePass(
                     buffers[k], pass, attachment, sparse_mappings, inflight, nullptr, syncs[i], render, following
                 ))
          lost = true;
      }
    };
    {
      std::lock_guard<mullion::mutex> lock(encode_mutex_);
      for (unsigned k = 1; k < parts; k++)
        encode_jobs_.emplace_back([&, k] {
          {
            // the encoders this thread makes are released with the pool, before the queue's thread hears of it
            auto pool = WMT::MakeAutoreleasePool();
            part(k);
          }
          std::lock_guard<mullion::mutex> lock(encode_mutex_);
          if (!--left)
            encoded_.notify_all();
        });
      encode_changed_.notify_all();
    }
    part(0);
    {
      std::unique_lock<mullion::mutex> lock(encode_mutex_);
      encoded_.wait(lock, [&] { return !left; });
    }
    for (unsigned k = 0; k < parts; k++) {
      for (auto i = bounds[k]; i < bounds[k + 1]; i++)
        scope.inflight->encoders[size_t(passes[i].data->type)]++;
      order_aliases_ = carried[k + 1];
      if (sparse_mappings)
        scope.inflight->sparse_mappings = sparse_mappings;
      if (k + 1 < parts) {
        scope.End();
        scope.Start(std::move(buffers[k + 1]));
        scope.inflight->groups = std::move(groups[k + 1]);
        scope.inflight->samples = std::move(own[k + 1].samples);
        scope.inflight->sampled = std::move(own[k + 1].sampled);
        scope.inflight->resolves = std::move(own[k + 1].resolves);
      }
    }
    return lost ? Parts::Lost : Parts::Encoded;
  }

  // the build that gives back the structure serialized at `Source` (CopyRaytracingAccelerationStructure,
  // DESERIALIZE): a serialized structure is its inputs. `read` gives GPU memory
  template <typename Read>
  bool
  Deserialized(
      D3D12_GPU_VIRTUAL_ADDRESS Source, D3D12_GPU_VIRTUAL_ADDRESS Destination, Read &&read,
      D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &desc, std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> &geometries,
      std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances
  ) {
    D3D12_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER header;
    auto header_bytes = read(Source, sizeof(header));
    if (header_bytes.empty())
      return false;
    memcpy(&header, header_bytes.data(), sizeof(header));
    if (device_->CheckDriverMatchingIdentifier(
            D3D12_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE, &header.DriverMatchingIdentifier
        ) != D3D12_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE) {
      ERR("CopyRaytracingAccelerationStructure: nothing this device serialized is at the source address");
      return false;
    }
    SerializedInputs described;
    auto pointers = header.NumBottomLevelAccelerationStructurePointersAfterHeader;
    auto inputs = read(Source + SerializedInputsOffset(pointers), sizeof(described));
    if (inputs.empty())
      return false;
    memcpy(&described, inputs.data(), sizeof(described));
    bool top = described.type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    auto bytes = read(Source, SerializedLayout(top, described.count, described.size).data);
    if (bytes.empty())
      return false;
    desc = {Destination};
    DeserializedInputs(described, bytes.data(), Source, desc.Inputs, geometries, instances);
    return true;
  }

  // a deserialized build gets its scratch from the recording like any other build
  HRESULT
  Place(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &desc, const std::vector<D3D12_RAYTRACING_INSTANCE_DESC> &instances) {
    if (instances.empty())
      return S_OK;
    D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_UPLOAD};
    auto size = instances.size() * sizeof(instances[0]);
    D3D12_RESOURCE_DESC of{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    auto hr = device_->CreateCommittedResource(
        &props, D3D12_HEAP_FLAG_NONE, &of, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&own_instances_)
    );
    if (FAILED(hr))
      return hr;
    void *mapped;
    hr = own_instances_->Map(0, nullptr, &mapped);
    if (FAILED(hr))
      return hr;
    memcpy(mapped, instances.data(), size);
    desc.Inputs.InstanceDescs = own_instances_->GetGPUVirtualAddress();
    return S_OK;
  }

  // a marker is an instant, which no pass is named by
  void STDMETHODCALLTYPE SetMarker(UINT metadata, const void *data, UINT size) {};

  // the queue's events hold the lists executed in them: the queue's thread keeps their path, in order with the lists
  void STDMETHODCALLTYPE
  BeginEvent(UINT metadata, const void *data, UINT size) {
    if (diag::events)
      Hold([this, name = diag::EventName(metadata, data, size)] { diag::PushEvent(queue_events_, name); }, true);
  };

  void STDMETHODCALLTYPE
  EndEvent() {
    if (diag::events)
      Hold([this] { diag::PopEvent(queue_events_); }, true);
  };

  // the first Signal of `fence` to reach `value`, if a Wait of `device` can wait for it on the GPU: committed, and of
  // the same device. under the fence's following_mutex
  static const MTLD3D12Fence::Following *
  FirstReaching(MTLD3D12Fence *fence, uint64_t value, const void *device) {
    auto &followed = fence->following;
    auto first = std::find_if(followed.begin(), followed.end(), [&](auto &signal) { return signal.value >= value; });
    return first != followed.end() && first->committed && !first->cpu && first->device == device ? &*first : nullptr;
  }

  // a Signal's command buffer `seq` of `event` is committed: a Wait for a value it is the first to reach waits for it
  // on the GPU from now on, and one that came first opens its gate behind such a wait (MTLD3D12Fence::Opener). it may
  // run on another thread as the queue goes, so it has what it needs of the queue's, and `queue` only names it
  static void
  Follow(
      const void *queue, const void *device, const WMT::Reference<WMT::SharedEvent> &event, MTLD3D12Fence *fence,
      uint64_t Value, uint64_t seq
  ) {
    std::vector<std::pair<MTLD3D12Fence::Opener, MTLD3D12Fence::Following>> due;
    {
      std::lock_guard<mullion::mutex> lock(fence->following_mutex);
      // gone when the CPU has seen it reached, or the fence was signaled from the CPU since
      auto signal = std::find_if(fence->following.begin(), fence->following.end(), [&](auto &signal) {
        return signal.seq == seq && signal.value == Value && signal.event.handle == event.handle;
      });
      if (signal == fence->following.end())
        return;
      signal->committed = true;
      std::erase_if(fence->openers, [&](auto &opener) {
        if (!*opener.closed)
          return true;
        auto first = FirstReaching(fence, opener.value, opener.device);
        if (!first)
          return false;
        due.emplace_back(std::move(opener), *first);
        return true;
      });
    }
    if (!due.empty() && Logger::logLevel() == LogLevel::Trace)
      TRACE(GetTickCount64(), " ms, queue ", queue, ": Signal of fence ", fence, " to ", Value, " opens ", due.size(),
            " gates on the GPU");
    for (auto &[opener, first] : due)
      opener.open(first);
  }

  // patched by overlays, as ExecuteCommandLists is
  MULLION_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE
  Signal(ID3D12Fence *pFence, UINT64 Value) {
    // from the CPU, once the work before has completed and what it left for the CPU is done
    auto work = [this, fence = Com<MTLD3D12Fence, false>(static_cast<MTLD3D12Fence *>(pFence)), Value,
                 targets = device_->TargetVersion()] {
      // a Signal can hand a wrapped target to D3D11On12 before any list uses it
      if ((waited_ || targets > targets_ready_.load(std::memory_order_relaxed)) &&
          !StartCommitting().PrepareTargets(targets))
        return;
      // after a submission another thread is in the middle of
      std::lock_guard<mullion::mutex> lock(mutex_commit_);
      if (ends_since_signal_)
        ends_between_signals_ = std::exchange(ends_since_signal_, 0);
      // the Signal takes its place among the fence's in the queue's order, and a GPU wait for it waits until its
      // buffer is committed: one for a buffer behind a closed gate could outlast Metal's patience
      const auto seq = inflight_cmdbuf_seq_ - 1;
      if constexpr (Metal4) {
        std::lock_guard<mullion::mutex> lock(fence->following_mutex);
        auto &followed = fence->following;
        auto at = std::find_if(followed.begin(), followed.end(), [&](auto &signal) { return signal.value > Value; });
        followed.insert(
            at, {Value, device_, completion_->event, seq, false, readback_seq_ > retired_->value.load(), retired_}
        );
        // a Wait for a value the oldest reached waits on the CPU: a later Signal is no GPU wait for it
        while (followed.size() > MTLD3D12Fence::kFollowed) {
          std::erase_if(fence->openers, [&](auto &opener) { return opener.value <= followed.front().value; });
          followed.pop_front();
        }
      }
      // before a Wait for it opens, whose queue retires behind this
      retired_->Expect(seq, [=, this] {
        Trace("fence ", fence.ptr(), " reaches ", Value);
        FLIGHT_HEAVY(Sync, "fence %p reaches %llu", fence.ptr(), Value);
        fence->Signaled(Value);
        // a Wait after a later Signal has set the fence back waits for the next to its value, not for this one again.
        // not before the value is there: a Wait in between would follow a later Signal
        if constexpr (Metal4) {
          std::lock_guard<mullion::mutex> lock(fence->following_mutex);
          std::erase_if(fence->following, [&](auto &signal) {
            return signal.seq == seq && signal.value == Value && signal.event.handle == completion_->event.handle;
          });
        }
      });
      if constexpr (Metal4)
        gate_->After([queue = this, device = device_, completion = completion_, fence, Value, seq] {
          completion->Signal(seq);
          Follow(queue, device, completion->event, fence.ptr(), Value, seq);
        });
    };
    Trace("Signal of fence ", pFence, " to ", Value);
    FLIGHT_HEAVY(Sync, "queue %p: Signal of fence %p to %llu", this, pFence, Value);
    if (!Hold(work))
      work();
    return S_OK;
  };

private:
  std::shared_ptr<Gate>
  WaitGate(MTLD3D12Fence *fence, uint64_t value) {
    // a wait stays satisfied even if another thread rewinds the fence
    if (value <= fence->completion->value.load())
      return {};

    auto gate = std::make_shared<Gate>();
    gate->device = device_;
    gate->closed = true;
    // a value a Signal of this device's is the first to reach, after work it has committed, is waited for on the GPU:
    // what the queue commits from here on waits for the Signal's command buffer, which can only take as long as its
    // work. a value no such Signal has given yet closes the gate, which that Signal opens the same way once it is
    // committed (Follow), or the CPU once it sees the value
    if constexpr (Metal4) {
      auto open = [gate, queue = queue_](const MTLD3D12Fence::Following &first) mutable {
        gate->OpenOnGPU(first, [&](auto &signal, uint64_t number) { queue.waitForEvent(signal, number); });
      };
      std::unique_lock<mullion::mutex> lock(fence->following_mutex);
      if (fence->completion->value < value) {
        if (auto found = FirstReaching(fence, value, device_)) {
          auto first = *found;
          lock.unlock();
          open(first);
        } else {
          std::erase_if(fence->openers, [](auto &opener) { return !*opener.closed; });
          fence->openers.push_back({value, device_, std::shared_ptr<std::atomic<bool>>(gate, &gate->closed), open});
        }
      }
    }
    if (gate->closed)
      fence->completion->Expect(value, [gate] { gate->Open(); });
    return gate;
  }

public:
  HRESULT STDMETHODCALLTYPE
  Wait(ID3D12Fence *pFence, UINT64 Value) {
    auto gate = WaitGate(static_cast<MTLD3D12Fence *>(pFence), Value);
    bool closed = gate && gate->closed;
    bool waits = gate && gate->Waits();
    Trace("Wait for fence ", pFence, " at ", Value,
          closed ? ", which holds the queue" : waits ? ", which waits on the GPU" : ", which it has had");
    FLIGHT_HEAVY(Sync, "queue %p: Wait for fence %p at %llu, holding %llu", this, pFence, Value, uint64_t(closed));
    // MULLION_TRACE_SYNC: only the Waits that hold the queue's work back, which a hang waits on; heavy has every one
    if (closed && !trace_sync_)
      TRACE_IN(Sync, "queue ", this, ": Wait for fence ", pFence, " at ", Value, " holds the queue's work");
    if (!waits)
      return S_OK;

    auto work = [this, gate = std::move(gate)] {
      wait_while(gate_->closed, true);
      {
        // after a submission another thread is in the middle of
        std::scoped_lock lock(mutex_commit_, held_mutex_);
        if (held_stop_)
          return;
        if constexpr (Metal4)
          gate->Install([this](auto &signal, uint64_t number) { queue_.waitForEvent(signal, number); });
        if (waited_)
          gate->before = std::move(gate_);
        gate_ = gate;
        waited_ = true;
        held_changed_.notify_all();
      }
    };
    Hold(std::move(work), true);
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetTimestampFrequency(UINT64 *pFrequency) {
    if (!pFrequency)
      return FAIL(E_INVALIDARG);
    *pFrequency = timestamp_frequency_;
    return S_OK;
  };

  // the GPU timestamp paired with the performance counter halfway through taking it
  HRESULT STDMETHODCALLTYPE
  GetClockCalibration(UINT64 *gpu_timestamp, UINT64 *cpu_timestamp) {
    if (!gpu_timestamp || !cpu_timestamp)
      return FAIL(E_INVALIDARG);
    LARGE_INTEGER before, after;
    uint64_t metal_cpu;
    QueryPerformanceCounter(&before);
    device_->GetMTLDevice().sampleTimestamps(metal_cpu, *gpu_timestamp);
    *gpu_timestamp = Rescale(*gpu_timestamp, timestamp_frequency_, kGPUTimestampFrequency);
    QueryPerformanceCounter(&after);
    *cpu_timestamp = before.QuadPart + (after.QuadPart - before.QuadPart) / 2;
    return S_OK;
  };

  D3D12_COMMAND_QUEUE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_COMMAND_QUEUE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  HRESULT STDMETHODCALLTYPE
  CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
  ) {
    if (desc_.Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (hWnd == GetDesktopWindow())
      return FAIL(E_ACCESSDENIED);
    return mullion::CreateSwapChain(pFactory, device_, this, hWnd, pDesc, pFullscreenDesc, ppSwapChain);
  }

  // the presents the queue holds back keep their swap chains: they are run first, unless the queue waits for a fence,
  // which only the application ends
  void STDMETHODCALLTYPE
  ReleasedSwapChains() override {
    std::unique_lock<mullion::mutex> lock(held_mutex_);
    held_changed_.wait(lock, [&] { return held_.empty() || gate_->closed; });
  }

  HRESULT
  Present(
      IUnknown *swapchain, Presenter *presenter, ID3D12Resource *backbuffer, TextureViewKey view,
      FrameLatency *latency, double after, uint64_t id, uint64_t number, ID3D12Resource *previous,
      std::vector<PresentCopy> copies, SpatialScaler *scaler, WMT::Texture upscaled, bool occluded, UINT flags,
      AsyncPresenter *async_presenter
  ) override {
    if (device_->NamesPasses()) {
      std::chrono::steady_clock::time_point unset;
      device_->first_present.compare_exchange_strong(unset, std::chrono::steady_clock::now());
    }
    auto state = presenter->synchronizeLayerProperties(number + 1);
    state.layer_props.display_sync_enabled = after > 0;
    const bool defer = flags & DXGI_PRESENT_DO_NOT_WAIT;
    if ((defer || Holding()) &&
        Hold([this, swapchain = Com(swapchain), presenter, backbuffer = Com(backbuffer), view, latency, after,
              id, number, state, previous = Com(previous), copies, scaler = Rc(scaler),
              upscaled = WMT::Reference<WMT::Texture>(upscaled), occluded, async_presenter = Rc(async_presenter)] {
          if (FAILED(Commit(
                  presenter, backbuffer.ptr(), view, state, latency, after, id, number, previous.ptr(), copies,
                  scaler.ptr(), upscaled, occluded, async_presenter.ptr()
              )))
            latency->release();
        }, defer))
      return S_OK;
    return Commit(
        presenter, backbuffer, view, state, latency, after, id, number, previous, copies, scaler, upscaled,
        occluded, async_presenter
    );
  }

  void
  DumpFrame(ID3D12Resource *backbuffer, InflightCommandBuffer &inflight, uint64_t id, uint64_t number) {
    static const auto range = [] {
      std::array<uint64_t, 2> range{};
      auto begin = dump_frames.data(), end = begin + dump_frames.size();
      auto first = std::from_chars(begin, end, range[0]);
      if (first.ec == std::errc() && first.ptr != end && *first.ptr == ':') {
        auto count = std::from_chars(first.ptr + 1, end, range[1]);
        if (count.ec == std::errc() && count.ptr == end)
          return range;
      }
      ERR("D3D12 frame range invalid: expected first:count");
      return std::array<uint64_t, 2>{};
    }();
    if (number < range[0] || number - range[0] >= range[1])
      return;
    static const auto directory = [] {
      auto path = env::getEnvVar("MULLION_LOG_PATH");
      if (path.empty() || path == "none") {
        WARN("D3D12 frame directory missing: MULLION_LOG_PATH must name a directory");
        return std::string();
      }
      return path + (path.back() == '/' ? "" : "/");
    }();
    if (directory.empty())
      return;
    D3D12_RESOURCE_DESC desc;
    backbuffer->GetDesc(&desc);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 row, size;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, &row, &size);
    std::ostringstream name;
    name << directory << env::getExeBaseName() << "_swap_" << GetCurrentProcessId() << "_" << id << "_"
         << std::setfill('0') << std::setw(std::numeric_limits<uint64_t>::digits10 + 1) << number << ".frame";
    auto path = name.str();
    WMTBufferInfo info{.length = size, .options = WMTResourceStorageModeShared};
    info.memory.set(nullptr);
    WMT::Reference<WMT::Buffer> buffer = device_->GetMTLDevice().newBuffer(info);
    if (!buffer) {
      ERR("D3D12 frame failed: ", path, ": readback allocation failed");
      return;
    }
    auto resource = static_cast<MTLD3D12Resource *>(backbuffer);
    auto &view = resource->texture->view(resource->texture->fullView);
    wmtcmd_blit_copy_from_texture_to_buffer copy{.type = WMTBlitCommandCopyFromTextureToBuffer};
    copy.src = view.texture.handle;
    copy.size = {uint32_t(desc.Width), desc.Height, 1};
    copy.dst = buffer.handle;
    copy.bytes_per_row = footprint.Footprint.RowPitch;
    if (diag::trace_encoders)
      inflight.physical[WMTMetal4Blit]++;
    auto blit = inflight.cmdbuf.blitCommandEncoder();
    WaitAll([&](WMT::Fence fence) { blit.waitForFence(fence); });
    blit.encodeCommands((const wmtcmd_blit_nop *)&copy);
    if constexpr (!Metal4)
      blit.updateFence(fence_);
    blit.endEncoding();
    inflight.completed = [present = std::move(inflight.completed), buffer, pixels = info.memory.get(),
                          cmdbuf = inflight.cmdbuf, desc, footprint, row, number, path]() mutable {
      if (present)
        present();
      // Metal 4's completion comes when the GPU is done, before the status does (SettleFeedback): only an error fails
      if (cmdbuf.status() == WMTCommandBufferStatusError) {
        ERR("D3D12 frame failed: ", path, ": GPU work failed");
        return;
      }
      std::ofstream file(str::topath(path.c_str()).c_str(), std::ios::binary);
      file << "mullion frame " << number << ' ' << desc.Width << ' ' << desc.Height << ' ' << uint32_t(desc.Format)
           << ' ' << row << '\n';
      for (UINT y = 0; y < desc.Height && file; y++)
        file.write((const char *)pixels + uint64_t(y) * footprint.Footprint.RowPitch, row);
      file.close();
      if (!file)
        ERR("D3D12 frame failed: ", path, ": file could not be written");
      else
        Logger::info(str::format("D3D12 frame written: ", path));
    };
  }

  HRESULT
  Commit(
      Presenter *presenter, ID3D12Resource *backbuffer, TextureViewKey shown, const Presenter::PresentState &state,
      FrameLatency *latency, double after, uint64_t id, uint64_t number, ID3D12Resource *previous,
      const std::vector<PresentCopy> &copies, SpatialScaler *scaler, WMT::Texture upscaled, bool occluded,
      AsyncPresenter *async_presenter
  ) {
    Trace("Present");
    FLIGHT_HEAVY(Present, "queue %p: Present %llu", this, number);
    // Wait replaces the gate under both locks. take neither into a wait for a texture or a drawable.
    auto gate_closed = [this] {
      std::lock_guard lock(held_mutex_);
      return gate_->closed.load(std::memory_order_acquire);
    };
    bool try_async = async_presenter && dump_frames.empty() && !gate_closed() &&
                     async_presenter->isAsyncEligible(after, state, occluded);
    std::optional<AsyncPresenter::Slot> slot;
    if (try_async)
      slot = async_presenter->acquireSlot(state);

    WMT::Reference<WMT::MetalDrawable> acquired;
    auto acquire_drawable = [&] {
      if (async_presenter)
        async_presenter->syncBarrier();
      if (occluded || !presenter->hasLayer())
        return;
      auto pool = WMT::MakeAutoreleasePool();
      acquired = presenter->acquireDrawable(state);
    };
    if (!slot)
      acquire_drawable();

    std::unique_lock lock(mutex_commit_);
    if (slot && gate_->closed.load(std::memory_order_acquire)) {
      // a concurrent Wait won the lock. encodeCommands needs a drawable, and the gate could defer a slot's signal.
      async_presenter->abortSlot(*slot);
      slot.reset();
      lock.unlock();
      acquire_drawable();
      lock.lock();
    }
    auto scope = CommittingScope(this, std::move(lock));
    auto &cmdbuf = scope.inflight->cmdbuf;
    if constexpr (Metal4)
      if (!cmdbuf) {
        if (slot)
          async_presenter->abortSlot(*slot);
        return device_->RemovedReason();
      }
    if (profile_)
      diag::Frame(device_->GetMTLDevice(), profile_->id, inflight_cmdbuf_seq_.load());

    auto g = reinterpret_cast<MTLD3D12Resource *>(backbuffer);
    auto &view = g->texture->view(g->texture->fullView);
    if (!copies.empty()) {
      auto p = reinterpret_cast<MTLD3D12Resource *>(previous);
      auto blit = cmdbuf.blitCommandEncoder();
      WaitAll([&](WMT::Fence fence) { blit.waitForFence(fence); });
      for (auto [to, from] : copies)
        for (uint32_t eye = 0; eye < g->texture->arrayLength(); eye++) {
          wmtcmd_blit_copy_from_texture_to_texture copy{.type = WMTBlitCommandCopyFromTextureToTexture};
          copy.src = p->texture->view(p->texture->fullView).texture.handle;
          copy.src_slice = eye;
          copy.src_origin = {uint32_t(to.left + from.x), uint32_t(to.top + from.y), 0};
          copy.src_size = {uint32_t(to.right - to.left), uint32_t(to.bottom - to.top), 1};
          copy.dst = view.texture.handle;
          copy.dst_slice = eye;
          copy.dst_origin = {uint32_t(to.left), uint32_t(to.top), 0};
          blit.encodeCommands((const wmtcmd_blit_nop *)&copy);
        }
      if constexpr (Metal4) {
        blit.endSegment();
      } else {
        blit.updateFence(fence_);
        blit.endEncoding();
      }
    }

    // no presentation passes while the window is occluded, or when the layer's drawable timed out
    if (!occluded && (slot || !presenter->hasLayer() || acquired))
      EncodePresent(scope, presenter, g->texture->view(shown).texture, state, after, scaler, upscaled, acquired, slot);
    if constexpr (!Metal4)
      if (slot)
        cmdbuf.encodeSignalEvent(async_presenter->readyEvent(), slot->ready_serial);
    if (!dump_frames.empty()) {
      DumpFrame(backbuffer, *scope.inflight, id, number);
      scope.inflight->settles = true;
    }
    scope.inflight->latency = latency;
    // the work after this present is frame number + 1
    capture_.frame(device_->GetMTLDevice(), number + 1);

    if (slot) {
      // the gate is open. End commits the write and keeps the lock through the queue signal on Metal 4.
      // Metal 4 can report WMTCommandBufferStatusError (5) before submission if commit options allocation fails.
      auto ended = scope.End();
      const auto status = ended.status();
      if (status >= WMTCommandBufferStatusCommitted && status <= WMTCommandBufferStatusCompleted) {
        if constexpr (Metal4)
          queue_.signalEvent(async_presenter->readyEvent(), slot->ready_serial);
        async_presenter->publishSlot(*slot);
      } else {
        async_presenter->abortSlot(*slot);
      }
    }
    return S_OK;
  }

  void
  EncodePresent(
      CommittingScope &scope, Presenter *presenter, WMT::Texture source, const Presenter::PresentState &state,
      double after, SpatialScaler *scaler, WMT::Texture upscaled, WMT::MetalDrawable acquired,
      const std::optional<AsyncPresenter::Slot> &slot
  ) {
    auto &cmdbuf = scope.inflight->cmdbuf;
    // MetalFX: the shown view, upscaled after all the work before it, and presented from `upscaled` once the scaler
    // is done (as the D3D11 swap chain does)
    if (scaler && upscaled) {
      auto begin = cmdbuf.blitCommandEncoder();
      WaitAll([&](WMT::Fence fence) { begin.waitForFence(fence); });
      begin.updateFence(scaler->fence());
      begin.endEncoding();
      cmdbuf.encodeSpatialScale(scaler->scaler(), source, upscaled, scaler->fence());
      source = upscaled;
    }

    unsigned present_encoders = 0;
    auto wait_fences = [&](auto encoder) {
      WaitAll([&](WMT::Fence fence) { encoder.waitForFence(fence, WMTRenderStageFragment); });
      if (scaler && upscaled)
        encoder.waitForFence(scaler->fence(), WMTRenderStageFragment);
    };
    auto update_fences = [&](auto encoder) { encoder.updateFence(fence_, WMTRenderStageFragment); };
    if (slot) {
      presenter->encodeCommandsToTarget(
          MetalCommandBuffer(cmdbuf), source, state, wait_fences, update_fences, inflight_cmdbuf_seq_.load(),
          diag::trace_encoders ? &present_encoders : nullptr, slot->texture
      );
    } else {
      auto drawable = presenter->encodeCommands(
          MetalCommandBuffer(cmdbuf), source, state, wait_fences, update_fences, inflight_cmdbuf_seq_.load(),
          diag::trace_encoders ? &present_encoders : nullptr, acquired
      );
      if (!drawable)
        scope.inflight->completed = [presenter = Rc(presenter), after] { presenter->drawToWindow(after); };
      else if (after > 0)
        cmdbuf.presentDrawableAfterMinimumDuration(drawable, after);
      else
        cmdbuf.presentDrawable(drawable);
    }
    if (diag::trace_encoders && present_encoders) {
      scope.inflight->physical[WMTMetal4Render]++;
      scope.inflight->physical[WMTMetal4Blit] += present_encoders - 1;
    }

    // a swap chain makes a new scaler when its layer's size changes (FollowLayerSize): the one this frame upscales
    // with, and its texture, last until the GPU is done with them
    if (scaler && upscaled)
      scope.inflight->completed = [then = std::move(scope.inflight->completed), scaler = Rc(scaler),
                                   upscaled = WMT::Reference<WMT::Texture>(upscaled)] {
        if (then)
          then();
      };
  }
};

void
AgeCommandQueuePools(MTLD3D12Device *device, bool drain) {
  using Queue = MTLD3D12CommandQueueImpl<true>;
  std::lock_guard lock(Queue::queues_mutex_);
  for (auto queue : Queue::queues_)
    if (queue->device_ == device)
      MTL4CommandQueue_agePools(queue->queue_, drain);
}

void
SettleCommandQueueFeedback(MTLD3D12Device *pDevice) {
  MTLD3D12CommandQueueImpl<true>::SettleAll(pDevice);
  MTLD3D12CommandQueueImpl<false>::SettleAll(pDevice);
}

void
OutlastCommandQueues(MTLD3D12Device *pDevice, const std::shared_ptr<void> &kept) {
  MTLD3D12CommandQueueImpl<true>::OutlastAll(pDevice, kept);
  MTLD3D12CommandQueueImpl<false>::OutlastAll(pDevice, kept);
}

HRESULT
CreateCommandQueue(MTLD3D12Device *pDevice, const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue) {
  auto create = [&]<bool Metal4>() -> HRESULT {
    auto command_queue = Com(new MTLD3D12CommandQueueImpl<Metal4>(pDevice));
    HRESULT hr = command_queue->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    return command_queue->QueryInterface(riid, ppCommandQueue);
  };
  return pDevice->UsesMetal4() ? create.template operator()<true>() : create.template operator()<false>();
};

} // namespace mullion
