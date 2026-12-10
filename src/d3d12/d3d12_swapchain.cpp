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

#include "mullion_window.hpp"
#include "d3d12_device.hpp"
#include "dxgi_interfaces.h"
#include "dxgi_object.hpp"
#include "dxgi_output.hpp"
#include "mullion_hud_state.hpp"
#include "mullion_presenter.hpp"
#include "mullion_pacing.hpp"
#include "mullion_scaler.hpp"
#include "mullion_format.hpp"
#include "dxgi_swapchain_settings.hpp"
#include "mullion_info.hpp"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "wsi_window.hpp"
#include "util_cpu_fence.hpp"
#include "util_hotpatch.h"
#include "config/config.hpp"
#include "util_env.hpp"
#include <bit>
#include <cfloat>
#include <limits>

/**
Ref: https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-setmaximumframelatency
This value is 1 by default.
*/
constexpr size_t kSwapchainLatency = 1;
/**
Ref: https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgidevice1-setmaximumframelatency
a swap chain without the waitable object: Present blocks while this many frames are queued (the default of
IDXGIDevice1, which a D3D12 device has none of to change it with)
*/
constexpr size_t kPresentLatency = 3;

/**
TODO: some implementations can be shared with d3d11 swapchain
*/

namespace mullion {

WMTColorSpace
ConvertColorSpace(DXGI_COLOR_SPACE_TYPE color_space, bool hdr) {
  switch (color_space) {
  case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    return WMTColorSpaceSRGB;
  case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
    return hdr ? WMTColorSpaceHDR_scRGB : WMTColorSpaceSRGBLinear;
  case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
    return WMTColorSpaceHDR_PQ;
  case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
    return WMTColorSpaceBT2020;
  default:
    return WMTColorSpaceInvalid;
  }
}

/**
 FIXME: duplicated implementation in dxgi_output.cpp
*/
uint32_t
GetMonitorFormatBpp(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    return 32;

  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return 64;

  default:
    Logger::warn(str::format("GetMonitorFormatBpp: Unknown format: ", Format));
    return 32;
  }
}

class ModeSetGuard {
  std::atomic_flag in_progress_;
public:
  class ModeSetInProgress {
    ModeSetGuard &guard_;
    bool protected_;

  public:
    ModeSetInProgress(ModeSetGuard &guard) : guard_(guard) {
      protected_ = guard_.in_progress_.test_and_set();
    }
    ~ModeSetInProgress() {
      if (!protected_) {
        guard_.in_progress_.clear();
      }
    }
    operator bool() {
      return protected_;
    }
  };
};

class MTLD3D12SwapChain final : public MTLDXGISubObject<IMTLDXGISwapChain, MTLD3D12Device> {

  Com<IDXGIFactory1> factory_;
  Com<MTLD3D12CommandQueue> queue_;
  HWND hWnd;
  HMONITOR monitor_;
  Com<IDXGIOutput1> target_;
  wsi::MullionWindowState window_state_;
  ULONG presentation_count_ = 0;
  uint64_t dump_id_ = 0;
  // the back buffer the next Present shows
  UINT current_buffer_ = 0;
  DXGI_SWAP_CHAIN_DESC1 desc_;
  trace::Presents presents_;
  SwapChainSettings settings_;
  D3D12_RESOURCE_DESC backbuffer_desc_;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc_;
  HANDLE present_semaphore_;
  // Presents that went ahead without a frame's count (PresentFrame)
  uint32_t latency_owed_ = 0;
  std::unique_ptr<CpuFence> frame_latency_fence_;
  WMT::Object native_view_;
  WindowFollower follower_;
  WMT::MetalLayer layer_weak_;
  Rc<Presenter> presenter;
  uint32_t frame_latency;
  DXGI_COLOR_SPACE_TYPE colorspace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  float scale_factor = 1.0;
  // MetalFX spatial upscaling (d3d12.metalSpatialUpscale, or d3d11's when d3d12 has none): the shown buffer goes
  // through `metalfx_scaler_` into `upscaled_`, scale_factor times its size
  bool metalfx_ = false;
  Rc<SpatialScaler> metalfx_scaler_;
  WMT::Reference<WMT::Texture> upscaled_;
  HUDState hud;
  double init_refresh_rate_ = DBL_MAX;
  // the refresh rate of the screen the window is on, found at the first present after the buffers are made (a mode
  // change comes with ResizeBuffers); below 0 until then
  double screen_refresh_rate_ = -1;
  double paced_[2]{};
  int preferred_max_frame_rate = 0;
  ModeSetGuard modeset_guard_;
  mullion::mutex mutex_;

  D3D12SwapChainBufferRefs buffer_refs_{this};
  std::vector<Com<MTLD3D12Resource, false>> backbuffers_;
  struct PresentQueue {
    Com<ID3D12CommandQueue> queue;
    Com<ID3D12Fence> ready;
  };
  std::vector<PresentQueue> present_queues_;
  Com<MTLD3D12CommandQueue> presentation_queue_;
  Com<ID3D12Fence> present_finished_;
  UINT64 presentation_sequence_ = 0;
  Com<IUnknown> window_reservation_;
  Com<IUnknown> window_hook_;

  bool
  LayerSupportEDR() {
    WMTEDRValue edr_value;
    MetalLayer_getEDRValue(layer_weak_, &edr_value);
    return edr_value.maximum_potential_edr_color_component_value > 1.0f;
  };

  InternalCommandLibrary lib;

public:
  MTLD3D12SwapChain(
      IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, MTLD3D12CommandQueue *pQueue, HWND hWnd,
      const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc
  ) :
      MTLDXGISubObject(pDevice),
      factory_(pFactory),
      queue_(pQueue),
      hWnd(hWnd),
      monitor_(wsi::getWindowMonitor(hWnd)),
      desc_(*pDesc),
      hud(WMT::DeveloperHUDProperties::instance()),
      lib(pDevice->GetMTLDevice()) {

    if (!dump_frames.empty()) {
      static std::atomic_uint64_t next_id = 0;
      dump_id_ = ++next_id;
    }

    // frames can go to the window through GDI instead, as they do when a window gets no Metal view: slower, and
    // readable from the window. a composition swap chain has no window: its frames stay in its buffers
    if (hWnd && !Config::getInstance().getOption<bool>("dxgi.presentThroughGDI", false))
      native_view_ = WMT::CreateMetalViewFromHWND((intptr_t)hWnd, follower_.placement(hWnd), pDevice->GetMTLDevice(), layer_weak_);
    if (hWnd)
      follower_.follow(hWnd, native_view_, true);

    if (hWnd && !native_view_) {
      WARN("No Metal view for this window; presenting through GDI (slower).");
    }

    // MetalSharp sets the d3d11 options, which then apply here too
    auto &config = Config::getInstance();
    // a composition swap chain shows nothing to upscale
    if (hWnd && (env::getEnvVar("MULLION_METALFX_SPATIAL_SWAPCHAIN") == "1" ||
                 config.getOption<bool>(
                     "d3d12.metalSpatialUpscale", config.getOption<bool>("d3d11.metalSpatialUpscale", false)
                 ))) {
      if (pDevice->GetMTLDevice().supportsFXSpatialScaler()) {
        metalfx_ = true;
        scale_factor = std::max(
            config.getOption<float>(
                "d3d12.metalSpatialUpscaleFactor", config.getOption<float>("d3d11.metalSpatialUpscaleFactor", 2)
            ),
            1.0f
        );
      } else {
        WARN("MetalFX spatial scaler is not supported on this device");
      }
    }

    presenter =
        Rc(new Presenter(pDevice->GetMTLDevice(), layer_weak_, lib, scale_factor, desc_.SampleDesc.Count, hWnd));

    // the application waits on the semaphore where the swap chain has the waitable object, Present does otherwise. a
    // Present that goes ahead without a count still gives one back when its frame is done: no count may be lost to
    // the semaphore's most (PresentFrame takes it back)
    bool waitable = desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    frame_latency = waitable ? kSwapchainLatency : kPresentLatency;
    present_semaphore_ =
        CreateSemaphore(nullptr, frame_latency, waitable ? DXGI_MAX_SWAP_CHAIN_BUFFERS : LONG_MAX, nullptr);

    if (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
      frame_latency_fence_ = std::make_unique<CpuFence>();
    }

    if (desc_.Width == 0 || desc_.Height == 0) {
      wsi::getWindowSize(hWnd, &desc_.Width, &desc_.Height);
    }

    fullscreen_desc_ = pFullscreenDesc ? *pFullscreenDesc : DXGI_SWAP_CHAIN_FULLSCREEN_DESC{};
    fullscreen_desc_.Windowed = TRUE;

    preferred_max_frame_rate = Config::getInstance().getOption<int>("d3d12.preferredMaxFrameRate", 0);
    wsi::WsiMode current_mode;
    if (wsi::getCurrentDisplayMode(monitor_, &current_mode) && current_mode.refreshRate.denominator != 0 &&
        current_mode.refreshRate.numerator != 0) {
      init_refresh_rate_ = (double)current_mode.refreshRate.numerator / (double)current_mode.refreshRate.denominator;
    }

    hud.initialize(GetVersionDescriptionText(12, device_->GetFeatureLevel()));

    backbuffer_desc_ = D3D12_RESOURCE_DESC{
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
        .Width = desc_.Width,
        .Height = desc_.Height,
        // a stereo buffer holds the left eye in slice 0, the right one in slice 1
        .DepthOrArraySize = UINT16(desc_.Stereo ? 2 : 1),
        .MipLevels = 1,
        .Format = desc_.Format,
        .SampleDesc =
            {
                .Count = 1,
                .Quality = 0,
            },
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    if (desc_.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS)
      backbuffer_desc_.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  }

  ~MTLD3D12SwapChain() {
    if (!fullscreen_desc_.Windowed)
      static_cast<MTLDXGIOutput *>(target_.ptr())->SetFullscreen(false);
    WMT::ReleaseMetalView(native_view_);
    native_view_ = {};
    if (diag::profile)
      diag::LatencyClosed(present_semaphore_);
    CloseHandle(present_semaphore_);
  };

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) || riid == __uuidof(IDXGISwapChain4) ||
        riid == __uuidof(IMTLDXGISwapChain)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDXGISwapChain1), riid)) {
      WARN("DXGISwapChain: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  HRESULT STDMETHODCALLTYPE
  SetWindowReservation(IUnknown *reservation) final {
    if (!reservation || window_reservation_)
      return DXGI_ERROR_INVALID_CALL;
    window_reservation_ = reservation;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  SetWindowHook(IUnknown *hook) final {
    if (!hook || window_hook_)
      return DXGI_ERROR_INVALID_CALL;
    window_hook_ = hook;
    return S_OK;
  }

  BOOL STDMETHODCALLTYPE
  TryAddRef() final {
    auto count = this->m_refCount.load();
    while (count) {
      if (this->m_refCount.compare_exchange_weak(count, count + 1))
        return TRUE;
    }
    return FALSE;
  }

  ULONG STDMETHODCALLTYPE
  Release() final {
    auto count = --this->m_refCount;
    if (!count) {
      // Remove the registry entry while the object is still alive. A callback holding the registry lock
      // can acquire only a nonzero public count; deletion waits until that lock has been released.
      window_hook_ = nullptr;
      this->ReleasePrivate();
    }
    return count;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetParent(REFIID riid, void **parent) final {
    return factory_->QueryInterface(riid, parent);
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  Present(UINT sync_interval, UINT flags) final {
    return PresentFrame(sync_interval, flags, nullptr);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetBuffer(UINT Buffer, REFIID riid, void **ppSurface) final {
    if (Buffer >= backbuffers_.size())
      return DXGI_ERROR_NOT_FOUND;
    return backbuffers_[Buffer]->QueryInterface(riid, ppSurface);
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget) final {
    if (!hWnd)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (!Fullscreen && pTarget)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    ModeSetGuard::ModeSetInProgress modeset_inprogress(modeset_guard_);
    if (modeset_inprogress)
      return !!Fullscreen == !fullscreen_desc_.Windowed ? S_OK : DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;
    Com<IDXGIOutput1> target;

    if (pTarget) {
      DXGI_OUTPUT_DESC desc;

      if (HRESULT hr = pTarget->QueryInterface(IID_PPV_ARGS(&target)); FAILED(hr))
        return hr;
      if (HRESULT hr = target->GetDesc(&desc); FAILED(hr))
        return hr;

      if (!fullscreen_desc_.Windowed && Fullscreen && monitor_ != desc.Monitor) {
        HRESULT hr = LeaveFullscreenMode();
        if (FAILED(hr))
          return hr;
      }
    }

    if (fullscreen_desc_.Windowed && Fullscreen)
      return EnterFullscreenMode(target.ptr());
    else if (!fullscreen_desc_.Windowed && !Fullscreen)
      return LeaveFullscreenMode();

    if (target && !fullscreen_desc_.Windowed)
      target_ = std::move(target);
    return S_OK;
  };

  HRESULT
  EnterFullscreenMode(IDXGIOutput1 *pTarget) {
    Com<IDXGIOutput1> output = pTarget;

    if (!wsi::isWindow(hWnd))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    if (output == nullptr) {
      if (FAILED(GetOutputFromMonitor(wsi::getWindowMonitor(hWnd), &output))) {
        ERR("DXGI: EnterFullscreenMode: Cannot query containing output");
        return E_FAIL;
      }
    }

    if (!GetWindowRect(hWnd, &window_state_.rect))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    DXGI_OUTPUT_DESC desc;
    if (HRESULT hr = output->GetDesc(&desc); FAILED(hr))
      return hr;

    DXGI_MODE_DESC1 preferred_display_mode = {
        desc_.Width,
        desc_.Height,
        fullscreen_desc_.RefreshRate,
        desc_.Format,
        fullscreen_desc_.ScanlineOrdering,
        fullscreen_desc_.Scaling
    };
    bool modeSwitch = (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) != 0u;
    if (modeSwitch && FAILED(ChangeDisplayMode(output.ptr(), &preferred_display_mode))) {
      ERR("DXGI: EnterFullscreenMode: Failed to change display mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    if (!wsi::enterFullscreenMode(desc.Monitor, hWnd, &window_state_, modeSwitch)) {
      if (modeSwitch && FAILED(RestoreDisplayMode(desc.Monitor)))
        ERR("DXGI: EnterFullscreenMode: Failed to restore display mode");
      ERR("DXGI: EnterFullscreenMode: Failed to enter fullscreen mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    std::lock_guard<mullion::mutex> lock(mutex_);
    fullscreen_desc_.Windowed = FALSE;
    static_cast<MTLDXGIOutput *>(output.ptr())->SetFullscreen(true);
    monitor_ = desc.Monitor;
    target_ = std::move(output);
    return S_OK;
  }

  HRESULT
  LeaveFullscreenMode() {
    if (HRESULT hr = RestoreDisplayMode(monitor_); FAILED(hr)) {
      WARN("DXGI: LeaveFullscreenMode: Failed to restore display mode");
      return hr;
    }

    if (wsi::isWindow(hWnd) && !wsi::leaveFullscreenMode(hWnd, &window_state_, true)) {
      ERR("DXGI: LeaveFullscreenMode: Failed to exit fullscreen mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    auto monitor = wsi::getWindowMonitor(hWnd);
    std::lock_guard<mullion::mutex> lock(mutex_);
    fullscreen_desc_.Windowed = TRUE;
    static_cast<MTLDXGIOutput *>(target_.ptr())->SetFullscreen(false);
    target_ = nullptr;
    monitor_ = monitor;
    presenter->changeGammaRamp(nullptr);

    return S_OK;
  }

  HRESULT
  ChangeDisplayMode(IDXGIOutput1 *pOutput, DXGI_MODE_DESC1 *pDisplayMode) {
    if (!pOutput)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    // Find a mode that the output supports

    DXGI_MODE_DESC1 preferred_mode = *pDisplayMode;
    DXGI_MODE_DESC1 selected_mode = {};

    if (preferred_mode.Format == DXGI_FORMAT_UNKNOWN)
      preferred_mode.Format = desc_.Format;

    HRESULT hr = pOutput->FindClosestMatchingMode1(&preferred_mode, &selected_mode, nullptr);

    if (FAILED(hr)) {
      ERR("DXGI: Failed to query closest mode:"
          "\n"
          "  Format: ",
          preferred_mode.Format,
          "\n"
          "  Mode:   ",
          preferred_mode.Width, "x", preferred_mode.Height, "@",
          preferred_mode.RefreshRate.Numerator / std::max(preferred_mode.RefreshRate.Denominator, 1u));
      return hr;
    }

    if (!selected_mode.RefreshRate.Denominator)
      selected_mode.RefreshRate.Denominator = 1;

    DXGI_OUTPUT_DESC output_desc;
    if (HRESULT hr = pOutput->GetDesc(&output_desc); FAILED(hr))
      return hr;
    wsi::WsiMode wsi_mode{
        selected_mode.Width,
        selected_mode.Height,
        {selected_mode.RefreshRate.Numerator, selected_mode.RefreshRate.Denominator},
        GetMonitorFormatBpp(selected_mode.Format),
        selected_mode.ScanlineOrdering == DXGI_MODE_SCANLINE_ORDER_UPPER_FIELD_FIRST ||
            selected_mode.ScanlineOrdering == DXGI_MODE_SCANLINE_ORDER_LOWER_FIELD_FIRST
    };
    if (!wsi::setWindowMode(output_desc.Monitor, hWnd, wsi_mode))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    *pDisplayMode = selected_mode;
    init_refresh_rate_ = double(selected_mode.RefreshRate.Numerator) / double(selected_mode.RefreshRate.Denominator);
    return S_OK;
  }

  HRESULT
  RestoreDisplayMode(HMONITOR hMonitor) {
    if (!hMonitor)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    if (!wsi::restoreDisplayMode(hMonitor))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    init_refresh_rate_ = DBL_MAX;
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget) final {
    HRESULT hr = S_OK;

    if (pFullscreen != nullptr)
      *pFullscreen = !fullscreen_desc_.Windowed;

    if (ppTarget != nullptr)
      *ppTarget = target_.ref();

    return hr;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetDesc(DXGI_SWAP_CHAIN_DESC *pDesc) final {
    if (!pDesc)
      return FAIL(E_INVALIDARG);

    pDesc->BufferDesc.Width = desc_.Width;
    pDesc->BufferDesc.Height = desc_.Height;
    pDesc->BufferDesc.RefreshRate = fullscreen_desc_.RefreshRate;
    pDesc->BufferDesc.Format = desc_.Format;
    pDesc->BufferDesc.ScanlineOrdering = fullscreen_desc_.ScanlineOrdering;
    pDesc->BufferDesc.Scaling = fullscreen_desc_.Scaling;
    pDesc->SampleDesc = desc_.SampleDesc;
    pDesc->BufferUsage = desc_.BufferUsage;
    pDesc->BufferCount = desc_.BufferCount;
    pDesc->OutputWindow = hWnd;
    pDesc->Windowed = fullscreen_desc_.Windowed;
    pDesc->SwapEffect = desc_.SwapEffect;
    pDesc->Flags = desc_.Flags;
    return S_OK;
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT flags) final {
    return Resize(BufferCount, Width, Height, Format, flags, nullptr, nullptr);
  }

  HRESULT
  Resize(
      UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT flags, const UINT *pCreationNodeMask,
      IUnknown *const *ppPresentQueue
  ) {
    // held buffers cannot be retired (IDXGISwapChain::ResizeBuffers, Remarks).
    {
      std::lock_guard<mullion::mutex> lock(buffer_refs_.mutex);
      if (buffer_refs_.referenced_buffers)
        return FAIL(DXGI_ERROR_INVALID_CALL);
    }
    // a composition swap chain has no window to take a size of 0 from
    if (!hWnd && (!Width || !Height))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    // the new buffers first: the swap chain stays as it is when they cannot be made. 0 and DXGI_FORMAT_UNKNOWN keep
    // what there is (the window's size for a size of 0), and the flags are the swap chain's from now on, except that
    // tearing is allowed for a swap chain's whole life (IDXGISwapChain::ResizeBuffers)
    auto desc = desc_;
    if (hWnd)
      wsi::getWindowSize(hWnd, &desc.Width, &desc.Height);
    if (Width)
      desc.Width = Width;
    if (Height)
      desc.Height = Height;
    if (Format != DXGI_FORMAT_UNKNOWN)
      desc.Format = Format;
    if (BufferCount)
      desc.BufferCount = BufferCount;
    if (desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
      return E_INVALIDARG;
    if (!IsFlipSwapChainFormat(desc.Format))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (desc.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS)
      return FAIL(E_INVALIDARG);
    if (desc.BufferCount < 2)
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if ((flags ^ desc_.Flags) &
        (DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    desc.Flags = flags;
    auto backbuffer_desc = backbuffer_desc_;
    backbuffer_desc.Width = std::max(desc.Width, 1u);
    backbuffer_desc.Height = std::max(desc.Height, 1u);
    backbuffer_desc.Format = desc.Format;
    decltype(backbuffers_) backbuffers;
    std::vector<PresentQueue> present_queues(ppPresentQueue || presentation_queue_ ? desc.BufferCount : 0);
    D3D12_HEAP_PROPERTIES heap_props = device_->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_DEFAULT);
    for (UINT i = 0; i < present_queues.size(); i++) {
      auto &present = present_queues[i];
      Com<ID3D12Device> device;
      UINT mask = pCreationNodeMask && pCreationNodeMask[i] ? pCreationNodeMask[i] : 1;
      auto object = ppPresentQueue ? ppPresentQueue[i] : static_cast<IUnknown *>(queue_.ptr());
      if (!std::has_single_bit(mask) || UINT(std::bit_width(mask)) > device_->GetNodeCount() || !object ||
          FAILED(object->QueryInterface(IID_PPV_ARGS(&present.queue))) ||
          FAILED(present.queue->GetDevice(IID_PPV_ARGS(&device))) || device.ptr() != device_)
        return DXGI_ERROR_INVALID_CALL;
      auto queue_desc = present.queue->GetDesc();
      if (queue_desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || (queue_desc.NodeMask ? queue_desc.NodeMask : 1) != mask)
        return DXGI_ERROR_INVALID_CALL;
      if (HRESULT hr = CreateFence(device_, 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&present.ready)); FAILED(hr))
        return hr;
    }
    for (unsigned i = 0; i < desc.BufferCount; i++) {
      if (pCreationNodeMask) {
        heap_props.CreationNodeMask = pCreationNodeMask[i] ? pCreationNodeMask[i] : 1;
        heap_props.VisibleNodeMask =
            std::numeric_limits<UINT>::max() >> (std::numeric_limits<UINT>::digits - device_->GetNodeCount());
      }
      Com<ID3D12Resource> backbuffer;
      if (HRESULT hr = mullion::CreateCommittedTexture(
              device_, &heap_props, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES, &backbuffer_desc,
              D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&backbuffer), &buffer_refs_
          );
          FAILED(hr))
        return hr;
      backbuffers.push_back(reinterpret_cast<MTLD3D12Resource *>(backbuffer.ptr()));
    }
    if (ppPresentQueue && !presentation_queue_) {
      Com<ID3D12CommandQueue> queue;
      Com<ID3D12Fence> finished;
      D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
      if (HRESULT hr = CreateCommandQueue(device_, &queue_desc, IID_PPV_ARGS(&queue)); FAILED(hr))
        return hr;
      if (HRESULT hr = CreateFence(device_, 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&finished)); FAILED(hr))
        return hr;
      presentation_queue_ = static_cast<MTLD3D12CommandQueue *>(queue.ptr());
      present_finished_ = std::move(finished);
    }
    Rc<SpatialScaler> scaler;
    WMT::Reference<WMT::Texture> upscaled;
    if (metalfx_) {
      // the display's (or the window's) resolution; the factor where the layer has no size yet
      uint32_t width = uint32_t(backbuffer_desc.Width * scale_factor), height = uint32_t(backbuffer_desc.Height * scale_factor);
      presenter->upscaleOutputSize(uint32_t(backbuffer_desc.Width), backbuffer_desc.Height, width, height);
      MakeUpscaler(backbuffers[0]->texture->pixelFormat(), backbuffer_desc, width, height, scaler, upscaled);
    }

    desc_ = desc;
    backbuffer_desc_ = backbuffer_desc;
    backbuffers_ = std::move(backbuffers);
    present_queues_ = std::move(present_queues);
    metalfx_scaler_ = std::move(scaler);
    upscaled_ = std::move(upscaled);
    // the first of the new buffers is the next to be presented
    current_buffer_ = 0;
    settings_.Resized();
    screen_refresh_rate_ = -1;
    ApplyLayerProps();
    return S_OK;
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  ResizeTarget(const DXGI_MODE_DESC *pDesc) final {
    if (!pDesc)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    if (!wsi::isWindow(hWnd))
      return FAIL(DXGI_ERROR_INVALID_CALL);

    ModeSetGuard::ModeSetInProgress modeset_inprogress(modeset_guard_);
    if (modeset_inprogress)
      return DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;

    // Promote display mode
    DXGI_MODE_DESC1 newDisplayMode = {};
    newDisplayMode.Width = pDesc->Width;
    newDisplayMode.Height = pDesc->Height;
    newDisplayMode.RefreshRate = pDesc->RefreshRate;
    newDisplayMode.Format = pDesc->Format;
    newDisplayMode.ScanlineOrdering = pDesc->ScanlineOrdering;
    newDisplayMode.Scaling = pDesc->Scaling;

    if (fullscreen_desc_.Windowed) {
      if (!wsi::resizeWindow(hWnd, &window_state_, newDisplayMode.Width, newDisplayMode.Height))
        return FAIL(DXGI_ERROR_INVALID_CALL);
    } else {
      RECT bounds{}, rect{};
      if (!wsi::getDesktopCoordinates(monitor_, &bounds) || !GetWindowRect(hWnd, &rect))
        return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
      auto state = window_state_;
      if (rect.right - rect.left != bounds.right - bounds.left ||
          rect.bottom - rect.top != bounds.bottom - bounds.top) {
        state.rect = rect;
        state.style = GetWindowLongW(hWnd, GWL_STYLE);
        state.exstyle = GetWindowLongW(hWnd, GWL_EXSTYLE);
      }
      if (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH)
        if (HRESULT hr = ChangeDisplayMode(target_.ptr(), &newDisplayMode); FAILED(hr))
          return hr;
      if (!wsi::updateFullscreenWindow(monitor_, hWnd, &state, false))
        return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
      window_state_ = state;
    }
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (pDesc->RefreshRate.Numerator != 0)
      fullscreen_desc_.RefreshRate = pDesc->RefreshRate;
    fullscreen_desc_.ScanlineOrdering = pDesc->ScanlineOrdering;
    fullscreen_desc_.Scaling = pDesc->Scaling;
    return S_OK;
  };

  // the MetalFX scaler of buffers of `desc` and `format` to `width` x `height`, and the texture it upscales into;
  // neither where MetalFX makes no scaler of them
  void
  MakeUpscaler(
      WMTPixelFormat format, const D3D12_RESOURCE_DESC &desc, uint32_t width, uint32_t height,
      Rc<SpatialScaler> &scaler, WMT::Reference<WMT::Texture> &upscaled
  ) {
    WMTTextureInfo info{};
    info.pixel_format = format;
    info.width = width;
    info.height = height;
    info.depth = 1;
    info.array_length = 1;
    info.type = WMTTextureType2D;
    info.mipmap_level_count = 1;
    info.sample_count = 1;
    info.usage = WMTTextureUsage(WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite | WMTTextureUsageRenderTarget);
    info.options = WMTResourceOptions(WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked);
    upscaled = device_->GetMTLDevice().newTexture(info);
    WMTFXSpatialScalerInfo scaler_info{
        .color_format = format,
        .output_format = format,
        .input_width = uint32_t(desc.Width),
        .input_height = desc.Height,
        .output_width = width,
        .output_height = height,
    };
    scaler = upscaled ? new SpatialScaler(device_->GetMTLDevice(), scaler_info, device_->UsesMetal4()) : nullptr;
    if (!upscaled || !scaler->scaler()) {
      WARN("MetalFX: no spatial scaler for ", desc.Width, "x", desc.Height, " to ", width, "x", height,
           "; presenting without it");
      scaler = nullptr;
      upscaled = {};
      return;
    }
    Logger::info(str::format(
        "MetalFX: spatial upscaling ", desc.Width, "x", desc.Height, " to ", width, "x", height,
        device_->UsesMetal4() ? " (Metal 4)" : ""
    ));
  }

  // the layer's size on screen changes after the buffers do: a window going fullscreen is resized by macOS after
  // ResizeBuffers, which saw the window's earlier size (Elden Ring's scaler was made for 2400x1350 on a 1920x1080
  // display, and kept). the scaler follows the layer, so the frame is upscaled to what it is shown at
  // a sync interval's duration of the display mode's refreshes, as the screen shows it (PaceToScreen)
  double
  PacedDuration(double duration) {
    if (screen_refresh_rate_ < 0)
      screen_refresh_rate_ = Presenter::screenRefreshRate(wsi::getWindowMonitor(hWnd) == wsi::getDefaultMonitor());
    double paced = PaceToScreen(duration, screen_refresh_rate_);
    if (paced != duration && (paced_[0] != duration || paced_[1] != screen_refresh_rate_)) {
      paced_[0] = duration;
      paced_[1] = screen_refresh_rate_;
      Logger::info(str::format(
          "Present: a frame of ", 1 / duration, " Hz on a ", screen_refresh_rate_, " Hz screen is shown for ",
          paced * screen_refresh_rate_, " of its refreshes"
      ));
    }
    return paced;
  }

  void
  FollowLayerSize() {
    if (!metalfx_scaler_ || backbuffers_.empty())
      return;
    uint32_t width = upscaled_.width(), height = upscaled_.height();
    if (!presenter->upscaleOutputSize(uint32_t(backbuffer_desc_.Width), backbuffer_desc_.Height, width, height) ||
        (width == upscaled_.width() && height == upscaled_.height()))
      return;
    Rc<SpatialScaler> scaler;
    WMT::Reference<WMT::Texture> upscaled;
    MakeUpscaler(backbuffers_[0]->texture->pixelFormat(), backbuffer_desc_, width, height, scaler, upscaled);
    if (!scaler)
      return;
    // the frames already queued hold the scaler and texture they were given (MTLD3D12CommandQueue::Commit)
    metalfx_scaler_ = std::move(scaler);
    upscaled_ = std::move(upscaled);
    ApplyLayerProps();
  }

  void
  ApplyLayerProps() {
    settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter);
    auto target_color_space = ConvertColorSpace(
        desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : colorspace_,
        LayerSupportEDR()
    );
    // the target scaled as MetalFX scales the buffer: a window the picture keeps its size in has its own size
    double width = settings_.target_width * (upscaled_ ? double(upscaled_.width()) / desc_.Width : scale_factor),
           height = settings_.target_height * (upscaled_ ? double(upscaled_.height()) / desc_.Height : scale_factor);
    if (presenter->changeLayerProperties(desc_.Format, target_color_space, width, height, desc_.SampleDesc.Count)) {
      // TODO(d3d12): flush command queue
    }
  };

  HRESULT GetOutputFromMonitor(
          HMONITOR                  Monitor,
          IDXGIOutput1**            ppOutput) {
    if (!ppOutput)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    Com<IDXGIAdapter> adapter;
    Com<IDXGIOutput> output;

    if (FAILED(device_->GetAdapter(IID_PPV_ARGS(&adapter))))
      return FAIL(E_FAIL);

    for (uint32_t i = 0; SUCCEEDED(adapter->EnumOutputs(i, &output)); i++) {
      DXGI_OUTPUT_DESC outputDesc;
      output->GetDesc(&outputDesc);
      
      if (outputDesc.Monitor == Monitor)
        return output->QueryInterface(IID_PPV_ARGS(ppOutput));
      
      output = nullptr;
    }
    
    return DXGI_ERROR_NOT_FOUND;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetContainingOutput(IDXGIOutput **ppOutput) final {
    InitReturnPtr(ppOutput);
    
    if (!wsi::isWindow(hWnd))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    
    Com<IDXGIOutput1> output;

    if (target_ == nullptr) {
      HRESULT hr = GetOutputFromMonitor(wsi::getWindowMonitor(hWnd), &output);

      if (FAILED(hr))
        return hr;
    } else {
      output = target_;
    }

    *ppOutput = output.ref();
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) final {
    if (!stats)
      return E_INVALIDARG;
    wsi::WsiMode mode;
    if (!wsi::getCurrentDisplayMode(monitor_, &mode) || !mode.refreshRate.numerator || !mode.refreshRate.denominator)
      return DXGI_ERROR_FRAME_STATISTICS_DISJOINT;
    return presenter->frameStatistics(stats, double(mode.refreshRate.numerator) / mode.refreshRate.denominator);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetLastPresentCount(UINT *last_present_count) final {
    if (last_present_count == NULL) {
      return FAIL(E_POINTER);
    }
    *last_present_count = presentation_count_;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc) final {
    if (pDesc == NULL) {
      return FAIL(E_POINTER);
    }
    *pDesc = desc_;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc) final {
    if (pDesc == NULL) {
      return FAIL(E_POINTER);
    }
    *pDesc = fullscreen_desc_;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetHwnd(HWND *pHwnd) final {
    if (pHwnd == NULL) {
      return FAIL(E_POINTER);
    }
    // NULL and DXGI_ERROR_INVALID_CALL for a swap chain with no window (IDXGISwapChain1::GetHwnd)
    *pHwnd = hWnd;
    return hWnd ? S_OK : FAIL(DXGI_ERROR_INVALID_CALL);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetCoreWindow(REFIID refiid, void **ppUnk) final {
    ERR("Not implemented");
    return E_NOTIMPL;
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) final {
    return PresentFrame(SyncInterval, PresentFlags, pPresentParameters);
  }

  // Present and Present1 share PresentFrame, as CreateSwapChain and CreateSwapChainForHwnd share a function
  // (dxgi_factory.cpp, CreateSwapChainForWindow): on ARM64EC a call from Present to Present1 enters Present1's patchable
  // x64 entry, so the Present hooks of overlays and of Streamline's Frame Generation ran twice for each frame
  HRESULT
  PresentFrame(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) {
    trace::PresentTrace traced(presents_, this, SyncInterval, PresentFlags);
    // TEST validates the interval too (IDXGISwapChain::Present, SyncInterval: 0 through 4).
    if (SyncInterval > 4)
      return DXGI_ERROR_INVALID_CALL;
    if (((PresentFlags & DXGI_PRESENT_ALLOW_TEARING) &&
         (SyncInterval || !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) || !fullscreen_desc_.Windowed)) ||
        ((PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT) && !desc_.Stereo) ||
        (PresentFlags & (DXGI_PRESENT_STEREO_TEMPORARY_MONO | DXGI_PRESENT_RESTRICT_TO_OUTPUT)))
      return DXGI_ERROR_INVALID_CALL;
    if (FAILED(device_->RemovedReason()))
      return FAIL(DXGI_ERROR_DEVICE_REMOVED);
    HRESULT hr = S_OK;
    follower_.follow(hWnd, native_view_);
    bool window_occluded = isWindowOccluded(native_view_, wsi::isMinimized(hWnd));
    if (desc_.Width == 0 || desc_.Height == 0)
      hr = DXGI_STATUS_OCCLUDED;
    if (PresentFlags & DXGI_PRESENT_TEST)
      return hr;
    auto began = diag::profile ? diag::Now() : 0;
    // without the waitable object, Present waits while kPresentLatency frames are queued, as DXGI's does: a game that
    // records a frame per Present runs no further ahead of the GPU (each frame's allocators hold what its lists
    // recorded until it completes). the queue releases a frame's count once it is shown or dropped. it stops waiting
    // for frames a queue has held for 50 ms behind a fence value the application has yet to signal, which may complete
    // only after it goes on (it may queue many Presents first): a hold that a thread of its own opens soon, as the
    // D3DX12 residency library's paging fence is, is waited out. and no more than a second for a GPU that stopped
    bool took = false;
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
      // the counts of frames that went ahead without one: taken back as their frames give them
      while (latency_owed_ && WaitForSingleObject(present_semaphore_, 0) == WAIT_OBJECT_0)
        latency_owed_--;
      auto held = [&] {
        return queue_->HoldsWork() || (presentation_queue_ && presentation_queue_->HoldsWork()) ||
               (!present_queues_.empty() && static_cast<MTLD3D12CommandQueue *>(present_queues_[current_buffer_].queue.ptr())->HoldsWork());
      };
      for (uint64_t start = GetTickCount64(), held_since = 0;;) {
        if (WaitForSingleObject(present_semaphore_, 4) == WAIT_OBJECT_0) {
          took = true;
          break;
        }
        uint64_t now = GetTickCount64();
        held_since = !held() ? 0 : held_since ? held_since : now;
        if ((held_since && now - held_since >= 50) || now - start >= 1000) {
          latency_owed_++;
          break;
        }
      }
      if (took && diag::profile)
        diag::LatencyTaken(present_semaphore_);
    }
    // a frame the queue did not take never gives its count back
    bool queued = false;
    auto unqueued = [&](HRESULT result) {
      if (took && !queued)
        ReleaseSemaphore(present_semaphore_, 1, nullptr);
      return result;
    };
    // a window the picture keeps its size in may have another size by now
    if (settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter))
      ApplyLayerProps();
    if (presentation_count_ % 16 == 0)
      FollowLayerSize();

    // a sync interval is of the display mode's refreshes, shown on the screen's
    double vsync_duration = std::max(
        preferred_max_frame_rate ? SyncInterval * 1.0 / preferred_max_frame_rate
                                 : PacedDuration(SyncInterval / init_refresh_rate_),
        preferred_max_frame_rate ? 1.0 / preferred_max_frame_rate : 0
    );

    auto &backbuffer = backbuffers_[current_buffer_];
    // the frame presented last is the buffer before this one, which the frame shown keeps where it is not new
    auto &previous = backbuffers_[(current_buffer_ + backbuffers_.size() - 1) % backbuffers_.size()];
    auto copies = backbuffers_.size() > 1 ? PresentCopies(pPresentParameters, desc_.Width, desc_.Height)
                                          : std::vector<PresentCopy>{};
    // the output is mono: a stereo buffer shows its left eye, or its right one when the present prefers it
    auto &shown = backbuffer->texture;
    auto eye = shown->createView(
        {shown->pixelFormat(), WMTTextureType2D, 0, 1, PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT ? 1u : 0u, 1}
    );
    // full screen, the output's gamma ramp
    if (target_)
      presenter->changeGammaRamp(static_cast<MTLDXGIOutput *>(target_.ptr())->GetGammaRamp());
    if (present_queues_.empty()) {
      hr = queue_->Present(
          this, this->presenter.ptr(), backbuffer.ptr(), eye, present_semaphore_, vsync_duration, dump_id_,
          presentation_count_, previous.ptr(), std::move(copies), metalfx_scaler_.ptr(), upscaled_, window_occluded
      );
      queued = SUCCEEDED(hr);
    } else {
      // one presentation order, bracketed by the assigned queue's work (IDXGISwapChain3::ResizeBuffers1).
      auto &present = present_queues_[current_buffer_];
      auto sequence = ++presentation_sequence_;
      if (FAILED(hr = present.queue->Signal(present.ready.ptr(), sequence)) ||
          FAILED(hr = presentation_queue_->Wait(present.ready.ptr(), sequence)) ||
          FAILED(
              hr = presentation_queue_->Present(
                  this, presenter.ptr(), backbuffer.ptr(), eye, present_semaphore_, vsync_duration, dump_id_,
                  presentation_count_, previous.ptr(), std::move(copies), metalfx_scaler_.ptr(), upscaled_,
                  window_occluded
              )
          ) ||
          !(queued = true) || FAILED(hr = presentation_queue_->Signal(present_finished_.ptr(), sequence)) ||
          FAILED(hr = present.queue->Wait(present_finished_.ptr(), sequence)))
        return unqueued(hr);
    }
    if (FAILED(hr))
      return unqueued(hr);

    presentation_count_ += 1;
    current_buffer_ = (current_buffer_ + 1) % backbuffers_.size();
    if (window_occluded) {
      if (screen_refresh_rate_ < 0)
        screen_refresh_rate_ = Presenter::screenRefreshRate(wsi::getWindowMonitor(hWnd) == wsi::getDefaultMonitor());
      waitWindowVisible(
          hWnd, native_view_,
          occludedPresentIntervalMs(screen_refresh_rate_ > 0 ? screen_refresh_rate_ : init_refresh_rate_)
      );
    }
    if (began) {
      diag::Write(diag::Line("span", "present", "", GetCurrentThreadId(), began, diag::Now() - began));
      diag::LatencyPresented(present_semaphore_);
    }

    return hr;
  };

  BOOL STDMETHODCALLTYPE
  IsTemporaryMonoSupported() final {
    return FALSE;
  };

  HRESULT
  STDMETHODCALLTYPE
  GetRestrictToOutput(IDXGIOutput **ppRestrictToOutput) final {
    if (!ppRestrictToOutput)
      return FAIL(E_INVALIDARG);
    // a swap chain here is restricted to no output
    *ppRestrictToOutput = nullptr;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  SetBackgroundColor(const DXGI_RGBA *pColor) final {
    return settings_.SetBackgroundColor(pColor);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetBackgroundColor(DXGI_RGBA *pColor) final {
    if (!pColor)
      return FAIL(E_INVALIDARG);
    *pColor = settings_.background;
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  SetRotation(DXGI_MODE_ROTATION Rotation) final {
    return settings_.SetRotation(desc_, Rotation);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetRotation(DXGI_MODE_ROTATION *pRotation) final {
    if (!pRotation)
      return FAIL(E_INVALIDARG);
    *pRotation = settings_.rotation;
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  SetSourceSize(UINT Width, UINT Height) override {
    return settings_.SetSourceSize(desc_, Width, Height);
  };

  HRESULT STDMETHODCALLTYPE
  GetSourceSize(UINT *pWidth, UINT *pHeight) override {
    return settings_.GetSourceSize(desc_, pWidth, pHeight);
  };

  HRESULT STDMETHODCALLTYPE
  SetMaximumFrameLatency(UINT max_latency) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (max_latency == 0 || max_latency > DXGI_MAX_SWAP_CHAIN_BUFFERS) {
      return FAIL(DXGI_ERROR_INVALID_CALL);
    }
    if (max_latency > frame_latency) {
      if (diag::profile)
        diag::LatencyReleased(present_semaphore_);
      ReleaseSemaphore(present_semaphore_, max_latency - frame_latency, nullptr);
    }
    frame_latency = max_latency;

    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetMaximumFrameLatency(UINT *max_latency) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (max_latency) {
      *max_latency = frame_latency;
    }
    return S_OK;
  };

  HANDLE STDMETHODCALLTYPE
  GetFrameLatencyWaitableObject() override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
      return nullptr;
    }

    HANDLE result = nullptr;
    HANDLE processHandle = GetCurrentProcess();

    if (!DuplicateHandle(processHandle, present_semaphore_, processHandle, &result, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      return nullptr;
    }
    if (diag::profile)
      diag::LatencyTaken(present_semaphore_);

    return result;
  };

  HRESULT STDMETHODCALLTYPE
  SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override {
    return settings_.SetMatrixTransform(!hWnd, matrix);
  };

  HRESULT STDMETHODCALLTYPE
  GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override {
    return settings_.GetMatrixTransform(!hWnd, matrix);
  };

  HRESULT STDMETHODCALLTYPE
  CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT *pColorSpaceSupport) override {
    if (!pColorSpaceSupport)
      return FAIL(E_INVALIDARG);
    *pColorSpaceSupport = CGColorSpace_checkColorSpaceSupported(ConvertColorSpace(ColorSpace, false))
                              ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT
                              : 0;
    return S_OK;
  };

  UINT STDMETHODCALLTYPE
  GetCurrentBackBufferIndex() override {
    return current_buffer_;
  }

  MULLION_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE
  ResizeBuffers1(
      UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags, const UINT *pCreationNodeMask,
      IUnknown *const *ppPresentQueue
  ) override {
    if (!pCreationNodeMask || !ppPresentQueue)
      return DXGI_ERROR_INVALID_CALL;
    return Resize(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
  }

  HRESULT STDMETHODCALLTYPE
  SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override {
    UINT support = 0;
    CheckColorSpaceSupport(ColorSpace, &support);
    if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
      return FAIL(E_INVALIDARG);
    auto target_color_space = ConvertColorSpace(ColorSpace, LayerSupportEDR());
    if (presenter->changeLayerColorSpace(target_color_space)) {
      // TODO(d3d12): flush command queue
    }
    colorspace_ = ColorSpace;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void *pMetaData) override {
    // the metadata is for a monitor to adjust its output by and "may be ignored" (IDXGISwapChain4::SetHDRMetaData):
    // it does not change the pixels presented
    return S_OK;
  }
};

HRESULT
CreateSwapChain(
    IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, MTLD3D12CommandQueue *pQueue, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
    IDXGISwapChain1 **ppSwapChain
) {
  // Direct3D 12 Swap Chains, Swap effects: only flip sequential and flip discard are supported
  if (pDesc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL && pDesc->SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD)
    return FAIL(DXGI_ERROR_INVALID_CALL);
  auto swapchain = Com<MTLD3D12SwapChain>::transfer(new MTLD3D12SwapChain(pFactory, pDevice, pQueue, hWnd, pDesc, pFullscreenDesc));
  HRESULT hr = swapchain->ResizeBuffers(0, pDesc->Width, pDesc->Height, DXGI_FORMAT_UNKNOWN, pDesc->Flags);
  if (FAILED(hr))
    return hr;
  if (pFullscreenDesc && !pFullscreenDesc->Windowed) {
    hr = swapchain->SetFullscreenState(TRUE, nullptr);
    if (FAILED(hr)) {
      HRESULT restore_hr = swapchain->SetFullscreenState(FALSE, nullptr);
      if (FAILED(restore_hr))
        return restore_hr;
      if (hr != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
        return hr;
      // fullscreen unavailable at creation returns a windowed swap chain (IDXGIFactory::CreateSwapChain, Remarks).
      hr = DXGI_STATUS_OCCLUDED;
    }
  }
  *ppSwapChain = swapchain.takeOwnership();
  return hr;
}

}; // namespace mullion
