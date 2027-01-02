#pragma once
#include "mullion_api.hpp"
// The format of a shared texture, which Direct3D 11 and Direct3D 12 share and which other processes read: a texture
// made by either, or by another process, opens in either. MetalVR reads the bootstrap name in `mach_port_name` from
// a handle's mapping to show an application's swapchain images (MetalVR's docs/METALSHARP_WINE.md).
#include "mullion_keyed_mutex.hpp"
#include "mullion_texture.hpp"
#include "d3d11_3.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <variant>

namespace mullion {

// a shared texture's handle is an ordinary file mapping whose bytes say which shared texture it belongs to: the
// carrier pattern of d3d11_fence.cpp with a tag of its own, so "a shared texture still opens as a texture, and
// cannot open as a fence" (tests/d3d11/d3d11_shared_fence.cpp). the texture itself travels as the mach port of
// its Metal allocation under a unique bootstrap name; a planar texture registers its chroma plane under
// "<name>.uv", and a keyed mutex's shared event carries its own name (tests/d3d11/d3d11_shared_resource.cpp)
struct SharedTextureData {
  char tag[16];
  uint64_t share_id;
  // the carrier's own name, so an opener that holds nothing but the share's identity - a name that resolved to it,
  // or a handle of it - opens the object that holds the state
  char mapping_name[64];
  // the name the share was published under, if one was: every resource of the share holds that name open for as
  // long as it lives, since "a name can be used by only one resource at a time" and the name belongs to the
  // resource and not to the process that happened to create it
  WCHAR published_name[MAX_PATH + 1];
  // the access this share was published with: "dwAccess ... one or more of the following values: DXGI_SHARED_RESOURCE_
  // READ 0x80000000, DXGI_SHARED_RESOURCE_WRITE 0x1" (Microsoft Learn, IDXGIResource1::CreateSharedHandle), which a
  // later OpenSharedResourceByName is checked against
  DWORD granted_access;
  char mach_port_name[54];
  char mutex_name[54];
  D3D11_RESOURCE_DIMENSION dimension;
  union {
    D3D11_TEXTURE1D_DESC desc1d;
    D3D11_TEXTURE2D_DESC1 desc2d;
    D3D11_TEXTURE3D_DESC1 desc3d;
  } desc;
};

// the carrier holds the identity and, past it, the keyed mutex's state, so one object carries both: a handle of
// this share is a handle to this object - "The duplicate handle refers to the same object as the original handle"
// (Microsoft Learn, DuplicateHandle) - and so is a handle to the name the share was published under, which is why
// a handle kept after every resource of the share is released still opens the mutex the share was made with
struct SharedTextureCarrier {
  SharedTextureData data;
  SharedMutexState mutex;
};
inline constexpr size_t shared_texture_mutex_offset = offsetof(SharedTextureCarrier, mutex);

inline constexpr char shared_texture_tag[16] = "MULLION_texture";

// the share's own mapping is named after its id, so a marshalled legacy handle resolves in any process of the
// session: "You can also marshal this handle to another process to share a resource with a device in another
// process" (Microsoft Learn, IDXGIResource::GetSharedHandle). the name also gives the handle the lifetime that
// page spells out: "If no resource objects exist on any devices that refer to this resource, the handle is no
// longer valid. To extend the lifetime of the handle and video memory, you must open the shared resource on a
// device" - every live resource keeps the share's mapping open, and the name dies with the last of them
inline void
ShareMappingName(uint64_t id, char (&out)[64]) {
  snprintf(out, 64, "MULLION_shared_texture_%016llx", (unsigned long long)id);
}

// a legacy handle is the id of a share and no kernel handle (CloseHandle and DuplicateHandle must fail with
// ERROR_INVALID_HANDLE), with a marker bit that is never part of an id. a 32-bit HANDLE and a 64-bit HANDLE of the same
// share must be the same integer: the marker is bit 30, which both widths carry, so a truncated 64-bit GetSharedHandle
// is still a legacy handle a 32-bit OpenSharedResource can name (not a width-local bit 62)
inline constexpr uint64_t legacy_handle_marker = uint64_t(1) << 30;
MULLION_API HANDLE LegacyShareHandle(uint64_t id);
// the id a legacy handle is of, 0 for any other handle: no share's id is 0
MULLION_API uint64_t LegacyShareId(HANDLE handle);

// a file mapping of `size` zero bytes for a new share, a texture's or a buffer's, named by `name_of` after its id,
// which is random: one already in use anywhere in the session is drawn again. null where none can be made
MULLION_API HANDLE CreateShareObject(void (&name_of)(uint64_t id, char (&out)[64]), uint64_t size, uint64_t &id);

// a new bootstrap name, which a shared texture's Metal allocation or a shared event is registered under
MULLION_API void MakeUniqueSharedName(char (&out)[54]);

using SharedTextureDesc = std::variant<D3D11_TEXTURE1D_DESC, D3D11_TEXTURE2D_DESC1, D3D11_TEXTURE3D_DESC1>;

// a shared texture in this process. one share is one entry per process however its handle arrives, which every texture
// of the share made here holds, and which holds the share's object and the name it was published under open: a handle
// of the share left after every texture went is itself one of the object's references and still resolves
class TextureShare : public RcObject<TextureShare> {
public:
  // makes a share of `texture`, a planar one's chroma plane included, whose allocations are Metal shared textures.
  // null, with the reason logged, where it cannot
  static MULLION_API Rc<TextureShare> create(Texture &texture, const SharedTextureDesc &desc, DWORD granted_access);
  // the share `data` identifies, whose object is opened by its name or is `carried`'s
  static MULLION_API Rc<TextureShare> join(const SharedTextureData &data, HANDLE carried = nullptr);
  // a share's identity, which the mapping of a handle or a name of it holds; false for a mapping of anything else
  static MULLION_API bool read(HANDLE mapping, SharedTextureData &data);

  // gives `texture`, and its chroma plane where it has one, the allocation the share is of
  MULLION_API HRESULT import(Texture &texture) const;

  // a new handle to the share's object, and the share's name where one is given and it has none yet
  // (IDXGIResource1::CreateSharedHandle and ID3D12Device::CreateSharedHandle)
  MULLION_API HRESULT createHandle(const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle);

  // the keyed mutex of the share, whose state its object holds: made with the share, and opened by a texture of it
  MULLION_API Rc<KeyedMutex> createMutex(WMT::Device device);
  MULLION_API Rc<KeyedMutex> openMutex(WMT::Device device) const;

  const SharedTextureData &
  identity() const {
    return data_;
  }

  MULLION_API void decRef();
  ~TextureShare();

private:
  TextureShare() = default;
  HRESULT publish(const SECURITY_ATTRIBUTES *attributes, const WCHAR *name);

  SharedTextureData data_{};
  // this process's view of the share's object: the identity and the keyed mutex's state past it
  SharedTextureCarrier *carrier_ = nullptr;
  HANDLE mapping_ = nullptr;
  HANDLE published_name_ = nullptr;
};

} // namespace mullion
