#pragma once
#include "d3d9_common.hpp"
#include <array>
#include <bit>
#include <bitset>
#include <limits>
#include <unordered_map>

namespace mullion::d3d9 {

class RenderState {
public:
  enum class Binding { Targets, Viewport, Rasterizer, DepthStencil, Blend, Count };

  struct Default {
    D3DRENDERSTATETYPE state;
    DWORD initial;
  };
  static constexpr DWORD one = std::bit_cast<DWORD>(1.0f);
  // the SDK numbers have holes. state blocks enumerate the same entries that initialise the device.
  static constexpr Default defaults[] = {
      {D3DRS_ZENABLE, FALSE},
      {D3DRS_FILLMODE, D3DFILL_SOLID},
      {D3DRS_SHADEMODE, D3DSHADE_GOURAUD},
      {D3DRS_ZWRITEENABLE, TRUE},
      {D3DRS_ALPHATESTENABLE, FALSE},
      {D3DRS_LASTPIXEL, TRUE},
      {D3DRS_SRCBLEND, D3DBLEND_ONE},
      {D3DRS_DESTBLEND, D3DBLEND_ZERO},
      {D3DRS_CULLMODE, D3DCULL_CCW},
      {D3DRS_ZFUNC, D3DCMP_LESSEQUAL},
      {D3DRS_ALPHAREF, 0},
      {D3DRS_ALPHAFUNC, D3DCMP_ALWAYS},
      {D3DRS_DITHERENABLE, 0},
      {D3DRS_ALPHABLENDENABLE, FALSE},
      {D3DRS_FOGENABLE, FALSE},
      {D3DRS_SPECULARENABLE, FALSE},
      {D3DRS_FOGCOLOR, 0},
      {D3DRS_FOGTABLEMODE, D3DFOG_NONE},
      {D3DRS_FOGSTART, 0},
      {D3DRS_FOGEND, one},
      {D3DRS_FOGDENSITY, one},
      {D3DRS_RANGEFOGENABLE, FALSE},
      {D3DRS_STENCILENABLE, FALSE},
      {D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP},
      {D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP},
      {D3DRS_STENCILPASS, D3DSTENCILOP_KEEP},
      {D3DRS_STENCILFUNC, D3DCMP_ALWAYS},
      {D3DRS_STENCILREF, 0},
      {D3DRS_STENCILMASK, 0xFFFFFFFF},
      {D3DRS_STENCILWRITEMASK, 0xFFFFFFFF},
      {D3DRS_TEXTUREFACTOR, 0xFFFFFFFF},
      {D3DRS_WRAP0, 0},
      {D3DRS_WRAP1, 0},
      {D3DRS_WRAP2, 0},
      {D3DRS_WRAP3, 0},
      {D3DRS_WRAP4, 0},
      {D3DRS_WRAP5, 0},
      {D3DRS_WRAP6, 0},
      {D3DRS_WRAP7, 0},
      {D3DRS_CLIPPING, TRUE},
      {D3DRS_LIGHTING, TRUE},
      {D3DRS_AMBIENT, 0},
      {D3DRS_FOGVERTEXMODE, D3DFOG_NONE},
      {D3DRS_COLORVERTEX, TRUE},
      {D3DRS_LOCALVIEWER, TRUE},
      {D3DRS_NORMALIZENORMALS, FALSE},
      {D3DRS_DIFFUSEMATERIALSOURCE, D3DMCS_COLOR1},
      {D3DRS_SPECULARMATERIALSOURCE, D3DMCS_COLOR2},
      {D3DRS_AMBIENTMATERIALSOURCE, D3DMCS_MATERIAL},
      {D3DRS_EMISSIVEMATERIALSOURCE, D3DMCS_MATERIAL},
      {D3DRS_VERTEXBLEND, D3DVBF_DISABLE},
      {D3DRS_CLIPPLANEENABLE, 0},
      {D3DRS_POINTSIZE, one},
      {D3DRS_POINTSIZE_MIN, one},
      {D3DRS_POINTSPRITEENABLE, 0},
      {D3DRS_POINTSCALEENABLE, 0},
      {D3DRS_POINTSCALE_A, one},
      {D3DRS_POINTSCALE_B, 0},
      {D3DRS_POINTSCALE_C, 0},
      {D3DRS_MULTISAMPLEANTIALIAS, TRUE},
      {D3DRS_MULTISAMPLEMASK, 0xFFFFFFFF},
      {D3DRS_PATCHEDGESTYLE, D3DPATCHEDGE_DISCRETE},
      {D3DRS_POINTSIZE_MAX, one},
      {D3DRS_INDEXEDVERTEXBLENDENABLE, FALSE},
      {D3DRS_COLORWRITEENABLE, 0xF},
      {D3DRS_TWEENFACTOR, 0},
      {D3DRS_BLENDOP, D3DBLENDOP_ADD},
      {D3DRS_POSITIONDEGREE, D3DDEGREE_CUBIC},
      {D3DRS_NORMALDEGREE, D3DDEGREE_LINEAR},
      {D3DRS_SCISSORTESTENABLE, FALSE},
      {D3DRS_SLOPESCALEDEPTHBIAS, 0},
      {D3DRS_ANTIALIASEDLINEENABLE, 0},
      {D3DRS_MINTESSELLATIONLEVEL, one},
      {D3DRS_MAXTESSELLATIONLEVEL, one},
      {D3DRS_ADAPTIVETESS_X, 0},
      {D3DRS_ADAPTIVETESS_Y, 0},
      {D3DRS_ADAPTIVETESS_Z, one},
      {D3DRS_ADAPTIVETESS_W, 0},
      {D3DRS_ENABLEADAPTIVETESSELLATION, 0},
      {D3DRS_TWOSIDEDSTENCILMODE, 0},
      {D3DRS_CCW_STENCILFAIL, D3DSTENCILOP_KEEP},
      {D3DRS_CCW_STENCILZFAIL, D3DSTENCILOP_KEEP},
      {D3DRS_CCW_STENCILPASS, D3DSTENCILOP_KEEP},
      {D3DRS_CCW_STENCILFUNC, D3DCMP_ALWAYS},
      {D3DRS_COLORWRITEENABLE1, 0xF},
      {D3DRS_COLORWRITEENABLE2, 0xF},
      {D3DRS_COLORWRITEENABLE3, 0xF},
      {D3DRS_BLENDFACTOR, 0xFFFFFFFF},
      {D3DRS_SRGBWRITEENABLE, 0},
      {D3DRS_DEPTHBIAS, 0},
      {D3DRS_WRAP8, 0},
      {D3DRS_WRAP9, 0},
      {D3DRS_WRAP10, 0},
      {D3DRS_WRAP11, 0},
      {D3DRS_WRAP12, 0},
      {D3DRS_WRAP13, 0},
      {D3DRS_WRAP14, 0},
      {D3DRS_WRAP15, 0},
      {D3DRS_SEPARATEALPHABLENDENABLE, 0},
      {D3DRS_SRCBLENDALPHA, D3DBLEND_ONE},
      {D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO},
      {D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD},
  };

  HRESULT set(D3DRENDERSTATETYPE state, DWORD value);
  HRESULT get(D3DRENDERSTATETYPE state, DWORD *out) const;
  HRESULT apply(ID3D11Device *device, ID3D11DeviceContext *context);
  bool changed() const { return dirty_.any(); }
  bool changed(Binding binding) const { return dirty_[size_t(binding)]; }
  void invalidate(Binding binding) { dirty_.set(size_t(binding)); }
  void invalidate() { dirty_.set(); }

  bool flat_shaded() const { return value(D3DRS_SHADEMODE) == D3DSHADE_FLAT; }
  bool point_fill() const { return value(D3DRS_FILLMODE) == D3DFILL_POINT; }
  DWORD texture_factor() const { return value(D3DRS_TEXTUREFACTOR); }
  bool alpha_test_enabled() const { return value(D3DRS_ALPHATESTENABLE) != FALSE; }
  DWORD alpha_func() const { return value(D3DRS_ALPHAFUNC); }
  DWORD alpha_ref() const { return value(D3DRS_ALPHAREF); }
  bool scissor_test_enabled() const { return value(D3DRS_SCISSORTESTENABLE) != FALSE; }
  bool lighting_enabled() const { return value(D3DRS_LIGHTING) != FALSE; }
  bool specular_enabled() const { return value(D3DRS_SPECULARENABLE) != FALSE; }
  bool local_viewer() const { return value(D3DRS_LOCALVIEWER) != FALSE; }
  bool normalize_normals() const { return value(D3DRS_NORMALIZENORMALS) != FALSE; }
  bool colour_vertex() const { return value(D3DRS_COLORVERTEX) != FALSE; }
  DWORD ambient() const { return value(D3DRS_AMBIENT); }
  DWORD diffuse_source() const { return value(D3DRS_DIFFUSEMATERIALSOURCE); }
  DWORD ambient_source() const { return value(D3DRS_AMBIENTMATERIALSOURCE); }
  DWORD emissive_source() const { return value(D3DRS_EMISSIVEMATERIALSOURCE); }
  DWORD specular_source() const { return value(D3DRS_SPECULARMATERIALSOURCE); }
  DWORD stencil_ref() const { return value(D3DRS_STENCILREF); }
  bool fog_enabled() const { return value(D3DRS_FOGENABLE) != FALSE; }
  DWORD fog_table_mode() const { return value(D3DRS_FOGTABLEMODE); }
  DWORD fog_vertex_mode() const { return value(D3DRS_FOGVERTEXMODE); }
  bool range_fog() const { return value(D3DRS_RANGEFOGENABLE) != FALSE; }
  DWORD fog_color() const { return value(D3DRS_FOGCOLOR); }
  float fog_start() const { return std::bit_cast<float>(value(D3DRS_FOGSTART)); }
  float fog_end() const { return std::bit_cast<float>(value(D3DRS_FOGEND)); }
  // what linear fog multiplies its distance from the end by. a start at the end is a step there
  float fog_scale() const {
    return fog_end() == fog_start() ? std::numeric_limits<float>::max() : 1.0f / (fog_end() - fog_start());
  }
  float fog_density() const { return std::bit_cast<float>(value(D3DRS_FOGDENSITY)); }
  DWORD vertex_blend() const { return value(D3DRS_VERTEXBLEND); }
  bool indexed_blending() const {
    return value(D3DRS_INDEXEDVERTEXBLENDENABLE) && vertex_blend() != D3DVBF_DISABLE && vertex_blend() != D3DVBF_TWEENING;
  }
  float tween_factor() const { return std::bit_cast<float>(value(D3DRS_TWEENFACTOR)); }
  DWORD tween_factor_bits() const { return value(D3DRS_TWEENFACTOR); }
  DWORD clip_plane_enable() const { return value(D3DRS_CLIPPLANEENABLE) & 0x3F; }
  bool srgb_write() const { return value(D3DRS_SRGBWRITEENABLE) != FALSE; }
  // the depth a D3DRS_DEPTHBIAS of 1 is in steps of the bound depth buffer (2^16 for D16, 2^24 for D24, 2^23 for a
  // float one, as DXVK's GetDepthBufferRValue)
  void set_depth_bias_scale(float scale) {
    if (depth_bias_scale_ != scale) {
      depth_bias_scale_ = scale;
      invalidate(Binding::Rasterizer);
    }
  }
  // alpha makes coverage where there are samples to cover
  void set_multisampled(bool multisampled) {
    if (multisampled_ != multisampled) {
      multisampled_ = multisampled;
      invalidate(Binding::Blend);
    }
  }
  void set_depth_clip(bool enabled) {
    if (depth_clip_ != enabled) {
      depth_clip_ = enabled;
      invalidate(Binding::Rasterizer);
    }
  }

private:
  // slot zero is reserved for invalid state numbers.
  static constexpr auto slots = [] {
    static_assert(std::size(defaults) <= UINT8_MAX);
    std::array<uint8_t, D3DRS_BLENDOPALPHA + 1> result{};
    for (size_t i = 0; i < std::size(defaults); ++i)
      result[defaults[i].state] = uint8_t(i + 1);
    return result;
  }();
  static constexpr auto initial = [] {
    std::array<DWORD, std::size(defaults) + 1> result{};
    for (size_t i = 0; i < std::size(defaults); ++i)
      result[i + 1] = defaults[i].initial;
    return result;
  }();

  static bool usable_value(D3DRENDERSTATETYPE state, DWORD value);
  DWORD value(D3DRENDERSTATETYPE state) const { return values_[slots[state]]; }

  std::array<DWORD, std::size(defaults) + 1> values_ = initial;
  std::bitset<size_t(Binding::Count)> dirty_{~0ULL};
  bool depth_clip_ = true;
  bool multisampled_ = false;
  float depth_bias_scale_ = 16777216.0f;
  // the D3D11 object of each combination of values drawn with, so a draw that returns to one only binds it. the D3D11
  // device keeps each state it made but fails past D3D11_REQ_RASTERIZER_OBJECT_COUNT_PER_DEVICE referenced ones, which
  // an animated depth bias reaches: these are not references
  template <typename Object, size_t Values>
  using Objects = std::unordered_map<std::array<DWORD, Values>, Object *, FixedKeyHash<std::array<DWORD, Values>>>;
  Objects<ID3D11RasterizerState, 6> rasterizers_;
  Objects<ID3D11DepthStencilState, 15> depth_stencils_;
  Objects<ID3D11BlendState, 14> blends_;
};

} // namespace mullion::d3d9
