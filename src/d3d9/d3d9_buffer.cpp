#include "d3d9_buffer.hpp"
#include <cstring>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9Buffer = {0x2f6a5d4c, 0x8b1e, 0x4c07, {0x9a, 0x63, 0x1d, 0x7e, 0x52, 0xb0, 0x8c, 0x45}};

Buffer9Storage::Buffer9Storage(
    ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size, DWORD usage, D3DFORMAT format
)
    : buffer_(std::move(buffer)), context_(context), usage_(usage), format_(format), bytes_(size) {}

void
Buffer9Storage::discard_device() {
  buffer_.Reset();
  context_.Reset();
}

HRESULT
Buffer9Storage::reset_device(ID3D11Device *device, ID3D11DeviceContext *context) {
  auto desc = description(size(), format_);
  D3D11_SUBRESOURCE_DATA data{bytes_.data()};
  if (HRESULT hr = device->CreateBuffer(&desc, &data, &buffer_); FAILED(hr))
    return hr;
  context_ = context;
  return S_OK;
}

HRESULT
Buffer9Storage::lock(UINT offset, UINT bytes, void **data, DWORD flags) {
  if (!data)
    return D3DERR_INVALIDCALL;
  *data = nullptr;
  if (locked_)
    return D3DERR_INVALIDCALL;
  // unknown lock flags (including both DISCARD and NOOVERWRITE, or garbage like 0xdeadbeef) are ignored the way
  // Windows XP ignored them: Wine device.c marks Win7's refusal of nonsense flags as broken because Shaiya depends
  // on the XP result
  // DISCARD/NOOVERWRITE without D3DUSAGE_DYNAMIC are accepted as ordinary locks: Windows and Wine's device tests
  // Lock DEFAULT-pool buffers with D3DLOCK_DISCARD successfully (device.c Lock after CreateVertexBuffer usage 0)
  if (offset > size())
    return D3DERR_INVALIDCALL;
  if (!bytes)
    bytes = size() - offset;
  if (bytes > size() - offset)
    return D3DERR_INVALIDCALL;

  // DISCARD says the old contents need not be there and NOOVERWRITE says the GPU will not read them: either way the
  // CPU writes these bytes, and Unlock is what makes them the buffer's. the bytes are the buffer's whole contents (the
  // device never writes a buffer but through them), so a READONLY lock reads them and its Unlock uploads nothing
  *data = bytes_.data() + offset;
  locked_ = true;
  read_only_ = (flags & D3DLOCK_READONLY) != 0;
  return S_OK;
}

HRESULT
Buffer9Storage::unlock() {
  if (!locked_)
    return D3DERR_INVALIDCALL;
  if (read_only_) {
    locked_ = false;
    return S_OK;
  }

  if (!context_)
    return D3DERR_DEVICELOST;
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context_->Map(buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return D3DERR_INVALIDCALL;
  memcpy(mapped.pData, bytes_.data(), bytes_.size());
  context_->Unmap(buffer_.Get(), 0);
  locked_ = false;
  return S_OK;
}

MTLD3D9VertexBuffer::MTLD3D9VertexBuffer(
    IDirect3DDevice9 *device, ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size,
    DWORD usage, D3DPOOL pool, DWORD fvf
)
    : device_(device), device_ref_(device, true), fvf_(fvf), pool_(pool),
      storage_(std::move(buffer), context, size, usage, D3DFMT_VERTEXDATA) {}

HRESULT STDMETHODCALLTYPE
MTLD3D9VertexBuffer::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DVertexBuffer9)) {
    *object = static_cast<IDirect3DVertexBuffer9 *>(this);
  } else if (riid == IID_IMTLD3D9Buffer) {
    *object = static_cast<IMTLD3D9Buffer *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VertexBuffer::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  device_->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VertexBuffer::SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) {
  return private_data_.set(guid, data, size, flags);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VertexBuffer::GetPrivateData(REFGUID guid, void *data, DWORD *size) {
  return private_data_.get(guid, data, size);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VertexBuffer::FreePrivateData(REFGUID guid) {
  return private_data_.free(guid);
}

DWORD STDMETHODCALLTYPE
MTLD3D9VertexBuffer::SetPriority(DWORD priority) {
  const DWORD previous = priority_;
  if (pool_ == D3DPOOL_MANAGED)
    priority_ = priority;
  return previous;
}

DWORD STDMETHODCALLTYPE
MTLD3D9VertexBuffer::GetPriority() {
  return priority_;
}

void STDMETHODCALLTYPE
MTLD3D9VertexBuffer::PreLoad() {}

D3DRESOURCETYPE STDMETHODCALLTYPE
MTLD3D9VertexBuffer::GetType() {
  return D3DRTYPE_VERTEXBUFFER;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9VertexBuffer::GetDesc(D3DVERTEXBUFFER_DESC *desc) {
  if (!desc)
    return D3DERR_INVALIDCALL;
  desc->Format = D3DFMT_VERTEXDATA;
  desc->Type = D3DRTYPE_VERTEXBUFFER;
  desc->Usage = storage_.usage();
  desc->Pool = pool_;
  desc->Size = storage_.size();
  desc->FVF = fvf_;
  return S_OK;
}

MTLD3D9IndexBuffer::MTLD3D9IndexBuffer(
    IDirect3DDevice9 *device, ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size,
    DWORD usage, D3DPOOL pool, D3DFORMAT format
)
    : device_(device), device_ref_(device, true), pool_(pool), storage_(std::move(buffer), context, size, usage, format) {}

HRESULT STDMETHODCALLTYPE
MTLD3D9IndexBuffer::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DResource9) || riid == __uuidof(IDirect3DIndexBuffer9)) {
    *object = static_cast<IDirect3DIndexBuffer9 *>(this);
  } else if (riid == IID_IMTLD3D9Buffer) {
    *object = static_cast<IMTLD3D9Buffer *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9IndexBuffer::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  device_->AddRef();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9IndexBuffer::SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) {
  return private_data_.set(guid, data, size, flags);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9IndexBuffer::GetPrivateData(REFGUID guid, void *data, DWORD *size) {
  return private_data_.get(guid, data, size);
}

HRESULT STDMETHODCALLTYPE
MTLD3D9IndexBuffer::FreePrivateData(REFGUID guid) {
  return private_data_.free(guid);
}

DWORD STDMETHODCALLTYPE
MTLD3D9IndexBuffer::SetPriority(DWORD priority) {
  const DWORD previous = priority_;
  if (pool_ == D3DPOOL_MANAGED)
    priority_ = priority;
  return previous;
}

DWORD STDMETHODCALLTYPE
MTLD3D9IndexBuffer::GetPriority() {
  return priority_;
}

void STDMETHODCALLTYPE
MTLD3D9IndexBuffer::PreLoad() {}

D3DRESOURCETYPE STDMETHODCALLTYPE
MTLD3D9IndexBuffer::GetType() {
  return D3DRTYPE_INDEXBUFFER;
}

HRESULT STDMETHODCALLTYPE
MTLD3D9IndexBuffer::GetDesc(D3DINDEXBUFFER_DESC *desc) {
  if (!desc)
    return D3DERR_INVALIDCALL;
  desc->Format = storage_.format();
  desc->Type = D3DRTYPE_INDEXBUFFER;
  desc->Usage = storage_.usage();
  desc->Pool = pool_;
  desc->Size = storage_.size();
  return S_OK;
}

} // namespace mullion::d3d9
