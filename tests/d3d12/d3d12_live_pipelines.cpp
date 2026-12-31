// contract: each CreateGraphicsPipelineState or CreateComputePipelineState gives the caller an independent
// ID3D12PipelineState. While those objects live, identical descriptions need only one Metal state (the
// bridge's creation counts). Changing the blend changes the render state, even with identical shaders.
#include "d3d12_test.hpp"
#include "../../src/winemetal/winemetal.h"
#include <atomic>
#include <map>
#include <thread>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
float4 ps() : SV_Target { return 1; }
[numthreads(1, 1, 1)] void cs() {}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps"),
       cs = compiler.compile(hlsl, "cs", "cs");
  // Count the calls made by creation itself. d3d12_deferred_pipelines exercises the worker path.
  SetEnvironmentVariableA("MULLION_SHADER_CACHE", "0");
  SetEnvironmentVariableA("MULLION_D3D12_DEFER_PIPELINES", "0");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto winemetal = GetModuleHandleA("winemetal.dll");
  ((decltype(&WMTDiagTimeCalls))GetProcAddress(winemetal, "WMTDiagTimeCalls"))();
  auto totals = (decltype(&WMTDiagTakeCalls))GetProcAddress(winemetal, "WMTDiagTakeCalls");
  auto rs = root_signature(device.Get(), {});

  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.pRootSignature = rs.Get(), .VS = bytecode(vs), .PS = bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = UINT_MAX;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.DepthStencilState = {TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  desc.SampleDesc.Count = 1;
  auto counted = [&] {
    static WMTDiagCall calls[WMTUnixCallCount];
    totals(calls, WMTUnixCallCount);
    std::map<std::string, uint64_t> named;
    for (auto &[count, ticks, name] : calls)
      if (name)
        named[name] += count;
    return named;
  };

  D3D12_COMPUTE_PIPELINE_STATE_DESC compute{rs.Get(), bytecode(cs)};
  constexpr size_t threads = 8;
  ComPtr<ID3D12PipelineState> graphics[threads], computed[threads];
  std::atomic<size_t> ready{0};
  std::vector<std::thread> pool;
  counted();
  for (size_t i = 0; i < threads; ++i)
    pool.emplace_back([&, i] {
      ++ready;
      while (ready < threads)
        std::this_thread::yield();
      device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&graphics[i]));
      device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&computed[i]));
    });
  for (auto &thread : pool)
    thread.join();
  auto calls = counted();
  for (auto name : {"MTLDevice_newRenderPipelineState", "MTLDevice_newComputePipelineState"})
    expect(calls[name] == 1, "%llu calls to %s for identical descriptions", (unsigned long long)calls[name], name);
  for (size_t i = 0; i < threads; ++i) {
    expect(graphics[i] && computed[i], "thread %zu created both pipelines", i);
    if (i)
      expect(graphics[i].Get() != graphics[0].Get() && computed[i].Get() != computed[0].Get(),
             "thread %zu got its own D3D12 states", i);
  }

  step("only a different blend compiles");
  ComPtr<ID3D12PipelineState> again, blended;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&again)));
  expect(!counted()["MTLDevice_newRenderPipelineState"], "reused while a pipeline is live");
  desc.BlendState.RenderTarget[0] = {TRUE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
                                     D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&blended)));
  expect(counted()["MTLDevice_newRenderPipelineState"] == 1, "new pipeline for a different blend");
  return verdict();
}
