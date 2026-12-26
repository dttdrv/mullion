#pragma once
#include "Metal.hpp"
#include "mullion_buffer.hpp"
#include <cstdint>
#include <atomic>
#include <queue>

namespace mullion {

enum class StagingMapResult : uint64_t {
  Mappable = 0,
  Renamable = 0xffffffffffffffff,
  Mapped = 0xfffffffffffffffe,
};

class StagingResource {
public:
  void incRef();
  void decRef();

  void useCopyDestination(uint64_t seq_id);
  void useCopySource(uint64_t seq_id);

  StagingMapResult tryMap(uint64_t coherent_seq_id, bool read, bool write);
  void unmap();

  Rc<BufferAllocation> rename(uint64_t current_seq_id, uint64_t coherent_seq_id);

  void *
  mappedImmediateMemory() {
    return immediate_->mappedMemory(0);
  }

  void *
  map() {
    mapped = true;
    return mappedImmediateMemory();
  }

  Rc<Buffer> &
  buffer() {
    return buffer_;
  };

  /**
  readonly
   */
  uint32_t bytesPerRow;
  /**
  readonly
   */
  uint32_t bytesPerImage;
  /**
  readonly
   */
  uint64_t length;

  StagingResource(WMT::Device device, uint64_t length, uint32_t bytes_per_row, uint32_t bytes_per_image);

private:
  struct QueueEntry {
    Rc<BufferAllocation> allocation;
    uint64_t will_free_at;
  };

  Rc<BufferAllocation> allocate();

  Rc<Buffer> buffer_;
  Rc<BufferAllocation> immediate_;
  std::atomic<uint32_t> refcount_ = {0u};
  std::queue<QueueEntry> fifo;
  bool mapped = false;
  // prevent read from staging before
  uint64_t cpu_coherent_after_finished_seq_id = 0;
  // prevent write to staging before
  uint64_t gpu_occupied_until_finished_seq_id = 0;
};

} // namespace mullion