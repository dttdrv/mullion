#include "d3d9_swapchain.hpp"
#include "d3d9_device.hpp"

// the Windows SDK's D3D9Ex present flags are missing in MinGW.
#ifndef D3DPRESENT_FORCEIMMEDIATE
#define D3DPRESENT_FORCEIMMEDIATE 0x00000100L
#endif

namespace mullion::d3d9 {

static D3DGAMMARAMP identity_ramp() {
  D3DGAMMARAMP ramp;
  for (UINT i = 0; i < std::size(ramp.red); i++)
    ramp.red[i] = ramp.green[i] = ramp.blue[i] = WORD(i * 0x101);
  return ramp;
}

MTLD3D9SwapChain::MTLD3D9SwapChain(MTLD3D9Device &device, bool additional)
    : device_(device), device_ref_(&device, additional), ramp_(identity_ramp()) {
  if (!additional)
    set_implicit();
}

MTLD3D9SwapChain::~MTLD3D9SwapChain() {
  if (!implicit())
    std::erase(device_.additional_chains_, this);
  release_buffers();
}

void MTLD3D9SwapChain::on_implicit_acquire() { device_.AddRef(); }
void MTLD3D9SwapChain::on_implicit_release() { device_.Release(); }

bool MTLD3D9SwapChain::held_buffers() const {
  return std::any_of(buffers_.begin(), buffers_.end(), [](const auto &s) { return s && s->public_references(); });
}

void MTLD3D9SwapChain::release_buffers() {
  for (auto &surface : buffers_) {
    if (!surface)
      continue;
    device_.unbind_surface(surface.get());
    if (surface->public_references())
      surface.release()->detach_as_orphan();
  }
  buffers_.clear();
  presentation_target_.Reset();
  window_view_.Reset();
  present_count_ = 0;
}

void MTLD3D9SwapChain::set_gamma_ramp(const D3DGAMMARAMP &ramp) {
  ramp_ = ramp;
  gamma_.reset();
  // applications also write the identity as i << 8
  auto identity = [](const WORD(&curve)[256]) {
    return std::all_of(std::begin(curve), std::end(curve), [&](const WORD &w) { return w >> 8 == &w - curve; });
  };
  if (identity(ramp.red) && identity(ramp.green) && identity(ramp.blue))
    return;
  gamma_ = std::make_unique<MullionGammaRamp>();
  gamma_->version = ++gamma_version_;
  // a ramp has 256 entries over the range the presenter's points cover
  auto spread = [](const WORD(&curve)[256], float(&points)[MULLION_GAMMA_CP_COUNT]) {
    for (UINT i = 0; i < std::size(points); i++) {
      const float at = float(i) * (std::size(curve) - 1) / (std::size(points) - 1);
      const UINT low = UINT(at), high = std::min<UINT>(low + 1, std::size(curve) - 1);
      points[i] = (curve[low] + (float(curve[high]) - curve[low]) * (at - low)) / 0xffff;
    }
  };
  spread(ramp.red, gamma_->red);
  spread(ramp.green, gamma_->green);
  spread(ramp.blue, gamma_->blue);
}

HRESULT MTLD3D9SwapChain::ensure_buffer(UINT index) {
  if (!dxgi_)
    return D3DERR_DEVICELOST;
  if (buffers_.empty())
    buffers_.resize(parameters_.BackBufferCount);
  if (buffers_[index])
    return S_OK;

  const bool msaa = parameters_.MultiSampleType != D3DMULTISAMPLE_NONE;
  const bool copy = parameters_.SwapEffect == D3DSWAPEFFECT_COPY;
  ComPtr<ID3D11Texture2D> texture;
  if (msaa || copy) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = parameters_.BackBufferWidth;
    desc.Height = parameters_.BackBufferHeight;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = to_dxgi_format(parameters_.BackBufferFormat);
    desc.SampleDesc.Count = msaa ? UINT(parameters_.MultiSampleType) : 1;
    desc.SampleDesc.Quality = parameters_.MultiSampleQuality;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | (copy ? D3D11_BIND_SHADER_RESOURCE : 0);
    if (HRESULT hr = device_.d3d11_device_->CreateTexture2D(&desc, nullptr, &texture); FAILED(hr))
      return hr;
    if (!index) {
      if (HRESULT hr = dxgi_->GetBuffer(0, IID_PPV_ARGS(&presentation_target_)); FAILED(hr))
        return hr;
    }
  } else if (HRESULT hr = dxgi_->GetBuffer(index, IID_PPV_ARGS(&texture)); FAILED(hr)) {
    return hr;
  }
  auto &surface = buffers_[index];
  surface = std::make_unique<MTLD3D9Surface>(
      &device_, texture, parameters_.BackBufferFormat, D3DPOOL_DEFAULT,
      (parameters_.Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) != 0, device_.context_, D3DUSAGE_RENDERTARGET,
      false, nullptr, 0, static_cast<IDirect3DSwapChain9 *>(this), 0, true
  );
  surface->set_implicit();
  return S_OK;
}

HRESULT MTLD3D9SwapChain::copy_to_front(const RECT *source, const RECT *destination, HWND window) {
  auto *back = buffers_[0].get();
  auto *context = device_.context_.Get();
  if (parameters_.MultiSampleType != D3DMULTISAMPLE_NONE) {
    context->ResolveSubresource(presentation_target_.Get(), 0, back->texture(), 0,
                                to_dxgi_format(parameters_.BackBufferFormat));
    // a multisampled chain is D3DSWAPEFFECT_DISCARD's, so its samples need no store
    device_.context1_->DiscardResource(back->texture());
    return S_OK;
  }
  if (!source && !destination) {
    context->CopyResource(presentation_target_.Get(), back->texture());
    return S_OK;
  }

  const RECT bounds{0, 0, LONG(parameters_.BackBufferWidth), LONG(parameters_.BackBufferHeight)};
  RECT dst = bounds;
  if (destination) {
    RECT client, clipped;
    if (!GetClientRect(window, &client))
      return D3DERR_INVALIDCALL;
    if (!IntersectRect(&clipped, destination, &client))
      return S_OK;
    dst = {MulDiv(clipped.left, bounds.right, client.right), MulDiv(clipped.top, bounds.bottom, client.bottom),
           MulDiv(clipped.right, bounds.right, client.right), MulDiv(clipped.bottom, bounds.bottom, client.bottom)};
    if (IsRectEmpty(&dst))
      return S_OK;
  }

  MTLD3D9Surface front(&device_, presentation_target_, parameters_.BackBufferFormat, D3DPOOL_DEFAULT, false,
                       device_.context_, D3DUSAGE_RENDERTARGET);
  return device_.StretchRect(back, source, &front, &dst, D3DTEXF_LINEAR);
}

// a present shows buffer zero and moves the buffers after it up, which the DXGI chain does for the buffers it has. a
// buffer past the last one the application asked for holds nothing to move
HRESULT MTLD3D9SwapChain::rotate_multisampled() {
  UINT last = UINT(buffers_.size()) - 1;
  while (last && !buffers_[last])
    last--;
  if (!last)
    return S_OK;
  for (UINT at = 1; at <= last; at++) {
    if (HRESULT hr = ensure_buffer(at); FAILED(hr))
      return hr;
    buffers_[at - 1]->swap_texture(*buffers_[at]);
  }
  for (UINT at = 0; at < device_.render_target_count_; at++)
    if (auto *target = device_.render_target_objects_[at])
      device_.render_target_views_[at] = device_.surface_render_view(target);
  device_.state_.render().invalidate(RenderState::Binding::Targets);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DSwapChain9)) {
    *object = static_cast<IDirect3DSwapChain9 *>(this);
    AddRef();
    return S_OK;
  }
  if (riid == __uuidof(IDirect3DSwapChain9Ex) && device_.extended_) {
    *object = static_cast<IDirect3DSwapChain9Ex *>(this);
    AddRef();
    return S_OK;
  }
  return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::Present(const RECT *source, const RECT *destination, HWND window,
                                                    const RGNDATA *dirty, DWORD flags) {
  if (HRESULT hr = device_.lost_reason(); FAILED(hr))
    return hr;
  if ((source || destination || dirty) && parameters_.SwapEffect != D3DSWAPEFFECT_COPY)
    return D3DERR_INVALIDCALL;
  const bool flipex = parameters_.SwapEffect == D3DSWAPEFFECT_FLIPEX;
  if (window && flipex)
    return D3DERR_INVALIDCALL;
  if (flags & ~(D3DPRESENT_DONOTWAIT | D3DPRESENT_LINEAR_CONTENT | (flipex ? D3DPRESENT_FORCEIMMEDIATE : 0)))
    return D3DERR_INVALIDCALL;
  if (HRESULT hr = ensure_buffer(0); FAILED(hr))
    return hr;
  if (device_.in_scene_ && (device_.render_targets_[0] == buffers_[0].get() ||
                            (!device_.render_targets_[0] && implicit())))
    return D3DERR_INVALIDCALL;
  auto *chain = dxgi_.Get();
  if (window && window != parameters_.hDeviceWindow) {
    HWND current = nullptr;
    if (window_view_)
      window_view_->GetHwnd(&current);
    if (window != current) {
      ComPtr<IMTLD3D11SwapChain> view;
      if (HRESULT hr = dxgi_->CreateWindowView(window, &view); FAILED(hr))
        return hr == DXGI_ERROR_INVALID_CALL ? D3DERR_INVALIDCALL : hr;
      window_view_ = std::move(view);
    }
    chain = window_view_.Get();
  }
  const UINT interval = flags & D3DPRESENT_FORCEIMMEDIATE ? 0 : to_sync_interval(parameters_.PresentationInterval);
  const UINT wait = flags & D3DPRESENT_DONOTWAIT ? DXGI_PRESENT_DO_NOT_WAIT : 0;
  // asked before the frame's buffers are resolved and discarded: a refused present is made again with them
  if (wait && chain->Present1(interval, DXGI_PRESENT_TEST | wait, nullptr) == DXGI_ERROR_WAS_STILL_DRAWING)
    return D3DERR_WASSTILLDRAWING;
  // before the resolve, while the pass that drew the depth is the last one and can still leave out its store
  if (auto *depth = device_.depth_stencil_; implicit() && depth && depth->undefined_after_present())
    device_.context1_->DiscardResource(depth->texture());
  if (presentation_target_) {
    if (HRESULT hr = copy_to_front(source, destination, window ? window : parameters_.hDeviceWindow); FAILED(hr))
      return hr;
  }
  // D3DCAPS2_FULLSCREENGAMMA: a windowed chain keeps its ramp and is shown without
  // D3DPRESENT_LINEAR_CONTENT: ignored in full screen, and for back buffers other than X8R8G8B8
  chain->SetPresentation(
      parameters_.Windowed ? nullptr : gamma_.get(),
      flags & D3DPRESENT_LINEAR_CONTENT && parameters_.Windowed && parameters_.BackBufferFormat == D3DFMT_X8R8G8B8
  );
  HRESULT hr = chain->Present1(interval, wait, nullptr);
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
    return D3DERR_WASSTILLDRAWING;
  if (FAILED(hr))
    return (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) ? D3DERR_DEVICELOST : D3DERR_INVALIDCALL;
  if (!presentation_target_ && (parameters_.Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER))
    for (const auto &surface : buffers_)
      if (surface)
        surface->invalidate_readback();
  ++present_count_;
  if (parameters_.MultiSampleType != D3DMULTISAMPLE_NONE)
    if (HRESULT rotated = rotate_multisampled(); FAILED(rotated))
      return rotated;
  return device_.extended_ && device_.exclusive_occluded() ? S_PRESENT_OCCLUDED : S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetFrontBufferData(IDirect3DSurface9 *destination) {
  if (HRESULT hr = device_.lost_reason(); FAILED(hr))
    return hr;
  if (!destination || !present_count_)
    return D3DERR_INVALIDCALL;
  return device_.read_front_buffer(dxgi_.Get(), parameters_.BackBufferFormat, destination);
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetBackBuffer(UINT index, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **back_buffer) {
  // unlike the device call, the chain leaves the caller's pointer alone on failure.
  if (!back_buffer || index >= parameters_.BackBufferCount)
    return D3DERR_INVALIDCALL;
  if (HRESULT hr = ensure_buffer(index); FAILED(hr))
    return hr;
  *back_buffer = buffers_[index].get();
  (*back_buffer)->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetRasterStatus(D3DRASTER_STATUS *status) {
  return device_.GetRasterStatus(0, status);
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetDisplayMode(D3DDISPLAYMODE *mode) {
  return device_.display_mode(mode);
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = &device_;
  device_.AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetPresentParameters(D3DPRESENT_PARAMETERS *parameters) {
  if (!parameters)
    return D3DERR_INVALIDCALL;
  *parameters = parameters_;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetLastPresentCount(UINT *last_present_count) {
  if (!last_present_count)
    return D3DERR_INVALIDCALL;
  *last_present_count = UINT(present_count_);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetPresentStats(D3DPRESENTSTATS *stats) {
  if (!stats)
    return D3DERR_INVALIDCALL;
  *stats = {};
  DXGI_FRAME_STATISTICS shown;
  UINT last;
  if (!dxgi_ || FAILED(dxgi_->GetShownFrames(&shown)) || FAILED(dxgi_->GetLastPresentCount(&last)))
    return S_OK;
  // GetLastPresentCount's numbers start again with a Reset, which may keep the DXGI chain and its own
  const UINT waiting = last - shown.PresentCount;
  if (waiting >= present_count_)
    return S_OK;
  *stats = {UINT(present_count_) - waiting, shown.PresentRefreshCount, shown.SyncRefreshCount, shown.SyncQPCTime, {}};
  return S_OK;
}

HRESULT STDMETHODCALLTYPE MTLD3D9SwapChain::GetDisplayModeEx(D3DDISPLAYMODEEX *mode,
                                                              D3DDISPLAYROTATION *rotation) {
  if (!mode || mode->Size != sizeof(D3DDISPLAYMODEEX))
    return D3DERR_INVALIDCALL;
  D3DDISPLAYMODE current{};
  const HRESULT hr = device_.display_mode(&current);
  if (FAILED(hr))
    return hr;
  mode->Size = sizeof(D3DDISPLAYMODEEX);
  mode->Width = current.Width;
  mode->Height = current.Height;
  mode->RefreshRate = current.RefreshRate;
  mode->Format = current.Format;
  mode->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
  if (rotation)
    *rotation = D3DDISPLAYROTATION_IDENTITY;
  return S_OK;
}

} // namespace mullion::d3d9
