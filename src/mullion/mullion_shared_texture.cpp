#include "mullion_shared_texture.hpp"
#include "log/log.hpp"
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>

namespace mullion {

uint64_t
LegacyShareId(HANDLE handle) {
  const auto value = uint64_t(uintptr_t(handle));
  return value & legacy_handle_marker ? value & (legacy_handle_marker - 1) : 0;
}

HANDLE
LegacyShareHandle(uint64_t id) {
  return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id | legacy_handle_marker));
}

void
MakeUniqueSharedName(char (&out)[54]) {
  std::random_device rd;
  std::snprintf(out, sizeof(out), "MULLION_shared_%08x%08x%08x%08x", rd(), rd(), rd(), rd());
}

#ifdef _WIN32

HANDLE
CreateShareObject(void (&name_of)(uint64_t, char (&)[64]), uint64_t size, uint64_t &id) {
  std::random_device rd;
  char name[64];
  for (int attempt = 0; attempt < 8; attempt++) {
    id = rd() % (legacy_handle_marker - 1) + 1;
    name_of(id, name);
    HANDLE mapping =
        CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(size >> 32), DWORD(size), name);
    if (!mapping)
      break;
    if (GetLastError() != ERROR_ALREADY_EXISTS)
      return mapping;
    CloseHandle(mapping);
  }
  ERR("CreateShareObject: failed to make a share's object: ", GetLastError());
  return nullptr;
}

static std::mutex share_registry_mutex;
static std::unordered_map<uint64_t, TextureShare *> share_registry;

// join takes its reference under the same lock, so a count that reaches 0 under it is final. dropped before the lock,
// another thread could find the share, take it up and release it, and delete it before this one looks
void
TextureShare::decRef() {
  std::lock_guard<std::mutex> lock(share_registry_mutex);
  if (!dropRef())
    return;
  // one that failed to be made has no entry
  share_registry.erase(data_.share_id);
  delete this;
}

TextureShare::~TextureShare() {
  if (carrier_)
    UnmapViewOfFile(carrier_);
  if (mapping_)
    CloseHandle(mapping_);
  if (published_name_)
    CloseHandle(published_name_);
}

static std::string
ChromaName(const SharedTextureData &data) {
  return std::string(data.mach_port_name) + ".uv";
}

static bool
RegisterPort(const char *name, TextureAllocation &allocation) {
  if (allocation.machPort && WMTBootstrapRegister(name, allocation.texture().handle, allocation.machPort))
    return true;
  ERR("TextureShare: failed to register a shared texture's Metal port");
  return false;
}

Rc<TextureShare>
TextureShare::create(Texture &texture, const SharedTextureDesc &desc, DWORD access) {
  Rc<TextureShare> share(new TextureShare());
  auto &data = share->data_;
  memcpy(data.tag, shared_texture_tag, sizeof(shared_texture_tag));
  data.granted_access = access;
  if (auto line = std::get_if<D3D11_TEXTURE1D_DESC>(&desc)) {
    data.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE1D;
    data.desc.desc1d = *line;
  } else if (auto plane = std::get_if<D3D11_TEXTURE2D_DESC1>(&desc)) {
    data.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
    data.desc.desc2d = *plane;
  } else {
    data.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
    data.desc.desc3d = std::get<D3D11_TEXTURE3D_DESC1>(desc);
  }
  MakeUniqueSharedName(data.mach_port_name);
  if (!RegisterPort(data.mach_port_name, *texture.current()) ||
      (texture.chroma && !RegisterPort(ChromaName(data).c_str(), *texture.chroma->current())))
    return nullptr;
  share->mapping_ = CreateShareObject(ShareMappingName, sizeof(SharedTextureCarrier), data.share_id);
  if (!share->mapping_)
    return nullptr;
  ShareMappingName(data.share_id, data.mapping_name);
  share->carrier_ = static_cast<SharedTextureCarrier *>(
      MapViewOfFile(share->mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedTextureCarrier))
  );
  if (!share->carrier_) {
    ERR("TextureShare: failed to map the share's object: ", GetLastError());
    return nullptr;
  }
  // a new mapping's pages are zero
  share->carrier_->data = data;
  std::lock_guard<std::mutex> lock(share_registry_mutex);
  share_registry.emplace(data.share_id, share.ptr());
  return share;
}

Rc<TextureShare>
TextureShare::join(const SharedTextureData &data, HANDLE carried) {
  // let go of after the lock, which its last reference takes
  Rc<TextureShare> share;
  std::lock_guard<std::mutex> lock(share_registry_mutex);
  if (auto it = share_registry.find(data.share_id); it != share_registry.end())
    return it->second;
  share = new TextureShare();
  share->data_ = data;
  share->mapping_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, data.mapping_name);
  // the caller's own handle keeps the object alive even where no name resolved it
  if (!share->mapping_ && carried)
    DuplicateHandle(
        GetCurrentProcess(), carried, GetCurrentProcess(), &share->mapping_, 0, FALSE, DUPLICATE_SAME_ACCESS
    );
  if (share->mapping_)
    share->carrier_ = static_cast<SharedTextureCarrier *>(
        MapViewOfFile(share->mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedTextureCarrier))
    );
  // the object has to be this share's carrier and not some other mapping of that shape
  if (share->carrier_ && (memcmp(share->carrier_->data.tag, shared_texture_tag, sizeof(shared_texture_tag)) ||
                          share->carrier_->data.share_id != data.share_id)) {
    UnmapViewOfFile(share->carrier_);
    share->carrier_ = nullptr;
  }
  // the name outlives the process that published it, as the resource it belongs to does
  if (share->carrier_ && share->carrier_->data.published_name[0])
    share->published_name_ = OpenFileMappingW(FILE_MAP_READ, FALSE, share->carrier_->data.published_name);
  share_registry.emplace(data.share_id, share.ptr());
  return share;
}

bool
TextureShare::read(HANDLE mapping, SharedTextureData &data) {
  void *view = mapping ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(SharedTextureData)) : nullptr;
  if (!view)
    return false;
  memcpy(&data, view, sizeof(data));
  UnmapViewOfFile(view);
  return !memcmp(data.tag, shared_texture_tag, sizeof(shared_texture_tag)) &&
         !data.mapping_name[sizeof(data.mapping_name) - 1] && !data.mach_port_name[sizeof(data.mach_port_name) - 1] &&
         !data.mutex_name[sizeof(data.mutex_name) - 1];
}

static HRESULT
ImportPlane(const std::string &name, Texture &plane) {
  mach_port_t port = 0;
  if (!WMTBootstrapLookUp(name.c_str(), &port)) {
    ERR("TextureShare: a shared texture's Metal port is gone");
    return E_INVALIDARG;
  }
  WMT::SharedNameHold hold(name);
  auto allocation = plane.import(port);
  if (!allocation)
    return E_FAIL;
  hold.keep(allocation->texture().handle);
  plane.rename(std::move(allocation));
  return S_OK;
}

HRESULT
TextureShare::import(Texture &texture) const {
  HRESULT hr = ImportPlane(data_.mach_port_name, texture);
  return SUCCEEDED(hr) && texture.chroma ? ImportPlane(ChromaName(data_), *texture.chroma) : hr;
}

HRESULT
TextureShare::publish(const SECURITY_ATTRIBUTES *attributes, const WCHAR *name) {
  SECURITY_ATTRIBUTES internal = {sizeof(internal), nullptr, FALSE};
  if (attributes)
    internal = *attributes;
  // the caller's inheritance belongs to the handle createHandle gives it; this object's own handle is not the
  // caller's, so it is never inherited, while the security descriptor is the object's and is handed to it
  internal.bInheritHandle = FALSE;
  HANDLE published =
      CreateFileMappingW(INVALID_HANDLE_VALUE, &internal, PAGE_READWRITE, 0, sizeof(SharedTextureData), name);
  if (!published) {
    ERR("TextureShare: failed to publish the share's name: ", GetLastError());
    return E_FAIL;
  }
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(published);
    WARN("TextureShare: the share's name is already in use");
    return DXGI_ERROR_NAME_ALREADY_EXISTS;
  }
  void *view = MapViewOfFile(published, FILE_MAP_WRITE, 0, 0, sizeof(SharedTextureData));
  if (!view) {
    ERR("TextureShare: failed to write the share's name: ", GetLastError());
    CloseHandle(published);
    return E_FAIL;
  }
  wcscpy(data_.published_name, name);
  wcscpy(carrier_->data.published_name, name);
  memcpy(view, &data_, sizeof(SharedTextureData));
  UnmapViewOfFile(view);
  published_name_ = published;
  return S_OK;
}

HRESULT
TextureShare::createHandle(const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle) {
  if (!carrier_)
    return E_FAIL;
  std::lock_guard<std::mutex> lock(share_registry_mutex);
  // the access this handle grants is what a later open of the share by name is checked against
  data_.granted_access = carrier_->data.granted_access = access;
  if (name && !published_name_)
    if (HRESULT hr = publish(attributes, name); FAILED(hr))
      return hr;
  if (!DuplicateHandle(
          GetCurrentProcess(), mapping_, GetCurrentProcess(), handle, 0, attributes ? attributes->bInheritHandle : FALSE,
          DUPLICATE_SAME_ACCESS
      )) {
    ERR("TextureShare: failed to make a handle of the share: ", GetLastError());
    return E_FAIL;
  }
  return S_OK;
}

Rc<KeyedMutex>
TextureShare::createMutex(WMT::Device device) {
  auto mutex = KeyedMutex::create(device, mapping_, shared_texture_mutex_offset);
  if (mutex) {
    snprintf(data_.mutex_name, sizeof(data_.mutex_name), "%s", mutex->name());
    carrier_->data = data_;
  }
  return mutex;
}

Rc<KeyedMutex>
TextureShare::openMutex(WMT::Device device) const {
  if (carrier_)
    return KeyedMutex::import(device, mapping_, shared_texture_mutex_offset, data_.mutex_name);
  ERR("TextureShare: the share's keyed mutex state is gone");
  return nullptr;
}

#endif

} // namespace mullion
