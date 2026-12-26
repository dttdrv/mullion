#include "mullion_heartbeat.hpp"
#include "mullion_memory.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <algorithm>
#include <map>
#include <vector>
#include <utility>

namespace mullion {

void
ResidencyChanges::Add(WMT::Allocation allocation) {
  WMT::Reference<WMT::Allocation> kept(allocation);
  std::lock_guard lock(pending_mutex_);
  pending_.push_back(std::move(kept));
}

void
ResidencyChanges::Remove(WMT::Allocation allocation) {
  {
    WMT::Reference<WMT::Allocation> cancelled;
    std::lock_guard lock(pending_mutex_);
    auto found = std::find_if(pending_.begin(), pending_.end(), [&](auto &added) { return added == allocation; });
    if (found != pending_.end()) {
      cancelled = std::move(*found);
      *found = std::move(pending_.back());
      pending_.pop_back();
      return;
    }
  }
  std::lock_guard lock(mutex);
  set.removeAllocations(&allocation, 1);
  removed_ = true;
}

void
ResidencyChanges::Apply() {
  assert(applying_.empty());
  {
    std::lock_guard lock(pending_mutex_);
    applying_.swap(pending_);
  }
  // the bridge reads an array of object handles. keep its owners through commit.
  using Held = WMT::Reference<WMT::Allocation>;
  static_assert(std::is_standard_layout_v<Held> && sizeof(Held) == sizeof(obj_handle_t));
  if (!applying_.empty())
    set.addAllocations(applying_.data(), applying_.size());
}

bool
ResidencyChanges::Commit() {
  if (!removed_ && applying_.empty())
    return false;
  set.commit();
  removed_ = false;
  applying_.clear();
  return true;
}

namespace heartbeat {

namespace {

using clock = std::chrono::steady_clock;

constexpr auto kIdle = std::chrono::seconds(1);       // how long without a submission counts as idle
constexpr auto kPeriod = std::chrono::seconds(1);     // how often an idle device's memory is asked to stay
constexpr auto kGiveUp = std::chrono::minutes(3);     // how long an idle game keeps its memory wired

std::atomic<int64_t> last_submission{0};

struct State {
  mullion::mutex mutex;
  mullion::condition_variable changed;
  std::map<uint64_t, std::function<void(bool)>> watched;
  uint64_t next = 0;
  bool running = false;
  mullion::thread thread;
};

// the set is made once. Keep and Release need not take its commit lock to know it exists.
struct Kept {
  ResidencyChanges residency;
  std::atomic<int64_t> count = 0;
  std::atomic<bool> ready = false;
};

Kept &
kept_set() {
  static Kept *instance = new Kept;
  return *instance;
}

// commits the kept set's changes, so allocations taken out of it are freed within a period
void
Settle(bool idle) {
  auto &k = kept_set();
  std::lock_guard lock(k.residency.mutex);
  if (!k.residency.set)
    return;
  k.residency.Apply();
  k.residency.Commit();
  if (idle && k.count)
    k.residency.set.requestResidency();
}

State &
state() {
  static State *instance = new State; // left for the process's end, as its thread may still run then
  return *instance;
}

void Beat();

// the thread runs this module's code, and a program may unload the DLL once its devices are gone (FreeLibrary), while
// the thread still runs: D3D11's set is watched for the process's life. from the first device on, the module stays
bool
enabled() {
  static const bool on = [] {
    HMODULE module;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&Beat), &module))
      return true;
    WARN("residency heartbeat: off, as its module cannot be kept loaded: ", GetLastError());
    return false;
  }();
  return on;
}

void
Beat() {
  env::setThreadName("mullion-residency-heartbeat");
  auto &s = state();
  std::unique_lock lock(s.mutex);
  bool kept = false;
  while (!s.watched.empty()) {
    s.changed.wait_for(lock, kPeriod, [&] { return s.watched.empty(); });
    if (s.watched.empty())
      break;
    auto idle = clock::now() - clock::time_point(clock::duration(last_submission.load(std::memory_order_relaxed)));
    // while macOS is short of memory (memory::Governing), an idle game's memory is left for it to take
    bool governed = idle >= kIdle && memory::Governing();
    Settle(idle >= kIdle && idle <= kGiveUp && !governed);
    if (governed && idle <= kGiveUp) {
      if (kept)
        TRACE_IN(Memory, "residency heartbeat: macOS is short of memory, an idle game's memory is left to it");
      kept = false;
      for (auto &[id, keep] : s.watched)
        keep(false);
      continue;
    }
    if (idle < kIdle || idle > kGiveUp) {
      if (kept && idle > kGiveUp)
        TRACE_IN(Memory, "residency heartbeat: idle for over 3 minutes, memory left to macOS");
      kept = false;
      continue;
    }
    if (!kept)
      TRACE_IN(Memory, "residency heartbeat: GPU idle, keeping ", s.watched.size(), " residency set(s) wired");
    kept = true;
    // under the state's lock, so Forget waits for a set's owner to be done with it
    for (auto &[id, keep] : s.watched)
      keep(true);
  }
  s.running = false;
}

} // namespace

uint64_t
Watch(std::function<void(bool)> keep_resident) {
  if (!enabled())
    return 0;
  auto &s = state();
  std::lock_guard lock(s.mutex);
  if (!last_submission.load(std::memory_order_relaxed))
    Submitted();
  uint64_t id = ++s.next;
  s.watched.emplace(id, std::move(keep_resident));
  if (!s.running) {
    s.running = true;
    if (s.thread.joinable())
      s.thread.join();
    s.thread = mullion::thread(Beat);
  }
  return id;
}

void
Forget(uint64_t id) {
  if (!id)
    return;
  auto &s = state();
  std::lock_guard lock(s.mutex);
  s.watched.erase(id);
  s.changed.notify_all();
}

void
KeepAllocations(WMT::Device device) {
  if (!enabled())
    return;
  auto &k = kept_set();
  {
    std::lock_guard lock(k.residency.mutex);
    if (k.residency.set)
      return;
    WMT::Reference<WMT::Error> error;
    k.residency.set = device.newResidencySet(0, error);
    if (!k.residency.set) {
      WARN("residency heartbeat: no residency set for D3D11 allocations");
      return;
    }
    k.ready = true;
  }
  // the thread runs while a set is watched; this one's work is done in Settle
  Watch([](bool) {});
}

bool
Keep(WMT::Allocation allocation, uint64_t bytes) {
  if (bytes < (1u << 20) || !allocation)
    return false;
  auto &k = kept_set();
  if (!k.ready)
    return false;
  k.residency.Add(allocation);
  k.count++;
  return true;
}

void
Release(WMT::Allocation allocation) {
  auto &k = kept_set();
  if (!k.ready)
    return;
  k.count--;
  k.residency.Remove(allocation);
}

bool
CommitRemovals() {
  if (!enabled())
    return false;
  auto &k = kept_set();
  std::lock_guard lock(k.residency.mutex);
  return k.residency.Commit();
}

void
Submitted() {
  last_submission.store(clock::now().time_since_epoch().count(), std::memory_order_relaxed);
}

} // namespace heartbeat
} // namespace mullion
