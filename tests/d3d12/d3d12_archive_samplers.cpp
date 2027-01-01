// contract: what a program's samplers asked of its pipelines in one run is known to the next run from the start, so a
// pipeline made before any sampler is the one the archive holds, not another that a sampler then replaces. an
// anisotropic sampler with a level of detail bias needs a path in the shaders (SM50_SHADER_FLAG_NO_ANISO_BIAS), which
// pipelines leave out until a sampler needs it (MTLD3D12PipelineState::left_out), and is in the name the archive keeps
// them by. every step is a process of its own (`child <step> <cache folder>`), so nothing a process keeps in memory
// carries what the store does not:
// - `record` makes the sampler, then the pipeline, and draws with it (MULLION_SHADER_CACHE_PATH);
// - `replay` starts on the cache `record` left and makes the pipeline first, as a replay of the recorded pipelines
//   does (MULLION_PIPELINE_REPLAY), then the sampler: its draw makes one Metal pipeline, the archive's;
// - `cold` does what `replay` does on a cache of its own that nothing wrote: no sampler is known when its pipeline is
//   made, so its draw makes more than one: the pipeline without the path is not the one the sampler needs.
// - `late` draws with a plain sampler, then makes the biased one. `reuse` draws the same pipeline with
//   the plain sampler without recompiling, then must upgrade when the biased sampler actually appears.
// the creations are the bridge's call counts (WMTDiagTakeCalls)
#include "d3d12_test.hpp"
#include "../../src/winemetal/winemetal.h"
#include <cstring>
#include <thread>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
Texture2D<float> t : register(t0);
SamplerState s : register(s0);
uint ps() : SV_Target { return 7 + uint(t.Sample(s, float2(0.5, 0.5))); }
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (vs.empty() || ps.empty())
    return printf("failed: HLSL did not compile\n"), 1;
  char temporary[MAX_PATH], directory[MAX_PATH], exe[MAX_PATH];
  GetModuleFileNameA(nullptr, exe, sizeof(exe));
  auto unix_name = (char *(__cdecl *)(const WCHAR *))GetProcAddress(GetModuleHandleA("kernel32"), "wine_get_unix_file_name");
  auto unix_path = [&](const std::string &path) {
    WCHAR wide[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, wide, MAX_PATH);
    return std::string(unix_name(wide));
  };

  if (!(argc > 4 && !strcmp(argv[2], "child"))) {
    GetTempPathA(sizeof(temporary), temporary);
    if (!temporary_directory(temporary, "as", directory))
      return printf("failed: no temporary directory\n"), 1;
    auto run = [&](const char *step, const char *cache) -> DWORD {
      std::string command = std::string("\"") + exe + "\" " + (argc > 1 ? argv[1] : "dxil") + " child " + step + " \"" +
                            directory + "\\" + cache + "\"";
      STARTUPINFOA startup{sizeof(startup)};
      PROCESS_INFORMATION process{};
      if (!CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
        return ~0u;
      DWORD status = ~0u;
      if (WaitForSingleObject(process.hProcess, 120000) != WAIT_OBJECT_0)
        TerminateProcess(process.hProcess, ~0u), WaitForSingleObject(process.hProcess, 60000);
      GetExitCodeProcess(process.hProcess, &status);
      CloseHandle(process.hThread), CloseHandle(process.hProcess);
      return status;
    };
    step("a process records the sampler, then the pipeline");
    if (!expect(!run("record", "warm"), "the recording process"))
      return verdict();
    step("a later process replays the pipeline before the sampler");
    expect(!run("replay", "warm"), "the replaying process");
    step("a process on a cache nothing wrote does the same");
    expect(!run("cold", "cold"), "the process on a cold cache");
    step("the sampler history grew after a pipeline was archived");
    if (expect(!run("late", "mixed"), "the process with a late sampler"))
      expect(!run("reuse", "mixed"), "the process reusing the earlier variant");
    return verdict();
  }

  const std::string role = argv[3];
  CreateDirectoryA(argv[4], nullptr);
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "1");
  SetEnvironmentVariableA("MULLION_SHADER_CACHE_PATH", unix_path(argv[4]).c_str());

  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12RootSignature> rs;
  ComPtr<ID3D12Resource> target, readback;
  ComPtr<ID3D12DescriptorHeap> rtvs, views, samplers;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2, 1, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT row;
  // a device and what the draws need of it
  auto start = [&] {
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
      return false;
    // version 1.1: the sampler is written before its table is set
    D3D12_DESCRIPTOR_RANGE1 ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1}};
    D3D12_ROOT_PARAMETER1 params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                       {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}};
    params[0].DescriptorTable = {1, &ranges[0]};
    params[1].DescriptorTable = {1, &ranges[1]};
    rs = root_signature1(device.Get(), {2, params});
    D3D12_DESCRIPTOR_HEAP_DESC view_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
        sampler_desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&views))) ||
        FAILED(device->CreateDescriptorHeap(&sampler_desc, IID_PPV_ARGS(&samplers))))
      return false;
    // no texture: it reads 0
    D3D12_SHADER_RESOURCE_VIEW_DESC none{DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D,
                                         D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    none.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(nullptr, &none, views->GetCPUDescriptorHandleForHeapStart());
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc,
                                               D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target))) ||
        FAILED(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs))))
      return false;
    device->CreateRenderTargetView(target.Get(), nullptr, rtvs->GetCPUDescriptorHandleForHeapStart());
    UINT64 size;
    device->GetCopyableFootprints(&target_desc, 0, 1, 0, &row, nullptr, nullptr, &size);
    readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    return rs && readback && SUCCEEDED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) &&
           SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
           SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&list))) &&
           SUCCEEDED(list->Close());
  };
  auto sampler = [&](bool biased = true) {
    D3D12_SAMPLER_DESC desc{D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                            D3D12_TEXTURE_ADDRESS_MODE_WRAP, -1, 16, D3D12_COMPARISON_FUNC_NEVER, {}, 0, D3D12_FLOAT32_MAX};
    if (!biased)
      desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT, desc.MipLODBias = 0;
    device->CreateSampler(&desc, samplers->GetCPUDescriptorHandleForHeapStart());
  };
  auto pipeline = [&] {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.pRootSignature = rs.Get(), .VS = bytecode(vs), .PS = bytecode(ps)};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> made;
    expect(SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made))), "the pipeline created");
    return made;
  };
  // what the target holds after a draw with the pipeline: ~0 when a call failed
  auto draw = [&](ID3D12PipelineState *drawn) {
    if (!drawn || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), drawn)))
      return ~0u;
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->SetGraphicsRootSignature(rs.Get());
    ID3D12DescriptorHeap *heaps[] = {views.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(1, samplers->GetGPUDescriptorHandleForHeapStart());
    D3D12_VIEWPORT viewport{0, 0, 2, 1, 0, 1};
    D3D12_RECT scissor{0, 0, 2, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.PlacedFootprint = row;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    UINT *got;
    if (FAILED(submit(device.Get(), queue.Get(), list.Get())) || FAILED(readback->Map(0, nullptr, (void **)&got)))
      return ~0u;
    UINT value = got[0];
    readback->Unmap(0, nullptr);
    return value;
  };

  if (!start())
    return printf("failed: no device\n"), 1;
  if (role == "record") {
    sampler();
    auto held = pipeline();
    expect(draw(held.Get()) == 7, "the recording process's draw");
    return verdict();
  }

  auto winemetal = GetModuleHandleA("winemetal.dll");
  ((decltype(&WMTDiagTimeCalls))GetProcAddress(winemetal, "WMTDiagTimeCalls"))();
  auto totals = (decltype(&WMTDiagTakeCalls))GetProcAddress(winemetal, "WMTDiagTakeCalls");
  if (role == "late" || role == "reuse") {
    auto conversions = [&] {
      WMTDiagCall calls[WMTUnixCallCount]{};
      totals(calls, WMTUnixCallCount);
      for (auto &[count, ticks, name] : calls)
        if (name && !strcmp(name, "SM50Compile"))
          return count;
      return uint64_t(0);
    };
    sampler(false);
    conversions();
    auto held = pipeline();
    expect(draw(held.Get()) == 7, "draw with the original sampler");
    auto count = conversions();
    if (role == "reuse")
      expect(!count, "%llu shader conversions for an archived variant", (unsigned long long)count);
    sampler();
    if (role == "reuse") {
      expect(draw(held.Get()) == 7, "draw after the new sampler");
      expect(conversions() > 0, "the new sampler requires the wider variant");
    }
    return verdict();
  }
  // the Metal pipelines made since the last count
  auto made = [&] {
    static WMTDiagCall calls[WMTUnixCallCount];
    totals(calls, WMTUnixCallCount);
    uint64_t count = 0;
    for (auto &[number, ticks, name] : calls)
      if (name && !strcmp(name, "MTLDevice_newRenderPipelineState"))
        count += number;
    return count;
  };
  made();
  auto held = pipeline();
  // what its creation put on the compile threads has ended well before the sampler comes
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  sampler();
  expect(draw(held.Get()) == 7, "the %s process's draw", role.c_str());
  auto count = made();
  if (role == "cold")
    expect(count > 1, "%llu Metal pipelines made on a cold cache, want more than the archive's one: the pipeline made "
           "before the sampler is not the one it needs", (unsigned long long)count);
  else
    expect(count == 1, "%llu Metal pipelines made for it, want the archive's one", (unsigned long long)count);
  return verdict();
}
