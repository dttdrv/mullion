#pragma once
#include "mullion_api.hpp"
#include "Metal.hpp"
#include <cassert>
#include <memory>
#include <utility>
#include <variant>

namespace mullion {

struct FreeBufferPages {
  MULLION_API void operator()(void *pages) const;
};
using BufferPages = std::unique_ptr<void, FreeBufferPages>;

namespace residency {

using BufferMemory = std::variant<BufferPages, std::shared_ptr<void>>;
MULLION_API WMT::Reference<WMT::Buffer> WrapBuffer(WMT::Device device, WMTBufferInfo &info, BufferMemory memory);

// one set for the queues on the system GPU
MULLION_API WMT::ResidencySet Set(WMT::Device device);
MULLION_API void Add(WMT::Allocation allocation);
MULLION_API void Remove(WMT::Allocation allocation);

// commit before submission. a memory retry must never wire pending additions.
MULLION_API void Commit(bool keep = false);
MULLION_API bool CommitRemovals();
MULLION_API bool ReclaimPages();

template <typename Make>
auto
AllocatePages(Make make) {
  ReclaimPages();
  auto pages = make();
  if (!pages && CommitRemovals())
    return make();
  return pages;
}

// a place in the set. the allocation's owner releases this before its backing.
class Member {
  WMT::Allocation allocation_;

public:
  Member() = default;
  Member(const Member &) = delete;
  Member &operator=(const Member &) = delete;
  ~Member() {
    if (allocation_)
      Remove(allocation_);
  }
  void
  Keep(WMT::Allocation allocation) {
    assert(!allocation_);
    if (allocation) {
      Add(allocation);
      allocation_ = allocation;
    }
  }
  explicit operator bool() const { return bool(allocation_); }
};

} // namespace residency

template <typename Class> class Resident : public Class {
public:
  Resident() = default;
  Resident(WMT::Reference<Class> &&made) {
    if (made)
      residency::Add(made);
    std::swap(this->handle, made.handle);
  }
  Resident(Resident &&other) noexcept { std::swap(this->handle, other.handle); }
  Resident &
  operator=(Resident other) noexcept {
    std::swap(this->handle, other.handle);
    return *this;
  }
  ~Resident() {
    if (this->handle) {
      residency::Remove(*this);
      this->release();
    }
  }
};

} // namespace mullion
