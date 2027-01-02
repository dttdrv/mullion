#pragma once

#include "d3d11.h"

namespace mullion {

template <typename Impl, typename Interface>
auto
GetD3D11Interface(Interface *ptr) {
  return ptr ? static_cast<Impl *>(ptr)->d3d11 : nullptr;
}

void GetD3D10Device(ID3D11DeviceChild *d3d11, ID3D10Device **ppDevice);

void GetD3D10Resource(ID3D11View *d3d11, ID3D10Resource **ppResource);

UINT ConvertD3D11ResourceFlags(UINT MiscFlags);

HRESULT ConvertD3D10ResourceFlags(UINT MiscFlags, UINT &Flags);

// a D3D10 object is a face of the D3D11 object it holds, which counts its references and answers its queries. every
// one holds it first, where the device reads it of any resource (GetD3D11Interface)
template <typename D3D10, typename D3D11>
class D3D10Child : public D3D10 {
public:
  explicit D3D10Child(D3D11 *d3d11) : d3d11(d3d11) {}

  D3D11 *d3d11;

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    return d3d11->QueryInterface(riid, ppvObject);
  }
  ULONG STDMETHODCALLTYPE
  AddRef() final {
    return d3d11->AddRef();
  }
  ULONG STDMETHODCALLTYPE
  Release() final {
    return d3d11->Release();
  }
  void STDMETHODCALLTYPE
  GetDevice(ID3D10Device **ppDevice) final {
    GetD3D10Device(d3d11, ppDevice);
  }
  HRESULT STDMETHODCALLTYPE
  GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) final {
    return d3d11->GetPrivateData(guid, pDataSize, pData);
  }
  HRESULT STDMETHODCALLTYPE
  SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) final {
    return d3d11->SetPrivateData(guid, DataSize, pData);
  }
  HRESULT STDMETHODCALLTYPE
  SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) final {
    return d3d11->SetPrivateDataInterface(guid, pData);
  }
};

// a resource maps through the immediate context
template <typename D3D10, typename D3D11>
class D3D10Resource : public D3D10Child<D3D10, D3D11> {
public:
  D3D10Resource(D3D11 *d3d11, ID3D11DeviceContext *d3d11_context) :
      D3D10Child<D3D10, D3D11>(d3d11),
      d3d11_context(d3d11_context) {}

  ID3D11DeviceContext *d3d11_context;

  void STDMETHODCALLTYPE
  GetType(D3D10_RESOURCE_DIMENSION *rType) final {
    this->d3d11->GetType(reinterpret_cast<D3D11_RESOURCE_DIMENSION *>(rType));
  }
  void STDMETHODCALLTYPE
  SetEvictionPriority(UINT EvictionPriority) final {
    this->d3d11->SetEvictionPriority(EvictionPriority);
  }
  UINT STDMETHODCALLTYPE
  GetEvictionPriority() final {
    return this->d3d11->GetEvictionPriority();
  }
};

template <typename D3D10, typename D3D11>
class D3D10View : public D3D10Child<D3D10, D3D11> {
public:
  using D3D10Child<D3D10, D3D11>::D3D10Child;

  void STDMETHODCALLTYPE
  GetResource(ID3D10Resource **ppResource) final {
    GetD3D10Resource(this->d3d11, ppResource);
  }
};

} // namespace mullion