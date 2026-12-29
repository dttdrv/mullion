#pragma once

#include "Metal.hpp"
#include "../airconv/airconv_public.h"
#include "d3dcommon.h"
#include <algorithm>
#include <cstdint>

namespace mullion {

// D3D11 and D3D12 share numeric enum values for comparison functions, texture address modes,
// stencil operations, blend operations, blend factors, and color write masks.

constexpr WMTCompareFunction kCompareFunctionMap[] = {
    WMTCompareFunctionNever, // padding 0
    WMTCompareFunctionNever,
    WMTCompareFunctionLess,
    WMTCompareFunctionEqual,
    WMTCompareFunctionLessEqual,
    WMTCompareFunctionGreater,
    WMTCompareFunctionNotEqual,
    WMTCompareFunctionGreaterEqual,
    WMTCompareFunctionAlways,
};

constexpr WMTSamplerAddressMode kAddressModeMap[] = {
    WMTSamplerAddressModeRepeat,
    WMTSamplerAddressModeMirrorRepeat,
    WMTSamplerAddressModeClampToEdge,
    WMTSamplerAddressModeClampToBorderColor,
    WMTSamplerAddressModeMirrorClampToEdge,
};

constexpr WMTStencilOperation kStencilOperationMap[] = {
    WMTStencilOperationZero, // invalid 0
    WMTStencilOperationKeep,
    WMTStencilOperationZero,
    WMTStencilOperationReplace,
    WMTStencilOperationIncrementClamp,
    WMTStencilOperationDecrementClamp,
    WMTStencilOperationInvert,
    WMTStencilOperationIncrementWrap,
    WMTStencilOperationDecrementWrap,
};

constexpr WMTBlendOperation kBlendOpMap[] = {
    WMTBlendOperationAdd, // padding 0
    WMTBlendOperationAdd,
    WMTBlendOperationSubtract,
    WMTBlendOperationReverseSubtract,
    WMTBlendOperationMin,
    WMTBlendOperationMax,
};

constexpr WMTBlendFactor kBlendFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero, // invalid 12
    WMTBlendFactorZero, // invalid 13
    WMTBlendFactorBlendColor,
    WMTBlendFactorOneMinusBlendColor,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
    WMTBlendFactorBlendAlpha,
    WMTBlendFactorOneMinusBlendAlpha,
};

constexpr WMTBlendFactor
ToMetalAlphaBlendFactor(uint32_t factor) {
  if (factor == 14) // D3D12_BLEND_BLEND_FACTOR
    return WMTBlendFactorBlendAlpha;
  if (factor == 15) // D3D12_BLEND_INV_BLEND_FACTOR
    return WMTBlendFactorOneMinusBlendAlpha;
  return kBlendFactorMap[factor];
}

// D3D's write mask has red to alpha in bits 0 to 3, Metal's in bits 3 to 0
constexpr WMTColorWriteMask
ToMetalWriteMask(uint8_t mask) {
  return WMTColorWriteMask((mask & 1) << 3 | (mask & 2) << 1 | (mask & 4) >> 1 | (mask & 8) >> 3);
}

static_assert(
    ToMetalWriteMask(1) == WMTColorWriteMaskRed && ToMetalWriteMask(2) == WMTColorWriteMaskGreen &&
    ToMetalWriteMask(4) == WMTColorWriteMaskBlue && ToMetalWriteMask(8) == WMTColorWriteMaskAlpha
);

// fills the sampler fields shared by D3D11 and D3D12; caller sets border_color (whose custom-border fallback differs)
template <typename SamplerDesc>
inline bool
FillMetalSamplerInfo(
    WMTSamplerInfo &info, const SamplerDesc &desc, bool min_linear, bool mag_linear, bool mip_linear, bool anisotropic,
    bool comparison
) {
  info.min_filter = min_linear ? WMTSamplerMinMagFilterLinear : WMTSamplerMinMagFilterNearest;
  info.mag_filter = mag_linear ? WMTSamplerMinMagFilterLinear : WMTSamplerMinMagFilterNearest;
  info.mip_filter = mip_linear ? WMTSamplerMipFilterLinear : WMTSamplerMipFilterNearest;
  info.lod_min_clamp = desc.MinLOD;
  // "max(MinLOD, min(MaxLOD, LOD))": MinLOD takes precedence (D3D11.3 7.18.11)
  info.lod_max_clamp = std::max(desc.MinLOD, desc.MaxLOD);
  info.max_anisotroy = anisotropic ? std::clamp<uint32_t>(desc.MaxAnisotropy, 1u, 16u) : 1u;
  auto address = [](unsigned mode) {
    return mode >= 1 && mode <= 5 ? kAddressModeMap[mode - 1] : WMTSamplerAddressMode{};
  };
  info.s_address_mode = address(desc.AddressU);
  info.t_address_mode = address(desc.AddressV);
  info.r_address_mode = address(desc.AddressW);
  info.compare_function = comparison && desc.ComparisonFunc >= 1 && desc.ComparisonFunc <= 8
                              ? kCompareFunctionMap[desc.ComparisonFunc]
                              : WMTCompareFunctionNever;
  info.normalized_coords = true;
  info.support_argument_buffers = true;
  return desc.AddressU == 4 || desc.AddressV == 4 || desc.AddressW == 4;
}

// adjacency and patch lists draw points: a geometry or tessellation stage expands them
inline bool
to_metal_primitive_type(D3D_PRIMITIVE_TOPOLOGY topo, WMTPrimitiveType &primitive, uint32_t &control_point_num) {
  control_point_num = topo >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
                              topo <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST
                          ? topo - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1
                          : 0;
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    primitive = WMTPrimitiveType(topo - D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    return true;
  default:
    primitive = WMTPrimitiveTypePoint;
    return control_point_num ||
           (topo >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ && topo <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ);
  }
}

} // namespace mullion
