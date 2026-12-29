// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "BlobContainer.h"
#include <cstdint>

namespace microsoft {

HRESULT CDXBCParser::ReadDXBC(const void *pContainer, UINT32 ContainerSizeInBytes) {
  if (!pContainer || ContainerSizeInBytes < sizeof(DXBCHeader))
    return E_FAIL;

  const auto *base = static_cast<const BYTE *>(pContainer);
  const auto *header = static_cast<const DXBCHeader *>(pContainer);
  if (header->ContainerSizeInBytes != ContainerSizeInBytes || header->DXBCHeaderFourCC != DXBC_FOURCC_NAME ||
      header->Version.Major != DXBC_MAJOR_VERSION || header->Version.Minor != DXBC_MINOR_VERSION)
    return E_FAIL;

  uint64_t expected_offset = sizeof(DXBCHeader) + uint64_t(header->BlobCount) * sizeof(UINT32);
  if (expected_offset > ContainerSizeInBytes)
    return E_FAIL;

  const auto *index = reinterpret_cast<const UINT32 *>(base + sizeof(DXBCHeader));
  for (UINT32 b = 0; b < header->BlobCount; ++b) {
    uint64_t blob_offset = index[b];
    if (blob_offset != expected_offset || blob_offset + sizeof(DXBCBlobHeader) > ContainerSizeInBytes)
      return E_FAIL;
    const auto *blob = reinterpret_cast<const DXBCBlobHeader *>(base + blob_offset);
    uint64_t blob_end = blob_offset + sizeof(DXBCBlobHeader) + blob->BlobSize;
    if (blob_end > ContainerSizeInBytes)
      return E_FAIL;
    expected_offset = blob_end;
  }

  m_pHeader = header;
  m_pIndex = index;
  return S_OK;
}

UINT32 CDXBCParser::FindNextMatchingBlob(DXBCFourCC SearchFourCC, UINT32 SearchStartBlobIndex) const {
  if (!m_pHeader || !m_pIndex)
    return DXBC_BLOB_NOT_FOUND;
  for (UINT32 b = SearchStartBlobIndex; b < m_pHeader->BlobCount; ++b) {
    if (BlobHeader(b)->BlobFourCC == SearchFourCC)
      return b;
  }
  return DXBC_BLOB_NOT_FOUND;
}

} // namespace microsoft
