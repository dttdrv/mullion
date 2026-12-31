// what every object of Direct3D 9's has in common: a reference count that frees
// it with its last reference (IUnknown), and the conversions between the
// formats and presentation intervals D3D9 names and the ones DXGI and D3D11 do.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include "../mullion/mullion_swizzled_format.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>
#include "log/log.hpp"
#include "util_math.hpp"
#include "util_string.hpp"

#define ERR_ONCE(...)                                              \
  do {                                                             \
    static std::atomic_flag shown;                                 \
    if (!shown.test_and_set(std::memory_order_relaxed))            \
      ERR(__VA_ARGS__);                                            \
  } while (false)

namespace mullion::d3d9 {

using Microsoft::WRL::ComPtr;

// the key of a fixed-function program or a state object is hashed by its bytes
template <typename Key> struct FixedKeyHash {
  static_assert(std::has_unique_object_representations_v<Key>);
  size_t
  operator()(const Key &key) const {
    return std::hash<std::string_view>{}({reinterpret_cast<const char *>(&key), sizeof(key)});
  }
};

// The count an object's interfaces share, freed with its last reference, as IUnknown's Release frees it. A second,
// private count is the library's own: a child of the D3D9 device holds one on the device, so a resource that the
// application kept can outlive the application's device reference without the two keeping each other alive. The last
// public reference calls on_last_reference first, where the device lets go of the children it owned; the object is
// then freed when both counts are zero.
class Object9 {
public:
  Object9() = default;
  Object9(const Object9 &) = delete;
  Object9 &operator=(const Object9 &) = delete;

  ULONG AddRef() {
    const ULONG now = ++references_;
    // the application's first reference on an implicit object is what gives it its device reference (Wine's
    // test_refcount: the Get that hands the object out is what the device's count rises with)
    if (implicit_.load() && now == 1)
      on_implicit_acquire();
    return now;
  }

  // the references an application has on the object, apart from the private ones this build's objects hold on their
  // parents: a call that needs the application to have released a resource (Reset on its swap chain) counts these
  ULONG public_references() const {
    return references_.load();
  }

  ULONG Release() {
    ULONG remaining = references_.load();
    while (remaining) {
      if (references_.compare_exchange_weak(remaining, remaining - 1))
        break;
    }
    // D3D9's implicit objects live at reference count 0: a Release that finds one there returns 0 without
    // underflowing, as the reference D3D9 returns does
    if (!remaining)
      return 0;
    remaining--;
    if (!remaining) {
      if (implicit_.load()) {
        // the application's last reference gives up the device reference the first one took, and the object stays:
        // the device frees its implicit chain and back buffer with itself
        on_implicit_release();
        return 0;
      }
      // on_last_reference may unbind and ReleasePrivate; that must not delete underneath this Release
      releasing_public_ = true;
      on_last_reference();
      releasing_public_ = false;
      // an object the device keeps in a cache (SetFVF's declarations) is freed by that cache, and one the device bound
      // (a render target or depth-stencil surface) is kept alive by the private reference the device holds: the
      // application's last reference frees only an object no one else holds
      if (!device_owned_ && !private_references_.load())
        delete this;
    }
    return remaining;
  }

  // a cached object whose public reference count may reach zero while the device still uses it
  void set_device_owned(bool owned) { device_owned_ = owned; }
  void destroy_device_owned() {
    device_owned_ = false;
    if (!references_.load())
      delete this;
  }

  // an object D3D9 makes at reference count 0: the implicit swap chain and its back and depth-stencil surfaces. It is
  // not freed by a public Release, and its first public reference adds the one device reference it holds until its last
  // public reference goes (Wine's test_refcount, device.c:1540)
  void set_implicit() {
    implicit_ = true;
    references_.store(0);
  }

  // the device frees an implicit object with itself, whatever public references the application still has
  void destroy_implicit() {
    implicit_ = false;
    delete this;
  }

  // D3D9Ex Reset: an application-held implicit surface becomes a normal object (Wine test_backbuffer_resize).
  void clear_implicit() { implicit_ = false; }

  bool implicit() const { return implicit_.load(); }

  void AddRefPrivate() { ++private_references_; }

  ULONG ReleasePrivate() {
    ULONG remaining = private_references_.load();
    if (!remaining) {
      // Implicit objects (chain back buffers, auto depth-stencil) live until destroy_implicit, even at public 0.
      // While public Release runs on_last_reference, that path owns final deletion — do not delete here.
      if (!references_.load() && !implicit_.load() && !device_owned_ && !releasing_public_)
        delete this;
      return 0;
    }
    remaining = --private_references_;
    if (!remaining && !references_.load() && !implicit_.load() && !device_owned_ && !releasing_public_)
      delete this;
    return remaining;
  }

protected:
  virtual ~Object9() = default;
  // the last public reference is gone: an object that owns children lets go of them here, before its own private
  // reference is dropped (the device's children hold private references on it)
  virtual void on_last_reference() {}
  // an implicit object's public reference count crossed 0->1 or 1->0: its device reference is taken or given back
  virtual void on_implicit_acquire() {}
  virtual void on_implicit_release() {}

private:
  std::atomic<ULONG> references_{1};
  std::atomic<ULONG> private_references_{0};
  std::atomic<bool> device_owned_{false};
  std::atomic<bool> implicit_{false};
  // true while Object9::Release runs on_last_reference (unbind may ReleasePrivate without deleting)
  bool releasing_public_ = false;
};

// a D3D9 resource's private data (IDirect3DResource9::SetPrivateData and its siblings): bytes by GUID, or an IUnknown
// that the resource holds a reference on. D3DSPD_IUNKNOWN stores the pointer the caller passed, AddRef'd; GetPrivateData
// returns it AddRef'd, so the caller releases it as it would any COM pointer.
// what a lock points into starts 16 bytes aligned, as on Windows (Wine device.c test_vertex_buffer_alignment): a game
// may write it with aligned SSE stores, and a 32-bit heap aligns to 8
template <typename T> struct LockAllocator {
  using value_type = T;
  static constexpr std::align_val_t alignment{16};

  LockAllocator() = default;
  template <typename U> LockAllocator(const LockAllocator<U> &) {}

  T *allocate(size_t count) {
    return static_cast<T *>(::operator new(count * sizeof(T), alignment));
  }
  void deallocate(T *memory, size_t) {
    ::operator delete(memory, alignment);
  }
  bool operator==(const LockAllocator &) const = default;
};

using LockBytes = std::vector<char, LockAllocator<char>>;

struct GuidLess {
  bool operator()(const GUID &a, const GUID &b) const {
    return std::memcmp(&a, &b, sizeof(GUID)) < 0;
  }
};

class PrivateData9 {
public:
  PrivateData9() = default;
  PrivateData9(const PrivateData9 &) = delete;
  PrivateData9 &operator=(const PrivateData9 &) = delete;
  ~PrivateData9() {
    for (auto &pair : data_)
      if (pair.second.unknown)
        pair.second.unknown->Release();
  }

  HRESULT set(REFGUID guid, const void *data, DWORD size, DWORD flags) {
    std::lock_guard<std::mutex> lock(mutex_);
    if ((flags & D3DSPD_IUNKNOWN) && (!data || size != sizeof(IUnknown *)))
      return D3DERR_INVALIDCALL;
    if (!(flags & D3DSPD_IUNKNOWN) && size && !data)
      return D3DERR_INVALIDCALL;

    Entry &entry = data_[guid];
    if (entry.unknown)
      entry.unknown->Release();
    entry = {};
    if (flags & D3DSPD_IUNKNOWN) {
      // D3DSPD_IUNKNOWN's data is the IUnknown itself, not a pointer to the pointer: Wine's device test passes a
      // stack object's address and reads the same pointer back from GetPrivateData
      entry.unknown = static_cast<IUnknown *>(const_cast<void *>(data));
      if (entry.unknown)
        entry.unknown->AddRef();
      entry.size = sizeof(IUnknown *);
    } else {
      entry.bytes.assign(static_cast<const char *>(data), static_cast<const char *>(data) + size);
      entry.size = size;
    }
    return S_OK;
  }

  HRESULT get(REFGUID guid, void *data, DWORD *size) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = data_.find(guid);
    // Missing GUID: NOTFOUND even when size is NULL (Wine device.c private-data tests).
    if (found == data_.end())
      return D3DERR_NOTFOUND;
    if (!size)
      return D3DERR_INVALIDCALL;
    const Entry &entry = found->second;
    if (!data) {
      *size = entry.size;
      return S_OK;
    }
    if (*size < entry.size) {
      *size = entry.size;
      return D3DERR_MOREDATA;
    }
    if (entry.unknown) {
      *static_cast<IUnknown **>(data) = entry.unknown;
      entry.unknown->AddRef();
    } else if (entry.size) {
      std::memcpy(data, entry.bytes.data(), entry.size);
    }
    *size = entry.size;
    return S_OK;
  }

  HRESULT free(REFGUID guid) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = data_.find(guid);
    if (found == data_.end())
      return D3DERR_NOTFOUND;
    if (found->second.unknown)
      found->second.unknown->Release();
    data_.erase(found);
    return S_OK;
  }

private:
  struct Entry {
    std::vector<char> bytes;
    IUnknown *unknown = nullptr;
    DWORD size = 0;
  };

  std::map<GUID, Entry, GuidLess> data_;
  mutable std::mutex mutex_;
};

class Texture9Storage;
class Volume9Storage;
class Buffer9Storage;
class MTLD3D9VertexShader;
class MTLD3D9PixelShader;
class MTLD3D9Query;
class DeviceResourceRef;

extern const IID IID_IMTLD3D9DeviceResources;

struct IMTLD3D9Buffer;
struct IMTLD3D9Surface;
struct IMTLD3D9Texture;

struct IMTLD3D9DeviceResources {
  virtual void track_reset_target(DeviceResourceRef &target) = 0;
  virtual void release_device_ref() = 0;
  // D3D9 destroys a buffer on its last public Release even while bound: drop stream/index private refs so the
  // object can free and the device's own count can reach zero (Wine device.c test_pinned_buffers)
  virtual void unbind_buffer(IMTLD3D9Buffer *buffer) = 0;
  // the slots that hold a texture bind it again
  virtual void touch_texture(IMTLD3D9Texture *texture) = 0;

protected:
  ~IMTLD3D9DeviceResources() = default;
};

// the device borrows these links. its private reference outlives unlinking, including at the head.
class DeviceResourceRef {
  friend class MTLD3D9Device;
  using Resource = std::variant<Texture9Storage *, Volume9Storage *, Buffer9Storage *, MTLD3D9VertexShader *,
                                MTLD3D9PixelShader *, MTLD3D9Query *>;
  IMTLD3D9DeviceResources *owner_ = nullptr;
  DeviceResourceRef **previous_ = nullptr;
  DeviceResourceRef *next_ = nullptr;
  Resource resource_;

public:
  DeviceResourceRef() = default;
  DeviceResourceRef(IDirect3DDevice9 *device, Resource resource) { attach(device, resource); }
  DeviceResourceRef(const DeviceResourceRef &) = delete;
  DeviceResourceRef &operator=(const DeviceResourceRef &) = delete;

  void attach(IDirect3DDevice9 *device, Resource resource) {
    if (device && SUCCEEDED(device->QueryInterface(IID_IMTLD3D9DeviceResources, reinterpret_cast<void **>(&owner_)))) {
      resource_ = resource;
      owner_->track_reset_target(*this);
    }
  }

  // only a texture outside the default pool is attached
  void touch(IMTLD3D9Texture *texture) {
    if (owner_)
      owner_->touch_texture(texture);
  }

  ~DeviceResourceRef() {
    if (previous_) {
      *previous_ = next_;
      if (next_)
        next_->previous_ = previous_;
      owner_->release_device_ref();
    }
  }
};

// a child resource's private reference on its device: attached in the child's constructor, released when the child is
// destroyed. QueryInterface for IID_IMTLD3D9DeviceResources has already added the reference; this releases it.
class DeviceChildRef {
public:
  DeviceChildRef() = default;
  // `counted` is the reference D3D9's device count sees: every resource a Create* call makes holds one, while the
  // device's own implicit objects (the implicit chain, its back buffer, the automatic depth-stencil surface) hold the
  // private kind
  explicit DeviceChildRef(IDirect3DDevice9 *device, bool counted = false) {
    attach(device, counted);
  }
  ~DeviceChildRef() {
    detach();
  }
  DeviceChildRef(const DeviceChildRef &) = delete;
  DeviceChildRef &operator=(const DeviceChildRef &) = delete;

  void attach(IDirect3DDevice9 *device, bool counted = false) {
    detach();
    if (!device)
      return;
    if (counted) {
      device->AddRef();
      counted_device_ = device;
      return;
    }
    IMTLD3D9DeviceResources *lifetime = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_IMTLD3D9DeviceResources, reinterpret_cast<void **>(&lifetime))))
      lifetime_ = lifetime;
  }

  void detach() {
    if (counted_device_) {
      counted_device_->Release();
      counted_device_ = nullptr;
    }
    if (lifetime_) {
      lifetime_->release_device_ref();
      lifetime_ = nullptr;
    }
  }

private:
  IMTLD3D9DeviceResources *lifetime_ = nullptr;
  IDirect3DDevice9 *counted_device_ = nullptr;
};

// D3D9's identity matrix, which a device's world, view and projection transforms start as
// (IDirect3DDevice9::SetTransform: "the default transform is the identity matrix")
inline D3DMATRIX identity_matrix() {
  D3DMATRIX matrix{};
  for (int at = 0; at < 4; at++)
    matrix.m[at][at] = 1.0f;
  return matrix;
}

// vendor formats use four-character codes outside the D3DFORMAT enumerators
inline constexpr DWORD kATI1Format = MAKEFOURCC('A', 'T', 'I', '1');
inline constexpr DWORD kATI2Format = MAKEFOURCC('A', 'T', 'I', '2');
// AMD's alpha to coverage, on and off: values of D3DRS_POINTSIZE that are no size
inline constexpr DWORD kAlphaToCoverageOn = MAKEFOURCC('A', '2', 'M', '1');
inline constexpr DWORD kAlphaToCoverageOff = MAKEFOURCC('A', '2', 'M', '0');
inline constexpr DWORD kNULLFormat = MAKEFOURCC('N', 'U', 'L', 'L');
inline constexpr DWORD kDF16Format = MAKEFOURCC('D', 'F', '1', '6');
inline constexpr DWORD kDF24Format = MAKEFOURCC('D', 'F', '2', '4');
inline constexpr DWORD kINTZFormat = MAKEFOURCC('I', 'N', 'T', 'Z');

// the DXGI format a D3D9 format's resource is made as (its storage, read back and locked as it is), DXGI_FORMAT_UNKNOWN
// when this build has none. The formats are DXVK's (d3d9_format.cpp ConvertFormatUnfixed); the channels a format reads
// in another order than its storage are to_dxgi_view_format's
inline DXGI_FORMAT to_dxgi_format(D3DFORMAT format) {
  switch (DWORD(format)) {
  case D3DFMT_X8R8G8B8:
  case D3DFMT_A8R8G8B8:
    return DXGI_FORMAT_B8G8R8A8_UNORM;
  // D3D9's A8B8G8R8 stores R, G, B, A in ascending bytes, which is DXGI's R8G8B8A8 (D3DFMT_A8R8G8B8 is the BGRA one)
  case D3DFMT_A8B8G8R8:
  case D3DFMT_X8B8G8R8:
    return DXGI_FORMAT_R8G8B8A8_UNORM;
  case D3DFMT_A2R10G10B10:
    return MULLION_FORMAT_B10G10R10A2_UNORM;
  case D3DFMT_A2B10G10R10:
    return DXGI_FORMAT_R10G10B10A2_UNORM;
  case D3DFMT_R5G6B5:
    return DXGI_FORMAT_B5G6R5_UNORM;
  case D3DFMT_X1R5G5B5:
  case D3DFMT_A1R5G5B5:
    return DXGI_FORMAT_B5G5R5A1_UNORM;
  case D3DFMT_A4R4G4B4:
  case D3DFMT_X4R4G4B4:
    return DXGI_FORMAT_B4G4R4A4_UNORM;
  case D3DFMT_A8:
    return DXGI_FORMAT_A8_UNORM;
  case D3DFMT_G16R16:
    return DXGI_FORMAT_R16G16_UNORM;
  case D3DFMT_A16B16G16R16:
    return DXGI_FORMAT_R16G16B16A16_UNORM;
  case D3DFMT_L8:
    return DXGI_FORMAT_R8_UNORM;
  case D3DFMT_A8L8:
    return DXGI_FORMAT_R8G8_UNORM;
  case D3DFMT_L16:
    return DXGI_FORMAT_R16_UNORM;
  // Bump / signed formats used by Wine visual emboss/bumpenv tests (D3DFMT_V8U8).
  case D3DFMT_V8U8:
    return DXGI_FORMAT_R8G8_SNORM;
  case D3DFMT_Q8W8V8U8:
    return DXGI_FORMAT_R8G8B8A8_SNORM;
  case D3DFMT_V16U16:
    return DXGI_FORMAT_R16G16_SNORM;
  case D3DFMT_Q16W16V16U16:
    return DXGI_FORMAT_R16G16B16A16_SNORM;
  case D3DFMT_R16F:
    return DXGI_FORMAT_R16_FLOAT;
  case D3DFMT_G16R16F:
    return DXGI_FORMAT_R16G16_FLOAT;
  case D3DFMT_A16B16G16R16F:
    return DXGI_FORMAT_R16G16B16A16_FLOAT;
  case D3DFMT_R32F:
    return DXGI_FORMAT_R32_FLOAT;
  case D3DFMT_G32R32F:
    return DXGI_FORMAT_R32G32_FLOAT;
  case D3DFMT_A32B32G32R32F:
    return DXGI_FORMAT_R32G32B32A32_FLOAT;
  // the DXT formats are the block-compressed ones D3D11 names BC1 to BC3: a game's compressed textures are uploaded as
  // the blocks they were authored as, and sampled decompressed
  case D3DFMT_DXT1:
    return DXGI_FORMAT_BC1_UNORM;
  case D3DFMT_DXT2:
  case D3DFMT_DXT3:
    return DXGI_FORMAT_BC2_UNORM;
  case D3DFMT_DXT4:
  case D3DFMT_DXT5:
    return DXGI_FORMAT_BC3_UNORM;
  // NULL, the render target format of a draw that writes depth alone (DXVK's NULL_FORMAT driver hack): a colour
  // target nothing reads
  case kNULLFormat:
    return DXGI_FORMAT_B8G8R8A8_UNORM;
  // ATI1 and ATI2 (3Dc), FOURCCs d3d9.h has no name for: BC4 and BC5
  case kATI1Format:
    return DXGI_FORMAT_BC4_UNORM;
  case kATI2Format:
    return DXGI_FORMAT_BC5_UNORM;
  // YUY2/UYVY volumes/surfaces are CPU-authored in SYSTEMMEM/SCRATCH; Metal has no Texture3D for them.
  default:
    return DXGI_FORMAT_UNKNOWN;
  }
}

// whether a format has an sRGB view, which D3DSAMP_SRGBTEXTURE samples and D3DRS_SRGBWRITEENABLE writes through: DXVK's
// formats with an sRGB Vulkan format
inline bool has_srgb_view(D3DFORMAT format) {
  switch (format) {
  case D3DFMT_A8R8G8B8:
  case D3DFMT_X8R8G8B8:
  case D3DFMT_A8B8G8R8:
  case D3DFMT_X8B8G8R8:
  case D3DFMT_DXT1:
  case D3DFMT_DXT2:
  case D3DFMT_DXT3:
  case D3DFMT_DXT4:
  case D3DFMT_DXT5:
    return true;
  default:
    return false;
  }
}

// the format a draw samples a texture through: the storage format, read with DXVK's component mapping where D3D9's
// channels are not DXGI's (a luminance's grey, the 1 a missing channel reads, an X channel's opaque alpha), and its sRGB
// sibling for D3DSAMP_SRGBTEXTURE. A value past DXGI's is a view format of this build's (mullion_swizzled_format.h)
inline UINT to_dxgi_view_format(D3DFORMAT format, bool srgb) {
  const DXGI_FORMAT base = to_dxgi_format(format);
  srgb = srgb && has_srgb_view(format);
  enum : uint32_t { Z = MullionSwizzleZero, O = MullionSwizzleOne, R = MullionSwizzleR, G = MullionSwizzleG,
                    B = MullionSwizzleB, A = MullionSwizzleA };
  switch (DWORD(format)) {
  case D3DFMT_X8R8G8B8:
  case D3DFMT_X8B8G8R8:
  case D3DFMT_X1R5G5B5:
    return mullion_swizzled_format(base, R, G, B, O, srgb);
  case D3DFMT_L8:
  case D3DFMT_L16:
    return mullion_swizzled_format(base, R, R, R, O, false);
  case D3DFMT_A8L8:
    return mullion_swizzled_format(base, R, R, R, G, false);
  case D3DFMT_V8U8:
  case D3DFMT_V16U16:
  case D3DFMT_G16R16:
  case D3DFMT_G16R16F:
  case D3DFMT_G32R32F:
    return mullion_swizzled_format(base, R, G, O, O, false);
  case D3DFMT_R16F:
  case D3DFMT_R32F:
    return mullion_swizzled_format(base, R, O, O, O, false);
  case kATI2Format:
    return mullion_swizzled_format(base, G, R, O, O, false);
  // a depth texture read as depth has it in every channel (Wine visual.c intz_test)
  case kINTZFormat:
  case kDF24Format:
    return mullion_swizzled_format(DXGI_FORMAT_R24_UNORM_X8_TYPELESS, R, R, R, R, false);
  case kDF16Format:
    return mullion_swizzled_format(DXGI_FORMAT_R16_UNORM, R, R, R, R, false);
  default:
    return mullion_swizzled_format(base, R, G, B, A, srgb);
  }
}

// the format a render target is written through: its storage, in which a blend reads the X channel as the alpha of 1 a
// target without alpha has (mullion_blend.hpp SetRenderTargetBlend; Wine visual.c test_blend)
inline DXGI_FORMAT to_dxgi_target_format(D3DFORMAT format, DXGI_FORMAT storage) {
  switch (format) {
  case D3DFMT_X8R8G8B8:
  case D3DFMT_X8B8G8R8:
  case D3DFMT_X1R5G5B5:
    return DXGI_FORMAT(mullion_swizzled_format(
        storage, MullionSwizzleR, MullionSwizzleG, MullionSwizzleB, MullionSwizzleOne, false
    ));
  default:
    return storage;
  }
}

// how many bytes a four-by-four block of a block-compressed format takes, and 0 for a format that is not one: DXT1's
// block is two colours and two bits a pixel, the others add the alpha bit masks. YUY2/UYVY are not included here —
// Wine does not enforce their block sizes on Create* (create_size_checked is false).
inline UINT block_size(D3DFORMAT format) {
  switch (DWORD(format)) {
  case D3DFMT_DXT1:
  case kATI1Format:
    return 8;
  case D3DFMT_DXT2:
  case D3DFMT_DXT3:
  case D3DFMT_DXT4:
  case D3DFMT_DXT5:
  case kATI2Format:
    return 16;
  default:
    return 0;
  }
}

// ATI1 and ATI2 are the driver's formats, and the runtime does not know their blocks: it makes them of any size and
// answers a lock with a byte a pixel, while the blocks are packed as the driver reads them (Wine device.c
// test_lockrect_offset, test_volume_blocks; DXVK LockImage)
inline bool blocks_unknown(D3DFORMAT format) {
  return DWORD(format) == kATI1Format || DWORD(format) == kATI2Format;
}

// whether a size is one the runtime makes a format of: whole blocks, where it knows them
inline bool valid_block_size(D3DFORMAT format, UINT width, UINT height) {
  return !block_size(format) || blocks_unknown(format) || !((width | height) & 3);
}

// a mip smaller than a block still owns its last block
inline bool
block_aligned(UINT start, UINT end, UINT extent) {
  return !(start % 4) && (!(end % 4) || end == extent);
}

// two pixels in four bytes, which share their chroma
inline bool packed_yuv(D3DFORMAT format) {
  return format == D3DFMT_YUY2 || format == D3DFMT_UYVY;
}

inline bool
valid_surface_rect(const RECT &rect, UINT width, UINT height, D3DFORMAT format) {
  return rect.left >= 0 && rect.top >= 0 && rect.left < rect.right && rect.top < rect.bottom &&
         UINT(rect.right) <= width && UINT(rect.bottom) <= height &&
         (!packed_yuv(format) || (!(rect.left & 1) && (!(rect.right & 1) || UINT(rect.right) == width))) &&
         (!block_size(format) ||
          (block_aligned(rect.left, rect.right, width) && block_aligned(rect.top, rect.bottom, height)));
}

// the DXGI format a D3D9 depth-stencil format is made as, DXGI_FORMAT_UNKNOWN when this build has none. D3D9's D24X8
// and D24X4S4 hold no stencil, but the depth they hold is the top 24 bits of the 32 a D24S8 surface has, which is what
// this build's depth surfaces are.
inline DXGI_FORMAT to_dxgi_depth_format(D3DFORMAT format) {
  switch (DWORD(format)) {
  case D3DFMT_D16:
  case D3DFMT_D16_LOCKABLE:
  case kDF16Format:
    return DXGI_FORMAT_D16_UNORM;
  case D3DFMT_D24X8:
  case D3DFMT_D24X4S4:
  case D3DFMT_D24S8:
  case D3DFMT_D24FS8:
  case kINTZFormat:
  case kDF24Format:
    return DXGI_FORMAT_D24_UNORM_S8_UINT;
  case D3DFMT_D32:
  case D3DFMT_D32F_LOCKABLE:
    return DXGI_FORMAT_D32_FLOAT;
  default:
    return DXGI_FORMAT_UNKNOWN;
  }
}

// the FOURCC depth formats a shader reads the depth of (INTZ, DF16, DF24), where a sampled D16 or D24S8 texture is
// compared against instead (a hardware shadow map); DXVK d3d9_format.h IsDepthFormat and its fetch4/shadow handling
inline bool is_depth_fetch_format(D3DFORMAT format) {
  return format == kINTZFormat ||
         format == kDF16Format ||
         format == kDF24Format;
}

// DXVK d3d9_format.h IsDepthStencilFormat and IsLockableDepthStencilFormat
inline bool is_depth_stencil_format(D3DFORMAT format) {
  switch (format) {
  case D3DFMT_D16_LOCKABLE:
  case D3DFMT_D32:
  case D3DFMT_D15S1:
  case D3DFMT_D24S8:
  case D3DFMT_D24X8:
  case D3DFMT_D24X4S4:
  case D3DFMT_D16:
  case D3DFMT_D32F_LOCKABLE:
  case D3DFMT_D24FS8:
  case D3DFMT_D32_LOCKABLE:
  case D3DFMT_S8_LOCKABLE:
    return true;
  default:
    return is_depth_fetch_format(format);
  }
}

inline bool is_lockable_depth_stencil_format(D3DFORMAT format) {
  return format == D3DFMT_D16_LOCKABLE || format == D3DFMT_D32F_LOCKABLE || format == D3DFMT_D32_LOCKABLE ||
         format == D3DFMT_S8_LOCKABLE;
}

// the typeless format a depth-stencil texture is made as, so that one resource can be a depth-stencil view and a
// shader resource at once: D3D11 lets a resource carry both only when its own format names neither. The read format is
// what a shader that samples it sees (Wine visual.c shadow_test samples a D24S8 depth texture).
inline DXGI_FORMAT to_typeless_depth_format(DXGI_FORMAT format) {
  switch (format) {
  case DXGI_FORMAT_D16_UNORM:
    return DXGI_FORMAT_R16_TYPELESS;
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return DXGI_FORMAT_R24G8_TYPELESS;
  case DXGI_FORMAT_D32_FLOAT:
    return DXGI_FORMAT_R32_TYPELESS;
  default:
    return format;
  }
}

inline DXGI_FORMAT to_depth_read_format(DXGI_FORMAT format) {
  switch (format) {
  case DXGI_FORMAT_D16_UNORM:
    return DXGI_FORMAT_R16_UNORM;
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
  case DXGI_FORMAT_D32_FLOAT:
    return DXGI_FORMAT_R32_FLOAT;
  default:
    return format;
  }
}

// how many refreshes a presentation waits for: D3DPRESENT_INTERVAL_IMMEDIATE
// shows a frame at once, the count of D3DPRESENT_INTERVAL_ONE to FOUR waits for
// that many, and the default is one (IDXGISwapChain::Present's SyncInterval)
inline UINT to_sync_interval(DWORD interval) {
  switch (interval) {
  case D3DPRESENT_INTERVAL_IMMEDIATE:
    return 0;
  case D3DPRESENT_INTERVAL_TWO:
    return 2;
  case D3DPRESENT_INTERVAL_THREE:
    return 3;
  case D3DPRESENT_INTERVAL_FOUR:
    return 4;
  default:
    return 1;
  }
}

// how many bytes a pixel of a format takes, 0 without one
inline UINT pixel_size(D3DFORMAT format) {
  switch (DWORD(format)) {
  case D3DFMT_R5G6B5:
  case D3DFMT_A1R5G5B5:
  case D3DFMT_X1R5G5B5:
  case D3DFMT_A4R4G4B4:
  case D3DFMT_A8R3G3B2:
  case D3DFMT_X4R4G4B4:
    return 2;
  case D3DFMT_R8G8B8:
    return 3;
  case D3DFMT_X8R8G8B8:
  case D3DFMT_A8R8G8B8:
  case kNULLFormat:
  case D3DFMT_A8B8G8R8:
  case D3DFMT_A2R10G10B10:
  case D3DFMT_A2B10G10R10:
  case D3DFMT_R32F:
    return 4;
  case D3DFMT_X8B8G8R8:
  case D3DFMT_G16R16:
  case D3DFMT_G16R16F:
    return 4;
  case D3DFMT_A16B16G16R16F:
  case D3DFMT_A16B16G16R16:
  case D3DFMT_Q16W16V16U16:
  case D3DFMT_G32R32F:
    return 8;
  case D3DFMT_A32B32G32R32F:
    return 16;
  case D3DFMT_A8L8:
  case D3DFMT_L16:
  case D3DFMT_R16F:
    return 2;
  case D3DFMT_L8:
  case D3DFMT_A8:
    return 1;
  case D3DFMT_V8U8:
  case D3DFMT_L6V5U5:
    return 2;
  case D3DFMT_Q8W8V8U8:
  case D3DFMT_V16U16:
  case D3DFMT_A2W10V10U10:
  case D3DFMT_X8L8V8U8:
    return 4;
  case D3DFMT_YUY2:
  case D3DFMT_UYVY:
    return 2; // average; row pitch uses format_row_pitch
  default:
    return 0;
  }
}

// Row pitch in bytes for a lock of `width` texels (Wine device.c volume/surface block lock expectations).
inline uint64_t format_row_pitch(D3DFORMAT format, uint64_t width) {
  if (UINT bytes = block_size(format))
    return ((width + 3) / 4) * bytes;
  switch (format) {
  case D3DFMT_YUY2:
  case D3DFMT_UYVY:
    return ((width + 1) / 2) * 4;
  default: {
    const UINT bytes = pixel_size(format);
    return bytes ? width * bytes : 0;
  }
  }
}

inline UINT format_height_blocks(D3DFORMAT format, UINT height) {
  return block_size(format) ? (height + 3) / 4 : height;
}

// the pitch a lock answers with, where `pitch` is that of the rows the memory holds
inline UINT lock_pitch(D3DFORMAT format, UINT width, UINT pitch) {
  return blocks_unknown(format) ? (width + 3) & ~3u : pitch;
}

// where a lock that starts at a pixel points, for the pitch it answers with. system and scratch surfaces accept an
// origin outside of them, so it is signed
inline ptrdiff_t lock_offset(D3DFORMAT format, UINT pitch, LONG left, LONG top) {
  if (blocks_unknown(format))
    return ptrdiff_t(top) * pitch + left;
  if (const UINT bytes = block_size(format))
    return ptrdiff_t(top / 4) * pitch + ptrdiff_t(left / 4) * bytes;
  const UINT texel = format == D3DFMT_D16_LOCKABLE    ? sizeof(WORD)
                     : format == D3DFMT_D32F_LOCKABLE ? sizeof(float)
                                                      : pixel_size(format);
  return ptrdiff_t(top) * pitch + ptrdiff_t(left) * texel;
}

// the texels of a texture's top level the application changed, by cube face: a system-memory texture's are what
// UpdateTexture copies, and a managed texture's what its next draw uploads
struct DirtyRegions {
  struct Region {
    UINT face;
    D3D11_BOX box;
  };
  std::vector<Region> regions;

  // as wined3d does, a face with many regions is one whole region
  void add(UINT face, const D3D11_BOX &box, const D3D11_BOX &whole) {
    constexpr auto kMost = 7;
    const auto same = [face](const Region &region) { return region.face == face; };
    const auto covers = [&](const Region &region) {
      const D3D11_BOX &by = region.box;
      return same(region) && by.left <= box.left && by.top <= box.top && by.front <= box.front &&
             by.right >= box.right && by.bottom >= box.bottom && by.back >= box.back;
    };
    if (std::ranges::any_of(regions, covers))
      return;
    if (std::ranges::count_if(regions, same) < kMost) {
      regions.push_back({face, box});
      return;
    }
    std::erase_if(regions, same);
    regions.push_back({face, whole});
  }
};

// the texels of a level a region of the top one covers, in whole blocks and no further than `limit`. a block the
// runtime does not know has no place in the level, nor has a texel of a planar format, so all of it is covered
inline D3D11_BOX level_region(D3DFORMAT format, const D3D11_BOX &box, UINT level, const D3D11_BOX &limit) {
  if (blocks_unknown(format) || !(pixel_size(format) || block_size(format)))
    return limit;
  const UINT block = block_size(format) ? 4 : format == D3DFMT_YUY2 || format == D3DFMT_UYVY ? 2 : 1;
  const auto end = [level](UINT at, UINT unit) { return align((at + (1u << level) - 1) >> level, unit); };
  return {(box.left >> level) / block * block,
          (box.top >> level) / block * block,
          box.front >> level,
          std::min(end(box.right, block), limit.right),
          std::min(end(box.bottom, block), limit.bottom),
          std::min(end(box.back, 1), limit.back)};
}

// the description a surface of a texture has in Direct3D 9's terms: its pool is
// the pool of the resource it belongs to (a level of a managed texture is
// managed, a target is default, a readback surface is system memory), and this
// build's surfaces carry no usage of their own
inline D3DSURFACE_DESC to_surface_desc(const D3D11_TEXTURE2D_DESC &texture, D3DFORMAT format, D3DPOOL pool,
                                       UINT level = 0) {
  D3DSURFACE_DESC desc{};
  desc.Format = format;
  desc.Type = D3DRTYPE_SURFACE;
  desc.Usage = 0;
  desc.Pool = pool;
  desc.MultiSampleType = texture.SampleDesc.Count > 1 ? (D3DMULTISAMPLE_TYPE)texture.SampleDesc.Count
                                                      : D3DMULTISAMPLE_NONE;
  desc.MultiSampleQuality = texture.SampleDesc.Quality;
  // a level of a texture is as many pixels as the chain halves down to it
  desc.Width = std::max(1u, texture.Width >> level);
  desc.Height = std::max(1u, texture.Height >> level);
  return desc;
}

// The viewport a D3D9 viewport becomes on the D3D11 device that draws it. Direct3D 9's rasterizer samples at integer
// pixel centers, where Direct3D 10's and Metal's sample at half-integer ones (Direct3D 9 "Rasterization Rules":
// "Pixel centers are at integer coordinates"; wined3d answers the same with WINED3D_PIXEL_CENTER_INTEGER, whose
// <= d3d9 projection carries the half pixel). A D3D9 draw is therefore placed half a pixel down and right of the
// viewport a game set, so that a sample Metal takes at a half-integer coordinate lands where the D3D9 sample at an
// integer coordinate did; in clip space this is the Direct3D 9 half-pixel offset, clip.xy += inv_size * w. The D3D9
// viewport itself, which the scissor rectangle and this layer's screen-space conversions read, keeps the integers the
// game set (D3DVIEWPORT9's members are integers).
inline D3D11_VIEWPORT to_d3d11_viewport(const D3DVIEWPORT9 &viewport, float min_depth, float max_depth) {
  constexpr float half_pixel = 0.5f;
  // wined3d's compatibility rule for a degenerate range: max_z = max(max_z, min_z + 0.001f). Wine visual.c
  // test_viewport passes MinZ == MaxZ (0 and 0, then 0.5 and 0) and expects the draw at 0.001 and 0.501. D3D11
  // requires 0 <= MinDepth <= MaxDepth <= 1, so clamp only after applying the rule.
  min_depth = std::min(1.0f, std::max(0.0f, min_depth));
  max_depth = std::max(max_depth, min_depth + 0.001f);
  max_depth = std::min(1.0f, std::max(min_depth, max_depth));
  return D3D11_VIEWPORT{(float)viewport.X + half_pixel, (float)viewport.Y + half_pixel, (float)viewport.Width,
                        (float)viewport.Height, min_depth, max_depth};
}

// what fog measures at a pixel, |z * SV_Position.z + w * SV_Position.w + offset| (DeviceState::fog_coordinate)
struct FogCoordinate {
  float z = 1.0f;
  float w = 0.0f;
  float offset = 0.0f;
};

} // namespace mullion::d3d9
