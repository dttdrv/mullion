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

WINEMETAL_API void NSObject_retain(obj_handle_t obj);

WINEMETAL_API void NSObject_release(obj_handle_t obj);

WINEMETAL_API obj_handle_t NSArray_object(obj_handle_t array, uint64_t index);

WINEMETAL_API uint64_t NSArray_count(obj_handle_t array);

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

WINEMETAL_API uint64_t MTLDevice_recommendedMaxWorkingSetSize(obj_handle_t device);

WINEMETAL_API uint64_t MTLDevice_currentAllocatedSize(obj_handle_t device);

WINEMETAL_API obj_handle_t MTLDevice_name(obj_handle_t device);

WINEMETAL_API uint32_t
NSString_getCString(obj_handle_t str, char *buffer, uint64_t maxLength, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t MTLDevice_newCommandQueue(obj_handle_t device, uint64_t maxCommandBufferCount);

WINEMETAL_API obj_handle_t NSAutoreleasePool_alloc_init();

WINEMETAL_API obj_handle_t MTLCommandQueue_commandBuffer(obj_handle_t queue);

WINEMETAL_API void MTLCommandBuffer_commit(obj_handle_t cmdbuf);

WINEMETAL_API void MTLCommandBuffer_waitUntilCompleted(obj_handle_t cmdbuf);

// the command buffer's work is done: `event` has reached `value`, which the buffer signals after its work, or the
// buffer has completed or failed, which it may do without signalling. its status (Completed, an error) can come later
WINEMETAL_API void MTLCommandBuffer_waitUntilSignaled(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value);

enum WMTCommandBufferStatus : uint64_t {
  WMTCommandBufferStatusNotEnqueued = 0,
  WMTCommandBufferStatusEnqueued = 1,
  WMTCommandBufferStatusCommitted = 2,
  WMTCommandBufferStatusScheduled = 3,
  WMTCommandBufferStatusCompleted = 4,
  WMTCommandBufferStatusError = 5,
};

WINEMETAL_API enum WMTCommandBufferStatus MTLCommandBuffer_status(obj_handle_t cmdbuf);

WINEMETAL_API obj_handle_t MTLDevice_newSharedEvent(obj_handle_t device);

WINEMETAL_API uint64_t MTLSharedEvent_signaledValue(obj_handle_t event);

WINEMETAL_API void MTLCommandBuffer_encodeSignalEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value);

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
#if defined(__i386__)
  uint32_t high_part;
#endif

#ifdef __cplusplus
  void
  set(void *p) {
#if defined(__i386__)
    high_part = 0;
#endif
    ptr = p;
  }

  void *
  get() {
#if defined(__i386__)
    assert(!high_part && "inaccessible 64-bit pointer");
#endif
    return ptr;
  }

  void *
  get_accessible_or_null() {
#if defined(__i386__)
    if (high_part)
      return nullptr;
#endif
    return ptr;
  }
#endif
};

struct __attribute__((aligned(8))) WMTConstMemoryPointer {
  const void *ptr;
#if defined(__i386__)
  uint32_t high_part;
#endif

#ifdef __cplusplus
  void
  set(const void *p) {
#if defined(__i386__)
    high_part = 0;
#endif
    ptr = p;
  }

  const void *
  get() {
#if defined(__i386__)
    assert(!high_part && "inaccessible 64-bit pointer");
#endif
    return ptr;
  }
#endif
};

#if defined(__i386__)
#define WMT_MEMPTR_SET(obj, value)                                                                                     \
  obj.high_part = 0;                                                                                                   \
  obj.ptr = value
#else
#define WMT_MEMPTR_SET(obj, value) obj.ptr = value
#endif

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

WINEMETAL_API obj_handle_t MTLDevice_newBuffer(obj_handle_t device, struct WMTBufferInfo *info);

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
  uint64_t gpu_resource_id; // out
};

STATIC_ASSERT(sizeof(WMTSamplerInfo) == 32);

WINEMETAL_API obj_handle_t MTLDevice_newSamplerState(obj_handle_t device, struct WMTSamplerInfo *info);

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

WINEMETAL_API obj_handle_t MTLDevice_newDepthStencilState(obj_handle_t device, const struct WMTDepthStencilInfo *info);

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

WINEMETAL_API obj_handle_t MTLDevice_newTexture(obj_handle_t device, struct WMTTextureInfo *info);

WINEMETAL_API obj_handle_t
MTLBuffer_newTexture(obj_handle_t buffer, struct WMTTextureInfo *info, uint64_t offset, uint64_t bytes_per_row);

WINEMETAL_API obj_handle_t MTLTexture_newTextureView(
    obj_handle_t texture, enum WMTPixelFormat format, enum WMTTextureType texture_type, uint16_t level_start,
    uint16_t level_count, uint16_t slice_start, uint16_t slice_count, struct WMTTextureSwizzleChannels swizzle,
    uint64_t *out_gpu_resource_id
);

WINEMETAL_API uint64_t
MTLDevice_minimumLinearTextureAlignmentForPixelFormat(obj_handle_t device, enum WMTPixelFormat format);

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

WINEMETAL_API obj_handle_t MTLDevice_newLibrary(obj_handle_t device, obj_handle_t data, obj_handle_t *err_out);

WINEMETAL_API obj_handle_t MTLLibrary_newFunction(obj_handle_t library, const char *name);

WINEMETAL_API uint64_t NSString_lengthOfBytesUsingEncoding(obj_handle_t str, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t NSObject_description(obj_handle_t nserror);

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

WINEMETAL_API obj_handle_t MTLDevice_newComputePipelineState(
    obj_handle_t device, const struct WMTComputePipelineInfo *info, obj_handle_t *err_out
);

WINEMETAL_API obj_handle_t MTLCommandBuffer_blitCommandEncoder(obj_handle_t cmdbuf);

WINEMETAL_API obj_handle_t MTLCommandBuffer_computeCommandEncoder(obj_handle_t cmdbuf, bool concurrent);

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
  uint8_t render_target_array_length;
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

WINEMETAL_API obj_handle_t MTLCommandBuffer_renderCommandEncoder(obj_handle_t cmdbuf, struct WMTRenderPassInfo *info);

WINEMETAL_API void MTLCommandEncoder_endEncoding(obj_handle_t encoder);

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
  // every target's format, write mask and blending left to MTLDevice_newSpecializedRenderPipelineState
  bool unspecialized_colors;
  uint8_t padding[3];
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

WINEMETAL_API obj_handle_t
MTLDevice_newRenderPipelineState(obj_handle_t device, const struct WMTRenderPipelineInfo *info, obj_handle_t *err_out);

WINEMETAL_API obj_handle_t MTLDevice_newMeshRenderPipelineState(
    obj_handle_t device, const struct WMTMeshRenderPipelineInfo *info, obj_handle_t *err_out
);

/* a pipeline of `colors` made from one of unspecialized_colors, by the device's MTL4Compiler (macOS 26) */
WINEMETAL_API obj_handle_t MTLDevice_newSpecializedRenderPipelineState(
    obj_handle_t device, obj_handle_t pipeline, const struct WMTColorAttachmentBlendInfo colors[8], obj_handle_t *err_out
);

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
  WMTBlitCommandCopyFromBufferToTextureWithBlitOption,
  WMTBlitCommandCopyFromTextureToBufferWithBlitOption,
  WMTBlitCommandResetCommandsInBuffer,
  WMTBlitCommandCopyTexture,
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
  uint16_t reserved[3];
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

struct wmtcmd_blit_copy_from_buffer_to_texture_withblitoption {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  uint64_t src_offset;
  uint32_t bytes_per_row;
  uint32_t bytes_per_image;
  struct WMTSize size;
  obj_handle_t dst;
  uint32_t slice;
  uint16_t level;
  uint16_t options;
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
  uint16_t reserved[3];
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

struct wmtcmd_blit_copy_from_texture_to_buffer_withblitoption {
  enum WMTBlitCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  obj_handle_t src;
  uint32_t slice;
  uint16_t level;
  uint16_t options;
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

WINEMETAL_API void MTLBlitCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *cmd_head);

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

WINEMETAL_API void MTLComputeCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *cmd_head);

enum WMTRenderCommandType : uint16_t {
  WMTRenderCommandNop,
  WMTRenderCommandUseResource,
  WMTRenderCommandSetVertexBuffer,
  WMTRenderCommandSetVertexBufferOffset,
  WMTRenderCommandSetFragmentBuffer,
  WMTRenderCommandSetFragmentBufferOffset,
  WMTRenderCommandSetMeshBuffer,
  WMTRenderCommandSetMeshBufferOffset,
  WMTRenderCommandSetObjectBuffer,
  WMTRenderCommandSetObjectBufferOffset,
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
};

struct wmtcmd_render_nop {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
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
  struct WMTMemoryPointer bytes;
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

struct wmtcmd_render_setbufferoffset {
  enum WMTRenderCommandType type;
  uint16_t reserved[3];
  struct WMTMemoryPointer next;
  uint64_t offset;
  uint8_t index;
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

enum WMTPrimitiveType : uint8_t {
  WMTPrimitiveTypePoint = 0,
  WMTPrimitiveTypeLine = 1,
  WMTPrimitiveTypeLineStrip = 2,
  WMTPrimitiveTypeTriangle = 3,
  WMTPrimitiveTypeTriangleStrip = 4,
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
  obj_handle_t index_buffer;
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
  obj_handle_t index_buffer;
  uint64_t index_buffer_offset;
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

WINEMETAL_API void MTLRenderCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *cmd_head);

WINEMETAL_API enum WMTPixelFormat MTLTexture_pixelFormat(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_width(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_height(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_depth(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_arrayLength(obj_handle_t texture);
WINEMETAL_API uint64_t MTLTexture_mipmapLevelCount(obj_handle_t texture);
WINEMETAL_API void MTLTexture_replaceRegion(
    obj_handle_t texture, struct WMTOrigin origin, struct WMTSize size, uint64_t level, uint64_t slice,
    struct WMTMemoryPointer data, uint64_t bytes_per_row, uint64_t bytes_per_image
);

WINEMETAL_API void MTLBuffer_didModifyRange(obj_handle_t buffer, uint64_t start, uint64_t length);

WINEMETAL_API void MTLCommandBuffer_presentDrawable(obj_handle_t cmdbuf, obj_handle_t drawable);

WINEMETAL_API void
MTLCommandBuffer_presentDrawableAfterMinimumDuration(obj_handle_t cmdbuf, obj_handle_t drawable, double after);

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

WINEMETAL_API bool MTLDevice_supportsFamily(obj_handle_t device, enum WMTGPUFamily gpu_family);

WINEMETAL_API bool MTLDevice_supportsBCTextureCompression(obj_handle_t device);

WINEMETAL_API bool MTLDevice_supports32BitFloatFiltering(obj_handle_t device);

WINEMETAL_API bool MTLDevice_supports32BitMSAA(obj_handle_t device);

WINEMETAL_API bool MTLDevice_supportsShaderBarycentricCoordinates(obj_handle_t device);

WINEMETAL_API uint64_t MTLDevice_maxArgumentBufferSamplerCount(obj_handle_t device);
// whether the GPU, on this system, takes the coordinates of a sparse read of a writable placement sparse texture as
// a tile's where it answers for residency: it asks the GPU, with one tile of a small texture mapped
WINEMETAL_API bool MTLDevice_sparseResidencyInTiles(obj_handle_t device);

// whether a sampler's reductionMode reaches what it samples: measured once per device, as no property says so
WINEMETAL_API bool MTLDevice_supportsSamplerReduction(obj_handle_t device);

WINEMETAL_API bool MTLDevice_supportsTextureSampleCount(obj_handle_t device, uint8_t sample_count);

WINEMETAL_API bool MTLDevice_hasUnifiedMemory(obj_handle_t device);

enum WMTCaptureDestination : uint8_t {
  WMTCaptureDestinationDeveloperTools = 1,
  WMTCaptureDestinationGPUTraceDocument = 2,
};

struct WMTCaptureInfo {
  obj_handle_t capture_object;
  struct WMTConstMemoryPointer output_url;
  enum WMTCaptureDestination destination;
};

WINEMETAL_API obj_handle_t MTLCaptureManager_sharedCaptureManager();

WINEMETAL_API bool MTLCaptureManager_startCapture(obj_handle_t mgr, struct WMTCaptureInfo *info);

WINEMETAL_API void MTLCaptureManager_stopCapture(obj_handle_t mgr);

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
  bool warm;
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

WINEMETAL_API obj_handle_t MTLDevice_newTemporalScaler(obj_handle_t device, const struct WMTFXTemporalScalerInfo *info);

WINEMETAL_API obj_handle_t MTLDevice_newSpatialScaler(obj_handle_t device, const struct WMTFXSpatialScalerInfo *info);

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

WINEMETAL_API void MTLCommandBuffer_encodeTemporalScale(
    obj_handle_t cmdbuf, obj_handle_t scaler, obj_handle_t color, obj_handle_t output, obj_handle_t depth,
    obj_handle_t motion, obj_handle_t exposure, obj_handle_t reactive, obj_handle_t fence,
    const struct WMTFXTemporalScalerProps *props
);

WINEMETAL_API void MTLCommandBuffer_encodeSpatialScale(
    obj_handle_t cmdbuf, obj_handle_t scaler, obj_handle_t color, obj_handle_t output, obj_handle_t fence
);

/* MetalFX temporal upscaling for Metal 4 command buffers (MTL4FXTemporalScaler): 0 where the device has none */
WINEMETAL_API obj_handle_t MTLDevice_newTemporalScaler4(obj_handle_t device, const struct WMTFXTemporalScalerInfo *info);

WINEMETAL_API void MTL4CommandBuffer_encodeTemporalScale(
    obj_handle_t cmdbuf, obj_handle_t scaler, obj_handle_t color, obj_handle_t output, obj_handle_t depth,
    obj_handle_t motion, obj_handle_t exposure, obj_handle_t reactive, obj_handle_t fence,
    const struct WMTFXTemporalScalerProps *props
);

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

/* 0 where the device has none; metal4: a scaler Metal 4 command buffers encode */
WINEMETAL_API obj_handle_t
MTLDevice_newDenoisedScaler(obj_handle_t device, const struct WMTFXDenoisedScalerInfo *info, bool metal4);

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

WINEMETAL_API void
MTLCommandBuffer_encodeDenoisedScale(
    obj_handle_t cmdbuf, obj_handle_t scaler, const struct WMTFXDenoisedScaleArgs *args, bool metal4
);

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

/* 0 where the device has none; metal4: an interpolator Metal 4 command buffers encode */
WINEMETAL_API obj_handle_t
MTLDevice_newFrameInterpolator(obj_handle_t device, const struct WMTFXFrameInterpolatorInfo *info, bool metal4);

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
  /* the depth's and motion's content, in their pixels: its size (0: all of the textures) and where it starts */
  uint32_t content_width;
  uint32_t content_height;
  uint32_t depth_offset_x;
  uint32_t depth_offset_y;
  uint32_t motion_offset_x;
  uint32_t motion_offset_y;
};

WINEMETAL_API void
MTLCommandBuffer_encodeFrameInterpolation(
    obj_handle_t cmdbuf, obj_handle_t interpolator, const struct WMTFXFrameInterpolateArgs *args, bool metal4
);

/* MetalFX for Metal 4 command buffers (MTL4FXSpatialScaler): 0 where the device has none */
WINEMETAL_API obj_handle_t MTLDevice_newSpatialScaler4(obj_handle_t device, const struct WMTFXSpatialScalerInfo *info);

WINEMETAL_API void MTL4CommandBuffer_encodeSpatialScale(
    obj_handle_t cmdbuf, obj_handle_t scaler, obj_handle_t color, obj_handle_t output, obj_handle_t fence
);

WINEMETAL_API obj_handle_t NSString_string(const char *data, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t NSString_alloc_init(const char *data, enum WMTStringEncoding encoding);

WINEMETAL_API obj_handle_t DeveloperHUDProperties_instance();

WINEMETAL_API bool DeveloperHUDProperties_addLabel(obj_handle_t obj, obj_handle_t label, obj_handle_t after);

WINEMETAL_API void DeveloperHUDProperties_updateLabel(obj_handle_t obj, obj_handle_t label, obj_handle_t value);

WINEMETAL_API void DeveloperHUDProperties_remove(obj_handle_t obj, obj_handle_t label);

WINEMETAL_API obj_handle_t MetalDrawable_texture(obj_handle_t drawable);

WINEMETAL_API obj_handle_t MetalLayer_nextDrawable(obj_handle_t layer);

WINEMETAL_API bool MTLDevice_supportsFXSpatialScaler(obj_handle_t device);

WINEMETAL_API bool MTLDevice_supportsFXTemporalScaler(obj_handle_t device);

/* MetalFX temporal denoised upscaling, for Metal 4 command buffers or for Metal 3 ones */
WINEMETAL_API bool MTLDevice_supportsFXDenoisedScaler(obj_handle_t device, bool metal4);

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

WINEMETAL_API void MTLDevice_temporalScalerSupport(obj_handle_t device, struct WMTFXTemporalScalerSupport *support);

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

WINEMETAL_API void MetalLayer_setProps(obj_handle_t layer, const struct WMTLayerProps *props);

WINEMETAL_API void MetalLayer_getProps(obj_handle_t layer, struct WMTLayerProps *props);

// where a window's client area is, for a Wine that does not say: its top-level window, the area within that
// window's client area, the top-level client and outer window sizes, and the primary screen's size in Wine pixels
struct WMTWindowPlacement {
  uint64_t top_level;
  int32_t x, y, width, height;
  int32_t top_level_width, top_level_height;
  int32_t window_width, window_height;
  uint32_t screen_width, screen_height;
};

WINEMETAL_API obj_handle_t CreateMetalViewFromHWND(
    intptr_t hwnd, const struct WMTWindowPlacement *placement, obj_handle_t device, obj_handle_t *layer
);

WINEMETAL_API void ReleaseMetalView(obj_handle_t view);

// moves a view to where its window's client area is now. false for a view that follows its window by itself
WINEMETAL_API bool MetalView_setPlacement(obj_handle_t view, const struct WMTWindowPlacement *placement);

// true while the view's host macOS window is fully occluded (NSWindowOcclusionStateVisible unset)
WINEMETAL_API bool MetalView_isOccluded(obj_handle_t view);

// waits until the view's host window becomes visible again or timeout_ms elapses (returns true if visible)
WINEMETAL_API bool MetalView_waitUntilVisible(obj_handle_t view, uint32_t timeout_ms);

WINEMETAL_API void MTLCommandEncoder_setLabel(obj_handle_t encoder, obj_handle_t label);

WINEMETAL_API void MTLDevice_setShouldMaximizeConcurrentCompilation(obj_handle_t device, bool value);

WINEMETAL_API obj_handle_t MTLCommandBuffer_error(obj_handle_t cmdbuf);

WINEMETAL_API obj_handle_t MTLCommandBuffer_logs(obj_handle_t cmdbuf);

WINEMETAL_API uint64_t
MTLLogContainer_enumerate(obj_handle_t logs, uint64_t start, uint64_t buffer_size, obj_handle_t *buffer);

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

WINEMETAL_API bool CGColorSpace_checkColorSpaceSupported(enum WMTColorSpace colorspace);

WINEMETAL_API bool MetalLayer_setColorSpace(obj_handle_t layer, enum WMTColorSpace colorspace);

WINEMETAL_API uint32_t WMTGetPrimaryDisplayId();

WINEMETAL_API uint32_t WMTGetSecondaryDisplayId();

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

WINEMETAL_API void WMTGetDisplayDescription(uint32_t display_id, struct WMTDisplayDescription *desc);

struct WMTEDRValue {
  float maximum_edr_color_component_value;
  float maximum_potential_edr_color_component_value;
};

WINEMETAL_API void MetalLayer_getEDRValue(obj_handle_t layer, struct WMTEDRValue *value);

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

WINEMETAL_API obj_handle_t MTLLibrary_newFunctionWithConstants(
    obj_handle_t library, const char *name, const struct WMTFunctionConstant *constants, uint32_t num_constants,
    obj_handle_t *err_out
);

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

WINEMETAL_API bool
WMTQueryDisplaySetting(uint32_t display_id, enum WMTColorSpace *colorspace, struct WMTHDRMetadata *metadata);

WINEMETAL_API void
WMTUpdateDisplaySetting(uint32_t display_id, enum WMTColorSpace colorspace, const struct WMTHDRMetadata *metadata);

WINEMETAL_API void WMTQueryDisplaySettingForLayer(
    obj_handle_t layer, uint64_t *version, enum WMTColorSpace *colorspace, struct WMTHDRMetadata *metadata,
    struct WMTEDRValue *edr_value
);

WINEMETAL_API void MTLCommandBuffer_encodeWaitForEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value);

WINEMETAL_API void MTLSharedEvent_signalValue(obj_handle_t event, uint64_t value);

// sets the NT event once `event` has `at_value`. with `reference`, the event object the handle names now, through a
// handle of the notification's own: the caller may close its handle before then. without, the handle itself, which
// stays open until the notification has come
WINEMETAL_API void MTLSharedEvent_setWin32EventAtValue(
    obj_handle_t event, obj_handle_t shared_event_listener, void *nt_event_handle, uint64_t at_value, bool reference
);

WINEMETAL_API obj_handle_t MTLDevice_newFence(obj_handle_t device);

WINEMETAL_API obj_handle_t MTLDevice_newEvent(obj_handle_t device);

WINEMETAL_API void
MTLBuffer_updateContents(obj_handle_t buffer, uint64_t offset, struct WMTConstMemoryPointer data, uint64_t length);

WINEMETAL_API obj_handle_t SharedEventListener_create();

WINEMETAL_API void SharedEventListener_start(obj_handle_t shared_event_listener);

WINEMETAL_API void SharedEventListener_destroy(obj_handle_t shared_event_listener);

WINEMETAL_API void WMTGetOSVersion(uint64_t *major, uint64_t *minor, uint64_t *patch);

// macOS's memory pressure (1 normal, 2 warning, 4 critical) and the bytes it can still give without paging: what a
// budget that follows the system's memory reads (mullion_memory.hpp)
WINEMETAL_API void WMTGetMemoryState(uint64_t *pressure, uint64_t *available);
// the calling thread's macOS quality of service, which Wine's thread priorities do not reach: 0 background, 1 utility,
// 2 user-initiated, 3 user-interactive. false if macOS refused it
WINEMETAL_API bool WMTSetThreadQoS(uint32_t level);

enum WMTMetalVersion : uint32_t {
  WMTMetal310 = 310,
  WMTMetal320 = 320,
  WMTMetal400 = 400,
  WMTMetalVersionMax = WMTMetal400,
};

WINEMETAL_API obj_handle_t MTLDevice_newBinaryArchive(obj_handle_t device, const char *url, obj_handle_t *err_out);

// false when the call did not run to its end: a fault in Metal while it wrote the archive, which Wine returns as the
// call's status. the archive's queue is then held for good, and no call on the archive returns
WINEMETAL_API bool MTLBinaryArchive_serialize(obj_handle_t archive, const char *url, obj_handle_t *err_out);

// adds a pipeline made with keep_for_binary_archive to the archive, once: what was kept goes with the add. one add
// to an archive at a time, and none while it is written: adds of the same function from two threads leave the
// archive with an entry Metal faults on, then or when it writes the archive (macOS 27.3,
// -[MTLBinaryEntry internalInitWithData:reflectionBlock:binaryPosition:])
WINEMETAL_API void MTLBinaryArchive_add(obj_handle_t archive, obj_handle_t pipeline);

WINEMETAL_API obj_handle_t DispatchData_alloc_init(uint64_t native_ptr, uint64_t length);

WINEMETAL_API obj_handle_t CacheReader_alloc_init(const char *path, uint64_t version);

WINEMETAL_API obj_handle_t CacheReader_get(obj_handle_t reader, const void *key, uint64_t length);

WINEMETAL_API obj_handle_t CacheWriter_alloc_init(const char *path, uint64_t version);

WINEMETAL_API void CacheWriter_set(obj_handle_t writer, const void *key, uint64_t key_length, obj_handle_t value);

WINEMETAL_API bool WMTSetMetalShaderCachePath(const char *path);

// removes the files in `stem`'s folder whose names start with its last part and not with `kept`'s: what other
// versions of a store wrote. both are paths as CacheWriter_alloc_init takes them, in one folder
WINEMETAL_API void WMTRemoveOtherVersions(const char *stem, const char *kept);

WINEMETAL_API obj_handle_t MTLDevice_newSharedTexture(obj_handle_t device, struct WMTTextureInfo *info);

// registers `mach_port`, the port of `object` (an MTLSharedEvent or MTLTexture), under `name` for other processes to
// look up; the name lasts while object, or an object WMTBootstrapKeep gave it, does (winemetal_unix.c, shared_name)
WINEMETAL_API bool WMTBootstrapRegister(const char *name, obj_handle_t object, mach_port_t mach_port);

// a send right to the port registered under `name`; each success is followed by WMTBootstrapKeep
WINEMETAL_API bool WMTBootstrapLookUp(const char *name, mach_port_t *mach_port);

// `object`, made from the port WMTBootstrapLookUp gave, keeps the name too when this process registered it; 0 when no
// object was made. WMT::SharedNameHold (Metal.hpp) makes the call
WINEMETAL_API void WMTBootstrapKeep(const char *name, obj_handle_t object);

WINEMETAL_API mach_port_t MTLSharedEvent_createMachPort(obj_handle_t event);

WINEMETAL_API obj_handle_t MTLDevice_newSharedEventWithMachPort(obj_handle_t device, mach_port_t mach_port);

WINEMETAL_API uint64_t MTLDevice_registryID(obj_handle_t device);

WINEMETAL_API uint64_t MTLComputePipelineState_threadExecutionWidth(obj_handle_t pipeline);

WINEMETAL_API uint64_t MTLComputePipelineState_maxTotalThreadsPerThreadgroup(obj_handle_t pipeline);
WINEMETAL_API uint64_t MTLComputePipelineState_staticThreadgroupMemoryLength(obj_handle_t pipeline);
WINEMETAL_API uint64_t MTLDevice_maxThreadgroupMemoryLength(obj_handle_t device);
WINEMETAL_API uint64_t MTLDevice_maxThreadsPerThreadgroup(obj_handle_t device);

WINEMETAL_API uint64_t MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid(obj_handle_t pipeline);

WINEMETAL_API uint64_t MTLDevice_gpuCoreCount(obj_handle_t device);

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

WINEMETAL_API bool MTLDevice_supportsPlacementSparse(obj_handle_t device);

WINEMETAL_API uint64_t MTLDevice_sparseTileSizeInBytes(obj_handle_t device, enum WMTSparsePageSize page_size);

WINEMETAL_API struct WMTSize MTLDevice_sparseTileSize(
    obj_handle_t device, enum WMTTextureType type, enum WMTPixelFormat format, uint32_t sample_count,
    enum WMTSparsePageSize page_size
);

WINEMETAL_API obj_handle_t MTLDevice_newPlacementSparseBuffer(
    obj_handle_t device, uint64_t length, enum WMTResourceOptions options, enum WMTSparsePageSize page_size,
    uint64_t *gpu_address
);

/* the first mip in the texture's tail, and the tail's size */
WINEMETAL_API void MTLTexture_sparseTail(obj_handle_t texture, uint64_t *first_mip, uint64_t *bytes);
// whether Metal keeps what is copied into each mip of the tail of a placement sparse texture described by `info`, in
// its first slice: a test on the GPU, on a heap and queues of its own, which the call waits for. `block_*` are the
// format's texel block, in texels and bytes. it also gives the tail: its first mip, and its bytes. Metal (macOS 27.2,
// tier 2) keeps nothing in some tail mips of some block compressed textures whose height is not a power of two, such
// as mips 6 and 7 of a 2048x1080 BC6H or BC7 texture, however the tail is mapped
WINEMETAL_API bool MTLDevice_sparseTailHolds(
    obj_handle_t device, const struct WMTTextureInfo *info, uint32_t block_width, uint32_t block_height,
    uint32_t block_bytes, uint64_t *first_mip, uint64_t *bytes
);

WINEMETAL_API obj_handle_t MTLDevice_newMTL4CommandQueue(obj_handle_t device);

/* `resource` is a buffer or a texture, and `operations` its WMTSparse*Mapping array; a null heap only unmaps */
WINEMETAL_API void MTL4CommandQueue_updateMappings(
    obj_handle_t queue, obj_handle_t resource, bool texture, obj_handle_t heap, const void *operations, uint64_t count
);

WINEMETAL_API void MTL4CommandQueue_copyMappings(
    obj_handle_t queue, obj_handle_t source, obj_handle_t destination, bool texture, const void *operations,
    uint64_t count
);

WINEMETAL_API void MTL4CommandQueue_event(obj_handle_t queue, obj_handle_t event, uint64_t value, bool wait);

/* a CPU and a GPU timestamp taken together; the GPU one is in the domain of counter sample buffers */
WINEMETAL_API void MTLDevice_sampleTimestamps(obj_handle_t device, uint64_t *cpu_timestamp, uint64_t *gpu_timestamp);

WINEMETAL_API bool MTLSharedEvent_waitUntilSignaledValue(obj_handle_t event, uint64_t value, uint64_t timeout);

WINEMETAL_API obj_handle_t
MTLCounterSampleBuffer_newTimestampBuffer(obj_handle_t device, uint32_t sample_count, bool shared);

WINEMETAL_API void MTLCounterSampleBuffer_resolveCounterRange(
    obj_handle_t sample_buffer, uint32_t start, uint32_t len, void *data_out, uint64_t data_length
);

struct WMTSampleBufferAttachmentInfo {
  obj_handle_t sample_buffer;
  uint64_t start_of_encoder_sample_index;
  uint64_t end_of_encoder_sample_index;
};

WINEMETAL_API obj_handle_t MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(
    obj_handle_t cmdbuf, struct WMTSampleBufferAttachmentInfo *sample_buffer_attachments,
    uint64_t num_sample_buffer_attachments
);

enum WMTCommandBufferProperty : uint32_t {
  WMTCommandBufferPropertyKernelStartTime,
  WMTCommandBufferPropertyKernelEndTime,
  WMTCommandBufferPropertyGPUStartTime,
  WMTCommandBufferPropertyGPUEndTime,
};

WINEMETAL_API uint64_t MTLCommandBuffer_property(obj_handle_t cmdbuf, enum WMTCommandBufferProperty prop);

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

WINEMETAL_API obj_handle_t MTLDevice_newTileRenderPipelineState(
    obj_handle_t device, const struct WMTTileRenderPipelineInfo *info, obj_handle_t *err_out
);

WINEMETAL_API obj_handle_t
MTLDevice_newResidencySet(obj_handle_t device, uint64_t init_capacity, obj_handle_t *err_out);

WINEMETAL_API void
MTLResidencySet_addAllocations(obj_handle_t residency_set, const obj_handle_t *allocations, uint64_t count);

WINEMETAL_API void
MTLResidencySet_removeAllocations(obj_handle_t residency_set, const obj_handle_t *allocations, uint64_t count);

WINEMETAL_API void MTLResidencySet_removeAllAllocations(obj_handle_t residency_set);

WINEMETAL_API void MTLResidencySet_commit(obj_handle_t residency_set);
// makes the set's allocations resident now: macOS unwires GPU memory a while after the GPU goes idle, and the next
// submission then waits for it to be wired again (mullion_heartbeat.hpp)
WINEMETAL_API void MTLResidencySet_requestResidency(obj_handle_t residency_set);

WINEMETAL_API void MTLCommandQueue_addResidencySet(obj_handle_t queue, obj_handle_t residency_set);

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

WINEMETAL_API obj_handle_t MTLDevice_newHeap(obj_handle_t device, const struct WMTHeapInfo *info);

struct WMTSizeAndAlign {
  // 32-bit is sufficient
  uint32_t size;
  uint32_t align;
};

WINEMETAL_API struct WMTSizeAndAlign
MTLDevice_heapBufferSizeAndAlign(obj_handle_t device, uint64_t length, enum WMTResourceOptions options);

WINEMETAL_API struct WMTSizeAndAlign
MTLDevice_heapTextureSizeAndAlign(obj_handle_t device, struct WMTTextureInfo *info);

WINEMETAL_API obj_handle_t MTLHeap_newBuffer(obj_handle_t heap, struct WMTBufferInfo *info, uint64_t offset);

WINEMETAL_API obj_handle_t MTLHeap_newTexture(obj_handle_t heap, struct WMTTextureInfo *info, uint64_t offset);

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

WINEMETAL_API obj_handle_t MTLDevice_newIndirectCommandBuffer(
    obj_handle_t device, struct WMTIndirectCommandBufferInfo *info, uint64_t max_count, enum WMTResourceOptions options
);

WINEMETAL_API obj_handle_t
MTLDevice_newLibraryWithSource(obj_handle_t device, const char *source, uint64_t length, obj_handle_t *err_out);

WINEMETAL_API void MTLTexture_getBytes(
    obj_handle_t texture, struct WMTOrigin origin, struct WMTSize size, uint64_t level, uint64_t slice,
    struct WMTMemoryPointer data, uint64_t bytes_per_row, uint64_t bytes_per_image
);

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
  uint8_t padding[4];
};

STATIC_ASSERT(sizeof(WMTAccelerationStructureGeometry) == 72);

struct WMTAccelerationStructureInfo {
  struct WMTMemoryPointer geometries; // WMTAccelerationStructureGeometry, of a primitive structure
  uint32_t geometry_count;
  uint32_t max_instance_count;
  obj_handle_t instance_buffer; // MTLIndirectAccelerationStructureInstanceDescriptor, of an instance structure
  uint64_t instance_offset;
  obj_handle_t instance_count_buffer; // a uint32
  uint64_t instance_count_offset;
  uint32_t usage; // WMTAccelerationStructureUsage
  bool instances;
  uint8_t padding[3];
  // out, of MTLDevice_accelerationStructureSizes
  uint64_t size;
  uint64_t build_scratch_size;
  uint64_t refit_scratch_size;
};

STATIC_ASSERT(sizeof(WMTAccelerationStructureInfo) == 80);

WINEMETAL_API void MTLDevice_accelerationStructureSizes(obj_handle_t device, struct WMTAccelerationStructureInfo *info);

WINEMETAL_API obj_handle_t
MTLDevice_newAccelerationStructure(obj_handle_t device, uint64_t size, uint64_t *gpu_resource_id);

WINEMETAL_API obj_handle_t MTLCommandBuffer_accelerationStructureCommandEncoder(obj_handle_t cmdbuf);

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

WINEMETAL_API void
MTLAccelerationStructureCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *cmd_head);

/* a compute pipeline whose kernel calls linked visible functions through a table, up to a call depth */
struct WMTLinkedComputePipelineInfo {
  obj_handle_t compute_function;
  struct WMTMemoryPointer functions; // obj_handle_t of MTLFunction
  uint32_t function_count;
  uint32_t max_call_stack_depth;
};

WINEMETAL_API obj_handle_t MTLDevice_newLinkedComputePipelineState(
    obj_handle_t device, const struct WMTLinkedComputePipelineInfo *info, obj_handle_t *err_out
);

/* a visible function table of the pipeline with `functions` in its slots; a slot of 0 stays empty */
WINEMETAL_API obj_handle_t MTLComputePipelineState_newVisibleFunctionTable(
    obj_handle_t pso, const obj_handle_t *functions, uint64_t function_count
);

// Metal, Sampling GPU data into counter sample buffers: two bounds per stage, vertex then fragment for render
enum { WMTTimestampSamplesPerStage = 2, WMTRenderTimestampSamples = 2 * WMTTimestampSamplesPerStage };
enum WMTSampledEncoder {
  WMTSampledCompute, WMTSampledAccelerationStructure, WMTSampledRender, WMTSampledConcurrentCompute
};
// appended calls keep the preceding bridge ABI indices
enum { WMTUnixSampledEncoder = 167, WMTUnixDiagWrite, WMTUnixDispatchDataBytes, WMTUnixComputeMaxThreadsPerThreadgroup,
       WMTUnixDeviceSupports32BitFloatFiltering, WMTUnixDeviceMaxArgumentBufferSamplerCount,
       WMTUnixDeviceSupports32BitMSAA, WMTUnixPresentStatisticsNew, WMTUnixDrawableCountPresent,
       WMTUnixPresentStatisticsGet, WMTUnixGPUStatistics, WMTUnixCommandBufferPushDebugGroup,
       WMTUnixCommandBufferPopDebugGroup, WMTUnixFlightWrite, WMTUnixMetal4NewBuffer, WMTUnixMetal4Encoder,
       WMTUnixMetal4Commands, WMTUnixMetal4EndEncoder, WMTUnixMetal4Commit, WMTUnixMetal4Feedback, WMTUnixMetal4Wait,
       WMTUnixMetal4CounterHeap, WMTUnixMetal4Frequency, WMTUnixMetal4Present, WMTUnixMetal4WaitEvent,
       WMTUnixDeviceSupportsShaderBarycentrics, WMTUnixTraceWrite, WMTUnixMetal4OrderAliases, WMTUnixMetal4WaitGPU,
       WMTUnixBootstrapKeep, WMTUnixDeviceSupportsSamplerReduction,
       WMTUnixCommandBufferWaitSignal, WMTUnixDeviceNewSpatialScaler4, WMTUnixMetal4SpatialScale,
       WMTUnixDeviceNewTemporalScaler4, WMTUnixMetal4TemporalScale, WMTUnixDeviceNewDenoisedScaler,
       WMTUnixCommandBufferDenoisedScale, WMTUnixDeviceSupportsFXDenoisedScaler,
       WMTUnixComputeStaticThreadgroupMemory, WMTUnixDeviceMaxThreadgroupMemory,
       WMTUnixDeviceMaxThreadsPerThreadgroup, WMTUnixDeviceReport, WMTUnixTextureSparseTailHolds,
       WMTUnixDeviceSparseResidencyInTiles, WMTUnixDeviceNewSpecializedRenderPipeline, WMTUnixBinaryArchiveAdd,
       WMTUnixRemoveOtherVersions, WMTUnixGetMemoryState, WMTUnixResidencySetRequestResidency,
       WMTUnixDeviceTemporalScalerSupport, WMTUnixDeviceNewFrameInterpolator, WMTUnixCommandBufferFrameInterpolate,
       WMTUnixMetalViewIsOccluded, WMTUnixMetalViewWaitVisible,
       WMTUnixSetThreadQoS, WMTUnixMetal4EncodeRenderPass, WMTUnixCallCount };
WINEMETAL_API obj_handle_t MTLCommandBuffer_sampledCommandEncoder(obj_handle_t cmdbuf, enum WMTSampledEncoder type,
                                                                  const struct WMTSampleBufferAttachmentInfo *samples,
                                                                  const struct WMTRenderPassInfo *render_info);
WINEMETAL_API uint32_t WMTDiagWrite(const char *directory, const char *lines, uint64_t length);
// MULLION_TRACE_<CATEGORY> (docs/tracing.md): appends lines to the process's trace log, mullion.log in `directory` (a
// macOS path, the one the first call names); the first call keeps the last process's log as mullion.prev.log and starts
// the log with a header. each call also says what the categories turn on in the bridge: command buffers that report
// their encoders' status (MULLION_TRACE_GPU=heavy) and the memory sampler. false when the log cannot be written
WINEMETAL_API bool WMTTraceWrite(const char *directory, const char *lines, uint64_t length, bool encoder_errors,
                                 bool memory_samples);
// MULLION_DIAG=profile: each bridge call's count and time in QueryPerformanceCounter ticks, by code, since the last
// totals were taken; the bridge times calls once WMTDiagTimeCalls was called
struct WMTDiagCall {
  uint64_t count, ticks;
  const char *name;
};
WINEMETAL_API void WMTDiagTimeCalls(void);
WINEMETAL_API void WMTDiagCallTotals(struct WMTDiagCall calls[WMTUnixCallCount]);
WINEMETAL_API int64_t WMTDiagSemaphoreCount(void *semaphore);
// the statistics the device's driver keeps in its IORegistry entry (PerformanceStatistics), as tab-separated
// name=value pairs: their length, written to buffer when it holds them
WINEMETAL_API uint64_t WMTGPUStatistics(obj_handle_t device, char *buffer, uint64_t size);
// what the bridge answers of the device (as the family of MULLION_GPU_FAMILY, when one is set), `name=value` lines.
// their length, written to buffer when it holds them
WINEMETAL_API uint64_t WMTDeviceReport(obj_handle_t device, char *buffer, uint64_t size);
WINEMETAL_API void MTLCommandBuffer_pushDebugGroup(obj_handle_t cmdbuf, obj_handle_t name);
WINEMETAL_API void MTLCommandBuffer_popDebugGroup(obj_handle_t cmdbuf);
WINEMETAL_API uint64_t DispatchData_getBytes(obj_handle_t data, void *buffer, uint64_t size);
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
// (frames count from 1) and when it was, when counting began, and the time the statistics were read
struct WMTPresentStatistics {
  uint64_t shown;
  double shown_time, since, now;
};
WINEMETAL_API obj_handle_t WMTPresentStatistics_new(void);
// frame `number` counts once it is on screen: a drawable's once Metal shows it, a null drawable's now
WINEMETAL_API void MetalDrawable_countPresent(obj_handle_t drawable, obj_handle_t statistics, uint64_t number);
WINEMETAL_API void WMTPresentStatistics_get(obj_handle_t statistics, struct WMTPresentStatistics *out);

enum WMTMetal4Stream : uint32_t { WMTMetal4Render, WMTMetal4Compute, WMTMetal4Blit, WMTMetal4AccelerationStructure };
struct WMTMetal4BindingCounts {
  uint32_t buffers, textures, samplers;
};
struct WMTMetal4Feedback {
  uint32_t status, render_passes, compute_passes;
  uint32_t padding;
  obj_handle_t error;
  uint64_t gpu_start, gpu_end;
};
WINEMETAL_API obj_handle_t MTL4CommandBuffer_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value, obj_handle_t residency,
    struct WMTMetal4BindingCounts bindings
);
// a compute-class `samples` that starts where the previous pass's end was sampled gets that sample as its start
WINEMETAL_API obj_handle_t MTL4CommandBuffer_encoder(
    obj_handle_t buffer, enum WMTMetal4Stream kind, const struct WMTRenderPassInfo *render,
    struct WMTSampleBufferAttachmentInfo *samples
);
WINEMETAL_API void
MTL4CommandEncoder_encodeCommands(obj_handle_t encoder, enum WMTMetal4Stream kind, const struct wmtcmd_base *head);
WINEMETAL_API void MTL4CommandEncoder_endEncoding(obj_handle_t encoder, bool segment);
WINEMETAL_API void MTL4CommandBuffer_commit(obj_handle_t buffer);
WINEMETAL_API struct WMTMetal4Feedback MTL4CommandBuffer_feedback(obj_handle_t buffer);
WINEMETAL_API void MTL4CommandBuffer_waitUntilCompleted(obj_handle_t buffer);
// the GPU is done with the buffer's work, or the buffer failed: what it wrote is there. its feedback (status(), the
// error, its GPU times) may come later, which waitUntilCompleted waits for too
WINEMETAL_API void MTL4CommandBuffer_waitForGPU(obj_handle_t buffer);
WINEMETAL_API obj_handle_t MTL4CounterHeap_new(obj_handle_t device, uint64_t count);
WINEMETAL_API uint64_t MTLDevice_queryTimestampFrequency(obj_handle_t device);
WINEMETAL_API void MTL4CommandBuffer_present(obj_handle_t buffer, obj_handle_t drawable, double after);

WINEMETAL_API void MTL4CommandBuffer_waitForEvent(obj_handle_t buffer, obj_handle_t event, uint64_t value);
// the buffer's next encoder begins with a barrier, against all the queue's work before it, that makes memory reached
// through aliased addresses consistent: a reserved buffer's tiles and a placed resource over the same heap memory.
// `inside`: when the next is a compute encoder's and the open one holds all the queue's work since the last such
// barrier, a barrier of the same visibility inside the open one, against its own work, instead
WINEMETAL_API void MTL4CommandBuffer_orderAliases(obj_handle_t buffer, bool inside);
WINEMETAL_API void MTL4CommandBuffer_encodeRenderPass(
    obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,
    const struct wmtcmd_render_fence_op *waits, const struct wmtcmd_base *const *cmds, uint64_t cmd_count,
    obj_handle_t sparse_mappings, uint32_t sparse_index, obj_handle_t update_fence
);

#endif