#pragma once

#include "d3d11on12.h"
#include "com/com_guid.hpp"

// ID3D11On12Device1 and 2, which the bundled headers (include/native/directx) predate. as Wine declares them
// (include/d3d11on12.idl), the same ABI as the Windows SDK's
#ifndef __ID3D11On12Device1_INTERFACE_DEFINED__
#define __ID3D11On12Device1_INTERFACE_DEFINED__
DEFINE_COM_INTERFACE("bdb64df4-ea2f-4c70-b861-aaab1258bb5d", ID3D11On12Device1) : public ID3D11On12Device {
  virtual HRESULT STDMETHODCALLTYPE GetD3D12Device(REFIID riid, ID3D12Device * *ppvDevice) = 0;
};
#endif
#ifndef __ID3D11On12Device2_INTERFACE_DEFINED__
#define __ID3D11On12Device2_INTERFACE_DEFINED__
DEFINE_COM_INTERFACE("dc90f331-4740-43fa-866e-67f12cb58223", ID3D11On12Device2) : public ID3D11On12Device1 {
  virtual HRESULT STDMETHODCALLTYPE UnwrapUnderlyingResource(
      ID3D11Resource * pResource11, ID3D12CommandQueue * pCommandQueue, REFIID riid, void **ppvResource12
  ) = 0;
  virtual HRESULT STDMETHODCALLTYPE ReturnUnderlyingResource(
      ID3D11Resource * pResource11, UINT NumSync, UINT64 * pSignalValues, ID3D12Fence * *ppFences
  ) = 0;
};
#endif
