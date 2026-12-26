#pragma once

#include <d3d9.h>

// the bundled SDK predates d3d9on12.h
struct ID3D12CommandQueue;
struct ID3D12Fence;
struct D3D9ON12_ARGS {
  BOOL Enable9On12;
  IUnknown *pD3D12Device;
  IUnknown *ppD3D12Queues[2];
  UINT NumQueues;
  UINT NodeMask;
};

inline constexpr IID IID_IDirect3DDevice9On12 =
    {0xe7fda234, 0xb589, 0x4049, {0x94, 0x0d, 0x88, 0x78, 0x97, 0x75, 0x31, 0xc8}};

struct IDirect3DDevice9On12 : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetD3D12Device(REFIID riid, void **out) = 0;
  virtual HRESULT STDMETHODCALLTYPE UnwrapUnderlyingResource(
      IDirect3DResource9 *resource, ID3D12CommandQueue *queue, REFIID riid, void **out) = 0;
  virtual HRESULT STDMETHODCALLTYPE ReturnUnderlyingResource(
      IDirect3DResource9 *resource, UINT count, UINT64 *values, ID3D12Fence **fences) = 0;
};
