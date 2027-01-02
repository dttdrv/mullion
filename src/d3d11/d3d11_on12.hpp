#pragma once

#include "d3d11_device.hpp"
#include "d3d11_fence.hpp"
#include "d3d11_on12_interfaces.hpp"
#include "dxgi_removal.hpp"
#include "com/com_pointer.hpp"
#include <unordered_map>

namespace mullion {

struct D3D11ResourceCommon;
struct WrappedResourceState;

// a D3D11 device made by D3D11On12CreateDevice: a Mullion D3D11 device on the Metal device of a Mullion D3D12 one,
// part of the D3D11 device's object (its reference count is the device's). D3D11's work and a D3D12 queue's meet in
// Metal shared events, a new one each time: the D3D12 side signals one the D3D11 context waits for
// (AcquireWrappedResources, ReturnUnderlyingResource), or the context signals one the queue waits for
// (ReleaseWrappedResources, UnwrapUnderlyingResource). a wrapped resource is the D3D12 resource's own Metal texture or
// buffer, so both see one memory
class D3D11On12Device final : public ID3D11On12Device2 {
public:
  D3D11On12Device(
      IUnknown *container, MTLD3D11Device *device, ID3D12Device *d3d12, IMTLD3D11On12Source2 *source,
      ID3D12CommandQueue *queue, DeviceRemovalListener &listener
  );
  ~D3D11On12Device();

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) final;
  ULONG STDMETHODCALLTYPE AddRef() final;
  ULONG STDMETHODCALLTYPE Release() final;

  HRESULT STDMETHODCALLTYPE CreateWrappedResource(
      IUnknown *pResource12, const D3D11_RESOURCE_FLAGS *pFlags11, D3D12_RESOURCE_STATES InState,
      D3D12_RESOURCE_STATES OutState, REFIID riid, void **ppResource11
  ) final;
  void STDMETHODCALLTYPE ReleaseWrappedResources(ID3D11Resource *const *ppResources, UINT NumResources) final;
  void STDMETHODCALLTYPE AcquireWrappedResources(ID3D11Resource *const *ppResources, UINT NumResources) final;

  HRESULT STDMETHODCALLTYPE GetD3D12Device(REFIID riid, ID3D12Device **ppvDevice) final;

  HRESULT STDMETHODCALLTYPE UnwrapUnderlyingResource(
      ID3D11Resource *pResource11, ID3D12CommandQueue *pCommandQueue, REFIID riid, void **ppvResource12
  ) final;
  HRESULT STDMETHODCALLTYPE ReturnUnderlyingResource(
      ID3D11Resource *pResource11, UINT NumSync, UINT64 *pSignalValues, ID3D12Fence **ppFences
  ) final;

private:
  HRESULT ShareResourceState(D3D11ResourceCommon *resource, const D3D12_RESOURCE_DESC &desc, bool cpu_visible);
  // the queue's work so far is done before the D3D11 context's later work starts
  HRESULT ContextAfterQueue(ID3D12CommandQueue *queue);
  // the D3D11 context's work so far is done before the queue's later work starts
  HRESULT QueueAfterContext(ID3D12CommandQueue *queue);

  IUnknown *container_;
  MTLD3D11Device *device_;
  Com<ID3D12Device> d3d12_;
  Com<IMTLD3D11On12Source2> source_;
  Com<ID3D12CommandQueue> queue_;
  DeviceRemovalListener &listener_;
  std::unordered_map<ID3D12Resource *, std::weak_ptr<WrappedResourceState>> resources_;
};

// the D3D11On12 part of a D3D11 device made on a D3D12 one (d3d11_device.cpp)
HRESULT CreateD3D11On12Device(
    IMTLD3D11On12Source2 *source, ID3D12Device *d3d12, ID3D12CommandQueue *queue, D3D_FEATURE_LEVEL feature_level,
    ImmediateOptions options, MTLD3D11Device **ppDevice
);

} // namespace mullion
