#include "mullion_staging.hpp"
#include <cassert>
#include <cstring>

namespace mullion {

StagingResource::StagingResource(
  WMT::Device device, uint64_t length, uint32_t bytes_per_row, uint32_t bytes_per_image
) :
    bytesPerRow(bytes_per_row),
    bytesPerImage(bytes_per_image),
    length(length),
    buffer_(new Buffer(length, device)),
    immediate_(allocate()) {
  buffer_->rename(Rc(immediate_));
}

void
StagingResource::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
StagingResource::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

void
StagingResource::useCopyDestination(uint64_t seq_id) {
  assert(!mapped && "write to staging resource while being mapped");
  // coherent read-after-write
  cpu_coherent_after_finished_seq_id = std::max(seq_id, cpu_coherent_after_finished_seq_id);
  // coherent write-after-write
  gpu_occupied_until_finished_seq_id = std::max(seq_id, gpu_occupied_until_finished_seq_id);
}
void
StagingResource::useCopySource(uint64_t seq_id) {
  assert(!mapped && "read from staging resource while being mapped");
  gpu_occupied_until_finished_seq_id = std::max(seq_id, gpu_occupied_until_finished_seq_id);
}

StagingMapResult
StagingResource::tryMap(uint64_t coherent_seq_id, bool read, bool write) {
  if (mapped)
    return StagingMapResult::Mapped;
  if (read && coherent_seq_id < cpu_coherent_after_finished_seq_id)
    return StagingMapResult(cpu_coherent_after_finished_seq_id - coherent_seq_id);
  if (write && coherent_seq_id < gpu_occupied_until_finished_seq_id) {
    if (coherent_seq_id >= cpu_coherent_after_finished_seq_id)
      return StagingMapResult::Renamable;
    return StagingMapResult(gpu_occupied_until_finished_seq_id - coherent_seq_id);
  }
  return StagingMapResult::Mappable;
}

void
StagingResource::unmap() {
  mapped = false;
}

Rc<BufferAllocation>
StagingResource::allocate() {
  auto allocation = buffer_->allocate({});
  if (!allocation->buffer() || !allocation->mappedMemory(0))
    throw std::bad_alloc();
  return allocation;
}

Rc<BufferAllocation>
StagingResource::rename(uint64_t current_seq_id, uint64_t coherent_seq_id) {
  const bool reuse = !fifo.empty() && fifo.front().will_free_at <= coherent_seq_id;
  auto next = reuse ? fifo.front().allocation : allocate();
  // queue growth can fail. leave both names in place until the old one is held.
  fifo.emplace(immediate_, current_seq_id);
  if (reuse)
    fifo.pop();
  std::memcpy(next->mappedMemory(0), mappedImmediateMemory(), length);
  immediate_ = next;
  cpu_coherent_after_finished_seq_id = 0;
  gpu_occupied_until_finished_seq_id = 0;
  return next;
}

} // namespace mullion
