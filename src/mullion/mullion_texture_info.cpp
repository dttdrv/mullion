#include "ftl.hpp"
#include "mullion_texture_info.hpp"
#include "mullion_texture.hpp"

namespace mullion {

void
DescribePlanes(
    WMTTextureInfo &info, WMT::Device device, uint32_t width, uint32_t height, uint32_t slices, uint32_t samples
) {
  info.width = width;
  info.height = height;
  info.depth = 1;
  info.array_length = slices;
  if (samples > 1) {
    info.type = slices > 1 ? WMTTextureType2DMultisampleArray : WMTTextureType2DMultisample;
    info.sample_count = RasterSampleCount(device, samples);
  } else {
    info.type = slices > 1 ? WMTTextureType2DArray : WMTTextureType2D;
    info.sample_count = 1;
  }
}

void
DescribeSamples(Texture &texture, const DXGI_SAMPLE_DESC &samples) {
  texture.centered = samples.Quality == DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN;
  texture.paired = texture.sampleCount() < samples.Count;
}

void
DescribeVolume(WMTTextureInfo &info, uint32_t width, uint32_t height, uint32_t depth) {
  info.type = WMTTextureType3D;
  info.width = width;
  info.height = height;
  info.depth = depth;
  info.array_length = 1;
  info.sample_count = 1;
}

WMTTextureInfo
ChromaInfo(WMT::Device device, uint32_t format, WMTTextureInfo info) {
  MTL_DXGI_FORMAT_DESC chroma;
  MTLQueryDXGIFormat(device, format, chroma, 1);
  info.pixel_format = chroma.PixelFormat;
  info.width /= chroma.SubsampleWidth;
  info.height /= chroma.SubsampleHeight;
  return info;
}

WMTPixelFormat
DepthFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR32Uint:
  case WMTPixelFormatR32Sint:
  case WMTPixelFormatR32Float:
    return WMTPixelFormatDepth32Float;
  case WMTPixelFormatR16Uint:
  case WMTPixelFormatR16Sint:
  case WMTPixelFormatR16Float:
  case WMTPixelFormatR16Unorm:
  case WMTPixelFormatR16Snorm:
    return WMTPixelFormatDepth16Unorm;
  default:
    return format;
  }
}

WMTPixelFormat
StoredFormat(WMTPixelFormat format) {
  return ORIGINAL_FORMAT(format) == WMTPixelFormatX32_Stencil8 ? WMTPixelFormatDepth32Float_Stencil8 : format;
}

WMTTextureUsage
UnorderedAccessUsage(const FormatCapabilities &capabilities, uint32_t format, WMTPixelFormat pixel) {
  WMTTextureUsage usage = WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
  // Metal's format view takes the texture's lossless compression, which Apple's GPUs from the M5 keep for a texture
  // shaders write: only a texture that needs a view in another layout gets it. an R32 view is one
  // (CastsToR32UnorderedAccess), and so is the integer view of a uint clear of a format whose values cannot hold all its
  // bit patterns (GetUIntClearWrite). no unordered access view is sRGB, so an sRGB texture's are its linear twin's:
  // judged as the twin, the two keep the same compression, which a game aliasing them in a heap needs: Metal shows a
  // texture's writes through another placed over it only where the two agree in it (d3d12_alias_srgb)
  auto linear = Forget_sRGB(WMTPixelFormat(ORIGINAL_FORMAT(pixel)));
  if (CastsToR32UnorderedAccess(format) ||
      (GetUIntClearWrite(linear) == UIntClearWrite::IntegerView && MTLGetUnsignedIntegerFormat(linear) != linear))
    usage |= WMTTextureUsagePixelFormatView;
  // Metal runs a shader's atomic functions only on a texture made for them
  if (any_bit_set(capabilities[pixel] & FormatCapability::Atomic))
    usage |= WMTTextureUsageShaderAtomic;
  return usage;
}

} // namespace mullion
