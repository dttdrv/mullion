// contract: composition creation accepts a valid flip chain and rejects invalid
// descriptors and HWND-only calls. "DXGI_ERROR_INVALID_CALL if the calling
// application provided invalid data" (CreateSwapChainForComposition).
// https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-createswapchainforcomposition
// "Only scale and translation components are allowed in the matrix."
// (SetMatrixTransform, pMatrix.)
// https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-setmatrixtransform
// "If pHwnd receives NULL (that is, the swap chain is not HWND-based), GetHwnd returns DXGI_ERROR_INVALID_CALL."
// https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgiswapchain1-gethwnd
// a composition swap chain presents, rotates and resizes as a flip model swap chain, without a window: "You can't
// specify the width as zero if you called CreateSwapChainForComposition" (and the height).
// https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizebuffers
#include "dxgi_test.hpp"
#include <array>

int
main() {
  ComPtr<IDXGIFactory2> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  for (UINT api : {10u, 101u, 11u, 12u}) {
    DxgiDevice device;
    CHECK(device.create(api));
    const DXGI_SWAP_CHAIN_DESC1 valid{
        3,
        5,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        FALSE,
        {1, 0},
        DXGI_USAGE_RENDER_TARGET_OUTPUT,
        2,
        DXGI_SCALING_STRETCH,
        DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL,
        DXGI_ALPHA_MODE_PREMULTIPLIED
    };
    step("D3D%u failed composition creation clears a populated output slot", api);
    auto sentinel = reinterpret_cast<IDXGISwapChain1 *>(factory.Get());
    IDXGISwapChain1 *raw = sentinel;
    HRESULT failed = factory->CreateSwapChainForComposition(nullptr, &valid, nullptr, &raw);
    expect(FAILED(failed) && !raw, "failed composition creation did not clear its output");
    if (SUCCEEDED(failed) && raw && raw != sentinel)
      raw->Release();
    for (UINT invalid = 0; invalid < 8; invalid++) {
      step("D3D%u invalid composition descriptor %u", api, invalid);
      auto desc = valid;
      IUnknown *input = device.input.Get();
      const DXGI_SWAP_CHAIN_DESC1 *pointer = &desc;
      switch (invalid) {
      case 0:
        input = nullptr;
        break;
      case 1:
        pointer = nullptr;
        break;
      case 2:
        desc.Width = 0;
        break;
      case 3:
        desc.Height = 0;
        break;
      case 4:
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        break;
      case 5:
        desc.Scaling = DXGI_SCALING_NONE;
        break;
      case 6:
        desc.BufferCount = 1;
        break;
      case 7:
        desc.SampleDesc.Count = 2;
        break;
      }
      ComPtr<IDXGISwapChain1> chain;
      HRESULT hr = factory->CreateSwapChainForComposition(input, pointer, nullptr, &chain);
      expect(hr == DXGI_ERROR_INVALID_CALL && !chain, "invalid composition creation: %#lx", hr);
    }
    step("D3D%u NULL composition output", api);
    expect(
        factory->CreateSwapChainForComposition(device.input.Get(), &valid, nullptr, nullptr) == DXGI_ERROR_INVALID_CALL,
        "NULL composition output accepted"
    );
    step("D3D%u non-CoreWindow object refused", api);
    ComPtr<IDXGISwapChain1> unsupported;
    HRESULT hr =
        factory->CreateSwapChainForCoreWindow(device.input.Get(), factory.Get(), &valid, nullptr, &unsupported);
    expect(FAILED(hr) && !unsupported, "non-CoreWindow creation: %#lx", hr);
    for (auto format :
         {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM,
          DXGI_FORMAT_R16G16B16A16_FLOAT}) {
      step("D3D%u composition format %u", api, format);
      auto desc = valid;
      desc.Format = format;
      ComPtr<IDXGISwapChain1> chain;
      hr = factory->CreateSwapChainForComposition(device.input.Get(), &desc, nullptr, &chain);
      if (!expect(hr == S_OK && chain, "valid composition creation: %#lx", hr))
        continue;
      DXGI_SWAP_CHAIN_DESC1 got{};
      CHECK(chain->GetDesc1(&got));
      expect(
          got.Width == desc.Width && got.Height == desc.Height && got.Format == desc.Format &&
              got.BufferCount == desc.BufferCount && got.AlphaMode == desc.AlphaMode &&
              got.SwapEffect == desc.SwapEffect && got.Scaling == desc.Scaling,
          "composition descriptor"
      );
      HWND window = nullptr;
      ComPtr<IDXGIOutput> output;
      DXGI_MODE_DESC mode{desc.Width, desc.Height, {}, desc.Format};
      window = reinterpret_cast<HWND>(factory.Get());
      expect(chain->GetHwnd(&window) == DXGI_ERROR_INVALID_CALL && !window, "composition chain has an HWND");
      expect(FAILED(chain->GetContainingOutput(&output)) && !output, "composition chain has a containing output");
      expect(FAILED(chain->SetFullscreenState(TRUE, nullptr)), "composition chain entered fullscreen");
      expect(FAILED(chain->ResizeTarget(&mode)), "composition chain resized HWND target");
      ComPtr<IDXGISwapChain2> chain2;
      CHECK(chain.As(&chain2));
      DXGI_MATRIX_3X2_F matrix{};
      CHECK(chain2->GetMatrixTransform(&matrix));
      const DXGI_MATRIX_3X2_F identity{1, 0, 0, 1, 0, 0};
      expect(!memcmp(&matrix, &identity, sizeof(matrix)), "initial composition transform is not identity");
      for (const auto &wanted :
           {identity, DXGI_MATRIX_3X2_F{0.5f, 0, 0, 2, 3, -5}, DXGI_MATRIX_3X2_F{2, 0, 0, 0.5f, -3, 5}}) {
        expect(chain2->SetMatrixTransform(&wanted) == S_OK, "valid composition transform");
        CHECK(chain2->GetMatrixTransform(&matrix));
        expect(!memcmp(&matrix, &wanted, sizeof(matrix)), "composition matrix roundtrip");
      }
      expect(chain2->SetMatrixTransform(nullptr) == E_INVALIDARG, "NULL composition transform");
      for (bool shear : {false, true}) {
        auto invalid = identity;
        if (shear)
          invalid._12 = 1;
        else
          invalid._21 = 1;
        expect(chain2->SetMatrixTransform(&invalid) == E_INVALIDARG, "composition shear accepted");
      }

      step("D3D%u composition format %u presents and resizes", api, format);
      ComPtr<IDXGISwapChain3> chain3;
      CHECK(chain.As(&chain3));
      constexpr UINT presents = 3;
      for (UINT i = 0; i < presents; i++)
        expect(chain->Present(0, 0) == S_OK, "composition present %u", i);
      // a flip model swap chain is never occluded (IDXGISwapChain::Present, DXGI_STATUS_OCCLUDED)
      expect(chain->Present(0, DXGI_PRESENT_TEST) == S_OK, "composition present test");
      UINT count = 0;
      CHECK(chain->GetLastPresentCount(&count));
      expect(count == presents, "composition present count %u", count);
      if (api == 12)
        expect(
            chain3->GetCurrentBackBufferIndex() == presents % desc.BufferCount, "composition buffer index %u",
            chain3->GetCurrentBackBufferIndex()
        );
      CHECK(device.idle());
      for (auto [width, height] : {std::array<UINT, 2>{0, 7}, {7, 0}, {0, 0}})
        expect(
            chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0) == DXGI_ERROR_INVALID_CALL,
            "composition resize to %ux%u", width, height
        );
      CHECK(chain->GetDesc1(&got));
      expect(got.Width == desc.Width && got.Height == desc.Height, "refused resize changed the composition chain");
      expect(chain->ResizeBuffers(3, 7, 11, DXGI_FORMAT_UNKNOWN, 0) == S_OK, "composition resize");
      CHECK(chain->GetDesc1(&got));
      expect(got.Width == 7 && got.Height == 11 && got.BufferCount == 3, "resized composition descriptor");
      ComPtr<IUnknown> buffer;
      expect(SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&buffer))), "resized composition buffer");
      buffer.Reset();
      expect(chain->Present(0, 0) == S_OK, "resized composition present");
      CHECK(device.idle());
    }

    // presents release the frame latency waitable though no window shows them: a wait after each present returns
    step("D3D%u composition frame latency", api);
    auto desc = valid;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> chain;
    hr = factory->CreateSwapChainForComposition(device.input.Get(), &desc, nullptr, &chain);
    if (expect(hr == S_OK && chain, "waitable composition creation: %#lx", hr)) {
      ComPtr<IDXGISwapChain2> chain2;
      CHECK(chain.As(&chain2));
      HANDLE waitable = chain2->GetFrameLatencyWaitableObject();
      if (expect(waitable != nullptr, "composition frame latency waitable")) {
        constexpr DWORD timeout_ms = 10000;
        for (UINT i = 0; i < 4; i++) {
          expect(WaitForSingleObject(waitable, timeout_ms) == WAIT_OBJECT_0, "composition frame %u waited out", i);
          expect(chain->Present(0, 0) == S_OK, "waitable composition present %u", i);
        }
        CloseHandle(waitable);
      }
      CHECK(device.idle());

      // "1 through 4 - Synchronize presentation after the nth vertical blank" (IDXGISwapChain::Present): a present
      // no window shows still takes its refreshes. only the lower bound, with half of it to spare, as a slow machine
      // takes longer
      step("D3D%u composition sync interval", api);
      HDC screen = GetDC(nullptr);
      int refresh = GetDeviceCaps(screen, VREFRESH);
      ReleaseDC(nullptr, screen);
      if (expect(refresh > 1, "display refresh %d", refresh)) {
        constexpr UINT frames = 40, interval = 2;
        LARGE_INTEGER frequency, start, end;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&start);
        for (UINT i = 0; i < frames; i++) {
          expect(chain->Present(interval, 0) == S_OK, "composition present with interval %u", interval);
        }
        CHECK(device.idle());
        QueryPerformanceCounter(&end);
        double seconds = double(end.QuadPart - start.QuadPart) / frequency.QuadPart;
        // frames still queued when the loop ends are waited for by idle(); a few may be in flight at its start
        double least = 0.5 * (frames - DXGI_MAX_SWAP_CHAIN_BUFFERS) * interval / refresh;
        expect(seconds >= least, "%u presents with interval %u took %.4f s, at least %.4f s", frames, interval,
               seconds, least);
      }
    }
  }
  return verdict();
}
