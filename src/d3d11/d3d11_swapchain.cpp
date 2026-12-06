#include "mullion_diag.hpp"
#include "mullion_window.hpp"
#include "d3d11_swapchain.hpp"
#include "com/com_guid.hpp"
#include "config/config.hpp"
#include "d3d11_private.h"
#include "dxgi_interfaces.h"
#include "dxgi_object.hpp"
#include "dxgi_output.hpp"
#include "d3d11_context.hpp"
#include "mullion_context.hpp"
#include "mullion_hud_state.hpp"
#include "mullion_statistics.hpp"
#include "mullion_presenter.hpp"
#include "mullion_pacing.hpp"
#include "mullion_format.hpp"
#include "dxgi_swapchain.hpp"
#include "log/log.hpp"
#include "d3d11_resource.hpp"
#include "d3d11_device.hpp"
#include "util_cpu_fence.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include "util_win32_compat.h"
#include "util_hotpatch.h"
#include "wsi_monitor.hpp"
#include "wsi_platform_win32.hpp"
#include "wsi_window.hpp"
#include "mullion_info.hpp"
#include <atomic>
#include <cfloat>
#include <format>
#include <vector>

/**
Ref: https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-setmaximumframelatency
This value is 1 by default.
*/
constexpr size_t kSwapchainLatency = 1;

namespace mullion {

template <bool EnableMetalFX> class MTLD3D11SwapChain final : public SwapChain<MTLD3D11Device> {
public:
  MTLD3D11SwapChain(
      IDXGIFactory1 *pFactory, MTLD3D11Device *pDevice, IDXGIAdapter *pAdapter, HWND hWnd,
      const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc
  ) :
      SwapChain(pFactory, pDevice, pAdapter, hWnd, pDesc, pFullscreenDesc),
      device_context_(pDevice->GetImmediateContextPrivate()) {

    if constexpr (EnableMetalFX) {
      scale_factor = std::max(Config::getInstance().getOption<float>("d3d11.metalSpatialUpscaleFactor", 2), 1.0f);
    }

    presenter = Rc(new Presenter(pDevice->GetMTLDevice(), layer_weak_,
                                 pDevice->GetMullionDevice().queue().cmd_library,
                                 scale_factor, desc_.SampleDesc.Count, hWnd));

    frame_latency = kSwapchainLatency;
    // without this flag, there is still a DXGIDevice level of frame latency control, and no handle to wait on: the
    // semaphore exists only to be given out, and the flag cannot change (ResizeBuffers)
    if (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
      present_semaphore_ = CreateSemaphore(nullptr, frame_latency, DXGI_MAX_SWAP_CHAIN_BUFFERS, nullptr);
      frame_latency_fence_ = std::make_unique<CpuFence>();
    }

    preferred_max_frame_rate =
        Config::getInstance().getOption<int>("d3d11.preferredMaxFrameRate", 0);

    hud.initialize(GetVersionDescriptionText(device_->GetDirectXVersion(), device_->GetFeatureLevel()));

    backbuffer_desc_ = D3D11_TEXTURE2D_DESC1 {
      .Width = desc_.Width,
      .Height = desc_.Height,
      .MipLevels = 1,
      // a stereo buffer holds the left eye in slice 0, the right one in slice 1
      .ArraySize = desc_.Stereo ? 2u : 1u,
      .Format = desc_.Format,
      .SampleDesc = desc_.SampleDesc,
      .Usage = D3D11_USAGE_DEFAULT,
      .BindFlags = {},
      .CPUAccessFlags = {},
      .MiscFlags = {},
      .TextureLayout = {},
    };
    
    if (desc_.BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT)
      backbuffer_desc_.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (desc_.BufferUsage & DXGI_USAGE_SHADER_INPUT)
      backbuffer_desc_.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (desc_.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS)
      backbuffer_desc_.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
  };

  ~MTLD3D11SwapChain() {
    device_context_->WaitUntilGPUIdle();
  }

  void
  LayerChanged() final {
    device_context_->WaitUntilGPUIdle();
  }

  HRESULT
  STDMETHODCALLTYPE
  GetBuffer(UINT buffer_idx, REFIID riid, void **surface) final {
    std::lock_guard<d3d11_device_mutex> lock(device_->mutex);
    if (buffer_idx >= backbuffers_.size())
      return DXGI_ERROR_INVALID_CALL;
    return backbuffers_[buffer_idx]->QueryInterface(riid, surface);
  };

  MULLION_HOTPATCHABLE
  HRESULT
  STDMETHODCALLTYPE
  ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                UINT flags) final {
    // 0 and DXGI_FORMAT_UNKNOWN keep what there is (the window's size for a size of 0), and the flags are the swap
    // chain's from now on, except that tearing is allowed for a swap chain's whole life (IDXGISwapChain::ResizeBuffers).
    // a resize that is refused leaves the swap chain as it was
    std::unique_lock<d3d11_device_mutex> lock(device_->mutex);
    auto format = Format == DXGI_FORMAT_UNKNOWN ? desc_.Format : Format;
    if ((desc_.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || desc_.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) &&
        !IsFlipSwapChainFormat(format))
      return DXGI_ERROR_INVALID_CALL;
    UINT support;
    if (FAILED(device_->CheckFormatSupport(format, &support)) || !(support & D3D11_FORMAT_SUPPORT_DISPLAY) ||
        BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS)
      return E_INVALIDARG;
    if ((flags ^ desc_.Flags) &
        (DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return DXGI_ERROR_INVALID_CALL;
    if (BufferCount == 1 && desc_.SwapEffect >= DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)
      return DXGI_ERROR_INVALID_CALL;
    // a composition swap chain has no window to take a size of 0 from
    if (!hWnd && (!Width || !Height))
      return DXGI_ERROR_INVALID_CALL;
    for (const auto &buffer : backbuffers_)
      if (buffer->GetPrivateRefCount() > 1)
        return DXGI_ERROR_INVALID_CALL;
    if (!backbuffers_.empty()) {
      // queued commands can release their textures; retained command lists cannot (IDXGISwapChain::ResizeBuffers)
      device_context_->WaitUntilGPUIdle();
      for (const auto &buffer : backbuffers_)
        if (buffer->texture()->refCount() > 1)
          return DXGI_ERROR_INVALID_CALL;
    }
    auto desc = desc_;
    auto backbuffer_desc = backbuffer_desc_;
    wsi::getWindowSize(hWnd, &desc.Width, &desc.Height);
    if (Width)
      desc.Width = Width;
    if (Height)
      desc.Height = Height;
    if (Format != DXGI_FORMAT_UNKNOWN)
      desc.Format = Format;
    if (BufferCount)
      desc.BufferCount = BufferCount;
    desc.Flags = flags;
    UINT dimension_limit = device_->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0
                               ? D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
                               : D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    if (desc.Width > dimension_limit || desc.Height > dimension_limit)
      return E_INVALIDARG;
    if ((flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) &&
        ((format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) ||
         desc.SampleDesc.Count != 1))
      return DXGI_ERROR_INVALID_CALL;

    if (desc.Width == 0 || desc.Height == 0) {
      backbuffer_desc.Width = 1;
      backbuffer_desc.Height = 1;
    } else {
      backbuffer_desc.Width = desc.Width;
      backbuffer_desc.Height = desc.Height;
    }
    backbuffer_desc.Format = desc.Format;
    backbuffer_desc.MiscFlags = flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE ? D3D11_RESOURCE_MISC_GDI_COMPATIBLE : 0;

    bool sequential =
        desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL || desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    std::vector<Com<D3D11ResourceCommon, false>> backbuffers(sequential ? desc.BufferCount : 1);
    for (UINT i = 0; i < backbuffers.size(); i++) {
      Com<D3D11ResourceCommon> buffer;
      // a back buffer's views may take any format of its type group (D3D11_FORMAT_SUPPORT_BACK_BUFFER_CAST)
      HRESULT hr = mullion::CreateDeviceTexture<tag_texture_2d>(
          device_, &backbuffer_desc, nullptr, reinterpret_cast<ID3D11Texture2D1 **>(&buffer),
          CastsAcrossLayouts(device_->GetMTLDevice(), desc.Format, false) ? WMTTextureUsagePixelFormatView
                                                                          : WMTTextureUsageUnknown
      );
      if (FAILED(hr))
        return hr;
      buffer->dxgi_usage_ = desc.BufferUsage | DXGI_USAGE_BACK_BUFFER | (i ? DXGI_USAGE_READ_ONLY : 0) |
                           (sequential ? 0 : DXGI_USAGE_DISCARD_ON_PRESENT);
      backbuffers[i] = buffer.prvRef();
    }

    if constexpr (EnableMetalFX) {
      // the display's (or the window's) resolution; the factor where the layer has no size yet
      UINT width = backbuffer_desc.Width * scale_factor, height = backbuffer_desc.Height * scale_factor;
      presenter->upscaleOutputSize(desc.Width, desc.Height, width, height);
      Com<D3D11ResourceCommon> upscaled;
      Rc<SpatialScaler> scaler;
      if (HRESULT hr = MakeUpscaler(backbuffer_desc, backbuffers[0]->texture()->pixelFormat(), width, height, upscaled,
                                    scaler);
          FAILED(hr))
        return hr;
      upscaled_backbuffer_ = std::move(upscaled);
      metalfx_scaler = std::move(scaler);
    }

    desc_ = desc;
    backbuffer_desc_ = backbuffer_desc;
    backbuffers_ = std::move(backbuffers);
    settings_.Resized();
    screen_refresh_rate_ = -1;
    ApplyLayerProps();
    return S_OK;
  };

  // the MetalFX scaler of buffers of `desc` to `width` x `height`, and the texture it upscales into
  HRESULT
  MakeUpscaler(
      const D3D11_TEXTURE2D_DESC1 &desc, WMTPixelFormat format, UINT width, UINT height,
      Com<D3D11ResourceCommon> &upscaled, Rc<SpatialScaler> &scaler
  ) {
    D3D11_TEXTURE2D_DESC1 upscaled_desc = desc;
    upscaled_desc.Width = width;
    upscaled_desc.Height = height;
    upscaled_desc.ArraySize = 1;
    if (HRESULT hr = mullion::CreateDeviceTexture<tag_texture_2d>(
            device_, &upscaled_desc, nullptr, reinterpret_cast<ID3D11Texture2D1 **>(&upscaled)
        );
        FAILED(hr))
      return hr;
    WMTFXSpatialScalerInfo info;
    info.input_height = desc.Height;
    info.input_width = desc.Width;
    info.output_height = height;
    info.output_width = width;
    info.color_format = format;
    info.output_format = upscaled->texture()->pixelFormat();
    scaler = new SpatialScaler(device_->GetMTLDevice(), info);
    D3D11_ASSERT(scaler && "otherwise metalfx failed to initialize");
    return S_OK;
  }

  // the layer's size on screen changes after the buffers do (a window going fullscreen is resized by macOS after
  // ResizeBuffers, which saw its earlier size): the scaler follows it, so the frame is upscaled to what it is shown
  // at. frames already queued keep the scaler and texture they were given
  void
  FollowLayerSize() {
    if constexpr (EnableMetalFX) {
      if (!metalfx_scaler || !upscaled_backbuffer_ || backbuffers_.empty())
        return;
      UINT width = upscaled_backbuffer_->texture()->width(), height = upscaled_backbuffer_->texture()->height();
      if (!presenter->upscaleOutputSize(desc_.Width, desc_.Height, width, height) ||
          (width == upscaled_backbuffer_->texture()->width() && height == upscaled_backbuffer_->texture()->height()))
        return;
      Com<D3D11ResourceCommon> upscaled;
      Rc<SpatialScaler> scaler;
      if (FAILED(MakeUpscaler(backbuffer_desc_, backbuffers_[0]->texture()->pixelFormat(), width, height, upscaled,
                              scaler)))
        return;
      upscaled_backbuffer_ = std::move(upscaled);
      metalfx_scaler = std::move(scaler);
      ApplyLayerProps();
    }
  }

  void ApplyLayerProps() {
    settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter);
    auto target_color_space =
        ConvertColorSpace(desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT
                              ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                              : colorspace_,
                          LayerSupportEDR());
    double width = settings_.target_width * scale_factor, height = settings_.target_height * scale_factor;
    // the target scaled as MetalFX scales the buffer: a window the picture keeps its size in has its own size
    if constexpr (EnableMetalFX) {
      if (upscaled_backbuffer_) {
        width = settings_.target_width * double(upscaled_backbuffer_->texture()->width()) / desc_.Width;
        height = settings_.target_height * double(upscaled_backbuffer_->texture()->height()) / desc_.Height;
      }
    }
    if (presenter->changeLayerProperties(desc_.Format, target_color_space, width, height, desc_.SampleDesc.Count))
      LayerChanged();
  };

  class SyncFrameState {
    uint64_t frame_id_ = 0;
    CpuFence *frame_latency_fence_ = nullptr;

  public:
    SyncFrameState() {}
    SyncFrameState(uint64_t frame_id, CpuFence *frame_latency_fence)
        : frame_id_(frame_id), frame_latency_fence_(frame_latency_fence) {}

    SyncFrameState(const SyncFrameState &) = delete;
    SyncFrameState(SyncFrameState &&move) {
      frame_id_ = move.frame_id_;
      frame_latency_fence_ = move.frame_latency_fence_;
      move.frame_latency_fence_ = nullptr;
    };
    ~SyncFrameState() {
      if (frame_latency_fence_) {
        frame_latency_fence_->signal(frame_id_);
        frame_latency_fence_ = nullptr;
      }
    }
  };

  SyncFrameState SyncFrame(uint64_t current_frame_id) {
    if (frame_latency_fence_) {
      if (current_frame_id > frame_latency)
        frame_latency_fence_->wait(current_frame_id - frame_latency);
      return SyncFrameState(current_frame_id, frame_latency_fence_.get());
    }
    return SyncFrameState();
  };

  HRESULT
  PresentFrame(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) final {
    auto began = diag::profile ? diag::Now() : 0;
    // the render targets released 2 seconds ago go back (D3D11TexturePool)
    if (device_->texture_pool)
      device_->texture_pool->age();
    if (SyncInterval > 4)
      return DXGI_ERROR_INVALID_CALL;
    if (((PresentFlags & DXGI_PRESENT_ALLOW_TEARING) &&
         (SyncInterval || !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) || !fullscreen_desc_.Windowed)) ||
        ((PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT) && !desc_.Stereo) ||
        (PresentFlags & (DXGI_PRESENT_STEREO_TEMPORARY_MONO | DXGI_PRESENT_RESTRICT_TO_OUTPUT)))
      return DXGI_ERROR_INVALID_CALL;
    FLIGHT_HEAVY(Present, "swap chain %p: Present, interval %llu, flags %#llx", this, uint64_t(SyncInterval), uint64_t(PresentFlags));
    trace::PresentTrace traced(presents_, this, SyncInterval, PresentFlags);

    HRESULT hr = S_OK;
    follower_.follow(hWnd, native_view_);
    bool window_minimized = wsi::isMinimized(hWnd);
    bool window_occluded = isWindowOccluded(native_view_, window_minimized);
    if ((window_occluded || desc_.Width == 0 || desc_.Height == 0)
        // MSDN: You will not receive DXGI_STATUS_OCCLUDED if you're using a flip model swap chain.
        && desc_.SwapEffect <= DXGI_SWAP_EFFECT_SEQUENTIAL)
      hr = DXGI_STATUS_OCCLUDED;
    bool should_exit_fs = handle_alt_tab_ // At the moment this is still broken for certain games
                          && !fullscreen_desc_.Windowed && !window_minimized && !wsi::isForeground(hWnd);
    if (hr == S_OK && should_exit_fs)
      hr = DXGI_STATUS_OCCLUDED;
    if (PresentFlags & DXGI_PRESENT_TEST)
      return hr;
    // a window the picture keeps its size in may have another size by now
    if (settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter))
      ApplyLayerProps();
    if (presentation_count_ % 16 == 0)
      FollowLayerSize();

    if (should_exit_fs)
      SetFullscreenState(FALSE, nullptr);

    std::unique_lock<d3d11_device_mutex> lock(device_->mutex);

    // the frame presented last is the last buffer, which the frame shown keeps where it is not new
    if (hr == S_OK && desc_.SwapEffect >= DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL && backbuffers_.size() > 1)
      for (auto [to, from] : PresentCopies(pPresentParameters, desc_.Width, desc_.Height)) {
        D3D11_BOX box{UINT(to.left + from.x), UINT(to.top + from.y), 0, UINT(to.right + from.x), UINT(to.bottom + from.y), 1};
        for (UINT eye = 0; eye < backbuffer_desc_.ArraySize; eye++)
          device_context_->CopySubresourceRegion(
              backbuffers_[0].ptr(), eye, to.left, to.top, 0, backbuffers_.back().ptr(), eye, &box
          );
      }
    auto rotate_backbuffers = [&](CommandChunk *chunk) {
      if (backbuffers_.size() > 1) {
        std::vector<Rc<Texture>> textures(backbuffers_.size());
        for (UINT i = 0; i < textures.size(); i++)
          textures[i] = backbuffers_[i]->texture();
        chunk->emitcc([textures = std::move(textures), retired_views = std::vector<TextureViewRef>{}]
                      (ArgumentEncodingContext &) mutable {
          Rc<TextureAllocation> allocation = textures[0]->current();
          for (UINT i = 1; i < textures.size(); i++)
            textures[i - 1]->rename(Rc<TextureAllocation>(textures[i]->current()), retired_views);
          textures.back()->rename(std::move(allocation), retired_views);
        });
      }
    };
    device_context_->PrepareFlush();
    if (hr == DXGI_STATUS_OCCLUDED) {
      // flush commands without presenting, still rotating sequential backbuffers
      if (!(PresentFlags & DXGI_PRESENT_DO_NOT_SEQUENCE))
        rotate_backbuffers(device_->GetMullionDevice().queue().CurrentChunk());
      device_context_->Commit();
      return hr;
    }

    // a sync interval is of the display mode's refreshes, shown on the screen's
    double vsync_duration =
        std::max(preferred_max_frame_rate ? SyncInterval * 1.0 / preferred_max_frame_rate
                                          : PacedDuration(SyncInterval / init_refresh_rate_),
                 preferred_max_frame_rate ? 1.0 / preferred_max_frame_rate : 0);
    uint32_t occluded_wait_ms = 0;
    if (window_occluded) {
      if (screen_refresh_rate_ < 0)
        screen_refresh_rate_ = Presenter::screenRefreshRate(wsi::getWindowMonitor(hWnd) == wsi::getDefaultMonitor());
      occluded_wait_ms = occludedPresentIntervalMs(screen_refresh_rate_ > 0 ? screen_refresh_rate_ : init_refresh_rate_);
    }

    auto &cmd_queue = device_->GetMullionDevice().queue();
    auto chunk = cmd_queue.CurrentChunk();
    chunk->signal_frame_latency_fence_ = cmd_queue.CurrentFrameSeq();
    if (!native_view_ && !window_occluded)
      chunk->completed = [presenter = presenter, vsync_duration] { presenter->drawToWindow(vsync_duration); };
    if (target_) {
      auto output = static_cast<MTLDXGIOutput *>(target_.ptr());
      presenter->changeGammaRamp(output->GetGammaRamp());
    }
    // the output is mono: a stereo buffer shows its left eye, or its right one when the present prefers it
    auto &shown = backbuffers_[0]->texture();
    auto eye = shown->createView(
        {shown->pixelFormat(), WMTTextureType2D, 0, 1, PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT ? 1u : 0u, 1}
    );
    if constexpr (EnableMetalFX) {
      chunk->emitcc([
        this, vsync_duration, backbuffer = backbuffers_[0]->texture(), eye,
        sync_state = SyncFrame(++presentation_count_),
        upscaled = upscaled_backbuffer_->texture(),
        scaler = this->metalfx_scaler, state = presenter->synchronizeLayerProperties(),
        occluded = window_occluded
      ](ArgumentEncodingContext &ctx) mutable {
        if (!occluded) {
          auto &scaler_info = ctx.currentFrameStatistics().last_scaler_info;
          scaler_info.type = ScalerType::Spatial;
          scaler_info.input_width = backbuffer->width();
          scaler_info.input_height = backbuffer->height();
          scaler_info.output_width = upscaled->width();
          scaler_info.output_height = upscaled->height();
          ctx.upscale(backbuffer, eye, upscaled, scaler);
          ctx.present(upscaled, upscaled->fullView, presenter, vsync_duration, std::move(state));
        }
        if (present_semaphore_) {
          if (diag::profile)
            diag::LatencyReleased(present_semaphore_);
          ReleaseSemaphore(present_semaphore_, 1, nullptr);
        }
        this->UpdateStatistics(ctx.queue().statistics, ctx.currentFrameId());
      });
    } else {
      chunk->emitcc([
        this, vsync_duration, state = presenter->synchronizeLayerProperties(),
        sync_state = SyncFrame(++presentation_count_),
        backbuffer = backbuffers_[0]->texture(), eye,
        occluded = window_occluded
      ](ArgumentEncodingContext &ctx) mutable {
        // a composition swap chain's frame is its buffer, which a compositor reads
        if (hWnd && !occluded)
          ctx.present(backbuffer, eye, presenter, vsync_duration, std::move(state));
        if (present_semaphore_) {
          if (diag::profile)
            diag::LatencyReleased(present_semaphore_);
          ReleaseSemaphore(present_semaphore_, 1, nullptr);
        }
        this->UpdateStatistics(ctx.queue().statistics, ctx.currentFrameId());
      });
    }
    if (!(PresentFlags & DXGI_PRESENT_DO_NOT_SEQUENCE)) {
      if (desc_.SwapEffect >= DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)
        device_context_->UnbindResource(backbuffers_[0].ptr());
      rotate_backbuffers(chunk);
    }
    device_context_->Commit();

    lock.unlock(); // since PresentBoundary() will and should only stall current thread

    cmd_queue.PresentBoundary();
    if (window_occluded)
      waitWindowVisible(hWnd, native_view_, occluded_wait_ms);
    if (diag::profile) {
      diag::Write(diag::Line("span", "present", "", GetCurrentThreadId(), began, diag::Now() - began));
      diag::LatencyPresented(present_semaphore_);
    }

    return hr;
  };

  void UpdateStatistics(const FrameStatisticsContainer& statistics, uint64_t frame_id) {
    hud.begin();
    auto &frame = statistics.at(frame_id - 1); // show the previous one frame statistics
    auto &average = statistics.average();
    hud.printLine(std::format(
        "Commit: {:2} -{:4.1f} -{:4.1f}", std::min(frame.command_buffer_count, 99u),
        std::min(average.commit_interval.count() / 1000000.0, 99.9),
        std::min(statistics.max().commit_interval.count() / 1000000.0, 99.9)
    ));
    hud.printLine(std::format(
        "Sync:   {:2} {:4.1f}  {:2} {:4.1f} {:2}", std::min(frame.sync_count, 99u),
        std::min(average.sync_interval.count() / 1000000.0, 99.9), std::min(statistics.max().event_stall, 99u),
        std::min(average.present_latency_interval.count() / 1000000.0, 99.9), frame.latency
    ));
    hud.printLine(std::format(
        "Encode: {:4.1f}+{:4.1f}+{:4.1f}={:4.1f}", std::min(average.encode_prepare_interval.count() / 1000000.0, 99.9),
        std::min((average.encode_flush_interval - average.drawable_blocking_interval).count() / 1000000.0, 99.9),
        std::min(average.drawable_blocking_interval.count() / 1000000.0, 99.9),
        std::min((average.encode_prepare_interval + average.encode_flush_interval).count() / 1000000.0, 99.9)
    ));
    hud.printLine(std::format(
        "Render:{:3}+{:<3} Clear:{:3}+{:<2}", std::min(frame.render_pass_count - frame.render_pass_optimized, 999u),
        std::min(frame.render_pass_optimized, 999u),
        std::min(frame.clear_pass_count - frame.clear_pass_optimized, 999u), std::min(frame.clear_pass_optimized, 99u)
    ));
    {
      /* scaler info */
      auto &info = frame.last_scaler_info;
      if (info.type == ScalerType::Temporal) {
        auto &info = frame.last_scaler_info;
        hud.printLine(std::format(
            "MetalFX: Temporal {} {}", info.auto_exposure ? "AEXP" : "", info.motion_vector_highres ? "HMV" : ""
        ));
        hud.printLine(std::format(
            "Scale: {:4}x{:4}->{:4}x{:4}", info.input_width, info.input_height, info.output_width, info.output_height
        ));
      }
      if (info.type == ScalerType::Spatial) {
        hud.printLine(std::format(
            "MetalFX: Spatial"
        ));
        hud.printLine(std::format(
            "Scale: {:4}x{:4}->{:4}x{:4}", info.input_width, info.input_height, info.output_width, info.output_height
        ));
      }
    }
    hud.end();
  }

  UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
    return 0;
  }

  MULLION_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height,
                         DXGI_FORMAT Format, UINT SwapChainFlags,
                         const UINT *pCreationNodeMask,
                         IUnknown *const *ppPresentQueue) override {
    WARN("DXGISwapChain3::ResizeBuffers1: ignoring d3d12 related parameters");
    return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
  }


private:
  D3D11_TEXTURE2D_DESC1 backbuffer_desc_;
  IMTLD3D11DeviceContext *device_context_;
  std::vector<Com<D3D11ResourceCommon, false>> backbuffers_;

  std::conditional<EnableMetalFX, Rc<SpatialScaler>, std::monostate>::type metalfx_scaler;
  std::conditional<EnableMetalFX, Com<D3D11ResourceCommon>, std::monostate>::type upscaled_backbuffer_;
};

HRESULT
CreateSwapChain(
    IDXGIFactory1 *pFactory, MTLD3D11Device *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
) {
  if (pDesc == NULL)
    return DXGI_ERROR_INVALID_CALL;
  if (ppSwapChain == NULL)
    return DXGI_ERROR_INVALID_CALL;
  InitReturnPtr(ppSwapChain);

  Com<IMTLDXGIDevice> dxgi_device;
  Com<IDXGIAdapter> adapter;
  if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&dxgi_device))) || FAILED(dxgi_device->GetAdapter(&adapter))) {
    ERR("CreateSwapChain: failed to get the adapter");
    return E_FAIL;
  }
  if (!pDesc->BufferCount || pDesc->BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS)
    return DXGI_ERROR_INVALID_CALL;
  switch (pDesc->SwapEffect) {
  case DXGI_SWAP_EFFECT_DISCARD:
  case DXGI_SWAP_EFFECT_SEQUENTIAL:
    break;
  case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
  case DXGI_SWAP_EFFECT_FLIP_DISCARD:
    // DXGI_SWAP_CHAIN_DESC1 requires at least two buffers and no multisampling for flip effects
    if (pDesc->BufferCount < 2 || pDesc->SampleDesc.Count != 1 || pDesc->SampleDesc.Quality)
      return DXGI_ERROR_INVALID_CALL;
    break;
  default:
    return DXGI_ERROR_INVALID_CALL;
  }
  Com<IDXGISwapChain1> swapchain;
  // d3d11.metalSpatialUpscale in the config turns it on as the environment variable does, so a
  // program started by another (a launcher, a game client) follows the config file it reads at start
  // a composition swap chain shows nothing to upscale
  if (hWnd && (env::getEnvVar("MULLION_METALFX_SPATIAL_SWAPCHAIN") == "1" ||
               Config::getInstance().getOption<bool>("d3d11.metalSpatialUpscale", false))) {
    if (pDevice->GetMTLDevice().supportsFXSpatialScaler()) {
      swapchain = Com<IDXGISwapChain1>::transfer(
          new MTLD3D11SwapChain<true>(pFactory, pDevice, adapter.ptr(), hWnd, pDesc, pFullscreenDesc)
      );
    } else {
      WARN("MetalFX spatial scaler is not supported on this device");
    }
  }
  if (!swapchain)
    swapchain = Com<IDXGISwapChain1>::transfer(
        new MTLD3D11SwapChain<false>(pFactory, pDevice, adapter.ptr(), hWnd, pDesc, pFullscreenDesc)
    );
  HRESULT hr = swapchain->ResizeBuffers(0, pDesc->Width, pDesc->Height, DXGI_FORMAT_UNKNOWN, pDesc->Flags);
  if (FAILED(hr))
    return hr;
  if (pFullscreenDesc && !pFullscreenDesc->Windowed) {
    hr = swapchain->SetFullscreenState(TRUE, nullptr);
    if (FAILED(hr))
      return hr;
  }
  *ppSwapChain = swapchain.takeOwnership();
  return S_OK;
};

} // namespace mullion
