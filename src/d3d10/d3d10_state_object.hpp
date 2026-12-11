#pragma once

#include "d3d10_util.hpp"

class ID3D11Buffer;

namespace mullion {

class MTLD3D10BlendState final : public D3D10Child<ID3D10BlendState1, ID3D11BlendState> {
public:
  using D3D10Child::D3D10Child;

  void STDMETHODCALLTYPE GetDesc(D3D10_BLEND_DESC *pDesc);

  void STDMETHODCALLTYPE GetDesc1(D3D10_BLEND_DESC1 *pDesc);
};

class MTLD3D10RasterizerState final : public D3D10Child<ID3D10RasterizerState, ID3D11RasterizerState> {
public:
  using D3D10Child::D3D10Child;

  void STDMETHODCALLTYPE GetDesc(D3D10_RASTERIZER_DESC *pDesc);
};

class MTLD3D10SamplerState final : public D3D10Child<ID3D10SamplerState, ID3D11SamplerState> {
public:
  using D3D10Child::D3D10Child;

  void STDMETHODCALLTYPE GetDesc(D3D10_SAMPLER_DESC *pDesc);
};

class MTLD3D10DepthStencilState final : public D3D10Child<ID3D10DepthStencilState, ID3D11DepthStencilState> {
public:
  using D3D10Child::D3D10Child;

  void STDMETHODCALLTYPE GetDesc(D3D10_DEPTH_STENCIL_DESC *pDesc);
};

}; // namespace mullion