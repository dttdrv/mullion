
#include "../util/com/com_object.hpp"
#include "mullion_immediate.hpp"
#include "mullion_router.hpp"

namespace mullion {

extern "C" HRESULT STDMETHODCALLTYPE
D3D10CoreCreateDevice(
    IDXGIFactory *pFactory, IDXGIAdapter *pAdapter, UINT Flags, D3D_FEATURE_LEVEL FeatureLevel, ID3D10Device **ppDevice
) {
  InitReturnPtr(ppDevice);

  // the level the request names is part of what the record says the title asked for
  if (!router::offered(router::Request{router::Api::D3D10, false, false, uint32_t(FeatureLevel)}))
    return E_NOINTERFACE;

  if (!pAdapter || !ppDevice || FeatureLevel > D3D_FEATURE_LEVEL_10_1)
    return E_INVALIDARG;

  HRESULT hr = pAdapter->CheckInterfaceSupport(__uuidof(ID3D10Device), nullptr);

  if (FAILED(hr))
    return hr;

  // Direct3D 11 has the same bits for the flags the two share, another for DEBUGGABLE, and none for the rest
  UINT d3d11_flags = Flags & (D3D10_CREATE_DEVICE_SINGLETHREADED | D3D10_CREATE_DEVICE_DEBUG |
                              D3D10_CREATE_DEVICE_SWITCH_TO_REF |
                              D3D10_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS |
                              D3D10_CREATE_DEVICE_BGRA_SUPPORT |
                              D3D10_CREATE_DEVICE_PREVENT_ALTERING_LAYER_SETTINGS_FROM_REGISTRY);
  if (Flags & D3D10_CREATE_DEVICE_DEBUGGABLE)
    d3d11_flags |= D3D11_CREATE_DEVICE_DEBUGGABLE;

  D3D_FEATURE_LEVEL chosen;
  return CreateImmediateDevice(
      pAdapter, {ImmediateApi::D3D10, d3d11_flags}, &FeatureLevel, 1, chosen, IID_PPV_ARGS(ppDevice)
  );
}

extern "C" HRESULT STDMETHODCALLTYPE
D3D10CoreRegisterLayers() {
  // there are no layers to register
  return S_OK;
}
} // namespace mullion