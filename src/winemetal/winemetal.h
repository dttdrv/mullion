#ifndef _WINEMETAL_H
#define _WINEMETAL_H

#ifdef __cplusplus
#include <cstdint>
#include <cassert>
#define STATIC_ASSERT(x) static_assert(x)
#else
#include <stdint.h>
#include <stdbool.h>
#define STATIC_ASSERT(x)
#endif

#include "winemetal_calls.h"

#ifdef _WIN32
#define WINEMETAL_IMPORT __declspec(dllimport)
#else
#define WINEMETAL_IMPORT
#endif

#ifndef WINEMETAL_API
#ifdef __cplusplus
#define WINEMETAL_API extern "C" WINEMETAL_IMPORT
#else
#define WINEMETAL_API WINEMETAL_IMPORT
#endif
#endif

typedef uint64_t obj_handle_t;

#define NULL_OBJECT_HANDLE 0

#ifndef _MACH_PORT_T
typedef uint32_t mach_port_t;
#endif

WINEMETAL_API obj_handle_t WMTCopyAllDevices();

enum WMTStringEncoding : uint64_t {
  WMTASCIIStringEncoding = 1,
  WMTNEXTSTEPStringEncoding = 2,
  WMTJapaneseEUCStringEncoding = 3,
  WMTUTF8StringEncoding = 4,
  WMTWMTISOLatin1StringEncoding = 5,
  SymbolStringEncoding = 6,
  WMTNonLossyASCIIStringEncoding = 7,
  WMTShiftJISStringEncoding = 8,
  WMTISOLatin2StringEncoding = 9,
  WMTUnicodeStringEncoding = 10,
  WMTWindowsCP1251StringEncoding = 11,
  WMTWindowsCP1252StringEncoding = 12,
  WMTWindowsCP1253StringEncoding = 13,
  WMTWindowsCP1254StringEncoding = 14,
  WMTWindowsCP1250StringEncoding = 15,
  WMTISO2022JPStringEncoding = 21,
  WMTMacOSRomanStringEncoding = 30,

  WMTUTF16StringEncoding = WMTUnicodeStringEncoding,

  WMTUTF16BigEndianStringEncoding = 0x90000100,
  WMTUTF16LittleEndianStringEncoding = 0x94000100,

  WMTUTF32StringEncoding = 0x8c000100,
  WMTUTF32BigEndianStringEncoding = 0x98000100,
  WMTUTF32LittleEndianStringEncoding = 0x9c000100
};

enum WMTCommandBufferStatus : uint64_t {
  WMTCommandBufferStatusNotEnqueued = 0,
  WMTCommandBufferStatusEnqueued = 1,
  WMTCommandBufferStatusCommitted = 2,
  WMTCommandBufferStatusScheduled = 3,
  WMTCommandBufferStatusCompleted = 4,
  WMTCommandBufferStatusError = 5,
};

enum WMTResourceOptions : uint64_t {
  WMTResourceCPUCacheModeDefaultCache = 0,
  WMTResourceCPUCacheModeWriteCombined = 1,
  WMTResourceStorageModeShared = 0,
  WMTResourceStorageModeManaged = 16,
  WMTResourceStorageModePrivate = 32,
  WMTResourceStorageModeMemoryless = 48,
  WMTResourceHazardTrackingModeDefault = 0,
  WMTResourceHazardTrackingModeUntracked = 256,
  WMTResourceHazardTrackingModeTracked = 512,
  WMTResourceOptionCPUCacheModeDefault = 0,
  WMTResourceOptionCPUCacheModeWriteCombined = 1,
};

struct __attribute__((aligned(8))) WMTMemoryPointer {
  void *ptr;
#if UINTPTR_MAX < UINT64_MAX
  uint32_t high;
#endif

#ifdef __cplusplus
  void
  set(void *p) {
    *this = {.ptr = p};
  }

  void *
  get() {
#if UINTPTR_MAX < UINT64_MAX
    if (high)
      return nullptr;
#endif
    return ptr;
  }
#endif
};

struct __attribute__((aligned(8))) WMTConstMemoryPointer {
  const void *ptr;
#if UINTPTR_MAX < UINT64_MAX
  uint32_t high;
#endif

#ifdef __cplusplus
  void
  set(const void *p) {
    *this = {.ptr = p};
  }

  const void *
  get() {
#if UINTPTR_MAX < UINT64_MAX
    if (high)
      return nullptr;
#endif
    return ptr;
  }
#endif
};

// initialize both halves of a WineMetal pointer even when the caller supplied a 32-bit address.
#define WMT_MEMPTR_SET(obj, value) ((obj) = (__typeof__(obj)){.ptr = (value)})

STATIC_ASSERT(sizeof(WMTMemoryPointer) == 8);
STATIC_ASSERT(sizeof(WMTConstMemoryPointer) == 8);
#ifdef __cplusplus
STATIC_ASSERT(alignof(WMTMemoryPointer) == 8);
STATIC_ASSERT(alignof(WMTConstMemoryPointer) == 8);
#else
STATIC_ASSERT(_Alignof(struct WMTMemoryPointer) == 8);
STATIC_ASSERT(_Alignof(struct WMTConstMemoryPointer) == 8);
#endif

struct WMTBufferInfo {
  uint64_t length;                 // in
  enum WMTResourceOptions options; // in
  struct WMTMemoryPointer memory;  // inout
  uint64_t gpu_address;            // out
};

STATIC_ASSERT(sizeof(WMTBufferInfo) == 32);

enum WMTSamplerBorderColor : uint8_t {
  WMTSamplerBorderColorTransparentBlack = 0,
  WMTSamplerBorderColorOpaqueBlack = 1,
  WMTSamplerBorderColorOpaqueWhite = 2,
};

enum WMTSamplerAddressMode : uint8_t {
  WMTSamplerAddressModeClampToEdge = 0,
  WMTSamplerAddressModeMirrorClampToEdge = 1,
  WMTSamplerAddressModeRepeat = 2,
  WMTSamplerAddressModeMirrorRepeat = 3,
  WMTSamplerAddressModeClampToZero = 4,
  WMTSamplerAddressModeClampToBorderColor = 5,
};

enum WMTSamplerMipFilter : uint8_t {
  WMTSamplerMipFilterNotMipmapped = 0,
  WMTSamplerMipFilterNearest = 1,
  WMTSamplerMipFilterLinear = 2,
};

enum WMTSamplerMinMagFilter : uint8_t {
  WMTSamplerMinMagFilterNearest = 0,
  WMTSamplerMinMagFilterLinear = 1,
};

enum WMTCompareFunction : uint8_t {
  WMTCompareFunctionNever = 0,
  WMTCompareFunctionLess = 1,
  WMTCompareFunctionEqual = 2,
  WMTCompareFunctionLessEqual = 3,
  WMTCompareFunctionGreater = 4,
  WMTCompareFunctionNotEqual = 5,
  WMTCompareFunctionGreaterEqual = 6,
  WMTCompareFunctionAlways = 7,
};

// MTLSamplerReductionMode (macOS 26), which Metal ignores unless the min, mag and mip filters are all linear
enum WMTSamplerReductionMode : uint8_t {
  WMTSamplerReductionModeWeightedAverage = 0,
  WMTSamplerReductionModeMinimum = 1,
  WMTSamplerReductionModeMaximum = 2,
};

struct WMTSamplerInfo {
  enum WMTSamplerMinMagFilter min_filter;
  enum WMTSamplerMinMagFilter mag_filter;
  enum WMTSamplerMipFilter mip_filter;
  enum WMTSamplerAddressMode r_address_mode;
  enum WMTSamplerAddressMode s_address_mode;
  enum WMTSamplerAddressMode t_address_mode;
  enum WMTSamplerBorderColor border_color;
  enum WMTCompareFunction compare_function;
  float lod_min_clamp;
  float lod_max_clamp;
  uint32_t max_anisotroy;
  bool normalized_coords;
  bool lod_average;
  bool support_argument_buffers;
  enum WMTSamplerReductionMode reduction_mode;
  // filter a cube within each face, not across its edges (MTLSamplerDescriptor's forceSeamsOnCubemapFiltering, where
  // the device has it)
  bool force_cube_seams;
  uint64_t gpu_resource_id; // out
};

STATIC_ASSERT(sizeof(WMTSamplerInfo) == 40);

enum WMTStencilOperation : uint8_t {
  WMTStencilOperationKeep = 0,
  WMTStencilOperationZero = 1,
  WMTStencilOperationReplace = 2,
  WMTStencilOperationIncrementClamp = 3,
  WMTStencilOperationDecrementClamp = 4,
  WMTStencilOperationInvert = 5,
  WMTStencilOperationIncrementWrap = 6,
  WMTStencilOperationDecrementWrap = 7,
};

struct WMTStencilInfo {
  bool enabled;
  enum WMTStencilOperation depth_stencil_pass_op;
  enum WMTStencilOperation stencil_fail_op;
  enum WMTStencilOperation depth_fail_op;
  enum WMTCompareFunction stencil_compare_function;
  uint8_t write_mask;
  uint8_t read_mask;
};

struct WMTDepthStencilInfo {
  enum WMTCompareFunction depth_compare_function;
  bool depth_write_enabled;
  struct WMTStencilInfo front_stencil;
  struct WMTStencilInfo back_stencil;
};

enum WMTPixelFormat : uint32_t {
  WMTPixelFormatInvalid = 0,
  WMTPixelFormatA8Unorm = 1,
  WMTPixelFormatR8Unorm = 10,
  WMTPixelFormatR8Unorm_sRGB = 11,
  WMTPixelFormatR8Snorm = 12,
  WMTPixelFormatR8Uint = 13,
  WMTPixelFormatR8Sint = 14,
  WMTPixelFormatR16Unorm = 20,
  WMTPixelFormatR16Snorm = 22,
  WMTPixelFormatR16Uint = 23,
  WMTPixelFormatR16Sint = 24,
  WMTPixelFormatR16Float = 25,
  WMTPixelFormatRG8Unorm = 30,
  WMTPixelFormatRG8Unorm_sRGB = 31,
  WMTPixelFormatRG8Snorm = 32,
  WMTPixelFormatRG8Uint = 33,
  WMTPixelFormatRG8Sint = 34,
  WMTPixelFormatB5G6R5Unorm = 40,
  WMTPixelFormatA1BGR5Unorm = 41,
  WMTPixelFormatABGR4Unorm = 42,
  WMTPixelFormatBGR5A1Unorm = 43,
  WMTPixelFormatR32Uint = 53,
  WMTPixelFormatR32Sint = 54,
  WMTPixelFormatR32Float = 55,
  WMTPixelFormatRG16Unorm = 60,
  WMTPixelFormatRG16Snorm = 62,
  WMTPixelFormatRG16Uint = 63,
  WMTPixelFormatRG16Sint = 64,
  WMTPixelFormatRG16Float = 65,
  WMTPixelFormatRGBA8Unorm = 70,
  WMTPixelFormatRGBA8Unorm_sRGB = 71,
  WMTPixelFormatRGBA8Snorm = 72,
  WMTPixelFormatRGBA8Uint = 73,
  WMTPixelFormatRGBA8Sint = 74,
  WMTPixelFormatBGRA8Unorm = 80,
  WMTPixelFormatBGRA8Unorm_sRGB = 81,
  WMTPixelFormatRGB10A2Unorm = 90,
  WMTPixelFormatRGB10A2Uint = 91,
  WMTPixelFormatRG11B10Float = 92,
  WMTPixelFormatRGB9E5Float = 93,
  WMTPixelFormatBGR10A2Unorm = 94,
  WMTPixelFormatBGR10_XR = 554,
  WMTPixelFormatBGR10_XR_sRGB = 555,
  WMTPixelFormatRG32Uint = 103,
  WMTPixelFormatRG32Sint = 104,
  WMTPixelFormatRG32Float = 105,
  WMTPixelFormatRGBA16Unorm = 110,
  WMTPixelFormatRGBA16Snorm = 112,
  WMTPixelFormatRGBA16Uint = 113,
  WMTPixelFormatRGBA16Sint = 114,
  WMTPixelFormatRGBA16Float = 115,
  WMTPixelFormatBGRA10_XR = 552,
  WMTPixelFormatBGRA10_XR_sRGB = 553,
  WMTPixelFormatRGBA32Uint = 123,
  WMTPixelFormatRGBA32Sint = 124,
  WMTPixelFormatRGBA32Float = 125,
  WMTPixelFormatBC1_RGBA = 130,
  WMTPixelFormatBC1_RGBA_sRGB = 131,
  WMTPixelFormatBC2_RGBA = 132,
  WMTPixelFormatBC2_RGBA_sRGB = 133,
  WMTPixelFormatBC3_RGBA = 134,
  WMTPixelFormatBC3_RGBA_sRGB = 135,
  WMTPixelFormatBC4_RUnorm = 140,
  WMTPixelFormatBC4_RSnorm = 141,
  WMTPixelFormatBC5_RGUnorm = 142,
  WMTPixelFormatBC5_RGSnorm = 143,
  WMTPixelFormatBC6H_RGBFloat = 150,
  WMTPixelFormatBC6H_RGBUfloat = 151,
  WMTPixelFormatBC7_RGBAUnorm = 152,
  WMTPixelFormatBC7_RGBAUnorm_sRGB = 153,
  WMTPixelFormatPVRTC_RGB_2BPP = 160,
  WMTPixelFormatPVRTC_RGB_2BPP_sRGB = 161,
  WMTPixelFormatPVRTC_RGB_4BPP = 162,
  WMTPixelFormatPVRTC_RGB_4BPP_sRGB = 163,
  WMTPixelFormatPVRTC_RGBA_2BPP = 164,
  WMTPixelFormatPVRTC_RGBA_2BPP_sRGB = 165,
  WMTPixelFormatPVRTC_RGBA_4BPP = 166,
  WMTPixelFormatPVRTC_RGBA_4BPP_sRGB = 167,
  WMTPixelFormatEAC_R11Unorm = 170,
  WMTPixelFormatEAC_R11Snorm = 172,
  WMTPixelFormatEAC_RG11Unorm = 174,
  WMTPixelFormatEAC_RG11Snorm = 176,
  WMTPixelFormatEAC_RGBA8 = 178,
  WMTPixelFormatEAC_RGBA8_sRGB = 179,
  WMTPixelFormatETC2_RGB8 = 180,
  WMTPixelFormatETC2_RGB8_sRGB = 181,
  WMTPixelFormatETC2_RGB8A1 = 182,
  WMTPixelFormatETC2_RGB8A1_sRGB = 183,
  WMTPixelFormatASTC_4x4_sRGB = 186,
  WMTPixelFormatASTC_5x4_sRGB = 187,
  WMTPixelFormatASTC_5x5_sRGB = 188,
  WMTPixelFormatASTC_6x5_sRGB = 189,
  WMTPixelFormatASTC_6x6_sRGB = 190,
  WMTPixelFormatASTC_8x5_sRGB = 192,
  WMTPixelFormatASTC_8x6_sRGB = 193,
  WMTPixelFormatASTC_8x8_sRGB = 194,
  WMTPixelFormatASTC_10x5_sRGB = 195,
  WMTPixelFormatASTC_10x6_sRGB = 196,
  WMTPixelFormatASTC_10x8_sRGB = 197,
  WMTPixelFormatASTC_10x10_sRGB = 198,
  WMTPixelFormatASTC_12x10_sRGB = 199,
  WMTPixelFormatASTC_12x12_sRGB = 200,
  WMTPixelFormatASTC_4x4_LDR = 204,
  WMTPixelFormatASTC_5x4_LDR = 205,
  WMTPixelFormatASTC_5x5_LDR = 206,
  WMTPixelFormatASTC_6x5_LDR = 207,
  WMTPixelFormatASTC_6x6_LDR = 208,
  WMTPixelFormatASTC_8x5_LDR = 210,
  WMTPixelFormatASTC_8x6_LDR = 211,
  WMTPixelFormatASTC_8x8_LDR = 212,
  WMTPixelFormatASTC_10x5_LDR = 213,
  WMTPixelFormatASTC_10x6_LDR = 214,
  WMTPixelFormatASTC_10x8_LDR = 215,
  WMTPixelFormatASTC_10x10_LDR = 216,
  WMTPixelFormatASTC_12x10_LDR = 217,
  WMTPixelFormatASTC_12x12_LDR = 218,
  WMTPixelFormatASTC_4x4_HDR = 222,
  WMTPixelFormatASTC_5x4_HDR = 223,
  WMTPixelFormatASTC_5x5_HDR = 224,
  WMTPixelFormatASTC_6x5_HDR = 225,
  WMTPixelFormatASTC_6x6_HDR = 226,
  WMTPixelFormatASTC_8x5_HDR = 228,
  WMTPixelFormatASTC_8x6_HDR = 229,
  WMTPixelFormatASTC_8x8_HDR = 230,
  WMTPixelFormatASTC_10x5_HDR = 231,
  WMTPixelFormatASTC_10x6_HDR = 232,
  WMTPixelFormatASTC_10x8_HDR = 233,
  WMTPixelFormatASTC_10x10_HDR = 234,
  WMTPixelFormatASTC_12x10_HDR = 235,
  WMTPixelFormatASTC_12x12_HDR = 236,
  WMTPixelFormatGBGR422 = 240,
  WMTPixelFormatBGRG422 = 241,
  WMTPixelFormatDepth16Unorm = 250,
  WMTPixelFormatDepth32Float = 252,
  WMTPixelFormatStencil8 = 253,
  WMTPixelFormatDepth24Unorm_Stencil8 = 255,
  WMTPixelFormatDepth32Float_Stencil8 = 260,
  WMTPixelFormatX32_Stencil8 = 261,
  WMTPixelFormatX24_Stencil8 = 262,

  /**
   * Extended (swizzled) format
   *
   * NOTE: DO NOT use these formats with a non-default (RGBA) swizzle property in `newTextureView` view descriptor
   * use one of them
   * - an ordinary format with custom swizzle
   * - an extended format with the default rgba swizzle
   * just don't mix them, otherwise it would be really confusing
   */

  WMTPixelFormatCustomSwizzle = 0b111111111111u << 12,

  WMTPixelFormatAlphaIsOne = 0b000000000010u << 12,
  WMTPixelFormatR001Swizzle = 0b000011010010u << 12,
  WMTPixelFormat0R01Swizzle = 0b100101010010u << 12,
  WMTPixelFormatGBARSwizzle = 0b001001001011u << 12,
  WMTPixelFormatAGBASwizzle = 0b011000000000u << 12,
  WMTPixelFormatRGB1Swizzle = WMTPixelFormatAlphaIsOne,

  WMTPixelFormatBGRX8Unorm = WMTPixelFormatAlphaIsOne | WMTPixelFormatBGRA8Unorm,
  WMTPixelFormatBGRX8Unorm_sRGB = WMTPixelFormatAlphaIsOne | WMTPixelFormatBGRA8Unorm_sRGB,

  WMTPixelFormatR32X8X32 = WMTPixelFormatR001Swizzle | WMTPixelFormatDepth32Float_Stencil8,
  WMTPixelFormatX32G8X32 = WMTPixelFormat0R01Swizzle | WMTPixelFormatX32_Stencil8,

  WMTPixelFormatBGRA4Unorm = WMTPixelFormatGBARSwizzle | WMTPixelFormatABGR4Unorm,
};

#define ORIGINAL_FORMAT(format) ((format) & ~WMTPixelFormatCustomSwizzle)

#define DECODE_FORMAT_COMPONENT_SWIZZLE(format, component, base) ((base + ((format >> (21 - 3 * component)) & 0x7)) % 6)

#define GET_SWIZZLE_RED(format) DECODE_FORMAT_COMPONENT_SWIZZLE(format, 0, 2 /* TextureSwizzleRed */)
#define GET_SWIZZLE_GREEN(format) DECODE_FORMAT_COMPONENT_SWIZZLE(format, 1, 3 /* TextureSwizzleGreen */)
#define GET_SWIZZLE_BLUE(format) DECODE_FORMAT_COMPONENT_SWIZZLE(format, 2, 4 /* TextureSwizzleBlue */)
#define GET_SWIZZLE_ALPHA(format) DECODE_FORMAT_COMPONENT_SWIZZLE(format, 3, 5 /* TextureSwizzleAlpha */)

#define ENCODE_FORMAT_COMPONENT_OFFSET(target, base) (((target) + (6 - base)) % 6)

#define ENCODE_FORMAT_SWIZZLE(base_format, r, g, b, a)                                                                 \
  ((base_format) & 0xfff) | (ENCODE_FORMAT_COMPONENT_OFFSET(r, 2 /* TextureSwizzleRed */) << 21) |                     \
      (ENCODE_FORMAT_COMPONENT_OFFSET(g, 3 /* TextureSwizzleGreen */) << 18) |                                         \
      (ENCODE_FORMAT_COMPONENT_OFFSET(b, 4 /* TextureSwizzleBlue */) << 15) |                                          \
      (ENCODE_FORMAT_COMPONENT_OFFSET(a, 5 /* TextureSwizzleAlpha */) << 12)

enum WMTTextureType : uint32_t {
  WMTTextureType1D = 0,
  WMTTextureType1DArray = 1,
  WMTTextureType2D = 2,
  WMTTextureType2DArray = 3,
  WMTTextureType2DMultisample = 4,
  WMTTextureTypeCube = 5,
  WMTTextureTypeCubeArray = 6,
  WMTTextureType3D = 7,
  WMTTextureType2DMultisampleArray = 8,
  WMTTextureTypeTextureBuffer = 9,
};

enum WMTTextureUsage : uint32_t {
  WMTTextureUsageUnknown = 0,
  WMTTextureUsageShaderRead = 1,
  WMTTextureUsageShaderWrite = 2,
  WMTTextureUsageRenderTarget = 4,
  WMTTextureUsagePixelFormatView = 16,
  WMTTextureUsageShaderAtomic = 32,
  // Mullion's own, never Metal's: the texture is made with lossy compression (MTLTextureCompressionTypeLossy), and
  // the bit is taken off its usage (mullion::memory::Lossy decides where Metal takes it)
  WMTTextureUsageLossyCompression = 128,
};

enum WMTTextureSwizzle : uint8_t {
  WMTTextureSwizzleZero = 0,
  WMTTextureSwizzleOne = 1,
  WMTTextureSwizzleRed = 2,
  WMTTextureSwizzleGreen = 3,
  WMTTextureSwizzleBlue = 4,
  WMTTextureSwizzleAlpha = 5,
};

struct WMTTextureSwizzleChannels {
  enum WMTTextureSwizzle r;
  enum WMTTextureSwizzle g;
  enum WMTTextureSwizzle b;
  enum WMTTextureSwizzle a;
};

enum WMTSparsePageSize : uint32_t {
  WMTSparsePageSize16 = 101,
  WMTSparsePageSize64 = 102,
  WMTSparsePageSize256 = 103,
};

struct WMTTextureInfo {
  enum WMTPixelFormat pixel_format;
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t array_length;
  enum WMTTextureType type    : 8;
  uint32_t mipmap_level_count : 8;
  uint32_t sample_count       : 8;
  enum WMTTextureUsage usage  : 8;
  enum WMTResourceOptions options;
  enum WMTSparsePageSize placement_sparse_page_size; // nonzero: a placement sparse texture, mapped to heap tiles
  mach_port_t mach_port; // in/out
  uint64_t gpu_resource_id; // out
};

enum WMTAttributeFormat : uint32_t {
  WMTAttributeFormatInvalid = 0,
  WMTAttributeFormatUChar2 = 1,
  WMTAttributeFormatUChar3 = 2,
  WMTAttributeFormatUChar4 = 3,
  WMTAttributeFormatChar2 = 4,
  WMTAttributeFormatChar3 = 5,
  WMTAttributeFormatChar4 = 6,
  WMTAttributeFormatUChar2Normalized = 7,
  WMTAttributeFormatUChar3Normalized = 8,
  WMTAttributeFormatUChar4Normalized = 9,
  WMTAttributeFormatChar2Normalized = 10,
  WMTAttributeFormatChar3Normalized = 11,
  WMTAttributeFormatChar4Normalized = 12,
  WMTAttributeFormatUShort2 = 13,
  WMTAttributeFormatUShort3 = 14,
  WMTAttributeFormatUShort4 = 15,
  WMTAttributeFormatShort2 = 16,
  WMTAttributeFormatShort3 = 17,
  WMTAttributeFormatShort4 = 18,
  WMTAttributeFormatUShort2Normalized = 19,
  WMTAttributeFormatUShort3Normalized = 20,
  WMTAttributeFormatUShort4Normalized = 21,
  WMTAttributeFormatShort2Normalized = 22,
  WMTAttributeFormatShort3Normalized = 23,
  WMTAttributeFormatShort4Normalized = 24,
  WMTAttributeFormatHalf2 = 25,
  WMTAttributeFormatHalf3 = 26,
  WMTAttributeFormatHalf4 = 27,
  WMTAttributeFormatFloat = 28,
  WMTAttributeFormatFloat2 = 29,
  WMTAttributeFormatFloat3 = 30,
  WMTAttributeFormatFloat4 = 31,
  WMTAttributeFormatInt = 32,
  WMTAttributeFormatInt2 = 33,
  WMTAttributeFormatInt3 = 34,
  WMTAttributeFormatInt4 = 35,
  WMTAttributeFormatUInt = 36,
  WMTAttributeFormatUInt2 = 37,
  WMTAttributeFormatUInt3 = 38,
  WMTAttributeFormatUInt4 = 39,
  WMTAttributeFormatInt1010102Normalized = 40,
  WMTAttributeFormatUInt1010102Normalized = 41,
  WMTAttributeFormatUChar4Normalized_BGRA = 42,
  WMTAttributeFormatUChar = 45,
  WMTAttributeFormatChar = 46,
  WMTAttributeFormatUCharNormalized = 47,
  WMTAttributeFormatCharNormalized = 48,
  WMTAttributeFormatUShort = 49,
  WMTAttributeFormatShort = 50,
  WMTAttributeFormatUShortNormalized = 51,
  WMTAttributeFormatShortNormalized = 52,
  WMTAttributeFormatHalf = 53,
  WMTAttributeFormatFloatRG11B10 = 54,
  WMTAttributeFormatFloatRGB9E5 = 55,
  // past Metal's own: encodings Metal has no format for, which shaders decode (D3D11.3 8.20)
  WMTAttributeFormatUInt1010102 = 0x100,
  WMTAttributeFormatUChar4Normalized_BGRX,
};

struct WMTComputePipelineInfo {
  obj_handle_t compute_function;
  struct WMTConstMemoryPointer binary_archives_for_lookup;
  // keeps what the pipeline is made of with it, for MTLBinaryArchive_add to add it to an archive later
  bool keep_for_binary_archive;
  uint16_t num_binary_archives_for_lookup;
  bool fail_on_binary_archive_miss;
  bool support_indirect_command_buffers;
  bool tgsize_is_multiple_of_sgwidth;
  uint32_t immutable_buffers;
  uint32_t max_total_threads_per_threadgroup;
};

enum WMTLoadAction {
  WMTLoadActionDontCare = 0,
  WMTLoadActionLoad = 1,
  WMTLoadActionClear = 2,
};

enum WMTStoreAction {
  WMTStoreActionDontCare = 0,
  WMTStoreActionStore = 1,
  WMTStoreActionMultisampleResolve = 2,
  WMTStoreActionStoreAndMultisampleResolve = 3,
  WMTStoreActionUnknown = 4,
  WMTStoreActionCustomSampleDepthStore = 5,
};

struct WMTClearColor {
  double r;
  double g;
  double b;
  double a;
};

struct WMTColorAttachmentInfo {
  obj_handle_t texture;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  struct WMTClearColor clear_color;
  obj_handle_t resolve_texture;
  uint16_t resolve_level;
  uint16_t resolve_slice;
  uint32_t resolve_depth_plane;
};

struct WMTDepthAttachmentInfo {
  obj_handle_t texture;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  float clear_depth;
};

struct WMTStencilAttachmentInfo {
  obj_handle_t texture;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  uint8_t clear_stencil;
};

// a sample's position in sixteenths of a pixel from its center, as D3D12_SAMPLE_POSITION's
struct WMTSamplePosition {
  int8_t x;
  int8_t y;
};

struct WMTRenderPassInfo {
  struct WMTColorAttachmentInfo colors[8];
  struct WMTDepthAttachmentInfo depth;
  struct WMTStencilAttachmentInfo stencil;
  uint8_t default_raster_sample_count;
  uint16_t render_target_array_length;
  uint8_t tile_width;
  uint8_t tile_height;
  // the samples placed at sample_positions, for targets of the center pattern (all at the center) or of positions an
  // application programs; 0 keeps Metal's, the standard pattern
  uint8_t programmed_samples;
  // as many as SetSamplePositions takes
  struct WMTSamplePosition sample_positions[16];
  uint32_t render_target_height;
  uint32_t render_target_width;
  obj_handle_t visibility_buffer;
  // the pass adds its counts to what visibility_buffer holds instead of storing them: an Apple7 GPU that starts a pass
  // over partway (many draws over a large target) stores the counts of the segments before that point as 0 otherwise
  uint8_t visibility_accumulate;
};

enum WMTTessellationPartitionMode : uint8_t {
  WMTTessellationPartitionModePow2 = 0,
  WMTTessellationPartitionModeInteger = 1,
  WMTTessellationPartitionModeFractionalOdd = 2,
  WMTTessellationPartitionModeFractionalEven = 3,
};

enum WMTTessellationFactorStepFunction : uint8_t {
  WMTTessellationFactorStepFunctionConstant = 0,
  WMTTessellationFactorStepFunctionPerPatch = 1,
  WMTTessellationFactorStepFunctionPerInstance = 2,
  WMTTessellationFactorStepFunctionPerPatchAndPerInstance = 3,
};

enum WMTWinding : uint8_t {
  WMTWindingClockwise = 0,
  WMTWindingCounterClockwise = 1,
};

enum WMTBlendOperation : uint8_t {
  WMTBlendOperationAdd = 0,
  WMTBlendOperationSubtract = 1,
  WMTBlendOperationReverseSubtract = 2,
  WMTBlendOperationMin = 3,
  WMTBlendOperationMax = 4,
};

enum WMTLogicOperation : uint8_t {
  WMTLogicOperationClear = 0,
  WMTLogicOperationSet = 1,
  WMTLogicOperationCopy = 2,
  WMTLogicOperationCopyInverted = 3,
  WMTLogicOperationNoOp = 4,
  WMTLogicOperationInvert = 5,
  WMTLogicOperationAnd = 6,
  WMTLogicOperationNand = 7,
  WMTLogicOperationOr = 8,
  WMTLogicOperationNor = 9,
  WMTLogicOperationXor = 10,
  WMTLogicOperationEquiv = 11,
  WMTLogicOperationAndReverse = 12,
  WMTLogicOperationAndInverted = 13,
  WMTLogicOperationOrReverse = 14,
  WMTLogicOperationOrInverted = 15,
};

enum WMTBlendFactor : uint8_t {
  WMTBlendFactorZero = 0,
  WMTBlendFactorOne = 1,
  WMTBlendFactorSourceColor = 2,
  WMTBlendFactorOneMinusSourceColor = 3,
  WMTBlendFactorSourceAlpha = 4,
  WMTBlendFactorOneMinusSourceAlpha = 5,
  WMTBlendFactorDestinationColor = 6,
  WMTBlendFactorOneMinusDestinationColor = 7,
  WMTBlendFactorDestinationAlpha = 8,
  WMTBlendFactorOneMinusDestinationAlpha = 9,
  WMTBlendFactorSourceAlphaSaturated = 10,
  WMTBlendFactorBlendColor = 11,
  WMTBlendFactorOneMinusBlendColor = 12,
  WMTBlendFactorBlendAlpha = 13,
  WMTBlendFactorOneMinusBlendAlpha = 14,
  WMTBlendFactorSource1Color = 15,
  WMTBlendFactorOneMinusSource1Color = 16,
  WMTBlendFactorSource1Alpha = 17,
  WMTBlendFactorOneMinusSource1Alpha = 18,
};

enum WMTColorWriteMask : uint8_t {
  WMTColorWriteMaskNone = 0,
  WMTColorWriteMaskRed = 8,
  WMTColorWriteMaskGreen = 4,
  WMTColorWriteMaskBlue = 2,
  WMTColorWriteMaskAlpha = 1,
  WMTColorWriteMaskAll = 15,
};

struct WMTColorAttachmentBlendInfo {
  enum WMTPixelFormat pixel_format;
  enum WMTBlendOperation rgb_blend_operation;
  enum WMTBlendOperation alpha_blend_operation;
  enum WMTBlendFactor src_rgb_blend_factor;
  enum WMTBlendFactor dst_rgb_blend_factor;
  enum WMTBlendFactor src_alpha_blend_factor;
  enum WMTBlendFactor dst_alpha_blend_factor;
  uint8_t write_mask;
  bool blending_enabled;
};

enum WMTPrimitiveTopologyClass {
  WMTPrimitiveTopologyClassUnspecified = 0,
  WMTPrimitiveTopologyClassPoint = 1,
  WMTPrimitiveTopologyClassLine = 2,
  WMTPrimitiveTopologyClassTriangle = 3,
};

struct WMTRenderPipelineBlendInfo {
  struct WMTColorAttachmentBlendInfo colors[8];
  bool alpha_to_coverage_enabled;
  bool logic_operation_enabled;
  enum WMTLogicOperation logic_operation;
};

struct WMTRenderPipelineInfo {
  struct WMTColorAttachmentBlendInfo colors[8];
  bool alpha_to_coverage_enabled;
  bool logic_operation_enabled;
  enum WMTLogicOperation logic_operation;
  bool rasterization_enabled;
  uint8_t raster_sample_count;
  enum WMTPixelFormat depth_pixel_format;
  enum WMTPixelFormat stencil_pixel_format;
  obj_handle_t vertex_function;
  obj_handle_t fragment_function;
  uint32_t immutable_vertex_buffers;
  uint32_t immutable_fragment_buffers;
  enum WMTPrimitiveTopologyClass input_primitive_topology;
  enum WMTTessellationPartitionMode tessellation_partition_mode;
  uint8_t max_tessellation_factor;
  enum WMTWinding tessellation_output_winding_order;
  enum WMTTessellationFactorStepFunction tessellation_factor_step;
  // keeps what the pipeline is made of with it, for MTLBinaryArchive_add to add it to an archive later
  bool keep_for_binary_archive;
  struct WMTConstMemoryPointer binary_archives_for_lookup;
  uint16_t num_binary_archives_for_lookup;
  bool fail_on_binary_archive_miss;
  bool support_indirect_command_buffers;
  uint8_t padding[4];
};

struct WMTMeshRenderPipelineInfo {
  struct WMTColorAttachmentBlendInfo colors[8];
  bool alpha_to_coverage_enabled;
  bool logic_operation_enabled;
  enum WMTLogicOperation logic_operation;
  bool rasterization_enabled;
  uint8_t raster_sample_count;
  enum WMTPixelFormat depth_pixel_format;
  enum WMTPixelFormat stencil_pixel_format;
  obj_handle_t object_function;
  obj_handle_t mesh_function;
  obj_handle_t fragment_function;
  uint32_t immutable_object_buffers;
  uint32_t immutable_mesh_buffers;
  uint32_t immutable_fragment_buffers;
  uint16_t payload_memory_length;
  bool mesh_tgsize_is_multiple_of_sgwidth;
  bool object_tgsize_is_multiple_of_sgwidth;
  // keeps what the pipeline is made of with it, for MTLBinaryArchive_add to add it to an archive later
  bool keep_for_binary_archive;
  struct WMTConstMemoryPointer binary_archives_for_lookup;
  uint16_t num_binary_archives_for_lookup;
  bool fail_on_binary_archive_miss;
  bool support_indirect_command_buffers;
  uint8_t padding[4];
};

struct WMTSize {
  uint64_t width;
  uint64_t height;
  uint64_t depth;
};

struct WMTOrigin {
  uint64_t x;
  uint64_t y;
  uint64_t z;
};

enum WMTBlitCommandType : uint16_t {
  WMTBlitCommandNop,
  WMTBlitCommandCopyFromBufferToBuffer,
  WMTBlitCommandCopyFromBufferToTexture,
  WMTBlitCommandCopyFromTextureToBuffer,
  WMTBlitCommandCopyFromTextureToTexture,
  WMTBlitCommandGenerateMipmaps,
  WMTBlitCommandWaitForFence,
  WMTBlitCommandUpdateFence,
  WMTBlitCommandFillBuffer,
  WMTBlitCommandResolveCounters,
  WMTBlitCommandCopyFromScratchToTexture,
  WMTBlitCommandCopyFromTextureToScratch,
  WMTBlitCommandResetCommandsInBuffer,
  WMTBlitCommandCopyTexture,
  WMTBlitCommandCopyFromBufferToScratch,
};

enum WMTBlitOption : uint16_t {
  WMTBlitOptionNone = 0,
  WMTBlitOptionDepthFromDepthStencil = 1,
  WMTBlitOptionStencilFromDepthStencil = 2,
  WMTBlitOptionRowLinearPVRTC = 4,
};

struct wmtcmd_base {
  uint16_t type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
};

struct wmtcmd_blit_nop {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
};

struct wmtcmd_blit_copy_from_buffer_to_buffer {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  uint64_t src_offset;
  obj_handle_t dst;
  uint64_t dst_offset;
  uint64_t copy_length;
};

struct wmtcmd_blit_copy_from_buffer_to_texture {
  enum WMTBlitCommandType type;
  enum WMTBlitOption options;
  uint16_t reserved[2];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  uint64_t src_offset;
  uint32_t bytes_per_row;
  uint32_t bytes_per_image;
  struct WMTSize size;
  obj_handle_t dst;
  uint32_t slice;
  uint32_t level;
  struct WMTOrigin origin;
};

struct wmtcmd_blit_copy_from_texture_to_texture {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  uint32_t src_slice;
  uint32_t src_level;
  struct WMTOrigin src_origin;
  struct WMTSize src_size;
  obj_handle_t dst;
  uint32_t dst_slice;
  uint32_t dst_level;
  struct WMTOrigin dst_origin;
};

struct wmtcmd_blit_copy_from_texture_to_buffer {
  enum WMTBlitCommandType type;
  enum WMTBlitOption options;
  uint16_t reserved[2];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  uint32_t slice;
  uint32_t level;
  struct WMTOrigin origin;
  struct WMTSize size;
  obj_handle_t dst;
  uint64_t offset;
  uint32_t bytes_per_row;
  uint32_t bytes_per_image;
};

struct wmtcmd_blit_generate_mipmaps {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t texture;
};

struct wmtcmd_blit_fence_op {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t fence;
};

struct wmtcmd_blit_fillbuffer {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t buffer;
  uint64_t offset;
  uint64_t length;
  uint8_t value;
};

struct wmtcmd_blit_resolvecounters {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t sample_buffer;
  uint32_t start;
  uint32_t len;
  obj_handle_t dst_buffer;
  uint64_t dst_offset;
};

struct wmtcmd_blit_resetcommands {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t indirect_command_buffer;
  uint32_t location;
  uint32_t length;
};

struct wmtcmd_blit_copy_texture {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  obj_handle_t dst;
};

enum WMTComputeCommandType : uint16_t {
  WMTComputeCommandNop,
  WMTComputeCommandDispatch,
  WMTComputeCommandDispatchIndirect,
  WMTComputeCommandSetPSO,
  WMTComputeCommandSetBuffer,
  WMTComputeCommandSetBufferOffset,
  WMTComputeCommandUseResource,
  WMTComputeCommandSetBytes,
  WMTComputeCommandSetTexture,
  WMTComputeCommandDispatchThreads,
  WMTComputeCommandWaitForFence,
  WMTComputeCommandUpdateFence,
  WMTComputeCommandMemoryBarrier,
  WMTComputeCommandExecuteCommandsInBuffer,
  WMTComputeCommandSetVisibleFunctionTable,
  WMTComputeCommandDispatchPart,
  WMTComputeCommandExecuteCommandsInBufferIndirect,
  WMTComputeCommandSetScratch,
  WMTComputeCommandSetLabel,
};

struct wmtcmd_compute_setlabel {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t label;
};

struct wmtcmd_compute_setvisiblefunctiontable {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t table;
  uint8_t index;
};

struct wmtcmd_compute_nop {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
};

struct wmtcmd_compute_dispatch {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTSize size;
};

// some of a dispatch's threadgroups: the stage-in region's origin tells the kernel which
struct wmtcmd_compute_dispatch_part {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTOrigin origin;
  struct WMTSize size;
  struct WMTSize threadgroup_size;
};

struct wmtcmd_compute_dispatch_indirect {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
};

struct wmtcmd_compute_setpso {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t pso;
  struct WMTSize threadgroup_size;
};

struct wmtcmd_compute_setbuffer {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t buffer;
  uint64_t offset;
  uint8_t index;
};

struct wmtcmd_compute_setbufferoffset {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t offset;
  uint8_t index;
};

enum WMTResourceUsage {
  WMTResourceUsageRead = 1,
  WMTResourceUsageWrite = 2,
  WMTResourceUsageSample = 4,
};

struct wmtcmd_compute_useresource {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t resource;
  enum WMTResourceUsage usage;
};

struct wmtcmd_compute_setbytes {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTMemoryPointer bytes;
  uint64_t length;
  uint8_t index;
};

struct wmtcmd_compute_settexture {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t texture;
  uint8_t index;
};

struct wmtcmd_compute_fence_op {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t fence;
};

enum WMTBarrierScope : uint8_t {
  WMTBarrierScopeBuffers = 1,
  WMTBarrierScopeTextures = 2,
  WMTBarrierScopeRenderTargets = 4,
  // Metal 4, a compute barrier: also what was written through another buffer over the same memory
  // (MTL4VisibilityOptionResourceAlias). not a scope of Metal 3's, which is not given it
  WMTBarrierScopeAliases = 8,
};

struct wmtcmd_compute_memory_barrier {
enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  enum WMTBarrierScope scope;
};

struct wmtcmd_compute_executecommands {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t indirect_command_buffer;
  uint32_t location;
  uint32_t length;
};

struct WMTIndirectCommandBufferExecutionRange {
  uint32_t location;
  uint32_t length;
};

struct wmtcmd_compute_executecommands_indirect {
  enum WMTComputeCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t indirect_command_buffer;
  obj_handle_t indirect_buffer;
  uint64_t indirect_buffer_offset;
};

enum WMTRenderCommandType : uint16_t {
  WMTRenderCommandNop,
  WMTRenderCommandUseResource,
  WMTRenderCommandSetVertexBuffer,
  WMTRenderCommandSetFragmentBuffer,
  WMTRenderCommandSetMeshBuffer,
  WMTRenderCommandSetObjectBuffer,
  WMTRenderCommandSetBufferOffsets,
  WMTRenderCommandSetFragmentTexture,
  WMTRenderCommandSetFragmentBytes,
  WMTRenderCommandSetRasterizerState,
  WMTRenderCommandSetViewports,
  WMTRenderCommandSetScissorRects,
  WMTRenderCommandSetPSO,
  /**
  \deprecated use \ref WMTRenderCommandSetDepthStencilState
  */
  WMTRenderCommandSetDSSO,
  WMTRenderCommandSetBlendFactorAndStencilRef,
  WMTRenderCommandSetVisibilityMode,
  WMTRenderCommandDrawWithOffsets,
  WMTRenderCommandDraw,
  WMTRenderCommandDrawIndexed,
  WMTRenderCommandDrawIndirect,
  WMTRenderCommandDrawIndexedIndirect,
  WMTRenderCommandDrawMeshThreadgroups,
  WMTRenderCommandDrawMeshThreadgroupsIndirect,
  WMTRenderCommandMemoryBarrier,
  /* a geometry draw (wmtcmd_render_mullion_geometry_draw) of a pipeline whose mesh function runs alone: the warps are
     mesh threadgroups, and what the object stage would read is bound to the mesh stage */
  WMTRenderCommandMullionMeshDraw,
  Unused1,
  Unused2,
  WMTRenderCommandMullionGeometryDraw,
  WMTRenderCommandMullionGeometryDrawIndexed,
  WMTRenderCommandMullionGeometryDrawIndirect,
  WMTRenderCommandMullionGeometryDrawIndexedIndirect,
  WMTRenderCommandWaitForFence,
  WMTRenderCommandUpdateFence,
  WMTRenderCommandSetViewport,
  WMTRenderCommandSetScissorRect,
  WMTRenderCommandMullionTessellationMeshDraw,
  WMTRenderCommandMullionTessellationMeshDrawIndexed,
  WMTRenderCommandMullionTessellationMeshDrawIndirect,
  WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect,
  WMTRenderCommandDispatchThreadsPerTile,
  WMTRenderCommandExecuteCommandsInBuffer,
  WMTRenderCommandSetBlendFactor,
  WMTRenderCommandSetStencilRef,
  WMTRenderCommandSetDepthStencilState,
  WMTRenderCommandSetDepthTestBounds,
  WMTRenderCommandExecuteCommandsInBufferIndirect,
  WMTRenderCommandSetVertexBytes,
  WMTRenderCommandSetMeshBytes,
  /* a draw of patches through Metal's tessellator (wmtcmd_render_draw_patches), on Metal 3 encoders only: Metal 4's
     have no tessellator */
  WMTRenderCommandDrawPatches,
  WMTRenderCommandSetFragmentScratch,
  WMTRenderCommandSetLabel,
};

struct wmtcmd_render_nop {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
};

struct wmtcmd_render_setlabel {
  struct wmtcmd_render_nop command;
  obj_handle_t label;
};

enum WMTRenderStages : uint8_t {
  WMTRenderStageVertex = 1,
  WMTRenderStageFragment = 2,
  WMTRenderStageTile = 4,
  WMTRenderStageObject = 8,
  WMTRenderStageMesh = 16,
  WMTRenderStagePreRaster = WMTRenderStageVertex | WMTRenderStageObject | WMTRenderStageMesh,
};

struct wmtcmd_render_useresource {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t resource;
  enum WMTResourceUsage usage;
  enum WMTRenderStages stages;
};

struct wmtcmd_render_setbuffer {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t buffer;
  uint64_t offset;
  uint8_t index;
};

struct wmtcmd_render_setbytes {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTConstMemoryPointer bytes;
  uint64_t length;
  uint8_t index;
};

struct wmtcmd_render_settexture {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t texture;
  uint8_t index;
};

enum WMTPrimitiveType : uint8_t {
  WMTPrimitiveTypePoint = 0,
  WMTPrimitiveTypeLine = 1,
  WMTPrimitiveTypeLineStrip = 2,
  WMTPrimitiveTypeTriangle = 3,
  WMTPrimitiveTypeTriangleStrip = 4,
};

struct WMTDirectDraw {
  uint32_t vertex_count;
  uint32_t instance_count;
  uint32_t vertex_start;
  uint32_t base_instance;
};

// DrawWithOffsets has a WMTDirectDraw immediately after the moves
struct wmtcmd_render_setbufferoffsets {
  enum WMTRenderCommandType type;
  uint8_t count;
  enum WMTPrimitiveType primitive_type;
  struct {
    enum WMTRenderStages stage;
    uint8_t index;
  } slots[2];
  struct WMTMemoryPointer next;
  uint64_t offsets[2];
};

enum WMTTriangleFillMode : uint8_t {
  WMTTriangleFillModeFill = 0,
  WMTTriangleFillModeLines = 1,
};

enum WMTCullMode : uint8_t {
  WMTCullModeNone = 0,
  WMTCullModeFront = 1,
  WMTCullModeBack = 2,
};

enum WMTDepthClipMode : uint8_t {
  WMTDepthClipModeClip = 0,
  WMTDepthClipModeClamp = 1,
};

struct wmtcmd_render_setrasterizerstate {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  enum WMTTriangleFillMode fill_mode;
  enum WMTCullMode cull_mode;
  enum WMTDepthClipMode depth_clip_mode;
  enum WMTWinding winding;
  float depth_bias;
  float scole_scale;
  float depth_bias_clamp;
};

struct wmtcmd_render_setpso {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t pso;
};

enum WMTVisibilityResultMode : uint8_t {
  WMTVisibilityResultModeDisabled = 0,
  WMTVisibilityResultModeBoolean = 1,
  WMTVisibilityResultModeCounting = 2,
};

struct wmtcmd_render_setvisibilitymode {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t offset;
  enum WMTVisibilityResultMode mode;
};

enum WMTIndexType : uint8_t {
  WMTIndexTypeUInt16 = 0,
  WMTIndexTypeUInt32 = 1,
};

struct wmtcmd_render_draw {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  enum WMTPrimitiveType primitive_type;
  uint64_t vertex_start;
  uint64_t vertex_count;
  uint32_t instance_count;
  uint32_t base_instance;
};

struct wmtcmd_render_draw_patches {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t factor_buffer;
  uint64_t factor_buffer_offset;
  uint32_t factor_instance_stride;
  uint32_t control_points;
  uint32_t patch_count;
  uint32_t instance_count;
};

struct wmtcmd_render_draw_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  enum WMTPrimitiveType primitive_type;
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
};

struct wmtcmd_render_draw_indexed {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  enum WMTPrimitiveType primitive_type;
  enum WMTIndexType index_type;
  uint64_t index_count;
  obj_handle_t index_buffer; // none under Metal 4: index_buffer_offset is the GPU address
  uint64_t index_buffer_offset;
  uint32_t instance_count;
  int32_t base_vertex;
  uint32_t base_instance;
};

struct wmtcmd_render_draw_indexed_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  enum WMTPrimitiveType primitive_type;
  enum WMTIndexType index_type;
  obj_handle_t index_buffer; // none under Metal 4: index_buffer_offset is the GPU address
  uint64_t index_buffer_offset;
  uint64_t index_buffer_length; // of the bytes at a GPU address
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
};

struct wmtcmd_render_draw_meshthreadgroups {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTSize threadgroup_per_grid;
  struct WMTSize object_threadgroup_size;
  struct WMTSize mesh_threadgroup_size;
};
struct wmtcmd_render_draw_meshthreadgroups_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
  struct WMTSize object_threadgroup_size;
  struct WMTSize mesh_threadgroup_size;
};

struct wmtcmd_render_memory_barrier {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  enum WMTBarrierScope scope;
  enum WMTRenderStages stages_before;
  enum WMTRenderStages stages_after;
};

struct WMTViewport {
  double originX;
  double originY;
  double width;
  double height;
  double znear;
  double zfar;
};

struct wmtcmd_render_setviewports {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTMemoryPointer viewports;
  uint8_t viewport_count;
};

struct wmtcmd_render_setviewport {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTViewport viewport;
};

struct WMTScissorRect {
  uint64_t x;
  uint64_t y;
  uint64_t width;
  uint64_t height;
};

struct wmtcmd_render_setscissorrects {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTMemoryPointer scissor_rects;
  uint8_t rect_count;
};

struct wmtcmd_render_setscissorrect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  struct WMTScissorRect scissor_rect;
};

struct wmtcmd_render_setdsso {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t dsso;
  uint8_t stencil_ref;
  uint8_t back_stencil_ref;
};

struct wmtcmd_render_setdepthstencilstate {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t depth_stencil_state;
};

struct wmtcmd_render_setblendcolor {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  float red;
  float green;
  float blue;
  float alpha;
  uint8_t stencil_ref;
  uint8_t back_stencil_ref;
};

struct wmtcmd_render_setstencilref {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint8_t stencil_ref;
  uint8_t back_stencil_ref;
};

struct wmtcmd_render_setdepthtestbounds {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  float min;
  float max;
};

struct wmtcmd_render_mullion_geometry_draw {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t draw_arguments_offset;
  uint32_t warp_count;
  uint32_t instance_count;
  uint32_t vertex_per_warp;
  // the most object threadgroups one Metal draw may have: more are drawn in parts (0: one draw)
  uint32_t max_object_threadgroups;
  // the threads of each mesh threadgroup (0 or 1: one), which a conservative hull's points are shared among
  uint32_t mesh_threads;
  // non-zero when small-vertex instanced point draws are packed across object threads
  uint8_t pack_instances;
};

struct wmtcmd_render_mullion_geometry_draw_indexed {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t draw_arguments_offset;
  obj_handle_t index_buffer;
  uint64_t index_buffer_offset;
  uint32_t warp_count;
  uint32_t instance_count;
  uint32_t vertex_per_warp;
  // the most object threadgroups one Metal draw may have: more are drawn in parts (0: one draw)
  uint32_t max_object_threadgroups;
  // the threads of each mesh threadgroup (0 or 1: one), which a conservative hull's points are shared among
  uint32_t mesh_threads;
  // non-zero when small-vertex instanced point draws are packed across object threads
  uint8_t pack_instances;
};

struct wmtcmd_render_mullion_geometry_draw_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t imm_draw_arguments;
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
  obj_handle_t dispatch_args_buffer;
  uint64_t dispatch_args_offset;
  uint32_t vertex_per_warp;
  // the Metal draws it is encoded as, each with its grid at dispatch_args_offset + 12 x its index and its first
  // object threadgroup and instance at origins_offset + 8 x its index in dispatch_args_buffer
  uint32_t parts;
  uint64_t origins_offset;
  // the threads of each mesh threadgroup (0 or 1: one), a geometry shader invocation each
  uint32_t mesh_threads;
};

struct wmtcmd_render_mullion_geometry_draw_indexed_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t index_buffer;
  uint64_t index_buffer_offset;
  obj_handle_t imm_draw_arguments;
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
  obj_handle_t dispatch_args_buffer;
  uint64_t dispatch_args_offset;
  uint32_t vertex_per_warp;
  // the Metal draws it is encoded as, each with its grid at dispatch_args_offset + 12 x its index and its first
  // object threadgroup and instance at origins_offset + 8 x its index in dispatch_args_buffer
  uint32_t parts;
  uint64_t origins_offset;
  // the threads of each mesh threadgroup (0 or 1: one), a geometry shader invocation each
  uint32_t mesh_threads;
};

struct wmtcmd_render_fence_op {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t fence;
  enum WMTRenderStages stages;
};

struct wmtcmd_render_mullion_tessellation_mesh_draw {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t draw_arguments_offset;
  uint32_t instance_count;
  uint32_t threads_per_patch;
  uint32_t patch_per_group;
  uint32_t patch_per_mesh_instance;
  uint32_t parts; /* the object threadgroups that share a patch group's mesh threadgroups */
};

struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t draw_arguments_offset;
  obj_handle_t index_buffer;
  uint64_t index_buffer_offset;
  uint32_t instance_count;
  uint32_t threads_per_patch;
  uint32_t patch_per_group;
  uint32_t patch_per_mesh_instance;
  uint32_t parts; /* the object threadgroups that share a patch group's mesh threadgroups */
};

struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t imm_draw_arguments;
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
  obj_handle_t dispatch_args_buffer;
  uint64_t dispatch_args_offset;
  uint32_t threads_per_patch;
  uint32_t patch_per_group;
};

struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t imm_draw_arguments;
  obj_handle_t indirect_args_buffer;
  uint64_t indirect_args_offset;
  obj_handle_t dispatch_args_buffer;
  uint64_t dispatch_args_offset;
  obj_handle_t index_buffer;
  uint64_t index_buffer_offset;
  uint32_t threads_per_patch;
  uint32_t patch_per_group;
};

struct wmtcmd_render_dispatch_threads_per_tile {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint32_t width;
  uint32_t height;
};

struct wmtcmd_render_executecommands {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t indirect_command_buffer;
  uint32_t location;
  uint32_t length;
};

struct wmtcmd_render_executecommands_indirect {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t indirect_command_buffer;
  obj_handle_t indirect_buffer;
  uint64_t indirect_buffer_offset;
};

enum WMTGPUFamily {
  WMTGPUFamilyApple1 = 1001,
  WMTGPUFamilyApple2 = 1002,
  WMTGPUFamilyApple3 = 1003,
  WMTGPUFamilyApple4 = 1004,
  WMTGPUFamilyApple5 = 1005,
  WMTGPUFamilyApple6 = 1006,
  WMTGPUFamilyApple7 = 1007,
  WMTGPUFamilyApple8 = 1008,
  WMTGPUFamilyApple9 = 1009,
  WMTGPUFamilyApple10 = 1010,
  WMTGPUFamilyMac1 = 2001,
  WMTGPUFamilyMac2 = 2002,
  WMTGPUFamilyCommon1 = 3001,
  WMTGPUFamilyCommon2 = 3002,
  WMTGPUFamilyCommon3 = 3003,
  WMTGPUFamilyMacCatalyst1 = 4001,
  WMTGPUFamilyMacCatalyst2 = 4002,
  WMTGPUFamilyMetal3 = 5001,
  WMTGPUFamilyMetal4 = 5002,
};


enum WMTCaptureDestination : uint8_t {
  WMTCaptureDestinationDeveloperTools = 1,
  WMTCaptureDestinationGPUTraceDocument = 2,
};

struct WMTCaptureInfo {
  obj_handle_t capture_object;
  struct WMTConstMemoryPointer output_url;
  enum WMTCaptureDestination destination;
};

struct WMTFXTemporalScalerInfo {
  enum WMTPixelFormat color_format;
  enum WMTPixelFormat output_format;
  enum WMTPixelFormat depth_format;
  enum WMTPixelFormat motion_format;
  uint32_t input_width;
  uint32_t input_height;
  uint32_t output_width;
  uint32_t output_height;
  float input_content_min_scale;
  float input_content_max_scale;
  bool auto_exposure;
  bool input_content_properties_enabled;
  bool requires_synchronous_initialization;
  // the motion vectors hold the jitter of the frames they are between, which MetalFX takes out with the jitter
  // offsets of each frame (MTLFXTemporalScalerDescriptor.jitteredMotionVectorsEnabled, macOS 27): no scaler is made
  // where MetalFX lacks it
  bool jittered_motion_vectors;
  // the format of a mask of how much each pixel takes of its current color over its history, from 0 to 1
  // (reactiveMaskTextureEnabled, reactiveMaskTextureFormat); WMTPixelFormatInvalid for none
  enum WMTPixelFormat reactive_mask_format;
  // the motion vectors are at the output resolution (outputResolutionMotionVectorsEnabled, macOS 27): no scaler is
  // made where MetalFX lacks it (WMTFXTemporalScalerSupport.output_resolution_motion_vectors)
  bool output_resolution_motion_vectors;
  // the scaler is returned once it has scaled a frame of its own, on a queue of its own: MetalFX loads and compiles
  // what a scaler's first frame needs when that frame is encoded, which holds whoever encodes it (a fraction of a
  // second, and many seconds on a system short of memory). for a thread that is not the one frames wait for
  // active pixels for that frame, or both zero for no warm-up. the backing textures can be larger.
  uint32_t warm_content_width;
  uint32_t warm_content_height;
};

struct WMTFXSpatialScalerInfo {
  enum WMTPixelFormat color_format;
  enum WMTPixelFormat output_format;
  uint32_t input_width;
  uint32_t input_height;
  uint32_t output_width;
  uint32_t output_height;
  // the color is linear and not held to 0..1 (MTLFXSpatialScalerColorProcessingModeHDR): what a game renders before
  // it maps tones. otherwise it is read as what a display shows (perceptual)
  bool hdr;
};

struct WMTFXTemporalScalerProps {
  uint32_t input_content_width;
  uint32_t input_content_height;
  bool reset;
  bool depth_reversed;
  float motion_vector_scale_x;
  float motion_vector_scale_y;
  float jitter_offset_x;
  float jitter_offset_y;
  float pre_exposure;
  // where each input's content starts in its texture (MTLFXTemporalScalerBase colorContentOffsetX..., macOS 27): 0
  // where MetalFX lacks them (WMTFXTemporalScalerSupport.content_offsets), which reads each from its texture's corner
  uint32_t color_offset_x;
  uint32_t color_offset_y;
  uint32_t depth_offset_x;
  uint32_t depth_offset_y;
  uint32_t motion_offset_x;
  uint32_t motion_offset_y;
  uint32_t reactive_offset_x;
  uint32_t reactive_offset_y;
};

/* MetalFX temporal denoised upscaling (MTLFXTemporalDenoisedScaler, macOS 26): a ray-traced frame's noisy color,
 * with its G-buffer, upscaled and denoised. A format of WMTPixelFormatInvalid leaves an optional input out */
struct WMTFXDenoisedScalerInfo {
  enum WMTPixelFormat color_format;
  enum WMTPixelFormat depth_format;
  enum WMTPixelFormat motion_format;
  enum WMTPixelFormat diffuse_albedo_format;
  enum WMTPixelFormat specular_albedo_format;
  enum WMTPixelFormat normal_format;
  enum WMTPixelFormat roughness_format;
  enum WMTPixelFormat specular_hit_distance_format; /* optional */
  enum WMTPixelFormat output_format;
  uint32_t input_width;
  uint32_t input_height;
  uint32_t output_width;
  uint32_t output_height;
  bool auto_exposure;
  bool requires_synchronous_initialization;
};

struct WMTFXDenoisedScaleArgs {
  obj_handle_t color;
  obj_handle_t depth;
  obj_handle_t motion;
  obj_handle_t diffuse_albedo;
  obj_handle_t specular_albedo;
  obj_handle_t normal;
  obj_handle_t roughness;
  obj_handle_t specular_hit_distance; /* optional */
  obj_handle_t exposure;              /* optional */
  obj_handle_t output;
  obj_handle_t fence;
  float pre_exposure;
  float jitter_offset_x;
  float jitter_offset_y;
  float motion_vector_scale_x;
  float motion_vector_scale_y;
  bool reset;
  bool depth_reversed;
  /* column-major, which a D3D row-major matrix of row vectors is as it is in memory */
  float world_to_view[16];
  float view_to_clip[16];
};

/* MetalFX frame interpolation (MTLFXFrameInterpolator, macOS 27): the frame between the last one it was given, which
 * it keeps, and `color`. Depth and motion are at the input size, color, UI and output at the output size. A UI format
 * of WMTPixelFormatInvalid leaves the UI out */
struct WMTFXFrameInterpolatorInfo {
  enum WMTPixelFormat color_format;
  enum WMTPixelFormat output_format;
  enum WMTPixelFormat depth_format;
  enum WMTPixelFormat motion_format;
  enum WMTPixelFormat ui_format; /* optional */
  uint32_t input_width;
  uint32_t input_height;
  uint32_t output_width;
  uint32_t output_height;
};

struct WMTFXFrameInterpolateArgs {
  obj_handle_t color;
  obj_handle_t depth;
  obj_handle_t motion;
  obj_handle_t ui; /* optional */
  obj_handle_t output;
  obj_handle_t fence;
  /* motion vectors times these are in pixels of the motion texture, pointing to where the pixel was */
  float motion_vector_scale_x;
  float motion_vector_scale_y;
  float delta_time; /* seconds from the last frame to this one */
  float near_plane;
  float far_plane;
  float field_of_view; /* vertical, in degrees */
  float aspect_ratio;
  float jitter_offset_x;
  float jitter_offset_y;
  bool reset;
  bool depth_reversed;
  bool ui_composited; /* the UI is in `color` too, and MetalFX takes it out */
  /* the camera, as WMTFXDenoisedScaleArgs has it: MetalFX derives camera motion from it; identity is none */
  float world_to_view[16];
  float view_to_clip[16];
  /* the depth's and motion's content, in their pixels: its size and where it starts */
  uint32_t content_width;
  uint32_t content_height;
  uint32_t depth_offset_x;
  uint32_t depth_offset_y;
  uint32_t motion_offset_x;
  uint32_t motion_offset_y;
};

/* what MetalFX's temporal scaler takes on the device: the range of output-to-input content scales a scaler can be
 * made for (MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:, ...MaxScaleForDevice:) */
struct WMTFXTemporalScalerSupport {
  float input_content_min_scale;
  float input_content_max_scale;
  /* the inputs' content can start anywhere in their textures (WMTFXTemporalScalerProps color_offset_x..., macOS 27) */
  bool content_offsets;
  /* the scaler reads motion vectors at the output resolution (WMTFXTemporalScalerInfo, macOS 27) */
  bool output_resolution_motion_vectors;
};

struct WMTLayerProps {
  obj_handle_t device;
  double contents_scale;
  double drawable_width;
  double drawable_height;
  bool opaque;
  bool display_sync_enabled;
  bool framebuffer_only;
  enum WMTPixelFormat pixel_format;
  // the layer's size on screen, in its points (MetalLayer_getProps only; setProps leaves it)
  double bounds_width;
  double bounds_height;
};

// where a window's client area is, for a Wine that does not say: its top-level window, the area within that
// window's client area, the top-level client and outer window sizes, and the primary screen's size in Wine pixels
struct WMTWindowPlacement {
  uint64_t top_level;
  int32_t x, y, width, height;
  int32_t top_level_width, top_level_height;
  int32_t window_width, window_height;
  uint32_t screen_width, screen_height;
};

enum WMTColorSpace : uint64_t {
  WMTColorSpaceSRGB = 0b000,
  WMTColorSpaceSRGBLinear = 0b001,
  WMTColorSpaceBT2020 = 0b010,
  WMTColorSpaceHDR_PQ = 0b100,
  WMTColorSpaceHDR10 = WMTColorSpaceHDR_PQ,
  WMTColorSpaceHDR_scRGB = 0b101,
  WMTColorSpaceInvalid = 0xFFFFFFFFFFFFFFFF,
};

#if !defined(WMT_COLORSPACE_IS_HDR)
#define WMT_COLORSPACE_IS_HDR(x) (((x) & 0b100) != 0)
#endif

struct WMTDisplayDescription {
  float red_primaries[2];
  float blue_primaries[2];
  float green_primaries[2];
  float white_points[2];
  float maximum_edr_color_component_value;
  float maximum_potential_edr_color_component_value;
  float maximum_reference_edr_color_component_value;
  // the display's refresh rate in frames a second, which a display mode Wine emulates leaves as it is; 0 unknown
  double refresh_rate;
};

// how a screen refreshes: the one most of a view's window is on (NSWindow.screen), or with no view, or a window on no
// screen yet, the display `display_id` names on the way in. on the way out display_id is the display read, 0 where
// there is none, and every other field is 0 where the screen gives none
struct WMTScreenTiming {
  uint32_t display_id;
  uint32_t padding;
  // the current mode's refresh rate in frames a second (CGDisplayModeGetRefreshRate: exact, 59.94 or 119.88), which
  // a mode Wine emulates leaves as it is; 0 where the mode gives none, as a ProMotion panel's may
  double mode_refresh_rate;
  // the shortest and longest a frame is shown for, and the step the display updates at once the shortest has passed
  // (NSScreen, macOS 12): the refresh interval for each at a fixed rate, and a step of 0 where it updates at any time
  // in between (adaptive sync)
  double minimum_refresh_interval, maximum_refresh_interval, update_granularity;
  // when the display last updated (NSScreen lastDisplayUpdateTimestamp), and when this was read, in host seconds
  // (CACurrentMediaTime)
  double last_update, now;
};

struct WMTEDRValue {
  float maximum_edr_color_component_value;
  float maximum_potential_edr_color_component_value;
};

enum WMTDataType : uint16_t {
  WMTDataTypeNone = 0,

  WMTDataTypeStruct = 1,
  WMTDataTypeArray = 2,

  WMTDataTypeFloat = 3,
  WMTDataTypeFloat2 = 4,
  WMTDataTypeFloat3 = 5,
  WMTDataTypeFloat4 = 6,

  WMTDataTypeFloat2x2 = 7,
  WMTDataTypeFloat2x3 = 8,
  WMTDataTypeFloat2x4 = 9,

  WMTDataTypeFloat3x2 = 10,
  WMTDataTypeFloat3x3 = 11,
  WMTDataTypeFloat3x4 = 12,

  WMTDataTypeFloat4x2 = 13,
  WMTDataTypeFloat4x3 = 14,
  WMTDataTypeFloat4x4 = 15,

  WMTDataTypeHalf = 16,
  WMTDataTypeHalf2 = 17,
  WMTDataTypeHalf3 = 18,
  WMTDataTypeHalf4 = 19,

  WMTDataTypeHalf2x2 = 20,
  WMTDataTypeHalf2x3 = 21,
  WMTDataTypeHalf2x4 = 22,

  WMTDataTypeHalf3x2 = 23,
  WMTDataTypeHalf3x3 = 24,
  WMTDataTypeHalf3x4 = 25,

  WMTDataTypeHalf4x2 = 26,
  WMTDataTypeHalf4x3 = 27,
  WMTDataTypeHalf4x4 = 28,

  WMTDataTypeInt = 29,
  WMTDataTypeInt2 = 30,
  WMTDataTypeInt3 = 31,
  WMTDataTypeInt4 = 32,

  WMTDataTypeUInt = 33,
  WMTDataTypeUInt2 = 34,
  WMTDataTypeUInt3 = 35,
  WMTDataTypeUInt4 = 36,

  WMTDataTypeShort = 37,
  WMTDataTypeShort2 = 38,
  WMTDataTypeShort3 = 39,
  WMTDataTypeShort4 = 40,

  WMTDataTypeUShort = 41,
  WMTDataTypeUShort2 = 42,
  WMTDataTypeUShort3 = 43,
  WMTDataTypeUShort4 = 44,

  WMTDataTypeChar = 45,
  WMTDataTypeChar2 = 46,
  WMTDataTypeChar3 = 47,
  WMTDataTypeChar4 = 48,

  WMTDataTypeUChar = 49,
  WMTDataTypeUChar2 = 50,
  WMTDataTypeUChar3 = 51,
  WMTDataTypeUChar4 = 52,

  WMTDataTypeBool = 53,
  WMTDataTypeBool2 = 54,
  WMTDataTypeBool3 = 55,
  WMTDataTypeBool4 = 56,
};

struct WMTFunctionConstant {
  struct WMTConstMemoryPointer data;
  enum WMTDataType type;
  uint16_t index;
  uint32_t reserved;
};

struct WMTHDRMetadata {
  uint16_t red_primary[2];
  uint16_t green_primary[2];
  uint16_t blue_primary[2];
  uint16_t white_point[2];
  uint32_t max_mastering_luminance;
  uint32_t min_mastering_luminance;
  uint16_t max_content_light_level;
  uint16_t max_frame_average_light_level;
};

enum WMTMetalVersion : uint32_t {
  WMTMetal310 = 310,
  WMTMetal320 = 320,
  WMTMetal400 = 400,
  WMTMetalVersionMax = WMTMetal400,
};

// false when the call did not run to its end: a fault in Metal while it wrote the archive, which Wine returns as the
// call's status. the archive's queue is then held for good, and no call on the archive returns
WINEMETAL_API bool MTLBinaryArchive_serialize(obj_handle_t archive, const char *url, obj_handle_t *err_out);

enum { WMTArchiveFileLimit = 8 };

struct WMTArchiveFile {
  uint64_t file;
  uint64_t bytes;
};

/* tiled resources: placement sparse resources, whose tiles a Metal 4 queue maps to tiles of placement heaps. the
   operations mirror Metal's MTL4 sparse mapping operations field for field */

enum WMTSparseMappingMode {
  WMTSparseMappingModeMap = 0,
  WMTSparseMappingModeUnmap = 1,
};

struct WMTSparseBufferMapping {
  uint64_t mode;
  uint64_t first_tile;
  uint64_t tile_count;
  uint64_t heap_tile;
};

struct WMTSparseTextureMapping {
  uint64_t mode;
  struct WMTOrigin origin; // in tiles
  struct WMTSize size;
  uint64_t level;
  uint64_t slice;
  uint64_t heap_tile;
};

struct WMTSparseBufferMappingCopy {
  uint64_t first_tile;
  uint64_t tile_count;
  uint64_t destination_tile;
};

struct WMTSparseTextureMappingCopy {
  struct WMTOrigin origin; // in tiles
  struct WMTSize size;
  uint64_t level;
  uint64_t slice;
  struct WMTOrigin destination_origin;
  uint64_t destination_level;
  uint64_t destination_slice;
};

struct WMTSampleBufferAttachmentInfo {
  obj_handle_t sample_buffer;
  uint64_t start_of_encoder_sample_index;
  uint64_t end_of_encoder_sample_index;
};

enum WMTCommandBufferProperty : uint32_t {
  WMTCommandBufferPropertyKernelStartTime,
  WMTCommandBufferPropertyKernelEndTime,
  WMTCommandBufferPropertyGPUStartTime,
  WMTCommandBufferPropertyGPUEndTime,
};

struct WMTTileRenderPipelineInfo {
  enum WMTPixelFormat color_formats[8];
  obj_handle_t tile_function;
  uint32_t immutable_tile_buffers;
  uint8_t raster_sample_count;
  bool tgsize_matches_tile_size;
  // keeps what the pipeline is made of with it, for MTLBinaryArchive_add to add it to an archive later
  bool keep_for_binary_archive;
  struct WMTConstMemoryPointer binary_archives_for_lookup;
  uint8_t num_binary_archives_for_lookup;
  bool fail_on_binary_archive_miss;
  uint8_t padding[6];
};

enum WMTHeapType : uint32_t {
  WMTHeapTypeAutomatic = 0,
  WMTHeapTypePlacement = 1,
  WMTHeapTypeSparse = 2,
};
struct WMTHeapInfo {
  uint64_t size;
  enum WMTResourceOptions options;
  enum WMTHeapType type;
  enum WMTSparsePageSize sparse_page_size;
};

STATIC_ASSERT(sizeof(WMTHeapInfo) == 24);

struct WMTSizeAndAlign {
  uint64_t size;
  uint64_t align;
};

STATIC_ASSERT(sizeof(WMTSizeAndAlign) == 16);

enum WMTIndirectCommandType {
  WMTIndirectCommandTypeDraw = (1 << 0),
  WMTIndirectCommandTypeDrawIndexed = (1 << 1),
  WMTIndirectCommandTypeDrawPatches = (1 << 2),
  WMTIndirectCommandTypeDrawIndexedPatches = (1 << 3),
  WMTIndirectCommandTypeConcurrentDispatch = (1 << 5),
  WMTIndirectCommandTypeConcurrentDispatchThreads = (1 << 6),
  WMTIndirectCommandTypeDrawMeshThreadgroups = (1 << 7),
  WMTIndirectCommandTypeDrawMeshThreads = (1 << 8),
};

struct WMTIndirectCommandBufferInfo {
  enum WMTIndirectCommandType type;
  uint32_t inherit_buffers                  : 1;
  uint32_t inherit_pso                      : 1;
  uint32_t inherit_cull_mode                : 1;
  uint32_t inherit_depth_bias               : 1;
  uint32_t inherit_depth_clip_mode          : 1;
  uint32_t inherit_depth_stencil_state      : 1;
  uint32_t inherit_front_facing             : 1;
  uint32_t inherit_fill_mode                : 1;
  uint32_t support_ray_tracing              : 1;
  uint32_t support_dynamic_attribute_stride : 1;
  uint32_t support_color_attachment_mapping : 1;
  uint32_t padding_bits                     : 21;
  uint8_t max_vertex_buffer_binding;
  uint8_t max_fragment_buffer_binding;
  uint8_t max_kernel_buffer_binding;
  uint8_t max_mesh_buffer_binding;
  uint8_t max_object_buffer_binding;
  uint8_t max_object_threadgroup_memory_binding;
  uint8_t max_kernel_threadgroup_memory_binding;
  uint8_t padding;
  uint64_t gpu_resource_id; // out
};

/* acceleration structures. instances' matrices are column-major 3x4, Metal's default; a geometry's transform is
   row-major (MTLMatrixLayoutRowMajor, as Direct3D's are) unless transform_column_major */
enum WMTAccelerationStructureUsage : uint32_t {
  WMTAccelerationStructureUsageRefit = 1 << 0,
  WMTAccelerationStructureUsagePreferFastBuild = 1 << 1,
  WMTAccelerationStructureUsagePreferFastIntersection = 1 << 4,
  WMTAccelerationStructureUsageMinimizeMemory = 1 << 5,
};

struct WMTAccelerationStructureGeometry {
  obj_handle_t buffer; // vertices, or bounding boxes when vertex_format is WMTAttributeFormatInvalid
  uint64_t offset;
  uint64_t stride;
  obj_handle_t index_buffer; // 0 for no indices
  uint64_t index_offset;
  obj_handle_t transform_buffer; // 0 for no transform
  uint64_t transform_offset;
  uint32_t count; // triangles or bounding boxes
  enum WMTAttributeFormat vertex_format;
  enum WMTIndexType index_type;
  bool opaque;
  bool no_duplicate_any_hit;
  bool transform_column_major;
  bool scratch;
  uint8_t padding[3];
};

STATIC_ASSERT(sizeof(WMTAccelerationStructureGeometry) == 72);

struct WMTAccelerationStructureInfo {
  struct WMTMemoryPointer geometries; // WMTAccelerationStructureGeometry, of a primitive structure
  uint32_t geometry_count;
  uint32_t instance_count;
  obj_handle_t instance_buffer; // MTLIndirectAccelerationStructureInstanceDescriptor, of an instance structure
  uint32_t usage; // WMTAccelerationStructureUsage
  bool instances;
  uint8_t padding[3];
  // out, of MTLDevice_accelerationStructureSizes
  uint64_t size;
  uint64_t build_scratch_size;
  uint64_t refit_scratch_size;
};

STATIC_ASSERT(sizeof(WMTAccelerationStructureInfo) == 56);

enum WMTAccelerationStructureCommandType : uint16_t {
  WMTAccelerationStructureCommandNop,
  WMTAccelerationStructureCommandBuild,
  WMTAccelerationStructureCommandCopy,
  WMTAccelerationStructureCommandCopyAndCompact,
  WMTAccelerationStructureCommandWriteCompactedSize,
  WMTAccelerationStructureCommandWaitForFence,
  WMTAccelerationStructureCommandUpdateFence,
};

struct wmtcmd_accelerationstructure_nop {
  enum WMTAccelerationStructureCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
};

// builds `dst`, or with `src` refits `src` into `dst`
struct wmtcmd_accelerationstructure_build {
  enum WMTAccelerationStructureCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t dst;
  obj_handle_t src;
  obj_handle_t scratch;
  uint64_t scratch_offset;
  struct WMTAccelerationStructureInfo info;
};

struct wmtcmd_accelerationstructure_copy {
  enum WMTAccelerationStructureCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  obj_handle_t dst;
};

// writes a uint64
struct wmtcmd_accelerationstructure_write_compacted_size {
  enum WMTAccelerationStructureCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t structure;
  obj_handle_t buffer;
  uint64_t offset;
};

struct wmtcmd_accelerationstructure_fence_op {
  enum WMTAccelerationStructureCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t fence;
};

/* a compute pipeline whose kernel calls linked visible functions through a table, up to a call depth */
struct WMTLinkedComputePipelineInfo {
  obj_handle_t compute_function;
  struct WMTMemoryPointer functions; // obj_handle_t of MTLFunction
  uint32_t function_count;
  uint32_t max_call_stack_depth;
};

// Metal, Sampling GPU data into counter sample buffers: two bounds per stage, vertex then fragment for render
enum { WMTTimestampSamplesPerStage = 2, WMTRenderTimestampSamples = 2 * WMTTimestampSamplesPerStage };
enum WMTComputePassType : uint32_t { WMTSerialCompute, WMTConcurrentCompute, WMTBlitPass };

// the command lists and samples are borrowed until the call returns.
struct WMTComputePassInfo {
  obj_handle_t buffer;
  struct WMTMemoryPointer samples;
  struct WMTConstMemoryPointer heads;
  enum WMTComputePassType type;
  uint32_t count;
};
STATIC_ASSERT(sizeof(struct WMTComputePassInfo) == 32);

enum WMTSampledEncoder {
  WMTSampledCompute, WMTSampledAccelerationStructure, WMTSampledRender, WMTSampledConcurrentCompute
};
// MULLION_DIAG=profile: each bridge call's count and time in QueryPerformanceCounter ticks, by code, since the last
// totals were taken; the bridge times calls once WMTDiagTimeCalls was called
struct WMTDiagCall {
  uint64_t count, ticks;
  const char *name;
};
WINEMETAL_API void WMTDiagTimeCalls(void);
WINEMETAL_API uint32_t WMTDiagTakeCalls(struct WMTDiagCall *calls, uint32_t capacity);
// the original export has no capacity argument. its first callers (f9673f5d) provide 177 records
enum { WMTLegacyDiagCallCount = 177 };
WINEMETAL_API void WMTDiagCallTotals(struct WMTDiagCall calls[WMTLegacyDiagCallCount]);
WINEMETAL_API int64_t WMTDiagSemaphoreCount(void *semaphore);
// the flight recorder: each thread keeps its last records in memory, and a dump writes them, in time order and with
// its reason, to <executable>.flight in MULLION_DIAG_PATH or else ~/Library/Logs/Mullion, the first of a process
// anew and the others after it.
// a site is a printf format of up to four 64-bit integer arguments, copied once; a record is a site with its
// arguments, its thread and its time in the CPU's counter's ticks
struct WMTFlightEntry {
  uint64_t time;
  struct WMTConstMemoryPointer site;
  uint64_t args[4];
  uint32_t thread;
};
WINEMETAL_API const void *WMTFlightSite(const char *format);
WINEMETAL_API void WMTFlightRecord(const void *site, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
WINEMETAL_API void WMTFlightDump(const char *reason);

// what a presenter's frames did on screen, in host seconds (CACurrentMediaTime): the number of the last frame shown
// (frames count from 1) and when it was, when the first was, and the time the statistics were read
struct WMTPresentStatistics {
  uint64_t shown;
  double shown_time, since, now;
};

enum WMTMetal4Stream : uint32_t { WMTMetal4Render, WMTMetal4Compute, WMTMetal4Blit, WMTMetal4AccelerationStructure };
enum WMTMetal4RasterLayout : uint32_t { WMTMetal4SharedRaster, WMTMetal4SeparateRaster };
struct WMTMetal4BindingLayout {
  uint32_t buffers, textures, samplers;
  enum WMTMetal4RasterLayout raster;
};
struct WMTMetal4Segment {
  obj_handle_t next;
  uint64_t committed;
};
struct WMTMetal4Feedback {
  uint32_t status, render_passes, compute_passes;
  uint32_t padding;
  obj_handle_t error;
  uint64_t gpu_start, gpu_end;
};
// commit feedbacks arrived on a queue and how many of them failed, counted in the feedback handler itself: one
// call reads both, in place of one per command buffer
struct WMTMetal4QueueFeedback {
  uint64_t received, errors;
};

#define WMT_DECLARE_R(name, ret, params) WINEMETAL_API ret name(WMT_MAP(WMT_DECL_, WMT_COMMA, params));
#define WMT_DECLARE_D(name, params) WINEMETAL_API void name(WMT_MAP(WMT_DECL_, WMT_COMMA, params));
#define WMT_DECLARE_NONE(name)
WMT_UNIX_CALLS(WMT_DECLARE_R, WMT_DECLARE_D, WMT_DECLARE_NONE, WMT_DECLARE_NONE)
#undef WMT_DECLARE_R
#undef WMT_DECLARE_D
#undef WMT_DECLARE_NONE

#endif
