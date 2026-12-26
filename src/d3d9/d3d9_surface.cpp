#include "d3d9_surface.hpp"
#include "d3d9_device.hpp"
#include "util_d3dkmt.h"
#include <algorithm>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9Surface = {0x4c7b4a3e, 0x1e0f, 0x4a15, {0x9c, 0x2b, 0x77, 0xbb, 0x5f, 0x2e, 0x71, 0x31}};
const IID IID_IMTLD3D9LockTarget = {0x2d0c6f18, 0x5a73, 0x4b62, {0xa1, 0x38, 0x6e, 0x4c, 0x7b, 0x59, 0x18, 0xd4}};

MTLD3D9Surface::MTLD3D9Surface(IDirect3DDevice9 *device, const ComPtr<ID3D11Texture2D> &texture, D3DFORMAT format,
                               D3DPOOL pool, bool lockable, const ComPtr<ID3D11DeviceContext> &context, DWORD usage,
                               bool depth_stencil, IMTLD3D9LockTarget *lock_target, UINT level, IUnknown *container,
                               UINT array_slice, bool container_borrowed,
                               bool counted_device)
    : device_(device), device_ref_(device, counted_device), container_(container_borrowed ? nullptr : container),
      container_borrowed_(container_borrowed ? container : nullptr), texture_(texture), context_(context),
      lockable_(lockable), depth_stencil_(depth_stencil), lock_target_(lock_target), level_(level),
      array_slice_(array_slice) {
  D3D11_TEXTURE2D_DESC texture_desc;
  texture_->GetDesc(&texture_desc);
  subresource_ = D3D11CalcSubresource(level, array_slice, texture_desc.MipLevels);
  desc_ = to_surface_desc(texture_desc, format, pool, level);
  desc_.Usage = usage;
  // Dedicated CreateDepthStencilSurface results (no texture lock target) always report DEPTHSTENCIL on DEFAULT.
  // Texture level surfaces keep CreateTexture's usage verbatim so Wine test_resource_access can distinguish
  // FORMAT_DEPTH + usage 0 from FORMAT_DEPTH + D3DUSAGE_DEPTHSTENCIL.
  if (depth_stencil_ && !lock_target_) {
    desc_.Usage = D3DUSAGE_DEPTHSTENCIL | (usage & ~(DWORD)D3DUSAGE_DEPTHSTENCIL);
    desc_.Pool = D3DPOOL_DEFAULT;
  }
}

MTLD3D9Surface::MTLD3D9Surface(IDirect3DDevice9 *device, D3DSURFACE_DESC desc, UINT pitch, void *memory)
    : device_(device), device_ref_(device, true), desc_(desc), lockable_(true) {
  if (!memory) {
    // GetDC and partial locks expose untouched rows, just as Wine's zeroed system memory does.
    storage_ = std::make_unique<char[]>(size_t(pitch) * format_height_blocks(desc.Format, desc.Height));
    memory = storage_.get();
  }
  mapped_ = {memory, pitch, 0};
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DSurface9)) {
    *object = static_cast<IDirect3DSurface9 *>(this);
  } else if (riid == IID_IMTLD3D9Surface) {
    *object = static_cast<IMTLD3D9Surface *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (*device)
    (*device)->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) {
  return private_data_.set(guid, data, size, flags);
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::GetPrivateData(REFGUID guid, void *data, DWORD *size) {
  return private_data_.get(guid, data, size);
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::FreePrivateData(REFGUID guid) {
  return private_data_.free(guid);
}

DWORD STDMETHODCALLTYPE MTLD3D9Surface::SetPriority(DWORD priority) {
  return 0;
}

DWORD STDMETHODCALLTYPE MTLD3D9Surface::GetPriority() {
  return 0;
}

void STDMETHODCALLTYPE MTLD3D9Surface::PreLoad() {}

D3DRESOURCETYPE STDMETHODCALLTYPE MTLD3D9Surface::GetType() {
  return D3DRTYPE_SURFACE;
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::GetContainer(REFIID riid, void **container) {
  if (!container)
    return D3DERR_INVALIDCALL;
  *container = nullptr;
  IUnknown *holder = container_borrowed_ ? container_borrowed_ : container_.Get();
  if (!holder)
    return E_NOINTERFACE;
  return holder->QueryInterface(riid, container);
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::GetDesc(D3DSURFACE_DESC *desc) {
  if (!desc)
    return D3DERR_INVALIDCALL;
  *desc = desc_;
  return S_OK;
}

void
MTLD3D9Surface::add_private_ref() {
  if (share_parent_) {
    if (IMTLD3D9Texture *parent = lookup_base_texture(static_cast<IDirect3DBaseTexture9 *>(share_parent_)))
      parent->add_private_ref();
    return;
  }
  Object9::AddRefPrivate();
}

void
MTLD3D9Surface::release_private_ref() {
  if (share_parent_) {
    if (IMTLD3D9Texture *parent = lookup_base_texture(static_cast<IDirect3DBaseTexture9 *>(share_parent_)))
      parent->release_private_ref();
    return;
  }
  Object9::ReleasePrivate();
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::LockRect(D3DLOCKED_RECT *locked, const RECT *rect, DWORD flags) {
  if (!locked)
    return D3DERR_INVALIDCALL;
  // A second LockRect while locked must leave the caller's pBits/Pitch unchanged (Wine device.c lock tests).
  // GetDC holds the surface mapped until ReleaseDC (same as Windows / wined3d map_count).
  if (this->locked() || gdi_dc_)
    return D3DERR_INVALIDCALL;
  if (lock_target_)
    return lock_target_->lock_level(subresource_, rect, locked, flags);
  locked->Pitch = 0;
  locked->pBits = nullptr;
  if (!lockable_)
    return D3DERR_INVALIDCALL;
  if (texture_) {
    if ((flags & D3DLOCK_DISCARD) && (rect || (flags & D3DLOCK_READONLY)))
      return D3DERR_INVALIDCALL;
    if (rect && !valid_surface_rect(*rect, desc_.Width, desc_.Height, desc_.Format))
      return D3DERR_INVALIDCALL;
    if (!rt_staging_) {
      D3D11_TEXTURE2D_DESC desc;
      texture_->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1)
        return D3DERR_INVALIDCALL;
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = desc.MiscFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
      ComPtr<ID3D11Device> device;
      texture_->GetDevice(&device);
      if (HRESULT hr = device->CreateTexture2D(&desc, nullptr, &rt_staging_); FAILED(hr))
        return hr;
    }
    // retry the outstanding transfer. submitting another copy here would keep every poll busy.
    if (access_ != Access::Pending && !(flags & D3DLOCK_DISCARD))
      context_->CopyResource(rt_staging_.Get(), texture_.Get());
    D3D11_MAP map = (flags & D3DLOCK_READONLY) ? D3D11_MAP_READ : D3D11_MAP_READ_WRITE;
    HRESULT hr = context_->Map(rt_staging_.Get(), 0, map, flags & D3DLOCK_DONOTWAIT ? D3D11_MAP_FLAG_DO_NOT_WAIT : 0,
                               &mapped_);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
      if (!(flags & D3DLOCK_DISCARD) && access_ != Access::Pending) {
        access_ = Access::Pending;
        static_cast<MTLD3D9Device *>(device_)->state_.render().invalidate(RenderState::Binding::Targets);
      }
      return D3DERR_WASSTILLDRAWING;
    }
    if (FAILED(hr))
      return D3DERR_INVALIDCALL;
  }
  // system and scratch surfaces accept even out-of-bounds origins (Wine test_lockrect_invalid).
  const UINT block = block_size(desc_.Format);
  const UINT texel = desc_.Format == D3DFMT_D16_LOCKABLE    ? sizeof(WORD)
                     : desc_.Format == D3DFMT_D32F_LOCKABLE ? sizeof(float)
                                                            : pixel_size(desc_.Format);
  const LONG x = rect ? rect->left : 0;
  const LONG y = rect ? rect->top : 0;
  const uintptr_t row = block ? y / 4 : y;
  const uintptr_t offset = block ? uintptr_t(x / 4) * block : uintptr_t(x) * texel;
  locked->Pitch = mapped_.RowPitch;
  locked->pBits = reinterpret_cast<void *>(uintptr_t(mapped_.pData) + row * mapped_.RowPitch + offset);
  access_ = flags & D3DLOCK_READONLY ? Access::Read : Access::Write;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::UnlockRect() {
  if (gdi_dc_)
    return D3DERR_INVALIDCALL;
  if (lock_target_)
    return lock_target_->unlock_level(subresource_);
  if (!locked())
    return D3DERR_INVALIDCALL;
  if (rt_staging_) {
    context_->Unmap(rt_staging_.Get(), 0);
    if (access_ == Access::Write)
      context_->CopyResource(texture_.Get(), rt_staging_.Get());
    mapped_ = {};
  }
  access_ = Access::Idle;
  return S_OK;
}

namespace {

D3DDDIFORMAT getdc_ddi_format(D3DFORMAT format) {
  switch (format) {
  case D3DFMT_A8R8G8B8:
    return D3DDDIFMT_A8R8G8B8;
  case D3DFMT_X8R8G8B8:
    return D3DDDIFMT_X8R8G8B8;
  case D3DFMT_R8G8B8:
    return D3DDDIFMT_R8G8B8;
  case D3DFMT_R5G6B5:
    return D3DDDIFMT_R5G6B5;
  case D3DFMT_X1R5G5B5:
    return D3DDDIFMT_X1R5G5B5;
  case D3DFMT_A1R5G5B5:
    return D3DDDIFMT_A1R5G5B5;
  default:
    return D3DDDIFMT_UNKNOWN;
  }
}

using CreateDCFromMemoryFn = NTSTATUS(WINAPI *)(D3DKMT_CREATEDCFROMMEMORY *);
using DestroyDCFromMemoryFn = NTSTATUS(WINAPI *)(const D3DKMT_DESTROYDCFROMMEMORY *);

CreateDCFromMemoryFn create_dc_from_memory() {
  static CreateDCFromMemoryFn fn = []() -> CreateDCFromMemoryFn {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi)
      gdi = LoadLibraryW(L"gdi32.dll");
    return gdi ? reinterpret_cast<CreateDCFromMemoryFn>(GetProcAddress(gdi, "D3DKMTCreateDCFromMemory")) : nullptr;
  }();
  return fn;
}

DestroyDCFromMemoryFn destroy_dc_from_memory() {
  static DestroyDCFromMemoryFn fn = []() -> DestroyDCFromMemoryFn {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi)
      gdi = LoadLibraryW(L"gdi32.dll");
    return gdi ? reinterpret_cast<DestroyDCFromMemoryFn>(GetProcAddress(gdi, "D3DKMTDestroyDCFromMemory")) : nullptr;
  }();
  return fn;
}

} // namespace

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::GetDC(HDC *dc) {
  if (!dc)
    return D3DERR_INVALIDCALL;
  // On failure Windows leaves *dc untouched (Wine device.c test_getdc sentinel 0x1234).
  const D3DDDIFORMAT ddi = getdc_ddi_format(desc_.Format);
  // Texture/cube level surfaces are created with lockable_=false; locking goes through lock_target_ (Wine
  // GetSurfaceLevel / GetCubeMapSurface). GetDC must still succeed on those when the parent storage locks.
  if (ddi == D3DDDIFMT_UNKNOWN || depth_stencil_ || gdi_dc_ || this->locked() || (!lockable_ && !lock_target_))
    return D3DERR_INVALIDCALL;
  // GetDC is exclusive against any LockRect on the parent texture (Wine test_getdc), even of another face/level.
  if (lock_target_ && lock_target_->texture_busy())
    return D3DERR_INVALIDCALL;

  auto create = create_dc_from_memory();
  if (!create)
    return D3DERR_INVALIDCALL;

  // Hold the surface mapped for the DC's lifetime (wined3d increments map_count). Sibling levels/faces then refuse
  // LockRect/GetDC through the shared lock_target one-level lock.
  D3DLOCKED_RECT locked{};
  HRESULT hr = LockRect(&locked, nullptr, 0);
  if (FAILED(hr))
    return hr;

  D3DKMT_CREATEDCFROMMEMORY desc{};
  desc.pMemory = locked.pBits;
  desc.Format = ddi;
  desc.Width = desc_.Width;
  desc.Height = desc_.Height;
  desc.Pitch = (UINT)locked.Pitch;
  desc.hDeviceDc = CreateCompatibleDC(nullptr);
  desc.pColorTable = nullptr;
  const NTSTATUS status = create(&desc);
  if (desc.hDeviceDc)
    DeleteDC(desc.hDeviceDc);
  gdi_surface_bits_ = locked.pBits;
  gdi_surface_pitch_ = (UINT)locked.Pitch;
  if (lock_target_)
    lock_target_->acquire_dc();

  if (!status && desc.hDc) {
    gdi_dc_ = desc.hDc;
    gdi_bitmap_ = (HBITMAP)desc.hBitmap;
    gdi_old_ = nullptr;
    gdi_bits_ = nullptr;
    gdi_from_memory_ = true;
    *dc = desc.hDc;
    return D3D_OK;
  }

  // Fallback when D3DKMTCreateDCFromMemory refuses the locked layout (some cube/level pitches): a bottom-up
  // DIB section that mirrors the locked bits for the DC's lifetime.
  UINT bit_count = 0;
  DWORD mask_r = 0, mask_g = 0, mask_b = 0;
  bool bitfields = false;
  switch (desc_.Format) {
  case D3DFMT_A8R8G8B8:
  case D3DFMT_X8R8G8B8:
    bit_count = 32;
    break;
  case D3DFMT_R8G8B8:
    bit_count = 24;
    break;
  case D3DFMT_R5G6B5:
    bit_count = 16;
    mask_r = 0x0000f800;
    mask_g = 0x000007e0;
    mask_b = 0x0000001f;
    bitfields = true;
    break;
  case D3DFMT_X1R5G5B5:
  case D3DFMT_A1R5G5B5:
    bit_count = 16;
    mask_r = 0x00007c00;
    mask_g = 0x000003e0;
    mask_b = 0x0000001f;
    bitfields = true;
    break;
  default:
    if (lock_target_)
      lock_target_->release_dc();
    gdi_surface_bits_ = nullptr;
    gdi_surface_pitch_ = 0;
    UnlockRect();
    return D3DERR_INVALIDCALL;
  }
  struct {
    BITMAPINFOHEADER bmiHeader;
    DWORD masks[3];
  } info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = (LONG)desc_.Width;
  info.bmiHeader.biHeight = (LONG)desc_.Height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = (WORD)bit_count;
  info.bmiHeader.biCompression = bitfields ? BI_BITFIELDS : BI_RGB;
  info.masks[0] = mask_r;
  info.masks[1] = mask_g;
  info.masks[2] = mask_b;
  HDC mem = CreateCompatibleDC(nullptr);
  void *bits = nullptr;
  HBITMAP bitmap = mem ? CreateDIBSection(mem, reinterpret_cast<BITMAPINFO *>(&info), DIB_RGB_COLORS, &bits, nullptr, 0)
                       : nullptr;
  if (!bitmap || !bits) {
    if (bitmap)
      DeleteObject(bitmap);
    if (mem)
      DeleteDC(mem);
    if (lock_target_)
      lock_target_->release_dc();
    gdi_surface_bits_ = nullptr;
    gdi_surface_pitch_ = 0;
    UnlockRect();
    return D3DERR_OUTOFVIDEOMEMORY;
  }
  const UINT dib_pitch = ((desc_.Width * bit_count + 31) >> 3) & ~3u;
  const UINT copy = std::min<UINT>(dib_pitch, (UINT)locked.Pitch);
  for (UINT y = 0; y < desc_.Height; y++)
    memcpy(static_cast<char *>(bits) + (size_t)(desc_.Height - 1 - y) * dib_pitch,
           static_cast<char *>(locked.pBits) + (size_t)y * locked.Pitch, copy);
  gdi_old_ = SelectObject(mem, bitmap);
  gdi_dc_ = mem;
  gdi_bitmap_ = bitmap;
  gdi_bits_ = bits;
  gdi_from_memory_ = false;
  *dc = mem;
  return D3D_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9Surface::ReleaseDC(HDC dc) {
  if (!gdi_dc_ || dc != gdi_dc_)
    return D3DERR_INVALIDCALL;

  const bool from_memory = gdi_from_memory_;
  void *surface_bits = gdi_surface_bits_;
  const UINT surface_pitch = gdi_surface_pitch_;
  void *dib_bits = gdi_bits_;

  if (from_memory) {
    if (auto destroy = destroy_dc_from_memory()) {
      D3DKMT_DESTROYDCFROMMEMORY desc{};
      desc.hDc = gdi_dc_;
      desc.hBitmap = gdi_bitmap_;
      destroy(&desc);
    }
  } else {
    GdiFlush();
    if (surface_bits && dib_bits) {
      UINT bit_count = 32;
      if (desc_.Format == D3DFMT_R5G6B5 || desc_.Format == D3DFMT_X1R5G5B5 || desc_.Format == D3DFMT_A1R5G5B5)
        bit_count = 16;
      else if (desc_.Format == D3DFMT_R8G8B8)
        bit_count = 24;
      const UINT dib_pitch = ((desc_.Width * bit_count + 31) >> 3) & ~3u;
      const UINT copy = std::min<UINT>(dib_pitch, surface_pitch);
      for (UINT y = 0; y < desc_.Height; y++)
        memcpy(static_cast<char *>(surface_bits) + (size_t)y * surface_pitch,
               static_cast<char *>(dib_bits) + (size_t)(desc_.Height - 1 - y) * dib_pitch, copy);
    }
    SelectObject(gdi_dc_, gdi_old_);
    DeleteObject(gdi_bitmap_);
    DeleteDC(gdi_dc_);
  }
  gdi_dc_ = nullptr;
  gdi_bitmap_ = nullptr;
  gdi_old_ = nullptr;
  gdi_bits_ = nullptr;
  gdi_surface_bits_ = nullptr;
  gdi_surface_pitch_ = 0;
  gdi_from_memory_ = false;
  if (lock_target_)
    lock_target_->release_dc();
  return UnlockRect();
}

} // namespace mullion::d3d9
