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
#include "dxgi_swapchain.hpp"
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

namespace mullion {

class MTLD3D12SwapChain final : public SwapChain<MTLD3D12Device> {
  Com<MTLD3D12CommandQueue> queue_;
  uint64_t dump_id_ = 0;
  // the back buffer the next Present shows
  UINT current_buffer_ = 0;
  D3D12_RESOURCE_DESC backbuffer_desc_;
  // Presents that went ahead without a frame's count (PresentFrame)
  uint32_t latency_owed_ = 0;
  // MetalFX spatial upscaling (d3d12.metalSpatialUpscale, or d3d11's when d3d12 has none): the shown buffer goes
  // through `metalfx_scaler_` into `upscaled_`, scale_factor times its size
  bool metalfx_ = false;
  Rc<SpatialScaler> metalfx_scaler_;
  WMT::Reference<WMT::Texture> upscaled_;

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

  InternalCommandLibrary lib;

public:
  MTLD3D12SwapChain(
      IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, IDXGIAdapter *pAdapter, MTLD3D12CommandQueue *pQueue, HWND hWnd,
      const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc
  ) :
      SwapChain(pFactory, pDevice, pAdapter, hWnd, pDesc, pFullscreenDesc),
      queue_(pQueue),
      lib(pDevice->GetMTLDevice()) {

    if (!dump_frames.empty()) {
      static std::atomic_uint64_t next_id = 0;
      dump_id_ = ++next_id;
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

    preferred_max_frame_rate = Config::getInstance().getOption<int>("d3d12.preferredMaxFrameRate", 0);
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

  void
  LayerChanged() final {
    // TODO(d3d12): flush command queue
  }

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
    if (presenter->changeLayerProperties(desc_.Format, target_color_space, width, height, desc_.SampleDesc.Count))
      LayerChanged();
  };

  HRESULT
  PresentFrame(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS *pPresentParameters) final {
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
  Com<IDXGIAdapter> adapter;
  if (FAILED(pDevice->GetAdapter(IID_PPV_ARGS(&adapter))))
    return FAIL(E_FAIL);
  auto swapchain = Com<MTLD3D12SwapChain>::transfer(
      new MTLD3D12SwapChain(pFactory, pDevice, adapter.ptr(), pQueue, hWnd, pDesc, pFullscreenDesc)
  );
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
