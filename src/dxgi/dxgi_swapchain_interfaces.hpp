#pragma once

#include "com/com_guid.hpp"
#include <dxgi1_6.h>

namespace mullion {
struct MullionGammaRamp;
}

struct IMTLDXGISwapChain;

// a window's one flip swap chain (dxgi_flip_window.hpp)
DEFINE_COM_INTERFACE("71eaa0cd-d163-414e-bf2d-3870245ace4a", IMTLWindowReservation)
    : public IUnknown {
  // the application has released the swap chain, which a held present may still keep. null once the swap chain is
  // being destroyed and can no longer be asked
  virtual void STDMETHODCALLTYPE Released(IMTLDXGISwapChain *pSwapChain) = 0;
};

DEFINE_COM_INTERFACE("c9f9c239-56b1-4fe6-b04d-3bf035f409cb", IMTLDXGISwapChain)
    : public IDXGISwapChain4 {
  virtual HRESULT STDMETHODCALLTYPE SetWindowReservation(IMTLWindowReservation *reservation) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetWindowHook(IUnknown *hook) = 0;
  // called under the window-hook registry lock, cannot restore a zero public count.
  virtual BOOL STDMETHODCALLTYPE TryAddRef() = 0;
  // a queue that presents it waits for a fence value no Signal has given yet
  virtual BOOL STDMETHODCALLTYPE HoldsWork() { return FALSE; }
};

DEFINE_COM_INTERFACE("cc8c2ad3-066c-4b66-ab19-386a5d6e93b8", IMTLD3D11SwapChain)
    : public IMTLDXGISwapChain {
  virtual HRESULT STDMETHODCALLTYPE CreateWindowView(HWND window, IMTLD3D11SwapChain **view) = 0;
  // how a D3D9 chain's later frames are shown: through `gamma` unless it is null, and encoded as sRGB when their
  // values are linear
  virtual void STDMETHODCALLTYPE SetPresentation(const mullion::MullionGammaRamp *gamma, BOOL linear) = 0;
  // GetFrameStatistics of any chain: DXGI has none for a windowed bitblt model one, which D3D9's flip model is here
  virtual HRESULT STDMETHODCALLTYPE GetShownFrames(DXGI_FRAME_STATISTICS *stats) = 0;
};

DEFINE_COM_INTERFACE("5d0c7a1e-3f7b-4a43-9d57-6f1b2e8c40a9", IMTLDXGIOutput)
    : public IDXGIOutput6 {
  // how long a refresh of the output's display mode takes, and how long ago the last one was, in seconds
  virtual void STDMETHODCALLTYPE GetRefresh(double *period, double *since) = 0;
};
