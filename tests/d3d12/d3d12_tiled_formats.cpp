// contract: a tiled (reserved) texture's format is one with D3D12_FORMAT_SUPPORT2_TILED, "Format can be used with
// tiled resources" (https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_format_support2), so
// ID3D12Device::CreateReservedResource refuses a format CheckFeatureSupport does not report it for, and makes a 2D
// texture of one it does; a 3D one also needs D3D12_TILED_RESOURCES_TIER_3 and D3D12_FORMAT_SUPPORT1_TEXTURE3D
// (D3D12_TILED_RESOURCES_TIER). a reserved texture made has tiles of a shape GetResourceTiling gives, none of whose
// sides is 0 (D3D12_TILE_SHAPE), and takes a view.
// each format is made a reserved 512x512 2D texture, a 2D array of 6 and a 512x512x64 3D texture, once to be read
// (tiling, then a shader resource view) and once with D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS (tiling, then an
// unordered access view where the format has typed ones). the formats are those whose Metal storage format carries
// a swizzle of Mullion's (B8G8R8X8, B4G4R4A4, the depth planes), with the formats they share storage with beside them.
// with the flag the arguments can be refused for more than the format, so only "made, so tiled" is checked there.
// each case runs in a process of its own, so a case that never returns fails instead of stopping the test
#include "d3d12_test.hpp"

namespace {

const DXGI_FORMAT formats[] = {
    DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM,
    DXGI_FORMAT_D24_UNORM_S8_UINT,    DXGI_FORMAT_R24_UNORM_X8_TYPELESS,    DXGI_FORMAT_B8G8R8A8_UNORM,
    DXGI_FORMAT_B8G8R8X8_UNORM,       DXGI_FORMAT_B8G8R8X8_TYPELESS,        DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
    DXGI_FORMAT_B4G4R4A4_UNORM,
};
const char *kinds[] = {"2D", "2D array", "3D"};

// a typeless format's views name a format of its family
DXGI_FORMAT
view_format(DXGI_FORMAT format) {
  return format == DXGI_FORMAT_B8G8R8X8_TYPELESS ? DXGI_FORMAT_B8G8R8X8_UNORM : format;
}

int
child(int format_index, int kind, bool uav) {
  const DXGI_FORMAT format = formats[format_index];
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
  if (options.TiledResourcesTier == D3D12_TILED_RESOURCES_TIER_NOT_SUPPORTED) {
    printf("skipped: no tiled resources\n");
    return 77;
  }
  D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format}, view_support{view_format(format)};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))))
    support.Support1 = D3D12_FORMAT_SUPPORT1_NONE, support.Support2 = D3D12_FORMAT_SUPPORT2_NONE;
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &view_support, sizeof(view_support))))
    view_support.Support1 = D3D12_FORMAT_SUPPORT1_NONE;
  const bool tiled = support.Support2 & D3D12_FORMAT_SUPPORT2_TILED;

  step("a reserved %s texture of format %u%s (tiled %d)", kinds[kind], format, uav ? " for unordered access" : "",
       tiled);
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = kind == 2 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = 512;
  desc.Height = 512;
  desc.DepthOrArraySize = kind == 0 ? 1 : kind == 1 ? 6 : 64;
  desc.MipLevels = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  desc.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
  ComPtr<ID3D12Resource> texture;
  HRESULT hr = device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture));
  expect(SUCCEEDED(hr) == !!texture, "CreateReservedResource gave 0x%08lx and a texture %p", hr, texture.Get());
  if (!tiled)
    expect(FAILED(hr), "a texture made of a format with no D3D12_FORMAT_SUPPORT2_TILED");
  else if (!uav && (kind != 2 || (options.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_3 &&
                                  (support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE3D))))
    expect(SUCCEEDED(hr), "CreateReservedResource refused a tiled format: 0x%08lx", hr);
  if (FAILED(hr) || !texture)
    return verdict();

  step("GetResourceTiling of the reserved %s texture of format %u", kinds[kind], format);
  UINT total = 0, count = 1;
  D3D12_PACKED_MIP_INFO packed{};
  D3D12_TILE_SHAPE shape{};
  D3D12_SUBRESOURCE_TILING tiling{};
  device->GetResourceTiling(texture.Get(), &total, &packed, &shape, &count, 0, &tiling);
  expect(shape.WidthInTexels && shape.HeightInTexels && shape.DepthInTexels, "a tile shape of %ux%ux%u",
         shape.WidthInTexels, shape.HeightInTexels, shape.DepthInTexels);
  expect(total > 0, "%u tiles", total);

  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
  ComPtr<ID3D12DescriptorHeap> heap;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  const UINT array_size = kind == 1 ? 6 : 1;
  if (!uav) {
    step("a shader resource view of the reserved %s texture of format %u", kinds[kind], format);
    D3D12_SHADER_RESOURCE_VIEW_DESC view{view_format(format)};
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (kind == 0)
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, view.Texture2D.MipLevels = 1;
    else if (kind == 1)
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY, view.Texture2DArray.MipLevels = 1,
      view.Texture2DArray.ArraySize = array_size;
    else
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D, view.Texture3D.MipLevels = 1;
    device->CreateShaderResourceView(texture.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());
  } else if (view_support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) {
    step("an unordered access view of the reserved %s texture of format %u", kinds[kind], format);
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{view_format(format)};
    if (kind == 0)
      view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    else if (kind == 1)
      view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY, view.Texture2DArray.ArraySize = array_size;
    else
      view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D, view.Texture3D.WSize = UINT(-1);
    device->CreateUnorderedAccessView(texture.Get(), nullptr, &view, heap->GetCPUDescriptorHandleForHeapStart());
  }
  expect(device->GetDeviceRemovedReason() == S_OK, "the device was removed: 0x%08lx", device->GetDeviceRemovedReason());
  return verdict();
}

} // namespace

int
main(int argc, char **argv) {
  if (argc == 6 && !strcmp(argv[2], "child"))
    return child(atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
  char exe[MAX_PATH];
  GetModuleFileNameA(nullptr, exe, sizeof(exe));
  UINT skipped = 0, cases = 0;
  for (int f = 0; f < int(std::size(formats)); f++)
    for (int kind = 0; kind < 3; kind++)
      for (int uav = 0; uav < 2; uav++) {
        cases++;
        step("format %u, %s%s, in a process of its own", formats[f], kinds[kind], uav ? ", unordered access" : "");
        auto command = std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " child " +
                       std::to_string(f) + " " + std::to_string(kind) + " " + std::to_string(uav);
        STARTUPINFOA startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        CHECK(CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)
                  ? S_OK
                  : E_FAIL);
        // a case takes a device and a few objects: a minute is far beyond one that returns
        DWORD waited = WaitForSingleObject(process.hProcess, 60000), code = 1;
        if (waited != WAIT_OBJECT_0)
          TerminateProcess(process.hProcess, 1);
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        skipped += waited == WAIT_OBJECT_0 && code == 77;
        expect(waited == WAIT_OBJECT_0, "the case did not return in a minute");
        expect(waited != WAIT_OBJECT_0 || code == 0 || code == 77, "the case ended with 0x%08lx", code);
      }
  if (skipped == cases) {
    printf("skipped: no tiled resources\n");
    return 77;
  }
  return verdict();
}
