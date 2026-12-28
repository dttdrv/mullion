#pragma once

#include "../util/com/com_guid.hpp"
#include <d3d11_4.h>
#include <functional>

struct ID3D12Fence;
namespace WMT {
class SharedEvent;
}

namespace mullion {
class ArgumentEncodingContext;
enum class D3D10UnbindKind { Sampler, ShaderResourceView, RenderTargetView, Predicate };
enum class BackBufferUse { Present, Resize };
}

DEFINE_COM_INTERFACE("3a3f085a-d0fe-4324-b0ae-fe04de18571c",
                     IMTLD3D11DeviceContext)
    : public ID3D11DeviceContext4 {
  virtual void WaitUntilGPUIdle() = 0;
  virtual void PrepareFlush() = 0;
  virtual void UnbindBackBuffer(ID3D11Resource *buffer, mullion::BackBufferUse use) = 0;
  virtual void UnbindReleasedD3D10(mullion::D3D10UnbindKind kind) = 0;
  virtual void Commit() = 0;
  virtual HRESULT WaitEvent(WMT::SharedEvent event, UINT64 value, ID3D12Fence *fence) = 0;
  virtual HRESULT SignalFence(ID3D12Fence *fence, UINT64 value) = 0;
  virtual HRESULT ReturnResource(ID3D11Resource *resource, std::function<void(mullion::ArgumentEncodingContext &)> &&before) = 0;
  virtual void SOGetTargetsWithOffsets(UINT NumBuffers, REFIID riid, void ** ppSOTargets, UINT *pOffsets) = 0;
  virtual HRESULT AcquireSync(ID3D11Resource *pResource, UINT64 Key, DWORD dwMilliseconds) = 0;
  virtual HRESULT ReleaseSync(ID3D11Resource *pResource, UINT64 Key) = 0;
};
