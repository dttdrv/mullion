// contract: Present's SyncInterval "1 through 4: Synchronize presentation after the nth vertical blank" (Microsoft
// Learn, IDXGISwapChain::Present, SyncInterval), in a window as in full screen, and so after a swap chain has left
// full screen as before it entered (IDXGISwapChain::SetFullscreenState).
// https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present
// a run of frames presented with interval n is shown a frame every n refreshes: n times as long a frame as a run with
// interval 1. the test asks for 1.5 to 2.5 times for interval 2 and 3 to 5 for interval 4, so a refresh missed here and
// there cannot make it fail, and a frame every refresh, or every other one, does. interval 1 itself is a refresh of the
// display: no more than one and a half of the periods of the rate user32 reports (EnumDisplaySettings,
// ENUM_CURRENT_SETTINGS, dmDisplayFrequency; a whole number, 119 for a 119.88 Hz mode, and 60 where macOS gives none,
// as for a 120 Hz ProMotion panel), and no less than four tenths of one. each of Direct3D 11 and 12, in a window, then
// after a round trip to full screen where the output allows one. frames the display does not show (a locked screen) are
// paced by nothing of the swap chain's: the test is skipped there.
#include "dxgi_test.hpp"

int
main() {
  ComPtr<IDXGIFactory2> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  HWND window = CreateWindowA(
      "static", "dxgi_sync_interval", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 256, 256, nullptr, nullptr,
      GetModuleHandleA(nullptr), nullptr
  );
  if (!expect(window != nullptr, "CreateWindow: %lu", GetLastError()))
    return verdict();
  UpdateWindow(window);
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  for (UINT api : {11u, 12u}) {
    DxgiDevice device;
    CHECK(device.create(api));
    DXGI_SWAP_CHAIN_DESC1 desc{256, 256, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT,
                               3, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD};
    ComPtr<IDXGISwapChain1> chain;
    CHECK(factory->CreateSwapChainForHwnd(device.input.Get(), window, &desc, nullptr, nullptr, &chain));
    ComPtr<IDXGIOutput> output;
    CHECK(chain->GetContainingOutput(&output));
    DXGI_OUTPUT_DESC output_desc{};
    CHECK(output->GetDesc(&output_desc));
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    DWORD hz = EnumDisplaySettingsW(output_desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) ? mode.dmDisplayFrequency : 0;
    // the seconds a frame of `interval` is shown for, over a run of them after enough to fill the queue: the display's
    // own times (GetFrameStatistics, SyncQPCTime of the frame PresentCount counts last), as what Present returns at is
    // held back by the drawables Core Animation gives back, and Core Animation gives them back on a timer of its own
    // where the display shows nothing (a locked screen, 8.33 ms on an M6 at 144 Hz, whatever the frame asked for)
    bool unshown = false;
    auto frame = [&](UINT interval, double &seconds) {
      constexpr UINT frames = 32;
      DXGI_FRAME_STATISTICS first{}, last{};
      // a new swap chain has statistics once a frame of it is shown (DXGI_ERROR_FRAME_STATISTICS_DISJOINT before)
      HRESULT before = DXGI_ERROR_FRAME_STATISTICS_DISJOINT;
      for (UINT i = 0; i < 64 && FAILED(before); i++) {
        if (FAILED(chain->Present(interval, 0)))
          return false;
        if (i >= 7)
          before = chain->GetFrameStatistics(&first);
      }
      for (UINT i = 0; i < frames; i++)
        if (FAILED(chain->Present(interval, 0)))
          return false;
      // the frames still queued are shown well within this
      Sleep(250);
      HRESULT after = chain->GetFrameStatistics(&last);
      if (FAILED(before) || FAILED(after) || last.PresentCount < first.PresentCount + frames / 2) {
        unshown = true;
        return true;
      }
      seconds = double(last.SyncQPCTime.QuadPart - first.SyncQPCTime.QuadPart) / frequency.QuadPart /
                (last.PresentCount - first.PresentCount);
      return true;
    };
    for (bool after_full_screen : {false, true}) {
      if (after_full_screen) {
        step("D3D%u: full screen and back", api);
        HRESULT hr = chain->SetFullscreenState(TRUE, nullptr);
        if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
          printf("D3D%u: the output allows no full screen (%#lx); intervals after one were not checked\n", api, hr);
          continue;
        }
        CHECK(hr);
        CHECK(chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0));
        CHECK(chain->SetFullscreenState(FALSE, nullptr));
        CHECK(chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0));
      }
      const char *when = after_full_screen ? "after full screen" : "in a window";
      step("D3D%u %s: frames of intervals 1, 2 and 4", api, when);
      double one = 0, two = 0, four = 0;
      if (!expect(frame(1, one) && frame(2, two) && frame(4, four), "D3D%u %s: Present failed", api, when))
        continue;
      if (unshown) {
        DestroyWindow(window);
        // the run reads a skip from a last line that says so, and the exit status 77 (docs/TESTING.md 6.2)
        printf("skipped: the display showed none of the frames (a locked screen, or a window macOS does not draw)\n");
        return 77;
      }
      printf("D3D%u %s at %lu Hz: %.2f, %.2f and %.2f ms a frame\n", api, when, hz, one * 1e3, two * 1e3, four * 1e3);
      expect(two >= 1.5 * one && two <= 2.5 * one, "D3D%u %s: interval 2 takes %.2f ms a frame, interval 1 %.2f ms",
             api, when, two * 1e3, one * 1e3);
      expect(four >= 3 * one && four <= 5 * one, "D3D%u %s: interval 4 takes %.2f ms a frame, interval 1 %.2f ms",
             api, when, four * 1e3, one * 1e3);
      if (hz > 1)
        expect(one <= 1.5 / hz && one >= 0.4 / hz, "D3D%u %s: interval 1 takes %.2f ms a frame at %lu Hz", api, when,
               one * 1e3, hz);
    }
    CHECK(device.idle());
  }
  DestroyWindow(window);
  return verdict();
}
