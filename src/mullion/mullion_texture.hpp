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
#include "mullion_residency.hpp"
#include "mullion_allocation.hpp"
#include "rc/util_rc_ptr.hpp"
#include "mullion_buffer.hpp"
#include "thread.hpp"
#include "util_flags.hpp"
#include "util_svector.hpp"
#include <unordered_map>

namespace mullion {

enum class TextureAllocationFlag : uint32_t {
  GpuReadonly = 0,
  NoTracking = 0,
  GpuPrivate = 1,
  CpuInvisible = 1,
  CpuWriteCombined = 2,
  OwnedByCommandList = 3,
  GpuManaged = 4,
  Shared = 5,
  ShaderReadonly = 6,
  AllocatedOnHeap = 7,
};

struct TextureViewDescriptor {
  WMTPixelFormat format    : 24;
  WMTTextureType type      : 8;
  uint32_t firstMiplevel   : 4 = 0;
  uint32_t miplevelCount   : 4 = 1;
  uint32_t firstArraySlice : 12 = 0;
  uint32_t arraySize       : 12 = 1;
};

struct TextureViewKey {
  union {
    struct {
      uint64_t index       : 28;
      uint64_t mip_count   : 4;
      uint64_t mip_start   : 4;
      uint64_t array_start : 12;
      uint64_t mip_end     : 4;
      uint64_t array_end   : 12;
    };
    uint64_t impl_;
  };

  TextureViewKey() {
    impl_ = 0;
  }
  TextureViewKey(const TextureViewDescriptor &descriptor, unsigned index, unsigned total_mip_count) {
    mip_start = descriptor.firstMiplevel;
    array_start = descriptor.firstArraySlice;
    mip_end = descriptor.firstMiplevel + descriptor.miplevelCount;
    array_end = descriptor.firstArraySlice + descriptor.arraySize;
    mip_count = total_mip_count;
    this->index = index;
  }
  TextureViewKey(uint64_t impl) {
    impl_ = impl;
  }
  operator uint64_t() const {
    return impl_;
  }
};

class Texture;
class TextureAllocation;

// takes an allocation whose last reference went, which no work in flight names any more (its commands retain what
// they use: ArgumentEncodingContext::retainAllocation), to give it to a texture of the same description later:
// Direct3D 11's pool of released render targets (D3D11TexturePool)
class TextureRecycler {
public:
  virtual ~TextureRecycler() = default;
  // true where the recycler keeps it, holding a reference again
  virtual bool recycle(TextureAllocation *allocation) = 0;
};

class TextureView {
public:
  virtual ~TextureView() {};

  void incRef();
  void decRef();

  WMT::Reference<WMT::Texture> texture;
  uint64_t gpuResourceID;
  MULLION_RESOURCE_RESIDENCY_STATE residency{};
  TextureAllocation *allocation; // `TextureAllocation` holds strong reference to `TextureView`
  TextureViewKey key;
  // no Metal view: one in another layout of an allocation without Metal's format view, of a texture that moves to an
  // allocation with it before the view's first use (Texture::deferFormatView)
  bool awaitsMove = false;
  const bool isArray;

  TextureView(const TextureView &) = delete;
  TextureView(TextureView &&) = delete;
  TextureView &operator=(const TextureView &) = delete;
  TextureView &operator=(TextureView &&) = delete;
  TextureView(TextureAllocation *allocation);
  TextureView(TextureAllocation *allocation, unsigned index, TextureViewDescriptor descriptor);
  TextureView(TextureAllocation *allocation, unsigned index, TextureViewDescriptor descriptor, std::nullptr_t);

private:
  std::atomic<uint32_t> refcount_ = {0u};
};

class TextureViewRef : public Rc<TextureView> {
public:
  using Rc<TextureView>::Rc;

  WMT::Texture
  texture() const {
    if (!*this)
      return {};
    return ptr()->texture;
  }

  TextureViewRef &
  operator=(TextureView &ref) {
    return (*this = &ref);
  }
};

class TextureAllocation final : public Allocation {
  friend class Texture;

  /**
   * notes on thread-safety:
   * all states in `TextureAllocation` is either immutable or only accessed by `mullion-encode-thread`
   */

public:

  WMT::Texture texture() const {
    return obj_;
  }

  Flags<TextureAllocationFlag>
  flags() const {
    return flags_;
  }

  Texture *descriptor;
  void *mappedMemory;
  uint64_t gpuResourceID;
  mach_port_t machPort;
  // made with Metal's format view (WMTTextureUsagePixelFormatView)
  bool formatView;
  small_vector<GenericAccessTracker, 1> fenceTrackers;

  // the old texture is idle or its queued commands already own the views
  void rebind(Texture &owner) noexcept;

private:
  TextureAllocation(
      Texture *descriptor, WMT::Device device, const WMTTextureInfo &info, unsigned bytes_per_row,
      unsigned bytes_per_image, Flags<TextureAllocationFlag> flags
  );
  TextureAllocation(
      Texture *descriptor, WMT::Reference<WMT::Texture> &&texture, const WMTTextureInfo &textureDescriptor,
      Flags<TextureAllocationFlag> flags
  );

  void free();

  TextureAllocation(const TextureAllocation &) = delete;
  TextureAllocation(TextureAllocation &&) = delete;

#ifdef __i386__
  BufferPages pages_;
#endif
  WMT::Reference<WMT::Buffer> buffer_;
  WMT::Reference<WMT::Texture> obj_;
  Flags<TextureAllocationFlag> flags_;
  small_vector<TextureViewRef, 4> cached_view_;
  // cached_view_'s views as an array Texture::view reads without the texture's lock: every view an encoder looks up
  // took a shared lock (two calls into ntdll), 15% of the encoding thread's time for a draw a texture. a view is added
  // under the lock, written past the count readers use and then counted; a longer array is made by doubling, and the
  // ones before it are kept until the allocation goes, so a reader never reads freed memory
  std::atomic<TextureView *const *> published_views_{nullptr};
  std::atomic<uint32_t> published_count_{0};
  uint32_t published_capacity_ = 0;
  std::vector<std::unique_ptr<TextureView *[]>> published_arrays_;

  void publishViews();
  bool kept_ = false; // in the residency heartbeat's set

public:
  // where the allocation goes when its last reference does, instead of being freed, with the description a texture
  // taking it again has and the memory it counts for
  std::shared_ptr<TextureRecycler> recycler;
  WMTTextureInfo recycle_info{};
  uint64_t recycle_size = 0;
};

class Texture {

public:
  uint32_t refCount() const { return refcount_.load(); }
  void incRef();
  void decRef();

  TextureViewKey createView(TextureViewDescriptor const &descriptor);

  constexpr TextureAllocation *
  current() {
    return current_.ptr();
  }

  const WMTTextureInfo &info() const { return info_; }

  WMTTextureType
  textureType() const {
    return info_.type;
  }

  WMTPixelFormat
  pixelFormat() const {
    return info_.pixel_format;
  }

  WMTTextureType
  textureType(TextureViewKey view) {
    std::shared_lock<mullion::shared_mutex> lock(mutex_);
    return viewDescriptors_[view.index].type;
  }

  WMTPixelFormat
  pixelFormat(TextureViewKey view) {
    std::shared_lock<mullion::shared_mutex> lock(mutex_);
    return viewDescriptors_[view.index].format;
  }

  WMTTextureUsage
  usage() const {
    return info_.usage;
  }

  bool
  isSparse() const {
    return info_.placement_sparse_page_size != 0;
  }

  unsigned
  sampleCount() const {
    return info_.sample_count;
  }

  unsigned
  width() const {
    return info_.width;
  }

  unsigned
  height() const {
    return info_.height;
  }

  unsigned
  depth() const {
    return info_.depth;
  }

  unsigned
  width(TextureViewKey view) {
    return std::max(info_.width >> view.mip_start, 1u);
  }

  unsigned
  height(TextureViewKey view) {
    return std::max(info_.height >> view.mip_start, 1u);
  }

  unsigned
  depth(TextureViewKey view) const {
    return std::max(info_.depth >> view.mip_start, 1u);
  }

  /**
  \warning for cube texture, this would be multiple of 6.
  */
  unsigned
  arrayLength() const {
    switch (info_.type) {
    case WMTTextureTypeCubeArray:
    case WMTTextureTypeCube:
      return info_.array_length * 6;
    default:
      break;
    }
    return info_.array_length;
  }

  unsigned
  arrayLength(TextureViewKey view) {
    return view.array_end - view.array_start;
  }

  unsigned
  miplevelCount() const {
    return info_.mipmap_level_count;
  }

  TextureViewKey fullView;
  Rc<Texture> chroma;
  // the 2D array shaders write the samples of a multisample texture through, a layer per slice and sample (SM 6.7's
  // writable MSAA textures, SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT); on that array, how many samples a slice has
  Rc<Texture> planes;
  uint32_t plane_count = 0;
  // the first incompatible view creates a format copy, leaving the original compressed.
  // the descriptor writer publishes it once, after registration and before any queue can use it.
  Texture *castTwin() const {
    return cast_published_.load(std::memory_order_acquire) ? cast_twin_.ptr() : nullptr;
  }
  void publishCastTwin(Rc<Texture> &&twin) noexcept {
    assert(!cast_twin_);
    twin->cast_owner_ = this;
    cast_twin_ = std::move(twin);
    cast_published_.store(true, std::memory_order_release);
  }
  void markCastWrite() const {
    if (cast_owner_)
      cast_owner_->cast_twin_dirty.store(CastWrite::Twin, std::memory_order_release);
    else if (castTwin())
      cast_twin_dirty.store(CastWrite::Main, std::memory_order_release);
  }
  enum class CastWrite : uint8_t { Synced, Main, Twin };
  mutable std::atomic<CastWrite> cast_twin_dirty{CastWrite::Synced};
  mutable std::atomic<bool> main_writable{false};
  mutable std::atomic<bool> cast_twin_writable{false};
  Rc<Buffer> render_buffer;
  uint32_t render_buffer_offset = 0;

  Texture *
  plane(unsigned index) {
    return index && chroma ? chroma.ptr() : this;
  }
  // the most detailed level a shader samples (ID3D11DeviceContext::SetResourceMinLOD), as of the commands encoded
  float minLOD = 0;
  // its samples all lie at the pixel center (D3D11_CENTER_MULTISAMPLE_PATTERN, D3D11.3 19.2.4.1)
  bool centered = false;
  // each of its samples is two of the resource's (RasterSampleCount)
  bool paired = false;
  // a private color target has one subresource and no way to share or alias its storage
  enum class Storage : uint8_t { Ordinary, Aliasable, PrivateColor, PrivateSampled } storage = Storage::Ordinary;

  // `usage`: more than the texture's own
  Rc<TextureAllocation> allocate(Flags<TextureAllocationFlag> flags, WMTTextureUsage usage = WMTTextureUsageUnknown);
  Rc<TextureAllocation> allocate(Flags<TextureAllocationFlag> flags, WMT::Heap heap, uint64_t heap_offset = 0);

  // a texture made without Metal's format view, which costs its lossless compression, though a view of it may cast
  // across layouts (its typeless family's): the first such view makes an allocation with the usage, which a context
  // moves the texture to before the view's first use (MTLD3D11Device::PrepareFormatView), and meanwhile an allocation
  // without the usage makes no such view
  void deferFormatView();
  // whether a view in `format` may need a new allocation with format-view usage
  bool castsWithoutFormatView(WMTPixelFormat format) const;
  // the caller serializes the queue. a failed allocation leaves the move deferred
  bool queueFormatViewMove(std::vector<std::pair<Rc<Texture>, Rc<TextureAllocation>>> &moves);
  Rc<TextureAllocation> import(mach_port_t mach_port);
  // an allocation of a Metal texture another API made, of this texture's description (D3D11On12's wrapped resources)
  Rc<TextureAllocation> wrap(WMT::Reference<WMT::Texture> &&texture, const WMTTextureInfo &info, Flags<TextureAllocationFlag> flags);

  TextureView &view(TextureViewKey key);
  TextureView &view(TextureViewKey key, TextureAllocation *allocation);

  TextureView &shaderView(TextureViewKey key, bool array);
  TextureViewKey checkViewUseFormat(TextureViewKey key, WMTPixelFormat format);

  Rc<TextureAllocation> rename(Rc<TextureAllocation> &&newAllocation);
  Rc<TextureAllocation> rename(Rc<TextureAllocation> &&newAllocation, std::vector<TextureViewRef> &retiredViews);

  Texture(const WMTTextureInfo &info, WMT::Device device);

  Texture(unsigned bytes_per_image, unsigned bytes_per_row, const WMTTextureInfo &info, WMT::Device device);

private:
  void prepareAllocationViews(TextureAllocation* allocation);
  Rc<Texture> cast_twin_;
  Texture *cast_owner_ = nullptr;
  std::atomic<bool> cast_published_{false};
  // a view in another layout than the texture's own, not its sRGB twin, needs Metal's format view
  bool castsLayout(WMTPixelFormat format) const;

  enum class FormatView : uint8_t { Fixed, Deferred, Moved };
  std::atomic<FormatView> format_view_ = FormatView::Fixed;

  WMTTextureInfo info_;
  unsigned bytes_per_image_ = 0;
  unsigned bytes_per_row_ = 0;

  Rc<TextureAllocation> current_;
  std::atomic<uint32_t> refcount_ = {0u};

  small_vector<TextureViewDescriptor, 4> viewDescriptors_;
  // each of viewDescriptors_ by its fields as one word (ViewWord), which createView finds a view it has by
  std::unordered_map<uint64_t, uint32_t> viewIndices_;
  mullion::shared_mutex mutex_;
  WMT::Device device_;
};

class RenamableTexturePool {
public:
  void incRef();
  void decRef();
  Rc<TextureAllocation> getNext(uint64_t frame_);

  RenamableTexturePool(Texture *texture, size_t capacity,Flags<TextureAllocationFlag> allocation_flags);

private:
  Rc<Texture> texture_;
  std::vector<Rc<TextureAllocation>> allocations_;
  uint64_t last_frame_ = 0;
  Flags<TextureAllocationFlag> allocation_flags_;
  unsigned capacity_;
  unsigned current_index_ = 0;
  std::atomic<uint32_t> refcount_ = {0u};
};

} // namespace mullion
