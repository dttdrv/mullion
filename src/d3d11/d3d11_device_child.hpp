#pragma once

#include "Metal.hpp"
#include "d3d11_device.hpp"
#include "com/com_object.hpp"
#include "com/com_private_data.hpp"
#include "d3d11_private.h"
#include <type_traits>

namespace mullion {

template <typename... Base> class MTLD3D11DeviceObject : public Base... {

public:
  MTLD3D11DeviceObject(MTLD3D11Device *pDevice) : m_parent(pDevice) {}

  virtual void OnSetDebugObjectName(LPCSTR Name) {}

  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize,
                                           void *pData) final {
    return m_privateData.getData(guid, pDataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize,
                                           const void *pData) final {
    if (guid == WKPDID_D3DDebugObjectName) {
      auto pool = WMT::MakeAutoreleasePool();
      std::string str((char *)pData, DataSize);
      OnSetDebugObjectName(str.c_str());
    }
    return m_privateData.setData(guid, DataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE
  SetPrivateDataInterface(REFGUID guid, const IUnknown *pUnknown) final {
    return m_privateData.setInterface(guid, pUnknown);
  }

  void STDMETHODCALLTYPE GetDevice(ID3D11Device **ppDevice) final {
    *ppDevice = ref(m_parent);
  }

protected:
  void
  UnbindD3D10FinalRelease() {
    // These are the final-release cases observed by Wine's D3D10 test_state_refcounting.
    // Rasterizer states deliberately remain bound. D3D11 devices retain their existing binding rules.
    if constexpr (((std::is_base_of_v<ID3D11SamplerState, Base>) || ...)) {
      if (m_parent->api() == ImmediateApi::D3D10)
        m_parent->GetImmediateContextPrivate()->UnbindReleasedD3D10(D3D10UnbindKind::Sampler);
    } else if constexpr (((std::is_base_of_v<ID3D11ShaderResourceView, Base>) || ...)) {
      if (m_parent->api() == ImmediateApi::D3D10)
        m_parent->GetImmediateContextPrivate()->UnbindReleasedD3D10(D3D10UnbindKind::ShaderResourceView);
    } else if constexpr (((std::is_base_of_v<ID3D11RenderTargetView, Base>) || ...)) {
      if (m_parent->api() == ImmediateApi::D3D10)
        m_parent->GetImmediateContextPrivate()->UnbindReleasedD3D10(D3D10UnbindKind::RenderTargetView);
    } else if constexpr (((std::is_base_of_v<ID3D11Query, Base>) || ...)) {
      if (m_parent->api() == ImmediateApi::D3D10)
        m_parent->GetImmediateContextPrivate()->UnbindReleasedD3D10(D3D10UnbindKind::Predicate);
    }
  }

  MTLD3D11Device *const m_parent;

private:
  ComPrivateData m_privateData;
};

/**
In DXVK, DeviceChild hold a strong reference of Device
if it has public reference count > 0

At the moment, I prevent holding a strong reference to Device
in all internal interfaces (DeviceChild) expect for swapchain

So that the Device can use strong reference to any other interfaces
without circular reference. And yes the Device interface can be disposed
before DeviceChild. This should be OK since the document says:

> Direct3D 10 or later has slightly modified lifetime rules for objects.
> In particular, objects that are derived from ID3DxxDeviceChild never
> outlive their parent device (that is, if the owning ID3DxxDevice hits
> a 0 refcount, then all child objects are immediately invalid as well)

see https://learn.microsoft.com/en-us/windows/win32/prog-dx-with-com

(by the way, the next statement "Also, when you use Set methods to bind
objects to the render pipeline, these references don't increase the
reference count (that is, they are weak references)." is false in DX11)

Speaking of multi-threading:
- might be appropriate to let CommandChunk hold a strong ref
- should double check ThreadgroupWork

*/

template <typename... Base>
class MTLD3D11DeviceChild : public MTLD3D11DeviceObject<ComObject<Base...>> {

public:
  MTLD3D11DeviceChild(MTLD3D11Device *pDevice)
      : MTLD3D11DeviceObject<ComObject<Base...>>(pDevice) {}

  virtual ~MTLD3D11DeviceChild() {};

  // what the application holds, holds its device (Wine's d3d11 tests count it on Windows)
  ULONG STDMETHODCALLTYPE
  AddRef() {
    ULONG count = ComObject<Base...>::AddRef();
    if (count == 1)
      this->m_parent->AddRef();
    return count;
  }

  ULONG STDMETHODCALLTYPE
  Release() {
    auto parent = this->m_parent;
    ULONG count = --this->m_refCount;
    if (!count) {
      // The public reference's private reservation keeps this object and its device alive while bindings clear.
      this->UnbindD3D10FinalRelease();
      this->ReleasePrivate();
      parent->Release();
    }
    return count;
  }
};

/**
Object lifetime is maintained separately
So `AddRef`/`Release` only maintains a refcount that makes
the application happy. That means 0 refcount is still valid
and won't cause object destruction.
 */
template <typename... Base>
class ManagedDeviceChild : public MTLD3D11DeviceObject<Base...> {

public:
  ManagedDeviceChild(MTLD3D11Device *pDevice)
      : MTLD3D11DeviceObject<Base...>(pDevice) {}

  virtual ~ManagedDeviceChild() {};

  ULONG STDMETHODCALLTYPE AddRef() {
    uint32_t refCount = this->m_refCount++;
    if (unlikely(!refCount)) {
      this->m_parent->AddRef();
      this->AddRefPrivate();
    }
    return refCount + 1;
  }

  ULONG STDMETHODCALLTYPE Release() {
    // a release the application has no reference for changes nothing: the count stays 0, so a later AddRef holds the
    // object again (Wine's test_sample_attached_rtv releases its bound sampler twice, which Windows lets pass)
    uint32_t refCount = this->m_refCount.load();
    do {
      if (unlikely(!refCount))
        return 0;
    } while (!this->m_refCount.compare_exchange_weak(refCount, refCount - 1));
    if (unlikely(!--refCount)) {
      auto parent = this->m_parent;
      this->UnbindD3D10FinalRelease();
      this->ReleasePrivate();
      parent->Release();
    }
    return refCount;
  }

  virtual void Recycle() {}

  void AddRefPrivate() { ++m_refPrivate; }

  void ReleasePrivate() {
    D3D11_ASSERT(m_refPrivate > 0u && "try to release a 0 reference object");
    uint32_t refPrivate = --m_refPrivate;
    if (unlikely(!refPrivate)) {
      this->Recycle();
    }
  }

  bool HasPublicRef() const { return m_refCount.load(std::memory_order_acquire) != 0; }

protected:
  std::atomic<uint32_t> m_refCount = {0ul};
  std::atomic<uint32_t> m_refPrivate = {0ul};
};

template <typename... Interface> struct Interfaces {};

// a device child's QueryInterface: its own interfaces (with IUnknown and ID3D11DeviceChild) answer the object, its
// D3D10 ones (with ID3D10DeviceChild) its D3D10 counterpart where it has one; another is logged once, as `name`'s
template <typename Self, typename Counterpart, typename First, typename... Own, typename... D3D10>
HRESULT
QueryDeviceChild(
    Self *self, Counterpart d3d10, Interfaces<First, Own...>, Interfaces<D3D10...>, const char *name, REFIID riid,
    void **ppvObject
) {
  if (!ppvObject)
    return E_POINTER;
  *ppvObject = nullptr;
  if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) || riid == __uuidof(First) ||
      ((riid == __uuidof(Own)) || ...)) {
    *ppvObject = ref(self);
    return S_OK;
  }
  if constexpr (sizeof...(D3D10) > 0) {
    if (riid == __uuidof(ID3D10DeviceChild) || ((riid == __uuidof(D3D10)) || ...)) {
      *ppvObject = ref(d3d10);
      return S_OK;
    }
  }
  if (logQueryInterfaceError(__uuidof(First), riid))
    WARN(name, ": Unknown interface query ", str::format(riid));
  return E_NOINTERFACE;
}

} // namespace mullion
