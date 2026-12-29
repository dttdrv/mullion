#pragma once
#include "mullion_format.hpp"
#include <algorithm>
#include <d3d11.h>

namespace mullion {

// D3D9 asks before a D3D11 device exists. the adapter and the device apply the same feature-level limits.
struct D3D11FormatQueries {
  WMT::Device device;
  D3D_FEATURE_LEVEL level;
  const FormatCapabilities &capabilities;

  HRESULT CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) const {
    if (pFormatSupport)
      *pFormatSupport = 0;

    uint32_t support1, support2;
    auto hr = MTLQueryDXGIFormatSupport(device, Format, capabilities, support1, support2);
    // format queries describe the requested feature level (D3D11.3 19.1.4), not everything Metal can do. the caps
    // below are Microsoft Learn's per-level format tables: no format at 9_1 or 9_3 allows a typed buffer or
    // comparison sampling, no gather4 at 10_0 or below and no gather4_c at 10_1 or below, and below 10_0 only
    // the listed formats allow vertex buffers, index buffers, blending and display scan-out. 9_2 has no published
    // table and takes 9_1's lists (support is monotone across the published tables, so they promise no more).
    if (level < D3D_FEATURE_LEVEL_10_0) {
      support1 &= ~(D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON);
      if (Format == DXGI_FORMAT_R16G16B16A16_FLOAT || Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
          Format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM)
        support1 &= ~D3D11_FORMAT_SUPPORT_DISPLAY;
      // 9_3's lists are 9_1's and a few more formats
      bool level93 = level >= D3D_FEATURE_LEVEL_9_3;
      auto in = [&](std::initializer_list<DXGI_FORMAT> formats) {
        return std::ranges::find(formats, Format) != formats.end();
      };
      if (Format != DXGI_FORMAT_R16_UINT && !(level93 && Format == DXGI_FORMAT_R32_UINT))
        support1 &= ~D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER;
      if (!in({DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16_SINT,
               DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT,
               DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8G8B8A8_UINT,
               DXGI_FORMAT_R8G8B8A8_UNORM}) &&
          !(level93 && in({DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT})))
        support1 &= ~D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
      if (!in({DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
               DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
               DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, DXGI_FORMAT_R32G32B32_FLOAT,
               DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8_UNORM,
               DXGI_FORMAT_R8_UNORM}) &&
          !(level93 && Format == DXGI_FORMAT_R16G16B16A16_FLOAT))
        support1 &= ~D3D11_FORMAT_SUPPORT_BLENDABLE;
    } else if (level == D3D_FEATURE_LEVEL_10_0) {
      if (Format == DXGI_FORMAT_R16G16B16A16_SNORM || Format == DXGI_FORMAT_R16G16_SNORM ||
          Format == DXGI_FORMAT_R16_SNORM || Format == DXGI_FORMAT_R8G8B8A8_SNORM ||
          Format == DXGI_FORMAT_R8G8_SNORM || Format == DXGI_FORMAT_R8_SNORM)
        support1 &= ~D3D11_FORMAT_SUPPORT_BLENDABLE;
    }
    if (level < D3D_FEATURE_LEVEL_10_1) {
      support1 &= ~(D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON);
    } else if (level == D3D_FEATURE_LEVEL_10_1) {
      support1 &= ~D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON;
      switch (Format) {
      case DXGI_FORMAT_AYUV:
      case DXGI_FORMAT_NV11:
      case DXGI_FORMAT_NV12:
      case DXGI_FORMAT_P010:
      case DXGI_FORMAT_P016:
      case DXGI_FORMAT_R16_FLOAT:
      case DXGI_FORMAT_R16_SNORM:
      case DXGI_FORMAT_R16_UNORM:
      case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
      case DXGI_FORMAT_R32_FLOAT:
      case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      case DXGI_FORMAT_R8_SNORM:
      case DXGI_FORMAT_R8_UNORM:
      case DXGI_FORMAT_Y210:
      case DXGI_FORMAT_Y216:
      case DXGI_FORMAT_Y410:
      case DXGI_FORMAT_Y416:
      case DXGI_FORMAT_YUY2:
        break;
      default:
        support1 &= ~D3D11_FORMAT_SUPPORT_SHADER_GATHER;
      }
    }
    if (pFormatSupport && SUCCEEDED(hr))
      *pFormatSupport = support1;
    return hr;
  }

  HRESULT CheckMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount, UINT Flags, UINT *pNumQualityLevels) const {
    if (!pNumQualityLevels)
      return E_INVALIDARG;
    MTL_DXGI_FORMAT_DESC desc;
    auto hr = MTLQueryDXGIFormat(device, Format, desc);
    if (!desc.PlanarCount)
      return E_INVALIDARG;
    *pNumQualityLevels = 0;
    if (!SampleCount || SampleCount > D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT)
      return E_FAIL;
    // a positive answer says the format and count can be created (ID3D11Device::CheckMultisampleQualityLevels),
    // which is what CheckFormatSupport says of the format and Metal of the count; Metal has one quality. no tiled
    // resource is multisampled
    UINT support = 0;
    bool multisample = SUCCEEDED(CheckFormatSupport(Format, &support)) &&
                       (support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET);
    if (SUCCEEDED(hr) && !Flags && (SampleCount == 1 || multisample) &&
        HasSampleCount(device, desc, SampleCount, level >= D3D_FEATURE_LEVEL_11_0))
      *pNumQualityLevels = 1;
    return S_OK;
  }
};

} // namespace mullion
