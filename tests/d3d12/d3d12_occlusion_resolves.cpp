// contract: a resolve writes the results as they are where it is recorded, however many resolves, new results of the
// same queries and writes of the same bytes share a render pass with it. ID3D12GraphicsCommandList::ResolveQueryData:
// "extracts data from a query", to a buffer in COPY_DEST; the commands of a list take effect in order (Microsoft Learn,
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-resolvequerydata).
// scissor rectangles give the counts: their areas, one of them zero. nothing but the queries, resolves and writes named
// in a case comes between its draws, so all of it may be one Metal render pass. the buffer starts at all ones. it is on
// a READBACK heap and on the custom one GetCustomHeapProperties gives for it, which the GPU may also read: a predicate
// read from it after a barrier is the result resolved before the barrier. a timestamp is taken "at the instant that the
// GPU is finished with all the preceding workload" (D3D11.3 20.4.3), so one after a resolve is later than one before it.
#include "d3d12_test.hpp"
#include <algorithm>
#include <functional>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps() : SV_Target { return 1; }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (vs.empty() || ps.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  const LONG side = 16;
  const D3D12_RECT rectangles[] = {{0, 0, 2, 3}, {1, 2, 6, 6}, {2, 1, 9, 6}, {0, 0, 0, side}};
  const D3D12_RECT full{0, 0, side, side};
  auto area = [](const D3D12_RECT &r) { return UINT64(r.right - r.left) * (r.bottom - r.top); };
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {});
  if (!expect(rs != nullptr, "root signature could not be made"))
    return verdict();
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs), bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
  ComPtr<ID3D12Resource> targets[2];
  D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, UINT(side), 1, 1, desc.RTVFormats[0],
                                 {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, UINT(std::size(targets))};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  D3D12_CPU_DESCRIPTOR_HANDLE handles[std::size(targets)];
  for (UINT i = 0; i < std::size(targets); i++) {
    CHECK(device->CreateCommittedResource(
        &gpu, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&targets[i])
    ));
    handles[i] = rtvs->GetCPUDescriptorHandleForHeapStart();
    handles[i].ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    device->CreateRenderTargetView(targets[i].Get(), nullptr, handles[i]);
  }
  const UINT Queries = 64, Words = 80;
  ComPtr<ID3D12QueryHeap> queries;
  D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, Queries};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries)));
  const UINT Clocks = 4;
  ComPtr<ID3D12QueryHeap> clocks;
  query_desc = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Clocks};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&clocks)));
  auto times = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, Clocks * 8, D3D12_RESOURCE_STATE_COPY_DEST);
  const UINT64 sentinel = ~UINT64(0), copied = 0x1234567890abcdef;
  const auto custom = device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_READBACK);
  D3D12_RESOURCE_DESC results_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, Words * 8, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
  ComPtr<ID3D12Resource> memory[] = {
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, Words * 8, D3D12_RESOURCE_STATE_COPY_DEST), nullptr};
  CHECK(device->CreateCommittedResource(&custom, D3D12_HEAP_FLAG_NONE, &results_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&memory[1])));
  auto seed = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 8, D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(memory[0] && seed && times, "result and copy buffers could not be made"))
    return verdict();
  void *mapped;
  CHECK(seed->Map(0, nullptr, &mapped));
  memcpy(mapped, &copied, sizeof(copied));
  seed->Unmap(0, nullptr);
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  ComPtr<ID3D12GraphicsCommandList2> list2;
  CHECK(list.As(&list2));
  const D3D12_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
  for (auto &results : memory)
  for (auto type : {D3D12_QUERY_TYPE_OCCLUSION, D3D12_QUERY_TYPE_BINARY_OCCLUSION}) {
    const bool gpu_reads = results == memory[1];
    const bool binary = type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    std::vector<UINT64> want(Words);
    // apart: the last two timestamps have the pass of a resolve between them, else they may be one time
    bool timed = false, apart = false;
    auto value = [&](UINT r) { return binary ? UINT64(area(rectangles[r % 4]) != 0) : area(rectangles[r % 4]); };
    auto draw = [&](const D3D12_RECT &rect) {
      list->RSSetScissorRects(1, &rect);
      list->DrawInstanced(3, 1, 0, 0);
    };
    auto count = [&](UINT q, UINT r) {
      list->BeginQuery(queries.Get(), type, q);
      draw(rectangles[r % 4]);
      list->EndQuery(queries.Get(), type, q);
    };
    auto resolve = [&](UINT q, UINT n, UINT word) {
      list->ResolveQueryData(queries.Get(), type, q, n, results.Get(), word * 8);
    };
    auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
      D3D12_RESOURCE_BARRIER barrier{};
      barrier.Transition = {results.Get(), 0, before, after};
      list->ResourceBarrier(1, &barrier);
    };
    auto clock = [&](UINT i) {
      list->EndQuery(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
      timed = true;
    };
    const std::pair<const char *, std::function<void()>> cases[] = {
        {"timestamps before and after resolves", [&] {
          clock(0);
          count(0, 1);
          clock(1);
          resolve(0, 1, 0);
          clock(2);
          count(1, 2);
          resolve(1, 1, 1);
          clock(3);
          draw(full);
          want[0] = value(1);
          want[1] = value(2);
        }},
        {"a timestamp between a binary result and a count, and one taken again after both", [&] {
          if (binary)
            return;
          clock(0);
          count(0, 1);
          clock(1);
          clock(3);
          list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0, 1, results.Get(), 0);
          clock(2);
          resolve(0, 1, 1);
          clock(3);
          apart = true;
          draw(full);
          want[0] = 1;
          want[1] = value(1);
        }},
        {"results side by side of queries that are not, and the other way around", [&] {
          for (UINT q = 0; q < 4; q++)
            count(q, q);
          resolve(0, 1, 0);
          resolve(2, 1, 1);
          resolve(3, 1, 3);
          resolve(1, 1, 4);
          resolve(2, 2, 5);
          want[0] = value(0);
          want[1] = want[5] = value(2);
          want[3] = want[6] = value(3);
          want[4] = value(1);
        }},
        {"a predicate read from a result after a barrier", [&] {
          if (!gpu_reads)
            return;
          count(0, 3);
          resolve(0, 1, 0);
          transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);
          list->SetPredication(results.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
          count(1, 0);
          list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
          transition(D3D12_RESOURCE_STATE_PREDICATION, D3D12_RESOURCE_STATE_COPY_DEST);
          resolve(1, 1, 1);
          want[0] = want[1] = 0;
        }},
        {"each query resolved as it ends", [&] {
          for (UINT q = 0; q < Queries; q++) {
            count(q, q);
            resolve(q, 1, q + 1);
            want[q + 1] = value(q);
          }
        }},
        {"one query used again after each resolve", [&] {
          for (UINT i = 0; i < 8; i++) {
            count(5, i);
            resolve(5, 1, 2 * i);
            want[2 * i] = value(i);
          }
        }},
        {"a query ended again after another's resolve summed it", [&] {
          count(0, 1);
          count(1, 2);
          resolve(1, 1, 1);
          count(0, 3);
          resolve(0, 2, 4);
          want[1] = want[5] = value(2);
          want[4] = value(3);
        }},
        {"a range resolved, then a query inside it used again", [&] {
          for (UINT q = 0; q < 8; q++)
            count(q, q);
          resolve(0, 8, 0);
          count(3, 0);
          resolve(3, 1, 20);
          for (UINT q = 0; q < 8; q++)
            want[q] = value(q);
          want[20] = value(0);
        }},
        {"resolves over the same bytes: the last one stays", [&] {
          for (UINT q = 0; q < 4; q++)
            count(q, q);
          resolve(0, 4, 0);
          resolve(3, 1, 0);
          resolve(0, 2, 2);
          want[0] = value(3);
          want[1] = value(1);
          want[2] = value(0);
          want[3] = value(1);
        }},
        {"a binary result over the count of the same query", [&] {
          count(0, 1);
          resolve(0, 1, 0);
          list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0, 1, results.Get(), 0);
          draw(full);
          want[0] = 1;
        }},
        {"a copy over a result, to a buffer a barrier left in COPY_DEST before the pass", [&] {
          if (!gpu_reads)
            return;
          transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);
          transition(D3D12_RESOURCE_STATE_PREDICATION, D3D12_RESOURCE_STATE_COPY_DEST);
          count(0, 0);
          resolve(0, 1, 0);
          draw(full);
          list->CopyBufferRegion(results.Get(), 0, seed.Get(), 0, 8);
          draw(full);
          want[0] = copied;
        }},
        {"a copy over a result, and a result over a copy", [&] {
          count(0, 0);
          resolve(0, 1, 0);
          resolve(0, 1, 1);
          list->CopyBufferRegion(results.Get(), 0, seed.Get(), 0, 8);
          draw(full);
          list->CopyBufferRegion(results.Get(), 16, seed.Get(), 0, 8);
          draw(full);
          count(1, 1);
          resolve(1, 1, 2);
          want[0] = copied;
          want[1] = value(0);
          want[2] = value(1);
        }},
        {"an immediate write over a result", [&] {
          count(0, 0);
          resolve(0, 1, 0);
          D3D12_WRITEBUFFERIMMEDIATE_PARAMETER words[] = {{results->GetGPUVirtualAddress(), 7},
                                                          {results->GetGPUVirtualAddress() + 4, 9}};
          list2->WriteBufferImmediate(2, words, nullptr);
          want[0] = UINT64(9) << 32 | 7;
        }},
        {"a query that goes on across the resolves of others", [&] {
          list->BeginQuery(queries.Get(), type, 60);
          UINT64 total = 0;
          for (UINT q = 0; q < 6; q++) {
            count(q, q);
            resolve(q, 1, q);
            want[q] = value(q);
            total += area(rectangles[q % 4]);
          }
          list->EndQuery(queries.Get(), type, 60);
          resolve(60, 1, 70);
          want[70] = binary ? 1 : total;
        }},
        {"resolves on both sides of a target change", [&] {
          count(0, 0);
          resolve(0, 1, 0);
          list->OMSetRenderTargets(1, &handles[1], FALSE, nullptr);
          count(0, 1);
          resolve(0, 1, 1);
          list->OMSetRenderTargets(1, &handles[0], FALSE, nullptr);
          count(0, 3);
          resolve(0, 1, 2);
          want[0] = value(0);
          want[1] = value(1);
          want[2] = value(3);
        }},
        {"empty queries between draws", [&] {
          draw(full);
          for (UINT q = 0; q < 3; q++) {
            list->BeginQuery(queries.Get(), type, q);
            list->EndQuery(queries.Get(), type, q);
            resolve(q, 1, q);
            draw(full);
            want[q] = 0;
          }
        }},
    };
    for (auto &[name, record] : cases) {
      step("%s, %s heap: %s", binary ? "binary" : "precise", gpu_reads ? "custom" : "readback", name);
      std::fill(want.begin(), want.end(), sentinel);
      HRESULT hr = allocator->Reset();
      if (SUCCEEDED(hr))
        hr = list->Reset(allocator.Get(), pso.Get());
      if (SUCCEEDED(hr))
        hr = forget(results.Get());
      if (!expect(SUCCEEDED(hr), "list or result buffer could not be reset: %08lx", hr))
        return verdict();
      list->SetGraphicsRootSignature(rs.Get());
      list->RSSetViewports(1, &viewport);
      list->OMSetRenderTargets(1, &handles[0], FALSE, nullptr);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      timed = apart = false;
      record();
      if (timed)
        list->ResolveQueryData(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, Clocks, times.Get(), 0);
      hr = submit(device.Get(), queue.Get(), list.Get());
      if (!expect(SUCCEEDED(hr), "submission: %08lx", hr))
        return verdict();
      const UINT64 *got;
      hr = results->Map(0, nullptr, (void **)&got);
      if (!expect(SUCCEEDED(hr), "result map: %08lx", hr))
        return verdict();
      for (UINT i = 0; i < Words; i++)
        expect(got[i] == want[i], "word %u: %llu, want %llu", i, got[i], want[i]);
      results->Unmap(0, nullptr);
      if (!timed)
        continue;
      hr = times->Map(0, nullptr, (void **)&got);
      if (!expect(SUCCEEDED(hr), "timestamp map: %08lx", hr))
        return verdict();
      expect(got[0] < got[1] && got[1] < got[2] && got[2] + apart <= got[3], "timestamps %llu, then %lld, %lld and %lld later",
             got[0], got[1] - got[0], got[2] - got[1], got[3] - got[2]);
      times->Unmap(0, nullptr);
    }
  }
  return verdict();
}
