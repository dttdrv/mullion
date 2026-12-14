#pragma once

#include "Metal.hpp"
#include "rc/util_rc.hpp"
#include "rc/util_rc_ptr.hpp"

namespace mullion {

class SpatialScaler : public RcObject<SpatialScaler> {
public:
  // metal4: a scaler for Metal 4 command buffers (MTL4FXSpatialScaler)
  static Rc<SpatialScaler> Create(WMT::Device device, const WMTFXSpatialScalerInfo &info, bool metal4 = false);

  WMT::FXSpatialScaler scaler() const noexcept {
    return scaler_;
  }

  WMT::Fence fence() const noexcept {
    return fence_;
  }

private:
  SpatialScaler(WMT::Reference<WMT::FXSpatialScaler> scaler, WMT::Reference<WMT::Fence> fence) noexcept
      : scaler_(std::move(scaler)), fence_(std::move(fence)) {}

  WMT::Reference<WMT::FXSpatialScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
};

class TemporalScaler : public RcObject<TemporalScaler> {
public:
  // metal4: a scaler for Metal 4 command buffers (MTL4FXTemporalScaler). motion vectors that hold jitter
  // (info.jittered_motion_vectors) have it taken out where MetalFX does that (macOS 27), and are read as they are
  // elsewhere
  static Rc<TemporalScaler> Create(WMT::Device device, const WMTFXTemporalScalerInfo &info, bool metal4 = false);

  WMT::FXTemporalScaler scaler() const noexcept {
    return scaler_;
  }

  WMT::Fence fence() const noexcept {
    return fence_;
  }

private:
  TemporalScaler(WMT::Reference<WMT::FXTemporalScaler> scaler, WMT::Reference<WMT::Fence> fence) noexcept
      : scaler_(std::move(scaler)), fence_(std::move(fence)) {}

  WMT::Reference<WMT::FXTemporalScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
};

// MetalFX temporal denoised upscaling (MTLFXTemporalDenoisedScaler)
class DenoisedScaler : public RcObject<DenoisedScaler> {
public:
  static Rc<DenoisedScaler> Create(WMT::Device device, const WMTFXDenoisedScalerInfo &info, bool metal4);

  WMT::FXDenoisedScaler scaler() const noexcept {
    return scaler_;
  }

  WMT::Fence fence() const noexcept {
    return fence_;
  }

private:
  DenoisedScaler(WMT::Reference<WMT::FXDenoisedScaler> scaler, WMT::Reference<WMT::Fence> fence) noexcept
      : scaler_(std::move(scaler)), fence_(std::move(fence)) {}

  WMT::Reference<WMT::FXDenoisedScaler> scaler_;
  WMT::Reference<WMT::Fence> fence_;
};

// MetalFX frame interpolation (MTLFXFrameInterpolator)
class FrameInterpolator : public RcObject<FrameInterpolator> {
public:
  static Rc<FrameInterpolator> Create(WMT::Device device, const WMTFXFrameInterpolatorInfo &info, bool metal4);

  WMT::FXFrameInterpolator interpolator() const noexcept {
    return interpolator_;
  }

  WMT::Fence fence() const noexcept {
    return fence_;
  }

private:
  FrameInterpolator(WMT::Reference<WMT::FXFrameInterpolator> interpolator, WMT::Reference<WMT::Fence> fence) noexcept
      : interpolator_(std::move(interpolator)), fence_(std::move(fence)) {}

  WMT::Reference<WMT::FXFrameInterpolator> interpolator_;
  WMT::Reference<WMT::Fence> fence_;
};

} // namespace mullion