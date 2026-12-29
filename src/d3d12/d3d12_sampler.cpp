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
#include "mullion_state.hpp"
#include "util_env.hpp"
#include "config/config.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <shared_mutex>

namespace mullion {

bool
PopulateWMTSamplerInfo(WMT::Device Device, WMTSamplerInfo &InfoOut, D3D12_SAMPLER_DESC const &Desc, bool IntegerBorder) {
  InfoOut.lod_average = false;
  bool comparison = D3D12_DECODE_IS_COMPARISON_FILTER(Desc.Filter);
  if (comparison && (Desc.ComparisonFunc < 1 || Desc.ComparisonFunc > 8))
    WARN("CreateSamplerState: invalid ComparisonFunc");
  bool border = FillMetalSamplerInfo(
      InfoOut, Desc, D3D12_DECODE_MIN_FILTER(Desc.Filter) != 0, D3D12_DECODE_MAG_FILTER(Desc.Filter) != 0,
      D3D12_DECODE_MIP_FILTER(Desc.Filter) != 0, D3D12_DECODE_IS_ANISOTROPIC_FILTER(Desc.Filter), comparison
  );

  // border color: Metal's own, or a custom one over transparent black (SM50_SAMPLER_BORDER)
  std::array<double, 4> c;
  for (unsigned i = 0; i < 4; i++)
    c[i] = IntegerBorder ? double(std::bit_cast<uint32_t>(Desc.BorderColor[i])) : Desc.BorderColor[i];
  bool black = !c[0] && !c[1] && !c[2], white = c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1;
  InfoOut.border_color = !border || white     ? WMTSamplerBorderColorOpaqueWhite
                         : black && c[3] == 1 ? WMTSamplerBorderColorOpaqueBlack
                                              : WMTSamplerBorderColorTransparentBlack;
  return border && !white && !(black && (c[3] == 0 || c[3] == 1));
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
  WMTSamplerInfo info{};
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
  made.emulations |= made.sampler->emulations;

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
