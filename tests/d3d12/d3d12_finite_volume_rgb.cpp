// contract: d3d12.finiteVolumeRGB (mullion.conf) replaces NaN and either infinity with zero in each RGB channel
// of a compute shader's floating-point volume write. alpha is unchanged. without the option, RWTexture3D<float4>
// stores the values as supplied. argv[2] gives the expected mode independently of how the test enabled it.
#include "d3d12_test.hpp"
#include <cmath>
#include <limits>

static const char hlsl[] = R"hlsl(
StructuredBuffer<float4> inputs : register(t0);
RWTexture3D<float4> volume : register(u0);
[numthreads(1, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
  volume[id] = inputs[id.z];
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const bool enabled = argc > 2 && !strcmp(argv[2], "1");
  auto cs = compiler.compile(hlsl, "cs", "cs");
  if (!expect(!cs.empty(), "volume shader did not compile"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1};
  D3D12_ROOT_PARAMETER params[] = {{D3D12_ROOT_PARAMETER_TYPE_SRV}, {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}};
  params[1].DescriptorTable = {1, &range};
  auto root = root_signature(device.Get(), {UINT(std::size(params)), params});
  if (!expect(bool(root), "volume root signature"))
    return verdict();
  D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{root.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&pso)));

  // the same shader loads one texel per slice from the upload buffer in every mode
  constexpr float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
  const float texels[][4] = {
      {nan, -2.0f, 0.5f, inf}, {1.0f, inf, -3.0f, nan}, {-0.75f, 4.0f, -inf, -inf}, {inf, -inf, nan, 0.25f},
      {0.0f, std::numeric_limits<float>::max(), -1.0f, 1.0f}
  };
  constexpr UINT slices = std::size(texels);
  auto input = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(texels), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(bool(input), "volume input buffer"))
    return verdict();
  void *mapped;
  CHECK(input->Map(0, nullptr, &mapped));
  memcpy(mapped, texels, sizeof(texels));
  input->Unmap(0, nullptr);

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, 1, 1, slices, 1, DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ComPtr<ID3D12Resource> volume;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&volume)
  ));
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  ComPtr<ID3D12DescriptorHeap> views;
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav{desc.Format, D3D12_UAV_DIMENSION_TEXTURE3D};
  uav.Texture3D = {0, 0, slices};
  device->CreateUnorderedAccessView(volume.Get(), nullptr, &uav, views->GetCPUDescriptorHandleForHeapStart());
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 bytes;
  device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(bool(readback), "volume readback buffer"))
    return verdict();
  CHECK(forget(readback.Get()));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  list->SetDescriptorHeaps(1, views.GetAddressOf());
  list->SetComputeRootSignature(root.Get());
  list->SetComputeRootShaderResourceView(0, input->GetGPUVirtualAddress());
  list->SetComputeRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
  list->Dispatch(1, 1, slices);
  transition(list.Get(), volume.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION src{volume.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dst.PlacedFootprint = footprint;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  CHECK(readback->Map(0, nullptr, &mapped));
  const auto stride = footprint.Footprint.RowPitch * footprint.Footprint.Height;
  for (UINT z = 0; z < slices; z++) {
    float got[4];
    memcpy(got, static_cast<const BYTE *>(mapped) + footprint.Offset + stride * z, sizeof(got));
    for (UINT c = 0; c < 4; c++) {
      float value = texels[z][c];
      float want = enabled && c < 3 && !std::isfinite(value) ? 0.0f : value;
      expect(std::isnan(want) ? std::isnan(got[c]) : got[c] == want,
             "slice %u channel %c is %g, want %g", z, "RGBA"[c], got[c], want);
    }
  }
  readback->Unmap(0, nullptr);
  return verdict();
}
