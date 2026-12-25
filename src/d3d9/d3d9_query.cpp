#include "d3d9_query.hpp"
#include <algorithm>
#include <optional>
#include <cstring>

namespace mullion::d3d9 {

static std::optional<D3D11_QUERY>
d3d11_query_of(D3DQUERYTYPE type) {
  switch (type) {
  case D3DQUERYTYPE_EVENT:
    return D3D11_QUERY_EVENT;
  case D3DQUERYTYPE_OCCLUSION:
    return D3D11_QUERY_OCCLUSION;
  case D3DQUERYTYPE_TIMESTAMP:
    return D3D11_QUERY_TIMESTAMP;
  case D3DQUERYTYPE_TIMESTAMPFREQ:
  case D3DQUERYTYPE_TIMESTAMPDISJOINT:
    return D3D11_QUERY_TIMESTAMP_DISJOINT;
  default:
    return std::nullopt;
  }
}

void
MTLD3D9Query::discard_device() {
  context_.Reset();
  query_.Reset();
  phase_ = Phase::Created;
}

HRESULT
MTLD3D9Query::reset_device(ID3D11Device *device, ID3D11DeviceContext *context) {
  D3D11_QUERY_DESC desc{*d3d11_query_of(type_), 0};
  if (HRESULT hr = device->CreateQuery(&desc, &query_); FAILED(hr))
    return hr;
  context_ = context;
  cache_size_ = 0;
  return S_OK;
}

HRESULT
MTLD3D9Query::create(
    IDirect3DDevice9 *device, ID3D11Device *d3d11_device, ID3D11DeviceContext *context, D3DQUERYTYPE type,
    IDirect3DQuery9 **query
) {
  // CreateQuery(NULL) is the support probe: D3D_OK if the type is made, D3DERR_NOTAVAILABLE otherwise (Wine device.c)
  if (!d3d11_query_of(type))
    return D3DERR_NOTAVAILABLE;
  if (!query)
    return S_OK;
  // on refusal the caller's pointer is left alone (Wine device.c leaves 0xdeadbeef)
  if (!device || !d3d11_device || !context)
    return D3DERR_NOTAVAILABLE;

  ComPtr<MTLD3D9Query> result;
  result.Attach(new (std::nothrow) MTLD3D9Query(device, type));
  if (!result)
    return E_OUTOFMEMORY;
  if (FAILED(result->reset_device(d3d11_device, context)))
    return D3DERR_NOTAVAILABLE;
  *query = result.Detach();
  return S_OK;
}

HRESULT
MTLD3D9Query::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DQuery9)) {
    *object = static_cast<IDirect3DQuery9 *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT
MTLD3D9Query::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (*device)
    (*device)->AddRef();
  return S_OK;
}

DWORD STDMETHODCALLTYPE
MTLD3D9Query::GetDataSize() {
  switch (type_) {
  case D3DQUERYTYPE_EVENT:
  case D3DQUERYTYPE_TIMESTAMPDISJOINT:
    return sizeof(WINBOOL);
  case D3DQUERYTYPE_OCCLUSION:
    return sizeof(DWORD);
  case D3DQUERYTYPE_TIMESTAMP:
  case D3DQUERYTYPE_TIMESTAMPFREQ:
    return sizeof(UINT64);
  default:
    return 0;
  }
}

HRESULT
MTLD3D9Query::Issue(DWORD flags) {
  if ((flags & ~(DWORD)(D3DISSUE_BEGIN | D3DISSUE_END)) || !(flags & (D3DISSUE_BEGIN | D3DISSUE_END)))
    return D3DERR_INVALIDCALL;
  if (!context_)
    return D3DERR_DEVICELOST;
  cache_size_ = 0;
  if (flags & D3DISSUE_BEGIN) {
    if (type_ == D3DQUERYTYPE_OCCLUSION || type_ == D3DQUERYTYPE_TIMESTAMPDISJOINT)
      context_->Begin(query_.Get());
    phase_ = Phase::Building;
  }
  if (flags & D3DISSUE_END) {
    if (type_ == D3DQUERYTYPE_TIMESTAMPFREQ)
      context_->Begin(query_.Get());
    context_->End(query_.Get());
    phase_ = Phase::Issued;
  }
  return S_OK;
}

HRESULT
MTLD3D9Query::GetData(void *data, DWORD size, DWORD flags) {
  if (flags & ~(DWORD)D3DGETDATA_FLUSH)
    return D3DERR_INVALIDCALL;
  // size 0 with a null pointer is the "is it done" probe; size 0 with a data pointer is also accepted (Microsoft
  // Learn allows pData when dwSize is 0 as a status poll). A non-zero size may be smaller than GetDataSize and then
  // only that many bytes are written (Wine device.c TIMESTAMPFREQ GetData of a DWORD into a UINT64 buffer), or
  // larger, and then the bytes past the query's data stay the caller's (Wine device.c dword[1] after an occlusion
  // read) — Wine's d3d9 GetData validates no size
  if (!data && size)
    return D3DERR_INVALIDCALL;
  if (!context_)
    return D3DERR_DEVICELOST;
  if (phase_ != Phase::Issued) {
    if (phase_ == Phase::Building)
      return S_FALSE;
    // a never-issued query has no result: the answer Wine's own d3d9 GetData gives, which Wine device.c reads out:
    // zero over the caller's size, then 0xdd over the query's data bytes, and S_OK
    if (data && size) {
      std::memset(data, 0, size);
      std::memset(data, 0xdd, std::min<DWORD>(size, GetDataSize()));
    }
    return S_OK;
  }
  // a status poll or a DWORD read must not narrow a later 64-bit occlusion result.
  auto copy_result = [&] {
    if (!size)
      return;
    auto value = type_ == D3DQUERYTYPE_OCCLUSION && size < sizeof(cache_)
                     ? std::min<UINT64>(cache_, MAXDWORD)
                     : cache_;
    std::memcpy(data, &value, std::min(size, cache_size_));
  };
  if (cache_size_) {
    copy_result();
    return S_OK;
  }
  const UINT get_flags = flags & D3DGETDATA_FLUSH ? 0u : (UINT)D3D11_ASYNC_GETDATA_DONOTFLUSH;
  auto read = [&](auto &result) {
    HRESULT hr = context_->GetData(query_.Get(), &result, sizeof(result), get_flags);
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ? D3DERR_DEVICELOST : hr;
  };
  auto write = [&](const auto &value) {
    static_assert(sizeof(value) <= sizeof(cache_));
    cache_size_ = sizeof(value);
    cache_ = value;
    copy_result();
  };

  switch (type_) {
  case D3DQUERYTYPE_EVENT: {
    WINBOOL signalled;
    if (HRESULT hr = read(signalled); hr != S_OK)
      return hr;
    write(signalled);
    break;
  }
  case D3DQUERYTYPE_OCCLUSION:
  case D3DQUERYTYPE_TIMESTAMP: {
    UINT64 value;
    if (HRESULT hr = read(value); hr != S_OK)
      return hr;
    write(value);
    break;
  }
  case D3DQUERYTYPE_TIMESTAMPFREQ:
  case D3DQUERYTYPE_TIMESTAMPDISJOINT: {
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint;
    if (HRESULT hr = read(disjoint); hr != S_OK)
      return hr;
    if (type_ == D3DQUERYTYPE_TIMESTAMPFREQ)
      write(disjoint.Frequency);
    else
      write(disjoint.Disjoint);
    break;
  }
  default:
    return D3DERR_NOTAVAILABLE;
  }
  return S_OK;
}

} // namespace mullion::d3d9
