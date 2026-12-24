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
#include "util_env.hpp"
#include "com/com_pointer.hpp"

namespace mullion {

// the size D3D12 estimates a texture's most-detailed mip level of one slice at, for 4KB alignment: its width and height
// in elements (blocks of a block-compressed format) times the element's bytes. "Windows uses the slice size to
// determine small alignment eligibility. DepthOrArraySize is ignored" (vkd3d-proton, libs/vkd3d/resource.c,
// d3d12_resource_supports_small_resource_alignment, whose tests run on Windows too). UINT64_MAX past 64 bits
static uint64_t
SmallResourceEstimate(const D3D12_RESOURCE_DESC &Desc, const MTL_DXGI_FORMAT_DESC &Format) {
  uint32_t block = Format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
  unsigned __int128 size = (unsigned __int128)Desc.Width * Desc.Height * Format.BytesPerTexel / (block * block);
  return size > UINT64_MAX ? UINT64_MAX : uint64_t(size);
}

// D3D12's format lists (VulkanOn12, Format List Casting): the formats a texture's views may take beside its own family's.
// a list holds formats of the texture's unit size, none planar, and compressed ones only for a compressed texture.
// Metal views a color texture as any color format of its size (makeTextureView), the rest as their own family: a
// compressed texture's casts across families are its twins' (MTLD3D12Texture::MakeTwins), and any other format Metal
// has no view of is refused. `Layouts`: some format of the list is a color one of another layout, which a GPU before
// Apple10 reads only through Metal's format view; `Families`: one of them is of another type family, which Apple10's
// GPUs too read right only through it once the texture is compressed
static HRESULT
CheckCastableFormats(
    WMT::Device Device, DXGI_FORMAT Format, std::span<const DXGI_FORMAT> Castable, bool &Layouts, bool &Families
) {
  Layouts = Families = false;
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
  for (auto format : Castable) {
    if (format == Format)
      continue;
    if (FAILED(MTLQueryDXGIFormat(Device, format, other)) || (other.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) ||
        other.PlanarCount > 1 || other.BytesPerTexel != own.BytesPerTexel ||
        ((other.Flag & MTL_DXGI_FORMAT_BC) && !(own.Flag & MTL_DXGI_FORMAT_BC)))
      return FAIL(E_INVALIDARG);
    bool colors = color(own) && color(other);
    if (DXGIFormatType(format) != DXGIFormatType(Format) && !colors && !(own.Flag & MTL_DXGI_FORMAT_BC)) {
      WARN("CheckCastableFormats: Metal has no view of format ", Format, " as ", format);
      return FAIL(E_INVALIDARG);
    }
    bool layout = colors && Forget_sRGB(pixel(other)) != Forget_sRGB(pixel(own));
    Layouts |= layout;
    Families |= layout && DXGIFormatType(format) != DXGIFormatType(Format);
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

void
ApplyPlacedTextureUsage(
    MTLD3D12Device *Device, WMTTextureInfo &Info, const MTL_DXGI_FORMAT_DESC &Format,
    std::span<const DXGI_FORMAT> Castable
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
      any_bit_set(Device->GetMTLPixelFormatCapability(Info.pixel_format) & FormatCapability::Color) &&
      !(Info.usage & WMTTextureUsageShaderWrite) &&
      (has_srgb_twin || !Castable.empty()))
    Info.usage = WMTTextureUsage(Info.usage | WMTTextureUsagePixelFormatView);
}

HRESULT
PopulateWMTTextureInfo(
    MTLD3D12Device *Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc, UINT Plane,
    std::span<const DXGI_FORMAT> Castable, bool *DeferredFormatView = nullptr
) {
  if (DeferredFormatView)
    *DeferredFormatView = false;
  MTL_DXGI_FORMAT_DESC Format;
  HRESULT hr = MTLQueryDXGIFormat(Device->GetMTLDevice(), Desc.Format, Format);
  if (FAILED(hr))
    return hr;
  bool CastableLayouts, CastableFamilies;
  if (FAILED(hr = CheckCastableFormats(Device->GetMTLDevice(), Desc.Format, Castable, CastableLayouts, CastableFamilies)))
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

  if (Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    if (Desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !Desc.Width || !Desc.Height || !Desc.DepthOrArraySize ||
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

  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
    switch (Format.PixelFormat) {
    case WMTPixelFormatR32Uint:
    case WMTPixelFormatR32Sint:
    case WMTPixelFormatR32Float:
      InfoOut.pixel_format = WMTPixelFormatDepth32Float;
      break;
    case WMTPixelFormatR16Uint:
    case WMTPixelFormatR16Sint:
    case WMTPixelFormatR16Float:
    case WMTPixelFormatR16Unorm:
    case WMTPixelFormatR16Snorm:
      InfoOut.pixel_format = WMTPixelFormatDepth16Unorm;
      break;
    default:
      break;
    }
  }

  // a stencil view's format is not one Metal makes textures in: the texture is the depth stencil one it is a view of
  if (ORIGINAL_FORMAT(InfoOut.pixel_format) == WMTPixelFormatX32_Stencil8)
    InfoOut.pixel_format = WMTPixelFormatDepth32Float_Stencil8;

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
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = 1;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.DepthOrArraySize > 1)
      InfoOut.type = WMTTextureType2DArray;
    else
      InfoOut.type = WMTTextureType2D;
    InfoOut.sample_count = 1;
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.SampleDesc.Count != 1 || Desc.SampleDesc.Quality) {
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS quality{Desc.Format, Desc.SampleDesc.Count};
      if (FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &quality, sizeof(quality))) ||
          !quality.NumQualityLevels ||
          (Desc.SampleDesc.Quality >= quality.NumQualityLevels &&
           Desc.SampleDesc.Quality != DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN &&
           Desc.SampleDesc.Quality != DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN))
        return FAIL(E_INVALIDARG);
    }
    if (Desc.SampleDesc.Count > 1) {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DMultisampleArray;
      else
        InfoOut.type = WMTTextureType2DMultisample;
      InfoOut.sample_count = RasterSampleCount(Device->GetMTLDevice(), Desc.SampleDesc.Count);
    } else {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DArray;
      else
        InfoOut.type = WMTTextureType2D;
      InfoOut.sample_count = 1;
    }
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = Desc.DepthOrArraySize;
    InfoOut.array_length = 1;
    InfoOut.type = WMTTextureType3D;
    InfoOut.sample_count = 1;
    break;
  }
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
  // a view in another layout needs Metal's format view, which takes the texture's lossless compression: a frame drawing
  // 8 RGBA8 1080p targets and sampling them takes three times as long with it (d3d12_perf_probe tex_typed_targets,
  // tex_typeless_targets). Apple10's GPUs read and write a view of another format of the texture's type family right
  // without the usage, of typeless and of fully typed textures, float and integer alike (d3d12_format_values and the
  // d3d12 tests on an M6), so there only a list's cast into another family asks for it: an RGBA8 texture big enough to
  // be compressed reads wrong as R32 or RG16 without it, and right as its family's and as BGRA8 (a native probe on an
  // M5 Pro, d3d12_castable_formats). elsewhere only a format D3D12 lets a view cast across layouts gets
  // it, its typeless family's, and never a depth texture, which every view reads as itself: a fully typed format's
  // casts are CastingFullyTypedFormatSupported's, which the device reports only where the usage is not needed
  // (CheckFeatureSupport, D3D12_FEATURE_D3D12_OPTIONS3). a view that casts a texture without the usage is made as
  // asked, as a video format's plane views always were
  // a texture only shaders sample keeps its compression too: one of smooth images samples 3.9 times as fast so, one of
  // noise (hashed texels, which compress not at all) 3.9 times as slowly (tex_sample_smooth, heap_switch)
  const bool cast_pfv =
      (CastableLayouts && !Device->GetMTLDevice().supportsFamily(WMTGPUFamilyApple10)) || CastableFamilies;
  if ((Format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) ||
      (!DeferredFormatView && cast_pfv) ||
      (!Device->GetMTLDevice().supportsFamily(WMTGPUFamilyApple10) && (Format.Flag & MTL_DXGI_FORMAT_TYPELESS) &&
       !DepthStencilPlanarFlags(WMTPixelFormat(ORIGINAL_FORMAT(InfoOut.pixel_format))) &&
       CastsAcrossLayouts(Device->GetMTLDevice(), Desc.Format, false)))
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
    Usage |= WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
    // an R32 view of the texture is a view in another layout (CastsToR32UnorderedAccess)
    if (CastsToR32UnorderedAccess(Desc.Format))
      Usage |= WMTTextureUsagePixelFormatView;
    // and so does a uint clear of a format whose values cannot hold all its bit patterns (GetUIntClearWrite). no
    // unordered access view is sRGB, so an sRGB texture's are its linear twin's: judged as the twin, the two keep the
    // same compression, which a game aliasing them in a heap needs: Metal shows a texture's writes through another
    // placed over it only where the two agree in it (d3d12_alias_srgb)
    auto pixel = Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(InfoOut.pixel_format)));
    if (GetUIntClearWrite(pixel) == UIntClearWrite::IntegerView && MTLGetUnsignedIntegerFormat(pixel) != pixel)
      Usage |= WMTTextureUsagePixelFormatView;
    // Metal runs a shader's atomic functions only on a texture made for them
    if (any_bit_set(Device->GetMTLPixelFormatCapability(InfoOut.pixel_format) & FormatCapability::Atomic))
      Usage |= WMTTextureUsageShaderAtomic;
  }
  // a resolve reads its source's samples in a shader, whatever the resource allows the application's; and so does the
  // depth bounds test of a GPU without one its depth (d3d12_command_list.cpp, DepthBoundsSamples)
  if (!(Desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || InfoOut.sample_count > 1 ||
      ((Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !Device->GetMTLDevice().supportsFamily(WMTGPUFamilyApple10)))
    Usage |= WMTTextureUsageShaderRead;
  // and renders its destination, which D3D12 lets be any single-sampled texture of a format that resolves
  if (InfoOut.type == WMTTextureType2D || InfoOut.type == WMTTextureType2DArray)
    if (any_bit_set(Device->GetMTLPixelFormatCapability(InfoOut.pixel_format) & FormatCapability::Color))
      Usage |= WMTTextureUsageRenderTarget;
  // and a kernel decodes sampler feedback into any single-sampled 2D texture of the transcode format, whatever its
  // flags (Sampler Feedback, "General semantics" of transcoding)
  if (Desc.Format == DXGI_FORMAT_R8_UINT && (InfoOut.type == WMTTextureType2D || InfoOut.type == WMTTextureType2DArray))
    Usage |= WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
  // a compressed texture's unordered access and render target views are of its blocks (MTLD3D12Texture::MakeTwins)
  if (Format.Flag & MTL_DXGI_FORMAT_BC)
    Usage = WMTTextureUsage(Usage & ~(WMTTextureUsageShaderWrite | WMTTextureUsageRenderTarget | WMTTextureUsageShaderAtomic));
  if (DeferredFormatView && cast_pfv && !(Usage & WMTTextureUsagePixelFormatView) && !(Format.Flag & MTL_DXGI_FORMAT_BC))
    *DeferredFormatView = true;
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
      // Textures with UNKNOWN layout without MSAA and without render-target nor depth-stencil flags may be created with
      // 4KB Alignment
      if (Desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN)
        return E_INVALIDARG;
      if (Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return E_INVALIDARG;
      if (Desc.SampleDesc.Count > 1)
        return E_INVALIDARG;

      // "applications can create smaller aligned resources when the estimated size of the most-detailed mip level is a
      // total of the larger alignment restriction or less. The runtime will use an architecture-independent mechanism
      // of size-estimation" (D3D12_RESOURCE_DESC, Alignment): D3D12's estimate (SmallResourceEstimate), not Metal's
      // size, which may be larger (Starfield's 320x180 R8_TYPELESS, dttdrv/mullion#32). one plane of a planar format,
      // asked for by itself, was decided with its texture
      if (Plane != ~0u)
        return S_OK;
      if (!(Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)) {
        if (SmallResourceEstimate(Desc, Format) > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
          return E_INVALIDARG;
        return S_OK;
      }
      // a planar format's estimate is Metal's size of its planes
      WMTTextureInfo info_one_slice = InfoOut;
      info_one_slice.mipmap_level_count = 1;
      info_one_slice.array_length = 1;
      auto size_and_align = Device->GetMTLDevice().heapTextureSizeAndAlign(info_one_slice);
      MTL_DXGI_FORMAT_DESC chroma;
      MTLQueryDXGIFormat(Device->GetMTLDevice(), Desc.Format, chroma, 1);
      info_one_slice.width /= chroma.SubsampleWidth;
      info_one_slice.height /= chroma.SubsampleHeight;
      info_one_slice.pixel_format = chroma.PixelFormat;
      auto chroma_size = Device->GetMTLDevice().heapTextureSizeAndAlign(info_one_slice);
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

// A shared texture's object, as Direct3D 11 makes one (mullion_shared_texture.hpp): the carrier, a file mapping named
// after the share's id, holds the share's identity, and every handle of the share is a handle to it. The texture holds
// it, and the name the share was published under, for as long as it lives.
struct D3D12TextureShare {
  SharedTextureData data{};
  HANDLE named_mapping = nullptr;
  SharedTextureCarrier *carrier = nullptr;
  HANDLE published_name = nullptr;

  ~D3D12TextureShare() {
    if (carrier)
      UnmapViewOfFile(carrier);
    if (named_mapping)
      CloseHandle(named_mapping);
    if (published_name)
      CloseHandle(published_name);
  }
};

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
  if (!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
    out.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
  if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
    out.BindFlags |= D3D11_BIND_RENDER_TARGET;
  if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    out.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
  if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
    out.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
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
  if (desc.BindFlags & D3D11_BIND_RENDER_TARGET)
    out.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  if (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)
    out.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
    out.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE))
    out.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
  return out;
}

class MTLD3D12Texture : public MTLD3D12Pageable<MTLD3D12Resource> {
  D3D12_RESOURCE_DESC desc_;
  // the formats its views may be cast to beside its family's (CheckCastableFormats)
  std::vector<DXGI_FORMAT> castable_;
  // lazy BC twins: validated at Initialize(), allocated on first cross-family view (EnsureTwins)
  std::vector<DXGI_FORMAT> twin_uncompressed_, twin_families_;
  uint32_t twin_bytes_per_texel_ = 0;
  mullion::mutex twins_mutex_;
  std::atomic<bool> twins_allocated_{false};
  // lazy uncompressed cast twin: main texture keeps compression and is never renamed; cross-family views use cast_twin
  bool cast_twin_eligible_ = false;
  WMTTextureInfo cast_twin_info_{};
  Flags<TextureAllocationFlag> cast_twin_flags_{};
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
  // the heap a placed texture is on, which it keeps: the heap's residency is the texture's
  // ("A placed resource object holds a reference on the heap it is created on", ID3D12Device::CreateHeap)
  Com<MTLD3D12Heap, false> heap_;
public:
  // a committed texture of the application's own (not a swap chain's or an adopted one): its allocation may come from,
  // and go back to, the device's pool (MTLD3D12Device::TakePooledTexture)
  bool poolable_ = false;

private:
  // what a pooled allocation is: its description and size, and the allocation itself, which goes back to the pool
  // only while the texture still has it
  WMTTextureInfo pool_info_{};
  uint64_t pool_size_ = 0;
  TextureAllocation *pool_allocation_ = nullptr;
  uint64_t target_clear_ = 0;

  // a committed texture on a shared heap, or one opened from a share: the share's object
  std::unique_ptr<D3D12TextureShare> share_;

  // Makes the texture a share: its Metal allocation's port registered under a unique name, and the share's object
  // holding that name and the texture's description, which every handle of the share is a handle to.
  HRESULT
  CreateShare() {
    auto allocation = texture->current();
    if (!allocation || !allocation->machPort) {
      ERR("D3D12Texture: a shared texture has no Metal port");
      return E_FAIL;
    }
    auto share = std::make_unique<D3D12TextureShare>();
    memcpy(share->data.tag, shared_texture_tag, sizeof(shared_texture_tag));
    share->data.share_id = MakeShareId();
    MakeUniqueSharedName(share->data.mach_port_name);
    share->data.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
    share->data.desc.desc2d = SharedDesc11(desc_);
    // "Access ... Currently the only value this parameter accepts is GENERIC_ALL" (ID3D12Device::CreateSharedHandle):
    // a share Direct3D 12 made is open for reading and writing to a Direct3D 11 that opens it by name
    share->data.granted_access = DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE;
    if (!WMTBootstrapRegister(share->data.mach_port_name, allocation->texture().handle, allocation->machPort)) {
      ERR("D3D12Texture: failed to register a shared texture's Metal port");
      return E_FAIL;
    }
    ShareMappingName(share->data.share_id, share->data.mapping_name);
    share->named_mapping = CreateFileMappingA(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedTextureCarrier), share->data.mapping_name
    );
    if (!share->named_mapping || GetLastError() == ERROR_ALREADY_EXISTS) {
      ERR("D3D12Texture: failed to make the share's object: ", GetLastError());
      return E_FAIL;
    }
    share->carrier = static_cast<SharedTextureCarrier *>(
        MapViewOfFile(share->named_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedTextureCarrier))
    );
    if (!share->carrier)
      return E_FAIL;
    memset(share->carrier, 0, sizeof(SharedTextureCarrier));
    share->carrier->data = share->data;
    share_ = std::move(share);
    return S_OK;
  }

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
      const MullionMetalResource *pTexture = nullptr, std::span<const DXGI_FORMAT> Castable = {}
  ) {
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
    // committed private textures without simultaneous access omit WMTTextureUsagePixelFormatView on the main texture
    // to keep Apple GPU lossless compression, allocating a PixelFormatView cast_twin lazily on first cross-family view
    const bool private_committed =
        !pHeap && !Reserved && !pTexture && !IsCpuVisibleHeap(&heap_props_) && !(HeapFlags & D3D12_HEAP_FLAG_SHARED) &&
        !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
    bool deferred_format_view = false;
    HRESULT hr = PopulateWMTTextureInfo(device_, texture_info, desc_, ~0u, castable_,
                                        private_committed ? &deferred_format_view : nullptr);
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
              device_->GetMTLDevice(), desc_.Format,
              [this](WMTPixelFormat f) { return device_->GetMTLPixelFormatCapability(f); }, support1, support2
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
    uint64_t offset = HeapOffset;
    for (UINT plane = 0; plane < planes; plane++) {
      if (plane && FAILED(PopulateWMTTextureInfo(device_, texture_info, desc_, plane, castable_)))
        return FAIL(E_INVALIDARG);
      Flags<TextureAllocationFlag> flags = {};
      // a committed texture the CPU never reaches is private: Metal keeps its contents compressed from the start, where
      // a shared texture is so only once the GPU writes it (a placed texture has its heap's storage mode). below Apple9
      // a new private compressed texture reads sentinel texels before its first write, not zeros: a committed one that
      // must be zeroed stays shared there, unless uncompressed, lossy or shared across processes (private only)
      WMTTextureInfo private_info = texture_info;
      private_info.options = WMTResourceStorageModePrivate;
      const bool zeroed_compressed_private =
          !pHeap && !pTexture && !(HeapFlags & (D3D12_HEAP_FLAG_CREATE_NOT_ZEROED | D3D12_HEAP_FLAG_SHARED)) &&
          !(texture_info.usage & WMTTextureUsagePixelFormatView) &&
          !memory::Lossy(device_->GetMTLDevice(), private_info) &&
          !device_->GetMTLDevice().supportsFamily(WMTGPUFamilyApple9);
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
        ApplyPlacedTextureUsage(device_, texture_info, format, castable_);
        size_and_align = device_->GetMTLDevice().heapTextureSizeAndAlign(texture_info);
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
      Rc<Texture> storage = new Texture(texture_info, device_->GetMTLDevice());
      WMT::Texture adopted;
      adopted.handle = pTexture ? pTexture->texture : NULL_OBJECT_HANDLE;
      // a small texture's memory is the kernel's to wire quickly, and Metal suballocates it where the device's count
      // shows nothing: only textures of 256 KiB and more are pooled. committed RTs and DSVs without CREATE_NOT_ZEROED
      // are pooled too, with their contents restored before submission
      const bool target = (texture_info.usage & WMTTextureUsageRenderTarget) &&
                          (desc_.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
      bool pooled = poolable_ && !pHeap && !Reserved && !pTexture && planes == 1 &&
                          flags.test(TextureAllocationFlag::CpuInvisible) && !(HeapFlags & D3D12_HEAP_FLAG_SHARED) &&
                          ((HeapFlags & D3D12_HEAP_FLAG_CREATE_NOT_ZEROED) || target) &&
                          !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
      pooled = pooled && device_->GetMTLDevice().heapTextureSizeAndAlign(texture_info).size >= memory::kPoolMinBytes;
      uint64_t reused_size = 0;
      Rc<TextureAllocation> reused = pooled ? device_->TakePooledTexture(texture_info, reused_size) : nullptr;
      // a pooled allocation is in the residency set still
      const bool resident = bool(reused);
      if (reused) {
        std::vector<TextureViewRef> retired;
        storage->rename(std::move(reused), retired);
        // a capture names it by its new owner, or by none
        LabelForCapture(storage->current()->texture().handle, L"");
      } else
        storage->rename(pTexture ? storage->wrap(WMT::Reference<WMT::Texture>(adopted), texture_info, pTexture->flags)
                        : pHeap ? storage->allocate(flags, pHeap->heap, offset) : storage->allocate(flags));
      if (!storage->current()->texture())
        return FAIL(E_OUTOFMEMORY);
      if (pooled) {
        // compression can make the allocation smaller than the heap estimate
        pool_info_ = texture_info;
        pool_size_ = resident ? reused_size : storage->current()->texture().allocatedSize();
        if (pool_size_ < memory::kPoolMinBytes)
          pool_size_ = 0;
        pool_allocation_ = storage->current();
      } else
        pool_size_ = 0;
      if (!pHeap && !resident)
        device_->RegisterResidency(storage->current()->texture());
      if (deferred_format_view && planes == 1 && !plane) {
        cast_twin_eligible_ = true;
        cast_twin_info_ = texture_info;
        cast_twin_info_.usage = WMTTextureUsage(cast_twin_info_.usage | WMTTextureUsagePixelFormatView);
        cast_twin_flags_ = flags;
      }
      storage->centered = desc_.SampleDesc.Quality == DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN;
      storage->paired = texture_info.sample_count < desc_.SampleDesc.Count;
      if (pHeap || Reserved)
        storage->storage = Texture::Storage::Aliasable;
      else if (private_committed && desc_.Flags == D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET &&
               desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && planes == 1 && desc_.DepthOrArraySize == 1 &&
               desc_.MipLevels == 1 && desc_.SampleDesc.Count == 1 &&
               !(HeapFlags & (D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_ALLOW_DISPLAY)))
        storage->storage = Texture::Storage::PrivateColor;
      if (plane)
        texture->chroma = std::move(storage);
      else
        texture = std::move(storage);
      if (resident && !(HeapFlags & D3D12_HEAP_FLAG_CREATE_NOT_ZEROED)) {
        target_clear_ = device_->QueueTargetClear(texture.ptr());
        if (!target_clear_)
          return E_OUTOFMEMORY;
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
    if (FAILED(hr = ValidateTwins(pTexture)))
      return hr;
    if (shared && FAILED(CreateShare()))
      return FAIL(E_FAIL);
    return S_OK;
  };

  // validate BC cross-family casts at Initialize() without allocating twin textures until a cross-family view is made
  HRESULT
  ValidateTwins(const MullionMetalResource *pTexture) {
    MTL_DXGI_FORMAT_DESC own, other;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, own)) || !(own.Flag & MTL_DXGI_FORMAT_BC))
      return S_OK;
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
    if (reserved_ || pTexture || desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || IsCpuVisibleHeap(&heap_props_) ||
        (heap_ && !heap_->private_storage) ||
        (writes && (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))) {
      ERR("D3D12Texture: no twins for casts of a compressed texture that is reserved, not 2D, the CPU's or "
          "simultaneously accessed");
      return FAIL(E_INVALIDARG);
    }
    twin_uncompressed_ = std::move(uncompressed);
    twin_families_ = std::move(families);
    twin_bytes_per_texel_ = own.BytesPerTexel;
    return S_OK;
  }

  // lazily allocate BC twins the first time a cross-family view is created
  HRESULT
  EnsureTwins(DXGI_FORMAT ViewFormat) {
    if (DXGIFormatType(ViewFormat) == DXGIFormatType(desc_.Format))
      return S_OK;
    if (twin_uncompressed_.empty() && twin_families_.empty())
      return S_OK;
    if (twins_allocated_.load(std::memory_order_acquire))
      return S_OK;
    std::lock_guard<mullion::mutex> lock(twins_mutex_);
    if (twins_allocated_.load(std::memory_order_relaxed))
      return S_OK;
    const auto writes = desc_.Flags & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto make = [&](const D3D12_RESOURCE_DESC &desc, std::span<const DXGI_FORMAT> castable) -> Rc<Texture> {
      WMTTextureInfo info{};
      if (FAILED(PopulateWMTTextureInfo(device_, info, desc, ~0u, castable)) ||
          !memory::Admit(device_->GetMTLDevice(), [&] { return device_->GetMTLDevice().heapTextureSizeAndAlign(info).size; }))
        return nullptr;
      Rc<Texture> twin = new Texture(info, device_->GetMTLDevice());
      Flags<TextureAllocationFlag> flags;
      flags.set(TextureAllocationFlag::CpuInvisible);
      twin->rename(twin->allocate(flags));
      if (!twin->current()->texture())
        return nullptr;
      device_->RegisterResidency(twin->current()->texture());
      return twin;
    };
    if (!twin_uncompressed_.empty())
      for (UINT mip = 0; mip < desc_.MipLevels; mip++) {
        auto desc = desc_;
        desc.Format = twin_bytes_per_texel_ == 8 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32G32B32A32_UINT;
        desc.Width = (std::max<UINT64>(desc_.Width >> mip, 1) + 3) / 4;
        desc.Height = (std::max<UINT>(desc_.Height >> mip, 1) + 3) / 4;
        desc.MipLevels = 1;
        desc.Flags = writes;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Alignment = 0;
        if (!texture->blocks.emplace_back(make(desc, twin_uncompressed_)))
          return FAIL(E_OUTOFMEMORY);
      }
    for (auto format : twin_families_) {
      auto desc = desc_;
      desc.Format = format;
      desc.Flags = D3D12_RESOURCE_FLAG_NONE;
      desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
      desc.Alignment = 0;
      std::vector<DXGI_FORMAT> casts;
      std::ranges::copy_if(castable_, std::back_inserter(casts), [&](auto f) { return DXGIFormatType(f) == DXGIFormatType(format); });
      if (!texture->twins.emplace_back(make(desc, casts)))
        return FAIL(E_OUTOFMEMORY);
      twin_formats.push_back(format);
    }
    twins_allocated_.store(true, std::memory_order_release);
    return S_OK;
  }

  // for an uncompressed texture that omitted WMTTextureUsagePixelFormatView to keep lossless compression, redirect
  // cross-family views (or cross-layout views before Apple10) to a lazily allocated cast_twin without ever renaming
  // the main texture
  HRESULT
  ResolveCastTwin(Texture *&tex, DXGI_FORMAT ViewFormat, WMTPixelFormat MetalFormat, bool writable) {
    if (!cast_twin_eligible_)
      return S_OK;
    const bool layout = Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(MetalFormat))) !=
                        Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(tex->pixelFormat())));
    const bool cross_family = DXGIFormatType(ViewFormat) != DXGIFormatType(desc_.Format);
    const bool needs_twin = layout && (cross_family || !device_->GetMTLDevice().supportsFamily(WMTGPUFamilyApple10));
    if (!needs_twin) {
      if (writable)
        tex->main_writable.store(true, std::memory_order_release);
      return S_OK;
    }
    if (!tex->cast_twin) {
      std::lock_guard<mullion::mutex> lock(twins_mutex_);
      if (!tex->cast_twin) {
        if (!memory::Admit(device_->GetMTLDevice(),
                           [&] { return device_->GetMTLDevice().heapTextureSizeAndAlign(cast_twin_info_).size; }))
          return FAIL(E_OUTOFMEMORY);
        Rc<Texture> twin = new Texture(cast_twin_info_, device_->GetMTLDevice());
        twin->rename(twin->allocate(cast_twin_flags_));
        if (!twin->current()->texture())
          return FAIL(E_OUTOFMEMORY);
        device_->RegisterResidency(twin->current()->texture());
        twin->cast_owner = tex;
        tex->cast_twin = std::move(twin);
      }
    }
    if (writable)
      tex->cast_twin_writable.store(true, std::memory_order_release);
    tex = tex->cast_twin.ptr();
    return S_OK;
  }

  // the texture a view of `Format` is of: a twin of its compressed family, or the texture itself (MakeTwins)
  Texture *
  ViewOf(Texture *texture, DXGI_FORMAT Format) const {
    for (size_t i = 0; i < twin_formats.size(); i++)
      if (DXGIFormatType(twin_formats[i]) == DXGIFormatType(Format))
        return texture->twins[i].ptr();
    return texture;
  }

  // whether a view of `Format` is of the blocks (MakeTwins)
  bool
  OfBlocks(DXGI_FORMAT Format) const {
    return !texture->blocks.empty() && DXGIFormatType(Format) != DXGIFormatType(desc_.Format) &&
           std::ranges::none_of(twin_formats, [&](auto f) { return DXGIFormatType(f) == DXGIFormatType(Format); });
  }

  // a view of `desc` of the texture, or of its blocks, which `texture` then becomes: an uncompressed view of a
  // compressed texture has one mip and one slice (VulkanOn12, Format List Casting)
  HRESULT
  MakeView(Texture *&texture, TextureViewKey &View, TextureViewDescriptor &desc, bool blocks) const {
    if (blocks) {
      if (desc.miplevelCount != 1 || desc.arraySize != 1 || desc.firstMiplevel >= texture->blocks.size())
        return FAIL(E_INVALIDARG);
      texture = texture->blocks[desc.firstMiplevel].ptr();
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
    Rc<Texture> planes = new Texture(info, device_->GetMTLDevice());
    Flags<TextureAllocationFlag> flags;
    flags.set(TextureAllocationFlag::CpuInvisible);
    planes->rename(planes->allocate(flags));
    if (!planes->current()->texture())
      return FAIL(E_OUTOFMEMORY);
    device_->RegisterResidency(planes->current()->texture());
    planes->plane_count = desc_.SampleDesc.Count;
    planes->centered = texture->centered;
    planes->paired = texture->paired;
    texture->planes = std::move(planes);
    return S_OK;
  }

  // Opens a share another texture made, from Direct3D 12, Direct3D 11 or another process: its Metal texture from the
  // registered port, and the share's object held through `carried` or its name.
  HRESULT
  InitializeShared(const SharedTextureData &data, HANDLE carried) {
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
    mach_port_t mach_port = 0;
    if (!WMTBootstrapLookUp(data.mach_port_name, &mach_port)) {
      ERR("D3D12Texture: a shared texture's Metal port is gone");
      return FAIL(E_INVALIDARG);
    }
    WMT::SharedNameHold hold(data.mach_port_name);
    Rc<Texture> storage = new Texture(texture_info, device_->GetMTLDevice());
    auto allocation = storage->import(mach_port);
    if (!allocation || !allocation->texture())
      return FAIL(E_FAIL);
    hold.keep(allocation->texture().handle);
    storage->rename(std::move(allocation));
    device_->RegisterResidency(storage->current()->texture());
    storage->centered = desc_.SampleDesc.Quality == DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN;
    storage->paired = texture_info.sample_count < desc_.SampleDesc.Count;
    texture = std::move(storage);

    auto share = std::make_unique<D3D12TextureShare>();
    share->data = data;
    // the share's object, by its name, or the caller's handle where no name resolves it
    share->named_mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, data.mapping_name);
    if (!share->named_mapping && carried)
      DuplicateHandle(
          GetCurrentProcess(), carried, GetCurrentProcess(), &share->named_mapping, 0, FALSE, DUPLICATE_SAME_ACCESS
      );
    if (share->named_mapping)
      share->carrier = static_cast<SharedTextureCarrier *>(
          MapViewOfFile(share->named_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedTextureCarrier))
      );
    if (share->carrier && share->carrier->data.published_name[0])
      share->published_name = OpenFileMappingW(FILE_MAP_READ, FALSE, share->carrier->data.published_name);
    share_ = std::move(share);
    return S_OK;
  }

  HRESULT
  CreateSharedHandle(const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle) override {
    if (!share_ || !share_->named_mapping)
      return E_NOTIMPL;
    // "Currently the only value this parameter accepts is GENERIC_ALL" (ID3D12Device::CreateSharedHandle, Access)
    if (access != GENERIC_ALL)
      return E_INVALIDARG;
    // "The name is limited to MAX_PATH characters" (ID3D12Device::CreateSharedHandle, Name)
    if (name && wcslen(name) > MAX_PATH)
      return E_INVALIDARG;
    // a name is published as a mapping of the share's identity, as Direct3D 11 does (d3d11_texture_device.cpp), so
    // that OpenSharedHandleByName and OpenSharedResourceByName find the share: "Creation fails if the name is already
    // used" (IDXGIResource1::CreateSharedHandle)
    if (name && !share_->published_name && share_->carrier) {
      swprintf(share_->carrier->data.published_name, MAX_PATH + 1, L"%s", name);
      swprintf(share_->data.published_name, MAX_PATH + 1, L"%s", name);
      SECURITY_ATTRIBUTES internal = {sizeof(internal), nullptr, FALSE};
      if (attributes)
        internal = *attributes;
      internal.bInheritHandle = FALSE;
      HANDLE published =
          CreateFileMappingW(INVALID_HANDLE_VALUE, &internal, PAGE_READWRITE, 0, sizeof(SharedTextureData), name);
      if (!published)
        return E_FAIL;
      if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(published);
        return DXGI_ERROR_NAME_ALREADY_EXISTS;
      }
      void *view = MapViewOfFile(published, FILE_MAP_WRITE, 0, 0, sizeof(SharedTextureData));
      if (!view) {
        CloseHandle(published);
        return E_FAIL;
      }
      memcpy(view, &share_->data, sizeof(SharedTextureData));
      UnmapViewOfFile(view);
      share_->published_name = published;
    }
    // a handle to the share's own object, inherited or not as the caller asked
    BOOL inherit = attributes ? attributes->bInheritHandle : FALSE;
    if (!DuplicateHandle(
            GetCurrentProcess(), share_->named_mapping, GetCurrentProcess(), handle, 0, inherit, DUPLICATE_SAME_ACCESS
        ))
      return E_FAIL;
    return S_OK;
  }

  ~MTLD3D12Texture() {
    const bool pool = pool_size_ && texture && !texture->chroma && texture->current() == pool_allocation_;
    auto clear = target_clear_ ? device_->ReleaseTargetClear(target_clear_) : 0;
    EndAfterWorkInFlight(device_, [device = device_, texture = std::move(texture), pool, info = pool_info_,
                                   size = pool_size_, clear] {
      if (clear)
        device->RetireTargetClear(clear);
      // the textures made for it alone (MakePlanes, MakeTwins), a twin of which may be missing where making it failed
      if (texture) {
        if (texture->planes)
          device->UnregisterResidency(texture->planes->current()->texture());
        if (texture->cast_twin)
          device->UnregisterResidency(texture->cast_twin->current()->texture());
        for (auto *side : {&texture->blocks, &texture->twins})
          for (auto &twin : *side)
            if (twin)
              device->UnregisterResidency(twin->current()->texture());
      }
      if (pool && device->PoolTexture(info, Rc<TextureAllocation>(texture->current()), size))
        return;
      for (auto storage = texture.ptr(); storage; storage = storage->chroma.ptr())
        if (storage->current() && !storage->current()->flags().test(TextureAllocationFlag::AllocatedOnHeap))
          device->UnregisterResidency(storage->current()->texture());
    });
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

  virtual HRESULT STDMETHODCALLTYPE
  WriteToSubresource(
      UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch, UINT SrcSlicePitch
  ) {
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      SrcSlicePitch = 0;
    if ((desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || desc_.SampleDesc.Count != 1 ||
        (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.MipLevels > 1))
      return FAIL(E_INVALIDARG);
    uint32_t Level = 0, Slice = 0, Plane = 0;
    DecomposeSubresource(desc_, DstSubresource, &Level, &Slice, &Plane);
    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, Format)) ||
        !std::has_single_bit(Format.BytesPerTexel))
      return FAIL(E_INVALIDARG);
    if (Plane >= Format.PlanarCount || (Plane && !(Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)) ||
        !IsCpuVisibleHeap(&heap_props_))
      return FAIL(E_INVALIDARG);
    auto storage = texture->plane(Plane);
    D3D12_BOX full_box = GetResourceExtent(desc_, Level);
    full_box.right = std::max(1u, storage->width() >> Level);
    full_box.bottom = std::max(1u, storage->height() >> Level);
    // D3D11.3 19.5.1 defines BC regions in full 4-texel blocks, including the physical extent of small mips.
    constexpr UINT block_width = 4;
    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      full_box.right = align(full_box.right, block_width);
      full_box.bottom = align(full_box.bottom, block_width);
    }
    D3D12_BOX box = pDstBox ? *pDstBox : full_box;

    if (!IsD3D12BoxInBounds(box, full_box))
      return FAIL(E_INVALIDARG);

    if (box.left == box.right || box.top == box.bottom || box.front == box.back)
      return S_OK;

    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      if ((box.left | box.right | box.top | box.bottom) & (block_width - 1))
        return FAIL(E_INVALIDARG);
      box.right = std::min(box.right, std::max(1u, storage->width() >> Level));
      box.bottom = std::min(box.bottom, std::max(1u, storage->height() >> Level));
    }

    storage->current()->texture().replaceRegion(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, Level,
        Slice, pSrcData, SrcRowPitch, SrcSlicePitch
    );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstSlicePitch, UINT SrcSubresource, const D3D12_BOX *pSrcBox
  ) {
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      DstSlicePitch = 0;
    if ((desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || desc_.SampleDesc.Count != 1 ||
        (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.MipLevels > 1))
      return FAIL(E_INVALIDARG);
    uint32_t Level = 0, Slice = 0, Plane = 0;
    DecomposeSubresource(desc_, SrcSubresource, &Level, &Slice, &Plane);
    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, Format)) ||
        !std::has_single_bit(Format.BytesPerTexel))
      return FAIL(E_INVALIDARG);
    if (Plane >= Format.PlanarCount || (Plane && !(Format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)) ||
        !IsCpuVisibleHeap(&heap_props_))
      return FAIL(E_INVALIDARG);
    auto storage = texture->plane(Plane);
    D3D12_BOX full_box = GetResourceExtent(desc_, Level);
    full_box.right = std::max(1u, storage->width() >> Level);
    full_box.bottom = std::max(1u, storage->height() >> Level);
    // D3D11.3 19.5.1 defines BC regions in full 4-texel blocks, including the physical extent of small mips.
    constexpr UINT block_width = 4;
    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      full_box.right = align(full_box.right, block_width);
      full_box.bottom = align(full_box.bottom, block_width);
    }
    D3D12_BOX box = pSrcBox ? *pSrcBox : full_box;

    if (!IsD3D12BoxInBounds(box, full_box))
      return FAIL(E_INVALIDARG);

    if (box.left == box.right || box.top == box.bottom || box.front == box.back)
      return S_OK;

    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      if ((box.left | box.right | box.top | box.bottom) & (block_width - 1))
        return FAIL(E_INVALIDARG);
      box.right = std::min(box.right, std::max(1u, storage->width() >> Level));
      box.bottom = std::min(box.bottom, std::max(1u, storage->height() >> Level));
    }

    storage->current()->texture().getBytes(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, Level,
        Slice, pDstData, DstRowPitch, DstSlicePitch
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

  // whether mips [mip, mip + mips) and array slices [slice, slice + slices) are the texture's, a count of ~0u being
  // the rest. a view of others is refused: Metal has no such view to make, and the fields a view keeps them in are
  // narrower than the description's
  bool
  Holds(UINT mip, UINT mips, UINT slice = 0, UINT slices = 1) const {
    const UINT levels = desc_.MipLevels,
               layers = desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc_.DepthOrArraySize;
    return mip < levels && (mips == ~0u || (mips && mips <= levels - mip)) && slices &&
           WithinSlices(slice, slices == ~0u ? layers - slice : slices, layers);
  }

  // a view in `format` of `size` slices from `first` of the planes, which `texture` becomes
  static TextureViewKey
  PlanesView(Texture *&texture, WMTPixelFormat format, UINT first, UINT size) {
    texture = texture->planes.ptr();
    TextureViewDescriptor desc;
    desc.format = format;
    desc.type = WMTTextureType2DArray;
    desc.firstMiplevel = 0;
    desc.miplevelCount = 1;
    desc.firstArraySlice = first * texture->plane_count;
    desc.arraySize = size * texture->plane_count;
    return texture->createView(desc);
  }

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_SHADER_RESOURCE_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    UINT plane = ViewDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D ? ViewDesc.Texture2D.PlaneSlice
                 : ViewDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                     ? ViewDesc.Texture2DArray.PlaneSlice : 0;
    auto texture = this->texture->plane(plane);
    if (this->texture->chroma) {
      if (plane >= 2 || (plane ? ViewDesc.Format != DXGI_FORMAT_R8G8_UNORM && ViewDesc.Format != DXGI_FORMAT_R8G8_UINT
                              : ViewDesc.Format != DXGI_FORMAT_R8_UNORM && ViewDesc.Format != DXGI_FORMAT_R8_UINT))
        return FAIL(E_INVALIDARG);
    }
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr) || (!this->texture->chroma && !Views(ViewDesc.Format)))
      return FAILED(hr) ? hr : FAIL(E_INVALIDARG);
    // a cast Metal has no view of is a view of a twin, an uncompressed one of the blocks (EnsureTwins)
    if (FAILED(hr = EnsureTwins(ViewDesc.Format)))
      return hr;
    texture = ViewOf(texture, ViewDesc.Format);
    const bool blocks = OfBlocks(ViewDesc.Format);
    if (blocks && ViewDesc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D && ViewDesc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
      return FAIL(E_INVALIDARG);

    view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, metal_format.PixelFormat);
    if (texture->pixelFormat() == WMTPixelFormatDepth32Float || texture->pixelFormat() == WMTPixelFormatDepth16Unorm) {
      view_descriptor.format = EncodeComponentMapping(
          ViewDesc.Shader4ComponentMapping, WMTPixelFormat(texture->pixelFormat() | WMTPixelFormatR001Swizzle));
    }
    if (!blocks && FAILED(hr = ResolveCastTwin(texture, ViewDesc.Format, view_descriptor.format, false)))
      return hr;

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

    switch (ViewDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      if (!Holds(ViewDesc.Texture1D.MostDetailedMip, ViewDesc.Texture1D.MipLevels))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MostDetailedMip;
      if (ViewDesc.Texture1D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture1DArray.MostDetailedMip, ViewDesc.Texture1DArray.MipLevels, ViewDesc.Texture1DArray.FirstArraySlice, ViewDesc.Texture1DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MostDetailedMip;
      if (ViewDesc.Texture1DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      if (!Holds(ViewDesc.Texture2D.MostDetailedMip, ViewDesc.Texture2D.MipLevels))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MostDetailedMip;
      if (ViewDesc.Texture2D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
        return hr;
      ResourceMinLODClamp = ViewDesc.Texture2D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture2DArray.MostDetailedMip, ViewDesc.Texture2DArray.MipLevels, ViewDesc.Texture2DArray.FirstArraySlice, ViewDesc.Texture2DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MostDetailedMip;
      if (ViewDesc.Texture2DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
        return hr;
      ResourceMinLODClamp = ViewDesc.Texture2DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBE: {
      view_descriptor.type = WMTTextureTypeCube; // FIXME: lowering to cube array
      if (!Holds(ViewDesc.TextureCube.MostDetailedMip, ViewDesc.TextureCube.MipLevels, 0, 6))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.TextureCube.MostDetailedMip;
      if (ViewDesc.TextureCube.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCube.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCube.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 6;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCube.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
      view_descriptor.type = WMTTextureTypeCubeArray;
      if (!Holds(ViewDesc.TextureCubeArray.MostDetailedMip, ViewDesc.TextureCubeArray.MipLevels, ViewDesc.TextureCubeArray.First2DArrayFace, ViewDesc.TextureCubeArray.NumCubes == ~0u ? ~0u : ViewDesc.TextureCubeArray.NumCubes * 6))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.TextureCubeArray.MostDetailedMip;
      if (ViewDesc.TextureCubeArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCubeArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCubeArray.MipLevels;
      // the cubes from the face the view starts at: as many as asked, or the whole ones that are left
      const UINT faces = 6;
      view_descriptor.firstArraySlice = ViewDesc.TextureCubeArray.First2DArrayFace;
      if (ViewDesc.TextureCubeArray.NumCubes == ~0u)
        view_descriptor.arraySize = (desc_.DepthOrArraySize - ViewDesc.TextureCubeArray.First2DArrayFace) / faces * faces;
      else
        view_descriptor.arraySize = ViewDesc.TextureCubeArray.NumCubes * faces;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCubeArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
      if (texture->planes) {
        View = PlanesView(texture, view_descriptor.format, 0, 1);
        break;
      }
      view_descriptor.type = texture->sampleCount() == 1 ? WMTTextureType2D : WMTTextureType2DMultisample;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
      if (!Holds(0, 1, ViewDesc.Texture2DMSArray.FirstArraySlice, ViewDesc.Texture2DMSArray.ArraySize))
        return FAIL(E_INVALIDARG);
      auto first = ViewDesc.Texture2DMSArray.FirstArraySlice;
      auto size = ViewDesc.Texture2DMSArray.ArraySize == ~0u ? desc_.DepthOrArraySize - first
                                                             : ViewDesc.Texture2DMSArray.ArraySize;
      if (texture->planes) {
        View = PlanesView(texture, view_descriptor.format, first, size);
        break;
      }
      view_descriptor.type = texture->sampleCount() == 1 ? WMTTextureType2DArray : WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = first;
      view_descriptor.arraySize = size;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      if (!Holds(ViewDesc.Texture3D.MostDetailedMip, ViewDesc.Texture3D.MipLevels))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MostDetailedMip;
      if (ViewDesc.Texture3D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture3D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture3D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture3D.ResourceMinLODClamp;
      break;
    }
    default:
      return FAIL(E_INVALIDARG);
    }

    // into the view's mip numbering, keeping the fraction (D3D12_TEX2D_SRV: a clamp of 0.5 is not 0)
    ResourceMinLODClamp -= view_descriptor.firstMiplevel;
    // a clamp past the view's last mip removes every mip of the view (D3D11.3 5.8.5), and a load of any reads zeros:
    // Windows has that with the clamp counted in 256ths, rounded (vkd3d-proton, test_view_min_lod). the count of the
    // view's mips stands for such a clamp: every mip is below it
    if (std::floor(ResourceMinLODClamp * 256 + 0.5f) > (view_descriptor.miplevelCount - 1) * 256.0f)
      ResourceMinLODClamp = view_descriptor.miplevelCount;

    return Heap->AddShaderResourceView(
        Index, texture, View, ResourceMinLODClamp, BorderColorRange(metal_format),
        ViewDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
            ViewDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
    );
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    HRESULT hr;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    UINT plane = ViewDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D ? ViewDesc.Texture2D.PlaneSlice
                 : ViewDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY
                     ? ViewDesc.Texture2DArray.PlaneSlice : 0;
    auto texture = this->texture->plane(plane);
    if (this->texture->chroma) {
      if (plane >= 2 || (plane ? ViewDesc.Format != DXGI_FORMAT_R8G8_UNORM && ViewDesc.Format != DXGI_FORMAT_R8G8_UINT
                              : ViewDesc.Format != DXGI_FORMAT_R8_UNORM && ViewDesc.Format != DXGI_FORMAT_R8_UINT))
        return FAIL(E_INVALIDARG);
    }
    TextureViewKey View = texture->fullView;
    UINT FirstWSlice = 0, WSize = 0; // the W range of a 3D view

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    const bool r32 = ViewDesc.Format == DXGI_FORMAT_R32_UINT || ViewDesc.Format == DXGI_FORMAT_R32_SINT ||
                     ViewDesc.Format == DXGI_FORMAT_R32_FLOAT;
    if (FAILED(hr) || !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        (!this->texture->chroma && !Views(ViewDesc.Format) && !(r32 && CastsToR32UnorderedAccess(desc_.Format)))) {
      WARN("CreateUnorderedAccessView: format ", ViewDesc.Format, ", dimension ", ViewDesc.ViewDimension,
           " of a texture of format ", desc_.Format, ", flags ", desc_.Flags);
      return FAILED(hr) ? hr : FAIL(E_INVALIDARG);
    }
    // a cast Metal has no view of is a view of a twin, an uncompressed one of the blocks (EnsureTwins)
    if (FAILED(hr = EnsureTwins(ViewDesc.Format)))
      return hr;
    texture = ViewOf(texture, ViewDesc.Format);
    const bool blocks = OfBlocks(ViewDesc.Format);
    if (blocks && ViewDesc.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D && ViewDesc.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2DARRAY)
      return FAIL(E_INVALIDARG);

    view_descriptor.format = metal_format.PixelFormat;
    if (!blocks && FAILED(hr = ResolveCastTwin(texture, ViewDesc.Format, view_descriptor.format, true)))
      return hr;

    switch (ViewDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      if (!Holds(ViewDesc.Texture1D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2DArray; // as every declaration reads it (lowering_texture_to_array)
      if (!Holds(ViewDesc.Texture2D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
        return hr;
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture1DArray.MipSlice, 1, ViewDesc.Texture1DArray.FirstArraySlice, ViewDesc.Texture1DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture2DArray.MipSlice, 1, ViewDesc.Texture2DArray.FirstArraySlice, ViewDesc.Texture2DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
        return hr;
      break;
    }
    case UAV_DIMENSION_TEXTURE2DMS:
    case UAV_DIMENSION_TEXTURE2DMSARRAY: {
      if (!texture->planes)
        return FAIL(E_INVALIDARG);
      UINT first = 0, size = 1;
      if (ViewDesc.ViewDimension == UAV_DIMENSION_TEXTURE2DMSARRAY) {
        auto &array = reinterpret_cast<const TEX2DMS_ARRAY_UAV &>(ViewDesc.Texture2D);
        if (!Holds(0, 1, array.FirstArraySlice, array.ArraySize))
          return FAIL(E_INVALIDARG);
        first = array.FirstArraySlice;
        size = array.ArraySize == ~0u ? desc_.DepthOrArraySize - first : array.ArraySize;
      }
      View = PlanesView(texture, view_descriptor.format, first, size);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      if (!Holds(ViewDesc.Texture3D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      auto depth = std::max(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      FirstWSlice = ViewDesc.Texture3D.FirstWSlice;
      WSize = ViewDesc.Texture3D.WSize == ~0u ? depth - FirstWSlice : ViewDesc.Texture3D.WSize;
      if (!WSize || !WithinSlices(FirstWSlice, WSize, depth))
        return FAIL(E_INVALIDARG);
      break;
    }
    default:
      return FAIL(E_INVALIDARG);
    }

    return Heap->AddUnorderedAccessView(Index, texture, View, FirstWSlice, WSize);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_RENDER_TARGET_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    UINT plane = ViewDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ? ViewDesc.Texture2D.PlaneSlice
                 : ViewDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY
                     ? ViewDesc.Texture2DArray.PlaneSlice : 0;
    auto texture = this->texture->plane(plane);
    if (this->texture->chroma) {
      if (plane >= 2 || (plane ? ViewDesc.Format != DXGI_FORMAT_R8G8_UNORM && ViewDesc.Format != DXGI_FORMAT_R8G8_UINT
                              : ViewDesc.Format != DXGI_FORMAT_R8_UNORM && ViewDesc.Format != DXGI_FORMAT_R8_UINT))
        return FAIL(E_INVALIDARG);
    }
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr) || (!this->texture->chroma && !Views(ViewDesc.Format)))
      return FAILED(hr) ? hr : FAIL(E_INVALIDARG);
    // a cast Metal has no view of is a view of a twin, an uncompressed one of the blocks (EnsureTwins)
    if (FAILED(hr = EnsureTwins(ViewDesc.Format)))
      return hr;
    texture = ViewOf(texture, ViewDesc.Format);
    const bool blocks = OfBlocks(ViewDesc.Format);
    if (blocks && ViewDesc.ViewDimension != D3D12_RTV_DIMENSION_TEXTURE2D && ViewDesc.ViewDimension != D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
      return FAIL(E_INVALIDARG);

    // a swizzled view is read only: an attachment stores the channels as they are (RenderTargetChannels)
    view_descriptor.format = WMTPixelFormat(ORIGINAL_FORMAT(metal_format.PixelFormat));
    if (!blocks && FAILED(hr = ResolveCastTwin(texture, ViewDesc.Format, view_descriptor.format, true)))
      return hr;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = 0;

    switch (ViewDesc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      if (!Holds(ViewDesc.Texture1D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture1DArray.MipSlice, 1, ViewDesc.Texture1DArray.FirstArraySlice, ViewDesc.Texture1DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize == ~0u
                                      ? texture->arrayLength() - ViewDesc.Texture1DArray.FirstArraySlice
                                      : ViewDesc.Texture1DArray.ArraySize;
      if (!WithinSlices(view_descriptor.firstArraySlice, view_descriptor.arraySize, texture->arrayLength()))
        return FAIL(E_INVALIDARG);
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2D: {
      if (ViewDesc.Texture2D.PlaneSlice && !this->texture->chroma)
        return FAIL(E_INVALIDARG);
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      if (!Holds(ViewDesc.Texture2D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
        return hr;
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: {
      if (ViewDesc.Texture2DArray.PlaneSlice && !this->texture->chroma)
        return FAIL(E_INVALIDARG);
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture2DArray.MipSlice, 1, ViewDesc.Texture2DArray.FirstArraySlice, ViewDesc.Texture2DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize == ~0u
                                      ? texture->arrayLength() - ViewDesc.Texture2DArray.FirstArraySlice
                                      : ViewDesc.Texture2DArray.ArraySize;
      if (!WithinSlices(view_descriptor.firstArraySlice, view_descriptor.arraySize, texture->arrayLength()))
        return FAIL(E_INVALIDARG);
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      if (FAILED(hr = MakeView(texture, View, view_descriptor, blocks)))
        return hr;
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      if (!Holds(0, 1, ViewDesc.Texture2DMSArray.FirstArraySlice, ViewDesc.Texture2DMSArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      view_descriptor.arraySize = ViewDesc.Texture2DMSArray.ArraySize == ~0u
                                      ? texture->arrayLength() - ViewDesc.Texture2DMSArray.FirstArraySlice
                                      : ViewDesc.Texture2DMSArray.ArraySize;
      if (!WithinSlices(view_descriptor.firstArraySlice, view_descriptor.arraySize, texture->arrayLength()))
        return FAIL(E_INVALIDARG);
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      if (!Holds(ViewDesc.Texture3D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      // -1 is the W slices from FirstWSlice to the end of the mip (D3D12_TEX3D_RTV)
      auto ArraySize = std::max<UINT16>(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      RenderTargetDesc.DepthPlane = ViewDesc.Texture3D.FirstWSlice;
      RenderTargetDesc.RenderTargetArrayLength =
          ViewDesc.Texture3D.WSize == ~0u ? ArraySize - ViewDesc.Texture3D.FirstWSlice : ViewDesc.Texture3D.WSize;
      if (!WithinSlices(ViewDesc.Texture3D.FirstWSlice, RenderTargetDesc.RenderTargetArrayLength, ArraySize))
        return FAIL(E_INVALIDARG);
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return FAIL(E_INVALIDARG);
    }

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
    HRESULT hr;
    D3D12_DEPTH_STENCIL_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr) || !(desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        DXGIFormatType(ViewDesc.Format) != DXGIFormatType(desc_.Format))
      return FAILED(hr) ? hr : FAIL(E_INVALIDARG);
    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = ViewDesc.Flags;
    RenderTargetDesc.DepthFormat = ViewDesc.Format;

    switch (ViewDesc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      if (!Holds(ViewDesc.Texture1D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture1DArray.MipSlice, 1, ViewDesc.Texture1DArray.FirstArraySlice, ViewDesc.Texture1DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize == ~0u
                                      ? texture->arrayLength() - ViewDesc.Texture1DArray.FirstArraySlice
                                      : ViewDesc.Texture1DArray.ArraySize;
      if (!WithinSlices(view_descriptor.firstArraySlice, view_descriptor.arraySize, texture->arrayLength()))
        return FAIL(E_INVALIDARG);
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      if (!Holds(ViewDesc.Texture2D.MipSlice, 1))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      if (!Holds(ViewDesc.Texture2DArray.MipSlice, 1, ViewDesc.Texture2DArray.FirstArraySlice, ViewDesc.Texture2DArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize == ~0u
                                      ? texture->arrayLength() - ViewDesc.Texture2DArray.FirstArraySlice
                                      : ViewDesc.Texture2DArray.ArraySize;
      if (!WithinSlices(view_descriptor.firstArraySlice, view_descriptor.arraySize, texture->arrayLength()))
        return FAIL(E_INVALIDARG);
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      if (!Holds(0, 1, ViewDesc.Texture2DMSArray.FirstArraySlice, ViewDesc.Texture2DMSArray.ArraySize))
        return FAIL(E_INVALIDARG);
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      view_descriptor.arraySize = ViewDesc.Texture2DMSArray.ArraySize == ~0u
                                      ? texture->arrayLength() - ViewDesc.Texture2DMSArray.FirstArraySlice
                                      : ViewDesc.Texture2DMSArray.ArraySize;
      if (!WithinSlices(view_descriptor.firstArraySlice, view_descriptor.arraySize, texture->arrayLength()))
        return FAIL(E_INVALIDARG);
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return FAIL(E_INVALIDARG);
    }

    RenderTargetDesc.Texture = texture.ptr();
    RenderTargetDesc.View = View;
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
  texture->poolable_ = !pBufferRefs && !pTexture;
  HRESULT hr = texture->Initialize(pHeapProps, HeapFlags, pDesc, InitialState, nullptr, 0, false, pTexture, Castable);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

static bool
SameTexture(const WMTTextureInfo &a, const WMTTextureInfo &b) {
  return a.pixel_format == b.pixel_format && a.width == b.width && a.height == b.height && a.depth == b.depth &&
         a.array_length == b.array_length && a.type == b.type && a.mipmap_level_count == b.mipmap_level_count &&
         a.sample_count == b.sample_count && a.usage == b.usage && a.options == b.options &&
         a.placement_sparse_page_size == b.placement_sparse_page_size;
}

uint64_t
MTLD3D12Device::QueueTargetClear(Texture *texture) {
  try {
    std::lock_guard lock(target_lock_);
    auto last = pending_targets_.empty() ? targets_captured_ : std::max(targets_captured_, pending_targets_.rbegin()->first);
    auto version = last + 1;
    if (version == UINT64_MAX)
      return 0;
    pending_targets_.emplace_hint(pending_targets_.end(), version, texture);
    target_snapshot_.store(UINT64_MAX, std::memory_order_release);
    return version;
  } catch (const std::bad_alloc &) {
    return 0;
  }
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

std::pair<WMT::SharedEvent, uint64_t>
MTLD3D12Device::ClearTargets(uint64_t through) {
  std::lock_guard lock(target_lock_);
  // an earlier submission on another queue may have already initialized this batch
  auto next = pending_targets_.upper_bound(through);
  if (next != pending_targets_.begin()) {
    // a separate queue keeps unrelated application fence waits out of initialization
    if (!target_queue_)
      target_queue_ = GetMTLDevice().newCommandQueue(kResourceInitializerChunks);
    if (!target_event_)
      target_event_ = GetMTLDevice().newSharedEvent();
    if (!target_queue_ || !target_event_)
      throw std::bad_alloc();
    auto commands = target_queue_.commandBuffer();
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
        auto encoder = commands.renderCommandEncoder(info);
        if (!encoder)
          throw std::bad_alloc();
        encoder.endEncoding();
      }
    }
    if (FAILED(RemovedReason()))
      return {};
    // a later batch must not signal past a failed one before its completion handler wakes the queues.
    if (targets_submitted_)
      commands.encodeWaitForEvent(target_event_, targets_submitted_);
    commands.commitSignaling(target_event_, through);
    targets_submitted_ = through;
    pending_targets_.erase(pending_targets_.begin(), next);
  }
  return {target_event_, targets_submitted_};
}

Rc<TextureAllocation>
MTLD3D12Device::TakePooledTexture(const WMTTextureInfo &info, uint64_t &size) {
  if (!texture_pool_oldest_.load(std::memory_order_relaxed))
    return nullptr;
  std::lock_guard<mullion::mutex> lock(texture_pool_lock_);
  // the latest given back, as the one an application releasing and making a set of targets again wants
  for (auto entry = texture_pool_.rbegin(); entry != texture_pool_.rend(); entry++)
    if (SameTexture(entry->info, info)) {
      Rc<TextureAllocation> allocation = std::move(entry->allocation);
      size = entry->size;
      texture_pool_bytes_ -= entry->size;
      PooledMemory(-int64_t(entry->size));
      texture_pool_.erase(std::next(entry).base());
      texture_pool_oldest_.store(texture_pool_.empty() ? 0 : texture_pool_.front().at, std::memory_order_relaxed);
      return allocation;
    }
  return nullptr;
}

bool
MTLD3D12Device::PoolTexture(const WMTTextureInfo &info, Rc<TextureAllocation> &&allocation, uint64_t size) {
  if (memory::Governing())
    return false;
  std::vector<Rc<TextureAllocation>> freed;
  {
    std::lock_guard<mullion::mutex> lock(texture_pool_lock_);
    if (!texture_pool_limit_)
      texture_pool_limit_ = memory::TexturePoolLimit(GetMTLDevice());
    if (size > texture_pool_limit_)
      return false;
    try {
      if (texture_pool_bytes_ + size > texture_pool_limit_)
        freed.reserve(texture_pool_.size());
      texture_pool_.emplace_back(info, std::move(allocation), size, std::max<uint64_t>(GetTickCount64(), 1));
    } catch (const std::bad_alloc &) {
      return false;
    }
    const auto previous = texture_pool_bytes_;
    texture_pool_bytes_ += size;
    while (texture_pool_bytes_ > texture_pool_limit_) {
      texture_pool_bytes_ -= texture_pool_.front().size;
      freed.push_back(std::move(texture_pool_.front().allocation));
      texture_pool_.pop_front();
    }
    PooledMemory(int64_t(texture_pool_bytes_) - int64_t(previous));
    texture_pool_oldest_.store(texture_pool_.front().at, std::memory_order_relaxed);
  }
  for (auto &allocation : freed)
    UnregisterResidency(allocation->texture());
  return true;
}

void
MTLD3D12Device::AgeTexturePool(uint64_t age) {
  std::vector<Rc<TextureAllocation>> freed;
  decltype(texture_pool_) drained;
  {
    std::lock_guard<mullion::mutex> lock(texture_pool_lock_);
    if (texture_pool_.empty())
      return;
    const auto previous = texture_pool_bytes_;
    if (age) {
      const auto now = GetTickCount64();
      try {
        while (!texture_pool_.empty() && now - texture_pool_.front().at > age) {
          freed.push_back(std::move(texture_pool_.front().allocation));
          texture_pool_bytes_ -= texture_pool_.front().size;
          texture_pool_.pop_front();
        }
      } catch (const std::bad_alloc &) {
        age = 0;
      }
    }
    // a retry or a failed partial eviction must not allocate to release the remaining textures
    if (!age) {
      drained.swap(texture_pool_);
      texture_pool_bytes_ = 0;
    }
    PooledMemory(-int64_t(previous - texture_pool_bytes_));
    texture_pool_oldest_.store(texture_pool_.empty() ? 0 : texture_pool_.front().at, std::memory_order_relaxed);
  }
  for (auto &allocation : freed)
    UnregisterResidency(allocation->texture());
  for (auto &entry : drained)
    UnregisterResidency(entry.allocation->texture());
}

HRESULT
OpenSharedTexture(MTLD3D12Device *pDevice, HANDLE handle, REFIID riid, void **ppResource) {
  if (!env::metalVR())
    return S_FALSE;
  SharedTextureData data{};
  void *view = handle ? MapViewOfFile(handle, FILE_MAP_READ, 0, 0, sizeof(SharedTextureData)) : nullptr;
  if (!view)
    return S_FALSE;
  memcpy(&data, view, sizeof(data));
  UnmapViewOfFile(view);
  if (memcmp(data.tag, shared_texture_tag, sizeof(shared_texture_tag)))
    return S_FALSE;
  if (data.mach_port_name[sizeof(data.mach_port_name) - 1] || data.dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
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
