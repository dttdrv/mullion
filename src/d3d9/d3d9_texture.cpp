#include <cstring>
#include <cmath>
#include "d3d9_texture.hpp"
#include <algorithm>
#include <cfloat>
#include <mutex>
#include <unordered_map>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9Texture = {0x8b1d0f27, 0x6a4c, 0x4e35, {0x8f, 0x71, 0x2c, 0x44, 0x9a, 0x0e, 0x63, 0xb8}};

namespace {

std::mutex g_texture_registry_lock;
std::unordered_map<IDirect3DBaseTexture9 *, IMTLD3D9Texture *> g_texture_registry;

} // namespace

void
register_base_texture(IDirect3DBaseTexture9 *iface, IMTLD3D9Texture *impl) {
  if (!iface || !impl)
    return;
  std::lock_guard<std::mutex> lock(g_texture_registry_lock);
  g_texture_registry[iface] = impl;
}

void
unregister_base_texture(IDirect3DBaseTexture9 *iface) {
  if (!iface)
    return;
  std::lock_guard<std::mutex> lock(g_texture_registry_lock);
  g_texture_registry.erase(iface);
}

IMTLD3D9Texture *
lookup_base_texture(IDirect3DBaseTexture9 *iface) {
  if (!iface)
    return nullptr;
  std::lock_guard<std::mutex> lock(g_texture_registry_lock);
  auto found = g_texture_registry.find(iface);
  return found == g_texture_registry.end() ? nullptr : found->second;
}

namespace {

D3D11_TEXTURE_ADDRESS_MODE
address_of(D3DTEXTUREADDRESS address) {
  switch (address) {
  case D3DTADDRESS_MIRROR:
    return D3D11_TEXTURE_ADDRESS_MIRROR;
  case D3DTADDRESS_CLAMP:
    return D3D11_TEXTURE_ADDRESS_CLAMP;
  case D3DTADDRESS_MIRRORONCE:
    return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
  case D3DTADDRESS_BORDER:
    return D3D11_TEXTURE_ADDRESS_BORDER;
  default:
    return D3D11_TEXTURE_ADDRESS_WRAP;
  }
}

// the operations the textured pixel shader carries (d3d9_fixed_function_shaders.hpp), and the arguments they take
UINT32
operation_of(DWORD op) {
  switch (op) {
  case D3DTOP_DISABLE:
    return 0;
  case D3DTOP_SELECTARG1:
    return 1;
  case D3DTOP_SELECTARG2:
    return 2;
  case D3DTOP_MODULATE:
    return 3;
  case D3DTOP_ADD:
    return 4;
  case D3DTOP_SUBTRACT:
    return 5;
  default:
    return 0;
  }
}

UINT32
argument_of(DWORD argument) {
  switch (argument & D3DTA_SELECTMASK) {
  case D3DTA_DIFFUSE:
  case D3DTA_CURRENT: // the vertex colour at stage 0, which is the only stage this build has
    return 1;
  case D3DTA_TFACTOR:
    return 2;
  default:
    return 0; // D3DTA_TEXTURE
  }
}

} // namespace

Texture9Storage::Texture9Storage(
    ComPtr<ID3D11Texture2D> texture, const ComPtr<ID3D11ShaderResourceView> &view,
    const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, UINT levels, bool lockable, bool can_generate_mips,
    bool dynamic
)
    : texture_(std::move(texture)), view_(view), context_(context), lockable_(lockable), dynamic_(dynamic),
      format_(format), pixel_bytes_(pixel_size(format)), block_bytes_(block_size(format)),
      can_generate_mips_(can_generate_mips) {
  texture_->GetDesc(&desc_);
  const D3D11_TEXTURE2D_DESC &desc = desc_;
  // a cube (or 2D array) locks each face's mip as its own subresource: D3D11CalcSubresource(mip, face, MipLevels)
  level_count_ = desc.MipLevels * desc.ArraySize;
  generates_levels_ = levels < desc.MipLevels;
  // A texture whose bytes are not the CPU's has none to keep: a lock of it is refused rather than answered with bytes
  // that would never reach the texture. A dynamic texture's levels are the CPU's too: D3D11 maps a texture with
  // WRITE_DISCARD only, so the level is authored here and uploaded, which is what its NOOVERWRITE lock needs to keep
  // the pixels outside the rectangle it writes.
  if (!lockable)
    return;
  levels_.resize(level_count_);
  // Face-major packing with 16-byte padding between cube faces (Wine device.c cube LockRect pBits layout).
  size_t offset = 0;
  const UINT mips = desc.MipLevels ? desc.MipLevels : 1;
  const UINT faces = desc.ArraySize ? desc.ArraySize : 1;
  for (UINT face = 0; face < faces; face++) {
    for (UINT mip = 0; mip < mips; mip++) {
      const UINT sub = face * mips + mip;
      Level &one = levels_[sub];
      // a level the device makes has no bytes, and no lock
      if (mip >= levels)
        continue;
      one.width = std::max(1u, desc.Width >> mip);
      one.height = std::max(1u, desc.Height >> mip);
      if (block_bytes_) {
        one.pitch = ((one.width + 3) / 4) * block_bytes_;
        one.size = std::max((size_t)one.pitch * ((one.height + 3) / 4),
                            (size_t)lock_pitch(format_, one.width, 0) * one.height);
      } else {
        one.pitch = format_row_pitch(format_, one.width);
        if (!one.pitch)
          one.pitch = one.width * std::max(1u, pixel_bytes_);
        const UINT rows = format_height_blocks(format_, one.height);
        one.size = (size_t)one.pitch * (rows ? rows : one.height);
      }
      one.offset = offset;
      offset += one.size;
    }
    if (faces > 1)
      offset = (offset + 15u) & ~size_t{15};
  }
  blob_.assign(offset, 0);
}

// dynamic textures are lockable, not write-only. READONLY skips the upload on unlock.
static bool
valid_texture_lock(bool dynamic, DWORD flags) {
  constexpr DWORD common = D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK | D3DLOCK_DISCARD | D3DLOCK_NO_DIRTY_UPDATE |
                           D3DLOCK_DONOTWAIT;
  if (flags & ~(common | (dynamic ? D3DLOCK_NOOVERWRITE : 0)))
    return false;
  return !(flags & D3DLOCK_DISCARD) || !(flags & (D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE));
}

HRESULT
Texture9Storage::lock(UINT level, const RECT *rect, D3DLOCKED_RECT *locked, DWORD flags) {
  if (!locked)
    return D3DERR_INVALIDCALL;
  // GetDC holds the whole texture; another LockRect of this level is refused without wiping outputs.
  if (dc_held_ || level_locked(level))
    return D3DERR_INVALIDCALL;
  locked->Pitch = 0;
  locked->pBits = nullptr;
  // Non-lockable DEFAULT textures keep no CPU levels: refuse before indexing levels_ (Wine test_resource_access
  // locks GetCubeMapSurface of a default cube; the surface path must not crash on an empty shadow).
  if (!lockable_ || level >= level_count_ || level >= levels_.size() || !levels_[level].size)
    return D3DERR_INVALIDCALL;
  // Managed/SYSTEMMEM/SCRATCH accept DISCARD as a no-op flag (Wine visual.c locks managed textures with DISCARD).
  if (!valid_texture_lock(dynamic_, flags) || (dynamic_ && rect && (flags & D3DLOCK_DISCARD)))
    return D3DERR_INVALIDCALL;

  Level &one = levels_[level];
  LONG left = 0, top = 0;
  const bool aligned = !rect || valid_surface_rect(*rect, one.width, one.height, format_);
  if (rect) {
    // MANAGED/SYSTEMMEM/SCRATCH also accept partial blocks (Wine device.c test_surface_blocks).
    if (dynamic_ && !aligned)
      return D3DERR_INVALIDCALL;
    if (dynamic_ && (format_ == D3DFMT_YUY2 || format_ == D3DFMT_UYVY) &&
        ((rect->left & 1) || ((rect->right & 1) && rect->right != LONG(one.width))))
      return D3DERR_INVALIDCALL;
    left = rect->left;
    top = rect->top;
  }

  const UINT pitch = lock_pitch(format_, one.width, one.pitch);
  const size_t offset = lock_offset(format_, pitch, left, top);
  locked->Pitch = (INT)pitch;
  locked->pBits = level_bits(one) + offset;
  if ((flags & D3DLOCK_READONLY) || desc_.Usage == D3D11_USAGE_STAGING || (desc_.BindFlags & D3D11_BIND_DEPTH_STENCIL))
    one.lock = CpuTextureLock{};
  else if (rect && aligned && !blocks_unknown(format_))
    one.lock = TextureUpload{level, {UINT(left), UINT(top), 0, UINT(rect->right), UINT(rect->bottom), 1}, offset};
  else
    // a partial block of a managed level cannot be a D3D11 box, nor can the offset of a block the runtime does not
    // know. upload the complete level as before.
    one.lock = TextureUpload{level, {0, 0, 0, one.width, one.height, 1}, 0};
  return S_OK;
}

bool
Texture9Storage::locked() const {
  return std::ranges::any_of(levels_, [](const Level &one) {
    return !std::holds_alternative<std::monostate>(one.lock);
  });
}

HRESULT
Texture9Storage::peek_level(UINT level, D3DLOCKED_RECT *locked) const {
  if (!locked || !lockable_ || level >= levels_.size())
    return D3DERR_INVALIDCALL;
  const Level &one = levels_[level];
  locked->Pitch = (INT)lock_pitch(format_, one.width, one.pitch);
  locked->pBits = const_cast<char *>(level_bits(one));
  return S_OK;
}

// a view of `base`'s resource in `format`, the same levels and dimension: how a texture is sampled with the component
// mapping and sRGB reading DXVK's image views give it (to_dxgi_view_format)
static ComPtr<ID3D11ShaderResourceView>
sample_view_of(ID3D11ShaderResourceView *base, UINT format) {
  ComPtr<ID3D11ShaderResourceView> view;
  if (!base)
    return view;
  D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
  base->GetDesc(&desc);
  // a compared depth texture's view is its own read format (to_depth_read_format), which no colour mapping names
  if (!format || (UINT)desc.Format == format)
    return ComPtr<ID3D11ShaderResourceView>(base);
  ComPtr<ID3D11Resource> resource;
  base->GetResource(&resource);
  ComPtr<ID3D11Device> device;
  base->GetDevice(&device);
  desc.Format = (DXGI_FORMAT)format;
  if (FAILED(device->CreateShaderResourceView(resource.Get(), &desc, &view))) {
    ERR_ONCE("D3D9: a texture has no view in format 0x", std::hex, format, "; it samples through its own.");
    view = base;
  }
  return view;
}

ID3D11ShaderResourceView *
Texture9Storage::view(bool srgb) {
  if (!view_)
    return nullptr;
  ComPtr<ID3D11ShaderResourceView> &slot = sample_views_[srgb ? 1 : 0];
  if (!slot)
    slot = sample_view_of(view_.Get(), to_dxgi_view_format(format_, srgb));
  return slot.Get();
}

void
Texture9Storage::sampling_changed() {
  levels_stale_ = generates_levels_;
}

void
Texture9Storage::generate_levels() {
  if (std::exchange(levels_stale_, false))
    context_->GenerateMips(view_.Get());
}

HRESULT
Texture9Storage::unlock_level(UINT level) {
  if (!level_locked(level))
    return D3DERR_INVALIDCALL;
  auto &one = levels_[level];
  if (auto upload = std::get_if<TextureUpload>(&one.lock)) {
    context_->UpdateSubresource(texture_.Get(), level, &upload->box, level_bits(one) + upload->offset, one.pitch, 0);
    // a lock of a managed texture's whole top level dirties the levels under it, which some games write through that one
    // pointer (Wine visual.c test_mipmap_upload: Vivisector, Cryostasis)
    if (!dynamic_ && level % desc_.MipLevels == 0 && upload->box.right == one.width && upload->box.bottom == one.height)
      for (UINT below = level + 1; below < level + desc_.MipLevels && levels_[below].size; below++)
        if (!level_locked(below))
          context_->UpdateSubresource(texture_.Get(), below, nullptr, level_bits(levels_[below]), levels_[below].pitch, 0);
    sampling_changed();
  }
  one.lock = std::monostate{};
  return S_OK;
}

void
Texture9Storage::discard_device() {
  for (auto &surface : surfaces_)
    if (surface)
      surface->rebind_level(nullptr, nullptr);
  // the views belong to the device that went with the old texture
  sample_views_[0].Reset();
  sample_views_[1].Reset();
  view_.Reset();
  texture_.Reset();
  context_.Reset();
}

HRESULT
Texture9Storage::reset_device(ID3D11Device *device, ID3D11DeviceContext *context) {
  std::vector<D3D11_SUBRESOURCE_DATA> data;
  data.reserve(levels_.size());
  for (auto &level : levels_)
    data.push_back({level_bits(level), level.pitch, 0});
  if (HRESULT hr = device->CreateTexture2D(&desc_, generates_levels_ ? nullptr : data.data(), &texture_); FAILED(hr))
    return hr;
  if (generates_levels_) {
    for (UINT level = 0; level < levels_.size(); level++)
      if (levels_[level].size)
        context->UpdateSubresource(texture_.Get(), level, nullptr, data[level].pSysMem, data[level].SysMemPitch, 0);
    sampling_changed();
  }
  if (desc_.BindFlags & D3D11_BIND_SHADER_RESOURCE)
    if (HRESULT hr = device->CreateShaderResourceView(texture_.Get(), nullptr, &view_); FAILED(hr))
      return hr;
  context_ = context;
  if (lod_)
    context_->SetResourceMinLOD(texture_.Get(), float(lod_));
  for (auto &surface : surfaces_)
    if (surface)
      surface->rebind_level(texture_.Get(), context);
  return S_OK;
}

// a managed texture's most detailed level (IDirect3DBaseTexture9::SetLOD), which a sampler's own states do not lift: the
// level set before it is the answer
template <typename Texture>
static DWORD
set_most_detailed(DWORD &current, DWORD lod, UINT levels, ID3D11DeviceContext *context, Texture *texture) {
  lod = std::min<DWORD>(lod, levels - 1);
  // a texture between two devices is given its level by reset_device
  if (texture && lod != current)
    context->SetResourceMinLOD(texture, float(lod));
  return std::exchange(current, lod);
}

DWORD
Texture9Storage::set_lod(DWORD lod) {
  return set_most_detailed(lod_, lod, desc_.MipLevels, context_.Get(), texture_.Get());
}

HRESULT
Texture9Storage::generate_mips() {
  // a draw makes the levels of a texture that has none of the game's
  if (!view_ || levels_.size() < 2 || generates_levels_)
    return S_OK;
  if (!can_generate_mips_)
    return D3DERR_NOTAVAILABLE;
  context_->GenerateMips(view_.Get());
  // the generated levels are the GPU's; a later lock reads the CPU's bytes, so the chain is copied back now
  return refresh_cpu_levels();
}

// The generated chain is read back through a staging texture: the copy waits for the device's work, so the bytes are the
// ones the draws that follow would sample. Only a managed texture has CPU bytes to refresh.
HRESULT
Texture9Storage::refresh_cpu_levels() {
  if (levels_.empty())
    return S_OK;

  ComPtr<ID3D11Device> device;
  texture_->GetDevice(&device);
  D3D11_TEXTURE2D_DESC desc{};
  texture_->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC staging_desc = desc;
  staging_desc.Usage = D3D11_USAGE_STAGING;
  staging_desc.BindFlags = 0;
  staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  staging_desc.MiscFlags = 0;

  ComPtr<ID3D11Texture2D> staging;
  if (!device || FAILED(device->CreateTexture2D(&staging_desc, nullptr, &staging))) {
    ERR_ONCE("D3D9: the generated mip chain has no staging texture to read back through.");
    return D3DERR_INVALIDCALL;
  }
  context_->CopyResource(staging.Get(), texture_.Get());

  for (UINT level = 0; level < levels_.size(); level++) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging.Get(), level, D3D11_MAP_READ, 0, &mapped))) {
      ERR_ONCE("D3D9: a generated mip level could not be mapped for read back.");
      return D3DERR_INVALIDCALL;
    }
    Level &one = levels_[level];
    const size_t row_bytes = std::min<size_t>(one.pitch, mapped.RowPitch);
    const size_t rows = one.pitch ? one.size / one.pitch : 0;
    for (size_t row = 0; row < rows; row++)
      memcpy(level_bits(one) + row * one.pitch, (const char *)mapped.pData + row * mapped.RowPitch, row_bytes);
    context_->Unmap(staging.Get(), level);
  }
  sampling_changed();
  return S_OK;
}

MTLD3D9Texture::MTLD3D9Texture(
    IDirect3DDevice9 *device, ComPtr<ID3D11Texture2D> texture, ComPtr<ID3D11ShaderResourceView> view,
    const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, D3DPOOL pool, UINT levels, bool can_generate_mips,
    DWORD usage, void *user_memory, UINT user_pitch
)
    : device_(device), device_ref_(device, true),
      storage_(
          std::move(texture), view, context, format, levels,
          // a lock reaches ATI1 and ATI2 in every pool (Wine device.c test_resource_access)
          pool == D3DPOOL_MANAGED || pool == D3DPOOL_SYSTEMMEM || pool == D3DPOOL_SCRATCH ||
              (usage & D3DUSAGE_DYNAMIC) != 0 || user_memory != nullptr || blocks_unknown(format),
          can_generate_mips, (usage & D3DUSAGE_DYNAMIC) && pool == D3DPOOL_DEFAULT
      ),
      format_(format), pool_(pool), usage_(usage), levels_count_(levels), user_memory_(user_memory),
      user_pitch_(user_pitch) {
  // the managed pool is the one a Reset keeps, so a managed texture is the one the device rebuilds on the device it
  // makes; every other pool is the old device's (d3d9_device.cpp's Reset)
  if (pool_ != D3DPOOL_DEFAULT)
    resources_.attach(device, &storage_);
  register_base_texture(static_cast<IDirect3DBaseTexture9 *>(static_cast<IDirect3DTexture9 *>(this)), this);
}

MTLD3D9Texture::~MTLD3D9Texture() {
  unregister_base_texture(static_cast<IDirect3DBaseTexture9 *>(static_cast<IDirect3DTexture9 *>(this)));
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DBaseTexture9) ||
      riid == __uuidof(IDirect3DTexture9)) {
    *object = static_cast<IDirect3DTexture9 *>(this);
  } else if (riid == IID_IMTLD3D9Texture) {
    *object = static_cast<IMTLD3D9Texture *>(this);
  } else if (riid == IID_IMTLD3D9LockTarget) {
    *object = static_cast<IMTLD3D9LockTarget *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (device_)
    device_->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) {
  return private_data_.set(guid, data, size, flags);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::GetPrivateData(REFGUID guid, void *data, DWORD *size) {
  return private_data_.get(guid, data, size);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::FreePrivateData(REFGUID guid) {
  return private_data_.free(guid);
}

DWORD STDMETHODCALLTYPE
MTLD3D9Texture::SetPriority(DWORD priority) {
  const DWORD previous = priority_;
  // Only D3DPOOL_MANAGED stores priority (Wine device.c test_resource_priority)
  if (pool_ == D3DPOOL_MANAGED)
    priority_ = priority;
  return previous;
}

DWORD STDMETHODCALLTYPE
MTLD3D9Texture::GetPriority() {
  return priority_;
}

void STDMETHODCALLTYPE
MTLD3D9Texture::PreLoad() {}

D3DRESOURCETYPE STDMETHODCALLTYPE
MTLD3D9Texture::GetType() {
  return D3DRTYPE_TEXTURE;
}

DWORD STDMETHODCALLTYPE
MTLD3D9Texture::SetLOD(DWORD lod) {
  return pool_ == D3DPOOL_MANAGED ? storage_.set_lod(lod) : 0;
}

DWORD STDMETHODCALLTYPE
MTLD3D9Texture::GetLOD() {
  return storage_.lod();
}

DWORD STDMETHODCALLTYPE
MTLD3D9Texture::GetLevelCount() {
  return levels_count_;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::SetAutoGenFilterType(D3DTEXTUREFILTERTYPE filter_type) {
  // D3DTEXF_NONE is refused; POINT/LINEAR/ANISOTROPIC and the quad filters are accepted. A texture without
  // D3DUSAGE_AUTOGENMIPMAP still accepts the filter -- it has no effect on it -- rather than refusing the call:
  // Wine's test_generate_mipmap sets the filter on a render-target texture and expects D3D_OK.
  if (filter_type == D3DTEXF_NONE ||
      (filter_type != D3DTEXF_POINT && filter_type != D3DTEXF_LINEAR && filter_type != D3DTEXF_ANISOTROPIC &&
       filter_type != D3DTEXF_PYRAMIDALQUAD && filter_type != D3DTEXF_GAUSSIANQUAD))
    return D3DERR_INVALIDCALL;
  autogen_filter_ = filter_type;
  return S_OK;
}

D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE
MTLD3D9Texture::GetAutoGenFilterType() {
  return autogen_filter_;
}

void STDMETHODCALLTYPE
MTLD3D9Texture::GenerateMipSubLevels() {
  if (!managed() && !generates_levels()) {
    ERR_ONCE("D3D9: the mip levels of a texture are its device's, which this build makes for a managed texture.");
    return;
  }
  if (storage_.generate_mips() == D3DERR_NOTAVAILABLE) {
    ERR_ONCE("D3D9: this texture's format has no generated mip levels (its levels are the game's own blocks).");
  }
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::GetLevelDesc(UINT level, D3DSURFACE_DESC *desc) {
  if (level >= levels_count_ || !desc)
    return D3DERR_INVALIDCALL;
  *desc = to_surface_desc(storage_.desc(), format_, pool_, level);
  desc->Usage = usage_;
  return S_OK;
}

// A level's surface names this texture as its container and shares the texture's public reference count (Wine's
// test_refcount: GetSurfaceLevel AddRefs the texture, and AddRef/Release of the surface move that same count). The
// surface object is owned by the texture and lives until the texture is destroyed.
HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::GetSurfaceLevel(UINT level, IDirect3DSurface9 **surface_level) {
  if (level >= levels_count_ || !surface_level)
    return D3DERR_INVALIDCALL;
  *surface_level = nullptr;
  auto &cached = storage_.surface(level);
  if (!cached) {
    // Only D3DUSAGE_DEPTHSTENCIL textures answer SetDepthStencilSurface (Wine test_resource_access checks Usage).
    const bool depth_bind = (usage_ & D3DUSAGE_DEPTHSTENCIL) != 0;
    auto surface = std::make_unique<MTLD3D9Surface>(
        device_, storage_.texture(), format_, pool_, false, storage_.context(), usage_, depth_bind,
        static_cast<IMTLD3D9LockTarget *>(this), level, static_cast<IDirect3DBaseTexture9 *>(this), 0, true
    );
    surface->set_share_parent(static_cast<IDirect3DBaseTexture9 *>(this));
    cached = std::move(surface);
  }
  *surface_level = cached.get();
  (*surface_level)->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::LockRect(UINT level, D3DLOCKED_RECT *locked, const RECT *rect, DWORD flags) {
  if (user_memory_) {
    if (level != 0 || !locked)
      return D3DERR_INVALIDCALL;
    const LONG left = rect ? rect->left : 0;
    const LONG top = rect ? rect->top : 0;
    const LONG right = rect ? rect->right : (LONG)(user_pitch_ / 4);
    const LONG bottom = rect ? rect->bottom : (LONG)levels_count_;
    (void)right;
    (void)bottom;
    locked->Pitch = (INT)user_pitch_;
    // A8R8G8B8-family formats are four bytes per texel; the only caller of the user-memory path is the D3D9Ex
    // system-memory contract, whose row pitch is the texture width times four.
    locked->pBits = static_cast<char *>(user_memory_) + (size_t)top * user_pitch_ + (size_t)left * 4;
    return S_OK;
  }
  if (!storage_.lockable() || storage_.dc_held())
    return D3DERR_INVALIDCALL;
  return storage_.lock(level, rect, locked, flags);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::UnlockRect(UINT level) {
  if (level >= levels_count_)
    return D3DERR_INVALIDCALL;
  // a level that is not locked still unlocks (Wine surface.c: the resource being unmapped when nothing is mapped
  // answers WINEDDERR_NOTLOCKED, which a texture's level's unlock replaces with D3D_OK; a plain surface keeps
  // D3DERR_INVALIDCALL)
  if (user_memory_)
    return level == 0 ? S_OK : D3DERR_INVALIDCALL;
  if (!storage_.lockable() || !storage_.level_locked(level))
    // any level that is not locked unlocks as D3D_OK, whether lockable or not (Wine surface.c: the resource being
    // unmapped when nothing is mapped answers WINEDDERR_NOTLOCKED, which a texture's level unlock replaces with
    // D3D_OK; the device.c test_resource_access unlocks twice and reads D3D_OK both times)
    return S_OK;
  return storage_.unlock_level(level);
}

HRESULT
MTLD3D9Texture::lock_level(UINT level, const RECT *rect, D3DLOCKED_RECT *locked, DWORD flags) {
  return LockRect(level, locked, rect, flags);
}

HRESULT
MTLD3D9Texture::unlock_level(UINT level) {
  if (!storage_.lockable())
    return D3DERR_INVALIDCALL;
  // GetSurfaceLevel surfaces share this path: a redundant UnlockRect is D3D_OK for D3DRTYPE_TEXTURE.
  if (!storage_.level_locked(level))
    return S_OK;
  return storage_.unlock_level(level);
}

void
MTLD3D9Texture::acquire_dc() {
  storage_.acquire_dc();
}

void
MTLD3D9Texture::release_dc() {
  storage_.release_dc();
}

// a managed texture's bytes are the same bytes wherever they are written, and a lock of one uploads the level it
// wrote, so the region it names is covered already
HRESULT STDMETHODCALLTYPE
MTLD3D9Texture::AddDirtyRect(const RECT *) {
  return S_OK;
}

MTLD3D9CubeTexture::MTLD3D9CubeTexture(
    IDirect3DDevice9 *device, ComPtr<ID3D11Texture2D> texture, ComPtr<ID3D11ShaderResourceView> view,
    const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, D3DPOOL pool, UINT levels, bool can_generate_mips,
    DWORD usage
)
    : device_(device), device_ref_(device, true),
      storage_(
          std::move(texture), view, context, format, levels,
          pool == D3DPOOL_MANAGED || pool == D3DPOOL_SYSTEMMEM || pool == D3DPOOL_SCRATCH ||
              (usage & D3DUSAGE_DYNAMIC) != 0 || blocks_unknown(format),
          can_generate_mips, (usage & D3DUSAGE_DYNAMIC) && pool == D3DPOOL_DEFAULT
      ),
      format_(format), pool_(pool), usage_(usage), levels_count_(levels) {
  if (pool_ != D3DPOOL_DEFAULT)
    resources_.attach(device, &storage_);
  register_base_texture(static_cast<IDirect3DBaseTexture9 *>(static_cast<IDirect3DCubeTexture9 *>(this)), this);
}

MTLD3D9CubeTexture::~MTLD3D9CubeTexture() {
  unregister_base_texture(static_cast<IDirect3DBaseTexture9 *>(static_cast<IDirect3DCubeTexture9 *>(this)));
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DBaseTexture9) ||
      riid == __uuidof(IDirect3DCubeTexture9)) {
    *object = static_cast<IDirect3DCubeTexture9 *>(this);
  } else if (riid == IID_IMTLD3D9Texture) {
    *object = static_cast<IMTLD3D9Texture *>(this);
  } else if (riid == IID_IMTLD3D9LockTarget) {
    *object = static_cast<IMTLD3D9LockTarget *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (device_)
    device_->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) {
  return private_data_.set(guid, data, size, flags);
}
HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::GetPrivateData(REFGUID guid, void *data, DWORD *size) {
  return private_data_.get(guid, data, size);
}
HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::FreePrivateData(REFGUID guid) {
  return private_data_.free(guid);
}
DWORD STDMETHODCALLTYPE MTLD3D9CubeTexture::SetPriority(DWORD priority) {
  const DWORD previous = priority_;
  if (pool_ == D3DPOOL_MANAGED)
    priority_ = priority;
  return previous;
}
DWORD STDMETHODCALLTYPE MTLD3D9CubeTexture::GetPriority() { return priority_; }
void STDMETHODCALLTYPE MTLD3D9CubeTexture::PreLoad() {}
D3DRESOURCETYPE STDMETHODCALLTYPE MTLD3D9CubeTexture::GetType() { return D3DRTYPE_CUBETEXTURE; }
DWORD STDMETHODCALLTYPE MTLD3D9CubeTexture::SetLOD(DWORD lod) {
  return pool_ == D3DPOOL_MANAGED ? storage_.set_lod(lod) : 0;
}
DWORD STDMETHODCALLTYPE MTLD3D9CubeTexture::GetLOD() { return storage_.lod(); }
DWORD STDMETHODCALLTYPE MTLD3D9CubeTexture::GetLevelCount() { return levels_count_; }
HRESULT STDMETHODCALLTYPE MTLD3D9CubeTexture::SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) {
  return D3DERR_INVALIDCALL;
}
D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE MTLD3D9CubeTexture::GetAutoGenFilterType() { return D3DTEXF_LINEAR; }
void STDMETHODCALLTYPE MTLD3D9CubeTexture::GenerateMipSubLevels() {
  if (managed())
    storage_.generate_mips();
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::GetLevelDesc(UINT level, D3DSURFACE_DESC *desc) {
  if (level >= levels_count_ || !desc)
    return D3DERR_INVALIDCALL;
  *desc = to_surface_desc(storage_.desc(), format_, pool_, level);
  desc->Usage = usage_;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::GetCubeMapSurface(D3DCUBEMAP_FACES face, UINT level, IDirect3DSurface9 **surface_level) {
  if ((UINT)face > 5 || level >= levels_count_ || !surface_level)
    return D3DERR_INVALIDCALL;
  *surface_level = nullptr;
  const UINT slot = subresource(face, level);
  auto &cached = storage_.surface(slot);
  if (!cached) {
    auto surface = std::make_unique<MTLD3D9Surface>(
        device_, storage_.texture(), format_, pool_, false, storage_.context(), usage_, false,
        static_cast<IMTLD3D9LockTarget *>(this), level, static_cast<IDirect3DBaseTexture9 *>(this), (UINT)face, true
    );
    surface->set_share_parent(static_cast<IDirect3DBaseTexture9 *>(this));
    cached = std::move(surface);
  }
  *surface_level = cached.get();
  (*surface_level)->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::LockRect(D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT *locked, const RECT *rect, DWORD flags) {
  if ((UINT)face > 5 || level >= levels_count_ || !storage_.lockable() || storage_.dc_held())
    return D3DERR_INVALIDCALL;
  return storage_.lock(subresource(face, level), rect, locked, flags);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::UnlockRect(D3DCUBEMAP_FACES face, UINT level) {
  if ((UINT)face > 5 || !storage_.lockable())
    return D3DERR_INVALIDCALL;
  const UINT sub = subresource(face, level);
  if (!storage_.level_locked(sub))
    // a level that is not locked unlocks, as a 2D texture's does (Wine device.c test_lockrect_invalid)
    return S_OK;
  return storage_.unlock_level(sub);
}

HRESULT
MTLD3D9CubeTexture::lock_level(UINT level, const RECT *rect, D3DLOCKED_RECT *locked, DWORD flags) {
  // Same gate as LockRect: surface locks must not bypass the pool/usage lockability check.
  if (!storage_.lockable() || storage_.dc_held())
    return D3DERR_INVALIDCALL;
  return storage_.lock(level, rect, locked, flags);
}

HRESULT
MTLD3D9CubeTexture::unlock_level(UINT level) {
  if (!storage_.lockable())
    return D3DERR_INVALIDCALL;
  // Wine device.c test_getdc: UnlockRect of a face that is not locked while another face holds GetDC returns S_OK.
  if (!storage_.level_locked(level))
    return storage_.dc_held() ? S_OK : D3DERR_INVALIDCALL;
  return storage_.unlock_level(level);
}

void
MTLD3D9CubeTexture::acquire_dc() {
  storage_.acquire_dc();
}

void
MTLD3D9CubeTexture::release_dc() {
  storage_.release_dc();
}

HRESULT STDMETHODCALLTYPE
MTLD3D9CubeTexture::AddDirtyRect(D3DCUBEMAP_FACES, const RECT *) {
  return S_OK;
}

bool
SamplerState9::supported(D3DSAMPLERSTATETYPE type) {
  switch (type) {
  case D3DSAMP_MINFILTER:
  case D3DSAMP_MAGFILTER:
  case D3DSAMP_MIPFILTER:
  case D3DSAMP_ADDRESSU:
  case D3DSAMP_ADDRESSV:
  case D3DSAMP_ADDRESSW:
  case D3DSAMP_MAXANISOTROPY:
  case D3DSAMP_MIPMAPLODBIAS:
  case D3DSAMP_MAXMIPLEVEL:
  case D3DSAMP_BORDERCOLOR:
  case D3DSAMP_SRGBTEXTURE:
  case D3DSAMP_ELEMENTINDEX:
  case D3DSAMP_DMAPOFFSET:
    return true;
  default:
    return false;
  }
}

bool
SamplerState9::usable_value(D3DSAMPLERSTATETYPE type, DWORD) {
  // D3D9 keeps any value of a state it has, and a draw reads the value the way DXVK's DecodeFilter, DecodeMipFilter
  // and DecodeAddressMode do (state() below)
  return supported(type);
}

HRESULT
SamplerState9::set(D3DSAMPLERSTATETYPE type, DWORD value) {
  if (!supported(type) || !usable_value(type, value)) {
    ERR_ONCE("D3D9: this sampler state or value is not honoured yet; the sampler keeps the value it had.");
    return D3DERR_INVALIDCALL;
  }

  switch (type) {
  case D3DSAMP_MINFILTER:
    min_filter_ = (D3DTEXTUREFILTERTYPE)value;
    break;
  case D3DSAMP_MAGFILTER:
    mag_filter_ = (D3DTEXTUREFILTERTYPE)value;
    break;
  case D3DSAMP_MIPFILTER:
    mip_filter_ = (D3DTEXTUREFILTERTYPE)value;
    break;
  case D3DSAMP_ADDRESSU:
    address_u_ = (D3DTEXTUREADDRESS)value;
    break;
  case D3DSAMP_ADDRESSV:
    address_v_ = (D3DTEXTUREADDRESS)value;
    break;
  case D3DSAMP_ADDRESSW:
    address_w_ = (D3DTEXTUREADDRESS)value;
    break;
  case D3DSAMP_MAXANISOTROPY:
    max_anisotropy_ = value;
    break;
  case D3DSAMP_MIPMAPLODBIAS:
    mip_lod_bias_ = value;
    break;
  case D3DSAMP_MAXMIPLEVEL:
    max_mip_level_ = value;
    break;
  case D3DSAMP_BORDERCOLOR:
    border_color_ = value;
    break;
  case D3DSAMP_SRGBTEXTURE:
    srgb_texture_ = value;
    break;
  case D3DSAMP_ELEMENTINDEX:
    element_index_ = value;
    break;
  case D3DSAMP_DMAPOFFSET:
    dmap_offset_ = value;
    break;
  default:
    return S_OK;
  }
  // filter/address/anisotropy rebuild the D3D11 sampler; SRGB and friends are recorded for Get without remaking it
  if (type == D3DSAMP_MINFILTER || type == D3DSAMP_MAGFILTER || type == D3DSAMP_MIPFILTER ||
      type == D3DSAMP_ADDRESSU || type == D3DSAMP_ADDRESSV || type == D3DSAMP_ADDRESSW ||
      type == D3DSAMP_MAXANISOTROPY || type == D3DSAMP_MIPMAPLODBIAS || type == D3DSAMP_MAXMIPLEVEL ||
      type == D3DSAMP_BORDERCOLOR)
    current_ = false;
  return S_OK;
}

HRESULT
SamplerState9::get(D3DSAMPLERSTATETYPE type, DWORD *value) const {
  if (!value || !supported(type))
    return D3DERR_INVALIDCALL;
  switch (type) {
  case D3DSAMP_MINFILTER:
    *value = min_filter_;
    break;
  case D3DSAMP_MAGFILTER:
    *value = mag_filter_;
    break;
  case D3DSAMP_MIPFILTER:
    *value = mip_filter_;
    break;
  case D3DSAMP_ADDRESSU:
    *value = address_u_;
    break;
  case D3DSAMP_ADDRESSV:
    *value = address_v_;
    break;
  case D3DSAMP_ADDRESSW:
    *value = address_w_;
    break;
  case D3DSAMP_MAXANISOTROPY:
    *value = max_anisotropy_;
    break;
  case D3DSAMP_MIPMAPLODBIAS:
    *value = mip_lod_bias_;
    break;
  case D3DSAMP_MAXMIPLEVEL:
    *value = max_mip_level_;
    break;
  case D3DSAMP_BORDERCOLOR:
    *value = border_color_;
    break;
  case D3DSAMP_SRGBTEXTURE:
    *value = srgb_texture_;
    break;
  case D3DSAMP_ELEMENTINDEX:
    *value = element_index_;
    break;
  case D3DSAMP_DMAPOFFSET:
    *value = dmap_offset_;
    break;
  default:
    *value = 0;
    break;
  }
  return S_OK;
}

ID3D11SamplerState *
SamplerState9::state(ID3D11Device *device) {
  if (current_)
    return sampler_.Get();

  // DXVK d3d9_device.cpp BindSampler: a filter past POINT is a linear one, a mip filter of NONE samples one level, and
  // an anisotropic minification filter with mips is anisotropic sampling with the game's count
  const bool min_linear = min_filter_ > D3DTEXF_POINT, mag_linear = mag_filter_ > D3DTEXF_POINT;
  const bool mips = mip_filter_ != D3DTEXF_NONE, mip_linear = mip_filter_ > D3DTEXF_POINT;
  D3D11_SAMPLER_DESC desc{};
  if (mips && min_filter_ == D3DTEXF_ANISOTROPIC) {
    desc.Filter = D3D11_FILTER_ANISOTROPIC;
    desc.MaxAnisotropy = std::clamp<UINT>(max_anisotropy_, 1, 16);
  } else {
    desc.Filter = D3D11_ENCODE_BASIC_FILTER(
        min_linear ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT,
        mag_linear ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT,
        mip_linear ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT, D3D11_FILTER_REDUCTION_TYPE_STANDARD
    );
    desc.MaxAnisotropy = 1;
  }
  // a cube is filtered within each face (MULLION_FILTER_CUBE_SEAMS), as DXVK's d3d9.seamlessCubes = False does
  desc.Filter = static_cast<D3D11_FILTER>(desc.Filter | MULLION_FILTER_CUBE_SEAMS);
  desc.AddressU = address_of(address_u_);
  desc.AddressV = address_of(address_v_);
  desc.AddressW = address_of(address_w_);
  // the levels a draw samples: from D3DSAMP_MAXMIPLEVEL (the largest level, counted from the top) down, offset by
  // D3DSAMP_MIPMAPLODBIAS, or the top level alone without a mip filter
  if (mips) {
    float bias = 0.0f;
    memcpy(&bias, &mip_lod_bias_, sizeof(bias));
    desc.MipLODBias = std::isfinite(bias) ? std::clamp(bias, -16.0f, 15.99f) : 0.0f;
    desc.MinLOD = (float)std::min<DWORD>(max_mip_level_, 16);
    desc.MaxLOD = 16.0f;
  } else {
    desc.MipLODBias = 0.0f;
    desc.MinLOD = 0.0f;
    desc.MaxLOD = 0.0f;
  }
  desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
  // D3DSAMP_BORDERCOLOR: Metal borders in transparent black, opaque black or opaque white, and DXVK over MoltenVK
  // borders in transparent black for 0, opaque white for 0xFFFFFFFF and opaque black for every other colour
  const float border = border_color_ == 0xFFFFFFFF ? 1.0f : 0.0f;
  desc.BorderColor[0] = desc.BorderColor[1] = desc.BorderColor[2] = border;
  desc.BorderColor[3] = border_color_ == 0 ? 0.0f : 1.0f;
  sampler_.Reset();
  if (FAILED(device->CreateSamplerState(&desc, &sampler_)))
    return nullptr;
  current_ = true;
  return sampler_.Get();
}

const D3DSAMPLERSTATETYPE *
SamplerState9::all_types(UINT &count) {
  static const D3DSAMPLERSTATETYPE types[] = {
      D3DSAMP_MINFILTER,   D3DSAMP_MAGFILTER,  D3DSAMP_MIPFILTER,    D3DSAMP_ADDRESSU,    D3DSAMP_ADDRESSV,
      D3DSAMP_ADDRESSW,    D3DSAMP_MAXANISOTROPY, D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL, D3DSAMP_BORDERCOLOR,
      D3DSAMP_SRGBTEXTURE, D3DSAMP_ELEMENTINDEX, D3DSAMP_DMAPOFFSET,
  };
  count = (UINT)(sizeof(types) / sizeof(types[0]));
  return types;
}

bool
TextureStageState9::supported(D3DTEXTURESTAGESTATETYPE type) {
  switch (type) {
  case D3DTSS_COLOROP:
  case D3DTSS_COLORARG1:
  case D3DTSS_COLORARG2:
  case D3DTSS_ALPHAOP:
  case D3DTSS_ALPHAARG1:
  case D3DTSS_ALPHAARG2:
  case D3DTSS_BUMPENVMAT00:
  case D3DTSS_BUMPENVMAT01:
  case D3DTSS_BUMPENVMAT10:
  case D3DTSS_BUMPENVMAT11:
  case D3DTSS_TEXCOORDINDEX:
  case D3DTSS_BUMPENVLSCALE:
  case D3DTSS_BUMPENVLOFFSET:
  case D3DTSS_TEXTURETRANSFORMFLAGS:
  case D3DTSS_COLORARG0:
  case D3DTSS_ALPHAARG0:
  case D3DTSS_RESULTARG:
  case D3DTSS_CONSTANT:
    return true;
  default:
    return false;
  }
}

const D3DTEXTURESTAGESTATETYPE *
TextureStageState9::all_types(UINT &count) {
  static const D3DTEXTURESTAGESTATETYPE types[] = {
      D3DTSS_COLOROP,       D3DTSS_COLORARG1,  D3DTSS_COLORARG2,          D3DTSS_ALPHAOP,   D3DTSS_ALPHAARG1,
      D3DTSS_ALPHAARG2,     D3DTSS_BUMPENVMAT00, D3DTSS_BUMPENVMAT01,     D3DTSS_BUMPENVMAT10, D3DTSS_BUMPENVMAT11,
      D3DTSS_TEXCOORDINDEX, D3DTSS_BUMPENVLSCALE, D3DTSS_BUMPENVLOFFSET, D3DTSS_TEXTURETRANSFORMFLAGS,
      D3DTSS_COLORARG0,     D3DTSS_ALPHAARG0,  D3DTSS_RESULTARG,          D3DTSS_CONSTANT,
  };
  count = (UINT)(sizeof(types) / sizeof(types[0]));
  return types;
}

bool
TextureStageState9::usable_value(D3DTEXTURESTAGESTATETYPE type, DWORD value) {
  switch (type) {
  case D3DTSS_COLOROP:
  case D3DTSS_ALPHAOP: {
    // the operations the eight-stage combiner honours: every D3DTEXTUREOP but the four this build refuses, the
    // ones that would blend differently than the formula the pixel shader carries. PREMODULATE is not defined on
    // D3D9's feature levels and the two bump-environment maps are real effects their own maths, which would need
    // their BUMPENVMAT matrices read in the pixel shader; drawing them as a different operation would be worse.
    // D3DTOP_DOTPRODUCT3 is refused at set as an operation this build has not (tests/d3d9/d3d9_texture.cpp)
    switch (value) {
    case D3DTOP_DISABLE:
    case D3DTOP_SELECTARG1:
    case D3DTOP_SELECTARG2:
    case D3DTOP_MODULATE:
    case D3DTOP_MODULATE2X:
    case D3DTOP_MODULATE4X:
    case D3DTOP_ADD:
    case D3DTOP_ADDSIGNED:
    case D3DTOP_ADDSIGNED2X:
    case D3DTOP_SUBTRACT:
    case D3DTOP_ADDSMOOTH:
    case D3DTOP_BLENDDIFFUSEALPHA:
    case D3DTOP_BLENDTEXTUREALPHA:
    case D3DTOP_BLENDFACTORALPHA:
    case D3DTOP_BLENDTEXTUREALPHAPM:
    case D3DTOP_BLENDCURRENTALPHA:
    case D3DTOP_MODULATEALPHA_ADDCOLOR:
    case D3DTOP_MODULATECOLOR_ADDALPHA:
    case D3DTOP_MODULATEINVALPHA_ADDCOLOR:
    case D3DTOP_MODULATEINVCOLOR_ADDALPHA:
    case D3DTOP_MULTIPLYADD:
    case D3DTOP_LERP:
      return true;
    default:
      return false;
    }
  }
  case D3DTSS_COLORARG1:
  case D3DTSS_COLORARG2:
  case D3DTSS_ALPHAARG1:
  case D3DTSS_ALPHAARG2:
  case D3DTSS_COLORARG0:
  case D3DTSS_ALPHAARG0:
  case D3DTSS_RESULTARG: {
    // the modifiers are honoured by the combiner's argument decoder (D3DTA_COMPLEMENT reads 1 - value,
    // D3DTA_ALPHAREPLICATE replicates the value's alpha to all four channels, and both may combine); a complemented
    // texture argument is refused, as is anything past those two modifiers (tests/d3d9/d3d9_texture.cpp)
    if (value & ~(DWORD)(D3DTA_SELECTMASK | D3DTA_COMPLEMENT | D3DTA_ALPHAREPLICATE))
      return false;
    if ((value & D3DTA_COMPLEMENT) && (value & D3DTA_SELECTMASK) == D3DTA_TEXTURE)
      return false;
    switch (value & D3DTA_SELECTMASK) {
    case D3DTA_TEXTURE:
    case D3DTA_DIFFUSE:
    case D3DTA_CURRENT:
    case D3DTA_TFACTOR:
    case D3DTA_SPECULAR:
    case D3DTA_TEMP:
    case D3DTA_CONSTANT:
      return true;
    default:
      return false;
    }
  }
  case D3DTSS_TEXCOORDINDEX:
    // stages default to their own index; generated coordinates and higher indices are stored for Get
    return true;
  case D3DTSS_TEXTURETRANSFORMFLAGS:
    // D3D9 stores the flags a game sets and the fixed-function pixel shader reads them (tests/d3d9/
    // fixed_function_shaders.cpp, texture_coordinate): D3DTTFF_COUNT1 passes the coordinate through, COUNT2 crops it,
    // a PROJECTED stage divides by the third coordinate for COUNT3 and by the fourth for every other combination, and
    // D3DTTFF_PROJECTED alone acts like COUNT4 (Microsoft Learn, D3DTEXTURETRANSFORMFLAGS; Wine visual.c's
    // projected_textures_test sets 0xffffffff and COUNT1 and expects the flags back from Get). A value this device
    // does not recognise is therefore stored, not refused.
    return true;
  case D3DTSS_BUMPENVMAT00:
  case D3DTSS_BUMPENVMAT01:
  case D3DTSS_BUMPENVMAT10:
  case D3DTSS_BUMPENVMAT11:
  case D3DTSS_BUMPENVLSCALE:
  case D3DTSS_BUMPENVLOFFSET:
  case D3DTSS_CONSTANT:
    return true;
  default:
    return false;
  }
}

void
TextureStageState9::bump_env(float matrix[4], float &lscale, float &loffset) const {
  const DWORD values[4] = {bump_env_mat00_, bump_env_mat01_, bump_env_mat10_, bump_env_mat11_};
  for (UINT at = 0; at < 4; at++)
    memcpy(&matrix[at], &values[at], sizeof(float));
  memcpy(&lscale, &bump_env_lscale_, sizeof(float));
  memcpy(&loffset, &bump_env_loffset_, sizeof(float));
}

HRESULT
TextureStageState9::set(D3DTEXTURESTAGESTATETYPE type, DWORD value) {
  if (!supported(type) || !usable_value(type, value)) {
    ERR_ONCE("D3D9: this texture stage state or value is not honoured yet; the stage keeps the value it had.");
    return D3DERR_INVALIDCALL;
  }
  switch (type) {
  case D3DTSS_COLOROP:
    colour_op_ = value;
    break;
  case D3DTSS_COLORARG1:
    colour_arg1_ = value;
    break;
  case D3DTSS_COLORARG2:
    colour_arg2_ = value;
    break;
  case D3DTSS_ALPHAOP:
    alpha_op_ = value;
    break;
  case D3DTSS_ALPHAARG1:
    alpha_arg1_ = value;
    break;
  case D3DTSS_ALPHAARG2:
    alpha_arg2_ = value;
    break;
  case D3DTSS_COLORARG0:
    colour_arg0_ = value;
    break;
  case D3DTSS_ALPHAARG0:
    alpha_arg0_ = value;
    break;
  case D3DTSS_RESULTARG:
    result_arg_ = value;
    break;
  case D3DTSS_CONSTANT:
    constant_ = value;
    break;
  case D3DTSS_BUMPENVMAT00:
    bump_env_mat00_ = value;
    break;
  case D3DTSS_BUMPENVMAT01:
    bump_env_mat01_ = value;
    break;
  case D3DTSS_BUMPENVMAT10:
    bump_env_mat10_ = value;
    break;
  case D3DTSS_BUMPENVMAT11:
    bump_env_mat11_ = value;
    break;
  case D3DTSS_BUMPENVLSCALE:
    bump_env_lscale_ = value;
    break;
  case D3DTSS_BUMPENVLOFFSET:
    bump_env_loffset_ = value;
    break;
  case D3DTSS_TEXCOORDINDEX:
    texcoord_index_ = value;
    break;
  case D3DTSS_TEXTURETRANSFORMFLAGS:
    texture_transform_flags_ = value;
    break;
  default:
    return S_OK;
  }
  return S_OK;
}

HRESULT
TextureStageState9::get(D3DTEXTURESTAGESTATETYPE type, DWORD *value) const {
  if (!value || !supported(type))
    return D3DERR_INVALIDCALL;
  switch (type) {
  case D3DTSS_COLOROP:
    *value = colour_op_;
    break;
  case D3DTSS_COLORARG1:
    *value = colour_arg1_;
    break;
  case D3DTSS_COLORARG2:
    *value = colour_arg2_;
    break;
  case D3DTSS_ALPHAOP:
    *value = alpha_op_;
    break;
  case D3DTSS_ALPHAARG1:
    *value = alpha_arg1_;
    break;
  case D3DTSS_ALPHAARG2:
    *value = alpha_arg2_;
    break;
  case D3DTSS_COLORARG0:
    *value = colour_arg0_;
    break;
  case D3DTSS_ALPHAARG0:
    *value = alpha_arg0_;
    break;
  case D3DTSS_RESULTARG:
    *value = result_arg_;
    break;
  case D3DTSS_CONSTANT:
    *value = constant_;
    break;
  case D3DTSS_BUMPENVMAT00:
    *value = bump_env_mat00_;
    break;
  case D3DTSS_BUMPENVMAT01:
    *value = bump_env_mat01_;
    break;
  case D3DTSS_BUMPENVMAT10:
    *value = bump_env_mat10_;
    break;
  case D3DTSS_BUMPENVMAT11:
    *value = bump_env_mat11_;
    break;
  case D3DTSS_BUMPENVLSCALE:
    *value = bump_env_lscale_;
    break;
  case D3DTSS_BUMPENVLOFFSET:
    *value = bump_env_loffset_;
    break;
  case D3DTSS_TEXCOORDINDEX:
    *value = texcoord_index_;
    break;
  case D3DTSS_TEXTURETRANSFORMFLAGS:
    *value = texture_transform_flags_;
    break;
  default:
    *value = 0;
    break;
  }
  return S_OK;
}

void
TextureStageState9::constants(UINT32 ops[4], UINT32 args[4], bool current_as_previous) const {
  auto argument = [&](DWORD value) -> UINT32 {
    if (current_as_previous && (value & D3DTA_SELECTMASK) == D3DTA_CURRENT)
      return 3;
    return argument_of(value);
  };
  ops[0] = operation_of(colour_op_);
  ops[1] = argument(colour_arg1_);
  ops[2] = argument(colour_arg2_);
  ops[3] = operation_of(alpha_op_);
  args[0] = argument(alpha_arg1_);
  args[1] = argument(alpha_arg2_);
  args[2] = 0;
  args[3] = 0;
}

void
TextureStageState9::eight_board(UINT32 ops[4], UINT32 args[4], UINT32 args0[4]) const {
  // the eight-stage combiner's board row: every value stays the raw D3D9 one it was set with, so the pixel shader
  // decodes the argument's modifiers itself and the raw D3DTOP values drive the operations (d3d9_texmemory.hpp's
  // instruction counts are the two-stage encodings, which this path does not use)
  ops[0] = (UINT32)colour_op_;
  ops[1] = (UINT32)colour_arg1_;
  ops[2] = (UINT32)colour_arg2_;
  ops[3] = (UINT32)alpha_op_;
  args[0] = (UINT32)alpha_arg1_;
  args[1] = (UINT32)alpha_arg2_;
  args[2] = (UINT32)result_arg_;
  args[3] = (UINT32)texture_transform_flags_;
  args0[0] = (UINT32)colour_arg0_;
  args0[1] = (UINT32)alpha_arg0_;
  // the coordinate pass-through index: the raw D3DTSS_TEXCOORDINDEX keeps the texture-coordinate generation flags in
  // its upper half, which this build does not generate coordinates for; such a stage's coordinate stays zero (Wine's
  // fixed-function vertex shader fills the varying the vertex does not carry with vec4(0))
  args0[2] = (texcoord_index_ & 0xFFFF0000u) ? 0xffffffffu : texcoord_index_;
  args0[3] = 0;
}

void
Volume9Storage::init_levels(UINT width, UINT height, UINT depth, UINT levels) {
  levels_.resize(levels);
  for (UINT mip = 0; mip < levels; mip++) {
    Level &one = levels_[mip];
    one.width = std::max(1u, width >> mip);
    one.height = std::max(1u, height >> mip);
    one.depth = std::max(1u, depth >> mip);
    one.pitch = format_row_pitch(format_, one.width);
    if (!one.pitch)
      one.pitch = one.width * (pixel_bytes_ ? pixel_bytes_ : 4);
    one.slice_pitch = one.pitch * format_height_blocks(format_, one.height);
    one.bytes.resize((size_t)std::max(one.slice_pitch, lock_pitch(format_, one.width, 0) * one.height) * one.depth);
  }
}

Volume9Storage::Volume9Storage(
    ComPtr<ID3D11Texture3D> texture, const ComPtr<ID3D11ShaderResourceView> &view,
    const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, bool lockable, bool dynamic
)
    : texture_(std::move(texture)), view_(view), context_(context), lockable_(lockable), dynamic_(dynamic),
      format_(format), pixel_bytes_(pixel_size(format)) {
  if (texture_)
    texture_->GetDesc(&desc_);
  if (!lockable_)
    return;
  init_levels(desc_.Width, desc_.Height, desc_.Depth, desc_.MipLevels ? desc_.MipLevels : 1);
}

Volume9Storage::Volume9Storage(D3DFORMAT format, UINT width, UINT height, UINT depth, UINT levels, bool dynamic)
    : lockable_(true), dynamic_(dynamic), format_(format), pixel_bytes_(pixel_size(format)) {
  desc_.Width = width;
  desc_.Height = height;
  desc_.Depth = depth;
  desc_.MipLevels = levels;
  desc_.Format = DXGI_FORMAT_UNKNOWN;
  desc_.Usage = D3D11_USAGE_STAGING;
  init_levels(width, height, depth, levels);
}

HRESULT
Volume9Storage::lock(UINT level, const D3DBOX *box, D3DLOCKED_BOX *locked, DWORD flags) {
  if (!locked)
    return D3DERR_INVALIDCALL;
  locked->RowPitch = 0;
  locked->SlicePitch = 0;
  locked->pBits = nullptr;
  if (!lockable_ || level >= levels_.size() || !std::holds_alternative<std::monostate>(lock_))
    return D3DERR_INVALIDCALL;
  if (!valid_texture_lock(dynamic_, flags))
    return D3DERR_INVALIDCALL;
  if ((flags & D3DLOCK_DISCARD) && box)
    return D3DERR_INVALIDCALL;

  Level &one = levels_[level];
  UINT left = 0, top = 0, front = 0;
  if (box) {
    if (box->Left >= box->Right || box->Top >= box->Bottom || box->Front >= box->Back || box->Right > one.width ||
        box->Bottom > one.height || box->Back > one.depth)
      return D3DERR_INVALIDCALL;
    // Compressed / YUV volumes refuse mid-block lock starts; edges may be short only at the mip boundary
    // (Wine device.c test_volume_blocks: level-0 partial blocks fail, level-1 half-block boxes succeed).
    if (block_size(format_)) {
      if (!block_aligned(box->Left, box->Right, one.width) || !block_aligned(box->Top, box->Bottom, one.height))
        return D3DERR_INVALIDCALL;
    } else if (format_ == D3DFMT_YUY2 || format_ == D3DFMT_UYVY) {
      if (box->Left & 1)
        return D3DERR_INVALIDCALL;
      if ((box->Right & 1) && box->Right != one.width)
        return D3DERR_INVALIDCALL;
    }
    left = box->Left;
    top = box->Top;
    front = box->Front;
  }
  if (dynamic_ && (flags & D3DLOCK_DISCARD))
    std::fill(one.bytes.begin(), one.bytes.end(), 0);

  const UINT pitch = lock_pitch(format_, one.width, one.pitch);
  const UINT slice_pitch = blocks_unknown(format_) ? pitch * one.height : one.slice_pitch;
  const size_t offset = (size_t)front * slice_pitch + lock_offset(format_, pitch, left, top);
  locked->RowPitch = (INT)pitch;
  locked->SlicePitch = (INT)slice_pitch;
  locked->pBits = one.bytes.data() + offset;
  if ((flags & D3DLOCK_READONLY) || desc_.Usage == D3D11_USAGE_STAGING)
    lock_ = CpuTextureLock{};
  else if (box && !blocks_unknown(format_))
    lock_ = TextureUpload{level, {left, top, front, box->Right, box->Bottom, box->Back}, offset};
  else
    lock_ = TextureUpload{level, {0, 0, 0, one.width, one.height, one.depth}, 0};
  return S_OK;
}

HRESULT
Volume9Storage::unlock() {
  if (std::holds_alternative<std::monostate>(lock_))
    return D3DERR_INVALIDCALL;
  if (auto upload = std::get_if<TextureUpload>(&lock_)) {
    const auto &one = levels_[upload->level];
    context_->UpdateSubresource(
        texture_.Get(), upload->level, &upload->box, one.bytes.data() + upload->offset, one.pitch, one.slice_pitch
    );
  }
  lock_ = std::monostate{};
  return S_OK;
}

void
Volume9Storage::discard_device() {
  view_.Reset();
  texture_.Reset();
  context_.Reset();
}

HRESULT
Volume9Storage::reset_device(ID3D11Device *device, ID3D11DeviceContext *context) {
  std::vector<D3D11_SUBRESOURCE_DATA> data;
  data.reserve(levels_.size());
  for (auto &level : levels_)
    data.push_back({level.bytes.data(), level.pitch, level.slice_pitch});
  if (HRESULT hr = device->CreateTexture3D(&desc_, data.data(), &texture_); FAILED(hr))
    return hr;
  if (desc_.BindFlags & D3D11_BIND_SHADER_RESOURCE)
    if (HRESULT hr = device->CreateShaderResourceView(texture_.Get(), nullptr, &view_); FAILED(hr))
      return hr;
  context_ = context;
  if (lod_)
    context_->SetResourceMinLOD(texture_.Get(), float(lod_));
  return S_OK;
}

DWORD
Volume9Storage::set_lod(DWORD lod) {
  return set_most_detailed(lod_, lod, desc_.MipLevels, context_.Get(), texture_.Get());
}

MTLD3D9VolumeTexture::MTLD3D9VolumeTexture(
    IDirect3DDevice9 *device, ComPtr<ID3D11Texture3D> texture, ComPtr<ID3D11ShaderResourceView> view,
    const ComPtr<ID3D11DeviceContext> &context, D3DFORMAT format, D3DPOOL pool, UINT levels, DWORD usage
)
    : device_(device), device_ref_(device, true),
      storage_(
          std::move(texture), view, context, format,
          pool == D3DPOOL_MANAGED || pool == D3DPOOL_SYSTEMMEM || pool == D3DPOOL_SCRATCH ||
              (usage & D3DUSAGE_DYNAMIC) != 0,
          (usage & D3DUSAGE_DYNAMIC) != 0
      ),
      format_(format), width_(0), height_(0), depth_(0), pool_(pool), usage_(usage), levels_count_(levels) {
  if (storage_.texture()) {
    D3D11_TEXTURE3D_DESC desc{};
    storage_.texture()->GetDesc(&desc);
    width_ = desc.Width;
    height_ = desc.Height;
    depth_ = desc.Depth;
  }
  if (pool_ != D3DPOOL_DEFAULT)
    resources_.attach(device, &storage_);
  register_base_texture(static_cast<IDirect3DBaseTexture9 *>(static_cast<IDirect3DVolumeTexture9 *>(this)), this);
}

MTLD3D9VolumeTexture::MTLD3D9VolumeTexture(
    IDirect3DDevice9 *device, D3DFORMAT format, D3DPOOL pool, UINT width, UINT height, UINT depth, UINT levels,
    DWORD usage
)
    : device_(device), device_ref_(device, true),
      storage_(format, width, height, depth, levels, (usage & D3DUSAGE_DYNAMIC) != 0), format_(format), width_(width),
      height_(height), depth_(depth), pool_(pool), usage_(usage), levels_count_(levels) {
  register_base_texture(static_cast<IDirect3DBaseTexture9 *>(static_cast<IDirect3DVolumeTexture9 *>(this)), this);
}

ID3D11ShaderResourceView *
MTLD3D9VolumeTexture::view(bool srgb) {
  ID3D11ShaderResourceView *base = storage_.view();
  if (!base)
    return nullptr;
  // a Reset makes the storage another view, and these were made from the old one
  if (sample_views_of_ != base) {
    sample_views_[0].Reset();
    sample_views_[1].Reset();
    sample_views_of_ = base;
  }
  ComPtr<ID3D11ShaderResourceView> &slot = sample_views_[srgb ? 1 : 0];
  if (!slot)
    slot = sample_view_of(base, to_dxgi_view_format(format_, srgb));
  return slot.Get();
}

MTLD3D9VolumeTexture::~MTLD3D9VolumeTexture() {
  unregister_base_texture(static_cast<IDirect3DBaseTexture9 *>(static_cast<IDirect3DVolumeTexture9 *>(this)));
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DBaseTexture9) ||
      riid == __uuidof(IDirect3DVolumeTexture9)) {
    *object = static_cast<IDirect3DVolumeTexture9 *>(this);
  } else if (riid == IID_IMTLD3D9Texture) {
    *object = static_cast<IMTLD3D9Texture *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (device_)
    device_->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) {
  return private_data_.set(guid, data, size, flags);
}
HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::GetPrivateData(REFGUID guid, void *data, DWORD *size) {
  return private_data_.get(guid, data, size);
}
HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::FreePrivateData(REFGUID guid) {
  return private_data_.free(guid);
}
DWORD STDMETHODCALLTYPE MTLD3D9VolumeTexture::SetPriority(DWORD priority) {
  const DWORD previous = priority_;
  if (pool_ == D3DPOOL_MANAGED)
    priority_ = priority;
  return previous;
}
DWORD STDMETHODCALLTYPE MTLD3D9VolumeTexture::GetPriority() { return priority_; }
void STDMETHODCALLTYPE MTLD3D9VolumeTexture::PreLoad() {}
D3DRESOURCETYPE STDMETHODCALLTYPE MTLD3D9VolumeTexture::GetType() { return D3DRTYPE_VOLUMETEXTURE; }
DWORD STDMETHODCALLTYPE MTLD3D9VolumeTexture::SetLOD(DWORD lod) {
  return pool_ == D3DPOOL_MANAGED ? storage_.set_lod(lod) : 0;
}
DWORD STDMETHODCALLTYPE MTLD3D9VolumeTexture::GetLOD() { return storage_.lod(); }
DWORD STDMETHODCALLTYPE MTLD3D9VolumeTexture::GetLevelCount() { return levels_count_; }
HRESULT STDMETHODCALLTYPE MTLD3D9VolumeTexture::SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) {
  return D3DERR_INVALIDCALL;
}
D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE MTLD3D9VolumeTexture::GetAutoGenFilterType() { return D3DTEXF_LINEAR; }
void STDMETHODCALLTYPE MTLD3D9VolumeTexture::GenerateMipSubLevels() {}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::GetLevelDesc(UINT level, D3DVOLUME_DESC *desc) {
  if (!desc || level >= levels_count_)
    return D3DERR_INVALIDCALL;
  *desc = {};
  desc->Format = format_;
  desc->Type = D3DRTYPE_VOLUME;
  desc->Usage = usage_;
  desc->Pool = pool_;
  desc->Width = std::max(1u, width_ >> level);
  desc->Height = std::max(1u, height_ >> level);
  desc->Depth = std::max(1u, depth_ >> level);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::GetVolumeLevel(UINT level, IDirect3DVolume9 **volume_level) {
  if (!volume_level || level >= levels_count_)
    return D3DERR_INVALIDCALL;
  if (volume_levels_.size() < levels_count_)
    volume_levels_.resize(levels_count_);
  if (!volume_levels_[level])
    volume_levels_[level] = std::make_unique<MTLD3D9Volume>(this, level);
  *volume_level = volume_levels_[level].get();
  (*volume_level)->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::LockBox(UINT level, D3DLOCKED_BOX *locked, const D3DBOX *box, DWORD flags) {
  return storage_.lock(level, box, locked, flags);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::UnlockBox(UINT) {
  return storage_.unlock();
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VolumeTexture::AddDirtyBox(const D3DBOX *) {
  return S_OK;
}

MTLD3D9Volume::MTLD3D9Volume(MTLD3D9VolumeTexture *parent, UINT level)
    : texture_(parent), level_(level) {}

ULONG STDMETHODCALLTYPE
MTLD3D9Volume::AddRef() {
  return texture_ ? texture_->AddRef() : Object9::AddRef();
}

ULONG STDMETHODCALLTYPE
MTLD3D9Volume::Release() {
  return texture_ ? texture_->Release() : Object9::Release();
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DVolume9)) {
    *object = static_cast<IDirect3DVolume9 *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::GetDevice(IDirect3DDevice9 **device) {
  return texture_->GetDevice(device);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) {
  return private_data_.set(guid, data, size, flags);
}
HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::GetPrivateData(REFGUID guid, void *data, DWORD *size) {
  return private_data_.get(guid, data, size);
}
HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::FreePrivateData(REFGUID guid) {
  return private_data_.free(guid);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::GetContainer(REFIID riid, void **container) {
  return texture_->QueryInterface(riid, container);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::GetDesc(D3DVOLUME_DESC *desc) {
  return texture_->GetLevelDesc(level_, desc);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::LockBox(D3DLOCKED_BOX *locked, const D3DBOX *box, DWORD flags) {
  return texture_->LockBox(level_, locked, box, flags);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Volume::UnlockBox() {
  return texture_->UnlockBox(level_);
}

} // namespace mullion::d3d9
