#pragma once

#include "com/com_guid.hpp"
#include <dxgi1_6.h>

DEFINE_COM_INTERFACE("c9f9c239-56b1-4fe6-b04d-3bf035f409cb", IMTLDXGISwapChain)
    : public IDXGISwapChain4 {
  virtual HRESULT STDMETHODCALLTYPE SetWindowReservation(IUnknown *reservation) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetWindowHook(IUnknown *hook) = 0;
  // called under the window-hook registry lock, cannot restore a zero public count.
  virtual BOOL STDMETHODCALLTYPE TryAddRef() = 0;
};

DEFINE_COM_INTERFACE("cc8c2ad3-066c-4b66-ab19-386a5d6e93b7", IMTLD3D11SwapChain)
    : public IMTLDXGISwapChain {
  virtual HRESULT STDMETHODCALLTYPE CreateWindowView(HWND window, IDXGISwapChain1 **view) = 0;
};
