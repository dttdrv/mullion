#pragma once
#include "d3d9_surface.hpp"
#include "dxgi_swapchain_interfaces.hpp"
#include "../mullion/mullion_gamma_ramp.hpp"
#include <memory>

namespace mullion::d3d9 {

class MTLD3D9Device;

class MTLD3D9SwapChain final : private Object9, public IDirect3DSwapChain9Ex {
public:
  MTLD3D9SwapChain(MTLD3D9Device &device, bool additional);
  ~MTLD3D9SwapChain() override;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override { return Object9::AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }

  HRESULT STDMETHODCALLTYPE Present(const RECT *source, const RECT *destination, HWND window, const RGNDATA *dirty,
                                    DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9 *destination) override;
  HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT index, D3DBACKBUFFER_TYPE type,
                                          IDirect3DSurface9 **back_buffer) override;
  HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS *status) override;
  HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE *mode) override;
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS *parameters) override;
  // IDirect3DSwapChain9Ex: only an Ex-created device's chains answer these, through QueryInterface
  HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *last_present_count) override;
  HRESULT STDMETHODCALLTYPE GetPresentStats(D3DPRESENTSTATS *stats) override;
  HRESULT STDMETHODCALLTYPE GetDisplayModeEx(D3DDISPLAYMODEEX *mode, D3DDISPLAYROTATION *rotation) override;

  void set_gamma_ramp(const D3DGAMMARAMP &ramp);
  const D3DGAMMARAMP &gamma_ramp() const { return ramp_; }

private:
  friend class MTLD3D9Device;

  void on_implicit_acquire() override;
  void on_implicit_release() override;
  HRESULT ensure_buffer(UINT index);
  bool held_buffers() const;
  void release_buffers();
  HRESULT rotate_multisampled();
  HRESULT copy_to_front(const RECT *source, const RECT *destination, HWND window);

  MTLD3D9Device &device_;
  DeviceChildRef device_ref_;
  ComPtr<IMTLD3D11SwapChain> dxgi_;
  ComPtr<IMTLD3D11SwapChain> window_view_;
  D3DPRESENT_PARAMETERS parameters_{};
  std::vector<std::unique_ptr<MTLD3D9Surface>> buffers_;
  ComPtr<ID3D11Texture2D> presentation_target_;
  uint64_t present_count_ = 0;
  // the application's ramp, and as the presenter takes it: none for the identity, which a frame needs no table for
  D3DGAMMARAMP ramp_;
  std::unique_ptr<MullionGammaRamp> gamma_;
  uint64_t gamma_version_ = 0;
};

} // namespace mullion::d3d9
