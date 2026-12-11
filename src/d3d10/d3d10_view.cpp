#include "d3d10_view.hpp"
#include <cstddef>
#include <cstring>

namespace mullion {

// a D3D10 view's description is D3D11's, for the dimensions D3D10 has, which have the same values; a depth stencil
// view's has no flags

void STDMETHODCALLTYPE
MTLD3D10ShaderResourceView::GetDesc1(D3D10_SHADER_RESOURCE_VIEW_DESC1 *pDesc) {
  static_assert(sizeof(D3D10_SHADER_RESOURCE_VIEW_DESC1) == sizeof(D3D11_SHADER_RESOURCE_VIEW_DESC));
  D3D11_SHADER_RESOURCE_VIEW_DESC desc;
  d3d11->GetDesc(&desc);
  memcpy(pDesc, &desc, sizeof(*pDesc));
  if (desc.ViewDimension > D3D11_SRV_DIMENSION_TEXTURECUBEARRAY)
    pDesc->ViewDimension = D3D10_1_SRV_DIMENSION_UNKNOWN;
}

void STDMETHODCALLTYPE
MTLD3D10ShaderResourceView::GetDesc(D3D10_SHADER_RESOURCE_VIEW_DESC *pDesc) {
  static_assert(sizeof(D3D10_SHADER_RESOURCE_VIEW_DESC) <= sizeof(D3D10_SHADER_RESOURCE_VIEW_DESC1));
  D3D10_SHADER_RESOURCE_VIEW_DESC1 desc;
  GetDesc1(&desc);
  memcpy(pDesc, &desc, sizeof(*pDesc));
  if (desc.ViewDimension == D3D10_1_SRV_DIMENSION_TEXTURECUBEARRAY)
    pDesc->ViewDimension = D3D10_SRV_DIMENSION_UNKNOWN;
}

void STDMETHODCALLTYPE
MTLD3D10RenderTargetView::GetDesc(D3D10_RENDER_TARGET_VIEW_DESC *pDesc) {
  static_assert(sizeof(D3D10_RENDER_TARGET_VIEW_DESC) == sizeof(D3D11_RENDER_TARGET_VIEW_DESC));
  D3D11_RENDER_TARGET_VIEW_DESC desc;
  d3d11->GetDesc(&desc);
  memcpy(pDesc, &desc, sizeof(*pDesc));
}

void STDMETHODCALLTYPE
MTLD3D10DepthStencilView::GetDesc(D3D10_DEPTH_STENCIL_VIEW_DESC *pDesc) {
  constexpr size_t dimensions = sizeof(D3D10_DEPTH_STENCIL_VIEW_DESC) - offsetof(D3D10_DEPTH_STENCIL_VIEW_DESC, Texture1D);
  static_assert(dimensions == sizeof(D3D11_DEPTH_STENCIL_VIEW_DESC) - offsetof(D3D11_DEPTH_STENCIL_VIEW_DESC, Texture1D));
  D3D11_DEPTH_STENCIL_VIEW_DESC desc;
  d3d11->GetDesc(&desc);
  pDesc->Format = desc.Format;
  pDesc->ViewDimension = D3D10_DSV_DIMENSION(desc.ViewDimension);
  memcpy(&pDesc->Texture1D, &desc.Texture1D, dimensions);
}

} // namespace mullion
