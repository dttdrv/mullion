/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "../util/com/com_object.hpp"
#include "../util/com/com_pointer.hpp"
#include "d3d11_context_interface.hpp"
#include "mullion_immediate.hpp"
#include "mullion_router.hpp"

namespace mullion {

// the highest feature level a request names, as the record says it
static uint32_t
asked_feature_level(const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels) {
  uint32_t asked = 0;
  for (UINT at = 0; at < FeatureLevels; at++)
    if (pFeatureLevels && uint32_t(pFeatureLevels[at]) > asked)
      asked = uint32_t(pFeatureLevels[at]);
  return asked;
}

static HRESULT
CreateCoreDevice(IDXGIAdapter *pAdapter, UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
                 ID3D11Device **ppDevice, D3D_FEATURE_LEVEL &devFeatureLevel) {
  if (!router::offered({router::Api::D3D11, false, false, asked_feature_level(pFeatureLevels, FeatureLevels)}))
    return E_NOINTERFACE;
  return CreateImmediateDevice(
      pAdapter, {ImmediateApi::D3D11, Flags}, pFeatureLevels, FeatureLevels, devFeatureLevel, IID_PPV_ARGS(ppDevice)
  );
}

extern "C" HRESULT WINAPI
D3D11CoreCreateDevice(IDXGIFactory *pFactory, IDXGIAdapter *pAdapter, UINT Flags,
                      const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, ID3D11Device **ppDevice) {
  InitReturnPtr(ppDevice);
  D3D_FEATURE_LEVEL level;
  return CreateCoreDevice(pAdapter, Flags, pFeatureLevels, FeatureLevels, ppDevice, level);
}

extern "C" HRESULT WINAPI D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
    UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    UINT SDKVersion, const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc,
    IDXGISwapChain **ppSwapChain, ID3D11Device **ppDevice,
    D3D_FEATURE_LEVEL *pFeatureLevel,
    ID3D11DeviceContext **ppImmediateContext) {
  InitReturnPtr(ppDevice);
  InitReturnPtr(ppSwapChain);
  InitReturnPtr(ppImmediateContext);

  if (pFeatureLevel)
    *pFeatureLevel = D3D_FEATURE_LEVEL(0);

  Com<IDXGIFactory> dxgiFactory = nullptr;
  Com<IDXGIAdapter> dxgiAdapter = pAdapter;
  Com<ID3D11Device> device = nullptr;

  HRESULT hr;

  if ((ppSwapChain && !pSwapChainDesc) || SDKVersion != D3D11_SDK_VERSION)
    return E_INVALIDARG;

  if (!pAdapter) {
    if (DriverType <= D3D_DRIVER_TYPE_UNKNOWN || DriverType > D3D_DRIVER_TYPE_WARP ||
        (DriverType == D3D_DRIVER_TYPE_SOFTWARE ? !Software : Software != nullptr))
      return E_INVALIDARG;
    if (DriverType != D3D_DRIVER_TYPE_HARDWARE)
      WarnUnsupportedDriver(DriverType);
    // We'll use the first adapter returned by a DXGI factory
    hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgiFactory));

    if (FAILED(hr)) {
      ReportDeviceError("Failed to create a DXGI factory");
      return hr;
    }

    hr = dxgiFactory->EnumAdapters(0, &dxgiAdapter);

    if (FAILED(hr)) {
      ReportDeviceError("No default adapter available");
      return hr;
    }
  } else {
    // We should be able to query the DXGI factory from the adapter
    if (FAILED(dxgiAdapter->GetParent(IID_PPV_ARGS(&dxgiFactory)))) {
      ReportDeviceError("Failed to query DXGI factory from DXGI adapter");
      return E_INVALIDARG;
    }

    // In theory we could ignore these, but the Microsoft docs explicitly
    // state that we need to return E_INVALIDARG in case the arguments are
    // invalid. Both the driver type and software parameter can only be
    // set if the adapter itself is unspecified.
    // See:
    // https://msdn.microsoft.com/en-us/library/windows/desktop/ff476082(v=vs.85).aspx
    if (DriverType != D3D_DRIVER_TYPE_UNKNOWN || Software)
      return E_INVALIDARG;
  }
  // a caller asking for the feature level alone needs no device, queues or compiler threads
  D3D_FEATURE_LEVEL level;
  hr = CreateCoreDevice(dxgiAdapter.ptr(), Flags, pFeatureLevels, FeatureLevels,
                        ppDevice || ppImmediateContext || ppSwapChain ? &device : nullptr, level);

  if (FAILED(hr))
    return hr;

  // Create the swap chain, if requested
  if (ppSwapChain) {
    DXGI_SWAP_CHAIN_DESC desc = *pSwapChainDesc;
    hr = dxgiFactory->CreateSwapChain(device.ptr(), &desc, ppSwapChain);

    if (FAILED(hr)) {
      ReportDeviceError("Failed to create swap chain");
      return hr;
    }
  }
  // Write back whatever info the application requested
  if (pFeatureLevel)
    *pFeatureLevel = level;

  if (ppDevice)
    *ppDevice = device.ref();

  if (ppImmediateContext)
    device->GetImmediateContext(ppImmediateContext);

  return device ? S_OK : S_FALSE;
}

extern "C" HRESULT WINAPI D3D11CreateDevice(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
    UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    UINT SDKVersion, ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel,
    ID3D11DeviceContext **ppImmediateContext) {
  return D3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags,
                                       pFeatureLevels, FeatureLevels,
                                       SDKVersion, nullptr, nullptr, ppDevice,
                                       pFeatureLevel, ppImmediateContext);
}

extern "C" HRESULT __stdcall D3D11On12CreateDevice(
    IUnknown *pDevice, UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels,
    UINT FeatureLevels, IUnknown *const *ppCommandQueues, UINT NumQueues,
    UINT NodeMask, ID3D11Device **ppDevice,
    ID3D11DeviceContext **ppImmediateContext,
    D3D_FEATURE_LEVEL *pChosenFeatureLevel) {
  IMTLD3D11DeviceContext *context;
  HRESULT hr = CreateImmediateOn12(
      pDevice, {ImmediateApi::D3D11, Flags}, pFeatureLevels, FeatureLevels, ppCommandQueues, NumQueues, NodeMask,
      ppDevice, ppImmediateContext ? &context : nullptr, pChosenFeatureLevel
  );
  if (ppImmediateContext)
    *ppImmediateContext = context;
  return hr;
}

} // namespace mullion
