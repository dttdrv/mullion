// contract: a pipeline statistics query counts the application draws recorded between its BeginQuery and its EndQuery,
// and no others, however the draws are batched: a burst of more than a thousand, ranges that overlap, a draw after
// EndQuery in the same pass, a pass a visibility query splits in two, and draws a predicate turns off. "only the
// difference between two independant statistic requests will provide meaningful information"; "A triangle list
// without indexing has valid VSInvocations only 12" for four triangles (D3D11.3 20.4.7): each submitted vertex runs
// once. A predicated draw whose predicate enables predication is not executed, so it counts nothing
// (D3D12_PREDICATION_OP_EQUAL_ZERO "Enables predication if all 64-bits are zero").
// sources: https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_predication_op
#include "d3d12_test.hpp"
#include <array>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  const float2 corners[] = {float2(-1, 1), float2(1, 1), float2(-1, -1), float2(-1, -1), float2(1, 1), float2(1, -1)};
  return float4(corners[id % 6], 0.5, 1);
}
uint ps() : SV_Target { return 1; }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  step("%s: compile VS and PS", compiler.dxc ? "dxil" : "dxbc");
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (vs.empty() || ps.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  // one statistics query per case below; each counts whole quads of two triangles and six vertices
  enum { Burst, Overlap, Outer, Early, Late, Unqueried, Predicated, Split, Queries };
  const UINT burst = 1100, overlap_begin = 100, overlap_end = 600, vertices = 6, triangles = 2;
  D3D12_QUERY_HEAP_DESC stats_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, Queries};
  D3D12_QUERY_HEAP_DESC visibility_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  ComPtr<ID3D12QueryHeap> stats, visibility;
  CHECK(device->CreateQueryHeap(&stats_desc, IID_PPV_ARGS(&stats)));
  CHECK(device->CreateQueryHeap(&visibility_desc, IID_PPV_ARGS(&visibility)));
  const UINT64 stride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  auto results = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, Queries * stride, D3D12_RESOURCE_STATE_COPY_DEST);
  // the predicate: 64 bits, zero on the first execution and one on the second
  auto predicate = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(UINT64), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(results && predicate, "buffers could not be made"))
    return verdict();
  UINT64 *predicate_value;
  CHECK(predicate->Map(0, nullptr, (void **)&predicate_value));
  auto root = root_signature(device.Get(), {});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{root.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
  const UINT width = 8, height = 8;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, DXGI_FORMAT_R32_UINT,
                              {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
  D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
  list->SetGraphicsRootSignature(root.Get());
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  auto begin = [&](UINT q) { list->BeginQuery(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q); };
  auto end = [&](UINT q) { list->EndQuery(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q); };
  auto draw = [&](UINT n = 1) {
    for (UINT i = 0; i < n; i++)
      list->DrawInstanced(vertices, 1, 0, 0);
  };
  step("record a burst with an overlapping range, a draw outside every query and a split pass");
  begin(Burst);
  for (UINT i = 0; i < burst; i++) {
    if (i == overlap_begin)
      begin(Overlap);
    if (i == overlap_end)
      end(Overlap);
    draw();
  }
  end(Burst);
  begin(Outer);
  draw(2);
  begin(Early);
  draw(3);
  end(Early);
  draw(5); // inside Outer only: Early must not grow
  end(Outer);
  draw(7); // in no query: Late, begun afterwards, must not see it
  begin(Late);
  draw(11);
  end(Late);
  draw(13); // after Late ended, still the same pass: it adds nothing to Late
  begin(Unqueried);
  end(Unqueried); // an empty query counts zero while draws run on either side
  draw(17);
  begin(Predicated);
  list->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  draw(3);
  list->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
  draw(2);
  list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  draw(1);
  end(Predicated);
  begin(Split);
  draw(2);
  list->BeginQuery(visibility.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0);
  draw(3);
  list->EndQuery(visibility.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0);
  draw(4);
  end(Split);
  list->ResolveQueryData(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, Queries, results.Get(), 0);
  CHECK(list->Close());

  // draws each query must count on the first execution (predicate 0: EQUAL_ZERO skips, NOT_EQUAL_ZERO runs) and on the
  // second (predicate 1: the other way round); the same list is executed twice, so nothing may carry over
  const std::array<std::array<UINT64, Queries>, 2> draws{{
      {burst, overlap_end - overlap_begin, 2 + 3 + 5, 3, 11, 0, 2 + 1, 2 + 3 + 4},
      {burst, overlap_end - overlap_begin, 2 + 3 + 5, 3, 11, 0, 3 + 1, 2 + 3 + 4},
  }};
  for (UINT run = 0; run < 2; run++) {
    step("execution %u: the counts of every query", run);
    *predicate_value = run;
    CHECK(forget(results.Get()));
    CHECK(execute(device.Get(), queue.Get(), list.Get()));
    const unsigned char *bytes;
    CHECK(results->Map(0, nullptr, (void **)&bytes));
    for (UINT q = 0; q < Queries; q++) {
      D3D12_QUERY_DATA_PIPELINE_STATISTICS got;
      memcpy(&got, bytes + q * stride, sizeof(got));
      const UINT64 n = draws[run][q];
      expect(got.IAPrimitives == triangles * n && got.IAVertices == vertices * n && got.VSInvocations == vertices * n &&
                 got.CPrimitives == triangles * n,
             "run %u, query %u: IA primitives %llu, IA vertices %llu, VS %llu, clip primitives %llu, want %llu draws", run,
             q, got.IAPrimitives, got.IAVertices, got.VSInvocations, got.CPrimitives, n);
    }
    results->Unmap(0, nullptr);
  }
  return verdict();
}
