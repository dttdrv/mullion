// the constants a draw's shaders read, and the D3D11 buffers they are uploaded to. a dynamic buffer keeps nothing
// across a discarding map, so what decides an upload is what the last one wrote.
#pragma once
#include "d3d9_common.hpp"
#include <algorithm>
#include <bit>
#include <span>
#include <vector>

namespace mullion::d3d9 {

// direct reads use immediates. an indexed read needs these rows in the uploaded buffer.
struct LocalConstant {
  UINT row;
  DWORD bits[4];

  bool operator==(const LocalConstant &) const = default;
};

// writes the first `used` of the `size` bytes at `data` into `buffer`, which is made `size` bytes long by the first
// call
HRESULT update_constants(
    ID3D11Device *device, ID3D11DeviceContext *context, ComPtr<ID3D11Buffer> &buffer, const void *data, UINT size,
    UINT used, std::span<const LocalConstant> local = {}
);

// the registers of one type a Set*ShaderConstant* call writes and a stage's program reads
template <typename T, UINT Width> class ConstantTable {
public:
  explicit ConstantTable(UINT registers) : values_(size_t(registers) * Width) {}

  UINT
  registers() const {
    return UINT(values_.size() / Width);
  }

  bool
  holds(UINT start, UINT count) const {
    return count <= registers() && start <= registers() - count;
  }

  // one past the last register that is not zero, at most
  UINT
  written() const {
    return written_;
  }

  const T *
  read(UINT start) const {
    return &values_[size_t(start) * Width];
  }

  // games set the values a register already has: that is no change
  void
  write(UINT start, const T *data, UINT count) {
    T *registers = &values_[size_t(start) * Width];
    const size_t bytes = size_t(count) * Width * sizeof(T);
    if (!memcmp(registers, data, bytes))
      return;
    memcpy(registers, data, bytes);
    if (start < current_) {
      // writes under a shader definition affect Get but leave its uploaded value intact.
      UINT first = start;
      for (const auto &def : local_)
        if (def.row == first)
          ++first;
      if (first < start + count)
        current_ = std::min(current_, first);
    }
    // a state block restores the whole table, most of it registers no one wrote
    const auto zero = [](T value) { return value == T{}; };
    UINT end = start + count;
    while (end > written_ && std::all_of(read(end - 1), read(end - 1) + Width, zero))
      end--;
    written_ = std::max(written_, end);
  }

  void
  reset() {
    std::ranges::fill(values_, T{});
    current_ = written_ = 0;
  }

  void
  discard_device() {
    buffer_.Reset();
    capacity_ = current_ = 0;
  }

  void
  bind_local(std::span<const LocalConstant> definitions) {
    if (current_ && !std::ranges::equal(local_, definitions)) {
      for (const auto rows : {local_, definitions})
        for (const auto &def : rows)
          if (def.row < current_ && memcmp(read(def.row), def.bits, sizeof(def.bits)))
            current_ = def.row;
    }
    local_ = definitions;
  }

  // the buffer with its first `registers` registers up to date, which are all the program reads
  HRESULT
  upload(ID3D11Device *device, ID3D11DeviceContext *context, UINT registers) {
    if (registers <= current_)
      return S_OK;
    // each discard takes a slice the size of the buffer, even for a shader that reads one row
    constexpr UINT stride = Width * sizeof(T);
    if (registers > capacity_) {
      const UINT capacity = std::min(this->registers(), std::bit_ceil(registers));
      ComPtr<ID3D11Buffer> next;
      HRESULT hr = update_constants(device, context, next, values_.data(), capacity * stride, capacity * stride, local_);
      if (FAILED(hr))
        return hr;
      buffer_ = std::move(next);
      capacity_ = current_ = capacity;
      return S_OK;
    }
    HRESULT hr = update_constants(device, context, buffer_, values_.data(), capacity_ * stride, registers * stride, local_);
    if (SUCCEEDED(hr))
      current_ = registers;
    return hr;
  }

  ID3D11Buffer *
  buffer() const {
    return buffer_.Get();
  }

private:
  std::vector<T> values_;
  std::span<const LocalConstant> local_;
  ComPtr<ID3D11Buffer> buffer_;
  UINT capacity_ = 0;
  // prefix of the buffer that matches the table with the current shader definitions
  UINT current_ = 0;
  UINT written_ = 0;
};

inline constexpr UINT kFloatConstants = 256, kIntConstants = 16, kBoolConstants = 16;

// and those of a vertex shader under software vertex processing (Microsoft Learn, "vs_2_sw")
inline constexpr UINT kSoftwareFloatConstants = 8192, kSoftwareIntConstants = 2048, kSoftwareBoolConstants = 2048;

struct ShaderConstants {
  explicit ShaderConstants(bool software = false)
      : floats(software ? kSoftwareFloatConstants : kFloatConstants),
        ints(software ? kSoftwareIntConstants : kIntConstants),
        bools(software ? kSoftwareBoolConstants : kBoolConstants) {}

  ConstantTable<float, 4> floats;
  ConstantTable<int32_t, 4> ints;
  ConstantTable<WINBOOL, 1> bools;

  void
  reset() {
    floats.reset();
    ints.reset();
    bools.reset();
  }

  void
  discard_device() {
    floats.discard_device();
    ints.discard_device();
    bools.discard_device();
  }
};

// a block the draw path works out whole for each draw, uploaded when its bytes differ from the last draw's
class ConstantBlock {
public:
  HRESULT update(ID3D11Device *device, ID3D11DeviceContext *context, const void *data, UINT size);

  ID3D11Buffer *
  buffer() const {
    return buffer_.Get();
  }

private:
  ComPtr<ID3D11Buffer> buffer_;
  std::vector<char> contents_;
};

} // namespace mullion::d3d9
