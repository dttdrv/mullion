// contract: NVAPI's Reflex calls pace a Direct3D 12 game on Metal (Metal Reflex, winemetal_latency.c), as they pace
// a Direct3D 11 one (nvapi_reflex.cpp, where the calls are quoted). each frame is a dispatch of several milliseconds
// and a Present at sync interval 0: without the mode a game limited by the GPU has frames in flight when a frame
// begins; with it and a sleep at each frame's start it has fewer, at the frame rate the GPU gives.
#include "../d3d12/d3d12_test.hpp"
#include <dxgi1_4.h>
#include <thread>
#define __NVAPI_EMPTY_SAL
#include "nvapi.h"
#include "nvapi_interface.h"
#undef __NVAPI_EMPTY_SAL
#include "winemetal.h"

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

template <typename F>
static F
function(FARPROC query, const char *name) {
  for (auto &entry : nvapi_interface_table)
    if (!strcmp(entry.func, name))
      return (F)((void *(__cdecl *)(NvU32))query)(entry.id);
  return nullptr;
}

static double
seconds() {
  LARGE_INTEGER now, frequency;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&frequency);
  return double(now.QuadPart) / frequency.QuadPart;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  auto cs = compiler.compile(hlsl, "cs", "cs");
  if (cs.empty())
    return printf("failed: HLSL did not compile\n"), 1;
  std::thread([] {
    Sleep(120000);
    printf("failed: did not finish within 120 s\n");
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

  WNDCLASSA wc{0, DefWindowProcA, 0, 0, GetModuleHandleA(nullptr), nullptr, nullptr, nullptr, nullptr, "nvapi_reflex12"};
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
  auto event = CreateEventA(nullptr, FALSE, FALSE, nullptr);

  // a list of its own for each frame in a ring longer than the three frames a swap chain queues
  const UINT ring = 8;
  ComPtr<ID3D12CommandAllocator> allocators[ring];
  ComPtr<ID3D12GraphicsCommandList> lists[ring];
  UINT64 ring_frame[ring]{};
  for (UINT i = 0; i < ring; i++) {
    CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocators[i])));
    CHECK(device->CreateCommandList(0, queue_desc.Type, allocators[i].Get(), pso.Get(), IID_PPV_ARGS(&lists[i])));
    CHECK(lists[i]->Close());
  }
  UINT iterations = 1u << 16;
  UINT64 frame = 0;
  // a frame: its dispatch, its fence value and, when `shown`, its Present
  auto make = [&](bool shown) -> HRESULT {
    HRESULT hr;
    UINT slot = ++frame % ring;
    if (fence->GetCompletedValue() < ring_frame[slot]) {
      if (FAILED(hr = fence->SetEventOnCompletion(ring_frame[slot], event)))
        return hr;
      WaitForSingleObject(event, INFINITE);
    }
    ring_frame[slot] = frame;
    auto &list = lists[slot];
    if (FAILED(hr = allocators[slot]->Reset()) || FAILED(hr = list->Reset(allocators[slot].Get(), pso.Get())))
      return hr;
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootUnorderedAccessView(0, values->GetGPUVirtualAddress());
    list->SetComputeRoot32BitConstant(1, iterations, 0);
    list->Dispatch(threads / 64, 1, 1);
    if (FAILED(hr = list->Close()))
      return hr;
    ID3D12CommandList *run = list.Get();
    queue->ExecuteCommandLists(1, &run);
    if (FAILED(hr = queue->Signal(fence.Get(), frame)))
      return hr;
    return shown ? swapchain->Present(0, 0) : S_OK;
  };
  auto drain = [&]() -> HRESULT {
    HRESULT hr = fence->SetEventOnCompletion(frame, event);
    if (SUCCEEDED(hr))
      WaitForSingleObject(event, INFINITE);
    return hr;
  };

  step("a frame of about 8 ms on this GPU");
  double took = 0;
  for (int i = 0; i < 16; i++) {
    double began = seconds();
    CHECK(make(false));
    CHECK(drain());
    took = seconds() - began;
    if (took > 0.006 && took < 0.012)
      break;
    double scale = 0.008 / (took > 0.0002 ? took : 0.0002);
    iterations = UINT(iterations * (scale > 8 ? 8 : scale < 0.125 ? 0.125 : scale)) + 1;
  }
  printf("iterations %u, frame %.2f ms\n", iterations, took * 1000);
  if (!expect(took > 0.003 && took < 0.03, "no frame of a known length: %.2f ms", took * 1000))
    return verdict();

  step("NVAPI's Reflex functions");
  auto nvapi = LoadLibraryA("nvapi64.dll");
  auto query = nvapi ? GetProcAddress(nvapi, "nvapi_QueryInterface") : nullptr;
  if (!expect(query, "nvapi64.dll does not load: %lu", GetLastError()))
    return verdict();
  auto initialize = function<NvAPI_Status(__cdecl *)()>(query, "NvAPI_Initialize");
  auto set_mode = function<NvAPI_Status(__cdecl *)(IUnknown *, NV_SET_SLEEP_MODE_PARAMS *)>(query, "NvAPI_D3D_SetSleepMode");
  auto sleep = function<NvAPI_Status(__cdecl *)(IUnknown *)>(query, "NvAPI_D3D_Sleep");
  if (!expect(initialize && set_mode && sleep, "NVAPI lacks a Reflex function"))
    return verdict();
  expect(initialize() == NVAPI_OK, "NvAPI_Initialize fails");

  struct Run {
    double fps, in_flight;
  };
  bool failed = false;
  auto run = [&](unsigned frames) {
    double began = 0, in_flight = 0;
    unsigned counted = 0;
    for (unsigned i = 0; i < frames && !failed; i++) {
      MSG message;
      while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageA(&message);
      expect(sleep(device.Get()) == NVAPI_OK, "NvAPI_D3D_Sleep fails");
      if (i == frames / 3)
        began = seconds();
      if (i >= frames / 3) {
        WMTLatencyStatistics statistics{};
        WMTLatencyGetStatistics(&statistics);
        in_flight += statistics.in_flight;
        counted++;
      }
      failed = !expect(SUCCEEDED(make(true)), "a frame fails");
    }
    return Run{counted / (seconds() - began), counted ? in_flight / counted : 0};
  };
  auto mode = [&](bool low_latency, unsigned interval) {
    NV_SET_SLEEP_MODE_PARAMS params{};
    params.version = NV_SET_SLEEP_MODE_PARAMS_VER1;
    params.bLowLatencyMode = low_latency;
    params.minimumIntervalUs = interval;
    expect(set_mode(device.Get(), &params) == NVAPI_OK, "NvAPI_D3D_SetSleepMode fails");
  };

  step("the mode off: the game runs ahead of the GPU");
  mode(false, 0);
  auto off = run(150);
  printf("off: %.1f fps, %.2f frames in flight\n", off.fps, off.in_flight);
  expect(off.in_flight >= 1.5, "a GPU-limited game has %.2f frames in flight", off.in_flight);

  step("the low latency mode: a frame begins as the GPU becomes free");
  mode(true, 0);
  auto on = run(150);
  printf("on: %.1f fps, %.2f frames in flight\n", on.fps, on.in_flight);
  expect(on.in_flight <= 1.25 && on.in_flight <= off.in_flight - 0.75, "the mode leaves %.2f frames in flight, %.2f without it",
         on.in_flight, off.in_flight);
  expect(on.fps >= off.fps * 0.8, "the mode costs frame rate: %.1f fps, %.1f without it", on.fps, off.fps);

  step("a minimum interval limits the frame rate");
  mode(false, 33333);
  auto limited = run(60);
  printf("limited: %.1f fps\n", limited.fps);
  expect(limited.fps > 27 && limited.fps < 31, "a 33333 us interval gives %.1f fps", limited.fps);

  mode(false, 0);
  step("drain");
  CHECK(drain());
  CloseHandle(event);
  swapchain = nullptr;
  queue = nullptr;
  DestroyWindow(window);
  return verdict();
}
