// https://learn.microsoft.com/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizebuffers
// distinguish the last application release, a refused resize and a reference in a command list.
#define WIN32_LEAN_AND_MEAN
#include "../trace.hpp"
#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <string_view>
#include <type_traits>

using Microsoft::WRL::ComPtr;

static bool
ok(HRESULT hr, const char *name) {
  return expect(hr == S_OK, "%s returned %#lx", name, hr);
}

template <typename Device>
static void
checks(Device *device, auto *context, HWND window, bool warp) {
  constexpr bool eleven = std::is_same_v<Device, ID3D11Device>;
  using Texture = std::conditional_t<eleven, ID3D11Texture2D, ID3D10Texture2D>;
  using TextureDesc = std::conditional_t<eleven, D3D11_TEXTURE2D_DESC, D3D10_TEXTURE2D_DESC>;
  using Target = std::conditional_t<eleven, ID3D11RenderTargetView, ID3D10RenderTargetView>;
  using Input = std::conditional_t<eleven, ID3D11ShaderResourceView, ID3D10ShaderResourceView>;

  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory> factory;
  if (!ok(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "IDXGIDevice") ||
      !ok(dxgi->GetAdapter(&adapter), "GetAdapter") || !ok(adapter->GetParent(IID_PPV_ARGS(&factory)), "GetParent"))
    return;
  if (warp) {
    ComPtr<IDXGIAdapter1> adapter1;
    DXGI_ADAPTER_DESC1 desc{};
    if (!ok(adapter.As(&adapter1), "IDXGIAdapter1") || !ok(adapter1->GetDesc1(&desc), "GetDesc1") ||
        !expect((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0, "requested WARP, got hardware"))
      return;
    printf("adapter %ls\n", desc.Description);
  }

  DXGI_SWAP_CHAIN_DESC desc{};
  desc.BufferDesc.Width = desc.BufferDesc.Height = 32;
  desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
  desc.BufferCount = 2;
  desc.OutputWindow = window;
  desc.Windowed = TRUE;
  desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  ComPtr<IDXGISwapChain> chain;
  if (!ok(factory->CreateSwapChain(device, &desc, &chain), "CreateSwapChain"))
    return;

  for (bool input : {false, true}) {
    ComPtr<Texture> back;
    ComPtr<Target> rtv;
    ComPtr<Input> srv;
    if (!ok(chain->GetBuffer(0, IID_PPV_ARGS(&back)), "GetBuffer"))
      return;
    TextureDesc ordinary{};
    back->GetDesc(&ordinary);
    ordinary.MiscFlags = 0;
    ComPtr<Texture> separate;
    ComPtr<Target> other_target;
    ComPtr<Input> other_input;
    if (!ok(device->CreateTexture2D(&ordinary, nullptr, &separate), "CreateTexture2D") ||
        !ok(device->CreateRenderTargetView(separate.Get(), nullptr, &other_target), "other RTV") ||
        !ok(device->CreateShaderResourceView(separate.Get(), nullptr, &other_input), "other SRV"))
      return;
    auto resize = [&](const char *held, HRESULT wanted) {
      auto result = chain->ResizeBuffers(0, 64, 32, DXGI_FORMAT_UNKNOWN, 0);
      printf("%s %s: %#lx\n", input ? "SRV" : "RTV", held, result);
      expect(result == wanted, "resize with %s returned %#lx, want %#lx", held, result, wanted);
      DXGI_SWAP_CHAIN_DESC got{};
      if (ok(chain->GetDesc(&got), "GetDesc"))
        expect(got.BufferDesc.Width == (result == S_OK ? 64u : 32u) && got.BufferDesc.Height == 32,
               "resize with %s left %ux%u", held, got.BufferDesc.Width, got.BufferDesc.Height);
    };
    resize("held buffer", DXGI_ERROR_INVALID_CALL);
    auto make_view = [&] {
      bool made = input ? ok(device->CreateShaderResourceView(back.Get(), nullptr, &srv), "CreateShaderResourceView")
                        : ok(device->CreateRenderTargetView(back.Get(), nullptr, &rtv), "CreateRenderTargetView");
      back.Reset();
      return made;
    };
    if (!make_view())
      return;
    resize("held view", DXGI_ERROR_INVALID_CALL);
    auto bind = [&](auto *where) {
      if (input) {
        Input *slots[] = {srv.Get(), other_input.Get()};
        where->PSSetShaderResources(0, 2, slots);
      } else {
        Target *slots[] = {rtv.Get(), other_target.Get()};
        where->OMSetRenderTargets(2, slots, nullptr);
      }
    };
    auto bound = [&] {
      auto check = [](auto &slots, auto *other) {
        expect(slots[1] == other, "lost the unrelated view");
        bool present = slots[0] != nullptr;
        for (auto *view : slots)
          if (view)
            view->Release();
        return present;
      };
      if (input) {
        Input *slots[2]{};
        context->PSGetShaderResources(0, 2, slots);
        return check(slots, other_input.Get());
      }
      Target *slots[2]{};
      context->OMGetRenderTargets(2, slots, nullptr);
      return check(slots, other_target.Get());
    };
    const char *kind = input ? "SRV" : "RTV";
    bind(context);
    expect(bound(), "the %s never bound", kind);
    resize("bound and held", DXGI_ERROR_INVALID_CALL);
    expect(!bound(), "a refused resize kept the %s bound", kind);
    bind(context);
    expect(bound(), "the %s never rebound", kind);
    srv.Reset();
    rtv.Reset();
    expect(bound() == eleven, "unexpected %s binding after release", kind);
    resize("bound and released", S_OK);
    expect(!bound(), "resize kept the old %s bound", kind);
    context->ClearState();
    context->Flush();
    if (!ok(chain->ResizeBuffers(0, 32, 32, DXGI_FORMAT_UNKNOWN, 0), "resize after ClearState"))
      return;
    if constexpr (eleven) {
      for (bool execute : {false, true}) {
        ComPtr<ID3D11DeviceContext> deferred;
        ComPtr<ID3D11CommandList> recorded;
        if (!ok(device->CreateDeferredContext(0, &deferred), "CreateDeferredContext") ||
            !ok(chain->GetBuffer(0, IID_PPV_ARGS(&back)), "GetBuffer") || !make_view())
          return;
        bind(context);
        bind(deferred.Get());
        srv.Reset();
        rtv.Reset();
        resize("same view on both contexts", DXGI_ERROR_INVALID_CALL);
        expect(!bound(), "kept the immediate %s with a deferred reference", kind);
        context->ClearState();
        if (!ok(deferred->FinishCommandList(FALSE, &recorded), "FinishCommandList"))
          return;
        resize("held command list", DXGI_ERROR_INVALID_CALL);
        if (execute)
          context->ExecuteCommandList(recorded.Get(), FALSE);
        recorded.Reset();
        resize(execute ? "released after execution" : "released command list", S_OK);
        if (!ok(chain->ResizeBuffers(0, 32, 32, DXGI_FORMAT_UNKNOWN, 0), "resize after releasing the command list"))
          return;
      }
    }
  }
}

int
main(int argc, char **argv) {
  bool warp = argc == 2 && std::string_view(argv[1]) == "--warp";
  if (argc != 1 && !warp)
    return 2;
  HWND window = CreateWindowA("static", "resize", WS_OVERLAPPEDWINDOW, 0, 0, 128, 128, nullptr, nullptr,
                              GetModuleHandleA(nullptr), nullptr);
  if (!expect(window != nullptr, "CreateWindow"))
    return verdict();
  auto driver = warp ? D3D10_DRIVER_TYPE_WARP : D3D10_DRIVER_TYPE_HARDWARE;
  step("D3D10");
  {
    ComPtr<ID3D10Device> device;
    if (ok(D3D10CreateDevice(nullptr, driver, nullptr, 0, D3D10_SDK_VERSION, &device), "D3D10CreateDevice"))
      checks(device.Get(), device.Get(), window, warp);
  }
  step("D3D10.1");
  if (HMODULE module = LoadLibraryA("d3d10_1.dll")) {
    auto create = reinterpret_cast<decltype(&D3D10CreateDevice1)>(
        GetProcAddress(module, "D3D10CreateDevice1"));
    ComPtr<ID3D10Device1> device;
    if (expect(create != nullptr, "D3D10CreateDevice1 unavailable") &&
        ok(create(nullptr, driver, nullptr, 0, D3D10_FEATURE_LEVEL_10_1, D3D10_1_SDK_VERSION, &device), "D3D10CreateDevice1"))
      checks(device.Get(), device.Get(), window, warp);
    device.Reset();
    FreeLibrary(module);
  } else {
    expect(false, "d3d10_1.dll unavailable");
  }
  step("D3D11");
  {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (ok(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                            D3D11_SDK_VERSION, &device, nullptr, &context), "D3D11CreateDevice"))
      checks(device.Get(), context.Get(), window, warp);
  }
  DestroyWindow(window);
  return verdict();
}
