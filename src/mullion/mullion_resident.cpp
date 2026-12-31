#include "mullion_resident.hpp"
#include "mullion_heartbeat.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include <new>
#include <unordered_map>
#include <vector>

namespace mullion::residency {

namespace {

struct MemberState {
  size_t pending;
  size_t owners = 1;
};

struct Backing : WMTBufferBacking {
  BufferMemory owner;
};

struct Changes {
  alignas(8) uint64_t completed = 0;
  mullion::mutex pending_mutex;
  std::unordered_map<obj_handle_t, MemberState> members;
  std::vector<WMT::Allocation> pending;
  // the set's lock spans the kernel call. take it before pending_mutex.
  mullion::mutex mutex;
  WMT::Reference<WMT::ResidencySet> set;
  std::vector<WMT::Allocation> applying;
  bool removed = false;
};

Changes &
changes() {
  static Changes *instance = new Changes; // the heartbeat can run through process teardown
  return *instance;
}

} // namespace

WMT::Reference<WMT::Buffer>
WrapBuffer(WMT::Device device, WMTBufferInfo &info, BufferMemory memory) {
  std::unique_ptr<Backing> backing(new (std::nothrow) Backing);
  if (!backing)
    return {};
  backing->completed.set(&changes().completed);
  info.memory.set(std::visit([](auto &p) { return p.get(); }, memory));
  backing->owner = std::move(memory);
  WMT::Reference<WMT::Buffer> buffer(MTLDevice_newBufferWithMemory(device.handle, &info, backing.get()));
  if (buffer)
    backing.release();
  return buffer;
}

// detach once per batch. deleting a mapping can call back into the device.
bool
ReclaimPages() {
  auto &head = changes().completed;
  if (!__atomic_load_n(&head, __ATOMIC_RELAXED))
    return false;
  auto next = __atomic_exchange_n(&head, 0, __ATOMIC_ACQUIRE);
  bool reclaimed = next != 0;
  while (next) {
    auto backing = static_cast<Backing *>(reinterpret_cast<WMTBufferBacking *>(uintptr_t(next)));
    next = backing->next;
    delete backing;
  }
  return reclaimed;
}

WMT::ResidencySet
Set(WMT::Device device) {
  auto &c = changes();
  {
    std::lock_guard lock(c.mutex);
    if (c.set)
      return c.set;
    WMT::Reference<WMT::Error> error;
    c.set = device.newResidencySet(0, error);
    if (!c.set) {
      ERR("Failed to create MTLResidencySet: ", error.description().getUTF8String());
      return {};
    }
  }
  heartbeat::Start();
  return c.set;
}

void
Add(WMT::Allocation allocation) {
  auto &c = changes();
  std::lock_guard lock(c.pending_mutex);
  auto [member, fresh] = c.members.try_emplace(allocation.handle, c.pending.size());
  if (!fresh) {
    ++member->second.owners;
    return;
  }
  try {
    c.pending.push_back(allocation);
  } catch (...) {
    c.members.erase(member);
    throw;
  }
}

void
Remove(WMT::Allocation allocation) {
  auto &c = changes();
  {
    std::lock_guard lock(c.pending_mutex);
    auto member = c.members.find(allocation.handle);
    if (--member->second.owners)
      return;
    auto i = member->second.pending;
    if (i < c.pending.size() && c.pending[i] == allocation) {
      c.pending[i] = c.pending.back();
      c.members.find(c.pending[i].handle)->second.pending = i;
      c.pending.pop_back();
      c.members.erase(member);
      return;
    }
  }
  // a commit may be wiring borrowed pages. the owner cannot free them until it finishes.
  std::lock_guard lock(c.mutex);
  {
    std::lock_guard pending(c.pending_mutex);
    auto member = c.members.find(allocation.handle);
    // a second wrapper may have acquired the same allocation while we waited.
    if (member == c.members.end() || member->second.owners)
      return;
    c.members.erase(member);
  }
  c.set.removeAllocations(&allocation, 1);
  c.removed = true;
}

void
Commit(bool keep) {
  auto &c = changes();
  std::unique_lock lock(c.mutex);
  if (!c.set) {
    lock.unlock();
    ReclaimPages();
    return;
  }
  {
    std::lock_guard pending(c.pending_mutex);
    c.applying.swap(c.pending);
    keep &= !c.members.empty();
  }
  if (!c.applying.empty())
    c.set.addAllocations(c.applying.data(), c.applying.size());
  if (std::exchange(c.removed, false) || !c.applying.empty())
    c.set.commit();
  c.applying.clear();
  if (keep)
    c.set.requestResidency();
  lock.unlock();
  ReclaimPages();
}

bool
CommitRemovals() {
  auto &c = changes();
  std::unique_lock lock(c.mutex);
  bool removed = std::exchange(c.removed, false);
  if (removed)
    c.set.commit();
  lock.unlock();
  return ReclaimPages() || removed;
}

} // namespace mullion::residency
