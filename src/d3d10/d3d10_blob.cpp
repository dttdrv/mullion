#include "d3d10_blob.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <memory>
#include <new>

namespace mullion {

class MallocBlob : public ComObject<ID3D10Blob> {
public:
  MallocBlob(std::unique_ptr<std::byte[]> data, SIZE_T Size) noexcept : data_(std::move(data)), size_(Size) {
    assert(data_ != nullptr);
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    InitReturnPtr(ppvObject);

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D10Blob)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    return E_NOINTERFACE;
  };

  void *STDMETHODCALLTYPE
  GetBufferPointer() final {
    return data_.get();
  }

  SIZE_T STDMETHODCALLTYPE
  GetBufferSize() final {
    return size_;
  };

private:
  std::unique_ptr<std::byte[]> data_;
  SIZE_T size_;
};

HRESULT
CreateBlobFromMalloc(SIZE_T Size, ID3D10Blob **ppBlob) {
  std::unique_ptr<std::byte[]> data(new (std::nothrow) std::byte[std::max<SIZE_T>(Size, 1)]);
  if (!data)
    return E_OUTOFMEMORY;
  auto blob = Com(new MallocBlob(std::move(data), Size));
  return blob->QueryInterface(IID_PPV_ARGS(ppBlob));
}

} // namespace mullion