#include "mullion_scaler.hpp"
#include "log/log.hpp"
#include "config/config.hpp"

namespace mullion {

Rc<SpatialScaler>
SpatialScaler::Create(WMT::Device device, const WMTFXSpatialScalerInfo &info, bool metal4) {
  auto scaler = metal4 ? device.newSpatialScaler4(info) : device.newSpatialScaler(info);
  if (!scaler)
    return nullptr;
  return new SpatialScaler(std::move(scaler), device.newFence());
}

Rc<TemporalScaler>
TemporalScaler::Create(WMT::Device device, const WMTFXTemporalScalerInfo &info, bool metal4) {
  auto make = [&](const WMTFXTemporalScalerInfo &of) {
    return metal4 ? device.newTemporalScaler4(of) : device.newTemporalScaler(of);
  };
  // metalfx.jitteredMotionVectors says so for an application that does not: one whose motion vectors carry the jitter
  // and whose DLSS flags leave NVSDK_NGX_DLSS_Feature_Flags_MVJittered out, which shakes what moves. none is known
  static const bool always = Config::getInstance().getOption<bool>("metalfx.jitteredMotionVectors", false);
  auto asked = info;
  asked.jittered_motion_vectors |= always;
  auto scaler = make(asked);
  if (!scaler && asked.jittered_motion_vectors) {
    auto plain = info;
    plain.jittered_motion_vectors = false;
    if ((scaler = make(plain))) {
      static std::atomic_flag warned;
      if (!warned.test_and_set())
        WARN("MetalFX: this macOS does not take the jitter out of motion vectors; they are read as they are");
    }
  }
  if (!scaler)
    return nullptr;
  return new TemporalScaler(std::move(scaler), device.newFence());
}

Rc<DenoisedScaler>
DenoisedScaler::Create(WMT::Device device, const WMTFXDenoisedScalerInfo &info, bool metal4) {
  auto scaler = device.newDenoisedScaler(info, metal4);
  if (!scaler)
    return nullptr;
  return new DenoisedScaler(std::move(scaler), device.newFence());
}

Rc<FrameInterpolator>
FrameInterpolator::Create(WMT::Device device, const WMTFXFrameInterpolatorInfo &info, bool metal4) {
  auto interpolator = device.newFrameInterpolator(info, metal4);
  if (!interpolator)
    return nullptr;
  return new FrameInterpolator(std::move(interpolator), device.newFence());
}

} // namespace mullion
