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
#include "mullion_async_presenter.hpp"
#include "mullion_pacing.hpp"
#include "mullion_format.hpp"
#include "dxgi_swapchain.hpp"
#include "log/log.hpp"
#include "d3d11_resource.hpp"
#include "d3d11_device.hpp"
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
#include <d3d9.h>
#include <format>
#include <span>
#include <vector>

namespace mullion {

// private D3D9Ex chains rotate one front buffer in addition to the application's back buffers.
static bool
FitsBufferCount(MTLD3D11Device *device, UINT count) {
  return count <= DXGI_MAX_SWAP_CHAIN_BUFFERS ||
         (device->GetDirectXVersion() == 9 && count <= D3DPRESENT_BACK_BUFFERS_MAX_EX + 1);
}

class MTLD3D11SwapChain final : public SwapChain<MTLD3D11Device, IMTLD3D11SwapChain> {
public:
  MTLD3D11SwapChain(
      IDXGIFactory1 *pFactory, MTLD3D11Device *pDevice, IDXGIAdapter *pAdapter, HWND hWnd,
      const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc
  ) :
      SwapChain(pFactory, pDevice, pAdapter, hWnd, pDesc, pFullscreenDesc, "d3d11"),
      device_context_(pDevice->GetImmediateContextPrivate()) {

    presenter = Rc(new Presenter(pDevice->GetMTLDevice(), layer_weak_,
                                 pDevice->GetMullionDevice().queue().cmd_library,
                                 scale_factor, desc_.SampleDesc.Count, hWnd));
    if (AsyncPresentEnabled() && presenter->hasLayer())
      async_presenter_ = new AsyncPresenter(presenter);

    // without this flag, there is still a DXGIDevice level of frame latency control, and no handle to wait on: the
    // semaphore exists only to be given out, and the flag cannot change (ResizeBuffers)
    InitFrameLatency(false);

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
    if (async_presenter_)
      async_presenter_->syncBarrier();
  }

  void
  LayerChanged() final {
    // a queued frame has its own texture and layer properties. there may be no later present to replace it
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
    if (FAILED(device_->GetDeviceRemovedReason()))
      return DXGI_ERROR_DEVICE_REMOVED;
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
        !FitsBufferCount(device_.ptr(), BufferCount))
      return E_INVALIDARG;
    if ((flags ^ desc_.Flags) &
        (DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return E_INVALIDARG;
    if (BufferCount == 1 && desc_.SwapEffect >= DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)
      return DXGI_ERROR_INVALID_CALL;
    // a composition swap chain has no window to take a size of 0 from
    if (!hWnd && (!Width || !Height))
      return DXGI_ERROR_INVALID_CALL;
    // a view still bound that the application has released is not its reference: Dead Cells and other games of Heaps
    // release the back buffer's view and resize without unbinding it
    for (const auto &buffer : backbuffers_)
      if (buffer->GetPrivateRefCount() > 1 + device_context_->ReleasedViews(buffer.ptr(), false))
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

    backbuffer_desc.Width = desc.Width;
    backbuffer_desc.Height = desc.Height;
    backbuffer_desc.Format = desc.Format;
    backbuffer_desc.MiscFlags = flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE ? D3D11_RESOURCE_MISC_GDI_COMPATIBLE : 0;

    bool sequential =
        desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL || desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    std::vector<Com<D3D11ResourceCommon, false>> backbuffers(sequential ? desc.BufferCount : 1);
    for (UINT i = 0; i < backbuffers.size(); i++) {
      Com<D3D11ResourceCommon> buffer;
      // a back buffer's views may take any format of its type group (D3D11_FORMAT_SUPPORT_BACK_BUFFER_CAST)
      HRESULT hr = mullion::CreateDeviceTexture<tag_texture_2d>(
          device_.ptr(), &backbuffer_desc, nullptr, reinterpret_cast<ID3D11Texture2D1 **>(&buffer),
          CastsAcrossLayouts(device_->GetMTLDevice(), desc.Format, false) ? WMTTextureUsagePixelFormatView
                                                                          : WMTTextureUsageUnknown
      );
      if (FAILED(hr))
        return hr;
      // D3D9 may render ahead into every back buffer. only the last slot holds the displayed frame.
      bool read_only = i && (device_->GetDirectXVersion() != 9 || i + 1 == backbuffers.size());
      buffer->dxgi_usage_ = desc.BufferUsage | DXGI_USAGE_BACK_BUFFER | (read_only ? DXGI_USAGE_READ_ONLY : 0) |
                           (sequential ? 0 : DXGI_USAGE_DISCARD_ON_PRESENT);
      backbuffers[i] = buffer.prvRef();
    }

    return SetBuffers(desc, backbuffer_desc, std::move(backbuffers));
  }

  HRESULT STDMETHODCALLTYPE CreateWindowView(HWND window, IMTLD3D11SwapChain **view) final try {
    if (!view)
      return E_POINTER;
    *view = nullptr;
    if (device_->GetDirectXVersion() != 9 || !wsi::isWindow(window))
      return DXGI_ERROR_INVALID_CALL;

    // a D3D9 destination override has its own layer and timing but rotates the same textures.
    std::lock_guard<d3d11_device_mutex> lock(device_->mutex);
    auto chain = Com<MTLD3D11SwapChain>::transfer(
        new MTLD3D11SwapChain(factory_.ptr(), device_.ptr(), adapter_.ptr(), window, &desc_, nullptr)
    );
    if (HRESULT hr = chain->SetBuffers(desc_, backbuffer_desc_, backbuffers_); FAILED(hr))
      return hr;
    *view = chain.takeOwnership();
    return S_OK;
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }

  void STDMETHODCALLTYPE SetPresentation(const MullionGammaRamp *gamma, BOOL linear) final {
    presenter->changeGammaRamp(gamma);
    presenter->changeLinearContent(linear);
  }

  HRESULT STDMETHODCALLTYPE GetShownFrames(DXGI_FRAME_STATISTICS *stats) final { return ShownFrames(stats); }

  HRESULT SetBuffers(const DXGI_SWAP_CHAIN_DESC1 &desc, const D3D11_TEXTURE2D_DESC1 &backbuffer_desc,
                     std::vector<Com<D3D11ResourceCommon, false>> backbuffers) {
    Com<D3D11ResourceCommon> upscaled;
    Rc<SpatialScaler> scaler;
    if (metalfx_) {
      // the display's (or the window's) resolution; the factor where the layer has no size yet
      UINT width = backbuffer_desc.Width * scale_factor, height = backbuffer_desc.Height * scale_factor;
      presenter->upscaleOutputSize(desc.Width, desc.Height, width, height);
      if (HRESULT hr = MakeUpscaler(backbuffer_desc, backbuffers[0]->texture()->pixelFormat(), width, height, upscaled,
                                    scaler);
          FAILED(hr))
        return hr;
    }

    if (async_presenter_)
      async_presenter_->syncBarrier();
    if (metalfx_) {
      upscaled_backbuffer_ = std::move(upscaled);
      metalfx_scaler = std::move(scaler);
    }
    desc_ = desc;
    backbuffer_desc_ = backbuffer_desc;
    for (const auto &buffer : backbuffers_)
      device_context_->ReleasedViews(buffer.ptr(), true);
    backbuffers_ = std::move(backbuffers);
    settings_.Resized();
    screen_.reread();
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
            device_.ptr(), &upscaled_desc, nullptr, reinterpret_cast<ID3D11Texture2D1 **>(&upscaled)
        );
        FAILED(hr))
      return hr;
    WMTFXSpatialScalerInfo info{};
    info.input_height = desc.Height;
    info.input_width = desc.Width;
    info.output_height = height;
    info.output_width = width;
    info.color_format = format;
    info.output_format = upscaled->texture()->pixelFormat();
    info.hdr = format == WMTPixelFormatRGBA16Float;
    scaler = new SpatialScaler(device_->GetMTLDevice(), info);
    D3D11_ASSERT(scaler && "otherwise metalfx failed to initialize");
    return S_OK;
  }

  // the layer's size on screen changes after the buffers do (a window going fullscreen is resized by macOS after
  // ResizeBuffers, which saw its earlier size): the scaler follows it, so the frame is upscaled to what it is shown
  // at. frames already queued keep the scaler and texture they were given
  void
  FollowLayerSize() {
    if (!metalfx_scaler || !upscaled_backbuffer_ || backbuffers_.empty())
      return;
    UINT width = upscaled_backbuffer_->texture()->width(), height = upscaled_backbuffer_->texture()->height();
    if (!presenter->upscaleOutputSize(desc_.Width, desc_.Height, width, height) ||
        (width == upscaled_backbuffer_->texture()->width() && height == upscaled_backbuffer_->texture()->height()))
      return;
    Com<D3D11ResourceCommon> upscaled;
    Rc<SpatialScaler> scaler;
    if (FAILED(
            MakeUpscaler(backbuffer_desc_, backbuffers_[0]->texture()->pixelFormat(), width, height, upscaled, scaler)
        ))
      return;
    upscaled_backbuffer_ = std::move(upscaled);
    metalfx_scaler = std::move(scaler);
    ApplyLayerProps();
  }

  void ApplyLayerProps() {
    settings_.Update(desc_, fullscreen_desc_.Windowed, hWnd, *presenter);
    double width = settings_.target_width * scale_factor, height = settings_.target_height * scale_factor;
    // the target scaled as MetalFX scales the buffer: a window the picture keeps its size in has its own size
    if (upscaled_backbuffer_) {
      width = settings_.target_width * double(upscaled_backbuffer_->texture()->width()) / desc_.Width;
      height = settings_.target_height * double(upscaled_backbuffer_->texture()->height()) / desc_.Height;
    }
    if (presenter->changeLayerProperties(desc_.Format, LayerColorSpace(), width, height, desc_.SampleDesc.Count))
      LayerChanged();
  };

  HRESULT
  PresentFrame(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) final {
    auto began = diag::profile ? diag::Now() : 0;
    // the render targets released 2 seconds ago go back (D3D11TexturePool)
    if (device_->texture_pool)
      device_->texture_pool->age();
    if (HRESULT hr = ValidatePresent(SyncInterval, PresentFlags); FAILED(hr))
      return hr;
    if (FAILED(device_->GetDeviceRemovedReason()))
      return DXGI_ERROR_DEVICE_REMOVED;
    FLIGHT_HEAVY(Present, "swap chain %p: Present, interval %llu, flags %#llx", this, uint64_t(SyncInterval), uint64_t(PresentFlags));
    trace::PresentTrace traced(presents_, this, SyncInterval, PresentFlags);

    HRESULT hr = S_OK;
    follower_.follow(hWnd, native_view_);
    bool window_minimized = wsi::isMinimized(hWnd);
    bool window_occluded = isWindowOccluded(native_view_, window_minimized);
    // a covered window is still composed on Windows, and a game told otherwise stops drawing
    // MSDN: You will not receive DXGI_STATUS_OCCLUDED if you're using a flip model swap chain.
    if (window_minimized && desc_.SwapEffect <= DXGI_SWAP_EFFECT_SEQUENTIAL)
      hr = DXGI_STATUS_OCCLUDED;
    bool should_exit_fs = handle_alt_tab_ // At the moment this is still broken for certain games
                          && !fullscreen_desc_.Windowed && !window_minimized && !wsi::isForeground(hWnd);
    if (hr == S_OK && should_exit_fs)
      hr = DXGI_STATUS_OCCLUDED;
    auto &cmd_queue = device_->GetMullionDevice().queue();
    const bool no_wait = PresentFlags & DXGI_PRESENT_DO_NOT_WAIT;
    if (no_wait) {
      std::lock_guard<d3d11_device_mutex> lock(device_->mutex);
      if (!cmd_queue.FrameDone(cmd_queue.PresentBoundary()))
        return DXGI_ERROR_WAS_STILL_DRAWING;
    }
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
        // ResizeBuffers and destruction both drain the queue before releasing the array.
        chunk->emitcc([buffers = std::span(backbuffers_), retired_views = std::vector<TextureViewRef>{}]
                      (ArgumentEncodingContext &) mutable {
          Rc<TextureAllocation> allocation = buffers[0]->texture()->current();
          for (size_t i = 1; i < buffers.size(); i++)
            buffers[i - 1]->texture()->rename(Rc<TextureAllocation>(buffers[i]->texture()->current()), retired_views);
          buffers.back()->texture()->rename(std::move(allocation), retired_views);
        });
      }
    };
    device_context_->PrepareFlush();
    if (async_presenter_ && (window_occluded || hr == DXGI_STATUS_OCCLUDED))
      device_->GetMullionDevice().queue().CurrentChunk()->emitcc([async = async_presenter_](ArgumentEncodingContext &) {
        async->syncBarrier();
      });
    if (hr == DXGI_STATUS_OCCLUDED) {
      // flush commands without presenting, still rotating sequential backbuffers
      if (!(PresentFlags & DXGI_PRESENT_DO_NOT_SEQUENCE))
        rotate_backbuffers(cmd_queue.CurrentChunk());
      device_context_->Commit();
      lock.unlock();
      // no frame's end will: its application waits for the object before the next
      if (latency_)
        latency_->release();
      if (SyncInterval && !no_wait)
        WaitOccluded(SyncInterval);
      return hr;
    }

    // the present waits for the display to free a drawable while its command buffer is encoded. the frame's own work goes
    // to the GPU before that
    device_context_->Flush();

    double vsync_duration = VsyncDuration(SyncInterval);

    auto chunk = cmd_queue.CurrentChunk();
    chunk->signal_frame_latency_fence_ = cmd_queue.CurrentFrameSeq();
    if (!native_view_ && !window_occluded)
      chunk->completed = [presenter = presenter, vsync_duration] { presenter->drawToWindow(vsync_duration); };
    // the application may start its next frame once the GPU is done with this one, as in d3d12
    if (latency_)
      cmd_queue.OnCompletion(cmd_queue.CurrentSeqId(), [latency = latency_] { latency->release(); });
    // D3D9's ramp is its chain's own (SetPresentation)
    if (device_->GetDirectXVersion() != 9)
      ApplyGammaRamp();
    // the output is mono: a stereo buffer shows its left eye, or its right one when the present prefers it
    auto &shown = backbuffers_[0]->texture();
    auto eye = shown->createView(
        {shown->pixelFormat(), WMTTextureType2D, 0, 1, PresentFlags & DXGI_PRESENT_STEREO_PREFER_RIGHT ? 1u : 0u, 1}
    );
    const auto present_id = ++presentation_count_;
    chunk->emitcc([this, vsync_duration, backbuffer = backbuffers_[0]->texture(), eye,
                   upscaled = upscaled_backbuffer_ ? upscaled_backbuffer_->texture() : Rc<Texture>(),
                   scaler = metalfx_scaler, state = presenter->synchronizeLayerProperties(present_id),
#ifdef MULLION_DEBUG
                   recording = std::exchange(cmd_queue.recording, {}),
#endif
                   occluded = window_occluded, SyncInterval](ArgumentEncodingContext &ctx) mutable {
      // a composition swap chain's frame is its buffer, which a compositor reads
      if (hWnd && !occluded && !upscaled) {
        ctx.present(backbuffer, eye, presenter, vsync_duration, std::move(state), async_presenter_, SyncInterval);
      } else if (hWnd && !occluded) {
#ifdef MULLION_DEBUG
        auto &scaler_info = ctx.frame.last_scaler_info;
        scaler_info.type = ScalerType::Spatial;
        scaler_info.input_width = backbuffer->width();
        scaler_info.input_height = backbuffer->height();
        scaler_info.output_width = upscaled->width();
        scaler_info.output_height = upscaled->height();
#endif
        ctx.upscale(backbuffer, eye, upscaled, scaler);
        ctx.present(
            upscaled, upscaled->fullView, presenter, vsync_duration, std::move(state), async_presenter_, SyncInterval
        );
      }
#ifdef MULLION_DEBUG
      ctx.frame.recording = recording;
      UpdateStatistics(ctx.history);
#endif
    });
    if (!(PresentFlags & DXGI_PRESENT_DO_NOT_SEQUENCE)) {
      if (desc_.SwapEffect >= DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)
        device_context_->UnbindResource(backbuffers_[0].ptr());
      rotate_backbuffers(chunk);
    }
    device_context_->Commit();

    const auto target = cmd_queue.PresentBoundary();
    cmd_queue.EndFrame();
    lock.unlock();
#ifdef MULLION_DEBUG
    auto start = clock::now();
#endif
    cmd_queue.WaitForFrame(target);
#ifdef MULLION_DEBUG
    auto elapsed = clock::now() - start;
    lock.lock();
    cmd_queue.recording.present_latency_interval += elapsed;
    cmd_queue.recording.latency = cmd_queue.GetMaxLatency();
    lock.unlock();
#endif
    if (window_occluded && !no_wait)
      WaitOccluded(SyncInterval);
    if (diag::profile) {
      diag::Write(diag::Line("span", "present", "", GetCurrentThreadId(), began, diag::Now() - began));
      if (latency_)
        diag::LatencyPresented(latency_->handle());
    }

    return hr;
  };

#ifdef MULLION_DEBUG
  void UpdateStatistics(const FrameHistory &history) {
    auto &frame = history.last();
    auto stats = history.summary();
    auto ms = [](clock::duration time) {
      return std::min(std::chrono::duration<double, std::milli>(time).count(), 99.9);
    };
    hud.begin();
    hud.printLine(std::format("Commit: {:2} -{:4.1f} -{:4.1f}", std::min(frame.command_buffer_count, 99u),
                              ms(stats.commit), ms(stats.max_commit)));
    hud.printLine(std::format("Sync:   {:2} {:4.1f}  {:2} {:4.1f} {:2}", std::min(frame.recording.sync_count, 99u),
                              ms(stats.sync), std::min(stats.max_stalls, 99u), ms(stats.latency), frame.recording.latency));
    hud.printLine(std::format("Encode: {:4.1f}+{:4.1f}+{:4.1f}={:4.1f}", ms(stats.prepare),
                              ms(stats.flush - stats.drawable), ms(stats.drawable), ms(stats.prepare + stats.flush)));
    hud.printLine(std::format(
        "Render:{:3}+{:<3} Clear:{:3}+{:<2}", std::min(frame.render_pass_count - frame.render_pass_optimized, 999u),
        std::min(frame.render_pass_optimized, 999u), std::min(frame.clear_pass_count - frame.clear_pass_optimized, 999u),
        std::min(frame.clear_pass_optimized, 99u)
    ));
    const auto &info = frame.last_scaler_info;
    if (info.type != ScalerType::None) {
      if (info.type == ScalerType::Temporal)
        hud.printLine(std::format("MetalFX: Temporal {} {}", info.auto_exposure ? "AEXP" : "",
                                  info.motion_vector_highres ? "HMV" : ""));
      else
        hud.printLine("MetalFX: Spatial");
      hud.printLine(std::format("Scale: {:4}x{:4}->{:4}x{:4}", info.input_width, info.input_height,
                                info.output_width, info.output_height));
    }
    hud.end();
  }
#endif

  UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
    return 0;
  }

  MULLION_HOTPATCHABLE
  HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height,
                         DXGI_FORMAT Format, UINT SwapChainFlags,
                         const UINT *pCreationNodeMask,
                         IUnknown *const *ppPresentQueue) override {
    if (pCreationNodeMask || ppPresentQueue)
      return DXGI_ERROR_INVALID_CALL;
    return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
  }


private:
  D3D11_TEXTURE2D_DESC1 backbuffer_desc_;
  IMTLD3D11DeviceContext *device_context_;
  std::vector<Com<D3D11ResourceCommon, false>> backbuffers_;

  Rc<AsyncPresenter> async_presenter_;
  Rc<SpatialScaler> metalfx_scaler;
  Com<D3D11ResourceCommon> upscaled_backbuffer_;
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
  if (!pDesc->BufferCount || !FitsBufferCount(pDevice, pDesc->BufferCount))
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
  auto swapchain = Com<IDXGISwapChain1>::transfer(
      new MTLD3D11SwapChain(pFactory, pDevice, adapter.ptr(), hWnd, pDesc, pFullscreenDesc)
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
