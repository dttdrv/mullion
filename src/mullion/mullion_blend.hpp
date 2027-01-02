#pragma once

#include "config/config.hpp"
#include "d3d12.h"
#include "ftl.hpp"
#include "mullion_format.hpp"
#include "mullion_state.hpp"
#include "util_hash.hpp"
#include "log/log.hpp"
#include <array>
#include <bit>
#include <cfloat>
#include <functional>
#include <type_traits>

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

// the normalized blend equation, independent of the attachment format and public state object
struct BlendTarget {
  uint8_t SrcBlend, DestBlend, BlendOp, SrcBlendAlpha, DestBlendAlpha, BlendOpAlpha, RenderTargetWriteMask;
  uint8_t BlendEnable : 1;
  uint8_t LogicOpEnable : 1;
  uint8_t LogicOp : 6;

  bool operator==(const BlendTarget &) const = default;
};
static_assert(std::has_unique_object_representations_v<BlendTarget>);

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

  if constexpr (!std::is_same_v<Desc, BlendTarget>)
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

class BlendBinding {
  std::array<BlendTarget, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> targets_{};
  bool independent_;

  uint32_t count(uint32_t attachments) const {
    return independent_ ? std::min<uint32_t>(attachments, targets_.size()) : 1;
  }

public:
  bool alpha_to_coverage, dual_source;

  explicit BlendBinding(const auto &desc)
      : independent_(desc.IndependentBlendEnable), alpha_to_coverage(desc.AlphaToCoverageEnable),
        dual_source(DualSourceBlend(desc.RenderTarget[0])) {
    for (unsigned i = 0; i < count(targets_.size()); ++i) {
      auto source = desc.RenderTarget[i];
      auto &target = targets_[i];
      target.RenderTargetWriteMask = source.RenderTargetWriteMask;
      if (source.BlendEnable) {
        NormalizeBlendWeights(source);
        target.BlendEnable = true;
        target.SrcBlend = source.SrcBlend;
        target.DestBlend = source.DestBlend;
        target.BlendOp = source.BlendOp;
        target.SrcBlendAlpha = source.SrcBlendAlpha;
        target.DestBlendAlpha = source.DestBlendAlpha;
        target.BlendOpAlpha = source.BlendOpAlpha;
      } else if (source.LogicOpEnable) {
        target.LogicOpEnable = true;
        target.LogicOp = source.LogicOp;
      }
    }
  }

  bool operator==(const BlendBinding &) const = default;

  uint64_t PipelineHash(uint32_t attachments) const {
    HashState hash;
    hash.add(unsigned(independent_) | unsigned(alpha_to_coverage) << 1 | unsigned(dual_source) << 2);
    for (unsigned i = 0; i < count(attachments); ++i)
      hash.add(std::hash<uint64_t>{}(std::bit_cast<uint64_t>(targets_[i])));
    return hash;
  }

  bool PipelineEqual(const BlendBinding *other, uint32_t attachments) const {
    return independent_ == other->independent_ && alpha_to_coverage == other->alpha_to_coverage &&
           dual_source == other->dual_source &&
           std::equal(targets_.begin(), targets_.begin() + count(attachments), other->targets_.begin());
  }

  struct Hash {
    size_t operator()(const BlendBinding &state) const { return state.PipelineHash(state.targets_.size()); }
  };

  SM50_SHADER_BLEND
  Apply(WMTColorAttachmentBlendInfo *colors, uint32_t count, uint32_t valid, const FormatCapabilities &caps) const {
    SM50_SHADER_BLEND blend{};
    for (uint32_t i = 0; i < count; ++i) {
      if (!(valid & (1u << i)))
        continue;
      const auto &target = targets_[independent_ ? i : 0];
      auto &color = colors[i];
      color.write_mask = RenderTargetWriteMask(color.pixel_format, target.RenderTargetWriteMask);
      if (color.pixel_format == WMTPixelFormatInvalid)
        continue;
      if (target.BlendEnable && !any_bit_set(caps[color.pixel_format] & FormatCapability::Blend)) {
        WARN("Blending is enabled on RTV of non-blendable format ", color.pixel_format);
        continue;
      }
      SetRenderTargetBlend(color, target, blend, i);
    }
    return blend;
  }
};

} // namespace mullion
