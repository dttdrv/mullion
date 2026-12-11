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

#include "mullion_texture.hpp"
#include "mullion_format.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_memory.hpp"
#include "mullion_residency.hpp"
#include "wsi_platform.hpp"
#include <atomic>
#include <cassert>

namespace mullion {

std::atomic_uint64_t global_texture_seq = {0};

void
TextureView::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
TextureView::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

TextureView::TextureView(TextureAllocation *allocation) :
    texture(allocation->texture()),
    gpuResourceID(allocation->gpuResourceID),
    allocation(allocation),
    key(allocation->descriptor->fullView) {}

TextureView::TextureView(TextureAllocation *allocation, unsigned index, TextureViewDescriptor descriptor) :
    gpuResourceID(0),
    allocation(allocation),
    key(descriptor, index, allocation->descriptor->miplevelCount()) {
  auto parent = allocation->texture();
  texture = parent.newTextureView(
      descriptor.format, descriptor.type, descriptor.firstMiplevel, descriptor.miplevelCount,
      descriptor.firstArraySlice, descriptor.arraySize,
      {WMTTextureSwizzleRed, WMTTextureSwizzleGreen, WMTTextureSwizzleBlue, WMTTextureSwizzleAlpha}, gpuResourceID
  );
}

TextureView::TextureView(TextureAllocation *allocation, unsigned index, TextureViewDescriptor descriptor, std::nullptr_t) :
    gpuResourceID(0),
    allocation(allocation),
    key(descriptor, index, allocation->descriptor->miplevelCount()),
    awaitsMove(true) {}

TextureAllocation::TextureAllocation(
    Texture *descriptor, WMT::Reference<WMT::Buffer> &&buffer, void *mapped_buffer, const WMTTextureInfo &info,
    unsigned bytes_per_row, Flags<TextureAllocationFlag> flags
) :
    descriptor(descriptor),
    mappedMemory(mapped_buffer),
    formatView(info.usage & WMTTextureUsagePixelFormatView),
    buffer_(std::move(buffer)),
    flags_(flags) {
  auto info_copy = info;
  obj_ = buffer_.newTexture(info_copy, 0, bytes_per_row);
  kept_ = heartbeat::Keep(buffer_, uint64_t(bytes_per_row) * info.height * info.depth * info.array_length);

  gpuResourceID = info_copy.gpu_resource_id;
  machPort = 0;
  fenceTrackers.resize(
      flags.test(TextureAllocationFlag::ShaderReadonly) ? 1 : descriptor->arrayLength() * descriptor->miplevelCount()
  );
};

TextureAllocation::TextureAllocation(
    Texture *descriptor, WMT::Reference<WMT::Texture> &&texture, const WMTTextureInfo &textureDescriptor,
    Flags<TextureAllocationFlag> flags
) :
    descriptor(descriptor),
    formatView(textureDescriptor.usage & WMTTextureUsagePixelFormatView),
    memoryless((textureDescriptor.options & (WMTResourceStorageModePrivate | WMTResourceStorageModeMemoryless)) ==
               WMTResourceStorageModeMemoryless),
    obj_(std::move(texture)),
    flags_(flags) {
  mappedMemory = nullptr;
  gpuResourceID = textureDescriptor.gpu_resource_id;
  machPort = textureDescriptor.mach_port;
  // a MiB or more by an estimate of four bytes a texel, for the heartbeat
  if (!flags.test(TextureAllocationFlag::AllocatedOnHeap) && !textureDescriptor.placement_sparse_page_size)
    kept_ = heartbeat::Keep(obj_, uint64_t(textureDescriptor.width) * textureDescriptor.height *
                                      textureDescriptor.depth * textureDescriptor.array_length *
                                      std::max(1u, uint32_t(textureDescriptor.sample_count)) * 4);
  fenceTrackers.resize(
      flags.test(TextureAllocationFlag::ShaderReadonly) ? 1 : descriptor->arrayLength() * descriptor->miplevelCount()
  );
};

void
TextureAllocation::free(){
  if (recycler && recycler->recycle(this))
    return;
  if (kept_)
    heartbeat::Release(buffer_ ? WMT::Allocation(buffer_) : WMT::Allocation(obj_));
#ifdef __i386__
  wsi::aligned_free(mappedMemory);
#endif
  delete this;
};

// D3D12 makes views on any thread ("All methods for creating descriptors are free-threaded", Creating descriptors)
// while others record with the texture: an allocation's views are added under the texture's lock, its version checked
// again there, so two threads never add one twice
// under the texture's lock: the views added since are counted for Texture::view's readers
void
TextureAllocation::publishViews() {
  uint32_t count = cached_view_.size(), published = published_count_.load(std::memory_order_relaxed);
  if (count == published)
    return;
  if (count > published_capacity_) {
    published_capacity_ = std::max<uint32_t>(8, count * 2);
    auto array = std::make_unique<TextureView *[]>(published_capacity_);
    for (uint32_t i = 0; i < published; i++)
      array[i] = cached_view_[i].ptr();
    published_views_.store(array.get(), std::memory_order_release);
    published_arrays_.push_back(std::move(array));
  }
  auto array = const_cast<TextureView **>(published_views_.load(std::memory_order_relaxed));
  for (uint32_t i = published; i < count; i++)
    array[i] = cached_view_[i].ptr();
  published_count_.store(count, std::memory_order_release);
}

void
Texture::prepareAllocationViews(TextureAllocation *allocation) {
  std::unique_lock<mullion::shared_mutex> lock(mutex_);
  if (allocation->version_ < 1) {
    allocation->cached_view_.push_back(new TextureView(allocation));
    allocation->version_ = 1;
  }
  bool deferred = format_view_.load(std::memory_order_acquire) != FormatView::Fixed && !allocation->formatView;
  for (unsigned version = allocation->version_; version < version_; version++) {
    auto &descriptor = viewDescriptors_[version];
    allocation->cached_view_.push_back(
        deferred && castsLayout(descriptor.format) ? new TextureView(allocation, version, descriptor, nullptr)
                                                   : new TextureView(allocation, version, descriptor)
    );
  }
  allocation->version_ = version_;
  allocation->publishViews();
}

// a view's fields, which fill 64 bits between them
static uint64_t
ViewWord(const TextureViewDescriptor &descriptor) {
  return uint64_t(descriptor.format) | uint64_t(descriptor.type) << 24 | uint64_t(descriptor.firstMiplevel) << 32 |
         uint64_t(descriptor.miplevelCount) << 36 | uint64_t(descriptor.firstArraySlice) << 40 |
         uint64_t(descriptor.arraySize) << 52;
}

// every descriptor an application writes for the texture asks for its view, and nearly always for one the texture
// has: that is found under the shared lock, so threads writing descriptors of one texture do not wait for each other,
// and only a new view takes the lock alone
TextureViewKey
Texture::createView(TextureViewDescriptor const &descriptor) {
  auto word = ViewWord(descriptor);
  {
    std::shared_lock<mullion::shared_mutex> lock(mutex_);
    if (auto found = viewIndices_.find(word); found != viewIndices_.end())
      return TextureViewKey(descriptor, found->second, info_.mipmap_level_count);
  }
  std::unique_lock<mullion::shared_mutex> lock(mutex_);
  auto [view, added] = viewIndices_.try_emplace(word, version_);
  if (added) {
    viewDescriptors_.push_back(descriptor);
    version_ = version_ + 1;
  }
  return TextureViewKey(descriptor, view->second, info_.mipmap_level_count);
}

Texture::Texture(const WMTTextureInfo &descriptor, WMT::Device device) :
    info_(descriptor),
    device_(device) {

  viewDescriptors_.push_back({
      .format = ORIGINAL_FORMAT(info_.pixel_format),
      .type = info_.type,
      .firstMiplevel = 0,
      .miplevelCount = info_.mipmap_level_count,
      .firstArraySlice = 0,
      .arraySize = arrayLength(),
  });
  viewIndices_.emplace(ViewWord(viewDescriptors_[0]), 0);
  version_ = 1;
  fullView = TextureViewKey(viewDescriptors_[0], 0, info_.mipmap_level_count);
}

Texture::Texture(
    unsigned bytes_per_image, unsigned bytes_per_row, const WMTTextureInfo &descriptor, WMT::Device device
) :
    info_(descriptor),
    bytes_per_image_(bytes_per_image),
    bytes_per_row_(bytes_per_row),
    device_(device) {

  assert(info_.type == WMTTextureType2D);
  assert(info_.mipmap_level_count == 1);
  assert(info_.array_length == 1);

  viewDescriptors_.push_back({
      .format = ORIGINAL_FORMAT(info_.pixel_format),
      .type = info_.type,
      .firstMiplevel = 0,
      .miplevelCount = 1,
      .firstArraySlice = 0,
      .arraySize = 1,
  });
  viewIndices_.emplace(ViewWord(viewDescriptors_[0]), 0);
  version_ = 1;
  fullView = TextureViewKey(viewDescriptors_[0], 0, info_.mipmap_level_count);
}

Rc<TextureAllocation>
Texture::allocate(Flags<TextureAllocationFlag> flags, WMTTextureUsage usage) {
  WMTResourceOptions options = WMTResourceHazardTrackingModeUntracked;
  WMTTextureInfo info = info_; // copy
  info.mach_port = 0;
  info.usage = WMTTextureUsage(info.usage | usage);
  if (flags.test(TextureAllocationFlag::CpuWriteCombined)) {
    options |= WMTResourceOptionCPUCacheModeWriteCombined;
  }
  if (flags.test(TextureAllocationFlag::CpuInvisible)) {
    options |= WMTResourceStorageModePrivate;
  }
  if (flags.test(TextureAllocationFlag::GpuManaged)) {
    options |= WMTResourceStorageModeManaged;
  }
  info.options = options;
  if (!bytes_per_image_ && !flags.test(TextureAllocationFlag::Shared) && memory::Lossy(device_, info))
    info.usage = WMTTextureUsage(info.usage | WMTTextureUsageLossyCompression);
  if (bytes_per_image_) {
    WMTBufferInfo buffer_info;
    buffer_info.length = bytes_per_image_;
    buffer_info.options = options;
    buffer_info.memory.set(nullptr);
#ifdef __i386__
    buffer_info.memory.set(wsi::aligned_malloc(bytes_per_image_, MULLION_PAGE_SIZE));
#endif
    auto buffer = device_.newBuffer(buffer_info);
    return new TextureAllocation(this, std::move(buffer), buffer_info.memory.get(), info, bytes_per_row_, flags);
  }
  auto texture = flags.test(TextureAllocationFlag::Shared) ? device_.newSharedTexture(info) : device_.newTexture(info);
  return new TextureAllocation(this, std::move(texture), info, flags);
}

Rc<TextureAllocation>
Texture::allocate(Flags<TextureAllocationFlag> flags, WMT::Heap heap, uint64_t heap_offset) {
  WMTResourceOptions options = WMTResourceHazardTrackingModeUntracked;
  WMTTextureInfo info = info_; // copy
  info.mach_port = 0;
  if (flags.test(TextureAllocationFlag::CpuWriteCombined)) {
    options |= WMTResourceOptionCPUCacheModeWriteCombined;
  }
  if (flags.test(TextureAllocationFlag::CpuInvisible)) {
    options |= WMTResourceStorageModePrivate;
  }
  if (flags.test(TextureAllocationFlag::GpuManaged)) {
    options |= WMTResourceStorageModeManaged;
  }
  info.options = options;
  if (!bytes_per_image_ && !flags.test(TextureAllocationFlag::Shared) && memory::Lossy(device_, info))
    info.usage = WMTTextureUsage(info.usage | WMTTextureUsageLossyCompression);
  flags.set(TextureAllocationFlag::AllocatedOnHeap);
  return new TextureAllocation(this, heap.newTexture(info, heap_offset), info, flags);
}

Rc<TextureAllocation>
Texture::allocateMemoryless(Flags<TextureAllocationFlag> flags) {
  {
    std::lock_guard<mullion::mutex> lock(materialize_mutex_);
    materialize_flags_ = flags;
  }
  WMTTextureInfo info = info_;
  info.mach_port = 0;
  info.options = WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModeMemoryless;
  info.usage = WMTTextureUsageRenderTarget;
  auto texture = device_.newTexture(info);
  if (!texture)
    return allocate(flags);
  return new TextureAllocation(this, std::move(texture), info, flags);
}

WMT::Texture
Texture::materialize() {
  if (!current_->memoryless)
    return {};
  std::lock_guard<mullion::mutex> lock(materialize_mutex_);
  if (!current_->memoryless)
    return {};
  auto alloc = allocate(materialize_flags_);
  if (!alloc || !alloc->texture())
    return {};
  // the allocation replaced stays alive with the texture: views recorded against it name it by pointer
  retired_allocation_ = rename(std::move(alloc));
  return current_->texture();
}

Rc<TextureAllocation>
Texture::import(mach_port_t mach_port) {
  Flags<TextureAllocationFlag> flags;
  WMTTextureInfo info{};
  info.mach_port = mach_port;
  auto texture = device_.newSharedTexture(info);
  // now allocation's info is populated
  // and we may check if it is consistent with texture's info (it should be)
  if (texture) {
    // doing some unnecessary checks for the sake of completeness
    if (info.options & WMTResourceStorageModeManaged) // should be always false
      flags.set(TextureAllocationFlag::GpuManaged);
    if (info.options & WMTResourceStorageModePrivate) // should be always true
      flags.set(TextureAllocationFlag::GpuPrivate);
    if (info.options & WMTResourceHazardTrackingModeUntracked)
      flags.set(TextureAllocationFlag::NoTracking);
    flags.set(TextureAllocationFlag::Shared);
    return wrap(std::move(texture), info, flags);
  }
  assert(texture && "failed to import shared texture");
  return nullptr;
}

Rc<TextureAllocation>
Texture::wrap(WMT::Reference<WMT::Texture> &&texture, const WMTTextureInfo &info, Flags<TextureAllocationFlag> flags) {
  if (!texture)
    return nullptr;
  if (!(info.usage & (WMTTextureUsageShaderWrite | WMTTextureUsageRenderTarget)))
    flags.set(TextureAllocationFlag::ShaderReadonly);
  return new TextureAllocation(this, std::move(texture), info, flags);
}

TextureView &
Texture::view(TextureViewKey key) {
  return view(key, current_.ptr());
}

TextureView &
Texture::view(TextureViewKey key, TextureAllocation* allocation) {
  // a view the allocation has is read without the lock (TextureAllocation::publishViews)
  if (likely(key.index < allocation->published_count_.load(std::memory_order_acquire))) {
    auto &view = *allocation->published_views_.load(std::memory_order_acquire)[key.index];
    assert(!view.awaitsMove && "a view in another layout used before its texture moved to Metal's format view");
    return view;
  }
  // read under the lock too: adding a view may move the list, though not the views it points to
  std::shared_lock<mullion::shared_mutex> lock(mutex_);
  if (unlikely(allocation->version_ != version_)) {
    lock.unlock();
    prepareAllocationViews(allocation);
    lock.lock();
  }
  auto &view = *allocation->cached_view_[key.index];
  assert(!view.awaitsMove && "a view in another layout used before its texture moved to Metal's format view");
  return view;
}

TextureViewKey Texture::checkViewUseArray(TextureViewKey key, bool isArray) {
  std::shared_lock<mullion::shared_mutex> shared_lock(mutex_);
  auto view = viewDescriptors_[key.index];
  shared_lock = {};
  static constexpr uint32_t ARRAY_TYPE_MASK = 0b0101001010;
  if (unlikely(bool((1 << uint32_t(view.type)) & ARRAY_TYPE_MASK) != isArray)) {
    // TODO: this process can be cached
    auto new_view_desc = view;
    switch (view.type) {
    case WMTTextureType1D:
      new_view_desc.type = WMTTextureType1DArray;
      new_view_desc.arraySize = 1;
      break;
    case WMTTextureType1DArray:
      new_view_desc.type = WMTTextureType1D;
      new_view_desc.arraySize = 1;
      break;
    case WMTTextureType2D:
      new_view_desc.type = WMTTextureType2DArray;
      new_view_desc.arraySize = 1;
      break;
    case WMTTextureType2DArray:
      new_view_desc.type = WMTTextureType2D;
      new_view_desc.arraySize = 1;
      break;
    case WMTTextureType2DMultisample:
      new_view_desc.type = WMTTextureType2DMultisampleArray;
      new_view_desc.arraySize = 1;
      break;
    case WMTTextureType2DMultisampleArray:
      new_view_desc.type = WMTTextureType2DMultisample;
      new_view_desc.arraySize = 1;
      break;
    case WMTTextureTypeCube:
      new_view_desc.type = WMTTextureTypeCubeArray;
      new_view_desc.arraySize = 6;
      break;
    case WMTTextureTypeCubeArray:
      new_view_desc.type = WMTTextureTypeCube;
      new_view_desc.arraySize = 6;
      break;
    default:
      return key; // should be unreachable
    }
    return createView(new_view_desc);
  }
  return key;
}

TextureViewKey Texture::checkViewUseFormat(TextureViewKey key, WMTPixelFormat format) {
  std::shared_lock<mullion::shared_mutex> shared_lock(mutex_);
  auto view = viewDescriptors_[key.index];
  shared_lock = {};
  if (unlikely(view.format != format)) {
    auto new_view_desc = view;
    new_view_desc.format = format;
    return createView(new_view_desc);
  }
  return key;
}

bool
Texture::castsLayout(WMTPixelFormat format) const {
  return Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(format))) !=
         Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(info_.pixel_format)));
}

void
Texture::deferFormatView() {
  assert(!(info_.usage & WMTTextureUsagePixelFormatView));
  format_view_.store(FormatView::Deferred, std::memory_order_release);
}

bool
Texture::castsWithoutFormatView(WMTPixelFormat format) const {
  return format_view_.load(std::memory_order_acquire) != FormatView::Fixed && castsLayout(format);
}

Rc<TextureAllocation>
Texture::formatViewMove() {
  if (format_view_.load(std::memory_order_relaxed) != FormatView::Deferred)
    return {};
  std::unique_lock<mullion::shared_mutex> lock(mutex_);
  // the second allocation stays within the working set as the first did (memory::Admit); refused, it is one without a
  // texture, as when Metal cannot make it
  WMTTextureInfo info = info_;
  info.usage = WMTTextureUsage(info.usage | WMTTextureUsagePixelFormatView);
  if (!memory::Admit(device_, [&] { return device_.heapTextureSizeAndAlign(info).size; }))
    return new TextureAllocation(this, WMT::Reference<WMT::Texture>(), info, current_->flags());
  auto moved = allocate(current_->flags(), WMTTextureUsagePixelFormatView);
  if (moved->texture())
    format_view_.store(FormatView::Moved, std::memory_order_release);
  return moved;
}

Rc<TextureAllocation>
Texture::rename(Rc<TextureAllocation> &&newAllocation) {
  Rc<TextureAllocation> old = std::move(current_);
  current_ = std::move(newAllocation);
  return old;
}

Rc<TextureAllocation>
Texture::rename(Rc<TextureAllocation> &&newAllocation, std::vector<TextureViewRef> &retiredViews) {
  // view indices belong to this texture; encoded commands retain the old views until the chunk completes
  for (auto &view : newAllocation->cached_view_)
    retiredViews.push_back(std::move(view));
  newAllocation->cached_view_.clear();
  newAllocation->published_count_.store(0, std::memory_order_release);
  newAllocation->version_ = 0;
  newAllocation->descriptor = this;
  return rename(std::move(newAllocation));
}

void Texture::incRef(){
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void Texture::decRef(){
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

RenamableTexturePool::RenamableTexturePool(
    Texture *texture, size_t capacity, Flags<TextureAllocationFlag> allocation_flags
) :
    texture_(texture),
    allocations_(capacity, nullptr),
    allocation_flags_(allocation_flags),
    capacity_(capacity) {}

void
RenamableTexturePool::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
RenamableTexturePool::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

Rc<TextureAllocation>
RenamableTexturePool::getNext(uint64_t frame) {
  if (frame > last_frame_) {
    last_frame_ = frame;
    current_index_ = 0;
  }
  auto current_index = current_index_++ % capacity_;
  if (!allocations_[current_index].ptr())
    allocations_[current_index] = texture_->allocate(allocation_flags_);
  return allocations_[current_index];
}

} // namespace mullion