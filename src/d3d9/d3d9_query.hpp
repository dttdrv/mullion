// a query a game makes and asks the GPU about: D3DQUERYTYPE_EVENT, OCCLUSION, TIMESTAMP and TIMESTAMPFREQ, as
// D3D11 event, occlusion and timestamp queries (Microsoft Learn, IDirect3DQuery9). vertex-cache queries are refused.
#pragma once
#include "d3d9_common.hpp"
#include <cstdint>

namespace mullion::d3d9 {

class MTLD3D9Query final : private Object9, public IDirect3DQuery9 {
public:
  void discard_device();
  HRESULT reset_device(ID3D11Device *device, ID3D11DeviceContext *context);
  static HRESULT create(
      IDirect3DDevice9 *device, ID3D11Device *d3d11_device, ID3D11DeviceContext *context, D3DQUERYTYPE type,
      IDirect3DQuery9 **query
  );

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override { return Object9::AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }

  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return type_; }
  DWORD STDMETHODCALLTYPE GetDataSize() override;
  HRESULT STDMETHODCALLTYPE Issue(DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetData(void *data, DWORD size, DWORD flags) override;

private:
  MTLD3D9Query(IDirect3DDevice9 *device, D3DQUERYTYPE type)
      : device_(device), device_ref_(device, true), resources_(device, this), type_(type) {}

  IDirect3DDevice9 *device_;
  DeviceChildRef device_ref_;
  DeviceResourceRef resources_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<ID3D11Query> query_;
  D3DQUERYTYPE type_;
  enum class Phase { Created, Building, Issued };
  Phase phase_ = Phase::Created;
  // the result once a GetData read it, given again until the next Issue without asking the context (DXVK
  // D3D9Query's D3D9_VK_QUERY_CACHED): a game polls a finished query many times a frame
  bool cached_ = false;
  DWORD cache_size_ = 0;
  BYTE cache_[16] = {};
};

} // namespace mullion::d3d9
