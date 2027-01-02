#include "d3d11_device.hpp"
#include "d3d11_private.h"
#include "mullion_format.hpp"
#include "mullion_texture_info.hpp"
#include "mullion_whole_view.hpp"
#include "d3d11_resource.hpp"
#include "d3d11_1.h"
#include "util_cpu_fence.hpp"
#include "util_math.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <mutex>

namespace mullion {

template <>
HRESULT
ExtractEntireResourceViewDescription(const D3D11_BUFFER_DESC *, D3D11_RENDER_TARGET_VIEW_DESC1 *) {
  return E_INVALIDARG;
}

template <>
HRESULT ExtractEntireResourceViewDescription<D3D11_BUFFER_DESC,
                                             D3D11_SHADER_RESOURCE_VIEW_DESC1>(
    const D3D11_BUFFER_DESC *pResourceDesc,
    D3D11_SHADER_RESOURCE_VIEW_DESC1 *pViewDescOut) {
  if (pResourceDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) {
    pViewDescOut->Format = DXGI_FORMAT_UNKNOWN;
    pViewDescOut->ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    pViewDescOut->Buffer.FirstElement = 0;
    pViewDescOut->Buffer.NumElements =
        pResourceDesc->ByteWidth / pResourceDesc->StructureByteStride;
  } else {
    return E_FAIL;
  }
  return S_OK;
}

template <>
HRESULT ExtractEntireResourceViewDescription<D3D11_BUFFER_DESC,
                                             D3D11_UNORDERED_ACCESS_VIEW_DESC1>(
    const D3D11_BUFFER_DESC *pResourceDesc,
    D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pViewDescOut) {
  if (pResourceDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) {
    pViewDescOut->Format = DXGI_FORMAT_UNKNOWN;
    pViewDescOut->ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    pViewDescOut->Buffer.FirstElement = 0;
    pViewDescOut->Buffer.NumElements =
        pResourceDesc->ByteWidth / pResourceDesc->StructureByteStride;
    pViewDescOut->Buffer.Flags = 0;
  } else {
    return E_FAIL;
  }
  return S_OK;
}

template <> struct ViewDimensions<D3D11_SHADER_RESOURCE_VIEW_DESC1> {
  static constexpr auto line = D3D11_SRV_DIMENSION_TEXTURE1D, lines = D3D11_SRV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D11_SRV_DIMENSION_TEXTURE2D, planes = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
                        multisample = D3D11_SRV_DIMENSION_TEXTURE2DMS,
                        multisamples = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY, volume = D3D11_SRV_DIMENSION_TEXTURE3D;
};
template <> struct ViewDimensions<D3D11_RENDER_TARGET_VIEW_DESC1> {
  static constexpr auto line = D3D11_RTV_DIMENSION_TEXTURE1D, lines = D3D11_RTV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D11_RTV_DIMENSION_TEXTURE2D, planes = D3D11_RTV_DIMENSION_TEXTURE2DARRAY,
                        multisample = D3D11_RTV_DIMENSION_TEXTURE2DMS,
                        multisamples = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY, volume = D3D11_RTV_DIMENSION_TEXTURE3D;
};
template <> struct ViewDimensions<D3D11_DEPTH_STENCIL_VIEW_DESC> {
  static constexpr auto line = D3D11_DSV_DIMENSION_TEXTURE1D, lines = D3D11_DSV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D11_DSV_DIMENSION_TEXTURE2D, planes = D3D11_DSV_DIMENSION_TEXTURE2DARRAY,
                        multisample = D3D11_DSV_DIMENSION_TEXTURE2DMS,
                        multisamples = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
};
template <> struct ViewDimensions<D3D11_UNORDERED_ACCESS_VIEW_DESC1> {
  static constexpr auto line = D3D11_UAV_DIMENSION_TEXTURE1D, lines = D3D11_UAV_DIMENSION_TEXTURE1DARRAY,
                        plane = D3D11_UAV_DIMENSION_TEXTURE2D, planes = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
                        volume = D3D11_UAV_DIMENSION_TEXTURE3D;
};

template <typename Resource, typename View>
HRESULT
ExtractEntireResourceViewDescription(const Resource *res, View *out) {
  out->Format = res->Format;
  WholeTextureView view{*out, res->MipLevels};
  if constexpr (std::is_same_v<Resource, D3D11_TEXTURE1D_DESC>) {
    view.line(res->ArraySize);
  } else if constexpr (std::is_same_v<Resource, D3D11_TEXTURE3D_DESC1>) {
    if constexpr (std::is_same_v<View, D3D11_DEPTH_STENCIL_VIEW_DESC>) {
      ERR("Invalid to create DSV from Texture3D");
      return E_FAIL;
    } else {
      view.volume(res->Depth);
    }
  } else if (res->SampleDesc.Count > 1) {
    if constexpr (std::is_same_v<View, D3D11_UNORDERED_ACCESS_VIEW_DESC1>) {
      ERR("Invalid to create UAV from multisampled texture");
      return E_FAIL;
    } else {
      view.multisample(res->ArraySize);
    }
  } else {
    if constexpr (std::is_same_v<View, D3D11_SHADER_RESOURCE_VIEW_DESC1>) {
      if (res->MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) {
        UINT cubes = res->ArraySize / 6;
        if (cubes > 1) {
          out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
          out->TextureCubeArray.NumCubes = cubes;
          view.mips(out->TextureCubeArray);
        } else {
          out->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
          view.mips(out->TextureCube);
        }
        return S_OK;
      }
    }
    view.plane(res->ArraySize);
  }
  return S_OK;
}

#define MULLION_WHOLE_VIEWS(RESOURCE_DESC)                                                                            \
  template HRESULT ExtractEntireResourceViewDescription(const RESOURCE_DESC *, D3D11_SHADER_RESOURCE_VIEW_DESC1 *);   \
  template HRESULT ExtractEntireResourceViewDescription(const RESOURCE_DESC *, D3D11_UNORDERED_ACCESS_VIEW_DESC1 *);  \
  template HRESULT ExtractEntireResourceViewDescription(const RESOURCE_DESC *, D3D11_RENDER_TARGET_VIEW_DESC1 *);     \
  template HRESULT ExtractEntireResourceViewDescription(const RESOURCE_DESC *, D3D11_DEPTH_STENCIL_VIEW_DESC *);
MULLION_WHOLE_VIEWS(D3D11_TEXTURE1D_DESC)
MULLION_WHOLE_VIEWS(D3D11_TEXTURE2D_DESC1)
MULLION_WHOLE_VIEWS(D3D11_TEXTURE3D_DESC1)
#undef MULLION_WHOLE_VIEWS

// what the descriptions of the three kinds of texture have in common, with 1 for what a kind has not
struct TextureDescription {
  D3D11_RESOURCE_DIMENSION Dimension;
  UINT Width, Height, Depth, ArraySize, SampleCount, BindFlags, MiscFlags;
  D3D11_USAGE Usage;
  UINT MipLevels;
  DXGI_FORMAT Format;
  bool operator==(const TextureDescription &) const = default;
};

static HRESULT
DescribeMetalTexture(
    MTLD3D11Device *pDevice, const TextureDescription &desc, WMTTextureInfo *pDescOut, bool &DefersFormatView
) {
  const auto &[Dimension, Width, Height, Depth, ArraySize, SampleCount, BindFlags, MiscFlags, Usage, MipLevels, Format] =
      desc;
  if (Width == 0 || Height == 0 || Depth == 0 || ArraySize == 0 || SampleCount == 0)
    return E_INVALIDARG;

  const bool d3d11 = pDevice->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0;
  const UINT dimension_limit =
      Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D
          ? (d3d11 ? D3D11_REQ_TEXTURE1D_U_DIMENSION : D3D10_REQ_TEXTURE1D_U_DIMENSION)
      : Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D
          ? (d3d11 ? D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION : D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION)
          : (d3d11 ? D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION : D3D10_REQ_TEXTURE3D_U_V_OR_W_DIMENSION);
  if (Width > dimension_limit || Height > dimension_limit || Depth > dimension_limit)
    return E_INVALIDARG;

  UINT array_limit = pDevice->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ?
                       (Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D ? D3D11_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION :
                                                                         D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) :
                       (Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D ? D3D10_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION :
                                                                         D3D10_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION);
  UINT mip_limit = std::bit_width(Width | Height | Depth);
  if (ArraySize > array_limit || MipLevels > mip_limit ||
      (SampleCount > 1 && (MipLevels != 1 || Usage != D3D11_USAGE_DEFAULT)) ||
      (Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D && (BindFlags & D3D11_BIND_DEPTH_STENCIL)))
    return E_INVALIDARG;
  // D3D11.3 5.3.8: a cube view spans six square faces; Windows also accepts trailing slices at 10.1 and above
  constexpr UINT cube_faces = 6;
  if ((MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) &&
      (Dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D || Width != Height || ArraySize < cube_faces ||
       SampleCount != 1 || (pDevice->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_1 && ArraySize != cube_faces)))
    return E_INVALIDARG;
  // a texture GDI draws on is in GPU memory and BGRA: Windows refuses staging ones and BGRX ones (Wine's test_getdc;
  // D3D11_RESOURCE_MISC_GDI_COMPATIBLE: "D3D11_USAGE_DEFAULT", "one of the following types")
  if ((MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE) &&
      (Usage != D3D11_USAGE_DEFAULT || (Format != DXGI_FORMAT_B8G8R8A8_UNORM && Format != DXGI_FORMAT_B8G8R8A8_TYPELESS &&
                                        Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)))
    return E_INVALIDARG;

  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(pDevice->GetMTLDevice(), Format, metal_format)) ||
      metal_format.PixelFormat == WMTPixelFormatInvalid) {
    ERR("DescribeTexture: creating a texture of invalid format: ", Format);
    return E_FAIL;
  }

  // a format makes the textures its row names (Microsoft Learn, "Format support for Direct3D Feature Level 11.0
  // hardware": Texture1D, Texture2D, Texture3D, TextureCube)
  UINT support = 0;
  pDevice->CheckFormatSupport(Format, &support);
  if (!(support & ((MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)    ? D3D11_FORMAT_SUPPORT_TEXTURECUBE
                   : Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D ? D3D11_FORMAT_SUPPORT_TEXTURE1D
                   : Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D ? D3D11_FORMAT_SUPPORT_TEXTURE2D
                                                                     : D3D11_FORMAT_SUPPORT_TEXTURE3D)))
    return E_INVALIDARG;

  if (metal_format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    if (((Width | Height) & 1) || MipLevels != 1 ||
        SampleCount != 1 || (MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) ||
        (BindFlags & D3D11_BIND_DEPTH_STENCIL) || (Usage == D3D11_USAGE_STAGING && ArraySize > 1))
      return E_INVALIDARG;
  }

  auto shared_flag = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  // 10Level9 ID3D11Device::CreateTexture2D excludes shared RGBA8 textures below feature level 10_0. Windows refuses a
  // shared dynamic texture (Wine's test_shared_resource)
  if ((MiscFlags & shared_flag) == shared_flag || ((MiscFlags & shared_flag) && Usage == D3D11_USAGE_DYNAMIC) ||
      ((MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) && !(MiscFlags & shared_flag)) ||
      ((MiscFlags & shared_flag) && pDevice->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_0 &&
       (Format == DXGI_FORMAT_R8G8B8A8_UNORM || Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)))
    return E_INVALIDARG;

  if (BindFlags & D3D11_BIND_DEPTH_STENCIL) {
    switch (Format) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
      metal_format.PixelFormat = DepthFormat(metal_format.PixelFormat);
      break;
    default:
      return E_INVALIDARG;
    }
  }
  pDescOut->pixel_format = StoredFormat(WMTPixelFormat(ORIGINAL_FORMAT(metal_format.PixelFormat)));

  auto capability =
      MTLGetDXGIFormatCapability(metal_format, pDevice->format_caps[pDescOut->pixel_format]);
  if ((BindFlags & D3D11_BIND_RENDER_TARGET) && !any_bit_set(capability & FormatCapability::Color))
    return E_INVALIDARG;
  // an sRGB format is asked as the format it encodes: Windows makes an sRGB texture with the flag (Wine's
  // test_create_unordered_access_view), though each view of it for unordered access is refused, "any format that
  // supports being bound at the RenderTarget except for SRGB formats" (D3D11.3 5.3.9.2)
  auto encoded = Forget_sRGB(pDescOut->pixel_format);
  bool srgb = encoded != pDescOut->pixel_format;
  if (BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
    if (BindFlags & D3D11_BIND_DEPTH_STENCIL)
      return E_INVALIDARG;
    // a typeless texture can take an R32 UAV even when its own family has no writable view (D3D11.3 5.3.9.5)
    if (!WritableBGRATexture(pDevice, srgb ? Forget_sRGB(metal_format.PixelFormat) : metal_format.PixelFormat) &&
        !TypedUnorderedAccess(
            srgb ? MTLGetDXGIFormatCapability(metal_format, pDevice->format_caps[encoded]) : capability,
            pDevice->format_caps[srgb ? encoded : metal_format.BufferPixelFormat]
        ) && !CastsToR32UnorderedAccess(Format))
      return E_INVALIDARG;
  }
  // a plane's format is the one a shader reads the depth stencil texture in
  if ((BindFlags & D3D11_BIND_SHADER_RESOURCE) && any_bit_set(capability & FormatCapability::DepthStencil) &&
      !(metal_format.Flag & MTL_DXGI_FORMAT_TYPELESS) && metal_format.PixelFormat == pDescOut->pixel_format)
    return E_INVALIDARG;
  // D3D11.3 19.1.4 only permits shader reads of the shared-exponent format, even when Metal can render it
  if (Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && (BindFlags & ~D3D11_BIND_SHADER_RESOURCE))
    return E_INVALIDARG;

  WMTTextureUsage metal_usage = WMTTextureUsageShaderRead;

  if (BindFlags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL |
                    D3D11_BIND_UNORDERED_ACCESS)) {
    ERR("DescribeTexture: invalid bind flags");
    return E_INVALIDARG;
  }
  if (BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL))
    metal_usage |= WMTTextureUsageRenderTarget;
  // no shader writes an sRGB texture: it has no view for unordered access
  if ((BindFlags & D3D11_BIND_UNORDERED_ACCESS) && !srgb) {
    metal_usage |= UnorderedAccessUsage(pDevice->format_caps, Format, pDescOut->pixel_format);
    // a uint clear of RG11B10Float writes a NaN's bits through the integer view alone, where Direct3D 12 blits them
    if (GetUIntClearWrite(pDescOut->pixel_format) == UIntClearWrite::SmallFloat)
      metal_usage |= WMTTextureUsagePixelFormatView;
  }
  // decoder not supported: D3D11_BIND_DECODER, D3D11_BIND_VIDEO_ENCODER


  // a depth stencil texture's stencil is read through an X32_Stencil8 view. one of depth alone is viewed in its own
  // format (FixDepthStencilFormat)
  if ((metal_format.Flag & (MTL_DXGI_FORMAT_VIDEO_PLANAR | MTL_DXGI_FORMAT_EMULATED_RGB32)) ||
      pDescOut->pixel_format == WMTPixelFormatDepth32Float_Stencil8) {
    metal_usage |= WMTTextureUsagePixelFormatView;
  }
  // a private allocation can keep lossless compression until a view needs another layout: a texture the device alone
  // uses, of no depth stencil (renamed whole: RenamableTexturePool), moves then (Texture::deferFormatView)
  const bool movable = Usage == D3D11_USAGE_DEFAULT && !(BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
                       !(MiscFlags & kSharedResourceFlags) && !pDevice->shares_with_d3d12;
  auto motion = MotionVectorFormat(pDescOut->pixel_format);
  bool casts = ((metal_format.Flag & MTL_DXGI_FORMAT_TYPELESS) && !DepthStencilPlanarFlags(pDescOut->pixel_format) &&
                CastsAcrossLayouts(Format) != FormatCasts::None) ||
               ((movable || (BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS))) &&
                motion != WMTPixelFormatInvalid && motion != pDescOut->pixel_format);

  // a resolve Metal cannot do renders its destination, any single-sampled default texture (ResolveSubresource)
  if (Usage == D3D11_USAGE_DEFAULT && Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && SampleCount == 1 &&
      any_bit_set(capability & FormatCapability::Color))
    metal_usage |= WMTTextureUsageRenderTarget;

  if ((MiscFlags & D3D11_RESOURCE_MISC_GENERATE_MIPS) && MipmapFormat(pDescOut->pixel_format) != pDescOut->pixel_format)
    metal_usage |= WMTTextureUsagePixelFormatView;

  if (metal_format.Flag & (MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER)) {
    metal_usage |= WMTTextureUsageRenderTarget;
  }

  if (casts && !(metal_usage & WMTTextureUsagePixelFormatView)) {
    if (movable)
      DefersFormatView = true;
    else
      metal_usage |= WMTTextureUsagePixelFormatView;
  }
  pDescOut->usage = metal_usage;

  // the allocation's flags give its storage mode (Texture::allocate)
  pDescOut->options = WMTResourceHazardTrackingModeUntracked;
  pDescOut->mipmap_level_count = MipLevels ? MipLevels : mip_limit;

  if (Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
    DescribeVolume(*pDescOut, Width, Height, Depth);
  else
    DescribePlanes(*pDescOut, pDevice->GetMTLDevice(), Width, Height, ArraySize, SampleCount);
  if (!pDescOut->sample_count) {
    ERR("DescribeTexture: sample count ", SampleCount, " is not supported.");
    return E_INVALIDARG;
  }
  return S_OK;
}

static TextureDescription
TextureShape(const auto &Desc) {
  TextureDescription desc{
      D3D11_RESOURCE_DIMENSION_TEXTURE1D, Desc.Width, 1, 1, 1, 1, Desc.BindFlags, Desc.MiscFlags, Desc.Usage,
      Desc.MipLevels, Desc.Format
  };
  if constexpr (requires { Desc.ArraySize; })
    desc.ArraySize = Desc.ArraySize;
  if constexpr (requires { Desc.Height; })
    desc.Height = Desc.Height;
  if constexpr (requires { Desc.Depth; }) {
    desc.Dimension = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
    desc.Depth = Desc.Depth;
  }
  if constexpr (requires { Desc.SampleDesc; }) {
    desc.Dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
    desc.SampleCount = Desc.SampleDesc.Count;
  }
  return desc;
}

struct TextureFailure {
  TextureDescription shape;
  UINT cpu, quality;
  D3D11_TEXTURE_LAYOUT layout;
  bool initial_data;
  HRESULT result;
  bool operator==(const TextureFailure &) const = default;
};

// games can retry a missing texture every frame. bound the log across devices and dimensions, before formatting.
static void
ReportOnce(const TextureFailure &failure) {
  static constinit std::array<TextureFailure, 64> seen{};
  static constinit CpuMutex mutex;
  static constinit size_t count = 0;
  {
    std::lock_guard lock(mutex);
    auto end = seen.begin() + count;
    if (end == seen.end() || std::find(seen.begin(), end, failure) != end)
      return;
    seen[count++] = failure;
  }
  const auto &s = failure.shape;
  WARN("CreateTexture", s.Dimension - D3D11_RESOURCE_DIMENSION_BUFFER, "D: refused (", std::hex, failure.result,
       std::dec, ") format ", UINT(s.Format), ", ", s.Width, "x", s.Height, "x", s.Depth, ", ", s.MipLevels,
       " mips, array ", s.ArraySize, ", samples ", s.SampleCount, " quality ", failure.quality, ", usage ",
       UINT(s.Usage), ", bind ", std::hex, s.BindFlags, ", cpu ", failure.cpu, ", misc ", s.MiscFlags,
       failure.layout ? str::format(", layout ", UINT(failure.layout)) : "",
       failure.initial_data ? ", with initial data" : "");
}

template <typename DESC>
void
ReportTextureFailure(const DESC &desc, bool initial_data, HRESULT result) {
  TextureFailure failure{TextureShape(desc), desc.CPUAccessFlags, 0, {}, initial_data, result};
  if constexpr (requires { desc.SampleDesc; })
    failure.quality = desc.SampleDesc.Quality;
  if constexpr (requires { desc.TextureLayout; })
    failure.layout = desc.TextureLayout;
  ReportOnce(failure);
}

template void ReportTextureFailure(const D3D11_TEXTURE1D_DESC &, bool, HRESULT);
template void ReportTextureFailure(const D3D11_TEXTURE2D_DESC1 &, bool, HRESULT);
template void ReportTextureFailure(const D3D11_TEXTURE3D_DESC1 &, bool, HRESULT);

template <typename DESC>
HRESULT
DescribeTexture(MTLD3D11Device *pDevice, const DESC &Desc, DescribedTexture<DESC> &Described) {
  auto desc = TextureShape(Desc);
  if constexpr (requires { Desc.SampleDesc; }) {
    if (Desc.Format == DXGI_FORMAT_NV12 && Desc.SampleDesc.Quality)
      return E_INVALIDARG;
    UINT quality_levels = 0;
    if (FAILED(pDevice->CheckMultisampleQualityLevels(Desc.Format, Desc.SampleDesc.Count, &quality_levels)) ||
        !quality_levels ||
        (Desc.SampleDesc.Quality >= quality_levels &&
         (pDevice->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_1 ||
          (Desc.SampleDesc.Quality != D3D11_STANDARD_MULTISAMPLE_PATTERN &&
           Desc.SampleDesc.Quality != D3D11_CENTER_MULTISAMPLE_PATTERN))))
      return E_INVALIDARG;
  }
  Described.desc = Desc;
  HRESULT hr = DescribeMetalTexture(pDevice, desc, &Described.info, Described.defers_format_view);
  Described.desc.MipLevels = Described.info.mipmap_level_count;
  return hr;
}

template HRESULT DescribeTexture(MTLD3D11Device *, const D3D11_TEXTURE1D_DESC &, DescribedTexture<D3D11_TEXTURE1D_DESC> &);
template HRESULT DescribeTexture(MTLD3D11Device *, const D3D11_TEXTURE2D_DESC1 &, DescribedTexture<D3D11_TEXTURE2D_DESC1> &);
template HRESULT DescribeTexture(MTLD3D11Device *, const D3D11_TEXTURE3D_DESC1 &, DescribedTexture<D3D11_TEXTURE3D_DESC1> &);

// a texture's subresource as rows of bytes: a row of blocks for a compressed format, and after a video format's luma
// its chroma's rows. `Aligned` rows start where Metal's linear textures may
template <typename TEXTURE_DESC>
HRESULT
GetLinearTextureLayout(
    MTLD3D11Device *pDevice, const TEXTURE_DESC &Desc, uint32_t level, uint32_t &BytesPerRow, uint32_t &BytesPerImage,
    uint32_t &BytesPerSlice, bool Aligned
) {
  auto metal = pDevice->GetMTLDevice();
  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(metal, Desc.Format, metal_format)) ||
      metal_format.PixelFormat == WMTPixelFormatInvalid) {
    ERR("GetLinearTextureLayout: invalid format: ", Desc.Format);
    return E_FAIL;
  }
  if (metal_format.BytesPerTexel == 0) {
    ERR("GetLinearTextureLayout: not an ordinary or packed format: ", Desc.Format);
    return E_FAIL;
  }
  uint32_t w, h, d;
  GetMipmapSize(&Desc, level, &w, &h, &d);
  if (metal_format.Flag & MTL_DXGI_FORMAT_BC) {
    // a row of blocks is four rows of texels
    BytesPerRow = metal_format.BytesPerTexel * align(w, 4) >> 2;
    BytesPerImage = BytesPerRow * align(h, 4) >> 2;
    BytesPerSlice = BytesPerImage * d;
    return S_OK;
  }
  // a row is the luma's, whose bytes a chroma row of half the texels at twice the size matches
  uint64_t row = metal_format.BytesPerTexel * w, alignment = std::max(1u, metal_format.BytesPerTexel);
  if (Aligned && !(metal_format.Flag & (MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER)))
    alignment = metal.minimumLinearTextureAlignmentForPixelFormat(metal_format.PixelFormat);
  if (metal_format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    MTLQueryDXGIFormat(metal, Desc.Format, metal_format, 1);
    if (Aligned)
      alignment = std::max(alignment, metal.minimumLinearTextureAlignmentForPixelFormat(metal_format.PixelFormat));
    h += h / metal_format.SubsampleHeight;
  }
  BytesPerRow = align(row, alignment);
  BytesPerImage = BytesPerRow * h;
  BytesPerSlice = BytesPerImage * d;
  return S_OK;
}

template HRESULT GetLinearTextureLayout(
    MTLD3D11Device *, const D3D11_TEXTURE1D_DESC &, uint32_t, uint32_t &, uint32_t &, uint32_t &, bool
);
template HRESULT GetLinearTextureLayout(
    MTLD3D11Device *, const D3D11_TEXTURE2D_DESC1 &, uint32_t, uint32_t &, uint32_t &, uint32_t &, bool
);
template HRESULT GetLinearTextureLayout(
    MTLD3D11Device *, const D3D11_TEXTURE3D_DESC1 &, uint32_t, uint32_t &, uint32_t &, uint32_t &, bool
);

}; // namespace mullion
