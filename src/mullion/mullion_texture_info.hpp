#pragma once
#include "mullion_api.hpp"
// the Metal description of a texture, where Direct3D 11's and Direct3D 12's descriptions mean the same
#include "mullion_format.hpp"
#include "d3d12.h"
#include "d3d11_3.h"

namespace mullion {

class Texture;

// a 1D or 2D texture of `slices` slices: a 1D one is a 2D one, a texel high. its sample count is 0 where Metal has none
// for `samples`
MULLION_API void DescribePlanes(
    WMTTextureInfo &info, WMT::Device device, uint32_t width, uint32_t height, uint32_t slices, uint32_t samples
);
// where the samples of a texture Direct3D describes with `samples` lie, and whether Metal's are half as many
MULLION_API void DescribeSamples(Texture &texture, const DXGI_SAMPLE_DESC &samples);
MULLION_API void DescribeVolume(WMTTextureInfo &info, uint32_t width, uint32_t height, uint32_t depth);

// the second plane of a planar video format's texture, whose first `info` describes
MULLION_API WMTTextureInfo ChromaInfo(WMT::Device device, uint32_t format, WMTTextureInfo info);

// the format a texture of `format` with depth stencil views is made in
MULLION_API WMTPixelFormat DepthFormat(WMTPixelFormat format);
// a stencil view's format is not one Metal makes textures in: the texture is the depth stencil one it is a view of
MULLION_API WMTPixelFormat StoredFormat(WMTPixelFormat format);

// what unordered access to a texture of DXGI `format`, made in `pixel`, needs of Metal
MULLION_API WMTTextureUsage UnorderedAccessUsage(const FormatCapabilities &capabilities, uint32_t format, WMTPixelFormat pixel);

// the D3D11 bindings a D3D12 resource's flags allow, and the flags of a D3D12 resource with the D3D11 bindings
constexpr UINT
BindFlagsOf(D3D12_RESOURCE_FLAGS flags) {
  return (flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE ? 0 : D3D11_BIND_SHADER_RESOURCE) |
         (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET ? D3D11_BIND_RENDER_TARGET : 0) |
         (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL ? D3D11_BIND_DEPTH_STENCIL : 0) |
         (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS ? D3D11_BIND_UNORDERED_ACCESS : 0);
}

constexpr D3D12_RESOURCE_FLAGS
ResourceFlagsOf(UINT bind) {
  UINT flags = (bind & D3D11_BIND_RENDER_TARGET ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : 0) |
               (bind & D3D11_BIND_DEPTH_STENCIL ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : 0) |
               (bind & D3D11_BIND_UNORDERED_ACCESS ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : 0);
  // DENY_SHADER_RESOURCE "Must be used with ... D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL" (D3D12_RESOURCE_FLAGS)
  if ((bind & D3D11_BIND_DEPTH_STENCIL) && !(bind & D3D11_BIND_SHADER_RESOURCE))
    flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
  return D3D12_RESOURCE_FLAGS(flags);
}

} // namespace mullion
