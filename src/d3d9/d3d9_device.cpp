// a Direct3D 9 device's own object: the D3D11 device and the window's implicit swap chain it presents through, the back
// buffer a frame is drawn into, and the CPU surfaces a frame is read back into. the render states, targets and
// depth-stencil surfaces are d3d9_device_targets.cpp's, the geometry a draw reads d3d9_device_draw.cpp's, and the
// class itself d3d9_device.hpp's.
#include "d3d9_device.hpp"
#include "dxgi_swapchain_interfaces.hpp"
#include "wsi_monitor.hpp"
#include "wsi_window.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <dxgi1_4.h>
#include <memory>
#include <thread>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9DeviceLifetime = {0x7f2b0a61, 0x4c3d, 0x4c8e, {0x9e, 0x2a, 0x51, 0x3b, 0x77, 0x0f, 0x6d, 0x12}};
const IID IID_IMTLD3D9DeviceResources = {0x2c8e5a94, 0x1b76, 0x4f0d, {0x83, 0x5a, 0x6d, 0x1c, 0x02, 0x9e, 0x47, 0x51}};

namespace {

bool valid_swap_chain(const D3DPRESENT_PARAMETERS &p, bool extended) {
  if (p.BackBufferCount > (extended ? D3DPRESENT_BACK_BUFFERS_MAX_EX : D3DPRESENT_BACK_BUFFERS_MAX))
    return false;
  const UINT interval = p.PresentationInterval;
  if (interval != D3DPRESENT_INTERVAL_DEFAULT &&
      (!std::has_single_bit(interval) || !(interval & presentation_intervals)))
    return false;
  if (p.MultiSampleType != D3DMULTISAMPLE_NONE)
    return p.SwapEffect == D3DSWAPEFFECT_DISCARD && !(p.Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER);
  if (p.SwapEffect == D3DSWAPEFFECT_DISCARD)
    return true;
  return p.SwapEffect == D3DSWAPEFFECT_FLIP || (extended && p.SwapEffect == D3DSWAPEFFECT_FLIPEX) ||
         (p.SwapEffect == D3DSWAPEFFECT_COPY && p.BackBufferCount <= 1);
}

// buffer zero is shown next. DISCARD releases only the buffer that was shown, not the rest of the queue.
UINT presentation_buffers(const D3DPRESENT_PARAMETERS &p) {
  if (p.MultiSampleType != D3DMULTISAMPLE_NONE || p.SwapEffect == D3DSWAPEFFECT_COPY)
    return 1;
  return 1 + std::max<UINT>(p.BackBufferCount, 1);
}

bool supports_samples(ID3D11Device *device, DXGI_FORMAT format, const D3DPRESENT_PARAMETERS &p) {
  if (p.MultiSampleType == D3DMULTISAMPLE_NONE)
    return !p.MultiSampleQuality;
  UINT levels = 0;
  return p.MultiSampleType >= D3DMULTISAMPLE_2_SAMPLES && p.MultiSampleType <= D3DMULTISAMPLE_16_SAMPLES &&
         SUCCEEDED(device->CheckMultisampleQualityLevels(format, p.MultiSampleType, &levels)) &&
         p.MultiSampleQuality < levels;
}

// a call that makes a chain writes what the chain was made with over what the application asked for, but for the window
// (Wine device.c test_reset, test_swapchain and test_swapchain_parameters)
void report_chain(D3DPRESENT_PARAMETERS &parameters, const D3DPRESENT_PARAMETERS &made) {
  const HWND window = parameters.hDeviceWindow;
  parameters = made;
  parameters.hDeviceWindow = window;
}

// whose window is in front, 0 for no window. a full-screen device is its application's while any window of that
// application is
DWORD foreground_process() {
  DWORD process = 0;
  if (const HWND foreground = GetForegroundWindow())
    GetWindowThreadProcessId(foreground, &process);
  return process;
}

constexpr WCHAR kFocusProp[] = L"MullionD3D9Focus";
constexpr WCHAR kFocusWndProcProp[] = L"MullionD3D9FocusWndProc";

LRESULT CALLBACK d3d9_focus_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  auto *device = reinterpret_cast<MTLD3D9Device *>(GetPropW(hwnd, kFocusProp));
  // the application's own windows, the device's among them, take the activation from each other without taking the
  // device (Wine device.c test_device_window_reset)
  if (device && msg == WM_ACTIVATEAPP) {
    if (wp)
      device->notify_focus_gained();
    else
      device->notify_focus_lost();
  }
  // Exclusive devices restore the monitor-sized frame when the window is moved/resized away (Wine device.c
  // test_window_position): one restore on the first size change, then leave subsequent sizes alone.
  if (device && (msg == WM_WINDOWPOSCHANGED || msg == WM_SIZE || msg == WM_MOVE)) {
    device->restore_fullscreen_window_if_needed();
  }
  auto original = reinterpret_cast<WNDPROC>(GetPropW(hwnd, kFocusWndProcProp));
  if (!original)
    original = DefWindowProcW;
  return CallWindowProcW(original, hwnd, msg, wp, lp);
}

} // namespace

void
MTLD3D9Device::release_device_children() {
  for (UINT stream = 0; stream < kMaxStreams; stream++)
    clear_stream(stream);
  release_indices();
  clear_bound_shaders();
  declaration_ = nullptr;
  declaration_inputs_ = nullptr;
  // the declarations SetFVF made are the device's, and this is the cache that frees them
  for (auto &entry : fvf_declarations_)
    entry.second->free_device_cache();
  fvf_declarations_.clear();
  for (UINT slot = 0; slot < kTotalTextureStages; slot++)
    clear_texture(slot);
  cursor_set_ = false;
  cursor_visible_ = false;
  if (cursor_handle_) {
    DestroyCursor(cursor_handle_);
    cursor_handle_ = nullptr;
  }
  restore_display_mode();
  apply_fullscreen_window_state(false);
  destroy_depth_stencil();
  depth_stencil_view_.Reset();
  for (UINT at = 0; at < kMaxRenderTargets; at++)
    release_render_target(at);
  for (auto &view : render_target_views_)
    view.Reset();
  render_target_count_ = 0;
  if (context_)
    context_->OMSetRenderTargets(0, nullptr, nullptr);
  swap_chain_.reset();
  vertex_ring_.reset();
  index_ring_.reset();
  vertex_readback_ = {};
}

// The state a Reset loses (Microsoft Learn, IDirect3DDevice9::Reset: "all state information is lost"): the streams and
// indices, the shaders set and the declaration, the textures and the texture stages' samplers and operations, the
// constants, the transforms (which start identity again), and the render states, which go back to the defaults a device
// is made with. The shader objects an application made are not destroyed: Reset only unbinds them, as D3D9's shaders
// survive a Reset.
void
MTLD3D9Device::reset_state() {
  for (UINT stream = 0; stream < kMaxStreams; stream++)
    clear_stream(stream);
  release_indices();
  vertex_ring_.reset();
  index_ring_.reset();
  vertex_readback_ = {};
  // Reset loses the render target set: slot 0 is the new chain's back buffer, taken when the next draw asks for it
  for (UINT at = 0; at < kMaxRenderTargets; at++)
    release_render_target(at);
  for (auto &view : render_target_views_)
    view.Reset();
  render_target_count_ = 0;
  clear_bound_shaders();
  declaration_ = nullptr;
  declaration_inputs_ = nullptr;
  declaration_passthroughs_.clear();
  fvf_ = 0;
  for (UINT slot = 0; slot < kTotalTextureStages; slot++)
    clear_texture(slot);
  for (auto &sampler : sampler_states_)
    sampler = SamplerState9();
  touch_textures(kAllTextures);
  fixed_vertex_stale_ = fixed_pixel_stale_ = Stale::Program;
  texture_stages_[0] = TextureStageState9(D3DTOP_MODULATE, 0);
  for (UINT stage = 1; stage < kMaxBlendStages; stage++)
    texture_stages_[stage] = TextureStageState9(D3DTOP_DISABLE, stage);
  stream_freq_.fill(1);
  vertex_constants_.reset();
  pixel_constants_.reset();
  // the lighting state and the transforms are lost with everything else: the lights, their enables and the material go
  // back to the defaults a device is made with, and the three matrices to the identity
  state_.reset();
  current_palette_ = 0;
  npatch_segments_ = 0.0f;
  scissor_rect_ = RECT{};
  in_scene_ = false;
  recording_ = false;
  recording_snapshot_.Reset();
  recorded_values_.clear();
  recorded_keys_.clear();
}

// A windowed chain sized and formatted again. The application has to have let go of the implicit swap chain's back
// buffer and of any depth-stencil surface it took first, as D3D9 requires ("an application should release any explicit
// render targets, depth stencil surfaces, additional swap chains, state blocks, and D3DPOOL_DEFAULT resources"); a
// reference it still holds is refused rather than left addressing storage that is gone.
//
// The caller's D3DPRESENT_PARAMETERS gets the size, format and count the chain has. Microsoft Learn documents zeros
// there, which Windows does not write (Wine device.c test_reset).
HRESULT
MTLD3D9Device::Reset(D3DPRESENT_PARAMETERS *parameters) {
  if (!parameters)
    return D3DERR_INVALIDCALL;
  const HRESULT hr = valid_swap_chain(*parameters, extended_) ? reset_chain(parameters) : D3DERR_INVALIDCALL;
  // a classic device whose Reset is refused stays lost until one succeeds (Wine device.c test_reset)
  if (!extended_ && hr == D3DERR_INVALIDCALL)
    cooperative_ = Cooperative::NotReset;
  return hr;
}

HRESULT
MTLD3D9Device::reset_chain(D3DPRESENT_PARAMETERS *parameters) {
  // the window a windowed chain presents to: the one the parameters name, or the focus window CreateDevice was given.
  // A window that is not one is refused, as D3D9 refuses it (IDirect3DDevice9::Reset: "If Windowed is TRUE ...
  // hDeviceWindow must be a valid window"). Focus and device windows are distinct when the application separates them.
  HWND target_window = parameters->hDeviceWindow ? parameters->hDeviceWindow : window_;
  if (!IsWindow(target_window)) {
    ERR_ONCE("D3D9: Reset names a window that is not one.");
    return D3DERR_INVALIDCALL;
  }
  // a different presentation HWND is a new DXGI chain: the old chain belongs to the HWND it was made for. The focus
  // window (window_) is never replaced here — GetCreationParameters must keep reporting it.
  const bool new_window = target_window != present_hwnd();
  // nothing to resize, and nothing to make a recovery's chain over: a chain the device was made with, or the one an
  // earlier failed recovery releases (a lost device is still one a Reset can try again)
  if (!swap_chain_ && !removed())
    return D3DERR_INVALIDCALL;

  // D3DFMT_UNKNOWN is the desktop's format, and this build's desktop is X8R8G8B8
  const D3DFORMAT format =
      parameters->BackBufferFormat == D3DFMT_UNKNOWN ? D3DFMT_X8R8G8B8 : parameters->BackBufferFormat;
  const DXGI_FORMAT dxgi_format = to_dxgi_format(format);
  if (dxgi_format == DXGI_FORMAT_UNKNOWN)
    return D3DERR_INVALIDCALL;

  // a windowed chain's width or height of zero is the presentation window's client area, as CreateDevice's is
  UINT width = parameters->BackBufferWidth, height = parameters->BackBufferHeight;
  if (!width || !height) {
    RECT client{};
    if (!parameters->Windowed || !GetClientRect(target_window, &client))
      return D3DERR_INVALIDCALL;
    if (!width)
      width = (UINT)(client.right - client.left);
    if (!height)
      height = (UINT)(client.bottom - client.top);
  }
  if (!width || !height)
    return D3DERR_INVALIDCALL;

  // Classic D3D9 fullscreen focus loss: Reset while the desktop holds focus stays DEVICELOST (Wine device.c
  // test_lost_device). D3D9Ex never loses the device on focus loss (Wine d3d9ex.c test_lost_device).
  if (!extended_ && !present_.Windowed && cooperative_ == Cooperative::Lost) {
    if (foreground_process() != GetCurrentProcessId())
      return D3DERR_DEVICELOST;
    cooperative_ = Cooperative::NotReset;
  }
  // A device whose frames failed is the one a Reset replaces, so nothing it holds is the application's to have released
  // first: the surfaces of the old device are gone with it. A live D3D9 device keeps the references it has, and an
  // application reference above them would be left addressing storage the resize replaces. D3D9Ex Reset keeps
  // outstanding back-buffer / depth surfaces as orphaned objects (Wine d3d9ex.c test_backbuffer_resize).
  const bool lost = removed();
  if ((!extended_ || lost) && !additional_chains_.empty())
    return D3DERR_INVALIDCALL;
  if (!extended_ && !lost) {
    if (swap_chain_->held_buffers()) {
      ERR_ONCE("D3D9: Reset needs every application reference to the implicit swap chain's back buffer released first.");
      return D3DERR_INVALIDCALL;
    }
    if (depth_stencil_ && depth_stencil_->public_references() > 0) {
      ERR_ONCE("D3D9: Reset needs every application reference to a depth-stencil surface released first.");
      return D3DERR_INVALIDCALL;
    }
  }
  if (!lost && !supports_samples(d3d11_device_.Get(), dxgi_format, *parameters))
    return D3DERR_INVALIDCALL;

  if (lost) {
    // the chain the parameters describe, over the device the Reset makes: the fields the application left to the window
    // are the sizes it asked for
    present_ = *parameters;
    if (!present_.hDeviceWindow)
      present_.hDeviceWindow = window_;
    present_.BackBufferWidth = width;
    present_.BackBufferHeight = height;
    present_.BackBufferFormat = format;
    HRESULT recovered;
    try {
      recovered = recreate_after_loss();
    } catch (const std::bad_alloc &) {
      recovered = E_OUTOFMEMORY;
    }
    if (SUCCEEDED(recovered))
      recovered = finish_reset(parameters);
    if (FAILED(recovered)) {
      discard_backend();
      cooperative_ = Cooperative::NotReset;
      ERR("D3D9: the device a Reset was to make is not there; the device stays lost (0x", std::hex, recovered, ").");
      return D3DERR_DEVICENOTRESET;
    }
    return S_OK;
  }

  // nothing of the old frame stays bound while the chain replaces its buffers, which is what DXGI's ResizeBuffers needs
  // (IDXGISwapChain::ResizeBuffers: "release all of its direct and indirect references on the back buffers")
  context_->OMSetRenderTargets(0, nullptr, nullptr);
  touch_textures(kAllTextures);
  for (UINT at = 0; at < kMaxRenderTargets; at++)
    release_render_target(at);
  for (auto &view : render_target_views_)
    view.Reset();
  render_target_count_ = 0;
  destroy_depth_stencil();
  depth_stencil_view_.Reset();
  // Ex leaves application-held surfaces intact. retiring the DXGI chain lets them keep their textures.
  const bool replace = new_window || !swap_chain_->dxgi_ || swap_chain_->held_buffers();
  swap_chain_->release_buffers();

  HRESULT hr = S_OK;
  if (replace) {
    swap_chain_->dxgi_.Reset();
    if (new_window && !present_.Windowed) {
      if (parameters->Windowed) {
        restore_display_mode();
        apply_fullscreen_window_state(false);
      }
      // what was saved is the old window's
      styles_saved_ = false;
    }
    present_ = *parameters;
    if (!present_.hDeviceWindow)
      present_.hDeviceWindow = window_;
    present_.BackBufferWidth = width;
    present_.BackBufferHeight = height;
    present_.BackBufferFormat = format;
    hr = create_chain(present_);
    if (FAILED(hr))
      return hr;
  } else {
    auto *dxgi = swap_chain_->dxgi_.Get();
    if (!parameters->Windowed)
      save_device_window_styles_if_needed();
    change_display_mode(*parameters);
    if (!(behavior_flags_ & D3DCREATE_NOWINDOWCHANGES) && (!parameters->Windowed || !present_.Windowed)) {
      // DXGI takes the window's frame off
      hr = dxgi->SetFullscreenState(!parameters->Windowed, nullptr);
      if (FAILED(hr))
        return D3DERR_INVALIDCALL;
      // a chain already full screen covers the new mode's screen
      const DXGI_MODE_DESC mode{.Width = width, .Height = height};
      if (!parameters->Windowed && !present_.Windowed && FAILED(dxgi->ResizeTarget(&mode)))
        return D3DERR_INVALIDCALL;
    }
    hr = dxgi->ResizeBuffers(presentation_buffers(*parameters), width, height, dxgi_format, 0);
    if (FAILED(hr)) {
      ERR("D3D9: the chain did not resize: 0x", std::hex, hr);
      return D3DERR_INVALIDCALL;
    }
    DXGI_SWAP_CHAIN_DESC1 created{};
    dxgi->GetDesc1(&created);
    width_ = created.Width;
    height_ = created.Height;
    present_ = *parameters;
    if (!present_.hDeviceWindow)
      present_.hDeviceWindow = window_;
    present_.BackBufferWidth = created.Width;
    present_.BackBufferHeight = created.Height;
    present_.BackBufferCount = std::max<UINT>(parameters->BackBufferCount, 1);
    present_.BackBufferFormat = format;
    swap_chain_->parameters_ = present_;
  }
  if (!extended_)
    reset_state();
  return finish_reset(parameters);
}

// What both roads to a new chain leave the device with: the state a Reset loses, the new frame as the whole viewport and
// scissor rectangle, an automatic depth-stencil surface of the new size (so depth keeps working across a resolution
// change, or a recovery, without the application making another), and what the chain was made with.
HRESULT
MTLD3D9Device::finish_reset(D3DPRESENT_PARAMETERS *parameters) {
  cooperative_ = Cooperative::Ok;
  apply_fullscreen_window_state(!present_.Windowed);
  // D3D9Ex keeps the device state across Reset: Wine's d3d9 layer calls wined3d_device_reset with reset_state only for
  // a classic device, and d3d9ex.c test_backbuffer_resize draws with the FVF it set before the Reset. A classic device
  // loses the state, as IDirect3DDevice9::Reset documents. Both get the whole new frame as the viewport and the scissor
  // rectangle, and an Ex device keeps its depth range (Wine d3d9ex.c test_reset).
  viewport_ = D3DVIEWPORT9{0, 0, width_, height_, extended_ ? viewport_.MinZ : 0.0f, extended_ ? viewport_.MaxZ : 1.0f};
  scissor_rect_ = RECT{0, 0, (LONG)width_, (LONG)height_};
  state_.render().invalidate(RenderState::Binding::Viewport);
  if (present_.EnableAutoDepthStencil) {
    ComPtr<IDirect3DSurface9> auto_depth;
    HRESULT hr = create_depth_stencil_surface(
        width_, height_, present_.AutoDepthStencilFormat, present_.MultiSampleType, 0,
        present_.Flags & D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL, 0, &auto_depth, nullptr, true
    );
    if (SUCCEEDED(hr))
      hr = SetDepthStencilSurface(auto_depth.Get());
    if (FAILED(hr)) {
      ERR("D3D9: no automatic depth-stencil surface of format {} for the chain a Reset made: {}",
          (uint32_t)present_.AutoDepthStencilFormat, (uint32_t)hr);
      return D3DERR_INVALIDCALL;
    }
    // the automatic surface is the new chain's, and it is what D3DRS_ZENABLE follows on a classic device; an Ex device
    // keeps the render state it had
    if (!extended_)
      state_.render().set(D3DRS_ZENABLE, TRUE);
  }
  report_chain(*parameters, present_);
  return S_OK;
}

void
MTLD3D9Device::clear_depth_stencil() {
  state_.render().invalidate(RenderState::Binding::Targets);
  if (depth_stencil_held_ && depth_stencil_)
    depth_stencil_->release_private_ref();
  depth_stencil_ = nullptr;
  depth_stencil_held_ = false;
}

void
MTLD3D9Device::destroy_depth_stencil() {
  if (depth_stencil_) {
    if (depth_stencil_->implicit_surface())
      depth_stencil_->destroy_implicit();
    else if (depth_stencil_held_)
      depth_stencil_->release_private_ref();
  }
  depth_stencil_ = nullptr;
  depth_stencil_held_ = false;
}

void
MTLD3D9Device::release_render_target(UINT index) {
  if (index >= kMaxRenderTargets)
    return;
  if (auto *surface = std::exchange(render_target_objects_[index], nullptr))
    surface->release_private_ref();
  render_targets_[index] = nullptr;
  state_.render().invalidate(RenderState::Binding::Targets);
}

void
MTLD3D9Device::unbind_surface(IMTLD3D9Surface *surface) {
  if (!surface)
    return;
  for (UINT index = 0; index < kMaxRenderTargets; index++) {
    if (render_target_objects_[index] == surface) {
      release_render_target(index);
      render_target_views_[index].Reset();
    }
  }
  if (depth_stencil_ && static_cast<IMTLD3D9Surface *>(depth_stencil_) == surface)
    clear_depth_stencil();
}

void
MTLD3D9Device::touch_textures(UINT slots) {
  dirty_textures_ |= slots;
  attached_textures_ &= ~slots;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9Device::EvictManagedResources() {
  for (auto *link = reset_targets_; link; link = link->next_)
    std::visit([](auto *target) {
      if constexpr (requires { target->evict(); })
        target->evict();
    }, link->resource_);
  touch_textures(kAllTextures);
  return S_OK;
}

void
MTLD3D9Device::touch_texture(IMTLD3D9Texture *texture) {
  for (UINT slot = 0; slot < kTotalTextureStages; slot++)
    if (texture_sources_[slot] == texture)
      touch_textures(1u << slot);
}

void
MTLD3D9Device::clear_texture(UINT slot) {
  auto *old = std::exchange(texture_sources_[slot], nullptr);
  textures_[slot] = nullptr;
  depth_textures_ &= ~(1u << slot);
  generated_textures_ &= ~(1u << slot);
  fetch4_textures_ &= ~(1u << slot);
  touch_textures(1u << slot);
  if (old)
    old->release_private_ref();
}

// no calibrator is installed (D3DCAPS2_CANCALIBRATEGAMMA), which leaves the flags nothing to say
void STDMETHODCALLTYPE
MTLD3D9Device::SetGammaRamp(UINT swap_chain, DWORD, const D3DGAMMARAMP *ramp) {
  if (auto *chain = swap_chain_at(swap_chain); chain && ramp)
    chain->set_gamma_ramp(*ramp);
}

void STDMETHODCALLTYPE
MTLD3D9Device::GetGammaRamp(UINT swap_chain, D3DGAMMARAMP *ramp) {
  if (auto *chain = swap_chain_at(swap_chain); chain && ramp)
    *ramp = chain->gamma_ramp();
}

HRESULT
MTLD3D9Device::create_chain(D3DPRESENT_PARAMETERS &p, IDirect3DSwapChain9 **additional) {
  const DXGI_FORMAT format = to_dxgi_format(p.BackBufferFormat);
  if (!p.hDeviceWindow)
    p.hDeviceWindow = additional ? present_hwnd() : window_;
  if (format == DXGI_FORMAT_UNKNOWN || !IsWindow(p.hDeviceWindow))
    return D3DERR_INVALIDCALL;

  DXGI_SWAP_CHAIN_DESC1 desc{};
  desc.Width = p.BackBufferWidth;
  desc.Height = p.BackBufferHeight;
  desc.Format = format;
  desc.Stereo = FALSE;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = presentation_buffers(p);
  desc.Scaling = DXGI_SCALING_STRETCH;
  desc.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;
  desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  desc.Flags = 0;

  // D3DCREATE_NOWINDOWCHANGES: keep DXGI windowed so enterFullscreenMode does not rewrite styles/rects on the
  // device window (Wine device.c test_window_styles). D3D9 still reports p.Windowed as the app asked.
  const bool skip_window_changes = (behavior_flags_ & D3DCREATE_NOWINDOWCHANGES) != 0;
  // Capture application styles before DXGI mutates the HWND for exclusive fullscreen.
  if (!p.Windowed && !skip_window_changes)
    save_device_window_styles_if_needed();
  if (!additional)
    change_display_mode(p);
  const bool dxgi_fullscreen = !p.Windowed && !skip_window_changes;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
  fullscreen.Windowed = dxgi_fullscreen ? FALSE : TRUE;
  fullscreen.RefreshRate.Numerator = 0;
  fullscreen.RefreshRate.Denominator = 0;
  fullscreen.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
  fullscreen.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
  ComPtr<IDXGISwapChain1> made;
  HRESULT hr = factory_->CreateSwapChainForHwnd(
      d3d11_device_.Get(), p.hDeviceWindow, &desc, dxgi_fullscreen ? &fullscreen : nullptr, nullptr, &made
  );
  ComPtr<IMTLD3D11SwapChain> dxgi;
  if (SUCCEEDED(hr))
    hr = made.As(&dxgi);
  if (FAILED(hr))
    return hr == E_OUTOFMEMORY ? hr : D3DERR_NOTAVAILABLE;

  DXGI_SWAP_CHAIN_DESC1 created{};
  dxgi->GetDesc1(&created);
  p.BackBufferWidth = created.Width;
  p.BackBufferHeight = created.Height;
  p.BackBufferCount = std::max<UINT>(p.BackBufferCount, 1);

  if (additional) {
    auto chain = std::make_unique<MTLD3D9SwapChain>(*this, true);
    chain->dxgi_ = std::move(dxgi);
    chain->parameters_ = p;
    additional_chains_.push_back(chain.get());
    *additional = chain.release();
  } else {
    if (!swap_chain_)
      swap_chain_ = std::make_unique<MTLD3D9SwapChain>(*this, false);
    swap_chain_->dxgi_ = std::move(dxgi);
    swap_chain_->parameters_ = p;
    width_ = p.BackBufferWidth;
    height_ = p.BackBufferHeight;
    apply_fullscreen_window_state(!p.Windowed);
  }
  return S_OK;
}

// the display takes the mode of a full-screen chain's size and rate, as an application places its window and reads the
// mouse by. a size the display has no mode of is scaled to the screen
void
MTLD3D9Device::change_display_mode(const D3DPRESENT_PARAMETERS &p) {
  if (p.Windowed || !wsi::setWindowMode(
                        direct3d_->GetAdapterMonitor(adapter_ordinal_), p.hDeviceWindow,
                        {p.BackBufferWidth, p.BackBufferHeight, {p.FullScreen_RefreshRateInHz, 1}, 32, false}
                    ))
    return restore_display_mode();
  mode_changed_ = true;
}

void
MTLD3D9Device::restore_display_mode() {
  if (mode_changed_ && !wsi::restoreDisplayMode(direct3d_->GetAdapterMonitor(adapter_ordinal_)))
    WARN("D3D9: the display did not go back to the desktop's mode.");
  mode_changed_ = false;
}

void
MTLD3D9Device::save_device_window_styles_if_needed() {
  if (behavior_flags_ & D3DCREATE_NOWINDOWCHANGES)
    return;
  HWND device_hwnd = present_.hDeviceWindow ? present_.hDeviceWindow : window_;
  if (!device_hwnd || !IsWindow(device_hwnd) || styles_saved_)
    return;
  saved_device_style_ = GetWindowLongW(device_hwnd, GWL_STYLE);
  saved_device_exstyle_ = GetWindowLongW(device_hwnd, GWL_EXSTYLE);
  GetWindowRect(device_hwnd, &saved_device_rect_);
  styles_saved_ = true;
}

RECT
MTLD3D9Device::fullscreen_monitor_rect() const {
  RECT rect{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
  HMONITOR monitor = nullptr;
  if (direct3d_)
    monitor = direct3d_->GetAdapterMonitor(adapter_ordinal_);
  if (monitor) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info))
      rect = info.rcMonitor;
  }
  return rect;
}

void
MTLD3D9Device::notify_focus_lost() {
  if (present_.Windowed)
    return;
  restore_display_mode();
  if (behavior_flags_ & D3DCREATE_NOWINDOWCHANGES)
    return;
  // D3D9Ex stays cooperative-OK and reports occlusion from Present/CheckDeviceState instead.
  if (!extended_ && swap_chain_ && swap_chain_->present_count_ && cooperative_ == Cooperative::Ok)
    cooperative_ = Cooperative::Lost;
  occluded_ = true;
  if (extended_)
    return;
  HWND device_hwnd = present_.hDeviceWindow ? present_.hDeviceWindow : window_;
  if (device_hwnd && IsWindow(device_hwnd)) {
    // Windows minimizes the device window, with its frame, on exclusive focus loss (Wine device.c test_window_style).
    SetWindowLongW(device_hwnd, GWL_STYLE, saved_device_style_ | WS_VISIBLE | WS_MINIMIZE);
    SetWindowLongW(device_hwnd, GWL_EXSTYLE, saved_device_exstyle_ | WS_EX_TOPMOST);
  }
}

void
MTLD3D9Device::notify_focus_gained() {
  occluded_ = false;
  if (present_.Windowed)
    return;
  if (cooperative_ == Cooperative::Lost)
    cooperative_ = Cooperative::NotReset;
  // a classic device takes its mode back in the Reset it needs
  if (extended_)
    change_display_mode(present_);
  HWND device_hwnd = present_.hDeviceWindow ? present_.hDeviceWindow : window_;
  if (device_hwnd && IsWindow(device_hwnd)) {
    LONG style = GetWindowLongW(device_hwnd, GWL_STYLE);
    if (style & WS_MINIMIZE)
      SetWindowLongW(device_hwnd, GWL_STYLE, style & ~(WS_MINIMIZE | WS_OVERLAPPEDWINDOW));
  }
}

void
MTLD3D9Device::restore_fullscreen_window_if_needed() {
  if (present_.Windowed || (behavior_flags_ & D3DCREATE_NOWINDOWCHANGES))
    return;
  if (fullscreen_restore_used_)
    return;
  HWND device_hwnd = present_.hDeviceWindow ? present_.hDeviceWindow : window_;
  if (!device_hwnd || !IsWindow(device_hwnd))
    return;
  const RECT monitor = fullscreen_monitor_rect();
  RECT current{};
  GetWindowRect(device_hwnd, &current);
  if (current.left == monitor.left && current.top == monitor.top && current.right == monitor.right &&
      current.bottom == monitor.bottom)
    return;
  fullscreen_restore_used_ = true;
  SetWindowPos(device_hwnd, HWND_TOPMOST, monitor.left, monitor.top, monitor.right - monitor.left,
               monitor.bottom - monitor.top, SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void
MTLD3D9Device::apply_fullscreen_window_state(bool fullscreen) {
  if (behavior_flags_ & D3DCREATE_NOWINDOWCHANGES)
    return;
  HWND device_hwnd = present_.hDeviceWindow ? present_.hDeviceWindow : window_;
  if (!device_hwnd || !IsWindow(device_hwnd))
    return;
  HWND focus = window_ && IsWindow(window_) ? window_ : device_hwnd;

  if (fullscreen) {
    save_device_window_styles_if_needed();
    // Classic D3D9 adds WS_VISIBLE / WS_EX_TOPMOST and, since Windows 10, takes the frame off, which would be drawn
    // over the picture here (Wine device.c test_window_style).
    const LONG style = (saved_device_style_ | WS_VISIBLE) & ~WS_OVERLAPPEDWINDOW;
    const LONG exstyle = (saved_device_exstyle_ & ~WS_EX_OVERLAPPEDWINDOW) | WS_EX_TOPMOST;
    if (!extended_) {
      SetWindowLongW(device_hwnd, GWL_STYLE, style);
      SetWindowLongW(device_hwnd, GWL_EXSTYLE, exstyle);
    }
    const RECT monitor = fullscreen_monitor_rect();
    fullscreen_restore_used_ = false;
    SetWindowPos(device_hwnd, extended_ ? HWND_TOP : HWND_TOPMOST, monitor.left, monitor.top,
                 monitor.right - monitor.left, monitor.bottom - monitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    if (!extended_) {
      SetWindowLongW(device_hwnd, GWL_STYLE, style);
      SetWindowLongW(device_hwnd, GWL_EXSTYLE, exstyle);
    }

    // Focus window is always subclassed in exclusive mode, even when it is also the device window (Wine
    // device.c test_wndproc / test_lost_device).
    if (focus && !focus_subclassed_) {
      focus_wndproc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(focus, GWLP_WNDPROC,
                                                                   reinterpret_cast<LONG_PTR>(d3d9_focus_wndproc)));
      SetPropW(focus, kFocusProp, this);
      SetPropW(focus, kFocusWndProcProp, reinterpret_cast<HANDLE>(focus_wndproc_));
      focus_subclassed_ = true;
    }
  } else {
    occluded_ = false;
    if (styles_saved_) {
      // Classic D3D9: WS_VISIBLE sticks after Reset to windowed, and WS_EX_TOPMOST does on a window that was hidden
      // (Wine device.c test_window_style).
      // D3D9Ex: restore the exact pre-exclusive styles (Wine d3d9ex.c test_window_style).
      const LONG style = extended_ ? saved_device_style_ : (saved_device_style_ | WS_VISIBLE);
      const LONG exstyle =
          extended_ || (saved_device_style_ & WS_VISIBLE) ? saved_device_exstyle_ : saved_device_exstyle_ | WS_EX_TOPMOST;
      SetWindowLongW(device_hwnd, GWL_STYLE, style);
      SetWindowLongW(device_hwnd, GWL_EXSTYLE, exstyle);
      // D3D9Ex leaves the window the size of the screen for the application to place
      const RECT rect = extended_ ? fullscreen_monitor_rect() : saved_device_rect_;
      SetWindowPos(device_hwnd, exstyle & WS_EX_TOPMOST ? HWND_TOPMOST : HWND_NOTOPMOST, rect.left, rect.top,
                   rect.right - rect.left, rect.bottom - rect.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
      SetWindowLongW(device_hwnd, GWL_EXSTYLE, exstyle);
      styles_saved_ = false;
    }
    if (focus_subclassed_ && focus) {
      SetWindowLongPtrW(focus, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(focus_wndproc_));
      RemovePropW(focus, kFocusProp);
      RemovePropW(focus, kFocusWndProcProp);
      focus_subclassed_ = false;
      focus_wndproc_ = nullptr;
    }
    fullscreen_restore_used_ = false;
  }
}

void
MTLD3D9Device::apply_frame_latency() {
  ComPtr<IDXGIDevice1> dxgi;
  // DXGI takes up to 16 (IDXGIDevice1::SetMaximumFrameLatency), Direct3D 9 up to 30
  if (SUCCEEDED(d3d11_device_.As(&dxgi)))
    dxgi->SetMaximumFrameLatency(std::min(max_frame_latency_, 16u));
}

HRESULT
MTLD3D9Device::create_backend() {
  if (!d3d11_device_) {
    if (HRESULT hr = adapter_.create(&d3d11_device_); FAILED(hr))
      return hr == E_OUTOFMEMORY ? hr : D3DERR_NOTAVAILABLE;
  }
  apply_frame_latency();
  d3d11_device_->GetImmediateContext(&context_);
  context_.As(&context1_);
  caps_ = caps_of(adapter_ordinal_, d3d11_device_->GetFeatureLevel());
  if (behavior_flags_ & D3DCREATE_SOFTWARE_VERTEXPROCESSING)
    caps_.MaxVertexShaderConst = vertex_constants_.floats.registers();
  if (!supports_samples(d3d11_device_.Get(), to_dxgi_format(present_.BackBufferFormat), present_))
    return D3DERR_NOTAVAILABLE;

  return create_chain(present_);
}

HRESULT
MTLD3D9Device::init(IDXGIFactory2 *factory, ComPtr<ID3D11Device> prepared) {
  HWND hwnd = present_hwnd();
  if (to_dxgi_format(present_.BackBufferFormat) == DXGI_FORMAT_UNKNOWN || !hwnd || !IsWindow(hwnd))
    return D3DERR_INVALIDCALL;

  factory_ = factory;
  d3d11_device_ = std::move(prepared);
  if (HRESULT hr = create_backend(); FAILED(hr))
    return hr;

  reset_state();
  viewport_ = D3DVIEWPORT9{0, 0, width_, height_, 0.0f, 1.0f};
  scissor_rect_ = RECT{0, 0, (LONG)width_, (LONG)height_};

  // a chain made with an automatic depth-stencil surface gets one, so a game that asked for depth has it from its
  // first frame rather than drawing every pixel in the order it drew them
  if (present_.EnableAutoDepthStencil) {
    ComPtr<IDirect3DSurface9> auto_depth;
    HRESULT depth_hr = create_depth_stencil_surface(width_, height_, present_.AutoDepthStencilFormat,
                                                    present_.MultiSampleType, 0,
                                                    present_.Flags & D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL, 0,
                                                    &auto_depth, nullptr, true);
    if (SUCCEEDED(depth_hr))
      depth_hr = SetDepthStencilSurface(auto_depth.Get());
    if (FAILED(depth_hr)) {
      ERR("D3D9: no automatic depth-stencil surface of format {}: {}", (uint32_t)present_.AutoDepthStencilFormat,
          (uint32_t)depth_hr);
      return D3DERR_INVALIDCALL;
    }
    // the documented default for D3DRS_ZENABLE follows EnableAutoDepthStencil: a device whose chain made a depth
    // surface starts with depth testing on, and one without starts with it off (the member's own default)
    state_.render().set(D3DRS_ZENABLE, TRUE);
  }
  return S_OK;
}

void
MTLD3D9Device::discard_backend() {
  if (swap_chain_) {
    swap_chain_->release_buffers();
    swap_chain_->dxgi_.Reset();
  }
  destroy_depth_stencil();
  depth_stencil_view_.Reset();
  reset_state();
  target_width_ = target_height_ = 0;
  vertex_constants_.discard_device();
  pixel_constants_.discard_device();
  ps_alpha_constants_ = {};
  ps_bump_constants_ = {};
  vs_clip_planes_ = {};
  vs_viewport_ = {};
  fixed_vertex_ = {};
  fixed_pixel_ = {};
  fixed_vertex_shaders_.clear();
  fixed_pixel_shaders_.clear();
  fixed_vertex_constants_.discard_device();
  fixed_pixel_constants_.discard_device();
  release_blit_objects();
  for (auto &colours : blank_views_)
    for (auto &view : colours)
      view.Reset();
  // a surviving reference to the removed D3D12 singleton would block the next creation on this adapter.
  for (auto *link = reset_targets_; link; link = link->next_)
    std::visit([](auto *target) { target->discard_device(); }, link->resource_);
  context1_.Reset();
  context_.Reset();
  d3d11_device_.Reset();
}

HRESULT
MTLD3D9Device::recreate_after_loss() {
  if (d3d11_device_)
    discard_backend();
  if (HRESULT hr = create_backend(); FAILED(hr))
    return hr;
  for (auto *link = reset_targets_; link; link = link->next_) {
    HRESULT hr = std::visit([&](auto *target) -> HRESULT {
      // shaders keep their bytecode. only a subsequent draw needs a new translated variant.
      if constexpr (requires { target->reset_device(d3d11_device_.Get(), context_.Get()); })
        return target->reset_device(d3d11_device_.Get(), context_.Get());
      return S_OK;
    }, link->resource_);
    if (FAILED(hr))
      return hr;
  }
  return S_OK;
}

HRESULT
MTLD3D9Device::ensure_render_target() {
  if (render_target_views_[0])
    return S_OK;
  if (!swap_chain_)
    return D3DERR_DEVICELOST;
  if (HRESULT hr = swap_chain_->ensure_buffer(0); FAILED(hr))
    return hr;
  auto *back = swap_chain_->buffers_[0].get();
  release_render_target(0);
  render_target_views_[0] = surface_render_view(back);
  if (!render_target_views_[0])
    return D3DERR_INVALIDCALL;
  render_targets_[0] = back;
  back->add_private_ref();
  render_target_objects_[0] = back;
  // a frame drawn before SetRenderTarget names another has the one target
  for (UINT at = 1; at < kMaxRenderTargets; at++) {
    release_render_target(at);
    render_target_views_[at].Reset();
  }
  render_target_count_ = 1;
  target_width_ = width_;
  target_height_ = height_;
  // the chain's back buffer is the first target, and a multisampled chain's is multisampled: its automatic depth
  // surface has that count too, so Reset must establish the count here rather than leave the default
  target_samples_ = multisampled_chain() ? (UINT)present_.MultiSampleType : 1;
  // D3D9's scissor starts as the whole target
  if (!scissor_rect_.right && !scissor_rect_.bottom) {
    scissor_rect_ = RECT{0, 0, (LONG)width_, (LONG)height_};
    state_.render().invalidate(RenderState::Binding::Viewport);
  }
  return S_OK;
}

// D3D9's lost device: GPU removal, or a fullscreen classic device that lost foreground focus (Wine device.c).
// D3D9Ex does not use cooperative Lost for focus (Wine d3d9ex.c test_lost_device).
HRESULT
MTLD3D9Device::lost_reason() const {
  if (!extended_ && (cooperative_ == Cooperative::Lost || cooperative_ == Cooperative::NotReset))
    return D3DERR_DEVICELOST;
  return removed() ? D3DERR_DEVICELOST : S_OK;
}

bool
MTLD3D9Device::exclusive_occluded() const {
  const DWORD foreground = foreground_process();
  return !present_.Windowed && (occluded_ || (foreground && foreground != GetCurrentProcessId()));
}

HRESULT
MTLD3D9Device::TestCooperativeLevel() {
  if (removed()) {
    cooperative_ = Cooperative::NotReset;
    return D3DERR_DEVICENOTRESET;
  }
  // D3D9Ex never reports DEVICELOST from focus loss (Wine d3d9ex.c test_lost_device).
  if (extended_) {
    cooperative_ = Cooperative::Ok;
    return D3D_OK;
  }
  if (cooperative_ == Cooperative::NotReset)
    return D3DERR_DEVICENOTRESET;
  // Windowed classic devices are not lost when focus moves (Wine device.c).
  if (present_.Windowed) {
    cooperative_ = Cooperative::Ok;
    return D3D_OK;
  }
  const DWORD foreground = foreground_process();
  if (cooperative_ == Cooperative::Lost) {
    if (foreground == GetCurrentProcessId()) {
      cooperative_ = Cooperative::NotReset;
      return D3DERR_DEVICENOTRESET;
    }
    return D3DERR_DEVICELOST;
  }
  // Defer focus-loss until after the first Present so CreateDevice+TCL while the harness is unfocused stays OK.
  if (swap_chain_ && swap_chain_->present_count_ && foreground && foreground != GetCurrentProcessId()) {
    cooperative_ = Cooperative::Lost;
    notify_focus_lost();
    return D3DERR_DEVICELOST;
  }
  return D3D_OK;
}

HRESULT
MTLD3D9Device::SetPaletteEntries(UINT palette_idx, const PALETTEENTRY *entries) {
  if (palette_idx > UINT16_MAX || !entries)
    return D3DERR_INVALIDCALL;
  auto end = entries + std::tuple_size_v<Palette>;
  if (!(caps_.TextureCaps & D3DPTEXTURECAPS_ALPHAPALETTE) &&
      std::any_of(entries, end, [](const auto &entry) { return entry.peFlags != UINT8_MAX; }))
    return D3DERR_INVALIDCALL;
  try {
    std::copy(entries, end, palettes_[palette_idx].begin());
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }
  return D3D_OK;
}

HRESULT
MTLD3D9Device::GetPaletteEntries(UINT palette_idx, PALETTEENTRY *entries) {
  if (palette_idx > UINT16_MAX || !entries)
    return D3DERR_INVALIDCALL;
  if (auto palette = palettes_.find(palette_idx); palette != palettes_.end())
    std::copy(palette->second.begin(), palette->second.end(), entries);
  else
    std::memset(entries, 0xff, std::tuple_size_v<Palette> * sizeof(*entries));
  return D3D_OK;
}

HRESULT
MTLD3D9Device::SetCurrentTexturePalette(UINT palette_idx) {
  if (palette_idx > UINT16_MAX)
    return D3DERR_INVALIDCALL;
  current_palette_ = palette_idx;
  return D3D_OK;
}

HRESULT
MTLD3D9Device::GetCurrentTexturePalette(UINT *palette_idx) {
  if (!palette_idx)
    return D3DERR_INVALIDCALL;
  *palette_idx = current_palette_;
  return D3D_OK;
}

HRESULT
MTLD3D9Device::CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS *parameters, IDirect3DSwapChain9 **chain) {
  if (!parameters || !chain)
    return D3DERR_INVALIDCALL;
  *chain = nullptr;
  if (HRESULT lost = lost_reason(); FAILED(lost))
    return lost;
  if (!present_.Windowed || !parameters->Windowed || !valid_swap_chain(*parameters, extended_))
    return D3DERR_INVALIDCALL;
  D3DPRESENT_PARAMETERS made = *parameters;
  if (made.BackBufferFormat == D3DFMT_UNKNOWN)
    made.BackBufferFormat = D3DFMT_X8R8G8B8;
  if (!supports_samples(d3d11_device_.Get(), to_dxgi_format(made.BackBufferFormat), made))
    return D3DERR_NOTAVAILABLE;
  if (HRESULT hr = create_chain(made, chain); FAILED(hr))
    return hr;
  report_chain(*parameters, made);
  return S_OK;
}

HRESULT
MTLD3D9Device::PresentEx(const RECT *source, const RECT *destination, HWND window, const RGNDATA *dirty, DWORD flags) {
  return swap_chain_ ? swap_chain_->Present(source, destination, window, dirty, flags) : D3DERR_DEVICELOST;
}

HRESULT
MTLD3D9Device::CheckDeviceState(HWND destination_window) {
  if (removed())
    return D3DERR_DEVICELOST;
  if (!extended_)
    return lost_reason();
  // Wine d3d9 device.c d3d9_device_CheckDeviceState: a windowed chain is never occluded. A fullscreen one is occluded
  // while it does not own the desktop, reported the other way round for a destination that is not its device window.
  if (present_.Windowed)
    return D3D_OK;
  // Wine compares the destination with the device window as it is: a NULL destination is not the device window, so a
  // healthy device reports it occluded and a hidden one reports it fine (d3d9ex.c test_lost_device passes NULL).
  const bool device_ok = !exclusive_occluded();
  if (destination_window != present_hwnd())
    return device_ok ? S_PRESENT_OCCLUDED : D3D_OK;
  return device_ok ? D3D_OK : S_PRESENT_OCCLUDED;
}

HRESULT
MTLD3D9Device::display_mode(D3DDISPLAYMODE *mode) {
  if (!mode)
    return D3DERR_INVALIDCALL;
  HRESULT hr = direct3d_->GetAdapterDisplayMode(adapter_ordinal_, mode);
  // full screen, the mode is the back buffer's, one the display has not included (Wine device.c test_display_modes)
  if (SUCCEEDED(hr) && !present_.Windowed && width_ && height_) {
    mode->Width = width_;
    mode->Height = height_;
  }
  return hr;
}

// the chains in the order D3D9 indexes them: the implicit one is 0 and CreateAdditionalSwapChain's follow it
MTLD3D9SwapChain *
MTLD3D9Device::swap_chain_at(UINT index) {
  if (index == 0)
    return swap_chain_.get();
  if (index - 1 < additional_chains_.size())
    return additional_chains_[index - 1];
  return nullptr;
}

HRESULT
MTLD3D9Device::display_mode_at(UINT swap_chain, D3DDISPLAYMODE *mode) {
  if (!mode)
    return D3DERR_INVALIDCALL;
  if (swap_chain == 0)
    return display_mode(mode);
  IDirect3DSwapChain9 *chain = swap_chain_at(swap_chain);
  if (!chain)
    return D3DERR_INVALIDCALL;
  return chain->GetDisplayMode(mode);
}

// no Mac API reports where the display's raster is, so the blank and the scan line are counted from its last refresh, as
// DXGI's own WaitForVBlank does (src/dxgi/dxgi_output.cpp). The first tenth of the period is the blank, whose scan line
// is 0, and the lines follow (Microsoft Learn, D3DRASTER_STATUS)
HRESULT STDMETHODCALLTYPE
MTLD3D9Device::GetRasterStatus(UINT swap_chain, D3DRASTER_STATUS *status) {
  if (!status || !swap_chain_at(swap_chain))
    return D3DERR_INVALIDCALL;
  D3DDISPLAYMODE mode{};
  if (FAILED(display_mode_at(swap_chain, &mode)))
    return D3DERR_INVALIDCALL;
  ComPtr<IDXGIOutput> output;
  ComPtr<IMTLDXGIOutput> display;
  if (FAILED(adapter_.dxgi->EnumOutputs(0, &output)) || FAILED(output.As(&display)))
    return D3DERR_INVALIDCALL;
  double period, since;
  display->GetRefresh(&period, &since);
  const double visible = since / period - 0.1;
  status->InVBlank = visible < 0;
  status->ScanLine = UINT(std::max(visible, 0.0) / 0.9 * mode.Height);
  return S_OK;
}

// Waits for the display's next vertical blank through the output's own call, which is the API Metal's window server
// path backs (Microsoft Learn, IDXGIOutput::WaitForVBlank); an adapter without an output, or a Mac whose output does
// not report it, waits out the refresh the display mode names
HRESULT STDMETHODCALLTYPE
MTLD3D9Device::WaitForVBlank(UINT swap_chain) {
  if (!swap_chain_at(swap_chain))
    return D3DERR_INVALIDCALL;
  ComPtr<IDXGIOutput> output;
  if (SUCCEEDED(adapter_.dxgi->EnumOutputs(0, &output)) && output)
    return output->WaitForVBlank();
  D3DDISPLAYMODE mode{};
  if (FAILED(display_mode_at(swap_chain, &mode)))
    return D3DERR_INVALIDCALL;
  const double hz = mode.RefreshRate > 1 ? mode.RefreshRate : 60.0;
  const std::chrono::duration<double> period(1.0 / hz);
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  const auto next = std::chrono::steady_clock::time_point(
      std::chrono::duration_cast<std::chrono::steady_clock::duration>((std::floor(now / period) + 1) * period)
  );
  std::this_thread::sleep_until(next);
  return S_OK;
}

// A resource of this device is a Metal allocation the GPU reads in place, without a residency transition, so it is
// resident: the call answers S_OK for the resources this device made, and refuses a null entry or another device's
// rather than answering for a lifetime it does not own (Microsoft Learn, IDirect3DDevice9Ex::CheckResourceResidency)
HRESULT STDMETHODCALLTYPE
MTLD3D9Device::CheckResourceResidency(IDirect3DResource9 **resources, UINT32 count) {
  if (!resources && count)
    return D3DERR_INVALIDCALL;
  if (HRESULT lost = lost_reason(); FAILED(lost))
    return lost;
  for (UINT32 at = 0; at < count; at++) {
    if (!resources[at])
      return D3DERR_INVALIDCALL;
    ComPtr<IDirect3DDevice9> owner;
    if (FAILED(resources[at]->GetDevice(&owner)) || owner.Get() != static_cast<IDirect3DDevice9 *>(this))
      return D3DERR_INVALIDCALL;
  }
  return S_OK;
}

UINT
MTLD3D9Device::GetAvailableTextureMem() {
  // 9Ex reports the adapter's capacity across allocations (Wine d3d9ex.c test_vidmem_accounting).
  // classic devices follow live usage, which DXGI already discounts for reusable D3D11 textures.
  uint64_t capacity, used = 0;
  if (extended_) {
    DXGI_ADAPTER_DESC1 desc;
    if (FAILED(adapter_.dxgi->GetDesc1(&desc)))
      return 0;
    capacity = desc.DedicatedVideoMemory;
  } else {
    ComPtr<IDXGIAdapter3> adapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO info;
    if (FAILED(adapter_.dxgi.As(&adapter)) ||
        FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
      return 0;
    capacity = info.Budget;
    used = info.CurrentUsage;
  }

  // Wine caps capacity before subtracting usage. GetAvailableTextureMem rounds to the nearest MB.
  constexpr uint64_t mb = 1u << 20;
  const uint64_t limit = std::min(capacity, UINT_MAX / mb * mb);
  if (used >= limit)
    return 0;
  return static_cast<UINT>((limit - used + mb / 2) / mb * mb);
}

HRESULT
MTLD3D9Device::GetRenderTargetData(IDirect3DSurface9 *render_target, IDirect3DSurface9 *destination) {
  if (HRESULT hr = lost_reason(); FAILED(hr))
    return hr;
  ComPtr<IMTLD3D9Surface> source;
  if (FAILED(device_surface(render_target, false, &source)) || !source->texture())
    return D3DERR_INVALIDCALL;
  D3DSURFACE_DESC desc;
  if (FAILED(render_target->GetDesc(&desc)) || desc.Pool != D3DPOOL_DEFAULT ||
      desc.MultiSampleType != D3DMULTISAMPLE_NONE)
    return D3DERR_INVALIDCALL;
  return read_surface(source->texture(), source->subresource(), destination, D3DFMT_UNKNOWN);
}

HRESULT
MTLD3D9Device::read_front_buffer(IDXGISwapChain1 *chain, D3DFORMAT format, IDirect3DSurface9 *destination) {
  // the last buffer in Mullion's sequential rotation is the frame just presented.
  DXGI_SWAP_CHAIN_DESC1 desc;
  ComPtr<ID3D11Texture2D> front;
  if (FAILED(chain->GetDesc1(&desc)) || FAILED(chain->GetBuffer(desc.BufferCount - 1, IID_PPV_ARGS(&front))))
    return D3DERR_INVALIDCALL;
  return read_surface(front.Get(), 0, destination, format);
}

HRESULT
MTLD3D9Device::read_surface(ID3D11Texture2D *source, UINT subresource, IDirect3DSurface9 *destination,
                           D3DFORMAT display_format) {
  ComPtr<IMTLD3D9Surface> target;
  D3DSURFACE_DESC dst;
  if (FAILED(device_surface(destination, false, &target)) || FAILED(destination->GetDesc(&dst)) ||
      dst.Pool != D3DPOOL_SYSTEMMEM)
    return D3DERR_INVALIDCALL;
  D3D11_TEXTURE2D_DESC src;
  source->GetDesc(&src);
  const UINT level = subresource % src.MipLevels;
  UINT width = std::max(1u, src.Width >> level);
  UINT height = std::max(1u, src.Height >> level);
  const DXGI_FORMAT storage = to_dxgi_format(dst.Format);
  const bool front = display_format != D3DFMT_UNKNOWN;
  if (front ? dst.Format != D3DFMT_A8R8G8B8
            : (width != dst.Width || height != dst.Height || storage != src.Format))
    return D3DERR_INVALIDCALL;
  width = std::min(width, dst.Width);
  height = std::min(height, dst.Height);
  D3D11_BOX box{0, 0, 0, width, height, 1};
  ComPtr<IMTLD3D9Surface> converted;
  if (front && src.Format != storage) {
    // GetFrontBufferData always reads A8R8G8B8, even from a 10-bit display.
    ComPtr<IDirect3DSurface9> color;
    HRESULT hr = CreateRenderTarget(width, height, dst.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &color, nullptr);
    if (FAILED(hr))
      return hr;
    if (FAILED(hr = device_surface(color.Get(), false, &converted)))
      return hr;
    MTLD3D9Surface frame(this, source, display_format, D3DPOOL_DEFAULT, false, context_);
    const RECT extent{0, 0, LONG(width), LONG(height)};
    if (FAILED(hr = stretch_blit(&frame, box, converted.Get(), extent, false)))
      return hr;
    source = converted->texture();
  }
  ID3D11Texture2D *staging = blit_scratch(width, height, storage, D3D11_USAGE_STAGING);
  if (!staging)
    return D3DERR_DRIVERINTERNALERROR;
  context_->CopySubresourceRegion(staging, 0, 0, 0, 0, source, subresource, &box);
  D3D11_MAPPED_SUBRESOURCE mapped;
  if (FAILED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
    return D3DERR_DEVICELOST;
  // the level's lock also addresses cube faces and memory supplied by the application.
  D3DLOCKED_RECT locked;
  HRESULT hr = destination->LockRect(&locked, nullptr, 0);
  if (SUCCEEDED(hr)) {
    const UINT bytes = format_row_pitch(dst.Format, width);
    const UINT rows = format_height_blocks(dst.Format, height);
    const bool opaque = display_format == D3DFMT_X8R8G8B8 && dst.Format == D3DFMT_A8R8G8B8;
    for (UINT y = 0; y < rows; ++y) {
      auto *row = static_cast<BYTE *>(locked.pBits) + size_t(y) * locked.Pitch;
      memcpy(row, static_cast<const BYTE *>(mapped.pData) + size_t(y) * mapped.RowPitch, bytes);
      if (opaque)
        for (UINT x = 0; x < width; ++x)
          row[x * 4 + 3] = 0xff;
    }
    hr = destination->UnlockRect();
  }
  context_->Unmap(staging, 0);
  return hr;
}

HRESULT
MTLD3D9Device::CreateOffscreenPlainSurface(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool,
                                           IDirect3DSurface9 **surface, HANDLE *shared_handle) {
  if (!surface)
    return D3DERR_INVALIDCALL;
  *surface = nullptr;
  if (shared_handle && !extended_)
    return E_NOTIMPL;
  const bool user_memory = shared_handle && *shared_handle && pool == D3DPOOL_SYSTEMMEM;
  if (shared_handle && !user_memory)
    return D3DERR_INVALIDCALL;
  if (pool != D3DPOOL_SYSTEMMEM && pool != D3DPOOL_DEFAULT && pool != D3DPOOL_SCRATCH)
    return D3DERR_INVALIDCALL;
  if (!width || !height || !valid_block_size(format, width, height))
    return D3DERR_INVALIDCALL;
  // the adapter has no plain surface of these (CheckDeviceFormat), and only a scratch one goes without
  if (pool != D3DPOOL_SCRATCH && blocks_unknown(format))
    return D3DERR_INVALIDCALL;
  if (pool == D3DPOOL_DEFAULT) {
    if (HRESULT lost = lost_reason(); FAILED(lost))
      return lost;
  }
  // a packed YUV surface is only written by the CPU and read by StretchRect, so its bytes stay on the CPU
  if (pool != D3DPOOL_DEFAULT || packed_yuv(format)) {
    // the application supplies tightly packed storage. owned rows are DWORD-aligned.
    uint64_t pitch = format_row_pitch(format, width);
    if (!user_memory)
      pitch = (pitch + 3) & ~uint64_t(3);
    if (!pitch || pitch > INT_MAX || pitch * format_height_blocks(format, height) > SIZE_MAX)
      return D3DERR_INVALIDCALL;
    D3DSURFACE_DESC cpu{format, D3DRTYPE_SURFACE, 0, pool, D3DMULTISAMPLE_NONE, 0, width, height};
    try {
      *surface = new MTLD3D9Surface(this, cpu, UINT(pitch), user_memory ? *shared_handle : nullptr);
    } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
    }
    return S_OK;
  }
  DXGI_FORMAT dxgi_format = to_dxgi_format(format);
  if (dxgi_format == DXGI_FORMAT_UNKNOWN)
    return D3DERR_INVALIDCALL;

  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = dxgi_format;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (!block_size(format))
    desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
  ComPtr<ID3D11Texture2D> texture;
  HRESULT hr = d3d11_device_->CreateTexture2D(&desc, nullptr, &texture);
  if (FAILED(hr) && (desc.BindFlags & D3D11_BIND_RENDER_TARGET)) {
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    hr = d3d11_device_->CreateTexture2D(&desc, nullptr, &texture);
  }
  if (FAILED(hr)) {
    desc.BindFlags = 0;
    hr = d3d11_device_->CreateTexture2D(&desc, nullptr, &texture);
  }
  if (FAILED(hr))
    return D3DERR_INVALIDCALL;

  ComPtr<MTLD3D9Surface> result;
  result.Attach(new MTLD3D9Surface(this, texture, format, pool, true, context_, 0, false, nullptr, 0, nullptr, 0,
                                  false, true));
  *surface = result.Detach();
  return S_OK;
}


HRESULT
create_device(IDirect3D9 *direct3d, IDXGIFactory2 *factory, const Adapter9 &adapter, UINT adapter_ordinal,
              ComPtr<ID3D11Device> prepared, HWND window, DWORD behavior_flags,
              D3DPRESENT_PARAMETERS &present,
              IDirect3DDevice9 **device, bool extended) {
  if (!valid_swap_chain(present, extended))
    return D3DERR_INVALIDCALL;

  // D3D9's windowed defaults: D3DFMT_UNKNOWN is the desktop format, and a zero width or height is the window's client
  // area. Resolve both before the device validates the chain, as the test harness and ordinary games give these values.
  D3DPRESENT_PARAMETERS resolved = present;
  if (resolved.BackBufferFormat == D3DFMT_UNKNOWN)
    resolved.BackBufferFormat = D3DFMT_X8R8G8B8;
  // CreateDevice(NULL focus) / hDeviceWindow NULL still creates a device (Wine visual.c / d3d9ex.c test_desktop_window).
  // Bind presentation to a private popup of the requested back-buffer size when no usable HWND is given.
  HWND focus = window ? window : resolved.hDeviceWindow;
  bool owns_focus = false;
  if (!focus || !IsWindow(focus)) {
    if (!resolved.BackBufferWidth)
      resolved.BackBufferWidth = 640;
    if (!resolved.BackBufferHeight)
      resolved.BackBufferHeight = 480;
    static ATOM null_hwnd_class = 0;
    if (!null_hwnd_class) {
      WNDCLASSEXW wc{};
      wc.cbSize = sizeof(wc);
      wc.lpfnWndProc = DefWindowProcW;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = L"MullionD3D9NullFocus";
      null_hwnd_class = RegisterClassExW(&wc);
    }
    RECT client{0, 0, (LONG)resolved.BackBufferWidth, (LONG)resolved.BackBufferHeight};
    AdjustWindowRectEx(&client, WS_POPUP, FALSE, 0);
    focus = CreateWindowExW(0, L"MullionD3D9NullFocus", L"", WS_POPUP, 0, 0, client.right - client.left,
                            client.bottom - client.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!focus)
      return D3DERR_INVALIDCALL;
    owns_focus = true;
  }
  if ((!resolved.BackBufferWidth || !resolved.BackBufferHeight) && focus) {
    RECT client{};
    if (GetClientRect(resolved.hDeviceWindow ? resolved.hDeviceWindow : focus, &client)) {
      if (!resolved.BackBufferWidth)
        resolved.BackBufferWidth = (UINT)(client.right - client.left);
      if (!resolved.BackBufferHeight)
        resolved.BackBufferHeight = (UINT)(client.bottom - client.top);
    }
  }

  ComPtr<MTLD3D9Device> result;
  result.Attach(new MTLD3D9Device(direct3d, adapter, adapter_ordinal, focus,
                                  behavior_flags, resolved, extended));
  if (owns_focus)
    result->adopt_focus_window();
  HRESULT hr = result->init(factory, std::move(prepared));
  if (FAILED(hr)) {
    ERR("D3D9: create_device's device did not start: 0x", std::hex, hr);
    return hr;
  }
  report_chain(present, result->present_parameters());
#ifdef __i386__
  // CreateDevice leaves its caller's x87 unit in single precision, rounding to nearest with every exception masked
  // (Microsoft Learn, D3DCREATE_FPU_PRESERVE; Wine device.c test_fpu_setup)
  if (!(behavior_flags & D3DCREATE_FPU_PRESERVE)) {
    uint16_t control;
    __asm__ volatile("fnstcw %0" : "=m"(control));
    control = (control & ~0xf3f) | 0x3f;
    __asm__ volatile("fldcw %0" : : "m"(control));
  }
#endif
  *device = result.Detach();
  return S_OK;
}

HRESULT
MTLD3D9Device::SetCursorProperties(UINT hotspot_x, UINT hotspot_y, IDirect3DSurface9 *cursor_bitmap) {
  if (!cursor_bitmap)
    return D3DERR_INVALIDCALL;
  ComPtr<IMTLD3D9Surface> ours;
  if (FAILED(cursor_bitmap->QueryInterface(IID_IMTLD3D9Surface, reinterpret_cast<void **>(ours.GetAddressOf()))))
    return D3DERR_INVALIDCALL;
  D3DSURFACE_DESC desc{};
  if (FAILED(cursor_bitmap->GetDesc(&desc)) || !desc.Width || !desc.Height)
    return D3DERR_INVALIDCALL;
  // cursor dimensions must be powers of two (Wine's test_cursor; Microsoft Learn, SetCursorProperties)
  auto power_of_two = [](UINT value) { return value && !(value & (value - 1)); };
  if (!power_of_two(desc.Width) || !power_of_two(desc.Height))
    return D3DERR_INVALIDCALL;
  // Size limit follows IDirect3D9::GetAdapterDisplayMode (desktop on Metal), not the exclusive back-buffer
  // size from IDirect3DDevice9::GetDisplayMode (Wine device.c test_cursor uses GetAdapterDisplayMode).
  D3DDISPLAYMODE mode{};
  if (FAILED(direct3d_->GetAdapterDisplayMode(adapter_ordinal_, &mode)) || desc.Width > mode.Width ||
      desc.Height > mode.Height)
    return D3DERR_INVALIDCALL;

  HCURSOR built = nullptr;
  D3DLOCKED_RECT locked{};
  if (SUCCEEDED(cursor_bitmap->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = (LONG)desc.Width;
    bi.bV5Height = -(LONG)desc.Height;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    ICONINFO info{};
    info.fIcon = FALSE;
    info.xHotspot = hotspot_x;
    info.yHotspot = hotspot_y;
    void *dib_bits = nullptr;
    info.hbmColor = CreateDIBSection(nullptr, reinterpret_cast<BITMAPINFO *>(&bi), DIB_RGB_COLORS, &dib_bits, nullptr, 0);
    if (info.hbmColor && dib_bits) {
      const UINT pitch = ((desc.Width * 32 + 31) / 32) * 4;
      for (UINT row = 0; row < desc.Height; row++) {
        memcpy(static_cast<char *>(dib_bits) + (size_t)row * pitch,
               static_cast<const char *>(locked.pBits) + (size_t)row * locked.Pitch,
               std::min<size_t>(pitch, (size_t)desc.Width * 4));
      }
      info.hbmMask = CreateBitmap((int)desc.Width, (int)desc.Height, 1, 1, nullptr);
      built = CreateIconIndirect(&info);
      if (info.hbmMask)
        DeleteObject(info.hbmMask);
    }
    if (info.hbmColor)
      DeleteObject(info.hbmColor);
    cursor_bitmap->UnlockRect();
  }
  // Host cursor creation is best-effort under Wine; D3D9 still accepts the properties (Wine device.c test_cursor).
  if (cursor_handle_) {
    DestroyCursor(cursor_handle_);
    cursor_handle_ = nullptr;
  }
  cursor_handle_ = built;
  cursor_set_ = true;
  cursor_hotspot_x_ = hotspot_x;
  cursor_hotspot_y_ = hotspot_y;
  if (cursor_visible_ && cursor_handle_)
    SetCursor(cursor_handle_);
  return S_OK;
}

void
MTLD3D9Device::SetCursorPosition(int x, int y, DWORD) {
  cursor_x_ = x;
  cursor_y_ = y;
  SetCursorPos(x, y);
}

WINBOOL
MTLD3D9Device::ShowCursor(WINBOOL show) {
  const WINBOOL previous = cursor_visible_ ? TRUE : FALSE;
  // without a surface SetCursorProperties accepted, the cursor stays hidden (Wine's test_cursor)
  if (cursor_set_) {
    cursor_visible_ = show != FALSE;
    SetCursor(cursor_visible_ ? cursor_handle_ : nullptr);
  }
  return previous;
}

} // namespace mullion::d3d9
