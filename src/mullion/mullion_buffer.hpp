/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include "Metal.hpp"
#include "mullion_deptrack.hpp"
#include "mullion_resident.hpp"
#include "mullion_residency.hpp"
#include "mullion_allocation.hpp"
#include "rc/util_rc_ptr.hpp"
#include "thread.hpp"
#include "util_flags.hpp"
#include "util_svector.hpp"
#include <memory>

namespace mullion {

BufferPages AllocateBufferPages(WMTBufferInfo &info);

// a Metal buffer, zero at first, whose `memory` the CPU reads or writes unless it is private. a 32-bit process cannot
// address Metal's own memory: there a shared one is over pages of the process's, which must outlast its GPU work too
struct HostBuffer {
  Resident<WMT::Buffer> buffer;
  void *memory = nullptr;
  uint64_t gpu_address = 0;

  HostBuffer() = default;
  enum class Initial { Zero, Overwrite };
  // empty when there is no memory for it
  HostBuffer(
      WMT::Device device, uint64_t length, WMTResourceOptions options = WMTResourceStorageModeShared,
      Initial initial = Initial::Zero
  );
  HostBuffer(HostBuffer &&other) noexcept { *this = std::move(other); }
  HostBuffer &
  operator=(HostBuffer &&other) noexcept {
    buffer = std::move(other.buffer);
    memory = std::exchange(other.memory, nullptr);
    gpu_address = std::exchange(other.gpu_address, 0);
    return *this;
  }

  explicit operator bool() const { return bool(buffer); }
};

enum class BufferAllocationFlag : uint32_t {
  GpuReadonly = 0,
  NoTracking = 0,
  GpuPrivate = 1,
  CpuInvisible = 1,
  CpuWriteCombined = 2,
  OwnedByCommandList = 3,
  GpuManaged = 4,
  /* will allocate at least one page of memory and try to suballocate from that */
  SuballocateFromOnePage = 5,
  /* an application's resource, which a 32-bit process has an address for only from Map to Unmap (BufferAllocation::Map) */
  MapOnRequest = 6,
};

struct BufferViewKey {
  union {
    struct {
      uint32_t index;
      uint32_t valid_bits;
    };
    uint64_t impl_;
  };

  BufferViewKey() {
    impl_ = 0;
  }
  BufferViewKey(uint64_t impl) {
    impl_ = impl;
  }
  BufferViewKey(uint32_t index, std::nullopt_t ensure_correct_constructor) {
    this->index = index;
    valid_bits = ~0u;
  }
  operator uint64_t() const {
    return impl_;
  }
};

struct BufferViewDescriptor {
  WMTPixelFormat format;
  // a written view: Metal reads some formats' texture buffers only
  bool write = false;
};

class Buffer;

// Metal's texture buffers hold at most 2^28 texels (Metal feature set tables, "maximum texture buffer width", which
// no API reports). a wider allocation's view is windows of that width, one every kTextureBufferStep texels: a view
// no longer than the width less the step lies whole in the window its first texel is in (Buffer::view_)
constexpr uint64_t kTextureBufferWidth = 1ull << 28, kTextureBufferStep = kTextureBufferWidth / 2;

struct BufferView {
  WMT::Reference<WMT::Texture> texture;
  uint64_t gpu_resource_id;
  uint64_t suballocation_texel;
  MULLION_RESOURCE_RESIDENCY_STATE residency{};
  // the windows after this one, of an allocation wider than kTextureBufferWidth texels
  std::vector<std::unique_ptr<BufferView>> windows;

  BufferView(WMT::Reference<WMT::Texture> &&texture, uint64_t gpu_resource_id, uint64_t suballocation_texel) :
      texture(std::move(texture)),
      gpu_resource_id(gpu_resource_id),
      suballocation_texel(suballocation_texel) {}
};

class BufferAllocation final : public Allocation {
  friend class Buffer;
  friend class DynamicBuffer;

public:

  WMT::Buffer
  buffer() const {
    return obj_;
  }

  Flags<BufferAllocationFlag>
  flags() const {
    return flags_;
  }

  void *
  mappedMemory(uint32_t sub) const noexcept {
    return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(mappedMemory_) + sub * suballocation_size_);
  }

  // where Metal has the memory, for telling memory apart: not an address a 32-bit process can use
  uint64_t
  hostAddress() const noexcept {
    return info_.memory.address();
  }

  // "The first call to Map allocates a CPU virtual address range for the resource. The last call to Unmap deallocates
  // the CPU virtual address range" (ID3D12Resource::Map): so in a 32-bit process, whose addresses run out. null when
  // it has none left
#ifdef __i386__
  void *Map();
  void Unmap();
#else
  void *Map() noexcept { return mappedMemory_; }
  void Unmap() noexcept {}
#endif

  uint64_t
  gpuAddress() const noexcept {
    return gpuAddress_;
  }

  const WMTBufferInfo &info() const noexcept { return info_; }

  bool kept() const noexcept { return bool(kept_); }

  void
  useSuballocation(uint32_t suballocation) noexcept {
    current_suballocation_ = suballocation;
  };

  bool
  hasSuballocation(uint32_t suballocation) const noexcept {
    return suballocation < suballocation_count_;
  }

  uint64_t
  suballocationOffset(uint32_t sub) const noexcept {
    return sub * suballocation_size_;
  }

  uint64_t
  currentSuballocationOffset() const noexcept {
    return current_suballocation_ * suballocation_size_;
  }

  uint64_t
  currentSuballocationOffset(uint64_t stride) const noexcept {
    return current_suballocation_ * stride;
  }

  uint32_t currentSuballocation() {
    return current_suballocation_;
  }

  // whether a chunk of the immediate context holds no reference yet, which its caller then records
  bool
  firstHoldIn(uint64_t chunk) noexcept {
    return std::exchange(held_by_chunk_, chunk) != chunk;
  }

  void
  updateContents(uint64_t offset, const void *data, uint64_t length, uint32_t suballocation = 0) noexcept {
    if (likely(mappedMemory_ != nullptr && !flags_.test(BufferAllocationFlag::GpuManaged))) {
      memcpy(reinterpret_cast<char *>(mappedMemory_) + suballocation * suballocation_size_ + offset, data, length);
      return;
    }
    obj_.updateContents(suballocation * suballocation_size_ + offset, data, length);
  }

  MULLION_RESOURCE_RESIDENCY_STATE residencyState;
  uint64_t sparse_tile_bytes = 0;
  uint64_t sparse_tile_count = 0;
  small_vector<GenericAccessTracker, 1> fenceTrackers;

private:
  BufferAllocation(
      WMT::Device device, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags, uint32_t names,
      std::shared_ptr<void> memory
  );
  BufferAllocation(uint64_t length, WMT::Heap heap, uint64_t offset);
  BufferAllocation(
      WMT::Device device, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags, WMTSparsePageSize page_size
  );
  BufferAllocation(
      WMT::Reference<WMT::Buffer> &&buffer, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags
  );
  void free();
#ifdef __i386__
  ~BufferAllocation();
#endif

  BufferAllocation(const BufferAllocation &) = delete;
  BufferAllocation(BufferAllocation &&) = delete;

#ifdef __i386__
  // Map's view of the buffer's memory, and how many times it is mapped
  mullion::mutex view_mutex_;
  void *view_ = nullptr;
  uint32_t view_offset_ = 0, maps_ = 0;
#endif
  WMT::Reference<WMT::Buffer> obj_;
  WMTBufferInfo info_;
  uint32_t version_ = 0;
  Flags<BufferAllocationFlag> flags_;
  small_vector<std::unique_ptr<BufferView>, 1> cached_view_;
  void *mappedMemory_;
  uint64_t gpuAddress_;
  uint32_t current_suballocation_ = 0;
  uint64_t suballocation_size_;
  uint32_t suballocation_count_ = 1;
  uint64_t held_by_chunk_ = 0; // the first chunk is 1

  residency::Member kept_;
};

class Buffer : public RcObject<Buffer> {
public:
  BufferViewKey createView(BufferViewDescriptor const &);

  constexpr BufferAllocation *
  current() {
    return current_.ptr();
  }

  // names: how many the allocation holds, for a buffer that suballocates; none asks for a page's worth.
  // memory: the application's own pages to wrap, kept for the allocation's life
  Rc<BufferAllocation> allocate(Flags<BufferAllocationFlag> flags, uint32_t names = 0, std::shared_ptr<void> memory = {});
  static constexpr auto placement_options = WMTResourceHazardTrackingModeUntracked;
  Rc<BufferAllocation> place(WMT::Heap heap, uint64_t offset);
  // a placement sparse buffer, whose tiles are mapped to heaps later
  Rc<BufferAllocation> allocate(Flags<BufferAllocationFlag> flags, WMTSparsePageSize page_size);
  // an allocation of a Metal buffer another API made, at its GPU address and with its CPU mapping or none
  // (D3D11On12's wrapped resources)
  Rc<BufferAllocation>
  wrap(WMT::Reference<WMT::Buffer> &&buffer, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags);

  Rc<BufferAllocation> rename(Rc<BufferAllocation> &&newAllocation);

  Buffer(uint64_t length, WMT::Device device) : length_(length), device_(device) {}

  WMT::Texture view(BufferViewKey key);
  WMT::Texture view(BufferViewKey key, BufferAllocation *allocation);

  BufferView const &view_(BufferViewKey key); 
  BufferView const &view_(BufferViewKey key, BufferAllocation *allocation);
  // the window that holds a view whose first texel is `texel`, and that texel's index in it
  std::pair<BufferView &, uint64_t> view_(BufferViewKey key, BufferAllocation *allocation, uint64_t texel);

  constexpr uint64_t
  length() {
    return length_;
  };

  // under the lock createView takes to add a view, which may move the descriptors
  WMTPixelFormat pixelFormat(BufferViewKey view) {
    std::shared_lock<mullion::shared_mutex> lock(mutex_);
    return viewDescriptors_[view.index].format;
  }

private:
  void prepareAllocationViews(BufferAllocation *allocation);
  BufferView &cachedView(BufferViewKey key, BufferAllocation *allocation);

  uint64_t length_;

  Rc<BufferAllocation> current_;
  uint32_t version_ = 0;

  small_vector<BufferViewDescriptor, 1> viewDescriptors_;
  mullion::shared_mutex mutex_;
  WMT::Device device_;
};

struct BufferSlice {
  // wide: a Direct3D 12 buffer, and so the place of a view in it, can pass 4 GiB
  uint64_t byteOffset = 0;
  uint64_t firstElement = 0;
  uint32_t byteLength = 0;
  uint32_t elementCount = 0;
};

} // namespace mullion
