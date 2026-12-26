#include "ftl.hpp"
#include "mullion_format.hpp"
#include "mullion_swizzled_format.h"
#include "util_error.hpp"
#include "dxgi.h"
#include "d3d11.h"
#include <cassert>
#include <cmath>
#include <cfloat>
#include <cstdint>

#define APPEND_CAP(format, caps) textureCapabilities[format] = textureCapabilities[format] | caps;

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

constexpr FormatCapability ALL_CAP = static_cast<FormatCapability>(
    FormatCapability::Filter | FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA |
    FormatCapability::Blend | FormatCapability::Sparse | FormatCapability::Resolve
);
constexpr FormatCapability TEXTURE_BUFFER_ALL_CAP = static_cast<FormatCapability>(
    FormatCapability::TextureBufferRead | FormatCapability::TextureBufferWrite |
    FormatCapability::TextureBufferReadWrite
);
constexpr FormatCapability TEXTURE_BUFFER_READ_OR_WRITE =
    static_cast<FormatCapability>(FormatCapability::TextureBufferRead | FormatCapability::TextureBufferWrite);
constexpr FormatCapability NO_ATOMIC_RESOLVE = static_cast<FormatCapability>(
    FormatCapability::Filter | FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA |
    FormatCapability::Blend | FormatCapability::Sparse
);
constexpr FormatCapability APPLE_INT_FORMAT_CAP =
    FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA | FormatCapability::Sparse;
constexpr FormatCapability NONAPPLE_INT_FORMAT_CAP =
    FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA | FormatCapability::Sparse;

constexpr FormatCapability APPLE_INT_FORMAT_CAP_32 =
    APPLE_INT_FORMAT_CAP | FormatCapability::Atomic;

void
FormatCapabilityInspector::Inspect(WMT::Device device) {
  if (device.supportsFamily(WMTGPUFamilyApple7)) {
    // Apple 7: M1
    APPEND_CAP(WMTPixelFormatA8Unorm, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR8Unorm, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR8Unorm_sRGB, ALL_CAP)
    APPEND_CAP(WMTPixelFormatR8Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatR8Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR8Sint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)

    APPEND_CAP(WMTPixelFormatR16Unorm, NO_ATOMIC_RESOLVE | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatR16Snorm, NO_ATOMIC_RESOLVE | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatR16Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR16Sint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR16Float, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRG8Unorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG8Unorm_sRGB, ALL_CAP)
    APPEND_CAP(WMTPixelFormatRG8Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG8Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG8Sint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)

    APPEND_CAP(WMTPixelFormatB5G6R5Unorm, NO_ATOMIC_RESOLVE)
    APPEND_CAP(WMTPixelFormatA1BGR5Unorm, NO_ATOMIC_RESOLVE)
    APPEND_CAP(WMTPixelFormatABGR4Unorm, NO_ATOMIC_RESOLVE)
    APPEND_CAP(WMTPixelFormatBGR5A1Unorm, NO_ATOMIC_RESOLVE)

    APPEND_CAP(WMTPixelFormatR32Uint, APPLE_INT_FORMAT_CAP_32 | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR32Sint, APPLE_INT_FORMAT_CAP_32 | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(
        WMTPixelFormatR32Float, FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA |
                                      FormatCapability::Blend | FormatCapability::Sparse | TEXTURE_BUFFER_ALL_CAP
    )
    APPEND_CAP(WMTPixelFormatRG16Unorm, NO_ATOMIC_RESOLVE | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Snorm, NO_ATOMIC_RESOLVE | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Sint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Float, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGBA8Unorm, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA8Unorm_sRGB, ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA8Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGBA8Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA8Sint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatBGRA8Unorm, ALL_CAP | FormatCapability::TextureBufferRead)
    APPEND_CAP(WMTPixelFormatBGRA8Unorm_sRGB, ALL_CAP)

    // 32-bit packed
    APPEND_CAP(WMTPixelFormatRGB10A2Unorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatBGR10A2Unorm, ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGB10A2Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG11B10Float, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGB9E5Float, ALL_CAP)

    // 64-bit
    APPEND_CAP(WMTPixelFormatRG32Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG32Sint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(
        WMTPixelFormatRG32Float, FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA |
                                       FormatCapability::Blend | FormatCapability::Sparse | TEXTURE_BUFFER_READ_OR_WRITE
    )
    APPEND_CAP(WMTPixelFormatRGBA16Unorm, NO_ATOMIC_RESOLVE | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGBA16Snorm, NO_ATOMIC_RESOLVE | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGBA16Uint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA16Sint, APPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA16Float, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)

    // 128-bit
    APPEND_CAP(
        WMTPixelFormatRGBA32Uint,
        FormatCapability::Write | FormatCapability::Color | FormatCapability::Sparse | TEXTURE_BUFFER_ALL_CAP
    )
    APPEND_CAP(
        WMTPixelFormatRGBA32Sint,
        FormatCapability::Write | FormatCapability::Color | FormatCapability::Sparse | TEXTURE_BUFFER_ALL_CAP
    )
    APPEND_CAP(
        WMTPixelFormatRGBA32Float, FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA |
                                         FormatCapability::Sparse | FormatCapability::Blend | TEXTURE_BUFFER_ALL_CAP
    )

    // compressed
    if (device.supportsBCTextureCompression()) {
      // BC
      APPEND_CAP(WMTPixelFormatBC1_RGBA, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC1_RGBA_sRGB, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC2_RGBA, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC2_RGBA_sRGB, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC3_RGBA, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC3_RGBA_sRGB, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC4_RUnorm, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC4_RSnorm, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC5_RGSnorm, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC5_RGUnorm, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC6H_RGBUfloat, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC6H_RGBFloat, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC7_RGBAUnorm, FormatCapability::Filter | FormatCapability::Sparse)
      APPEND_CAP(WMTPixelFormatBC7_RGBAUnorm_sRGB, FormatCapability::Filter | FormatCapability::Sparse)
    }

    // YUV
    APPEND_CAP(WMTPixelFormatGBGR422, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBGRG422, FormatCapability::Filter)

    // depth & stencil
    APPEND_CAP(
        WMTPixelFormatDepth16Unorm,
        FormatCapability::Filter | FormatCapability::MSAA | FormatCapability::Resolve | FormatCapability::DepthStencil
    )
    APPEND_CAP(
        WMTPixelFormatDepth32Float,
        FormatCapability::MSAA | FormatCapability::Resolve | FormatCapability::DepthStencil
    )
    APPEND_CAP(WMTPixelFormatStencil8, FormatCapability::MSAA | FormatCapability::DepthStencil)
    // APPEND_CAP(WMTPixelFormatDepth24Unorm_Stencil8, 0); // not available
    APPEND_CAP(
        WMTPixelFormatDepth32Float_Stencil8,
        FormatCapability::MSAA | FormatCapability::Resolve | FormatCapability::DepthStencil
    )
    // APPEND_CAP(WMTPixelFormatX24_Stencil8, 0) // not available
    APPEND_CAP(WMTPixelFormatX32_Stencil8, FormatCapability::MSAA | FormatCapability::DepthStencil)

    // extended range
    APPEND_CAP(WMTPixelFormatBGRA10_XR, ALL_CAP)
    APPEND_CAP(WMTPixelFormatBGRA10_XR_sRGB, ALL_CAP)
    APPEND_CAP(WMTPixelFormatBGR10_XR, ALL_CAP)
    APPEND_CAP(WMTPixelFormatBGR10_XR_sRGB, ALL_CAP)

    // depth and stencil textures are sparse where sparse textures have placement heaps (Metal feature set tables,
    // notes 5 and 10), and below Apple9 the GPU says whether it filters and resolves 32-bit floats (note 6)
    if (device.supportsPlacementSparse())
      for (auto format : {WMTPixelFormatDepth16Unorm, WMTPixelFormatDepth32Float, WMTPixelFormatStencil8})
        APPEND_CAP(format, FormatCapability::Sparse)
    if (device.supports32BitFloatFiltering())
      for (auto format : {WMTPixelFormatR32Float, WMTPixelFormatRG32Float, WMTPixelFormatRGBA32Float})
        APPEND_CAP(format, FormatCapability::Filter | FormatCapability::Resolve)
    // and whether it multisamples 128-bit integers (MTLDevice.supports32BitMSAA)
    if (device.supports32BitMSAA())
      for (auto format : {WMTPixelFormatRGBA32Uint, WMTPixelFormatRGBA32Sint})
        APPEND_CAP(format, FormatCapability::MSAA)

    if (!device.supportsFamily(WMTGPUFamilyApple8)) {
      return;
    }
    // Apple 8: M2

    APPEND_CAP(WMTPixelFormatRG32Uint, FormatCapability::Atomic)

    if (!device.supportsFamily(WMTGPUFamilyApple9)) {
      return;
    }
    // Apple 9: M3+

    APPEND_CAP(WMTPixelFormatR32Float, ALL_CAP)
    APPEND_CAP(WMTPixelFormatRG32Float, ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA32Float, ALL_CAP)
  } else if (device.supportsFamily(WMTGPUFamilyMac2)) {

    APPEND_CAP(WMTPixelFormatA8Unorm, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR8Unorm, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR8Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatR8Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR8Sint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)

    APPEND_CAP(WMTPixelFormatR16Unorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatR16Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatR16Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR16Sint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatR16Float, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)

    APPEND_CAP(WMTPixelFormatRG8Unorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG8Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG8Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG8Sint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)

    APPEND_CAP(WMTPixelFormatR32Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP | FormatCapability::Atomic)
    APPEND_CAP(WMTPixelFormatR32Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP | FormatCapability::Atomic)
    APPEND_CAP(WMTPixelFormatR32Float, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)

    APPEND_CAP(WMTPixelFormatRG16Unorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Sint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG16Float, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)

    APPEND_CAP(WMTPixelFormatRGBA8Unorm, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA8Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(
        WMTPixelFormatRGBA8Unorm_sRGB, FormatCapability::Filter | FormatCapability::Color | FormatCapability::MSAA |
                                             FormatCapability::Resolve | FormatCapability::Blend
    )
    APPEND_CAP(WMTPixelFormatRGBA8Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA8Sint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatBGRA8Unorm, ALL_CAP | FormatCapability::TextureBufferRead)
    APPEND_CAP(
        WMTPixelFormatBGRA8Unorm_sRGB, FormatCapability::Filter | FormatCapability::Color | FormatCapability::MSAA |
                                             FormatCapability::Resolve | FormatCapability::Blend
    )

    // 32-bit packed
    APPEND_CAP(WMTPixelFormatRGB10A2Unorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatBGR10A2Unorm, ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGB10A2Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG11B10Float, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGB9E5Float, FormatCapability::Filter)

    // 64-bit
    APPEND_CAP(WMTPixelFormatRG32Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG32Sint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRG32Float, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGBA16Unorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGBA16Snorm, ALL_CAP | TEXTURE_BUFFER_READ_OR_WRITE)
    APPEND_CAP(WMTPixelFormatRGBA16Uint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA16Sint, NONAPPLE_INT_FORMAT_CAP | TEXTURE_BUFFER_ALL_CAP)
    APPEND_CAP(WMTPixelFormatRGBA16Float, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)

    // 128-bit
    APPEND_CAP(
        WMTPixelFormatRGBA32Uint,
        FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA | TEXTURE_BUFFER_ALL_CAP
    )
    APPEND_CAP(
        WMTPixelFormatRGBA32Sint,
        FormatCapability::Write | FormatCapability::Color | FormatCapability::MSAA | TEXTURE_BUFFER_ALL_CAP
    )
    APPEND_CAP(WMTPixelFormatRGBA32Float, ALL_CAP | TEXTURE_BUFFER_ALL_CAP)

    // compressed : TODO

    // BC
    APPEND_CAP(WMTPixelFormatBC1_RGBA, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC1_RGBA_sRGB, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC2_RGBA, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC2_RGBA_sRGB, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC3_RGBA, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC3_RGBA_sRGB, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC4_RUnorm, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC4_RSnorm, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC5_RGSnorm, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC5_RGUnorm, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC6H_RGBUfloat, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC6H_RGBFloat, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC7_RGBAUnorm, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBC7_RGBAUnorm_sRGB, FormatCapability::Filter)

    // YUV
    APPEND_CAP(WMTPixelFormatGBGR422, FormatCapability::Filter)
    APPEND_CAP(WMTPixelFormatBGRG422, FormatCapability::Filter)

    // depth & stencil
    APPEND_CAP(
        WMTPixelFormatDepth16Unorm,
        FormatCapability::Filter | FormatCapability::MSAA | FormatCapability::Resolve | FormatCapability::DepthStencil
    )
    APPEND_CAP(
        WMTPixelFormatDepth32Float,
        FormatCapability::Filter | FormatCapability::MSAA | FormatCapability::Resolve | FormatCapability::DepthStencil
    )
    APPEND_CAP(WMTPixelFormatStencil8, FormatCapability::MSAA | FormatCapability::DepthStencil)
    // APPEND_CAP(
    //     WMTPixelFormatDepth24Unorm_Stencil8,
    //     FormatCapability::Filter | FormatCapability::MSAA | FormatCapability::Resolve | FormatCapability::DepthStencil
    // );
    APPEND_CAP(
        WMTPixelFormatDepth32Float_Stencil8,
        FormatCapability::MSAA | FormatCapability::Resolve | FormatCapability::DepthStencil
    )
    // APPEND_CAP(WMTPixelFormatX24_Stencil8, FormatCapability::MSAA | FormatCapability::DepthStencil)
    APPEND_CAP(WMTPixelFormatX32_Stencil8, FormatCapability::MSAA | FormatCapability::DepthStencil)

    // extended range
    // APPEND_CAP(WMTPixelFormatBGRA10_XR, ALL_CAP) // not available
    // APPEND_CAP(WMTPixelFormatBGRA10_XR_sRGB, ALL_CAP)  // not available
    // APPEND_CAP(WMTPixelFormatBGR10_XR, ALL_CAP)  // not available
    // APPEND_CAP(WMTPixelFormatBGR10_XR_sRGB, ALL_CAP)  // not available

    return;
  } else {
    throw MTLD3DError("Invalid MTLDevice");
  }
};

WMTPixelFormat
Forget_sRGB(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR8Unorm_sRGB:
    return WMTPixelFormatR8Unorm;
  case WMTPixelFormatRG8Unorm_sRGB:
    return WMTPixelFormatRG8Unorm;
  case WMTPixelFormatRGBA8Unorm_sRGB:
    return WMTPixelFormatRGBA8Unorm;
  case WMTPixelFormatBGRA8Unorm_sRGB:
    return WMTPixelFormatBGRA8Unorm;
  case WMTPixelFormatBGRX8Unorm_sRGB:
    return WMTPixelFormatBGRX8Unorm;
  case WMTPixelFormatBGR10_XR_sRGB:
    return WMTPixelFormatBGR10_XR;
  case WMTPixelFormatBGRA10_XR_sRGB:
    return WMTPixelFormatBGRA10_XR;
  case WMTPixelFormatBC1_RGBA_sRGB:
    return WMTPixelFormatBC1_RGBA;
  case WMTPixelFormatBC2_RGBA_sRGB:
    return WMTPixelFormatBC2_RGBA;
  case WMTPixelFormatBC3_RGBA_sRGB:
    return WMTPixelFormatBC3_RGBA;
  case WMTPixelFormatBC7_RGBAUnorm_sRGB:
    return WMTPixelFormatBC7_RGBAUnorm;
  case WMTPixelFormatPVRTC_RGBA_2BPP_sRGB:
    return WMTPixelFormatPVRTC_RGBA_2BPP;
  case WMTPixelFormatPVRTC_RGBA_4BPP_sRGB:
    return WMTPixelFormatPVRTC_RGBA_4BPP;
  case WMTPixelFormatPVRTC_RGB_2BPP_sRGB:
    return WMTPixelFormatPVRTC_RGB_2BPP;
  case WMTPixelFormatPVRTC_RGB_4BPP_sRGB:
    return WMTPixelFormatPVRTC_RGB_4BPP;
  case WMTPixelFormatEAC_RGBA8_sRGB:
    return WMTPixelFormatEAC_RGBA8;
  case WMTPixelFormatETC2_RGB8_sRGB:
    return WMTPixelFormatETC2_RGB8;
  case WMTPixelFormatETC2_RGB8A1_sRGB:
    return WMTPixelFormatETC2_RGB8A1;
  default:
    return format;
  }
}

WMTPixelFormat
Recall_sRGB(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR8Unorm:
    return WMTPixelFormatR8Unorm_sRGB;
  case WMTPixelFormatRG8Unorm:
    return WMTPixelFormatRG8Unorm_sRGB;
  case WMTPixelFormatRGBA8Unorm:
    return WMTPixelFormatRGBA8Unorm_sRGB;
  case WMTPixelFormatBGRA8Unorm:
    return WMTPixelFormatBGRA8Unorm_sRGB;
  case WMTPixelFormatBGRX8Unorm:
    return WMTPixelFormatBGRX8Unorm_sRGB;
  case WMTPixelFormatBGR10_XR:
    return WMTPixelFormatBGR10_XR_sRGB;
  case WMTPixelFormatBGRA10_XR:
    return WMTPixelFormatBGRA10_XR_sRGB;
  case WMTPixelFormatBC1_RGBA:
    return WMTPixelFormatBC1_RGBA_sRGB;
  case WMTPixelFormatBC2_RGBA:
    return WMTPixelFormatBC2_RGBA_sRGB;
  case WMTPixelFormatBC3_RGBA:
    return WMTPixelFormatBC3_RGBA_sRGB;
  case WMTPixelFormatBC7_RGBAUnorm:
    return WMTPixelFormatBC7_RGBAUnorm_sRGB;
  case WMTPixelFormatPVRTC_RGBA_2BPP:
    return WMTPixelFormatPVRTC_RGBA_2BPP_sRGB;
  case WMTPixelFormatPVRTC_RGBA_4BPP:
    return WMTPixelFormatPVRTC_RGBA_4BPP_sRGB;
  case WMTPixelFormatPVRTC_RGB_2BPP:
    return WMTPixelFormatPVRTC_RGB_2BPP_sRGB;
  case WMTPixelFormatPVRTC_RGB_4BPP:
    return WMTPixelFormatPVRTC_RGB_4BPP_sRGB;
  case WMTPixelFormatEAC_RGBA8:
    return WMTPixelFormatEAC_RGBA8_sRGB;
  case WMTPixelFormatETC2_RGB8:
    return WMTPixelFormatETC2_RGB8_sRGB;
  case WMTPixelFormatETC2_RGB8A1:
    return WMTPixelFormatETC2_RGB8A1_sRGB;
  default:
    return format;
  }
}

bool
IsBlockCompressionFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatBC1_RGBA:
  case WMTPixelFormatBC1_RGBA_sRGB:
  case WMTPixelFormatBC2_RGBA:
  case WMTPixelFormatBC2_RGBA_sRGB:
  case WMTPixelFormatBC3_RGBA:
  case WMTPixelFormatBC3_RGBA_sRGB:
  case WMTPixelFormatBC4_RUnorm:
  case WMTPixelFormatBC4_RSnorm:
  case WMTPixelFormatBC5_RGUnorm:
  case WMTPixelFormatBC5_RGSnorm:
  case WMTPixelFormatBC6H_RGBUfloat:
  case WMTPixelFormatBC6H_RGBFloat:
  case WMTPixelFormatBC7_RGBAUnorm:
  case WMTPixelFormatBC7_RGBAUnorm_sRGB:
    return true;
  default:
    break;
  }
  return false;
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

uint32_t DXGIFormatType(uint32_t format) {
  if (mullion_is_swizzled_format(format))
    return DXGIFormatType(mullion_swizzled_base(format));
  // type groups from D3D11.3 19.1.4 and XR (Microsoft Learn, Casting Ability of XR Formats)
  static constexpr uint32_t groups[][2] = {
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
  if (format == DXGI_FORMAT_B8G8R8A8_UNORM)
    return DXGI_FORMAT_B8G8R8A8_TYPELESS;
  if (format == DXGI_FORMAT_B8G8R8X8_UNORM)
    return DXGI_FORMAT_B8G8R8X8_TYPELESS;
  for (auto &group : groups)
    if (format >= group[0] && format <= group[1])
      return group[0];
  return format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM ? DXGI_FORMAT_R10G10B10A2_TYPELESS : format;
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
  description.PixelFormat = WMTPixelFormatInvalid;
  description.BufferPixelFormat = WMTPixelFormatInvalid;
  description.AttributeFormat = WMTAttributeFormatInvalid;
  description.BytesPerTexel = 0;
  description.PlanarCount = 1;
  description.Flag = 0;
  description.PlaneFormat = format;
  description.SubsampleWidth = description.SubsampleHeight = 1;

  switch (format) {
  case DXGI_FORMAT_R32G32B32A32_TYPELESS: {
    description.PixelFormat = WMTPixelFormatRGBA32Uint;
    description.BytesPerTexel = 16;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R32G32B32A32_UINT: {
    description.PixelFormat = WMTPixelFormatRGBA32Uint;
    description.AttributeFormat = WMTAttributeFormatUInt4;
    description.BytesPerTexel = 16;
    break;
  }
  case DXGI_FORMAT_R32G32B32A32_SINT: {
    description.PixelFormat = WMTPixelFormatRGBA32Sint;
    description.AttributeFormat = WMTAttributeFormatInt4;
    description.BytesPerTexel = 16;
    break;
  }
  case DXGI_FORMAT_R32G32B32A32_FLOAT: {
    description.PixelFormat = WMTPixelFormatRGBA32Float;
    description.AttributeFormat = WMTAttributeFormatFloat4;
    description.BytesPerTexel = 16;
    break;
  }
  case DXGI_FORMAT_R32G32B32_TYPELESS: {
    description.PixelFormat = WMTPixelFormat(WMTPixelFormatRGBA32Uint | WMTPixelFormatRGB1Swizzle);
    description.BufferPixelFormat = WMTPixelFormatR32Uint;
    description.BytesPerTexel = 12;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_EMULATED_RGB32;
    break;
  }
  case DXGI_FORMAT_R32G32B32_UINT: {
    description.PixelFormat = WMTPixelFormat(WMTPixelFormatRGBA32Uint | WMTPixelFormatRGB1Swizzle);
    description.BufferPixelFormat = WMTPixelFormatR32Uint;
    description.AttributeFormat = WMTAttributeFormatUInt3;
    description.BytesPerTexel = 12;
    description.Flag = MTL_DXGI_FORMAT_EMULATED_RGB32;
    break;
  }
  case DXGI_FORMAT_R32G32B32_SINT: {
    description.PixelFormat = WMTPixelFormat(WMTPixelFormatRGBA32Sint | WMTPixelFormatRGB1Swizzle);
    description.BufferPixelFormat = WMTPixelFormatR32Sint;
    description.AttributeFormat = WMTAttributeFormatInt3;
    description.BytesPerTexel = 12;
    description.Flag = MTL_DXGI_FORMAT_EMULATED_RGB32;
    break;
  }
  case DXGI_FORMAT_R32G32B32_FLOAT: {
    description.PixelFormat = WMTPixelFormat(WMTPixelFormatRGBA32Float | WMTPixelFormatRGB1Swizzle);
    description.BufferPixelFormat = WMTPixelFormatR32Float;
    description.AttributeFormat = WMTAttributeFormatFloat3;
    description.BytesPerTexel = 12;
    description.Flag = MTL_DXGI_FORMAT_EMULATED_RGB32;
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
    description.PixelFormat = WMTPixelFormatRGBA16Float;
    description.BytesPerTexel = 8;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_FLOAT: {
    description.PixelFormat = WMTPixelFormatRGBA16Float;
    description.AttributeFormat = WMTAttributeFormatHalf4;
    description.BytesPerTexel = 8;
    description.Flag = MTL_DXGI_FORMAT_BACKBUFFER; // 11.1
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_UNORM: {
    description.PixelFormat = WMTPixelFormatRGBA16Unorm;
    description.AttributeFormat = WMTAttributeFormatUShort4Normalized;
    description.BytesPerTexel = 8;
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_UINT: {
    description.PixelFormat = WMTPixelFormatRGBA16Uint;
    description.AttributeFormat = WMTAttributeFormatUShort4;
    description.BytesPerTexel = 8;
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_SNORM: {
    description.PixelFormat = WMTPixelFormatRGBA16Snorm;
    description.AttributeFormat = WMTAttributeFormatShort4Normalized;
    description.BytesPerTexel = 8;
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_SINT: {
    description.PixelFormat = WMTPixelFormatRGBA16Sint;
    description.AttributeFormat = WMTAttributeFormatShort4;
    description.BytesPerTexel = 8;
    break;
  }
  case DXGI_FORMAT_R32G32_TYPELESS: {
    description.PixelFormat = WMTPixelFormatRG32Uint;
    description.BytesPerTexel = 8;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R32G32_FLOAT: {
    description.PixelFormat = WMTPixelFormatRG32Float;
    description.AttributeFormat = WMTAttributeFormatFloat2;
    description.BytesPerTexel = 8;
    break;
  }
  case DXGI_FORMAT_R32G32_UINT: {
    description.PixelFormat = WMTPixelFormatRG32Uint;
    description.AttributeFormat = WMTAttributeFormatUInt2;
    description.BytesPerTexel = 8;
    break;
  }
  case DXGI_FORMAT_R32G32_SINT: {
    description.PixelFormat = WMTPixelFormatRG32Sint;
    description.AttributeFormat = WMTAttributeFormatInt2;
    description.BytesPerTexel = 8;
    break;
  }
  case DXGI_FORMAT_R32G8X24_TYPELESS: {
    description.PixelFormat = WMTPixelFormatDepth32Float_Stencil8;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER |
                       MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL;
    description.BytesPerTexel = 8;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: {
    description.PixelFormat = WMTPixelFormatDepth32Float_Stencil8;
    description.Flag = MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER |
                       MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL;
    description.BytesPerTexel = 8;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: {
    description.PixelFormat = WMTPixelFormatR32X8X32;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_DEPTH_PLANER;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: {
    description.PixelFormat = WMTPixelFormatX32G8X32;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_STENCIL_PLANER;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
    description.PixelFormat = WMTPixelFormatRGB10A2Uint;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case MULLION_FORMAT_B10G10R10A2_UNORM: {
    description.PixelFormat = WMTPixelFormatBGR10A2Unorm;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_BACKBUFFER;
    break;
  }
  case DXGI_FORMAT_R10G10B10A2_UNORM: {
    description.PixelFormat = WMTPixelFormatRGB10A2Unorm;
    description.AttributeFormat = WMTAttributeFormatUInt1010102Normalized;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_BACKBUFFER; // 11.1
    break;
  }
  case DXGI_FORMAT_R10G10B10A2_UINT: {
    description.PixelFormat = WMTPixelFormatRGB10A2Uint;
    description.AttributeFormat = WMTAttributeFormatUInt1010102;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R11G11B10_FLOAT: {
    description.PixelFormat = WMTPixelFormatRG11B10Float;
    description.AttributeFormat = WMTAttributeFormatFloatRG11B10;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R8G8B8A8_TYPELESS: {
    description.PixelFormat = WMTPixelFormatRGBA8Unorm;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R8G8B8A8_UNORM: {
    description.PixelFormat = WMTPixelFormatRGBA8Unorm;
    description.AttributeFormat = WMTAttributeFormatUChar4Normalized;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_BACKBUFFER; // 11.1, swizzle from BGRA8Unorm
    // FIXME: backbuffer format not supported!
    // need some workaround for GetDisplayModeList
    break;
  }
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: {
    description.PixelFormat = WMTPixelFormatRGBA8Unorm_sRGB;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_BACKBUFFER; // 11.1, swizzle from BGRA8Unorm
    break;
  }
  case DXGI_FORMAT_R8G8B8A8_UINT: {
    description.PixelFormat = WMTPixelFormatRGBA8Uint;
    description.AttributeFormat = WMTAttributeFormatUChar4;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R8G8B8A8_SNORM: {
    description.PixelFormat = WMTPixelFormatRGBA8Snorm;
    description.AttributeFormat = WMTAttributeFormatChar4Normalized;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R8G8B8A8_SINT: {
    description.PixelFormat = WMTPixelFormatRGBA8Sint;
    description.AttributeFormat = WMTAttributeFormatChar4;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R16G16_TYPELESS: {
    description.PixelFormat = WMTPixelFormatRG16Uint;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R16G16_FLOAT: {
    description.PixelFormat = WMTPixelFormatRG16Float;
    description.AttributeFormat = WMTAttributeFormatHalf2;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R16G16_UNORM: {
    description.PixelFormat = WMTPixelFormatRG16Unorm;
    description.AttributeFormat = WMTAttributeFormatUShort2Normalized;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R16G16_UINT: {
    description.PixelFormat = WMTPixelFormatRG16Uint;
    description.AttributeFormat = WMTAttributeFormatUShort2;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R16G16_SNORM: {
    description.PixelFormat = WMTPixelFormatRG16Snorm;
    description.AttributeFormat = WMTAttributeFormatShort2Normalized;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R16G16_SINT: {
    description.PixelFormat = WMTPixelFormatRG16Sint;
    description.AttributeFormat = WMTAttributeFormatShort2;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R32_TYPELESS: {
    description.PixelFormat = WMTPixelFormatR32Uint;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_D32_FLOAT: {
    description.PixelFormat = WMTPixelFormatDepth32Float;
    description.Flag = MTL_DXGI_FORMAT_DEPTH_PLANER;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R32_FLOAT: {
    description.PixelFormat = WMTPixelFormatR32Float;
    description.AttributeFormat = WMTAttributeFormatFloat;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R32_UINT: {
    description.PixelFormat = WMTPixelFormatR32Uint;
    description.AttributeFormat = WMTAttributeFormatUInt;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R32_SINT: {
    description.PixelFormat = WMTPixelFormatR32Sint;
    description.AttributeFormat = WMTAttributeFormatInt;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R24G8_TYPELESS: {
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER |
                       MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL | MTL_DXGI_FORMAT_EMULATED_D24;
    description.PixelFormat = WMTPixelFormatDepth32Float_Stencil8;
    description.BytesPerTexel = 4;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_D24_UNORM_S8_UINT: {
    description.Flag = MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER |
                       MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL | MTL_DXGI_FORMAT_EMULATED_D24;
    description.PixelFormat = WMTPixelFormatDepth32Float_Stencil8;
    description.BytesPerTexel = 4;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: {
    description.Flag = MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_EMULATED_D24;
    description.PixelFormat = WMTPixelFormatR32X8X32;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT: {
    description.Flag = MTL_DXGI_FORMAT_STENCIL_PLANER | MTL_DXGI_FORMAT_EMULATED_D24;
    description.PixelFormat = WMTPixelFormatX32G8X32;
    description.PlanarCount = 2;
    break;
  }
  case DXGI_FORMAT_R8G8_TYPELESS: {
    description.PixelFormat = WMTPixelFormatRG8Uint;
    description.BytesPerTexel = 2;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R8G8_UNORM: {
    description.PixelFormat = WMTPixelFormatRG8Unorm;
    description.AttributeFormat = WMTAttributeFormatUChar2Normalized;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R8G8_UINT: {
    description.PixelFormat = WMTPixelFormatRG8Uint;
    description.AttributeFormat = WMTAttributeFormatUChar2;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R8G8_SNORM: {
    description.PixelFormat = WMTPixelFormatRG8Snorm;
    description.AttributeFormat = WMTAttributeFormatChar2Normalized;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R8G8_SINT: {
    description.PixelFormat = WMTPixelFormatRG8Sint;
    description.AttributeFormat = WMTAttributeFormatChar2;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R16_TYPELESS: {
    description.PixelFormat = WMTPixelFormatR16Uint;
    description.BytesPerTexel = 2;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R16_FLOAT: {
    description.PixelFormat = WMTPixelFormatR16Float;
    description.AttributeFormat = WMTAttributeFormatHalf;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_D16_UNORM: {
    description.PixelFormat = WMTPixelFormatDepth16Unorm;
    description.Flag = MTL_DXGI_FORMAT_DEPTH_PLANER;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R16_UNORM: {
    description.PixelFormat = WMTPixelFormatR16Unorm;
    description.AttributeFormat = WMTAttributeFormatUShortNormalized;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R16_UINT: {
    description.PixelFormat = WMTPixelFormatR16Uint;
    description.AttributeFormat = WMTAttributeFormatUShort;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R16_SNORM: {
    description.PixelFormat = WMTPixelFormatR16Snorm;
    description.AttributeFormat = WMTAttributeFormatShortNormalized;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R16_SINT: {
    description.PixelFormat = WMTPixelFormatR16Sint;
    description.AttributeFormat = WMTAttributeFormatShort;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_R8_TYPELESS: {
    description.PixelFormat = WMTPixelFormatR8Uint;
    description.BytesPerTexel = 1;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_R8_UNORM: {
    description.PixelFormat = WMTPixelFormatR8Unorm;
    description.AttributeFormat = WMTAttributeFormatUCharNormalized;
    description.BytesPerTexel = 1;
    break;
  }
  case DXGI_FORMAT_R8_UINT: {
    description.PixelFormat = WMTPixelFormatR8Uint;
    description.AttributeFormat = WMTAttributeFormatUChar;
    description.BytesPerTexel = 1;
    break;
  }
  case DXGI_FORMAT_R8_SNORM: {
    description.PixelFormat = WMTPixelFormatR8Snorm;
    description.AttributeFormat = WMTAttributeFormatCharNormalized;
    description.BytesPerTexel = 1;
    break;
  }
  case DXGI_FORMAT_R8_SINT: {
    description.PixelFormat = WMTPixelFormatR8Sint;
    description.AttributeFormat = WMTAttributeFormatChar;
    description.BytesPerTexel = 1;
    break;
  }
  case DXGI_FORMAT_A8_UNORM: {
    description.PixelFormat = WMTPixelFormatA8Unorm;
    description.BytesPerTexel = 1;
    break;
  }
  case DXGI_FORMAT_R1_UNORM: {
    description.PlanarCount = 0;
    return E_FAIL;
  }
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: {
    description.PixelFormat = WMTPixelFormatRGB9E5Float;
    description.BytesPerTexel = 4;
    break;
  }
  // Metal's BGRG422 and GBGR422 are not these: inside a row a texel reads red and blue that are neither its pair's
  // nor a neighbour's (an M5 Pro), where D3D replicates the pair's (D3D11.3 19.4)
  case DXGI_FORMAT_R8G8_B8G8_UNORM:
  case DXGI_FORMAT_G8R8_G8B8_UNORM:
    return E_FAIL;
  case DXGI_FORMAT_BC1_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBC1_RGBA;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BC;
    description.BlockSize = 8;
    break;
  }
  /**
  from doc:
  Reinterpretation of image data between pixel formats is supported:
  - sRGB and non-sRGB forms of the same compressed format
  */
  case DXGI_FORMAT_BC1_UNORM: {
    description.PixelFormat = WMTPixelFormatBC1_RGBA;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 8;
    break;
  }
  case DXGI_FORMAT_BC1_UNORM_SRGB: {
    description.PixelFormat = WMTPixelFormatBC1_RGBA_sRGB;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 8;
    break;
  }
  case DXGI_FORMAT_BC2_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBC2_RGBA;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC2_UNORM: {
    description.PixelFormat = WMTPixelFormatBC2_RGBA;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC2_UNORM_SRGB: {
    description.PixelFormat = WMTPixelFormatBC2_RGBA_sRGB;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC3_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBC3_RGBA;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC3_UNORM: {
    description.PixelFormat = WMTPixelFormatBC3_RGBA;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC3_UNORM_SRGB: {
    description.PixelFormat = WMTPixelFormatBC3_RGBA_sRGB;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC4_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBC4_RUnorm;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BC;
    description.BlockSize = 8;
    break;
  }
  case DXGI_FORMAT_BC4_UNORM: {
    description.PixelFormat = WMTPixelFormatBC4_RUnorm;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 8;
    break;
  }
  case DXGI_FORMAT_BC4_SNORM: {
    description.PixelFormat = WMTPixelFormatBC4_RSnorm;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 8;
    break;
  }
  case DXGI_FORMAT_BC5_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBC5_RGUnorm;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC5_UNORM: {
    description.PixelFormat = WMTPixelFormatBC5_RGUnorm;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC5_SNORM: {
    description.PixelFormat = WMTPixelFormatBC5_RGSnorm;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_B5G6R5_UNORM: {
    description.PixelFormat = WMTPixelFormatB5G6R5Unorm;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_B5G5R5A1_UNORM: {
    description.PixelFormat = WMTPixelFormatBGR5A1Unorm;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_B8G8R8A8_UNORM: {
    description.PixelFormat = WMTPixelFormatBGRA8Unorm;
    description.AttributeFormat = WMTAttributeFormatUChar4Normalized_BGRA;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_BACKBUFFER; // 11.1
    break;
  }
  case DXGI_FORMAT_B8G8R8X8_UNORM: {
    description.PixelFormat = WMTPixelFormatBGRX8Unorm;
    description.AttributeFormat = WMTAttributeFormatUChar4Normalized_BGRX;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM: {
    // only scan-out decodes XR; views are ordinary 10:10:10:2 (Microsoft Learn, Casting Ability of XR Formats)
    description.PixelFormat = WMTPixelFormatRGB10A2Unorm;
    description.BytesPerTexel = sizeof(uint32_t);
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BACKBUFFER;
    break;
  }
  case DXGI_FORMAT_B8G8R8A8_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBGRA8Unorm;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: {
    description.PixelFormat = WMTPixelFormatBGRA8Unorm_sRGB;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_BACKBUFFER; // 11.1
    break;
  }
  case DXGI_FORMAT_B8G8R8X8_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBGRX8Unorm;
    description.BytesPerTexel = 4;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    break;
  }
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: {
    description.PixelFormat = WMTPixelFormatBGRX8Unorm_sRGB;
    description.BytesPerTexel = 4;
    break;
  }
  case DXGI_FORMAT_BC6H_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBC6H_RGBUfloat;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC6H_UF16: {
    description.PixelFormat = WMTPixelFormatBC6H_RGBUfloat;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC6H_SF16: {
    description.PixelFormat = WMTPixelFormatBC6H_RGBFloat;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC7_TYPELESS: {
    description.PixelFormat = WMTPixelFormatBC7_RGBAUnorm;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS | MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC7_UNORM: {
    description.PixelFormat = WMTPixelFormatBC7_RGBAUnorm;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_BC7_UNORM_SRGB: {
    description.PixelFormat = WMTPixelFormatBC7_RGBAUnorm_sRGB;
    description.Flag = MTL_DXGI_FORMAT_BC;
    description.BlockSize = 16;
    break;
  }
  case DXGI_FORMAT_B4G4R4A4_UNORM:  {
    description.PixelFormat = WMTPixelFormatBGRA4Unorm;
    description.BytesPerTexel = 2;
    break;
  }
  // R in the high 4 bits, A in the low (vkd3d-proton's VK_FORMAT_R4G4B4A4_UNORM_PACK16)
  case DXGI_FORMAT_A4B4G4R4_UNORM: {
    description.PixelFormat = WMTPixelFormatABGR4Unorm;
    description.BytesPerTexel = 2;
    break;
  }
  case DXGI_FORMAT_AYUV:
  case DXGI_FORMAT_Y410:
  case DXGI_FORMAT_Y416:
  case DXGI_FORMAT_420_OPAQUE:
  case DXGI_FORMAT_YUY2:
  case DXGI_FORMAT_Y210:
  case DXGI_FORMAT_Y216:
  case DXGI_FORMAT_AI44:
  case DXGI_FORMAT_IA44:
  case DXGI_FORMAT_P8:
  case DXGI_FORMAT_A8P8:
  case DXGI_FORMAT_UNKNOWN:
    return E_FAIL;
  case DXGI_FORMAT_NV12: {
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
    break;
  }
  // layout metadata exists even without Metal storage (DirectX-Headers, GetPlaneCount)
  case DXGI_FORMAT_P010:
  case DXGI_FORMAT_P016:
  case DXGI_FORMAT_NV11:
  case DXGI_FORMAT_P208:
    description.PlanarCount = 2;
    return E_FAIL;
  case DXGI_FORMAT_V208:
  case DXGI_FORMAT_V408:
    description.PlanarCount = 3;
    return E_FAIL;
  case DXGI_FORMAT_FORCE_UINT:
  default:
    description.PlanarCount = 0;
    return E_FAIL;
  }

  if (!description.BufferPixelFormat)
    description.BufferPixelFormat = description.PixelFormat;

  return S_OK;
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
  switch (ORIGINAL_FORMAT(format)) {
  case WMTPixelFormatInvalid:
    return 0;
  case WMTPixelFormatA8Unorm:
  case WMTPixelFormatR8Unorm:
  case WMTPixelFormatR8Unorm_sRGB:
  case WMTPixelFormatR8Snorm:
  case WMTPixelFormatR8Uint:
  case WMTPixelFormatR8Sint:
    return 1;
  case WMTPixelFormatR16Unorm:
  case WMTPixelFormatR16Snorm:
  case WMTPixelFormatR16Uint:
  case WMTPixelFormatR16Sint:
  case WMTPixelFormatR16Float:
  case WMTPixelFormatRG8Unorm:
  case WMTPixelFormatRG8Unorm_sRGB:
  case WMTPixelFormatRG8Snorm:
  case WMTPixelFormatRG8Uint:
  case WMTPixelFormatRG8Sint:
  case WMTPixelFormatB5G6R5Unorm:
  case WMTPixelFormatA1BGR5Unorm:
  case WMTPixelFormatABGR4Unorm:
  case WMTPixelFormatBGR5A1Unorm:
    return 2;
  case WMTPixelFormatR32Uint:
  case WMTPixelFormatR32Sint:
  case WMTPixelFormatR32Float:
  case WMTPixelFormatRG16Unorm:
  case WMTPixelFormatRG16Snorm:
  case WMTPixelFormatRG16Uint:
  case WMTPixelFormatRG16Sint:
  case WMTPixelFormatRG16Float:
  case WMTPixelFormatRGBA8Unorm:
  case WMTPixelFormatRGBA8Unorm_sRGB:
  case WMTPixelFormatRGBA8Snorm:
  case WMTPixelFormatRGBA8Uint:
  case WMTPixelFormatRGBA8Sint:
  case WMTPixelFormatBGRA8Unorm:
  case WMTPixelFormatBGRA8Unorm_sRGB:
  case WMTPixelFormatRGB10A2Unorm:
  case WMTPixelFormatRGB10A2Uint:
  case WMTPixelFormatRG11B10Float:
  case WMTPixelFormatRGB9E5Float:
  case WMTPixelFormatBGR10A2Unorm:
  case WMTPixelFormatBGR10_XR:
  case WMTPixelFormatBGR10_XR_sRGB:
    return 4;
  case WMTPixelFormatRG32Uint:
  case WMTPixelFormatRG32Sint:
  case WMTPixelFormatRG32Float:
  case WMTPixelFormatRGBA16Unorm:
  case WMTPixelFormatRGBA16Snorm:
  case WMTPixelFormatRGBA16Uint:
  case WMTPixelFormatRGBA16Sint:
  case WMTPixelFormatRGBA16Float:
  case WMTPixelFormatBGRA10_XR:
  case WMTPixelFormatBGRA10_XR_sRGB:
  case WMTPixelFormatBC1_RGBA:
  case WMTPixelFormatBC1_RGBA_sRGB:
  case WMTPixelFormatBC4_RUnorm:
  case WMTPixelFormatBC4_RSnorm:
    return 8;
  case WMTPixelFormatRGBA32Uint:
  case WMTPixelFormatRGBA32Sint:
  case WMTPixelFormatRGBA32Float:
  case WMTPixelFormatBC2_RGBA:
  case WMTPixelFormatBC2_RGBA_sRGB:
  case WMTPixelFormatBC3_RGBA:
  case WMTPixelFormatBC3_RGBA_sRGB:
  case WMTPixelFormatBC5_RGUnorm:
  case WMTPixelFormatBC5_RGSnorm:
  case WMTPixelFormatBC6H_RGBFloat:
  case WMTPixelFormatBC6H_RGBUfloat:
  case WMTPixelFormatBC7_RGBAUnorm:
  case WMTPixelFormatBC7_RGBAUnorm_sRGB:
    return 16;
  case WMTPixelFormatPVRTC_RGB_2BPP:
  case WMTPixelFormatPVRTC_RGB_2BPP_sRGB:
  case WMTPixelFormatPVRTC_RGB_4BPP:
  case WMTPixelFormatPVRTC_RGB_4BPP_sRGB:
  case WMTPixelFormatPVRTC_RGBA_2BPP:
  case WMTPixelFormatPVRTC_RGBA_2BPP_sRGB:
  case WMTPixelFormatPVRTC_RGBA_4BPP:
  case WMTPixelFormatPVRTC_RGBA_4BPP_sRGB:
  case WMTPixelFormatEAC_R11Unorm:
  case WMTPixelFormatEAC_R11Snorm:
  case WMTPixelFormatEAC_RG11Unorm:
  case WMTPixelFormatEAC_RG11Snorm:
  case WMTPixelFormatEAC_RGBA8:
  case WMTPixelFormatEAC_RGBA8_sRGB:
  case WMTPixelFormatETC2_RGB8:
  case WMTPixelFormatETC2_RGB8_sRGB:
  case WMTPixelFormatETC2_RGB8A1:
  case WMTPixelFormatETC2_RGB8A1_sRGB:
  case WMTPixelFormatASTC_4x4_sRGB:
  case WMTPixelFormatASTC_5x4_sRGB:
  case WMTPixelFormatASTC_5x5_sRGB:
  case WMTPixelFormatASTC_6x5_sRGB:
  case WMTPixelFormatASTC_6x6_sRGB:
  case WMTPixelFormatASTC_8x5_sRGB:
  case WMTPixelFormatASTC_8x6_sRGB:
  case WMTPixelFormatASTC_8x8_sRGB:
  case WMTPixelFormatASTC_10x5_sRGB:
  case WMTPixelFormatASTC_10x6_sRGB:
  case WMTPixelFormatASTC_10x8_sRGB:
  case WMTPixelFormatASTC_10x10_sRGB:
  case WMTPixelFormatASTC_12x10_sRGB:
  case WMTPixelFormatASTC_12x12_sRGB:
  case WMTPixelFormatASTC_4x4_LDR:
  case WMTPixelFormatASTC_5x4_LDR:
  case WMTPixelFormatASTC_5x5_LDR:
  case WMTPixelFormatASTC_6x5_LDR:
  case WMTPixelFormatASTC_6x6_LDR:
  case WMTPixelFormatASTC_8x5_LDR:
  case WMTPixelFormatASTC_8x6_LDR:
  case WMTPixelFormatASTC_8x8_LDR:
  case WMTPixelFormatASTC_10x5_LDR:
  case WMTPixelFormatASTC_10x6_LDR:
  case WMTPixelFormatASTC_10x8_LDR:
  case WMTPixelFormatASTC_10x10_LDR:
  case WMTPixelFormatASTC_12x10_LDR:
  case WMTPixelFormatASTC_12x12_LDR:
  case WMTPixelFormatASTC_4x4_HDR:
  case WMTPixelFormatASTC_5x4_HDR:
  case WMTPixelFormatASTC_5x5_HDR:
  case WMTPixelFormatASTC_6x5_HDR:
  case WMTPixelFormatASTC_6x6_HDR:
  case WMTPixelFormatASTC_8x5_HDR:
  case WMTPixelFormatASTC_8x6_HDR:
  case WMTPixelFormatASTC_8x8_HDR:
  case WMTPixelFormatASTC_10x5_HDR:
  case WMTPixelFormatASTC_10x6_HDR:
  case WMTPixelFormatASTC_10x8_HDR:
  case WMTPixelFormatASTC_10x10_HDR:
  case WMTPixelFormatASTC_12x10_HDR:
  case WMTPixelFormatASTC_12x12_HDR:
    assert(0 && "");
    return 0;
  case WMTPixelFormatDepth16Unorm:
    return 2;
  case WMTPixelFormatDepth32Float:
    return 4;
  default:
    break;
  }
  return 0;
};

WMTPixelFormat
MTLGetUnsignedIntegerFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatA8Unorm:
  case WMTPixelFormatR8Unorm:
  case WMTPixelFormatR8Unorm_sRGB:
  case WMTPixelFormatR8Snorm:
  case WMTPixelFormatR8Uint:
  case WMTPixelFormatR8Sint:
    return WMTPixelFormatR8Uint;
  case WMTPixelFormatR16Unorm:
  case WMTPixelFormatR16Snorm:
  case WMTPixelFormatR16Uint:
  case WMTPixelFormatR16Sint:
  case WMTPixelFormatR16Float:
    return WMTPixelFormatR16Uint;
  case WMTPixelFormatRG8Unorm:
  case WMTPixelFormatRG8Unorm_sRGB:
  case WMTPixelFormatRG8Snorm:
  case WMTPixelFormatRG8Uint:
  case WMTPixelFormatRG8Sint:
    return WMTPixelFormatRG8Uint;
  case WMTPixelFormatB5G6R5Unorm:
  case WMTPixelFormatA1BGR5Unorm:
  case WMTPixelFormatABGR4Unorm:
  case WMTPixelFormatBGRA4Unorm:
  case WMTPixelFormatBGR5A1Unorm:
    return WMTPixelFormatR16Uint;
  case WMTPixelFormatR32Uint:
  case WMTPixelFormatR32Sint:
  case WMTPixelFormatR32Float:
    return WMTPixelFormatR32Uint;
  case WMTPixelFormatRG16Unorm:
  case WMTPixelFormatRG16Snorm:
  case WMTPixelFormatRG16Uint:
  case WMTPixelFormatRG16Sint:
  case WMTPixelFormatRG16Float:
    return WMTPixelFormatRG16Uint;
  case WMTPixelFormatRGBA8Unorm:
  case WMTPixelFormatRGBA8Unorm_sRGB:
  case WMTPixelFormatRGBA8Snorm:
  case WMTPixelFormatRGBA8Uint:
  case WMTPixelFormatRGBA8Sint:
  case WMTPixelFormatBGRA8Unorm:
  case WMTPixelFormatBGRA8Unorm_sRGB:
  case WMTPixelFormatBGRX8Unorm:
  case WMTPixelFormatBGRX8Unorm_sRGB:
    return WMTPixelFormatRGBA8Uint;
  case WMTPixelFormatRGB10A2Unorm:
  case WMTPixelFormatRGB10A2Uint:
    return WMTPixelFormatRGB10A2Uint;
  case WMTPixelFormatRG11B10Float:
  case WMTPixelFormatRGB9E5Float:
  case WMTPixelFormatBGR10A2Unorm:
  case WMTPixelFormatBGR10_XR:
  case WMTPixelFormatBGR10_XR_sRGB:
    break;
  case WMTPixelFormatRG32Uint:
  case WMTPixelFormatRG32Sint:
  case WMTPixelFormatRG32Float:
    return WMTPixelFormatRG32Uint;
  case WMTPixelFormatRGBA16Unorm:
  case WMTPixelFormatRGBA16Snorm:
  case WMTPixelFormatRGBA16Uint:
  case WMTPixelFormatRGBA16Sint:
  case WMTPixelFormatRGBA16Float:
    return WMTPixelFormatRGBA16Uint;
  case WMTPixelFormatBGRA10_XR:
  case WMTPixelFormatBGRA10_XR_sRGB:
    break;
  case WMTPixelFormatRGBA32Uint:
  case WMTPixelFormatRGBA32Sint:
  case WMTPixelFormatRGBA32Float:
    return WMTPixelFormatRGBA32Uint;
  default:
    break;
  };
  return WMTPixelFormatInvalid;
};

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

bool
IsUnorm8RenderTargetFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatA8Unorm:
  case WMTPixelFormatR8Unorm:
  case WMTPixelFormatRG8Unorm:
  case WMTPixelFormatRGBA8Unorm:
  case WMTPixelFormatBGRA8Unorm:
  case WMTPixelFormatBGRX8Unorm:
  // case WMTPixelFormatRG8Snorm: // not sure how they work, be conservative.
  // case WMTPixelFormatRGBA8Snorm:
  // case WMTPixelFormatR8Unorm_sRGB:
  // case WMTPixelFormatRG8Unorm_sRGB:
  // case WMTPixelFormatRGBA8Unorm_sRGB:
  // case WMTPixelFormatBGRA8Unorm_sRGB:
  // case WMTPixelFormatBGRX8Unorm_sRGB:
    return true;
  default:
    break;
  }
  return false;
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

bool
IsIntegerFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR8Uint:
  case WMTPixelFormatR8Sint:
  case WMTPixelFormatR16Uint:
  case WMTPixelFormatR16Sint:
  case WMTPixelFormatRG8Uint:
  case WMTPixelFormatRG8Sint:
  case WMTPixelFormatR32Uint:
  case WMTPixelFormatR32Sint:
  case WMTPixelFormatRG16Uint:
  case WMTPixelFormatRG16Sint:
  case WMTPixelFormatRGBA8Uint:
  case WMTPixelFormatRGBA8Sint:
  case WMTPixelFormatRGB10A2Uint:
  case WMTPixelFormatRG32Uint:
  case WMTPixelFormatRG32Sint:
  case WMTPixelFormatRGBA16Uint:
  case WMTPixelFormatRGBA16Sint:
  case WMTPixelFormatRGBA32Uint:
  case WMTPixelFormatRGBA32Sint:
  case WMTPixelFormatStencil8:
    return true;
  default:
    break;
  }
  return false;
}

UIntClearWrite
GetUIntClearWrite(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR8Unorm:
  case WMTPixelFormatRG8Unorm:
  case WMTPixelFormatRGBA8Unorm:
  case WMTPixelFormatBGRA8Unorm:
  case WMTPixelFormatR16Unorm:
  case WMTPixelFormatRG16Unorm:
  case WMTPixelFormatRGBA16Unorm:
  case WMTPixelFormatRGB10A2Unorm:
  case WMTPixelFormatBGR10A2Unorm:
    return UIntClearWrite::Unorm;
  case WMTPixelFormatR16Float:
  case WMTPixelFormatRG16Float:
  case WMTPixelFormatRGBA16Float:
    return UIntClearWrite::Half;
  case WMTPixelFormatR32Float:
  case WMTPixelFormatRG32Float:
  case WMTPixelFormatRGBA32Float:
    return UIntClearWrite::Float;
  case WMTPixelFormatRG11B10Float:
    return UIntClearWrite::SmallFloat;
  default:
    return UIntClearWrite::IntegerView;
  }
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

bool
CastsAcrossLayouts(WMT::Device device, uint32_t format, bool fully_typed) {
  MTL_DXGI_FORMAT_DESC own, other;
  if (FAILED(MTLQueryDXGIFormat(device, format, own)))
    return false;
  // a float format is one not integer whose values pass 1
  auto floating = [](const MTL_DXGI_FORMAT_DESC &desc) {
    return !IsIntegerFormat(WMTPixelFormat(ORIGINAL_FORMAT(desc.PixelFormat))) && BorderColorRange(desc)[1] > 1;
  };
  auto layout = [](const MTL_DXGI_FORMAT_DESC &desc) { return Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(desc.PixelFormat))); };
  uint32_t type = DXGIFormatType(format);
  for (uint32_t member = type; DXGIFormatType(member) == type; member++)
    if (SUCCEEDED(MTLQueryDXGIFormat(device, member, other)) && !(other.Flag & MTL_DXGI_FORMAT_TYPELESS) &&
        !DepthStencilPlanarFlags(other.PixelFormat) && (!fully_typed || floating(own) == floating(other)) &&
        layout(other) != layout(own))
      return true;
  return false;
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

WMTColorWriteMask
RenderTargetWriteMask(WMTPixelFormat format, WMTColorWriteMask mask) {
  auto channels = RenderTargetChannels(format);
  unsigned stored = 0;
  for (unsigned i = 0; i < channels.size(); i++)
    if (mask & (WMTColorWriteMaskRed >> i))
      stored |= WMTColorWriteMaskRed >> channels[i];
  return WMTColorWriteMask(stored);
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
  WMTClearColor low{-FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX}, high{FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX};
  SanitizeRTVClearColor(format, low);
  SanitizeRTVClearColor(format, high);
  switch (format) {
  case WMTPixelFormatR8Snorm:
  case WMTPixelFormatR16Snorm:
  case WMTPixelFormatRG8Snorm:
  case WMTPixelFormatRG16Snorm:
  case WMTPixelFormatRGBA8Snorm:
  case WMTPixelFormatRGBA16Snorm:
  case WMTPixelFormatBC4_RSnorm:
  case WMTPixelFormatBC5_RGSnorm:
    return {-1, 1};
  case WMTPixelFormatRG11B10Float:
  case WMTPixelFormatRGB9E5Float:
  case WMTPixelFormatBC6H_RGBUfloat:
    return {0, FLT_MAX};
  case WMTPixelFormatR16Float:
  case WMTPixelFormatRG16Float:
  case WMTPixelFormatRGBA16Float:
  case WMTPixelFormatR32Float:
  case WMTPixelFormatRG32Float:
  case WMTPixelFormatRGBA32Float:
  case WMTPixelFormatBC6H_RGBFloat:
  case WMTPixelFormatDepth32Float:
  case WMTPixelFormatDepth32Float_Stencil8:
    return {(float)low.r, (float)high.r};
  default:
    return IsIntegerFormat(format) ? std::array<float, 2>{(float)low.r, (float)high.r} : std::array<float, 2>{0, 1};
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

/* D3D11_FORMAT_SUPPORT and D3D11_FORMAT_SUPPORT2 bits, derived from Metal; D3D12_FORMAT_SUPPORT1 and 2 share their
   values. `GetMTLPixelFormatCapability` is the device's own capability table */
int32_t
MTLQueryDXGIFormatSupport(
    WMT::Device device, uint32_t Format, const std::function<FormatCapability(WMTPixelFormat)> &GetMTLPixelFormatCapability,
    uint32_t &Support1, uint32_t &Support2
) {
  Support1 = Support2 = 0;
  // a swizzled view format is read as its base is: sampled and loaded, not written (mullion_swizzled_format.h)
  if (mullion_is_swizzled_format(Format)) {
    MTL_DXGI_FORMAT_DESC swizzled;
    if (FAILED(MTLQueryDXGIFormat(device, Format, swizzled)))
      return E_FAIL;
    int32_t hr = MTLQueryDXGIFormatSupport(
        device, mullion_swizzled_base(Format), GetMTLPixelFormatCapability, Support1, Support2
    );
    Support1 &= D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_TEXTURE3D |
                D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_SHADER_LOAD |
                D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON |
                D3D11_FORMAT_SUPPORT_MIP | D3D11_FORMAT_SUPPORT_SHADER_GATHER |
                D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON |
                (mullion_swizzled_bits(Format) ? 0u
                                               : (uint32_t)(D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                                                            D3D11_FORMAT_SUPPORT_BLENDABLE |
                                                            D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET));
    Support2 = 0;
    return hr;
  }
  if (Format == DXGI_FORMAT_UNKNOWN) {
    Support1 = D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
    Support2 = D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_ADD | D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
               D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_COMPARE_STORE_OR_COMPARE_EXCHANGE |
               D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE | D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_SIGNED_MIN_OR_MAX |
               D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_UNSIGNED_MIN_OR_MAX | D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD |
               D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE | D3D11_FORMAT_SUPPORT2_SHAREABLE;
    return S_OK;
  }

  MTL_DXGI_FORMAT_DESC metal_format;
  if (FAILED(MTLQueryDXGIFormat(device, Format, metal_format))) {
    return E_FAIL;
  }

  // Microsoft Learn, Format support for Direct3D Feature Level 10.0/11.0 hardware, RGB32 rows.
  if (DXGIFormatType(Format) == DXGI_FORMAT_R32G32B32_TYPELESS) {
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
    if (any_bit_set(GetMTLPixelFormatCapability(metal_format.PixelFormat) & FormatCapability::Sparse))
      Support2 |= D3D11_FORMAT_SUPPORT2_TILED;
    return S_OK;
  }

  if (metal_format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    auto capability = GetMTLPixelFormatCapability(metal_format.PixelFormat);
    MTLQueryDXGIFormat(device, Format, metal_format, 1);
    capability = capability & GetMTLPixelFormatCapability(metal_format.PixelFormat);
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

  if (metal_format.PixelFormat) {
    // integer formats, a stencil view's as well, have neither gather4 nor generated mips (Microsoft Learn, format
    // support for Direct3D feature level 11.0 hardware, the UINT and SINT rows)
    bool integer = IsIntegerFormat(metal_format.PixelFormat) || (metal_format.Flag & MTL_DXGI_FORMAT_STENCIL_PLANER);
    Support1 |= D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
    if (!integer)
      Support1 |= D3D11_FORMAT_SUPPORT_SHADER_GATHER;

    /* UNCHECKED */
    Support1 |= D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE2D |
                        D3D11_FORMAT_SUPPORT_TEXTURE3D | D3D11_FORMAT_SUPPORT_TEXTURECUBE |
                        D3D11_FORMAT_SUPPORT_MIP |
                        D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT;

    if (!(metal_format.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER))) {
      if (!integer)
        Support1 |= D3D11_FORMAT_SUPPORT_MIP_AUTOGEN;
      // a buffer's view has no swizzle to put a format's channels in their places, and is a texture buffer
      if (metal_format.PixelFormat == ORIGINAL_FORMAT(metal_format.PixelFormat) &&
          any_bit_set(GetMTLPixelFormatCapability(metal_format.BufferPixelFormat) &
                      (FormatCapability::TextureBufferRead | FormatCapability::TextureBufferWrite |
                       FormatCapability::TextureBufferReadWrite)))
        Support1 |= D3D11_FORMAT_SUPPORT_BUFFER;
    }

    if (metal_format.Flag & MTL_DXGI_FORMAT_BACKBUFFER) {
      Support1 |= D3D11_FORMAT_SUPPORT_DISPLAY;
    }
  }

  if (metal_format.AttributeFormat) {
    Support1 |= D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
  }

  if (metal_format.PixelFormat == WMTPixelFormatR32Uint ||
      metal_format.PixelFormat == WMTPixelFormatR16Uint) {
    Support1 |= D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER;
  }

  auto Capability = MTLGetDXGIFormatCapability(metal_format, GetMTLPixelFormatCapability(metal_format.PixelFormat));
  // D3D11.3 19.1.4: shaders read the shared-exponent format and nothing renders to it, though Metal can
  if (Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
    Capability = Capability & FormatCapability::Filter;
  // the same table gives a depth stencil format, its planes and their parent no 3D texture, and a block compressed
  // format no 1D texture
  if (any_bit_set(Capability & FormatCapability::DepthStencil))
    Support1 &= ~D3D11_FORMAT_SUPPORT_TEXTURE3D;
  if (metal_format.Flag & MTL_DXGI_FORMAT_BC)
    Support1 &= ~D3D11_FORMAT_SUPPORT_TEXTURE1D;

  // integer formats have shader loads, not shader samples (D3D11.3 19.1.4)
  if (metal_format.PixelFormat && !IsIntegerFormat(metal_format.PixelFormat) &&
      !(metal_format.Flag & MTL_DXGI_FORMAT_STENCIL_PLANER))
    Support1 |= D3D11_FORMAT_SUPPORT_SHADER_SAMPLE;

  if (any_bit_set(Capability & FormatCapability::Color)) {
    Support1 |= D3D11_FORMAT_SUPPORT_RENDER_TARGET;
  }

  if (any_bit_set(Capability & FormatCapability::Blend)) {
    Support1 |= D3D11_FORMAT_SUPPORT_BLENDABLE;
  }

  if (any_bit_set(Capability & FormatCapability::DepthStencil)) {
    Support1 |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL |
                        D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON |
                        D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON;
  }
  // comparison filters take R32_FLOAT and R16_UNORM as well as the depth planes (D3D11_FILTER), and Metal compares
  // those color textures bound as depth ones
  if (Format == DXGI_FORMAT_R32_FLOAT || Format == DXGI_FORMAT_R16_UNORM)
    Support1 |= D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON | D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON;

  // a color format Metal cannot resolve is resolved by a draw (fs_resolve_float)
  if (any_bit_set(Capability & FormatCapability::Resolve) ||
      (any_bit_set(Capability & FormatCapability::Color) && any_bit_set(Capability & FormatCapability::MSAA) &&
       !IsIntegerFormat(metal_format.PixelFormat))) {
    Support1 |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE;
  }

  if (any_bit_set(Capability & FormatCapability::MSAA)) {
    Support1 |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
  }

  if (TypedUnorderedAccess(Capability, GetMTLPixelFormatCapability(metal_format.BufferPixelFormat))) {
    Support1 |= D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
  }

  if (Format == DXGI_FORMAT_R32_FLOAT || Format == DXGI_FORMAT_R32_UINT ||
      Format == DXGI_FORMAT_R32_SINT || Format == DXGI_FORMAT_R32G32_FLOAT ||
      Format == DXGI_FORMAT_R32G32_UINT ||
      Format == DXGI_FORMAT_R32G32_SINT ||
      Format == DXGI_FORMAT_R32G32B32_FLOAT ||
      Format == DXGI_FORMAT_R32G32B32_UINT ||
      Format == DXGI_FORMAT_R32G32B32_SINT ||
      Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
      Format == DXGI_FORMAT_R32G32B32A32_UINT ||
      Format == DXGI_FORMAT_R32G32B32A32_SINT)
    Support1 |= D3D11_FORMAT_SUPPORT_SO_BUFFER;


  if (any_bit_set(Capability & FormatCapability::TextureBufferRead)) {
    Support2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD;
  }

  if (any_bit_set(Capability & FormatCapability::TextureBufferWrite)) {
    Support2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
  }

  if (any_bit_set(Capability & FormatCapability::TextureBufferReadWrite)) {
    Support2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD |
                               D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
  }

  if (any_bit_set(Capability & FormatCapability::Atomic)) {
    Support2 |=
        D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_ADD |
        D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
        D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_COMPARE_STORE_OR_COMPARE_EXCHANGE |
        D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE |
        D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_SIGNED_MIN_OR_MAX |
        D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_UNSIGNED_MIN_OR_MAX |
        D3D11_FORMAT_SUPPORT2_SHAREABLE;
  }

#ifndef MULLION_NO_PRIVATE_API
  // "Logic ops are supported only on renderable UINT formats", and then on all of them (D3D11.3 17.7.1): a typeless
  // format is none
  if (any_bit_set(Capability & FormatCapability::Color) && !(metal_format.Flag & MTL_DXGI_FORMAT_TYPELESS) &&
      IsIntegerFormat(metal_format.PixelFormat) &&
      MTLGetUnsignedIntegerFormat(metal_format.PixelFormat) == metal_format.PixelFormat)
    Support2 |= D3D11_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP;
#endif

  if (any_bit_set(Capability & FormatCapability::Sparse)) {
    Support2 |= D3D11_FORMAT_SUPPORT2_TILED;
  }

  // Microsoft Learn, "Format support for Direct3D Feature Level 11.0 hardware": a depth stencil format is a target no
  // shader reads, and the format of one of its planes is read and is no target
  if (metal_format.PixelFormat != ORIGINAL_FORMAT(metal_format.PixelFormat)) {
    if (any_bit_set(Capability & FormatCapability::DepthStencil))
      Support1 &= ~(D3D11_FORMAT_SUPPORT_DEPTH_STENCIL | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET);
  } else if ((metal_format.Flag & (MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER)) &&
             !(metal_format.Flag & MTL_DXGI_FORMAT_TYPELESS)) {
    Support1 &= ~(D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
                  D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON | D3D11_FORMAT_SUPPORT_SHADER_GATHER |
                  D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON);
  }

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
