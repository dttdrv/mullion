#pragma once

#include "d3d10_util.hpp"

namespace mullion {

class MTLD3D10ShaderResourceView final : public D3D10View<ID3D10ShaderResourceView1, ID3D11ShaderResourceView> {
public:
  using D3D10View::D3D10View;

  void STDMETHODCALLTYPE GetDesc(D3D10_SHADER_RESOURCE_VIEW_DESC *pDesc);

  void STDMETHODCALLTYPE GetDesc1(D3D10_SHADER_RESOURCE_VIEW_DESC1 *pDesc);
};

class MTLD3D10RenderTargetView final : public D3D10View<ID3D10RenderTargetView, ID3D11RenderTargetView> {
public:
  using D3D10View::D3D10View;

  void STDMETHODCALLTYPE GetDesc(D3D10_RENDER_TARGET_VIEW_DESC *pDesc);
};

class MTLD3D10DepthStencilView final : public D3D10View<ID3D10DepthStencilView, ID3D11DepthStencilView> {
public:
  using D3D10View::D3D10View;

  void STDMETHODCALLTYPE GetDesc(D3D10_DEPTH_STENCIL_VIEW_DESC *pDesc);
};

}; // namespace mullion