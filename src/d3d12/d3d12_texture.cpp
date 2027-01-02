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
#include "d3d12_pageable.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include "mullion_format.hpp"
#include "mullion_memory.hpp"
#include "mullion_resource_initializer.hpp"
#include "util_env.hpp"
#include "mullion_shared_texture.hpp"
#include "mullion_texture_info.hpp"
#include "com/com_pointer.hpp"

namespace mullion {

// the size D3D12 estimates a texture's most-detailed mip level of one slice at, for 4KB alignment: its width and height
// in elements (blocks of a block-compressed format) times the element's bytes. "Windows uses the slice size to
// determine small alignment eligibility. DepthOrArraySize is ignored" (vkd3d-proton, libs/vkd3d/resource.c,
// d3d12_resource_supports_small_resource_alignment, whose tests run on Windows too). UINT64_MAX past 64 bits
static uint64_t
SmallResourceEstimate(const D3D12_RESOURCE_DESC &Desc, const MTL_DXGI_FORMAT_DESC &Format) {
  uint32_t block = Format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
  uint64_t size;
  if (__builtin_mul_overflow(Desc.Width, uint64_t(Desc.Height) * Format.BytesPerTexel, &size))
    return UINT64_MAX;
  return size / (block * block);
}

// "Textures with UNKNOWN layout without MSAA and without render-target nor depth-stencil flags may be created with 4KB
// Alignment" (D3D12_RESOURCE_DESC, Alignment), where their size estimate allows it as well
static bool
SmallPlacementShape(const D3D12_RESOURCE_DESC &Desc) {
  return Desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
         !(Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) &&
         Desc.SampleDesc.Count == 1;
}

// D3D12's format lists (VulkanOn12, Format List Casting): the formats a texture's views may take beside its own family's.
// a list holds formats of the texture's unit size, none planar, and compressed ones only for a compressed texture.
// Metal views a color texture as any color format of its size (makeTextureView), the rest as their own family: a
// compressed texture's casts across families are its twins' (MTLD3D12Texture::MakeTwins), and any other format Metal
// has no view of is refused. `Layouts`: some format of the list needs Metal's format view, which costs the texture its
// lossless compression. linear and sRGB views of the same layout need no extra usage.
static HRESULT
CheckCastableFormats(
    WMT::Device Device, DXGI_FORMAT Format, std::span<const DXGI_FORMAT> Castable, bool &Layouts
) {
  Layouts = false;
  if (Castable.empty())
    return S_OK;
  MTL_DXGI_FORMAT_DESC own, other;
  if (FAILED(MTLQueryDXGIFormat(Device, Format, own)))
    return E_INVALIDARG;
  auto pixel = [](const MTL_DXGI_FORMAT_DESC &desc) { return WMTPixelFormat(ORIGINAL_FORMAT(desc.PixelFormat)); };
  auto color = [&](const MTL_DXGI_FORMAT_DESC &desc) {
    return !(desc.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_VIDEO_PLANAR | MTL_DXGI_FORMAT_EMULATED_RGB32 |
                          MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL)) &&
           desc.PlanarCount <= 1 && !DepthStencilPlanarFlags(pixel(desc));
  };
  const bool own_blocks = own.Flag & MTL_DXGI_FORMAT_BC;
  const bool own_color = color(own);
  const auto family = DXGIFormatType(Format);
  for (auto format : Castable) {
    if (format == Format)
      continue;
    if (FAILED(MTLQueryDXGIFormat(Device, format, other)) || (other.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) ||
        other.PlanarCount > 1 || other.BytesPerTexel != own.BytesPerTexel ||
        ((other.Flag & MTL_DXGI_FORMAT_BC) && !(own.Flag & MTL_DXGI_FORMAT_BC)))
      return FAIL(E_INVALIDARG);
    const bool same_family = DXGIFormatType(format) == family;
    if (own_blocks && !same_family)
      continue; // a separate texture holds these views (MakeTwins)
    const bool direct = own_blocks || (own_color && color(other));
    if (!same_family && !direct) {
      WARN("CheckCastableFormats: Metal has no view of format ", Format, " as ", format);
      return FAIL(E_INVALIDARG);
    }
    Layouts |= direct && Forget_sRGB(pixel(other)) != Forget_sRGB(pixel(own));
  }
  return S_OK;
}

// a render target or depth texture needs a format that is one: its own or one of its type group, which a view may cast
// to (D3D12_RESOURCE_FLAGS), or one of its list
static bool
FormatsAllow(MTLD3D12Device *Device, const D3D12_RESOURCE_DESC &Desc, std::span<const DXGI_FORMAT> Castable) {
  for (auto [flag, need] : {std::pair{D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_FORMAT_SUPPORT1_RENDER_TARGET},
                            std::pair{D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL}}) {
    auto has = [&](uint32_t format) {
      D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT(format)};
      return SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
             (support.Support1 & need);
    };
    if (!(Desc.Flags & flag) || has(Desc.Format) || std::any_of(Castable.begin(), Castable.end(), has))
      continue;
    uint32_t type = DXGIFormatType(Desc.Format), member = type;
    while (DXGIFormatType(member) == type && !has(member))
      member++;
    if (DXGIFormatType(member) != type)
      return false;
  }
  return true;
}

// bilinear sampling of smooth 64 KiB slices on M5 Max stayed within 1% at 2 MiB uncompressed, 6% slower at 4 MiB
constexpr uint64_t kUncompressedTextureLimit = 2 << 20;

// the usage of a texture of `Desc` placed by `Alignment`, and Metal's size and alignment of it as it is then made,
// which GetResourceAllocationInfo and CreatePlacedResource both take from here so that they agree
WMTSizeAndAlign
ApplyPlacedTextureUsage(
    MTLD3D12Device *Device, WMTTextureInfo &Info, const D3D12_RESOURCE_DESC &Desc, const MTL_DXGI_FORMAT_DESC &Format,
    std::span<const DXGI_FORMAT> Castable, UINT64 Alignment
) {
  // on Apple8 and earlier, MTLTextureUsageShaderWrite disables lossless compression; limit the uncompressed layout
  // match to placed textures whose format has an sRGB/linear twin or an explicit castable list so ordinary placed
  // render targets (FP16, R11G11B10F, R10G10B10A2, R8/RG8, etc.) keep lossless compression.
  auto pixel = Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(Info.pixel_format)));
  bool has_srgb_twin =
      pixel == WMTPixelFormatRGBA8Unorm || pixel == WMTPixelFormatBGRA8Unorm || pixel == WMTPixelFormatBGRX8Unorm;
  if (!Device->GetMTLDevice().supportsFamily(WMTGPUFamilyApple9) &&
      Info.sample_count == 1 && !(Format.Flag & MTL_DXGI_FORMAT_BC) &&
      !DepthStencilPlanarFlags(pixel) &&
      any_bit_set(Device->format_caps[Info.pixel_format] & FormatCapability::Color) &&
      !(Info.usage & WMTTextureUsageShaderWrite) &&
      (has_srgb_twin || !Castable.empty()))
    Info.usage = WMTTextureUsage(Info.usage | WMTTextureUsagePixelFormatView);

  auto size_and_align = Device->GetMTLDevice().heapTextureSizeAndAlign(Info);
  // compression metadata can push 64 KiB of texels into a second 64 KiB slot. count the room to
  // reach Metal's alignment as AllocationInfo does, even when the caller asks for just 4 KiB
  if (!SmallPlacementShape(Desc) || (Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR))
    return size_and_align;
  auto placed = [Alignment](WMTSizeAndAlign size) {
    return align(size.size + (size.align > Alignment ? size.align - Alignment : 0), Alignment);
  };
  auto compressed = placed(size_and_align);
  if (compressed <= Alignment)
    return size_and_align;
  // the top level of one slice decides eligibility. all slices together give a lower bound
  // on the uncompressed size, so skip a second Metal query if it cannot save a slot
  auto slice = SmallResourceEstimate(Desc, Format);
  if (slice > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
    return size_and_align;
  auto minimum = slice * Desc.DepthOrArraySize;
  if (minimum > kUncompressedTextureLimit || align(minimum, Alignment) >= compressed)
    return size_and_align;
  auto uncompressed = Info;
  uncompressed.usage = WMTTextureUsage(Info.usage | WMTTextureUsageUncompressed);
  auto uncompressed_size = Device->GetMTLDevice().heapTextureSizeAndAlign(uncompressed);
  if (uncompressed_size.size > kUncompressedTextureLimit || placed(uncompressed_size) >= compressed)
    return size_and_align;
  Info = uncompressed;
  return uncompressed_size;
}

HRESULT
PopulateWMTTextureInfo(
    MTLD3D12Device *Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc, UINT Plane,
    std::span<const DXGI_FORMAT> Castable
) {
  MTL_DXGI_FORMAT_DESC Format;
  HRESULT hr = MTLQueryDXGIFormat(Device->GetMTLDevice(), Desc.Format, Format);
  if (FAILED(hr))
    return hr;
  bool CastableLayouts;
  if (FAILED(hr = CheckCastableFormats(Device->GetMTLDevice(), Desc.Format, Castable, CastableLayouts)))
    return hr;
  // "A SampleDesc.Count greater than 1 and/ or non-zero Quality are only supported for TEXTURE2D and when either
  // D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET or D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL are set" (D3D12_RESOURCE_DESC)
  if ((Desc.SampleDesc.Count != 1 || Desc.SampleDesc.Quality) &&
      (Desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
       !(Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))))
    return FAIL(E_INVALIDARG);
  if (!FormatsAllow(Device, Desc, Castable))
    return FAIL(E_INVALIDARG);
  // ALLOW_DEPTH_STENCIL "Can't be used with ... D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS" (D3D12_RESOURCE_FLAGS),
  // which keeps the planes of a writable multisample texture color
  if ((Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
    return FAIL(E_INVALIDARG);

  // Direct3D 12's limits of each dimension (D3D12_REQ_*), which are Metal's too: it ends the process past them
  bool volume = Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  UINT texels = volume ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION : D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION,
       slices = volume ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION : D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
  if (!Desc.Width || Desc.Width > texels || !Desc.Height || Desc.Height > texels || !Desc.DepthOrArraySize ||
      Desc.DepthOrArraySize > slices)
    return FAIL(E_INVALIDARG);

  const bool video_planar = Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR;
  if (video_planar) {
    if (Desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        ((Desc.Width | Desc.Height) & 1) || Desc.MipLevels != 1 || Desc.SampleDesc.Count != 1 ||
        Desc.SampleDesc.Quality || Desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
      return FAIL(E_INVALIDARG);
    if (Plane != ~0u && FAILED(MTLQueryDXGIFormat(Device->GetMTLDevice(), Desc.Format, Format, Plane)))
      return FAIL(E_INVALIDARG);
  }
  InfoOut.pixel_format = Format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32
                             ? WMTPixelFormat(ORIGINAL_FORMAT(Format.PixelFormat)) : Format.PixelFormat;
  if ((Format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) &&
      (Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
    return FAIL(E_INVALIDARG);

  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    InfoOut.pixel_format = DepthFormat(InfoOut.pixel_format);
  InfoOut.pixel_format = StoredFormat(InfoOut.pixel_format);

  // a format makes the textures its row names (Microsoft Learn, "Format support for Direct3D Feature Level 12.0
  // hardware": Texture1D, Texture2D, Texture3D)
  D3D12_FEATURE_DATA_FORMAT_SUPPORT support{Desc.Format};
  Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
  if (!(support.Support1 & (Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D   ? D3D12_FORMAT_SUPPORT1_TEXTURE1D
                            : Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ? D3D12_FORMAT_SUPPORT1_TEXTURE2D
                            : Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? D3D12_FORMAT_SUPPORT1_TEXTURE3D
                                                                                    : D3D12_FORMAT_SUPPORT1_NONE)))
    return FAIL(E_INVALIDARG);

  switch (Desc.Dimension) {
  default:
    return FAIL(E_INVALIDARG);
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    DescribePlanes(InfoOut, Device->GetMTLDevice(), Desc.Width, 1, Desc.DepthOrArraySize, 1);
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    if (Desc.SampleDesc.Count != 1 || Desc.SampleDesc.Quality) {
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS quality{Desc.Format, Desc.SampleDesc.Count};
      if (FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &quality, sizeof(quality))) ||
          !quality.NumQualityLevels ||
          (Desc.SampleDesc.Quality >= quality.NumQualityLevels &&
           Desc.SampleDesc.Quality != DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN &&
           Desc.SampleDesc.Quality != DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN))
        return FAIL(E_INVALIDARG);
    }
    DescribePlanes(
        InfoOut, Device->GetMTLDevice(), Desc.Width, Desc.Height, Desc.DepthOrArraySize, Desc.SampleDesc.Count
    );
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
    DescribeVolume(InfoOut, Desc.Width, Desc.Height, Desc.DepthOrArraySize);
    break;
  }

  InfoOut.width /= Format.SubsampleWidth;
  InfoOut.height /= Format.SubsampleHeight;
  InfoOut.mipmap_level_count = 32 - __builtin_clz(InfoOut.width | InfoOut.height | InfoOut.depth);
  if (Desc.MipLevels)
    InfoOut.mipmap_level_count = std::min<uint32_t>(InfoOut.mipmap_level_count, Desc.MipLevels);

  // Metal lays texels out its own way; D3D12's standard swizzle is not one of them
  if (Desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
    return FAIL(E_INVALIDARG);

  WMTTextureUsage Usage = ORIGINAL_FORMAT(InfoOut.pixel_format) == WMTPixelFormatDepth32Float_Stencil8
                              ? WMTTextureUsagePixelFormatView : WMTTextureUsageUnknown;
  // a shader can write either view of a declared format list, or the first view can follow a recorded upload.
  // both must address the same storage. each NV12 plane also takes UNORM and UINT views.
  // the format list supplies the cast targets when present (VulkanOn12, Format List Casting).
  if (Castable.empty() && !DepthStencilPlanarFlags(WMTPixelFormat(ORIGINAL_FORMAT(InfoOut.pixel_format)))) {
    const auto casts = CastsAcrossLayouts(Desc.Format);
    CastableLayouts = (Format.Flag & MTL_DXGI_FORMAT_TYPELESS)
                          ? casts != FormatCasts::None
                          : casts == FormatCasts::FullyTyped && Device->fully_typed_casts;
  }
  if ((Format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) || CastableLayouts || video_planar)
    Usage |= WMTTextureUsagePixelFormatView;
  if (Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
    Usage |= WMTTextureUsageRenderTarget;
  if ((Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && Desc.SampleDesc.Count > 1) {
    // Metal has no shader writes to a multisample texture: its planes take them (MTLD3D12Texture::MakePlanes), and it
    // draws them in and is read into them through views of the format that holds its bits
    auto pixel = WMTPixelFormat(ORIGINAL_FORMAT(InfoOut.pixel_format));
    Usage |= WMTTextureUsageRenderTarget | WMTTextureUsageShaderRead;
    if (MTLGetTexelBitsFormat(pixel) != pixel)
      Usage |= WMTTextureUsagePixelFormatView;
  } else if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
    Usage |= UnorderedAccessUsage(Device->format_caps, Desc.Format, InfoOut.pixel_format);
  }
  // a resolve reads its source's samples in a shader, whatever the resource allows the application's; and so does the
  // depth bounds test of a GPU without one its depth (d3d12_command_list.cpp, DepthBoundsSamples)
  if (!(Desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || InfoOut.sample_count > 1 ||
      ((Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && Device->depth_bounds_mode == DepthBoundsMode::Shader))
    Usage |= WMTTextureUsageShaderRead;
  // and renders its destination, which D3D12 lets be any single-sampled texture of a format that resolves
  if (InfoOut.type == WMTTextureType2D || InfoOut.type == WMTTextureType2DArray)
    if (any_bit_set(Device->format_caps[InfoOut.pixel_format] & FormatCapability::Color))
      Usage |= WMTTextureUsageRenderTarget;
  // and a kernel decodes sampler feedback into any single-sampled 2D texture of the transcode format, whatever its
  // flags (Sampler Feedback, "General semantics" of transcoding)
  if (Desc.Format == DXGI_FORMAT_R8_UINT && (InfoOut.type == WMTTextureType2D || InfoOut.type == WMTTextureType2DArray))
    Usage |= WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
  // a compressed texture's unordered access and render target views are of its blocks (MTLD3D12Texture::MakeTwins)
  if (Format.Flag & MTL_DXGI_FORMAT_BC)
    Usage = WMTTextureUsage(Usage & ~(WMTTextureUsageShaderWrite | WMTTextureUsageRenderTarget | WMTTextureUsageShaderAtomic));
  InfoOut.usage = Usage;

  // TODO: decide storage mode
  InfoOut.options = WMTResourceHazardTrackingModeUntracked;

  if (Desc.Alignment) {
    if (Desc.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
        Desc.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
        (Desc.SampleDesc.Count == 1 || Desc.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT))
      return FAIL(E_INVALIDARG);

    if (Desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
      // a refusal here is D3D12's answer to an application that asks for 4KB first and then for the default, as
      // Microsoft's D3D12SmallResources sample and D3D12MA do, not a failure, so it is not logged as one
      if (!SmallPlacementShape(Desc))
        return E_INVALIDARG;

      // "applications can create smaller aligned resources when the estimated size of the most-detailed mip level is a
      // total of the larger alignment restriction or less. The runtime will use an architecture-independent mechanism
      // of size-estimation" (D3D12_RESOURCE_DESC, Alignment): D3D12's estimate (SmallResourceEstimate), not Metal's
      // size, which may be larger (Starfield's 320x180 R8_TYPELESS, dttdrv/mullion#32). one plane of a planar format,
      // asked for by itself, was decided with its texture
      if (Plane != ~0u)
        return S_OK;
      if (!video_planar) {
        if (SmallResourceEstimate(Desc, Format) > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
          return E_INVALIDARG;
        return S_OK;
      }
      // a planar format's estimate is Metal's size of its planes
      WMTTextureInfo info_one_slice = InfoOut;
      info_one_slice.mipmap_level_count = 1;
      info_one_slice.array_length = 1;
      auto size_and_align = Device->GetMTLDevice().heapTextureSizeAndAlign(info_one_slice);
      auto chroma = ChromaInfo(Device->GetMTLDevice(), Desc.Format, info_one_slice);
      auto chroma_size = Device->GetMTLDevice().heapTextureSizeAndAlign(chroma);
      if (align(size_and_align.size, chroma_size.align) + chroma_size.size > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        return E_INVALIDARG;
    }
  }

  return S_OK;
};

WMTPixelFormat
EncodeComponentMapping(UINT Shader4ComponentMapping, WMTPixelFormat Format) {

#define DX2MTL_SWIZZLE(x) ((x) + 2) % 6

  auto MappingR = DX2MTL_SWIZZLE(Shader4ComponentMapping & 0x7);
  auto MappingG = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 3) & 0x7);
  auto MappingB = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 6) & 0x7);
  auto MappingA = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 9) & 0x7);
  auto DecodedR = GET_SWIZZLE_RED(Format);
  auto DecodedG = GET_SWIZZLE_GREEN(Format);
  auto DecodedB = GET_SWIZZLE_BLUE(Format);
  auto DecodedA = GET_SWIZZLE_ALPHA(Format);
  uint32_t Map[6] = {0, 1, DecodedR, DecodedG, DecodedB, DecodedA};
  return WMTPixelFormat(ENCODE_FORMAT_SWIZZLE(Format, Map[MappingR], Map[MappingG], Map[MappingB], Map[MappingA]));
}

// whether `count` slices from slice `first` lie in the `length` a resource has: a render target or depth stencil view
// that runs past the end is refused, as Metal makes no view and no render pass of slices that are not there
static bool
WithinSlices(UINT first, UINT count, UINT length) {
  return first < length && count <= length - first;
}

// the Direct3D 11 description of a Direct3D 12 texture, which is what a share records, so that Direct3D 11 opens a
// texture Direct3D 12 shared ("You can share a resource between Direct3D 11 and Direct3D 12", ID3D12Device::
// CreateSharedHandle)
static D3D11_TEXTURE2D_DESC1
SharedDesc11(const D3D12_RESOURCE_DESC &desc) {
  D3D11_TEXTURE2D_DESC1 out{};
  out.Width = UINT(desc.Width);
  out.Height = desc.Height;
  out.MipLevels = desc.MipLevels;
  out.ArraySize = desc.DepthOrArraySize;
  out.Format = desc.Format;
  out.SampleDesc = desc.SampleDesc;
  out.Usage = D3D11_USAGE_DEFAULT;
  out.BindFlags = BindFlagsOf(desc.Flags);
  out.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  return out;
}

// the Direct3D 12 description of a shared 2D texture, from the Direct3D 11 one its share records
static D3D12_RESOURCE_DESC
SharedDesc12(const D3D11_TEXTURE2D_DESC1 &desc) {
  D3D12_RESOURCE_DESC out{};
  out.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  out.Width = desc.Width;
  out.Height = desc.Height;
  out.DepthOrArraySize = UINT16(desc.ArraySize);
  out.MipLevels = UINT16(desc.MipLevels);
  out.Format = desc.Format;
  out.SampleDesc = desc.SampleDesc;
  out.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  out.Flags = ResourceFlagsOf(desc.BindFlags);
  return out;
}

// only a reserved, cross-family block cast needs a second set of tile mappings.
struct D3D12BlockViews::Sparse {
  struct Page {
    WMT::Heap heap{};
    uint32_t offset = 0;
  };
  struct Tile {
    WMTSparseTextureMapping at;
    UINT first, count; // backing tiles of the original, in D3D12 order
    Page page{};
    bool tail = false;
  };
  struct View {
    WMT::Texture texture;
    std::optional<UINT> blocks; // a block grid views a single mip
    WMTSize shape;
    std::vector<Tile> tiles;
  };
  MTLD3D12Device *device;
  UINT packed;
  std::vector<View> views;
  std::vector<std::vector<std::pair<uint32_t, uint32_t>>> dependents;
  std::vector<WMT::Reference<WMT::Heap>> heaps;
  std::vector<Page> available;
  uint32_t capacity = 0, taken = 0;
  mullion::mutex mutex;

  Sparse(MTLD3D12Device *device, const Tiling &tiling)
      : device(device), packed(tiling.packed.NumStandardMips), dependents(tiling.total) {}

  ~Sparse() {
    for (auto &heap : heaps)
      device->UnregisterTileHeap(heap);
  }

  Page
  Take() {
    if (!available.empty()) {
      auto page = available.back();
      available.pop_back();
      return page;
    }
    if (taken == capacity) {
      // start at one tile for streamed textures, then grow up to 64 MiB per allocation.
      const auto count = std::clamp<uint32_t>(capacity * 2, 1, 1024);
      WMTHeapInfo info{};
      info.type = WMTHeapTypePlacement;
      info.sparse_page_size = device->GetSparsePageSize();
      info.size = uint64_t(count) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
      if (!memory::Admit(device->GetMTLDevice(), [&] { return uint64_t(info.size); }))
        return {};
      auto heap = device->GetMTLDevice().newHeap(info);
      if (!heap)
        return {};
      heaps.push_back(std::move(heap));
      if (!device->RegisterTileHeap(heaps.back())) {
        heaps.pop_back();
        return {};
      }
      capacity = count;
      taken = 0;
    }
    return {heaps.back(), taken++};
  }
};

D3D12BlockViews::D3D12BlockViews(bool writable, MTL_DXGI_FORMAT_DESC source) : writable(writable), source(source) {}
D3D12BlockViews::~D3D12BlockViews() = default;

// changing the backing of a tile replaces the cast views' contents. a subsequent UAV barrier copies them
// back to the original, including blocks the shader did not touch.
MTLD3D12Resource::TileMirror
MTLD3D12Resource::MirrorTiles(std::span<const uint32_t> changed) {
  if (changed.empty() || !block_views_ || !block_views_->sparse)
    return {};
  auto &sparse = *block_views_->sparse;
  auto desc = GetDesc();
  struct Update {
    WMT::Texture texture;
    WMT::Object heap;
    std::vector<WMTSparseTextureMapping> operations;
    bool onto_itself = false; // the tile of `operations` copied onto itself
  };
  std::vector<Update> updates;
  TileMirror mirror;
  std::lock_guard lock(sparse.mutex);
  std::vector<std::pair<uint32_t, uint32_t>> touched;
  for (auto tile : changed)
    touched.insert(touched.end(), sparse.dependents[tile].begin(), sparse.dependents[tile].end());
  std::ranges::sort(touched);
  touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
  WMT::Texture own = texture->current()->texture();
  // a packed level may span multiple mapped pages but needs only one refresh.
  std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> whole;
  auto refresh = [&](const D3D12BlockViews::Sparse::View &twin, uint32_t level, uint32_t slice, WMTOrigin origin, WMTSize size) {
    const UINT mip = twin.blocks.value_or(level);
    const uint32_t width = std::max<uint32_t>(uint32_t(desc.Width >> mip), 1),
                   height = std::max<uint32_t>(desc.Height >> mip, 1), unit = twin.blocks ? 1 : 4;
    const uint32_t level_width = twin.blocks ? (width + 3) / 4 : width,
                   level_height = twin.blocks ? (height + 3) / 4 : height;
    if (!size.width) {
      auto key = std::tuple{uint32_t(&twin - sparse.views.data()), level, slice};
      if (std::ranges::count(whole, key))
        return;
      whole.push_back(key);
      size = {level_width, level_height, 1};
    }
    if (origin.x >= level_width || origin.y >= level_height)
      return;
    size.width = std::min(size.width, level_width - origin.x);
    size.height = std::min(size.height, level_height - origin.y);
    // the texture's texels: 4 to a block, to the edge of a level that ends within a block
    const uint32_t scale = twin.blocks ? 4 : 1, x = origin.x * scale, y = origin.y * scale;
    TileRefresh copy{own, twin.texture, mip, level, slice};
    copy.from_origin = {x, y, 0};
    copy.from_size = {
        std::min<uint64_t>(size.width * scale, width - x), std::min<uint64_t>(size.height * scale, height - y), 1
    };
    copy.to_origin = origin;
    copy.to_size = size;
    copy.bytes_per_row = (size.width + unit - 1) / unit * block_views_->source.BytesPerTexel;
    copy.rows = (size.height + unit - 1) / unit;
    copy.to_block_height = unit;
    mirror.refresh.push_back(copy);
  };
  for (size_t n = 0; n < touched.size();) {
    const uint32_t t = touched[n].first;
    auto &twin = sparse.views[t];
    WMT::Texture handle = twin.texture;
    bool unmapped = false;
    for (; n < touched.size() && touched[n].first == t; n++) {
      auto &tile = twin.tiles[touched[n].second];
      bool want = false;
      for (UINT i = tile.first; i < tile.first + tile.count && !want; i++)
        want = mapped_tiles[i];
      if (want != bool(tile.page.heap)) {
        auto op = tile.at;
        WMT::Object heap{};
        if (want) {
          tile.page = sparse.Take();
          if (!tile.page.heap) {
            sparse.device->LoseDevice(E_OUTOFMEMORY);
            return {};
          }
          op.mode = WMTSparseMappingModeMap;
          op.heap_tile = tile.page.offset;
          heap = tile.page.heap;
        } else {
          sparse.available.push_back(std::exchange(tile.page, {}));
          op.mode = WMTSparseMappingModeUnmap;
          unmapped = true;
        }
        if (updates.empty() || updates.back().onto_itself || updates.back().texture.handle != handle.handle ||
            updates.back().heap.handle != heap.handle)
          updates.push_back({handle, heap});
        updates.back().operations.push_back(op);
      }
      if (!want)
        continue;
      if (tile.tail && twin.blocks)
        refresh(twin, 0, tile.at.slice, {}, {});
      else if (tile.tail)
        for (UINT level = sparse.packed; level < desc.MipLevels; level++)
          refresh(twin, level, tile.at.slice, {}, {});
      else
        refresh(
            twin, tile.at.level, tile.at.slice,
            {tile.at.origin.x * twin.shape.width, tile.at.origin.y * twin.shape.height, 0},
            {twin.shape.width, twin.shape.height, 1}
        );
    }
    if (!unmapped)
      continue;
    auto bound = std::ranges::find_if(twin.tiles, [](auto &tile) { return bool(tile.page.heap); });
    if (bound != twin.tiles.end()) {
      updates.push_back({handle, {}, {bound->at}, true});
      continue;
    }
    auto at = twin.tiles[0].at;
    at.mode = WMTSparseMappingModeMap;
    auto spare = sparse.device->SpareTile();
    if (!spare) {
      sparse.device->LoseDevice(E_OUTOFMEMORY);
      return {};
    }
    updates.push_back({handle, spare, {at}});
    at.mode = WMTSparseMappingModeUnmap;
    updates.push_back({handle, {}, {at}});
  }
  if (updates.empty())
    return mirror;
  mirror.map = [updates = std::move(updates)](WMT::MTL4CommandQueue queue) {
    for (auto &update : updates) {
      if (!update.onto_itself) {
        queue.updateMappings(update.texture, true, update.heap, update.operations);
        continue;
      }
      auto &at = update.operations[0];
      queue.copyMappings(
          update.texture, update.texture, true,
          std::array{WMTSparseTextureMappingCopy{at.origin, at.size, at.level, at.slice, at.origin, at.level, at.slice}}
      );
    }
  };
  return mirror;
}

class MTLD3D12Texture : public MTLD3D12Pageable<MTLD3D12Resource> {
  D3D12_RESOURCE_DESC desc_;
  // the formats its views may be cast to beside its family's (CheckCastableFormats)
  std::vector<DXGI_FORMAT> castable_;
  // a view of the format is one of the texture: one of its family or of its format list
  bool
  Views(DXGI_FORMAT Format) const {
    return DXGIFormatType(Format) == DXGIFormatType(desc_.Format) || std::ranges::count(castable_, Format);
  }
  D3D12_HEAP_PROPERTIES heap_props_;
  D3D12_HEAP_FLAGS heap_flags_;
  bool reserved_ = false; // its tiles are mapped to heaps (UpdateTileMappings)
  // a reserved texture with all its memory (dense_tiles): the tail its sparse texture would have, first mip and bytes
  std::pair<uint64_t, uint64_t> dense_tail_{};
  // ("A placed resource object holds a reference on the heap it is created on", ID3D12Device::CreateHeap)
  Com<MTLD3D12Heap, false> heap_;
  bool initialized_ = false;
  uint64_t target_clear_ = 0;

  // a committed texture on a shared heap, or one opened from a share
  Rc<TextureShare> share_;

public:
  MTLD3D12Texture(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12Resource>(pDevice) {}

  HRESULT STDMETHODCALLTYPE
  SetName(const WCHAR *name) override {
    HRESULT hr = MTLD3D12Pageable<MTLD3D12Resource>::SetName(name);
    if (texture && texture->current())
      LabelForCapture(texture->current()->texture().handle, name);
    return hr;
  }

  HRESULT
  Initialize(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, MTLD3D12Heap *pHeap, UINT64 HeapOffset, bool Reserved = false,
      const MullionMetalResource *pTexture = nullptr, std::span<const DXGI_FORMAT> Castable = {}, bool AllowPool = false
  ) try {
    // TODO: validate and normalize
    desc_ = *pDesc;
    castable_.assign(Castable.begin(), Castable.end());
    reserved_ = Reserved;
    heap_props_ = *pHeapProps;
    heap_flags_ = HeapFlags;
    heap_ = pHeap;

    switch (InitialState) {
    case D3D12_RESOURCE_STATE_RENDER_TARGET: {
      if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        break;
      return FAIL(E_INVALIDARG);
    }
    default:
      break;
    }

    WMTTextureInfo texture_info{};
    const bool private_committed =
        !pHeap && !Reserved && !pTexture && !IsCpuVisibleHeap(&heap_props_) && !(HeapFlags & D3D12_HEAP_FLAG_SHARED) &&
        !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
    HRESULT hr = PopulateWMTTextureInfo(device_, texture_info, desc_, ~0u, castable_);
    if (FAILED(hr))
      return hr;

    if (!desc_.MipLevels)
      desc_.MipLevels = texture_info.mipmap_level_count;

    if (Reserved) {
      if (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
          desc_.Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ||
          (DepthStencilPlanarFlags(texture_info.pixel_format) & DepthStencilPlanarFlags(WMTPixelFormatStencil8)))
        return FAIL(E_INVALIDARG);
      // a tiled resource's format has D3D12_FORMAT_SUPPORT2_TILED, the bit CheckFeatureSupport reports where Metal
      // gives the format sparse tiles
      uint32_t support1, support2;
      if (FAILED(MTLQueryDXGIFormatSupport(
              device_->GetMTLDevice(), desc_.Format, device_->format_caps, support1, support2
          )) ||
          !(support2 & D3D11_FORMAT_SUPPORT2_TILED)) {
        ERR("D3D12Texture: format ", desc_.Format, " is not tiled");
        return FAIL(E_INVALIDARG);
      }
    }

    if (!desc_.Alignment) {
      desc_.Alignment = desc_.SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                                   : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    }

    MTL_DXGI_FORMAT_DESC format;
    MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, format);
    UINT planes = format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR ? format.PlanarCount : 1;
    // a committed 2D texture on a shared heap is a Metal shared texture, which other devices and processes open
    // (ID3D12Device::CreateSharedHandle); other shared resources are not shared so far
    // only a VR runtime shares textures between processes this way, so only with MULLION_METALVR (env::metalVR)
    const bool shared = !pHeap && !Reserved && !pTexture && (HeapFlags & D3D12_HEAP_FLAG_SHARED) && planes == 1 &&
                        desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && env::metalVR();
    bool clear = false;
    uint64_t offset = HeapOffset;
    for (UINT plane = 0; plane < planes; plane++) {
      if (plane && FAILED(PopulateWMTTextureInfo(device_, texture_info, desc_, plane, castable_)))
        return FAIL(E_INVALIDARG);
      Flags<TextureAllocationFlag> flags = {};
      // a committed texture the CPU never reaches is private: Metal keeps its contents compressed from the start, where
      // a shared texture is so only once the GPU writes it (a placed texture has its heap's storage mode). below
      // Apple10 a new private compressed texture reads sentinel texels before its first write, not zeros: a committed
      // one that must be zeroed stays shared there, unless uncompressed, lossy or shared across processes (private
      // only)
      WMTTextureInfo private_info = texture_info;
      private_info.options = WMTResourceStorageModePrivate;
      const bool zeroed_compressed_private =
          !pHeap && !pTexture && !(HeapFlags & (D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_SHARED)) &&
          !(texture_info.usage & WMTTextureUsagePixelFormatView) &&
          !memory::Lossy(device_->GetMTLDevice(), private_info) &&
          !device_->GetMTLDevice().supportsFamily(WMTGPUFamilyApple10);
      if ((!pHeap && !pTexture && !IsCpuVisibleHeap(pHeapProps) && !zeroed_compressed_private) ||
          (pHeap && pHeap->private_storage))
        flags.set(TextureAllocationFlag::CpuInvisible);
      if (shared)
        flags.set(TextureAllocationFlag::Shared);
      if (Reserved) {
        if (planes > 1)
          return FAIL(E_INVALIDARG);
        texture_info.placement_sparse_page_size = device_->GetSparsePageSize();
        flags.set(TextureAllocationFlag::CpuInvisible);
        // where Metal would lose what the tail holds, the texture is an ordinary one, whose tiles the application maps
        // all the same (GetResourceTiling gives the sparse texture's): CONTROL Resonant's window interiors
        if (!device_->SparseTailHolds(texture_info, desc_.Format, dense_tail_)) {
          texture_info.placement_sparse_page_size = WMTSparsePageSize(0);
          dense_tiles = true;
        }
      }
      WMTSizeAndAlign size_and_align{};
      if (pHeap) {
        size_and_align = ApplyPlacedTextureUsage(device_, texture_info, desc_, format, castable_, desc_.Alignment);
        // Metal's alignment may be more than the one the texture was placed by (4KB): its allocation has the room
        // (GetResourceAllocationInfo)
        offset = align(offset, size_and_align.align);
        if (offset > pHeap->GetDesc().SizeInBytes || size_and_align.size > pHeap->GetDesc().SizeInBytes - offset)
          return FAIL(E_INVALIDARG);
      }
      if (pTexture) {
        if (planes != 1)
          return E_INVALIDARG;
        texture_info = pTexture->texture_info;
      }
      Rc<Texture> storage = new Texture(texture_info, device_->GetMTLDevice(), CommandModel::Explicit);
      WMT::Texture adopted;
      adopted.handle = pTexture ? pTexture->texture : NULL_OBJECT_HANDLE;
      // a small texture's memory is the kernel's to wire quickly, and Metal suballocates it where the device's count
      // shows nothing: only textures of 256 KiB and more are pooled. committed RTs and DSVs without CREATE_NOT_ZEROED
      // are pooled too, with their contents restored before submission
      const bool target = (texture_info.usage & WMTTextureUsageRenderTarget) &&
                          (desc_.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
      bool pooled = AllowPool && !pTexture && planes == 1 &&
                          flags.test(TextureAllocationFlag::CpuInvisible) && !(HeapFlags & D3D12_HEAP_FLAG_SHARED) &&
                          ((HeapFlags & D3D12_HEAP_FLAG_CREATE_NOT_ZEROED) || target) &&
                          !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
      pooled = pooled && device_->GetMTLDevice().heapTextureSizeAndAlign(texture_info).size >= memory::kPoolMinBytes;
      Rc<TextureAllocation> reused = pooled ? device_->texture_pool->take(texture_info) : nullptr;
      // a pooled allocation is in the residency set still
      const bool resident = bool(reused);
      if (reused) {
        reused->rebind(*storage);
        storage->rename(std::move(reused));
      } else
        storage->rename(pTexture ? storage->wrap(WMT::Reference<WMT::Texture>(adopted), texture_info, pTexture->flags)
                        : pHeap ? storage->allocate(flags, pHeap->heap, offset) : storage->allocate(flags));
      if (!storage->current()->texture())
        return FAIL(E_OUTOFMEMORY);
      if (pooled && !resident)
        TexturePool::describe(*storage->current(), texture_info);
      storage->current()->keep();
      DescribeSamples(*storage, desc_.SampleDesc);
      if (pHeap || Reserved)
        storage->storage = Texture::Storage::Aliasable;
      else if (
          private_committed && desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && planes == 1 &&
          desc_.DepthOrArraySize == 1 && desc_.MipLevels == 1 &&
          !(HeapFlags & (D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_ALLOW_DISPLAY))
      ) {
        constexpr auto color = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (desc_.Flags == color)
          storage->storage =
              desc_.SampleDesc.Count == 1 ? Texture::Storage::PrivateColor : Texture::Storage::PrivateMSColor;
        else if (desc_.SampleDesc.Count == 1 && desc_.Flags == (color | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
          storage->storage = Texture::Storage::PrivateColorUAV;
      }
      if (plane)
        texture->chroma = std::move(storage);
      else
        texture = std::move(storage);
      if (resident) {
        LabelForCapture(texture->current()->texture().handle, L"");
        clear = !(HeapFlags & D3D12_HEAP_FLAG_CREATE_NOT_ZEROED);
      }
      offset += size_and_align.size;
    }

    if ((desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && desc_.SampleDesc.Count > 1) {
      // D3D12 refuses unordered access to a multisample texture where shaders cannot write one (D3D12_RESOURCE_FLAGS)
      if (!WriteableMSAATextures(device_->GetMTLDevice()))
        return FAIL(E_INVALIDARG);
      if (FAILED(hr = MakePlanes()))
        return hr;
    }
    if ((format.Flag & MTL_DXGI_FORMAT_BC) && FAILED(hr = MakeTwins(pTexture, format)))
      return hr;
    // "Access ... Currently the only value this parameter accepts is GENERIC_ALL" (ID3D12Device::CreateSharedHandle):
    // a share Direct3D 12 made is open for reading and writing to a Direct3D 11 that opens it by name
    if (shared && !(share_ = TextureShare::create(*texture, SharedDesc11(desc_), GENERIC_ALL)))
      return FAIL(E_FAIL);
    // a queue may capture the texture as soon as the clear is visible
    if (clear && !(target_clear_ = device_->QueueTargetClear(texture.ptr())))
      return E_OUTOFMEMORY;
    initialized_ = true;
    return S_OK;
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }

  // an upload may be recorded before the first cross-family view. its destinations must already exist.
  HRESULT
  MakeTwins(const MullionMetalResource *pTexture, const MTL_DXGI_FORMAT_DESC &own) {
    auto device = device_->GetMTLDevice();
    MTL_DXGI_FORMAT_DESC other;
    std::vector<DXGI_FORMAT> uncompressed, families;
    for (auto format : castable_) {
      if (DXGIFormatType(format) == DXGIFormatType(desc_.Format) ||
          FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), format, other)))
        continue;
      if (!(other.Flag & MTL_DXGI_FORMAT_BC))
        uncompressed.push_back(format);
      else if (std::ranges::none_of(families, [&](auto f) { return DXGIFormatType(f) == DXGIFormatType(format); }))
        families.push_back(format);
    }
    const auto writes = desc_.Flags & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (writes && uncompressed.empty()) {
      ERR("D3D12Texture: a compressed texture is written through no format of its list");
      return FAIL(E_INVALIDARG);
    }
    if (uncompressed.empty() && families.empty())
      return S_OK;
    if (dense_tiles || pTexture || desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || IsCpuVisibleHeap(&heap_props_) ||
        (heap_ && !heap_->private_storage) ||
        (writes && (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))) {
      ERR("D3D12Texture: unsupported compressed texture cast");
      return FAIL(E_INVALIDARG);
    }
    auto views = std::make_unique<D3D12BlockViews>(writes != 0, own);
    using MirroredTile = D3D12BlockViews::Sparse::Tile;
    auto tile_shape = [&](const WMTTextureInfo &info) {
      return device_->GetMTLDevice().sparseTileSize(
          info.type, info.pixel_format, info.sample_count, device_->GetSparsePageSize()
      );
    };
    std::optional<Tiling> tiling;
    WMTSize own_tile{};
    std::pair<uint64_t, uint64_t> own_tail{};
    if (reserved_) {
      tiling.emplace(this);
      views->sparse = std::make_unique<D3D12BlockViews::Sparse>(device_, *tiling);
      own_tile = tile_shape(texture->info());
      own_tail = texture->current()->texture().sparseTail();
    }
    auto make = [&](const D3D12_RESOURCE_DESC &desc, std::span<const DXGI_FORMAT> castable, std::optional<UINT> mip,
                    auto &&mirror) -> Rc<Texture> {
      WMTTextureInfo info{};
      if (FAILED(PopulateWMTTextureInfo(device_, info, desc, ~0u, castable)))
        return nullptr;
      std::vector<MirroredTile> tiles;
      WMTSize shape{};
      if (tiling) {
        info.placement_sparse_page_size = device_->GetSparsePageSize();
        shape = tile_shape(info);
        std::pair<uint64_t, uint64_t> tail;
        if (!shape.width || !shape.height || !shape.depth || !device_->SparseTailHolds(info, desc.Format, tail))
          return nullptr;
        tiles = mirror(shape, tail);
        if (tiles.empty())
          return nullptr;
      } else if (!memory::Admit(device, [&] { return device.heapTextureSizeAndAlign(info).size; }))
        return nullptr;
      Rc<Texture> twin = new Texture(info, device, CommandModel::Explicit);
      Flags<TextureAllocationFlag> flags;
      flags.set(TextureAllocationFlag::CpuInvisible);
      twin->rename(twin->allocate(flags));
      if (!twin->current()->texture())
        return nullptr;
      twin->current()->keep();
      if (auto &sparse = views->sparse) {
        for (uint32_t k = 0; k < tiles.size(); k++)
          for (UINT i = tiles[k].first; i < tiles[k].first + tiles[k].count; i++)
            sparse->dependents[i].emplace_back(uint32_t(sparse->views.size()), k);
        sparse->views.push_back({twin->current()->texture(), mip, shape, std::move(tiles)});
      }
      return twin;
    };
    if (!uncompressed.empty()) {
      auto format = views->source.BytesPerTexel == 8 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32G32B32A32_UINT;
      if (FAILED(MTLQueryDXGIFormat(device, format, views->block)))
        return FAIL(E_INVALIDARG);
      views->blocks.reserve(desc_.MipLevels);
      for (UINT mip = 0; mip < desc_.MipLevels; mip++) {
        auto desc = desc_;
        desc.Format = format;
        desc.Width = (std::max<UINT64>(desc_.Width >> mip, 1) + 3) / 4;
        desc.Height = (std::max<UINT>(desc_.Height >> mip, 1) + 3) / 4;
        desc.MipLevels = 1;
        desc.Flags = writes;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Alignment = 0;
        // standard tiles map one for one. a packed mip shares the tail of its array slice.
        auto blocks = [&](WMTSize shape, std::pair<uint64_t, uint64_t> tail) {
          std::vector<MirroredTile> tiles;
          const bool packed = mip >= tiling->packed.NumStandardMips;
          const bool same = !packed && tail.first && shape.width * 4 == own_tile.width &&
                            shape.height * 4 == own_tile.height && shape.depth == 1;
          const UINT width = UINT((desc.Width + shape.width - 1) / shape.width),
                     height = UINT((desc.Height + shape.height - 1) / shape.height),
                     tail_tiles = UINT(
                         (tail.second + D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES - 1) /
                         D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES
                     );
          for (UINT slice = 0; slice < desc_.DepthOrArraySize; slice++) {
            auto &sub = tiling->subresources[slice * desc_.MipLevels + mip];
            UINT first = packed ? tiling->packed.StartTileIndexInOverallResource + slice * tiling->packed_per_slice
                                : sub.StartTileIndexInOverallResource;
            UINT count = packed ? tiling->packed_per_slice : sub.WidthInTiles * sub.HeightInTiles;
            if (!same && !packed && count > 1)
              return std::vector<MirroredTile>{};
            if (!tail.first)
              for (UINT x = 0; x < tail_tiles; x++)
                tiles.push_back({{0, {x, 0, 0}, {1, 1, 1}, 0, slice}, first, count, {}, true});
            else
              for (UINT y = 0; y < height; y++)
                for (UINT x = 0; x < width; x++)
                  tiles.push_back(
                      {{0, {x, y, 0}, {1, 1, 1}, 0, slice}, same ? first + y * width + x : first, same ? 1 : count}
                  );
          }
          return tiles;
        };
        auto block = make(desc, uncompressed, mip, blocks);
        if (!block)
          return FAIL(E_OUTOFMEMORY);
        views->blocks.push_back(std::move(block));
      }
    }
    views->twins.reserve(families.size());
    for (auto format : families) {
      auto desc = desc_;
      desc.Format = format;
      desc.Flags = D3D12_RESOURCE_FLAG_NONE;
      desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
      desc.Alignment = 0;
      auto family = DXGIFormatType(format);
      MTL_DXGI_FORMAT_DESC metal{};
      if (FAILED(MTLQueryDXGIFormat(device, format, metal)))
        return FAIL(E_INVALIDARG);
      std::vector<DXGI_FORMAT> casts;
      std::ranges::copy_if(castable_, std::back_inserter(casts), [&](auto f) { return DXGIFormatType(f) == family; });
      // a twin of another compressed format, tiled as the texture is, has its tiles
      auto same = [&](WMTSize shape, std::pair<uint64_t, uint64_t> tail) {
        std::vector<MirroredTile> tiles;
        if (shape.width == own_tile.width && shape.height == own_tile.height && shape.depth == own_tile.depth &&
            tail == own_tail)
          for (UINT tile = 0; tile < tiling->total; tile++) {
            auto at = tiling->place(tile);
            tiles.push_back({at, tile, 1, {}, at.level >= tiling->packed.NumStandardMips});
          }
        return tiles;
      };
      auto twin = make(desc, casts, std::nullopt, same);
      if (!twin)
        return FAIL(E_OUTOFMEMORY);
      views->twins.push_back({family, metal, std::move(twin)});
    }
    block_views_ = std::move(views);
    return S_OK;
  }

  const std::vector<Rc<Texture>> *
  SelectBlockView(Texture *&texture, DXGI_FORMAT format) const {
    auto views = BlockViews();
    if (!views)
      return nullptr;
    auto family = DXGIFormatType(format);
    if (family == DXGIFormatType(desc_.Format))
      return nullptr;
    for (auto &twin : views->twins)
      if (twin.family == family) {
        texture = twin.texture.ptr();
        return nullptr;
      }
    return &views->blocks;
  }

  // a view of `desc` of the texture, or of its blocks, which `texture` then becomes: an uncompressed view of a
  // compressed texture has one mip and one slice (VulkanOn12, Format List Casting)
  HRESULT
  MakeView(Texture *&texture, TextureViewKey &View, TextureViewDescriptor &desc, const std::vector<Rc<Texture>> *blocks) const {
    if (blocks) {
      if (desc.miplevelCount != 1 || desc.arraySize != 1 || desc.firstMiplevel >= blocks->size())
        return FAIL(E_INVALIDARG);
      texture = (*blocks)[desc.firstMiplevel].ptr();
      desc.firstMiplevel = 0;
    }
    View = texture->createView(desc);
    return S_OK;
  }

  // a multisample texture shaders write has planes, a 2D array of a layer per slice and sample, which its unordered
  // access and shader resource views are of: Metal has no shader writes to a multisample texture. they hold its
  // contents except while it is a render target (MTLD3D12CommandList::SyncPlanes), outside any heap it is placed on
  HRESULT
  MakePlanes() {
    auto desc = desc_;
    UINT layers = desc_.DepthOrArraySize * desc_.SampleDesc.Count;
    desc.DepthOrArraySize = layers;
    desc.SampleDesc = {1, 0};
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Alignment = 0;
    WMTTextureInfo info{};
    if (layers > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION || FAILED(PopulateWMTTextureInfo(device_, info, desc, ~0u, castable_))) {
      ERR("D3D12Texture: no planes for ", desc_.DepthOrArraySize, " slices of ", desc_.SampleDesc.Count, " samples");
      return FAIL(E_INVALIDARG);
    }
    // the syncs copy through a view of the format that holds the texel's bits
    if (MTLGetTexelBitsFormat(info.pixel_format) != WMTPixelFormat(ORIGINAL_FORMAT(info.pixel_format)))
      info.usage = WMTTextureUsage(info.usage | WMTTextureUsagePixelFormatView);
    // within the working set, as the texture they are of (CreateCommittedResource)
    if (!memory::Admit(device_->GetMTLDevice(), [&] { return device_->GetMTLDevice().heapTextureSizeAndAlign(info).size; }))
      return FAIL(E_OUTOFMEMORY);
    Rc<Texture> planes = new Texture(info, device_->GetMTLDevice(), CommandModel::Explicit);
    Flags<TextureAllocationFlag> flags;
    flags.set(TextureAllocationFlag::CpuInvisible);
    planes->rename(planes->allocate(flags));
    if (!planes->current()->texture())
      return FAIL(E_OUTOFMEMORY);
    planes->current()->keep();
    planes->plane_count = desc_.SampleDesc.Count;
    planes->centered = texture->centered;
    planes->paired = texture->paired;
    texture->planes = std::move(planes);
    return S_OK;
  }

  // Opens a share another texture made, from Direct3D 12, Direct3D 11 or another process: with `carried`, a handle of it.
  HRESULT
  InitializeShared(const SharedTextureData &data, HANDLE carried) try {
    desc_ = SharedDesc12(data.desc.desc2d);
    // a planar texture D3D11 shares names its chroma plane apart (<name>.uv), which this opens no texture for; D3D12
    // shares none (Initialize), so it opens none
    MTL_DXGI_FORMAT_DESC format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, format)) ||
        (format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR))
      return FAIL(E_INVALIDARG);
    heap_props_ = {D3D12_HEAP_TYPE_DEFAULT};
    heap_flags_ = D3D12_HEAP_FLAG_SHARED;
    WMTTextureInfo texture_info{};
    if (FAILED(PopulateWMTTextureInfo(device_, texture_info, desc_, ~0u, {})))
      return FAIL(E_INVALIDARG);
    if (!desc_.MipLevels)
      desc_.MipLevels = texture_info.mipmap_level_count;
    desc_.Alignment = desc_.SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                                 : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    share_ = TextureShare::join(data, carried);
    Rc<Texture> storage = new Texture(texture_info, device_->GetMTLDevice(), CommandModel::Explicit);
    if (HRESULT hr = share_->import(*storage); FAILED(hr))
      return FAIL(hr);
    storage->current()->keep();
    DescribeSamples(*storage, desc_.SampleDesc);
    texture = std::move(storage);

    initialized_ = true;
    return S_OK;
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }

  HRESULT
  CreateSharedHandle(const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle) override {
    if (!share_)
      return E_NOTIMPL;
    // "Currently the only value this parameter accepts is GENERIC_ALL" (ID3D12Device::CreateSharedHandle, Access)
    if (access != GENERIC_ALL)
      return E_INVALIDARG;
    // "The name is limited to MAX_PATH characters" (ID3D12Device::CreateSharedHandle, Name)
    if (name && wcslen(name) > MAX_PATH)
      return E_INVALIDARG;
    return share_->createHandle(attributes, access, name, handle);
  }

  ~MTLD3D12Texture() {
    if (!texture)
      return;
    auto clear = target_clear_ ? device_->ReleaseTargetClear(target_clear_) : 0;
    auto retire = [device = device_, texture = std::move(texture), views = std::move(block_views_), clear,
                   pooled = initialized_]() mutable {
      if (clear)
        device->RetireTargetClear(clear);
      views.reset();
      if (auto allocation = texture->current(); pooled && allocation->recycle_size)
        device->texture_pool->recycle(allocation);
    };
    // an allocation failure before publication must not allocate a deferred queue entry to clean up
    if (initialized_)
      EndAfterWorkInFlight(device_, std::move(retire));
    else
      retire();
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    return QueryObject<MTLD3D12Pageable, ID3D12Resource, ID3D12Pageable, ID3D12Resource1, ID3D12Resource2>(
        this, "D3D12Texture", riid, ppvObject
    );
  }

  virtual HRESULT STDMETHODCALLTYPE
  Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) {
    if (!IsCpuVisibleHeap(&heap_props_) || (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        desc_.SampleDesc.Count != 1)
      return FAIL(E_INVALIDARG);
    UINT subresource_count = desc_.MipLevels;
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      subresource_count *= desc_.DepthOrArraySize;
    MTL_DXGI_FORMAT_DESC format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, format)) ||
        !std::has_single_bit(format.BytesPerTexel))
      return FAIL(E_INVALIDARG);
    if (format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)
      subresource_count *= format.PlanarCount;
    if (Subresource >= subresource_count)
      return FAIL(E_INVALIDARG);
    if (ppData || (pReadRange && pReadRange->End > pReadRange->Begin) ||
        (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.MipLevels > 1))
      return FAIL(E_INVALIDARG);
    return S_OK;
  };

  virtual void STDMETHODCALLTYPE Unmap(UINT Subresource, const D3D12_RANGE *pWrittenRange) {};

  virtual D3D12_RESOURCE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_RESOURCE_DESC *__ret) {
    *__ret = feedback ? WithoutMipRegion(*feedback) : desc_;
    return __ret;
  };

  virtual D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE
  GetGPUVirtualAddress() {
    return 0;
  };

  // the texels a CPU copy of `box` (null is all) of a subresource moves
  struct CpuRegion {
    Texture *storage;
    WMTOrigin origin;
    WMTSize size; // empty where the box is
    uint32_t level, slice;
  };

  std::optional<CpuRegion>
  LocateCpuRegion(UINT subresource, const D3D12_BOX *box) const {
    if ((desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || desc_.SampleDesc.Count != 1 ||
        (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.MipLevels > 1) || !IsCpuVisibleHeap(&heap_props_))
      return std::nullopt;
    CpuRegion region;
    uint32_t plane;
    DecomposeSubresource(desc_, subresource, &region.level, &region.slice, &plane);
    MTL_DXGI_FORMAT_DESC format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, format)) ||
        !std::has_single_bit(format.BytesPerTexel) || plane >= format.PlanarCount ||
        (plane && !(format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)))
      return std::nullopt;
    region.storage = texture->plane(plane);
    const UINT width = std::max(1u, region.storage->width() >> region.level),
               height = std::max(1u, region.storage->height() >> region.level);
    // D3D11.3 19.5.1 defines BC regions in full 4-texel blocks, including the physical extent of small mips.
    const UINT block = format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
    D3D12_BOX whole = GetResourceExtent(desc_, region.level);
    whole.right = align(width, block);
    whole.bottom = align(height, block);
    D3D12_BOX part = box ? *box : whole;
    if (!IsD3D12BoxInBounds(part, whole))
      return std::nullopt;
    region.origin = {part.left, part.top, part.front};
    if (part.left == part.right || part.top == part.bottom || part.front == part.back) {
      region.size = {};
      return region;
    }
    if ((part.left | part.right | part.top | part.bottom) & (block - 1))
      return std::nullopt;
    region.size = {std::min(part.right, width) - part.left, std::min(part.bottom, height) - part.top, part.back - part.front};
    return region;
  }

  virtual HRESULT STDMETHODCALLTYPE
  WriteToSubresource(
      UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch, UINT SrcSlicePitch
  ) {
    auto region = LocateCpuRegion(DstSubresource, pDstBox);
    if (!region)
      return FAIL(E_INVALIDARG);
    if (region->size.width)
      region->storage->current()->texture().replaceRegion(
          region->origin, region->size, region->level, region->slice, pSrcData, SrcRowPitch,
          desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? SrcSlicePitch : 0
      );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstSlicePitch, UINT SrcSubresource, const D3D12_BOX *pSrcBox
  ) {
    auto region = LocateCpuRegion(SrcSubresource, pSrcBox);
    if (!region)
      return FAIL(E_INVALIDARG);
    if (region->size.width)
      region->storage->current()->texture().getBytes(
          region->origin, region->size, region->level, region->slice, pDstData, DstRowPitch,
          desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? DstSlicePitch : 0
      );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS *pFlags) {
    if (reserved_)
      return FAIL(E_INVALIDARG);
    if (pHeapProps)
      *pHeapProps = heap_props_;
    if (pFlags)
      *pFlags = heap_flags_;
    return S_OK;
  };

  // `view` of the mips [mip, mip + mips) and array slices [slice, slice + slices), a count of ~0u being the rest. a view
  // of others than the texture has is refused: Metal has no such view to make, and the fields are narrower than the
  // description's
  bool
  Cover(TextureViewDescriptor &view, UINT mip, UINT mips, UINT slice = 0, UINT slices = 1) const {
    const UINT levels = desc_.MipLevels,
               layers = desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc_.DepthOrArraySize;
    if (mip >= levels || slice >= layers)
      return false;
    mips = mips == ~0u ? levels - mip : mips;
    slices = slices == ~0u ? layers - slice : slices;
    if (!mips || mips > levels - mip || !slices || slices > layers - slice)
      return false;
    view.firstMiplevel = mip;
    view.miplevelCount = mips;
    view.firstArraySlice = slice;
    view.arraySize = slices;
    return true;
  }

  // the part of the texture a render target or depth view that is not of a volume attaches. both number their
  // dimensions in the same order from `First`, and a description of 1D begins as the one of 2D does
  template <auto First, typename Desc>
  bool
  CoverAttachment(TextureViewDescriptor &view, const Desc &desc, MTL_RENDER_TARGET_DESC &target) const {
    static_assert(D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY - D3D12_RTV_DIMENSION_TEXTURE1D == 5 &&
                  D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY - D3D12_DSV_DIMENSION_TEXTURE1D == 5);
    bool covered = false;
    switch (UINT(desc.ViewDimension) - First) {
    case 0: // TEXTURE1D
    case 2: // TEXTURE2D
      view.type = WMTTextureType2D; // FIXME: lowering to 2d array
      return Cover(view, desc.Texture2D.MipSlice, 1);
    case 4: // TEXTURE2DMS
      view.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      return Cover(view, 0, 1);
    case 1: // TEXTURE1DARRAY
    case 3: // TEXTURE2DARRAY
      view.type = WMTTextureType2DArray;
      covered = Cover(view, desc.Texture2DArray.MipSlice, 1, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
      break;
    case 5: // TEXTURE2DMSARRAY
      view.type = WMTTextureType2DMultisampleArray;
      covered = Cover(view, 0, 1, desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize);
      break;
    }
    target.RenderTargetArrayLength = view.arraySize;
    return covered;
  }

  // the planes, which `texture` becomes, of the slices `view` covers
  static TextureViewKey
  PlanesView(Texture *&texture, const TextureViewDescriptor &view) {
    texture = texture->planes.ptr();
    TextureViewDescriptor planes = view;
    planes.type = WMTTextureType2DArray;
    planes.firstArraySlice = view.firstArraySlice * texture->plane_count;
    planes.arraySize = view.arraySize * texture->plane_count;
    return texture->createView(planes);
  }

  template <typename Desc>
  HRESULT
  DescribeView(const Desc *given, Desc &desc, MTL_DXGI_FORMAT_DESC &format) const {
    if (given) {
      desc = *given;
      if (desc.Format == DXGI_FORMAT_UNKNOWN)
        desc.Format = desc_.Format;
    } else if (HRESULT hr = ExtractEntireResourceViewDescription(desc_, &desc); FAILED(hr)) {
      return hr;
    }
    return MTLQueryDXGIFormat(device_->GetMTLDevice(), desc.Format, format);
  }

  // the plane of a 2D view, the only ones that name one
  template <auto Texture2D, auto Texture2DArray, typename Desc>
  static std::optional<UINT>
  PlaneOf(const Desc &desc) {
    if (desc.ViewDimension == Texture2D)
      return desc.Texture2D.PlaneSlice;
    if (desc.ViewDimension == Texture2DArray)
      return desc.Texture2DArray.PlaneSlice;
    return std::nullopt;
  }

  // the texture a view in `format` is of, null if there is no such view, and the blocks it is of instead (MakeView)
  struct Viewed {
    Texture *texture;
    const std::vector<Rc<Texture>> *blocks = nullptr;
  };

  Viewed
  SelectViewed(std::optional<UINT> plane, DXGI_FORMAT format, bool casts) const {
    Viewed viewed{texture->plane(plane.value_or(0))};
    if (texture->chroma) {
      if (plane.value_or(0) >= 2 || (plane.value_or(0) ? format != DXGI_FORMAT_R8G8_UNORM && format != DXGI_FORMAT_R8G8_UINT
                                                      : format != DXGI_FORMAT_R8_UNORM && format != DXGI_FORMAT_R8_UINT))
        return {};
    } else if (!casts) {
      return {};
    }
    viewed.blocks = SelectBlockView(viewed.texture, format);
    if (viewed.blocks && !plane)
      return {};
    return viewed;
  }

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    D3D12_SHADER_RESOURCE_VIEW_DESC ViewDesc;
    MTL_DXGI_FORMAT_DESC metal_format;
    HRESULT hr = DescribeView(pDesc, ViewDesc, metal_format);
    if (FAILED(hr))
      return hr;
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    const auto plane = PlaneOf<D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_SRV_DIMENSION_TEXTURE2DARRAY>(ViewDesc);
    auto [texture, blocks] = SelectViewed(plane, ViewDesc.Format, Views(ViewDesc.Format));
    if (!texture)
      return FAIL(E_INVALIDARG);
    TextureViewKey View;
    TextureViewDescriptor view_descriptor;

    view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, metal_format.PixelFormat);
    if (texture->pixelFormat() == WMTPixelFormatDepth32Float || texture->pixelFormat() == WMTPixelFormatDepth16Unorm) {
      view_descriptor.format = EncodeComponentMapping(
          ViewDesc.Shader4ComponentMapping, WMTPixelFormat(texture->pixelFormat() | WMTPixelFormatR001Swizzle));
    }

    // MULLION_TRACE_RESOURCE=heavy: every texture SRV, with the resource's and the view's formats, the component
    // mapping and the Metal format the view gets (with its swizzle bits)
    if (trace::Heavy(trace::Resource))
      TRACE_IN(Resource, "SRV of texture ", this, " ", desc_.Width, "x", desc_.Height, "x", desc_.DepthOrArraySize,
               " mips ", desc_.MipLevels, ": resource format ", uint32_t(desc_.Format), ", view format ",
               uint32_t(ViewDesc.Format), ", dimension ", uint32_t(ViewDesc.ViewDimension), ", mapping 0x",
               str::format(std::hex, ViewDesc.Shader4ComponentMapping), ", texture pixel format ",
               uint32_t(texture->pixelFormat()), ", view pixel format 0x",
               str::format(std::hex, uint64_t(view_descriptor.format)),
               ViewDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D
                   ? str::format(", most detailed mip ", ViewDesc.Texture2D.MostDetailedMip, ", mips ",
                                 ViewDesc.Texture2D.MipLevels, ", min LOD clamp ", ViewDesc.Texture2D.ResourceMinLODClamp)
                   : std::string());

    FLOAT ResourceMinLODClamp = 0;

    const bool multisample = ViewDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
                             ViewDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
    bool covered = false;
    switch (ViewDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      covered = Cover(view_descriptor, ViewDesc.Texture1D.MostDetailedMip, ViewDesc.Texture1D.MipLevels);
      ResourceMinLODClamp = ViewDesc.Texture1D.ResourceMinLODClamp;
      break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
      view_descriptor.type = WMTTextureType2DArray;
      covered = Cover(view_descriptor, ViewDesc.Texture1DArray.MostDetailedMip, ViewDesc.Texture1DArray.MipLevels,
                      ViewDesc.Texture1DArray.FirstArraySlice, ViewDesc.Texture1DArray.ArraySize);
      ResourceMinLODClamp = ViewDesc.Texture1DArray.ResourceMinLODClamp;
      break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      covered = Cover(view_descriptor, ViewDesc.Texture2D.MostDetailedMip, ViewDesc.Texture2D.MipLevels);
      ResourceMinLODClamp = ViewDesc.Texture2D.ResourceMinLODClamp;
      break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
      view_descriptor.type = WMTTextureType2DArray;
      covered = Cover(view_descriptor, ViewDesc.Texture2DArray.MostDetailedMip, ViewDesc.Texture2DArray.MipLevels,
                      ViewDesc.Texture2DArray.FirstArraySlice, ViewDesc.Texture2DArray.ArraySize);
      ResourceMinLODClamp = ViewDesc.Texture2DArray.ResourceMinLODClamp;
      break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
      view_descriptor.type = WMTTextureTypeCube; // FIXME: lowering to cube array
      covered = Cover(view_descriptor, ViewDesc.TextureCube.MostDetailedMip, ViewDesc.TextureCube.MipLevels, 0, 6);
      ResourceMinLODClamp = ViewDesc.TextureCube.ResourceMinLODClamp;
      break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
      // the cubes from the face the view starts at: as many as asked, or the whole ones that are left
      const auto &cubes = ViewDesc.TextureCubeArray;
      const UINT count = cubes.NumCubes == ~0u ? (desc_.DepthOrArraySize - cubes.First2DArrayFace) / 6 : cubes.NumCubes;
      view_descriptor.type = WMTTextureTypeCubeArray;
      covered = count <= desc_.DepthOrArraySize / 6u &&
                Cover(view_descriptor, cubes.MostDetailedMip, cubes.MipLevels, cubes.First2DArrayFace, count * 6);
      ResourceMinLODClamp = cubes.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
      view_descriptor.type = texture->sampleCount() == 1 ? WMTTextureType2D : WMTTextureType2DMultisample;
      covered = Cover(view_descriptor, 0, 1);
      break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
      view_descriptor.type = texture->sampleCount() == 1 ? WMTTextureType2DArray : WMTTextureType2DMultisampleArray;
      covered = Cover(view_descriptor, 0, 1, ViewDesc.Texture2DMSArray.FirstArraySlice, ViewDesc.Texture2DMSArray.ArraySize);
      break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
      view_descriptor.type = WMTTextureType3D;
      covered = Cover(view_descriptor, ViewDesc.Texture3D.MostDetailedMip, ViewDesc.Texture3D.MipLevels);
      ResourceMinLODClamp = ViewDesc.Texture3D.ResourceMinLODClamp;
      break;
    default:
      break;
    }
    if (!covered)
      return FAIL(E_INVALIDARG);
    if (multisample && texture->planes)
      View = PlanesView(texture, view_descriptor);
    else if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
      return hr;

    // into the view's mip numbering, keeping the fraction (D3D12_TEX2D_SRV: a clamp of 0.5 is not 0)
    ResourceMinLODClamp -= view_descriptor.firstMiplevel;
    // a clamp past the view's last mip removes every mip of the view (D3D11.3 5.8.5), and a load of any reads zeros:
    // Windows has that with the clamp counted in 256ths, rounded (vkd3d-proton, test_view_min_lod). the count of the
    // view's mips stands for such a clamp: every mip is below it
    if (std::floor(ResourceMinLODClamp * 256 + 0.5f) > (view_descriptor.miplevelCount - 1) * 256.0f)
      ResourceMinLODClamp = view_descriptor.miplevelCount;

    return Heap->AddShaderResourceView(
        Index, texture, View, ResourceMinLODClamp, BorderColorRange(metal_format), multisample
    );
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC ViewDesc;
    MTL_DXGI_FORMAT_DESC metal_format;
    HRESULT hr = DescribeView(pDesc, ViewDesc, metal_format);
    if (FAILED(hr))
      return hr;
    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    const auto plane = PlaneOf<D3D12_UAV_DIMENSION_TEXTURE2D, D3D12_UAV_DIMENSION_TEXTURE2DARRAY>(ViewDesc);
    const bool r32 = ViewDesc.Format == DXGI_FORMAT_R32_UINT || ViewDesc.Format == DXGI_FORMAT_R32_SINT ||
                     ViewDesc.Format == DXGI_FORMAT_R32_FLOAT;
    auto [texture, blocks] = SelectViewed(
        plane, ViewDesc.Format, Views(ViewDesc.Format) || (r32 && CastsToR32UnorderedAccess(desc_.Format))
    );
    if (!texture || !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
      WARN("CreateUnorderedAccessView: format ", ViewDesc.Format, ", dimension ", ViewDesc.ViewDimension,
           " of a texture of format ", desc_.Format, ", flags ", desc_.Flags);
      return FAIL(E_INVALIDARG);
    }
    TextureViewKey View;
    UINT FirstWSlice = 0, WSize = 0; // the W range of a 3D view
    TextureViewDescriptor view_descriptor;

    view_descriptor.format = metal_format.PixelFormat;

    bool covered = false, planes = false;
    switch (ViewDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      covered = Cover(view_descriptor, ViewDesc.Texture1D.MipSlice, 1);
      break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
      view_descriptor.type = WMTTextureType2DArray;
      covered = Cover(view_descriptor, ViewDesc.Texture1DArray.MipSlice, 1,
                      ViewDesc.Texture1DArray.FirstArraySlice, ViewDesc.Texture1DArray.ArraySize);
      break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      covered = Cover(view_descriptor, ViewDesc.Texture2D.MipSlice, 1);
      break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
      view_descriptor.type = WMTTextureType2DArray;
      covered = Cover(view_descriptor, ViewDesc.Texture2DArray.MipSlice, 1,
                      ViewDesc.Texture2DArray.FirstArraySlice, ViewDesc.Texture2DArray.ArraySize);
      break;
    case UAV_DIMENSION_TEXTURE2DMS:
      planes = true;
      covered = texture->planes && Cover(view_descriptor, 0, 1);
      break;
    case UAV_DIMENSION_TEXTURE2DMSARRAY: {
      const auto array = std::bit_cast<TEX2DMS_ARRAY_UAV>(ViewDesc.Texture2D);
      planes = true;
      covered = texture->planes && Cover(view_descriptor, 0, 1, array.FirstArraySlice, array.ArraySize);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      if (!Cover(view_descriptor, ViewDesc.Texture3D.MipSlice, 1))
        break;
      const UINT depth = std::max(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      FirstWSlice = ViewDesc.Texture3D.FirstWSlice;
      WSize = ViewDesc.Texture3D.WSize == ~0u ? depth - FirstWSlice : ViewDesc.Texture3D.WSize;
      covered = WSize && WithinSlices(FirstWSlice, WSize, depth);
      break;
    }
    default:
      break;
    }
    if (!covered)
      return FAIL(E_INVALIDARG);
    if (planes)
      View = PlanesView(texture, view_descriptor);
    else if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
      return hr;

    return Heap->AddUnorderedAccessView(Index, texture, View, FirstWSlice, WSize);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    D3D12_RENDER_TARGET_VIEW_DESC ViewDesc;
    MTL_DXGI_FORMAT_DESC metal_format;
    HRESULT hr = DescribeView(pDesc, ViewDesc, metal_format);
    if (FAILED(hr))
      return hr;
    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    const auto plane = PlaneOf<D3D12_RTV_DIMENSION_TEXTURE2D, D3D12_RTV_DIMENSION_TEXTURE2DARRAY>(ViewDesc);
    auto [texture, blocks] = SelectViewed(plane, ViewDesc.Format, Views(ViewDesc.Format));
    if (!texture || (plane.value_or(0) && !this->texture->chroma))
      return FAIL(E_INVALIDARG);
    TextureViewKey View;
    TextureViewDescriptor view_descriptor;

    // a swizzled view is read only: an attachment stores the channels as they are (RenderTargetChannels)
    view_descriptor.format = WMTPixelFormat(ORIGINAL_FORMAT(metal_format.PixelFormat));

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = 0;

    if (ViewDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D) {
      view_descriptor.type = WMTTextureType3D;
      if (!Cover(view_descriptor, ViewDesc.Texture3D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      // -1 is the W slices from FirstWSlice to the end of the mip (D3D12_TEX3D_RTV)
      const UINT depth = std::max(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      RenderTargetDesc.DepthPlane = ViewDesc.Texture3D.FirstWSlice;
      RenderTargetDesc.RenderTargetArrayLength =
          ViewDesc.Texture3D.WSize == ~0u ? depth - ViewDesc.Texture3D.FirstWSlice : ViewDesc.Texture3D.WSize;
      if (!WithinSlices(ViewDesc.Texture3D.FirstWSlice, RenderTargetDesc.RenderTargetArrayLength, depth))
        return FAIL(E_INVALIDARG);
    } else if (!CoverAttachment<D3D12_RTV_DIMENSION_TEXTURE1D>(view_descriptor, ViewDesc, RenderTargetDesc)) {
      return FAIL(E_INVALIDARG);
    }
    if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
      return hr;

    RenderTargetDesc.Texture = texture;
    RenderTargetDesc.View = View;
    RenderTargetDesc.Format = metal_format.PixelFormat;
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    if (texture->chroma)
      return FAIL(E_INVALIDARG);
    D3D12_DEPTH_STENCIL_VIEW_DESC ViewDesc;
    MTL_DXGI_FORMAT_DESC metal_format;
    HRESULT hr = DescribeView(pDesc, ViewDesc, metal_format);
    if (FAILED(hr))
      return hr;
    if (!(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        DXGIFormatType(ViewDesc.Format) != DXGIFormatType(desc_.Format))
      return FAIL(E_INVALIDARG);
    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    TextureViewDescriptor view_descriptor;
    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = ViewDesc.Flags;
    RenderTargetDesc.DepthFormat = ViewDesc.Format;
    RenderTargetDesc.Format = view_descriptor.format;

    if (!CoverAttachment<D3D12_DSV_DIMENSION_TEXTURE1D>(view_descriptor, ViewDesc, RenderTargetDesc))
      return FAIL(E_INVALIDARG);

    RenderTargetDesc.Texture = texture.ptr();
    RenderTargetDesc.View = texture->createView(view_descriptor);
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };

  // tiles as D3D12 numbers them, which the queue's mapping updates walk: the standard mips of every slice in order,
  // then the slices' packed mips (Metal's mip tails) after them. shapes and the tail are Metal's
  virtual void STDMETHODCALLTYPE GetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) {
    if (!reserved_)
      return NoTiling(TotalTileCount, PackedMipInfo, StandardTileShape, SubresourceTilingCount);
    UINT mips = desc_.MipLevels, slices = desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc_.DepthOrArraySize;
    D3D12_TILE_SHAPE shape{};
    D3D12_PACKED_MIP_INFO packed{UINT8(mips)};
    UINT standard_per_slice = 0;
    auto tiles = [&](UINT mip) {
      auto extent = [&](uint64_t size, UINT tile) { return UINT((std::max(size >> mip, uint64_t(1)) + tile - 1) / tile); };
      return D3D12_SUBRESOURCE_TILING{
          extent(desc_.Width, shape.WidthInTexels), UINT16(extent(desc_.Height, shape.HeightInTexels)),
          UINT16(desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? extent(desc_.DepthOrArraySize, shape.DepthInTexels) : 1)
      };
    };
    auto size = device_->GetMTLDevice().sparseTileSize(
        texture->textureType(), texture->pixelFormat(), texture->sampleCount(), device_->GetSparsePageSize()
    );
    shape = {UINT(size.width), UINT(size.height), UINT(size.depth)};
    auto [first, bytes] = dense_tiles ? dense_tail_ : texture->current()->texture().sparseTail();
    packed.NumStandardMips = UINT8(std::min<uint64_t>(first, mips));
    packed.NumPackedMips = UINT8(mips - packed.NumStandardMips);
    UINT packed_per_slice =
        packed.NumPackedMips ? UINT((bytes + D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES - 1) / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES) : 0;
    packed.NumTilesForPackedMips = packed_per_slice * slices;
    for (UINT mip = 0; mip < packed.NumStandardMips; mip++) {
      auto t = tiles(mip);
      standard_per_slice += t.WidthInTiles * t.HeightInTiles * t.DepthInTiles;
    }
    UINT standard = standard_per_slice * slices;
    // without packed mips the start is 0 (D3D12_PACKED_MIP_INFO)
    packed.StartTileIndexInOverallResource = packed.NumPackedMips ? standard : 0;
    UINT total = standard + packed.NumTilesForPackedMips;
    if (TotalTileCount)
      *TotalTileCount = total;
    if (PackedMipInfo)
      *PackedMipInfo = packed;
    if (trace::Heavy(trace::Resource))
      TRACE_IN(Resource, "GetResourceTiling of ", this, " ", desc_.Width, "x", desc_.Height, " mips ", mips,
               ": tile ", shape.WidthInTexels, "x", shape.HeightInTexels, ", standard mips ",
               uint32_t(packed.NumStandardMips), ", packed mips ", uint32_t(packed.NumPackedMips), " in ",
               packed.NumTilesForPackedMips, " tiles from tile ", packed.StartTileIndexInOverallResource,
               " (Metal tail from mip ", first, ", ", bytes, " bytes), total ", total);
    if (StandardTileShape)
      *StandardTileShape = shape;
    if (!SubresourceTilingCount)
      return;
    auto count = std::min(*SubresourceTilingCount, mips * slices - std::min(FirstSubresourceTiling, mips * slices));
    for (UINT i = 0; i < count; i++) {
      UINT subresource = FirstSubresourceTiling + i, mip = subresource % mips, start = subresource / mips * standard_per_slice;
      if (mip >= packed.NumStandardMips) {
        SubresourceTilings[i] = {0, 0, 0, D3D12_PACKED_TILE};
        continue;
      }
      for (UINT m = 0; m < mip; m++) {
        auto t = tiles(m);
        start += t.WidthInTiles * t.HeightInTiles * t.DepthInTiles;
      }
      SubresourceTilings[i] = tiles(mip);
      SubresourceTilings[i].StartTileIndexInOverallResource = start;
    }
    *SubresourceTilingCount = count;
  };
};

class MTLD3D12BackBuffer : public MTLD3D12Texture {
  D3D12SwapChainBufferRefs &buffers_;

public:
  MTLD3D12BackBuffer(MTLD3D12Device *pDevice, D3D12SwapChainBufferRefs &buffers) :
      MTLD3D12Texture(pDevice), buffers_(buffers) {}

  ULONG STDMETHODCALLTYPE
  AddRef() override {
    std::lock_guard<mullion::mutex> lock(buffers_.mutex);
    auto count = MTLD3D12Texture::AddRef();
    if (count == 1 && !buffers_.referenced_buffers++)
      buffers_.swapchain->AddRef();
    return count;
  }

  ULONG STDMETHODCALLTYPE
  Release() override {
    auto &buffers = buffers_;
    auto swapchain = buffers.swapchain;
    std::unique_lock<mullion::mutex> lock(buffers.mutex);
    auto count = MTLD3D12Texture::Release();
    bool last = !count && !--buffers.referenced_buffers;
    if (last) {
      lock.unlock();
      swapchain->Release();
    }
    return count;
  }
};

HRESULT
CreateCommittedTexture(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource, D3D12SwapChainBufferRefs *pBufferRefs, const MullionMetalResource *pTexture,
    std::span<const DXGI_FORMAT> Castable
) {
  auto texture = Com<MTLD3D12Texture>(
      pBufferRefs ? new MTLD3D12BackBuffer(pDevice, *pBufferRefs) : new MTLD3D12Texture(pDevice)
  );
  HRESULT hr = texture->Initialize(pHeapProps, HeapFlags, pDesc, InitialState, nullptr, 0, false, pTexture, Castable,
                                   !pBufferRefs);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

uint64_t
MTLD3D12Device::QueueTargetClear(Texture *texture) {
  std::lock_guard lock(target_lock_);
  auto last = pending_targets_.empty() ? targets_captured_ : std::max(targets_captured_, pending_targets_.rbegin()->first);
  auto version = last + 1;
  if (version == UINT64_MAX)
    return 0;
  pending_targets_.emplace_hint(pending_targets_.end(), version, texture);
  target_snapshot_.store(UINT64_MAX, std::memory_order_release);
  return version;
}

uint64_t
MTLD3D12Device::CaptureTargets() {
  std::lock_guard lock(target_lock_);
  if (!pending_targets_.empty())
    targets_captured_ = std::max(targets_captured_, pending_targets_.rbegin()->first);
  target_snapshot_.store(targets_captured_, std::memory_order_release);
  return targets_captured_;
}

uint64_t
MTLD3D12Device::ReleaseTargetClear(uint64_t version) {
  std::lock_guard lock(target_lock_);
  if (version <= targets_submitted_)
    return 0;
  // Execute or Signal may have captured the texture on a queue held behind a fence.
  if (version <= targets_captured_)
    return version;
  pending_targets_.erase(version);
  return 0;
}

void
MTLD3D12Device::RetireTargetClear(uint64_t version) {
  std::lock_guard lock(target_lock_);
  pending_targets_.erase(version);
}

MTLD3D12Device::TargetClears
MTLD3D12Device::ClearTargets(uint64_t through) {
  std::lock_guard lock(target_lock_);
  // an earlier submission on another queue may have already initialized this batch
  auto next = pending_targets_.upper_bound(through);
  WMT::Reference<WMT::Metal4CommandBuffer> commands;
  if (next != pending_targets_.begin()) {
    // a separate queue keeps unrelated application fence waits out of initialization
    if (!target_queue_.queue) {
      target_fence_ = GetMTLDevice().newFence();
      target_event_ = GetMTLDevice().newSharedEvent();
      target_queue_.Create(GetMTLDevice(), target_fence_, target_event_, {});
      if (!target_queue_.queue)
        throw std::bad_alloc();
    }
    commands = target_queue_.Begin(through);
    if (!commands)
      throw std::bad_alloc();
    for (auto item = pending_targets_.begin(); item != next; ++item) {
      auto *texture = item->second;
      auto planes = DepthStencilPlanarFlags(texture->pixelFormat());
      for (uint32_t level = 0; level < texture->miplevelCount(); ++level) {
        WMTRenderPassInfo info;
        WMT::InitializeRenderPassInfo(info);
        info.render_target_width = std::max(1u, texture->width() >> level);
        info.render_target_height = std::max(1u, texture->height() >> level);
        info.render_target_array_length =
            texture->textureType() == WMTTextureType3D ? std::max(1u, texture->depth() >> level) : texture->arrayLength();
        auto attach = [&](auto &attachment) {
          attachment.texture = texture->current()->texture();
          attachment.level = level;
          attachment.load_action = WMTLoadActionClear;
          attachment.store_action = WMTStoreActionStore;
        };
        if (planes & 1) {
          attach(info.depth);
          info.depth.clear_depth = 0;
        }
        if (planes & 2)
          attach(info.stencil);
        if (!planes) {
          attach(info.colors[0]);
          info.colors[0].clear_color = {0, 0, 0, 0};
        }
        if (!MTL4CommandBuffer_encodeRenderPass(commands, &info, nullptr, nullptr, 0))
          throw std::bad_alloc();
      }
    }
    if (FAILED(RemovedReason()))
      return {};
    MTL4CommandBuffer_commitAndSignal(commands);
    targets_submitted_ = through;
    pending_targets_.erase(pending_targets_.begin(), next);
  }
  return {target_event_, targets_submitted_, std::move(commands)};
}

HRESULT
OpenSharedTexture(MTLD3D12Device *pDevice, HANDLE handle, REFIID riid, void **ppResource) {
  if (!env::metalVR())
    return S_FALSE;
  SharedTextureData data{};
  if (!TextureShare::read(handle, data))
    return S_FALSE;
  if (data.dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    return E_INVALIDARG;
  auto texture = Com(new MTLD3D12Texture(pDevice));
  HRESULT hr = texture->InitializeShared(data, handle);
  if (FAILED(hr))
    return hr;
  return texture->QueryInterface(riid, ppResource);
}

HRESULT
CreateReservedTexture(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, REFIID riid,
    void **ppResource, std::span<const DXGI_FORMAT> Castable
) {
  auto texture = Com(new MTLD3D12Texture(pDevice));
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  HRESULT hr = texture->Initialize(&heap, D3D12_HEAP_FLAG_NONE, pDesc, InitialState, nullptr, 0, true, nullptr, Castable);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

HRESULT
CreatePlacedTexture(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource,
    std::span<const DXGI_FORMAT> Castable
) {
  auto texture = Com(new MTLD3D12Texture(pDevice));
  D3D12_HEAP_DESC heap_desc = pHeap->GetDesc();

  if (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES)
      return FAIL(E_INVALIDARG);
  } else {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES)
      return FAIL(E_INVALIDARG);
  }

  HRESULT hr = texture->Initialize(
      &heap_desc.Properties, heap_desc.Flags, pDesc, InitialState, pHeap, HeapOffset, false, nullptr, Castable
  );
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

} // namespace mullion
