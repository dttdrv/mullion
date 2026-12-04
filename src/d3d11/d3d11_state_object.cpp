/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */


#include "mullion_format.hpp"
#include "Metal.hpp"
#include "d3d11_device.hpp"
#include "d3d11_state_object.hpp"
#include "mullion_sampler.hpp"
#include "airconv_public.h"
#include "log/log.hpp"
#include "config/config.hpp"
#include "../d3d10/d3d10_state_object.hpp"
#include <bit>

namespace mullion {

constexpr WMTCompareFunction kCompareFunctionMap[] = {
  WMTCompareFunctionNever, // padding 0
  WMTCompareFunctionNever, // 1 - 1
  WMTCompareFunctionLess,
  WMTCompareFunctionEqual,
  WMTCompareFunctionLessEqual,
  WMTCompareFunctionGreater,
  WMTCompareFunctionNotEqual,
  WMTCompareFunctionGreaterEqual,
  WMTCompareFunctionAlways // 8 - 1
};

constexpr WMTSamplerAddressMode kAddressModeMap[] = {
    // MTL: Texture coordinates wrap to the other side of the texture,
    // effectively keeping only the fractional part of the texture coordinate.

    // MSDN: Tile the texture at every (u,v) integer junction. For example, for
    // u values between 0 and 3, the texture is repeated three times.
    WMTSamplerAddressModeRepeat, // 1 - 1

    // MTL:Between -1.0 and 1.0, the texture coordinates are mirrored across the
    // axis; outside -1.0 and 1.0, the image is repeated.

    // MSDN: Flip the texture at every (u,v) integer junction. For u values
    // between 0 and 1, for example, the texture is addressed normally; between
    // 1 and 2, the texture is flipped (mirrored); between 2 and 3, the texture
    // is normal again; and so on.
    WMTSamplerAddressModeMirrorRepeat,
    // MTL: Texture coordinates are clamped between 0.0 and 1.0, inclusive.
    // MSDN: Texture coordinates outside the range [0.0, 1.0] are set to the
    // texture color at 0.0 or 1.0, respectively.
    WMTSamplerAddressModeClampToEdge,

    // MTL: Out-of-range texture coordinates return the value specified by the
    // borderColor property.

    // MSDN: Texture coordinates outside the range [0.0, 1.0] are set to the
    // border color specified in D3D11_SAMPLER_DESC or HLSL code.
    WMTSamplerAddressModeClampToBorderColor,
    // MTL: Between -1.0 and 1.0, the texture coordinates are mirrored across
    // the axis; outside -1.0 and 1.0, texture coordinates are clamped.

    // MSDN:
    //  Similar to D3D11_TEXTURE_ADDRESS_MIRROR and D3D11_TEXTURE_ADDRESS_CLAMP.
    //  Takes the absolute value of the texture coordinate (thus, mirroring
    //  around 0), and then clamps to the maximum value.
    WMTSamplerAddressModeMirrorClampToEdge // 5 - 1
};

constexpr WMTStencilOperation kStencilOperationMap[] = {
    WMTStencilOperationZero, // invalid
    WMTStencilOperationKeep,
    WMTStencilOperationZero,
    WMTStencilOperationReplace,
    // D3D11_STENCIL_OP_INCR_SAT: Increment the stencil value by 1, and clamp
    // the result.
    WMTStencilOperationIncrementClamp,
    WMTStencilOperationDecrementClamp,
    WMTStencilOperationInvert,
    // D3D11_STENCIL_OP_INCR:Increment the stencil value by 1, and wrap the
    // result if necessary.

    WMTStencilOperationIncrementWrap,
    WMTStencilOperationDecrementWrap,

};

constexpr WMTBlendOperation kBlendOpMap[] = {
    WMTBlendOperationAdd, // padding 0
    WMTBlendOperationAdd,
    WMTBlendOperationSubtract,
    WMTBlendOperationReverseSubtract,
    WMTBlendOperationMin,
    WMTBlendOperationMax,
};

constexpr WMTBlendFactor kBlendFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendColor, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendColor,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
};

constexpr WMTBlendFactor kBlendAlphaFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendAlpha, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendAlpha,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
};

constexpr WMTColorWriteMask kColorWriteMaskMap[] = {
    // 0000
    WMTColorWriteMaskNone,
    // 0001
    WMTColorWriteMaskRed,
    // 0010
    WMTColorWriteMaskGreen,
    // 0011,
    WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 0100
    WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 0110
    WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 0111
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,

    // 1000
    WMTColorWriteMaskAlpha,
    // 1001
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed,
    // 1010
    WMTColorWriteMaskAlpha | WMTColorWriteMaskGreen,
    // 1011,
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed |
        WMTColorWriteMaskGreen,
    // 1100
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 1110
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue |
        WMTColorWriteMaskGreen,
    // 1111
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue |
        WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
};

class MTLD3D11SamplerState : public ManagedDeviceChild<D3D11SamplerState> {

public:
  friend class MTLD3D11DeviceContext;
  MTLD3D11SamplerState(MTLD3D11Device *device, Rc<Sampler> &&sampler, const D3D11_SAMPLER_DESC &desc) :
      ManagedDeviceChild<D3D11SamplerState>(device),
      sampler_(std::move(sampler)),
      desc_(desc),
      d3d10_(this) {}
  ~MTLD3D11SamplerState() {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11SamplerState)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) ||
        riid == __uuidof(ID3D10SamplerState)) {
      *ppvObject = ref(&d3d10_);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11SamplerState), riid)) {
      WARN("D3D11SamplerState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  void STDMETHODCALLTYPE GetDesc(D3D11_SAMPLER_DESC *pDesc) final {
    *pDesc = desc_;
  }

  virtual Rc<Sampler> sampler() { return sampler_; }

private:
  Rc<Sampler> sampler_;
  const D3D11_SAMPLER_DESC desc_;
  MTLD3D10SamplerState d3d10_;
};

// BlendState

class MTLD3D11BlendState : public ManagedDeviceChild<IMTLD3D11BlendState> {

public:
  friend class MTLD3D11DeviceContext;
  MTLD3D11BlendState(MTLD3D11Device *device, const D3D11_BLEND_DESC1 &desc)
      : ManagedDeviceChild<IMTLD3D11BlendState>(device), desc_(desc), d3d10_(this) {
    dual_source_blending_ =
        desc_.RenderTarget[0].BlendEnable &&
        (desc_.RenderTarget[0].SrcBlend >= D3D11_BLEND_SRC1_COLOR ||
         desc_.RenderTarget[0].SrcBlendAlpha >= D3D11_BLEND_SRC1_COLOR ||
         desc_.RenderTarget[0].DestBlendAlpha >= D3D11_BLEND_SRC1_COLOR ||
         desc_.RenderTarget[0].DestBlend >= D3D11_BLEND_SRC1_COLOR);
    // each target's fields a pipeline compares, those of blending only where it blends and the logic op only where
    // it has one: two targets blend alike exactly where their words are equal
    for (unsigned i = 0; i < 8; i++) {
      auto &t = desc_.RenderTarget[i];
      uint64_t word = uint64_t(t.RenderTargetWriteMask) | uint64_t(!!t.BlendEnable) << 8 |
                      uint64_t(!!t.LogicOpEnable) << 9;
      if (t.BlendEnable)
        word |= uint64_t(t.BlendOp) << 10 | uint64_t(t.BlendOpAlpha) << 16 | uint64_t(t.SrcBlend) << 22 |
                uint64_t(t.SrcBlendAlpha) << 30 | uint64_t(t.DestBlend) << 38 | uint64_t(t.DestBlendAlpha) << 46;
      if (t.LogicOpEnable)
        word |= uint64_t(t.LogicOp) << 54;
      target_words_[i] = word;
    }
    flags_word_ = uint64_t(!!desc_.IndependentBlendEnable) | uint64_t(!!desc_.AlphaToCoverageEnable) << 1;
  }

  uint64_t
  PipelineHash(uint32_t num_rt) final {
    HashState state;
    state.add(flags_word_);
    for (uint32_t i = 0, n = desc_.IndependentBlendEnable ? std::min(num_rt, 8u) : 1; i < n; i++)
      state.add(target_words_[i]);
    return state;
  }

  bool
  PipelineEqual(IMTLD3D11BlendState *other, uint32_t num_rt) final {
    auto that = static_cast<MTLD3D11BlendState *>(other);
    if (that == this)
      return true;
    if (that->flags_word_ != flags_word_)
      return false;
    for (uint32_t i = 0, n = desc_.IndependentBlendEnable ? std::min(num_rt, 8u) : 1; i < n; i++)
      if (that->target_words_[i] != target_words_[i])
        return false;
    return true;
  }
  ~MTLD3D11BlendState() {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11BlendState) ||
        riid == __uuidof(ID3D11BlendState1) ||
        riid == __uuidof(IMTLD3D11BlendState)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) ||
        riid == __uuidof(ID3D10BlendState) ||
        riid == __uuidof(ID3D10BlendState1)) {
      *ppvObject = ref(&d3d10_);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IMTLD3D11BlendState), riid)) {
      WARN("D3D11BlendState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  void STDMETHODCALLTYPE GetDesc(D3D11_BLEND_DESC *pDesc) final {
    pDesc->IndependentBlendEnable = desc_.IndependentBlendEnable;
    pDesc->AlphaToCoverageEnable = desc_.AlphaToCoverageEnable;
    for (size_t i = 0; i < 8; i++) {
      pDesc->RenderTarget[i].BlendEnable = desc_.RenderTarget[i].BlendEnable;
      pDesc->RenderTarget[i].SrcBlend = desc_.RenderTarget[i].SrcBlend;
      pDesc->RenderTarget[i].DestBlend = desc_.RenderTarget[i].DestBlend;
      pDesc->RenderTarget[i].BlendOp = desc_.RenderTarget[i].BlendOp;
      pDesc->RenderTarget[i].SrcBlendAlpha = desc_.RenderTarget[i].SrcBlendAlpha;
      pDesc->RenderTarget[i].DestBlendAlpha = desc_.RenderTarget[i].DestBlendAlpha;
      pDesc->RenderTarget[i].BlendOpAlpha = desc_.RenderTarget[i].BlendOpAlpha;
      pDesc->RenderTarget[i].RenderTargetWriteMask = desc_.RenderTarget[i].RenderTargetWriteMask;
    }
  }

  void STDMETHODCALLTYPE GetDesc1(D3D11_BLEND_DESC1 *pDesc) final {
    *pDesc = desc_;
  }

  bool IsDualSourceBlending() { return dual_source_blending_; }
  bool IsAlphaToCoverage() { return desc_.AlphaToCoverageEnable; }

  std::array<SM50_SHADER_BLEND, 8>
  SetupMetalPipelineDescriptor(WMTRenderPipelineBlendInfo *info, uint32_t num_rt, uint32_t valid_rt) {
    /*
    D3D11.3 Spec:
    Configuration of logic op is constrained in the following way:
    (a) for logic ops to be used, IndependentBlendEnable must be set to false, so the logic op that has meaning comes
        from the first RT blend desc and applies to all RTs.
    (b) when logic blending all RenderTargets bound must have a UINT format (undefined rendering otherwise).
    */
    bool logic = !desc_.IndependentBlendEnable && desc_.RenderTarget[0].LogicOpEnable;
    std::array<SM50_SHADER_BLEND, 8> blend{};
    for (unsigned rt = 0; rt < num_rt; rt++) {
      if (!(valid_rt & (1 << rt)))
        continue;
      auto i = desc_.IndependentBlendEnable ? rt : 0;
      auto &renderTarget = desc_.RenderTarget[i];
      auto &attachment_desc = info->colors[rt];
      attachment_desc.write_mask =
          RenderTargetWriteMask(attachment_desc.pixel_format, kColorWriteMaskMap[renderTarget.RenderTargetWriteMask]);
      if (renderTarget.BlendEnable && attachment_desc.pixel_format != WMTPixelFormatInvalid) {
        if (!any_bit_set(m_parent->GetMTLPixelFormatCapability(attachment_desc.pixel_format) & FormatCapability::Blend)) {
          WARN("Blending is enabled on RTV of non-blendable format ", attachment_desc.pixel_format);
          continue;
        }
        attachment_desc.alpha_blend_operation = kBlendOpMap[renderTarget.BlendOpAlpha];
        attachment_desc.rgb_blend_operation = kBlendOpMap[renderTarget.BlendOp];
        attachment_desc.blending_enabled = renderTarget.BlendEnable;
        attachment_desc.src_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.SrcBlendAlpha];
        attachment_desc.src_rgb_blend_factor = kBlendFactorMap[renderTarget.SrcBlend];
        attachment_desc.dst_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.DestBlendAlpha];
        attachment_desc.dst_rgb_blend_factor = kBlendFactorMap[renderTarget.DestBlend];
      }
      if (attachment_desc.pixel_format != WMTPixelFormatInvalid)
        blend[rt] = ShaderBlend(attachment_desc, renderTarget, logic);
    }
    // Metal takes no alpha-to-coverage with an integer target 0, and takes it from the color the fragment function
    // returns, which a target 0 the pixel shader blends itself (ShaderBlend) has blended: the pixel shader makes the
    // coverage then
    info->alpha_to_coverage_enabled = desc_.AlphaToCoverageEnable &&
                                      !IsIntegerFormat(WMTPixelFormat(ORIGINAL_FORMAT(info->colors[0].pixel_format))) &&
                                      !blend[0].blend;
    return blend;
  }

private:
  const D3D11_BLEND_DESC1 desc_;
  bool dual_source_blending_;
  uint64_t target_words_[8]{};
  uint64_t flags_word_ = 0;
  MTLD3D10BlendState d3d10_;
};

// RasterizerState

class MTLD3D11RasterizerState
    : public ManagedDeviceChild<IMTLD3D11RasterizerState> {

public:
  friend class MTLD3D11DeviceContext;
  MTLD3D11RasterizerState(MTLD3D11Device *device,
                          const D3D11_RASTERIZER_DESC2 *desc)
      : ManagedDeviceChild<IMTLD3D11RasterizerState>(device), desc_(*desc), d3d10_(this) {}
  ~MTLD3D11RasterizerState() {};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11RasterizerState) ||
        riid == __uuidof(ID3D11RasterizerState1) ||
        riid == __uuidof(ID3D11RasterizerState2) ||
        riid == __uuidof(IMTLD3D11RasterizerState)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) ||
        riid == __uuidof(ID3D10RasterizerState)) {
      *ppvObject = ref(&d3d10_);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IMTLD3D11RasterizerState), riid)) {
      WARN("D3D11RasterizerState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  void STDMETHODCALLTYPE GetDesc(D3D11_RASTERIZER_DESC *pDesc) final {
    pDesc->FillMode = desc_.FillMode;
    pDesc->CullMode = desc_.CullMode;
    pDesc->FrontCounterClockwise = desc_.FrontCounterClockwise;
    pDesc->DepthBias = desc_.DepthBias;
    pDesc->DepthBiasClamp = desc_.DepthBiasClamp;
    pDesc->SlopeScaledDepthBias = desc_.SlopeScaledDepthBias;
    pDesc->DepthClipEnable = desc_.DepthClipEnable;
    pDesc->ScissorEnable = desc_.ScissorEnable;
    pDesc->MultisampleEnable = desc_.MultisampleEnable;
    pDesc->AntialiasedLineEnable = desc_.AntialiasedLineEnable;
  }

  void STDMETHODCALLTYPE GetDesc1(D3D11_RASTERIZER_DESC1 *pDesc) final {
    pDesc->FillMode = desc_.FillMode;
    pDesc->CullMode = desc_.CullMode;
    pDesc->FrontCounterClockwise = desc_.FrontCounterClockwise;
    pDesc->DepthBias = desc_.DepthBias;
    pDesc->DepthBiasClamp = desc_.DepthBiasClamp;
    pDesc->SlopeScaledDepthBias = desc_.SlopeScaledDepthBias;
    pDesc->DepthClipEnable = desc_.DepthClipEnable;
    pDesc->ScissorEnable = desc_.ScissorEnable;
    pDesc->MultisampleEnable = desc_.MultisampleEnable;
    pDesc->AntialiasedLineEnable = desc_.AntialiasedLineEnable;
    pDesc->ForcedSampleCount = desc_.ForcedSampleCount;
  }

  void STDMETHODCALLTYPE GetDesc2(D3D11_RASTERIZER_DESC2 *pDesc) final {
    *pDesc = desc_;
  }

  void SetupRasterizerState(wmtcmd_render_setrasterizerstate& cmd) {

    cmd.fill_mode = desc_.FillMode == D3D11_FILL_SOLID ? WMTTriangleFillModeFill : WMTTriangleFillModeLines;

    switch (desc_.CullMode) {
    case D3D11_CULL_BACK:
      cmd.cull_mode = WMTCullModeBack;
      break;
    case D3D11_CULL_FRONT:
      cmd.cull_mode = WMTCullModeFront;
      break;
    case D3D11_CULL_NONE:
      cmd.cull_mode = WMTCullModeNone;
      break;
    }

    // https://github.com/gpuweb/gpuweb/issues/2100#issuecomment-924536243
    cmd.depth_clip_mode = desc_.DepthClipEnable ? WMTDepthClipModeClip : WMTDepthClipModeClamp;

    cmd.winding = desc_.FrontCounterClockwise ? WMTWindingCounterClockwise: WMTWindingClockwise;

    if (desc_.AntialiasedLineEnable) {
      // nop , we don't support this
    }

    // desc_.ScissorEnable : handled outside

    // desc_.ForcedSampleCount : handled outside
  }

  mullion::MetalDepthBias DepthBias(mullion::DepthBiasFormat format, bool biased) {
    return mullion::ToMetalDepthBias(float(desc_.DepthBias), desc_.SlopeScaledDepthBias, desc_.DepthBiasClamp, format,
                                     biased, !desc_.DepthClipEnable);
  }

  bool IsScissorEnabled() { return desc_.ScissorEnable; }

  uint32_t ForcedSampleCount() { return desc_.ForcedSampleCount; }

  bool QuadrilateralLines() { return desc_.MultisampleEnable; }

  bool Wireframe() { return desc_.FillMode == D3D11_FILL_WIREFRAME; }
  bool Biased() { return desc_.DepthBias != 0 || desc_.SlopeScaledDepthBias != 0; }

  bool HasReferences() const { return m_refPrivate.load() != 0; }

private:
  const D3D11_RASTERIZER_DESC2 desc_;
  MTLD3D10RasterizerState d3d10_;
};

// DepthStencilState

class MTLD3D11DepthStencilState
    : public ManagedDeviceChild<IMTLD3D11DepthStencilState> {

public:
  friend class MTLD3D11DeviceContext;
  MTLD3D11DepthStencilState(MTLD3D11Device *device, const WMTDepthStencilInfo &info,
                            const D3D11_DEPTH_STENCIL_DESC &desc)
      : ManagedDeviceChild<IMTLD3D11DepthStencilState>(device), desc_(desc), d3d10_(this) {
    // a plane the view lacks is not tested, and one it binds read-only keeps its values (D3D11_DSV_FLAG)
    for (uint32_t planes = 0; planes < 4; planes++)
      for (uint32_t readonly = 0; readonly < 4; readonly++) {
        auto effective = info;
        if (!(planes & 1))
          effective.depth_compare_function = WMTCompareFunctionAlways;
        effective.depth_write_enabled &= (planes & ~readonly & 1) != 0;
        effective.front_stencil.enabled &= (planes & 2) != 0;
        effective.back_stencil.enabled &= (planes & 2) != 0;
        if (readonly & 2)
          effective.front_stencil.write_mask = effective.back_stencil.write_mask = 0;
        states_[planes][readonly] = device->GetMTLDevice().newDepthStencilState(effective);
      }
  }
  ~MTLD3D11DepthStencilState() {};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11DepthStencilState) ||
        riid == __uuidof(IMTLD3D11DepthStencilState)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) ||
        riid == __uuidof(ID3D10DepthStencilState)) {
      *ppvObject = ref(&d3d10_);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IMTLD3D11DepthStencilState), riid)) {
      WARN("D3D11DepthStencilState: Unknown interface query ",
           str::format(riid));
    }

    return E_NOINTERFACE;
  }

  void STDMETHODCALLTYPE GetDesc(D3D11_DEPTH_STENCIL_DESC *pDesc) final {
    *pDesc = desc_;
  }

  virtual WMT::DepthStencilState GetDepthStencilState(uint32_t planar_flags, uint32_t readonly_flags) {
    return states_[planar_flags & 3][readonly_flags & 3];
  }

  virtual bool IsEnabled() {
    return desc_.DepthEnable || desc_.StencilEnable;
  }

private:
  const D3D11_DEPTH_STENCIL_DESC desc_;
  MTLD3D10DepthStencilState d3d10_;
  WMT::Reference<WMT::DepthStencilState> states_[4][4];
};

template <>
HRESULT StateObjectCache<D3D11_DEPTH_STENCIL_DESC, IMTLD3D11DepthStencilState>::
    CreateStateObject(const D3D11_DEPTH_STENCIL_DESC *pDesc,
                      IMTLD3D11DepthStencilState **ppDepthStencilState) {
  std::lock_guard<mullion::mutex> lock(mutex_cache);
  InitReturnPtr(ppDepthStencilState);

  // TODO: validation
  if (!pDesc)
    return E_INVALIDARG;

  if (!ppDepthStencilState)
    return S_FALSE;

  // ignored fields have the defaults Windows returns (D3D11.3 17.9; Wine's test_create_depthstencil_state)
  D3D11_DEPTH_STENCIL_DESC desc;
  memset(&desc, 0, sizeof(desc));
  desc.DepthEnable = bool(pDesc->DepthEnable);
  desc.DepthWriteMask = desc.DepthEnable ? pDesc->DepthWriteMask : kDefaultDepthStencilDesc.DepthWriteMask;
  desc.DepthFunc = desc.DepthEnable ? pDesc->DepthFunc : kDefaultDepthStencilDesc.DepthFunc;
  desc.StencilEnable = bool(pDesc->StencilEnable);
  desc.StencilReadMask = desc.StencilEnable ? pDesc->StencilReadMask : kDefaultDepthStencilDesc.StencilReadMask;
  desc.StencilWriteMask = desc.StencilEnable ? pDesc->StencilWriteMask : kDefaultDepthStencilDesc.StencilWriteMask;
  desc.FrontFace = desc.StencilEnable ? pDesc->FrontFace : kDefaultDepthStencilDesc.FrontFace;
  desc.BackFace = desc.StencilEnable ? pDesc->BackFace : kDefaultDepthStencilDesc.BackFace;
  pDesc = &desc;

  if (cache.contains(*pDesc)) {
    cache.at(*pDesc)->QueryInterface(IID_PPV_ARGS(ppDepthStencilState));
    return S_OK;
  }

  WMTDepthStencilInfo info;
  info.depth_compare_function = WMTCompareFunctionAlways;
  info.depth_write_enabled = false;
  info.front_stencil.enabled = false;
  info.back_stencil.enabled = false;
  if (pDesc->DepthEnable) {
    info.depth_compare_function = kCompareFunctionMap[pDesc->DepthFunc];
    info.depth_write_enabled = pDesc->DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
  } 

  if (pDesc->StencilEnable) {
    info.front_stencil.enabled = true;
    info.back_stencil.enabled = true;
    {
      info.front_stencil.depth_stencil_pass_op =
          (kStencilOperationMap[pDesc->FrontFace.StencilPassOp]);
      info.front_stencil.stencil_fail_op =
          (kStencilOperationMap[pDesc->FrontFace.StencilFailOp]);
      info.front_stencil.depth_fail_op =
          (kStencilOperationMap[pDesc->FrontFace.StencilDepthFailOp]);
      info.front_stencil.stencil_compare_function =
          kCompareFunctionMap[pDesc->FrontFace.StencilFunc];
      info.front_stencil.write_mask = pDesc->StencilWriteMask;
      info.front_stencil.read_mask = pDesc->StencilReadMask;
    }
    {
      info.back_stencil.depth_stencil_pass_op =
          (kStencilOperationMap[pDesc->BackFace.StencilPassOp]);
      info.back_stencil.stencil_fail_op =
          (kStencilOperationMap[pDesc->BackFace.StencilFailOp]);
      info.back_stencil.depth_fail_op =
          (kStencilOperationMap[pDesc->BackFace.StencilDepthFailOp]);
      info.back_stencil.stencil_compare_function =
          kCompareFunctionMap[pDesc->BackFace.StencilFunc];
      info.back_stencil.write_mask = pDesc->StencilWriteMask;
      info.back_stencil.read_mask = pDesc->StencilReadMask;
    }
  }

  cache.emplace(*pDesc, std::make_unique<MTLD3D11DepthStencilState>(device, info, *pDesc));
  cache.at(*pDesc)->QueryInterface(IID_PPV_ARGS(ppDepthStencilState));
  return S_OK;
}

template <>
HRESULT StateObjectCache<D3D11_RASTERIZER_DESC2, IMTLD3D11RasterizerState>::
    CreateStateObject(const D3D11_RASTERIZER_DESC2 *pRasterizerDesc,
                      IMTLD3D11RasterizerState **ppRasterizerState) {
  std::lock_guard<mullion::mutex> lock(mutex_cache);
  InitReturnPtr(ppRasterizerState);

  if (!pRasterizerDesc || pRasterizerDesc->FillMode < D3D11_FILL_WIREFRAME ||
      pRasterizerDesc->FillMode > D3D11_FILL_SOLID || pRasterizerDesc->CullMode < D3D11_CULL_NONE ||
      pRasterizerDesc->CullMode > D3D11_CULL_BACK ||
      pRasterizerDesc->ConservativeRaster != D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF)
    return E_INVALIDARG;

  // D3D11_RASTERIZER_DESC1::ForcedSampleCount permits 0, 1, 2, 4, 8 and optionally 16 (Microsoft Learn), each of which
  // D3D11.3 3.5.6.1 requires: a count the GPU does not rasterize is a target-independent rasterizer's
  // (TargetIndependent in d3d11_context_impl.cpp)
  const auto samples = pRasterizerDesc->ForcedSampleCount;
  if (samples && (!std::has_single_bit(samples) || samples > 16))
    return E_INVALIDARG;

  if (!ppRasterizerState)
    return S_FALSE;

  auto found = cache.find(*pRasterizerDesc);
  if (cache.size() >= D3D11_REQ_RASTERIZER_OBJECT_COUNT_PER_DEVICE &&
      (found == cache.end() || !static_cast<MTLD3D11RasterizerState *>(found->second.get())->HasReferences()) &&
      std::count_if(cache.begin(), cache.end(), [](const auto &entry) {
        return static_cast<MTLD3D11RasterizerState *>(entry.second.get())->HasReferences();
      }) >= D3D11_REQ_RASTERIZER_OBJECT_COUNT_PER_DEVICE)
    return D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS;

  if (found != cache.end()) {
    found->second->QueryInterface(IID_PPV_ARGS(ppRasterizerState));
    return S_OK;
  }

  cache.emplace(*pRasterizerDesc, std::make_unique<MTLD3D11RasterizerState>(
                                      device, pRasterizerDesc));
  cache.at(*pRasterizerDesc)->QueryInterface(IID_PPV_ARGS(ppRasterizerState));

  return S_OK;
}

template <>
HRESULT
StateObjectCache<D3D11_SAMPLER_DESC, D3D11SamplerState>::CreateStateObject(
    const D3D11_SAMPLER_DESC *pSamplerDesc,
    D3D11SamplerState **ppSamplerState) {
  std::lock_guard<mullion::mutex> lock(mutex_cache);

  InitReturnPtr(ppSamplerState);

  if (pSamplerDesc == nullptr)
    return E_INVALIDARG;

  D3D11_SAMPLER_DESC desc = *pSamplerDesc;

  // FIXME: validation

  // unused sampler fields do not distinguish states (D3D11.3 22.3.34; Wine's test_create_sampler_state)
  if (!D3D11_DECODE_IS_ANISOTROPIC_FILTER(desc.Filter))
    desc.MaxAnisotropy = 0;
  if (!D3D11_DECODE_IS_COMPARISON_FILTER(desc.Filter))
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
  if (desc.AddressU != D3D11_TEXTURE_ADDRESS_BORDER && desc.AddressV != D3D11_TEXTURE_ADDRESS_BORDER &&
      desc.AddressW != D3D11_TEXTURE_ADDRESS_BORDER)
    for (auto &component : desc.BorderColor)
      component = 0.0f;
  pSamplerDesc = &desc;

  if (!ppSamplerState)
    return S_FALSE;

  if (cache.contains(*pSamplerDesc)) {
    cache.at(*pSamplerDesc)->QueryInterface(__uuidof(ID3D11SamplerState), (void **)ppSamplerState);
    return S_OK;
  }

  WMTSamplerInfo info;

  info.lod_average = false;
  info.mip_filter = WMTSamplerMipFilterNotMipmapped;
  // filter
  if (D3D11_DECODE_MIN_FILTER(desc.Filter)) { // LINEAR = 1
    info.min_filter = WMTSamplerMinMagFilterLinear;
  } else {
    info.min_filter = WMTSamplerMinMagFilterNearest;
  }
  if (D3D11_DECODE_MAG_FILTER(desc.Filter)) { // LINEAR = 1
    info.mag_filter = WMTSamplerMinMagFilterLinear;
  } else {
    info.mag_filter = WMTSamplerMinMagFilterNearest;
  }
  if (D3D11_DECODE_MIP_FILTER(desc.Filter)) { // LINEAR = 1
    info.mip_filter = WMTSamplerMipFilterLinear;
  } else {
    info.mip_filter = WMTSamplerMipFilterNearest;
  }

  info.lod_min_clamp = desc.MinLOD; // -FLT_MAX vs 0?
                    // https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-vssetsamplers
  // "max(MinLOD, min(MaxLOD, LOD))": MinLOD takes precedence (D3D11.3 7.18.11)
  info.lod_max_clamp = std::max(desc.MinLOD, desc.MaxLOD);

  // Anisotropy
  if (D3D11_DECODE_IS_ANISOTROPIC_FILTER(desc.Filter)) {
    info.max_anisotroy = std::clamp(desc.MaxAnisotropy, 1u, 16u);
  } else {
    info.max_anisotroy = 1;
  }

  // address modes
  // U-S  V-T W-R
  if (desc.AddressU > 0 && desc.AddressU < 6) {
    info.s_address_mode = kAddressModeMap[desc.AddressU - 1];
  }
  if (desc.AddressV > 0 && desc.AddressV < 6) {
    info.t_address_mode = kAddressModeMap[desc.AddressV - 1];
  }
  if (desc.AddressW > 0 && desc.AddressW < 6) {
    info.r_address_mode = kAddressModeMap[desc.AddressW - 1];
  }

  info.compare_function = WMTCompareFunctionNever;
  if (D3D11_DECODE_IS_COMPARISON_FILTER(desc.Filter)) {
    if (desc.ComparisonFunc < 1 || desc.ComparisonFunc > 8) {
      WARN("CreateSamplerState: invalid ComparisonFunc");
    } else {
      info.compare_function = kCompareFunctionMap[desc.ComparisonFunc];
    }
  }

  // border color
  info.border_color = WMTSamplerBorderColorOpaqueWhite;
  if ((desc.AddressU == D3D11_TEXTURE_ADDRESS_BORDER ||
       desc.AddressV == D3D11_TEXTURE_ADDRESS_BORDER ||
       desc.AddressW == D3D11_TEXTURE_ADDRESS_BORDER)) {
    if (desc.BorderColor[0] == 0.0f && desc.BorderColor[1] == 0.0f &&
        desc.BorderColor[2] == 0.0f && desc.BorderColor[3] == 0.0f) {
      info.border_color = WMTSamplerBorderColorTransparentBlack;
    } else if (desc.BorderColor[0] == 0.0f && desc.BorderColor[1] == 0.0f &&
               desc.BorderColor[2] == 0.0f && desc.BorderColor[3] == 1.0f) {
      info.border_color = WMTSamplerBorderColorOpaqueBlack;
    } else if (desc.BorderColor[0] == 1.0f && desc.BorderColor[1] == 1.0f &&
               desc.BorderColor[2] == 1.0f && desc.BorderColor[3] == 1.0f) {
      info.border_color = WMTSamplerBorderColorOpaqueWhite;
    } else {
      WARN("CreateSamplerState: Unsupported border color (",
           desc.BorderColor[0], ", ", desc.BorderColor[1], ", ",
           desc.BorderColor[2], ", ", desc.BorderColor[3], ")");
    }
  }

  info.support_argument_buffers = true;
  info.normalized_coords = true;

  // a minimum or maximum filter reduces the texels its filter weights above zero (D3D11.3 5.9.4.5.6)
  auto reduction = D3D11_DECODE_FILTER_REDUCTION(desc.Filter);
  // d3d11.samplerLodBias (mullion.conf, DXVK's name) is added to each sampler's own bias, within the range a bias has
  // (D3D11_MIP_LOD_BIAS_MIN and _MAX, -16 and 15.99, which the toolchain's d3d11.h lacks); the description GetDesc
  // gives is the application's
  static const float lod_bias = Config::getInstance().getOption<float>("d3d11.samplerLodBias", 0.0f);
  auto sampler = Sampler::createSampler(
      device->GetMTLDevice(), info, lod_bias ? std::clamp(desc.MipLODBias + lod_bias, -16.0f, 15.99f) : desc.MipLODBias,
      nullptr,
      reduction == D3D11_FILTER_REDUCTION_TYPE_MINIMUM   ? SM50_SAMPLER_REDUCTION_MINIMUM
      : reduction == D3D11_FILTER_REDUCTION_TYPE_MAXIMUM ? SM50_SAMPLER_REDUCTION_MAXIMUM
                                                         : SM50_SAMPLER_REDUCTION_NONE
  );

  if (!sampler) {
    ERR("CreateSamplerState: failed to create sampler");
    return E_FAIL;
  }

  cache.emplace(*pSamplerDesc, std::make_unique<MTLD3D11SamplerState>(device, std::move(sampler), desc));
  cache.at(*pSamplerDesc)->QueryInterface(__uuidof(ID3D11SamplerState), (void **)ppSamplerState);

  return S_OK;
};

template <>
HRESULT
StateObjectCache<D3D11_BLEND_DESC1, IMTLD3D11BlendState>::CreateStateObject(
    const D3D11_BLEND_DESC1 *pBlendStateDesc,
    IMTLD3D11BlendState **ppBlendState) {
  std::lock_guard<mullion::mutex> lock(mutex_cache);
  InitReturnPtr(ppBlendState);

  if (!pBlendStateDesc)
    return E_INVALIDARG;
  // a logic operation applies to every target alike: with one on the first target, IndependentBlendEnable must be
  // FALSE (D3D11_BLEND_DESC1), and Windows refuses the state otherwise (Wine's test_logic_op)
  if (pBlendStateDesc->RenderTarget[0].LogicOpEnable && pBlendStateDesc->IndependentBlendEnable)
    return E_INVALIDARG;

  unsigned num_blend_target = pBlendStateDesc->IndependentBlendEnable ? 8 : 1;
  for (unsigned i = 0; i < num_blend_target; i++) {
    auto &blend_target = pBlendStateDesc->RenderTarget[i];
    if (blend_target.BlendEnable && blend_target.LogicOpEnable) {
      return E_INVALIDARG;
    }
  }

  if (!ppBlendState)
    return S_FALSE;

  D3D11_BLEND_DESC1 desc_normalized = *pBlendStateDesc;
  desc_normalized.AlphaToCoverageEnable =
      bool(desc_normalized.AlphaToCoverageEnable);
  desc_normalized.IndependentBlendEnable =
      bool(desc_normalized.IndependentBlendEnable);
  // disabled equations use the defaults, and target 0 supplies non-independent targets (D3D11.3 17.1)
  for (unsigned i = 0; i < std::size(desc_normalized.RenderTarget); i++) {
    auto &target = desc_normalized.RenderTarget[i];
    target.BlendEnable = bool(target.BlendEnable);
    target.LogicOpEnable = bool(target.LogicOpEnable);
    if (!target.BlendEnable) {
      target.SrcBlend = kDefaultRenderTargetBlendDesc.SrcBlend;
      target.DestBlend = kDefaultRenderTargetBlendDesc.DestBlend;
      target.BlendOp = kDefaultRenderTargetBlendDesc.BlendOp;
      target.SrcBlendAlpha = kDefaultRenderTargetBlendDesc.SrcBlendAlpha;
      target.DestBlendAlpha = kDefaultRenderTargetBlendDesc.DestBlendAlpha;
      target.BlendOpAlpha = kDefaultRenderTargetBlendDesc.BlendOpAlpha;
    }
    if (!target.LogicOpEnable)
      target.LogicOp = kDefaultRenderTargetBlendDesc.LogicOp;
    if (i && !desc_normalized.IndependentBlendEnable)
      target = desc_normalized.RenderTarget[0];
  }

  if (cache.contains(desc_normalized)) {
    cache.at(desc_normalized)->QueryInterface(IID_PPV_ARGS(ppBlendState));
    return S_OK;
  }

  cache.emplace(desc_normalized,
                std::make_unique<MTLD3D11BlendState>(device, desc_normalized));
  cache.at(desc_normalized)->QueryInterface(IID_PPV_ARGS(ppBlendState));

  return S_OK;
}

} // namespace mullion
