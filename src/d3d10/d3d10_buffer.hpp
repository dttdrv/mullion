#pragma once

#include "d3d10_util.hpp"

namespace mullion {

class MTLD3D10Buffer final : public D3D10Resource<ID3D10Buffer, ID3D11Buffer> {
public:
  using D3D10Resource::D3D10Resource;

  HRESULT STDMETHODCALLTYPE Map(D3D10_MAP MapType, UINT MapFlags, void **ppData);

  void STDMETHODCALLTYPE Unmap();

  void STDMETHODCALLTYPE GetDesc(D3D10_BUFFER_DESC *pDesc);
};

}; // namespace mullion