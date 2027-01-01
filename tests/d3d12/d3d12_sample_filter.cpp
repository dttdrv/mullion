// contract: a linear minimum filter over a one-mip texture reads the weight of its texels (D3D11.3 7.18.11: minification
// selects the minimum filter) when the pipeline leaves out the custom border emulation and emulates the minimum and
// maximum filters. Metal 26 on Apple9 otherwise takes the magnification filter for the minified read
// (MULLION_AIRCONV_SKIP=minmax-border leaves out the converter's custom border branch that keeps it right).
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
cbuffer Args : register(b0) { float2 uv; float lod; float least_lod; float pad[7]; };
Texture2D<float4> tex : register(t0);
SamplerState s : register(s0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
uint2 ps(float4 pos : SV_Position) : SV_Target {
  uint status;
  float4 v = tex.SampleLevel(s, uv, max(lod, least_lod), int2(0, 0), status);
  return uint2(round(v.x * 255), CheckAccessFullyMapped(status) ? 1 : 0);
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1},
      sampler_range{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1};
  D3D12_ROOT_PARAMETER params[3]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable = {1, &range};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants = {0, 0, 12};
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[2].DescriptorTable = {1, &sampler_range};
  auto rs = root_signature(device.Get(), {3, params});
  if (!expect(rs != nullptr, "root signature"))
    return verdict();

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2, 2, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                                   {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
  ComPtr<ID3D12Resource> texture, target, readback;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&texture)));
  const UINT side = 4;
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R32G32_UINT,
                                  {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
  UINT64 readback_size = 0;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &readback_size);
  readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, readback_size, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(readback != nullptr, "readback buffer"))
    return verdict();

  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> srvs, samplers, rtvs, minimum_heap;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&srvs)));
  device->CreateShaderResourceView(texture.Get(), nullptr, srvs->GetCPUDescriptorHandleForHeapStart());
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&samplers)));
  D3D12_SAMPLER_DESC sampler{};
  sampler.Filter = D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.MaxLOD = D3D12_FLOAT32_MAX;
  device->CreateSampler(&sampler, samplers->GetCPUDescriptorHandleForHeapStart());
  // a reducing sampler before the pipeline makes the device emulate minimum and maximum filters in its shaders
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&minimum_heap)));
  D3D12_SAMPLER_DESC minimum = sampler;
  minimum.Filter = D3D12_FILTER_MINIMUM_MIN_LINEAR_MAG_MIP_POINT;
  minimum.MaxAnisotropy = 1;
  device->CreateSampler(&minimum, minimum_heap->GetCPUDescriptorHandleForHeapStart());
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = rs.Get();
  desc.VS = bytecode(vs);
  desc.PS = bytecode(ps);
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32G32_UINT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pipeline;
  step("create the pipeline");
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  constexpr UINT pitch = 256;
  {
    auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 4 * pitch, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *mapped;
    CHECK(upload->Map(0, nullptr, &mapped));
    memset(mapped, 0, 4 * pitch);
    char *rows = static_cast<char *>(mapped);
    for (UINT y = 0; y < 2; y++)
      for (UINT x = 0; x < 2; x++)
        rows[y * pitch + x * 4] = ((x + y) & 1) ? 96 : 0;
    upload->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 2, 2, 1, pitch}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!expect(submit(device.Get(), queue.Get(), list.Get()) == S_OK, "texture initialization"))
      return verdict();
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
  }

  step("draw the minified read");
  ID3D12DescriptorHeap *heaps[] = {srvs.Get(), samplers.Get()};
  list->SetDescriptorHeaps(2, heaps);
  list->SetGraphicsRootSignature(rs.Get());
  struct {
    float uv[2], lod, least_lod;
    float pad[7];
  } args{{0.5f, 0.5f}, 2.0f, 0.0f};
  list->SetGraphicsRoot32BitConstants(1, 12, &args, 0);
  list->SetGraphicsRootDescriptorTable(0, srvs->GetGPUDescriptorHandleForHeapStart());
  list->SetGraphicsRootDescriptorTable(2, samplers->GetGPUDescriptorHandleForHeapStart());
  const D3D12_VIEWPORT viewport{0, 0, (float)side, (float)side, 0, 1};
  const D3D12_RECT scissor{0, 0, (LONG)side, (LONG)side};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  const float zero[4] = {};
  list->ClearRenderTargetView(rtv, zero, 0, nullptr);
  list->SetPipelineState(pipeline.Get());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
      src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  dst.PlacedFootprint = footprint;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  if (!expect(submit(device.Get(), queue.Get(), list.Get()) == S_OK, "draw"))
    return verdict();
  void *bytes;
  CHECK(readback->Map(0, nullptr, &bytes));
  for (UINT y = 0; y < side; y++)
    for (UINT x = 0; x < side; x++) {
      const UINT *pixel =
          reinterpret_cast<const UINT *>(static_cast<const char *>(bytes) + y * footprint.Footprint.RowPitch) +
          x * 2;
      expect(pixel[0] == 48 && pixel[1] == 1, "pixel %u,%u: %u, %u, want 48, 1", x, y, pixel[0], pixel[1]);
    }
  readback->Unmap(0, nullptr);
  return verdict();
}
