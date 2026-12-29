#include "mullion_scaler.hpp"
#include "log/log.hpp"
#include "config/config.hpp"
#include "util_env.hpp"

namespace mullion {

SpatialScaler::SpatialScaler(WMT::Device device, const WMTFXSpatialScalerInfo &info, bool metal4) {
  scaler_ = device.newSpatialScaler(info, metal4);
  fence_ = device.newFence();
};

WMTFXTemporalScalerInfo
TemporalScaler::Inputs::describe(const WMTFXTemporalScalerSupport &support) const {
  WMTFXTemporalScalerInfo info{};
  info.color_format = color;
  info.output_format = output;
  info.depth_format = depth;
  info.motion_format = motion;
  info.input_width = input_width;
  info.input_height = input_height;
  info.output_width = output_width;
  info.output_height = output_height;
  info.input_content_min_scale = support.input_content_min_scale;
  info.input_content_max_scale = support.input_content_max_scale;
  info.auto_exposure = auto_exposure;
  info.input_content_properties_enabled = true;
  // switching from MetalFX's interim pipelines can change even a repeated reset sequence (macOS 26.5)
  info.requires_synchronous_initialization = true;
  info.jittered_motion_vectors = jittered;
  info.reactive_mask_format = reactive;
  info.output_resolution_motion_vectors = output_motion;
  return info;
}

TemporalScaler::Preparation::Preparation(WMT::Device device, const WMTFXTemporalScalerInfo &info, bool metal4)
    : worker_([this, device = WMT::Reference<WMT::Device>(device), info, metal4] {
        HRESULT result;
        try {
          env::setThreadName("mullion-metalfx-warm");
          result = create(device, info, metal4, scaler_);
        } catch (const std::bad_alloc &) {
          result = E_OUTOFMEMORY;
        } catch (const std::exception &) {
          result = E_FAIL;
        }
        status_.store(result, std::memory_order_release);
        status_.notify_all();
      }) {}

TemporalScaler::Preparation::~Preparation() {
  worker_.join();
}

HRESULT
TemporalScaler::Preparation::wait() {
  if (auto result = status(); result != E_PENDING)
    return result;
  status_.wait(E_PENDING, std::memory_order_acquire);
  return status();
}

HRESULT
TemporalScaler::Preparation::resolve(Rc<TemporalScaler> &out) {
  auto result = wait();
  out = scaler_;
  return result;
}

HRESULT
TemporalScaler::create(WMT::Device device, const WMTFXTemporalScalerInfo &info, bool metal4, Rc<TemporalScaler> &out) {
  Rc<TemporalScaler> made = new TemporalScaler(device, info, metal4);
  if (!made->scaler_)
    return E_FAIL;
  if (!made->fence_)
    return E_OUTOFMEMORY;
  out = std::move(made);
  return S_OK;
}

TemporalScaler::TemporalScaler(WMT::Device device, const WMTFXTemporalScalerInfo &info, bool metal4) {
  // metalfx.jitteredMotionVectors says so for an application that does not: one whose motion vectors carry the jitter
  // and whose DLSS flags leave NVSDK_NGX_DLSS_Feature_Flags_MVJittered out, which shakes what moves. none is known
  static const bool always = Config::getInstance().getOption<bool>("metalfx.jitteredMotionVectors", false);
  auto asked = info;
  asked.jittered_motion_vectors |= always;
  scaler_ = device.newTemporalScaler(asked, metal4);
  if (!scaler_ && asked.jittered_motion_vectors) {
    auto plain = info;
    plain.jittered_motion_vectors = false;
    if ((scaler_ = device.newTemporalScaler(plain, metal4))) {
      static std::atomic_flag warned;
      if (!warned.test_and_set())
        WARN("MetalFX: this macOS does not take the jitter out of motion vectors; they are read as they are");
    }
  }
  if (scaler_)
    fence_ = device.newFence();
}

DenoisedScaler::DenoisedScaler(WMT::Device device, const WMTFXDenoisedScalerInfo &info, bool metal4) {
  scaler_ = device.newDenoisedScaler(info, metal4);
  fence_ = device.newFence();
}

FrameInterpolator::FrameInterpolator(WMT::Device device, const WMTFXFrameInterpolatorInfo &info, bool metal4) {
  interpolator_ = device.newFrameInterpolator(info, metal4);
  fence_ = device.newFence();
}

} // namespace mullion
