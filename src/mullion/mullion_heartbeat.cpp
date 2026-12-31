#include "mullion_heartbeat.hpp"
#include "mullion_memory.hpp"
#include "mullion_resident.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <utility>

namespace mullion::heartbeat {

namespace {

using clock = std::chrono::steady_clock;

constexpr auto kIdle = std::chrono::seconds(1);       // how long without a submission counts as idle
constexpr auto kGiveUp = std::chrono::minutes(3);     // how long an idle game keeps its memory wired

std::atomic<int64_t> last_submission{0};

struct State {
  mullion::mutex mutex;
  std::map<uint64_t, std::function<void(bool)>> watched;
  uint64_t next = 0;
  mullion::thread thread;
};

State &
state() {
  static State *instance = new State; // left for the process's end, as its thread may still run then
  return *instance;
}

void Beat();

// the thread runs this module's code, and a program may unload the DLL once its devices are gone (FreeLibrary), while
// the thread still runs: the residency set is watched for the process's life. from the first device on, the module stays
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
  bool kept = false;
  for (;;) {
    Sleep(1000);
    auto idle = clock::now() - clock::time_point(clock::duration(last_submission.load(std::memory_order_relaxed)));
    bool watching = idle >= kIdle && idle <= kGiveUp;
    bool keep = watching && !memory::Governing();
    if (watching) {
      // Forget waits for the owner's last call. free idle pools before committing their removals.
      std::lock_guard lock(s.mutex);
      for (auto &[id, idle_device] : s.watched)
        idle_device(keep);
    }
    if (keep)
      residency::Commit(true);
    else
      residency::CommitRemovals();
    if (keep && !kept)
      TRACE_IN(Memory, "residency heartbeat: GPU idle, keeping the residency set wired");
    else if (kept && watching && !keep)
      TRACE_IN(Memory, "residency heartbeat: macOS is short of memory, an idle game's memory is left to it");
    else if (kept && idle > kGiveUp)
      TRACE_IN(Memory, "residency heartbeat: idle for over 3 minutes, memory left to macOS");
    kept = keep;
  }
}

} // namespace

void
Start() {
  if (!enabled())
    return;
  Submitted();
  state().thread = mullion::thread(Beat);
}

uint64_t
Watch(std::function<void(bool)> idle) {
  if (!enabled())
    return 0;
  auto &s = state();
  std::lock_guard lock(s.mutex);
  uint64_t id = ++s.next;
  s.watched.emplace(id, std::move(idle));
  return id;
}

void
Forget(uint64_t id) {
  if (!id)
    return;
  auto &s = state();
  std::lock_guard lock(s.mutex);
  s.watched.erase(id);
}

void
Submitted() {
  last_submission.store(clock::now().time_since_epoch().count(), std::memory_order_relaxed);
}

} // namespace mullion::heartbeat
