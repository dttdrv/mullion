#include "d3d10_device.hpp"
#include <algorithm>
#include <span>
#include "d3d10_input_layout.hpp"
#include "d3d10_buffer.hpp"
#include "d3d10_shader.hpp"
#include "d3d10_state_object.hpp"
#include "d3d10_view.hpp"
#include "d3d10_texture.hpp"
#include "../d3d11/d3d11_context.hpp"
#include "../d3d11/d3d11_device.hpp"

namespace mullion {

template <typename Impl, typename Interface>
auto
GetD3D11Interface(Interface *ptr) {
  return ptr ? static_cast<Impl *>(ptr)->d3d11 : nullptr;
}

// gets `count` slots from `start` through D3D11's getter into D3D10 interfaces. D3D11 writes as many entries as asked
// for, so it is asked only for the slots there are, and those past them are null, as D3D11 answers them
template <UINT Slots, typename D3D11, typename D3D10, typename Get>
void
GetFromD3D11(UINT start, UINT count, D3D10 **out, Get get) {
  D3D11 *objects[Slots];
  const UINT there = start < Slots ? std::min(count, Slots - start) : 0;
  get(start, there, objects);
  for (UINT i = 0; i < count; i++) {
    out[i] = nullptr;
    if (i < there && objects[i]) {
      objects[i]->QueryInterface(IID_PPV_ARGS(&out[i]));
      objects[i]->Release();
    }
  }
}

// sets `count` slots from `start` through D3D11's setter; a range of more than the slots sets none
template <typename Impl, UINT Slots, typename D3D11, typename D3D10, typename Set>
void
SetToD3D11(UINT start, UINT count, D3D10 *const *in, Set set) {
  if (count > Slots)
    return;
  D3D11 *objects[Slots];
  for (UINT i = 0; i < count; i++)
    objects[i] = in ? GetD3D11Interface<Impl>(in[i]) : nullptr;
  set(start, count, objects);
}

#define MULLION_D3D10_SLOTS(P, Method, Impl, D3D11, Slots)                                                            \
  void STDMETHODCALLTYPE MTLD3D10Device::P##Set##Method(UINT start, UINT count, I##Impl *const *in) {                 \
    SetToD3D11<MTL##Impl, Slots, D3D11>(start, count, in, [this](UINT s, UINT n, D3D11 *const *objects) {              \
      d3d11_context_->P##Set##Method(s, n, objects);                                                                   \
    });                                                                                                                \
  }                                                                                                                    \
  void STDMETHODCALLTYPE MTLD3D10Device::P##Get##Method(UINT start, UINT count, I##Impl **out) {                      \
    GetFromD3D11<Slots, D3D11>(start, count, out, [this](UINT s, UINT n, D3D11 **objects) {                            \
      d3d11_context_->P##Get##Method(s, n, objects);                                                                   \
    });                                                                                                                \
  }
#define MULLION_D3D10_STAGE(P, Kind)                                                                                 \
  MULLION_D3D10_SLOTS(P, ConstantBuffers, D3D10Buffer, ID3D11Buffer, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT) \
  MULLION_D3D10_SLOTS(                                                                                                 \
      P, ShaderResources, D3D10ShaderResourceView, ID3D11ShaderResourceView,                                           \
      D3D10_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT                                                                     \
  )                                                                                                                    \
  MULLION_D3D10_SLOTS(P, Samplers, D3D10SamplerState, ID3D11SamplerState, D3D10_COMMONSHADER_SAMPLER_SLOT_COUNT)       \
  void STDMETHODCALLTYPE MTLD3D10Device::P##SetShader(ID3D10##Kind##Shader *shader) {                                \
    d3d11_context_->P##SetShader(GetD3D11Interface<MTLD3D10##Kind##Shader>(shader), nullptr, 0);                    \
  }                                                                                                                    \
  void STDMETHODCALLTYPE MTLD3D10Device::P##GetShader(ID3D10##Kind##Shader **out) {                                 \
    Com<ID3D11##Kind##Shader> shader;                                                                                \
    d3d11_context_->P##GetShader(&shader, nullptr, nullptr);                                                           \
    *out = nullptr;                                                                                                    \
    if (shader)                                                                                                        \
      shader->QueryInterface(IID_PPV_ARGS(out));                                                                       \
  }
MULLION_D3D10_STAGE(VS, Vertex)
MULLION_D3D10_STAGE(PS, Pixel)
MULLION_D3D10_STAGE(GS, Geometry)
#undef MULLION_D3D10_STAGE
#undef MULLION_D3D10_SLOTS

// answers a D3D11 creation with the object's D3D10 interface; with no `out`, D3D11 only validates
template <typename D3D11, typename D3D10, typename Create>
HRESULT
FromD3D11(D3D10 **out, Create create) {
  InitReturnPtr(out);
  Com<D3D11> object;
  HRESULT hr = create(out ? &object : nullptr);
  return hr != S_OK || !out ? hr : object->QueryInterface(IID_PPV_ARGS(out));
}

// a D3D10 resource's description is the first fields of D3D11's, whose misc flags have other values
template <typename D3D10Desc, typename D3D10, typename D3D11Desc, typename D3D11>
HRESULT
CreateResource(
    ID3D11Device *device, HRESULT (STDMETHODCALLTYPE ID3D11Device::*create)(const D3D11Desc *, const D3D11_SUBRESOURCE_DATA *, D3D11 **),
    const D3D10Desc *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, D3D10 **out
) {
  static_assert(offsetof(D3D10Desc, MiscFlags) == offsetof(D3D11Desc, MiscFlags) && sizeof(D3D10Desc) <= sizeof(D3D11Desc));
  return FromD3D11<D3D11>(out, [&](D3D11 **object) {
    D3D11Desc desc{};
    if (!pDesc)
      return E_INVALIDARG;
    memcpy(&desc, pDesc, sizeof(D3D10Desc));
    if (FAILED(ConvertD3D10ResourceFlags(pDesc->MiscFlags, desc.MiscFlags)))
      return E_INVALIDARG;
    return (device->*create)(&desc, reinterpret_cast<const D3D11_SUBRESOURCE_DATA *>(pInitialData), object);
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::QueryInterface(REFIID riid, void **ppvObject) {
  return d3d11_device_->QueryInterface(riid, ppvObject);
}

ULONG STDMETHODCALLTYPE
MTLD3D10Device::AddRef() {
  return d3d11_device_->AddRef();
}

ULONG STDMETHODCALLTYPE
MTLD3D10Device::Release() {
  return d3d11_device_->Release();
}

void STDMETHODCALLTYPE
MTLD3D10Device::DrawIndexed(UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation) {
  d3d11_context_->DrawIndexed(IndexCount, StartIndexLocation, BaseVertexLocation);
}

void STDMETHODCALLTYPE
MTLD3D10Device::Draw(UINT VertexCount, UINT StartVertexLocation) {
  d3d11_context_->Draw(VertexCount, StartVertexLocation);
}

void STDMETHODCALLTYPE
MTLD3D10Device::IASetInputLayout(ID3D10InputLayout *pInputLayout) {
  d3d11_context_->IASetInputLayout(GetD3D11Interface<MTLD3D10InputLayout>(pInputLayout));
}

void STDMETHODCALLTYPE
MTLD3D10Device::IASetVertexBuffers(
    UINT StartSlot, UINT NumBuffers, ID3D10Buffer *const *ppVertexBuffers, const UINT *pStrides, const UINT *pOffsets
) {
  ID3D11Buffer *d3d11_buffers[D3D10_1_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
  const UINT slots = GetFeatureLevel() >= D3D10_FEATURE_LEVEL_10_1 ? D3D10_1_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT
                                                                : D3D10_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  // as Wine: a range that starts past the slots is dropped, and one that runs past them keeps what fits
  if (StartSlot >= slots)
    return;
  NumBuffers = std::min(NumBuffers, slots - StartSlot);

  for (unsigned i = 0; i < NumBuffers; i++)
    d3d11_buffers[i] = ppVertexBuffers ? GetD3D11Interface<MTLD3D10Buffer>(ppVertexBuffers[i]) : nullptr;

  d3d11_context_->IASetVertexBuffers(StartSlot, NumBuffers, d3d11_buffers, pStrides, pOffsets);
}

void STDMETHODCALLTYPE
MTLD3D10Device::IASetIndexBuffer(ID3D10Buffer *pIndexBuffer, DXGI_FORMAT Format, UINT Offset) {
  d3d11_context_->IASetIndexBuffer(GetD3D11Interface<MTLD3D10Buffer>(pIndexBuffer), Format, Offset);
}

void STDMETHODCALLTYPE
MTLD3D10Device::DrawIndexedInstanced(
    UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation,
    UINT StartInstanceLocation
) {
  d3d11_context_->DrawIndexedInstanced(
      IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation
  );
}

void STDMETHODCALLTYPE
MTLD3D10Device::DrawInstanced(
    UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation
) {
  d3d11_context_->DrawInstanced(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE
MTLD3D10Device::IASetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY Topology) {
  d3d11_context_->IASetPrimitiveTopology(Topology);
}

void STDMETHODCALLTYPE
MTLD3D10Device::SetPredication(ID3D10Predicate *pPredicate, WINBOOL PredicateValue) {
  Com<ID3D11Query> d3d11_predicate;
  if (pPredicate) {
    pPredicate->QueryInterface(__uuidof(ID3D11Query), reinterpret_cast<void **>(&d3d11_predicate));
    d3d11_context_->SetPredication(reinterpret_cast<ID3D11Predicate *>(d3d11_predicate.ptr()), PredicateValue);
  } else {
    d3d11_context_->SetPredication(nullptr, PredicateValue);
  }
}

void STDMETHODCALLTYPE
MTLD3D10Device::OMSetRenderTargets(
    UINT NumViews, ID3D10RenderTargetView *const *ppRenderTargetViews, ID3D10DepthStencilView *pDepthStencilView
) {
  ID3D11RenderTargetView *d3d11_views[D3D10_SIMULTANEOUS_RENDER_TARGET_COUNT];

  // as Wine: more views than there are slots are cut to those
  NumViews = std::min<UINT>(NumViews, D3D10_SIMULTANEOUS_RENDER_TARGET_COUNT);

  for (unsigned i = 0; i < NumViews; i++)
    d3d11_views[i] =
        ppRenderTargetViews ? GetD3D11Interface<MTLD3D10RenderTargetView>(ppRenderTargetViews[i]) : nullptr;

  d3d11_context_->OMSetRenderTargets(
      NumViews, d3d11_views, GetD3D11Interface<MTLD3D10DepthStencilView>(pDepthStencilView)
  );
}

void STDMETHODCALLTYPE
MTLD3D10Device::OMSetBlendState(ID3D10BlendState *pBlendState, const FLOAT BlendFactor[4], UINT SampleMask) {
  d3d11_context_->OMSetBlendState(GetD3D11Interface<MTLD3D10BlendState>(pBlendState), BlendFactor, SampleMask);
}

void STDMETHODCALLTYPE
MTLD3D10Device::OMSetDepthStencilState(ID3D10DepthStencilState *pDepthStencilState, UINT StencilRef) {
  d3d11_context_->OMSetDepthStencilState(GetD3D11Interface<MTLD3D10DepthStencilState>(pDepthStencilState), StencilRef);
}

void STDMETHODCALLTYPE
MTLD3D10Device::SOSetTargets(UINT NumBuffers, ID3D10Buffer *const *ppSOTargets, const UINT *pOffsets) {

  ID3D11Buffer *d3d11_buffers[D3D10_SO_BUFFER_SLOT_COUNT];

  // as Wine: more buffers than there are slots are cut to those
  NumBuffers = std::min<UINT>(NumBuffers, D3D10_SO_BUFFER_SLOT_COUNT);

  for (unsigned i = 0; i < NumBuffers; i++)
    d3d11_buffers[i] = ppSOTargets ? GetD3D11Interface<MTLD3D10Buffer>(ppSOTargets[i]) : nullptr;

  d3d11_context_->SOSetTargets(NumBuffers, d3d11_buffers, pOffsets);
}

void STDMETHODCALLTYPE
MTLD3D10Device::DrawAuto() {
  d3d11_context_->DrawAuto();
}

void STDMETHODCALLTYPE
MTLD3D10Device::RSSetState(ID3D10RasterizerState *pRasterizerState) {
  d3d11_context_->RSSetState(GetD3D11Interface<MTLD3D10RasterizerState>(pRasterizerState));
}

void STDMETHODCALLTYPE
MTLD3D10Device::RSSetViewports(UINT NumViewports, const D3D10_VIEWPORT *pViewports) {
  D3D11_VIEWPORT vp[D3D10_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];

  if (NumViewports > D3D10_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
    return;

  for (unsigned i = 0; i < NumViewports; i++) {
    vp[i].TopLeftX = float(pViewports[i].TopLeftX);
    vp[i].TopLeftY = float(pViewports[i].TopLeftY);
    vp[i].Width = float(pViewports[i].Width);
    vp[i].Height = float(pViewports[i].Height);
    vp[i].MinDepth = pViewports[i].MinDepth;
    vp[i].MaxDepth = pViewports[i].MaxDepth;
  }

  d3d11_context_->RSSetViewports(NumViewports, vp);
}

void STDMETHODCALLTYPE
MTLD3D10Device::RSSetScissorRects(UINT NumRects, const D3D10_RECT *pRects) {
  d3d11_context_->RSSetScissorRects(NumRects, pRects);
}

// whether a copy may write the resource: before Direct3D 10.1 a depth stencil resource is no copy's destination
// (ID3D10Device::CopyResource), and Windows leaves one as it was on a device of feature level 10_0 (Wine's d3d10core
// test_format_compatibility)
static bool
CopiesInto(D3D10_FEATURE_LEVEL1 level, ID3D11Resource *pResource) {
  if (!pResource || level >= D3D10_FEATURE_LEVEL_10_1)
    return true;
  D3D11_RESOURCE_DIMENSION dimension;
  pResource->GetType(&dimension);
  UINT bind = 0;
  if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
    D3D11_TEXTURE1D_DESC desc;
    static_cast<ID3D11Texture1D *>(pResource)->GetDesc(&desc);
    bind = desc.BindFlags;
  } else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
    D3D11_TEXTURE2D_DESC desc;
    static_cast<ID3D11Texture2D *>(pResource)->GetDesc(&desc);
    bind = desc.BindFlags;
  }
  return !(bind & D3D11_BIND_DEPTH_STENCIL);
}

void STDMETHODCALLTYPE
MTLD3D10Device::CopySubresourceRegion(
    ID3D10Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, ID3D10Resource *pSrcResource,
    UINT SrcSubresource, const D3D10_BOX *pSrcBox
) {
  auto dst = GetD3D11Interface<MTLD3D10Buffer>(pDstResource);
  if (!CopiesInto(GetFeatureLevel(), dst))
    return;
  d3d11_context_->CopySubresourceRegion(
      dst, DstSubresource, DstX, DstY, DstZ, GetD3D11Interface<MTLD3D10Buffer>(pSrcResource), SrcSubresource,
      reinterpret_cast<const D3D11_BOX *>(pSrcBox)
  );
}

void STDMETHODCALLTYPE
MTLD3D10Device::CopyResource(ID3D10Resource *pDstResource, ID3D10Resource *pSrcResource) {
  auto dst = GetD3D11Interface<MTLD3D10Buffer>(pDstResource);
  if (!CopiesInto(GetFeatureLevel(), dst))
    return;
  d3d11_context_->CopyResource(dst, GetD3D11Interface<MTLD3D10Buffer>(pSrcResource));
}

void STDMETHODCALLTYPE
MTLD3D10Device::UpdateSubresource(
    ID3D10Resource *pDstResource, UINT DstSubresource, const D3D10_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch,
    UINT SrcDepthPitch
) {
  d3d11_context_->UpdateSubresource(
      GetD3D11Interface<MTLD3D10Buffer>(pDstResource), DstSubresource, reinterpret_cast<const D3D11_BOX *>(pDstBox),
      pSrcData, SrcRowPitch, SrcDepthPitch
  );
}

void STDMETHODCALLTYPE
MTLD3D10Device::ClearRenderTargetView(ID3D10RenderTargetView *pRenderTargetView, const FLOAT ColorRGBA[4]) {
  d3d11_context_->ClearRenderTargetView(GetD3D11Interface<MTLD3D10RenderTargetView>(pRenderTargetView), ColorRGBA);
}

void STDMETHODCALLTYPE
MTLD3D10Device::ClearDepthStencilView(
    ID3D10DepthStencilView *pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil
) {
  d3d11_context_->ClearDepthStencilView(
      GetD3D11Interface<MTLD3D10DepthStencilView>(pDepthStencilView), ClearFlags, Depth, Stencil
  );
}

void STDMETHODCALLTYPE
MTLD3D10Device::GenerateMips(ID3D10ShaderResourceView *pShaderResourceView) {
  d3d11_context_->GenerateMips(GetD3D11Interface<MTLD3D10ShaderResourceView>(pShaderResourceView));
}

void STDMETHODCALLTYPE
MTLD3D10Device::ResolveSubresource(
    ID3D10Resource *pDstResource, UINT DstSubresource, ID3D10Resource *pSrcResource, UINT SrcSubresource,
    DXGI_FORMAT Format
) {
  d3d11_context_->ResolveSubresource(
      GetD3D11Interface<MTLD3D10Texture2D>(pDstResource), DstSubresource,
      GetD3D11Interface<MTLD3D10Texture2D>(pSrcResource), SrcSubresource, Format
  );
}

void STDMETHODCALLTYPE
MTLD3D10Device::IAGetInputLayout(ID3D10InputLayout **ppInputLayout) {
  Com<ID3D11InputLayout> d3d11_ia;
  d3d11_context_->IAGetInputLayout(&d3d11_ia);

  if (d3d11_ia)
    d3d11_ia->QueryInterface(IID_PPV_ARGS(ppInputLayout));
  else
    *ppInputLayout = nullptr;
}

void STDMETHODCALLTYPE
MTLD3D10Device::IAGetVertexBuffers(
    UINT StartSlot, UINT NumBuffers, ID3D10Buffer **ppVertexBuffers, UINT *pStrides, UINT *pOffsets
) {
  // D3D11 answers its slots, and those past them are null with stride and offset 0, as D3D11 answers them
  constexpr UINT slots = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  const UINT there = StartSlot < slots ? std::min(NumBuffers, slots - StartSlot) : 0;
  ID3D11Buffer *d3d11_buffers[slots];
  d3d11_context_->IAGetVertexBuffers(StartSlot, there, ppVertexBuffers ? d3d11_buffers : nullptr, pStrides, pOffsets);
  for (UINT i = 0; i < NumBuffers; i++) {
    if (ppVertexBuffers) {
      ppVertexBuffers[i] = nullptr;
      if (i < there && d3d11_buffers[i]) {
        d3d11_buffers[i]->QueryInterface(IID_PPV_ARGS(&ppVertexBuffers[i]));
        d3d11_buffers[i]->Release();
      }
    }
    if (i >= there && pStrides)
      pStrides[i] = 0;
    if (i >= there && pOffsets)
      pOffsets[i] = 0;
  }
}

void STDMETHODCALLTYPE
MTLD3D10Device::IAGetIndexBuffer(ID3D10Buffer **pIndexBuffer, DXGI_FORMAT *Format, UINT *Offset) {
  Com<ID3D11Buffer> d3d11_buffer;
  d3d11_context_->IAGetIndexBuffer(pIndexBuffer ? &d3d11_buffer : nullptr, Format, Offset);

  if (pIndexBuffer) {
    if (d3d11_buffer)
      d3d11_buffer->QueryInterface(IID_PPV_ARGS(pIndexBuffer));
    else
      *pIndexBuffer = nullptr;
  }
}

void STDMETHODCALLTYPE
MTLD3D10Device::IAGetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY *pTopology) {
  D3D11_PRIMITIVE_TOPOLOGY d3d11_topo;
  d3d11_context_->IAGetPrimitiveTopology(&d3d11_topo);

  *pTopology = d3d11_topo < D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST ? D3D10_PRIMITIVE_TOPOLOGY(d3d11_topo)
                                                                             : D3D10_PRIMITIVE_TOPOLOGY_UNDEFINED;
}

void STDMETHODCALLTYPE
MTLD3D10Device::GetPredication(ID3D10Predicate **ppPredicate, WINBOOL *pPredicateValue) {
  Com<ID3D11Predicate> d3d11_predicate;
  d3d11_context_->GetPredication(ppPredicate ? &d3d11_predicate : nullptr, pPredicateValue);
  if (!ppPredicate)
    return;
  *ppPredicate = nullptr;
  if (d3d11_predicate)
    d3d11_predicate->QueryInterface(IID_PPV_ARGS(ppPredicate));
}

void STDMETHODCALLTYPE
MTLD3D10Device::OMGetRenderTargets(
    UINT NumViews, ID3D10RenderTargetView **ppRenderTargetViews, ID3D10DepthStencilView **ppDepthStencilView
) {
  // the views and the depth view in one call, which takes the context's lock once: a set between two would mix them
  Com<ID3D11DepthStencilView> d3d11_dsv;
  auto dsv = ppDepthStencilView ? &d3d11_dsv : nullptr;
  if (ppRenderTargetViews)
    GetFromD3D11<D3D10_SIMULTANEOUS_RENDER_TARGET_COUNT, ID3D11RenderTargetView>(
        0, NumViews, ppRenderTargetViews, [&](UINT, UINT count, ID3D11RenderTargetView **objects) {
          d3d11_context_->OMGetRenderTargets(count, objects, dsv);
        }
    );
  else if (dsv)
    d3d11_context_->OMGetRenderTargets(0, nullptr, dsv);

  if (ppDepthStencilView) {
    if (d3d11_dsv)
      d3d11_dsv->QueryInterface(IID_PPV_ARGS(ppDepthStencilView));
    else
      *ppDepthStencilView = nullptr;
  }
}

void STDMETHODCALLTYPE
MTLD3D10Device::OMGetBlendState(ID3D10BlendState **ppBlendState, FLOAT BlendFactor[4], UINT *pSampleMask) {
  Com<ID3D11BlendState> d3d11_state;
  d3d11_context_->OMGetBlendState(ppBlendState ? &d3d11_state : nullptr, BlendFactor, pSampleMask);

  if (ppBlendState != nullptr) {
    if (d3d11_state)
      d3d11_state->QueryInterface(IID_PPV_ARGS(ppBlendState));
    else
      *ppBlendState = nullptr;
  }
}

void STDMETHODCALLTYPE
MTLD3D10Device::OMGetDepthStencilState(ID3D10DepthStencilState **ppDepthStencilState, UINT *pStencilRef) {
  Com<ID3D11DepthStencilState> d3d11_state;
  d3d11_context_->OMGetDepthStencilState(ppDepthStencilState ? &d3d11_state : nullptr, pStencilRef);

  if (ppDepthStencilState != nullptr) {
    if (d3d11_state)
      d3d11_state->QueryInterface(IID_PPV_ARGS(ppDepthStencilState));
    else
      *ppDepthStencilState = nullptr;
  }
}

void STDMETHODCALLTYPE
MTLD3D10Device::SOGetTargets(UINT NumBuffers, ID3D10Buffer **ppSOTargets, UINT *pOffsets) {
  d3d11_context_->SOGetTargetsWithOffsets(
      NumBuffers, __uuidof(ID3D10Buffer), reinterpret_cast<void **>(ppSOTargets), pOffsets
  );
}

void STDMETHODCALLTYPE
MTLD3D10Device::RSGetState(ID3D10RasterizerState **ppRasterizerState) {
  Com<ID3D11RasterizerState> d3d11_state;
  d3d11_context_->RSGetState(&d3d11_state);

  if (d3d11_state)
    d3d11_state->QueryInterface(IID_PPV_ARGS(ppRasterizerState));
  else
    *ppRasterizerState = nullptr;
}

void STDMETHODCALLTYPE
MTLD3D10Device::RSGetViewports(UINT *NumViewports, D3D10_VIEWPORT *pViewports) {
  D3D11_VIEWPORT vp[D3D10_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
  const UINT requested = *NumViewports;
  UINT available = std::size(vp);
  d3d11_context_->RSGetViewports(&available, pViewports != nullptr ? vp : nullptr);
  *NumViewports = pViewports ? std::min(requested, available) : available;

  if (pViewports != nullptr) {
    for (unsigned i = 0; i < *NumViewports; i++) {
      pViewports[i].TopLeftX = int32_t(vp[i].TopLeftX);
      pViewports[i].TopLeftY = int32_t(vp[i].TopLeftY);
      pViewports[i].Width = uint32_t(vp[i].Width);
      pViewports[i].Height = uint32_t(vp[i].Height);
      pViewports[i].MinDepth = vp[i].MinDepth;
      pViewports[i].MaxDepth = vp[i].MaxDepth;
    }
    std::fill(pViewports + *NumViewports, pViewports + requested, D3D10_VIEWPORT{});
  }
}

void STDMETHODCALLTYPE
MTLD3D10Device::RSGetScissorRects(UINT *NumRects, D3D10_RECT *pRects) {
  const UINT requested = *NumRects;
  d3d11_context_->RSGetScissorRects(NumRects, pRects);
  if (pRects)
    *NumRects = std::min(requested, *NumRects);
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::GetDeviceRemovedReason() {
  return d3d11_device_->GetDeviceRemovedReason();
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::SetExceptionMode(UINT RaiseFlags) {
  return d3d11_device_->SetExceptionMode(RaiseFlags);
}

UINT STDMETHODCALLTYPE
MTLD3D10Device::GetExceptionMode() {
  return d3d11_device_->GetExceptionMode();
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) {
  return d3d11_device_->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) {
  return d3d11_device_->SetPrivateData(guid, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) {
  return d3d11_device_->SetPrivateDataInterface(guid, pData);
}

void STDMETHODCALLTYPE
MTLD3D10Device::ClearState() {
  d3d11_context_->ClearState();
}

void STDMETHODCALLTYPE
MTLD3D10Device::Flush() {
  d3d11_context_->Flush();
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateBuffer(
    const D3D10_BUFFER_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Buffer **ppBuffer
) {
  return CreateResource(d3d11_device_, &ID3D11Device::CreateBuffer, pDesc, pInitialData, ppBuffer);
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateTexture1D(
    const D3D10_TEXTURE1D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture1D **ppTexture1D
) {
  return CreateResource(d3d11_device_, &ID3D11Device::CreateTexture1D, pDesc, pInitialData, ppTexture1D);
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateTexture2D(
    const D3D10_TEXTURE2D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture2D **ppTexture2D
) {
  return CreateResource(d3d11_device_, &ID3D11Device::CreateTexture2D, pDesc, pInitialData, ppTexture2D);
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateTexture3D(
    const D3D10_TEXTURE3D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture3D **ppTexture3D
) {
  return CreateResource(d3d11_device_, &ID3D11Device::CreateTexture3D, pDesc, pInitialData, ppTexture3D);
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateShaderResourceView(
    ID3D10Resource *pResource, const D3D10_SHADER_RESOURCE_VIEW_DESC *pDesc, ID3D10ShaderResourceView **ppSRView
) {
  // a D3D10 resource's object is laid out as the D3D11 one it holds (MTLD3D10Texture1/2/3D, MTLD3D10Buffer)
  return FromD3D11<ID3D11ShaderResourceView>(ppSRView, [&](ID3D11ShaderResourceView **view) {
    return pResource ? d3d11_device_->CreateShaderResourceView(
                           GetD3D11Interface<MTLD3D10Buffer>(pResource), reinterpret_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC *>(pDesc), view
                       )
                     : E_INVALIDARG;
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateRenderTargetView(
    ID3D10Resource *pResource, const D3D10_RENDER_TARGET_VIEW_DESC *pDesc, ID3D10RenderTargetView **ppRTView
) {
  // a D3D10 resource's object is laid out as the D3D11 one it holds (MTLD3D10Texture1/2/3D, MTLD3D10Buffer)
  return FromD3D11<ID3D11RenderTargetView>(ppRTView, [&](ID3D11RenderTargetView **view) {
    return pResource ? d3d11_device_->CreateRenderTargetView(
                           GetD3D11Interface<MTLD3D10Buffer>(pResource), reinterpret_cast<const D3D11_RENDER_TARGET_VIEW_DESC *>(pDesc), view
                       )
                     : E_INVALIDARG;
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateDepthStencilView(
    ID3D10Resource *pResource, const D3D10_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D10DepthStencilView **ppDepthStencilView
) {
  // D3D11's description has flags before the same union of dimensions
  static_assert(sizeof(D3D10_DEPTH_STENCIL_VIEW_DESC) - offsetof(D3D10_DEPTH_STENCIL_VIEW_DESC, Texture1D) ==
                sizeof(D3D11_DEPTH_STENCIL_VIEW_DESC) - offsetof(D3D11_DEPTH_STENCIL_VIEW_DESC, Texture1D));
  D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
  if (pDesc) {
    desc.Format = pDesc->Format;
    desc.ViewDimension = D3D11_DSV_DIMENSION(pDesc->ViewDimension);
    memcpy(&desc.Texture1D, &pDesc->Texture1D, sizeof(desc) - offsetof(D3D11_DEPTH_STENCIL_VIEW_DESC, Texture1D));
  }
  return FromD3D11<ID3D11DepthStencilView>(ppDepthStencilView, [&](ID3D11DepthStencilView **view) {
    return pResource ? d3d11_device_->CreateDepthStencilView(
                           GetD3D11Interface<MTLD3D10Buffer>(pResource), pDesc ? &desc : nullptr, view
                       )
                     : E_INVALIDARG;
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateInputLayout(
    const D3D10_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements, const void *pShaderBytecodeWithInputSignature,
    SIZE_T BytecodeLength, ID3D10InputLayout **ppInputLayout
) {
  static_assert(sizeof(D3D10_INPUT_ELEMENT_DESC) == sizeof(D3D11_INPUT_ELEMENT_DESC));
  return FromD3D11<ID3D11InputLayout>(ppInputLayout, [&](ID3D11InputLayout **layout) {
    return d3d11_device_->CreateInputLayout(
        reinterpret_cast<const D3D11_INPUT_ELEMENT_DESC *>(pInputElementDescs), NumElements,
        pShaderBytecodeWithInputSignature, BytecodeLength, layout
    );
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateVertexShader(
    const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10VertexShader **ppVertexShader
) {
  return FromD3D11<ID3D11VertexShader>(ppVertexShader, [&](ID3D11VertexShader **shader) {
    return d3d11_device_->CreateVertexShader(pShaderBytecode, BytecodeLength, nullptr, shader);
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateGeometryShader(
    const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10GeometryShader **ppGeometryShader
) {
  return FromD3D11<ID3D11GeometryShader>(ppGeometryShader, [&](ID3D11GeometryShader **shader) {
    return d3d11_device_->CreateGeometryShader(pShaderBytecode, BytecodeLength, nullptr, shader);
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateGeometryShaderWithStreamOutput(
    const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D10_SO_DECLARATION_ENTRY *pSODeclaration,
    UINT NumEntries, UINT OutputStreamStride, ID3D10GeometryShader **ppGeometryShader
) {
  InitReturnPtr(ppGeometryShader);
  if (NumEntries && !pSODeclaration)
    return E_INVALIDARG;
  // a declaration whose entries are all on slot 0, the one case that takes the stride: "only used when the output slot
  // is 0 for all entries", and Windows refuses one otherwise (Wine's test_stream_output)
  bool one_slot = NumEntries && std::all_of(pSODeclaration, pSODeclaration + NumEntries, [](auto &entry) {
                    return entry.OutputSlot == 0;
                  });
  if (!one_slot && OutputStreamStride)
    return E_INVALIDARG;

  std::vector<D3D11_SO_DECLARATION_ENTRY> entries;
  for (auto &e : std::span(pSODeclaration, NumEntries))
    entries.push_back({0, e.SemanticName, e.SemanticIndex, e.StartComponent, e.ComponentCount, e.OutputSlot});

  return FromD3D11<ID3D11GeometryShader>(ppGeometryShader, [&](ID3D11GeometryShader **shader) {
    return d3d11_device_->CreateGeometryShaderWithStreamOutput(
        // Direct3D 10 has one stream, which is rasterized while a pixel shader or the depth test takes it
        // ("Stream-Output Stage"). the stride is "only used when the output slot is 0 for all entries"; each of several
        // slots has its one element's
        pShaderBytecode, BytecodeLength, entries.data(), entries.size(), &OutputStreamStride, one_slot, 0, nullptr,
        shader
    );
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreatePixelShader(
    const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10PixelShader **ppPixelShader
) {
  return FromD3D11<ID3D11PixelShader>(ppPixelShader, [&](ID3D11PixelShader **shader) {
    return d3d11_device_->CreatePixelShader(pShaderBytecode, BytecodeLength, nullptr, shader);
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateBlendState(const D3D10_BLEND_DESC *pBlendStateDesc, ID3D10BlendState **ppBlendState) {
  if (!pBlendStateDesc) {
    InitReturnPtr(ppBlendState);
    return E_INVALIDARG;
  }
  D3D11_BLEND_DESC d3d11_desc;
  d3d11_desc.AlphaToCoverageEnable = pBlendStateDesc->AlphaToCoverageEnable;
  d3d11_desc.IndependentBlendEnable = FALSE;

  for (unsigned i = 0; i < 8; i++) {
    d3d11_desc.IndependentBlendEnable |=
        bool(pBlendStateDesc->BlendEnable[i]) != bool(pBlendStateDesc->BlendEnable[0]) ||
        pBlendStateDesc->RenderTargetWriteMask[i] != pBlendStateDesc->RenderTargetWriteMask[0];
    d3d11_desc.RenderTarget[i].BlendEnable = pBlendStateDesc->BlendEnable[i];
    d3d11_desc.RenderTarget[i].SrcBlend = D3D11_BLEND(pBlendStateDesc->SrcBlend);
    d3d11_desc.RenderTarget[i].DestBlend = D3D11_BLEND(pBlendStateDesc->DestBlend);
    d3d11_desc.RenderTarget[i].BlendOp = D3D11_BLEND_OP(pBlendStateDesc->BlendOp);
    d3d11_desc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND(pBlendStateDesc->SrcBlendAlpha);
    d3d11_desc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND(pBlendStateDesc->DestBlendAlpha);
    d3d11_desc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP(pBlendStateDesc->BlendOpAlpha);
    d3d11_desc.RenderTarget[i].RenderTargetWriteMask = pBlendStateDesc->RenderTargetWriteMask[i];
  }
  return FromD3D11<ID3D11BlendState>(ppBlendState, [&](ID3D11BlendState **state) {
    return d3d11_device_->CreateBlendState(&d3d11_desc, state);
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateDepthStencilState(
    const D3D10_DEPTH_STENCIL_DESC *pDepthStencilDesc, ID3D10DepthStencilState **ppDepthStencilState
) {
  return FromD3D11<ID3D11DepthStencilState>(ppDepthStencilState, [&](ID3D11DepthStencilState **state) {
    return d3d11_device_->CreateDepthStencilState(reinterpret_cast<const D3D11_DEPTH_STENCIL_DESC *>(pDepthStencilDesc), state);
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateRasterizerState(
    const D3D10_RASTERIZER_DESC *pRasterizerDesc, ID3D10RasterizerState **ppRasterizerState
) {
  HRESULT hr = FromD3D11<ID3D11RasterizerState>(ppRasterizerState, [&](ID3D11RasterizerState **state) {
    return d3d11_device_->CreateRasterizerState(reinterpret_cast<const D3D11_RASTERIZER_DESC *>(pRasterizerDesc), state);
  });
  return hr == D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS ? D3D10_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS : hr;
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateSamplerState(const D3D10_SAMPLER_DESC *pSamplerDesc, ID3D10SamplerState **ppSamplerState) {
  static_assert(sizeof(D3D10_SAMPLER_DESC) == sizeof(D3D11_SAMPLER_DESC));
  return FromD3D11<ID3D11SamplerState>(ppSamplerState, [&](ID3D11SamplerState **state) {
    return pSamplerDesc ? d3d11_device_->CreateSamplerState(reinterpret_cast<const D3D11_SAMPLER_DESC *>(pSamplerDesc), state)
                        : E_INVALIDARG;
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateQuery(const D3D10_QUERY_DESC *pQueryDesc, ID3D10Query **ppQuery) {
  static_assert(sizeof(D3D10_QUERY_DESC) == sizeof(D3D11_QUERY_DESC));
  return FromD3D11<ID3D11Query>(ppQuery, [&](ID3D11Query **query) {
    return pQueryDesc && UINT(pQueryDesc->Query) <= D3D10_QUERY_SO_OVERFLOW_PREDICATE
               ? d3d11_device_->CreateQuery(reinterpret_cast<const D3D11_QUERY_DESC *>(pQueryDesc), query)
               : E_INVALIDARG;
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreatePredicate(const D3D10_QUERY_DESC *pPredicateDesc, ID3D10Predicate **ppPredicate) {
  return FromD3D11<ID3D11Predicate>(ppPredicate, [&](ID3D11Predicate **predicate) {
    return pPredicateDesc
               ? d3d11_device_->CreatePredicate(reinterpret_cast<const D3D11_QUERY_DESC *>(pPredicateDesc), predicate)
               : E_INVALIDARG;
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateCounter(const D3D10_COUNTER_DESC *pCounterDesc, ID3D10Counter **ppCounter) {
  InitReturnPtr(ppCounter);
  // the device has no counters of its own, and does not support the well-known ones (ID3D10Device::CreateCounter:
  // E_INVALIDARG for an out-of-range counter, DXGI_ERROR_UNSUPPORTED for a well-known one the device lacks)
  if (!pCounterDesc || UINT(pCounterDesc->Counter) > D3D10_COUNTER_TEXTURE_CACHE_HIT_RATE)
    return E_INVALIDARG;
  return DXGI_ERROR_UNSUPPORTED;
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) {
  // of Direct3D 11's answer, what Direct3D 10 has names for: D3D10_FORMAT_SUPPORT's bits up to its last
  HRESULT hr = d3d11_device_->CheckFormatSupport(Format, pFormatSupport);
  if (pFormatSupport)
    *pFormatSupport &= D3D10_FORMAT_SUPPORT_BACK_BUFFER_CAST * 2 - 1;
  return hr;
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CheckMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels) {
  return d3d11_device_->CheckMultisampleQualityLevels(Format, SampleCount, pNumQualityLevels);
}

void STDMETHODCALLTYPE
MTLD3D10Device::CheckCounterInfo(D3D10_COUNTER_INFO *pCounterInfo) {
  if (!pCounterInfo)
    return;
  // none (D3D10_COUNTER_INFO: "if the device doesn't support any device-dependent counters, this value is 0")
  pCounterInfo->LastDeviceDependentCounter = D3D10_COUNTER(0);
  pCounterInfo->NumSimultaneousCounters = 0;
  pCounterInfo->NumDetectableParallelUnits = 0;
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CheckCounter(
    const D3D10_COUNTER_DESC *pDesc, D3D10_COUNTER_TYPE *pType, UINT *pActiveCounters, char *name, UINT *pNameLength,
    char *units, UINT *pUnitsLength, char *description, UINT *pDescriptionLength
) {
  if (!pDesc || UINT(pDesc->Counter) > D3D10_COUNTER_TEXTURE_CACHE_HIT_RATE)
    return E_INVALIDARG;
  return DXGI_ERROR_UNSUPPORTED;
}

UINT STDMETHODCALLTYPE
MTLD3D10Device::GetCreationFlags() {
  return d3d11_device_->GetCreationFlags();
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface, void **ppResource) {
  return d3d11_device_->OpenSharedResource(hResource, ReturnedInterface, ppResource);
}

void STDMETHODCALLTYPE
MTLD3D10Device::SetTextFilterSize(UINT Width, UINT Height) {}

void STDMETHODCALLTYPE
MTLD3D10Device::GetTextFilterSize(UINT *pWidth, UINT *pHeight) {
  if (pWidth)
    *pWidth = 0;

  if (pHeight)
    *pHeight = 0;
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateShaderResourceView1(
    ID3D10Resource *pResource, const D3D10_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D10ShaderResourceView1 **ppSRView
) {
  // a D3D10 resource's object is laid out as the D3D11 one it holds (MTLD3D10Texture1/2/3D, MTLD3D10Buffer)
  return FromD3D11<ID3D11ShaderResourceView>(ppSRView, [&](ID3D11ShaderResourceView **view) {
    return pResource ? d3d11_device_->CreateShaderResourceView(
                           GetD3D11Interface<MTLD3D10Buffer>(pResource), reinterpret_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC *>(pDesc), view
                       )
                     : E_INVALIDARG;
  });
}

HRESULT STDMETHODCALLTYPE
MTLD3D10Device::CreateBlendState1(const D3D10_BLEND_DESC1 *pBlendStateDesc, ID3D10BlendState1 **ppBlendState) {
  return FromD3D11<ID3D11BlendState>(ppBlendState, [&](ID3D11BlendState **state) {
    return d3d11_device_->CreateBlendState(reinterpret_cast<const D3D11_BLEND_DESC *>(pBlendStateDesc), state);
  });
}

D3D10_FEATURE_LEVEL1 STDMETHODCALLTYPE
MTLD3D10Device::GetFeatureLevel() {
  return D3D10_FEATURE_LEVEL1(d3d11_device_->GetFeatureLevel());
}

} // namespace mullion