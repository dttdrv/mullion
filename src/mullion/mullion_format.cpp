#include "ftl.hpp"
#include "mullion_format.hpp"
#include "mullion_swizzled_format.h"
#include "dxgi.h"
#include "d3d11.h"
#include <cassert>
#include <cmath>
#include <cfloat>
#include <cstdint>
#include <initializer_list>

namespace mullion {

WMTPixelFormat
ConvertSwapChainFormat(DXGI_FORMAT format) {
  switch (uint32_t(format)) {
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    return WMTPixelFormatBGRA8Unorm_sRGB;
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM:
    return WMTPixelFormatBGRA8Unorm;
  // the layer's order need not be the buffer's, as the frame is drawn into it: WindowServer shows a BGR10A2 layer
  // directly on the display, and composites an RGB10A2 one
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case MULLION_FORMAT_B10G10R10A2_UNORM:
    return WMTPixelFormatBGR10A2Unorm;
  case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    return WMTPixelFormatBGR10_XR;
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return WMTPixelFormatRGBA16Float;
  default:
    return WMTPixelFormatInvalid;
  }
}

bool
IsFlipSwapChainFormat(DXGI_FORMAT format) {
  // DXGI_SWAP_CHAIN_DESC1, Remarks: these four formats are permitted for flip-model back buffers
  switch (format) {
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
    return true;
  default:
    return false;
  }
}

namespace {

constexpr auto default_capabilities = [] {
  using enum FormatCapability;
  constexpr auto read_write = TextureBufferRead | TextureBufferWrite;
  constexpr auto buffer = read_write | TextureBufferReadWrite;
  constexpr auto integer = Write | Color | MSAA | Sparse;
  constexpr auto atomic32 = integer | Atomic | buffer;
  constexpr auto blended = integer | Blend;
  constexpr auto filtered = blended | Filter;
  constexpr auto all = filtered | Resolve;
  constexpr auto depth = MSAA | Resolve | DepthStencil;

  struct Caps {
    FormatCapability apple;
    FormatCapability mac = apple;
  };
  struct Tables {
    std::array<FormatCapability, kPixelFormatCount> apple{}, mac{};
  } tables;
  auto set = [&](Caps caps, std::initializer_list<WMTPixelFormat> formats) {
    for (auto format : formats) {
      tables.apple[format] = caps.apple;
      tables.mac[format] = caps.mac;
    }
  };

  set({all | buffer}, {WMTPixelFormatA8Unorm, WMTPixelFormatR8Unorm, WMTPixelFormatR16Float, WMTPixelFormatRGBA8Unorm,
                       WMTPixelFormatRGBA16Float});
  set({all | read_write},
      {WMTPixelFormatR8Snorm, WMTPixelFormatRG8Unorm, WMTPixelFormatRG8Snorm, WMTPixelFormatRG16Float,
       WMTPixelFormatRGBA8Snorm, WMTPixelFormatRGB10A2Unorm, WMTPixelFormatRG11B10Float});
  set({integer | buffer},
      {WMTPixelFormatR8Uint, WMTPixelFormatR8Sint, WMTPixelFormatR16Uint, WMTPixelFormatR16Sint,
       WMTPixelFormatRGBA8Uint, WMTPixelFormatRGBA8Sint, WMTPixelFormatRGBA16Uint, WMTPixelFormatRGBA16Sint});
  set({integer | read_write},
      {WMTPixelFormatRG8Uint, WMTPixelFormatRG8Sint, WMTPixelFormatRG16Uint, WMTPixelFormatRG16Sint,
       WMTPixelFormatRGB10A2Uint, WMTPixelFormatRG32Uint, WMTPixelFormatRG32Sint});
  set({filtered | read_write, all | read_write},
      {WMTPixelFormatR16Unorm, WMTPixelFormatR16Snorm, WMTPixelFormatRG16Unorm, WMTPixelFormatRG16Snorm,
       WMTPixelFormatRGBA16Unorm, WMTPixelFormatRGBA16Snorm});
  set({all, Filter | Color | MSAA | Resolve | Blend}, {WMTPixelFormatRGBA8Unorm_sRGB, WMTPixelFormatBGRA8Unorm_sRGB});
  set({all | TextureBufferRead}, {WMTPixelFormatBGRA8Unorm});
  set({all}, {WMTPixelFormatBGR10A2Unorm});
  set({all, Filter}, {WMTPixelFormatRGB9E5Float});
  set({atomic32}, {WMTPixelFormatR32Uint});
  set({atomic32, None}, {WMTPixelFormatR32Sint});
  set({blended | buffer, all | buffer}, {WMTPixelFormatR32Float, WMTPixelFormatRGBA32Float});
  set({blended | read_write, all | read_write}, {WMTPixelFormatRG32Float});
  set({Write | Color | buffer | Sparse, Write | Color | buffer | MSAA},
      {WMTPixelFormatRGBA32Uint, WMTPixelFormatRGBA32Sint});
  set({Filter}, {WMTPixelFormatGBGR422, WMTPixelFormatBGRG422});
  set({MSAA | DepthStencil}, {WMTPixelFormatStencil8, WMTPixelFormatX32_Stencil8});
  set({depth | Filter}, {WMTPixelFormatDepth16Unorm});
  set({depth, depth | Filter}, {WMTPixelFormatDepth32Float});
  set({depth}, {WMTPixelFormatDepth32Float_Stencil8});
  set({all, None}, {WMTPixelFormatR8Unorm_sRGB, WMTPixelFormatRG8Unorm_sRGB, WMTPixelFormatBGRA10_XR,
                    WMTPixelFormatBGRA10_XR_sRGB, WMTPixelFormatBGR10_XR, WMTPixelFormatBGR10_XR_sRGB});
  set({filtered, None},
      {WMTPixelFormatB5G6R5Unorm, WMTPixelFormatA1BGR5Unorm, WMTPixelFormatABGR4Unorm, WMTPixelFormatBGR5A1Unorm});
  return tables;
}();

} // namespace

bool
FormatCapabilities::Inspect(WMT::Device device) {
  using enum FormatCapability;
  const bool apple = device.supportsFamily(WMTGPUFamilyApple7);
  if (!apple && !device.supportsFamily(WMTGPUFamilyMac2))
    return false;
  capabilities_ = apple ? default_capabilities.apple : default_capabilities.mac;
  if (!apple || device.supportsBCTextureCompression()) {
    for (uint32_t format = 0; format < capabilities_.size(); format++)
      if (BlockExtent(WMTPixelFormat(format)) > 1)
        capabilities_[format] = apple ? Filter | Sparse : Filter;
  }
  if (!apple)
    return true;

  // Metal feature set tables, notes 5, 6 and 10
  if (device.supportsPlacementSparse())
    for (auto format : {WMTPixelFormatDepth16Unorm, WMTPixelFormatDepth32Float, WMTPixelFormatStencil8})
      capabilities_[format] |= Sparse;
  bool filter32 = device.supports32BitFloatFiltering();
  if (device.supports32BitMSAA())
    for (auto format : {WMTPixelFormatRGBA32Uint, WMTPixelFormatRGBA32Sint})
      capabilities_[format] |= MSAA;
  if (device.supportsFamily(WMTGPUFamilyApple8)) {
    capabilities_[WMTPixelFormatRG32Uint] |= Atomic;
    filter32 |= device.supportsFamily(WMTGPUFamilyApple9);
  }
  if (filter32)
    for (auto format : {WMTPixelFormatR32Float, WMTPixelFormatRG32Float, WMTPixelFormatRGBA32Float})
      capabilities_[format] |= Filter | Resolve;
  return true;
}

FormatCapability
FormatCapabilities::operator[](WMTPixelFormat format) const {
  auto original = ORIGINAL_FORMAT(format);
  if (original >= capabilities_.size())
    return FormatCapability::None;
  auto capability = capabilities_[original];
  // rotated channels would blend red with alpha's factors
  if (format != original && RenderTargetChannels(format) != RenderTargetChannels(original))
    capability = capability & ~FormatCapability::Blend;
  return capability;
}

namespace {

enum class PixelKind : uint8_t { Plain, Integer, Block, UnsupportedCompression };

struct PixelLayout {
  uint32_t bytes;
  WMTPixelFormat uint_view = WMTPixelFormatInvalid;
  PixelKind kind = PixelKind::Plain;
  UIntClearWrite clear = UIntClearWrite::IntegerView;
  WMTPixelFormat linear = WMTPixelFormatInvalid;
};

constexpr auto pixel_layouts = [] {
  std::array<PixelLayout, kPixelFormatCount> pixels{};
  pixels[WMTPixelFormatA8Unorm] = {1, WMTPixelFormatR8Uint};
  pixels[WMTPixelFormatR8Unorm] = {1, WMTPixelFormatR8Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatR8Snorm] = {1, WMTPixelFormatR8Uint};
  pixels[WMTPixelFormatR8Uint] = {1, WMTPixelFormatR8Uint, PixelKind::Integer};
  pixels[WMTPixelFormatR8Sint] = {1, WMTPixelFormatR8Uint, PixelKind::Integer};

  pixels[WMTPixelFormatR16Unorm] = {2, WMTPixelFormatR16Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatR16Snorm] = {2, WMTPixelFormatR16Uint};
  pixels[WMTPixelFormatR16Uint] = {2, WMTPixelFormatR16Uint, PixelKind::Integer};
  pixels[WMTPixelFormatR16Sint] = {2, WMTPixelFormatR16Uint, PixelKind::Integer};
  pixels[WMTPixelFormatR16Float] = {2, WMTPixelFormatR16Uint, PixelKind::Plain, UIntClearWrite::Half};
  pixels[WMTPixelFormatRG8Unorm] = {2, WMTPixelFormatRG8Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatRG8Snorm] = {2, WMTPixelFormatRG8Uint};
  pixels[WMTPixelFormatRG8Uint] = {2, WMTPixelFormatRG8Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRG8Sint] = {2, WMTPixelFormatRG8Uint, PixelKind::Integer};
  pixels[WMTPixelFormatB5G6R5Unorm] = {2, WMTPixelFormatR16Uint};
  pixels[WMTPixelFormatA1BGR5Unorm] = {2, WMTPixelFormatR16Uint};
  pixels[WMTPixelFormatABGR4Unorm] = {2, WMTPixelFormatR16Uint};
  pixels[WMTPixelFormatBGR5A1Unorm] = {2, WMTPixelFormatR16Uint};
  pixels[WMTPixelFormatDepth16Unorm] = {2};

  pixels[WMTPixelFormatR32Uint] = {4, WMTPixelFormatR32Uint, PixelKind::Integer};
  pixels[WMTPixelFormatR32Sint] = {4, WMTPixelFormatR32Uint, PixelKind::Integer};
  pixels[WMTPixelFormatR32Float] = {4, WMTPixelFormatR32Uint, PixelKind::Plain, UIntClearWrite::Float};
  pixels[WMTPixelFormatRG16Unorm] = {4, WMTPixelFormatRG16Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatRG16Snorm] = {4, WMTPixelFormatRG16Uint};
  pixels[WMTPixelFormatRG16Uint] = {4, WMTPixelFormatRG16Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRG16Sint] = {4, WMTPixelFormatRG16Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRG16Float] = {4, WMTPixelFormatRG16Uint, PixelKind::Plain, UIntClearWrite::Half};
  pixels[WMTPixelFormatRGBA8Unorm] = {4, WMTPixelFormatRGBA8Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatRGBA8Snorm] = {4, WMTPixelFormatRGBA8Uint};
  pixels[WMTPixelFormatRGBA8Uint] = {4, WMTPixelFormatRGBA8Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRGBA8Sint] = {4, WMTPixelFormatRGBA8Uint, PixelKind::Integer};
  pixels[WMTPixelFormatBGRA8Unorm] = {4, WMTPixelFormatRGBA8Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatRGB10A2Unorm] = {4, WMTPixelFormatRGB10A2Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatRGB10A2Uint] = {4, WMTPixelFormatRGB10A2Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRG11B10Float] = {4, WMTPixelFormatInvalid, PixelKind::Plain, UIntClearWrite::SmallFloat};
  pixels[WMTPixelFormatRGB9E5Float] = {4};
  pixels[WMTPixelFormatBGR10A2Unorm] = {4, WMTPixelFormatInvalid, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatBGR10_XR] = {4};
  pixels[WMTPixelFormatDepth32Float] = {4};

  pixels[WMTPixelFormatRG32Uint] = {8, WMTPixelFormatRG32Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRG32Sint] = {8, WMTPixelFormatRG32Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRG32Float] = {8, WMTPixelFormatRG32Uint, PixelKind::Plain, UIntClearWrite::Float};
  pixels[WMTPixelFormatRGBA16Unorm] = {8, WMTPixelFormatRGBA16Uint, PixelKind::Plain, UIntClearWrite::Unorm};
  pixels[WMTPixelFormatRGBA16Snorm] = {8, WMTPixelFormatRGBA16Uint};
  pixels[WMTPixelFormatRGBA16Uint] = {8, WMTPixelFormatRGBA16Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRGBA16Sint] = {8, WMTPixelFormatRGBA16Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRGBA16Float] = {8, WMTPixelFormatRGBA16Uint, PixelKind::Plain, UIntClearWrite::Half};
  pixels[WMTPixelFormatBGRA10_XR] = {8};
  pixels[WMTPixelFormatBC1_RGBA] = {8, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC4_RUnorm] = {8, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC4_RSnorm] = {8, WMTPixelFormatInvalid, PixelKind::Block};

  pixels[WMTPixelFormatRGBA32Uint] = {16, WMTPixelFormatRGBA32Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRGBA32Sint] = {16, WMTPixelFormatRGBA32Uint, PixelKind::Integer};
  pixels[WMTPixelFormatRGBA32Float] = {16, WMTPixelFormatRGBA32Uint, PixelKind::Plain, UIntClearWrite::Float};
  pixels[WMTPixelFormatBC2_RGBA] = {16, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC3_RGBA] = {16, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC5_RGUnorm] = {16, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC5_RGSnorm] = {16, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC6H_RGBFloat] = {16, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC6H_RGBUfloat] = {16, WMTPixelFormatInvalid, PixelKind::Block};
  pixels[WMTPixelFormatBC7_RGBAUnorm] = {16, WMTPixelFormatInvalid, PixelKind::Block};

  pixels[WMTPixelFormatStencil8].kind = PixelKind::Integer;

  for (auto format : {WMTPixelFormatPVRTC_RGB_2BPP, WMTPixelFormatPVRTC_RGB_4BPP, WMTPixelFormatPVRTC_RGBA_2BPP,
                      WMTPixelFormatPVRTC_RGBA_4BPP, WMTPixelFormatEAC_R11Unorm, WMTPixelFormatEAC_R11Snorm,
                      WMTPixelFormatEAC_RG11Unorm, WMTPixelFormatEAC_RG11Snorm, WMTPixelFormatEAC_RGBA8,
                      WMTPixelFormatETC2_RGB8, WMTPixelFormatETC2_RGB8A1, WMTPixelFormatASTC_4x4_sRGB,
                      WMTPixelFormatASTC_5x4_sRGB, WMTPixelFormatASTC_5x5_sRGB, WMTPixelFormatASTC_6x5_sRGB,
                      WMTPixelFormatASTC_6x6_sRGB, WMTPixelFormatASTC_8x5_sRGB, WMTPixelFormatASTC_8x6_sRGB,
                      WMTPixelFormatASTC_8x8_sRGB, WMTPixelFormatASTC_10x5_sRGB, WMTPixelFormatASTC_10x6_sRGB,
                      WMTPixelFormatASTC_10x8_sRGB, WMTPixelFormatASTC_10x10_sRGB, WMTPixelFormatASTC_12x10_sRGB,
                      WMTPixelFormatASTC_12x12_sRGB, WMTPixelFormatASTC_4x4_LDR, WMTPixelFormatASTC_5x4_LDR,
                      WMTPixelFormatASTC_5x5_LDR, WMTPixelFormatASTC_6x5_LDR, WMTPixelFormatASTC_6x6_LDR,
                      WMTPixelFormatASTC_8x5_LDR, WMTPixelFormatASTC_8x6_LDR, WMTPixelFormatASTC_8x8_LDR,
                      WMTPixelFormatASTC_10x5_LDR, WMTPixelFormatASTC_10x6_LDR, WMTPixelFormatASTC_10x8_LDR,
                      WMTPixelFormatASTC_10x10_LDR, WMTPixelFormatASTC_12x10_LDR, WMTPixelFormatASTC_12x12_LDR,
                      WMTPixelFormatASTC_4x4_HDR, WMTPixelFormatASTC_5x4_HDR, WMTPixelFormatASTC_5x5_HDR,
                      WMTPixelFormatASTC_6x5_HDR, WMTPixelFormatASTC_6x6_HDR, WMTPixelFormatASTC_8x5_HDR,
                      WMTPixelFormatASTC_8x6_HDR, WMTPixelFormatASTC_8x8_HDR, WMTPixelFormatASTC_10x5_HDR,
                      WMTPixelFormatASTC_10x6_HDR, WMTPixelFormatASTC_10x8_HDR, WMTPixelFormatASTC_10x10_HDR,
                      WMTPixelFormatASTC_12x10_HDR, WMTPixelFormatASTC_12x12_HDR})
    pixels[format].kind = PixelKind::UnsupportedCompression;

  auto pair = [&](WMTPixelFormat linear, WMTPixelFormat srgb) {
    pixels[srgb] = pixels[linear];
    pixels[srgb].linear = linear;
    pixels[srgb].clear = UIntClearWrite::IntegerView;
  };
  pair(WMTPixelFormatR8Unorm, WMTPixelFormatR8Unorm_sRGB);
  pair(WMTPixelFormatRG8Unorm, WMTPixelFormatRG8Unorm_sRGB);
  pair(WMTPixelFormatRGBA8Unorm, WMTPixelFormatRGBA8Unorm_sRGB);
  pair(WMTPixelFormatBGRA8Unorm, WMTPixelFormatBGRA8Unorm_sRGB);
  pair(WMTPixelFormatBGR10_XR, WMTPixelFormatBGR10_XR_sRGB);
  pair(WMTPixelFormatBGRA10_XR, WMTPixelFormatBGRA10_XR_sRGB);
  pair(WMTPixelFormatBC1_RGBA, WMTPixelFormatBC1_RGBA_sRGB);
  pair(WMTPixelFormatBC2_RGBA, WMTPixelFormatBC2_RGBA_sRGB);
  pair(WMTPixelFormatBC3_RGBA, WMTPixelFormatBC3_RGBA_sRGB);
  pair(WMTPixelFormatBC7_RGBAUnorm, WMTPixelFormatBC7_RGBAUnorm_sRGB);
  pair(WMTPixelFormatPVRTC_RGBA_2BPP, WMTPixelFormatPVRTC_RGBA_2BPP_sRGB);
  pair(WMTPixelFormatPVRTC_RGBA_4BPP, WMTPixelFormatPVRTC_RGBA_4BPP_sRGB);
  pair(WMTPixelFormatPVRTC_RGB_2BPP, WMTPixelFormatPVRTC_RGB_2BPP_sRGB);
  pair(WMTPixelFormatPVRTC_RGB_4BPP, WMTPixelFormatPVRTC_RGB_4BPP_sRGB);
  pair(WMTPixelFormatEAC_RGBA8, WMTPixelFormatEAC_RGBA8_sRGB);
  pair(WMTPixelFormatETC2_RGB8, WMTPixelFormatETC2_RGB8_sRGB);
  pair(WMTPixelFormatETC2_RGB8A1, WMTPixelFormatETC2_RGB8A1_sRGB);
  return pixels;
}();

constexpr const PixelLayout &
pixelLayout(WMTPixelFormat format) {
  return pixel_layouts[format < pixel_layouts.size() ? format : WMTPixelFormatInvalid];
}

} // namespace

WMTPixelFormat
Forget_sRGB(WMTPixelFormat format) {
  if (format == WMTPixelFormatBGRX8Unorm_sRGB)
    return WMTPixelFormatBGRX8Unorm;
  auto linear = pixelLayout(format).linear;
  return linear ? linear : format;
}

uint32_t
DepthStencilPlanarFlags(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatDepth32Float_Stencil8:
    return 3;
  case WMTPixelFormatDepth32Float:
  case WMTPixelFormatDepth16Unorm:
  case WMTPixelFormatR32X8X32:
    return 1;
  case WMTPixelFormatStencil8:
  case WMTPixelFormatX32_Stencil8:
  case WMTPixelFormatX32G8X32:
    return 2;
  default:
    return 0;
  }
}

namespace {

constexpr auto kDxgiFormatCount = DXGI_FORMAT_A4B4G4R4_UNORM + 1;

constexpr auto dxgi_families = [] {
  std::array<uint32_t, kDxgiFormatCount> families{};
  for (uint32_t format = 0; format < families.size(); format++)
    families[format] = format;
  // type groups from D3D11.3 19.1.4 and XR (Microsoft Learn, Casting Ability of XR Formats)
  constexpr uint32_t groups[][2] = {
      {DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_SINT},
      {DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_SINT},
      {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT},
      {DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_SINT},
      {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT},
      {DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT},
      {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT},
      {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT},
      {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_SINT},
      {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_X24_TYPELESS_G8_UINT},
      {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT},
      {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT},
      {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT},
      {DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB},
      {DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM_SRGB},
      {DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM_SRGB},
      {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_SNORM},
      {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_SNORM},
      {DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB},
      {DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB},
      {DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_SF16},
      {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM_SRGB},
  };
  for (auto [first, last] : groups)
    for (auto format = first; format <= last; format++)
      families[format] = first;
  families[DXGI_FORMAT_B8G8R8A8_UNORM] = DXGI_FORMAT_B8G8R8A8_TYPELESS;
  families[DXGI_FORMAT_B8G8R8X8_UNORM] = DXGI_FORMAT_B8G8R8X8_TYPELESS;
  families[DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM] = DXGI_FORMAT_R10G10B10A2_TYPELESS;
  return families;
}();

constexpr MTL_DXGI_FORMAT_DESC
texel(WMTPixelFormat pixel, WMTAttributeFormat attribute = WMTAttributeFormatInvalid, uint16_t flags = 0) {
  auto size = pixelLayout(ORIGINAL_FORMAT(pixel)).bytes;
  return {pixel, pixel, attribute, size, 1, flags};
}

constexpr MTL_DXGI_FORMAT_DESC
block(WMTPixelFormat pixel, uint16_t flags = 0) {
  return texel(pixel, WMTAttributeFormatInvalid, flags | MTL_DXGI_FORMAT_BC);
}

constexpr MTL_DXGI_FORMAT_DESC
rgb32(WMTPixelFormat rgba, WMTPixelFormat buffer, WMTAttributeFormat attribute, uint16_t flags = 0) {
  auto pixel = rgba | WMTPixelFormatRGB1Swizzle;
  flags |= MTL_DXGI_FORMAT_EMULATED_RGB32;
  return {pixel, buffer, attribute, 3 * sizeof(uint32_t), 1, flags};
}

constexpr MTL_DXGI_FORMAT_DESC
depthStencil(WMTPixelFormat pixel, uint32_t size, uint16_t flags) {
  return {pixel, pixel, WMTAttributeFormatInvalid, size, 2, flags};
}

using FormatTable = std::array<MTL_DXGI_FORMAT_DESC, kDxgiFormatCount>;

constexpr void
setColorFormats(FormatTable &formats) {
  constexpr auto typeless = MTL_DXGI_FORMAT_TYPELESS;
  constexpr auto backbuffer = MTL_DXGI_FORMAT_BACKBUFFER;
  formats[DXGI_FORMAT_R32G32B32A32_TYPELESS] = texel(WMTPixelFormatRGBA32Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R32G32B32A32_UINT] = texel(WMTPixelFormatRGBA32Uint, WMTAttributeFormatUInt4);
  formats[DXGI_FORMAT_R32G32B32A32_SINT] = texel(WMTPixelFormatRGBA32Sint, WMTAttributeFormatInt4);
  formats[DXGI_FORMAT_R32G32B32A32_FLOAT] = texel(WMTPixelFormatRGBA32Float, WMTAttributeFormatFloat4);
  formats[DXGI_FORMAT_R32G32B32_TYPELESS] =
      rgb32(WMTPixelFormatRGBA32Uint, WMTPixelFormatR32Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R32G32B32_UINT] =
      rgb32(WMTPixelFormatRGBA32Uint, WMTPixelFormatR32Uint, WMTAttributeFormatUInt3);
  formats[DXGI_FORMAT_R32G32B32_SINT] =
      rgb32(WMTPixelFormatRGBA32Sint, WMTPixelFormatR32Sint, WMTAttributeFormatInt3);
  formats[DXGI_FORMAT_R32G32B32_FLOAT] =
      rgb32(WMTPixelFormatRGBA32Float, WMTPixelFormatR32Float, WMTAttributeFormatFloat3);
  formats[DXGI_FORMAT_R16G16B16A16_TYPELESS] = texel(WMTPixelFormatRGBA16Float, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R16G16B16A16_FLOAT] = texel(WMTPixelFormatRGBA16Float, WMTAttributeFormatHalf4, backbuffer);
  formats[DXGI_FORMAT_R16G16B16A16_UNORM] = texel(WMTPixelFormatRGBA16Unorm, WMTAttributeFormatUShort4Normalized);
  formats[DXGI_FORMAT_R16G16B16A16_UINT] = texel(WMTPixelFormatRGBA16Uint, WMTAttributeFormatUShort4);
  formats[DXGI_FORMAT_R16G16B16A16_SNORM] = texel(WMTPixelFormatRGBA16Snorm, WMTAttributeFormatShort4Normalized);
  formats[DXGI_FORMAT_R16G16B16A16_SINT] = texel(WMTPixelFormatRGBA16Sint, WMTAttributeFormatShort4);
  formats[DXGI_FORMAT_R32G32_TYPELESS] = texel(WMTPixelFormatRG32Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R32G32_FLOAT] = texel(WMTPixelFormatRG32Float, WMTAttributeFormatFloat2);
  formats[DXGI_FORMAT_R32G32_UINT] = texel(WMTPixelFormatRG32Uint, WMTAttributeFormatUInt2);
  formats[DXGI_FORMAT_R32G32_SINT] = texel(WMTPixelFormatRG32Sint, WMTAttributeFormatInt2);
  formats[DXGI_FORMAT_R10G10B10A2_TYPELESS] = texel(WMTPixelFormatRGB10A2Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R10G10B10A2_UNORM] =
      texel(WMTPixelFormatRGB10A2Unorm, WMTAttributeFormatUInt1010102Normalized, backbuffer);
  formats[DXGI_FORMAT_R10G10B10A2_UINT] = texel(WMTPixelFormatRGB10A2Uint, WMTAttributeFormatUInt1010102);
  formats[DXGI_FORMAT_R11G11B10_FLOAT] = texel(WMTPixelFormatRG11B10Float, WMTAttributeFormatFloatRG11B10);
  formats[DXGI_FORMAT_R8G8B8A8_TYPELESS] = texel(WMTPixelFormatRGBA8Unorm, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R8G8B8A8_UNORM] =
      texel(WMTPixelFormatRGBA8Unorm, WMTAttributeFormatUChar4Normalized, backbuffer);
  formats[DXGI_FORMAT_R8G8B8A8_UNORM_SRGB] =
      texel(WMTPixelFormatRGBA8Unorm_sRGB, WMTAttributeFormatInvalid, backbuffer);
  formats[DXGI_FORMAT_R8G8B8A8_UINT] = texel(WMTPixelFormatRGBA8Uint, WMTAttributeFormatUChar4);
  formats[DXGI_FORMAT_R8G8B8A8_SNORM] = texel(WMTPixelFormatRGBA8Snorm, WMTAttributeFormatChar4Normalized);
  formats[DXGI_FORMAT_R8G8B8A8_SINT] = texel(WMTPixelFormatRGBA8Sint, WMTAttributeFormatChar4);
  formats[DXGI_FORMAT_R16G16_TYPELESS] = texel(WMTPixelFormatRG16Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R16G16_FLOAT] = texel(WMTPixelFormatRG16Float, WMTAttributeFormatHalf2);
  formats[DXGI_FORMAT_R16G16_UNORM] = texel(WMTPixelFormatRG16Unorm, WMTAttributeFormatUShort2Normalized);
  formats[DXGI_FORMAT_R16G16_UINT] = texel(WMTPixelFormatRG16Uint, WMTAttributeFormatUShort2);
  formats[DXGI_FORMAT_R16G16_SNORM] = texel(WMTPixelFormatRG16Snorm, WMTAttributeFormatShort2Normalized);
  formats[DXGI_FORMAT_R16G16_SINT] = texel(WMTPixelFormatRG16Sint, WMTAttributeFormatShort2);
  formats[DXGI_FORMAT_R32_TYPELESS] = texel(WMTPixelFormatR32Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R32_FLOAT] = texel(WMTPixelFormatR32Float, WMTAttributeFormatFloat);
  formats[DXGI_FORMAT_R32_UINT] = texel(WMTPixelFormatR32Uint, WMTAttributeFormatUInt);
  formats[DXGI_FORMAT_R32_SINT] = texel(WMTPixelFormatR32Sint, WMTAttributeFormatInt);
  formats[DXGI_FORMAT_R8G8_TYPELESS] = texel(WMTPixelFormatRG8Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R8G8_UNORM] = texel(WMTPixelFormatRG8Unorm, WMTAttributeFormatUChar2Normalized);
  formats[DXGI_FORMAT_R8G8_UINT] = texel(WMTPixelFormatRG8Uint, WMTAttributeFormatUChar2);
  formats[DXGI_FORMAT_R8G8_SNORM] = texel(WMTPixelFormatRG8Snorm, WMTAttributeFormatChar2Normalized);
  formats[DXGI_FORMAT_R8G8_SINT] = texel(WMTPixelFormatRG8Sint, WMTAttributeFormatChar2);
  formats[DXGI_FORMAT_R16_TYPELESS] = texel(WMTPixelFormatR16Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R16_FLOAT] = texel(WMTPixelFormatR16Float, WMTAttributeFormatHalf);
  formats[DXGI_FORMAT_R16_UNORM] = texel(WMTPixelFormatR16Unorm, WMTAttributeFormatUShortNormalized);
  formats[DXGI_FORMAT_R16_UINT] = texel(WMTPixelFormatR16Uint, WMTAttributeFormatUShort);
  formats[DXGI_FORMAT_R16_SNORM] = texel(WMTPixelFormatR16Snorm, WMTAttributeFormatShortNormalized);
  formats[DXGI_FORMAT_R16_SINT] = texel(WMTPixelFormatR16Sint, WMTAttributeFormatShort);
  formats[DXGI_FORMAT_R8_TYPELESS] = texel(WMTPixelFormatR8Uint, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_R8_UNORM] = texel(WMTPixelFormatR8Unorm, WMTAttributeFormatUCharNormalized);
  formats[DXGI_FORMAT_R8_UINT] = texel(WMTPixelFormatR8Uint, WMTAttributeFormatUChar);
  formats[DXGI_FORMAT_R8_SNORM] = texel(WMTPixelFormatR8Snorm, WMTAttributeFormatCharNormalized);
  formats[DXGI_FORMAT_R8_SINT] = texel(WMTPixelFormatR8Sint, WMTAttributeFormatChar);
  formats[DXGI_FORMAT_A8_UNORM] = texel(WMTPixelFormatA8Unorm);
  formats[DXGI_FORMAT_R9G9B9E5_SHAREDEXP] = texel(WMTPixelFormatRGB9E5Float);
  formats[DXGI_FORMAT_B5G6R5_UNORM] = texel(WMTPixelFormatB5G6R5Unorm);
  formats[DXGI_FORMAT_B5G5R5A1_UNORM] = texel(WMTPixelFormatBGR5A1Unorm);
  formats[DXGI_FORMAT_B8G8R8A8_UNORM] =
      texel(WMTPixelFormatBGRA8Unorm, WMTAttributeFormatUChar4Normalized_BGRA, backbuffer);
  formats[DXGI_FORMAT_B8G8R8X8_UNORM] = texel(WMTPixelFormatBGRX8Unorm, WMTAttributeFormatUChar4Normalized_BGRX);
  // only scan-out decodes XR. views are ordinary 10:10:10:2 (Casting Ability of XR Formats)
  formats[DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM] =
      texel(WMTPixelFormatRGB10A2Unorm, WMTAttributeFormatInvalid, typeless | backbuffer);
  formats[DXGI_FORMAT_B8G8R8A8_TYPELESS] = texel(WMTPixelFormatBGRA8Unorm, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_B8G8R8A8_UNORM_SRGB] =
      texel(WMTPixelFormatBGRA8Unorm_sRGB, WMTAttributeFormatInvalid, backbuffer);
  formats[DXGI_FORMAT_B8G8R8X8_TYPELESS] = texel(WMTPixelFormatBGRX8Unorm, WMTAttributeFormatInvalid, typeless);
  formats[DXGI_FORMAT_B8G8R8X8_UNORM_SRGB] = texel(WMTPixelFormatBGRX8Unorm_sRGB);
  formats[DXGI_FORMAT_B4G4R4A4_UNORM] = texel(WMTPixelFormatBGRA4Unorm);
  // red in the high four bits, alpha in the low four (vkd3d-proton uses R4G4B4A4_UNORM_PACK16)
  formats[DXGI_FORMAT_A4B4G4R4_UNORM] = texel(WMTPixelFormatABGR4Unorm);
}

constexpr auto dxgi_formats = [] {
  FormatTable formats{};
  setColorFormats(formats);

  constexpr auto typeless = MTL_DXGI_FORMAT_TYPELESS;
  constexpr auto depth = MTL_DXGI_FORMAT_DEPTH_PLANER;
  constexpr auto stencil = MTL_DXGI_FORMAT_STENCIL_PLANER;
  constexpr auto d24 = MTL_DXGI_FORMAT_EMULATED_D24;
  constexpr auto both = depth | stencil | MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL;
  formats[DXGI_FORMAT_R32G8X24_TYPELESS] = depthStencil(WMTPixelFormatDepth32Float_Stencil8, 8, typeless | both);
  formats[DXGI_FORMAT_D32_FLOAT_S8X24_UINT] = depthStencil(WMTPixelFormatDepth32Float_Stencil8, 8, both);
  formats[DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS] = depthStencil(WMTPixelFormatR32X8X32, 0, typeless | depth);
  formats[DXGI_FORMAT_X32_TYPELESS_G8X24_UINT] = depthStencil(WMTPixelFormatX32G8X32, 0, typeless | stencil);
  formats[DXGI_FORMAT_D32_FLOAT] = texel(WMTPixelFormatDepth32Float, WMTAttributeFormatInvalid, depth);
  formats[DXGI_FORMAT_R24G8_TYPELESS] = depthStencil(WMTPixelFormatDepth32Float_Stencil8, 4, typeless | both | d24);
  formats[DXGI_FORMAT_D24_UNORM_S8_UINT] = depthStencil(WMTPixelFormatDepth32Float_Stencil8, 4, both | d24);
  formats[DXGI_FORMAT_R24_UNORM_X8_TYPELESS] = depthStencil(WMTPixelFormatR32X8X32, 0, depth | d24);
  formats[DXGI_FORMAT_X24_TYPELESS_G8_UINT] = depthStencil(WMTPixelFormatX32G8X32, 0, stencil | d24);
  formats[DXGI_FORMAT_D16_UNORM] = texel(WMTPixelFormatDepth16Unorm, WMTAttributeFormatInvalid, depth);

  formats[DXGI_FORMAT_BC1_TYPELESS] = block(WMTPixelFormatBC1_RGBA, typeless);
  formats[DXGI_FORMAT_BC1_UNORM] = block(WMTPixelFormatBC1_RGBA);
  formats[DXGI_FORMAT_BC1_UNORM_SRGB] = block(WMTPixelFormatBC1_RGBA_sRGB);
  formats[DXGI_FORMAT_BC2_TYPELESS] = block(WMTPixelFormatBC2_RGBA, typeless);
  formats[DXGI_FORMAT_BC2_UNORM] = block(WMTPixelFormatBC2_RGBA);
  formats[DXGI_FORMAT_BC2_UNORM_SRGB] = block(WMTPixelFormatBC2_RGBA_sRGB);
  formats[DXGI_FORMAT_BC3_TYPELESS] = block(WMTPixelFormatBC3_RGBA, typeless);
  formats[DXGI_FORMAT_BC3_UNORM] = block(WMTPixelFormatBC3_RGBA);
  formats[DXGI_FORMAT_BC3_UNORM_SRGB] = block(WMTPixelFormatBC3_RGBA_sRGB);
  formats[DXGI_FORMAT_BC4_TYPELESS] = block(WMTPixelFormatBC4_RUnorm, typeless);
  formats[DXGI_FORMAT_BC4_UNORM] = block(WMTPixelFormatBC4_RUnorm);
  formats[DXGI_FORMAT_BC4_SNORM] = block(WMTPixelFormatBC4_RSnorm);
  formats[DXGI_FORMAT_BC5_TYPELESS] = block(WMTPixelFormatBC5_RGUnorm, typeless);
  formats[DXGI_FORMAT_BC5_UNORM] = block(WMTPixelFormatBC5_RGUnorm);
  formats[DXGI_FORMAT_BC5_SNORM] = block(WMTPixelFormatBC5_RGSnorm);
  formats[DXGI_FORMAT_BC6H_TYPELESS] = block(WMTPixelFormatBC6H_RGBUfloat, typeless);
  formats[DXGI_FORMAT_BC6H_UF16] = block(WMTPixelFormatBC6H_RGBUfloat);
  formats[DXGI_FORMAT_BC6H_SF16] = block(WMTPixelFormatBC6H_RGBFloat);
  formats[DXGI_FORMAT_BC7_TYPELESS] = block(WMTPixelFormatBC7_RGBAUnorm, typeless);
  formats[DXGI_FORMAT_BC7_UNORM] = block(WMTPixelFormatBC7_RGBAUnorm);
  formats[DXGI_FORMAT_BC7_UNORM_SRGB] = block(WMTPixelFormatBC7_RGBAUnorm_sRGB);

  // DirectX-Headers GetPlaneCount also describes formats that have no Metal storage.
  // Metal's 422 formats do not replicate each pair's red and blue as D3D11.3 19.4 requires.
  for (auto format : {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R8G8_B8G8_UNORM, DXGI_FORMAT_G8R8_G8B8_UNORM,
                      DXGI_FORMAT_AYUV, DXGI_FORMAT_Y410, DXGI_FORMAT_Y416, DXGI_FORMAT_420_OPAQUE, DXGI_FORMAT_YUY2,
                      DXGI_FORMAT_Y210, DXGI_FORMAT_Y216, DXGI_FORMAT_AI44, DXGI_FORMAT_IA44, DXGI_FORMAT_P8,
                      DXGI_FORMAT_A8P8, DXGI_FORMAT_NV12})
    formats[format].PlanarCount = 1;
  for (auto format : {DXGI_FORMAT_P010, DXGI_FORMAT_P016, DXGI_FORMAT_NV11, DXGI_FORMAT_P208})
    formats[format].PlanarCount = 2;
  for (auto format : {DXGI_FORMAT_V208, DXGI_FORMAT_V408})
    formats[format].PlanarCount = 3;
  return formats;
}();

} // namespace

uint32_t
DXGIFormatType(uint32_t format) {
  if (mullion_is_swizzled_format(format))
    format = mullion_swizzled_base(format);
  return format < dxgi_families.size() ? dxgi_families[format] : format;
}

int32_t
MTLQueryDXGIFormat(WMT::Device device, uint32_t format, MTL_DXGI_FORMAT_DESC &description, uint32_t plane) {
  // a swizzled view format (mullion_swizzled_format.h): the base format, typed, with the swizzle in the pixel format's
  // bits
  if (mullion_is_swizzled_format(format)) {
    uint32_t base = mullion_swizzled_base(format);
    if (mullion_swizzled_srgb(format)) {
      switch (base) {
      case DXGI_FORMAT_B8G8R8A8_UNORM:
        base = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        break;
      case DXGI_FORMAT_B8G8R8X8_UNORM:
        base = DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
        break;
      case DXGI_FORMAT_R8G8B8A8_UNORM:
        base = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        break;
      case DXGI_FORMAT_BC1_UNORM:
        base = DXGI_FORMAT_BC1_UNORM_SRGB;
        break;
      case DXGI_FORMAT_BC2_UNORM:
        base = DXGI_FORMAT_BC2_UNORM_SRGB;
        break;
      case DXGI_FORMAT_BC3_UNORM:
        base = DXGI_FORMAT_BC3_UNORM_SRGB;
        break;
      case DXGI_FORMAT_BC7_UNORM:
        base = DXGI_FORMAT_BC7_UNORM_SRGB;
        break;
      default:
        return E_FAIL;
      }
    }
    int32_t hr = MTLQueryDXGIFormat(device, base, description, plane);
    if (hr < 0)
      return hr;
    if ((description.Flag & MTL_DXGI_FORMAT_TYPELESS) || description.PixelFormat == WMTPixelFormatInvalid)
      return E_FAIL;
    // the view's channels are the base format's, which may be a swizzle of what Metal stores themselves (R24X8, B4G4R4A4)
    const uint32_t view = mullion_swizzled_bits(format) << 12;
    uint32_t swizzle = 0;
    for (uint32_t channel = 0; channel < 4; channel++) {
      const uint32_t own = WMTTextureSwizzleRed + channel;
      uint32_t source = DECODE_FORMAT_COMPONENT_SWIZZLE(view, channel, own);
      if (source >= WMTTextureSwizzleRed)
        source = DECODE_FORMAT_COMPONENT_SWIZZLE(description.PixelFormat, (source - WMTTextureSwizzleRed), source);
      swizzle |= ENCODE_FORMAT_COMPONENT_OFFSET(source, own) << (21 - 3 * channel);
    }
    description.PixelFormat = WMTPixelFormat(ORIGINAL_FORMAT(description.PixelFormat) | swizzle);
    description.AttributeFormat = WMTAttributeFormatInvalid;
    description.PlaneFormat = format;
    return S_OK;
  }
  if (format < dxgi_formats.size())
    description = dxgi_formats[format];
  else if (format == MULLION_FORMAT_B10G10R10A2_UNORM)
    description = texel(WMTPixelFormatBGR10A2Unorm, WMTAttributeFormatInvalid, MTL_DXGI_FORMAT_BACKBUFFER);
  else
    description = {};
  description.PlaneFormat = format;
  if (format == DXGI_FORMAT_NV12) {
    // DirectX-Headers, GetPlaneCount and GetPlaneSubsampledSizeAndFormatForCopyableLayout
    if (plane != ~0u && plane >= 2)
      return E_INVALIDARG;
    description.PlanarCount = plane == ~0u ? 2 : 1;
    description.Flag = plane == ~0u ? MTL_DXGI_FORMAT_VIDEO_PLANAR : 0;
    description.PlaneFormat = plane == 1 ? DXGI_FORMAT_R8G8_TYPELESS : DXGI_FORMAT_R8_TYPELESS;
    description.PixelFormat = plane == 1 ? WMTPixelFormatRG8Unorm : WMTPixelFormatR8Unorm;
    description.BytesPerTexel = MTLGetTexelSize(description.PixelFormat);
    if (plane == 1) {
      description.SubsampleWidth = 2;
      description.SubsampleHeight = 2;
    }
    description.BufferPixelFormat = description.PixelFormat;
  }
  return description.PixelFormat != WMTPixelFormatInvalid ? S_OK : E_FAIL;
}

void
CopyRGB32(void *dst, const void *src, size_t count, bool expand) {
  using RGB = std::array<uint32_t, 3>;
  using RGBA = std::array<uint32_t, 4>;
  const size_t src_stride = expand ? sizeof(RGB) : sizeof(RGBA), dst_stride = expand ? sizeof(RGBA) : sizeof(RGB);
  for (size_t x = 0; x < count; x++) {
    auto output = static_cast<char *>(dst) + x * dst_stride;
    memcpy(output, static_cast<const char *>(src) + x * src_stride, sizeof(RGB));
    if (expand)
      memset(output + sizeof(RGB), 0, sizeof(RGBA) - sizeof(RGB));
  }
}

uint32_t
MTLGetTexelSize(WMTPixelFormat format) {
  auto &layout = pixelLayout(WMTPixelFormat(ORIGINAL_FORMAT(format)));
  assert(layout.kind != PixelKind::UnsupportedCompression);
  return layout.bytes;
}

uint32_t
BlockExtent(WMTPixelFormat format) {
  return pixelLayout(WMTPixelFormat(ORIGINAL_FORMAT(format))).kind == PixelKind::Block ? 4 : 1;
}

WMTPixelFormat
MTLGetUnsignedIntegerFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatBGRA4Unorm:
    return WMTPixelFormatR16Uint;
  case WMTPixelFormatBGRX8Unorm:
  case WMTPixelFormatBGRX8Unorm_sRGB:
    return WMTPixelFormatRGBA8Uint;
  default:
    return pixelLayout(format).uint_view;
  }
}

WMTPixelFormat
MTLGetTexelBitsFormat(WMTPixelFormat format) {
  format = WMTPixelFormat(ORIGINAL_FORMAT(format));
  if (auto own = MTLGetUnsignedIntegerFormat(format); own != WMTPixelFormatInvalid)
    return own;
  switch (MTLGetTexelSize(format)) {
  case 1:
    return WMTPixelFormatR8Uint;
  case 2:
    return WMTPixelFormatR16Uint;
  case 4:
    return WMTPixelFormatR32Uint;
  case 8:
    return WMTPixelFormatRG32Uint;
  case 16:
    return WMTPixelFormatRGBA32Uint;
  default:
    return WMTPixelFormatInvalid;
  }
}

WMTPixelFormat
MotionVectorFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatRG16Uint:
  case WMTPixelFormatRG16Float:
    return WMTPixelFormatRG16Float;
  case WMTPixelFormatRG32Uint:
  case WMTPixelFormatRG32Float:
    return WMTPixelFormatRG32Float;
  case WMTPixelFormatRGBA16Uint:
  case WMTPixelFormatRGBA16Float:
    return WMTPixelFormatRGBA16Float;
  default:
    return WMTPixelFormatInvalid;
  }
}

WMTPixelFormat
ScalarFloatFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR32Uint:
    return WMTPixelFormatR32Float;
  case WMTPixelFormatR16Uint:
    return WMTPixelFormatR16Float;
  default:
    return format;
  }
}

bool
IsIntegerFormat(WMTPixelFormat format) {
  return pixelLayout(format).kind == PixelKind::Integer;
}

UIntClearWrite
GetUIntClearWrite(WMTPixelFormat format) {
  return pixelLayout(format).clear;
}

bool
CastsToR32UnorderedAccess(uint32_t format) {
  switch (format) {
  case DXGI_FORMAT_R10G10B10A2_TYPELESS:
  case DXGI_FORMAT_R8G8B8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8X8_TYPELESS:
  case DXGI_FORMAT_R16G16_TYPELESS:
    return true;
  default:
    return false;
  }
}

namespace {

enum class Channel { Unorm, Snorm, Integer, Float, Ufloat };

constexpr Channel
channel(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR8Snorm:
  case WMTPixelFormatR16Snorm:
  case WMTPixelFormatRG8Snorm:
  case WMTPixelFormatRG16Snorm:
  case WMTPixelFormatRGBA8Snorm:
  case WMTPixelFormatRGBA16Snorm:
  case WMTPixelFormatBC4_RSnorm:
  case WMTPixelFormatBC5_RGSnorm:
    return Channel::Snorm;
  case WMTPixelFormatRG11B10Float:
  case WMTPixelFormatRGB9E5Float:
  case WMTPixelFormatBC6H_RGBUfloat:
    return Channel::Ufloat;
  case WMTPixelFormatR16Float:
  case WMTPixelFormatRG16Float:
  case WMTPixelFormatRGBA16Float:
  case WMTPixelFormatR32Float:
  case WMTPixelFormatRG32Float:
  case WMTPixelFormatRGBA32Float:
  case WMTPixelFormatBC6H_RGBFloat:
  case WMTPixelFormatDepth32Float:
  case WMTPixelFormatDepth32Float_Stencil8:
    return Channel::Float;
  default:
    return pixelLayout(format).kind == PixelKind::Integer ? Channel::Integer : Channel::Unorm;
  }
}

constexpr bool
typedCast(Channel a, Channel b) {
  // DirectX-Specs, D3D12 Relaxed Format Casting Rules
  auto floating = [](Channel c) { return c == Channel::Float || c == Channel::Ufloat; };
  if (floating(a) || floating(b))
    return floating(a) == floating(b);
  return a == b || a == Channel::Integer || b == Channel::Integer;
}

constexpr auto cast_layouts = [] {
  std::array<FormatCasts, kDxgiFormatCount> casts{};
  auto layout = [](const MTL_DXGI_FORMAT_DESC &desc) {
    auto pixel = WMTPixelFormat(ORIGINAL_FORMAT(desc.PixelFormat));
    auto linear = pixelLayout(pixel).linear;
    return linear ? linear : pixel;
  };
  constexpr auto depth = MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER;
  for (uint32_t i = 0; i < casts.size(); ++i) {
    auto own = layout(dxgi_formats[i]);
    if (own == WMTPixelFormatInvalid || (dxgi_formats[i].Flag & depth))
      continue;
    // a family may include nonadjacent formats such as B8G8R8A8_UNORM and XR_BIAS
    for (uint32_t j = 0; j < casts.size(); ++j) {
      if (dxgi_families[i] != dxgi_families[j] || (dxgi_formats[j].Flag & (depth | MTL_DXGI_FORMAT_TYPELESS)))
        continue;
      auto other = layout(dxgi_formats[j]);
      if (other == WMTPixelFormatInvalid || own == other)
        continue;
      if (!(dxgi_formats[i].Flag & MTL_DXGI_FORMAT_TYPELESS) && typedCast(channel(own), channel(other))) {
        casts[i] = FormatCasts::FullyTyped;
        break;
      }
      casts[i] = FormatCasts::FamilyOnly;
    }
  }
  return casts;
}();

} // namespace

FormatCasts
CastsAcrossLayouts(uint32_t format) {
  if (mullion_is_swizzled_format(format))
    format = mullion_swizzled_base(format);
  return format < cast_layouts.size() ? cast_layouts[format] : FormatCasts::None;
}

double
ClampFloatRTVClearColor(float val, float min, float max, int fraction_bits = 10) {
  if (!std::isfinite(val) || val == 0)
    return val;
  val = std::clamp(val, min, max);
  // D3D11.3 3.1.5/6 and 3.2.2 require narrow float conversion toward zero, preserving denorms.
  constexpr int minimum_exponent = -14;
  int exponent;
  std::frexp(val, &exponent);
  const int scale = std::min(fraction_bits + 1 - exponent, fraction_bits - minimum_exponent);
  return std::ldexp(std::trunc(std::ldexp(val, scale)), -scale);
}

double
ClampIntegerRTVClearColor(float val, int64_t min, int64_t max) {
  if (std::isnan(val))
    return 0;
  return std::clamp<double>(val, min, max);
}

constexpr double kHalfMin = -65504;
constexpr double kHalfMax = 65504;

void
SanitizeRTVClearColor(WMTPixelFormat format, WMTClearColor &color) {
  switch (format) {
  case WMTPixelFormatR16Float:
  case WMTPixelFormatRG16Float:
  case WMTPixelFormatRGBA16Float:
    color.r = ClampFloatRTVClearColor(color.r, kHalfMin, kHalfMax);
    color.g = ClampFloatRTVClearColor(color.g, kHalfMin, kHalfMax);
    color.b = ClampFloatRTVClearColor(color.b, kHalfMin, kHalfMax);
    color.a = ClampFloatRTVClearColor(color.a, kHalfMin, kHalfMax);
    break;
  case WMTPixelFormatRG11B10Float:
    color.r = ClampFloatRTVClearColor(color.r, 0, 65024, 6);
    color.g = ClampFloatRTVClearColor(color.g, 0, 65024, 6);
    color.b = ClampFloatRTVClearColor(color.b, 0, 64512, 5);
    break;
  case WMTPixelFormatR8Uint:
  case WMTPixelFormatRG8Uint:
  case WMTPixelFormatRGBA8Uint:
    color.r = ClampIntegerRTVClearColor(color.r, 0, UINT8_MAX);
    color.g = ClampIntegerRTVClearColor(color.g, 0, UINT8_MAX);
    color.b = ClampIntegerRTVClearColor(color.b, 0, UINT8_MAX);
    color.a = ClampIntegerRTVClearColor(color.a, 0, UINT8_MAX);
    break;
  case WMTPixelFormatRGB10A2Uint: {
    // D3D11.3 19.1.3.1 defines ten color bits and two alpha bits.
    constexpr auto rgb_max = (1u << 10) - 1, alpha_max = (1u << 2) - 1;
    color.r = ClampIntegerRTVClearColor(color.r, 0, rgb_max);
    color.g = ClampIntegerRTVClearColor(color.g, 0, rgb_max);
    color.b = ClampIntegerRTVClearColor(color.b, 0, rgb_max);
    color.a = ClampIntegerRTVClearColor(color.a, 0, alpha_max);
    break;
  }
  case WMTPixelFormatR16Uint:
  case WMTPixelFormatRG16Uint:
  case WMTPixelFormatRGBA16Uint:
    color.r = ClampIntegerRTVClearColor(color.r, 0, UINT16_MAX);
    color.g = ClampIntegerRTVClearColor(color.g, 0, UINT16_MAX);
    color.b = ClampIntegerRTVClearColor(color.b, 0, UINT16_MAX);
    color.a = ClampIntegerRTVClearColor(color.a, 0, UINT16_MAX);
    break;
  case WMTPixelFormatR32Uint:
  case WMTPixelFormatRG32Uint:
  case WMTPixelFormatRGBA32Uint:
    color.r = ClampIntegerRTVClearColor(color.r, 0, UINT32_MAX);
    color.g = ClampIntegerRTVClearColor(color.g, 0, UINT32_MAX);
    color.b = ClampIntegerRTVClearColor(color.b, 0, UINT32_MAX);
    color.a = ClampIntegerRTVClearColor(color.a, 0, UINT32_MAX);
    break;
  case WMTPixelFormatR8Sint:
  case WMTPixelFormatRG8Sint:
  case WMTPixelFormatRGBA8Sint:
    color.r = ClampIntegerRTVClearColor(color.r, INT8_MIN, INT8_MAX);
    color.g = ClampIntegerRTVClearColor(color.g, INT8_MIN, INT8_MAX);
    color.b = ClampIntegerRTVClearColor(color.b, INT8_MIN, INT8_MAX);
    color.a = ClampIntegerRTVClearColor(color.a, INT8_MIN, INT8_MAX);
    break;
  case WMTPixelFormatR16Sint:
  case WMTPixelFormatRG16Sint:
  case WMTPixelFormatRGBA16Sint:
    color.r = ClampIntegerRTVClearColor(color.r, INT16_MIN, INT16_MAX);
    color.g = ClampIntegerRTVClearColor(color.g, INT16_MIN, INT16_MAX);
    color.b = ClampIntegerRTVClearColor(color.b, INT16_MIN, INT16_MAX);
    color.a = ClampIntegerRTVClearColor(color.a, INT16_MIN, INT16_MAX);
    break;
  case WMTPixelFormatR32Sint:
  case WMTPixelFormatRG32Sint:
  case WMTPixelFormatRGBA32Sint:
    color.r = ClampIntegerRTVClearColor(color.r, INT32_MIN, INT32_MAX);
    color.g = ClampIntegerRTVClearColor(color.g, INT32_MIN, INT32_MAX);
    color.b = ClampIntegerRTVClearColor(color.b, INT32_MIN, INT32_MAX);
    color.a = ClampIntegerRTVClearColor(color.a, INT32_MIN, INT32_MAX);
    break;
  default:
    break;
  }
  // load-action clears bypass the texture view's component swizzle.
  const double logical[] = {color.r, color.g, color.b, color.a};
  double physical[] = {color.r, color.g, color.b, color.a};
  auto channels = RenderTargetChannels(format);
  for (unsigned i = 0; i < std::size(logical); i++)
    physical[channels[i]] = logical[i];
  color = {physical[0], physical[1], physical[2], physical[3]};
}

std::array<uint8_t, 4>
RenderTargetChannels(WMTPixelFormat format) {
  std::array<uint8_t, 4> channels{0, 1, 2, 3};
  for (unsigned i = 0; i < channels.size() && (format & WMTPixelFormatCustomSwizzle); i++) {
    auto component = DECODE_FORMAT_COMPONENT_SWIZZLE(format, i, WMTTextureSwizzleRed + i);
    if (component >= WMTTextureSwizzleRed)
      channels[i] = component - WMTTextureSwizzleRed;
  }
  return channels;
}

std::array<float, 4>
RenderTargetColor(WMTPixelFormat format, const float color[4]) {
  auto channels = RenderTargetChannels(format);
  std::array<float, 4> stored{color[0], color[1], color[2], color[3]};
  for (unsigned i = 0; i < channels.size(); i++)
    stored[channels[i]] = color[i];
  return stored;
}

std::array<float, 2>
BorderColorRange(const MTL_DXGI_FORMAT_DESC &description) {
  // D24 is unorm on its float32 backing
  if (description.Flag & MTL_DXGI_FORMAT_EMULATED_D24)
    return {0, 1};
  auto format = WMTPixelFormat(ORIGINAL_FORMAT(description.PixelFormat));
  switch (channel(format)) {
  case Channel::Snorm:
    return {-1, 1};
  case Channel::Ufloat:
    return {0, FLT_MAX};
  case Channel::Unorm:
    return {0, 1};
  case Channel::Float:
  case Channel::Integer:
    WMTClearColor low{-FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX}, high{FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX};
    SanitizeRTVClearColor(format, low);
    SanitizeRTVClearColor(format, high);
    return {(float)low.r, (float)high.r};
  }
}


// the storage format does not grant operations excluded by the DXGI format table
FormatCapability
MTLGetDXGIFormatCapability(const MTL_DXGI_FORMAT_DESC &format, FormatCapability capability) {
  if (format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32)
    return FormatCapability::None;
  return capability;
}

bool
TypedUnorderedAccess(FormatCapability texture, FormatCapability buffer) {
  return any_bit_set(texture & FormatCapability::Write) &&
         any_bit_set(buffer & (FormatCapability::TextureBufferWrite | FormatCapability::TextureBufferReadWrite));
}

// D3D12_FORMAT_SUPPORT1 and 2 share the D3D11 bit values
constexpr uint32_t atomic_buffer_support =
    D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_ADD | D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
    D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_COMPARE_STORE_OR_COMPARE_EXCHANGE | D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE |
    D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_SIGNED_MIN_OR_MAX | D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_UNSIGNED_MIN_OR_MAX |
    D3D11_FORMAT_SUPPORT2_SHAREABLE;

static void
TextureFormatSupport(
    const MTL_DXGI_FORMAT_DESC &layout, const FormatCapabilities &format_caps, uint32_t &support1, uint32_t &support2
) {
  using enum FormatCapability;
  const auto format = layout.PlaneFormat;
  const auto pixel = layout.PixelFormat;
  const auto buffer = format_caps[layout.BufferPixelFormat];
  const bool swizzled = pixel != ORIGINAL_FORMAT(pixel);
  const bool integer = IsIntegerFormat(pixel);
  const bool sample = !integer && !(layout.Flag & MTL_DXGI_FORMAT_STENCIL_PLANER);
  constexpr auto planes = MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER;

  // D3D11.3 19.1.4 gives integer and stencil views loads without sampling, gather or generated mips
  support1 = D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD |
             D3D11_FORMAT_SUPPORT_CPU_LOCKABLE | D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE2D |
             D3D11_FORMAT_SUPPORT_TEXTURE3D | D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_MIP |
             D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT;
  if (sample)
    support1 |= D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE;
  if (!(layout.Flag & (MTL_DXGI_FORMAT_BC | planes))) {
    if (sample)
      support1 |= D3D11_FORMAT_SUPPORT_MIP_AUTOGEN;
    // a texture buffer cannot swizzle channels
    if (!swizzled && any_bit_set(buffer & (TextureBufferRead | TextureBufferWrite | TextureBufferReadWrite)))
      support1 |= D3D11_FORMAT_SUPPORT_BUFFER;
  }
  if (layout.Flag & MTL_DXGI_FORMAT_BACKBUFFER)
    support1 |= D3D11_FORMAT_SUPPORT_DISPLAY;
  if (layout.AttributeFormat) {
    support1 |= D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
    // stream output takes typed 32-bit components. RGB32 is emulated separately
    const auto family = DXGIFormatType(format);
    if (family == DXGI_FORMAT_R32_TYPELESS || family == DXGI_FORMAT_R32G32_TYPELESS ||
        family == DXGI_FORMAT_R32G32B32A32_TYPELESS)
      support1 |= D3D11_FORMAT_SUPPORT_SO_BUFFER;
  }
  if (pixel == WMTPixelFormatR32Uint || pixel == WMTPixelFormatR16Uint)
    support1 |= D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER;

  auto capability = format_caps[pixel];
  // D3D11.3 19.1.4 allows shaders to read the shared-exponent format but nothing to render to it
  if (format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
    capability = capability & Filter;
  if (layout.Flag & MTL_DXGI_FORMAT_BC)
    support1 &= ~D3D11_FORMAT_SUPPORT_TEXTURE1D;
  if (any_bit_set(capability & DepthStencil)) {
    support1 &= ~D3D11_FORMAT_SUPPORT_TEXTURE3D;
    support1 |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL;
  }
  // Metal compares R32_FLOAT and R16_UNORM color textures bound as depth (D3D11_FILTER)
  if (any_bit_set(capability & DepthStencil) || format == DXGI_FORMAT_R32_FLOAT || format == DXGI_FORMAT_R16_UNORM)
    support1 |= D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON | D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON;

  if (any_bit_set(capability & Color))
    support1 |= D3D11_FORMAT_SUPPORT_RENDER_TARGET;
  if (any_bit_set(capability & Blend))
    support1 |= D3D11_FORMAT_SUPPORT_BLENDABLE;
  // a color format Metal cannot resolve is resolved by a draw (fs_resolve_float)
  if (any_bit_set(capability & Resolve) ||
      (any_bit_set(capability & Color) && any_bit_set(capability & MSAA) && !integer))
    support1 |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE;
  if (any_bit_set(capability & MSAA))
    support1 |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
  if (TypedUnorderedAccess(capability, buffer))
    support1 |= D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
  if (any_bit_set(capability & (TextureBufferRead | TextureBufferReadWrite)))
    support2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD;
  if (any_bit_set(capability & (TextureBufferWrite | TextureBufferReadWrite)))
    support2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
  if (any_bit_set(capability & Atomic))
    support2 |= atomic_buffer_support;
  if (any_bit_set(capability & Sparse))
    support2 |= D3D11_FORMAT_SUPPORT2_TILED;

#ifndef MULLION_NO_PRIVATE_API
  // D3D11.3 17.7.1 limits logic ops to renderable UINT formats
  if (any_bit_set(capability & Color) && !(layout.Flag & MTL_DXGI_FORMAT_TYPELESS) && integer &&
      MTLGetUnsignedIntegerFormat(pixel) == pixel)
    support2 |= D3D11_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP;
#endif

  // a depth stencil target allows no shader reads. its plane views allow no rendering
  if (swizzled) {
    if (any_bit_set(capability & DepthStencil))
      support1 &= ~(D3D11_FORMAT_SUPPORT_DEPTH_STENCIL | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET);
  } else if ((layout.Flag & planes) && !(layout.Flag & MTL_DXGI_FORMAT_TYPELESS)) {
    support1 &= ~(D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
                  D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON | D3D11_FORMAT_SUPPORT_SHADER_GATHER |
                  D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON);
  }
}

int32_t
MTLQueryDXGIFormatSupport(
    WMT::Device device, uint32_t Format, const FormatCapabilities &format_caps, uint32_t &Support1, uint32_t &Support2
) {
  Support1 = Support2 = 0;
  // a swizzled view format is read as its base is: sampled and loaded, not written (mullion_swizzled_format.h)
  if (mullion_is_swizzled_format(Format)) {
    MTL_DXGI_FORMAT_DESC swizzled;
    if (FAILED(MTLQueryDXGIFormat(device, Format, swizzled)))
      return E_FAIL;
    int32_t hr = MTLQueryDXGIFormatSupport(
        device, mullion_swizzled_base(Format), format_caps, Support1, Support2
    );
    Support1 &= D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_TEXTURE3D |
                D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_SHADER_LOAD |
                D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON |
                D3D11_FORMAT_SUPPORT_MIP | D3D11_FORMAT_SUPPORT_SHADER_GATHER |
                D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON |
                (mullion_swizzled_target(Format) ? (uint32_t)(D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                                                              D3D11_FORMAT_SUPPORT_BLENDABLE |
                                                              D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET)
                                                 : 0u);
    Support2 = 0;
    return hr;
  }
  if (Format == DXGI_FORMAT_UNKNOWN) {
    Support1 = D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
    Support2 = atomic_buffer_support | D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    return S_OK;
  }

  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(device, Format, metal_format))) {
    return E_FAIL;
  }

  // Microsoft Learn, Format support for Direct3D Feature Level 10.0/11.0 hardware, RGB32 rows.
  if (metal_format.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) {
    Support1 = D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_TEXTURE3D |
               D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_MIP | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE |
               D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT;
    if (!(metal_format.Flag & MTL_DXGI_FORMAT_TYPELESS)) {
      Support1 |= D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER | D3D11_FORMAT_SUPPORT_SO_BUFFER |
                  D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
      if (Format == DXGI_FORMAT_R32G32B32_FLOAT)
        Support1 |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE;
    }
    return S_OK;
  }

  if (Format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) {
    // RGB10A2's Metal capabilities describe typed views; XR itself has only storage, scan-out and casts
    // (Microsoft Learn, DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM)
    Support1 = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE | D3D11_FORMAT_SUPPORT_DISPLAY |
               D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT | D3D11_FORMAT_SUPPORT_BACK_BUFFER_CAST;
    Support2 = D3D11_FORMAT_SUPPORT2_SHAREABLE;
    if (any_bit_set(format_caps[metal_format.PixelFormat] & FormatCapability::Sparse))
      Support2 |= D3D11_FORMAT_SUPPORT2_TILED;
    return S_OK;
  }

  if (metal_format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    auto capability = format_caps[metal_format.PixelFormat];
    MTLQueryDXGIFormat(device, Format, metal_format, 1);
    capability = capability & format_caps[metal_format.PixelFormat];
    Support1 = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_LOAD |
               D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
    if (any_bit_set(capability & FormatCapability::Filter))
      Support1 |= D3D11_FORMAT_SUPPORT_SHADER_SAMPLE;
    if (any_bit_set(capability & FormatCapability::Color))
      Support1 |= D3D11_FORMAT_SUPPORT_RENDER_TARGET;
    if (any_bit_set(capability & FormatCapability::Blend))
      Support1 |= D3D11_FORMAT_SUPPORT_BLENDABLE;
    if (any_bit_set(capability & FormatCapability::Write)) {
      Support1 |= D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
      Support2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    }
    return S_OK;
  }

  TextureFormatSupport(metal_format, format_caps, Support1, Support2);
  return S_OK;
}

uint32_t
RasterSampleCount(WMT::Device device, uint32_t count) {
  if (device.supportsTextureSampleCount(count))
    return count;
  return count == 8 && device.supportsTextureSampleCount(4) ? 4 : 0;
}

bool
HasSampleCount(WMT::Device device, const MTL_DXGI_FORMAT_DESC &format, uint32_t count, bool level_11) {
  uint32_t raster = RasterSampleCount(device, count);
  return raster == count || (raster && level_11 && format.BytesPerTexel < 16);
}

} // namespace mullion
