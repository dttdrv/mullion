// contract: GetCustomHeapProperties gives each heap type's CPU pages and memory pool for the architecture the device
// reports, by the tables of D3D12 GPU Upload Heaps (GetCustomHeapProperties, "When D3D12_FEATURE_DATA_ARCHITECTURE::
// UMA is FALSE" and the two UMA ones), and a custom heap of what it gives can be created ("Create a resource with
// D3D12_HEAP_TYPE_CUSTOM, then get CPUPageProperty and MemoryPoolPreference from GetCustomHeapProperties"). write-
// combined L1 is valid where GPU upload heaps are supported (Validations: "do not allow COMBINE with L1 ... unless
// current device supports GPU upload heaps"); other CPU pages in L1 never are ("cannot even be accessed by the CPU",
// Microsoft Learn, D3D12_MEMORY_POOL_L1), nor L1 on a UMA adapter ("When the adapter is UMA, this pool is not
// available"). such a custom heap is "equivalent to GPU upload heaps", which "do not support shared heap flags"
// (Restrictions). run as the device is and with MULLION_D3D12_UMA=0, which must report memory of the GPU's own
// https://microsoft.github.io/DirectX-Specs/d3d/D3D12GPUUploadHeaps.html
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_memory_pool
#include "d3d12_test.hpp"

// absent from the toolchain's d3d12.h (DirectX-Headers/include/directx/d3d12.idl)
constexpr auto D3D12_HEAP_TYPE_GPU_UPLOAD = D3D12_HEAP_TYPE(5);

int
main() {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture, sizeof(architecture)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS16 options16{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options16, sizeof(options16)));
  const bool uma = architecture.UMA, coherent = uma && architecture.CacheCoherentUMA;
  printf("UMA %d, cache coherent %d, GPU upload heaps %d\n", uma, coherent, options16.GPUUploadHeapSupported);
  char numa[2] = {};
  if (GetEnvironmentVariableA("MULLION_D3D12_UMA", numa, sizeof(numa)) == 1 && numa[0] == '0')
    expect(!uma, "MULLION_D3D12_UMA=0 and the device reports UMA");

  const auto own = uma ? D3D12_MEMORY_POOL_L0 : D3D12_MEMORY_POOL_L1;
  const auto upload = coherent ? D3D12_CPU_PAGE_PROPERTY_WRITE_BACK : D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
  const struct {
    D3D12_HEAP_TYPE type;
    D3D12_CPU_PAGE_PROPERTY pages;
    D3D12_MEMORY_POOL pool;
  } table[] = {
      {D3D12_HEAP_TYPE_UPLOAD, upload, D3D12_MEMORY_POOL_L0},
      {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, own},
      {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0},
      {D3D12_HEAP_TYPE_GPU_UPLOAD, upload, own},
  };
  const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
  for (auto &row : table) {
    step("custom heap properties of type %d", row.type);
    D3D12_HEAP_PROPERTIES custom;
    device->GetCustomHeapProperties(&custom, 0, row.type);
    expect(
        custom.Type == D3D12_HEAP_TYPE_CUSTOM && custom.CPUPageProperty == row.pages &&
            custom.MemoryPoolPreference == row.pool,
        "type %d, CPU pages %d, pool %d; the table has %d and %d", custom.Type, custom.CPUPageProperty,
        custom.MemoryPoolPreference, row.pages, row.pool
    );
    if (row.type == D3D12_HEAP_TYPE_GPU_UPLOAD && !options16.GPUUploadHeapSupported)
      continue;
    step("a buffer in a custom heap of type %d's properties", row.type);
    ComPtr<ID3D12Resource> resource;
    HRESULT hr = device->CreateCommittedResource(
        &custom, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource)
    );
    if (!expect(SUCCEEDED(hr), "CreateCommittedResource: %#lx", hr) ||
        custom.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE)
      continue;
    // the CPU's writes are what it reads back through the same mapping
    UINT *data = nullptr;
    if (!expect(SUCCEEDED(resource->Map(0, nullptr, reinterpret_cast<void **>(&data))), "Map failed"))
      continue;
    for (UINT i = 0; i < buffer.Width / sizeof(UINT); i++)
      data[i] = i * 2654435761u;
    bool same = true;
    for (UINT i = 0; i < buffer.Width / sizeof(UINT); i++)
      same &= data[i] == i * 2654435761u;
    expect(same, "the mapping does not read back what was written");
    resource->Unmap(0, nullptr);
  }

  for (auto pages :
       {D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE,
        D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_CPU_PAGE_PROPERTY(D3D12_CPU_PAGE_PROPERTY_WRITE_BACK + 1)}) {
    step("a custom heap of CPU pages %d in L1", pages);
    const D3D12_HEAP_PROPERTIES custom{D3D12_HEAP_TYPE_CUSTOM, pages, D3D12_MEMORY_POOL_L1};
    const bool valid = !uma && (pages == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE ||
                                (pages == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE && options16.GPUUploadHeapSupported));
    ComPtr<ID3D12Resource> resource;
    HRESULT hr = device->CreateCommittedResource(
        &custom, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource)
    );
    expect(valid ? SUCCEEDED(hr) : hr == E_INVALIDARG, "CreateCommittedResource: %#lx, valid %d", hr, valid);
  }

  // a custom heap of write-combined L1 pages is a GPU upload heap, which takes no shared heap flag (Restrictions).
  // on a UMA adapter the custom form is an upload heap's, which the GPU upload heaps spec does not restrict
  D3D12_HEAP_PROPERTIES typed{D3D12_HEAP_TYPE_GPU_UPLOAD}, custom{D3D12_HEAP_TYPE_CUSTOM};
  device->GetCustomHeapProperties(&custom, 0, D3D12_HEAP_TYPE_GPU_UPLOAD);
  std::vector<D3D12_HEAP_PROPERTIES *> uploads{&typed};
  if (!uma)
    uploads.push_back(&custom);
  for (auto *heap : uploads) {
    step("a GPU upload heap of type %d with the shared heap flag", heap->Type);
    ComPtr<ID3D12Resource> resource;
    HRESULT hr = device->CreateCommittedResource(
        heap, D3D12_HEAP_FLAG_SHARED, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource)
    );
    expect(hr == E_INVALIDARG, "CreateCommittedResource: %#lx", hr);
  }
  return verdict();
}
