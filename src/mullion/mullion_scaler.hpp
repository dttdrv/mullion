#pragma once
#include "mullion_api.hpp"

#include "Metal.hpp"
#include "mullion_texture.hpp"
#include "rc/util_rc.hpp"
#include "thread.hpp"

namespace mullion {

class SpatialScaler : public RcObject<SpatialScaler> {
public:
  MULLION_API SpatialScaler(WMT::Device device, const WMTFXSpatialScalerInfo &info);
  const uint32_t output_width, output_height;

  WMT::FXSpatialScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXSpatialScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
};

class TemporalScaler : public RcObject<TemporalScaler> {
public:
  // the current size and the last two used by dynamic resolution
  static constexpr size_t kKept = 2;

  struct Inputs {
    WMTPixelFormat color, output, depth, motion;
    uint32_t input_width, input_height, output_width, output_height;
    bool auto_exposure, jittered;
    WMTPixelFormat reactive = WMTPixelFormatInvalid;
    bool output_motion = false;
    bool operator==(const Inputs &) const = default;
    MULLION_API WMTFXTemporalScalerInfo describe(const WMTFXTemporalScalerSupport &) const;
  };

  // what a scaler and the textures written for it are made for
  struct Key {
    Inputs inputs;
    // the size of the motion vectors a pass writes for the scaler, 0 where it reads the game's own
    uint32_t pass_width, pass_height;
    // those are brought from another resolution, and so is the depth, to the color's
    bool display_motion, resize_depth;
    bool operator==(const Key &) const = default;
  };

  static MULLION_API HRESULT create(WMT::Device, const WMTFXTemporalScalerInfo &, Rc<TemporalScaler> &);

  class Preparation : public RcObject<Preparation> {
    Rc<TemporalScaler> scaler_;
    std::atomic<HRESULT> status_{E_PENDING};
    thread worker_;

  public:
    MULLION_API Preparation(WMT::Device, const WMTFXTemporalScalerInfo &);
    MULLION_API ~Preparation();
    HRESULT status() const { return status_.load(std::memory_order_acquire); }
    bool failed() const {
      auto result = status();
      return result != E_PENDING && FAILED(result);
    }
    HRESULT wait();
    MULLION_API HRESULT resolve(Rc<TemporalScaler> &);
  };

  WMT::FXTemporalScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  MULLION_API TemporalScaler(WMT::Device, const WMTFXTemporalScalerInfo &);
  WMT::Reference<WMT::FXTemporalScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
};

inline bool
UpscaleImage(const Texture *texture) {
  return texture && texture->textureType() == WMTTextureType2D && texture->sampleCount() == 1;
}

inline bool
UpscaleSize(const Texture *texture, const Texture *reference) {
  return UpscaleImage(texture) && texture->width() == reference->width() && texture->height() == reference->height();
}

// how a frame's textures reach MetalFX's temporal scaler
struct TemporalUpscale {
  TemporalScaler::Key key;
  // the formats the game's depth and motion vectors are read through, by the scaler or by the passes before it
  WMTPixelFormat depth_format, motion_format;
};

// `asked`: the inputs the game sets itself, its `output_motion` whether it marks the motion vectors as at the output's
// resolution. none where the motion vectors cannot be read
MULLION_API std::optional<TemporalUpscale> ChooseTemporalUpscale(
    const Texture *color, const Texture *output, const Texture *depth, const Texture *motion,
    const TemporalScaler::Inputs &asked, const WMTFXTemporalScalerSupport &support
);

// the kernels of the passes that write a scaler's motion vectors, in pixels, and its depth, and what they write
constexpr auto kUpscaleMotionKernel = "cs_downscale_dilated_mv";
constexpr auto kUpscaleDepthKernel = "cs_resize_upscale_depth";
MULLION_API WMTTextureInfo UpscaleInputInfo(WMTPixelFormat format, uint32_t width, uint32_t height);

// MetalFX temporal denoised upscaling (MTLFXTemporalDenoisedScaler)
class DenoisedScaler : public RcObject<DenoisedScaler> {
public:
  MULLION_API DenoisedScaler(WMT::Device device, const WMTFXDenoisedScalerInfo &info);

  WMT::FXDenoisedScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXDenoisedScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
};

// MetalFX frame interpolation (MTLFXFrameInterpolator)
class FrameInterpolator : public RcObject<FrameInterpolator> {
public:
  MULLION_API FrameInterpolator(WMT::Device device, const WMTFXFrameInterpolatorInfo &info);

  WMT::FXFrameInterpolator interpolator() {
    return interpolator_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXFrameInterpolator> interpolator_;
  WMT::Reference<WMT::Fence> fence_;
};

} // namespace mullion
