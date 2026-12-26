#include "mullion_format.hpp"
#include "d3d11_resource.hpp"
#include <optional>

namespace mullion {

void FixDepthStencilFormat(Texture *pTexture, MTL_DXGI_FORMAT_DESC &Desc) {
  // a Metal depth view otherwise repeats R into the missing channels (D3D11.3 19.1.3.3), which a Direct3D 9 view asks
  // for with a swizzle of its own (to_dxgi_view_format)
  const uint32_t own = Desc.PixelFormat & WMTPixelFormatCustomSwizzle;
  const uint32_t swizzle = own ? own : WMTPixelFormatR001Swizzle;
  switch (pTexture->pixelFormat()) {
  case WMTPixelFormatDepth16Unorm:
    // DXGI_FORMAT_R16_TYPELESS
    // DXGI_FORMAT_R16_UNORM
    Desc.PixelFormat = WMTPixelFormat(WMTPixelFormatDepth16Unorm | swizzle);
    break;
  case WMTPixelFormatDepth32Float:
    // DXGI_FORMAT_R32_TYPELESS
    // DXGI_FORMAT_R32_FLOAT
    Desc.PixelFormat = WMTPixelFormat(WMTPixelFormatDepth32Float | swizzle);
    break;
  default:
    break;
  }
}

// D3D11.3 5.2.1: a view's range lies inside its resource. a count of -1 is the rest of it
static bool
ViewRange(UINT First, UINT &Count, UINT Total) {
  if (First >= Total)
    return false;
  if (!~Count)
    Count = Total - First;
  return Count && Count <= Total - First;
}

// a texture view's dimension, the same for every kind of view
enum class ViewDimension { Line, LineArray, Plane, PlaneArray, Multisample, MultisampleArray, Volume, Cube, CubeArray };

// the Metal type of a view of `dimension` on a texture of `texture`'s, none where Direct3D has no such view. a
// multisampled view of a texture of one sample views it as it is
static std::optional<WMTTextureType>
ViewType(ViewDimension dimension, WMTTextureType texture) {
  using enum ViewDimension;
  bool lines = texture == WMTTextureType2D || texture == WMTTextureType2DArray;
  bool planes = lines || texture == WMTTextureTypeCube || texture == WMTTextureTypeCubeArray;
  bool multisampled = texture == WMTTextureType2DMultisample || texture == WMTTextureType2DMultisampleArray;
  switch (dimension) {
  case Line:
    return lines ? std::optional{WMTTextureType2D} : std::nullopt;
  case LineArray:
    return lines ? std::optional{WMTTextureType2DArray} : std::nullopt;
  case Plane:
    return planes ? std::optional{WMTTextureType2D} : std::nullopt;
  case PlaneArray:
    return planes ? std::optional{WMTTextureType2DArray} : std::nullopt;
  case Multisample:
    return multisampled ? std::optional{WMTTextureType2DMultisample} : ViewType(Plane, texture);
  case MultisampleArray:
    return multisampled ? std::optional{WMTTextureType2DMultisampleArray} : ViewType(PlaneArray, texture);
  case Volume:
    return texture == WMTTextureType3D ? std::optional{WMTTextureType3D} : std::nullopt;
  case Cube:
    return planes ? std::optional{WMTTextureTypeCube} : std::nullopt;
  case CubeArray:
    return planes ? std::optional{WMTTextureTypeCubeArray} : std::nullopt;
  }
  return std::nullopt;
}

// fits a view to its texture (D3D11.3 5.2): its mips and slices inside the resource, with counts of -1 resolved in the
// description. a volume's slices are its depth at the mip, which the view keeps whole; a cube's count in cubes of six
// faces (5.3.8)
static HRESULT
FitView(
    ViewDimension dimension, UINT first_mip, UINT &mips, UINT first_slice, UINT &slices, unsigned MiplevelCount,
    unsigned ArraySize, Texture *pTexture, WMTPixelFormat format, TextureViewDescriptor &Descriptor
) {
  using enum ViewDimension;
  if (!ViewRange(first_mip, mips, MiplevelCount))
    return E_INVALIDARG;
  const UINT unit = dimension == Cube || dimension == CubeArray ? 6 : 1;
  const UINT total = dimension == Volume ? std::max(ArraySize >> first_mip, 1u) : ArraySize;
  if (first_slice >= total || !ViewRange(0, slices, (total - first_slice) / unit))
    return E_INVALIDARG;
  auto type = ViewType(dimension, pTexture->textureType());
  if (!type) {
    ERR("Unhandled view creation: \n Source: ", uint32_t(pTexture->textureType()), "\n Desired: ", uint32_t(dimension));
    return E_INVALIDARG;
  }
  Descriptor = {
      .format = format,
      .type = *type,
      .firstMiplevel = first_mip,
      .miplevelCount = mips,
      .firstArraySlice = dimension == Volume ? 0 : first_slice,
      .arraySize = dimension == Volume ? 1 : slices * unit,
  };
  return S_OK;
}

// a render target's or depth stencil's view, and the attachment it is: a volume's slices are its layers
static HRESULT
FitAttachment(
    ViewDimension dimension, UINT first_mip, UINT first_slice, UINT &slices, unsigned MiplevelCount,
    unsigned ArraySize, Texture *pTexture, WMTPixelFormat format, TextureViewDescriptor &Descriptor,
    MTL_RENDER_PASS_ATTACHMENT_DESC &AttachmentDesc
) {
  using enum ViewDimension;
  UINT mips = 1;
  if (auto hr = FitView(dimension, first_mip, mips, first_slice, slices, MiplevelCount, ArraySize, pTexture, format,
                        Descriptor);
      FAILED(hr))
    return hr;
  bool arrayed = dimension == LineArray || dimension == PlaneArray || dimension == MultisampleArray;
  AttachmentDesc.SampleCount = pTexture->sampleCount();
  AttachmentDesc.DepthPlane = dimension == Volume ? first_slice : 0;
  AttachmentDesc.RenderTargetArrayLength =
      dimension == Volume ? (slices > 1 ? slices : 0) : arrayed ? Descriptor.arraySize : 0;
  AttachmentDesc.Width = std::max(1u, pTexture->width() >> first_mip);
  AttachmentDesc.Height = std::max(1u, pTexture->height() >> first_mip);
  return S_OK;
}

template <>
HRESULT
InitializeAndNormalizeViewDescriptor(
    MTLD3D11Device *pDevice, unsigned MiplevelCount, unsigned ArraySize, Texture *pTexture,
    D3D11_SHADER_RESOURCE_VIEW_DESC1 &ViewDesc, TextureViewDescriptor &Descriptor
) {
  using enum ViewDimension;
  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(pDevice->GetMTLDevice(), ViewDesc.Format, metal_format))) {
    ERR("Failed to create SRV due to unsupported format ", ViewDesc.Format);
    return E_FAIL;
  }
  FixDepthStencilFormat(pTexture, metal_format);
  UINT one = 1, all = ~0u;
  auto fit = [&](ViewDimension dimension, UINT first_mip, UINT &mips, UINT first_slice, UINT &slices) {
    return FitView(dimension, first_mip, mips, first_slice, slices, MiplevelCount, ArraySize, pTexture,
                   metal_format.PixelFormat, Descriptor);
  };
  auto &d = ViewDesc;
  switch (d.ViewDimension) {
  case D3D_SRV_DIMENSION_TEXTURE1D:
    return fit(Line, d.Texture1D.MostDetailedMip, d.Texture1D.MipLevels, 0, one);
  case D3D_SRV_DIMENSION_TEXTURE1DARRAY:
    return fit(LineArray, d.Texture1DArray.MostDetailedMip, d.Texture1DArray.MipLevels,
               d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize);
  case D3D_SRV_DIMENSION_TEXTURE2D:
    return fit(Plane, d.Texture2D.MostDetailedMip, d.Texture2D.MipLevels, 0, one);
  case D3D_SRV_DIMENSION_TEXTURE2DARRAY:
    return fit(PlaneArray, d.Texture2DArray.MostDetailedMip, d.Texture2DArray.MipLevels,
               d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
  case D3D_SRV_DIMENSION_TEXTURE2DMS:
    return fit(Multisample, 0, one, 0, one);
  case D3D_SRV_DIMENSION_TEXTURE2DMSARRAY:
    return fit(MultisampleArray, 0, one, d.Texture2DMSArray.FirstArraySlice, d.Texture2DMSArray.ArraySize);
  case D3D_SRV_DIMENSION_TEXTURE3D:
    return fit(Volume, d.Texture3D.MostDetailedMip, d.Texture3D.MipLevels, 0, all);
  case D3D_SRV_DIMENSION_TEXTURECUBE:
    return fit(Cube, d.TextureCube.MostDetailedMip, d.TextureCube.MipLevels, 0, one);
  case D3D_SRV_DIMENSION_TEXTURECUBEARRAY:
    return fit(CubeArray, d.TextureCubeArray.MostDetailedMip, d.TextureCubeArray.MipLevels,
               d.TextureCubeArray.First2DArrayFace, d.TextureCubeArray.NumCubes);
  default:
    ERR("Unhandled srv creation: ", d.ViewDimension);
    return E_INVALIDARG;
  }
}

template <>
HRESULT
InitializeAndNormalizeViewDescriptor(
    MTLD3D11Device *pDevice, unsigned MiplevelCount, unsigned ArraySize, Texture *pTexture,
    D3D11_UNORDERED_ACCESS_VIEW_DESC1 &ViewDesc, TextureViewDescriptor &Descriptor
) {
  using enum ViewDimension;
  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(pDevice->GetMTLDevice(), ViewDesc.Format, metal_format)))
    return E_FAIL;
  FixDepthStencilFormat(pTexture, metal_format);
  UINT one = 1;
  auto fit = [&](ViewDimension dimension, UINT first_mip, UINT first_slice, UINT &slices) {
    return FitView(dimension, first_mip, one, first_slice, slices, MiplevelCount, ArraySize, pTexture,
                   metal_format.PixelFormat, Descriptor);
  };
  auto &d = ViewDesc;
  switch (d.ViewDimension) {
  case D3D11_UAV_DIMENSION_TEXTURE1D:
    return fit(Line, d.Texture1D.MipSlice, 0, one);
  case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
    return fit(LineArray, d.Texture1DArray.MipSlice, d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize);
  case D3D11_UAV_DIMENSION_TEXTURE2D:
    return fit(Plane, d.Texture2D.MipSlice, 0, one);
  case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
    return fit(PlaneArray, d.Texture2DArray.MipSlice, d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
  case D3D11_UAV_DIMENSION_TEXTURE3D:
    return fit(Volume, d.Texture3D.MipSlice, d.Texture3D.FirstWSlice, d.Texture3D.WSize);
  default:
    ERR("Unhandled uav creation: ", d.ViewDimension);
    return E_INVALIDARG;
  }
}

template <>
HRESULT
InitializeAndNormalizeViewDescriptor(
    MTLD3D11Device *pDevice, unsigned MiplevelCount, unsigned ArraySize, Texture *pTexture,
    D3D11_RENDER_TARGET_VIEW_DESC1 &ViewDesc, MTL_RENDER_PASS_ATTACHMENT_DESC &AttachmentDesc,
    TextureViewDescriptor &Descriptor
) {
  using enum ViewDimension;
  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(pDevice->GetMTLDevice(), ViewDesc.Format, metal_format)))
    return E_FAIL;
  UINT one = 1;
  auto fit = [&](ViewDimension dimension, UINT first_mip, UINT first_slice, UINT &slices) {
    return FitAttachment(dimension, first_mip, first_slice, slices, MiplevelCount, ArraySize, pTexture,
                         metal_format.PixelFormat, Descriptor, AttachmentDesc);
  };
  auto &d = ViewDesc;
  switch (d.ViewDimension) {
  case D3D11_RTV_DIMENSION_TEXTURE1D:
    return fit(Line, d.Texture1D.MipSlice, 0, one);
  case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
    return fit(LineArray, d.Texture1DArray.MipSlice, d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize);
  case D3D11_RTV_DIMENSION_TEXTURE2D:
    return fit(Plane, d.Texture2D.MipSlice, 0, one);
  case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
    return fit(PlaneArray, d.Texture2DArray.MipSlice, d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
  case D3D11_RTV_DIMENSION_TEXTURE2DMS:
    return fit(Multisample, 0, 0, one);
  case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
    return fit(MultisampleArray, 0, d.Texture2DMSArray.FirstArraySlice, d.Texture2DMSArray.ArraySize);
  case D3D11_RTV_DIMENSION_TEXTURE3D:
    return fit(Volume, d.Texture3D.MipSlice, d.Texture3D.FirstWSlice, d.Texture3D.WSize);
  default:
    ERR("Unhandled rtv creation: ", d.ViewDimension);
    return E_INVALIDARG;
  }
}

template <>
HRESULT
InitializeAndNormalizeViewDescriptor(
    MTLD3D11Device *pDevice, unsigned MiplevelCount, unsigned ArraySize, Texture *pTexture,
    D3D11_DEPTH_STENCIL_VIEW_DESC &ViewDesc, MTL_RENDER_PASS_ATTACHMENT_DESC &AttachmentDesc,
    TextureViewDescriptor &Descriptor
) {
  using enum ViewDimension;
  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(pDevice->GetMTLDevice(), ViewDesc.Format, metal_format))) {
    ERR("Failed to create DSV due to unsupported format ", ViewDesc.Format);
    return E_FAIL;
  }
  ViewDesc.Flags &= D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL;
  UINT one = 1;
  auto fit = [&](ViewDimension dimension, UINT first_mip, UINT first_slice, UINT &slices) {
    return FitAttachment(dimension, first_mip, first_slice, slices, MiplevelCount, ArraySize, pTexture,
                         metal_format.PixelFormat, Descriptor, AttachmentDesc);
  };
  auto &d = ViewDesc;
  switch (d.ViewDimension) {
  case D3D11_DSV_DIMENSION_TEXTURE1D:
    return fit(Line, d.Texture1D.MipSlice, 0, one);
  case D3D11_DSV_DIMENSION_TEXTURE1DARRAY:
    return fit(LineArray, d.Texture1DArray.MipSlice, d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize);
  case D3D11_DSV_DIMENSION_TEXTURE2D:
    return fit(Plane, d.Texture2D.MipSlice, 0, one);
  case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
    return fit(PlaneArray, d.Texture2DArray.MipSlice, d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
  case D3D11_DSV_DIMENSION_TEXTURE2DMS:
    return fit(Multisample, 0, 0, one);
  case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
    return fit(MultisampleArray, 0, d.Texture2DMSArray.FirstArraySlice, d.Texture2DMSArray.ArraySize);
  default:
    ERR("Unhandled dsv creation: ", d.ViewDimension);
    return E_INVALIDARG;
  }
}

} // namespace mullion
