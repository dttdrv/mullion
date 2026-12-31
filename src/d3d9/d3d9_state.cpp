#include "d3d9_state.hpp"
#include <algorithm>
#include <cmath>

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
  case D3DBLEND_INVBLENDFACTOR:
    return D3D11_BLEND_INV_BLEND_FACTOR;
  case D3DBLEND_BOTHSRCALPHA:
    return D3D11_BLEND_SRC_ALPHA;
  case D3DBLEND_BOTHINVSRCALPHA:
    return D3D11_BLEND_INV_SRC_ALPHA;
  default:
    return D3D11_BLEND_ONE;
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

// every D3D9 blend factor: BOTHSRCALPHA and BOTHINVSRCALPHA name the destination's factor too (blend_pair_of), and
// BLENDFACTOR/INVBLENDFACTOR read D3DRS_BLENDFACTOR
bool usable_blend(DWORD blend) {
  return blend >= D3DBLEND_ZERO && blend <= D3DBLEND_INVBLENDFACTOR;
}

// D3DBLEND_BOTHSRCALPHA and BOTHINVSRCALPHA, set as the source factor, name the destination's too (Microsoft Learn,
// D3DBLEND; DXVK d3d9_device.cpp BindBlendState)
void blend_pair_of(DWORD src, DWORD dst, D3D11_BLEND &src_out, D3D11_BLEND &dst_out) {
  if (src == D3DBLEND_BOTHSRCALPHA) {
    src_out = D3D11_BLEND_SRC_ALPHA;
    dst_out = D3D11_BLEND_INV_SRC_ALPHA;
  } else if (src == D3DBLEND_BOTHINVSRCALPHA) {
    src_out = D3D11_BLEND_INV_SRC_ALPHA;
    dst_out = D3D11_BLEND_SRC_ALPHA;
  } else {
    src_out = blend_of(src);
    dst_out = blend_of(dst);
  }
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
  case D3DRS_CCW_STENCILFAIL:
  case D3DRS_CCW_STENCILZFAIL:
  case D3DRS_CCW_STENCILPASS:
    return value >= D3DSTENCILOP_KEEP && value <= D3DSTENCILOP_DECR;
  case D3DRS_CCW_STENCILFUNC:
    return value >= D3DCMP_NEVER && value <= D3DCMP_ALWAYS;
  case D3DRS_SRCBLENDALPHA:
  case D3DRS_DESTBLENDALPHA:
    return usable_blend(value);
  case D3DRS_BLENDOPALPHA:
    // 0 is stored too (Wine stateblock.c's render state blocks), and blends as D3DBLENDOP_ADD
    return value <= D3DBLENDOP_MAX;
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
    return value >= D3DBLENDOP_ADD && value <= D3DBLENDOP_MAX;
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
  case D3DRS_DEPTHBIAS:
  case D3DRS_SLOPESCALEDEPTHBIAS:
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
  case D3DRS_TWOSIDEDSTENCILMODE:
  case D3DRS_CCW_STENCILFAIL:
  case D3DRS_CCW_STENCILZFAIL:
  case D3DRS_CCW_STENCILPASS:
  case D3DRS_CCW_STENCILFUNC:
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
  case D3DRS_SEPARATEALPHABLENDENABLE:
  case D3DRS_SRCBLENDALPHA:
  case D3DRS_DESTBLENDALPHA:
  case D3DRS_BLENDOPALPHA:
  case D3DRS_ADAPTIVETESS_Y:
  case D3DRS_MULTISAMPLEMASK:
  case D3DRS_BLENDFACTOR:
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
  if (changed(Binding::Rasterizer)) {
    auto &object = rasterizers_[{
        value(D3DRS_FILLMODE), value(D3DRS_CULLMODE), value(D3DRS_DEPTHBIAS), value(D3DRS_SLOPESCALEDEPTHBIAS),
        std::bit_cast<DWORD>(depth_bias_scale_), depth_clip_
    }];
    if (!object) {
      // D3D9's viewport is a clip rectangle as well as a place: D3D11's scissor is the only thing that clips a draw to
      // one, so it is on for every frame
      D3D11_RASTERIZER_DESC desc{};
      desc.FillMode = fill_of(value(D3DRS_FILLMODE));
      desc.CullMode = cull_of(value(D3DRS_CULLMODE));
      desc.FrontCounterClockwise = TRUE;
      // D3D9's bias is a depth, D3D11's a count of the depth buffer's smallest steps (DXVK BindDepthBias with
      // GetDepthBufferRValue's scale for the bound depth format)
      const float bias = std::bit_cast<float>(value(D3DRS_DEPTHBIAS));
      const float slope = std::bit_cast<float>(value(D3DRS_SLOPESCALEDEPTHBIAS));
      const float scaled = bias * depth_bias_scale_;
      desc.DepthBias = std::isfinite(scaled) ? (INT)std::clamp(std::lround(scaled), -0x7FFFFFFFL, 0x7FFFFFFFL) : 0;
      desc.DepthBiasClamp = 0.0f;
      desc.SlopeScaledDepthBias = std::isfinite(slope) ? slope : 0.0f;
      desc.DepthClipEnable = depth_clip_;
      desc.ScissorEnable = TRUE;
      desc.MultisampleEnable = FALSE;
      desc.AntialiasedLineEnable = FALSE;
      if (FAILED(device->CreateRasterizerState(&desc, &object)))
        return D3DERR_INVALIDCALL;
      object->Release();
    }
    context->RSSetState(object);
  }
  if (changed(Binding::DepthStencil)) {
    auto &object = depth_stencils_[{
        value(D3DRS_ZENABLE), value(D3DRS_ZWRITEENABLE), value(D3DRS_ZFUNC), value(D3DRS_STENCILENABLE),
        value(D3DRS_STENCILMASK), value(D3DRS_STENCILWRITEMASK), value(D3DRS_STENCILFAIL), value(D3DRS_STENCILZFAIL),
        value(D3DRS_STENCILPASS), value(D3DRS_STENCILFUNC), value(D3DRS_TWOSIDEDSTENCILMODE),
        value(D3DRS_CCW_STENCILFAIL), value(D3DRS_CCW_STENCILZFAIL), value(D3DRS_CCW_STENCILPASS),
        value(D3DRS_CCW_STENCILFUNC)
    }];
    if (!object) {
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
      // D3D9's stencil operations are the clockwise faces' (its front ones); with D3DRS_TWOSIDEDSTENCILMODE the
      // counter-clockwise faces take the CCW_ ones. D3D11's front face here is the counter-clockwise one
      // (FrontCounterClockwise), so those land on FrontFace
      if (value(D3DRS_TWOSIDEDSTENCILMODE)) {
        desc.FrontFace.StencilFailOp = static_cast<D3D11_STENCIL_OP>(value(D3DRS_CCW_STENCILFAIL));
        desc.FrontFace.StencilDepthFailOp = static_cast<D3D11_STENCIL_OP>(value(D3DRS_CCW_STENCILZFAIL));
        desc.FrontFace.StencilPassOp = static_cast<D3D11_STENCIL_OP>(value(D3DRS_CCW_STENCILPASS));
        desc.FrontFace.StencilFunc = comparison_of(value(D3DRS_CCW_STENCILFUNC));
      }
      if (FAILED(device->CreateDepthStencilState(&desc, &object)))
        return D3DERR_INVALIDCALL;
      object->Release();
    }
    context->OMSetDepthStencilState(object, stencil_ref());
  }
  if (changed(Binding::Blend)) {
    auto &object = blends_[{
        value(D3DRS_ALPHABLENDENABLE), value(D3DRS_SRCBLEND), value(D3DRS_DESTBLEND), value(D3DRS_BLENDOP),
        value(D3DRS_SEPARATEALPHABLENDENABLE), value(D3DRS_SRCBLENDALPHA), value(D3DRS_DESTBLENDALPHA),
        value(D3DRS_BLENDOPALPHA), value(D3DRS_COLORWRITEENABLE), value(D3DRS_COLORWRITEENABLE1),
        value(D3DRS_COLORWRITEENABLE2), value(D3DRS_COLORWRITEENABLE3), value(D3DRS_ADAPTIVETESS_Y), multisampled_
    }];
    if (!object) {
      D3D11_BLEND_DESC desc{};
      desc.AlphaToCoverageEnable = multisampled_ && value(D3DRS_ADAPTIVETESS_Y) == kAlphaToCoverageOn;
      // D3D9's blend equation is one for every target, but its write mask is per target
      desc.IndependentBlendEnable = TRUE;
      D3D11_RENDER_TARGET_BLEND_DESC target{};
      target.BlendEnable = value(D3DRS_ALPHABLENDENABLE) != FALSE;
      blend_pair_of(value(D3DRS_SRCBLEND), value(D3DRS_DESTBLEND), target.SrcBlend, target.DestBlend);
      target.BlendOp = blend_op_of(value(D3DRS_BLENDOP));
      // the alpha channel blends as the colour does unless D3DRS_SEPARATEALPHABLENDENABLE names its own factors
      D3D11_BLEND src_alpha = target.SrcBlend, dst_alpha = target.DestBlend;
      D3D11_BLEND_OP op_alpha = target.BlendOp;
      if (value(D3DRS_SEPARATEALPHABLENDENABLE)) {
        blend_pair_of(value(D3DRS_SRCBLENDALPHA), value(D3DRS_DESTBLENDALPHA), src_alpha, dst_alpha);
        op_alpha = blend_op_of(value(D3DRS_BLENDOPALPHA));
      }
      target.SrcBlendAlpha = alpha_factor(src_alpha);
      target.DestBlendAlpha = alpha_factor(dst_alpha);
      target.BlendOpAlpha = op_alpha;
      constexpr D3DRENDERSTATETYPE masks[] = {D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1,
                                            D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3};
      for (size_t i = 0; i < std::size(desc.RenderTarget); ++i) {
        desc.RenderTarget[i] = target;
        desc.RenderTarget[i].RenderTargetWriteMask = i < std::size(masks) ? UINT8(value(masks[i])) : 0;
      }
      if (FAILED(device->CreateBlendState(&desc, &object)))
        return D3DERR_INVALIDCALL;
      object->Release();
    }
    // D3DRS_BLENDFACTOR is a D3DCOLOR: ARGB, eight bits each
    const DWORD factor = value(D3DRS_BLENDFACTOR);
    const FLOAT factors[4] = {((factor >> 16) & 0xFF) / 255.0f, ((factor >> 8) & 0xFF) / 255.0f,
                              (factor & 0xFF) / 255.0f, ((factor >> 24) & 0xFF) / 255.0f};
    context->OMSetBlendState(object, factors, value(D3DRS_MULTISAMPLEMASK));
  }
  dirty_.reset();
  return S_OK;
}

} // namespace mullion::d3d9
