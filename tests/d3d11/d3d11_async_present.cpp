// D3D11 flip model on a visible Metal window. IDXGISwapChain::Present, "Flip presentation model": interval zero
// may discard superseded frames. interval one, ResizeBuffers and the frame latency handle must still make progress.
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizebuffers
// https://learn.microsoft.com/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-getframelatencywaitableobject
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-getframestatistics
// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-getlastpresentcount
// https://learn.microsoft.com/windows/win32/api/d3d11/ne-d3d11-d3d11_query
// DXGI flip model frame synchronization uses PresentCount to identify the original submission.
// https://learn.microsoft.com/windows/win32/direct3ddxgi/dxgi-flip-model
// GetFrameStatistics observes a drawable actually shown. a Metal view's pixels cannot be read through GDI.
// the burst comparison is a Mullion performance check, not a DXGI timing guarantee.
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "d3d11_test.hpp"
#include <algorithm>
#include <chrono>
#include <dxgi1_4.h>
#include <numeric>
#include <vector>

static constexpr UINT burst = 180;

struct Result {
  double milliseconds;
  UINT displayed;
  // if the synchronous control saw scanout, the async child must see it on the same kind of chain
  bool scanout[2];
};

static void
pump() {
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    DispatchMessageW(&message);
}

static bool
accepted(IDXGISwapChain *chain, UINT number) {
  UINT count = 0;
  HRESULT hr = chain->GetLastPresentCount(&count);
  return expect(
      hr == S_OK && count == number, "GetLastPresentCount returned %#lx, %u of %u", static_cast<DWORD>(hr), count,
      number
  );
}

static bool
gpuComplete(ID3D11Device *device, ID3D11DeviceContext *context) {
  D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
  ComPtr<ID3D11Query> done;
  if (!expect(device->CreateQuery(&desc, &done) == S_OK, "could not create event query"))
    return false;
  context->End(done.Get());
  context->Flush();
  for (unsigned attempt = 0; attempt < 500; attempt++) {
    pump();
    BOOL finished = FALSE;
    HRESULT hr = context->GetData(done.Get(), &finished, sizeof(finished), D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr != S_FALSE)
      return expect(
          hr == S_OK && finished == TRUE, "event query returned %#lx, completed %d", static_cast<DWORD>(hr), finished
      );
    Sleep(10);
  }
  return expect(false, "GPU did not reach the event query");
}

struct Scanout {
  IDXGISwapChain *chain;
  bool &active;
  DXGI_FRAME_STATISTICS last{};
  UINT baseline = 0;
  UINT displayed = 0;
  std::vector<double> intervals{};

  bool
  sample(UINT submitted) {
    DXGI_FRAME_STATISTICS stats{};
    HRESULT hr = chain->GetFrameStatistics(&stats);
    if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT)
      return true;
    if (hr != S_OK)
      return expect(false, "GetFrameStatistics returned %#lx", static_cast<DWORD>(hr));
    active = true;
    if (!expect(
            stats.PresentCount >= last.PresentCount && stats.PresentCount <= submitted,
            "PresentCount %u outside [%u, %u]", stats.PresentCount, last.PresentCount, submitted
        ))
      return false;
    if (stats.PresentCount == last.PresentCount)
      return true;
    if (baseline && stats.PresentCount > baseline) {
      // polling can miss frames. a jump in present ID is still just one observed scanout
      displayed++;
      if (last.PresentCount >= baseline && last.SyncQPCTime.QuadPart > 0 &&
          stats.SyncQPCTime.QuadPart > last.SyncQPCTime.QuadPart)
        intervals.push_back(double(stats.SyncQPCTime.QuadPart - last.SyncQPCTime.QuadPart));
    }
    last = stats;
    return true;
  }

  bool
  waitForScanout(UINT expected, bool allow_disjoint) {
    if (!accepted(chain, expected))
      return false;
    const DWORD poll_ms = baseline ? 1 : 10;
    for (DWORD waited = 0; waited < 5000; waited += poll_ms) {
      pump();
      if (!sample(expected))
        return false;
      if (last.PresentCount == expected || (allow_disjoint && !active))
        return true;
      Sleep(poll_ms);
    }
    return expect(false, "PresentCount stayed at %u, expected submission %u", last.PresentCount, expected);
  }

  bool
  report(double milliseconds) {
    printf("%u Present calls in %.2f ms, %.2f Present calls/s\n", burst, milliseconds, 1000.0 * burst / milliseconds);
    if (intervals.empty()) {
      printf("%u displayed frames observed, displayed timing unavailable\n", displayed);
      return true;
    }
    LARGE_INTEGER frequency{};
    if (!expect(QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0, "no QPC frequency"))
      return false;
    double ms_per_tick = 1000.0 / frequency.QuadPart;
    std::sort(intervals.begin(), intervals.end());
    auto n = intervals.size();
    double mean = ms_per_tick * std::accumulate(intervals.begin(), intervals.end(), 0.0) / n;
    double median = ms_per_tick * (intervals[(n - 1) / 2] + intervals[n / 2]) / 2;
    printf(
        "%u displayed frames observed, %.2f displayed FPS, mean interval %.2f ms, median interval %.2f ms\n",
        displayed, 1000.0 / mean, mean, median
    );
    return true;
  }
};

static bool
exercise(HWND window, bool waitable, Result &result) {
  DXGI_SWAP_CHAIN_DESC desc{};
  desc.BufferDesc.Width = 320;
  desc.BufferDesc.Height = 200;
  desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.OutputWindow = window;
  desc.Windowed = TRUE;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  if (waitable)
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain> chain;
  HRESULT hr = D3D11CreateDeviceAndSwapChain(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &desc, &chain, &device, nullptr,
      &context
  );
  if (!expect(hr == S_OK, "create swap chain returned %#lx", static_cast<DWORD>(hr)))
    return false;

  UINT number = 0;
  bool window_scanout = false;
  Scanout scanout{chain.Get(), window_scanout};
  auto frames = [&](UINT count, UINT interval, HANDLE latency = nullptr) {
    ComPtr<ID3D11Texture2D> buffer;
    ComPtr<ID3D11RenderTargetView> view;
    if (!expect(chain->GetBuffer(0, IID_PPV_ARGS(&buffer)) == S_OK, "GetBuffer failed") ||
        !expect(device->CreateRenderTargetView(buffer.Get(), nullptr, &view) == S_OK, "CreateRenderTargetView failed"))
      return false;
    for (UINT i = 0; i < count; i++) {
      pump();
      if (latency && !expect(WaitForSingleObject(latency, 5000) == WAIT_OBJECT_0, "no credit for frame %u", number))
        return false;
      const float color[] = {float(number % 2), float(number % 3) / 2, 0.25f, 1};
      context->ClearRenderTargetView(view.Get(), color);
      hr = chain->Present(interval, 0);
      if (!expect(hr == S_OK, "frame %u, Present(%u) returned %#lx", number, interval, static_cast<DWORD>(hr)))
        return false;
      number++;
      if (scanout.baseline && !scanout.sample(number))
        return false;
    }
    return true;
  };

  auto mapWindow = [&](HANDLE latency = nullptr) {
    // WindowServer can drop an entire interval-zero burst while mapping the window
    const auto deadline = GetTickCount64() + 1000;
    for (UINT i = 0; i < 30 && GetTickCount64() < deadline; i++) {
      if (!frames(1, 1, latency))
        return false;
      Sleep(16);
      pump();
      if (!scanout.sample(number))
        return false;
      if (window_scanout)
        return scanout.waitForScanout(number, false);
    }
    // a locked or headless session can suppress scanout even on the synchronous path
    printf("frame statistics stayed disjoint, checking accepted presents and GPU completion\n");
    return accepted(chain.Get(), number);
  };
  auto complete = [&]() {
    return scanout.waitForScanout(number, true) && (scanout.active || gpuComplete(device.Get(), context.Get()));
  };
  auto phase = [&](UINT count, UINT interval, HANDLE latency = nullptr) {
    return frames(count, interval, latency) && complete();
  };

  if (waitable) {
    step("consume frame latency credits before the first and subsequent frames");
    ComPtr<IDXGISwapChain2> chain2;
    if (!expect(chain.As(&chain2) == S_OK, "no IDXGISwapChain2"))
      return false;
    HANDLE latency = chain2->GetFrameLatencyWaitableObject();
    if (!expect(latency != nullptr, "missing frame latency handle"))
      return false;
    bool ok = mapWindow(latency) && frames(1, 0, latency) && phase(32, 0, latency) &&
              expect(WaitForSingleObject(latency, 5000) == WAIT_OBJECT_0, "last frame did not return its credit");
    CloseHandle(latency);
    if (!ok)
      return false;
  } else {
    step("map the window and warm up at interval zero before timing the burst");
    if (!mapWindow() || !phase(12, 0))
      return false;

    step("%u rapid interval-zero frames", burst);
    // keep the baseline timestamp for the first interval, excluding the baseline frame from the burst
    scanout.baseline = number;
    scanout.intervals.reserve(burst);
    auto start = std::chrono::steady_clock::now();
    if (!frames(burst, 0))
      return false;
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!expect(result.milliseconds > 0 && result.milliseconds < 15000, "burst took %.2f ms", result.milliseconds))
      return false;
    if (!complete() || !scanout.report(result.milliseconds))
      return false;
    result.displayed = scanout.displayed;
    scanout.baseline = 0;

    step("check the first interval-one present ID after the burst");
    if (!phase(1, 1))
      return false;

    step("switch from interval zero to one under load");
    if (!frames(16, 0) || !phase(1, 1) || !phase(3, 1))
      return false;
    step("return to interval zero");
    if (!phase(16, 0))
      return false;

    step("change color space after interval-zero presents and pause for the last frame");
    ComPtr<IDXGISwapChain3> chain3;
    if (!expect(chain.As(&chain3) == S_OK, "no IDXGISwapChain3"))
      return false;
    constexpr auto original = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    auto alternate = original;
    for (auto space : {DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020}) {
      UINT support = 0;
      hr = chain3->CheckColorSpaceSupport(space, &support);
      if (!expect(hr == S_OK, "CheckColorSpaceSupport returned %#lx", static_cast<DWORD>(hr)))
        return false;
      if (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
        alternate = space;
        break;
      }
    }
    if (!expect(alternate != original, "no alternate color space supports presentation"))
      return false;
    // with two frames the last can still be queued while the worker presents the first
    for (UINT round = 0; round < 6; round++) {
      const auto next_space = round % 2 ? original : alternate;
      if (!frames(1 + round % 2, 0))
        return false;
      hr = chain3->SetColorSpace1(next_space);
      if (!expect(hr == S_OK, "SetColorSpace1 returned %#lx", static_cast<DWORD>(hr)) || !complete())
        return false;
    }

    step("refuse ResizeBuffers after interval-zero presents and pause for the last frame");
    // test failures checked after WaitUntilGPUIdle: oversized dimension, GDI_COMPATIBLE format mismatch,
    // and an internal back-buffer texture reference held by a deferred command list
    for (UINT round = 0; round < 4; round++) {
      if (!frames(1 + round % 2, 0))
        return false;
      if (round < 2) {
        hr = chain->ResizeBuffers(0, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION + 1, 256, DXGI_FORMAT_UNKNOWN, desc.Flags);
        if (!expect(hr == E_INVALIDARG, "oversized ResizeBuffers returned %#lx", static_cast<DWORD>(hr)))
          return false;
      } else {
        hr = chain->ResizeBuffers(
            0, 0, 0, DXGI_FORMAT_R16G16B16A16_FLOAT, desc.Flags | DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE
        );
        if (!expect(hr == DXGI_ERROR_INVALID_CALL, "GDI-incompatible ResizeBuffers returned %#lx", static_cast<DWORD>(hr)))
          return false;
      }
      if (!complete())
        return false;
    }
    {
      ComPtr<ID3D11DeviceContext> deferred;
      ComPtr<ID3D11CommandList> retained;
      if (!expect(device->CreateDeferredContext(0, &deferred) == S_OK, "CreateDeferredContext failed"))
        return false;
      {
        ComPtr<ID3D11Texture2D> back;
        ComPtr<ID3D11RenderTargetView> rtv;
        const float color[4] = {0.2f, 0.4f, 0.6f, 1.0f};
        if (!expect(chain->GetBuffer(0, IID_PPV_ARGS(&back)) == S_OK, "GetBuffer for deferred list failed") ||
            !expect(device->CreateRenderTargetView(back.Get(), nullptr, &rtv) == S_OK, "deferred RTV failed"))
          return false;
        deferred->ClearRenderTargetView(rtv.Get(), color);
        if (!expect(deferred->FinishCommandList(FALSE, &retained) == S_OK, "FinishCommandList failed"))
          return false;
      }
      deferred.Reset();
      for (UINT round = 0; round < 2; round++) {
        if (!frames(1 + round % 2, 0))
          return false;
        hr = chain->ResizeBuffers(0, 384, 256, DXGI_FORMAT_UNKNOWN, desc.Flags);
        if (!expect(
                hr == DXGI_ERROR_INVALID_CALL, "ResizeBuffers with retained command list returned %#lx",
                static_cast<DWORD>(hr)
            ) ||
            !complete())
          return false;
      }
    }

    step("resize in flight, change format and return to the first format");
    for (auto format : {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM}) {
      UINT width = format == desc.BufferDesc.Format ? 384 : 512;
      if (!frames(8, 0))
        return false;
      hr = chain->ResizeBuffers(0, width, 256, format, desc.Flags);
      if (!expect(hr == S_OK, "ResizeBuffers returned %#lx", static_cast<DWORD>(hr)))
        return false;
      DXGI_SWAP_CHAIN_DESC resized{};
      if (!expect(
              chain->GetDesc(&resized) == S_OK && resized.BufferDesc.Width == width &&
                  resized.BufferDesc.Height == 256 && resized.BufferDesc.Format == format,
              "wrong size or format after resize"
          ) ||
          !phase(12, 0))
        return false;
    }
    if (!frames(16, 0))
      return false;
  }
  if (!accepted(chain.Get(), number))
    return false;
  if (result.scanout[waitable]) {
    if (!expect(window_scanout, "only the synchronous control saw scanout, waitable %d", waitable))
      return false;
  } else {
    result.scanout[waitable] = window_scanout;
  }
  step("release the swap chain with work pending");
  chain.Reset();
  return expect(device->GetDeviceRemovedReason() == S_OK, "device removed during presentation");
}

static int
child(Result &result) {
  for (bool waitable : {false, true}) {
    step("create a visible flip discard window, waitable %d", waitable);
    HWND window = CreateWindowW(
        L"STATIC", L"d3d11_async_present", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 480, 320,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr
    );
    if (!expect(window != nullptr, "CreateWindow failed with %lu", GetLastError()))
      break;
    UpdateWindow(window);
    bool ok = exercise(window, waitable, result);
    expect(DestroyWindow(window), "DestroyWindow failed");
    if (!ok)
      break;
  }
  return verdict();
}

static bool
run(const char *mode, const std::string &mapping) {
  // set the option opposite to the environment, before loading Direct3D in the child
  step("MULLION_ASYNC_PRESENT=%s", mode);
  if (!expect(
          SetEnvironmentVariableA("MULLION_ASYNC_PRESENT", mode) &&
              SetEnvironmentVariableA(
                  "MULLION_CONFIG", *mode == '1' ? "dxgi.asyncPresent=False" : "dxgi.asyncPresent=True"
              ),
          "could not set presentation mode"
      ))
    return false;
  wchar_t exe[MAX_PATH];
  DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (!expect(length && length < MAX_PATH, "cannot resolve child executable"))
    return false;
  std::wstring command = L"child " + std::wstring(mapping.begin(), mapping.end());
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!expect(
          CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process),
          "CreateProcess failed"
      ))
    return false;
  CloseHandle(process.hThread);
  DWORD waited = WaitForSingleObject(process.hProcess, 120000);
  if (waited != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 5000);
  }
  DWORD status = 1;
  bool exited = GetExitCodeProcess(process.hProcess, &status);
  CloseHandle(process.hProcess);
  return expect(waited == WAIT_OBJECT_0, "presentation or teardown timed out") &&
         expect(exited && !status, "child exited with %#lx", status);
}

int
main(int argc, char **argv) {
  bool parent = argc == 1;
  std::string name = parent ? "mullion-present-" + std::to_string(GetCurrentProcessId()) : argv[1];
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
  int result = 0;
  if (parent) {
    *shared = {};
    if (run("0", name)) {
      double sync = shared->milliseconds;
      bool paced = shared->scanout[0];
      shared->milliseconds = 0;
      shared->displayed = 0;
      if (run("1", name)) {
        double async = shared->milliseconds;
        char debug[2]{};
        bool validation = GetEnvironmentVariableA("MTL_DEBUG_LAYER", debug, sizeof(debug)) == 1 && debug[0] == '1';
        printf("sync %.2f ms, async %.2f ms, validation %d, control scanout %d\n", sync, async, validation, paced);
        expect(sync > 0 && async > 0, "missing burst timing");
        if (!validation && paced) {
          expect(
              shared->displayed > 0 && shared->displayed < burst, "observed %u of %u async frames", shared->displayed,
              burst
          );
          expect(async < sync * 0.75, "async burst did not reduce presentation time by at least a quarter");
        }
      }
    }
    result = verdict();
  } else {
    result = child(*shared);
  }
  UnmapViewOfFile(shared);
  CloseHandle(mapping);
  return result;
}
