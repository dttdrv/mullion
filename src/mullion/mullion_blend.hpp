#pragma once

#include "config/config.hpp"
#include "d3d12.h"
#include "mullion_format.hpp"
#include "mullion_state.hpp"
#include <bit>
#include <cfloat>

namespace mullion {

constexpr WMTColorWriteMask
RenderTargetWriteMask(WMTPixelFormat format, uint8_t mask) {
  // D3D's red to alpha are bits 0 to 3, Metal's are bits 3 to 0.
  if (!(format & WMTPixelFormatCustomSwizzle))
    return ToMetalWriteMask(mask);
  auto channels = RenderTargetChannels(format);
  unsigned stored = 0;
  for (unsigned i = 0; i < channels.size(); i++)
    if (mask & (1u << i))
      stored |= WMTColorWriteMaskRed >> channels[i];
  return WMTColorWriteMask(stored);
}

inline bool
DualSourceBlend(const auto &target) {
  auto second = [](uint32_t factor) {
    return factor >= D3D12_BLEND_SRC1_COLOR && factor <= D3D12_BLEND_INV_SRC1_ALPHA;
  };
  return target.BlendEnable && (second(target.SrcBlend) || second(target.DestBlend) || second(target.SrcBlendAlpha) ||
                                second(target.DestBlendAlpha));
}

// MIN and MAX ignore their own weights. dual-source blending changes the shader outputs (D3D11.3 17.1, 17.6).
inline bool
NormalizeBlendWeights(auto &target) {
  if (!target.BlendEnable)
    return false;
  auto ignores = [](uint32_t op) { return op == D3D12_BLEND_OP_MIN || op == D3D12_BLEND_OP_MAX; };
  constexpr auto one = static_cast<decltype(target.SrcBlend)>(D3D12_BLEND_ONE);
  bool rgb = ignores(target.BlendOp) && (target.SrcBlend != one || target.DestBlend != one);
  bool alpha = ignores(target.BlendOpAlpha) && (target.SrcBlendAlpha != one || target.DestBlendAlpha != one);
  if ((!rgb && !alpha) || DualSourceBlend(target))
    return false;
  if (rgb)
    target.SrcBlend = target.DestBlend = one;
  if (alpha)
    target.SrcBlendAlpha = target.DestBlendAlpha = one;
  return true;
}

inline bool
PreciseReplaceBlend() {
  static const bool precise = Config::getInstance().getOption<bool>("mullion.preciseReplaceBlend", true);
  return precise;
}

// source * 1 + destination * 0 in every channel written
inline bool
BlendReplaces(const WMTColorAttachmentBlendInfo &color) {
  auto replaces = [](WMTBlendOperation operation, WMTBlendFactor source, WMTBlendFactor destination) {
    return operation == WMTBlendOperationAdd && source == WMTBlendFactorOne && destination == WMTBlendFactorZero;
  };
  return (!(color.write_mask & ~WMTColorWriteMaskAlpha) ||
          replaces(color.rgb_blend_operation, color.src_rgb_blend_factor, color.dst_rgb_blend_factor)) &&
         (!(color.write_mask & WMTColorWriteMaskAlpha) ||
          replaces(color.alpha_blend_operation, color.src_alpha_blend_factor, color.dst_alpha_blend_factor));
}

// logic ops exclude both independent and fixed-function blending (D3D11.3 17.7)
template <typename Desc>
inline void
SetRenderTargetBlend(WMTColorAttachmentBlendInfo &color, Desc desc, SM50_SHADER_BLEND &shader, unsigned rt) {
  auto format = WMTPixelFormat(ORIGINAL_FORMAT(color.pixel_format));
  if (!desc.BlendEnable) {
    if (desc.LogicOpEnable && IsIntegerFormat(format)) {
      WMTClearColor high{FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX};
      SanitizeRTVClearColor(format, high);
      shader.mode = SM50_BLEND_LOGIC;
      shader.logic_op = desc.LogicOp;
      shader.logic_targets |= 1u << rt;
      unsigned channel = 0;
      for (double value : {high.r, high.g, high.b, high.a})
        shader.bits[rt][channel++] = std::bit_width(uint64_t(value));
    }
    return;
  }

  NormalizeBlendWeights(desc);
  color.blending_enabled = true;
  color.rgb_blend_operation = kBlendOpMap[desc.BlendOp];
  color.alpha_blend_operation = kBlendOpMap[desc.BlendOpAlpha];
  color.src_rgb_blend_factor = kBlendFactorMap[desc.SrcBlend];
  color.dst_rgb_blend_factor = kBlendFactorMap[desc.DestBlend];
  color.src_alpha_blend_factor = ToMetalAlphaBlendFactor(desc.SrcBlendAlpha);
  color.dst_alpha_blend_factor = ToMetalAlphaBlendFactor(desc.DestBlendAlpha);

  // a format without alpha reads its destination alpha as 1 into the blender (D3D11.3 19.3.4), where Metal reads the
  // channel it stores the format with; SourceAlphaSaturated is min(As, 1 - Ad) for color and 1 for alpha
  if (GET_SWIZZLE_ALPHA(color.pixel_format) == WMTTextureSwizzleOne)
    for (auto [factor, saturated] : {std::pair{&color.src_rgb_blend_factor, WMTBlendFactorZero},
                                     {&color.dst_rgb_blend_factor, WMTBlendFactorZero},
                                     {&color.src_alpha_blend_factor, WMTBlendFactorOne},
                                     {&color.dst_alpha_blend_factor, WMTBlendFactorOne}}) {
      if (*factor == WMTBlendFactorDestinationAlpha)
        *factor = WMTBlendFactorOne;
      else if (*factor == WMTBlendFactorOneMinusDestinationAlpha)
        *factor = WMTBlendFactorZero;
      else if (*factor == WMTBlendFactorSourceAlphaSaturated)
        *factor = saturated;
    }

  // SM50_BLEND_PRECISE takes fast math from the whole shader, for a NaN this blend would keep from the target
  if (!PreciseReplaceBlend() && BlendReplaces(color))
    return;

  // Metal can drop zero-weight products even when the float attachment preserves NaNs.
  if (color.write_mask) {
    auto storage = GetUIntClearWrite(format);
    if (storage == UIntClearWrite::Half || storage == UIntClearWrite::Float || storage == UIntClearWrite::SmallFloat)
      shader.mode = SM50_BLEND_PRECISE;
  }
}

} // namespace mullion
