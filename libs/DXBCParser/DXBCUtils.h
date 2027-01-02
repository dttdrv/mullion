// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
#pragma once

#include "d3d12tokenizedprogramformat.hpp"
#include "d3d11.h"
#include <cstddef>

namespace microsoft {

class CSignatureParser;
class CSignatureParser5;

UINT32 DXBCGetSizeAssumingValidPointer(const void *pDXBC);
HRESULT DXBCGetInputSignature(const void *pBlobContainer, CSignatureParser *pParserToUse,
                              bool bForceStringReference = false);
HRESULT DXBCGetOutputSignature(const void *pBlobContainer, CSignatureParser *pParserToUse,
                               bool bForceStringReference = false);
HRESULT DXBCGetOutputSignature(const void *pBlobContainer, CSignatureParser5 *pParserToUse,
                               bool bForceStringReference = false);
HRESULT DXBCGetPatchConstantSignature(const void *pBlobContainer, CSignatureParser *pParserToUse,
                                      bool bForceStringReference = false);
HRESULT DXBCGetRootSignature(const void *pBlobContainer, const void **ppBlob, UINT *pByteSize);

struct D3D11_SIGNATURE_PARAMETER {
  UINT Stream;
  char *SemanticName;
  UINT SemanticIndex;
  D3D10_SB_NAME SystemValue;
  D3D10_SB_REGISTER_COMPONENT_TYPE ComponentType;
  UINT Register;
  BYTE Mask;
  D3D_MIN_PRECISION MinPrecision;
};

class CSignatureParser {
  friend class CSignatureParser5;
  friend HRESULT ReadSignatureBlob(const void *pSignature, UINT BlobSize, int Format, bool bForceStringReference,
                                   CSignatureParser *pSingle, CSignatureParser5 *pMulti);

public:
  CSignatureParser() = default;
  ~CSignatureParser() { Cleanup(); }
  CSignatureParser(const CSignatureParser &) = delete;
  CSignatureParser &operator=(const CSignatureParser &) = delete;

  UINT GetParameters(const D3D11_SIGNATURE_PARAMETER **ppParameters) const {
    if (ppParameters)
      *ppParameters = m_pSignatureParameters;
    return m_cParameters;
  }

  UINT GetNumParameters() const { return m_cParameters; }
  const D3D11_SIGNATURE_PARAMETER *FindParameter(LPCSTR SemanticName, UINT SemanticIndex) const;
  HRESULT FindParameterRegister(LPCSTR SemanticName, UINT SemanticIndex, UINT *pFoundParameterRegister) const;

private:
  void Cleanup();
  void SetView(D3D11_SIGNATURE_PARAMETER *pParams, UINT Count);

  D3D11_SIGNATURE_PARAMETER *m_pSignatureParameters = nullptr;
  UINT m_cParameters = 0;
  bool m_OwnParameters = true;
};

class CSignatureParser5 {
  friend HRESULT ReadSignatureBlob(const void *pSignature, UINT BlobSize, int Format, bool bForceStringReference,
                                   CSignatureParser *pSingle, CSignatureParser5 *pMulti);

public:
  CSignatureParser5() = default;
  ~CSignatureParser5() { Cleanup(); }
  CSignatureParser5(const CSignatureParser5 &) = delete;
  CSignatureParser5 &operator=(const CSignatureParser5 &) = delete;

  UINT NumStreams() const { return m_NumSigs; }
  const CSignatureParser *Signature(UINT stream) const { return &m_Sig[stream]; }
  const CSignatureParser *RastSignature() const { return &m_Sig[0]; }
  UINT RasterizedStream() const { return 0; }

private:
  void Cleanup();

  D3D11_SIGNATURE_PARAMETER *m_pSignatureParameters = nullptr;
  CSignatureParser m_Sig[D3D11_SO_STREAM_COUNT];
  UINT m_NumSigs = 0;
};

} // namespace microsoft
