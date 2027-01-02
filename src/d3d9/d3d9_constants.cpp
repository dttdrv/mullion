#include "d3d9_constants.hpp"

namespace mullion::d3d9 {

HRESULT
update_constants(
    ID3D11Device *device, ID3D11DeviceContext *context, ComPtr<ID3D11Buffer> &buffer, const void *data, UINT size,
    UINT used, std::span<const LocalConstant> local
) {
  if (!buffer) {
    const D3D11_BUFFER_DESC desc{size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    const D3D11_SUBRESOURCE_DATA initial{data, 0, 0};
    HRESULT hr = device->CreateBuffer(&desc, local.empty() ? &initial : nullptr, &buffer);
    if (FAILED(hr) || local.empty())
      return hr;
  }
  D3D11_MAPPED_SUBRESOURCE mapped;
  if (HRESULT hr = context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped); FAILED(hr))
    return hr;
  memcpy(mapped.pData, data, used);
  for (const auto &constant : local) {
    const UINT stride = sizeof(constant.bits);
    if (constant.row < used / stride)
      memcpy(static_cast<char *>(mapped.pData) + constant.row * stride, constant.bits, stride);
  }
  context->Unmap(buffer.Get(), 0);
  return S_OK;
}

HRESULT
ConstantBlock::update(ID3D11Device *device, ID3D11DeviceContext *context, const void *data, UINT size) {
  if (contents_.size() == size && !memcmp(contents_.data(), data, size))
    return S_OK;
  if (HRESULT hr = update_constants(device, context, buffer_, data, size, size); FAILED(hr))
    return hr;
  const char *bytes = static_cast<const char *>(data);
  contents_.assign(bytes, bytes + size);
  return S_OK;
}

} // namespace mullion::d3d9
