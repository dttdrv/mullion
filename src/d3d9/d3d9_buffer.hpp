// a Direct3D 9 vertex or index buffer over a D3D11 buffer. every buffer this milestone makes is a dynamic D3D11 one,
// since a D3D9 buffer locks its bytes and a D3D11 buffer that is not dynamic cannot be mapped; the D3D9 contract's
// rules for DISCARD and NOOVERWRITE are applied from the D3D9 usage the buffer was made with.
#pragma once
#include "d3d9_common.hpp"
#include <vector>

namespace mullion::d3d9 {

extern const IID IID_IMTLD3D9Buffer;

// what the device asks a buffer for: the D3D11 buffer under it, how many bytes it has, and what it was made as
struct IMTLD3D9Buffer {
  virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
  virtual ULONG STDMETHODCALLTYPE Release() = 0;
  // the device's binding of the buffer does not change the application's count (Wine's device test checks SetIndices
  // and SetStreamSource leave it alone)
  virtual void add_private_ref() = 0;
  virtual void release_private_ref() = 0;
  virtual ID3D11Buffer *buffer() = 0;
  // the bytes the application last wrote, which are the buffer's contents (a D3D9 buffer is written through Lock)
  virtual const char *contents() = 0;
  virtual UINT size() = 0;
  virtual DWORD usage() = 0;
  virtual D3DFORMAT format() = 0;
};

// the bytes a D3D9 buffer locks: the buffer's whole contents, the CPU's while a lock is held, uploaded into the D3D11
// buffer when the lock is released. a D3D9 lock that does not discard the buffer keeps its contents, while a dynamic
// D3D11 buffer maps only for a whole-buffer discard or a write past what the GPU reads, so the wrapper keeps the bytes
// and Unlock writes all of them.
class Buffer9Storage {
public:
  static D3D11_BUFFER_DESC description(UINT length, D3DFORMAT format) {
    const UINT bind = format == D3DFMT_VERTEXDATA ? D3D11_BIND_VERTEX_BUFFER : D3D11_BIND_INDEX_BUFFER;
    return {length, D3D11_USAGE_DYNAMIC, bind, D3D11_CPU_ACCESS_WRITE, 0, 0};
  }
  Buffer9Storage(
      ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size, DWORD usage, D3DFORMAT format
  );

  void discard_device();
  HRESULT reset_device(ID3D11Device *device, ID3D11DeviceContext *context);
  HRESULT lock(UINT offset, UINT bytes, void **data, DWORD flags);
  HRESULT unlock();

  ID3D11Buffer *buffer() const {
    return buffer_.Get();
  }
  const char *data() const {
    return bytes_.data();
  }
  UINT size() const {
    return static_cast<UINT>(bytes_.size());
  }
  DWORD usage() const {
    return usage_;
  }
  D3DFORMAT format() const {
    return format_;
  }

private:
  ComPtr<ID3D11Buffer> buffer_;
  ComPtr<ID3D11DeviceContext> context_;
  DWORD usage_ = 0;
  D3DFORMAT format_ = D3DFMT_UNKNOWN;
  std::vector<char> bytes_;
  bool locked_ = false;
  bool read_only_ = false;
};

class MTLD3D9VertexBuffer final : private Object9, public IDirect3DVertexBuffer9, public IMTLD3D9Buffer {
public:
  MTLD3D9VertexBuffer(
      IDirect3DDevice9 *device, ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size,
      DWORD usage, D3DPOOL pool, DWORD fvf
  );

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override {
    return Object9::AddRef();
  }
  ULONG STDMETHODCALLTYPE Release() override {
    return Object9::Release();
  }
  void add_private_ref() override { Object9::AddRefPrivate(); }
  void release_private_ref() override { Object9::ReleasePrivate(); }

  ID3D11Buffer *buffer() override {
    return storage_.buffer();
  }
  const char *contents() override {
    return storage_.data();
  }
  UINT size() override {
    return storage_.size();
  }
  DWORD usage() override {
    return storage_.usage();
  }
  D3DFORMAT format() override {
    return storage_.format();
  }

  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void *data, DWORD *size) override;
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override;
  DWORD STDMETHODCALLTYPE SetPriority(DWORD priority) override;
  DWORD STDMETHODCALLTYPE GetPriority() override;
  void STDMETHODCALLTYPE PreLoad() override;
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override;

  HRESULT STDMETHODCALLTYPE Lock(UINT offset, UINT bytes, void **data, DWORD flags) override {
    return storage_.lock(offset, bytes, data, flags);
  }
  HRESULT STDMETHODCALLTYPE Unlock() override {
    return storage_.unlock();
  }
  HRESULT STDMETHODCALLTYPE GetDesc(D3DVERTEXBUFFER_DESC *desc) override;

private:
  // Bound buffers stay bound after public Release (Wine visual.c GetStreamSource after Release(vb_s1)).
  // Drop the counted device reference so Release(device) can reach 0 (Wine device.c test_pinned_buffers);
  // the stream's private ref keeps the buffer object itself.
  void on_last_reference() override { device_ref_.detach(); }

  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  PrivateData9 private_data_;
  DWORD fvf_ = 0;
  D3DPOOL pool_ = D3DPOOL_DEFAULT;
  DWORD priority_ = 0;
  Buffer9Storage storage_;
  DeviceResourceRef resources_{pool_ != D3DPOOL_DEFAULT ? device_ : nullptr, &storage_};
};

class MTLD3D9IndexBuffer final : private Object9, public IDirect3DIndexBuffer9, public IMTLD3D9Buffer {
public:
  MTLD3D9IndexBuffer(
      IDirect3DDevice9 *device, ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size,
      DWORD usage, D3DPOOL pool, D3DFORMAT format
  );

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override {
    return Object9::AddRef();
  }
  ULONG STDMETHODCALLTYPE Release() override {
    return Object9::Release();
  }
  void add_private_ref() override { Object9::AddRefPrivate(); }
  void release_private_ref() override { Object9::ReleasePrivate(); }

  ID3D11Buffer *buffer() override {
    return storage_.buffer();
  }
  const char *contents() override {
    return storage_.data();
  }
  UINT size() override {
    return storage_.size();
  }
  DWORD usage() override {
    return storage_.usage();
  }
  D3DFORMAT format() override {
    return storage_.format();
  }

  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD size, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void *data, DWORD *size) override;
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override;
  DWORD STDMETHODCALLTYPE SetPriority(DWORD priority) override;
  DWORD STDMETHODCALLTYPE GetPriority() override;
  void STDMETHODCALLTYPE PreLoad() override;
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override;

  HRESULT STDMETHODCALLTYPE Lock(UINT offset, UINT bytes, void **data, DWORD flags) override {
    return storage_.lock(offset, bytes, data, flags);
  }
  HRESULT STDMETHODCALLTYPE Unlock() override {
    return storage_.unlock();
  }
  HRESULT STDMETHODCALLTYPE GetDesc(D3DINDEXBUFFER_DESC *desc) override;

private:
  void on_last_reference() override { device_ref_.detach(); }

  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  PrivateData9 private_data_;
  D3DPOOL pool_ = D3DPOOL_DEFAULT;
  DWORD priority_ = 0;
  Buffer9Storage storage_;
  DeviceResourceRef resources_{pool_ != D3DPOOL_DEFAULT ? device_ : nullptr, &storage_};
};

} // namespace mullion::d3d9
