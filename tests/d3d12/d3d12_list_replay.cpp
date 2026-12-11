// contract: a closed command list executed again runs as recorded, every time. three render passes write
// columns of a target and six dispatches add to a buffer's elements; between executions the buffer is refilled
// from here, so a replay that read stale contents, or did not run, shows in the values. the last loop times
// steady re-execution (execute and wait), for the encode-once measurement in the lane notes.
#include "d3d12_test.hpp"
#include <chrono>

static const char hlsl[] = R"hlsl(
cbuffer C : register(b0) { uint value; uint column; };
RWStructuredBuffer<uint> o : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
uint ps() : SV_Target { return value; }
[numthreads(1, 1, 1)] void cs() { o[column] += value; }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       cs = compiler.compile(hlsl, "cs", "cs");
  if (vs.empty() || ps.empty() || cs.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].Constants.Num32BitValues = 2;
  auto rs = root_signature(device.Get(), {2, params});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> draw_pso, compute_pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&draw_pso)));
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{rs.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute_pso)));

  const UINT width = 6;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *uploaded;
  CHECK(upload->Map(0, nullptr, (void **)&uploaded));
  memset(uploaded, 0, 256);
  upload->Unmap(0, nullptr);
  auto out = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, width * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  ComPtr<ID3D12Resource> target;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                  0,
                                  width,
                                  1,
                                  1,
                                  1,
                                  DXGI_FORMAT_R32_UINT,
                                  {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  auto readback = buffer(
      device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT + width * 4,
      D3D12_RESOURCE_STATE_COPY_DEST
  );

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator, fill_allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&fill_allocator)));

  // zeroes the output buffer, and between executions refills it with 1000s: closed once, run as many times over
  ComPtr<ID3D12GraphicsCommandList> fill;
  CHECK(
      device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, fill_allocator.Get(), nullptr, IID_PPV_ARGS(&fill))
  );
  transition(fill.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
  fill->CopyBufferRegion(out.Get(), 0, upload.Get(), 0, width * 4);
  transition(fill.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  CHECK(fill->Close());
  CHECK(SUCCEEDED(execute(device.Get(), queue.Get(), fill.Get())));

  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  const float zero[4] = {};
  list->ClearRenderTargetView(rtv, zero, 0, nullptr);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->SetGraphicsRootSignature(rs.Get());
  list->SetComputeRootSignature(rs.Get());
  list->SetPipelineState(draw_pso.Get());
  D3D12_VIEWPORT viewport{0, 0, (float)width, 1, 0, 1};
  list->RSSetViewports(1, &viewport);
  const UINT want_columns[3] = {10, 20, 30};
  for (UINT column = 0; column < 3; column++) {
    const UINT constants[2] = {want_columns[column], column};
    list->SetGraphicsRoot32BitConstants(0, 2, constants, 0);
    D3D12_RECT rect{(LONG)column, 0, (LONG)column + 1, 1};
    list->RSSetScissorRects(1, &rect);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  }
  list->SetPipelineState(compute_pso.Get());
  list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
  for (UINT element = 0; element < width; element++) {
    const UINT constants[2] = {70 + element, element};
    list->SetComputeRoot32BitConstants(0, 2, constants, 0);
    list->Dispatch(1, 1, 1);
  }
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dst.PlacedFootprint = {0, {DXGI_FORMAT_R32_UINT, width, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
  D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  list->CopyBufferRegion(readback.Get(), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, out.Get(), 0, width * 4);
  CHECK(list->Close());

  unsigned failures = 0;
  for (UINT run = 0; run < 3; run++) {
    if (run) {
      uint8_t *filler;
      CHECK(upload->Map(0, nullptr, (void **)&filler));
      memset(filler, 0xff, width * 4);
      for (UINT i = 0; i < width; i++)
        reinterpret_cast<UINT *>(filler)[i] = 1000;
      upload->Unmap(0, nullptr);
      CHECK(SUCCEEDED(execute(device.Get(), queue.Get(), fill.Get())));
      CHECK(SUCCEEDED(execute(device.Get(), queue.Get(), list.Get())));
    } else
      CHECK(SUCCEEDED(execute(device.Get(), queue.Get(), list.Get())));
    UINT *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    for (UINT c = 0; c < width; c++) {
      UINT want_column = c < 3 ? want_columns[c] : 0;
      UINT want_element = (run ? 1000 : 0) + 70 + c;
      UINT got_element = got[D3D12_TEXTURE_DATA_PITCH_ALIGNMENT / 4 + c];
      if (got[c] != want_column && ++failures)
        printf("run %u column %u: %u, want %u\n", run, c, got[c], want_column);
      if (got_element != want_element && ++failures)
        printf("run %u element %u: %u, want %u\n", run, c, got_element, want_element);
    }
    readback->Unmap(0, nullptr);
  }
  // steady re-execution, waited each time: what re-encoding a closed list costs per execution
  const int runs = 50;
  auto began = std::chrono::steady_clock::now();
  for (int run = 0; run < runs; run++)
    CHECK(SUCCEEDED(execute(device.Get(), queue.Get(), list.Get())));
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
  printf("replay: %d executions %.3f ms total, %.1f us each\n", runs, ms, ms * 1000.0 / runs);
  printf("%s: %u wrong values\n", failures ? "failed" : "passed", failures);
  return failures != 0;
}
