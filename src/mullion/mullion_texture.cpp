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
#include "mullion_memory.hpp"
#include "mullion_residency.hpp"
#include "wsi_platform.hpp"
#include <atomic>
#include <bit>
#include <cassert>
#include <iterator>

namespace mullion {

static constexpr bool
IsArrayTexture(WMTTextureType type) {
  return type == WMTTextureType1DArray || type == WMTTextureType2DArray ||
         type == WMTTextureType2DMultisampleArray || type == WMTTextureTypeCubeArray;
}

TextureView::TextureView(TextureAllocation *allocation) :
    texture(allocation->texture()),
    gpuResourceID(allocation->gpuResourceID),
    allocation(allocation),
    key(allocation->descriptor->fullView) {}

TextureView::TextureView(TextureAllocation *allocation, TextureViewKey key) :
    gpuResourceID(0), allocation(allocation), key(key) {
  texture = allocation->texture().newTextureView(
      WMTPixelFormat(key.format), WMTTextureType(key.type), key.mip_start, key.mip_end - key.mip_start,
      key.array_start, key.array_end - key.array_start,
      {WMTTextureSwizzleRed, WMTTextureSwizzleGreen, WMTTextureSwizzleBlue, WMTTextureSwizzleAlpha}, gpuResourceID
  );
}

TextureAllocation::TextureAllocation(
    Texture *descriptor, WMT::Device device, const WMTTextureInfo &info, unsigned bytes_per_row,
    unsigned bytes_per_image, Flags<TextureAllocationFlag> flags
) :
    descriptor(descriptor),
    mappedMemory(nullptr),
    gpuResourceID(0),
    machPort(0),
    formatView(info.usage & WMTTextureUsagePixelFormatView),
    fenceTrackers(descriptor->trackedSubresources(flags)),
    flags_(flags) {
  WMTBufferInfo backing{.length = bytes_per_image, .options = info.options};
#ifdef __i386__
  auto pages = AllocateBufferPages(backing);
  if (!pages)
    throw std::bad_alloc();
  buffer_ = residency::WrapBuffer(device, backing, std::move(pages));
#else
  buffer_ = device.newBuffer(backing);
#endif
  if (!buffer_)
    throw std::bad_alloc();
  mappedMemory = backing.memory.get();
  auto info_copy = info;
  obj_ = buffer_.newTexture(info_copy, 0, bytes_per_row);
  gpuResourceID = info_copy.gpu_resource_id;
  kept_.Keep(buffer_);
};

TextureAllocation::TextureAllocation(
    Texture *descriptor, WMT::Reference<WMT::Texture> &&texture, const WMTTextureInfo &textureDescriptor,
    Flags<TextureAllocationFlag> flags
) :
    descriptor(descriptor),
    mappedMemory(nullptr),
    gpuResourceID(textureDescriptor.gpu_resource_id),
    machPort(textureDescriptor.mach_port),
    formatView(textureDescriptor.usage & WMTTextureUsagePixelFormatView),
    fenceTrackers(descriptor->trackedSubresources(flags)),
    obj_(std::move(texture)),
    flags_(flags) {
  // left to the encoders to name: a placed texture, whose whole heap the set would wire, a sparse one, which no set
  // holds, a shared one, whose share ends with its last release and not when the set lets go of it, and one whose
  // hazards Metal tracks (another process or API made it), which it does by useResource alone
  if (!flags.test(TextureAllocationFlag::AllocatedOnHeap) && !flags.test(TextureAllocationFlag::Shared) &&
      !textureDescriptor.placement_sparse_page_size &&
      (textureDescriptor.options & WMTResourceHazardTrackingModeUntracked))
    kept_.Keep(obj_);
};

void
TextureAllocation::free(){
  if (recycler && recycler->recycle(this))
    return;
  delete this;
};

void
TextureAllocation::rebind(Texture &owner) noexcept {
  assert(fenceTrackers.size() == owner.trackedSubresources(flags_));
  for (auto &slot : first_)
    slot.store(nullptr, std::memory_order_relaxed);
  extra_.store(nullptr, std::memory_order_relaxed);
  tables_.clear();
  cached_view_.clear();
  descriptor = &owner;
}

// read a slot once. another writer can publish a different key in an empty slot after that load.
std::pair<TextureAllocation::ViewSlot *, TextureView *>
TextureAllocation::findSlot(ViewTable &table, TextureViewKey key) {
  // put the first slice in the low bits before Fibonacci hashing.
  uint64_t hash = std::rotr(uint64_t(key), 36) * 0x9e3779b97f4a7c15ull;
  auto mask = table.size() - 1;
  size_t index = hash >> (64 - std::countr_zero(table.size()));
  for (;;) {
    auto &slot = table[index];
    auto view = slot.load(std::memory_order_acquire);
    if (!view || view->key == key)
      return {&slot, view};
    index = (index + 1) & mask;
  }
}

TextureView *
TextureAllocation::findView(TextureViewKey key) const {
  if (auto table = extra_.load(std::memory_order_acquire))
    return findSlot(*table, key).second;
  for (auto &slot : first_) {
    auto view = slot.load(std::memory_order_acquire);
    if (!view || view->key == key)
      return view;
  }
  return nullptr;
}

void
TextureAllocation::publishView(TextureView &view) {
  auto count = cached_view_.size();
  if (count <= inline_views) {
    first_[count - 1].store(&view, std::memory_order_release);
    return;
  }
  auto table = extra_.load(std::memory_order_relaxed);
  if (!table || count * 2 > table->size()) {
    auto &larger = tables_.emplace_front(std::bit_ceil(count * 2));
    for (auto &entry : cached_view_)
      findSlot(larger, entry->key).first->store(entry.ptr(), std::memory_order_relaxed);
    extra_.store(&larger, std::memory_order_release);
    return;
  }
  findSlot(*table, view.key).first->store(&view, std::memory_order_release);
}

TextureViewKey
Texture::createView(TextureViewDescriptor const &descriptor) {
  return TextureViewKey(descriptor, miplevelCount());
}

unsigned
Texture::trackedSubresources(Flags<TextureAllocationFlag> flags) const {
  if (model_ == CommandModel::Explicit)
    return 0;
  return flags.test(TextureAllocationFlag::ShaderReadonly) ? 1 : arrayLength() * miplevelCount();
}

Texture::Texture(const WMTTextureInfo &descriptor, WMT::Device device, CommandModel model) :
    model_(model),
    info_(descriptor),
    device_(device) {

  fullView = createView({
      .format = ORIGINAL_FORMAT(info_.pixel_format),
      .type = info_.type,
      .firstMiplevel = 0,
      .miplevelCount = info_.mipmap_level_count,
      .firstArraySlice = 0,
      .arraySize = arrayLength(),
  });
}

Texture::Texture(
    unsigned bytes_per_image, unsigned bytes_per_row, const WMTTextureInfo &descriptor, WMT::Device device
) :
    Texture(descriptor, device) {
  assert(info_.type == WMTTextureType2D);
  assert(info_.mipmap_level_count == 1);
  assert(info_.array_length == 1);
  bytes_per_image_ = bytes_per_image;
  bytes_per_row_ = bytes_per_row;
}

WMTTextureInfo
Texture::allocationInfo(Flags<TextureAllocationFlag> flags, WMTTextureUsage usage) const {
  WMTTextureInfo info = info_;
  info.mach_port = 0;
  info.usage = WMTTextureUsage(info.usage | usage);
  info.options = WMTResourceHazardTrackingModeUntracked;
  if (flags.test(TextureAllocationFlag::CpuWriteCombined))
    info.options |= WMTResourceOptionCPUCacheModeWriteCombined;
  if (flags.test(TextureAllocationFlag::CpuInvisible))
    info.options |= WMTResourceStorageModePrivate;
  if (flags.test(TextureAllocationFlag::GpuManaged))
    info.options |= WMTResourceStorageModeManaged;
  if (!bytes_per_image_ && !flags.test(TextureAllocationFlag::Shared) && memory::Lossy(device_, info))
    info.usage = WMTTextureUsage(info.usage | WMTTextureUsageLossyCompression);
  return info;
}

Rc<TextureAllocation>
Texture::allocate(Flags<TextureAllocationFlag> flags, WMTTextureUsage usage) {
  WMTTextureInfo info = allocationInfo(flags, usage);
  if (bytes_per_image_)
    return new TextureAllocation(this, device_, info, bytes_per_row_, bytes_per_image_, flags);
  auto texture = flags.test(TextureAllocationFlag::Shared) ? device_.newSharedTexture(info) : device_.newTexture(info);
  return new TextureAllocation(this, std::move(texture), info, flags);
}

Rc<TextureAllocation>
Texture::allocate(Flags<TextureAllocationFlag> flags, WMT::Heap heap, uint64_t heap_offset) {
  WMTTextureInfo info = allocationInfo(flags, WMTTextureUsageUnknown);
  flags.set(TextureAllocationFlag::AllocatedOnHeap);
  return new TextureAllocation(this, heap.newTexture(info, heap_offset), info, flags);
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
Texture::view(TextureViewKey key, TextureAllocation *allocation) {
  if (auto view = allocation->findView(key))
    return *view;
  return makeAllocationView(key, allocation);
}

TextureView &
Texture::makeAllocationView(TextureViewKey key, TextureAllocation *allocation) {
  std::unique_lock lock(mutex_);
  if (auto view = allocation->findView(key))
    return *view;
  assert(allocation->formatView || !castsWithoutFormatView(WMTPixelFormat(key.format)));
  auto &view = allocation->cached_view_.emplace_back(TextureViewRef(
      key == fullView ? new TextureView(allocation) : new TextureView(allocation, key)
  ));
  allocation->publishView(*view);
  return *view;
}

TextureView &
Texture::shaderView(TextureViewKey key, bool array) {
  auto type = WMTTextureType(key.type);
  if (likely(IsArrayTexture(type) == array))
    return view(key);
  switch (type) {
  case WMTTextureType1D:
  case WMTTextureType1DArray:
    key.type = array ? WMTTextureType1DArray : WMTTextureType1D;
    break;
  case WMTTextureType2D:
  case WMTTextureType2DArray:
    key.type = array ? WMTTextureType2DArray : WMTTextureType2D;
    break;
  case WMTTextureType2DMultisample:
  case WMTTextureType2DMultisampleArray:
    key.type = array ? WMTTextureType2DMultisampleArray : WMTTextureType2DMultisample;
    break;
  case WMTTextureTypeCube:
  case WMTTextureTypeCubeArray:
    key.type = array ? WMTTextureTypeCubeArray : WMTTextureTypeCube;
    break;
  default:
    return view(key);
  }
  key.array_end = key.array_start + (type == WMTTextureTypeCube || type == WMTTextureTypeCubeArray ? 6 : 1);
  return view(key);
}

TextureViewKey
Texture::checkViewUseFormat(TextureViewKey key, WMTPixelFormat format) {
  key.format = format;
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

bool
Texture::queueFormatViewMove(std::vector<std::pair<Rc<Texture>, Rc<TextureAllocation>>> &moves) {
  if (format_view_.load(std::memory_order_relaxed) != FormatView::Deferred)
    return true;
  std::unique_lock<mullion::shared_mutex> lock(mutex_);
  WMTTextureInfo info = info_;
  info.usage = WMTTextureUsage(info.usage | WMTTextureUsagePixelFormatView);
  if (!memory::Admit(device_, [&] { return device_.heapTextureSizeAndAlign(info).size; }))
    return false;
  auto moved = allocate(current_->flags(), WMTTextureUsagePixelFormatView);
  if (!moved->texture())
    return false;
  moves.emplace_back(this, std::move(moved));
  format_view_.store(FormatView::Moved, std::memory_order_release);
  return true;
}

Rc<TextureAllocation>
Texture::rename(Rc<TextureAllocation> &&newAllocation) {
  Rc<TextureAllocation> old = std::move(current_);
  current_ = std::move(newAllocation);
  return old;
}

Rc<TextureAllocation>
Texture::rename(Rc<TextureAllocation> &&newAllocation, std::vector<TextureViewRef> &retiredViews) {
  // sequential presentation rotates live back buffers. the chunk owns every old view until its commands finish.
  auto &views = newAllocation->cached_view_;
  retiredViews.insert(retiredViews.end(), std::make_move_iterator(views.begin()), std::make_move_iterator(views.end()));
  newAllocation->rebind(*this);
  return rename(std::move(newAllocation));
}

RenamableTexturePool::RenamableTexturePool(
    Texture *texture, size_t capacity, Flags<TextureAllocationFlag> allocation_flags
) :
    texture_(texture),
    allocations_(capacity, nullptr),
    allocation_flags_(allocation_flags),
    capacity_(capacity) {}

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
