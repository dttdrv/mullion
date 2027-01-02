// contract: stream output statistics queries of one stream that run at the same time each count every primitive drawn
// between their own BeginQuery and EndQuery: "Bracketings of Queries are allowed to overlap and nest" (D3D11.3 20.3.4),
// and Direct3D 12 has its rules "for a given element" of a query heap (D3D12 Counters and Queries, 4.2), of which "Each
// individual query element within a query heap can be started and stopped separately" (Microsoft Learn, Queries). the
// queries nest, interleave, run on two streams at once, span the end of a render pass, are resolved while another runs,
// and come from two heaps. NumPrimitivesWritten is what fitted in the buffer and PrimitivesStorageNeeded what would have
// (D3D12_QUERY_DATA_SO_STATISTICS), so the buffers are too small for some. a closed list that runs again counts
// anew. a second BeginQuery is illegal (4.2) but not refused: "A second D3DISSUE_BEGIN will result in the range being
// reset" (D3D11.3 20.3.4), and the query around it loses nothing. a query "must not span command list boundaries" (4.2),
// so Close refuses a list with one still running. queries that end between draws leave the target's contents and an
// occlusion query that runs as they are.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
// https://microsoft.github.io/DirectX-Specs/d3d/CountersAndQueries.html
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/queries
#include "d3d12_test.hpp"
#include <algorithm>
#include <cinttypes>

static const char hlsl[] = R"hlsl(
struct P { float4 pos : SV_Position; uint value : VALUE; };
P vs(uint id : SV_VertexID) {
  P o;
  o.pos = float4(0, 0, 0, 1);
  o.value = id;
  return o;
}
// stream 0 gets point p once, stream 1 gets it p % 3 times
[maxvertexcount(3)]
void gs(point P v[1], inout PointStream<P> s0, inout PointStream<P> s1) {
  s0.Append(v[0]);
  for (uint j = 0; j < v[0].value % 3; j++)
    s1.Append(v[0]);
}
float ps() : SV_Target { return 1; }
)hlsl";

constexpr UINT streams = 2, heaps_count = 2;
// the points each stream's buffer has room for in a case: fewer than the largest cases draw
constexpr UINT room[streams] = {100, 400};

enum Case { Nested, Interleaved, Streams, Passes, Resolved, Again, Target, Cases };
enum Query {
  NestedOuter, NestedMiddle, NestedInner, NestedEmpty, NestedSecond,
  FirstBegun, SecondBegun, ThirdBegun,
  Stream0Outer, Stream1Outer, Stream0Inner, Stream1Inner,
  PassesFirst, PassesSecond, PassesInner,
  ResolvedOuter, ResolvedInner,
  AgainOuter, AgainInner,
  TargetOuter, TargetInner,
  Queries
};
static const char *const names[] = {
    "outer of three", "middle of three", "inner of three", "nested without a draw", "second nested in the outer",
    "first begun of three", "second begun of three", "third begun of three",
    "stream 0's outer", "stream 1's outer", "stream 0's inner", "stream 1's inner",
    "first begun over pass ends", "second begun over pass ends", "nested between pass ends",
    "outer of a resolved one", "resolved while the outer runs",
    "outer of one begun again", "begun again",
    "outer over a target", "inner over a target"
};
static_assert(std::size(names) == Queries);

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), gs = compiler.compile(hlsl, "gs", "gs"),
       ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!vs.empty() && !gs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  const D3D12_SO_DECLARATION_ENTRY entries[] = {{0, "VALUE", 0, 0, 1, 0}, {1, "VALUE", 0, 0, 1, 1}};
  const UINT strides[] = {4, 4};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs)};
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  desc.SampleDesc = {1, 0};
  // the vertex shader alone writes to stream 0 only
  ComPtr<ID3D12PipelineState> vertices_pso, streams_pso;
  desc.StreamOutput = {entries, 1, strides, 1, D3D12_SO_NO_RASTERIZED_STREAM};
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&vertices_pso)));
  desc.GS = bytecode(gs);
  desc.StreamOutput = {entries, streams, strides, streams, D3D12_SO_NO_RASTERIZED_STREAM};
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&streams_pso)));
  // each point drawn also adds 1 to a target of one texel
  ComPtr<ID3D12PipelineState> target_pso;
  desc.GS = {};
  desc.PS = bytecode(ps);
  desc.StreamOutput = {entries, 1, strides, 1, 0};
  desc.BlendState.RenderTarget[0] = {TRUE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE,
                                     D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&target_pso)));
  const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC texel{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 1, 1, 1, desc.RTVFormats[0], {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texel, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                        IID_PPV_ARGS(&target)));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  ComPtr<ID3D12QueryHeap> samples;
  const D3D12_QUERY_HEAP_DESC samples_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  CHECK(device->CreateQueryHeap(&samples_desc, IID_PPV_ARGS(&samples)));
  // the texel, then the samples that passed
  constexpr UINT samples_at = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
  auto drawn = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 2 * samples_at, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  ComPtr<ID3D12QueryHeap> heaps[heaps_count];
  D3D12_QUERY_HEAP_DESC heap_desc{D3D12_QUERY_HEAP_TYPE_SO_STATISTICS, Queries};
  for (auto &heap : heaps)
    CHECK(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  // neighbours in a case come from one heap and from both
  auto heap_of = [&](UINT query) { return heaps[query % 3 == 1].Get(); };
  auto type_of = [](UINT stream) { return D3D12_QUERY_TYPE(D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 + stream); };

  // each case's buffers, then each case's filled sizes
  const UINT64 case_bytes = 4 * (room[0] + room[1]), filled_at = Cases * case_bytes,
               bytes = filled_at + Cases * streams * sizeof(UINT64), stride = sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto scratch = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 4, D3D12_RESOURCE_STATE_COPY_DEST);
  auto results = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, Queries * stride, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(out && zeros && scratch && results && drawn, "buffers could not be made"))
    return verdict();
  void *mapped;
  CHECK(zeros->Map(0, nullptr, &mapped));
  memset(mapped, 0, bytes);
  zeros->Unmap(0, nullptr);

  // the contract on the CPU: a draw counts in every query of its stream that is running
  D3D12_QUERY_DATA_SO_STATISTICS expected[Queries] = {};
  UINT stream_of[Queries];
  std::vector<UINT> running[streams];
  UINT64 left[streams];
  auto begin = [&](UINT stream, UINT query) {
    list->BeginQuery(heap_of(query), type_of(stream), query);
    stream_of[query] = stream;
    expected[query] = {};
    std::erase(running[stream], query);
    running[stream].push_back(query);
  };
  auto end = [&](UINT query) {
    auto stream = stream_of[query];
    list->EndQuery(heap_of(query), type_of(stream), query);
    std::erase(running[stream], query);
  };
  auto draw = [&](UINT points, bool geometry = true, bool rasterized = false) {
    list->SetPipelineState(rasterized ? target_pso.Get() : geometry ? streams_pso.Get() : vertices_pso.Get());
    list->DrawInstanced(points, 1, 0, 0);
    UINT64 needed[streams] = {points};
    for (UINT p = 0; geometry && p < points; p++)
      needed[1] += p % 3;
    for (UINT s = 0; s < streams; s++) {
      auto written = std::min(needed[s], left[s]);
      left[s] -= written;
      for (auto query : running[s]) {
        expected[query].NumPrimitivesWritten += written;
        expected[query].PrimitivesStorageNeeded += needed[s];
      }
    }
  };
  auto start = [&](Case c) {
    D3D12_STREAM_OUTPUT_BUFFER_VIEW views[streams];
    UINT64 at = c * case_bytes;
    for (UINT s = 0; s < streams; s++) {
      auto base = out->GetGPUVirtualAddress();
      views[s] = {base + at, 4 * room[s], base + filled_at + (c * streams + s) * sizeof(UINT64)};
      at += 4 * room[s];
      left[s] = room[s];
    }
    list->SOSetTargets(0, streams, views);
  };
  // no barrier named the destination, so nothing says the copy may go before the draws of the pass: it ends the pass
  auto end_pass = [&] { list->CopyBufferRegion(scratch.Get(), 0, zeros.Get(), 0, 4); };
  auto resolve = [&](UINT query) {
    list->ResolveQueryData(heap_of(query), type_of(stream_of[query]), query, 1, results.Get(), query * stride);
  };

  // the draws' sizes are such that every set of them has a sum of its own
  list->CopyBufferRegion(out.Get(), 0, zeros.Get(), 0, bytes);
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);
  list->SetGraphicsRootSignature(rs.Get());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  step("queries nested three deep, one without a draw, and a second in the outer");
  start(Nested);
  begin(0, NestedOuter);
  draw(1);
  begin(0, NestedMiddle);
  draw(2);
  begin(0, NestedInner);
  draw(4, false);
  end(NestedInner);
  draw(8);
  begin(0, NestedEmpty);
  end(NestedEmpty);
  end(NestedMiddle);
  draw(16);
  begin(0, NestedSecond);
  draw(32, false);
  end(NestedSecond);
  draw(64);
  end(NestedOuter);
  draw(128);
  step("queries that interleave, the second ending first");
  start(Interleaved);
  begin(0, FirstBegun);
  draw(1);
  begin(0, SecondBegun);
  draw(2, false);
  begin(0, ThirdBegun);
  draw(4);
  end(SecondBegun);
  draw(8);
  end(FirstBegun);
  draw(16, false);
  end(ThirdBegun);
  step("queries of two streams at once, nested in each");
  start(Streams);
  begin(0, Stream0Outer);
  draw(4);
  begin(1, Stream1Outer);
  draw(8);
  begin(0, Stream0Inner);
  draw(16);
  begin(1, Stream1Inner);
  draw(32);
  end(Stream0Outer);
  draw(64);
  end(Stream1Inner);
  draw(128);
  end(Stream0Inner);
  draw(256);
  end(Stream1Outer);
  step("queries over the ends of passes");
  start(Passes);
  begin(0, PassesFirst);
  draw(1);
  end_pass();
  draw(2);
  begin(0, PassesSecond);
  draw(4);
  end_pass();
  begin(0, PassesInner);
  draw(8);
  end_pass();
  draw(16);
  end(PassesInner);
  end_pass();
  end(PassesFirst);
  draw(32);
  end_pass();
  draw(64);
  end(PassesSecond);
  step("a query resolved while the one around it runs");
  start(Resolved);
  begin(0, ResolvedOuter);
  draw(1);
  begin(0, ResolvedInner);
  draw(2);
  end(ResolvedInner);
  resolve(ResolvedInner);
  draw(4);
  end(ResolvedOuter);
  step("a query begun again while another runs");
  start(Again);
  begin(0, AgainOuter);
  draw(1);
  begin(0, AgainInner);
  draw(2);
  begin(0, AgainInner);
  draw(4);
  end(AgainInner);
  draw(8);
  end(AgainOuter);
  step("queries that end while a target is drawn to and an occlusion query runs");
  start(Target);
  const D3D12_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
  const D3D12_RECT scissor{0, 0, 1, 1};
  const float black[4] = {};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->ClearRenderTargetView(rtv, black, 0, nullptr);
  list->BeginQuery(samples.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  begin(0, TargetOuter);
  draw(1, false, true);
  begin(0, TargetInner);
  draw(2, false, true);
  end(TargetInner);
  draw(4, false, true);
  end(TargetOuter);
  draw(8, false, true);
  list->EndQuery(samples.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
  list->ResolveQueryData(samples.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, drawn.Get(), samples_at);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  const D3D12_TEXTURE_COPY_LOCATION from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION to{drawn.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  to.PlacedFootprint.Footprint = {texel.Format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  for (UINT query = 0; query < Queries; query++)
    if (query != ResolvedInner)
      resolve(query);
  step("close the list with the queries");
  HRESULT hr = list->Close();
  if (!expect(hr == S_OK, "Close returned %#lx", hr))
    return verdict();

  for (UINT run = 0; run < 2; run++) {
    step("run %u of the list", run);
    CHECK(forget(results.Get()));
    CHECK(forget(drawn.Get()));
    CHECK(execute(device.Get(), queue.Get(), list.Get()));
    D3D12_QUERY_DATA_SO_STATISTICS *got;
    CHECK(results->Map(0, nullptr, (void **)&got));
    for (UINT query = 0; query < Queries; query++)
      expect(
          got[query].NumPrimitivesWritten == expected[query].NumPrimitivesWritten &&
              got[query].PrimitivesStorageNeeded == expected[query].PrimitivesStorageNeeded,
          "%s: %" PRIu64 " written and %" PRIu64 " needed, not %" PRIu64 " and %" PRIu64, names[query],
          got[query].NumPrimitivesWritten, got[query].PrimitivesStorageNeeded, expected[query].NumPrimitivesWritten,
          expected[query].PrimitivesStorageNeeded
      );
    results->Unmap(0, nullptr);
    char *bytes_drawn;
    CHECK(drawn->Map(0, nullptr, (void **)&bytes_drawn));
    auto sum = *reinterpret_cast<float *>(bytes_drawn);
    auto passed = *reinterpret_cast<UINT64 *>(bytes_drawn + samples_at);
    expect(sum == 15 && passed == 15, "%g points in the target and %" PRIu64 " samples passed, not 15", sum, passed);
    drawn->Unmap(0, nullptr);
  }

  step("a list closed with a query running");
  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  begin(1, 0);
  expect(list->Close() == E_INVALIDARG, "Close took a list with a running query");
  return verdict();
}
