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

namespace mullion::heartbeat {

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

// the set Keep fills, under its own lock: allocations are made and freed while a D3D12 device's lock is held, and
// that lock is taken under the state's. Keep only lists its additions, each allocation kept until Settle adds them:
// Settle holds `mutex` across the set's commit, a kernel call that makes new memory resident (about 1 ms for 64 MiB),
// which a thread making textures should not wait for. Release takes back an addition still listed, or takes the
// allocation out of the set at once
struct Kept {
  mullion::mutex mutex;
  WMT::Reference<WMT::ResidencySet> set;
  bool dirty = false;
  mullion::mutex changes_mutex;
  std::vector<WMT::Reference<WMT::Allocation>> additions;
  std::atomic<int64_t> count = 0;
  // the set is made, once, and never goes: Keep and Release need not take `mutex` to know it
  std::atomic<bool> ready = false;
};

// the additions Keep listed, under `mutex`
void
Apply(Kept &k) {
  std::vector<WMT::Reference<WMT::Allocation>> additions;
  {
    std::lock_guard lock(k.changes_mutex);
    additions.swap(k.additions);
  }
  if (additions.empty())
    return;
  std::vector<WMT::Allocation> run(additions.begin(), additions.end());
  k.set.addAllocations(run.data(), run.size());
  k.dirty = true;
}

Kept &
kept_set() {
  static Kept *instance = new Kept;
  return *instance;
}

// commits the kept set's changes, so allocations taken out of it are freed within a period
void
Settle(bool idle) {
  auto &k = kept_set();
  std::lock_guard lock(k.mutex);
  if (!k.set)
    return;
  Apply(k);
  if (std::exchange(k.dirty, false))
    k.set.commit();
  if (idle && k.count)
    k.set.requestResidency();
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
  static const bool on = env::getEnvVar("MULLION_RESIDENCY_HEARTBEAT") != "0" && [] {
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
    // while macOS is short of memory (MULLION_PRESSURE_GOVERNOR), an idle game's memory is left for it to take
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
    std::lock_guard lock(k.mutex);
    if (k.set)
      return;
    WMT::Reference<WMT::Error> error;
    k.set = device.newResidencySet(0, error);
    if (!k.set) {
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
  std::lock_guard lock(k.changes_mutex);
  k.additions.emplace_back(allocation);
  k.count++;
  return true;
}

void
Release(WMT::Allocation allocation) {
  auto &k = kept_set();
  if (!k.ready)
    return;
  k.count--;
  // an addition still listed is taken back; otherwise the allocation leaves the set at once, so that nothing released
  // is kept until the next Settle
  {
    std::lock_guard lock(k.changes_mutex);
    auto listed = std::find_if(k.additions.begin(), k.additions.end(),
                               [&](auto &added) { return added.handle == allocation.handle; });
    if (listed != k.additions.end()) {
      k.additions.erase(listed);
      return;
    }
  }
  std::lock_guard lock(k.mutex);
  k.set.removeAllocations(&allocation, 1);
  k.dirty = true;
}

void
Submitted() {
  last_submission.store(clock::now().time_since_epoch().count(), std::memory_order_relaxed);
}

} // namespace mullion::heartbeat
