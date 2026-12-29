#pragma once
// a view format of this build's own, for a front end that reads a texture's channels in another order than DXGI
// names (Direct3D 9's L8, A8L8, X8R8G8B8, R16F and the like, which DXVK reads through Vulkan's view swizzle): a DXGI
// format of 255 or less and a Metal view swizzle, in a value no DXGI format has. MTLQueryDXGIFormat answers it as the
// format with the swizzle in the pixel format's swizzle bits (winemetal.h WMTPixelFormatCustomSwizzle), and a view of
// that format is a view of a resource of the base format, or of a typeless one of its family
#include <stdint.h>

// a storage format outside DXGI, distinct from a swizzled read-only view
#define MULLION_FORMAT_B10G10R10A2_UNORM static_cast<DXGI_FORMAT>(MAKEFOURCC('B', 'G', '1', '0'))

#define MULLION_SWIZZLED_FORMAT_TAG 0x4D000000u
#define MULLION_SWIZZLED_FORMAT_MASK 0xFF000000u
// the base format's sRGB sibling (B8G8R8A8_UNORM_SRGB for B8G8R8A8_UNORM, BC1_UNORM_SRGB for BC1_UNORM...): a view that
// reads or writes a typed resource as sRGB, as DXVK's sRGB image views of D3D9's sRGB-capable formats do
#define MULLION_SWIZZLED_FORMAT_SRGB 0x00100000u

// a D3D11_SAMPLER_DESC.Filter bit of this build's own, which no D3D11 filter has: a cube texture sampled through the
// sampler is filtered within each face, clamped to the face's edge, as Direct3D 9's hardware did and DXVK samples
// D3D9's cubes (VK_EXT_non_seamless_cube_map, which MoltenVK gives with Metal's forceSeamsOnCubemapFiltering)
#define MULLION_FILTER_CUBE_SEAMS 0x40000000u

// the sources a view channel reads
enum MullionSwizzle : uint32_t {
  MullionSwizzleZero = 0,
  MullionSwizzleOne = 1,
  MullionSwizzleR = 2,
  MullionSwizzleG = 3,
  MullionSwizzleB = 4,
  MullionSwizzleA = 5,
};

// the twelve swizzle bits of winemetal.h's encoding (DECODE_FORMAT_COMPONENT_SWIZZLE): channel c reads
// (base_c + bits) % 6, base_c being the channel itself
static inline uint32_t
mullion_swizzle_bits(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
  const uint32_t sources[4] = {r, g, b, a};
  uint32_t bits = 0;
  for (uint32_t c = 0; c < 4; c++)
    bits |= ((sources[c] + 6 - (2 + c)) % 6) << (9 - 3 * c);
  return bits;
}

static inline uint32_t
mullion_swizzled_format(uint32_t base, uint32_t r, uint32_t g, uint32_t b, uint32_t a, int srgb) {
  const uint32_t bits = mullion_swizzle_bits(r, g, b, a);
  return bits || srgb ? (MULLION_SWIZZLED_FORMAT_TAG | (srgb ? MULLION_SWIZZLED_FORMAT_SRGB : 0) | (bits << 8) |
                         (base & 0xFF))
                      : base;
}

static inline int
mullion_is_swizzled_format(uint32_t format) {
  return (format & MULLION_SWIZZLED_FORMAT_MASK) == MULLION_SWIZZLED_FORMAT_TAG;
}

static inline uint32_t
mullion_swizzled_base(uint32_t format) {
  return mullion_is_swizzled_format(format) ? (format & 0xFF) : format;
}

static inline uint32_t
mullion_swizzled_bits(uint32_t format) {
  return mullion_is_swizzled_format(format) ? ((format >> 8) & 0xFFF) : 0;
}

// a render target stores its channels as they are, so its view changes none but the alpha a target without alpha blends
// with, which is 1 (mullion_blend.hpp SetRenderTargetBlend)
static inline int
mullion_swizzled_target(uint32_t format) {
  const uint32_t bits = mullion_swizzled_bits(format);
  return !bits || bits == mullion_swizzle_bits(MullionSwizzleR, MullionSwizzleG, MullionSwizzleB, MullionSwizzleOne);
}

static inline int
mullion_swizzled_srgb(uint32_t format) {
  return mullion_is_swizzled_format(format) && (format & MULLION_SWIZZLED_FORMAT_SRGB) != 0;
}
