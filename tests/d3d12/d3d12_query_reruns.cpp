// contract: a command list or bundle recorded with a query counts the same on every execution, whether the closed list
// is executed again or is reset and recorded again, and however many draws the query holds, below and past the sizes
// a driver may allocate its counters in (16, 1024). each execution starts from a result buffer filled with a value no
// query gives, so a query that is not written, or adds to what an earlier execution left, is read as wrong. an
// occlusion query's result is the number of samples that passed the depth and stencil tests between its BeginQuery and
// EndQuery, every sample a draw covers when no depth stencil view is bound (Microsoft Learn, D3D12_QUERY_TYPE and
// Queries). a pipeline statistics query counts the vertices and primitives its draws submit, and no others
// (D3D12_QUERY_DATA_PIPELINE_STATISTICS); a bundle may call BeginQuery and EndQuery (Creating and recording command
// lists and bundles, Bundle restrictions) and runs them on the list that executes it. a command list may be reset and
// recorded again once the GPU has finished with it (ID3D12GraphicsCommandList::Reset, ID3D12CommandAllocator::Reset).
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_query_type
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_query_data_pipeline_statistics
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/recording-command-lists-and-bundles
// each draw is two triangles, six vertices, over a target of 4 x 4 pixels; a run's scissor is 4, 2 or 3 pixels wide
// where the list is recorded again, so a count of another run is told from this one's. PSInvocations may include or
// exclude helper pixels (D3D12_QUERY_DATA_PIPELINE_STATISTICS), so it is held between the draws' pixels and twice them
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  // corners computed, not read from a constant array: Metal's shader validation refuses that indexed load
  id %= 6;
  return float4(id == 1 || id >= 4 ? 1 : -1, id <= 1 || id == 4 ? 1 : -1, 0.5, 1);
}
float4 ps() : SV_Target { return 1; }
)hlsl";

struct Case {
  const char *name;
  D3D12_QUERY_TYPE type;
  UINT draws;
  bool bundle;   // the query is in a bundle the list executes, not in the list
  bool recorded; // the list is reset and recorded again for each execution, not executed again as it is
};

constexpr UINT size = 4, runs = 3, vertices = 6, triangles = 2;
constexpr UINT widths[runs] = {4, 2, 3};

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
  if (!expect(bool(rs), "root signature was not created"))
    return verdict();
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
  ComPtr<ID3D12Resource> target;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                  0,
                                  size,
                                  size,
                                  1,
                                  1,
                                  desc.RTVFormats[0],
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
  ComPtr<ID3D12QueryHeap> occlusion, statistics;
  D3D12_QUERY_HEAP_DESC occlusion_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  D3D12_QUERY_HEAP_DESC statistics_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
  CHECK(device->CreateQueryHeap(&occlusion_desc, IID_PPV_ARGS(&occlusion)));
  CHECK(device->CreateQueryHeap(&statistics_desc, IID_PPV_ARGS(&statistics)));
  auto results = buffer(
      device.Get(), D3D12_HEAP_TYPE_READBACK, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
      D3D12_RESOURCE_STATE_COPY_DEST
  );
  if (!expect(bool(results), "result buffer was not created"))
    return verdict();
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator, bundle_allocator;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundle_allocator)));

  const Case cases[] = {
      {"occlusion, 3 draws", D3D12_QUERY_TYPE_OCCLUSION, 3},
      {"occlusion, 17 draws", D3D12_QUERY_TYPE_OCCLUSION, 17},
      {"occlusion, 1025 draws", D3D12_QUERY_TYPE_OCCLUSION, 1025},
      {"statistics, 3 draws", D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 3},
      {"statistics, 17 draws", D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 17},
      {"statistics, 1025 draws", D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 1025},
  };
  for (auto base : cases)
    for (bool bundled : {false, true})
      for (bool recorded : {false, true}) {
        Case c = base;
        c.bundle = bundled;
        c.recorded = recorded;
        auto heap_of = c.type == D3D12_QUERY_TYPE_OCCLUSION ? occlusion.Get() : statistics.Get();
        // the query with its draws, in the list or in a bundle
        auto query = [&](ID3D12GraphicsCommandList *l) {
          l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          l->BeginQuery(heap_of, c.type, 0);
          for (UINT i = 0; i < c.draws; i++)
            l->DrawInstanced(vertices, 1, 0, 0);
          l->EndQuery(heap_of, c.type, 0);
        };
        ComPtr<ID3D12GraphicsCommandList> list, bundle;
        // records the whole list for a run whose scissor is `width` pixels wide, resolving the query at its end
        auto record = [&](UINT width) -> HRESULT {
          HRESULT hr;
          if (list) {
            if (FAILED(hr = allocator->Reset()) || FAILED(hr = list->Reset(allocator.Get(), pso.Get())))
              return hr;
          } else if (FAILED(hr = device->CreateCommandList(
                               0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)
                           ))) {
            return hr;
          }
          if (c.bundle) {
            if (bundle && FAILED(hr = bundle_allocator->Reset()))
              return hr;
            if (FAILED(hr = device->CreateCommandList(
                           0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle_allocator.Get(), pso.Get(), IID_PPV_ARGS(&bundle)
                       )))
              return hr;
            query(bundle.Get());
            if (FAILED(hr = bundle->Close()))
              return hr;
          }
          list->SetGraphicsRootSignature(rs.Get());
          D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
          D3D12_RECT scissor{0, 0, LONG(width), LONG(size)};
          list->RSSetViewports(1, &viewport);
          list->RSSetScissorRects(1, &scissor);
          list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
          list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          if (c.bundle)
            list->ExecuteBundle(bundle.Get());
          else
            query(list.Get());
          list->ResolveQueryData(heap_of, c.type, 0, 1, results.Get(), 0);
          return list->Close();
        };
        step("%s, %s, %s", c.name, c.bundle ? "in a bundle" : "in the list",
             c.recorded ? "recorded again for each run" : "executed again as it is");
        for (UINT run = 0; run < runs; run++) {
          const UINT width = c.recorded ? widths[run] : widths[0];
          if (c.recorded || run == 0)
            CHECK(record(width));
          CHECK(forget(results.Get()));
          CHECK(execute(device.Get(), queue.Get(), list.Get()));
          const unsigned char *bytes;
          CHECK(results->Map(0, nullptr, (void **)&bytes));
          if (c.type == D3D12_QUERY_TYPE_OCCLUSION) {
            UINT64 got;
            memcpy(&got, bytes, sizeof(got));
            const UINT64 want = UINT64(c.draws) * width * size;
            expect(got == want, "%s, %s, %s, run %u: %llu samples, expected %llu", c.name,
                   c.bundle ? "bundle" : "list", c.recorded ? "recorded again" : "executed again", run, got, want);
          } else {
            D3D12_QUERY_DATA_PIPELINE_STATISTICS got;
            memcpy(&got, bytes, sizeof(got));
            const UINT64 n = c.draws;
            expect(got.IAPrimitives == triangles * n && got.IAVertices == vertices * n &&
                       got.VSInvocations == vertices * n && got.CPrimitives == triangles * n &&
                       got.PSInvocations >= n * width * size && got.PSInvocations <= 2 * n * width * size,
                   "%s, %s, %s, run %u: IA primitives %llu, IA vertices %llu, VS %llu, clip primitives %llu, "
                   "PS %llu, expected %llu draws of %u pixels",
                   c.name, c.bundle ? "bundle" : "list", c.recorded ? "recorded again" : "executed again", run,
                   got.IAPrimitives, got.IAVertices, got.VSInvocations, got.CPrimitives, got.PSInvocations, n,
                   width * size);
          }
          results->Unmap(0, nullptr);
        }
      }
  return verdict();
}
