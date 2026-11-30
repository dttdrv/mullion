// contract: without the frame latency waitable object, Present blocks while three frames are queued. "by default,
// there's a per-swap chain limit of three queued frames before DXGI starts to block in Present. This means that it
// blocks on the fourth Present call if there are currently three Present calls queued" (NVIDIA, Advanced API
// Performance: Swap Chains); "Without waitable object, the effective Maximum Frame Latency is 3" (Intel, Sample
// Application for Direct3D 12 Flip Model Swap Chains); IDXGIDevice1::SetMaximumFrameLatency: "The value defaults
// to 3". so once Present of frame i returns, frame i - 3 is no longer queued: its work, which the queue runs
// before its Present, is done. each frame here is a dispatch of several milliseconds, a fence signal of the frame's
// number and a Present at sync interval 0; a CPU that runs ahead finds the fence far behind.
#include "d3d12_test.hpp"
#include <dxgi1_4.h>
#include <thread>

static const char hlsl[] = R"hlsl(
RWStructuredBuffer<uint> values : register(u0);
cbuffer Work : register(b0) { uint iterations; };
[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
  uint x = values[id.x];
  for (uint i = 0; i < iterations; i++)
    x = x * 1664525u + 1013904223u;
  values[id.x] = x;
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  auto cs = compiler.compile(hlsl, "cs", "cs");
  if (cs.empty())
    return printf("failed: HLSL did not compile\n"), 1;
  std::thread([] {
    Sleep(60000);
    printf("failed: did not finish within 60 s\n");
    ExitProcess(1);
  }).detach();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER params[2] = {{D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[1].Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {2, params});
  D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{rs.Get(), bytecode(cs)};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&pso)));
  const UINT threads = 64 * 64;
  auto values = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, threads * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

  WNDCLASSA wc{0, DefWindowProcA, 0, 0, GetModuleHandleA(nullptr), nullptr, nullptr, nullptr, nullptr,
               "d3d12_present_latency"};
  RegisterClassA(&wc);
  auto window = CreateWindowA(wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 160, 160,
                              nullptr, nullptr, wc.hInstance, nullptr);
  if (!expect(window != nullptr, "could not create the window"))
    return verdict();
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<IDXGIFactory4> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  DXGI_SWAP_CHAIN_DESC1 desc{64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2};
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> swapchain;
  CHECK(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &swapchain));
  ComPtr<ID3D12Fence> fence;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

  const UINT frames = 12;
  std::vector<ComPtr<ID3D12CommandAllocator>> allocators(frames + 1);
  std::vector<ComPtr<ID3D12GraphicsCommandList>> lists(frames + 1);
  auto record = [&](UINT frame, UINT iterations) -> HRESULT {
    HRESULT hr;
    if (FAILED(hr = device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocators[frame]))) ||
        FAILED(hr = device->CreateCommandList(0, queue_desc.Type, allocators[frame].Get(), pso.Get(),
                                              IID_PPV_ARGS(&lists[frame]))))
      return hr;
    auto &list = lists[frame];
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootUnorderedAccessView(0, values->GetGPUVirtualAddress());
    list->SetComputeRoot32BitConstant(1, iterations, 0);
    list->Dispatch(threads / 64, 1, 1);
    return list->Close();
  };
  // a frame's dispatch of several milliseconds, measured on this GPU: what a frame takes is not this test's to know
  step("time a dispatch");
  UINT iterations = 1u << 16;
  for (;;) {
    CHECK(record(0, iterations));
    const ULONGLONG start = GetTickCount64();
    CHECK(execute(device.Get(), queue.Get(), lists[0].Get()));
    const ULONGLONG took = GetTickCount64() - start;
    if (took >= 8 || iterations >= 1u << 28)
      break;
    iterations <<= took < 2 ? 2 : 1;
  }
  printf("a frame's dispatch: %u iterations\n", iterations);

  for (UINT frame = 1; frame <= frames; frame++) {
    step("frame %u", frame);
    CHECK(record(frame, iterations));
    ID3D12CommandList *list = lists[frame].Get();
    queue->ExecuteCommandLists(1, &list);
    CHECK(queue->Signal(fence.Get(), frame));
    CHECK(swapchain->Present(0, 0));
    const UINT64 done = fence->GetCompletedValue();
    expect(done + 3 >= frame, "Present of frame %u returned with frame %llu done: more than three frames queued", frame,
           done);
  }
  step("drain");
  auto event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  CHECK(fence->SetEventOnCompletion(frames, event));
  WaitForSingleObject(event, INFINITE);
  CloseHandle(event);
  swapchain = nullptr;
  queue = nullptr;
  DestroyWindow(window);
  return verdict();
}
