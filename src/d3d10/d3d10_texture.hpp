#pragma once

#include "d3d10_util.hpp"

namespace mullion {

class MTLD3D10Texture1D final : public D3D10Resource<ID3D10Texture1D, ID3D11Texture1D> {
public:
  using D3D10Resource::D3D10Resource;

  HRESULT STDMETHODCALLTYPE Map(UINT Subresource, D3D10_MAP MapType, UINT MapFlags, void **ppData);

  void STDMETHODCALLTYPE Unmap(UINT Subresource);

  void STDMETHODCALLTYPE GetDesc(D3D10_TEXTURE1D_DESC *pDesc);
};

class MTLD3D10Texture2D final : public D3D10Resource<ID3D10Texture2D, ID3D11Texture2D> {
public:
  using D3D10Resource::D3D10Resource;

  HRESULT STDMETHODCALLTYPE
  Map(UINT Subresource, D3D10_MAP MapType, UINT MapFlags, D3D10_MAPPED_TEXTURE2D *pMappedTex2D);

  void STDMETHODCALLTYPE Unmap(UINT Subresource);

  void STDMETHODCALLTYPE GetDesc(D3D10_TEXTURE2D_DESC *pDesc);
};

class MTLD3D10Texture3D final : public D3D10Resource<ID3D10Texture3D, ID3D11Texture3D> {
public:
  using D3D10Resource::D3D10Resource;

  HRESULT STDMETHODCALLTYPE
  Map(UINT Subresource, D3D10_MAP MapType, UINT MapFlags, D3D10_MAPPED_TEXTURE3D *pMappedTex3D);

  void STDMETHODCALLTYPE Unmap(UINT Subresource);

  void STDMETHODCALLTYPE GetDesc(D3D10_TEXTURE3D_DESC *pDesc);
};
}; // namespace mullion