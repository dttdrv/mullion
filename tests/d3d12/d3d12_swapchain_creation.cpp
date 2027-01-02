// contract: both HWND swap-chain creation calls require a direct queue and refuse the desktop window with
// E_ACCESSDENIED. "For Direct3D 12 this is a pointer to a direct command queue" (Microsoft Learn,
// IDXGIFactory::CreateSwapChain and IDXGIFactory2::CreateSwapChainForHwnd, pDevice). the desktop result is witnessed
// by Wine's dlls/d3d12/tests/d3d12.c, test_desktop_window: "ok(hr == E_ACCESSDENIED"; Direct3D 10 and 11's desktop
// blt swap chains are allowed by their test_desktop_window, so this restriction belongs to Direct3D 12.
// "the runtime obtains the size from the output window" for zero dimensions (CreateSwapChainForHwnd, Remarks).
// every size combination meets the same window and queue restrictions for both supported flip effects; two is the
// minimum flip-model buffer count (Microsoft Learn, Direct3D 12 Swap Chains, Swap effects).
// DXGI_SWAP_CHAIN_DESC1: "you must set the BufferCount member to from two to sixteen."
// https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ns-dxgi1_2-dxgi_swap_chain_desc1
// that page also requires SampleDesc {1,0}. CreateSwapChainForHwnd: "Only one flip presentation model swap chain
// ... at a time may be associated with an HWND."
// https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-createswapchainforhwnd
// that page names no error for a second one. Windows returns E_ACCESSDENIED, with the debug layer's "Only one flip
// model swap chain can be associate with an HWND" (https://github.com/obsproject/obs-studio/issues/9863).
#include "d3d12_test.hpp"
#include <atomic>
#include <dxgi1_4.h>
#include <limits>
#include <thread>

int
main() {
  const UINT buffer_count = 2;
  WNDCLASSA wc{0,       DefWindowProcA, 0,       0,       GetModuleHandleA(nullptr),
               nullptr, nullptr,        nullptr, nullptr, "d3d12_swapchain_creation"};
  if (!expect(RegisterClassA(&wc) != 0, "could not register the window class"))
    return verdict();
  HWND window = CreateWindowA(
      wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
      CW_USEDEFAULT, nullptr, nullptr, wc.hInstance, nullptr
  );
  if (!expect(window != nullptr, "could not create the window"))
    return verdict();

  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<IDXGIFactory4> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  {
    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12CommandQueue> queue;
    CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    for (bool legacy : {false, true}) {
      auto create = [&](const DXGI_SWAP_CHAIN_DESC1 &desc, ComPtr<IDXGISwapChain> &chain) {
        if (legacy) {
          DXGI_SWAP_CHAIN_DESC old{{desc.Width, desc.Height, {}, desc.Format}, desc.SampleDesc, desc.BufferUsage,
                                   desc.BufferCount, window, TRUE, desc.SwapEffect, desc.Flags};
          return factory->CreateSwapChain(queue.Get(), &old, &chain);
        }
        ComPtr<IDXGISwapChain1> made;
        HRESULT hr = factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &made);
        if (made)
          expect(made.As(&chain) == S_OK, "swapchain interface");
        return hr;
      };
      for (auto effect : {DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, DXGI_SWAP_EFFECT_FLIP_DISCARD}) {
        DXGI_SWAP_CHAIN_DESC1 desc{3, 5, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0},
                                   DXGI_USAGE_RENDER_TARGET_OUTPUT, buffer_count};
        desc.SwapEffect = effect;
        for (UINT count = 0; count <= DXGI_MAX_SWAP_CHAIN_BUFFERS + 1; count++) {
          step("%s effect %u buffer count %u", legacy ? "legacy" : "HWND", effect, count);
          desc.BufferCount = count;
          ComPtr<IDXGISwapChain> chain;
          HRESULT hr = create(desc, chain);
          bool valid = count >= buffer_count && count <= DXGI_MAX_SWAP_CHAIN_BUFFERS;
          expect(valid ? hr == S_OK : FAILED(hr), "count validation: %#lx", hr);
          expect(bool(chain) == valid, "count validation output");
          if (!valid || !chain)
            continue;
          for (UINT i = 0; i < count; i++) {
            ComPtr<ID3D12Resource> back;
            CHECK(chain->GetBuffer(i, IID_PPV_ARGS(&back)));
            auto got = back->GetDesc();
            expect(got.Width == desc.Width && got.Height == desc.Height && got.Format == desc.Format &&
                       got.SampleDesc.Count == desc.SampleDesc.Count && got.SampleDesc.Quality == desc.SampleDesc.Quality,
                   "buffer %u descriptor", i);
          }
          ComPtr<ID3D12Resource> past;
          expect(FAILED(chain->GetBuffer(count, IID_PPV_ARGS(&past))) && !past, "GetBuffer past count");
          for (bool extended : {false, true}) {
            ComPtr<IDXGISwapChain3> chain3;
            CHECK(chain.As(&chain3));
            const UINT node = 1;
            IUnknown *present_queue = queue.Get();
            HRESULT resized = extended ? chain3->ResizeBuffers1(1, desc.Width, desc.Height, DXGI_FORMAT_UNKNOWN,
                                                                 0, &node, &present_queue)
                                       : chain->ResizeBuffers(1, desc.Width, desc.Height, DXGI_FORMAT_UNKNOWN, 0);
            expect(FAILED(resized), "one-buffer flip ResizeBuffers%s: %#lx", extended ? "1" : "", resized);
            DXGI_SWAP_CHAIN_DESC got{};
            CHECK(chain->GetDesc(&got));
            expect(got.BufferCount == count, "refused resize changed buffer count");
          }
        }
        desc.BufferCount = buffer_count;
        for (UINT samples : {0u, 1u, 2u, UINT(D3D12_MAX_MULTISAMPLE_SAMPLE_COUNT),
                             UINT(D3D12_MAX_MULTISAMPLE_SAMPLE_COUNT) + 1, std::numeric_limits<UINT>::max()})
          for (UINT quality : {0u, 1u, std::numeric_limits<UINT>::max()}) {
            step("%s effect %u samples %u quality %u", legacy ? "legacy" : "HWND", effect, samples, quality);
            desc.SampleDesc = {samples, quality};
            ComPtr<IDXGISwapChain> chain;
            HRESULT hr = create(desc, chain);
            const bool valid = samples == 1 && !quality;
            expect(valid ? hr == S_OK : FAILED(hr), "sample validation: %#lx", hr);
            expect(bool(chain) == valid, "sample validation output");
          }
        desc.SampleDesc = {1, 0};
        step("%s effect %u duplicate HWND and release/recreate", legacy ? "legacy" : "HWND", effect);
        ComPtr<IDXGISwapChain> first, duplicate;
        CHECK(create(desc, first));
        ULONGLONG began = GetTickCount64();
        HRESULT hr = create(desc, duplicate);
        ULONGLONG took = GetTickCount64() - began;
        expect(hr == E_ACCESSDENIED && !duplicate, "second flip chain for HWND: %#lx", hr);
        expect(took < 1000, "the refusal of a chain that nothing makes room for took %llu ms", took);
        duplicate.Reset();
        first.Reset();
        CHECK(create(desc, first));
      }
    }
    // Wine's test_swapchain_present_count: the queue waits for a fence when the chain presents, the fence is signaled,
    // and the chain is released and replaced at once, while its present may still be the queue's to run. the next chain
    // is of the same queue or of another one. the presents of a resized chain go to the other queue, which
    // ResizeBuffers1 gave it, and a busy queue has more work all the time: neither says when the chain is gone
    ComPtr<ID3D12CommandQueue> second;
    CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&second)));
    ComPtr<ID3D12Fence> work;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&work)));
    UINT64 done = 0;
    for (const char *kind : {"plain", "busy", "resized"})
      for (UINT round = 0; round < 16; round++) {
        step("a %s chain whose present waited behind a fence is replaced, round %u", kind, round);
        const bool resized = *kind == 'r', busy = *kind == 'b';
        auto &making = round & 2 ? second : queue, &other = round & 2 ? queue : second;
        auto &presenting = resized ? other : making, &next = round & 1 ? other : making;
        DXGI_SWAP_CHAIN_DESC1 desc{64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT,
                                   buffer_count};
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<ID3D12Fence> fence;
        CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        ComPtr<IDXGISwapChain1> chain, replacement;
        CHECK(factory->CreateSwapChainForHwnd(making.Get(), window, &desc, nullptr, nullptr, &chain));
        if (!chain)
          return verdict();
        if (resized) {
          ComPtr<IDXGISwapChain3> chain3;
          CHECK(chain.As(&chain3));
          const UINT nodes[buffer_count] = {1, 1};
          IUnknown *queues[buffer_count] = {presenting.Get(), presenting.Get()};
          CHECK(chain3->ResizeBuffers1(buffer_count, 64, 64, DXGI_FORMAT_UNKNOWN, 0, nodes, queues));
        }
        CHECK(presenting->Wait(fence.Get(), 1));
        CHECK(chain->Present(0, 0));
        std::atomic<bool> stop = false;
        auto feed = [&] { presenting->Signal(work.Get(), ++done); };
        // a head start, so that the queue has work left when the chain is asked for
        for (UINT i = 0; busy && i < 256; i++)
          feed();
        std::thread feeder([&] {
          while (busy && !stop)
            feed();
        });
        CHECK(fence->Signal(1));
        chain.Reset();
        const ULONGLONG began = GetTickCount64();
        HRESULT hr = factory->CreateSwapChainForHwnd(next.Get(), window, &desc, nullptr, nullptr, &replacement);
        const ULONGLONG took = GetTickCount64() - began;
        stop = true;
        feeder.join();
        expect(hr == S_OK && replacement, "creation after a chain whose present waited: %#lx", hr);
        expect(took < 900, "the creation took %llu ms", took);
        // the next round's present is not behind this one's work
        feed();
        CHECK(work->SetEventOnCompletion(done, nullptr));
      }
    // a present that does not run, as nothing signals its fence, does not hold up the next creation for long. it is
    // behind two waits: Mullion encodes what is behind one, and the chain is free then
    step("a chain whose present waits for good is replaced");
    DXGI_SWAP_CHAIN_DESC1 desc{64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT,
                               buffer_count};
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<ID3D12Fence> fence;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    ComPtr<IDXGISwapChain1> chain;
    CHECK(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &chain));
    CHECK(queue->Wait(fence.Get(), 1));
    CHECK(queue->Wait(fence.Get(), 2));
    if (chain)
      CHECK(chain->Present(0, 0));
    chain.Reset();
    const ULONGLONG began = GetTickCount64();
    factory->CreateSwapChainForHwnd(second.Get(), window, &desc, nullptr, nullptr, &chain);
    const ULONGLONG took = GetTickCount64() - began;
    expect(took < 2000, "the creation waited %llu ms for a present nothing runs", took);
    chain.Reset();
    CHECK(fence->Signal(2));
    CHECK(factory->CreateSwapChainForHwnd(second.Get(), window, &desc, nullptr, nullptr, &chain));
  }
  for (int type = D3D12_COMMAND_LIST_TYPE_DIRECT; type <= D3D12_COMMAND_LIST_TYPE_COPY; type++) {
    if (type == D3D12_COMMAND_LIST_TYPE_BUNDLE)
      continue;
    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE(type)};
    ComPtr<ID3D12CommandQueue> queue;
    CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    ComPtr<IUnknown> unknown;
    CHECK(queue.As(&unknown));
    queue->AddRef();
    const ULONG references = queue->Release();
    for (HWND target : {window, GetDesktopWindow(), HWND(nullptr), window}) {
      RECT area{};
      if (!expect(GetClientRect(target ? target : window, &area) != 0, "could not get the client area"))
        continue;
      for (UINT width : {0u, UINT(area.right), UINT(area.right) + 1})
        for (UINT height : {0u, UINT(area.bottom), UINT(area.bottom) + 1})
          for (int effect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; effect <= DXGI_SWAP_EFFECT_FLIP_DISCARD; effect++)
            for (bool legacy : {false, true}) {
              step("queue type %d, target %s, size %ux%u, effect %d, %s", type,
                   !target            ? "null"
                   : target == window ? "window"
                                      : "desktop",
                   width, height, effect, legacy ? "CreateSwapChain" : "CreateSwapChainForHwnd");
              HRESULT wanted = !target || type != D3D12_COMMAND_LIST_TYPE_DIRECT ? DXGI_ERROR_INVALID_CALL
                               : target == window                                ? S_OK
                                                                                 : E_ACCESSDENIED;
              DXGI_SWAP_CHAIN_DESC1 desc{width,       height, DXGI_FORMAT_R8G8B8A8_UNORM,
                                         FALSE,       {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT,
                                         buffer_count};
              desc.SwapEffect = DXGI_SWAP_EFFECT(effect);
              ComPtr<IDXGISwapChain> swapchain;
              HRESULT hr;
              if (legacy) {
                DXGI_SWAP_CHAIN_DESC old{{width, height, {}, desc.Format},
                                         desc.SampleDesc,
                                         desc.BufferUsage,
                                         desc.BufferCount,
                                         target,
                                         TRUE,
                                         desc.SwapEffect};
                hr = factory->CreateSwapChain(unknown.Get(), &old, &swapchain);
              } else {
                ComPtr<IDXGISwapChain1> made;
                hr = factory->CreateSwapChainForHwnd(unknown.Get(), target, &desc, nullptr, nullptr, &made);
                if (made)
                  CHECK(made.As(&swapchain));
              }
              expect(hr == wanted, "got HRESULT %#lx, expected %#lx", hr, wanted);
              expect(bool(swapchain) == (wanted == S_OK), "unexpected swap-chain output");
              if (hr == S_OK && swapchain) {
                DXGI_SWAP_CHAIN_DESC got{};
                CHECK(swapchain->GetDesc(&got));
                expect(got.OutputWindow == target && got.BufferDesc.Width == (width ? width : UINT(area.right)) &&
                           got.BufferDesc.Height == (height ? height : UINT(area.bottom)),
                       "the returned window or buffer size differs");
              }
              swapchain.Reset();
              queue->AddRef();
              expect(queue->Release() == references, "creation or release retained the queue");
            }
    }
  }
  DestroyWindow(window);
  UnregisterClassA(wc.lpszClassName, wc.hInstance);
  return verdict();
}
