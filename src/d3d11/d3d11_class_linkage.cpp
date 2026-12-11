
#include "d3d11_class_linkage.hpp"
#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "d3d11_device.hpp"
#include "log/log.hpp"
#include "util_string.hpp"

namespace mullion {

MTLD3D11ClassLinkage::MTLD3D11ClassLinkage(MTLD3D11Device *pDevice)
    : MTLD3D11DeviceChild<ID3D11ClassLinkage>(pDevice) {}

MTLD3D11ClassLinkage::~MTLD3D11ClassLinkage() {}

HRESULT STDMETHODCALLTYPE
MTLD3D11ClassLinkage::QueryInterface(REFIID riid, void **ppvObject) {
  return QueryDeviceChild(
      this, nullptr, Interfaces<ID3D11ClassLinkage>{}, Interfaces<>{}, "D3D11ClassLinkage", riid, ppvObject
  );
}

HRESULT STDMETHODCALLTYPE MTLD3D11ClassLinkage::CreateClassInstance(
    LPCSTR pClassTypeName, UINT ConstantBufferOffset, UINT ConstantVectorOffset,
    UINT TextureOffset, UINT SamplerOffset, ID3D11ClassInstance **ppInstance) {
  InitReturnPtr(ppInstance);

  ERR("Not implemented yet");
  return E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE MTLD3D11ClassLinkage::GetClassInstance(
    LPCSTR pClassInstanceName, UINT InstanceIndex,
    ID3D11ClassInstance **ppInstance) {
  ERR("Not implemented yet");
  return E_NOTIMPL;
}

} // namespace mullion
