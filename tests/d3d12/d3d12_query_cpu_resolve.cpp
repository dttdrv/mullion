// contract: a query heap made with D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE is read by ID3D12Device15::ResolveQueryData on the
// CPU once the work that ended its queries has completed (DirectX-Specs, D3D12 CPU Timeline Query Resolution), with the
// results ID3D12GraphicsCommandList::ResolveQueryData gives: an occlusion query its samples, the same query read as
// binary 1 where any sample passed and 0 elsewhere, pipeline statistics the vertices and primitives a draw assembled,
// stream output statistics the primitives written, and timestamps inside two clock calibrations of the queue around
// the work, in the order they were taken. it returns E_INVALIDARG for a heap made without the flag, a query type the
// heap does not hold and a range past the heap, and S_OK for an empty range at its end. CreateQueryHeap1 returns
// E_INVALIDARG for a flag that does not exist.
// https://microsoft.github.io/DirectX-Specs/d3d/D3D12CpuTimelineQueryResolution.html
#include "d3d12_test.hpp"
#include "d3d12_device14.hpp"

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps() : SV_Target { return 1; }
struct S { float4 pos : SV_Position; uint4 value : VALUE; };
S streamed(uint id : SV_VertexID) {
  S o;
  o.pos = float4(0, 0, 0, 1);
  o.value = id;
  return o;
}
)hlsl";

int
main(int argc, char **argv) {
  step("compile shaders and create the device");
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       streamed = compiler.compile(hlsl, "streamed", "vs");
  if (!expect(!vs.empty() && !ps.empty() && !streamed.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> base;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&base)));
  ComPtr<ID3D12Device15> device;
  if (!expect(SUCCEEDED(base.As(&device)), "no ID3D12Device15"))
    return verdict();
  auto rs = root_signature(device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  if (!expect(bool(rs), "the root signature is refused"))
    return verdict();

  const DXGI_FORMAT format = DXGI_FORMAT_R8_UNORM;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = format;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> draws;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&draws)));
  const D3D12_SO_DECLARATION_ENTRY entries[] = {{0, "VALUE", 0, 0, 4, 0}};
  const UINT strides[] = {16};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC so_desc{rs.Get(), bytecode(streamed)};
  so_desc.StreamOutput = {entries, 1, strides, 1, D3D12_SO_NO_RASTERIZED_STREAM};
  so_desc.SampleMask = ~0u;
  so_desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  so_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  so_desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> streams;
  CHECK(device->CreateGraphicsPipelineState(&so_desc, IID_PPV_ARGS(&streams)));

  constexpr UINT side = 8, samples = side * side;
  ComPtr<ID3D12Resource> target;
  D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, format, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  CHECK(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &target_desc,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  // the streamed values, then the filled size
  constexpr UINT64 so_bytes = 256, filled_at = 128;
  auto so_buffer = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, so_bytes, D3D12_RESOURCE_STATE_STREAM_OUT);
  if (!expect(bool(so_buffer), "the stream output buffer is refused"))
    return verdict();

  step("create the heaps");
  auto heap = [&](D3D12_QUERY_HEAP_TYPE type, UINT count, D3D12_QUERY_HEAP_FLAGS flags) {
    ComPtr<ID3D12QueryHeap> made;
    const D3D12_QUERY_HEAP_DESC query_desc{type, count};
    HRESULT hr = device->CreateQueryHeap1(&query_desc, flags, IID_PPV_ARGS(&made));
    expect(SUCCEEDED(hr) && made, "CreateQueryHeap1 of type %u with flags %u: %#lx", type, flags, (unsigned long)hr);
    return made;
  };
  constexpr UINT Occlusions = 4;
  auto occlusion = heap(D3D12_QUERY_HEAP_TYPE_OCCLUSION, Occlusions, D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE);
  auto statistics = heap(D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE);
  auto streamed_out = heap(D3D12_QUERY_HEAP_TYPE_SO_STATISTICS, 1, D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE);
  auto timestamps = heap(D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE);
  auto gpu_only = heap(D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, D3D12_QUERY_HEAP_FLAG_NONE);
  if (!occlusion || !statistics || !streamed_out || !timestamps || !gpu_only)
    return verdict();
  ID3D12QueryHeap *unknown = reinterpret_cast<ID3D12QueryHeap *>(uintptr_t(1));
  const D3D12_QUERY_HEAP_DESC one{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  HRESULT hr = device->CreateQueryHeap1(&one, D3D12_QUERY_HEAP_FLAGS(2), IID_PPV_ARGS(&unknown));
  expect(hr == E_INVALIDARG && !unknown, "CreateQueryHeap1 with flag 2: %#lx, heap %p, want E_INVALIDARG and none",
         (unsigned long)hr, (void *)unknown);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), draws.Get(),
                                  IID_PPV_ARGS(&list)));

  step("record the queries");
  const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
  const D3D12_RECT scissor{0, 0, LONG(side), LONG(side)};
  list->SetGraphicsRootSignature(rs.Get());
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
  // query q draws q full-target triangles
  for (UINT q = 0; q < Occlusions; q++) {
    list->BeginQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
    for (UINT i = 0; i < q; i++)
      list->DrawInstanced(3, 1, 0, 0);
    list->EndQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
  }
  constexpr UINT Triangles = 5;
  list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  for (UINT i = 0; i < Triangles; i++)
    list->DrawInstanced(3, 1, 0, 0);
  list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
  constexpr UINT Points = 3;
  const D3D12_STREAM_OUTPUT_BUFFER_VIEW so_view{so_buffer->GetGPUVirtualAddress(), filled_at,
                                                 so_buffer->GetGPUVirtualAddress() + filled_at};
  list->SetPipelineState(streams.Get());
  list->SOSetTargets(0, 1, &so_view);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  list->BeginQuery(streamed_out.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 0);
  list->DrawInstanced(Points, 1, 0, 0);
  list->EndQuery(streamed_out.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 0);
  list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);

  step("submit, wait for its fence and resolve on the CPU");
  UINT64 before, after, cpu;
  CHECK(queue->GetClockCalibration(&before, &cpu));
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  CHECK(queue->GetClockCalibration(&after, &cpu));

  auto resolves = [&](ID3D12QueryHeap *of, D3D12_QUERY_TYPE type, UINT start, UINT count, void *to, HRESULT want,
                      const char *what) {
    HRESULT got = device->ResolveQueryData(of, type, start, count, to);
    return expect(got == want, "%s: %#lx, want %#lx", what, (unsigned long)got, (unsigned long)want);
  };
  UINT64 counts[Occlusions], binary[Occlusions];
  if (resolves(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, Occlusions, counts, S_OK, "occlusion"))
    for (UINT q = 0; q < Occlusions; q++)
      expect(counts[q] == q * samples, "occlusion query %u: %llu samples, want %u", q, counts[q], q * samples);
  if (resolves(occlusion.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0, Occlusions, binary, S_OK, "binary occlusion"))
    for (UINT q = 0; q < Occlusions; q++)
      expect(binary[q] == (q != 0), "binary occlusion query %u: %llu, want %u", q, binary[q], q != 0);
  // the second of two queries alone
  UINT64 second = ~0ull;
  if (resolves(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 2, 1, &second, S_OK, "occlusion query 2 alone"))
    expect(second == 2 * samples, "occlusion query 2 alone: %llu samples, want %u", second, 2 * samples);

  D3D12_QUERY_DATA_PIPELINE_STATISTICS stats{};
  if (resolves(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, &stats, S_OK, "pipeline statistics"))
    expect(stats.IAVertices == 3 * Triangles && stats.IAPrimitives == Triangles,
           "pipeline statistics: %llu vertices and %llu primitives, want %u and %u", stats.IAVertices,
           stats.IAPrimitives, 3 * Triangles, Triangles);

  D3D12_QUERY_DATA_SO_STATISTICS so{};
  if (resolves(streamed_out.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 0, 1, &so, S_OK, "stream output"))
    expect(so.NumPrimitivesWritten == Points && so.PrimitivesStorageNeeded == Points,
           "stream output statistics: %llu written, %llu needed, want %u and %u", so.NumPrimitivesWritten,
           so.PrimitivesStorageNeeded, Points, Points);

  UINT64 stamps[2] = {};
  if (resolves(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamps, S_OK, "timestamps"))
    expect(before <= stamps[0] && stamps[0] <= stamps[1] && stamps[1] <= after,
           "timestamps %llu and %llu, want them in order inside the calibrations %llu and %llu", stamps[0], stamps[1],
           before, after);

  step("refuse what is not a CPU resolve of the heap");
  UINT64 spare[Occlusions + 1];
  resolves(gpu_only.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, spare, E_INVALIDARG, "a heap made without the flag");
  resolves(occlusion.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, spare, E_INVALIDARG,
           "timestamps of an occlusion heap");
  resolves(timestamps.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, spare, E_INVALIDARG,
           "occlusion of a timestamp heap");
  resolves(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, 0, 1, spare, E_INVALIDARG,
           "PIPELINE_STATISTICS1 of a PIPELINE_STATISTICS heap");
  resolves(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 3, 2, spare, E_INVALIDARG, "a range one past the heap");
  resolves(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, Occlusions + 1, 0, spare, E_INVALIDARG,
           "an empty range past the heap");
  resolves(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, Occlusions, 0, spare, S_OK, "an empty range at the end");
  CHECK(device->GetDeviceRemovedReason());
  return verdict();
}
