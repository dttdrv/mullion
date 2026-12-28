#include "d3d9_vertex_declaration.hpp"
#include <algorithm>
#include <bit>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9VertexDeclaration = {0x8f3a5c21, 0x5b7e, 0x4c1d, {0x9a, 0x3e, 0x2f, 0x61, 0x7c, 0x4d, 0x0b, 0x95}};

DXGI_FORMAT
to_dxgi_declaration_format(UINT type) {
  switch (type) {
  case D3DDECLTYPE_FLOAT1:
    return DXGI_FORMAT_R32_FLOAT;
  case D3DDECLTYPE_FLOAT2:
    return DXGI_FORMAT_R32G32_FLOAT;
  case D3DDECLTYPE_FLOAT3:
    return DXGI_FORMAT_R32G32B32_FLOAT;
  case D3DDECLTYPE_FLOAT4:
    return DXGI_FORMAT_R32G32B32A32_FLOAT;
  case D3DDECLTYPE_D3DCOLOR:
    return DXGI_FORMAT_B8G8R8A8_UNORM;
  case D3DDECLTYPE_UBYTE4:
    return DXGI_FORMAT_R8G8B8A8_UINT;
  case D3DDECLTYPE_UBYTE4N:
    return DXGI_FORMAT_R8G8B8A8_UNORM;
  case D3DDECLTYPE_SHORT2:
    return DXGI_FORMAT_R16G16_SINT;
  case D3DDECLTYPE_SHORT2N:
    return DXGI_FORMAT_R16G16_SNORM;
  case D3DDECLTYPE_SHORT4:
    return DXGI_FORMAT_R16G16B16A16_SINT;
  case D3DDECLTYPE_SHORT4N:
    return DXGI_FORMAT_R16G16B16A16_SNORM;
  case D3DDECLTYPE_USHORT2N:
    return DXGI_FORMAT_R16G16_UNORM;
  case D3DDECLTYPE_USHORT4N:
    return DXGI_FORMAT_R16G16B16A16_UNORM;
  case D3DDECLTYPE_UDEC3:
    return DXGI_FORMAT_R10G10B10A2_UINT;
  case D3DDECLTYPE_DEC3N:
    // DXGI has no signed 10-bit format: the fields are fetched as they are and the vertex shader sign-extends and
    // normalizes them (d3d9_shader_translator.cpp)
    return DXGI_FORMAT_R10G10B10A2_UINT;
  case D3DDECLTYPE_FLOAT16_2:
    return DXGI_FORMAT_R16G16_FLOAT;
  case D3DDECLTYPE_FLOAT16_4:
    return DXGI_FORMAT_R16G16B16A16_FLOAT;
  default:
    return DXGI_FORMAT_UNKNOWN;
  }
}

static FixedInputs
fixed_inputs_of(const std::vector<D3DVERTEXELEMENT9> &elements) {
  FixedInputs inputs;
  for (const auto &element : elements) {
    const UINT index = element.UsageIndex;
    const uint8_t width = std::popcount(declaration_type_mask(element.Type));
    switch (element.Usage) {
    case D3DDECLUSAGE_POSITIONT:
      if (index == 0)
        inputs.position = FixedInputs::Position::Screen;
      break;
    case D3DDECLUSAGE_POSITION:
      if (index == 0)
        inputs.position = FixedInputs::Position::Object;
      else if (index == 1)
        inputs.second_position = true;
      break;
    case D3DDECLUSAGE_NORMAL:
      if (index < 2)
        (index ? inputs.second_normal : inputs.normal) = true;
      break;
    case D3DDECLUSAGE_COLOR:
      if (index < 2)
        (index ? inputs.specular : inputs.diffuse) = true;
      break;
    case D3DDECLUSAGE_BLENDWEIGHT:
      if (index == 0)
        inputs.weights = width;
      break;
    case D3DDECLUSAGE_BLENDINDICES:
      if (index == 0)
        inputs.indices = element.Type == D3DDECLTYPE_D3DCOLOR ? FixedInputs::Indices::Colour : FixedInputs::Indices::Bytes;
      break;
    case D3DDECLUSAGE_TEXCOORD:
      if (index < kFixedStages)
        inputs.coordinates[index] = width;
      break;
    default:
      break;
    }
  }
  return inputs;
}

MTLD3D9VertexDeclaration::MTLD3D9VertexDeclaration(
    IDirect3DDevice9 *device, std::vector<D3DVERTEXELEMENT9> elements, bool counted_device
) :
    device_(device),
    counted_device_(counted_device),
    device_ref_(device, counted_device),
    elements_(std::move(elements)),
    fixed_inputs_(fixed_inputs_of(*elements_)) {
  // the names the layout points at, and then the layout itself: a layout entry holds the pointer, so the strings have
  // to be where they end up before the entries are made
  names_.reserve(elements_->size());
  for (const auto &element : *elements_)
    names_.emplace_back(usage_name(element.Usage));

  inputs_.reserve(elements_->size());
  layout_.reserve(elements_->size());
  for (UINT at = 0; at < elements_->size(); at++) {
    const auto &element = (*elements_)[at];
    streams_.mask |= 1u << element.Stream;
    auto &extent = streams_.extent[element.Stream];
    extent = std::max<UINT>(extent, element.Offset + declaration_element_size(element.Type));
    VertexInput input;
    input.reg = at;
    input.usage = element.Usage;
    input.usage_index = element.UsageIndex;
    input.mask = declaration_type_mask(element.Type);
    input.type = element.Type;
    inputs_.push_back(input);

    D3D11_INPUT_ELEMENT_DESC desc{};
    desc.SemanticName = names_[at].c_str();
    desc.SemanticIndex = element.UsageIndex;
    desc.Format = to_dxgi_declaration_format(element.Type);
    desc.InputSlot = element.Stream;
    desc.AlignedByteOffset = element.Offset;
    desc.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    desc.InstanceDataStepRate = 0;
    layout_.push_back(desc);
  }
}

HRESULT
MTLD3D9VertexDeclaration::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DVertexDeclaration9)) {
    *object = static_cast<IDirect3DVertexDeclaration9 *>(this);
  } else if (riid == IID_IMTLD3D9VertexDeclaration) {
    *object = static_cast<IMTLD3D9VertexDeclaration *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT
MTLD3D9VertexDeclaration::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (*device)
    (*device)->AddRef();
  return S_OK;
}

HRESULT
MTLD3D9VertexDeclaration::GetDeclaration(D3DVERTEXELEMENT9 *elements, UINT *count) {
  if (!count)
    return D3DERR_INVALIDCALL;
  // D3D9's pNumElements is an element count, including the D3DDECL_END terminator, not a byte count.
  const UINT count_with_end = (UINT)elements_->size() + 1;
  const UINT capacity = *count;
  *count = count_with_end;
  if (!elements)
    return S_OK;
  // Wine's conformance test calls this with a zero in/out count and a large enough buffer; zero means "no declared
  // capacity", while a nonzero count that is too small is still a caller error.
  if (capacity && capacity < count_with_end)
    return D3DERR_INVALIDCALL;
  memcpy(elements, elements_->data(), elements_->size() * sizeof(D3DVERTEXELEMENT9));
  D3DVERTEXELEMENT9 end{};
  end.Stream = 0xFF;
  end.Type = D3DDECLTYPE_UNUSED;
  elements[elements_->size()] = end;
  return S_OK;
}

namespace {

// the bytes an element of `type` occupies, which is what the next element's offset is laid out from
WORD
declaration_type_size(BYTE type) {
  switch (type) {
  case D3DDECLTYPE_FLOAT1:
  case D3DDECLTYPE_D3DCOLOR:
  case D3DDECLTYPE_UBYTE4:
  case D3DDECLTYPE_UBYTE4N:
  case D3DDECLTYPE_SHORT2:
  case D3DDECLTYPE_SHORT2N:
  case D3DDECLTYPE_USHORT2N:
  case D3DDECLTYPE_UDEC3:
  case D3DDECLTYPE_DEC3N:
  case D3DDECLTYPE_FLOAT16_2:
    return 4;
  case D3DDECLTYPE_FLOAT2:
  case D3DDECLTYPE_SHORT4:
  case D3DDECLTYPE_SHORT4N:
  case D3DDECLTYPE_USHORT4N:
  case D3DDECLTYPE_FLOAT16_4:
    return 8;
  case D3DDECLTYPE_FLOAT3:
    return 12;
  case D3DDECLTYPE_FLOAT4:
    return 16;
  default:
    return 0;
  }
}

} // namespace

UINT
declaration_element_size(BYTE type) {
  return declaration_type_size(type);
}

void
MTLD3D9VertexDeclaration::hold_device_cache() {
  set_device_owned(true);
  // the device's cache is the object's owner: the creating reference is dropped, and the public count starts at zero
  Release();
}

void
MTLD3D9VertexDeclaration::free_device_cache() {
  device_ = nullptr;
  device_ref_.detach();
  destroy_device_owned();
}

bool
elements_from_fvf(DWORD fvf, std::vector<D3DVERTEXELEMENT9> &elements) {
  elements.clear();
  WORD offset = 0;
  auto push = [&](BYTE type, BYTE usage, BYTE usage_index) {
    D3DVERTEXELEMENT9 element{};
    element.Stream = 0;
    element.Offset = offset;
    element.Type = type;
    element.Method = D3DDECLMETHOD_DEFAULT;
    element.Usage = usage;
    element.UsageIndex = usage_index;
    elements.push_back(element);
    offset = (WORD)(offset + declaration_type_size(type));
  };

  // D3D9's own conversion (Wine: dlls/d3d9/vertexdeclaration.c, vdecl_convert_fvf). The position bits say which
  // position element there is and whether a blend element follows; the LASTBETA bits move the last blend value into a
  // separate BLENDINDICES element, which shortens the blend weights by one value.
  const DWORD position = fvf & D3DFVF_POSITION_MASK;
  const bool has_position = position != 0;
  const DWORD blend = fvf & D3DFVF_XYZB5;
  const bool has_blend = blend > D3DFVF_XYZRHW;
  const bool has_blend_indices = has_blend &&
                                 (blend == D3DFVF_XYZB5 || (fvf & D3DFVF_LASTBETA_D3DCOLOR) ||
                                  (fvf & D3DFVF_LASTBETA_UBYTE4));
  UINT blend_count = has_blend ? 1 + ((blend - D3DFVF_XYZB1) >> 1) : 0;
  if (has_blend_indices)
    blend_count--;
  // XYZB2 with colour indices has three weights in a colour, and its indices in byte order
  const bool packed_weights = (fvf & D3DFVF_LASTBETA_D3DCOLOR) && blend == D3DFVF_XYZB2;

  if (has_position) {
    if (!has_blend && (fvf & D3DFVF_XYZRHW))
      push(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0);
    else if (!has_blend && (fvf & D3DFVF_XYZW) == D3DFVF_XYZW)
      push(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0);
    else
      push(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0);
  }
  if (blend_count)
    push(packed_weights ? BYTE(D3DDECLTYPE_D3DCOLOR) : BYTE(D3DDECLTYPE_FLOAT1 + blend_count - 1),
         D3DDECLUSAGE_BLENDWEIGHT, 0);
  if (has_blend_indices) {
    const bool ubyte4 = (fvf & D3DFVF_LASTBETA_UBYTE4) || packed_weights;
    const BYTE type = ubyte4                              ? D3DDECLTYPE_UBYTE4
                      : (fvf & D3DFVF_LASTBETA_D3DCOLOR) ? D3DDECLTYPE_D3DCOLOR
                                                         : D3DDECLTYPE_FLOAT1;
    push(type, D3DDECLUSAGE_BLENDINDICES, 0);
  }
  if (fvf & D3DFVF_NORMAL)
    push(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0);
  if (fvf & D3DFVF_PSIZE)
    push(D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0);
  if (fvf & D3DFVF_DIFFUSE)
    push(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0);
  if (fvf & D3DFVF_SPECULAR)
    push(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1);
  const UINT tex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
  if (tex > kMaxTexcoords)
    return false;
  for (UINT at = 0; at < tex; at++) {
    const BYTE type = D3DDECLTYPE_FLOAT1 + fvf_texcoord_width(fvf, at) - 1;
    push(type, D3DDECLUSAGE_TEXCOORD, (BYTE)at);
  }
  return true;
}

} // namespace mullion::d3d9
