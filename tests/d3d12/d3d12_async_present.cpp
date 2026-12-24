// D3D12 on a visible Metal window. IDXGISwapChain::Present, "Flip presentation model": interval zero can
// discard superseded frames. PresentCount identifies the original submission even across interval changes
// and buffer replacement. per-buffer queues must still advance presentation and return frame latency credits.
// https://learn.microsoft.com/windows/win32/direct3ddxgi/dxgi-flip-model
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizebuffers
// https://learn.microsoft.com/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiswapchain3-resizebuffers1
// https://learn.microsoft.com/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiswapchain3-getcurrentbackbufferindex
// https://learn.microsoft.com/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-getframelatencywaitableobject
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-getlastpresentcount
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-getframestatistics
// https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-signal
// GetFrameStatistics observes scanout where GDI cannot read the Metal view. the timing comparison tests
// Mullion's opt-in behaviour. DXGI specifies no minimum speedup.
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "d3d12_test.hpp"
#include <algorithm>
#include <chrono>
#include <dxgi1_4.h>
#include <numeric>
#include <vector>

static constexpr UINT burst = 180;

struct Result {
  double milliseconds;
  // carried from the control to the async child, separately for ordinary and waitable chains
  bool scanout[2];
};

struct DisplayTiming {
  UINT last = 0;
  double calls_ms = 0;
  UINT displayed = 0;
  LONGLONG qpc = 0;
  std::vector<double> intervals{};

  void
  sample(const DXGI_FRAME_STATISTICS &stats) {
    // a gap in submission IDs still gives us only one observed frame
    if (stats.PresentCount <= last)
      return;
    last = stats.PresentCount;
    displayed++;
    LONGLONG now = stats.SyncQPCTime.QuadPart;
    if (qpc > 0 && now > qpc)
      intervals.push_back(static_cast<double>(now - qpc));
    qpc = now;
  }

  void
  report() {
    printf(
        "%u Present calls in %.2f ms (%.2f Present calls/s), %u displayed frames observed", burst, calls_ms,
        burst * 1000.0 / calls_ms, displayed
    );
    LARGE_INTEGER frequency{};
    if (intervals.empty() || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) {
      printf(", display timing unavailable\n");
      return;
    }
    double ms_per_tick = 1000.0 / static_cast<double>(frequency.QuadPart);
    std::sort(intervals.begin(), intervals.end());
    size_t n = intervals.size();
    double mean = std::accumulate(intervals.begin(), intervals.end(), 0.0) * ms_per_tick / static_cast<double>(n);
    double median = (intervals[(n - 1) / 2] + intervals[n / 2]) * ms_per_tick / 2;
    printf(", %.2f displayed FPS, SyncQPCTime intervals mean %.2f ms, median %.2f ms\n", 1000.0 / mean, mean, median);
  }
};

struct Scanout {
  bool &active;
  DisplayTiming *timing = nullptr;
  UINT present = 0;

  bool
  poll(IDXGISwapChain *chain, UINT submitted) {
    DXGI_FRAME_STATISTICS stats{};
    HRESULT hr = chain->GetFrameStatistics(&stats);
    if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {
      present = 0;
      if (timing)
        timing->qpc = 0;
      return true;
    }
    if (!expect(hr == S_OK, "GetFrameStatistics returned %#lx", static_cast<DWORD>(hr)))
      return false;
    active = true;
    present = stats.PresentCount;
    if (timing)
      timing->sample(stats);
    return expect(present <= submitted, "displayed PresentCount %u exceeds submission %u", present, submitted);
  }
};

static void
pump() {
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    DispatchMessageW(&message);
}

static bool
waitForScanout(IDXGISwapChain *chain, UINT expected, Scanout &scanout, bool poll_first = true) {
  auto start = GetTickCount64();
  do {
    pump();
    if (poll_first && !scanout.poll(chain, expected))
      return false;
    if (scanout.present == expected || !scanout.active)
      return true;
    poll_first = true;
    Sleep(scanout.timing ? 1 : 10);
  } while (GetTickCount64() - start < 5000);
  return expect(false, "displayed PresentCount %u, expected submission %u", scanout.present, expected);
}

struct Presentation {
  static constexpr UINT buffers = 2;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queues[buffers];
  ComPtr<ID3D12Fence> fences[buffers];
  ComPtr<IDXGISwapChain3> chain;
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  UINT number = 0;
  bool multi = false;

  int
  create(HWND window, bool waitable) {
    CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    for (UINT i = 0; i < buffers; i++) {
      CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queues[i])));
      CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fences[i])));
    }
    ComPtr<IDXGIFactory4> factory;
    CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    desc.Width = 256;
    desc.Height = 128;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = buffers;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (waitable)
      desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> first;
    CHECK(factory->CreateSwapChainForHwnd(queues[0].Get(), window, &desc, nullptr, nullptr, &first));
    CHECK(first.As(&chain));

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = 1;
    CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
    CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
    CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
    CHECK(list->Close());
    return 0;
  }

  bool
  frames(UINT count, UINT interval, HANDLE latency = nullptr, Scanout *scanout = nullptr) {
    auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < count; i++) {
      pump();
      if (latency && !expect(WaitForSingleObject(latency, 5000) == WAIT_OBJECT_0, "no credit for frame %u", number))
        return false;
      UINT index = chain->GetCurrentBackBufferIndex();
      ComPtr<ID3D12Resource> back;
      if (!expect(index < desc.BufferCount, "invalid back buffer %u", index) ||
          !expect(chain->GetBuffer(index, IID_PPV_ARGS(&back)) == S_OK, "GetBuffer(%u) failed", index) ||
          !expect(list->Reset(allocator.Get(), nullptr) == S_OK, "command list reset failed"))
        return false;
      device->CreateRenderTargetView(back.Get(), nullptr, rtv);
      transition(list.Get(), back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
      const float color[] = {float(number % 2), float(number % 3) / 2, 0.25f, 1};
      list->ClearRenderTargetView(rtv, color, 0, nullptr);
      transition(list.Get(), back.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
      if (!expect(list->Close() == S_OK, "command list close failed"))
        return false;
      ID3D12CommandList *commands[] = {list.Get()};
      queues[multi ? index : 0]->ExecuteCommandLists(1, commands);
      HRESULT hr = chain->Present(interval, 0);
      if (!expect(hr == S_OK, "frame %u, Present(%u) returned %#lx", number, interval, static_cast<DWORD>(hr)))
        return false;
      if (!expect(chain->GetCurrentBackBufferIndex() == (index + 1) % buffers, "buffer %u did not rotate", index))
        return false;
      number++;
      if (scanout && !scanout->poll(chain.Get(), number))
        return false;
    }
    UINT accepted = 0;
    HRESULT hr = chain->GetLastPresentCount(&accepted);
    return expect(
        hr == S_OK && accepted == number, "GetLastPresentCount returned %#lx, %u of %u", static_cast<DWORD>(hr),
        accepted, number
    );
  }

  // reset the allocator only between batches, after all queues using it have finished
  bool
  complete(Scanout *scanout = nullptr) {
    for (UINT i = 0; i < (multi ? buffers : 1u); i++) {
      auto fence = fences[i].Get();
      if (!expect(queues[i]->Signal(fence, number) == S_OK, "queue %u failed to signal", i))
        return false;
      auto start = GetTickCount64();
      while (fence->GetCompletedValue() < number && GetTickCount64() - start < 5000) {
        pump();
        if (scanout && !scanout->poll(chain.Get(), number))
          return false;
        Sleep(1);
      }
      if (!expect(fence->GetCompletedValue() == number, "queue %u failed to complete frame %u", i, number))
        return false;
    }
    return expect(allocator->Reset() == S_OK, "allocator reset failed") &&
           expect(device->GetDeviceRemovedReason() == S_OK, "device removed after frame %u", number);
  }

  // an interval-zero burst can finish before WindowServer maps the window, dropping every frame
  bool
  mapWindow(bool &window_scanout, HANDLE latency = nullptr) {
    constexpr UINT attempts = 30;
    constexpr UINT budget_ms = 1000;
    Scanout scanout{window_scanout};
    auto start = GetTickCount64();
    for (UINT i = 1; i <= attempts && GetTickCount64() - start < budget_ms; i++) {
      if (!frames(1, 1, latency) || !complete())
        return false;
      // pace retries even when an unmapped window returns immediately from Present
      do {
        pump();
        if (!scanout.poll(chain.Get(), number))
          return false;
        if (window_scanout)
          return waitForScanout(chain.Get(), number, scanout, false);
        Sleep(1);
      } while (GetTickCount64() - start < i * budget_ms / attempts);
    }
    printf("frame statistics stayed disjoint, checking accepted presents and GPU fences\n");
    return true;
  }

  int
  exercise(bool waitable, Result &result) {
    bool window_scanout = false;
    auto phase = [&](UINT count, UINT interval, HANDLE latency = nullptr, DisplayTiming *timing = nullptr) {
      Scanout scanout{window_scanout, timing};
      DXGI_FRAME_STATISTICS before{};
      HRESULT hr = chain->GetFrameStatistics(&before);
      if (hr == S_OK)
        scanout.active = true;
      else if (scanout.active || hr != DXGI_ERROR_FRAME_STATISTICS_DISJOINT)
        return expect(false, "GetFrameStatistics before Present(%u) returned %#lx", interval, static_cast<DWORD>(hr));
      Scanout *samples = timing ? &scanout : nullptr;
      auto start = std::chrono::steady_clock::now();
      auto elapsed = [&] {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      };
      if (!frames(count, interval, latency, samples))
        return false;
      // keep the fence wait in the comparison, outside the Present call rate
      if (timing)
        timing->calls_ms = elapsed();
      if (!complete(samples))
        return false;
      if (timing)
        result.milliseconds = elapsed();
      return waitForScanout(chain.Get(), number, scanout);
    };

    if (waitable) {
      step("wait for the first frame, each subsequent frame and the final credit");
      HANDLE latency = chain->GetFrameLatencyWaitableObject();
      if (!expect(latency != nullptr, "missing frame latency handle"))
        return 1;
      bool ok = mapWindow(window_scanout, latency) && phase(32, 0, latency) &&
                expect(WaitForSingleObject(latency, 5000) == WAIT_OBJECT_0, "last frame did not return its credit");
      CloseHandle(latency);
      if (!ok)
        return 1;
      // use the credit just taken and release the chain before waiting for this frame
      step("release with a present pending");
      if (!frames(1, 0))
        return 1;
      chain.Reset();
      if (!complete())
        return 1;
    } else {
      step("map the window and warm up at interval zero");
      if (!mapWindow(window_scanout) || !phase(12, 0))
        return 1;
      step("%u rapid interval-zero frames followed by one interval-one frame", burst);
      DisplayTiming timing{number};
      timing.intervals.reserve(burst);
      if (!phase(burst, 0, nullptr, &timing) || !phase(1, 1))
        return 1;
      if (!expect(timing.calls_ms > 0, "missing Present call timing"))
        return 1;
      timing.report();
      if (!expect(result.milliseconds < 15000, "burst stalled for %.2f ms", result.milliseconds))
        return 1;

      step("switch from interval zero to one and back under load");
      if (!frames(8, 0) || !phase(4, 1) || !frames(2, 1) || !phase(16, 0))
        return 1;

      step("change color space after an interval-zero present and pause until scanout");
      constexpr auto default_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
      auto alternate = default_space;
      for (auto space : {DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020}) {
        UINT support = 0;
        CHECK(chain->CheckColorSpaceSupport(space, &support));
        if (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
          alternate = space;
          break;
        }
      }
      if (!expect(alternate != default_space, "no alternate color space supports presentation"))
        return 1;
      for (UINT round = 0; round < 6; round++) {
        auto next_space = round % 2 ? default_space : alternate;
        if (!frames(1 + round % 2, 0))
          return 1;
        CHECK(chain->SetColorSpace1(next_space));
        Scanout scanout{window_scanout};
        if (!complete() || !waitForScanout(chain.Get(), number, scanout))
          return 1;
      }

      step("a referenced buffer prevents resize and leaves the chain usable");
      ComPtr<ID3D12Resource> held;
      CHECK(chain->GetBuffer(0, IID_PPV_ARGS(&held)));
      if (!expect(
              chain->ResizeBuffers(0, 320, 192, DXGI_FORMAT_B8G8R8A8_UNORM, desc.Flags) == DXGI_ERROR_INVALID_CALL,
              "ResizeBuffers accepted a held buffer"
          ))
        return 1;
      held.Reset();

      step("resize after rendering, without waiting for scanout");
      for (auto format : {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM}) {
        UINT width = format == desc.Format ? 384 : 320;
        if (!frames(8, 0) || !complete())
          return 1;
        CHECK(chain->ResizeBuffers(0, width, 192, format, desc.Flags));
        DXGI_SWAP_CHAIN_DESC1 resized{};
        CHECK(chain->GetDesc1(&resized));
        if (!expect(
                resized.Width == width && resized.Height == 192 && resized.Format == format, "wrong size or format"
            ) ||
            !phase(12, 0))
          return 1;
      }

      step("assign each back buffer its own direct queue");
      UINT masks[buffers] = {1, 1};
      IUnknown *present[buffers] = {queues[0].Get(), queues[1].Get()};
      CHECK(chain->ResizeBuffers1(buffers, desc.Width, desc.Height, desc.Format, desc.Flags, masks, present));
      multi = true;
      if (!phase(32, 0) || !phase(1, 1))
        return 1;
      chain.Reset();
    }
    if (result.scanout[waitable]) {
      if (!expect(window_scanout, "only the sync control observed scanout (waitable %d)", waitable))
        return 1;
    } else {
      result.scanout[waitable] = window_scanout;
    }
    return expect(device->GetDeviceRemovedReason() == S_OK, "device removed during teardown") ? 0 : 1;
  }
};

static int
child(Result &result) {
  for (bool waitable : {true, false}) {
    step("create a visible flip discard window, waitable %d", waitable);
    // exercise spatial scaling where available, outside the timed comparison
    if (!expect(SetEnvironmentVariableA("MULLION_METALFX_SPATIAL_SWAPCHAIN", waitable ? "1" : "0"), "MetalFX setup"))
      return 1;
    HWND window = CreateWindowW(
        L"STATIC", L"d3d12_async_present", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 480, 320,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr
    );
    if (!expect(window != nullptr, "CreateWindow failed with %lu", GetLastError()))
      return 1;
    UpdateWindow(window);
    int status;
    {
      Presentation presentation;
      status = presentation.create(window, waitable);
      if (!status)
        status = presentation.exercise(waitable, result);
    }
    if (!expect(DestroyWindow(window), "DestroyWindow failed") || status)
      return 1;
  }
  return verdict();
}

static int
run(const char *mode, const std::string &mapping) {
  step("MULLION_ASYNC_PRESENT=%s overrides the opposite configuration", mode);
  if (!expect(
          SetEnvironmentVariableA("MULLION_ASYNC_PRESENT", mode) &&
              SetEnvironmentVariableA(
                  "MULLION_CONFIG", *mode == '1' ? "dxgi.asyncPresent=False" : "dxgi.asyncPresent=True"
              ),
          "could not set presentation mode"
      ))
    return 1;
  wchar_t exe[MAX_PATH];
  DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (!expect(length && length < MAX_PATH, "cannot resolve child executable"))
    return 1;
  std::wstring command = L"child " + std::wstring(mapping.begin(), mapping.end());
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!expect(
          CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
          "CreateProcess failed"
      ))
    return 1;
  CloseHandle(process.hThread);
  DWORD waited = WaitForSingleObject(process.hProcess, 120000);
  if (waited != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 5000);
  }
  DWORD status = 1;
  BOOL exited = GetExitCodeProcess(process.hProcess, &status);
  CloseHandle(process.hProcess);
  if (waited == WAIT_OBJECT_0 && exited && status == 77)
    return 77;
  if (!expect(waited == WAIT_OBJECT_0, "presentation or teardown timed out") ||
      !expect(exited && status == 0, "child exited with %#lx", status))
    return 1;
  return 0;
}

int
main(int argc, char **argv) {
  bool parent = argc == 1;
  std::string name = parent ? "mullion-d3d12-present-" + std::to_string(GetCurrentProcessId()) : argv[1];
  HANDLE mapping =
      parent ? CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Result), name.c_str())
             : OpenFileMappingA(FILE_MAP_WRITE, FALSE, name.c_str());
  if (!expect(mapping != nullptr, "cannot open timing mapping"))
    return verdict();
  auto shared = static_cast<Result *>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Result)));
  if (!expect(shared != nullptr, "cannot map results")) {
    CloseHandle(mapping);
    return verdict();
  }
  int status;
  if (parent) {
    *shared = {};
    status = run("0", name);
    double sync_ms = shared->milliseconds;
    if (!status) {
      shared->milliseconds = 0;
      status = run("1", name);
    }
    if (!status) {
      double async_ms = shared->milliseconds;
      printf("sync %.2f ms, async %.2f ms\n", sync_ms, async_ms);
      expect(sync_ms > 0 && async_ms > 0, "missing burst timing");
      // a locked display can still pace nextDrawable while suppressing every scanout notification
      if (sync_ms >= 200.0)
        expect(async_ms < sync_ms * 0.75, "async burst did not reduce presentation time by at least a quarter");
    }
    if (status != 77)
      status = verdict();
  } else {
    status = child(*shared);
  }
  UnmapViewOfFile(shared);
  CloseHandle(mapping);
  return status;
}
