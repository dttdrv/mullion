// contract: unsupported formats return E_FAIL and zero bits ("returns E_FAIL if the described format does not
// exist", Microsoft Learn, ID3D11Device::CheckFormatSupport, Return value). unsupported sample combinations have
// zero quality levels ("Hardware can report 0 quality levels for a given format + sample count", D3D11.3 19.2.3).
// Wine d3d11.c:test_check_multisample_quality_levels records
// E_FAIL for 0 or more than D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT, and leaves the output alone for an invalid format.
// Direct3D 10 is reached through D3D10CreateDevice1 as Wine's d3d10core witness reaches it, with the same results.
// a positive quality count promises texture storage: "the format and sample count combination is supported for
// the device" (Microsoft Learn, ID3D11Device::CheckMultisampleQualityLevels). NV12 uses even dimensions
// (DXGI_FORMAT, NV12). D3D11.3 19.1.4 requires shader loads for integer formats and depth/stencil for D16_UNORM;
// Microsoft Learn, format support for feature level 9.3, disallows display scan-out for the two wider formats.
// integer format rows disallow shader gather4 and mipmap auto-generation (Microsoft Learn, format support for
// Direct3D feature level 11.0 hardware, R8_UINT/R32_UINT and the other UINT/SINT rows).
// absent dimension caps must reject that storage: "2D texture resources supported." (Learn, D3D11_FORMAT_SUPPORT).
// the Direct3D 11.2 and 11.4 feature queries succeed on every device of a runtime that has them, each filling its
// struct ("will return a SUCCESS code when valid parameters are passed", Learn, D3D11_FEATURE_DATA_MARKER_SUPPORT and
// D3D11_FEATURE_DATA_D3D9_SIMPLE_INSTANCING_SUPPORT); the runtime sets FullNonPow2TextureSupported and
// DepthAsTextureWithLessEqualComparisonFilterSupported for level 10_0 and above (Learn, D3D11_FEATURE_DATA_D3D9_OPTIONS1),
// and full instancing is there from level 9_3 (same page, D3D9_SIMPLE_INSTANCING_SUPPORT remarks)
#include "d3d11_test.hpp"
#include <d3d11_4.h>
#include <d3d10_1.h>
#include "../depth_formats.hpp"

int
main() {
  const struct { DXGI_FORMAT format; const char *name; } formats[] = {DXGI_FORMATS};
  for (auto level : {D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_11_0}) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
                          &device, nullptr, &context));
    ComPtr<ID3D11Device2> device2;
    CHECK(device.As(&device2));
    for (auto [format, name] : formats) {
      step("D3D11 level %#x, format %#x: direct and feature queries", level, format);
      UINT bits = ~0u;
      HRESULT hr = device->CheckFormatSupport(format, &bits);
      expect((hr == S_OK && bits) || (hr == E_FAIL && !bits), "hr %08lx, support %#x", hr, bits);
      constexpr UINT extent = 4; // a complete BC block and even video dimensions
      if (!(bits & D3D11_FORMAT_SUPPORT_TEXTURE1D)) {
        D3D11_TEXTURE1D_DESC desc{extent, 1, 1, format, D3D11_USAGE_DEFAULT};
        ComPtr<ID3D11Texture1D> texture;
        expect(FAILED(device->CreateTexture1D(&desc, nullptr, &texture)) && !texture,
               "unsupported 1D format created storage");
      }
      for (bool cube : {false, true})
        if (!(bits & (cube ? D3D11_FORMAT_SUPPORT_TEXTURECUBE : D3D11_FORMAT_SUPPORT_TEXTURE2D))) {
          constexpr UINT cube_faces = 6; // D3D11.3 5.3.5
          D3D11_TEXTURE2D_DESC desc{extent, extent, 1, cube ? cube_faces : 1, format, {1, 0}, D3D11_USAGE_DEFAULT};
          desc.MiscFlags = cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
          ComPtr<ID3D11Texture2D> texture;
          expect(FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) && !texture,
                 "unsupported %s format created storage", cube ? "cube" : "2D");
        }
      if (!(bits & D3D11_FORMAT_SUPPORT_TEXTURE3D)) {
        D3D11_TEXTURE3D_DESC desc{extent, extent, extent, 1, format, D3D11_USAGE_DEFAULT};
        ComPtr<ID3D11Texture3D> texture;
        expect(FAILED(device->CreateTexture3D(&desc, nullptr, &texture)) && !texture,
               "unsupported 3D format created storage");
      }
      D3D11_FEATURE_DATA_FORMAT_SUPPORT query{format, ~0u};
      HRESULT feature_hr = device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT, &query, sizeof(query));
      expect(feature_hr == hr && query.OutFormatSupport == bits, "direct and feature queries differ");
      D3D11_FEATURE_DATA_FORMAT_SUPPORT2 query2{format, ~0u};
      feature_hr = device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &query2, sizeof(query2));
      expect(feature_hr == hr && (SUCCEEDED(hr) || !query2.OutFormatSupport2), "support2 hr %08lx, bits %#x",
             feature_hr, query2.OutFormatSupport2);
      if (level < D3D_FEATURE_LEVEL_10_0)
        expect(!(bits & (D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON)),
               "feature level 9 reports buffer or comparison sampling: %#x", bits);
      if (level < D3D_FEATURE_LEVEL_10_1)
        expect(!(bits & (D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON)),
               "gather below feature level 10.1: %#x", bits);
      std::string type = name;
      if ((type.ends_with("_UINT") || type.ends_with("_SINT")) && !type.starts_with("DXGI_FORMAT_D")) {
        expect(!(bits & (D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_MIP_AUTOGEN)),
               "integer format reports gather or automatic mips: %#x", bits);
        expect(!(bits & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE), "integer format reports shader sampling");
        if (level >= D3D_FEATURE_LEVEL_10_0)
          expect(hr == S_OK && (bits & D3D11_FORMAT_SUPPORT_SHADER_LOAD), "integer format has no shader loads");
      }
      if (format == DXGI_FORMAT_D16_UNORM)
        expect(hr == S_OK && (bits & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL),
               "required depth format has no depth/stencil support");
      if (format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R10G10B10A2_UNORM)
        expect(!!(bits & D3D11_FORMAT_SUPPORT_DISPLAY) == (level >= D3D_FEATURE_LEVEL_10_0),
               "display support disagrees with feature level: %#x", bits);
      if (format == DXGI_FORMAT_R8G8B8A8_UNORM)
        expect(bits & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE, "required normalized format has no shader sampling");
      for (UINT size : {0u, UINT(sizeof(query) - 1), UINT(sizeof(query) + 1)}) {
        auto before = query;
        expect(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT, &query, size) == E_INVALIDARG,
               "format support accepts size %u", size);
        expect(query.InFormat == before.InFormat && query.OutFormatSupport == before.OutFormatSupport,
               "rejected size %u changed format support", size);
        auto before2 = query2;
        expect(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &query2, size) == E_INVALIDARG,
               "format support2 accepts size %u", size);
        expect(query2.InFormat == before2.InFormat && query2.OutFormatSupport2 == before2.OutFormatSupport2,
               "rejected size %u changed format support2", size);
      }
    }
    for (UINT count = 0; count <= D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT + 1; count++) {
      for (auto format : {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_NV12}) {
        step("D3D11 level %#x, format %#x, samples %u", level, format, count);
        UINT quality = ~0u, with_flags = ~0u;
        HRESULT hr = device->CheckMultisampleQualityLevels(format, count, &quality);
        HRESULT want = !count || count > D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT ? E_FAIL : S_OK;
        expect(hr == want && (want == S_OK || !quality), "hr %08lx, quality %u", hr, quality);
        expect(device2->CheckMultisampleQualityLevels1(format, count, 0, &with_flags) == hr && with_flags == quality,
               "the two multisample queries differ");
        if (count > 1 && format != DXGI_FORMAT_R8G8B8A8_UNORM)
          expect(!quality, "unknown or compressed format grants multisampling");
        if (count == 1 && format == DXGI_FORMAT_R8G8B8A8_UNORM)
          expect(quality == 1, "one sample has %u quality levels", quality);
        if (count == 1 && format == DXGI_FORMAT_NV12 && quality) {
          D3D11_TEXTURE2D_DESC desc{2, 2, 1, 1, format, {count, 0}, D3D11_USAGE_DEFAULT};
          ComPtr<ID3D11Texture2D> texture;
          expect(device->CreateTexture2D(&desc, nullptr, &texture) == S_OK,
                 "single-sample quality promises storage that cannot be created");
        }
        if (count == 4 && format == DXGI_FORMAT_R8G8B8A8_UNORM && level >= D3D_FEATURE_LEVEL_10_1)
          expect(quality > 0, "required 4x MSAA has no quality levels");
        if (count > 1)
          expect(device2->CheckMultisampleQualityLevels1(format, count,
                     D3D11_CHECK_MULTISAMPLE_QUALITY_LEVELS_TILED_RESOURCE, &with_flags) == hr && !with_flags,
                 "a tiled multisampled texture has quality levels");
      }
    }
    for (auto format : {DXGI_FORMAT(DXGI_FORMAT_B4G4R4A4_UNORM + 1), DXGI_FORMAT(DXGI_FORMAT_V408 + 1),
                        DXGI_FORMAT_FORCE_UINT}) {
      step("D3D11 level %#x, invalid format %#x", level, format);
      UINT quality = ~0u, bits = ~0u;
      expect(device->CheckMultisampleQualityLevels(format, 2, &quality) == E_INVALIDARG && quality == ~0u,
             "invalid format changed quality levels: %u", quality);
      expect(device->CheckFormatSupport(format, &bits) == E_FAIL && !bits,
             "invalid format did not fail with zero bits");
    }
    expect(device->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 1, nullptr) == E_INVALIDARG,
           "null quality output accepted");

    step("D3D11 level %#x: Direct3D 11.2 and 11.4 feature queries", level);
    // every BOOL starts at a value no answer holds, so a query that writes nothing cannot pass
    constexpr BOOL unset = 0x5a5a5a5a;
    D3D11_FEATURE_DATA_D3D9_SIMPLE_INSTANCING_SUPPORT instancing{unset};
    D3D11_FEATURE_DATA_MARKER_SUPPORT marker{unset};
    D3D11_FEATURE_DATA_D3D9_OPTIONS1 options1{unset, unset, unset, unset};
    D3D11_FEATURE_DATA_D3D11_OPTIONS4 options4{unset};
    expect(device->CheckFeatureSupport(D3D11_FEATURE_D3D9_SIMPLE_INSTANCING_SUPPORT, &instancing, sizeof(instancing)) == S_OK &&
               instancing.SimpleInstancingSupported == TRUE,
           "simple instancing: %d", instancing.SimpleInstancingSupported);
    expect(device->CheckFeatureSupport(D3D11_FEATURE_MARKER_SUPPORT, &marker, sizeof(marker)) == S_OK &&
               (marker.Profile == TRUE || marker.Profile == FALSE),
           "marker support: %d", marker.Profile);
    expect(device->CheckFeatureSupport(D3D11_FEATURE_D3D9_OPTIONS1, &options1, sizeof(options1)) == S_OK &&
               options1.SimpleInstancingSupported == instancing.SimpleInstancingSupported &&
               (options1.TextureCubeFaceRenderTargetWithNonCubeDepthStencilSupported == TRUE ||
                options1.TextureCubeFaceRenderTargetWithNonCubeDepthStencilSupported == FALSE) &&
               (level < D3D_FEATURE_LEVEL_10_0 ||
                (options1.FullNonPow2TextureSupported == TRUE &&
                 options1.DepthAsTextureWithLessEqualComparisonFilterSupported == TRUE)),
           "Direct3D 9 options1: %d %d %d %d", options1.FullNonPow2TextureSupported,
           options1.DepthAsTextureWithLessEqualComparisonFilterSupported, options1.SimpleInstancingSupported,
           options1.TextureCubeFaceRenderTargetWithNonCubeDepthStencilSupported);
    expect(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS4, &options4, sizeof(options4)) == S_OK &&
               (options4.ExtendedNV12SharedTextureSupported == TRUE || options4.ExtendedNV12SharedTextureSupported == FALSE),
           "Direct3D 11.4 options4: %d", options4.ExtendedNV12SharedTextureSupported);
    expect(device->CheckFeatureSupport(D3D11_FEATURE_D3D9_OPTIONS1, &options1, sizeof(options1) - 1) == E_INVALIDARG,
           "a short Direct3D 9 options1 struct accepted");
  }
  HMODULE dll = LoadLibraryA("d3d10_1.dll");
  auto create = reinterpret_cast<decltype(&D3D10CreateDevice1)>((void *)GetProcAddress(dll, "D3D10CreateDevice1"));
  if (!expect(create != nullptr, "D3D10CreateDevice1 is unavailable"))
    return verdict();
  for (auto level : {D3D10_FEATURE_LEVEL_10_0, D3D10_FEATURE_LEVEL_10_1}) {
    ComPtr<ID3D10Device1> device;
    CHECK(create(nullptr, D3D10_DRIVER_TYPE_HARDWARE, nullptr, 0, level, D3D10_1_SDK_VERSION, &device));
    for (auto [format, name] : formats) {
      step("D3D10 level %#x, format %#x", level, format);
      UINT bits = ~0u;
      HRESULT hr = device->CheckFormatSupport(format, &bits);
      expect(hr == S_OK || (hr == E_FAIL && !bits), "hr %08lx, support %#x", hr, bits);
      constexpr UINT extent = 4;
      if (!(bits & D3D10_FORMAT_SUPPORT_TEXTURE1D)) {
        D3D10_TEXTURE1D_DESC desc{extent, 1, 1, format, D3D10_USAGE_DEFAULT};
        ComPtr<ID3D10Texture1D> texture;
        expect(FAILED(device->CreateTexture1D(&desc, nullptr, &texture)) && !texture,
               "unsupported 1D format created storage");
      }
      for (bool cube : {false, true})
        if (!(bits & (cube ? D3D10_FORMAT_SUPPORT_TEXTURECUBE : D3D10_FORMAT_SUPPORT_TEXTURE2D))) {
          constexpr UINT cube_faces = 6;
          D3D10_TEXTURE2D_DESC desc{extent, extent, 1, cube ? cube_faces : 1, format, {1, 0}, D3D10_USAGE_DEFAULT};
          desc.MiscFlags = cube ? D3D10_RESOURCE_MISC_TEXTURECUBE : 0;
          ComPtr<ID3D10Texture2D> texture;
          expect(FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) && !texture,
                 "unsupported %s format created storage", cube ? "cube" : "2D");
        }
      if (!(bits & D3D10_FORMAT_SUPPORT_TEXTURE3D)) {
        D3D10_TEXTURE3D_DESC desc{extent, extent, extent, 1, format, D3D10_USAGE_DEFAULT};
        ComPtr<ID3D10Texture3D> texture;
        expect(FAILED(device->CreateTexture3D(&desc, nullptr, &texture)) && !texture,
               "unsupported 3D format created storage");
      }
      std::string type = name;
      if ((type.ends_with("_UINT") || type.ends_with("_SINT")) && !type.starts_with("DXGI_FORMAT_D")) {
        expect(!(bits & (D3D10_FORMAT_SUPPORT_SHADER_GATHER | D3D10_FORMAT_SUPPORT_MIP_AUTOGEN)),
               "integer format reports gather or automatic mips: %#x", bits);
        expect(hr == S_OK && (bits & D3D10_FORMAT_SUPPORT_SHADER_LOAD), "integer format has no shader loads");
      }
      if (format == DXGI_FORMAT_D16_UNORM)
        expect(hr == S_OK && (bits & D3D10_FORMAT_SUPPORT_DEPTH_STENCIL),
               "required depth format has no depth/stencil support");
      if (level == D3D10_FEATURE_LEVEL_10_0)
        expect(!(bits & D3D10_FORMAT_SUPPORT_SHADER_GATHER), "gather on feature level 10.0: %#x", bits);
    }
    for (UINT count = 0; count <= D3D10_MAX_MULTISAMPLE_SAMPLE_COUNT + 1; count++) {
      for (auto format : {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_NV12}) {
        step("D3D10 level %#x, format %#x, samples %u", level, format, count);
        UINT quality = ~0u;
        HRESULT hr = device->CheckMultisampleQualityLevels(format, count, &quality);
        HRESULT want = !count || count > D3D10_MAX_MULTISAMPLE_SAMPLE_COUNT ? E_FAIL : S_OK;
        expect(hr == want && (want == S_OK || !quality), "hr %08lx, quality %u", hr, quality);
        if (count > 1 && format != DXGI_FORMAT_R8G8B8A8_UNORM)
          expect(!quality, "unknown or compressed format grants multisampling");
        if (count == 1 && format == DXGI_FORMAT_R8G8B8A8_UNORM)
          expect(quality == 1, "one sample has %u quality levels", quality);
        if (count == 1 && format == DXGI_FORMAT_NV12 && quality) {
          D3D10_TEXTURE2D_DESC desc{2, 2, 1, 1, format, {count, 0}, D3D10_USAGE_DEFAULT};
          ComPtr<ID3D10Texture2D> texture;
          expect(device->CreateTexture2D(&desc, nullptr, &texture) == S_OK,
                 "single-sample quality promises storage that cannot be created");
        }
        if (count == 4 && format == DXGI_FORMAT_R8G8B8A8_UNORM && level == D3D10_FEATURE_LEVEL_10_1)
          expect(quality > 0, "required 4x MSAA has no quality levels");
      }
    }
    step("D3D10 invalid format and output");
    UINT quality = ~0u;
    expect(device->CheckMultisampleQualityLevels(DXGI_FORMAT_FORCE_UINT, 2, &quality) == E_INVALIDARG && quality == ~0u,
           "invalid format changed quality levels: %u", quality);
    expect(device->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 1, nullptr) == E_INVALIDARG,
           "null quality output accepted");
  }
  FreeLibrary(dll);
  return verdict();
}
