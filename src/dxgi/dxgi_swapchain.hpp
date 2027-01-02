#pragma once

#include "config/config.hpp"
#include "dxgi_interfaces.h"
#include "dxgi_frame_latency.hpp"
#include "dxgi_object.hpp"
#include "dxgi_output.hpp"
#include "dxgi_swapchain_settings.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include "mullion_diag.hpp"
#include "mullion_hud_state.hpp"
#include "mullion_pacing.hpp"
#include "mullion_presenter.hpp"
#include "mullion_scaler.hpp"
#include "mullion_window.hpp"
#include "util_env.hpp"
#include "util_hotpatch.h"
#include "util_string.hpp"
#include "wsi_window.hpp"
#include <atomic>
#include <climits>
#include <cmath>

namespace mullion {

inline WMTColorSpace ConvertColorSpace(DXGI_COLOR_SPACE_TYPE color_space) {
  switch (color_space) {
  case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    return WMTColorSpaceSRGB;
  case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
    return WMTColorSpaceHDR_scRGB;
  case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
    return WMTColorSpaceHDR_PQ;
  case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
    return WMTColorSpaceBT2020;
  default:
    return WMTColorSpaceInvalid;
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
    operator bool() { return protected_; }
  };
};

// what the D3D11 and D3D12 swap chains share: the window, its fullscreen state
// and display modes, frame latency and the presentation settings. each makes
// its own buffers and presents them
template <typename Device, typename Interface = IMTLDXGISwapChain>
class SwapChain : public MTLDXGIObject<Interface> {
public:
  SwapChain(IDXGIFactory1 *pFactory, Device *pDevice, IDXGIAdapter *pAdapter,
            HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
            const char *api)
      : device_(pDevice), factory_(pFactory), adapter_(pAdapter), hWnd(hWnd),
        monitor_(wsi::getWindowMonitor(hWnd)), desc_(*pDesc),
        hud(WMT::DeveloperHUDProperties::instance()) {
    // frames can go to the window through GDI instead, as they do when a window
    // gets no Metal view: slower, and readable from the window. a composition
    // swap chain has no window: its frames stay in its buffers
    if (hWnd &&
        !Config::getInstance().getOption<bool>("dxgi.presentThroughGDI", false))
      native_view_ = WMT::CreateMetalViewFromHWND(
          (intptr_t)hWnd, follower_.placement(hWnd), pDevice->GetMTLDevice(),
          layer_weak_);
    if (hWnd)
      follower_.follow(hWnd, native_view_, true);
    if (hWnd && !native_view_)
      WARN("No Metal view for this window; presenting through GDI (slower).");

    if (hWnd && (desc_.Width == 0 || desc_.Height == 0))
      wsi::getWindowSize(hWnd, &desc_.Width, &desc_.Height);

    fullscreen_desc_ =
        pFullscreenDesc ? *pFullscreenDesc : DXGI_SWAP_CHAIN_FULLSCREEN_DESC{};
    fullscreen_desc_.Windowed = TRUE;

    auto &config = Config::getInstance();
    const bool d3d12_api = std::strcmp(api, "d3d12") == 0;
    // MetalSharp sets the d3d11 options, which then apply to d3d12 too; a
    // composition swap chain shows nothing to upscale
    const bool metalfx =
        d3d12_api ? config.getOption<bool>(
                        "d3d12.metalSpatialUpscale",
                        config.getOption<bool>("d3d11.metalSpatialUpscale",
                                                false))
                  : config.getOption<bool>("d3d11.metalSpatialUpscale", false);
    if (hWnd && (env::getEnvVar("MULLION_METALFX_SPATIAL_SWAPCHAIN") == "1" ||
                 metalfx)) {
      if (pDevice->GetMTLDevice().supportsFXSpatialScaler()) {
        metalfx_ = true;
        const float factor =
            d3d12_api ? config.getOption<float>(
                            "d3d12.metalSpatialUpscaleFactor",
                            config.getOption<float>(
                                "d3d11.metalSpatialUpscaleFactor", 2))
                      : config.getOption<float>(
                            "d3d11.metalSpatialUpscaleFactor", 2);
        scale_factor = std::max(factor, 1.0f);
      } else {
        WARN("MetalFX spatial scaler is not supported on this device");
      }
    }
    preferred_max_frame_rate =
        d3d12_api ? config.getOption<int>("d3d12.preferredMaxFrameRate", 0)
                  : config.getOption<int>("d3d11.preferredMaxFrameRate", 0);
    handle_alt_tab_ = config.getOption<bool>("dxgi.handleAltTab", false);
  }

  ~SwapChain() {
    if (!fullscreen_desc_.Windowed)
      static_cast<MTLDXGIOutput *>(target_.ptr())->SetFullscreen(this, false);
    WMT::ReleaseMetalView(native_view_);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) ||
        riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) ||
        riid == __uuidof(IDXGISwapChain4) ||
        riid == __uuidof(IMTLDXGISwapChain) || riid == __uuidof(Interface)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDXGISwapChain1), riid)) {
      WARN("DXGISwapChain: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  };

  HRESULT STDMETHODCALLTYPE SetWindowReservation(IMTLWindowReservation *reservation) final {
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
      // a chain only the application holds is deleted at once; a held private reference is the one HoldsWork asks
      if (window_reservation_)
        window_reservation_->Released(this->GetPrivateRefCount() > 1 ? this : nullptr);
      this->ReleasePrivate();
    }
    return count;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetDevice(REFIID riid, void **device) final {
    return device_->QueryInterface(riid, device);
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
      return !!Fullscreen == !fullscreen_desc_.Windowed
                 ? S_OK
                 : DXGI_STATUS_MODE_CHANGE_IN_PROGRESS;
    Com<IDXGIOutput1> target;

    if (pTarget) {
      DXGI_OUTPUT_DESC desc;

      if (HRESULT hr = pTarget->QueryInterface(IID_PPV_ARGS(&target));
          FAILED(hr))
        return hr;
      if (HRESULT hr = target->GetDesc(&desc); FAILED(hr))
        return hr;

      if (!fullscreen_desc_.Windowed && Fullscreen &&
          monitor_ != desc.Monitor) {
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

    DXGI_MODE_DESC1 preferred_display_mode = {desc_.Width,
                                              desc_.Height,
                                              fullscreen_desc_.RefreshRate,
                                              desc_.Format,
                                              fullscreen_desc_.ScanlineOrdering,
                                              fullscreen_desc_.Scaling};
    bool modeSwitch =
        (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) != 0u;
    if (modeSwitch &&
        FAILED(ChangeDisplayMode(output.ptr(), &preferred_display_mode))) {
      ERR("DXGI: EnterFullscreenMode: Failed to change display mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    if (!wsi::enterFullscreenMode(desc.Monitor, hWnd, &window_state_,
                                  modeSwitch)) {
      if (modeSwitch && FAILED(RestoreDisplayMode(desc.Monitor)))
        ERR("DXGI: EnterFullscreenMode: Failed to restore display mode");
      ERR("DXGI: EnterFullscreenMode: Failed to enter fullscreen mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    std::lock_guard<mullion::mutex> lock(mutex_);
    fullscreen_desc_.Windowed = FALSE;
    static_cast<MTLDXGIOutput *>(output.ptr())->SetFullscreen(this, true);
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

    if (wsi::isWindow(hWnd) &&
        !wsi::leaveFullscreenMode(hWnd, &window_state_, true)) {
      ERR("DXGI: LeaveFullscreenMode: Failed to exit fullscreen mode");
      return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    auto monitor = wsi::getWindowMonitor(hWnd);
    std::lock_guard<mullion::mutex> lock(mutex_);
    fullscreen_desc_.Windowed = TRUE;
    static_cast<MTLDXGIOutput *>(target_.ptr())->SetFullscreen(this, false);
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

    HRESULT hr = pOutput->FindClosestMatchingMode1(&preferred_mode,
                                                   &selected_mode, nullptr);

    if (FAILED(hr)) {
      ERR("DXGI: Failed to query closest mode:"
          "\n"
          "  Format: ",
          preferred_mode.Format,
          "\n"
          "  Mode:   ",
          preferred_mode.Width, "x", preferred_mode.Height, "@",
          preferred_mode.RefreshRate.Numerator /
              std::max(preferred_mode.RefreshRate.Denominator, 1u));
      return hr;
    }

    if (!selected_mode.RefreshRate.Denominator)
      selected_mode.RefreshRate.Denominator = 1;

    DXGI_OUTPUT_DESC output_desc;
    if (HRESULT hr = pOutput->GetDesc(&output_desc); FAILED(hr))
      return hr;
    wsi::WsiMode wsi_mode{selected_mode.Width,
                          selected_mode.Height,
                          {selected_mode.RefreshRate.Numerator,
                           selected_mode.RefreshRate.Denominator},
                          GetMonitorFormatBpp(selected_mode.Format),
                          selected_mode.ScanlineOrdering ==
                                  DXGI_MODE_SCANLINE_ORDER_UPPER_FIELD_FIRST ||
                              selected_mode.ScanlineOrdering ==
                                  DXGI_MODE_SCANLINE_ORDER_LOWER_FIELD_FIRST};
    if (!wsi::setWindowMode(output_desc.Monitor, hWnd, wsi_mode))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    *pDisplayMode = selected_mode;
    return S_OK;
  }

  HRESULT
  RestoreDisplayMode(HMONITOR hMonitor) {
    if (!hMonitor)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    if (!wsi::restoreDisplayMode(hMonitor))
      return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);

    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget) final {
    HRESULT hr = S_OK;

    if (handle_alt_tab_ && !fullscreen_desc_.Windowed &&
        !wsi::isForeground(hWnd))
      SetFullscreenState(FALSE, nullptr);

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
      if (!wsi::resizeWindow(hWnd, &window_state_, newDisplayMode.Width,
                             newDisplayMode.Height))
        return FAIL(DXGI_ERROR_INVALID_CALL);
    } else {
      RECT bounds{}, rect{};
      if (!wsi::getDesktopCoordinates(monitor_, &bounds) ||
          !GetWindowRect(hWnd, &rect))
        return FAIL(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
      auto state = window_state_;
      if (rect.right - rect.left != bounds.right - bounds.left ||
          rect.bottom - rect.top != bounds.bottom - bounds.top) {
        state.rect = rect;
        state.style = GetWindowLongW(hWnd, GWL_STYLE);
        state.exstyle = GetWindowLongW(hWnd, GWL_EXSTYLE);
      }
      if (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH)
        if (HRESULT hr = ChangeDisplayMode(target_.ptr(), &newDisplayMode);
            FAILED(hr))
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

  // the refresh rate of a monitor's current mode as Wine reports it, which a
  // sync interval counts (as the screen has it: WindowScreen::modeRate); 0
  // where it has none
  double ModeRefreshRate() const {
    auto monitor = hWnd && fullscreen_desc_.Windowed ? wsi::getWindowMonitor(hWnd) : monitor_;
    wsi::WsiMode mode;
    if (!wsi::getCurrentDisplayMode(monitor, &mode) ||
        !mode.refreshRate.numerator || !mode.refreshRate.denominator)
      return 0;
    return double(mode.refreshRate.numerator) /
           double(mode.refreshRate.denominator);
  }

  HRESULT ShownFrames(DXGI_FRAME_STATISTICS *stats) {
    // any thread asks: the presenting one has the screen_ read
    WindowScreen screen;
    screen.follow(hWnd, native_view_);
    return presenter->frameStatistics(stats, screen.modeRate(ModeRefreshRate()));
  }

  // a sync interval's duration of the display mode's refreshes, or a frame rate
  // limit's, as the screen shows it (PacingRate, PaceToScreen,
  // PaceLimitToScreen). frames drawn through GDI wait for it on the CPU
  // (Presenter::drawToWindow), with no refresh to land on: theirs is kept
  double PacedDuration(double duration, bool limit) {
    if (!native_view_)
      return duration;
    double rate = screen_.pacingRate(!fullscreen_desc_.Windowed);
    double paced = limit ? PaceLimitToScreen(duration, rate)
                         : PaceToScreen(duration, rate);
    if (paced != duration && (paced_[0] != duration || paced_[1] != rate)) {
      paced_[0] = duration;
      paced_[1] = rate;
      Logger::info(str::format("Present: a frame of ", 1 / duration,
                               " Hz on a ", rate, " Hz screen is shown for ",
                               std::max(std::ceil(paced * rate), 1.0),
                               " of its refreshes"));
    }
    return paced;
  }

  void
  InitFrameLatency(bool internal_pacing) {
    bool waitable = desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    frame_latency = waitable ? FrameLatency::WaitableDefault : FrameLatency::Default;
    if (waitable || internal_pacing)
      latency_ = new FrameLatency(waitable);
  }

  // Present and Present1 validate the same way in both APIs
  HRESULT
  ValidatePresent(UINT SyncInterval, UINT PresentFlags) const {
    if (SyncInterval > 4)
      return DXGI_ERROR_INVALID_CALL;
    if (((PresentFlags & DXGI_PRESENT_ALLOW_TEARING) &&
         (SyncInterval || !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) || !fullscreen_desc_.Windowed)) ||
        ((PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT) && !desc_.Stereo) ||
        (PresentFlags & (DXGI_PRESENT_STEREO_TEMPORARY_MONO | DXGI_PRESENT_RESTRICT_TO_OUTPUT)))
      return DXGI_ERROR_INVALID_CALL;
    return S_OK;
  }

  // the rate a sync interval counts in: the display mode's refreshes, or a frame rate limit
  double
  IntervalRate() {
    // Wine can change the emulated mode without changing the host display
    if (screen_.follow(hWnd, native_view_) && !preferred_max_frame_rate)
      reported_refresh_rate_ = ModeRefreshRate();
    return preferred_max_frame_rate ? preferred_max_frame_rate : screen_.modeRate(reported_refresh_rate_);
  }

  // a frame's duration, once a frame, as the screen shows it. a limit's frames are at least one interval
  double
  VsyncDuration(UINT SyncInterval) {
    if (!SyncInterval && !preferred_max_frame_rate)
      return 0;
    return PacedDuration(std::max(SyncInterval, 1u) / IntervalRate(), preferred_max_frame_rate);
  }

  // a covered window's frame takes no drawable, so nothing else holds it: it is given its interval here, at least one,
  // from the end of the last one's
  void
  WaitOccluded(UINT SyncInterval) {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    const duration<double> interval(std::max(SyncInterval, 1u) / IntervalRate());
    occluded_until_ = std::max(now, occluded_until_ + duration_cast<steady_clock::duration>(interval));
    waitWindowVisible(hWnd, native_view_, ceil<milliseconds>(occluded_until_ - now).count());
  }

  void
  ApplyGammaRamp() {
    if (target_)
      presenter->changeGammaRamp(static_cast<MTLDXGIOutput *>(target_.ptr())->GetGammaRamp());
  }

  HRESULT GetOutputFromMonitor(HMONITOR Monitor, IDXGIOutput1 **ppOutput) {
    if (!ppOutput)
      return FAIL(DXGI_ERROR_INVALID_CALL);

    Com<IDXGIOutput> output;

    for (uint32_t i = 0; SUCCEEDED(adapter_->EnumOutputs(i, &output)); i++) {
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
    // a windowed bitblt model swap chain has none
    // (IDXGISwapChain::GetFrameStatistics)
    if (desc_.SwapEffect < DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL &&
        fullscreen_desc_.Windowed)
      return DXGI_ERROR_INVALID_CALL;
    return ShownFrames(stats);
  };

  HRESULT
  STDMETHODCALLTYPE
  GetLastPresentCount(UINT *last_present_count) final {
    if (last_present_count == NULL) {
      return FAIL(E_POINTER);
    }
    *last_present_count = UINT(presentation_count_.load());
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
    // NULL and DXGI_ERROR_INVALID_CALL for a swap chain with no window
    // (IDXGISwapChain1::GetHwnd)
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
  Present1(UINT SyncInterval, UINT PresentFlags,
           const DXGI_PRESENT_PARAMETERS *pPresentParameters) final {
    return PresentFrame(SyncInterval, PresentFlags, pPresentParameters);
  }

  BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() final { return FALSE; };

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

  HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override {
    return settings_.SetSourceSize(desc_, Width, Height);
  };

  HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *pWidth,
                                          UINT *pHeight) override {
    return settings_.GetSourceSize(desc_, pWidth, pHeight);
  };

  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT max_latency) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (max_latency == 0 || max_latency > DXGI_MAX_SWAP_CHAIN_BUFFERS) {
      return FAIL(DXGI_ERROR_INVALID_CALL);
    }
    if (max_latency > frame_latency) {
      if (diag::profile)
        diag::LatencyReleased(latency_->handle());
      ReleaseSemaphore(latency_->handle(), max_latency - frame_latency,
                       nullptr);
    }
    frame_latency = max_latency;

    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *max_latency) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return FAIL(DXGI_ERROR_INVALID_CALL);
    if (max_latency) {
      *max_latency = frame_latency;
    }
    return S_OK;
  };

  HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
      return nullptr;
    }

    HANDLE result = nullptr;
    HANDLE processHandle = GetCurrentProcess();

    if (!DuplicateHandle(processHandle, latency_->handle(), processHandle,
                         &result, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      return nullptr;
    }
    if (diag::profile)
      diag::LatencyTaken(latency_->handle());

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

  HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(
      DXGI_COLOR_SPACE_TYPE ColorSpace, UINT *pColorSpaceSupport) override {
    if (!pColorSpaceSupport)
      return FAIL(E_INVALIDARG);
    const auto space = ConvertColorSpace(ColorSpace);
    // a floating-point buffer holds scRGB alone, and only it does (Microsoft
    // Learn, Use DirectX with Advanced Color). a window without a layer is
    // drawn through GDI, which shows sRGB
    const bool scrgb = desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    const bool shown = scrgb == (space == WMTColorSpaceHDR_scRGB) &&
                       (scrgb || space == WMTColorSpaceSRGB || !hWnd || layer_weak_) &&
                       CGColorSpace_checkColorSpaceSupported(space);
    *pColorSpaceSupport =
        shown ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override {
    UINT support = 0;
    CheckColorSpaceSupport(ColorSpace, &support);
    if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
      return FAIL(E_INVALIDARG);
    colorspace_ = ColorSpace;
    if (presenter->changeLayerColorSpace(LayerColorSpace()))
      LayerChanged();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type,
                                           UINT Size,
                                           void *pMetaData) override {
    // the metadata is for a monitor to adjust its output by and "may be
    // ignored" (IDXGISwapChain4::SetHDRMetaData): it does not change the pixels
    // presented
    return S_OK;
  }

  // Present and Present1 share PresentFrame, as CreateSwapChain and
  // CreateSwapChainForHwnd share a function (dxgi_factory.cpp,
  // CreateSwapChainForWindow): on ARM64EC a call from Present to Present1
  // enters Present1's patchable x64 entry, so the Present hooks of overlays and
  // of Streamline's Frame Generation ran twice for each frame
  virtual HRESULT
  PresentFrame(UINT SyncInterval, UINT PresentFlags,
               const DXGI_PRESENT_PARAMETERS *pPresentParameters) = 0;

  // the layer's properties changed under the frames already queued
  virtual void LayerChanged() = 0;

  // the color space set, or the format's own after a resize to a format that
  // does not hold it
  WMTColorSpace LayerColorSpace() const {
    if (desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
      return WMTColorSpaceHDR_scRGB;
    return colorspace_ == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
               ? WMTColorSpaceSRGB
               : ConvertColorSpace(colorspace_);
  }

protected:
  // macOS may resize the window after ResizeBuffers. frames in flight keep their own scaler and texture.
  bool
  ChangedLayerSize(uint32_t &width, uint32_t &height) {
    return metalfx_scaler_ && presenter->upscaleOutputSize(desc_.Width, desc_.Height, width, height) &&
           (width != metalfx_scaler_->output_width || height != metalfx_scaler_->output_height);
  }

  void
  ApplyLayerProps() {
    settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter);
    WMTSize shown{desc_.Width, desc_.Height, 1};
    double width = settings_.target_width * double(scale_factor), height = settings_.target_height * double(scale_factor);
    if (metalfx_scaler_) {
      shown = {metalfx_scaler_->output_width, metalfx_scaler_->output_height, 1};
      // a window with DXGI_SCALING_NONE has its own size. multiply before dividing to keep whole pixels exact.
      width = settings_.target_width * double(shown.width) / desc_.Width;
      height = settings_.target_height * double(shown.height) / desc_.Height;
    }
    if (presenter->changeLayerProperties(desc_.Format, LayerColorSpace(), width, height, desc_.SampleDesc.Count, shown))
      LayerChanged();
  }

  Com<Device> device_;
  Com<IDXGIFactory1> factory_;
  Com<IDXGIAdapter> adapter_;
  HWND hWnd;
  HMONITOR monitor_;
  Com<IDXGIOutput1> target_;
  wsi::MullionWindowState window_state_;
  // keep WineMetal callbacks ordered when the public UINT wraps.
  std::atomic<uint64_t> presentation_count_ = 0;
  DXGI_SWAP_CHAIN_DESC1 desc_;
  trace::Presents presents_;
  SwapChainSettings settings_;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc_;
  Rc<FrameLatency> latency_;
  WMT::Object native_view_;
  WindowFollower follower_;
  WMT::MetalLayer layer_weak_;
  Rc<Presenter> presenter;
  uint32_t frame_latency;
  DXGI_COLOR_SPACE_TYPE colorspace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  // MetalFX spatial upscaling of the shown buffer, scale_factor times its size
  Rc<SpatialScaler> metalfx_scaler_;
  bool metalfx_ = false;
  float scale_factor = 1.0;
  HUDState hud;
  double reported_refresh_rate_ = 0;
  // the screen the window is on, which frames are paced on
  WindowScreen screen_;
  double paced_[2]{};
  std::chrono::steady_clock::time_point occluded_until_{};
  int preferred_max_frame_rate = 0;
  bool handle_alt_tab_;
  ModeSetGuard modeset_guard_;
  mullion::mutex mutex_;
  Com<IMTLWindowReservation> window_reservation_;
  Com<IUnknown> window_hook_;
};

} // namespace mullion
