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

#include "d3d12_device.hpp"
#include "d3d12_pipeline.hpp"
#include "mullion_format.hpp"
#include "mullion_stream_output.hpp"
#include "mullion_shader_cache.hpp"
#include "tessellation_limits.hpp"
#include "util_env.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "sha1/sha1_util.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "DXBCParser/DXBCUtils.h"
#include "util_env.hpp"
#include <bit>
#include <span>
#include <fstream>
#include <mutex>
#include <array>
#include <map>
#include <unordered_set>
#include <deque>
#include <variant>

namespace mullion {

constexpr WMTCompareFunction kCompareFunctionMap[] = {
    WMTCompareFunctionNever, // padding 0
    WMTCompareFunctionNever, // 1 - 1
    WMTCompareFunctionLess,    WMTCompareFunctionEqual,    WMTCompareFunctionLessEqual,
    WMTCompareFunctionGreater, WMTCompareFunctionNotEqual, WMTCompareFunctionGreaterEqual,
    WMTCompareFunctionAlways // 8 - 1
};

constexpr WMTStencilOperation kStencilOperationMap[] = {
    WMTStencilOperationZero, // invalid
    WMTStencilOperationKeep,
    WMTStencilOperationZero,
    WMTStencilOperationReplace,
    // D3D11_STENCIL_OP_INCR_SAT: Increment the stencil value by 1, and clamp
    // the result.
    WMTStencilOperationIncrementClamp,
    WMTStencilOperationDecrementClamp,
    WMTStencilOperationInvert,
    // D3D11_STENCIL_OP_INCR:Increment the stencil value by 1, and wrap the
    // result if necessary.

    WMTStencilOperationIncrementWrap,
    WMTStencilOperationDecrementWrap,

};

constexpr WMTBlendOperation kBlendOpMap[] = {
    WMTBlendOperationAdd, // padding 0
    WMTBlendOperationAdd, WMTBlendOperationSubtract, WMTBlendOperationReverseSubtract,
    WMTBlendOperationMin, WMTBlendOperationMax,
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
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendColor, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendColor,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
    WMTBlendFactorBlendAlpha,
    WMTBlendFactorOneMinusBlendAlpha,
};

constexpr WMTBlendFactor kBlendAlphaFactorMap[] = {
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
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendAlpha, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendAlpha,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
    WMTBlendFactorBlendAlpha, // ALPHA_FACTOR
    WMTBlendFactorOneMinusBlendAlpha,
};
static_assert(std::size(kBlendAlphaFactorMap) == std::size(kBlendFactorMap));

constexpr WMTColorWriteMask kColorWriteMaskMap[] = {
    // 0000
    WMTColorWriteMaskNone,
    // 0001
    WMTColorWriteMaskRed,
    // 0010
    WMTColorWriteMaskGreen,
    // 0011,
    WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 0100
    WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 0110
    WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 0111
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,

    // 1000
    WMTColorWriteMaskAlpha,
    // 1001
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed,
    // 1010
    WMTColorWriteMaskAlpha | WMTColorWriteMaskGreen,
    // 1011,
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 1100
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 1110
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 1111
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
};

// the scalar varyings a pixel shader takes from the stage before it, of the 124 Metal passes (its input signature: what
// is neither generated nor the position)
static uint32_t
PixelShaderVaryings(const D3D12_SHADER_BYTECODE &PS) {
  using namespace microsoft;
  CSignatureParser parser;
  if (!PS.pShaderBytecode || FAILED(DXBCGetInputSignature(PS.pShaderBytecode, &parser)))
    return 0;
  const D3D11_SIGNATURE_PARAMETER *parameters;
  uint32_t scalars = 0, count = parser.GetParameters(&parameters);
  for (uint32_t i = 0; i < count; i++)
    switch (parameters[i].SystemValue) {
    case D3D10_SB_NAME_UNDEFINED:
    case D3D10_SB_NAME_CLIP_DISTANCE:
    case D3D10_SB_NAME_CULL_DISTANCE:
      scalars += std::popcount(uint32_t(parameters[i].Mask));
      break;
    default:
      break;
    }
  return scalars;
}

// a target-independent rasterizer (D3D11.3 3.5.6.2): a forced sample count over one with render targets, of one sample,
// which Metal cannot rasterize, its pipelines rasterizing their targets' count; and without targets (3.5.6.4) at any
// count over one, whose conservative hull and shader's fixed-point coverage are exact past the viewport where Apple's
// rasterizer loses the far corners D3D11.3 15.16.1 keeps stable. Mullion has it for a vertex shader's triangles and
// points, which a pixel shader draws in solid fill: the conservative hull of the pixels each touches at one raster
// sample, in whose pixels the shader finds the forced samples covered
// (SM50_SHADER_PSO_PIXEL_SHADER_DATA's forced_samples)
static bool
TargetIndependent(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, const D3D12_SHADER_BYTECODE &MS) {
  uint32_t samples = pDesc->RasterizerState.ForcedSampleCount;
  bool targets = false;
  for (unsigned i = 0; i < pDesc->NumRenderTargets && i < std::size(pDesc->RTVFormats); i++)
    targets |= pDesc->RTVFormats[i] != DXGI_FORMAT_UNKNOWN;
  return (targets || pDesc->DSVFormat == DXGI_FORMAT_UNKNOWN) && samples > 1 && pDesc->SampleDesc.Count <= 1 &&
         pDesc->RasterizerState.ConservativeRaster == D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF &&
         pDesc->RasterizerState.FillMode == D3D12_FILL_MODE_SOLID &&
         pDesc->PS.pShaderBytecode && !MS.pShaderBytecode && !pDesc->GS.pShaderBytecode && !pDesc->HS.pShaderBytecode &&
         (pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE ||
          pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT);
}

// the scalar varyings a vertex shader gives the stage after it: four for each register of its output signature that is
// not a system value other than a clip or cull distance (airconv defines every component of such a register), or 128
// when the signature cannot be read
static uint32_t
VertexShaderVaryings(const D3D12_SHADER_BYTECODE &VS) {
  using namespace microsoft;
  CSignatureParser parser;
  if (!VS.pShaderBytecode || FAILED(DXBCGetOutputSignature(VS.pShaderBytecode, &parser)))
    return 128;
  const D3D11_SIGNATURE_PARAMETER *parameters;
  uint32_t registers = 0, count = parser.GetParameters(&parameters);
  for (uint32_t i = 0; i < count; i++)
    switch (parameters[i].SystemValue) {
    case D3D10_SB_NAME_UNDEFINED:
    case D3D10_SB_NAME_CLIP_DISTANCE:
    case D3D10_SB_NAME_CULL_DISTANCE:
      if (parameters[i].Register < 32)
        registers |= 1u << parameters[i].Register;
      break;
    default:
      break;
    }
  return 4 * std::popcount(registers);
}

// whether a vertex shader gives the rasterizer a position (SV_Position in its output signature); true when the
// signature cannot be read. one that does not (a shader that only writes UAVs) rasterizes nothing in Direct3D, and
// airconv makes its vertex function return void, which Metal refuses with rasterization on
static bool
VertexShaderOutputsPosition(const D3D12_SHADER_BYTECODE &VS) {
  using namespace microsoft;
  CSignatureParser parser;
  if (!VS.pShaderBytecode || FAILED(DXBCGetOutputSignature(VS.pShaderBytecode, &parser)))
    return true;
  const D3D11_SIGNATURE_PARAMETER *parameters;
  uint32_t count = parser.GetParameters(&parameters);
  for (uint32_t i = 0; i < count; i++)
    if (parameters[i].SystemValue == D3D10_SB_NAME_POSITION)
      return true;
  return false;
}

HRESULT
ExtractMTLInputLayoutElements(
    MTLD3D12Device *device, const void *pShaderBytecodeWithInputSignature,
    const D3D12_INPUT_ELEMENT_DESC *pInputElementDescs, uint32_t NumElements, SM50_IA_INPUT_ELEMENT *pInputLayout,
    uint32_t *pNumElementsOut
) {

  using namespace microsoft;
  uint16_t append_offset[32] = {0};
  uint32_t register_mask = 0;

  CSignatureParser parser;
  HRESULT hr = DXBCGetInputSignature(pShaderBytecodeWithInputSignature, &parser);
  if (FAILED(hr)) {
    return hr;
  }
  const D3D11_SIGNATURE_PARAMETER *pParameters;
  auto num_parameters = parser.GetParameters(&pParameters);

  UINT attribute_count = 0;
  for (UINT j = 0; j < NumElements; j++) {
    auto &desc = pInputElementDescs[j];

    MTL_DXGI_FORMAT_DESC metal_format;
    if (FAILED(MTLQueryDXGIFormat(device->GetMTLDevice(), desc.Format, metal_format))) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_FAIL;
    }

    if (!metal_format.AttributeFormat) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_INVALIDARG;
    }
    if (!metal_format.BytesPerTexel) {
      ERR("CreateInputLayout: not an ordinary or packed format: ", desc.Format);
      return E_INVALIDARG;
    }
    auto aligned_byte_offset = desc.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT
                                   ? align(append_offset[desc.InputSlot], std::min(4u, metal_format.BytesPerTexel))
                                   : desc.AlignedByteOffset;
    append_offset[desc.InputSlot] = aligned_byte_offset + metal_format.BytesPerTexel;

    auto pSig = std::find_if(pParameters, pParameters + num_parameters, [&](const D3D11_SIGNATURE_PARAMETER &inputSig) {
      return desc.SemanticIndex == inputSig.SemanticIndex && strcasecmp(desc.SemanticName, inputSig.SemanticName) == 0;
    });
    if (pSig == pParameters + num_parameters)
      continue; // shader has no such input register, so skip it
    auto &inputSig = *pSig;
    auto &attribute = pInputLayout[attribute_count++];

    attribute.format = metal_format.AttributeFormat;

    attribute.slot = desc.InputSlot;
    attribute.reg = inputSig.Register;
    attribute.aligned_byte_offset = aligned_byte_offset;
    // the layout stride is provided in IASetVertexBuffer
    attribute.step_function = desc.InputSlotClass;
    attribute.step_rate =
        desc.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA ? desc.InstanceDataStepRate : 1;
    register_mask |= (1 << inputSig.Register);
  }
  for (UINT i = 0; i < num_parameters; i++) {
    auto &inputSig = pParameters[i];
    if (inputSig.SystemValue != D3D10_SB_NAME_UNDEFINED)
      continue; // ignore SIV & SGV
    if (!(register_mask & (1 << inputSig.Register))) {
      WARN(
          "CreateInputLayout: Vertex shader expects ", inputSig.SemanticName, "_", inputSig.SemanticIndex,
          " but it's not in input layout element descriptors"
      );
      return E_INVALIDARG;
    }
  }
  *pNumElementsOut = attribute_count;

  return S_OK;
}

void
MTLD3D12PipelineState::DumpShaders(std::initializer_list<D3D12_SHADER_BYTECODE> Shaders) {
  // MULLION_TRACE_SHADER=heavy: into shaders/ next to the trace log
  static const auto dir = [] {
    auto given = env::getEnvVar("MULLION_SHADER_DUMP_PATH");
    if (!given.empty() || !trace::Heavy(trace::Shader) || trace::WindowsDirectory().empty())
      return given;
    auto shaders = trace::WindowsDirectory() + "/shaders";
    env::createDirectory(shaders);
    return shaders;
  }();
  if (dir.empty())
    return;
  // a shader shared by many pipelines is written once
  static std::mutex mutex;
  static std::unordered_set<std::string> written;
  for (auto &Shader : Shaders) {
    if (!Shader.pShaderBytecode)
      continue;
    auto hash = ShaderDigest(Shader.pShaderBytecode, Shader.BytecodeLength).string();
    {
      std::lock_guard lock(mutex);
      if (!written.insert(hash).second)
        continue;
    }
    auto path = dir + "\\" + hash + ".dxbc";
    std::ofstream(path, std::ios::binary).write((const char *)Shader.pShaderBytecode, Shader.BytecodeLength);
    DEBUG("Dumped shader ", path);
  }
}

void
MTLD3D12PipelineState::Name(std::initializer_list<D3D12_SHADER_BYTECODE> Shaders) {
  for (auto &Shader : Shaders)
    if (Shader.pShaderBytecode)
      name += ShaderDigest(Shader.pShaderBytecode, Shader.BytecodeLength).string() + " ";
  static const bool dump_all = env::getEnvVar("MULLION_SHADER_DUMP_ALL") == "1";
  if (dump_all || Logger::logLevel() == LogLevel::Trace || trace::Heavy(trace::Shader))
    DumpShaders(Shaders);
}

HRESULT
MTLD3D12PipelineState::InitializeShader(
    MTLD3D12Device *Device, D3D12_SHADER_BYTECODE Bytecode, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl
) {
  using namespace microsoft;
  if (!ShaderContainerHolds(Bytecode.pShaderBytecode, Bytecode.BytecodeLength) ||
      !ShaderFeaturesSupported(Device, Bytecode.pShaderBytecode, Bytecode.BytecodeLength))
    return FAIL(E_INVALIDARG);

  // the reflection of a shader seen before, in this process or an earlier one, leaves its bytecode unparsed
  auto &cache = ShaderCache::getInstance(WMTMetalVersion(Device->GetMetalVersion()));
  auto digest = ShaderDigest(Bytecode.pShaderBytecode, Bytecode.BytecodeLength);
  if (ShaderReflection stored; cache.getReflection(digest, stored)) {
    *pRefl = stored.reflection;
    return S_OK;
  }
  SM50Error error;
  if (SM50Initialize(Bytecode.pShaderBytecode, Bytecode.BytecodeLength, ppShader, pRefl, &error)) {
    ERR("Failed to initialize shader ", digest.string(), ": ", SM50GetErrorMessageString(error));
    DumpShaders({Bytecode});
    return FAIL(E_INVALIDARG);
  }
  cache.setReflection(digest, ReadShaderReflection(*ppShader, *pRefl));
  return S_OK;
}

// DXC's -Qembed_debug puts a second program in ILDB (DxilContainer.h, DFCC_ShaderDebugInfoDXIL).
// airconv reads DXIL. A source edit can change just ILDB, the container checksum, sizes and offsets.
// Keep every other part, including HASH and unknown parts, in order. Only Metal uses this identity.
struct ShaderIdentity {
  uint64_t size;
  Sha1Digest digest;
};

static std::optional<ShaderIdentity>
WithoutDebug(D3D12_SHADER_BYTECODE code) {
  using namespace microsoft;
  CDXBCParser parser;
  if (code.BytecodeLength > UINT32_MAX || FAILED(parser.ReadDXBC(code.pShaderBytecode, code.BytecodeLength)))
    return {};
  constexpr auto ildb = DXBCFourCC(MAKEFOURCC('I', 'L', 'D', 'B'));
  auto debug = parser.FindNextMatchingBlob(ildb);
  if (debug == DXBC_BLOB_NOT_FOUND || parser.FindNextMatchingBlob(ildb, debug + 1) != DXBC_BLOB_NOT_FOUND)
    return {};
  auto program = parser.FindNextMatchingBlob(DXBC_DXIL);
  if (program == DXBC_BLOB_NOT_FOUND || parser.FindNextMatchingBlob(DXBC_DXIL, program + 1) != DXBC_BLOB_NOT_FOUND)
    return {};
  auto last = parser.GetBlobCount() - 1;
  if (static_cast<const uint8_t *>(parser.GetBlob(last)) + parser.GetBlobSize(last) !=
      static_cast<const uint8_t *>(code.pShaderBytecode) + code.BytecodeLength)
    return {};
  Sha1HashState h;
  h.update("d3d12 dxil", 10);
  h.update(parser.GetBlobCount());
  for (UINT i = 0; i < parser.GetBlobCount(); ++i) {
    h.update(parser.GetBlobFourCC(i));
    if (i != debug) {
      auto size = parser.GetBlobSize(i);
      h.update(size);
      h.update(parser.GetBlob(i), size);
    }
  }
  return ShaderIdentity{code.BytecodeLength - parser.GetBlobSize(debug), h.final()};
}

static ShaderIdentity
MetalShaderIdentity(D3D12_SHADER_BYTECODE code) {
  if (auto id = WithoutDebug(code))
    return *id;
  return {code.BytecodeLength, ShaderDigest(code.pShaderBytecode, code.BytecodeLength)};
}

template <typename Desc>
static HRESULT
GetPipelineKey(const Desc &desc, Sha1Digest &key, Sha1Digest *metal, bool depth_bounds = false,
               D3D12_SHADER_BYTECODE as = {}, D3D12_SHADER_BYTECODE ms = {},
               const D3D12_DEPTH_STENCIL_DESC2 *depth_stencil2 = nullptr,
               const D3D12_VIEW_INSTANCING_DESC *views = nullptr) {
  Sha1HashState h;
  bool valid = true;
  // Fork the hash only at the first debug part. CachedPSO and the pipeline library keep the exact bytecode.
  std::optional<Sha1HashState> backend;
  auto hash = [&](const auto &...values) {
    (h.update(values), ...);
    if (backend)
      (backend->update(values), ...);
  };
  auto bytes = [&](const void *data, size_t size) {
    hash(uint64_t(size));
    if (size && !data)
      valid = false;
    else if (size) {
      h.update(data, size);
      if (backend)
        backend->update(data, size);
    }
  };
  // a shader by its SHA1, which a container that holds is not hashed again for (ShaderDigest)
  auto shader = [&](D3D12_SHADER_BYTECODE code) {
    if (metal && code.pShaderBytecode && code.BytecodeLength) {
      if (auto id = WithoutDebug(code)) {
        if (!backend)
          backend = h;
        backend->update(id->size).update(id->digest);
        h.update(uint64_t(code.BytecodeLength)).update(ShaderDigest(code.pShaderBytecode, code.BytecodeLength));
        return;
      }
    }
    hash(uint64_t(code.BytecodeLength));
    if (code.BytecodeLength && !code.pShaderBytecode)
      valid = false;
    else if (code.BytecodeLength)
      hash(ShaderDigest(code.pShaderBytecode, code.BytecodeLength));
  };
  // a root signature by the digest it took of its serialized description when it was made
  hash(bool(desc.pRootSignature));
  if (desc.pRootSignature)
    hash(static_cast<MTLD3D12RootSignature *>(desc.pRootSignature)->Digest);
  constexpr bool compute = std::is_same_v<Desc, D3D12_COMPUTE_PIPELINE_STATE_DESC>;
  hash(compute, desc.NodeMask, desc.Flags);
  if constexpr (compute) {
    auto &[signature, cs, node, cached, flags] = desc;
    shader(cs);
  } else {
    // whole bindings make header additions visible, without putting padding or addresses in the key
    auto &[signature, vs, ps, ds, hs, gs, so, blend, mask, raster, depth, layout, cut, topology, count, formats,
           dsv, samples, node, cached, flags] = desc;
    if (count > std::size(formats) || layout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT ||
        (layout.NumElements && !layout.pInputElementDescs) || (so.NumEntries && !so.pSODeclaration) ||
        so.NumStrides > D3D12_SO_BUFFER_SLOT_COUNT || (so.NumStrides && !so.pBufferStrides))
      return FAIL(E_INVALIDARG);
    for (auto code : {vs, ps, ds, hs, gs, as, ms})
      shader(code);
    hash(depth_bounds, so.NumEntries, so.NumStrides, so.RasterizedStream);
    for (UINT i = 0; i < so.NumEntries; i++) {
      auto &[stream, name, index, start, components, slot] = so.pSODeclaration[i];
      bytes(name, name ? strlen(name) + 1 : 0);
      hash(stream, index, start, components, slot);
    }
    bytes(so.pBufferStrides, so.NumStrides * sizeof(*so.pBufferStrides));
    auto &[coverage, independent, targets] = blend;
    hash(coverage, independent);
    for (auto &target : std::span(targets, count)) {
      auto &[enabled, logic, src, dst, op, src_alpha, dst_alpha, op_alpha, logic_op, write_mask] = target;
      hash(enabled, logic, src, dst, op, src_alpha, dst_alpha, op_alpha, logic_op, write_mask);
    }
    auto &[fill, cull, front, bias, clamp, slope, clip, multisample, aa, forced, conservative] = raster;
    hash(fill, cull, front, bias, clamp, slope, clip, multisample, aa, forced, conservative);
    auto &[enabled, write, function, stencil, read_mask, write_mask, front_face, back_face] = depth;
    hash(enabled, write, function, stencil, read_mask, write_mask);
    if (depth_stencil2 && (depth_stencil2->BackFace.StencilReadMask != read_mask ||
                           depth_stencil2->BackFace.StencilWriteMask != write_mask))
      hash(depth_stencil2->BackFace.StencilReadMask, depth_stencil2->BackFace.StencilWriteMask);
    for (auto &face : {front_face, back_face}) {
      auto &[fail, depth_fail, pass, compare] = face;
      hash(fail, depth_fail, pass, compare);
    }
    hash(layout.NumElements);
    for (UINT i = 0; i < layout.NumElements; i++) {
      auto &[name, index, format, slot, offset, classification, rate] = layout.pInputElementDescs[i];
      if (!name)
        return FAIL(E_INVALIDARG);
      bytes(name, strlen(name) + 1);
      hash(index, format, slot, offset, classification, rate);
    }
    auto &[sample_count, quality] = samples;
    hash(mask, cut, topology, count, dsv, sample_count, quality);
    bytes(formats, count * sizeof(*formats));
    if (views && views->ViewInstanceCount) {
      auto &[view_count, locations, view_flags] = *views;
      hash(view_count, view_flags);
      bytes(locations, view_count * sizeof(*locations));
    }
  }
  key = h.final();
  if (metal)
    *metal = backend ? backend->final() : key;
  return valid ? S_OK : FAIL(E_INVALIDARG);
}

HRESULT
PipelineKey(const D3D12_COMPUTE_PIPELINE_STATE_DESC &Desc, Sha1Digest &Key, Sha1Digest *metal) {
  return GetPipelineKey(Desc, Key, metal);
}

HRESULT
PipelineKey(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &Desc, Sha1Digest &Key, bool DepthBounds,
            D3D12_SHADER_BYTECODE AS, D3D12_SHADER_BYTECODE MS, const D3D12_DEPTH_STENCIL_DESC2 *DepthStencil2,
            const D3D12_VIEW_INSTANCING_DESC *Views) {
  return GetPipelineKey(Desc, Key, nullptr, DepthBounds, AS, MS, DepthStencil2, Views);
}

WMT::Reference<WMT::Function>
CompileFunction(
    MTLD3D12Device *device, MTLD3D12PipelineState *pipeline, MTLD3D12RootSignature *root_signature,
    std::span<const D3D12_SHADER_BYTECODE> shaders, SM50_SHADER_COMPILATION_ARGUMENT_DATA *arguments, const char *name,
    const std::function<int(SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *, sm50_error_t *)>
        &compile
) {
  Sha1HashState h;
  auto hash = [&](const auto &...values) { (h.update(values), ...); };
  auto bytes = [&](const void *data, size_t size) {
    h.update(uint64_t(size));
    if (size)
      h.update(data, size);
  };
  bytes("d3d12", strlen("d3d12"));
  hash(AIRCONV_VERSION, device->GetGPUModel(), uint64_t(shaders.size()));
  bytes(name, strlen(name));
  for (auto shader : shaders) {
    if (shader.BytecodeLength) {
      auto id = MetalShaderIdentity(shader);
      hash(id.size, id.digest);
    } else {
      hash(uint64_t(0));
    }
  }
  for (auto arg = arguments; arg; arg = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)arg->next) {
    hash(arg->type);
    // binding the whole structure makes new members require a key change, without hashing padding or pointers
    switch (arg->type) {
    case SM50_SHADER_COMMON: {
      auto &[next, type, metal, flags, width] = *(SM50_SHADER_COMMON_DATA *)arg;
      hash(metal, flags, width);
      break;
    }
    case SM50_SHADER_PSO_PIXEL_SHADER: {
      auto &[next, type, mask, dual, depth, unorm, formats, statistics, coverage, centered, single, paired, clips,
             culls, cull_depth, blend, bounds, late, conservative, coarse, rate, quads, diamonds, biased, hull,
             forced, unorm24] = *(SM50_SHADER_PSO_PIXEL_SHADER_DATA *)arg;
      hash(mask, dual, depth, unorm, formats, statistics, coverage, centered, single, paired, clips, culls, cull_depth,
           blend, bounds, late, conservative, coarse, rate, quads, diamonds, biased, hull, forced, unorm24);
      break;
    }
    case SM50_SHADER_IA_INPUT_LAYOUT: {
      auto &[next, type, format, slots, count, elements] = *(SM50_SHADER_IA_INPUT_LAYOUT_DATA *)arg;
      hash(format, slots, count);
      for (uint32_t i = 0; i < count; i++) {
        auto &[reg, slot, offset, attribute, step, rate] = elements[i];
        hash(reg, slot, offset, attribute, uint32_t(step), uint32_t(rate));
      }
      break;
    }
    case SM50_SHADER_PSO_GEOMETRY_SHADER: {
      auto &[next, type, strip, cut, index, primitive, pass, statistics, clips, culls, quads, diamonds, biased,
             barycentrics, conservative, flat, noperspective, mesh_only, hull, inner] =
          *(SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *)arg;
      hash(strip, cut, index, primitive, pass, statistics, clips, culls, quads, diamonds, biased, barycentrics,
           conservative, flat, noperspective, mesh_only, hull, inner);
      break;
    }
    case SM50_SHADER_GS_PASS_THROUGH: {
      auto &data = *(SM50_SHADER_GS_PASS_THROUGH_DATA *)arg;
      hash(data.DataEncoded, data.RasterizationDisabled, data.ClipDistanceVaryings, data.CullDistanceVaryings);
      break;
    }
    case SM50_SHADER_PSO_TESSELLATOR: {
      auto &[next, type, factor, size, groups, geometry, conservative, flat, noperspective, barycentrics] =
          *(SM50_SHADER_PSO_TESSELLATOR_DATA *)arg;
      // `geometry` is the conversion state of a shader among `shaders`, which tell whether there is one
      hash(factor, size, groups, conservative, flat, noperspective, barycentrics);
      break;
    }
    case SM50_SHADER_ROOT_SIGNATURE:
    case SM50_SHADER_ROOT_SIGNATURE2: {
      // the bytes are the pipeline's root signature's, which its digest names
      auto &[next, type, code, length, samplers] = *(SM50_SHADER_ROOT_SIGNATURE_DATA *)arg;
      hash(root_signature->Digest, samplers);
      break;
    }
    case SM50_SHADER_STREAM_OUTPUT: {
      auto &[next, type, count, elements, strides, rasterized, counting, single_pass] = *(SM50_SHADER_STREAM_OUTPUT_DATA *)arg;
      hash(count, strides, rasterized, counting, single_pass);
      // offsets count preceding elements of each slot, including gaps (D3D11.3 14.3)
      for (uint32_t i = 0; i < count; i++)
        hash(elements[i].reg_id, elements[i].component, elements[i].stream, elements[i].output_slot);
      break;
    }
    case SM50_SHADER_MESH_SHADER: {
      auto &[next, type, pixel, conservative, amplified, triangles, slices, flat, noperspective, barycentrics] =
          *(SM50_SHADER_MESH_SHADER_DATA *)arg;
      hash(bool(pixel), conservative, amplified, triangles, slices, flat, noperspective, barycentrics);
      break;
    }
    case SM50_SHADER_ROOT_CONSTANTS: {
      auto &[next, type, parameter, count, values] = *(SM50_SHADER_ROOT_CONSTANTS_DATA *)arg;
      hash(parameter, count);
      bytes(values, count * sizeof(uint32_t));
      break;
    }
    default:
      ERR("Unknown shader compilation argument: ", arg->type);
      return {};
    }
  }
  auto key = h.final();
  auto &cache = ShaderCache::getInstance(WMTMetalVersion(device->GetMetalVersion()));
  // MULLION_SHADER_CACHE=0 converts every request: nothing is reused, in the process either
  const bool enabled = bool(cache.getReader());
  auto &shared = device->functions;
  // the pipeline keeps the function and what it was loaded from, for a pipeline library that stores it
  auto keep = [&](std::shared_ptr<const MTLD3D12Device::SharedFunction> kept) {
    std::lock_guard lock(pipeline->shader_mutex);
    pipeline->cached_shaders.emplace(key, kept->data);
    pipeline->functions.push_back(kept);
    return kept->function;
  };
  auto share = [&](WMT::Reference<WMT::Function> function, WMT::Reference<WMT::DispatchData> data) {
    auto kept = std::make_shared<const MTLD3D12Device::SharedFunction>(std::move(function), std::move(data));
    if (enabled) {
      std::lock_guard lock(shared.mutex);
      auto &made = shared.made[key];
      if (auto other = made.lock())
        kept = other;
      else
        made = kept;
    }
    return keep(kept);
  };
  // the function a pipeline of the device already holds
  auto made = [&]() -> WMT::Reference<WMT::Function> {
    if (!enabled)
      return {};
    std::unique_lock lock(shared.mutex);
    if (auto found = shared.made.find(key); found != shared.made.end())
      if (auto kept = found->second.lock()) {
        lock.unlock();
        return keep(kept);
      }
    return {};
  };
  if (auto function = made())
    return function;
  auto load = [&](const WMT::Reference<WMT::DispatchData> &data, WMT::Reference<WMT::Error> &error) {
    auto library = device->GetMTLDevice().newLibrary(data, error);
    auto function = library ? library.newFunction(name) : WMT::Reference<WMT::Function>{};
    return function ? share(function, data) : function;
  };
  WMT::Reference<WMT::DispatchData> stored;
  {
    std::lock_guard lock(pipeline->shader_mutex);
    if (auto found = pipeline->cached_shaders.find(key); found != pipeline->cached_shaders.end())
      stored = found->second;
  }
  if (stored) {
    WMT::Reference<WMT::Error> error;
    auto function = load(stored, error);
    if (!function)
      ERR("Failed to load library shader ", name, ": ", error ? error.description().getUTF8String() : "no such function");
    return function;
  }
  WMT::Reference<WMT::Error> error;
  auto cached = [&]() -> WMT::Reference<WMT::Function> {
    WMT::Reference<WMT::DispatchData> data;
    if (auto reader = cache.getReader())
      data = reader.get(key);
    if (data) {
      if (auto function = load(data, error))
        return function;
      if (auto writer = cache.getWriter())
        writer.set(key, {});
    }
    return {};
  };
  if (auto function = cached())
    return function;
  static mullion::mutex pending_mutex;
  static mullion::condition_variable completed;
  static std::unordered_set<Sha1Digest> pending;
  struct Conversion {
    Sha1Digest key;
    Conversion(Sha1Digest key) : key(key) {}
    ~Conversion() {
      {
        std::lock_guard lock(pending_mutex);
        pending.erase(key);
      }
      completed.notify_all();
    }
  };
  std::optional<Conversion> conversion;
  if (enabled) {
    {
      std::unique_lock lock(pending_mutex);
      completed.wait(lock, [&] { return !pending.contains(key); });
      pending.insert(key);
      conversion.emplace(key);
    }
    // what the conversion waited for made is with its pipeline first: its write to the store is queued
    if (auto function = made())
      return function;
    if (auto function = cached())
      return function;
  }
  SM50ShaderBitcode bitcode;
  SM50Error sm50_error;
  if (compile(arguments, name, &bitcode, &sm50_error)) {
    ERR("Failed to compile ", name, ": ", SM50GetErrorMessageString(sm50_error));
    for (auto shader : shaders)
      MTLD3D12PipelineState::DumpShaders({shader});
    return {};
  }
  auto data = bitcode.take();
  auto function = load(data, error);
  if (!function) {
    ERR("Failed to load ", name, ": ", error ? error.description().getUTF8String() : "no such function");
    return {};
  }
  if (auto writer = cache.getWriter())
    writer.set(key, data);
  return function;
}

class MTLD3D12GraphicsPipelineStateImpl : public MTLD3D12PipelineObject<MTLD3D12GraphicsPipelineState> {
protected:
  MTL_SHADER_REFLECTION ref_vs;
  MTL_SHADER_REFLECTION ref_ps{};

  struct PipelineDescriptor {
    std::variant<WMTRenderPipelineInfo, WMTMeshRenderPipelineInfo> info;
    std::vector<WMT::Reference<WMT::Function>> functions;
    // by RenderTargets' key and the formats of the pass's targets the pipeline does not write, two to a word
    std::map<std::array<uint64_t, 5>, WMT::Reference<WMT::RenderPipelineState>> variants;
    // the geometry shader that counts pipeline statistics, made when first used
    std::function<WMT::Reference<WMT::Function>()> statistics_geometry_shader;
    WMT::Reference<WMT::Function> statistics_gs;
  };
  std::unordered_map<obj_handle_t, PipelineDescriptor> pipeline_descriptors_;
  mullion::mutex render_targets_mutex_;
  // the pixel shader made again when first needed: counting pipeline statistics, with its depth and stencil tests
  // after it (an occlusion query and the depth bounds test of a GPU without one), of coarse pixels (variable rate
  // shading), blending only the targets a pass binds, as Metal refuses a pipeline whose shader reads a target it has
  // no format for, with the depth it outputs for a pass that has depth (`depth`) and without it for one that has
  // none (`bare`)
  std::function<WMT::Reference<WMT::Function>(
      bool statistics, bool late, bool coarse, uint32_t blends, bool depth, bool bare
  )>
      pixel_shader_;
  std::unordered_map<uint32_t, WMT::Reference<WMT::Function>> pixel_shaders_;
  // the targets the pixel shader blends itself (ShaderBlend)
  uint32_t blend_mask_ = 0;
  // the formats of the description's render targets and depth stencil view, which a pass's views may differ from
  // (RenderTargets)
  WMTPixelFormat color_formats_[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
  WMTPixelFormat dsv_format_ = WMTPixelFormatInvalid;

  template <typename Info>
  WMT::Reference<WMT::RenderPipelineState>
  MetalPipeline(const Info &info, WMT::Reference<WMT::Error> &error) {
    return device_->Archived(info, error, [&](auto &info, auto &error) {
      return device_->GetMTLDevice().newRenderPipelineState(info, error);
    }, archive_key);
  }

  template <typename Info>
  WMT::Reference<WMT::RenderPipelineState>
  CreatePipeline(const Info &info, WMT::Reference<WMT::Error> &error,
                 std::function<WMT::Reference<WMT::Function>()> statistics_geometry_shader = {}) {
    auto pipeline = MetalPipeline(info, error);
    if (!pipeline || (!rtv_mask && !dsv_mask && !pixel_shader && !statistics_geometry_shader))
      return pipeline;
    std::lock_guard<mullion::mutex> lock(render_targets_mutex_);
    auto &descriptor = pipeline_descriptors_[pipeline.handle];
    descriptor.info = info;
    descriptor.statistics_geometry_shader = std::move(statistics_geometry_shader);
    descriptor.functions.emplace_back(WMT::Function(info.fragment_function));
    if constexpr (std::is_same_v<Info, WMTRenderPipelineInfo>) {
      descriptor.functions.emplace_back(WMT::Function(info.vertex_function));
    } else {
      descriptor.functions.emplace_back(WMT::Function(info.object_function));
      descriptor.functions.emplace_back(WMT::Function(info.mesh_function));
    }
    return pipeline;
  }

  WMT::Reference<WMT::DepthStencilState> dsso;
  WMT::Reference<WMT::DepthStencilState> dsso_depth_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_stencil_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_no_stencil;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly_no_stencil;

  // what a geometry pipeline's Metal pipelines are made of. a pipeline without a geometry shader keeps it, for the
  // topologies with adjacency a draw may bring: Metal has none, D3D12_PRIMITIVE_TOPOLOGY_TYPE does not tell them
  // from the others, and only a mesh stage can leave the adjacent vertices out (D3D11.3 8.15)
  struct GeometryInputs {
    // bytecode, the geometry shader's null for none (KeepShader)
    std::shared_ptr<const std::string> vs, gs;
    // private, as every reference a pipeline keeps to its root signature: on Windows the signature's count is the
    // same after the pipeline is made (vkd3d-proton, test_create_graphics_pipeline_state)
    Com<MTLD3D12RootSignature, false> root_signature;
    std::vector<SM50_IA_INPUT_ELEMENT> elements;
    SM50_SHADER_IA_INPUT_LAYOUT_DATA ia_layout;
    std::vector<SM50_STREAM_OUTPUT_ELEMENT2> so_elements;
    SM50_SHADER_STREAM_OUTPUT_DATA so;
    bool stream_output;
    SM50_SHADER_COMMON_DATA common;
    WMTMeshRenderPipelineInfo info;
    WMT::Reference<WMT::Function> ps;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut;
    uint32_t primitive; // D3D10_SB_PRIMITIVE of the topology type
    // without a geometry shader, the mesh stage passes the vertex shader's primitives on to the rasterizer
    bool pass_through;
    bool clip_distance_varyings, cull_distance_varyings;
    bool quad_lines, diamond_lines, depth_bias, barycentrics;
    // conservative rasterization, of the hull of a triangle's pixels where it can, and how the pixel shader
    // interpolates its inputs
    bool conservative, conservative_hull, conservative_inner;
    uint32_t flat_inputs, noperspective_inputs;
  };
  std::shared_ptr<GeometryInputs> topology_inputs_;
  // kept bytecode as Direct3D 12 describes it, none for none
  static D3D12_SHADER_BYTECODE
  Bytecode(const std::shared_ptr<const std::string> &kept) {
    return kept ? D3D12_SHADER_BYTECODE{kept->data(), kept->size()} : D3D12_SHADER_BYTECODE{};
  }
  // whether a pipeline's geometry shader can count pipeline statistics
  bool statistics_geometry_ = false;
  mullion::mutex topology_mutex_;
  // by topology and stream output's counting pass
  std::unordered_map<uint32_t, WMT::Reference<WMT::RenderPipelineState>> topology_variants_;
  // a geometry pipeline's variants (GeometryPipeline) by [strip][counting], but for `pso`, and which of them were
  // attempted: one that could not be made is not made again for every draw
  WMT::Reference<WMT::RenderPipelineState> geometry_variants_[2][2];
  bool geometry_attempted_[2][2] = {};
  // whether its primitives come in strips at all: points do not
  bool geometry_strips_ = false;

  static SM50_SHADER_COMPILATION_ARGUMENT_DATA *
  RootSignature(
      SM50_SHADER_ROOT_SIGNATURE_DATA &rootsig, ID3D12RootSignature *pRootSignature, void *next
  ) {
    rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
    rootsig.static_samplers = 0;
    rootsig.bytecode_length = static_cast<MTLD3D12RootSignature *>(pRootSignature)->GetBlob(&rootsig.bytecode);
    rootsig.next = next;
    return (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig;
  }

  // a geometry pipeline's Metal pipeline for lists or strips of `primitive` (D3D10_SB_PRIMITIVE): the vertex shader
  // in the object stage, reading indices through the index buffer view each draw binds, and in the mesh stage the
  // geometry shader, or without one what passes the primitives on to the rasterizer (`pass_through`), or nothing.
  // stream output's counting pass draws nothing
  // the geometry stage's arguments, its stream output in `so`
  static SM50_SHADER_PSO_GEOMETRY_SHADER_DATA
  GeometryArguments(
      GeometryInputs &in, SM50_SHADER_STREAM_OUTPUT_DATA &so, bool strip, bool counting, uint32_t primitive,
      bool pass_through, bool statistics, bool single = false
  ) {
    SM50_SHADER_PSO_GEOMETRY_SHADER_DATA pso_gs{};
    pso_gs.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
    pso_gs.strip_topology = strip;
    pso_gs.strip_cut = in.strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    pso_gs.strip_cut_index = in.strip_cut == D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF ? 0xffff : ~0u;
    pso_gs.input_primitive = primitive;
    pso_gs.pass_through = pass_through && !counting;
    pso_gs.pipeline_statistics = statistics;
    pso_gs.clip_distance_varyings = in.clip_distance_varyings;
    pso_gs.cull_distance_varyings = in.cull_distance_varyings && pso_gs.pass_through;
    pso_gs.quad_lines = in.quad_lines && pass_through && !counting;
    pso_gs.diamond_lines = in.diamond_lines && !counting && (in.gs || pass_through);
    pso_gs.depth_bias = in.depth_bias && !counting && (in.gs || pass_through);
    pso_gs.conservative = in.conservative && !counting && (in.gs || pass_through);
    pso_gs.conservative_hull = pso_gs.conservative && in.conservative_hull && !in.gs;
    pso_gs.conservative_inner = in.conservative_inner;
    pso_gs.barycentrics = in.barycentrics && (pso_gs.quad_lines || pso_gs.conservative || pso_gs.diamond_lines);
    pso_gs.flat_inputs = in.flat_inputs;
    pso_gs.noperspective_inputs = in.noperspective_inputs;
    so = in.so;
    so.counting = counting;
    so.single_pass = single && !counting;
    so.elements = in.so_elements.data();
    so.next = &in.common;
    pso_gs.next = in.stream_output ? (void *)&so : (void *)&in.common;
    return pso_gs;
  }

  WMT::Reference<WMT::Function>
  GeometryFunction(
      GeometryInputs &in, SM50Shader &shader_vs, SM50Shader &shader_gs, D3D12_SHADER_BYTECODE GS,
      SM50_SHADER_PSO_GEOMETRY_SHADER_DATA &pso_gs, HRESULT &status
  ) {
    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
    auto VS = Bytecode(in.vs);
    return CompileFunction(
        device_, this, in.root_signature.ptr(), std::array{VS, GS},
        RootSignature(rootsig, in.root_signature.ptr(), &pso_gs), "gs_main",
        [&](auto args, auto name, auto bitcode, auto error) {
          sm50_shader_t vs, gs;
          int result = shader_vs.Get(VS, vs, error) && shader_gs.Get(GS, gs, error)
                           ? SM50CompileGeometryPipelineGeometry(vs, gs, args, name, bitcode, error)
                           : int(SM50_COMPILE_FAILED);
          if (result)
            status = E_INVALIDARG;
          return result;
        }
    );
  }

  WMT::Reference<WMT::RenderPipelineState>
  GeometryVariant(
      const std::shared_ptr<GeometryInputs> &inputs, SM50Shader &shader_vs, SM50Shader &shader_gs,
      D3D12_SHADER_BYTECODE GS, bool strip, bool counting, uint32_t primitive, bool pass_through, HRESULT &status,
      bool single = false, bool mesh_only = false, WMT::Reference<WMT::RenderPipelineState> *target = nullptr,
      std::vector<std::function<void()>> *later = nullptr
  ) {
    status = E_FAIL;
    auto &in = *inputs;
    WMT::Reference<WMT::RenderPipelineState> variant;
    WMT::Reference<WMT::Error> err;
    auto VS = Bytecode(in.vs);
    SM50_SHADER_STREAM_OUTPUT_DATA so;
    auto pso_gs = GeometryArguments(in, so, strip, counting, primitive, pass_through, false, single);
    pso_gs.mesh_only = mesh_only;
    in.ia_layout.elements = in.elements.data();
    in.ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_VIEW;
    in.ia_layout.next = &pso_gs;
    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig_vs;
    auto args_vs = RootSignature(rootsig_vs, in.root_signature.ptr(), &in.ia_layout);
    auto vs_func = CompileFunction(
        device_, this, in.root_signature.ptr(), std::array{VS, GS}, args_vs, "vsgs_main", [&](auto args, auto name, auto bitcode, auto error) {
          sm50_shader_t vs, gs;
          int result = shader_vs.Get(VS, vs, error) && shader_gs.Get(GS, gs, error)
                           ? SM50CompileGeometryPipelineVertex(vs, gs, args, name, bitcode, error)
                           : int(SM50_COMPILE_FAILED);
          if (result)
            status = E_INVALIDARG;
          return result;
        }
    );
    if (!vs_func)
      return variant;
    // a mesh function alone needs no other
    auto gs_func = mesh_only ? vs_func : GeometryFunction(in, shader_vs, shader_gs, GS, pso_gs, status);
    if (!gs_func)
      return variant;
    // a pipeline statistics query's variant counts in the geometry shader as well
    std::function<WMT::Reference<WMT::Function>()> statistics;
    if (GS.pShaderBytecode && !counting) {
      // the list's variant, made with the pipeline, has set it before one made at a draw would
      if (!statistics_geometry_)
        statistics_geometry_ = true;
      statistics = [this, inputs, strip, primitive, pass_through, single] {
        auto &in = *inputs;
        auto VS = Bytecode(in.vs), GS = Bytecode(in.gs);
        SM50Shader shader_vs, shader_gs;
        SM50_SHADER_STREAM_OUTPUT_DATA so;
        auto pso_gs = GeometryArguments(in, so, strip, false, primitive, pass_through, true, single);
        HRESULT status;
        return GeometryFunction(in, shader_vs, shader_gs, GS, pso_gs, status);
      };
    }
    auto info = in.info;
    info.object_function = mesh_only ? obj_handle_t{} : vs_func.handle;
    info.mesh_function = gs_func.handle;
    bool rasterized = (GS.pShaderBytecode || pass_through) && !counting && (!in.stream_output || so.rasterized_stream != ~0u);
    info.fragment_function = rasterized ? in.ps.handle : obj_handle_t{};
    info.rasterization_enabled = rasterized;
    info.payload_memory_length = mesh_only ? 0
                                 : !counting && SM50StreamOutputDirect(single, !!GS.pShaderBytecode, pass_through)
                                     ? SM50_STREAM_OUTPUT_DIRECT_PAYLOAD_SIZE
                                     : SM50GeometryPayloadSize(vertex_registers);
    // `later`: Metal's compile of it into `*target` on a compile thread (DeferredPipeline), as a plain pipeline's.
    // its functions are made here, where what is wrong with the shaders shows, and go with it
    if (later) {
      later->push_back([this, target, inputs, info, vs_func, gs_func, statistics = std::move(statistics)]() mutable {
        WMT::Reference<WMT::Error> err;
        if (!(*target = CreatePipeline(info, err, std::move(statistics))))
          ERR("Failed to create geometry PSO of shaders ", name, ": ", err.description().getUTF8String());
      });
      status = S_OK;
      return variant;
    }
    if (!(variant = CreatePipeline(info, err, std::move(statistics)))) {
      ERR("Failed to create geometry PSO of shaders ", name, ": ", err.description().getUTF8String());
      DumpShaders({VS, GS});
    } else {
      status = S_OK;
    }
    if (target)
      *target = variant;
    return variant;
  }

  // an object function for a conservative mesh shader without an amplification shader: each of its threadgroups, one
  // thread for each of the D3D grid's groups, launches the group's `slices` mesh threadgroups and gives them its ID as
  // the payload (SM50_SHADER_MESH_SHADER_DATA)
  WMT::Reference<WMT::Function>
  ConservativeObject(uint32_t slices) {
    auto source = std::string(R"(#include <metal_stdlib>
using namespace metal;
struct Group {
  uint3 id;
};
[[object]] void conservative_object(uint3 group [[threadgroup_position_in_grid]], object_data Group &payload [[payload]],
                                    mesh_grid_properties grid) {
  payload.id = group;
  grid.set_threadgroups_per_grid(uint3()") + std::to_string(slices) + R"(, 1, 1));
}
)";
    WMT::Reference<WMT::Error> err;
    auto library = device_->GetMTLDevice().newLibraryWithSource(source, err);
    if (!library) {
      ERR("Failed to compile the conservative rasterizer's object function: ", err.description().getUTF8String());
      return {};
    }
    return library.newFunction("conservative_object");
  }

  // a fragment function for a pipeline without a pixel shader that does what a pixel shader would: discards the pixels
  // whose squares miss the polygon the mesh stage passes on in SM50_CONSERVATIVE_VARYINGS, as airconv's conservative
  // pixel shaders do, writing their depth; of no sample in the depth bounds of a GPU without the test, keeping the
  // samples that are, as SM50_SHADER_PSO_PIXEL_SHADER_DATA's depth_bounds does; keeps the samples of the pipeline's
  // sample mask, which Metal's pipelines do not have, as SM50_SHADER_PSO_PIXEL_SHADER_DATA's sample_mask does; and
  // discards those of a primitive `culls` cull distances cull, as its cull_distances does (SM50_CULL_VARYING), then
  // writing the depth where the pipeline clamps it (`cull_depth`, as cull_depth does). the device keeps one of each
  WMT::Reference<WMT::Function>
  TestFragment(bool conservative, bool depth, bool bounds, uint32_t sample_mask, uint32_t culls, bool cull_depth) {
    std::lock_guard<mullion::mutex> lock(device_->test_fragments_mutex);
    auto &function = device_->test_fragments[{conservative, depth, bounds, sample_mask, culls, cull_depth}];
    if (!function)
      function = CompileTestFragment(conservative, depth, bounds, sample_mask, culls, cull_depth);
    return function;
  }

  // `depth`: it writes the depth, as a conservative rasterizer's that may discard does (a hull's too, whose pixels
  // it does not test)
  WMT::Reference<WMT::Function>
  CompileTestFragment(bool conservative, bool depth, bool bounds, uint32_t sample_mask, uint32_t culls, bool cull_depth) {
    // and a clamped depth where it may discard by cull distance
    depth |= conservative || (culls && cull_depth);
    bool masked = bounds || sample_mask != ~0u;
    auto corners = std::to_string(SM50_CONSERVATIVE_CORNERS);
    std::string source = "#include <metal_stdlib>\nusing namespace metal;\nstruct In {\n  float4 position [[position]];\n";
    for (uint32_t i = 0; conservative && i < SM50_CONSERVATIVE_VARYINGS; i++)
      source += "  float v" + std::to_string(i) + " [[user(mullion_conservative" + std::to_string(i) + "), flat]];\n";
    for (uint32_t i = 0; i < culls; i++)
      source += "  float cull" + std::to_string(i) + " [[user(" SM50_CULL_VARYING + std::to_string(i) + "), center_no_perspective]];\n";
    source += "};\nstruct Out {\n";
    source += depth ? "  float z [[depth(any)]];\n" : "";
    source += masked ? "  uint samples [[sample_mask]];\n" : "";
    // a function of no outputs, which only discards, returns nothing
    bool outputs = depth || masked;
    std::string ret = outputs ? "  return out;\n" : "  return;\n";
    source += std::string("};\nfragment ") + (outputs ? "Out" : "void") + " test_fragment(In in [[stage_in]]";
    if (bounds)
      source += ", constant uint2 &bounds [[buffer(" + std::to_string(SM50_BINDING_INDEX_DEPTH_BOUNDS) +
                ")]], device const uchar *samples [[buffer(" + std::to_string(SM50_BINDING_INDEX_DEPTH_BOUNDS_SAMPLES) + ")]]";
    source += outputs ? ") {\n  Out out;\n" : ") {\n";
    for (uint32_t i = 0; i < culls; i++) {
      auto v = "in.cull" + std::to_string(i);
      source += "  if (" + v + " == 0 && dfdx(" + v + ") == 0 && dfdy(" + v + ") == 0) {\n    discard_fragment();\n  " + ret + "  }\n";
    }
    if (conservative) {
      source += "  float2 v[] = {";
      for (uint32_t k = 0; k < SM50_CONSERVATIVE_CORNERS; k++)
        source += "{in.v" + std::to_string(2 * k) + ", in.v" + std::to_string(2 * k + 1) + "}, ";
      source += R"(};
  const float half_pixel = 0.5 + 1.0 / 256;
  float2 center = floor(in.position.xy) + 0.5, low = v[0], high = v[0];
  float area = 0;
  for (int k = 0; k < )" + corners + R"(; k++) {
    float2 a = v[k], b = v[(k + 1) % )" + corners + R"(];
    low = min(low, a), high = max(high, a), area += a.x * b.y - b.x * a.y;
  }
  bool outside = any(center + half_pixel < low) || any(center - half_pixel > high);
  float inward = area > 0 ? 1 : -1;
  for (int k = 0; k < )" + corners + R"(; k++) {
    float2 a = v[k], b = v[(k + 1) % )" + corners + R"(];
    float2 n = float2(a.y - b.y, b.x - a.x) * inward;
    outside |= dot(n, center - a) + (abs(n.x) + abs(n.y)) * half_pixel < 0;
  }
  if (outside)
    discard_fragment();
)";
    }
    if (depth)
      source += "  out.z = in.position.z;\n";
    if (masked)
      source += "  out.samples = " +
                std::string(bounds ? "(bounds.x ? samples[uint(in.position.y) * bounds.y + uint(in.position.x)] : ~0u)"
                                   : "~0u") +
                " & " + std::to_string(sample_mask) + "u;\n  if (!out.samples)\n    discard_fragment();\n";
    source += ret + "}\n";
    WMT::Reference<WMT::Error> err;
    auto library = device_->GetMTLDevice().newLibraryWithSource(source, err);
    if (!library) {
      ERR("Failed to compile the fragment function of a pipeline without a pixel shader: ", err.description().getUTF8String());
      return {};
    }
    return library.newFunction("test_fragment");
  }

public:
  MTLD3D12GraphicsPipelineStateImpl(MTLD3D12Device *pDevice) :
      MTLD3D12PipelineObject<MTLD3D12GraphicsPipelineState>(pDevice) {
    IsComputePipelineState = FALSE;
  }

  // a compile of its Metal pipeline that has not begun is dropped, and one under way finished, before what it makes
  // the pipeline of goes
  ~MTLD3D12GraphicsPipelineStateImpl() {
    if (deferred)
      deferred->Cancel();
  }

  // made when first drawn
  WMT::RenderPipelineState
  TopologyPipeline(D3D12_PRIMITIVE_TOPOLOGY topology, bool counting) final {
    bool patch = topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
                 topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST;
    if (patch != patches)
      return {};
    std::lock_guard<mullion::mutex> lock(topology_mutex_);
    auto &variant = topology_variants_[topology * 2 + counting];
    if (!variant && topology_inputs_) {
      auto start = device_->NamesPasses() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
      auto &in = *topology_inputs_;
      SM50Shader shader_vs, no_gs;
      HRESULT hr;
      bool strip = topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ || topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
      auto primitive = patch ? D3D_PRIMITIVE_1_CONTROL_POINT_PATCH + (topology - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST)
                       : in.primitive == D3D_PRIMITIVE_LINE ? D3D_PRIMITIVE_LINE_ADJ
                                                            : D3D_PRIMITIVE_TRIANGLE_ADJ;
      // patches only stream out: nothing rasterizes them without a tessellator
      variant = GeometryVariant(topology_inputs_, shader_vs, no_gs, {}, strip, counting, primitive, !patch, hr);
      device_->RetainShaderParse(Bytecode(in.vs), shader_vs);
      if (variant && device_->NamesPasses())
        device_->PipelineMade(name, "graphics", start);
    }
    return variant;
  }

  WMT::RenderPipelineState
  GeometryPipeline(bool strip, bool counting) final {
    if (strip && !geometry_strips_)
      return {};
    std::lock_guard<mullion::mutex> lock(topology_mutex_);
    auto &variant = geometry_variants_[strip][counting];
    if (!variant && !geometry_attempted_[strip][counting] && topology_inputs_) {
      geometry_attempted_[strip][counting] = true;
      auto start = device_->NamesPasses() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
      auto &in = *topology_inputs_;
      HRESULT hr;
      auto GS = Bytecode(in.gs);
      SM50Shader shader_vs, shader_gs;
      variant = GeometryVariant(
          topology_inputs_, shader_vs, shader_gs, GS, strip, counting, in.primitive, in.pass_through, hr,
          strip ? so_single_strip : so_single
      );
      device_->RetainShaderParse(Bytecode(in.vs), shader_vs);
      device_->RetainShaderParse(GS, shader_gs);
      if (variant && device_->NamesPasses())
        device_->PipelineMade(name, "graphics", start);
    }
    return variant;
  }

  bool
  BlendFactorIsDualSource(D3D12_BLEND Blend) {
    return (Blend >= D3D12_BLEND_SRC1_COLOR) && (Blend <= D3D12_BLEND_INV_SRC1_ALPHA);
  }

  template <typename RenderPipelineInfo>
  HRESULT
  InitializePSO(
      const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, RenderPipelineInfo &info, bool &dual_source_blending,
      SM50_SHADER_BLEND (&blend)[8]
  ) {
    if (pDesc->NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
      return FAIL(E_INVALIDARG);
    auto is_dual_source = [this](const D3D12_RENDER_TARGET_BLEND_DESC &rt) {
      return rt.BlendEnable &&
             (BlendFactorIsDualSource(rt.SrcBlendAlpha) || BlendFactorIsDualSource(rt.SrcBlend) ||
              BlendFactorIsDualSource(rt.DestBlendAlpha) || BlendFactorIsDualSource(rt.DestBlend));
    };
    const bool rt0_dual_source = is_dual_source(pDesc->BlendState.RenderTarget[0]);
    if (pDesc->BlendState.IndependentBlendEnable) {
      for (unsigned i = 1; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
        if (is_dual_source(pDesc->BlendState.RenderTarget[i]))
          return FAIL(E_INVALIDARG);
        if (rt0_dual_source && pDesc->BlendState.RenderTarget[i].BlendEnable)
          return FAIL(E_INVALIDARG);
      }
    }
    HRESULT hr;
    MTL_DXGI_FORMAT_DESC format_desc;
    for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
      if (pDesc->RTVFormats[i] == DXGI_FORMAT_UNKNOWN)
        continue;
      auto &rt = info.colors[i];
      auto Format = pDesc->RTVFormats[i];
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc))) {
        return hr;
      }
      auto renderTarget = pDesc->BlendState.RenderTarget[pDesc->BlendState.IndependentBlendEnable ? i : 0];

      if (renderTarget.BlendEnable && renderTarget.LogicOpEnable)
        return FAIL(E_INVALIDARG);

      if (pDesc->BlendState.IndependentBlendEnable && renderTarget.LogicOpEnable)
        return FAIL(E_INVALIDARG);

      if (rt0_dual_source && i != 0) {
        if (ref_ps.PixelShader.ValidRenderTargets & (1u << i))
          return FAIL(E_INVALIDARG);
        // Metal rejects any color attachment beyond slot 0 when dual-source blending is enabled;
        // an undeclared PS output leaves the target untouched regardless.
        continue;
      }

      // Windows accepts non-renderable formats as null slots (vkd3d-proton test_render_target_support_validation).
      if (!any_bit_set(device_->GetMTLPixelFormatCapability(format_desc.PixelFormat) & FormatCapability::Color))
        continue;
      rt.pixel_format = color_formats_[i] = format_desc.PixelFormat;
      rtv_mask |= 1u << i;

      // an undeclared output leaves the target alone even with blending (D3D11.3 16.9.1)
      rt.write_mask = (ref_ps.PixelShader.ValidRenderTargets & (1u << i))
                          ? RenderTargetWriteMask(rt.pixel_format, kColorWriteMaskMap[renderTarget.RenderTargetWriteMask])
                          : WMTColorWriteMaskNone;

      if (rt.pixel_format == WMTPixelFormatRGB9E5Float)
        rt.write_mask = (rt.write_mask & ~WMTColorWriteMaskAlpha) ? WMTColorWriteMaskAll : 0;

      // blend modes have no effect on undeclared outputs (D3D11.3 16.9.1).
      if (renderTarget.BlendEnable && (ref_ps.PixelShader.ValidRenderTargets & (1u << i))) {
        if (!any_bit_set(device_->GetMTLPixelFormatCapability(rt.pixel_format) & FormatCapability::Blend)) {
          WARN("CreateGraphicsPipelineState: pixel format ", rt.pixel_format, " is not blendable");
          return E_INVALIDARG;
        }
        if (i == 0 && rt0_dual_source)
          dual_source_blending = true;
        rt.alpha_blend_operation = kBlendOpMap[renderTarget.BlendOpAlpha];
        rt.rgb_blend_operation = kBlendOpMap[renderTarget.BlendOp];
        rt.blending_enabled = renderTarget.BlendEnable;
        rt.src_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.SrcBlendAlpha];
        rt.src_rgb_blend_factor = kBlendFactorMap[renderTarget.SrcBlend];
        rt.dst_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.DestBlendAlpha];
        rt.dst_rgb_blend_factor = kBlendFactorMap[renderTarget.DestBlend];
      }
      if (ref_ps.PixelShader.ValidRenderTargets & (1u << i))
        blend[i] = ShaderBlend(rt, renderTarget, renderTarget.LogicOpEnable);
    }

    if (pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN) {
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), pDesc->DSVFormat, format_desc))) {
        return hr;
      }
      auto dsv_flags = dsv_mask = DepthStencilPlanarFlags(format_desc.PixelFormat);
      dsv_format_ = format_desc.PixelFormat;
      if (dsv_flags & 1)
        info.depth_pixel_format = format_desc.PixelFormat;
      if (dsv_flags & 2)
        info.stencil_pixel_format = format_desc.PixelFormat;
    } else if (auto &ds = pDesc->DepthStencilState;
               !pDesc->RasterizerState.ForcedSampleCount &&
               ((ds.DepthEnable && (ds.DepthFunc != D3D12_COMPARISON_FUNC_ALWAYS ||
                                    ds.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO || ds.StencilEnable)) ||
                ds.StencilEnable || depth_bounds || depth_bounds_emulated)) {
      // D3D12 asks for the bound view's format, but titles that test depth or stencil without one rely on drivers
      // testing the view bound (vkd3d-proton keeps it: "A workaround for SottR, which creates pipelines with
      // DSV_UNKNOWN, but still insists on using a depth buffer", libs/vkd3d/state.c). a test of ALWAYS that writes
      // nothing, with no stencil test, is off, as there. a forced sample count rasterizes with no view and no depth
      // test (D3D11.3 3.5.6.2), so such a pipeline keeps the view out as before
      dsv_mask = 3;
      dsv_any_format = true;
    }

    if constexpr (std::is_same_v<RenderPipelineInfo, WMTRenderPipelineInfo>) {
      switch (pDesc->PrimitiveTopologyType) {
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT:
        info.input_primitive_topology = WMTPrimitiveTopologyClassPoint;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:
        info.input_primitive_topology = WMTPrimitiveTopologyClassLine;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH:
        info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
        break;
      default:
        break;
      }
    }

    // a description left at zero has one sample (Unreal Engine 5's pipelines; vkd3d-proton draws them so). a pass
    // with no targets rasterizes the forced count (d3d12_command_list.cpp), and its pipeline with it, but for a
    // target-independent rasterizer's one
    uint32_t samples = !rtv_mask && !dsv_mask && pDesc->RasterizerState.ForcedSampleCount
                           ? (forced ? 1 : pDesc->RasterizerState.ForcedSampleCount)
                           : std::max(pDesc->SampleDesc.Count, 1u);
    info.raster_sample_count = RasterSampleCount(device_->GetMTLDevice(), samples);
    paired_samples = info.raster_sample_count < samples;
    // refused before its shaders are compiled for a pipeline Metal would refuse
    if (!info.raster_sample_count) {
      WARN("InitializePSO: ", samples, " samples, which this GPU does not rasterize");
      return FAIL(E_INVALIDARG);
    }
    // Metal refuses a mesh pipeline that asks for indirect command buffers on GPUs before Apple9, where mesh draws
    // never go in them (d3d12_command_allocator.cpp)
    info.support_indirect_command_buffers = std::is_same_v<RenderPipelineInfo, WMTRenderPipelineInfo> ||
                                            device_->GetMTLDevice().supportsFamily(WMTGPUFamilyApple9);

    uint32_t static_samplers_bit =
        (pDesc->pRootSignature && static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->NumStaticSamplers)
            ? (1u << SM50_BINDING_INDEX_STATIC_SAMPLERS)
            : 0u;
    uint32_t common_immutable = (1u << SM50_BINDING_INDEX_ROOT_ARGUMENTS) | static_samplers_bit |
                                (1u << SM50_BINDING_INDEX_VIEW_INSTANCE);
    info.immutable_fragment_buffers = common_immutable | (1u << SM50_BINDING_INDEX_DEPTH_RANGES) |
                                      (1u << SM50_BINDING_INDEX_DEPTH_BOUNDS) |
                                      (1u << SM50_BINDING_INDEX_SHADING_RATE);
    if constexpr (std::is_same_v<RenderPipelineInfo, WMTRenderPipelineInfo>) {
      info.immutable_vertex_buffers =
          common_immutable | (1u << SM50_BINDING_INDEX_VERTEX_BUFFER) | (1u << SM50_BINDING_INDEX_RASTER_SCALE);
    } else {
      info.immutable_object_buffers =
          common_immutable | (1u << SM50_BINDING_INDEX_VERTEX_BUFFER) |
          (1u << SM50_BINDING_INDEX_TESSELLATION_TEMPLATES);
      info.immutable_mesh_buffers =
          common_immutable | (1u << SM50_BINDING_INDEX_VERTEX_BUFFER) | (1u << SM50_BINDING_INDEX_VIEWPORTS) |
          (1u << SM50_BINDING_INDEX_RASTER_SCALE) | (1u << SM50_BINDING_INDEX_TESSELLATION_TEMPLATES);
    }

    // Metal takes no alpha-to-coverage with an integer target 0, and takes it from the color the fragment function
    // returns, which a target 0 the pixel shader blends itself (ShaderBlend) has blended: the pixel shader makes the
    // coverage then
    info.alpha_to_coverage_enabled = pDesc->BlendState.AlphaToCoverageEnable && !ref_ps.PixelShader.HasCoverageOutput &&
                                     !IsIntegerFormat(WMTPixelFormat(ORIGINAL_FORMAT(info.colors[0].pixel_format))) &&
                                     !blend[0].blend;
    for (unsigned i = 0; i < std::size(blend); i++)
      blend_mask_ |= uint32_t(blend[i].blend) << i;
    shader_blend = blend_mask_;

    return S_OK;
  }

  void
  InitializeDSSO(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, const D3D12_DEPTH_STENCIL_DESC2 *depth_stencil2) {
    WMTDepthStencilInfo info{};
    info.depth_compare_function = WMTCompareFunctionAlways;
    info.depth_write_enabled = false;
    info.front_stencil.enabled = false;
    info.back_stencil.enabled = false;
    if (pDesc->DepthStencilState.DepthEnable) {
      info.depth_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.DepthFunc];
      info.depth_write_enabled = pDesc->DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
    }
    writes_depth = info.depth_write_enabled;

    if (pDesc->DepthStencilState.StencilEnable) {
      info.front_stencil.enabled = true;
      info.back_stencil.enabled = true;

      info.front_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilPassOp];
      info.front_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilFailOp];
      info.front_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilDepthFailOp];
      info.front_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.FrontFace.StencilFunc];
      info.front_stencil.write_mask = pDesc->DepthStencilState.StencilWriteMask;
      info.front_stencil.read_mask = pDesc->DepthStencilState.StencilReadMask;

      info.back_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilPassOp];
      info.back_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilFailOp];
      info.back_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilDepthFailOp];
      info.back_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.BackFace.StencilFunc];
      info.back_stencil.write_mask = depth_stencil2 ? depth_stencil2->BackFace.StencilWriteMask
                                                  : pDesc->DepthStencilState.StencilWriteMask;
      info.back_stencil.read_mask = depth_stencil2 ? depth_stencil2->BackFace.StencilReadMask
                                                 : pDesc->DepthStencilState.StencilReadMask;
    }

    dsso = device_->DepthStencilState(info);
    {
      auto info_depth_readonly = info;
      info_depth_readonly.depth_write_enabled = false;
      dsso_depth_readonly = device_->DepthStencilState(info_depth_readonly);
    }
    {
      auto info_stencil_readonly = info;
      info_stencil_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_stencil_readonly = device_->DepthStencilState(info_stencil_readonly);
    }
    {
      auto info_readonly = info;
      info_readonly.depth_write_enabled = false;
      info_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_readonly = device_->DepthStencilState(info_readonly);
    }
    {
      auto info_nostencil = info;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_no_stencil = device_->DepthStencilState(info_nostencil);
    }
    {
      auto info_nostencil = info;
      info_nostencil.depth_write_enabled = false;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_readonly_no_stencil = device_->DepthStencilState(info_nostencil);
    }
  }

  void
  InitializeRasterizerState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    fill_mode =
        pDesc->RasterizerState.FillMode == D3D12_FILL_MODE_SOLID ? WMTTriangleFillModeFill : WMTTriangleFillModeLines;
    switch (pDesc->RasterizerState.CullMode) {
    case D3D12_CULL_MODE_BACK:
      cull_mode = WMTCullModeBack;
      break;
    case D3D12_CULL_MODE_FRONT:
      cull_mode = WMTCullModeFront;
      break;
    case D3D12_CULL_MODE_NONE:
      cull_mode = WMTCullModeNone;
      break;
    }
    depth_clip_mode = pDesc->RasterizerState.DepthClipEnable ? WMTDepthClipModeClip : WMTDepthClipModeClamp;
    depth_bias = pDesc->RasterizerState.DepthBias;
    scole_scale = pDesc->RasterizerState.SlopeScaledDepthBias;
    depth_bias_clamp = pDesc->RasterizerState.DepthBiasClamp;
    winding = pDesc->RasterizerState.FrontCounterClockwise ? WMTWindingCounterClockwise : WMTWindingClockwise;
    forced_sample_count = !pDesc->RasterizerState.ForcedSampleCount ? 0
                          : forced && !rtv_mask && !dsv_mask
                              ? 1
                              : RasterSampleCount(device_->GetMTLDevice(), pDesc->RasterizerState.ForcedSampleCount);
  }

  // AS and MS make a mesh shader pipeline: the amplification shader, if any, is Metal's object stage, the mesh shader
  // its mesh stage
  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, D3D12_SHADER_BYTECODE AS, D3D12_SHADER_BYTECODE MS,
             const D3D12_DEPTH_STENCIL_DESC2 *depth_stencil2, const D3D12_VIEW_INSTANCING_DESC *views) {
    const auto &rasterizer = pDesc->RasterizerState;
    if ((rasterizer.FillMode != D3D12_FILL_MODE_SOLID && rasterizer.FillMode != D3D12_FILL_MODE_WIREFRAME) ||
        rasterizer.CullMode < D3D12_CULL_MODE_NONE || rasterizer.CullMode > D3D12_CULL_MODE_BACK)
      return E_INVALIDARG;
    // Windows refuses a shader given for a stage that is of another stage's kind (vkd3d-proton,
    // test_mismatching_pso_stages); Metal's compiler ends on a vertex shader converted for the pixel stage
    using namespace microsoft;
    const std::pair<D3D12_SHADER_BYTECODE, int> stages[] = {
        {pDesc->VS, D3D10_SB_VERTEX_SHADER}, {pDesc->PS, D3D10_SB_PIXEL_SHADER},        {pDesc->DS, D3D11_SB_DOMAIN_SHADER},
        {pDesc->HS, D3D11_SB_HULL_SHADER},   {pDesc->GS, D3D10_SB_GEOMETRY_SHADER},     {AS, D3D12_SB_AMPLIFICATION_SHADER},
        {MS, D3D12_SB_MESH_SHADER}};
    for (auto &[code, kind] : stages)
      if (code.pShaderBytecode && ShaderProgramType(code.pShaderBytecode, code.BytecodeLength) != kind)
        return E_INVALIDARG;
    // RTVFormats has eight. Windows refuses a format given for a render target past NumRenderTargets, and stream
    // output with a root signature that does not allow it (vkd3d-proton, test_create_graphics_pipeline_state)
    if (pDesc->NumRenderTargets > std::size(pDesc->RTVFormats))
      return E_INVALIDARG;
    for (unsigned i = pDesc->NumRenderTargets; i < std::size(pDesc->RTVFormats); i++)
      if (pDesc->RTVFormats[i] != DXGI_FORMAT_UNKNOWN)
        return E_INVALIDARG;
    if (pDesc->StreamOutput.NumEntries && !static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)->StreamOutput)
      return E_INVALIDARG;
    // D3D12_RASTERIZER_DESC, ForcedSampleCount: only 0, 1, 4, 8 and optionally 16 are valid; Metal rasterizes the
    // sample counts its textures take
    if (rasterizer.ForcedSampleCount != 0 && rasterizer.ForcedSampleCount != 1 && rasterizer.ForcedSampleCount != 4 &&
        rasterizer.ForcedSampleCount != 8 && rasterizer.ForcedSampleCount != 16)
      return E_INVALIDARG;
    if (rasterizer.ForcedSampleCount > 1 && !TargetIndependent(pDesc, MS) &&
        !RasterSampleCount(device_->GetMTLDevice(), rasterizer.ForcedSampleCount))
      return E_INVALIDARG;
    if (rasterizer.ConservativeRaster != D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF) {
      D3D12_FEATURE_DATA_D3D12_OPTIONS support{};
      HRESULT hr = device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &support, sizeof(support));
      if (FAILED(hr))
        return hr;
      if (rasterizer.ConservativeRaster != D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON ||
          support.ConservativeRasterizationTier == D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED ||
          rasterizer.FillMode != D3D12_FILL_MODE_SOLID)
        return E_INVALIDARG;
    }
    // D3D12_VIEW_INSTANCING_DESC: at most D3D12_MAX_VIEW_INSTANCE_COUNT views, each with a location, and no flag but
    // masking. none, or a count of 0, is one view, 0, at no location (D3D12 View Instancing)
    if (views && views->ViewInstanceCount) {
      if (views->ViewInstanceCount > D3D12_MAX_VIEW_INSTANCE_COUNT || !views->pViewInstanceLocations ||
          (views->Flags & ~D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING))
        return FAIL(E_INVALIDARG);
      view_count = views->ViewInstanceCount;
      view_masking = views->Flags & D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING;
      for (uint32_t i = 0; i < view_count; i++) {
        auto &location = views->pViewInstanceLocations[i];
        view_instances[i] = {i, location.RenderTargetArrayIndex, location.ViewportArrayIndex, 0};
      }
    }
    auto start = device_->NamesPasses() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
    stream_output = pDesc->StreamOutput.NumEntries;
    mesh_shader = MS.pShaderBytecode;
    // a pipeline with a mesh shader "must not have any other shader types attached (VS, GS, HS, DS)" (DirectX-Specs,
    // Mesh Shader, CreatePipelineState); its input layout and topology type are ignored (vkd3d-proton's
    // test_mesh_shader_create_pipeline, on Windows)
    if (mesh_shader && (pDesc->VS.pShaderBytecode || pDesc->HS.pShaderBytecode || pDesc->DS.pShaderBytecode ||
                        pDesc->GS.pShaderBytecode || stream_output))
      return FAIL(E_INVALIDARG);
    if (AS.pShaderBytecode && !mesh_shader)
      return FAIL(E_INVALIDARG);
    pixel_shader = pDesc->PS.pShaderBytecode;
    strip_cut = pDesc->IBStripCutValue;

    bool tessellation = pDesc->HS.pShaderBytecode;
    // stream output runs through the geometry pipeline, with or without a geometry shader; after a tessellator the
    // geometry shader runs in the tessellation pipeline's mesh stage
    geometry_shader = !tessellation && (pDesc->GS.pShaderBytecode || stream_output);
    if (tessellation != !!pDesc->DS.pShaderBytecode)
      return FAIL(E_INVALIDARG);

    if (!pDesc->VS.pShaderBytecode && !mesh_shader) {
      ERR("no vertex shader");
      return E_INVALIDARG;
    }

    HRESULT hr;

    struct CachedShader {
      MTLD3D12Device *device;
      D3D12_SHADER_BYTECODE code;
      SM50Shader shader;
      ~CachedShader() {
        device->RetainShaderParse(code, shader);
      }
    };
    CachedShader cached_vs{device_, pDesc->VS}, cached_hs{device_, pDesc->HS}, cached_ds{device_, pDesc->DS},
        cached_gs{device_, pDesc->GS}, cached_ps{device_, pDesc->PS}, cached_as{device_, AS}, cached_ms{device_, MS};
    auto &shader_vs = cached_vs.shader, &shader_hs = cached_hs.shader, &shader_ds = cached_ds.shader,
         &shader_gs = cached_gs.shader, &shader_ps = cached_ps.shader, &shader_as = cached_as.shader,
         &shader_ms = cached_ms.shader;

    MTL_SHADER_REFLECTION ref_hs, ref_ds, ref_gs, ref_as, ref_ms;
    WMT::Reference<WMT::Error> err;

    SM50_SHADER_COMMON_DATA common;
    common.flags = SM50_SHADER_FLAG(device_->GetShaderFlags() | left_out | (view_count ? SM50_SHADER_FLAG_VIEW_INSTANCING : 0));
    common.type = SM50_SHADER_COMMON;
    common.metal_version = device_->GetMetalVersion();
    common.simd_width = device_->GetSIMDWidth();
    common.next = nullptr;

    auto root_signature = [&](SM50_SHADER_ROOT_SIGNATURE_DATA &rootsig, void *next) {
      return RootSignature(rootsig, pDesc->pRootSignature, next);
    };
    auto function = [&](SM50Shader &shader, D3D12_SHADER_BYTECODE code, SM50_SHADER_COMPILATION_ARGUMENT_DATA *args,
                        const char *name, D3D12_SHADER_BYTECODE linked = {}) {
      auto shaders = std::array{code, linked};
      return CompileFunction(
          device_, this, static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature),
          std::span(shaders).first(linked.pShaderBytecode ? 2 : 1), args, name,
          [&shader, code](auto args, auto name, auto bitcode, auto error) {
            sm50_shader_t initialized;
            return shader.Get(code, initialized, error) ? SM50Compile(initialized, args, name, bitcode, error)
                                                        : int(SM50_COMPILE_FAILED);
          }
      );
    };
    Name({pDesc->VS, pDesc->HS, pDesc->DS, pDesc->GS, pDesc->PS, MS, AS});

    if (mesh_shader) {
      if (FAILED(hr = InitializeShader(device_, MS, &shader_ms, &ref_ms)) ||
          (AS.pShaderBytecode && FAILED(hr = InitializeShader(device_, AS, &shader_as, &ref_as))))
        return hr;
      std::copy_n(ref_ms.ThreadgroupSize, 3, mesh_threads);
      if (AS.pShaderBytecode)
        std::copy_n(ref_as.ThreadgroupSize, 3, object_threads);
    } else if (FAILED(hr = InitializeShader(device_, pDesc->VS, &shader_vs, &ref_vs)))
      return hr;
    if (tessellation && (FAILED(hr = InitializeShader(device_, pDesc->HS, &shader_hs, &ref_hs)) ||
                         FAILED(hr = InitializeShader(device_, pDesc->DS, &shader_ds, &ref_ds))))
      return hr;
    if (pDesc->GS.pShaderBytecode && FAILED(hr = InitializeShader(device_, pDesc->GS, &shader_gs, &ref_gs)))
      return hr;
    // points and lines take no depth bias (D3D11.3 15.10): those of the last stage that makes primitives. the topology
    // type's point, line and triangle are D3D_PRIMITIVE's
    uint32_t made = pDesc->GS.pShaderBytecode ? ref_gs.OutputPrimitive
                    : tessellation             ? ref_hs.OutputPrimitive
                    : mesh_shader              ? ref_ms.OutputPrimitive
                                               : uint32_t(pDesc->PrimitiveTopologyType);
    unbiased = made == D3D_PRIMITIVE_POINT || made == D3D_PRIMITIVE_LINE;
    // a geometry shader of points, lines or triangles takes what the stage before it makes: the primitives of the
    // topology type, with their adjacency or without, or the tessellator's, which have none. Direct3D 12 refuses
    // another input (vkd3d-proton's test_gs_topology_mismatch, which runs on Windows)
    if (auto input = pDesc->GS.pShaderBytecode ? ref_gs.GeometryShader.Primitive : 0;
        input && input <= D3D_PRIMITIVE_TRIANGLE_ADJ) {
      bool adjacent = input == D3D_PRIMITIVE_LINE_ADJ || input == D3D_PRIMITIVE_TRIANGLE_ADJ;
      uint32_t takes = input == D3D_PRIMITIVE_LINE_ADJ       ? D3D_PRIMITIVE_LINE
                       : input == D3D_PRIMITIVE_TRIANGLE_ADJ ? D3D_PRIMITIVE_TRIANGLE
                                                             : input;
      // D3D12_PRIMITIVE_TOPOLOGY_TYPE's point, line and triangle are D3D_PRIMITIVE's, and the tessellator's two
      // windings are both triangles
      uint32_t made = tessellation
                          ? std::min<uint32_t>(ref_hs.Tessellator.OutputPrimitive, MTL_TESSELLATOR_OUTPUT_TRIANGLE_CW)
                          : uint32_t(pDesc->PrimitiveTopologyType);
      if (tessellation ? takes != made || adjacent
                       : pDesc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH && takes != made)
        return FAIL(E_INVALIDARG);
    }
    gs_instances = bool(pDesc->GS.pShaderBytecode) ? ref_gs.GeometryShader.InstanceCount : 1;
    // the stage before stream output and the rasterizer: the geometry shader, or the domain or vertex shader
    auto last_stage = pDesc->GS.pShaderBytecode ? pDesc->GS : tessellation ? pDesc->DS : pDesc->VS;
    std::vector<SM50_STREAM_OUTPUT_ELEMENT2> so_elements;
    SM50_SHADER_STREAM_OUTPUT_DATA so_data{};
    if (stream_output) {
      if (FAILED(hr = ExtractStreamOutputElements(
              last_stage.pShaderBytecode, std::span(pDesc->StreamOutput.pSODeclaration, pDesc->StreamOutput.NumEntries),
              std::span(pDesc->StreamOutput.pBufferStrides, pDesc->StreamOutput.NumStrides), so_elements
          )))
        return hr;
      so_data.type = SM50_SHADER_STREAM_OUTPUT;
      so_data.num_elements = so_elements.size();
      so_data.elements = so_elements.data();
      for (uint32_t b = 0; b < std::min(pDesc->StreamOutput.NumStrides, 4u); b++)
        so_data.strides[b] = pDesc->StreamOutput.pBufferStrides[b];
      so_data.rasterized_stream = pDesc->StreamOutput.RasterizedStream == D3D12_SO_NO_RASTERIZED_STREAM
                                      ? ~0u
                                      : pDesc->StreamOutput.RasterizedStream;
      so_data.next = &common;
    }
    // the alpha-to-coverage state and the cull distances read the pixel shader's reflection
    if (pDesc->PS.pShaderBytecode && FAILED(hr = InitializeShader(device_, pDesc->PS, &shader_ps, &ref_ps)))
      return hr;
    // a vertex shader's cull distances discard whole primitives (D3D11.3 15.4.2), which Metal can only by primitive:
    // the mesh stage passes the vertex shader's primitives on, less those, unless the pixel shader discards their
    // pixels (`culls`, below). it also rasterizes what stream output without a geometry shader streams out of the
    // object stage
    vertex_registers = mesh_shader ? 0 : ref_vs.NumOutputElement;
    bool plain = !mesh_shader && !tessellation && !pDesc->GS.pShaderBytecode;
    // conservative rasterization dilates a vertex shader's triangles in the mesh stage, which passes them on
    // (D3D12_CONSERVATIVE_RASTERIZATION_TIER_1); it does not apply to points and lines (D3D11.3 15.17)
    bool requested = pDesc->RasterizerState.ConservativeRaster == D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
    // a target-independent rasterizer (TargetIndependent) is the conservative hull of one raster sample, whose pixels
    // the pixel shader tests the forced samples of (SM50_SHADER_PSO_PIXEL_SHADER_DATA's forced_samples)
    forced = TargetIndependent(pDesc, MS);
    conservative =
        forced || (requested && (!plain || pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE));
    // a geometry shader's triangles are grown where it emits them, when they fit a mesh; a domain shader's
    // triangles in pieces of their workloads, when one of its triangles fits one; after a mesh shader, or where they
    // do not fit, those triangles rasterize as usual for now
    bool geometry_grows = !mesh_shader && pDesc->GS.pShaderBytecode && ref_gs.GeometryShader.ConservativeFits;
    // a mesh shader's triangles in slices of its groups' (SM50_SHADER_MESH_SHADER_DATA), when its outputs fit, in one
    // slice where the shader writes resources
    bool mesh_grows = mesh_shader && ref_ms.MeshConservativeTriangles;
    auto tessellated = microsoft::D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE(tessellation ? ref_hs.Tessellator.OutputPrimitive : 0);
    bool domain_grows = tessellation && !pDesc->GS.pShaderBytecode &&
                        (tessellated == microsoft::D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW ||
                         tessellated == microsoft::D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW) &&
                        dxbc::tessellation_pieces(
                            1, microsoft::D3D11_SB_TESSELLATOR_DOMAIN(ref_hs.Tessellator.Domain), tessellated,
                            ref_ds.PostTessellator.MeshVertexSize, true
                        ).primitives;
    // points and lines rasterize as usual, a geometry shader's or a tessellator's too
    bool triangles = mesh_shader                ? true
                     : pDesc->GS.pShaderBytecode ? ref_gs.GeometryShader.ConservativeFits
                     : tessellation          ? tessellated == microsoft::D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CW ||
                                         tessellated == microsoft::D3D11_SB_TESSELLATOR_OUTPUT_TRIANGLE_CCW
                                             : true;
    if (conservative && !plain && !triangles)
      conservative = false;
    if (conservative && !plain && !geometry_grows && !domain_grows && !mesh_grows) {
      static std::once_flag warned;
      std::call_once(warned, [] {
        WARN("CreatePipelineState: conservative rasterization of primitives too large to grow, or after a mesh shader "
             "that writes resources, is not implemented yet; those pipelines rasterize as usual");
      });
      conservative = false;
    }
    // the pixel shader can discard the pixels of a triangle a cull distance culls instead, before anything else it does
    // (SM50_CULL_VARYING), the vertex shader drawn as usual: not a pixel shader whose depth and stencil tests come first,
    // which a discard leaves done, not lines, points or wireframe, which rasterize one edge of a triangle without its
    // third vertex, and not where the varyings, those the vertex shader writes or those the pixel shader reads, would be
    // more than Metal passes. a discard costs an opaque pipeline the
    // GPU's removal of hidden surfaces (2 to 3 times the GPU time of 10 to 20 layers drawn back to front, many times
    // that with blending, where the mesh stage costs 10-20% more), so only a pipeline that has lost it
    // already culls in its pixel shader: one whose pixel shader may discard, writes depth or uses UAVs, and blends no
    // target
    bool blends = false;
    for (unsigned i = 0; i < pDesc->NumRenderTargets && i < 8; i++) {
      auto &target = pDesc->BlendState.RenderTarget[pDesc->BlendState.IndependentBlendEnable ? i : 0];
      blends |= target.BlendEnable || target.LogicOpEnable;
    }
    bool prefer_mesh = !pDesc->PS.pShaderBytecode ||
                                (!ref_ps.PixelShader.Discards && !ref_ps.PixelShader.DepthOutput && !ref_ps.UAVSlotMask) ||
                                blends || pDesc->BlendState.AlphaToCoverageEnable;
    uint32_t culls = !prefer_mesh && plain &&
                             ref_vs.CullDistances && pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE &&
                             pDesc->RasterizerState.FillMode == D3D12_FILL_MODE_SOLID && !stream_output &&
                             !conservative && !(pDesc->PS.pShaderBytecode && ref_ps.PixelShader.EarlyTests) &&
                             PixelShaderVaryings(pDesc->PS) + ref_vs.ClipDistances + ref_vs.CullDistances <= 124 &&
                             VertexShaderVaryings(pDesc->VS) + ref_vs.ClipDistances + ref_vs.CullDistances <= 124
                         ? ref_vs.CullDistances
                         : 0;
    // and passes lines on as quadrilaterals (D3D11.3 15.14.1, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA) on a target of more
    // than one sample: the rasterizer description's remarks give the line flags to multisampled targets, so a single
    // sample's lines are aliased
    bool multisampled_lines = pDesc->RasterizerState.MultisampleEnable &&
                              (pDesc->SampleDesc.Count > 1 || pDesc->RasterizerState.ForcedSampleCount > 1);
    bool quad_lines = plain && pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE && multisampled_lines;
    // and aliased lines and wireframe triangles' edges as quadrilaterals whose pixels the pixel shader tests by the
    // diamond rule (D3D11.3 3.4.3, 15.13, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's diamond_lines)
    // a geometry shader's emitted lines and wireframe triangles too, where they fit its mesh, not after a tessellator
    bool geometry = !mesh_shader && !tessellation && pDesc->GS.pShaderBytecode && !stream_output;
    auto emits = [&](microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY topology) {
      return geometry && ref_gs.GeometryShader.OutputTopology == uint32_t(topology);
    };
    bool wireframe = pDesc->RasterizerState.FillMode == D3D12_FILL_MODE_WIREFRAME;
    // whose pixel shader tests the rule and writes the depth: one that forces early tests keeps Metal's lines
    diamond_lines = pDesc->PS.pShaderBytecode && !ref_ps.PixelShader.EarlyTests && !conservative &&
                    (plain ? (pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE && !quad_lines) ||
                                 (pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && wireframe)
                           : ref_gs.GeometryShader.DiamondFits &&
                                 ((emits(microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP) && !multisampled_lines) ||
                                  (emits(microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) && wireframe)));
    // and triangles drawn without a depth stencil view with their depth bias, which Metal adds only to a depth attachment,
    // where the pixel shader reads z (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's depth_bias)
    biased_triangles = pDesc->PS.pShaderBytecode && ref_ps.PixelShader.PositionDepth && !conservative &&
                       pDesc->DSVFormat == DXGI_FORMAT_UNKNOWN && !wireframe &&
                       (pDesc->RasterizerState.DepthBias || pDesc->RasterizerState.SlopeScaledDepthBias != 0) &&
                       (plain ? pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE
                              : ref_gs.GeometryShader.ConservativeFits && emits(microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP));
    depth_bias_unit = DepthBiasUnit(pDesc->DSVFormat);
    bias_units = pDesc->RasterizerState.DepthBias, bias_clamp = pDesc->RasterizerState.DepthBiasClamp,
    bias_slope = pDesc->RasterizerState.SlopeScaledDepthBias;
    // a plain vertex shader without a position runs for what it writes and draws nothing: its function returns
    // void (RasterizationDisabled) and its Metal pipeline does not rasterize. clip distances keep the old path
    const bool unrasterized = plain && !pDesc->PS.pShaderBytecode && !stream_output && !ref_vs.ClipDistances &&
                              !VertexShaderOutputsPosition(pDesc->VS);
    bool pass_through = plain && !unrasterized && pDesc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH &&
                        ((ref_vs.CullDistances && !culls) || (stream_output && so_data.rasterized_stream == 0) || quad_lines ||
                         diamond_lines || biased_triangles || conservative);
    geometry_shader |= pass_through;
    // a mesh stage that runs a shader of the pipeline's reads its root arguments; the vertex shader's primitives passed
    // on alone read none (mesh_only below runs the vertex shader there too)
    mesh_reads_root_arguments = mesh_shader || tessellation || pDesc->GS.pShaderBytecode;
    mesh_instances = bool(pDesc->GS.pShaderBytecode) ? gs_instances : pass_through;
    // as the geometry stage's arguments have them (GeometryArguments): its invocations share mesh threadgroups where
    // the pipeline rasterizes what it emits as it is
    gs_mesh_invocations = bool(pDesc->GS.pShaderBytecode) && !tessellation
                              ? SM50GeometryMeshInvocations(
                                    ref_gs.GeometryShader.MeshInvocations, conservative || diamond_lines || biased_triangles,
                                    stream_output
                                )
                              : 1;
    adjacency = plain && (pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ||
                          pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    patches = plain && stream_output && pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    bool mesh = tessellation || geometry_shader || mesh_shader;
    // a vertex shader's triangles at one raster sample, which Metal rasterizes at the pixel's center: the mesh stage
    // passes on the hull of the pixels each touches, and the pixel shader tests none of them (and so discards
    // none, which keeps Metal's hidden surface removal). a pixel shader that reads its inputs at each vertex needs the
    // three corners as Metal's primitive. a forced rasterizer's point is its square's hull: each of its vertices the
    // point's own
    bool point = pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    conservative_hull = (forced && point) ||
                        (conservative && pass_through && pDesc->SampleDesc.Count <= 1 &&
                         (forced || pDesc->RasterizerState.ForcedSampleCount <= 1) &&
                         !(pDesc->PS.pShaderBytecode && ref_ps.PixelShader.VertexValues));
    // at more than one raster sample, a pixel shader whose runs are seen tests the last pre-raster stage's clip
    // distances itself (D3D11.3 15.4.1), where Metal would cut the primitive and run a pixel on the cut once for each
    // piece. at one sample a pixel's center is in one piece alone, and Metal's cut spares the pixels past it: Unreal
    // Engine's virtual shadow maps clip what they draw across a 16384 pixel map to a few of its pages this way. a
    // geometry shader after tessellation still clips in Metal, and so does a conservative rasterizer's grown triangle, whose varyings are
    // linear in the window, and a diamond line clipped in the mesh stage. a forced rasterizer's shader clips the forced
    // samples
    uint32_t clips = pDesc->PS.pShaderBytecode && !mesh_shader && !(tessellation && pDesc->GS.pShaderBytecode) &&
                             (forced || (!conservative && !diamond_lines &&
                                         std::max(pDesc->SampleDesc.Count, pDesc->RasterizerState.ForcedSampleCount) > 1 &&
                                         (ref_ps.UAVSlotMask || ref_ps.PixelShader.HasCoverageInput)))
                         ? (pDesc->GS.pShaderBytecode ? ref_gs : tessellation ? ref_ds : ref_vs).ClipDistances
                         : 0;
    // what the stage before the rasterizer takes of it
    SM50_SHADER_GS_PASS_THROUGH_DATA clip_data{};
    clip_data.type = SM50_SHADER_GS_PASS_THROUGH;
    clip_data.DataEncoded = ~0u;
    clip_data.ClipDistanceVaryings = clips;
    clip_data.CullDistanceVaryings = culls;
    clip_data.RasterizationDisabled = unrasterized;
    clip_data.next = &common;
    auto root = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature);
    buffers_only = !mesh_shader && !tessellation && !pDesc->GS.pShaderBytecode && !stream_output &&
                   !ref_vs.NumArguments && !ref_ps.NumArguments && root && root->ResourceHeapQword == ~0u;
    ps_primitive_id = pDesc->PS.pShaderBytecode && ref_ps.PixelShader.PrimitiveID;
    uses_uav = (mesh_shader ? ref_ms.UAVSlotMask | (AS.pShaderBytecode ? ref_as.UAVSlotMask : 0) : ref_vs.UAVSlotMask) ||
               (tessellation && (ref_hs.UAVSlotMask || ref_ds.UAVSlotMask)) ||
               (pDesc->GS.pShaderBytecode && ref_gs.UAVSlotMask) || (pDesc->PS.pShaderBytecode && ref_ps.UAVSlotMask);

    SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout;
    data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
    data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_NONE;
    std::vector<SM50_IA_INPUT_ELEMENT> elements(pDesc->InputLayout.NumElements);
    // a mesh shader has no input assembler
    if (mesh_shader)
      elements.clear();
    hr = mesh_shader ? S_OK
                     : ExtractMTLInputLayoutElements(
                           device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                           pDesc->InputLayout.NumElements, elements.data(), &data_ia_layout.num_elements
                       );
    if (FAILED(hr))
      return hr;
    if (mesh_shader)
      data_ia_layout.num_elements = 0;
    elements.resize(data_ia_layout.num_elements);
    data_ia_layout.elements = elements.data();
    slot_mask = 0;
    for (auto &element : elements)
      slot_mask |= (1 << element.slot);
    data_ia_layout.slot_mask = slot_mask;

    WMT::Reference<WMT::Function> ps_func;
    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);
    WMTMeshRenderPipelineInfo mesh_info;
    WMT::InitializeMeshRenderPipelineInfo(mesh_info);
    bool dual_source_blending = false;
    SM50_SHADER_BLEND blend[8] = {};
    if (FAILED(hr = mesh ? InitializePSO(pDesc, mesh_info, dual_source_blending, blend)
                         : InitializePSO(pDesc, info, dual_source_blending, blend)))
      return hr;

    // the sample mask selects output samples, which rendering with UAVs alone has none of (D3D11.3 3.5.6.4)
    bool attached = pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN ||
                    std::any_of(pDesc->RTVFormats, pDesc->RTVFormats + pDesc->NumRenderTargets,
                                [](auto format) { return format != DXGI_FORMAT_UNKNOWN; });
    uint32_t sample_mask = attached ? pDesc->SampleMask : ~0u;
    // paired samples keep a sample where either of its two is kept, past the raster samples all kept as before
    if (paired_samples) {
      uint32_t raster = mesh ? mesh_info.raster_sample_count : info.raster_sample_count, kept = ~0u << raster;
      for (uint32_t i = 0; i < raster; i++)
        kept |= (sample_mask >> 2 * i & 3 ? 1u : 0u) << i;
      sample_mask = kept;
    }
    // a plain pipeline's vertex shader converts on a compile thread while this one converts the pixel shader, and is
    // taken below (Wait converts it here when no compile thread has begun it). it reads these locals: on any return
    // before that, the guard drops or finishes it first
    WMT::Reference<WMT::Function> vs_func;
    data_ia_layout.next = &clip_data;
    struct VertexConversion {
      std::shared_ptr<DeferredPipeline> job;
      ~VertexConversion() {
        if (job)
          job->Cancel();
      }
    } vs_conversion;
    if (!mesh_shader && !geometry_shader && !tessellation && pDesc->PS.pShaderBytecode && DeferredPipeline::Enabled()) {
      vs_conversion.job = std::make_shared<DeferredPipeline>([&] {
        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
        vs_func = function(shader_vs, pDesc->VS, root_signature(rootsig, &data_ia_layout), "vs_main");
      });
      DeferredPipeline::Queue(vs_conversion.job);
    }

    if (pDesc->PS.pShaderBytecode) {
      auto sha1 = MetalShaderIdentity(pDesc->PS).digest;

      std::string ps_name = "ps_main" + sha1.string().substr(0, 8);

      SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps;
      data_ps.dual_source_blending = dual_source_blending;
      data_ps.disable_depth_output =
          (mesh ? mesh_info.depth_pixel_format : info.depth_pixel_format) == WMTPixelFormatInvalid;
      data_ps.unorm_output_reg_mask = 0;
      data_ps.sample_mask = sample_mask;
      data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
      data_ps.next = &common;
      data_ps.pipeline_statistics = false;
      data_ps.alpha_to_coverage = pDesc->BlendState.AlphaToCoverageEnable && !ref_ps.PixelShader.HasCoverageOutput &&
                                  !(mesh ? mesh_info.alpha_to_coverage_enabled : info.alpha_to_coverage_enabled);
      // one sample rasterizes at the pixel center, and the targets' samples with it (D3D11.3 3.5.6.2)
      data_ps.single_raster_sample = attached && pDesc->RasterizerState.ForcedSampleCount == 1;
      data_ps.clip_distances = clips;
      data_ps.cull_distances = culls;
      data_ps.cull_depth = culls && !pDesc->RasterizerState.DepthClipEnable;
      std::copy(std::begin(blend), std::end(blend), data_ps.blend);
      data_ps.centered_samples =
          data_ps.single_raster_sample || pDesc->SampleDesc.Quality == DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN;
      data_ps.paired_samples = paired_samples;
      data_ps.depth_bounds = depth_bounds_emulated;
      data_ps.late_tests = false;
      data_ps.conservative = conservative;
      data_ps.conservative_hull = conservative_hull;
      data_ps.forced_samples = forced ? pDesc->RasterizerState.ForcedSampleCount : 0;
      data_ps.quad_lines = quad_lines && ref_ps.PixelShader.Barycentrics;
      data_ps.diamond_lines = diamond_lines;
      data_ps.depth_bias = biased_triangles;
      data_ps.coarse_shading = false;
      // D24's depth, which Metal keeps as 32-bit float, is the shader's rounded to 24 bits (D3D11.3 17.11)
      data_ps.unorm24_depth = pDesc->DSVFormat == DXGI_FORMAT_D24_UNORM_S8_UINT && ref_ps.PixelShader.DepthOutput;
      // the primitive's shading rate, from the stage before the rasterizer: a domain or mesh shader has none
      data_ps.shading_rate_varying = bool(pDesc->GS.pShaderBytecode)      ? ref_gs.ShadingRateOutput
                                     : tessellation || mesh_shader ? 0
                                                                   : ref_vs.ShadingRateOutput;
      coarse_shading = !ref_ps.PixelShader.FineShading;

      std::array<WMTPixelFormat, std::size(data_ps.pixel_formats)> formats{};
      for (unsigned i = 0; i < pDesc->NumRenderTargets; i++)
        formats[i] = mesh ? mesh_info.colors[i].pixel_format : info.colors[i].pixel_format;
      auto outputs = PixelShaderOutputFormats(ref_ps.PixelShader, {formats.data(), pDesc->NumRenderTargets},
                                             dual_source_blending);
      std::copy(outputs.begin(), outputs.end(), data_ps.pixel_formats);

      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
      SM50_SHADER_ROOT_CONSTANTS_DATA root_constants{};
      auto ps_arguments = root_signature(rootsig, &data_ps);
      if (specialized_on) {
        root_constants = {ps_arguments, SM50_SHADER_ROOT_CONSTANTS, specialized_on->parameter,
                          uint32_t(specialized_on->values.size()), specialized_on->values.data()};
        ps_arguments = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&root_constants;
      }
      if (!(ps_func = function(shader_ps, pDesc->PS, ps_arguments, ps_name.c_str())))
        return FAIL(E_INVALIDARG);
      pixel_shader_ =
          [this, code = device_->KeepShader(pDesc->PS),
           signature = Com<MTLD3D12RootSignature, false>(static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature)),
           data_ps, common,
           ps_name](bool statistics, bool late, bool coarse, uint32_t blends, bool depth, bool bare) mutable {
            D3D12_SHADER_BYTECODE bytecode{code->data(), code->size()};
            SM50Shader shader;
            auto data = data_ps;
            data.pipeline_statistics = statistics;
            data.late_tests = late;
            data.coarse_shading = coarse;
            // Metal refuses a pipeline whose shader outputs depth without a depth format: the shader's depth is kept
            // only for a variant that has one (RenderTargets), and a draw without a depth stencil view goes without
            data.disable_depth_output = bare || (data.disable_depth_output && !depth);
            for (unsigned i = 0; i < std::size(data.blend); i++)
              if (!(blends >> i & 1))
                data.blend[i] = {};
            data.next = &common;
            SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
            auto arguments = RootSignature(rootsig, signature.ptr(), &data);
            SM50_SHADER_ROOT_CONSTANTS_DATA root_constants{};
            if (specialized_on) {
              root_constants = {arguments, SM50_SHADER_ROOT_CONSTANTS, specialized_on->parameter,
                                uint32_t(specialized_on->values.size()), specialized_on->values.data()};
              arguments = (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&root_constants;
            }
            auto name =
                ps_name + "_" +
                std::to_string(blends | statistics << 8 | late << 9 | coarse << 10 | depth << 11 | bare << 12);
            return CompileFunction(device_, this, signature.ptr(), std::span(&bytecode, 1), arguments, name.c_str(),
                                   [&](auto args, auto name, auto bitcode, auto error) {
                                     sm50_shader_t initialized;
                                     return shader.Get(bytecode, initialized, error)
                                                ? SM50Compile(initialized, args, name, bitcode, error)
                                                : int(SM50_COMPILE_FAILED);
                                   });
          };
    }

    // without a pixel shader, one that only does the tests a pixel shader would, and keeps the samples of a sample
    // mask that leaves some of the rasterizer's out (D3D11.3 17.17: "SampleMask is always applied")
    auto raster_samples = mesh ? mesh_info.raster_sample_count : info.raster_sample_count;
    uint32_t all_samples = raster_samples >= 32 ? ~0u : (1u << raster_samples) - 1;
    if ((sample_mask & all_samples) == all_samples)
      sample_mask = ~0u;
    // a hull's that tests the depth bounds or keeps a sample mask discards, so it writes the depth as a conservative
    // pixel shader that discards does
    if (!unrasterized && !ps_func &&
        ((conservative && !conservative_hull) || depth_bounds_emulated || sample_mask != ~0u || culls) &&
        !(ps_func = TestFragment(conservative && !conservative_hull, conservative, depth_bounds_emulated, sample_mask, culls,
                                 culls && !pDesc->RasterizerState.DepthClipEnable &&
                                     pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN)))
      return E_FAIL;

    auto geometry_inputs = [&] {
      auto in = std::make_shared<GeometryInputs>();
      in->vs = device_->KeepShader(pDesc->VS);
      if (pDesc->GS.pShaderBytecode)
        in->gs = device_->KeepShader(pDesc->GS);
      in->root_signature = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature);
      in->elements = elements;
      in->ia_layout = data_ia_layout;
      in->so_elements = so_elements;
      in->so = so_data;
      in->stream_output = stream_output;
      in->common = common;
      in->ps = ps_func;
      in->clip_distance_varyings = clips;
      in->cull_distance_varyings = culls;
      in->quad_lines = quad_lines;
      in->diamond_lines = diamond_lines;
      in->depth_bias = biased_triangles;
      in->barycentrics = ps_func && ref_ps.PixelShader.Barycentrics;
      in->strip_cut = pDesc->IBStripCutValue;
      in->primitive = pDesc->PrimitiveTopologyType;
      in->pass_through = pass_through;
      in->conservative = conservative;
      in->conservative_hull = conservative_hull;
      in->conservative_inner = ps_func && (forced || ref_ps.PixelShader.InnerCoverage);
      in->flat_inputs = ps_func ? ref_ps.PixelShader.FlatInputs : 0;
      in->noperspective_inputs = ps_func ? ref_ps.PixelShader.NoPerspectiveInputs : 0;
      WMT::InitializeMeshRenderPipelineInfo(in->info);
      bool dual_source = false;
      SM50_SHADER_BLEND blend[8] = {};
      if (FAILED(InitializePSO(pDesc, in->info, dual_source, blend)))
        in.reset();
      return in;
    };

    if (mesh_shader) {
      auto compile = [&](SM50Shader &shader, D3D12_SHADER_BYTECODE code, void *args, const char *name,
                         D3D12_SHADER_BYTECODE linked = {}) {
        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
        return function(shader, code, root_signature(rootsig, args), name, linked);
      };
      // the mesh shader names its outputs as the pixel shader's inputs, and without an amplification shader runs
      // DispatchMesh's grid itself (in parts, past Metal's limit)
      SM50_SHADER_MESH_SHADER_DATA link{&common, SM50_SHADER_MESH_SHADER, pDesc->PS.pShaderBytecode};
      link.amplified = AS.pShaderBytecode;
      object_stage = AS.pShaderBytecode || conservative;
      if (conservative) {
        link.conservative = true;
        link.triangles = ref_ms.MeshConservativeTriangles;
        link.slices = (std::max(ref_ms.MeshMaxPrimitives, 1u) + link.triangles - 1) / link.triangles;
        link.flat_inputs = pixel_shader ? ref_ps.PixelShader.FlatInputs : 0;
        link.noperspective_inputs = pixel_shader ? ref_ps.PixelShader.NoPerspectiveInputs : 0;
        link.barycentrics = pixel_shader && ref_ps.PixelShader.Barycentrics;
      }
      // the amplification shader asks for a conservative mesh shader's slices
      SM50_SHADER_MESH_SHADER_DATA amplified = link;
      amplified.pixel_shader_bytecode = nullptr;
      WMT::Reference<WMT::Function> as_func, ms_func = compile(shader_ms, MS, &link, "ms_main", pDesc->PS);
      if (!ms_func ||
          (AS.pShaderBytecode && !(as_func = compile(shader_as, AS, conservative ? (void *)&amplified : &common, "as_main")))) {
        DumpShaders({AS, MS});
        return FAIL(E_INVALIDARG);
      }
      if (conservative && !AS.pShaderBytecode && !(as_func = ConservativeObject(link.slices)))
        return E_FAIL;
      mesh_info.object_function = as_func.handle;
      mesh_info.mesh_function = ms_func.handle;
      mesh_info.fragment_function = ps_func.handle;
      mesh_info.rasterization_enabled = true;
      uint64_t ms_threads = uint64_t(ref_ms.ThreadgroupSize[0]) * ref_ms.ThreadgroupSize[1] * ref_ms.ThreadgroupSize[2];
      mesh_info.mesh_tgsize_is_multiple_of_sgwidth = ms_threads > 0 && (ms_threads % device_->GetSIMDWidth()) == 0;
      if (AS.pShaderBytecode) {
        uint64_t as_threads = uint64_t(ref_as.ThreadgroupSize[0]) * ref_as.ThreadgroupSize[1] * ref_as.ThreadgroupSize[2];
        mesh_info.object_tgsize_is_multiple_of_sgwidth = as_threads > 0 && (as_threads % device_->GetSIMDWidth()) == 0;
      }
      // the payload the object function declares (dxil_converter's InputPayload): Apple7 and Apple8 count it for
      // every object threadgroup against a draw's 4 GB of mesh memory, so the 16 KB a payload may be at most (D3D12
      // mesh shader specification, "Amplification shader output payload") would leave a grid of 2^18 groups no room
      // in whole 16 bytes: a draw of 65535 x 17 groups that rasterizes, with 12, drops a quarter of them without an
      // error, with 16 runs them all (a plain Metal probe with payloadMemoryLength set, M1 Pro)
      // other GPUs (Apple9 and later, whose draw has no such limit) keep the 16 KB a payload may be at most
      if (device_->mesh_bytes_per_draw == -1ull)
        mesh_info.payload_memory_length = as_func ? 16384 : 0;
      else
        mesh_info.payload_memory_length = AS.pShaderBytecode ? (std::max(ref_as.MeshPayloadSize, 4u) + 15) & ~15u
                                          : conservative     ? 16
                                                             : 0;
      // DispatchMesh splits a grid by what the pipeline itself says one may have
      if (DeferredPipeline::Enabled()) {
        // Metal's compile of it on a compile thread, with its functions, as a plain pipeline's below
        deferred = std::make_shared<DeferredPipeline>([self = this, mesh_info, as_func, ms_func, ps_func]() {
          WMT::Reference<WMT::Error> error;
          if (!(self->pso = self->CreatePipeline(mesh_info, error)))
            ERR("Failed to create mesh shader PSO of shaders ", self->name, ": ", error.description().getUTF8String());
          else
            self->mesh_grid_limit = self->pso.maxTotalThreadgroupsPerMeshGrid();
        });
        device_->Defer(deferred, archive_key);
      } else if (!(pso = CreatePipeline(mesh_info, err))) {
        ERR("Failed to create mesh shader PSO of shaders ", name, ": ", err.description().getUTF8String());
        DumpShaders({AS, MS, pDesc->PS});
        return E_FAIL;
      } else {
        mesh_grid_limit = pso.maxTotalThreadgroupsPerMeshGrid();
      }
    } else if (geometry_shader) {
      // a strip's primitives share vertices, so strips and lists each have their pipeline, and so has stream output's
      // counting pass of each. those a list draws with are made here; a strip's are made when a draw first needs them
      // (GeometryPipeline), as each is two conversions and a Metal pipeline, and most pipelines never draw a strip
      auto inputs = geometry_inputs();
      if (!inputs)
        return FAIL(E_FAIL);
      // D3D12_PRIMITIVE_TOPOLOGY_TYPE's point, line and triangle are D3D10_SB_PRIMITIVE's
      // stream output in one pass where each object threadgroup's primitives follow from its place: no index cuts
      // a strip, and a geometry shader, if any, emits the same each time
      rasterless = stream_output && so_data.rasterized_stream == ~0u;
      auto input = bool(pDesc->GS.pShaderBytecode) ? ref_gs.GeometryShader.Primitive : uint32_t(pDesc->PrimitiveTopologyType);
      bool fixed = stream_output && !patches && (!bool(pDesc->GS.pShaderBytecode) || ref_gs.GeometryShader.FixedEmits);
      so_single = SM50StreamOutputSinglePass(input, false, false, fixed);
      so_single_strip =
          SM50StreamOutputSinglePass(input, true, pDesc->IBStripCutValue != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED, fixed);
      // their Metal pipelines are compiled on compile threads (DeferredPipeline), all of them in one job a draw waits
      // for, as a plain pipeline's: a game that makes thousands of pipelines before it draws waits for none of them
      std::vector<std::function<void()>> later;
      auto *deferring = DeferredPipeline::Enabled() ? &later : nullptr;
      auto variant = [&](WMT::Reference<WMT::RenderPipelineState> &target, bool strip, bool counting = false,
                         bool mesh_only = false) {
        GeometryVariant(
            inputs, shader_vs, shader_gs, pDesc->GS, strip, counting, pDesc->PrimitiveTopologyType, pass_through, hr,
            strip ? so_single_strip : so_single, mesh_only, &target, deferring
        );
        return SUCCEEDED(hr);
      };
      geometry_strips_ = bool(pDesc->GS.pShaderBytecode) ? ref_gs.GeometryShader.Primitive != D3D_PRIMITIVE_POINT
                                                         : pDesc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
      // lists of triangles a vertex shader's cull distances pass through: a mesh function alone runs the vertex shader
      // and passes them on, with no object stage before it, which costs about as much as the triangles themselves
      // (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's mesh_only). strips keep the object stage, as do stream output,
      // conservative rasterization, quadrilateral lines and geometry shaders
      mesh_only = pass_through && !bool(pDesc->GS.pShaderBytecode) && ref_vs.CullDistances &&
                  pDesc->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && !stream_output &&
                  !conservative && !quad_lines && !diamond_lines && !biased_triangles;
      mesh_reads_root_arguments |= mesh_only;
      if (!patches && !variant(pso, false, false, mesh_only))
        return hr;
      // a one-pass variant has no counting pass
      if (!patches && stream_output && !so_single) {
        geometry_attempted_[false][true] = true;
        if (!variant(geometry_variants_[false][true], false, true))
          return hr;
      }
      topology_inputs_ = inputs;
      if (!later.empty()) {
        deferred = std::make_shared<DeferredPipeline>([jobs = std::move(later)] {
          for (auto &job : jobs)
            job();
        });
        device_->Defer(deferred, archive_key);
      }
    } else if (!tessellation) {
      if (vs_conversion.job) {
        vs_conversion.job->Wait();
      } else {
        SM50_SHADER_ROOT_SIGNATURE_DATA rootsig;
        vs_func = function(shader_vs, pDesc->VS, root_signature(rootsig, &data_ia_layout), "vs_main");
      }
      if (!vs_func)
        return FAIL(E_INVALIDARG);
      info.vertex_function = vs_func.handle;
      info.fragment_function = ps_func.handle;
      info.rasterization_enabled = !unrasterized;
      if (DeferredPipeline::Enabled()) {
        // the application can release its bytecode after creation. the job owns the functions,
        // and the pipeline's destructor cancels or finishes the job before releasing its target.
        deferred = std::make_shared<DeferredPipeline>([self = this, info, vs_func, ps_func]() {
          WMT::Reference<WMT::Error> error;
          if (!(self->pso = self->CreatePipeline(info, error)))
            ERR("Failed to create PSO of shaders ", self->name, ": ", error.description().getUTF8String());
        });
        device_->Defer(deferred, archive_key);
      } else if (!(pso = CreatePipeline(info, err))) {
        ERR("Failed to create PSO of shaders ", name, ": ", err.description().getUTF8String());
        DumpShaders({pDesc->VS, pDesc->PS});
        return E_FAIL;
      }
      if (adjacency && !(topology_inputs_ = geometry_inputs()))
        return FAIL(E_FAIL);
    } else {
      // every factor there is, and what a vertex of the domain shader's takes of a mesh
      SM50_SHADER_PSO_TESSELLATOR_DATA pso_tess{};
      pso_tess.type = SM50_SHADER_PSO_TESSELLATOR;
      pso_tess.max_potential_tess_factor = D3D12_TESSELLATOR_MAX_TESSELLATION_FACTOR;
      pso_tess.mesh_vertex_size = ref_ds.PostTessellator.MeshVertexSize;
      pso_tess.conservative = conservative;
      pso_tess.flat_inputs = pixel_shader ? ref_ps.PixelShader.FlatInputs : 0;
      pso_tess.noperspective_inputs = pixel_shader ? ref_ps.PixelShader.NoPerspectiveInputs : 0;
      pso_tess.barycentrics = conservative && pixel_shader && ref_ps.PixelShader.Barycentrics;
      pso_tess.next = &clip_data;
      // stream output's arguments reach the hull stage as well as the domain stage
      if (stream_output) {
        so_data.next = &clip_data;
        pso_tess.next = &so_data;
      }
      bool rasterized = !stream_output || so_data.rasterized_stream != ~0u;
      mesh_info.fragment_function = rasterized ? ps_func.handle : obj_handle_t{};
      mesh_info.rasterization_enabled = rasterized;
      // the vertex and hull stages run 32 threads per object threadgroup, the domain stage 32 per mesh threadgroup
      mesh_info.mesh_tgsize_is_multiple_of_sgwidth = true;
      mesh_info.object_tgsize_is_multiple_of_sgwidth = true;
      threads_per_patch = ref_hs.ThreadsPerPatch;

      // a geometry shader's primitives each take a mesh threadgroup; a grid has as many as the device lets it, and
      // the object threadgroups of several grids share a patch group's
      pso_tess.max_mesh_threadgroups = device_->MaxMeshThreadgroups();
      auto partitioning = microsoft::D3D11_SB_TESSELLATOR_PARTITIONING(ref_hs.Tessellator.Partition);
      auto domain = microsoft::D3D11_SB_TESSELLATOR_DOMAIN(ref_hs.Tessellator.Domain);
      auto factor = dxbc::get_final_factor(ref_hs.Tessellator.MaxFactor, partitioning, pso_tess.max_potential_tess_factor).second;
      // stream output runs the domain shader in a geometry shader's function as well (dxbc::tessellation_geometry)
      bool geometry = pDesc->GS.pShaderBytecode || stream_output;
      uint32_t geometry_instances = pDesc->GS.pShaderBytecode ? ref_gs.GeometryShader.InstanceCount : 1;
      // the tessellation templates its draws read, made now rather than at the first draw
      if (!device_->PrepareTessellationTemplates())
        return E_OUTOFMEMORY;
      // stream output's group and the primitives before it (tessellation_payload_type)
      uint32_t payload = std::min(16384u, (std::max(ref_hs.MeshPayloadSize, 16u) + (stream_output ? 36u : 0u) + 15) & ~15u);
      auto pieces = geometry ? dxbc::get_max_workload_vertices(factor, domain)
                             : dxbc::tessellation_pieces(
                                   factor, domain,
                                   microsoft::D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE(ref_hs.Tessellator.OutputPrimitive),
                                   pso_tess.mesh_vertex_size, pso_tess.conservative
                               ).count;
      auto grids = dxbc::tessellation_grids(
          dxbc::get_max_potential_workload_count(factor, domain, partitioning) * (32 / threads_per_patch),
          pieces, geometry_instances, pso_tess.max_mesh_threadgroups
      );
      if (stream_output) {
        so_workloads = dxbc::get_max_potential_workload_count(factor, domain, partitioning) * (32 / threads_per_patch);
        so_invocations = !pDesc->GS.pShaderBytecode || ref_gs.GeometryShader.FixedEmits ? 0 : pieces * geometry_instances;
      }
      tessellation_parts = grids.parts;
      // the mesh output counts in a draw's budget as the payload does: 64 patches of factor 64 in 40 instances, 65
      // mesh threadgroups each, drew 2505 of the 2560 and no error (d3d12_tessellation_mesh_output, M1 Pro)
      tessellation_object_bytes = uint32_t(std::min<uint64_t>(
          payload + uint64_t(grids.workloads) * pieces * grids.instances * dxbc::mesh_size_limit, UINT32_MAX
      ));
      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig_ds, rootsig_gs;
      root_signature(rootsig_gs, &pso_tess);
      rootsig_gs.type = SM50_SHADER_ROOT_SIGNATURE2;
      auto args_ds = root_signature(rootsig_ds, &rootsig_gs);
      // the object stage fetches indices itself, through the index buffer view each draw binds
      data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_VIEW;
      data_ia_layout.next = &pso_tess;
      SM50_SHADER_ROOT_SIGNATURE_DATA rootsig_hs, rootsig_vs;
      root_signature(rootsig_vs, &data_ia_layout);
      rootsig_vs.type = SM50_SHADER_ROOT_SIGNATURE2;
      auto args_hs = root_signature(rootsig_hs, &rootsig_vs);
      // the mesh and object functions, of stream output's counting pass (`counting`) or of the draw
      auto functions = [&](bool counting) -> std::optional<std::pair<WMT::Reference<WMT::Function>, WMT::Reference<WMT::Function>>> {
        so_data.counting = counting;
        auto ds_func = CompileFunction(
            device_, this, static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature),
            std::array{pDesc->HS, pDesc->DS, pDesc->GS}, args_ds, "ds_main",
            [&](auto args, auto name, auto bitcode, auto error) {
              sm50_shader_t hs, ds;
              return shader_hs.Get(pDesc->HS, hs, error) && shader_ds.Get(pDesc->DS, ds, error) &&
                             shader_gs.Get(pDesc->GS, pso_tess.geometry, error)
                         ? SM50CompileTessellationPipelineDomain(hs, ds, args, name, bitcode, error)
                         : int(SM50_COMPILE_FAILED);
            }
        );
        auto vshs_func = ds_func ? CompileFunction(
                                       device_, this, static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature),
                                       std::array{pDesc->VS, pDesc->HS, pDesc->GS}, args_hs, "vshs_main",
                                       [&](auto args, auto name, auto bitcode, auto error) {
                                         sm50_shader_t vs, hs;
                                         return shader_vs.Get(pDesc->VS, vs, error) && shader_hs.Get(pDesc->HS, hs, error) &&
                                                        shader_gs.Get(pDesc->GS, pso_tess.geometry, error)
                                                    ? SM50CompileTessellationPipelineHull(vs, hs, args, name, bitcode, error)
                                                    : int(SM50_COMPILE_FAILED);
                                       }
                                   )
                                 : WMT::Reference<WMT::Function>{};
        if (!vshs_func)
          return {};
        return std::pair{std::move(ds_func), std::move(vshs_func)};
      };
      auto drawn = functions(false);
      if (!drawn)
        return FAIL(E_INVALIDARG);
      mesh_info.mesh_function = drawn->first.handle;
      mesh_info.object_function = drawn->second.handle;
      // stream output's counting pass draws nothing
      auto counting_info = mesh_info;
      decltype(drawn) counted;
      if (stream_output) {
        counted = functions(true);
        if (!counted)
          return FAIL(E_INVALIDARG);
        counting_info.mesh_function = counted->first.handle;
        counting_info.object_function = counted->second.handle;
        counting_info.fragment_function = {};
        counting_info.rasterization_enabled = false;
      }
      // every tessellated draw takes the mesh pipeline: its object stage runs the vertex and hull shaders, its mesh
      // stage tessellates and runs the domain shader
      auto make = [self = this, mesh_info, counting_info, drawn, counted](WMT::Reference<WMT::Error> &error) mutable {
        if (!(self->pso = self->CreatePipeline(mesh_info, error)))
          return false;
        return !self->stream_output || bool(self->tessellation_counting = self->CreatePipeline(counting_info, error));
      };
      if (DeferredPipeline::Enabled()) {
        // Metal's compiles on a compile thread, with their functions, as a plain pipeline's above
        deferred = std::make_shared<DeferredPipeline>([self = this, make]() mutable {
          WMT::Reference<WMT::Error> error;
          if (!make(error))
            ERR("Failed to create tessellation PSO of shaders ", self->name, ": ", error.description().getUTF8String());
        });
        device_->Defer(deferred, archive_key);
      } else if (!make(err)) {
        ERR("Failed to create tessellation PSO of shaders ", name, ": ", err.description().getUTF8String());
        DumpShaders({pDesc->VS, pDesc->HS, pDesc->DS, pDesc->GS, pDesc->PS});
        return E_FAIL;
      }
    }

    // DSSO
    InitializeDSSO(pDesc, depth_stencil2);

    InitializeRasterizerState(pDesc);
    faces_cull = cull_mode, faces_winding = winding;
    // nor does RSSetDepthBias reach Metal's (the mesh stage adds a wireframe triangle's)
    if (quad_lines || diamond_lines)
      RasterizeAsLines(*this), unbiased = true;
    // Metal's bias reaches the pixel shader's z without a depth attachment too, where the mesh stage's is
    if (biased_triangles)
      depth_bias = scole_scale = depth_bias_clamp = 0, unbiased = true;

    if (device_->NamesPasses())
      device_->PipelineMade(name, "graphics", start);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    return QueryObject<MTLD3D12PipelineObject, ID3D12PipelineState, ID3D12Pageable>(
        this, "D3D12GraphicsPipelineState", riid, ppvObject
    );
  }

  virtual HRESULT STDMETHODCALLTYPE
  GetCachedBlob(ID3DBlob **blob) {
    return GetCachedPipelineBlob(library_key, blob);
  }

  Binding
  RenderTargets(
      Binding Pipeline, uint32_t Mask, uint32_t DSVPlanar, bool Statistics, bool Occluded, bool Coarse,
      WMTPixelFormat DSVFormat, const WMTPixelFormat (&Colors)[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]
  ) override {
    // a pass may have targets this pipeline does not write, as one a pipeline of more targets began (the list's
    // SetPipelineState): its variant names them in the pass's formats, as Metal has a pipeline name every target of
    // its pass, and writes none of them
    uint32_t unwritten = Mask & ~rtv_mask, unwritten_planes = DSVPlanar & ~dsv_mask;
    Mask &= rtv_mask;
    DSVPlanar &= dsv_mask;
    // a pipeline of any depth stencil format is made without one, which a pass without a view keeps
    bool any_format = dsv_any_format && DSVPlanar;
    // D3D12 leaves drawing to a view of another format than the pipeline's undefined, and titles do it: a pipeline
    // of R8G8B8A8_UNORM into an sRGB view of the target, or of one depth format over a view of another. a view decides
    // how its texture is written, where Metal's pipeline does and must name the pass's formats, so the pass's
    // pipeline takes the view's: for a depth stencil view, and for a render target view of the pipeline's format in
    // its other encoding, sRGB or not, which the pixel shader's outputs and the blending fit as they are
    bool other_dsv = DSVPlanar && !dsv_any_format && DSVFormat != dsv_format_;
    uint32_t other_encoding = 0;
    for (unsigned i = 0; i < std::size(Colors); i++) {
      auto view = WMTPixelFormat(ORIGINAL_FORMAT(Colors[i])), own = WMTPixelFormat(ORIGINAL_FORMAT(color_formats_[i]));
      if ((Mask & (1u << i)) && view != own && Forget_sRGB(view) == Forget_sRGB(own))
        other_encoding |= 1u << i;
    }
    Statistics &= pixel_shader || statistics_geometry_;
    Coarse &= pixel_shader && coarse_shading;
    // a pixel shader's discard of the depth bounds test takes its samples out of an occlusion query only before the
    // depth and stencil tests
    bool late = Occluded && depth_bounds_emulated && pixel_shader;
    if (!Statistics && !late && !Coarse && Mask == rtv_mask && !other_encoding && !other_dsv &&
        !unwritten && !unwritten_planes && (dsv_any_format ? !DSVPlanar : DSVPlanar == dsv_mask))
      return Pipeline;
    if (!Pipeline)
      Pipeline = WaitPipeline();
    if (!*Pipeline)
      return Pipeline;
    std::lock_guard<mullion::mutex> lock(render_targets_mutex_);
    auto described = pipeline_descriptors_.find(Pipeline->handle);
    // a pipeline with nothing to vary has no descriptor
    if (described == pipeline_descriptors_.end())
      return Pipeline;
    auto &descriptor = described->second;
    std::array<uint64_t, 5> key{
        Mask | (DSVPlanar << D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) |
        (uint32_t(Statistics) << (D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2)) |
        (uint32_t(late) << (D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 3)) |
        (uint32_t(Coarse) << (D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 4)) |
        (other_encoding << (D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 5)) |
        (unwritten_planes << (2 * D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 5)) |
        (uint64_t(any_format || other_dsv || unwritten_planes ? DSVFormat : WMTPixelFormatInvalid) << 32)
    };
    for (unsigned i = 0; i < std::size(Colors); i++)
      if (unwritten & (1u << i))
        key[1 + i / 2] |= uint64_t(ORIGINAL_FORMAT(Colors[i])) << (32 * (i % 2));
    auto found = descriptor.variants.find(key);
    if (found != descriptor.variants.end())
      return found->second;
    WMT::Reference<WMT::Error> error;
    // Metal's pipeline formats must match its pass, including the slots with no texture (Metal Programming Guide,
    // Graphics Rendering: Render Command Encoder, Creating and Configuring a Render Pipeline Descriptor)
    auto pipeline = std::visit(
        [&](auto info) {
          // a pipeline without a pixel shader may have the depth bounds test's fragment function, which has no variants
          // a pipeline of any depth stencil format was converted without the depth its shader outputs, which a
          // variant with the view's depth keeps
          bool depth = any_format && (DSVPlanar & 1) && ref_ps.PixelShader.DepthOutput;
          // a pipeline of a depth format drawn without a depth stencil view: the depth its shader outputs goes
          // nowhere, as with no depth buffer bound in Direct3D
          bool bare = !(DSVPlanar & 1) && info.depth_pixel_format != WMTPixelFormatInvalid &&
                      ref_ps.PixelShader.DepthOutput;
          if (auto blends = blend_mask_ & Mask;
              pixel_shader && (Statistics || late || Coarse || blends != blend_mask_ || depth || bare)) {
            auto &ps = pixel_shaders_[blends | Statistics << 8 | late << 9 | Coarse << 10 | depth << 11 | bare << 12];
            if (!ps && !(ps = pixel_shader_(Statistics, late, Coarse, blends, depth, bare)))
              return WMT::Reference<WMT::RenderPipelineState>{};
            info.fragment_function = ps;
          }
          if constexpr (std::is_same_v<decltype(info), WMTMeshRenderPipelineInfo>)
            if (Statistics && descriptor.statistics_geometry_shader) {
              if (!descriptor.statistics_gs &&
                  !(descriptor.statistics_gs = descriptor.statistics_geometry_shader()))
                return WMT::Reference<WMT::RenderPipelineState>{};
              info.mesh_function = descriptor.statistics_gs;
            }
          for (unsigned i = 0; i < std::size(info.colors); i++)
            if (unwritten & (1u << i))
              info.colors[i] = {.pixel_format = WMTPixelFormat(ORIGINAL_FORMAT(Colors[i]))};
            else if (!(Mask & (1u << i)))
              info.colors[i] = {.pixel_format = WMTPixelFormatInvalid};
            else if (other_encoding & (1u << i))
              // in the channel order the pixel shader was made for
              info.colors[i].pixel_format = WMTPixelFormat(
                  (info.colors[i].pixel_format & WMTPixelFormatCustomSwizzle) | ORIGINAL_FORMAT(Colors[i])
              );
          if (unwritten_planes & 1)
            info.depth_pixel_format = DSVFormat;
          else if (!(DSVPlanar & 1))
            info.depth_pixel_format = WMTPixelFormatInvalid;
          else if (any_format || other_dsv)
            info.depth_pixel_format = DSVFormat;
          if (unwritten_planes & 2)
            info.stencil_pixel_format = DSVFormat;
          else if (!(DSVPlanar & 2))
            info.stencil_pixel_format = WMTPixelFormatInvalid;
          else if (any_format || other_dsv)
            info.stencil_pixel_format = DSVFormat;
          return MetalPipeline(info, error);
        },
        descriptor.info
    );
    if (!pipeline) {
      ERR("Failed to create attachment PSO of shaders ", name, ": ", error.description().getUTF8String());
      return WMT::RenderPipelineState{};
    }
    return descriptor.variants.emplace(key, std::move(pipeline)).first->second;
  }

  virtual WMT::DepthStencilState
  GetDepthStencilState(UINT DSVPlanar, UINT DSVReadonlyFlags) {
    if (!DSVPlanar)
      return device_->default_depth_stencil_state;

    if (DSVPlanar == 1) {
      if (DSVReadonlyFlags & 1)
        return dsso_readonly_no_stencil;
      else
        return dsso_no_stencil;
    }

    assert(DSVPlanar == 3);

    switch (DSVReadonlyFlags) {
    case 3:
      return dsso_readonly;
    case 2:
      return dsso_stencil_readonly;
    case 1:
      return dsso_depth_readonly;
    default:
      return dsso;
    }
  }
};

// the root constants of the specialized pipeline being made on this thread (MTLD3D12PipelineState::Specialized)
thread_local const std::shared_ptr<const MTLD3D12PipelineState::RootConstants> *creating_specialized = nullptr;

HRESULT
CreateGraphicsPipelineState(
    MTLD3D12Device *pDevice, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState,
    bool depth_bounds, D3D12_SHADER_BYTECODE AS, D3D12_SHADER_BYTECODE MS, const PipelineShaderCache *cached,
    const D3D12_DEPTH_STENCIL_DESC2 *depth_stencil2, const D3D12_VIEW_INSTANCING_DESC *views
) {
  InitReturnPtr(ppPipelineState);
  auto desc = *pDesc;
  Com<ID3D12RootSignature> embedded;
  if (!desc.pRootSignature) {
    const void *signature = nullptr;
    UINT signature_size = 0;
    // one stage can supply the signature; every embedded signature must match (Microsoft Learn, Creating a Root
    // Signature, "Root Signature in Pipeline State Objects"; vkd3d-proton test_root_signature_embedded)
    for (auto code : {desc.VS, desc.HS, desc.DS, desc.GS, desc.PS, AS, MS}) {
      if (!code.pShaderBytecode)
        continue;
      if (!ShaderContainerHolds(code.pShaderBytecode, code.BytecodeLength))
        return FAIL(E_INVALIDARG);
      const void *part;
      UINT size;
      if (FAILED(microsoft::DXBCGetRootSignature(code.pShaderBytecode, &part, &size)))
        continue;
      if (signature) {
        if (size != signature_size || memcmp(part, signature, size))
          return FAIL(E_INVALIDARG);
      } else {
        HRESULT hr = CreateRootSignature(
            pDevice, 0, code.pShaderBytecode, code.BytecodeLength, __uuidof(ID3D12RootSignature),
            reinterpret_cast<void **>(&embedded)
        );
        if (FAILED(hr))
          return hr;
        signature = part;
        signature_size = size;
      }
    }
    if (!embedded)
      return FAIL(E_INVALIDARG);
    desc.pRootSignature = embedded.ptr();
  }
  auto pso = Com(new MTLD3D12GraphicsPipelineStateImpl(pDevice));
  Sha1Digest metal;
  if (HRESULT hr = GetPipelineKey(*pDesc, pso->library_key, &metal, depth_bounds, AS, MS, depth_stencil2, views);
      FAILED(hr))
    return hr;
  if (creating_specialized) {
    Sha1HashState h;
    h.update(pso->library_key);
    h.update((*creating_specialized)->parameter);
    h.update((*creating_specialized)->values.data(), (*creating_specialized)->values.size() * sizeof(uint32_t));
    metal = pso->library_key = h.final();
  }
  if (HRESULT hr = CheckCachedPipeline(pDesc->CachedPSO, pso->library_key); FAILED(hr))
    return hr;
  PipelineStateStream stream{.desc_graphics = *pDesc, .desc_as = AS, .desc_ms = MS, .depth_bounds = depth_bounds};
  if (depth_stencil2)
    stream.depth_stencil2 = *depth_stencil2;
  if (views)
    stream.views = *views;
  Lean(*pso.ptr(), metal, pDevice, stream, *static_cast<MTLD3D12RootSignature *>(desc.pRootSignature));
  if (cached)
    pso->cached_shaders = *cached;
  pso->depth_bounds = depth_bounds && pDevice->GetMTLDevice().supportsFamily(WMTGPUFamilyApple10);
  // without Metal's test the pixel shader's stands in when d3d12.emulateDepthBounds asks: it costs a pass over the
  // depth attachment for each range, and what it drops is shading an application culls, not what it draws
  pso->depth_bounds_emulated = depth_bounds && !pso->depth_bounds && pDevice->emulate_depth_bounds;
  HRESULT hr = pso->Initialize(&desc, AS, MS, depth_stencil2, views);
  // a pipeline that could not be made is, with d3d12.ignoreFailedPipelines, one of nothing: its Metal pipeline is
  // null, so its draws are dropped. what runs out of memory still fails, as a cached blob of another build did above
  if (FAILED(hr) && hr != E_OUTOFMEMORY && pDevice->ignore_failed_pipelines) {
    WARN("CreateGraphicsPipelineState: the pipeline could not be made; its draws are dropped (d3d12.ignoreFailedPipelines)");
    pso = Com(new MTLD3D12GraphicsPipelineStateImpl(pDevice));
    pso->failed = true;
    hr = S_OK;
  }
  if (FAILED(hr))
    return hr;
  // patch-only stream output has no Metal pipeline until a draw supplies its control point count.
  if (!creating_specialized && !pso->failed && !pso->patches)
    replay::Record(pDevice, stream, desc.pRootSignature, metal);
  return pso->QueryInterface(riid, ppPipelineState);
};

Sha1Digest
SamplerVariantKey(const Sha1Digest &pipeline, uint32_t left_out) {
  Sha1HashState key;
  key.update(pipeline);
  key.update(left_out);
  return key.final();
}

void
Lean(MTLD3D12PipelineState &pso, const Sha1Digest &metal, MTLD3D12Device *device, const PipelineStateStream &stream,
     const MTLD3D12RootSignature &signature) {
  // a sampler written after a draw is recorded is not seen by the draw's check (TakeFuller): such a pipeline keeps
  // every emulation
  pso.left_out = signature.LateSamplers ? 0 : device->UnusedSamplerEmulations();
  pso.archive_key = metal;
  if (creating_specialized)
    pso.specialized_on = *creating_specialized;
  // a graphics pipeline whose pixel shader can read root constants may be specialized on them
  if (!creating_specialized && !stream.desc_cs.CS.pShaderBytecode && stream.desc_graphics.PS.pShaderBytecode &&
      signature.PixelConstantsSlot != ~0u)
    pso.specialize_signature = const_cast<MTLD3D12RootSignature *>(&signature);
  if (!pso.left_out && !pso.specialize_signature)
    return;
  pso.archive_key = SamplerVariantKey(metal, pso.left_out);
  struct Owned : PipelineStateStream {
    std::deque<std::string> bytes;
    std::vector<std::shared_ptr<const std::string>> shaders;
    std::vector<D3D12_SO_DECLARATION_ENTRY> outputs;
    std::vector<UINT> strides;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::vector<D3D12_VIEW_INSTANCE_LOCATION> locations;
    Com<MTLD3D12RootSignature, false> signature;
  };
  auto owned = std::make_shared<Owned>();
  static_cast<PipelineStateStream &>(*owned) = stream;
  auto keep = [&](const void *data, size_t size) { return owned->bytes.emplace_back((const char *)data, size).data(); };
  auto &cs = owned->desc_cs;
  auto &graphics = owned->desc_graphics;
  for (auto code : {&cs.CS, &graphics.VS, &graphics.PS, &graphics.DS, &graphics.HS, &graphics.GS, &owned->desc_as,
                    &owned->desc_ms})
    if (code->pShaderBytecode)
      code->pShaderBytecode = owned->shaders.emplace_back(device->KeepShader(*code))->data();
  cs.CachedPSO = graphics.CachedPSO = {};
  owned->signature = static_cast<MTLD3D12RootSignature *>(cs.pRootSignature ? cs.pRootSignature : graphics.pRootSignature);
  auto &so = graphics.StreamOutput;
  owned->outputs.assign(so.pSODeclaration, so.pSODeclaration + so.NumEntries);
  for (auto &output : owned->outputs)
    if (output.SemanticName)
      output.SemanticName = keep(output.SemanticName, strlen(output.SemanticName) + 1);
  so.pSODeclaration = owned->outputs.data();
  owned->strides.assign(so.pBufferStrides, so.pBufferStrides + so.NumStrides);
  so.pBufferStrides = owned->strides.data();
  auto &layout = graphics.InputLayout;
  owned->elements.assign(layout.pInputElementDescs, layout.pInputElementDescs + layout.NumElements);
  for (auto &element : owned->elements)
    element.SemanticName = keep(element.SemanticName, strlen(element.SemanticName) + 1);
  layout.pInputElementDescs = owned->elements.data();
  auto &views = owned->views;
  owned->locations.assign(views.pViewInstanceLocations, views.pViewInstanceLocations + views.ViewInstanceCount);
  views.pViewInstanceLocations = owned->locations.data();
  pso.lean = owned;
}

std::shared_ptr<const std::string>
MTLD3D12Device::KeepShader(D3D12_SHADER_BYTECODE code) {
  // the bytes the digest names: a stated length past the container's is the application's to refuse at creation,
  // which may come after this, not ours to read (ShaderContainerLength)
  auto size = ShaderContainerLength(code.pShaderBytecode, code.BytecodeLength);
  auto key = ShaderDigest(code.pShaderBytecode, size);
  std::lock_guard<mullion::mutex> lock(kept_shaders.mutex);
  auto &kept = kept_shaders.bytes[key];
  auto shader = kept.lock();
  if (!shader)
    kept = shader = std::make_shared<const std::string>((const char *)code.pShaderBytecode, size);
  return shader;
}

void
MTLD3D12Device::RetainShaderParse(D3D12_SHADER_BYTECODE code, SM50Shader &shader) {
  sm50_shader_t handle = shader.Release();
  if (!handle)
    return;
  if (!code.pShaderBytecode || !code.BytecodeLength) {
    SM50Destroy(handle);
    return;
  }
  auto size = ShaderContainerLength(code.pShaderBytecode, code.BytecodeLength);
  auto key = ShaderDigest(code.pShaderBytecode, size);
  parsed_shaders.Retain(key, ShaderParseEstimatedBytes(code.pShaderBytecode, size), handle);
}

HRESULT
MTLD3D12PipelineState::Fuller(MTLD3D12Device *Device, ID3D12PipelineState *&result) {
  std::lock_guard<mullion::mutex> lock(shader_mutex);
  if (!fuller) {
    HRESULT hr = lean->Create(Device, __uuidof(ID3D12PipelineState), (void **)&fuller);
    if (FAILED(hr)) {
      ERR("pipeline ", name, ": the variant that emulates its samplers failed");
      return hr;
    }
  }
  result = fuller.ptr();
  return S_OK;
}

ID3D12PipelineState *
MTLD3D12PipelineState::Specialized(MTLD3D12Device *Device, uint32_t Parameter, const uint32_t *Values, uint32_t Count) {
  if (specialize_ready.load(std::memory_order_acquire)) {
    auto &made = *specialized_values;
    if (made.parameter == Parameter && made.values.size() == Count && !memcmp(made.values.data(), Values, Count * 4))
      return specialized.ptr();
    return nullptr;
  }
  if (specialize_started.load(std::memory_order_relaxed))
    return nullptr;
  // FNV-1a of the values: draws in a row with the same hash count toward the specialization
  uint64_t h = 1469598103934665603ull ^ Parameter;
  for (uint32_t i = 0; i < Count; i++)
    h = (h ^ Values[i]) * 1099511628211ull;
  if (specialize_hash.exchange(h, std::memory_order_relaxed) != h) {
    specialize_streak.store(0, std::memory_order_relaxed);
    return nullptr;
  }
  // 256 draws in a row, and 512 specializations in all
  if (specialize_streak.fetch_add(1, std::memory_order_relaxed) + 1 < 256)
    return nullptr;
  static std::atomic<int> budget = 512;
  if (specialize_started.exchange(true) || budget.fetch_sub(1) <= 0)
    return nullptr;
  auto values = std::make_shared<RootConstants>();
  values->parameter = Parameter;
  values->values.assign(Values, Values + Count);
  // the job can outlive the last draw. its public reference keeps the device alive too.
  auto specialize = [self = Com(this), Device, values = std::shared_ptr<const RootConstants>(values)] {
    Com<ID3D12PipelineState> made;
    creating_specialized = &values;
    HRESULT hr = self->lean->Create(Device, __uuidof(ID3D12PipelineState), (void **)&made);
    creating_specialized = nullptr;
    if (SUCCEEDED(hr) && made && static_cast<MTLD3D12GraphicsPipelineState *>(made.ptr())->WaitForPrebuiltPipelines()) {
      self->specialized = std::move(made);
      self->specialized_values = values;
      self->specialize_ready.store(true, std::memory_order_release);
      static std::atomic<uint32_t> made_count{0};
      // the first, then every 64th: how many the A/B run made
      if (auto n = ++made_count; n == 1 || n % 64 == 0)
        WARN("specialization: ", n, " pipelines specialized on their root constants; the last ", self->name, ", on ",
             values->values.size());
    } else {
      WARN("pipeline ", self->name, ": the specialization on its root constants failed");
    }
  };
  DeferredPipeline::Queue(std::make_shared<DeferredPipeline>(std::move(specialize)), DeferredPipeline::Priority::Background);
  return nullptr;
}

HRESULT
PipelineStateStream::Key(Sha1Digest &key) const {
  return desc_cs.CS.pShaderBytecode ? PipelineKey(desc_cs, key)
                                  : PipelineKey(desc_graphics, key, depth_bounds, desc_as, desc_ms,
                                                depth_stencil2 ? &*depth_stencil2 : nullptr, &views);
}

HRESULT
PipelineStateStream::Create(
    MTLD3D12Device *device, REFIID iid, void **pipeline, const PipelineShaderCache *cached
) const {
  auto compute = desc_cs;
  auto graphics = desc_graphics;
  if (cached)
    compute.CachedPSO = {}, graphics.CachedPSO = {};
  return compute.CS.pShaderBytecode
             ? CreateComputePipelineState(device, &compute, iid, pipeline, cached)
             : CreateGraphicsPipelineState(device, &graphics, iid, pipeline, depth_bounds, desc_as, desc_ms, cached,
                                           depth_stencil2 ? &*depth_stencil2 : nullptr, &views);
}

} // namespace mullion
