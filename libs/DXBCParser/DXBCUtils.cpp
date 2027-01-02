// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "DXBCUtils.h"
#include "BlobContainer.h"
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace microsoft {

namespace {

enum SigFormat : int { Sig4, Sig5, Sig11_1 };

struct SignatureHeader {
  UINT Parameters;
  UINT ParameterInfo;
};

struct SignatureParam4 {
  UINT SemanticName;
  UINT SemanticIndex;
  UINT SystemValue;
  UINT ComponentType;
  UINT Register;
  BYTE Mask;
  BYTE UsedMask;
};

struct SignatureParam5 {
  UINT Stream;
  UINT SemanticName;
  UINT SemanticIndex;
  UINT SystemValue;
  UINT ComponentType;
  UINT Register;
  BYTE Mask;
  BYTE UsedMask;
};

struct SignatureParam11_1 : SignatureParam5 {
  D3D_MIN_PRECISION MinPrecision;
};

static_assert(sizeof(SignatureHeader) == 8);
static_assert(sizeof(SignatureParam4) == 24);
static_assert(sizeof(SignatureParam5) == 28);
static_assert(sizeof(SignatureParam11_1) == 32);

static_assert(int(D3D10_NAME_POSITION) == int(D3D10_SB_NAME_POSITION) &&
              int(D3D10_NAME_SAMPLE_INDEX) == int(D3D10_SB_NAME_SAMPLE_INDEX));
static_assert(int(D3D10_REGISTER_COMPONENT_UNKNOWN) == int(D3D10_SB_REGISTER_COMPONENT_UNKNOWN) &&
              int(D3D10_REGISTER_COMPONENT_FLOAT32) == int(D3D10_SB_REGISTER_COMPONENT_FLOAT32));

D3D10_SB_NAME ConvertSystemValue(UINT value, UINT semantic_index) {
  switch (value) {
  case D3D10_NAME_TARGET:
  case D3D10_NAME_DEPTH:
  case D3D10_NAME_COVERAGE:
  case D3D10_NAME_UNDEFINED:
    return D3D10_SB_NAME_UNDEFINED;
  case D3D11_NAME_FINAL_QUAD_EDGE_TESSFACTOR:
    if (semantic_index < 4)
      return static_cast<D3D10_SB_NAME>(D3D11_SB_NAME_FINAL_QUAD_U_EQ_0_EDGE_TESSFACTOR + semantic_index);
    break;
  case D3D11_NAME_FINAL_QUAD_INSIDE_TESSFACTOR:
    if (semantic_index < 2)
      return static_cast<D3D10_SB_NAME>(D3D11_SB_NAME_FINAL_QUAD_U_INSIDE_TESSFACTOR + semantic_index);
    break;
  case D3D11_NAME_FINAL_TRI_EDGE_TESSFACTOR:
    if (semantic_index < 3)
      return static_cast<D3D10_SB_NAME>(D3D11_SB_NAME_FINAL_TRI_U_EQ_0_EDGE_TESSFACTOR + semantic_index);
    break;
  case D3D11_NAME_FINAL_TRI_INSIDE_TESSFACTOR:
    if (semantic_index == 0)
      return D3D11_SB_NAME_FINAL_TRI_INSIDE_TESSFACTOR;
    break;
  case D3D11_NAME_FINAL_LINE_DETAIL_TESSFACTOR:
    if (semantic_index == 1)
      return D3D11_SB_NAME_FINAL_LINE_DETAIL_TESSFACTOR;
    break;
  case D3D11_NAME_FINAL_LINE_DENSITY_TESSFACTOR:
    if (semantic_index == 0)
      return D3D11_SB_NAME_FINAL_LINE_DENSITY_TESSFACTOR;
    break;
  default:
    break;
  }
  return static_cast<D3D10_SB_NAME>(value);
}

bool BoundedStringLen(const BYTE *base, UINT blob_size, UINT offset, size_t &len) {
  if (offset >= blob_size)
    return false;
  const char *s = reinterpret_cast<const char *>(base + offset);
  const void *nul = memchr(s, '\0', blob_size - offset);
  if (!nul)
    return false;
  len = static_cast<size_t>(static_cast<const char *>(nul) - s);
  return true;
}

template <typename ParamType, bool MultiStream>
HRESULT ParseSignatureParams(const void *pSignature, UINT BlobSize, bool bForceStringReference,
                             D3D11_SIGNATURE_PARAMETER **out_params, UINT &out_count,
                             UINT (&stream_counts)[D3D11_SO_STREAM_COUNT], UINT &num_sigs) {
  if (!pSignature || BlobSize < sizeof(SignatureHeader))
    return E_FAIL;

  const auto *base = static_cast<const BYTE *>(pSignature);
  const auto *header = static_cast<const SignatureHeader *>(pSignature);
  const UINT count = header->Parameters;
  if (count == 0) {
    out_count = 0;
    num_sigs = MultiStream ? 0 : 1;
    return S_OK;
  }

  const uint64_t param_bytes = uint64_t(count) * sizeof(ParamType);
  if (sizeof(SignatureHeader) + param_bytes > BlobSize || uint64_t(header->ParameterInfo) + param_bytes > BlobSize)
    return E_FAIL;

  const auto *params = reinterpret_cast<const ParamType *>(base + header->ParameterInfo);
  size_t total_strings = 0;
  UINT cur_stream = 0;
  UINT last_reg = 0;
  bool has_prev = false;

  for (UINT i = 0; i < count; ++i) {
    UINT s = 0;
    if constexpr (MultiStream) {
      s = params[i].Stream;
      if (s >= D3D11_SO_STREAM_COUNT || s < cur_stream)
        return E_FAIL;
      if (s > cur_stream) {
        cur_stream = s;
        has_prev = false;
      }
    }
    size_t len = 0;
    if (!BoundedStringLen(base, BlobSize, params[i].SemanticName, len))
      return E_FAIL;
    if (!bForceStringReference) {
      if (len + 1 > SIZE_MAX - total_strings)
        return E_FAIL;
      total_strings += len + 1;
    }
    if (has_prev && last_reg > params[i].Register)
      return E_FAIL;
    has_prev = true;
    last_reg = params[i].Register;
    stream_counts[s]++;
    num_sigs = s + 1;
  }

  const size_t table_bytes = size_t(count) * sizeof(D3D11_SIGNATURE_PARAMETER);
  if (table_bytes / sizeof(D3D11_SIGNATURE_PARAMETER) != count || total_strings > SIZE_MAX - table_bytes)
    return E_OUTOFMEMORY;

  auto *dst = static_cast<D3D11_SIGNATURE_PARAMETER *>(malloc(table_bytes + total_strings));
  if (!dst)
    return E_OUTOFMEMORY;

  char *dst_str = reinterpret_cast<char *>(reinterpret_cast<BYTE *>(dst) + table_bytes);
  for (UINT i = 0; i < count; ++i) {
    const char *src_str = reinterpret_cast<const char *>(base + params[i].SemanticName);
    UINT stream = 0;
    if constexpr (MultiStream)
      stream = params[i].Stream;
    dst[i].Stream = stream;
    dst[i].SemanticName = bForceStringReference ? const_cast<char *>(src_str) : dst_str;
    dst[i].SemanticIndex = params[i].SemanticIndex;
    dst[i].SystemValue = ConvertSystemValue(params[i].SystemValue, params[i].SemanticIndex);
    dst[i].ComponentType = static_cast<D3D10_SB_REGISTER_COMPONENT_TYPE>(params[i].ComponentType);
    dst[i].Register = params[i].Register;
    dst[i].Mask = params[i].Mask;
    if constexpr (requires { params[i].MinPrecision; })
      dst[i].MinPrecision = params[i].MinPrecision;
    else
      dst[i].MinPrecision = D3D_MIN_PRECISION{};
    if (!bForceStringReference) {
      const size_t len = strlen(src_str) + 1;
      memcpy(dst_str, src_str, len);
      dst_str += len;
    }
  }

  *out_params = dst;
  out_count = count;
  return S_OK;
}

HRESULT FindSignature(const void *pBlobContainer, std::initializer_list<std::pair<DXBCFourCC, SigFormat>> formats,
                      bool bForceStringReference, CSignatureParser *pSingle, CSignatureParser5 *pMulti) {
  CDXBCParser parser;
  HRESULT hr = parser.ReadDXBC(pBlobContainer, DXBCGetSizeAssumingValidPointer(pBlobContainer));
  if (FAILED(hr))
    return hr;
  for (auto [fourcc, fmt] : formats) {
    UINT idx = parser.FindNextMatchingBlob(fourcc, 0);
    if (idx != DXBC_BLOB_NOT_FOUND) {
      UINT size = parser.GetBlobSize(idx);
      if (!size)
        return E_FAIL;
      return ReadSignatureBlob(parser.GetBlob(idx), size, fmt, bForceStringReference, pSingle, pMulti);
    }
  }
  return E_FAIL;
}

} // namespace

HRESULT ReadSignatureBlob(const void *pSignature, UINT BlobSize, int Format, bool bForceStringReference,
                          CSignatureParser *pSingle, CSignatureParser5 *pMulti) {
  D3D11_SIGNATURE_PARAMETER *params = nullptr;
  UINT count = 0;
  UINT stream_counts[D3D11_SO_STREAM_COUNT] = {};
  UINT num_sigs = 0;
  HRESULT hr = E_FAIL;

  if (pSingle) {
    pSingle->Cleanup();
    if (Format == Sig11_1)
      hr = ParseSignatureParams<SignatureParam11_1, false>(pSignature, BlobSize, bForceStringReference, &params, count,
                                                           stream_counts, num_sigs);
    else
      hr = ParseSignatureParams<SignatureParam4, false>(pSignature, BlobSize, bForceStringReference, &params, count,
                                                        stream_counts, num_sigs);
    if (FAILED(hr))
      return hr;
    pSingle->m_pSignatureParameters = params;
    pSingle->m_cParameters = count;
    pSingle->m_OwnParameters = true;
    return S_OK;
  }

  pMulti->Cleanup();
  if (Format == Sig11_1)
    hr = ParseSignatureParams<SignatureParam11_1, true>(pSignature, BlobSize, bForceStringReference, &params, count,
                                                        stream_counts, num_sigs);
  else if (Format == Sig5)
    hr = ParseSignatureParams<SignatureParam5, true>(pSignature, BlobSize, bForceStringReference, &params, count,
                                                     stream_counts, num_sigs);
  else
    hr = ParseSignatureParams<SignatureParam4, false>(pSignature, BlobSize, bForceStringReference, &params, count,
                                                      stream_counts, num_sigs);
  if (FAILED(hr))
    return hr;

  pMulti->m_pSignatureParameters = params;
  pMulti->m_NumSigs = num_sigs;
  UINT offset = 0;
  for (UINT i = 0; i < num_sigs; ++i) {
    if (stream_counts[i])
      pMulti->m_Sig[i].SetView(params + offset, stream_counts[i]);
    offset += stream_counts[i];
  }
  return S_OK;
}

UINT32 DXBCGetSizeAssumingValidPointer(const void *pDXBC) {
  if (!pDXBC)
    return 0;
  UINT32 size;
  memcpy(&size, static_cast<const BYTE *>(pDXBC) + offsetof(DXBCHeader, ContainerSizeInBytes), sizeof(size));
  return size;
}

HRESULT DXBCGetInputSignature(const void *pBlobContainer, CSignatureParser *pParserToUse, bool bForceStringReference) {
  return FindSignature(pBlobContainer, {{DXBC_InputSignature11_1, Sig11_1}, {DXBC_InputSignature, Sig4}},
                       bForceStringReference, pParserToUse, nullptr);
}

HRESULT DXBCGetOutputSignature(const void *pBlobContainer, CSignatureParser5 *pParserToUse,
                               bool bForceStringReference) {
  return FindSignature(pBlobContainer,
                       {{DXBC_OutputSignature11_1, Sig11_1}, {DXBC_OutputSignature, Sig4}, {DXBC_OutputSignature5, Sig5}},
                       bForceStringReference, nullptr, pParserToUse);
}

HRESULT DXBCGetOutputSignature(const void *pBlobContainer, CSignatureParser *pParserToUse, bool bForceStringReference) {
  return FindSignature(pBlobContainer, {{DXBC_OutputSignature11_1, Sig11_1}, {DXBC_OutputSignature, Sig4}},
                       bForceStringReference, pParserToUse, nullptr);
}

HRESULT DXBCGetPatchConstantSignature(const void *pBlobContainer, CSignatureParser *pParserToUse,
                                      bool bForceStringReference) {
  return FindSignature(pBlobContainer,
                       {{DXBC_PatchConstantSignature11_1, Sig11_1}, {DXBC_PatchConstantSignature, Sig4}},
                       bForceStringReference, pParserToUse, nullptr);
}

HRESULT DXBCGetRootSignature(const void *pBlobContainer, const void **ppBlob, UINT *pByteSize) {
  CDXBCParser parser;
  HRESULT hr = parser.ReadDXBC(pBlobContainer, DXBCGetSizeAssumingValidPointer(pBlobContainer));
  if (FAILED(hr)) {
    assert(pBlobContainer);
    return hr;
  }
  UINT idx = parser.FindNextMatchingBlob(DXBC_RootSignature, 0);
  if (idx == DXBC_BLOB_NOT_FOUND)
    return E_FAIL;
  UINT size = parser.GetBlobSize(idx);
  if (!size)
    return E_FAIL;
  *ppBlob = parser.GetBlob(idx);
  *pByteSize = size;
  return S_OK;
}

void CSignatureParser::Cleanup() {
  if (m_pSignatureParameters && m_OwnParameters)
    free(m_pSignatureParameters);
  m_pSignatureParameters = nullptr;
  m_cParameters = 0;
  m_OwnParameters = true;
}

void CSignatureParser::SetView(D3D11_SIGNATURE_PARAMETER *pParams, UINT Count) {
  Cleanup();
  m_pSignatureParameters = pParams;
  m_cParameters = Count;
  m_OwnParameters = false;
}

const D3D11_SIGNATURE_PARAMETER *CSignatureParser::FindParameter(LPCSTR SemanticName, UINT SemanticIndex) const {
  if (!SemanticName)
    return nullptr;
  for (UINT i = 0; i < m_cParameters; ++i) {
    auto &parameter = m_pSignatureParameters[i];
    if (SemanticIndex == parameter.SemanticIndex && strcasecmp(SemanticName, parameter.SemanticName) == 0)
      return &parameter;
  }
  return nullptr;
}

HRESULT CSignatureParser::FindParameterRegister(LPCSTR SemanticName, UINT SemanticIndex,
                                                UINT *pFoundParameterRegister) const {
  auto *parameter = FindParameter(SemanticName, SemanticIndex);
  if (!parameter)
    return E_FAIL;
  if (pFoundParameterRegister)
    *pFoundParameterRegister = parameter->Register;
  return S_OK;
}

void CSignatureParser5::Cleanup() {
  for (auto &sig : m_Sig)
    sig.Cleanup();
  free(m_pSignatureParameters);
  m_pSignatureParameters = nullptr;
  m_NumSigs = 0;
}

} // namespace microsoft
