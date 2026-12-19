// contract: NVAPI's Reflex calls pace a Direct3D 11 game on Metal (Metal Reflex, winemetal_latency.c).
// "NvAPI_D3D_Sleep ... the driver will sleep the calling thread for the optimal amount of time to reduce latency",
// and NV_SET_SLEEP_MODE_PARAMS: bLowLatencyMode "Low latency mode enable", minimumIntervalUs "Minimum frame interval
// in microseconds. 0 = no frame rate limit" (NVIDIA, nvapi.h).
// a game limited by the GPU runs ahead of it: frames it presented wait for the GPU while it makes more. with the low
// latency mode on and a sleep at each frame's start, fewer frames are in flight when a frame begins, the frame rate
// stays what the GPU gives, and NvAPI_D3D_GetSleepStatus says the mode is on. a minimum interval limits the frame
// rate with the mode off. the frames in flight are the bridge's own count (WMTLatencyGetStatistics).
#include "../d3d11/d3d11_test.hpp"
#define __NVAPI_EMPTY_SAL
#include "nvapi.h"
#include "nvapi_interface.h"
#undef __NVAPI_EMPTY_SAL
#include "winemetal.h"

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
main() {
  const char shader[] = R"(
cbuffer Work : register(b0) { uint rounds; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
float4 ps(float4 position : SV_Position) : SV_Target {
  float value = position.x * 0.001;
  for (uint i = 0; i < rounds; i++)
    value = frac(sin(value * 12.9898 + position.y) * 43758.5453);
  return float4(value, value, value, 1);
}
)";
  auto vs_code = compile(shader, "vs", "vs"), ps_code = compile(shader, "ps", "ps");
  if (!vs_code || !ps_code)
    return 1;
  const UINT width = 640, height = 360;
  WNDCLASSA wc{0, DefWindowProcA, 0, 0, GetModuleHandleA(nullptr), nullptr, nullptr, nullptr, nullptr, "nvapi_reflex"};
  RegisterClassA(&wc);
  RECT rect{0, 0, (LONG)width, (LONG)height};
  AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  auto window = CreateWindowA(
      "nvapi_reflex", "nvapi_reflex", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, rect.right - rect.left,
      rect.bottom - rect.top, nullptr, nullptr, wc.hInstance, nullptr
  );
  DXGI_SWAP_CHAIN_DESC desc{{width, height, {60, 1}, DXGI_FORMAT_R8G8B8A8_UNORM}, {1, 0},
                            DXGI_USAGE_RENDER_TARGET_OUTPUT, 2, window, TRUE, DXGI_SWAP_EFFECT_DISCARD, 0};
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain> swapchain;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDeviceAndSwapChain(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &desc, &swapchain, &device, nullptr,
      &context
  ));
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  CHECK(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps));
  ComPtr<ID3D11Texture2D> back;
  ComPtr<ID3D11RenderTargetView> view;
  CHECK(swapchain->GetBuffer(0, IID_PPV_ARGS(&back)));
  CHECK(device->CreateRenderTargetView(back.Get(), nullptr, &view));
  UINT rounds[4]{64};
  D3D11_BUFFER_DESC buffer_desc{sizeof(rounds), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
  D3D11_SUBRESOURCE_DATA initial{rounds};
  ComPtr<ID3D11Buffer> work;
  CHECK(device->CreateBuffer(&buffer_desc, &initial, &work));
  D3D11_QUERY_DESC event_desc{D3D11_QUERY_EVENT};
  ComPtr<ID3D11Query> event;
  CHECK(device->CreateQuery(&event_desc, &event));
  D3D11_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};

  auto record = [&] {
    context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
    context->RSSetViewports(1, &viewport);
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->PSSetShader(ps.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, work.GetAddressOf());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->Draw(3, 0);
  };
  // the GPU's time for a frame, waited for
  auto gpu_time = [&] {
    context->Flush();
    double began = seconds();
    record();
    context->End(event.Get());
    BOOL done = FALSE;
    while (context->GetData(event.Get(), &done, sizeof(done), 0) != S_OK || !done)
      Sleep(0);
    return seconds() - began;
  };

  step("a frame of about 8 ms on this GPU");
  double frame = 0;
  for (int i = 0; i < 12; i++) {
    gpu_time();
    frame = gpu_time();
    if (frame > 0.006 && frame < 0.012)
      break;
    double scale = 0.008 / (frame > 0.0002 ? frame : 0.0002);
    rounds[0] = UINT(rounds[0] * (scale > 8 ? 8 : scale < 0.125 ? 0.125 : scale)) + 1;
    context->UpdateSubresource(work.Get(), 0, nullptr, rounds, 0, 0);
  }
  printf("rounds %u, frame %.2f ms\n", rounds[0], frame * 1000);
  if (!expect(frame > 0.003 && frame < 0.03, "no frame of a known length: %.2f ms", frame * 1000))
    return verdict();

  step("NVAPI's Reflex functions");
  auto nvapi = LoadLibraryA("nvapi64.dll");
  auto query = nvapi ? GetProcAddress(nvapi, "nvapi_QueryInterface") : nullptr;
  if (!expect(query, "nvapi64.dll does not load: %lu", GetLastError()))
    return verdict();
  auto initialize = function<NvAPI_Status(__cdecl *)()>(query, "NvAPI_Initialize");
  auto set_mode = function<NvAPI_Status(__cdecl *)(IUnknown *, NV_SET_SLEEP_MODE_PARAMS *)>(query, "NvAPI_D3D_SetSleepMode");
  auto get_status =
      function<NvAPI_Status(__cdecl *)(IUnknown *, NV_GET_SLEEP_STATUS_PARAMS *)>(query, "NvAPI_D3D_GetSleepStatus");
  auto sleep = function<NvAPI_Status(__cdecl *)(IUnknown *)>(query, "NvAPI_D3D_Sleep");
  if (!expect(initialize && set_mode && get_status && sleep, "NVAPI lacks a Reflex function"))
    return verdict();
  expect(initialize() == NVAPI_OK, "NvAPI_Initialize fails");

  struct Run {
    double fps, in_flight;
  };
  // `frames` frames, a sleep at each one's start when `sleeps`: the frame rate, and the frames in flight as a frame
  // begins, of the frames after the first third
  auto run = [&](unsigned frames, bool sleeps) {
    double began = 0, in_flight = 0;
    unsigned counted = 0;
    for (unsigned i = 0; i < frames; i++) {
      MSG message;
      while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageA(&message);
      if (sleeps)
        expect(sleep(device.Get()) == NVAPI_OK, "NvAPI_D3D_Sleep fails");
      if (i == frames / 3)
        began = seconds();
      if (i >= frames / 3) {
        WMTLatencyStatistics statistics{};
        WMTLatencyGetStatistics(&statistics);
        in_flight += statistics.in_flight;
        counted++;
      }
      record();
      swapchain->Present(0, 0);
    }
    return Run{counted / (seconds() - began), in_flight / counted};
  };
  auto mode = [&](bool low_latency, bool boost, unsigned interval) {
    NV_SET_SLEEP_MODE_PARAMS params{};
    params.version = NV_SET_SLEEP_MODE_PARAMS_VER1;
    params.bLowLatencyMode = low_latency;
    params.bLowLatencyBoost = boost;
    params.minimumIntervalUs = interval;
    expect(set_mode(device.Get(), &params) == NVAPI_OK, "NvAPI_D3D_SetSleepMode fails");
    NV_GET_SLEEP_STATUS_PARAMS status{};
    status.version = NV_GET_SLEEP_STATUS_PARAMS_VER1;
    expect(get_status(device.Get(), &status) == NVAPI_OK && !!status.bLowLatencyMode == low_latency &&
               status.sleepIntervalUs == interval,
           "NvAPI_D3D_GetSleepStatus says mode %d, interval %u", status.bLowLatencyMode, status.sleepIntervalUs);
  };

  step("the mode off: the game runs ahead of the GPU");
  mode(false, false, 0);
  auto off = run(150, true);
  printf("off: %.1f fps, %.2f frames in flight\n", off.fps, off.in_flight);
  expect(off.in_flight >= 1.5, "a GPU-limited game has %.2f frames in flight", off.in_flight);

  step("the low latency mode: a frame begins as the GPU becomes free");
  mode(true, false, 0);
  auto on = run(150, true);
  printf("on: %.1f fps, %.2f frames in flight\n", on.fps, on.in_flight);
  expect(on.in_flight <= 1.25 && on.in_flight <= off.in_flight - 0.75, "the mode leaves %.2f frames in flight, %.2f without it",
         on.in_flight, off.in_flight);
  expect(on.fps >= off.fps * 0.8, "the mode costs frame rate: %.1f fps, %.1f without it", on.fps, off.fps);

  step("the mode with boost");
  mode(true, true, 0);
  auto boost = run(150, true);
  printf("boost: %.1f fps, %.2f frames in flight\n", boost.fps, boost.in_flight);
  expect(boost.in_flight <= 1.25, "boost leaves %.2f frames in flight", boost.in_flight);
  expect(boost.fps >= off.fps * 0.8, "boost costs frame rate: %.1f fps, %.1f without it", boost.fps, off.fps);

  step("a minimum interval limits the frame rate");
  mode(false, false, 33333);
  auto limited = run(60, true);
  printf("limited: %.1f fps\n", limited.fps);
  expect(limited.fps > 27 && limited.fps < 31, "a 33333 us interval gives %.1f fps", limited.fps);

  step("the mode off again");
  mode(false, false, 0);
  auto again = run(90, true);
  printf("off again: %.1f fps, %.2f frames in flight\n", again.fps, again.in_flight);
  expect(again.fps >= off.fps * 0.8, "the mode off again gives %.1f fps, %.1f before", again.fps, off.fps);
  return verdict();
}
