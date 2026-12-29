#pragma once
#include <cstring>
#include "Metal.hpp"
#include "dxgi.h"
#include "log/log.hpp"
#include "mullion_buffer.hpp"
#include "mullion_command.hpp"
#include "mullion_gamma_ramp.hpp"
#include "mullion_render_pass.hpp"
#include "rc/util_rc.hpp"
#include "thread.hpp"
#include "winemetal.h"
#include "wsi_platform.hpp"
#include <atomic>
#include <deque>
#include <memory>

namespace mullion {

// a copy the runtime makes from the previous frame onto the one a flip model swap chain presents: its destination,
// and its source's offset from it
struct PresentCopy {
  RECT to;
  POINT from;
};

// how a back buffer is put on its target: the part of it that is presented, from its origin, as a fraction of each
// side; the target's size over the picture's, 1 for a picture stretched over the target; the back buffer's place for
// a place in the picture (rows of a matrix, and what each adds), which turns a picture that the back buffer holds
// rotated; and the color around a picture smaller than the target. Metal aligns a vector to its size
struct MullionPresentation {
  alignas(2 * sizeof(float)) float source[2] = {1, 1};
  float scale[2] = {1, 1};
  alignas(4 * sizeof(float)) float turn[4] = {1, 0, 0, 1};
  float shift[2] = {0, 0};
  alignas(4 * sizeof(float)) float background[4] = {0, 0, 0, 1};

  // all of a back buffer as it is, over all of the target
  bool
  plain() const {
    static constexpr float whole[] = {1, 1, 1, 1, 1, 0, 0, 1, 0, 0};
    return !memcmp(source, whole, sizeof(source)) && !memcmp(scale, whole + 2, sizeof(scale)) &&
           !memcmp(turn, whole + 4, sizeof(turn)) && !memcmp(shift, whole + 8, sizeof(shift));
  }
};

struct MullionPresentMetadata {
  float edr_scale;
  float max_content_luminance;
  float max_display_luminance;
  MullionPresentation presentation;
};

inline bool
EncodePresentPass(
    auto cmdbuf, WMT::Texture target, WMT::Texture frame, const WMT::Texture *gamma,
    const MullionPresentMetadata &metadata, WMT::RenderPipelineState pipeline, const WMTLayerProps &layer,
    RenderPassCommands<CommandModel::Implicit> &batch, auto waits, auto updates, WMT::Fence window_fence = {}
) {
  WMTRenderPassInfo info;
  WMT::InitializeRenderPassInfo(info);
  info.colors[0].load_action = WMTLoadActionDontCare;
  info.colors[0].store_action = WMTStoreActionStore;
  info.colors[0].texture = target;

  constexpr bool metal4 = std::same_as<decltype(cmdbuf), WMT::Metal4CommandBuffer>;
  waits([&](WMT::Fence fence) { batch.Wait(fence, WMTRenderStageFragment); });
  if constexpr (metal4)
    if (window_fence)
      batch.Wait(window_fence, WMTRenderStageFragment);
  wmtcmd_render_draw draw{
      .type = WMTRenderCommandDraw, .primitive_type = WMTPrimitiveTypeTriangle, .vertex_count = 3, .instance_count = 1
  };
  wmtcmd_render_setviewport viewport{
      .type = WMTRenderCommandSetViewport, .next = {&draw},
      .viewport = {0, 0, layer.drawable_width, layer.drawable_height, 0, 1}
  };
  wmtcmd_render_setpso pso{.type = WMTRenderCommandSetPSO, .next = {&viewport}, .pso = pipeline};
  wmtcmd_render_setbytes data{
      .type = WMTRenderCommandSetFragmentBytes, .next = {&pso}, .bytes = {&metadata}, .length = sizeof(metadata)
  };
  wmtcmd_render_settexture lut{.type = WMTRenderCommandSetFragmentTexture, .next = {&data}, .index = 1};
  wmtcmd_render_settexture image{.type = WMTRenderCommandSetFragmentTexture, .next = {&data}, .texture = frame};
  if (gamma) {
    lut.texture = *gamma;
    image.next.set(&lut);
  }
  batch.SingleUse(image, draw.next);
  updates([&](WMT::Fence fence) { batch.Update(fence, WMTRenderStageFragment); });
  if constexpr (metal4)
    if (window_fence)
      batch.Update(window_fence, WMTRenderStageFragment);
  if constexpr (metal4) {
    // allocation can fail while binding fragment data, even after creating the encoder.
    WMTSampleBufferAttachmentInfo sample{};
    batch.Encode(cmdbuf, info, sample);
    return !cmdbuf.error();
  } else {
    auto encoder = cmdbuf.renderCommandEncoder(info);
    if (!encoder)
      return false;
    encoder.encodeCommands(batch.Before(nullptr));
    encoder.endEncoding();
    return true;
  }
}

class Presenter final : public RcObject<Presenter> {
public:
  // without a layer (a Wine whose winemac.drv hides the Metal view exports), frames reach `window` through GDI; with
  // neither (a composition swap chain), nothing is shown
  Presenter(
      WMT::Device device, WMT::MetalLayer layer, InternalCommandLibrary &lib, float scale_factor, uint8_t sample_count,
      HWND window
  );

  bool changeLayerProperties(
      DXGI_FORMAT format, WMTColorSpace colorspace, double width, double height, uint8_t sample_count, WMTSize shown
  );

  bool changeLayerColorSpace(WMTColorSpace colorspace);

  void changeGammaRamp(const MullionGammaRamp *gamma_ramp);

  // whether the back buffer holds linear values, which its format does not say
  void
  changeLinearContent(bool linear) {
    if (linear_content_ != linear)
      pso_valid.clear();
    linear_content_ = linear;
  }

  class PresentState {
  public:
    uint64_t present_id;
    MullionPresentMetadata metadata;
    WMTLayerProps layer_props;
    WMTColorSpace colorspace;
    WMT::Reference<WMT::Texture> gamma_lut;
    WMT::Reference<WMT::RenderPipelineState> pipeline;
  };

  PresentState synchronizeLayerProperties(uint64_t present_id);

  bool
  hasLayer() const {
    return bool(layer_);
  }

  // borrowed from the caller's autorelease pool. a timeout skips this frame
  WMT::MetalDrawable acquireDrawable(const PresentState &state);

  void
  schedule(auto &cmdbuf, WMT::MetalDrawable drawable, uint64_t number, double after) {
    drawable.countPresent(statistics_, number);
    if (after > 0)
      cmdbuf.presentDrawableAfterMinimumDuration(drawable, after);
    else
      cmdbuf.presentDrawable(drawable);
  }

  InternalCommandLibrary &
  library() {
    return lib_;
  }

  WMT::Device
  device() const {
    return device_;
  }

  // where a MetalFX scaler upscales `input` to: the layer's size on screen, in pixels, so a frame is shown at the
  // display's (in fullscreen) or the window's resolution. false while the layer has no size, or one smaller than the
  // input (the caller upscales by its factor then)
  bool upscaleOutputSize(uint32_t input_width, uint32_t input_height, uint32_t &width, uint32_t &height);

  // how later frames are put on the target (the swap chain's settings)
  void
  changePresentation(const MullionPresentation &presentation) {
    presentation_ = presentation;
  }

  template <typename CommandBuffer, typename Surface>
  bool
  encodeCommands(
      CommandBuffer cmdbuf, WMT::Texture backbuffer, const PresentState &state,
      std::span<wmtcmd_render_fence_op> fences, auto waits, auto updates, uint64_t seq_id, unsigned *encoder_count,
      Surface surface, double after = 0
  ) {
    constexpr bool slot = std::same_as<Surface, WMT::Texture>;
    WMT::Texture target;
    if constexpr (slot)
      target = surface;
    else
      target = renderTarget(surface, state, std::same_as<CommandBuffer, WMT::Metal4CommandBuffer>);
    if (!target)
      return false;

    RenderPassCommands<CommandModel::Implicit> batch(fences, {});
    if (encoder_count)
      if (auto label = presentLabel(seq_id, *encoder_count, target))
        batch.Label(label);
    if (!EncodePresentPass(
            cmdbuf, target, backbuffer, &state.gamma_lut, state.metadata, state.pipeline, state.layer_props,
            batch, waits, updates, window_fence_
        )) {
      if constexpr (!slot) {
        if (!surface)
          dropWindow("could not create the window render encoder");
        else
          Logger::err("could not create the drawable render encoder");
      }
      return false;
    }

    if (encoder_count)
      (*encoder_count)++;
    if constexpr (!slot) {
      if (surface)
        schedule(cmdbuf, surface, state.present_id, after);
      else
        readToWindow(cmdbuf, state, encoder_count);
    }
    return true;
  }

  // draws the oldest frame encoded without a layer, at least `after` seconds after the previous one (as
  // presentDrawableAfterMinimumDuration does); call it once that frame's command buffer has completed. without a
  // window (a composition swap chain) it only waits
  void drawToWindow(double after);

  // the frames shown (IDXGISwapChain::GetFrameStatistics), counting refreshes at `refresh_rate` since the presenter
  // was made
  HRESULT frameStatistics(DXGI_FRAME_STATISTICS *stats, double refresh_rate);

private:
  WMT::Texture dropWindow(const char *reason);
  WMT::Texture renderTarget(WMT::MetalDrawable drawable, const PresentState &state, bool metal4);
  static WMT::String presentLabel(uint64_t seq_id, unsigned index, WMT::Texture target);
  template <typename CommandBuffer>
  void readToWindow(CommandBuffer cmdbuf, const PresentState &state, unsigned *encoder_count);
  void buildRenderPipelineState(bool is_pq, bool with_hdr_metadata, bool is_ms, bool gamma_enable);

  WMT::Device device_;
  WMT::MetalLayer layer_;
  InternalCommandLibrary &lib_;
  WMTLayerProps layer_props_;
  double native_contents_scale_ = 1.0;
  uint32_t sample_count_;
  WMTColorSpace colorspace_ = WMTColorSpaceSRGB;
  DXGI_FORMAT source_format_ = DXGI_FORMAT_UNKNOWN;
  uint64_t display_setting_version_ = 0;
  WMTColorSpace display_colorspace_ = WMTColorSpaceSRGB;
  WMTColorSpace presented_colorspace_ = WMTColorSpaceSRGB;
  WMTHDRMetadata display_hdr_metadata_;
  WMTEDRValue display_edr_value_{0.0, 1.0};
  MullionPresentation presentation_;
  uint64_t gamma_version_ = 0;
  bool linear_content_ = false;
  bool size_matched_ = false;
  std::array<float, MULLION_GAMMA_CP_COUNT * 4> gamma_lut_rgba_;
  WMT::Reference<WMT::Texture> gamma_lut_texture_;
  WMT::Reference<WMT::RenderPipelineState> present_blit_;
  WMT::Reference<WMT::RenderPipelineState> present_scale_;
  std::atomic_flag pso_valid = 0;
  HWND window_;
  struct WindowTarget {
    WMT::Reference<WMT::Texture> texture;
    uint32_t width, height;
  } window_target_{};
  WMT::Reference<WMT::Fence> window_fence_;
  struct WindowFrame {
    // placed here: a 32-bit process reads no memory Metal allocates
    BufferPages pixels;
    WMT::Reference<WMT::Buffer> buffer;
    uint32_t width, height;
    uint64_t number;
  };
  WMT::Reference<WMT::PresentStatistics> statistics_ = WMT::MakePresentStatistics();
  // the frames encoded
  std::deque<WindowFrame> window_frames_;
  std::chrono::steady_clock::time_point window_due_;
  mullion::mutex window_mutex_;
};
} // namespace mullion
