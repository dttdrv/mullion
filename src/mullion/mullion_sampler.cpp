#include "mullion_sampler.hpp"
#include "winemetal.h"
#include "airconv_public.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <unordered_map>
#include <utility>
#include "log/log.hpp"
#include "thread.hpp"

namespace mullion {

// Metal holds maxArgumentBufferSamplerCount distinct samplers ("unique argument buffer samplers per app") and the
// ones past it sample wrong with no error (measured on an M1 Pro). an id Metal gives again is the slot it reuses, so
// the ids seen count the slots taken. past them a sampler is the held one of its filters, address modes, border and
// comparison and reduction whose LOD clamps are nearest, then its anisotropy: a clamp picks the mip read, anisotropy only its taps
static WMT::Reference<WMT::SamplerState>
NewState(WMT::Device device, WMTSamplerInfo &info) {
  static mullion::mutex mutex;
  static std::unordered_map<uint64_t, WMTSamplerInfo> held;
  std::lock_guard<mullion::mutex> lock(mutex);
  if (held.size() < device.maxArgumentBufferSamplerCount()) {
    auto state = device.newSamplerState(info);
    if (state)
      held.emplace(info.gpu_resource_id, info);
    return state;
  }
  auto apart = [&](const WMTSamplerInfo &other) {
    return std::pair(std::abs(other.lod_min_clamp - info.lod_min_clamp) + std::abs(other.lod_max_clamp - info.lod_max_clamp),
                     std::abs(std::countr_zero(other.max_anisotroy) - std::countr_zero(info.max_anisotroy)));
  };
  const WMTSamplerInfo *nearest = nullptr;
  for (auto &[id, other] : held) {
    if (other.min_filter == info.min_filter && other.mag_filter == info.mag_filter && other.mip_filter == info.mip_filter &&
        other.r_address_mode == info.r_address_mode && other.s_address_mode == info.s_address_mode &&
        other.t_address_mode == info.t_address_mode && other.border_color == info.border_color &&
        other.compare_function == info.compare_function && other.normalized_coords == info.normalized_coords &&
        other.reduction_mode == info.reduction_mode && other.force_cube_seams == info.force_cube_seams &&
        other.lod_average == info.lod_average && other.support_argument_buffers == info.support_argument_buffers &&
        (!nearest || apart(other) < apart(*nearest)))
      nearest = &other;
  }
  static bool past, unmatched;
  if (!(nearest && apart(*nearest) == std::pair(0.0f, 0)) && !std::exchange(past, true))
    WARN("Sampler: past the ", held.size(), " distinct samplers Metal holds; newer ones are the nearest held");
  if (nearest)
    info = *nearest;
  else if (!std::exchange(unmatched, true))
    WARN("Sampler: no held sampler has the filters and address modes of a newer one, which samples wrong");
  return device.newSamplerState(info);
}

// whether the device's samplers reduce as their reductionMode says: Metal ignores the mode unless the min, mag and mip
// filters are all linear (MTLSamplerDescriptor.reductionMode), and an M4 (Apple9, macOS 27.2) ignores it always. the
// bridge measures each device once, when its first sampler that reduces is made
static bool
NativeReduction(WMT::Device device) {
  bool honoured = device.supportsSamplerReduction();
  static std::atomic<bool> said = false;
  if (!said.exchange(true))
    Logger::info(str::format("Sampler: Metal's reductionMode ", honoured ? "is" : "is not",
                             " honoured; minimum and maximum filters are ",
                             honoured ? "Metal's where every filter is linear" : "emulated in shaders"));
  return honoured;
}

Rc<Sampler>
Sampler::createSampler(
    WMT::Device device, const WMTSamplerInfo &info, float lod_bias, const float *border_color, unsigned reduction
) {
  Rc<Sampler> ret = new Sampler();
  // Metal's nearest mip filter takes the lower of two equally near mips, D3D's the upper one (D3D11.3 7.18.10), which a
  // step more of LOD gives, in the bias and in the clamps after it. the step also ends magnification earlier, so both
  // filters have to be the same, and a bias makes an anisotropic sample take gradients (SampleImplicit): those samplers
  // keep Metal's mip
  bool up = info.mip_filter == WMTSamplerMipFilterNearest && info.min_filter == info.mag_filter &&
            info.max_anisotroy <= 1;
  // the GPU keeps LOD clamps as 0 to 14 in steps of 1/64, rounded down, and anisotropy as a power of two: samplers
  // that differ only within one step share one Metal sampler
  auto step = [up](float lod) {
    return std::min(std::floor(std::clamp(lod, 0.0f, 14.0f) * 64.0f) + (up ? 1.0f : 0.0f), 14.0f * 64.0f) / 64.0f;
  };
  WMTSamplerInfo capped = info;
  capped.lod_min_clamp = step(capped.lod_min_clamp);
  capped.lod_max_clamp = step(capped.lod_max_clamp);
  capped.max_anisotroy = std::bit_ceil(std::max(capped.max_anisotroy, 1u));
  // a minimum or maximum filter is Metal's own where the device honours it, otherwise the shader's
  // (SM50_SAMPLER_REDUCTION). a custom border is two Metal samples mixed by the border's weight, which only an
  // average has: the shader reduces with that border itself
  bool native = reduction != SM50_SAMPLER_REDUCTION_NONE && !border_color &&
                info.min_filter == WMTSamplerMinMagFilterLinear &&
                info.mag_filter == WMTSamplerMinMagFilterLinear && info.mip_filter == WMTSamplerMipFilterLinear &&
                NativeReduction(device);
  capped.reduction_mode = !native                                    ? WMTSamplerReductionModeWeightedAverage
                          : reduction == SM50_SAMPLER_REDUCTION_MINIMUM ? WMTSamplerReductionModeMinimum
                                                                     : WMTSamplerReductionModeMaximum;
  // a 2D sampler is the same with or without the cube flag
  const bool cube_seams = capped.force_cube_seams;
  capped.force_cube_seams = false;
  ret->info_ = capped;

  ret->sampler_state = NewState(device, ret->info_);
  if (!ret->sampler_state) {
    return nullptr;
  }
  ret->sampler_state_handle = ret->info_.gpu_resource_id;

  WMTSamplerInfo cube_sampler_info = capped;
  if (cube_seams) {
    // Direct3D 9's cube: each face filtered on its own and clamped to its edge (DXVK d3d9_device.cpp BindSampler)
    cube_sampler_info.force_cube_seams = true;
    cube_sampler_info.s_address_mode = WMTSamplerAddressModeClampToEdge;
    cube_sampler_info.t_address_mode = WMTSamplerAddressModeClampToEdge;
    cube_sampler_info.r_address_mode = WMTSamplerAddressModeClampToEdge;
  } else if (cube_sampler_info.min_filter == WMTSamplerMinMagFilterLinear &&
      cube_sampler_info.mag_filter == WMTSamplerMinMagFilterLinear) {
    cube_sampler_info.s_address_mode = WMTSamplerAddressModeClampToBorderColor;
    cube_sampler_info.t_address_mode = WMTSamplerAddressModeClampToBorderColor;
    cube_sampler_info.r_address_mode = WMTSamplerAddressModeClampToBorderColor;
  } else {
    cube_sampler_info.s_address_mode = WMTSamplerAddressModeClampToEdge;
    cube_sampler_info.t_address_mode = WMTSamplerAddressModeClampToEdge;
    cube_sampler_info.r_address_mode = WMTSamplerAddressModeClampToEdge;
  }
  ret->sampler_state_cube = NewState(device, cube_sampler_info);
  if (!ret->sampler_state_cube) {
    return nullptr;
  }
  ret->sampler_state_cube_handle = cube_sampler_info.gpu_resource_id;
  if (border_color) {
    WMTSamplerInfo white_info = capped;
    white_info.border_color = WMTSamplerBorderColorOpaqueWhite;
    ret->sampler_state_white = NewState(device, white_info);
    if (!ret->sampler_state_white)
      return nullptr;
    ret->sampler_state_white_handle = white_info.gpu_resource_id;
    std::copy_n(border_color, 4, ret->border_color);
  }
  constexpr uint64_t field_max = (1 << SM50_SAMPLER_METADATA_LOD_BITS) - 1;
  auto field = [](float lod) {
    return (uint64_t)std::lround(std::clamp(std::ldexp(lod, SM50_SAMPLER_METADATA_LOD_FRACTION_BITS), 0.0f, (float)field_max));
  };
  // both of Metal's borders are one mode to a shader that only needs to know where a coordinate lands
  auto address = [](WMTSamplerAddressMode mode) {
    return mode == WMTSamplerAddressModeClampToBorderColor ? SM50_SAMPLER_ADDRESS_BORDER : (uint64_t)mode;
  };
  auto bias = (uint16_t)(int16_t)std::lround(std::clamp(
      std::ldexp(lod_bias, SM50_SAMPLER_METADATA_LOD_FRACTION_BITS) + (up ? SM50_SAMPLER_LOD_STEP : 0),
      (float)INT16_MIN, (float)INT16_MAX
  ));
  if (!native && reduction != SM50_SAMPLER_REDUCTION_NONE)
    ret->emulations |= SM50_SHADER_FLAG_NO_MINMAX_FILTER;
  if (info.min_filter != WMTSamplerMinMagFilterLinear && info.mag_filter != WMTSamplerMinMagFilterLinear &&
      (info.compare_function == WMTCompareFunctionEqual || info.compare_function == WMTCompareFunctionNotEqual))
    ret->emulations |= SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO;
  if (info.max_anisotroy > 1) {
    ret->emulations |= SM50_SHADER_FLAG_NO_ANISO_BIAS;
    if (bias)
      ret->emulations |= SM50_SHADER_FLAG_NO_BIASED_ANISO;
  }
  ret->metadata = bias | uint64_t(info.min_filter == WMTSamplerMinMagFilterLinear) << SM50_SAMPLER_METADATA_MIN_LINEAR |
                  uint64_t(info.mag_filter == WMTSamplerMinMagFilterLinear) << SM50_SAMPLER_METADATA_MAG_LINEAR |
                  uint64_t(info.mip_filter == WMTSamplerMipFilterLinear) << SM50_SAMPLER_METADATA_MIP_LINEAR |
                  (uint64_t)info.max_anisotroy << SM50_SAMPLER_METADATA_ANISOTROPY |
                  uint64_t(native ? SM50_SAMPLER_REDUCTION_NONE : reduction) << SM50_SAMPLER_METADATA_REDUCTION |
                  (uint64_t)address(info.r_address_mode) << SM50_SAMPLER_METADATA_ADDRESS_W |
                  uint64_t(up) << SM50_SAMPLER_METADATA_ROUNDS_MIPS_UP |
                  field(info.lod_min_clamp) << SM50_SAMPLER_METADATA_MIN_LOD |
                  (field_max - field(info.lod_max_clamp)) << SM50_SAMPLER_METADATA_MAX_LOD |
                  (uint64_t)info.compare_function << SM50_SAMPLER_METADATA_COMPARE |
                  (uint64_t)(address(info.s_address_mode) + SM50_SAMPLER_ADDRESS_COUNT * address(info.t_address_mode))
                      << SM50_SAMPLER_METADATA_ADDRESS;

  return ret;
};

} // namespace mullion
