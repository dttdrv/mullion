#include "mullion_texture_pool.hpp"
#include "mullion_memory.hpp"
#include <algorithm>

namespace mullion {

static bool
SameTexture(const WMTTextureInfo &a, const WMTTextureInfo &b) {
  return a.pixel_format == b.pixel_format && a.width == b.width && a.height == b.height && a.depth == b.depth &&
         a.array_length == b.array_length && a.type == b.type && a.mipmap_level_count == b.mipmap_level_count &&
         a.sample_count == b.sample_count && a.usage == b.usage && a.options == b.options &&
         a.placement_sparse_page_size == b.placement_sparse_page_size;
}

bool
TexturePool::describe(TextureAllocation &allocation, const WMTTextureInfo &info) {
  // compression can make it smaller than the heap estimate
  const uint64_t size = allocation.texture().allocatedSize();
  if (size < memory::kPoolMinBytes)
    return false;
  allocation.recycle_info = info;
  allocation.recycle_size = size;
  return true;
}

void
TexturePool::holds(uint64_t bytes) {
  count_(int64_t(bytes - std::exchange(bytes_, bytes)));
  oldest_.store(entries_.empty() ? 0 : entries_.front().at, std::memory_order_relaxed);
}

// outside the lock, which the frees would take
void
TexturePool::letGo(std::list<Entry> &freed) {
  for (auto &entry : freed) {
    entry.allocation->recycler = nullptr;
    let_go_(*entry.allocation);
  }
}

bool
TexturePool::recycle(TextureAllocation *allocation) {
  if (memory::Governing())
    return false;
  std::list<Entry> freed;
  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (closed_)
      return false;
    if (!limit_)
      limit_ = memory::TexturePoolLimit(device_);
    if (allocation->recycle_size > limit_)
      return false;
    try {
      // the entry's memory comes before its reference: dropping one again would come back here
      entries_.emplace_back(allocation, std::max<uint64_t>(GetTickCount64(), 1));
    } catch (const std::bad_alloc &) {
      return false;
    }
    uint64_t bytes = bytes_ + allocation->recycle_size;
    auto kept = entries_.begin();
    for (; bytes > limit_; ++kept)
      bytes -= kept->allocation->recycle_size;
    freed.splice(freed.end(), entries_, entries_.begin(), kept);
    holds(bytes);
  }
  letGo(freed);
  return true;
}

Rc<TextureAllocation>
TexturePool::take(const WMTTextureInfo &info) {
  if (!oldest_.load(std::memory_order_relaxed))
    return nullptr;
  std::lock_guard<mullion::mutex> lock(mutex_);
  // the latest given back, as the one an application releasing and making a set of targets again wants
  auto entry = std::find_if(entries_.rbegin(), entries_.rend(), [&](const Entry &entry) {
    return SameTexture(entry.allocation->recycle_info, info);
  });
  if (entry == entries_.rend())
    return nullptr;
  auto at = std::prev(entry.base());
  Rc<TextureAllocation> allocation = std::move(at->allocation);
  entries_.erase(at);
  holds(bytes_ - allocation->recycle_size);
  return allocation;
}

bool
TexturePool::release(uint64_t before) {
  std::list<Entry> freed;
  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    uint64_t bytes = bytes_;
    auto kept = entries_.begin();
    for (; kept != entries_.end() && kept->at < before; ++kept)
      bytes -= kept->allocation->recycle_size;
    freed.splice(freed.end(), entries_, entries_.begin(), kept);
    holds(bytes);
  }
  letGo(freed);
  return !freed.empty();
}

void
TexturePool::age() {
  const uint64_t oldest = oldest_.load(std::memory_order_relaxed);
  if (!oldest)
    return;
  if (memory::Governing())
    drain();
  else if (auto now = GetTickCount64(); now - oldest > memory::kTexturePoolAge)
    release(now - memory::kTexturePoolAge);
}

void
TexturePool::close() {
  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    closed_ = true;
  }
  drain();
}

} // namespace mullion
