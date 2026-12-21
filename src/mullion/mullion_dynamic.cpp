#include "mullion_dynamic.hpp"
#include "mullion_texture.hpp"
#include "mullion_ring_bump_allocator.hpp"

namespace mullion {
// Keep at most 2 idle allocations queued for reuse (enough for triple-buffered
// frames in flight) so burst MAP_DISCARD spikes don't pin GPU memory forever.
constexpr size_t kMaxIdleDynamicAllocations = 2;

DynamicBuffer::DynamicBuffer(Buffer *buffer, Flags<BufferAllocationFlag> flags) :
    buffer(buffer),
    flags_(flags),
    name_(buffer->current()),
    immediate_count_(name_->suballocation_count_) {}

void
DynamicBuffer::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
DynamicBuffer::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

Rc<BufferAllocation>
DynamicBuffer::allocate(uint64_t coherent_seq_id, std::optional<uint32_t> filled) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (!fifo.empty() && fifo.front().will_free_at <= coherent_seq_id) {
    auto ret = std::move(fifo.front().allocation);
    fifo.pop();
    while (fifo.size() > kMaxIdleDynamicAllocations && fifo.front().will_free_at <= coherent_seq_id) {
      fifo.pop();
    }
    return ret;
  }
  // a command list's filled allocation, or an immediate one with an older name pending, doubles within a staging block
  // round its stride as BufferAllocation does (D3D11.3 5.6.1: Map pointers are 16-byte aligned)
  // a deferred context supplies its own count. only the immediate thread may read its live cursor.
  if (!filled)
    filled = fifo.empty() ? 0 : name_suballocation_ + 1;
  auto names = 2ull * *filled;
  return buffer->allocate(flags_, std::min<uint64_t>(names, kStagingBlockSize / align(name_->suballocation_size_, 16)));
}

void
DynamicBuffer::updateImmediateName(uint64_t current_seq_id, Rc<BufferAllocation> &&allocation, uint32_t suballocation, bool owned_by_command_list) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (immediate_count_.load(std::memory_order_relaxed))
    fifo.push(QueueEntry{.allocation = std::move(name_), .will_free_at = current_seq_id});
  name_ = std::move(allocation);
  name_suballocation_ = suballocation;
  immediate_count_.store(owned_by_command_list ? 0 : name_->suballocation_count_, std::memory_order_relaxed);
}

void
DynamicBuffer::recycle(uint64_t current_seq_id, Rc<BufferAllocation> &&allocation) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (name_.ptr() == allocation.ptr()) {
    immediate_count_.store(name_->suballocation_count_, std::memory_order_release);
    allocation = nullptr;
    return;
  }
  fifo.push(QueueEntry{.allocation = std::move(allocation), .will_free_at = current_seq_id});
}

uint32_t
DynamicBuffer::nextSuballocation() {
  if (name_suballocation_ + 1 < immediate_count_.load(std::memory_order_acquire)) {
    return ++name_suballocation_;
  }
  return 0;
}

DynamicLinearTexture::DynamicLinearTexture(Texture *texture, Flags<TextureAllocationFlag> flags) :
    texture(texture),
    flags_(flags),
    name_(texture->current()) {}

void
DynamicLinearTexture::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
DynamicLinearTexture::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

Rc<TextureAllocation>
DynamicLinearTexture::allocate(uint64_t coherent_seq_id) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  Rc<TextureAllocation> ret;
  for (;;) {
    if (fifo.empty()) {
      break;
    }
    auto entry = fifo.front();
    if (entry.will_free_at > coherent_seq_id) {
      break;
    }
    ret = std::move(entry.allocation);
    fifo.pop();
    while (fifo.size() > kMaxIdleDynamicAllocations && fifo.front().will_free_at <= coherent_seq_id) {
      fifo.pop();
    }
    break;
  }
  if (!ret.ptr())
    ret = texture->allocate(flags_);
  return ret;
}

void
DynamicLinearTexture::updateImmediateName(uint64_t current_seq_id, Rc<TextureAllocation> &&allocation, bool owned_by_command_list) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (!owned_by_command_list_)
    fifo.push(QueueEntry{.allocation = std::move(name_), .will_free_at = current_seq_id});
  name_ = std::move(allocation);
  owned_by_command_list_ = owned_by_command_list;
}

void
DynamicLinearTexture::recycle(uint64_t current_seq_id, Rc<TextureAllocation> &&allocation) {
  std::lock_guard<mullion::mutex> lock(mutex_);
  if (owned_by_command_list_) {
    if (name_.ptr() == allocation.ptr()) {
      owned_by_command_list_ = false;
      auto _ = std::move(allocation);
      return;
    }
  }
  fifo.push(QueueEntry{.allocation = std::move(allocation), .will_free_at = current_seq_id});
}

} // namespace mullion
