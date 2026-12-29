// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
#pragma once

#include <cstddef>
#include "d3dcommon.h"

#define DXBC_MAJOR_VERSION 1
#define DXBC_MINOR_VERSION 0
#define DXBC_BLOB_NOT_FOUND 0xffffffffu

namespace microsoft {

constexpr UINT dxbc_fourcc(char ch0, char ch1, char ch2, char ch3) {
  return static_cast<UINT>(static_cast<BYTE>(ch0)) | (static_cast<UINT>(static_cast<BYTE>(ch1)) << 8) |
         (static_cast<UINT>(static_cast<BYTE>(ch2)) << 16) | (static_cast<UINT>(static_cast<BYTE>(ch3)) << 24);
}

constexpr UINT DXBC_FOURCC_NAME = dxbc_fourcc('D', 'X', 'B', 'C');

typedef enum DXBCFourCC {
  DXBC_GenericShader = dxbc_fourcc('S', 'H', 'D', 'R'),
  DXBC_GenericShaderEx = dxbc_fourcc('S', 'H', 'E', 'X'),
  DXBC_FeatureLevel9Shader = dxbc_fourcc('A', 'o', 'n', '9'),
  DXBC_InputSignature = dxbc_fourcc('I', 'S', 'G', 'N'),
  DXBC_InputSignature11_1 = dxbc_fourcc('I', 'S', 'G', '1'),
  DXBC_PatchConstantSignature = dxbc_fourcc('P', 'C', 'S', 'G'),
  DXBC_PatchConstantSignature11_1 = dxbc_fourcc('P', 'S', 'G', '1'),
  DXBC_OutputSignature = dxbc_fourcc('O', 'S', 'G', 'N'),
  DXBC_OutputSignature5 = dxbc_fourcc('O', 'S', 'G', '5'),
  DXBC_OutputSignature11_1 = dxbc_fourcc('O', 'S', 'G', '1'),
  DXBC_RootSignature = dxbc_fourcc('R', 'T', 'S', '0'),
  DXBC_DXIL = dxbc_fourcc('D', 'X', 'I', 'L'),
} DXBCFourCC;

struct DXBCHash {
  unsigned char Digest[16];
};

struct DXBCVersion {
  UINT16 Major;
  UINT16 Minor;
};

struct DXBCHeader {
  UINT DXBCHeaderFourCC;
  DXBCHash Hash;
  DXBCVersion Version;
  UINT32 ContainerSizeInBytes;
  UINT32 BlobCount;
};

struct DXBCBlobHeader {
  DXBCFourCC BlobFourCC;
  UINT32 BlobSize;
};

class CDXBCParser {
public:
  CDXBCParser() = default;

  HRESULT ReadDXBC(const void *pContainer, UINT32 ContainerSizeInBytes);
  UINT32 FindNextMatchingBlob(DXBCFourCC SearchFourCC, UINT32 SearchStartBlobIndex = 0) const;

  const DXBCHash *GetHash() const { return m_pHeader ? &m_pHeader->Hash : nullptr; }
  UINT32 GetBlobCount() const { return m_pHeader ? m_pHeader->BlobCount : 0; }

  const void *GetBlob(UINT32 BlobIndex) const {
    const auto *blob = BlobHeader(BlobIndex);
    return blob ? reinterpret_cast<const BYTE *>(blob) + sizeof(DXBCBlobHeader) : nullptr;
  }

  UINT32 GetBlobSize(UINT32 BlobIndex) const {
    const auto *blob = BlobHeader(BlobIndex);
    return blob ? blob->BlobSize : 0;
  }

  UINT GetBlobFourCC(UINT32 BlobIndex) const {
    const auto *blob = BlobHeader(BlobIndex);
    return blob ? blob->BlobFourCC : 0;
  }

private:
  const DXBCBlobHeader *BlobHeader(UINT32 BlobIndex) const {
    if (!m_pHeader || !m_pIndex || m_pHeader->BlobCount <= BlobIndex)
      return nullptr;
    return reinterpret_cast<const DXBCBlobHeader *>(reinterpret_cast<const BYTE *>(m_pHeader) + m_pIndex[BlobIndex]);
  }

  const DXBCHeader *m_pHeader = nullptr;
  const UINT32 *m_pIndex = nullptr;
};

} // namespace microsoft
