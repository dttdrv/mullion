#include "d3d9_state.hpp"

namespace mullion::d3d9 {

namespace {

// D3D9's comparisons are D3D11's, value for value
D3D11_COMPARISON_FUNC comparison_of(DWORD func) {
  return static_cast<D3D11_COMPARISON_FUNC>(func);
}

// D3D9's point fill draws a primitive's vertices as single pixels, and D3D11 has no fill mode for it: the rasterizer
// stays solid and the draw path issues the vertices as a point list, one pixel each, the size MaxPointSize reports
// (d3d9_device_draw.cpp)
D3D11_FILL_MODE fill_of(DWORD fill) {
  return fill == D3DFILL_WIREFRAME ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
}

// D3D9's front face is the counter-clockwise one on the screen, which is D3D11's FrontCounterClockwise; a cull mode
// that names a winding is the face D3D11 culls with that turned on
D3D11_CULL_MODE cull_of(DWORD cull) {
  switch (cull) {
  case D3DCULL_NONE:
    return D3D11_CULL_NONE;
  case D3DCULL_CCW:
    return D3D11_CULL_FRONT;
  default:
    return D3D11_CULL_BACK;
  }
}

D3D11_BLEND blend_of(DWORD blend) {
  switch (blend) {
  case D3DBLEND_ZERO:
    return D3D11_BLEND_ZERO;
  case D3DBLEND_ONE:
    return D3D11_BLEND_ONE;
  case D3DBLEND_SRCCOLOR:
    return D3D11_BLEND_SRC_COLOR;
  case D3DBLEND_INVSRCCOLOR:
    return D3D11_BLEND_INV_SRC_COLOR;
  case D3DBLEND_SRCALPHA:
    return D3D11_BLEND_SRC_ALPHA;
  case D3DBLEND_INVSRCALPHA:
    return D3D11_BLEND_INV_SRC_ALPHA;
  case D3DBLEND_DESTALPHA:
    return D3D11_BLEND_DEST_ALPHA;
  case D3DBLEND_INVDESTALPHA:
    return D3D11_BLEND_INV_DEST_ALPHA;
  case D3DBLEND_DESTCOLOR:
    return D3D11_BLEND_DEST_COLOR;
  case D3DBLEND_INVDESTCOLOR:
    return D3D11_BLEND_INV_DEST_COLOR;
  case D3DBLEND_SRCALPHASAT:
    return D3D11_BLEND_SRC_ALPHA_SAT;
  case D3DBLEND_BLENDFACTOR:
    return D3D11_BLEND_BLEND_FACTOR;
  default:
    return D3D11_BLEND_INV_BLEND_FACTOR;
  }
}

D3D11_BLEND_OP blend_op_of(DWORD op) {
  switch (op) {
  case D3DBLENDOP_SUBTRACT:
    return D3D11_BLEND_OP_SUBTRACT;
  case D3DBLENDOP_MIN:
    return D3D11_BLEND_OP_MIN;
  case D3DBLENDOP_MAX:
    return D3D11_BLEND_OP_MAX;
  case D3DBLENDOP_REVSUBTRACT:
    return D3D11_BLEND_OP_REV_SUBTRACT;
  default:
    return D3D11_BLEND_OP_ADD;
  }
}

// the blend factors a single source and destination can be: BOTHSRCALPHA and BOTHINVSRCALPHA need a second source,
// which this milestone's pixel shader does not write, and the blend factor is a state (D3DRS_BLENDFACTOR) this build
// cannot set, so a draw is not blended with a factor nobody named
bool usable_blend(DWORD blend) {
  return blend >= D3DBLEND_ZERO && blend <= D3DBLEND_SRCALPHASAT;
}

D3D11_BLEND alpha_factor(D3D11_BLEND factor) {
  switch (factor) {
  case D3D11_BLEND_SRC_COLOR: return D3D11_BLEND_SRC_ALPHA;
  case D3D11_BLEND_INV_SRC_COLOR: return D3D11_BLEND_INV_SRC_ALPHA;
  case D3D11_BLEND_DEST_COLOR: return D3D11_BLEND_DEST_ALPHA;
  case D3D11_BLEND_INV_DEST_COLOR: return D3D11_BLEND_INV_DEST_ALPHA;
  case D3D11_BLEND_SRC_ALPHA_SAT: return D3D11_BLEND_ONE;
  default: return factor;
  }
}

} // namespace

bool
RenderState::usable_value(D3DRENDERSTATETYPE state, DWORD value) {
  switch (state) {
  case D3DRS_ZENABLE:
    // D3DZB_TRUE, D3DZB_FALSE and D3DZB_USEW are all values D3D9 accepts, even though this device has no w-buffer
    return value == D3DZB_FALSE || value == D3DZB_TRUE || value == D3DZB_USEW;
  case D3DRS_ZWRITEENABLE:
  case D3DRS_ALPHABLENDENABLE:
  case D3DRS_ALPHATESTENABLE:
  case D3DRS_SCISSORTESTENABLE:
  case D3DRS_LIGHTING:
  case D3DRS_SPECULARENABLE:
  case D3DRS_LOCALVIEWER:
  case D3DRS_NORMALIZENORMALS:
  case D3DRS_COLORVERTEX:
  case D3DRS_STENCILENABLE:
  case D3DRS_FOGENABLE:
  case D3DRS_RANGEFOGENABLE:
  case D3DRS_INDEXEDVERTEXBLENDENABLE:
    return value == TRUE || value == FALSE;
  case D3DRS_AMBIENT:
    return true; // every DWORD is a colour, alpha and all
  case D3DRS_CLIPPLANEENABLE:
    // a bit for each of the six planes (D3DCLIPPLANE0..5); the bits past them name planes no device has, which D3D9
    // keeps and ignores
    return true;
  case D3DRS_DIFFUSEMATERIALSOURCE:
  case D3DRS_AMBIENTMATERIALSOURCE:
    // D3DMCS_MATERIAL, D3DMCS_COLOR1 and D3DMCS_COLOR2 are the three sources D3D9 defines; a draw that uses COLOR2
    // without a second vertex colour keeps the state, and the lit path falls back to the material colour
    return value <= D3DMCS_COLOR2;
  case D3DRS_ZFUNC:
  case D3DRS_ALPHAFUNC:
  case D3DRS_STENCILFUNC:
    return value >= D3DCMP_NEVER && value <= D3DCMP_ALWAYS;
  case D3DRS_STENCILFAIL:
  case D3DRS_STENCILZFAIL:
  case D3DRS_STENCILPASS:
    return value >= D3DSTENCILOP_KEEP && value <= D3DSTENCILOP_DECR;
  case D3DRS_STENCILREF:
  case D3DRS_STENCILMASK:
  case D3DRS_STENCILWRITEMASK:
    return true;
  case D3DRS_ALPHAREF:
    // D3D9's reference is an 8-bit alpha in a DWORD, and a value past it is the low eight bits D3D9 compares
    return true;
  case D3DRS_CULLMODE:
    return value >= D3DCULL_NONE && value <= D3DCULL_CCW;
  case D3DRS_FILLMODE:
    return value == D3DFILL_WIREFRAME || value == D3DFILL_SOLID || value == D3DFILL_POINT;
  case D3DRS_SHADEMODE:
    // FLAT, GOURAUD and PHONG are D3D9's three shade modes. PHONG is stored even where the fixed-function path has no
    // per-triangle normals to use, so GetRenderState and state blocks still round-trip the value.
    return value <= D3DSHADE_PHONG;
  case D3DRS_SRCBLEND:
  case D3DRS_DESTBLEND:
    return usable_blend(value);
  case D3DRS_BLENDOP:
    return value >= D3DBLENDOP_ADD && value <= D3DBLENDOP_REVSUBTRACT;
  case D3DRS_COLORWRITEENABLE:
  case D3DRS_COLORWRITEENABLE1:
  case D3DRS_COLORWRITEENABLE2:
  case D3DRS_COLORWRITEENABLE3:
    return value <= 0xF;
  case D3DRS_TEXTUREFACTOR:
  case D3DRS_FOGCOLOR:
  case D3DRS_FOGSTART:
  case D3DRS_FOGEND:
  case D3DRS_FOGDENSITY:
    return true; // every DWORD is a colour, alpha and all
  case D3DRS_FOGTABLEMODE:
  case D3DRS_FOGVERTEXMODE:
    return value == D3DFOG_NONE || value == D3DFOG_LINEAR || value == D3DFOG_EXP || value == D3DFOG_EXP2;
  case D3DRS_VERTEXBLEND:
    // the non-indexed counts, tweening, and no blending (Microsoft Learn, D3DVERTEXBLENDFLAGS). indexed blending is a
    // separate state, and a count past the four matrices this device blends with is not one of these
    return value == D3DVBF_DISABLE || value == D3DVBF_1WEIGHTS || value == D3DVBF_2WEIGHTS || value == D3DVBF_3WEIGHTS ||
           value == D3DVBF_TWEENING || value == D3DVBF_0WEIGHTS;
  case D3DRS_TWEENFACTOR:
    return true;
  default:
    return true;
  }
}

HRESULT
RenderState::set(D3DRENDERSTATETYPE state, DWORD value) {
  if (size_t(state) >= slots.size() || !slots[state] || !usable_value(state, value))
    return D3DERR_INVALIDCALL;
  auto &previous = values_[slots[state]];
  if (previous == value)
    return S_OK;
  previous = value;

  switch (state) {
  case D3DRS_CULLMODE:
  case D3DRS_FILLMODE:
    rasterizer_.Reset();
    invalidate(Binding::Rasterizer);
    break;
  case D3DRS_ZENABLE:
  case D3DRS_ZWRITEENABLE:
  case D3DRS_ZFUNC:
  case D3DRS_STENCILENABLE:
  case D3DRS_STENCILFAIL:
  case D3DRS_STENCILZFAIL:
  case D3DRS_STENCILPASS:
  case D3DRS_STENCILFUNC:
  case D3DRS_STENCILMASK:
  case D3DRS_STENCILWRITEMASK:
    depth_stencil_.Reset();
    [[fallthrough]];
  case D3DRS_STENCILREF:
    invalidate(Binding::DepthStencil);
    break;
  case D3DRS_ALPHABLENDENABLE:
  case D3DRS_SRCBLEND:
  case D3DRS_DESTBLEND:
  case D3DRS_BLENDOP:
  case D3DRS_COLORWRITEENABLE:
  case D3DRS_COLORWRITEENABLE1:
  case D3DRS_COLORWRITEENABLE2:
  case D3DRS_COLORWRITEENABLE3:
    blend_.Reset();
    [[fallthrough]];
  case D3DRS_MULTISAMPLEMASK:
    invalidate(Binding::Blend);
    break;
  case D3DRS_SCISSORTESTENABLE:
    invalidate(Binding::Viewport);
    break;
  default:
    break;
  }
  return S_OK;
}

HRESULT
RenderState::get(D3DRENDERSTATETYPE state, DWORD *out) const {
  if (!out || size_t(state) >= slots.size() || !slots[state])
    return D3DERR_INVALIDCALL;
  *out = value(state);
  return S_OK;
}

HRESULT
RenderState::apply(ID3D11Device *device, ID3D11DeviceContext *context) {
  if (!rasterizer_) {
    // D3D9's viewport is a clip rectangle as well as a place: D3D11's scissor is the only thing that clips a draw to
    // one, so it is on for every frame
    D3D11_RASTERIZER_DESC desc{};
    desc.FillMode = fill_of(value(D3DRS_FILLMODE));
    desc.CullMode = cull_of(value(D3DRS_CULLMODE));
    desc.FrontCounterClockwise = TRUE;
    desc.DepthBias = 0;
    desc.DepthBiasClamp = 0.0f;
    desc.SlopeScaledDepthBias = 0.0f;
    desc.DepthClipEnable = depth_clip_;
    desc.ScissorEnable = TRUE;
    desc.MultisampleEnable = FALSE;
    desc.AntialiasedLineEnable = FALSE;
    if (FAILED(device->CreateRasterizerState(&desc, &rasterizer_)))
      return D3DERR_INVALIDCALL;
  }
  if (!depth_stencil_) {
    D3D11_DEPTH_STENCIL_DESC desc{};
    desc.DepthEnable = value(D3DRS_ZENABLE) != FALSE;
    // a depth test that is off writes nothing either, as D3D9's does
    desc.DepthWriteMask = (value(D3DRS_ZENABLE) && value(D3DRS_ZWRITEENABLE)) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    desc.DepthFunc = comparison_of(value(D3DRS_ZFUNC));
    desc.StencilEnable = value(D3DRS_STENCILENABLE) != FALSE;
    desc.StencilReadMask = (UINT8)value(D3DRS_STENCILMASK);
    desc.StencilWriteMask = (UINT8)value(D3DRS_STENCILWRITEMASK);
    desc.FrontFace.StencilFailOp = static_cast<D3D11_STENCIL_OP>(value(D3DRS_STENCILFAIL));
    desc.FrontFace.StencilDepthFailOp = static_cast<D3D11_STENCIL_OP>(value(D3DRS_STENCILZFAIL));
    desc.FrontFace.StencilPassOp = static_cast<D3D11_STENCIL_OP>(value(D3DRS_STENCILPASS));
    desc.FrontFace.StencilFunc = comparison_of(value(D3DRS_STENCILFUNC));
    desc.BackFace = desc.FrontFace;
    if (FAILED(device->CreateDepthStencilState(&desc, &depth_stencil_)))
      return D3DERR_INVALIDCALL;
  }
  if (!blend_) {
    D3D11_BLEND_DESC desc{};
    desc.AlphaToCoverageEnable = FALSE;
    // D3D9's blend equation is one for every target, but its write mask is per target
    desc.IndependentBlendEnable = TRUE;
    D3D11_RENDER_TARGET_BLEND_DESC target{};
    target.BlendEnable = value(D3DRS_ALPHABLENDENABLE) != FALSE;
    target.SrcBlend = blend_of(value(D3DRS_SRCBLEND));
    target.DestBlend = blend_of(value(D3DRS_DESTBLEND));
    target.BlendOp = blend_op_of(value(D3DRS_BLENDOP));
    target.SrcBlendAlpha = alpha_factor(target.SrcBlend);
    target.DestBlendAlpha = alpha_factor(target.DestBlend);
    target.BlendOpAlpha = target.BlendOp;
    constexpr D3DRENDERSTATETYPE masks[] = {D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1,
                                          D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3};
    for (size_t i = 0; i < std::size(desc.RenderTarget); ++i) {
      desc.RenderTarget[i] = target;
      desc.RenderTarget[i].RenderTargetWriteMask = i < std::size(masks) ? UINT8(value(masks[i])) : 0;
    }
    if (FAILED(device->CreateBlendState(&desc, &blend_)))
      return D3DERR_INVALIDCALL;
  }

  if (changed(Binding::Rasterizer))
    context->RSSetState(rasterizer_.Get());
  if (changed(Binding::DepthStencil))
    context->OMSetDepthStencilState(depth_stencil_.Get(), stencil_ref());
  if (changed(Binding::Blend))
    context->OMSetBlendState(blend_.Get(), nullptr, value(D3DRS_MULTISAMPLEMASK));
  dirty_.reset();
  return S_OK;
}

} // namespace mullion::d3d9
