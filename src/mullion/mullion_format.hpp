#pragma once
#include "mullion_api.hpp"
#include <array>
#include <cstring>

#include "Metal.hpp"
#include "dxgi.h"

namespace mullion {

// dxgiformat.h of the toolchain ends before the Agility SDK's 4-bit format
constexpr auto DXGI_FORMAT_A4B4G4R4_UNORM = (DXGI_FORMAT)191;
enum class FormatCapability : int {
  None = 0,
  Atomic = 0x1,
  Filter = 0x2,
  Write = 0x4,
  Color = 0x8,
  Blend = 0x10,
  MSAA = 0x20,
  Sparse = 0x40,
  Resolve = 0x80,
  DepthStencil = 0x100,
  TextureBufferRead = 0x200,
  TextureBufferWrite = 0x400,
  TextureBufferReadWrite = 0x800
};

inline constexpr auto kPixelFormatCount = WMTPixelFormatBGR10_XR_sRGB + 1;

class FormatCapabilities {
public:
  FormatCapabilities() = default;
  explicit MULLION_API FormatCapabilities(WMT::Device device);
  MULLION_API FormatCapability operator[](WMTPixelFormat format) const;

private:
  std::array<FormatCapability, kPixelFormatCount> capabilities_{};
};

MULLION_API WMTPixelFormat ConvertSwapChainFormat(DXGI_FORMAT format);
MULLION_API bool IsFlipSwapChainFormat(DXGI_FORMAT format);

MULLION_API WMTPixelFormat Forget_sRGB(WMTPixelFormat format);

MULLION_API uint32_t DXGIFormatType(uint32_t format);

inline bool
Is_sRGBVariant(WMTPixelFormat format) {
  return Forget_sRGB(format) != format;
}

// mipmap generation of a8unorm is borked, so it goes through an r8unorm view
inline WMTPixelFormat
MipmapFormat(WMTPixelFormat format) {
  return format == WMTPixelFormatA8Unorm ? WMTPixelFormatR8Unorm : format;
}

MULLION_API uint32_t DepthStencilPlanarFlags(WMTPixelFormat format);

enum MTL_DXGI_FORMAT_FLAG {
  MTL_DXGI_FORMAT_TYPELESS = 1,
  MTL_DXGI_FORMAT_BC = 2,
  MTL_DXGI_FORMAT_BACKBUFFER = 4,
  MTL_DXGI_FORMAT_DEPTH_PLANER = 16,
  MTL_DXGI_FORMAT_STENCIL_PLANER = 32,
  MTL_DXGI_FORMAT_EMULATED_D24 = 256,
  MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL = 512,
  MTL_DXGI_FORMAT_VIDEO_PLANAR = 1024,
  MTL_DXGI_FORMAT_EMULATED_RGB32 = 2048,
};

struct MTL_DXGI_FORMAT_DESC {
  WMTPixelFormat PixelFormat;
  WMTPixelFormat BufferPixelFormat;
  WMTAttributeFormat AttributeFormat;
  uint32_t BytesPerTexel; // one 4x4 block for BC formats
  uint16_t PlanarCount;
  uint16_t Flag;
  uint32_t PlaneFormat = 0;
  uint16_t SubsampleWidth = 1;
  uint16_t SubsampleHeight = 1;
};

MULLION_API int32_t MTLQueryDXGIFormat(
    WMT::Device device, uint32_t format, MTL_DXGI_FORMAT_DESC &description, uint32_t plane = ~0u
);

MULLION_API int32_t MTLQueryDXGIFormatSupport(
    WMT::Device device, uint32_t format, const FormatCapabilities &format_caps, uint32_t &support1, uint32_t &support2
);

inline void
CopyTextureRows(void *destination, size_t dst_pitch, const void *source, size_t src_pitch, size_t bytes, size_t rows) {
  if (dst_pitch == bytes && src_pitch == bytes) {
    memcpy(destination, source, bytes * rows);
    return;
  }
  auto dst = static_cast<uint8_t *>(destination);
  auto src = static_cast<const uint8_t *>(source);
  for (size_t y = 0; y < rows; y++)
    memcpy(dst + y * dst_pitch, src + y * src_pitch, bytes);
}

MULLION_API void CopyRGB32(void *dst, const void *src, size_t count, bool expand);

MULLION_API uint32_t MTLGetTexelSize(WMTPixelFormat format);

// the texels on a side of what MTLGetTexelSize measures: a compressed format's block, or one
MULLION_API uint32_t BlockExtent(WMTPixelFormat format);

MULLION_API FormatCapability MTLGetDXGIFormatCapability(const MTL_DXGI_FORMAT_DESC &format, FormatCapability capability);

// a typed unordered access view is of a buffer as well as a texture: `texture` is the format's capability, `buffer`
// its buffer pixel format's
MULLION_API bool TypedUnorderedAccess(FormatCapability texture, FormatCapability buffer);

MULLION_API WMTPixelFormat MTLGetUnsignedIntegerFormat(WMTPixelFormat format);

// an unsigned format whose texels hold `format`'s bits, which a shader copies them through unchanged: its own
// layout's, else one of its size
MULLION_API WMTPixelFormat MTLGetTexelBitsFormat(WMTPixelFormat format);

// how a uint clear's channel bits (D3D11.3 5.2.3.2) are written through a texture's own format to store bit for bit,
// where the texture has no integer view (Metal's format view, which takes the texture's lossless compression): as the
// values unorm bits encode, as halves, as floats, or as the floats RG11B10Float's bits stand for (SmallFloat, whose
// NaNs Direct3D 12 writes with a blit: BlitNaNClear). other formats lose patterns that way (snorm's -128 has -127's
// value) and need an integer view
enum class UIntClearWrite { IntegerView, Unorm, Half, Float, SmallFloat };
MULLION_API UIntClearWrite GetUIntClearWrite(WMTPixelFormat format);

MULLION_API bool IsIntegerFormat(WMTPixelFormat format);

// the float format MetalFX's temporal scaler reads motion vectors through, or Invalid where it takes none: DLSS takes
// them as floats (DLSS Programming Guide 3.6.1), held as such or, in a typeless resource, as unsigned integers. a
// texture of another format that holds floats, normalized ones, is read through its own format first, as DLSS reads
// its inputs (3.3)
MULLION_API WMTPixelFormat MotionVectorFormat(WMTPixelFormat format);

// depth and exposure as MetalFX reads them: a 32- or 16-bit texture a game created typeless is held as unsigned
// integers, and MetalFX reads those bits as the float they hold (Starfield's depth and exposure are R32_TYPELESS)
MULLION_API WMTPixelFormat ScalarFloatFormat(WMTPixelFormat format);

// typeless resources and D11 back buffers take the whole type group. sRGB twins share one Metal layout.
enum class FormatCasts : uint8_t { None, FamilyOnly, FullyTyped };
MULLION_API FormatCasts CastsAcrossLayouts(uint32_t format);

// whether a texture of the format takes an R32_UINT, R32_SINT or R32_FLOAT unordered access view, though R32 is not
// of its type group: "D3D allows Texture1D/2D/3D resources created with any of the following small set of 32-bit per
// element formats to have UAVs created from them with R32_UINT/_SINT/_FLOAT as the type" (D3D11.3 5.3.9.5, which
// D3D12 keeps: vkd3d-proton's test_typed_srv_uav_cast). R32_TYPELESS, the set's sixth, is R32's own group
MULLION_API bool CastsToR32UnorderedAccess(uint32_t format);

MULLION_API void SanitizeRTVClearColor(WMTPixelFormat format, WMTClearColor &color);

// the stored channel red, green, blue and alpha each land in: a view's component swizzle is undone for render target
// writes, clears and write masks, which bypass it (B4G4R4A4 stores its channels rotated)
MULLION_API std::array<uint8_t, 4> RenderTargetChannels(WMTPixelFormat format);

// a clear color in the channels a render target stores
MULLION_API std::array<float, 4> RenderTargetColor(WMTPixelFormat format, const float color[4]);

// the range a border color clamps to before filtering (D3D11.3 7.18.9.1): normalized formats' own, the rest as their
// clear colors clamp
MULLION_API std::array<float, 2> BorderColorRange(const MTL_DXGI_FORMAT_DESC &description);

// the samples Metal stores and rasterizes for a resource or pipeline of `count`: the count, or 4 for the 8 every feature
// level 11_0 device has (CheckMultisampleQualityLevels) on a GPU of 4 (Apple GPUs before Apple10), each sample then
// D3D's two (SM50_TEXTURE_MULTISAMPLE_METADATA_PAIRED); 0 for a count it has no samples for
MULLION_API uint32_t RasterSampleCount(WMT::Device device, uint32_t count);

// whether shaders may write multisample textures (D3D12_FEATURE_DATA_D3D12_OPTIONS14::WriteableMSAATexturesSupported):
// their planes give a render target its samples and take them back, which loses one of each pair where Metal has 4
// samples for D3D's 8
inline bool
WriteableMSAATextures(WMT::Device device) {
  return RasterSampleCount(device, 8) == 8;
}

// whether a resource of the format has `count` samples: as Metal has them, or paired where D3D requires the count,
// which 8x is of a feature level 11_0 device (`level_11`), and not of R32G32B32A32's 16-byte texels
MULLION_API bool HasSampleCount(WMT::Device device, const MTL_DXGI_FORMAT_DESC &format, uint32_t count, bool level_11);

} // namespace mullion
