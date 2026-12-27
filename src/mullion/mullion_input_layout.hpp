#pragma once

#include "DXBCParser/DXBCUtils.h"
#include "airconv_public.h"
#include "log/log.hpp"
#include "mullion_format.hpp"
#include "util_math.hpp"
#include <algorithm>
#include <limits>
#include <span>
#include <strings.h>
#include <type_traits>
#include <vector>

namespace mullion {

template <typename Element>
HRESULT
ExtractInputLayout(
    WMT::Device device, const void *bytecode, std::span<const Element> descs, uint32_t slot_count,
    std::vector<SM50_IA_INPUT_ELEMENT> &elements, uint32_t &slot_mask
) {
  microsoft::CSignatureParser parser;
  if (HRESULT hr = microsoft::DXBCGetInputSignature(bytecode, &parser, true); FAILED(hr))
    return hr;

  constexpr bool d3d11 = std::is_same_v<Element, D3D11_INPUT_ELEMENT_DESC>;
  uint32_t append_offset[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
  const Element *previous[std::size(append_offset)]{};
  uint32_t register_mask = 0;
  constexpr auto registers = std::numeric_limits<decltype(register_mask)>::digits;
  slot_mask = 0;
  elements.reserve(descs.size());
  for (const auto &desc : descs) {
    auto slot = desc.InputSlot;
    if (slot >= slot_count || (d3d11 && !desc.SemanticName))
      return E_INVALIDARG;
    MTL_DXGI_FORMAT_DESC format;
    if (FAILED(MTLQueryDXGIFormat(device, desc.Format, format))) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_FAIL;
    }
    if (!format.AttributeFormat || !format.BytesPerTexel) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_INVALIDARG;
    }
    // unused elements contribute to the next offset, and on D3D11 must also align and step alike (D3D11.3 4.4.6, 8.1.3)
    auto alignment = std::min(4u, format.BytesPerTexel);
    auto offset = desc.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT
                      ? align(append_offset[slot], alignment)
                      : desc.AlignedByteOffset;
    if constexpr (d3d11) {
      auto prior = previous[slot];
      if (offset % alignment || (prior && (prior->InputSlotClass != desc.InputSlotClass ||
                                            prior->InstanceDataStepRate != desc.InstanceDataStepRate)))
        return E_INVALIDARG;
      previous[slot] = &desc;
    }
    append_offset[slot] = offset + format.BytesPerTexel;

    UINT reg;
    if (FAILED(parser.FindParameterRegister(desc.SemanticName, desc.SemanticIndex, &reg)))
      continue;
    if (reg >= registers)
      return E_INVALIDARG;
    auto step = uint32_t(desc.InputSlotClass);
    elements.push_back({reg, slot, offset, format.AttributeFormat, step,
                        step == D3D11_INPUT_PER_INSTANCE_DATA ? desc.InstanceDataStepRate : 1u});
    slot_mask |= 1u << slot;
    register_mask |= 1u << reg;
  }

  const microsoft::D3D11_SIGNATURE_PARAMETER *params;
  auto count = parser.GetParameters(&params);
  for (const auto &input : std::span(params, count)) {
    if constexpr (d3d11) {
      // D3D11 accepts signatures of other stages but the input assembler supplies only these two values
      if (!strcasecmp(input.SemanticName, "SV_VertexID") || !strcasecmp(input.SemanticName, "SV_InstanceID"))
        continue;
    } else if (input.SystemValue != microsoft::D3D10_SB_NAME_UNDEFINED)
      continue;
    if (input.Register < registers && (register_mask & (1u << input.Register)))
      continue;
    WARN("CreateInputLayout: Vertex shader expects ", input.SemanticName,
         "_", input.SemanticIndex, " but it's not in input layout element descriptors");
    return E_INVALIDARG;
  }
  return S_OK;
}

} // namespace mullion
