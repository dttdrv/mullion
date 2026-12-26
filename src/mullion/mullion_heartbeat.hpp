#pragma once
#include "Metal.hpp"
#include "thread.hpp"
#include <vector>
#include <cstdint>
#include <functional>

namespace mullion {

// streaming threads queue additions without waiting for the kernel to wire the last batch.
// the owner holds mutex across apply and commit, including any associated tile set.
class ResidencyChanges {
  mullion::mutex pending_mutex_;
  std::vector<WMT::Reference<WMT::Allocation>> pending_, applying_;
  bool removed_ = false;

public:
  mullion::mutex mutex;
  WMT::Reference<WMT::ResidencySet> set;

  void Add(WMT::Allocation allocation);
  void Remove(WMT::Allocation allocation);
  void Apply();
  // an allocation retry calls Commit alone to release memory without wiring any additions
  bool Commit();
};

namespace heartbeat {

// macOS unwires a process's GPU memory a while after its GPU goes idle, and the next submission waits for all of it
// to be wired again: on an M6 (macOS 27.3) a frame after 10 s with 8 GiB resident took 135 ms to complete instead of
// 3 (tools/metal-bench/residency_idle.swift; llama.cpp found the same, ggml-org/llama.cpp#17766). A game that pauses,
// loads or loses focus stutters on its first frames after. While no queue has submitted work for a second, each
// watched set is asked to stay resident (MTLResidencySet's requestResidency) about once a second, for up to three
// minutes, after which macOS may take the memory of a game left in the background.

// keep_resident commits its residency set and, if `resident`, requests its residency, under the lock its owner
// changes it with; it runs on the heartbeat's thread. `resident` is false while macOS is short of memory
// (memory::Governing): the set's changes are committed, and its memory is left for macOS to take. The id is for Forget
uint64_t Watch(std::function<void(bool resident)> keep_resident);

// no more calls of the set's keep_resident after this returns
void Forget(uint64_t id);

// the residency set of D3D11, and so of D3D9 and D3D10: from the first call of KeepAllocations it holds each allocation
// that has a Kept. The command buffers of a device within its memory budget use it, and the heartbeat asks for it to
// stay resident while the GPU idles
void KeepAllocations(WMT::Device device);

// an allocation's place in that set, for as long as this lives; none if the heartbeat is off or no device asked for
// KeepAllocations. The allocation must outlive it
class Kept {
  WMT::Allocation allocation_{};

public:
  Kept() = default;
  Kept(const Kept &) = delete;
  Kept &operator=(const Kept &) = delete;
  ~Kept();

  void Keep(WMT::Allocation allocation);
  explicit operator bool() const { return bool(allocation_); }
};

// commits the set's changes and, if `idle`, asks for it to stay resident. none if there is no set
WMT::ResidencySet Settle(bool idle);

// whether a retry committed pending removals, leaving additions queued
bool CommitRemovals();

// a queue submitted work: the GPU is busy, and the heartbeat waits for the next idle second
void Submitted();

} // namespace heartbeat
} // namespace mullion
