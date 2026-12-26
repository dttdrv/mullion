#pragma once
#include "d3d9_common.hpp"
#include <memory>

namespace mullion::d3d9 {

// the views a surface is bound through, each made at its first use: a surface set again gives the view it had, which
// D3D11 sees as no change
struct SurfaceViews {
  ComPtr<ID3D11RenderTargetView> target;
  // `target` itself for a format without an sRGB form
  ComPtr<ID3D11RenderTargetView> srgb_target;
  ComPtr<ID3D11DepthStencilView> depth;
};

// what this build's own code asks a surface for: the texture under it, whether
// its bytes are on the CPU, and whether it is a depth-stencil surface (which a
// draw tests against and never draws into). reached through QueryInterface, so a
// surface of someone else's is refused rather than misread.
struct IMTLD3D9Surface {
  virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
  virtual ULONG STDMETHODCALLTYPE Release() = 0;
  // a reference only this build holds, for the device's binding of a target: it does not change the count the
  // application sees, and it keeps an application-released target alive while the device draws into it
  virtual void add_private_ref() = 0;
  virtual void release_private_ref() = 0;
  // make this a D3D9 implicit object (the automatic depth-stencil surface): reference count 0, freed by the device
  virtual void set_implicit_surface() = 0;
  // true for the device/additional-chain back buffers and the automatic depth-stencil (Object9::implicit)
  virtual bool implicit_surface() const = 0;
  virtual ID3D11Texture2D *texture() = 0;
  virtual SurfaceViews &views() = 0;
  virtual bool locked() const = 0;
  virtual void invalidate_readback() = 0;
  virtual UINT subresource() const = 0;
  virtual D3DFORMAT format() const = 0;
  virtual bool depth_stencil() = 0;
  // true when this surface is a GetSurfaceLevel / cube-face level of a texture (StretchRect refuses these as dest)
  virtual bool texture_surface() = 0;
  // which level of the texture under it this surface is: a read back of it copies that level, not level 0
  virtual UINT level() = 0;
  // which array slice of a cube (or 2D array) this surface is: a 2D texture's only slice is 0
  virtual UINT array_slice() = 0;
};

// the interface id of IMTLD3D9Surface, compared in QueryInterface
extern const IID IID_IMTLD3D9Surface;

// what a surface of a texture whose bytes the CPU writes locks through: its texture's own storage (d3d9_texture.hpp),
// so that a level locked through the surface and through its texture is the same lock of the same bytes
struct IMTLD3D9LockTarget {
  virtual HRESULT lock_level(UINT level, const RECT *rect, D3DLOCKED_RECT *locked, DWORD flags) = 0;
  virtual HRESULT unlock_level(UINT level) = 0;
  virtual bool level_locked(UINT level) const = 0;
  // CPU shadow without taking a lock (UpdateTexture while a LockRect is held).
  virtual HRESULT peek_level(UINT level, D3DLOCKED_RECT *locked) { (void)level; (void)locked; return D3DERR_INVALIDCALL; }
  // GetDC exclusion across every level/face of the parent texture (Wine WINED3D_TEXTURE_DC_IN_USE).
  virtual void acquire_dc() {}
  // the device writes a level through its surface
  virtual void sampling_changed() = 0;
  virtual void release_dc() {}
  // true while any level/face is LockRect'd or a GetDC is outstanding — GetDC of another face must fail then
  // (Wine device.c test_getdc: LockRect(surface2) then GetDC(surface) → INVALIDCALL)
  virtual bool texture_busy() const { return false; }
};

// the interface id of IMTLD3D9LockTarget, compared in QueryInterface
extern const IID IID_IMTLD3D9LockTarget;

class MTLD3D9Surface final : private Object9, public IDirect3DSurface9, public IMTLD3D9Surface {
public:
  // `usage` is what the surface's description says it is for (a render target, a depth-stencil surface, or nothing),
  // which is the usage the resource it came from was made with
  MTLD3D9Surface(IDirect3DDevice9 *device, const ComPtr<ID3D11Texture2D> &texture, D3DFORMAT format, D3DPOOL pool,
                 bool lockable, const ComPtr<ID3D11DeviceContext> &context, DWORD usage = 0,
                 bool depth_stencil = false, IMTLD3D9LockTarget *lock_target = nullptr, UINT level = 0,
                 IUnknown *container = nullptr, UINT array_slice = 0,
                 bool container_borrowed = false, bool counted_device = false);
  MTLD3D9Surface(IDirect3DDevice9 *device, D3DSURFACE_DESC desc, UINT pitch, void *memory);

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  // a texture or cube level shares the parent's public reference count (Wine's test_refcount: GetSurfaceLevel
  // AddRefs the texture, and AddRef/Release of the surface move the texture's count)
  ULONG STDMETHODCALLTYPE AddRef() override {
    return share_parent_ ? share_parent_->AddRef() : Object9::AddRef();
  }
  ULONG STDMETHODCALLTYPE Release() override {
    return share_parent_ ? share_parent_->Release() : Object9::Release();
  }

  // the texture or cube whose level this is, when the public counts are shared
  void set_share_parent(IUnknown *parent) { share_parent_ = parent; }

  // IMTLD3D9Surface: binding a level surface must pin the parent texture (Wine/D3D9 shared public count). A private
  // ref on the surface object alone does not keep the texture alive once the application's public count hits 0, so
  // SetRenderTarget/SetDepthStencil of GetSurfaceLevel results forward private refs to the container.
  void add_private_ref() override;
  void release_private_ref() override;
  ID3D11Texture2D *texture() override { return texture_.Get(); }
  SurfaceViews &views() override { return views_; }
  bool locked() const override {
    return lock_target_ ? lock_target_->level_locked(subresource_) : access_ == Access::Read || access_ == Access::Write;
  }
  void invalidate_readback() override {
    if (access_ == Access::Pending)
      access_ = Access::Idle;
    if (lock_target_)
      lock_target_->sampling_changed();
  }
  UINT subresource() const override { return subresource_; }
  D3DFORMAT format() const override { return desc_.Format; }
  bool depth_stencil() override { return depth_stencil_; }
  bool texture_surface() override { return lock_target_ != nullptr || share_parent_ != nullptr; }
  UINT level() override { return level_; }
  UINT array_slice() override { return array_slice_; }

  void rebind_level(ID3D11Texture2D *texture, ID3D11DeviceContext *context) {
    rt_staging_.Reset();
    views_ = {};
    texture_ = texture;
    context_ = context;
  }

  void swap_texture(MTLD3D9Surface &other) {
    std::swap(texture_, other.texture_);
    std::swap(views_, other.views_);
  }

  // the references an application holds on the surface, apart from the device's: Reset needs them released
  ULONG public_references() const { return Object9::public_references(); }

  // an additional swap chain's back buffer names the chain as its container without owning it
  // the implicit back buffer and automatic depth-stencil surface are made at reference count 0 and freed by the device
  void set_implicit() { Object9::set_implicit(); }
  void set_implicit_surface() override { Object9::set_implicit(); }
  bool implicit_surface() const override { return Object9::implicit(); }
  void destroy_implicit() { Object9::destroy_implicit(); }
  // a depth-stencil surface made with Discard, or by a chain with D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL
  void set_undefined_after_present() { undefined_after_present_ = true; }
  bool undefined_after_present() const { return undefined_after_present_; }
  void detach_as_orphan() {
    Object9::clear_implicit();
    // transfer the device reference acquired at the first public AddRef.
    container_.Attach(device_);
    container_borrowed_ = nullptr;
  }

  // IDirect3DResource9
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void *data, DWORD *size) override;
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override;
  DWORD STDMETHODCALLTYPE SetPriority(DWORD priority) override;
  DWORD STDMETHODCALLTYPE GetPriority() override;
  void STDMETHODCALLTYPE PreLoad() override;
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override;

  // IDirect3DSurface9
  HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void **container) override;
  HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *desc) override;
  HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT *locked, const RECT *rect, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE UnlockRect() override;
  HRESULT STDMETHODCALLTYPE GetDC(HDC *dc) override;
  HRESULT STDMETHODCALLTYPE ReleaseDC(HDC dc) override;

private:
  // a target or depth-stencil surface stays bound after its last public Release, as a texture and a buffer do
  void on_last_reference() override { device_ref_.detach(); }
  // the implicit surface's public count crossed 0->1 or 1->0: its one device reference is taken or given back
  void on_implicit_acquire() override {
    if (device_)
      device_->AddRef();
  }
  void on_implicit_release() override {
    if (device_)
      device_->Release();
  }

  // the device the surface was made by, held through a private reference (DeviceChildRef) so a surface kept after the
  // application released its device still has one to answer GetDevice with
  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  // the texture whose level this is (or the swap chain whose back buffer it is): what GetContainer names, held so the
  // texture cannot be freed while one of its levels is alive
  ComPtr<IUnknown> container_;
  // a container this surface does not own: the implicit back buffer's swap chain is the device's, and a counted
  // reference to it would be an application reference (and so a device reference) the application never asked for
  IUnknown *container_borrowed_ = nullptr;
  // when set, AddRef/Release of this surface are the parent's (a texture level)
  IUnknown *share_parent_ = nullptr;
  ComPtr<ID3D11Texture2D> texture_;
  SurfaceViews views_;
  ComPtr<ID3D11DeviceContext> context_;
  D3DSURFACE_DESC desc_{};
  bool lockable_ = false;
  bool depth_stencil_ = false;
  bool undefined_after_present_ = false;
  PrivateData9 private_data_;
  D3D11_MAPPED_SUBRESOURCE mapped_{};
  enum class Access { Idle, Pending, Read, Write };
  Access access_ = Access::Idle;
  // the texture this surface is a level of, when its bytes are that texture's (not a staging texture's)
  IMTLD3D9LockTarget *lock_target_ = nullptr;
  UINT level_ = 0;
  UINT array_slice_ = 0;
  ComPtr<ID3D11Texture2D> rt_staging_;
  UINT subresource_ = 0;
  std::unique_ptr<char[]> storage_;
  // GetDC: DC wrapping the locked surface bits until ReleaseDC (D3DKMTCreateDCFromMemory or DIB fallback).
  HDC gdi_dc_ = nullptr;
  HBITMAP gdi_bitmap_ = nullptr;
  HGDIOBJ gdi_old_ = nullptr;
  void *gdi_bits_ = nullptr;          // DIB bits when !gdi_from_memory_
  void *gdi_surface_bits_ = nullptr;  // locked surface pointer held for the DC
  UINT gdi_surface_pitch_ = 0;
  bool gdi_from_memory_ = false;
};

} // namespace mullion::d3d9
