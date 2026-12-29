#include "d3d9_buffer.hpp"
#include <cstring>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9Buffer = {0x2f6a5d4c, 0x8b1e, 0x4c07, {0x9a, 0x63, 0x1d, 0x7e, 0x52, 0xb0, 0x8c, 0x45}};

Buffer9Storage::Buffer9Storage(
    ComPtr<ID3D11Buffer> buffer, const ComPtr<ID3D11DeviceContext> &context, UINT size,
    DWORD usage, D3DPOOL pool, D3DFORMAT format
) :
    buffer_(std::move(buffer)),
    size_(size),
    usage_(usage),
    format_(format) {
  // only DEFAULT buffers stay on the same device for their lifetime. older D3D11 libraries need the CPU copy too.
  ComPtr<IMTLD3D11ContextExt2> ext;
  if (pool == D3DPOOL_DEFAULT && (usage & D3DUSAGE_DYNAMIC) && SUCCEEDED(context.As(&ext))) {
    if (auto bytes = ext->AcquireStream(buffer_.Get(), StreamAccess::Current)) {
      storage_ = Stream{std::move(ext), bytes};
      return;
    }
  }
  Shadow shadow{.context = context, .bytes = LockBytes(size)};
  if (pool == D3DPOOL_MANAGED) {
    if (SUCCEEDED(context.As(&ext)))
      shadow.managed = std::move(ext);
    else
      shadow.managed = LockBytes{};
  }
  storage_ = std::move(shadow);
}

void
Buffer9Storage::discard_device() {
  buffer_.Reset();
  auto &shadow = std::get<Shadow>(storage_);
  shadow.context.Reset();
  if (auto ext = std::get_if<ComPtr<IMTLD3D11ContextExt2>>(&shadow.managed))
    ext->Reset();
}

HRESULT
Buffer9Storage::reset_device(ID3D11Device *device, ID3D11DeviceContext *context) {
  auto desc = description(size(), format_);
  D3D11_SUBRESOURCE_DATA data{this->data()};
  if (HRESULT hr = device->CreateBuffer(&desc, &data, &buffer_); FAILED(hr))
    return hr;
  auto &shadow = std::get<Shadow>(storage_);
  shadow.context = context;
  if (auto ext = std::get_if<ComPtr<IMTLD3D11ContextExt2>>(&shadow.managed))
    if (FAILED(shadow.context.As(ext)))
      return D3DERR_INVALIDCALL;
  use_ = Use::Initial;
  return S_OK;
}

HRESULT
Buffer9Storage::lock(UINT offset, UINT bytes, void **data, DWORD flags) {
  if (!data)
    return D3DERR_INVALIDCALL;
  *data = nullptr;
  if (lock_ == Lock::Reading || lock_ == Lock::Writing)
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

  const bool read = flags & D3DLOCK_READONLY;
  auto mode = flags & ~D3DLOCK_NOSYSLOCK;
  // the promise of NOOVERWRITE holds for a lock that names DISCARD too (Wine visual.c test_map_synchronisation)
  if (mode == (D3DLOCK_NOOVERWRITE | D3DLOCK_DISCARD))
    mode = D3DLOCK_NOOVERWRITE;
  // NOOVERWRITE protects draws since the last lock without it. a read ends that interval.
  const bool appends = mode == D3DLOCK_NOOVERWRITE && lock_ == Lock::Appendable && (usage_ & D3DUSAGE_DYNAMIC);
  if (auto stream = std::get_if<Stream>(&storage_)) {
    if (!read && !appends && use_ != Use::Writable) {
      auto access = mode == D3DLOCK_DISCARD ? StreamAccess::Discard : StreamAccess::Preserve;
      auto next = stream->context->AcquireStream(buffer_.Get(), access);
      if (!next)
        return D3DERR_INVALIDCALL;
      stream->bytes = next;
      use_ = Use::Writable;
    }
    *data = stream->bytes + offset;
  } else {
    auto &shadow = std::get<Shadow>(storage_);
    if (!read) {
      shadow.offset = offset;
      shadow.count = bytes;
      if (use_ == Use::Drawn || use_ == Use::Appended)
        use_ = appends ? Use::Appended : Use::Drawn;
    }
    *data = shadow.bytes.data() + offset;
  }
  lock_ = read ? Lock::Reading : Lock::Writing;
  return S_OK;
}

HRESULT
Buffer9Storage::unlock() {
  if (lock_ == Lock::Reading) {
    lock_ = Lock::Unlocked;
    return S_OK;
  }
  if (lock_ != Lock::Writing)
    return D3DERR_INVALIDCALL;
  if (auto shadow = std::get_if<Shadow>(&storage_)) {
    if (!shadow->context)
      return D3DERR_DEVICELOST;
    // a managed lock commits its own bytes. the first draw and other pools see the whole buffer.
    if (use_ != Use::Initial) {
      if (shadow->ranged() || use_ == Use::Appended)
        if (HRESULT hr = upload(*shadow); FAILED(hr))
          return hr;
      // appending does not retire the earlier draws. a later ordinary write still needs a new allocation.
      if (use_ != Use::Appended)
        use_ = Use::Writable;
    }
  }
  lock_ = Lock::Appendable;
  return S_OK;
}

HRESULT
Buffer9Storage::upload(Shadow &shadow) {
  if (!shadow.context)
    return D3DERR_DEVICELOST;
  const UINT offset = use_ == Use::Initial ? 0 : shadow.offset;
  const UINT count = use_ == Use::Initial ? size_ : shadow.count;
  const char *bytes = shadow.bytes.data();
  if (auto ext = std::get_if<ComPtr<IMTLD3D11ContextExt2>>(&shadow.managed)) {
    auto access = count == size_ ? StreamAccess::Discard : StreamAccess::Preserve;
    char *dst = (*ext)->AcquireStream(buffer_.Get(), use_ == Use::Writable ? StreamAccess::Current : access);
    if (!dst)
      return D3DERR_INVALIDCALL;
    memcpy(dst + offset, bytes + offset, count);
    return S_OK;
  }
  if (auto image = std::get_if<LockBytes>(&shadow.managed)) {
    if (use_ == Use::Initial)
      *image = shadow.bytes;
    else
      memcpy(image->data() + offset, bytes + offset, count);
    bytes = image->data();
  }
  // the managed image on an older device is already current between two writes without a draw.
  const bool in_place = use_ == Use::Appended || (shadow.ranged() && use_ == Use::Writable);
  const auto mode = in_place ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD;
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(shadow.context->Map(buffer_.Get(), 0, mode, 0, &mapped)))
    return D3DERR_INVALIDCALL;
  const UINT first = in_place ? offset : 0;
  memcpy(static_cast<char *>(mapped.pData) + first, bytes + first, in_place ? count : size_);
  shadow.context->Unmap(buffer_.Get(), 0);
  return S_OK;
}

HRESULT
Buffer9Storage::consume(BufferRead read) {
  const bool open = lock_ == Lock::Writing;
  if (!open && use_ == Use::Drawn)
    return S_OK;
  if (auto shadow = std::get_if<Shadow>(&storage_)) {
    if (use_ == Use::Appended) {
      // a short lock may change other bytes too (Pure Pinball). only this range is current so far.
      if (!open && read.first >= shadow->offset && read.end <= shadow->offset + shadow->count)
        return S_OK;
      use_ = Use::Writable;
    }
    if (open || use_ == Use::Initial || (use_ == Use::Writable && !shadow->ranged()))
      if (HRESULT hr = upload(*shadow); FAILED(hr))
        return hr;
  }
  use_ = Use::Drawn;
  return S_OK;
}

// a device that processes vertices in software reads its buffers from system memory: a lock is the same memory each
// time, and DISCARD keeps what it holds (Wine device.c test_pinned_buffers)
static D3DPOOL
memory_of(IDirect3DDevice9 *device, D3DPOOL pool) {
  D3DDEVICE_CREATION_PARAMETERS creation{};
  device->GetCreationParameters(&creation);
  return creation.BehaviorFlags & D3DCREATE_SOFTWARE_VERTEXPROCESSING ? D3DPOOL_SYSTEMMEM : pool;
}

MTLD3D9VertexBuffer::MTLD3D9VertexBuffer(
    IDirect3DDevice9 *device, ComPtr<ID3D11Buffer> buffer,
    const ComPtr<ID3D11DeviceContext> &context, UINT size, DWORD usage, D3DPOOL pool, DWORD fvf
) :
    device_(device),
    device_ref_(device, true),
    fvf_(fvf),
    pool_(pool),
    storage_(std::move(buffer), context, size, usage, memory_of(device, pool), D3DFMT_VERTEXDATA) {}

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
    IDirect3DDevice9 *device, ComPtr<ID3D11Buffer> buffer,
    const ComPtr<ID3D11DeviceContext> &context, UINT size, DWORD usage, D3DPOOL pool, D3DFORMAT format
) :
    device_(device),
    device_ref_(device, true),
    pool_(pool),
    storage_(std::move(buffer), context, size, usage, memory_of(device, pool), format) {}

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

void *
UploadRing::map(ID3D11Device *device, ID3D11DeviceContext *context, uint64_t bytes) {
  // every vertex element and index starts on a multiple of four bytes, so each write is rounded up to one
  constexpr uint64_t kAlignment = 4, kDefaultSize = 256 * 1024;
  bytes = (bytes + kAlignment - 1) & ~(kAlignment - 1);
  if (bytes > UINT_MAX)
    return nullptr;
  if (!buffer_ || bytes > size_) {
    const D3D11_BUFFER_DESC desc{
        UINT(std::max(bytes, kDefaultSize)), D3D11_USAGE_DYNAMIC, UINT(bind_), D3D11_CPU_ACCESS_WRITE, 0, 0
    };
    ComPtr<ID3D11Buffer> buffer;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer)))
      return nullptr;
    buffer_ = std::move(buffer);
    size_ = next_ = desc.ByteWidth;
  }
  const bool full = bytes > size_ - next_;
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context->Map(buffer_.Get(), 0, full ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped)))
    return nullptr;
  offset_ = full ? 0 : next_;
  next_ = offset_ + UINT(bytes);
  return static_cast<char *>(mapped.pData) + offset_;
}

} // namespace mullion::d3d9
