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
#include "mullion_whole_view.hpp"
#include <bit>

namespace mullion {

template <> struct ViewDimensions<D3D12_SHADER_RESOURCE_VIEW_DESC> {
  static constexpr auto line = D3D12_SRV_DIMENSION_TEXTURE1D, lines = D3D12_SRV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D12_SRV_DIMENSION_TEXTURE2D, planes = D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
                        multisample = D3D12_SRV_DIMENSION_TEXTURE2DMS,
                        multisamples = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY, volume = D3D12_SRV_DIMENSION_TEXTURE3D;
};
template <> struct ViewDimensions<D3D12_RENDER_TARGET_VIEW_DESC> {
  static constexpr auto line = D3D12_RTV_DIMENSION_TEXTURE1D, lines = D3D12_RTV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D12_RTV_DIMENSION_TEXTURE2D, planes = D3D12_RTV_DIMENSION_TEXTURE2DARRAY,
                        multisample = D3D12_RTV_DIMENSION_TEXTURE2DMS,
                        multisamples = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY, volume = D3D12_RTV_DIMENSION_TEXTURE3D;
};
template <> struct ViewDimensions<D3D12_DEPTH_STENCIL_VIEW_DESC> {
  static constexpr auto line = D3D12_DSV_DIMENSION_TEXTURE1D, lines = D3D12_DSV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D12_DSV_DIMENSION_TEXTURE2D, planes = D3D12_DSV_DIMENSION_TEXTURE2DARRAY,
                        multisample = D3D12_DSV_DIMENSION_TEXTURE2DMS,
                        multisamples = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
};
template <> struct ViewDimensions<D3D12_UNORDERED_ACCESS_VIEW_DESC> {
  static constexpr auto line = D3D12_UAV_DIMENSION_TEXTURE1D, lines = D3D12_UAV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D12_UAV_DIMENSION_TEXTURE2D, planes = D3D12_UAV_DIMENSION_TEXTURE2DARRAY,
                        volume = D3D12_UAV_DIMENSION_TEXTURE3D;
};

template <typename View>
HRESULT
ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &res, View *out) {
  *out = {};
  out->Format = res.Format;
  if constexpr (std::is_same_v<View, D3D12_SHADER_RESOURCE_VIEW_DESC>)
    out->Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

  WholeTextureView view{*out, res.MipLevels};
  const UINT slices = res.DepthOrArraySize;
  switch (res.Dimension) {
  case D3D12_RESOURCE_DIMENSION_BUFFER:
    ERR("Unsupported default buffer view");
    return E_FAIL;
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    view.line(slices);
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    if (res.SampleDesc.Count <= 1) {
      view.plane(slices);
    } else if constexpr (std::is_same_v<View, D3D12_UNORDERED_ACCESS_VIEW_DESC>) {
      out->ViewDimension = slices > 1 ? UAV_DIMENSION_TEXTURE2DMSARRAY : UAV_DIMENSION_TEXTURE2DMS;
      out->Texture2D = std::bit_cast<D3D12_TEX2D_UAV>(TEX2DMS_ARRAY_UAV{0, slices});
    } else {
      view.multisample(slices);
    }
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
    if constexpr (std::is_same_v<View, D3D12_DEPTH_STENCIL_VIEW_DESC>) {
      ERR("Unsupported 3d DSV");
      return E_FAIL;
    } else {
      view.volume(slices);
    }
    break;
  default:
    return FAIL(E_INVALIDARG);
  }
  return S_OK;
}

template HRESULT ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &, D3D12_SHADER_RESOURCE_VIEW_DESC *);
template HRESULT ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &, D3D12_RENDER_TARGET_VIEW_DESC *);
template HRESULT ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &, D3D12_DEPTH_STENCIL_VIEW_DESC *);
template HRESULT ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &, D3D12_UNORDERED_ACCESS_VIEW_DESC *);

constexpr D3D12_RESOURCE_STATES kExclusiveWrite =
    D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE |
    D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST |
    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE |
    D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE | D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE;

HRESULT
ValidateResourceStates(
    D3D12_RESOURCE_STATES State, const D3D12_HEAP_PROPERTIES *pHeapProps, const D3D12_RESOURCE_DESC *pDesc
) {
  if (State & kExclusiveWrite) {
    if (State & ~kExclusiveWrite)
      return FAIL(E_INVALIDARG);
    if (std::popcount(UINT(State)) != 1)
      return FAIL(E_INVALIDARG);
  }

  if (State == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE &&
      (!pDesc || pDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
       !(pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
    return FAIL(E_INVALIDARG);

  switch (pHeapProps->Type) {
  case D3D12_HEAP_TYPE_UPLOAD: {
    if (State & ~D3D12_RESOURCE_STATE_GENERIC_READ)
      return FAIL(E_INVALIDARG);
    break;
  }
  case D3D12_HEAP_TYPE_READBACK: {
    if (State != D3D12_RESOURCE_STATE_COPY_DEST && State != D3D12_RESOURCE_STATE_COMMON)
      return FAIL(E_INVALIDARG);
    break;
  }
  default:
    break;
  }

  return S_OK;
}

bool
IsCpuVisibleHeap(const D3D12_HEAP_PROPERTIES *pHeapProps) {
  switch (pHeapProps->Type) {
  case D3D12_HEAP_TYPE_UPLOAD:
  case D3D12_HEAP_TYPE_READBACK:
  case sdk::D3D12_HEAP_TYPE_GPU_UPLOAD:
    return true;
  case D3D12_HEAP_TYPE_CUSTOM:
    return pHeapProps->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
  default:
    return false;
  }
}

HRESULT
MTLD3D12Device::ValidateResourceDescs(
    const D3D12_RESOURCE_DESC *pDesc, const D3D12_HEAP_PROPERTIES *pHeapProps, const D3D12_CLEAR_VALUE *clear
) const {
  if (!pDesc || !pHeapProps)
    return FAIL(E_INVALIDARG);
  auto HeapType = pHeapProps->Type;
  switch (HeapType) {
  case D3D12_HEAP_TYPE_UPLOAD: {
    if (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
      return FAIL(E_INVALIDARG);
    if (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
      return FAIL(E_INVALIDARG);
    if (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
      return FAIL(E_INVALIDARG);
    break;
  }
  case D3D12_HEAP_TYPE_READBACK: {
    if (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
      return FAIL(E_INVALIDARG);
    if (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
      return FAIL(E_INVALIDARG);
    if (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
      return FAIL(E_INVALIDARG);
    break;
  }
  case D3D12_HEAP_TYPE_DEFAULT:
  case D3D12_HEAP_TYPE_CUSTOM:
  case sdk::D3D12_HEAP_TYPE_GPU_UPLOAD:
    break;
  default:
    return FAIL(E_INVALIDARG);
  }

  // the flag marks a buffer, and "Requires D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS to be set" (D3D12_RESOURCE_FLAGS)
  if ((pDesc->Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) &&
      (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
       !(pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
    return FAIL(E_INVALIDARG);

  switch (pDesc->Dimension) {
  case D3D12_RESOURCE_DIMENSION_BUFFER: {
    if (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
      return FAIL(E_INVALIDARG);
    if (pDesc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR)
      return FAIL(E_INVALIDARG);
    // Microsoft Learn, D3D12_RESOURCE_DESC, Buffers.
    if (clear || !pDesc->Width || pDesc->Width > max_buffer_length ||
        (pDesc->Alignment && pDesc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) ||
        pDesc->Height != 1 || pDesc->DepthOrArraySize != 1 || pDesc->MipLevels != 1 ||
        pDesc->Format != DXGI_FORMAT_UNKNOWN || pDesc->SampleDesc.Count != 1 || pDesc->SampleDesc.Quality)
      return FAIL(E_INVALIDARG);
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D: {
    if (pDesc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR)
      break;
    if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
      if (!(pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER))
        return FAIL(E_INVALIDARG);
      if (pDesc->MipLevels != 1 || pDesc->DepthOrArraySize != 1)
        return FAIL(E_INVALIDARG);
      if (IsCpuVisibleHeap(pHeapProps))
        return FAIL(E_INVALIDARG);
    } else {
      return FAIL(E_INVALIDARG);
    }
    break;
  }
  default:
    break;
  }

  return S_OK;
}

HRESULT
ValidateHeapProperties(const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS Flags) {
  if (!pHeapProps)
    return FAIL(E_INVALIDARG);
  switch (pHeapProps->Type) {
  case D3D12_HEAP_TYPE_DEFAULT:
  case D3D12_HEAP_TYPE_READBACK: {
    if (Flags & D3D12_HEAP_FLAG_ALLOW_WRITE_WATCH)
      return FAIL(E_INVALIDARG);
    [[fallthrough]];
  }
  case D3D12_HEAP_TYPE_UPLOAD:
  case sdk::D3D12_HEAP_TYPE_GPU_UPLOAD: {
    if (pHeapProps->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN)
      return FAIL(E_INVALIDARG);
    if (pHeapProps->MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN)
      return FAIL(E_INVALIDARG);
    break;
  }
  case D3D12_HEAP_TYPE_CUSTOM: {
    if (pHeapProps->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_UNKNOWN)
      return FAIL(E_INVALIDARG);
    if (pHeapProps->MemoryPoolPreference == D3D12_MEMORY_POOL_UNKNOWN)
      return FAIL(E_INVALIDARG);
    break;
  }
  default:
    return FAIL(E_INVALIDARG);
  }

  // a UMA adapter has no pool L1
  if (pHeapProps->MemoryPoolPreference == D3D12_MEMORY_POOL_L1)
    return FAIL(E_INVALIDARG);
  bool gpu_upload = pHeapProps->Type == sdk::D3D12_HEAP_TYPE_GPU_UPLOAD;

  if ((Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER) && IsCpuVisibleHeap(pHeapProps))
    return FAIL(E_INVALIDARG);
  // D3D12 GPU Upload Heaps, Restrictions
  if (gpu_upload && (Flags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_ALLOW_DISPLAY)))
    return FAIL(E_INVALIDARG);

  // TODO(d3d12): check NodeMask
  return S_OK;
}

D3D12_BOX
GetResourceExtent(const D3D12_RESOURCE_DESC &Desc, UINT MipSlice) {
  D3D12_BOX box{0, 0, 0, 1, 1, 1};
  switch (Desc.Dimension) {
  default:
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
    box.back = std::max<uint32_t>(1u, Desc.DepthOrArraySize >> MipSlice);
    [[fallthrough]];
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    box.bottom = std::max<uint32_t>(1u, Desc.Height >> MipSlice);
    [[fallthrough]];
  case D3D12_RESOURCE_DIMENSION_BUFFER:
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    box.right = std::max<uint32_t>(1u, Desc.Width >> MipSlice);
    break;
  }
  return box;
}

UINT
DecomposeSubresource(
    const D3D12_RESOURCE_DESC &Desc, UINT Subresource, UINT *pMipSlice, UINT *pArraySlice, UINT *pPlaneSlice
) {
  uint32_t ExtentOr = Desc.Width;
  uint32_t ArraySize = 1;
  switch (Desc.Dimension) {
  default:
    return 1;
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    ArraySize = Desc.DepthOrArraySize;
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    ExtentOr |= Desc.Height;
    ArraySize = Desc.DepthOrArraySize;
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
    ExtentOr |= Desc.Height | Desc.DepthOrArraySize;
    break;
  }
  auto MaxMipLevels = 32 - std::countl_zero(ExtentOr);
  auto MipLevels = Desc.MipLevels ? Desc.MipLevels : MaxMipLevels;

  if (pMipSlice)
    *pMipSlice = Subresource % MipLevels;
  if (pArraySlice)
    *pArraySlice = ((Subresource / MipLevels) % ArraySize);
  if (pPlaneSlice)
    *pPlaneSlice = (Subresource / (MipLevels * ArraySize));
  return MipLevels;
}

bool
IsD3D12BoxInBounds(const D3D12_BOX &box, const D3D12_BOX &bounds) {
  if (box.left < bounds.left)
    return false;
  if (box.top < bounds.top)
    return false;
  if (box.front < bounds.front)
    return false;
  if (box.right > bounds.right)
    return false;
  if (box.bottom > bounds.bottom)
    return false;
  if (box.back > bounds.back)
    return false;

  return true;
}

} // namespace mullion
