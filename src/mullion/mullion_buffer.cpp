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

#include "mullion_buffer.hpp"
#include "mullion_diag.hpp"
#include "mullion_format.hpp"
#include "thread.hpp"
#include "util_likely.hpp"
#include "util_math.hpp"
#include "wsi_platform.hpp"
#include <cassert>
#include <cstring>
#include <mutex>
#ifdef __i386__
#include <windows.h>
#endif

namespace mullion {

void
FreeBufferPages::operator()(void *pages) const {
  wsi::aligned_free(pages);
}

BufferPages
AllocateBufferPages(WMTBufferInfo &info) {
  // Wine's _aligned_malloc adds the alignment and a saved pointer.
  // Wine can request smaller VM pages at process launch than the Mac that built the DLL.
  static const uint64_t page = wsi::page_size();
  if (info.length > alignDown(SIZE_MAX - page - sizeof(void *), page))
    return {};
  info.length = align(info.length, page);
  return residency::AllocatePages([&] { return BufferPages(wsi::aligned_malloc(info.length, page)); });
}

HostBuffer::HostBuffer(
    WMT::Device device, uint64_t length, WMTResourceOptions options, [[maybe_unused]] Initial initial
) {
  WMTBufferInfo info{.length = length, .options = options};
#ifdef __i386__
  if (!(options & WMTResourceStorageModePrivate)) {
    auto pages = AllocateBufferPages(info);
    if (!pages)
      return;
    if (initial == Initial::Zero)
      std::memset(pages.get(), 0, info.length);
    buffer = residency::WrapBuffer(device, info, std::move(pages));
  } else
#endif
    buffer = device.newBuffer(info);
  if (!buffer)
    return;
  memory = info.memory.get();
  gpu_address = info.gpu_address;
}

#ifdef __i386__
void *
BufferAllocation::Map() {
  if (mappedMemory_)
    return mappedMemory_;
  std::lock_guard<mullion::mutex> lock(view_mutex_);
  if (!maps_) {
    // a placed buffer's contents may start inside the first page of the mapping
    static const uint64_t block = [] {
      SYSTEM_INFO info;
      GetSystemInfo(&info);
      return info.dwAllocationGranularity;
    }();
    uint64_t size = align(hostAddress() % block + info_.length, block);
    if (!hostAddress() || size > SIZE_MAX)
      return nullptr;
    void *view =
        residency::AllocatePages([&] { return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); });
    if (!view)
      return nullptr;
    uint64_t offset = obj_.mapContents(view, size);
    if (offset == ~0ull) {
      VirtualFree(view, 0, MEM_RELEASE);
      return nullptr;
    }
    view_ = view;
    view_offset_ = offset;
  }
  maps_++;
  return static_cast<char *>(view_) + view_offset_;
}

void
BufferAllocation::Unmap() {
  std::lock_guard<mullion::mutex> lock(view_mutex_);
  if (maps_ && !--maps_)
    VirtualFree(std::exchange(view_, nullptr), 0, MEM_RELEASE);
}

// an application may leave a resource mapped
BufferAllocation::~BufferAllocation() {
  if (view_)
    VirtualFree(view_, 0, MEM_RELEASE);
}
#endif

BufferAllocation::BufferAllocation(
    WMT::Device device, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags, uint32_t names,
    std::shared_ptr<void> memory
) :
    info_(info),
    flags_(flags) {
  // (sub)allocate a minimum of 256B buffer so that texture can be created, and whole rows, which a shader loads at once
  // (Converter::LoadRawUnits)
  info_.length = std::max(align(info_.length, 16ull), 256ull);
  suballocation_size_ = info_.length;
  if (flags_.test(BufferAllocationFlag::SuballocateFromOnePage) && (names || suballocation_size_ <= MULLION_PAGE_SIZE)) {
    info_.length = std::max<uint64_t>(MULLION_PAGE_SIZE, uint64_t(names) * suballocation_size_);
    suballocation_count_ = info_.length / suballocation_size_;
  }
  fenceTrackers.resize(suballocation_count_);
  if (memory) {
    obj_ = residency::WrapBuffer(device, info_, std::move(memory));
#ifdef __i386__
  } else if (
      !flags.test(BufferAllocationFlag::CpuInvisible) && !flags.test(BufferAllocationFlag::GpuManaged) &&
      !flags.test(BufferAllocationFlag::MapOnRequest)
  ) {
    auto pages = AllocateBufferPages(info_);
    if (!pages)
      throw std::bad_alloc();
    obj_ = residency::WrapBuffer(device, info_, std::move(pages));
#endif
  } else {
    obj_ = device.newBuffer(info_);
  }
  if (diag::profile && obj_)
    diag::Write(diag::Line("buffer", diag::Now(), obj_.handle, info_.length));
  gpuAddress_ = info_.gpu_address;
  mappedMemory_ = info_.memory.get();
  kept_.Keep(obj_);
};

BufferAllocation::BufferAllocation(uint64_t length, WMT::Heap heap, uint64_t offset) :
    info_{.length = align(length, 16ull), .options = Buffer::placement_options},
    suballocation_size_(length) {
  fenceTrackers.resize(suballocation_count_);
  obj_ = heap.newBuffer(info_, offset);
  if (diag::profile && obj_)
    diag::Write(diag::Line("buffer", diag::Now(), obj_.handle, info_.length));
  gpuAddress_ = info_.gpu_address;
  mappedMemory_ = info_.memory.get();
  kept_.Keep(obj_);
}

BufferAllocation::BufferAllocation(
    WMT::Device device, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags, WMTSparsePageSize page_size
) :
    info_(info),
    flags_(flags) {
  // whole tiles, which map one by one
  sparse_tile_bytes = device.sparseTileSizeInBytes(page_size);
  info_.length = align(info_.length, sparse_tile_bytes);
  sparse_tile_count = info_.length / sparse_tile_bytes;
  suballocation_size_ = info_.length;
  fenceTrackers.resize(suballocation_count_);
  // and a tile more, which stays mapped (MTLD3D12CommandQueue::Settle)
  obj_ = device.newPlacementSparseBuffer(info_.length + sparse_tile_bytes, info_.options, page_size, gpuAddress_);
  if (diag::profile && obj_)
    diag::Write(diag::Line("buffer", diag::Now(), obj_.handle, info_.length));
  mappedMemory_ = nullptr;
  kept_.Keep(obj_);
}

BufferAllocation::BufferAllocation(
    WMT::Reference<WMT::Buffer> &&buffer, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags
) :
    obj_(std::move(buffer)),
    info_(info),
    flags_(flags) {
  suballocation_size_ = info_.length;
  fenceTrackers.resize(suballocation_count_);
  gpuAddress_ = info_.gpu_address;
  mappedMemory_ = info_.memory.get();
}

void
BufferAllocation::free() {
  delete this;
}

WMT::Texture
Buffer::view(BufferViewKey key) {
  return view(key, current_.ptr());
};

WMT::Texture
Buffer::view(BufferViewKey key, BufferAllocation *allocation) {
  return view_(key, allocation).texture;
};

BufferView const &
Buffer::view_(BufferViewKey key) {
  return view_(key, current_.ptr());
};

BufferView const &
Buffer::view_(BufferViewKey key, BufferAllocation *allocation) {
  return cachedView(key, allocation);
};

std::pair<BufferView &, uint64_t>
Buffer::view_(BufferViewKey key, BufferAllocation *allocation, uint64_t texel) {
  auto &view = cachedView(key, allocation);
  auto window = std::min<uint64_t>(texel / kTextureBufferStep, view.windows.size());
  return {window ? *view.windows[window - 1] : view, texel - window * kTextureBufferStep};
}

// views are made on any thread while others read them (Texture::view): the list is read under the lock too, as adding
// a view may move it, though not the views it points to
BufferView &
Buffer::cachedView(BufferViewKey key, BufferAllocation *allocation) {
  std::shared_lock<mullion::shared_mutex> lock(mutex_);
  if (unlikely(allocation->version_ != version_)) {
    lock.unlock();
    prepareAllocationViews(allocation);
    lock.lock();
  }
  return *allocation->cached_view_[key.index];
}

void
Buffer::prepareAllocationViews(BufferAllocation *allocation) {
  std::unique_lock<mullion::shared_mutex> lock(mutex_);
  for (unsigned version = allocation->version_; version < version_; version++) {
    auto format = viewDescriptors_[version].format;
    auto texel_size = MTLGetTexelSize(format);
    assert(texel_size);
    assert(!(allocation->suballocation_size_ & (texel_size - 1)));
    uint64_t texels = (uint64_t)allocation->suballocation_size_ * allocation->suballocation_count_ / texel_size;
    WMTTextureInfo info{};
    info.type = WMTTextureTypeTextureBuffer;
    info.height = 1;
    info.depth = 1;
    info.array_length = 1;
    info.mipmap_level_count = 1;
    info.sample_count = 1;
    info.pixel_format = format;
    info.options = allocation->info_.options;
    auto usage = WMTTextureUsageShaderRead;
    if (viewDescriptors_[version].write && !allocation->flags().test(BufferAllocationFlag::GpuReadonly)) {
      usage |= WMTTextureUsageShaderWrite;
      if (format == WMTPixelFormatR32Uint || format == WMTPixelFormatR32Sint ||
          (format == WMTPixelFormatRG32Uint && device_.supportsFamily(WMTGPUFamilyApple8))) {
        usage |= WMTTextureUsageShaderAtomic;
      }
    }
    info.usage = usage;

    std::unique_ptr<BufferView> first;
    if (allocation->sparse_tile_bytes) {
      // Metal does not support creating a MTLTextureTypeTextureBuffer on a placement sparse MTLBuffer
      // (newTextureWithDescriptor returns nil); shaders fall back to raw device-pointer loads/stores.
      first = std::make_unique<BufferView>(WMT::Reference<WMT::Texture>{}, 0, texels);
    } else {
      for (uint64_t start = 0; !first || start + kTextureBufferWidth - kTextureBufferStep < texels;
           start += kTextureBufferStep) {
        info.width = std::min(texels - start, kTextureBufferWidth);
        auto view = allocation->obj_.newTexture(info, start * texel_size, uint64_t(info.width) * texel_size);
        auto window = std::make_unique<BufferView>(
            std::move(view), info.gpu_resource_id, allocation->suballocation_size_ / texel_size
        );
        first ? (void)first->windows.push_back(std::move(window)) : (void)(first = std::move(window));
      }
    }
    allocation->cached_view_.push_back(std::move(first));
  }
  allocation->version_ = version_;
};

BufferViewKey
Buffer::createView(BufferViewDescriptor const &descriptor) {
  std::unique_lock<mullion::shared_mutex> lock(mutex_);
  unsigned i = 0;
  for (; i < version_; i++) {
    if (viewDescriptors_[i].format == descriptor.format && viewDescriptors_[i].write == descriptor.write) {
      return BufferViewKey(i, std::nullopt);
    }
  }
  viewDescriptors_.push_back(descriptor);
  version_ = version_ + 1;
  return BufferViewKey(i, std::nullopt);;
}

Rc<BufferAllocation>
Buffer::allocate(Flags<BufferAllocationFlag> flags, uint32_t names, std::shared_ptr<void> memory) {
  WMTResourceOptions options = WMTResourceHazardTrackingModeUntracked;
  if (flags.test(BufferAllocationFlag::CpuWriteCombined)) {
    options |= WMTResourceOptionCPUCacheModeWriteCombined;
  }
  if (flags.test(BufferAllocationFlag::CpuInvisible)) {
    options |= WMTResourceStorageModePrivate;
  }
  if (flags.test(BufferAllocationFlag::GpuManaged)) {
    options |= WMTResourceStorageModeManaged;
  }
  WMTBufferInfo info{};
  info.length = length_;
  info.options = options;
  return new BufferAllocation(device_, info, flags, names, std::move(memory));
};

Rc<BufferAllocation>
Buffer::place(WMT::Heap heap, uint64_t offset) {
  return new BufferAllocation(length_, heap, offset);
}

Rc<BufferAllocation>
Buffer::allocate(Flags<BufferAllocationFlag> flags, WMTSparsePageSize page_size) {
  WMTBufferInfo info;
  info.memory.set(0);
  info.length = length_;
  info.options = WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModePrivate;
  flags.set(BufferAllocationFlag::CpuInvisible);
  return new BufferAllocation(device_, info, flags, page_size);
};

Rc<BufferAllocation>
Buffer::wrap(WMT::Reference<WMT::Buffer> &&buffer, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags) {
  return buffer ? new BufferAllocation(std::move(buffer), info, flags) : nullptr;
}

Rc<BufferAllocation>
Buffer::rename(Rc<BufferAllocation> &&newAllocation) {
  Rc<BufferAllocation> old = std::move(current_);
  current_ = std::move(newAllocation);
  return old;
}

} // namespace mullion
