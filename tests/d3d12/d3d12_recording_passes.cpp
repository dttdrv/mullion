// contract: Reset puts a list "back to its initial state as if a new command list was just created" (Microsoft Learn,
// ID3D12GraphicsCommandList::Reset), so what an earlier recording drew ends no pass of this one.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-reset
// and Mullion's own: a UAV barrier between draws that use no UAV leaves them in one pass, as it orders "all UAV
// accesses" alone (D3D12_RESOURCE_UAV_BARRIER). a Metal pass stores and loads its targets, so a pass more costs that.
// the first recording draws with a UAV. its allocator is reset, and the first pass of the second recording gets the
// memory of that pass. the list's trace (MULLION_TRACE_ENCODERS) counts the passes of a child process.
#include "d3d12_encoder_trace.hpp"

static const char hlsl[] = R"hlsl(
RWStructuredBuffer<uint> written : register(u1);
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
float4 ps() : SV_Target { return 1; }
float4 ps_uav(float4 at : SV_Position) : SV_Target { written[uint(at.x)] = 1; return 1; }
)hlsl";

static int
draws(const std::string &vs, const std::string &ps, const std::string &ps_uav) {
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_UAV};
  parameter.Descriptor.ShaderRegister = 1;
  auto rs = root_signature(device.Get(), {1, &parameter});
  if (!expect(!!rs, "no root signature"))
    return verdict();
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> plain, with_uav;
  desc.PS = bytecode(ps);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&plain)));
  desc.PS = bytecode(ps_uav);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&with_uav)));

  const UINT size = 4;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, desc.RTVFormats[0], {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  auto written = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, size * sizeof(UINT),
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  CHECK(written ? S_OK : E_FAIL);
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  // the same calls up to the first draw in both, so that the first pass is at the same place of the allocator's memory
  auto draw = [&](ID3D12PipelineState *pso) {
    const D3D12_VIEWPORT viewport{0, 0, (float)size, (float)size, 0, 1};
    const D3D12_RECT scissor{0, 0, (LONG)size, (LONG)size};
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->SetGraphicsRootSignature(rs.Get());
    list->SetGraphicsRootUnorderedAccessView(0, written->GetGPUVirtualAddress());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetPipelineState(pso);
    list->DrawInstanced(3, 1, 0, 0);
  };
  step("a draw with a UAV");
  draw(with_uav.Get());
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  step("draws without one around a UAV barrier, in the memory of the first recording");
  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  draw(plain.Get());
  D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
  list->ResourceBarrier(1, &barrier);
  list->DrawInstanced(3, 1, 0, 0);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  return verdict();
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       ps_uav = compiler.compile(hlsl, "ps_uav", "ps");
  if (!expect(!vs.empty() && !ps.empty() && !ps_uav.empty(), "HLSL did not compile"))
    return verdict();
  if (argc > 2)
    return draws(vs, ps, ps_uav);
  auto render = count_encoders(std::string(argc > 1 ? argv[1] : "dxil") + " child").render;
  expect(render == 2, "render passes of the two recordings: %u, want 2", render);
  return verdict();
}
