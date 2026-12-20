#include "d3d9_device.hpp"
#include "../d3d11/d3d11_on12_interfaces.hpp"
#include "../mullion/mullion_router_policy.hpp"

namespace mullion::d3d9 {

HRESULT
Adapter9::configure(std::span<const D3D9ON12_ARGS> overrides) {
  DXGI_ADAPTER_DESC1 desc;
  if (HRESULT hr = dxgi->GetDesc1(&desc); FAILED(hr))
    return hr;
  const D3D9ON12_ARGS *match = nullptr;
  for (const auto &entry : overrides) {
    if (!entry.pD3D12Device) {
      if (entry.Enable9On12)
        match = &entry;
      continue;
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(entry.pD3D12Device->QueryInterface(IID_PPV_ARGS(&device))))
      return E_INVALIDARG;
    const LUID id = device->GetAdapterLuid();
    if (id.LowPart == desc.AdapterLuid.LowPart && id.HighPart == desc.AdapterLuid.HighPart) {
      match = &entry;
      break;
    }
  }
  if (!match || !match->Enable9On12)
    return S_OK;
  // the second queue slot is reserved. the node mask selects a node of an explicit device.
  if (match->NumQueues > 1 || (match->NumQueues && !match->ppD3D12Queues[0]))
    return E_INVALIDARG;
  on12.emplace(On12{match->pD3D12Device, match->NumQueues ? match->ppD3D12Queues[0] : nullptr,
                    match->pD3D12Device ? match->NodeMask : 0});
  return S_OK;
}

static constexpr UINT layer_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | router::d3d9_layer;

HRESULT
Adapter9::native(ID3D11Device **device, D3D_FEATURE_LEVEL *feature) const {
  return D3D11CreateDevice(dxgi.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, layer_flags, nullptr, 0,
                           D3D11_SDK_VERSION, device, feature, nullptr);
}

HRESULT
Adapter9::create(ID3D11Device **device) const {
  if (!on12)
    return native(device, nullptr);

  ComPtr<ID3D12Device> d12;
  if (on12->device) {
    if (HRESULT hr = on12->device.As(&d12); FAILED(hr))
      return hr;
    if (HRESULT hr = d12->GetDeviceRemovedReason(); FAILED(hr))
      return hr;
  } else {
    // a returned D3D12 interface can outlive every D3D9 object.
    static const auto create_device = []() -> decltype(&D3D12CreateDevice) {
      HMODULE module = LoadLibraryExW(L"d3d12.dll", nullptr,
                                      LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!module)
        return nullptr;
      auto create = reinterpret_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(module, "D3D12CreateDevice"));
      if (!create)
        FreeLibrary(module);
      return create;
    }();
    if (!create_device)
      return D3DERR_NOTAVAILABLE;
    if (HRESULT hr = create_device(dxgi.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)); FAILED(hr))
      return hr;
  }
  ComPtr<ID3D12CommandQueue> owned;
  auto queue = on12->queue.Get();
  if (!queue) {
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    desc.NodeMask = on12->node;
    if (HRESULT hr = d12->CreateCommandQueue(&desc, IID_PPV_ARGS(&owned)); FAILED(hr))
      return hr;
    queue = owned.Get();
  }
  return D3D11On12CreateDevice(d12.Get(), layer_flags, nullptr, 0, &queue, 1, on12->node, device, nullptr, nullptr);
}

// the caller owns the D3D9 resource for the duration of the call. the D3D11 layer checks device identity.
static ID3D11Resource *
underlying(IDirect3DResource9 *resource) {
  if (!resource)
    return nullptr;
  switch (resource->GetType()) {
  case D3DRTYPE_SURFACE: {
    ComPtr<IMTLD3D9Surface> surface;
    if (SUCCEEDED(resource->QueryInterface(IID_IMTLD3D9Surface, reinterpret_cast<void **>(surface.GetAddressOf())))) {
      surface->invalidate_readback();
      return surface->texture();
    }
    break;
  }
  case D3DRTYPE_TEXTURE:
  case D3DRTYPE_CUBETEXTURE:
  case D3DRTYPE_VOLUMETEXTURE: {
    ComPtr<IMTLD3D9Texture> texture;
    if (SUCCEEDED(resource->QueryInterface(IID_IMTLD3D9Texture, reinterpret_cast<void **>(texture.GetAddressOf())))) {
      if (auto volume = texture->volume())
        return volume;
      return texture->texture();
    }
    break;
  }
  default:
    break;
  }
  return nullptr;
}

class MTLD3D9Device::On12 final : public IDirect3DDevice9On12, private Object9 {
  ComPtr<MTLD3D9Device> device_;

  HRESULT current(ComPtr<ID3D11On12Device2> &interop) const {
    // Reset may have replaced the backend since the last call.
    return device_->d3d11_device_ ? device_->d3d11_device_.As(&interop) : D3DERR_DEVICELOST;
  }

public:
  explicit On12(MTLD3D9Device *device) : device_(device) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
    if (riid != IID_IDirect3DDevice9On12)
      return device_->QueryInterface(riid, out);
    if (!out)
      return E_POINTER;
    *out = static_cast<IDirect3DDevice9On12 *>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return Object9::AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }

  HRESULT STDMETHODCALLTYPE GetD3D12Device(REFIID riid, void **out) override {
    if (!out)
      return E_INVALIDARG;
    *out = nullptr;
    ComPtr<ID3D11On12Device2> interop;
    if (HRESULT hr = current(interop); FAILED(hr))
      return hr;
    return interop->GetD3D12Device(riid, reinterpret_cast<ID3D12Device **>(out));
  }

  HRESULT STDMETHODCALLTYPE UnwrapUnderlyingResource(
      IDirect3DResource9 *resource, ID3D12CommandQueue *queue, REFIID riid, void **out) override {
    if (!out)
      return E_INVALIDARG;
    *out = nullptr;
    ComPtr<ID3D11On12Device2> interop;
    if (HRESULT hr = current(interop); FAILED(hr))
      return hr;
    return interop->UnwrapUnderlyingResource(underlying(resource), queue, riid, out);
  }

  HRESULT STDMETHODCALLTYPE ReturnUnderlyingResource(
      IDirect3DResource9 *resource, UINT count, UINT64 *values, ID3D12Fence **fences) override {
    ComPtr<ID3D11On12Device2> interop;
    if (HRESULT hr = current(interop); FAILED(hr))
      return hr;
    return interop->ReturnUnderlyingResource(underlying(resource), count, values, fences);
  }
};

HRESULT
MTLD3D9Device::query_on12(void **out) {
  *out = static_cast<IDirect3DDevice9On12 *>(new (std::nothrow) On12(this));
  return *out ? S_OK : E_OUTOFMEMORY;
}

} // namespace mullion::d3d9
