/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "Metal.hpp"
#include "d3d12_device.hpp"
#include "util_env.hpp"
#include "config/config.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <shared_mutex>

namespace mullion {

constexpr WMTCompareFunction kCompareFunctionMap[] = {
    WMTCompareFunctionNever, // padding 0
    WMTCompareFunctionNever, // 1 - 1
    WMTCompareFunctionLess,    WMTCompareFunctionEqual,    WMTCompareFunctionLessEqual,
    WMTCompareFunctionGreater, WMTCompareFunctionNotEqual, WMTCompareFunctionGreaterEqual,
    WMTCompareFunctionAlways // 8 - 1
};

constexpr WMTSamplerAddressMode kAddressModeMap[] = {
    // MTL: Texture coordinates wrap to the other side of the texture,
    // effectively keeping only the fractional part of the texture coordinate.

    // MSDN: Tile the texture at every (u,v) integer junction. For example, for
    // u values between 0 and 3, the texture is repeated three times.
    WMTSamplerAddressModeRepeat, // 1 - 1

    // MTL:Between -1.0 and 1.0, the texture coordinates are mirrored across the
    // axis; outside -1.0 and 1.0, the image is repeated.

    // MSDN: Flip the texture at every (u,v) integer junction. For u values
    // between 0 and 1, for example, the texture is addressed normally; between
    // 1 and 2, the texture is flipped (mirrored); between 2 and 3, the texture
    // is normal again; and so on.
    WMTSamplerAddressModeMirrorRepeat,
    // MTL: Texture coordinates are clamped between 0.0 and 1.0, inclusive.
    // MSDN: Texture coordinates outside the range [0.0, 1.0] are set to the
    // texture color at 0.0 or 1.0, respectively.
    WMTSamplerAddressModeClampToEdge,

    // MTL: Out-of-range texture coordinates return the value specified by the
    // borderColor property.

    // MSDN: Texture coordinates outside the range [0.0, 1.0] are set to the
    // border color specified in D3D11_SAMPLER_DESC or HLSL code.
    WMTSamplerAddressModeClampToBorderColor,
    // MTL: Between -1.0 and 1.0, the texture coordinates are mirrored across
    // the axis; outside -1.0 and 1.0, texture coordinates are clamped.

    // MSDN:
    //  Similar to D3D11_TEXTURE_ADDRESS_MIRROR and D3D11_TEXTURE_ADDRESS_CLAMP.
    //  Takes the absolute value of the texture coordinate (thus, mirroring
    //  around 0), and then clamps to the maximum value.
    WMTSamplerAddressModeMirrorClampToEdge // 5 - 1
};

bool
PopulateWMTSamplerInfo(WMT::Device Device, WMTSamplerInfo &InfoOut, D3D12_SAMPLER_DESC const &Desc, bool IntegerBorder) {

  InfoOut.lod_average = false;
  InfoOut.mip_filter = WMTSamplerMipFilterNotMipmapped;
  // filter
  if (D3D12_DECODE_MIN_FILTER(Desc.Filter)) { // LINEAR = 1
    InfoOut.min_filter = WMTSamplerMinMagFilterLinear;
  } else {
    InfoOut.min_filter = WMTSamplerMinMagFilterNearest;
  }
  if (D3D12_DECODE_MAG_FILTER(Desc.Filter)) { // LINEAR = 1
    InfoOut.mag_filter = WMTSamplerMinMagFilterLinear;
  } else {
    InfoOut.mag_filter = WMTSamplerMinMagFilterNearest;
  }
  if (D3D12_DECODE_MIP_FILTER(Desc.Filter)) { // LINEAR = 1
    InfoOut.mip_filter = WMTSamplerMipFilterLinear;
  } else {
    InfoOut.mip_filter = WMTSamplerMipFilterNearest;
  }

  InfoOut.lod_min_clamp = Desc.MinLOD;
  // "max(MinLOD, min(MaxLOD, LOD))": MinLOD takes precedence (D3D11.3 7.18.11)
  InfoOut.lod_max_clamp = std::max(Desc.MinLOD, Desc.MaxLOD);

  // Anisotropy
  if (D3D12_DECODE_IS_ANISOTROPIC_FILTER(Desc.Filter)) {
    InfoOut.max_anisotroy = std::clamp(Desc.MaxAnisotropy, 1u, 16u);
  } else {
    InfoOut.max_anisotroy = 1;
  }
  // MULLION_FORCE_ANISOTROPY: floor for mipmapped-linear samplers (UE3-era titles often ship AF1;
  // forcing 16 is near-free on Apple GPUs and sharply improves grazing-angle texture clarity)
  if (InfoOut.mip_filter == WMTSamplerMipFilterLinear) {
    if (auto forced = env::getEnvVar("MULLION_FORCE_ANISOTROPY"); !forced.empty()) {
      InfoOut.max_anisotroy = std::max(InfoOut.max_anisotroy, std::clamp(uint32_t(atoi(forced.c_str())), 1u, 16u));
    }
  }

  // address modes
  // U-S  V-T W-R
  if (Desc.AddressU > 0 && Desc.AddressU < 6) {
    InfoOut.s_address_mode = kAddressModeMap[Desc.AddressU - 1];
  }
  if (Desc.AddressV > 0 && Desc.AddressV < 6) {
    InfoOut.t_address_mode = kAddressModeMap[Desc.AddressV - 1];
  }
  if (Desc.AddressW > 0 && Desc.AddressW < 6) {
    InfoOut.r_address_mode = kAddressModeMap[Desc.AddressW - 1];
  }

  InfoOut.compare_function = WMTCompareFunctionNever;
  if (D3D12_DECODE_IS_COMPARISON_FILTER(Desc.Filter)) {
    if (Desc.ComparisonFunc < 1 || Desc.ComparisonFunc > 8) {
      WARN("CreateSamplerState: invalid ComparisonFunc");
    } else {
      InfoOut.compare_function = kCompareFunctionMap[Desc.ComparisonFunc];
    }
  }

  // border color: Metal's own, or a custom one over transparent black (SM50_SAMPLER_BORDER)
  std::array<double, 4> c;
  for (unsigned i = 0; i < 4; i++)
    c[i] = IntegerBorder ? double(std::bit_cast<uint32_t>(Desc.BorderColor[i])) : Desc.BorderColor[i];
  bool border = Desc.AddressU == D3D12_TEXTURE_ADDRESS_MODE_BORDER || Desc.AddressV == D3D12_TEXTURE_ADDRESS_MODE_BORDER ||
                Desc.AddressW == D3D12_TEXTURE_ADDRESS_MODE_BORDER;
  bool black = !c[0] && !c[1] && !c[2], white = c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1;
  InfoOut.border_color = !border || white     ? WMTSamplerBorderColorOpaqueWhite
                         : black && c[3] == 1 ? WMTSamplerBorderColorOpaqueBlack
                                              : WMTSamplerBorderColorTransparentBlack;
  bool custom = border && !white && !(black && (c[3] == 0 || c[3] == 1));

  InfoOut.support_argument_buffers = true;
  InfoOut.normalized_coords = true;
  return custom;
}

D3D12_SAMPLER_DESC
SamplerDescription(const D3D12_STATIC_SAMPLER_DESC &Desc) {
  D3D12_SAMPLER_DESC desc{Desc.Filter,     Desc.AddressU,      Desc.AddressV,       Desc.AddressW,
                          Desc.MipLODBias, Desc.MaxAnisotropy, Desc.ComparisonFunc, {},
                          Desc.MinLOD,     Desc.MaxLOD};
  switch (Desc.BorderColor) {
  case D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK:
    break;
  case D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK:
  // root signature 1.2's for a sampler of D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR:
  // D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK_UINT
  case D3D12_STATIC_BORDER_COLOR(3):
    desc.BorderColor[3] = 1.0f;
    break;
  default:
    std::fill_n(desc.BorderColor, 4, 1.0f);
    break;
  }
  return desc;
}

HRESULT
GetSampler(
    MTLD3D12Device *pDevice, const D3D12_SAMPLER_DESC &Desc, MTLD3D12CachedSampler &SamplerOut, bool IntegerBorder
) {
  static_assert(
      sizeof(D3D12_SAMPLER_DESC) + sizeof(uint32_t) == sizeof(MTLD3D12SamplerKey) &&
      alignof(D3D12_SAMPLER_DESC) == alignof(uint32_t)
  );
  MTLD3D12SamplerKey key;
  memcpy(key.data(), &Desc, sizeof(Desc));
  key.back() = IntegerBorder;
  auto &samplers = pDevice->samplers;
  {
    std::shared_lock lock(samplers.mutex);
    if (auto found = samplers.made.find(key); found != samplers.made.end()) {
      SamplerOut = found->second;
      return S_OK;
    }
  }

  MTLD3D12CachedSampler made;
  WMTSamplerInfo info;
  bool custom = PopulateWMTSamplerInfo(pDevice->GetMTLDevice(), info, Desc, IntegerBorder);
  // MULLION_AIRCONV_SKIP=custom-border keeps pipelines without the custom border path, so such a sampler reads a
  // border Metal has (the skip is in the shader cache's key)
  static const bool borders = env::getEnvVar("MULLION_AIRCONV_SKIP").find("custom-border") == std::string::npos;
  if (custom && borders)
    made.emulations |= SM50_SHADER_FLAG_NO_CUSTOM_BORDER;
  // d3d12.samplerLodBias (mullion.conf) is added to each sampler's own bias, a static sampler's too, within the range a
  // bias has (D3D12_MIP_LOD_BIAS_MIN, _MAX)
  static const float lod_bias = Config::getInstance().getOption<float>("d3d12.samplerLodBias", 0.0f);
  made.sampler = Sampler::createSampler(
      pDevice->GetMTLDevice(), info,
      lod_bias ? std::clamp(Desc.MipLODBias + lod_bias, D3D12_MIP_LOD_BIAS_MIN, D3D12_MIP_LOD_BIAS_MAX)
               : Desc.MipLODBias,
      custom ? Desc.BorderColor : nullptr, SamplerReduction(Desc.Filter)
  );
  if (made.sampler == nullptr)
    return FAIL(E_OUTOFMEMORY);
  made.sampler->integer_border = custom && IntegerBorder;
  if (made.sampler->metadata >> SM50_SAMPLER_METADATA_REDUCTION & ((1 << SM50_SAMPLER_METADATA_REDUCTION_BITS) - 1))
    made.emulations |= SM50_SHADER_FLAG_NO_MINMAX_FILTER;
  // read off the metadata as the shaders test it: a point comparison by Equal or NotEqual (ComparePointAtZero), an
  // anisotropy past 1 (SampleImplicit)
  auto metadata = made.sampler->metadata;
  auto compare = metadata >> SM50_SAMPLER_METADATA_COMPARE &
                 ((1ull << (SM50_SAMPLER_METADATA_ADDRESS - SM50_SAMPLER_METADATA_COMPARE)) - 1);
  if (!(metadata & (1ull << SM50_SAMPLER_METADATA_MIN_LINEAR | 1ull << SM50_SAMPLER_METADATA_MAG_LINEAR)) &&
      (compare == WMTCompareFunctionEqual || compare == WMTCompareFunctionNotEqual))
    made.emulations |= SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO;
  if ((metadata >> SM50_SAMPLER_METADATA_ANISOTROPY & ((1ull << SM50_SAMPLER_METADATA_ANISOTROPY_BITS) - 1)) > 1)
    made.emulations |= SM50_SHADER_FLAG_NO_ANISO_BIAS;

  std::unique_lock lock(samplers.mutex);
  // descriptions an application never repeats (a LOD bias that follows a changing resolution) would be kept for the
  // device's life: past as many as a heap shaders see holds, the device starts over. the descriptors and root
  // signatures that have a sampler keep it
  if (samplers.made.size() >= D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE)
    samplers.made.clear();
  SamplerOut = samplers.made.try_emplace(key, std::move(made)).first->second;
  return S_OK;
}

} // namespace mullion
