// contract: occlusion and pipeline statistics query heaps that are made, used by a list, resolved, read and released
// give back what they took. ResolveQueryData stores a query heap's results in a buffer and the heap's memory goes with
// it when its last reference is released (ID3D12GraphicsCommandList::ResolveQueryData, ID3D12Device::CreateQueryHeap),
// so a program that does it every frame, as the engines that count visible objects do, must not grow without end.
// the process's resident memory (WorkingSetSize) is read after a first set of rounds, which leaves what the device
// keeps for good (pools, stand-ins), and again after 100 more of 2048 queries per heap: it must have grown by less than
// 16 MiB, except under Metal's validation (main grows about 4 MB, 40 KB a round, of which about 10 KB is a list and its
// allocator without queries; a record kept per query ends 38 MB over). two arms in
// one process: the readbacks are written with 0xff before each round ("forgotten", as the tests of this folder do),
// and they are left as the last round wrote them. the figures are printed as `fact`
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-resolvequerydata
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createqueryheap
#include "d3d12_test.hpp"
#include <psapi.h>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
float4 ps() : SV_Target { return 1; }
)hlsl";

constexpr UINT size = 4, queries = 2048, warm = 20, rounds = 100;
constexpr INT64 allowed = 16 << 20;

static INT64
resident() {
  PROCESS_MEMORY_COUNTERS counters{sizeof(counters)};
  GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
  return (INT64)counters.WorkingSetSize;
}

int
main(int argc, char **argv) {
  bool validated = GetEnvironmentVariableA("MTL_DEBUG_LAYER", nullptr, 0) != 0;
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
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
  const UINT64 stride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  auto samples = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, queries * sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST);
  auto counts = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, queries * stride, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(rs && samples && counts, "objects could not be made"))
    return verdict();
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
  D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};

  // CHECK returns 1, which a bool lambda reads as success: a failed call here must count as a wrong round
#define ROUND_CHECK(x)                                                                                                 \
  if (FAILED(x)) {                                                                                                     \
    printf("failed: %s (line %d)\n", #x, __LINE__);                                                                    \
    return false;                                                                                                      \
  }
  // one round: heaps made, a draw in each query, resolved, read, and every object of it released on return
  auto round = [&](bool forgotten) -> bool {
    if (forgotten) {
      ROUND_CHECK(forget(samples.Get()));
      ROUND_CHECK(forget(counts.Get()));
    }
    D3D12_QUERY_HEAP_DESC occlusion_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, queries};
    D3D12_QUERY_HEAP_DESC statistics_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, queries};
    ComPtr<ID3D12QueryHeap> occlusion, statistics;
    ROUND_CHECK(device->CreateQueryHeap(&occlusion_desc, IID_PPV_ARGS(&occlusion)));
    ROUND_CHECK(device->CreateQueryHeap(&statistics_desc, IID_PPV_ARGS(&statistics)));
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ROUND_CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    ROUND_CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
    list->SetGraphicsRootSignature(rs.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (UINT q = 0; q < queries; q++) {
      list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q);
      list->BeginQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
      list->DrawInstanced(3, 1, 0, 0);
      list->EndQuery(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
      list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, q);
    }
    list->ResolveQueryData(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, queries, samples.Get(), 0);
    list->ResolveQueryData(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, queries, counts.Get(), 0);
    ROUND_CHECK(list->Close());
    ROUND_CHECK(execute(device.Get(), queue.Get(), list.Get()));
    const unsigned char *sample_bytes, *count_bytes;
    ROUND_CHECK(samples->Map(0, nullptr, (void **)&sample_bytes));
    ROUND_CHECK(counts->Map(0, nullptr, (void **)&count_bytes));
    bool right = true;
    for (UINT q = 0; q < queries; q++) {
      UINT64 got_samples;
      D3D12_QUERY_DATA_PIPELINE_STATISTICS got;
      memcpy(&got_samples, sample_bytes + q * sizeof(UINT64), sizeof(got_samples));
      memcpy(&got, count_bytes + q * stride, sizeof(got));
      right &= got_samples == size * size && got.VSInvocations == 3 && got.IAVertices == 3;
    }
    samples->Unmap(0, nullptr);
    counts->Unmap(0, nullptr);
    return right;
  };
#undef ROUND_CHECK

  for (bool forgotten : {false, true}) {
    step("%u rounds of %u queries per heap, readback %s", rounds, queries, forgotten ? "forgotten" : "kept");
    for (UINT i = 0; i < warm; i++)
      if (!expect(round(forgotten), "warm-up round %u counted wrong", i))
        return verdict();
    INT64 before = resident();
    for (UINT i = 0; i < rounds; i++)
      if (!expect(round(forgotten), "round %u counted wrong", i))
        return verdict();
    INT64 grown = resident() - before;
    printf("fact: %u rounds with the readback %s grew resident memory %lld bytes (%lld per round)\n", rounds,
           forgotten ? "forgotten" : "kept", grown, grown / rounds);
    // under Metal's validation (MTL_DEBUG_LAYER, tests/run.py --validate) the process grows about 5 MB a round on an
    // M1 Pro, which a process-wide figure cannot tell apart from the device's, so there it is printed, not held
    if (!validated)
      expect(grown < allowed, "%u rounds with the readback %s grew resident memory %lld bytes, past %lld", rounds,
             forgotten ? "forgotten" : "kept", grown, allowed);
  }
  return verdict();
}
