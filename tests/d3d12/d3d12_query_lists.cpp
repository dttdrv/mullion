// contract: occlusion and pipeline statistics queries that count the same draws, some of them predicated, give each
// query's own count when the lists that record them are executed together in one ExecuteCommandLists and a later list
// resolves them, and again when the same closed lists are executed with another predicate. a draw whose predication is
// enabled is not executed, so it adds no samples and no vertices (D3D12_PREDICATION_OP_EQUAL_ZERO "Enables predication
// if all 64-bits are zero", NOT_EQUAL_ZERO "Enables predication if any of the 64-bits are non-zero"). an occlusion
// query's result is the samples its executed draws pass (D3D12_QUERY_TYPE_OCCLUSION); a pipeline statistics query counts
// the vertices and primitives of the draws that run. each query begins and ends in one list: "a query for a given element
// must not span command list boundaries" (D3D12 Counters and Queries, 4.2), so what the lists share is the query heap,
// the render target and the predicate, each list's queries on indices of its own. the readbacks start at 0xff.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_predication_op
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_query_type
// https://microsoft.github.io/DirectX-Specs/d3d/CountersAndQueries.html
#include "d3d12_test.hpp"
#include <array>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  // corners computed, not read from a constant array: Metal's shader validation refuses that indexed load
  id %= 6;
  return float4(id == 1 || id >= 4 ? 1 : -1, id <= 1 || id == 4 ? 1 : -1, 0.5, 1);
}
float4 ps() : SV_Target { return 1; }
)hlsl";

// a query's draws, by how they are predicated, and the list that records it
struct Query {
  UINT list;
  UINT plain;     // no predication
  UINT zero;      // predicated with EQUAL_ZERO: runs when the predicate is not zero
  UINT non_zero;  // predicated with NOT_EQUAL_ZERO: runs when the predicate is zero
};

constexpr UINT size = 4, vertices = 6, triangles = 2, lists_count = 2;
constexpr Query queries[] = {{0, 3, 3, 5}, {0, 4, 0, 0}, {1, 1, 7, 2}, {1, 0, 6, 0}};
constexpr UINT query_count = std::size(queries);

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
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, desc.RTVFormats[0],
                              {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  D3D12_QUERY_HEAP_DESC occlusion_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, query_count};
  D3D12_QUERY_HEAP_DESC statistics_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, query_count};
  ComPtr<ID3D12QueryHeap> occlusion, statistics;
  CHECK(device->CreateQueryHeap(&occlusion_desc, IID_PPV_ARGS(&occlusion)));
  CHECK(device->CreateQueryHeap(&statistics_desc, IID_PPV_ARGS(&statistics)));
  const UINT64 stride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  auto samples = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, query_count * sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST);
  auto counts = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, query_count * stride, D3D12_RESOURCE_STATE_COPY_DEST);
  // the predicate: 64 bits
  auto predicate = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(UINT64), D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(samples && counts && predicate && rs, "objects could not be made"))
    return verdict();
  UINT64 *predicate_value;
  CHECK(predicate->Map(0, nullptr, (void **)&predicate_value));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocators[lists_count + 1];
  ComPtr<ID3D12GraphicsCommandList> lists[lists_count + 1];
  for (UINT i = 0; i <= lists_count; i++) {
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), pso.Get(),
                                    IID_PPV_ARGS(&lists[i])));
  }
  D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
  D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
  for (UINT i = 0; i < lists_count; i++) {
    auto list = lists[i].Get();
    list->SetGraphicsRootSignature(rs.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto draw = [&](UINT n) {
      for (UINT d = 0; d < n; d++)
        list->DrawInstanced(vertices, 1, 0, 0);
    };
    for (UINT q = 0; q < query_count; q++) {
      if (queries[q].list != i)
        continue;
      list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q);
      list->BeginQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
      draw(queries[q].plain);
      if (queries[q].zero) {
        list->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        draw(queries[q].zero);
      }
      if (queries[q].non_zero) {
        list->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
        draw(queries[q].non_zero);
      }
      list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
      list->EndQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
      list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q);
    }
    CHECK(list->Close());
  }
  // the lists after them resolve what they counted
  lists[lists_count]->ResolveQueryData(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, query_count, samples.Get(), 0);
  lists[lists_count]->ResolveQueryData(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, query_count,
                                       counts.Get(), 0);
  CHECK(lists[lists_count]->Close());

  // each run changes the predicate, and a draw runs when its predication is off: EQUAL_ZERO ones when it is not zero,
  // NOT_EQUAL_ZERO ones when it is zero. the same lists are executed again, so nothing may carry over
  for (UINT64 value : {0, 1, 0, 1}) {
    step("predicate %llu: the counts of every query", value);
    *predicate_value = value;
    CHECK(forget(samples.Get()));
    CHECK(forget(counts.Get()));
    ComPtr<ID3D12Fence> fence;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    ID3D12CommandList *together[] = {lists[0].Get(), lists[1].Get(), lists[2].Get()};
    queue->ExecuteCommandLists(3, together);
    CHECK(queue->Signal(fence.Get(), 1));
    CHECK(fence->SetEventOnCompletion(1, nullptr));
    CHECK(device->GetDeviceRemovedReason());
    const unsigned char *sample_bytes, *count_bytes;
    CHECK(samples->Map(0, nullptr, (void **)&sample_bytes));
    CHECK(counts->Map(0, nullptr, (void **)&count_bytes));
    for (UINT q = 0; q < query_count; q++) {
      const UINT64 n = queries[q].plain + (value ? queries[q].zero : queries[q].non_zero);
      UINT64 got_samples;
      memcpy(&got_samples, sample_bytes + q * sizeof(UINT64), sizeof(got_samples));
      D3D12_QUERY_DATA_PIPELINE_STATISTICS got;
      memcpy(&got, count_bytes + q * stride, sizeof(got));
      expect(got_samples == n * size * size, "predicate %llu, query %u: %llu samples, want %llu draws of %u", value, q,
             got_samples, n, size * size);
      expect(got.IAPrimitives == triangles * n && got.IAVertices == vertices * n && got.VSInvocations == vertices * n &&
                 got.CPrimitives == triangles * n && got.PSInvocations >= n * size * size &&
                 got.PSInvocations <= 2 * n * size * size,
             "predicate %llu, query %u: IA primitives %llu, IA vertices %llu, VS %llu, clip primitives %llu, PS %llu, "
             "want %llu draws",
             value, q, got.IAPrimitives, got.IAVertices, got.VSInvocations, got.CPrimitives, got.PSInvocations, n);
    }
    samples->Unmap(0, nullptr);
    counts->Unmap(0, nullptr);
  }
  return verdict();
}
