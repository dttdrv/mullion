#include "mullion_memory.hpp"
#include "mullion_budget.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>

namespace mullion::memory {

uint64_t
Limit(WMT::Device device) {
  return device.recommendedMaxWorkingSetSize() / 20 * 19;
}

bool
OverLimitPanics() {
  static const bool panics = [] {
    uint64_t major = 0;
    WMTGetOSVersion(&major, nullptr, nullptr);
    return major < 27;
  }();
  return panics;
}

uint64_t
Pressure() {
  static std::atomic<uint64_t> level{1};
  static std::atomic<int64_t> asked{0};
  int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
  int64_t last = asked.load(std::memory_order_relaxed);
  if (!last || now - last >= std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                 std::chrono::milliseconds(250)).count()) {
    if (asked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
      uint64_t pressure = 1, available = 0;
      WMTGetMemoryState(&pressure, &available);
      level.store(pressure, std::memory_order_relaxed);
    }
  }
  return level.load(std::memory_order_relaxed);
}

bool
Governing() {
  static std::atomic<bool> was{false};
  bool now = Pressure() >= 2;
  if (was.exchange(now, std::memory_order_relaxed) != now)
    TRACE_IN(Memory, now ? "pressure governor: macOS is short of memory, pools and heartbeat give it back"
                         : "pressure governor: memory pressure is normal again");
  return now;
}

namespace {

// the share of recommendedMaxWorkingSetSize the budget is at normal pressure, in hundredths of a percent
uint64_t
Factor(WMT::Device device) {
  static const uint64_t factor = [device] {
    auto value = env::getEnvVar("MULLION_BUDGET_FACTOR");
    if (value.empty()) {
      // On <= 16 GiB unified-memory Macs (working set <= 13 GiB), cap the default normal-pressure GPU budget at 45%
      // (~4.8 GiB on 16 GiB) so D3D12 residency managers leave enough unified memory for macOS, Wine/FEX, launchers,
      // and game CPU heaps while staying above 4 GiB minimum checks.
      return device.recommendedMaxWorkingSetSize() <= (uint64_t(13) << 30) ? uint64_t(4500) : uint64_t(7000);
    }
    double f = atof(value.c_str());
    if (!(f >= 0.25 && f <= 0.95)) {
      WARN("MULLION_BUDGET_FACTOR=", value, " is not between 0.25 and 0.95: 0.95 is used");
      return uint64_t(9500);
    }
    return uint64_t(f * 10000 + 0.5);
  }();
  return factor;
}

struct Watched {
  uint64_t budget = 0, pressure = 1;
  std::chrono::steady_clock::time_point asked{};
};

mullion::mutex state_mutex;
Watched watched;

uint64_t
Compute(WMT::Device device, uint64_t &pressure_out) {
  const uint64_t limit = Limit(device);
  static const bool fixed = env::getEnvVar("MULLION_MEMORY_BUDGET") == "fixed";
  uint64_t pressure = 1, available = 0;
  if (!fixed)
    WMTGetMemoryState(&pressure, &available);
  pressure_out = pressure;
  const uint64_t factor = Factor(device);
  const uint64_t share = factor == 9500 ? limit : device.recommendedMaxWorkingSetSize() / 10000 * factor;
  return BudgetAt(limit, share, pressure, pressure >= 2 ? device.currentAllocatedSize() : 0, available);
}

} // namespace

uint64_t
Budget(WMT::Device device) {
  auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(state_mutex);
  if (!watched.budget || now - watched.asked >= std::chrono::milliseconds(250)) {
    uint64_t pressure;
    uint64_t budget = Compute(device, pressure);
    if (watched.budget && budget != watched.budget)
      TRACE_IN(Memory, "budget ", budget >> 20, " MB at memory pressure ", pressure, " (was ", watched.budget >> 20,
               " MB)");
    watched = {budget, pressure, now};
  }
  return watched.budget;
}

bool
Short(WMT::Device device) {
  Budget(device);
  std::lock_guard lock(state_mutex);
  return watched.pressure >= 2;
}

namespace {

struct Events {
  mullion::mutex mutex;
  mullion::condition_variable changed;
  // each event, and whether it is Mullion's own copy (closed when unregistered) or the application's handle
  std::map<uint32_t, std::pair<HANDLE, bool>> events;
  uint32_t next = 0;
  bool running = false;
  WMT::Reference<WMT::Device> device;
  mullion::thread watcher;
};

Events &
events() {
  static Events *instance = new Events; // left for the process's end: the watcher may still run then
  return *instance;
}

void
Watch() {
  env::setThreadName("mullion-memory-budget");
  auto &e = events();
  uint64_t last = 0;
  std::unique_lock lock(e.mutex);
  while (!e.events.empty()) {
    auto device = e.device;
    lock.unlock();
    uint64_t budget = Budget(device);
    lock.lock();
    if (last && budget != last)
      for (auto &[cookie, event] : e.events)
        SetEvent(event.first);
    last = budget;
    e.changed.wait_for(lock, std::chrono::milliseconds(500), [&] { return e.events.empty(); });
  }
  e.running = false;
}

} // namespace

uint32_t
RegisterBudgetEvent(WMT::Device device, void *event) {
  auto &e = events();
  std::lock_guard lock(e.mutex);
  HANDLE copy = nullptr;
  bool own = DuplicateHandle(GetCurrentProcess(), (HANDLE)event, GetCurrentProcess(), &copy, 0, FALSE,
                             DUPLICATE_SAME_ACCESS);
  if (!own)
    copy = (HANDLE)event;
  uint32_t cookie = ++e.next;
  e.events[cookie] = {copy, own};
  SetEvent(copy);
  if (!e.device)
    e.device = device;
  if (!e.running) {
    e.running = true;
    if (e.watcher.joinable())
      e.watcher.join();
    e.watcher = mullion::thread(Watch);
  }
  return cookie;
}

void
UnregisterBudgetEvent(uint32_t cookie) {
  auto &e = events();
  std::lock_guard lock(e.mutex);
  if (auto found = e.events.find(cookie); found != e.events.end()) {
    if (found->second.second)
      CloseHandle(found->second.first);
    e.events.erase(found);
  }
  e.changed.notify_all();
}

bool
Lossy(WMT::Device device, const WMTTextureInfo &info) {
  static const bool on = env::getEnvVar("MULLION_LOSSY_TEXTURES") == "1";
  if (!on)
    return false;
  static const bool family = device.supportsFamily(WMTGPUFamilyApple8);
  if (!family || (info.options & 0xf0) != WMTResourceStorageModePrivate /* the storage mode bits */ ||
      (info.usage & (WMTTextureUsageShaderWrite | WMTTextureUsagePixelFormatView | WMTTextureUsageShaderAtomic)))
    return false;
  // the half and float formats: an integer or normalized texture (IDs, masks, packed data) keeps its values exact
  switch (WMTPixelFormat(ORIGINAL_FORMAT(info.pixel_format))) {
  case WMTPixelFormatR16Float:
  case WMTPixelFormatRG16Float:
  case WMTPixelFormatRGBA16Float:
  case WMTPixelFormatR32Float:
  case WMTPixelFormatRG32Float:
  case WMTPixelFormatRGBA32Float:
    return true;
  default:
    return false;
  }
}

} // namespace mullion::memory
