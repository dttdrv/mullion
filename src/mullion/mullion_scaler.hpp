#pragma once

#include "Metal.hpp"
#include "thread.hpp"
#include <atomic>

namespace mullion {

class SpatialScaler {
public:
  void incRef();
  void decRef();

  // metal4: a scaler for Metal 4 command buffers (MTL4FXSpatialScaler)
  SpatialScaler(WMT::Device device, const WMTFXSpatialScalerInfo &info, bool metal4 = false);

  WMT::FXSpatialScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXSpatialScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

class TemporalScaler {
public:
  void incRef();
  void decRef();

  // the current size and the last two used by dynamic resolution
  static constexpr size_t kKept = 2;

  struct Inputs {
    WMTPixelFormat color, output, depth, motion;
    uint32_t input_width, input_height, output_width, output_height;
    bool auto_exposure, jittered;
    WMTPixelFormat reactive = WMTPixelFormatInvalid;
    bool output_motion = false;
    bool operator==(const Inputs &) const = default;
    WMTFXTemporalScalerInfo describe(const WMTFXTemporalScalerSupport &) const;
  };

  static HRESULT create(WMT::Device, const WMTFXTemporalScalerInfo &, bool metal4, Rc<TemporalScaler> &);

  class Preparation : public RcObject<Preparation> {
    Rc<TemporalScaler> scaler_;
    std::atomic<HRESULT> status_{E_PENDING};
    thread worker_;

  public:
    Preparation(WMT::Device, const WMTFXTemporalScalerInfo &, bool metal4);
    ~Preparation();
    HRESULT status() const { return status_.load(std::memory_order_acquire); }
    bool failed() const {
      auto result = status();
      return result != E_PENDING && FAILED(result);
    }
    HRESULT wait();
    HRESULT resolve(Rc<TemporalScaler> &);
  };

  WMT::FXTemporalScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  TemporalScaler(WMT::Device, const WMTFXTemporalScalerInfo &, bool metal4);
  WMT::Reference<WMT::FXTemporalScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

// MetalFX temporal denoised upscaling (MTLFXTemporalDenoisedScaler)
class DenoisedScaler {
public:
  void incRef();
  void decRef();

  DenoisedScaler(WMT::Device device, const WMTFXDenoisedScalerInfo &info, bool metal4);

  WMT::FXDenoisedScaler scaler() {
    return scaler_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXDenoisedScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

// MetalFX frame interpolation (MTLFXFrameInterpolator)
class FrameInterpolator {
public:
  void incRef();
  void decRef();

  FrameInterpolator(WMT::Device device, const WMTFXFrameInterpolatorInfo &info, bool metal4);

  WMT::FXFrameInterpolator interpolator() {
    return interpolator_;
  }

  WMT::Fence fence() {
    return fence_;
  }

private:
  WMT::Reference<WMT::FXFrameInterpolator> interpolator_;
  WMT::Reference<WMT::Fence> fence_;
  std::atomic<uint32_t> refcount_;
};

} // namespace mullion
