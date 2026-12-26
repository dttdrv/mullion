#pragma once
#include "d3d9_common.hpp"
#include "../d3d11/d3d11_interfaces.hpp"
#include <atomic>
#include <variant>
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
  // gives a draw what an open lock has written so far
  virtual HRESULT upload_open() = 0;
};

class Buffer9Storage {
public:
  static D3D11_BUFFER_DESC description(UINT length, D3DFORMAT format) {
    const UINT bind = format == D3DFMT_VERTEXDATA ? D3D11_BIND_VERTEX_BUFFER : D3D11_BIND_INDEX_BUFFER;
    return {length, D3D11_USAGE_DYNAMIC, bind, D3D11_CPU_ACCESS_WRITE, 0, 0};
  }
  Buffer9Storage(
      const std::atomic<UINT> &draws, ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size,
      DWORD usage, D3DPOOL pool, D3DFORMAT format
  );
  ~Buffer9Storage();

  // the shadows locked for writing. a draw looks at its buffers only while there is one
  static inline std::atomic<UINT> open_shadows = 0;

  void discard_device();
  HRESULT reset_device(ID3D11Device *device, ID3D11DeviceContext *context);
  HRESULT lock(UINT offset, UINT bytes, void **data, DWORD flags);
  HRESULT unlock();
  HRESULT upload_open();

  ID3D11Buffer *buffer() const {
    return buffer_.Get();
  }
  const char *data() const {
    if (auto stream = std::get_if<Stream>(&storage_))
      return stream->bytes;
    return std::get<Shadow>(storage_).bytes.data();
  }
  UINT size() const {
    return size_;
  }
  DWORD usage() const {
    return usage_;
  }
  D3DFORMAT format() const {
    return format_;
  }

private:
  // the draws its device made so far: an allocation is free to write until the first one after it was taken
  const std::atomic<UINT> &draws_;
  ComPtr<ID3D11Buffer> buffer_;
  UINT size_;
  DWORD usage_ = 0;
  D3DFORMAT format_ = D3DFMT_UNKNOWN;
  struct Shadow {
    ComPtr<ID3D11DeviceContext> context;
    std::vector<char> bytes;
    // the open lock's range, and whether no draw reads it (D3DLOCK_NOOVERWRITE)
    UINT offset = 0, count = 0;
    bool appends = false;
  };
  struct Stream {
    ComPtr<IMTLD3D11ContextExt2> context;
    char *bytes;
  };
  std::variant<Shadow, Stream> storage_;
  enum class Lock { Unlocked, Appendable, Reading, Writing };
  Lock lock_ = Lock::Unlocked;
  // `draws_` when the current allocation was taken. a new buffer has not been given its bytes yet
  UINT taken_at_ = draws_ - 1;

  bool unread() const {
    return taken_at_ == draws_;
  }
  bool shadow_open() const {
    return lock_ == Lock::Writing && std::holds_alternative<Shadow>(storage_);
  }
  HRESULT upload();
};

class MTLD3D9VertexBuffer final : private Object9, public IDirect3DVertexBuffer9, public IMTLD3D9Buffer {
public:
  MTLD3D9VertexBuffer(
      IDirect3DDevice9 *device, const std::atomic<UINT> &draws, ComPtr<ID3D11Buffer> buffer,
      const ComPtr<ID3D11DeviceContext> &context, UINT size, DWORD usage, D3DPOOL pool, DWORD fvf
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
  HRESULT upload_open() override {
    return storage_.upload_open();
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
      IDirect3DDevice9 *device, const std::atomic<UINT> &draws, ComPtr<ID3D11Buffer> buffer,
      const ComPtr<ID3D11DeviceContext> &context, UINT size, DWORD usage, D3DPOOL pool, D3DFORMAT format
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
  HRESULT upload_open() override {
    return storage_.upload_open();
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

// vertices or indices written for one draw, each after the last in one buffer. the draws before it still read theirs,
// so a write only starts a new allocation when the buffer is full
class UploadRing {
public:
  explicit UploadRing(D3D11_BIND_FLAG bind) : bind_(bind) {}

  // `bytes` to write until unmap, which are at offset() of buffer(). null when there is no memory for them
  void *map(ID3D11Device *device, ID3D11DeviceContext *context, uint64_t bytes);
  void
  unmap(ID3D11DeviceContext *context) {
    context->Unmap(buffer_.Get(), 0);
  }
  ID3D11Buffer *
  buffer() const {
    return buffer_.Get();
  }
  UINT
  offset() const {
    return offset_;
  }
  void
  reset() {
    buffer_.Reset();
    size_ = offset_ = next_ = 0;
  }

private:
  D3D11_BIND_FLAG bind_;
  ComPtr<ID3D11Buffer> buffer_;
  UINT size_ = 0;
  UINT offset_ = 0; // the last write
  UINT next_ = 0;   // the first byte no draw reads
};

} // namespace mullion::d3d9
