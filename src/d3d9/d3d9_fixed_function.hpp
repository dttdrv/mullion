// Direct3D 9's fixed-function transform for the vertex formats this build draws, expressed as the shaders and vertex
// layouts the D3D11 core takes so a draw goes down the same road a D3D11 draw does:
//
//  * a vertex the device transforms (D3DFVF_XYZ), whose position is a row vector the device's world, view and
//    projection matrices take to a clip position — v' = v * World * View * Projection, D3D9's order and convention —
//    which the rasterizer divides by w and maps through the viewport (Microsoft Learn, "Transforms");
//  * a vertex already in screen space (D3DFVF_XYZRHW, whose w is 1/rhw), which the shader maps through the viewport
//    itself, since that position is already past the divide.
//
// Both carry a vertex colour and, when the draw samples a texture, the stage's texture coordinates. The rasterizer,
// depth and blend states a draw runs under are the device's render state (d3d9_state.hpp), and the texture stage's
// operation is the constants its pixel shader reads (d3d9_texture.hpp).
#pragma once
#include "d3d9_common.hpp"
#include "d3d9_constants.hpp"
#include <array>
#include <map>
#include <optional>
#include <span>
#include <unordered_map>

namespace mullion::d3d9 {

struct PreTransformedVertex {
  float x, y, z, rhw;
  D3DCOLOR colour;
};

// a vertex that carries the stage's texture coordinates as well (D3DFVF_TEX1, two of them: D3D9's default coordinate
// size)
struct PreTransformedTexturedVertex {
  float x, y, z, rhw;
  D3DCOLOR colour;
  float u, v;
};

inline constexpr UINT kMaxTexcoords = D3DFVF_TEX8 >> D3DFVF_TEXCOUNT_SHIFT;

// texture widths are encoded out of order in two bits per set.
constexpr UINT
fvf_texcoord_width(DWORD fvf, UINT set = 0) {
  if (set >= kMaxTexcoords || set >= ((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT))
    return 0;
  switch ((fvf >> (16 + set * 2)) & 3) {
  case D3DFVF_TEXTUREFORMAT1:
    return 1;
  case D3DFVF_TEXTUREFORMAT3:
    return 3;
  case D3DFVF_TEXTUREFORMAT4:
    return 4;
  default:
    return 2;
  }
}

inline constexpr UINT kPreTransformedStride = sizeof(PreTransformedVertex);
inline constexpr UINT kPreTransformedTexturedStride = sizeof(PreTransformedTexturedVertex);
// D3DFVF_XYZRHW | D3DFVF_DIFFUSE: the format this build transforms, and the same one with a texture coordinate set
inline constexpr DWORD kPreTransformedFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
inline constexpr DWORD kPreTransformedTexturedFVF = kPreTransformedFVF | D3DFVF_TEX1;

// the same two families with D3DFVF_SPECULAR, which the eight-stage combiner's pixel shader reads as COLOR1 for the
// D3DTA_SPECULAR argument and adds to the colour after blending while D3DRS_SPECULARENABLE is on (Microsoft Learn,
// "Texture Blending: the specular argument"). the specular DWORD sits between the diffuse and the coordinates
struct PreTransformedSpecVertex {
  float x, y, z, rhw;
  D3DCOLOR colour;
  D3DCOLOR specular;
};

struct PreTransformedSpecTexturedVertex {
  float x, y, z, rhw;
  D3DCOLOR colour;
  D3DCOLOR specular;
  float u, v;
};

inline constexpr UINT kPreTransformedSpecStride = sizeof(PreTransformedSpecVertex);
inline constexpr UINT kPreTransformedSpecTexturedStride = sizeof(PreTransformedSpecTexturedVertex);
inline constexpr DWORD kPreTransformedSpecFVF = kPreTransformedFVF | D3DFVF_SPECULAR;
inline constexpr DWORD kPreTransformedSpecTexturedFVF = kPreTransformedSpecFVF | D3DFVF_TEX1;

// a vertex the device transforms: its position is in the space the world matrix reads, and the device's matrices take
// it to the clip position the rasterizer divides and maps through the viewport (D3DFVF_XYZ, D3DFVF_XYZ | D3DFVF_TEX1)
struct TransformedTexturedVertex {
  float x, y, z;
  D3DCOLOR colour;
  float u, v;
};

// D3DFVF_XYZ alone: position with the material/default diffuse (Wine device.c test_pinned_buffers)
inline constexpr DWORD kPositionFVF = D3DFVF_XYZ;
inline constexpr UINT kTransformedTexturedStride = sizeof(TransformedTexturedVertex);
inline constexpr DWORD kTransformedFVF = D3DFVF_XYZ | D3DFVF_DIFFUSE;
inline constexpr DWORD kTransformedTexturedFVF = kTransformedFVF | D3DFVF_TEX1;
inline constexpr DWORD kTransformedTexNoDiffuseFVF = D3DFVF_XYZ | D3DFVF_TEX1;
inline constexpr UINT kTransformedTexNoDiffuseStride = 12 + 8;
inline constexpr DWORD kPreTransformedTexNoDiffuseFVF = D3DFVF_XYZRHW | D3DFVF_TEX1;
inline constexpr UINT kPreTransformedTexNoDiffuseStride = 16 + 8;

// the two transformed families with D3DFVF_SPECULAR, for the same reason as the pre-transformed ones
struct TransformedSpecVertex {
  float x, y, z;
  D3DCOLOR colour;
  D3DCOLOR specular;
};

struct TransformedSpecTexturedVertex {
  float x, y, z;
  D3DCOLOR colour;
  D3DCOLOR specular;
  float u, v;
};

inline constexpr UINT kTransformedSpecStride = sizeof(TransformedSpecVertex);
inline constexpr UINT kTransformedSpecTexturedStride = sizeof(TransformedSpecTexturedVertex);
inline constexpr DWORD kTransformedSpecFVF = kTransformedFVF | D3DFVF_SPECULAR;
inline constexpr DWORD kTransformedSpecTexturedFVF = kTransformedSpecFVF | D3DFVF_TEX1;

// a vertex the device transforms and lights: its normal is in the space the world matrix reads, and the lit vertex
// shader turns it by the inverse transpose of that matrix (D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE,
// with or without one set of texture coordinates). D3DFVF_NORMAL's three floats come straight after the position,
// which is the order D3DFVF_XYZ's and D3DFVF_NORMAL's masks put them in
struct LitVertex {
  float x, y, z;
  float nx, ny, nz;
  D3DCOLOR colour;
};

struct LitTexturedVertex {
  float x, y, z;
  float nx, ny, nz;
  D3DCOLOR colour;
  float u, v;
};

inline constexpr UINT kLitStride = sizeof(LitVertex);
inline constexpr UINT kLitTexturedStride = sizeof(LitTexturedVertex);
inline constexpr DWORD kLitFVF = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE;
inline constexpr DWORD kLitTexturedFVF = kLitFVF | D3DFVF_TEX1;
// Wine visual.c test_specular_lighting: D3DFVF_XYZ | D3DFVF_NORMAL with no DIFFUSE — D3D9 uses opaque white
inline constexpr DWORD kLitNoDiffuseFVF = D3DFVF_XYZ | D3DFVF_NORMAL;
inline constexpr DWORD kLitNoDiffuseTexturedFVF = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1;
inline constexpr UINT kLitNoDiffuseStride = 24;          // float3 position + float3 normal
inline constexpr UINT kLitNoDiffuseTexturedStride = 32; // + float2 texcoord
// a lit format with no normal: D3D9 shades only the ambient and emissive terms, and the vertex's colours are the
// material sources (D3DRS_*MATERIALSOURCE). Wine visual.c test_color_vertex.
inline constexpr DWORD kLitNoNormalSpecularFVF = D3DFVF_XYZ | D3DFVF_SPECULAR;
inline constexpr UINT kLitNoNormalSpecularStride = 16;

// what a textured draw binds beside its geometry: the texture stage's operation (d3d9_texture.hpp's constants) and what
// it samples. a stage with no texture bound samples one white texel, since D3D9 leaves the value of a texture argument
// whose stage is processed without a texture undefined and white is what a blend with nothing in it leaves.
struct FixedFunctionSampling {
  ID3D11ShaderResourceView *texture = nullptr;
  ID3D11SamplerState *sampler = nullptr;
  ID3D11ShaderResourceView *texture1 = nullptr;
  ID3D11SamplerState *sampler1 = nullptr;
  UINT32 ops[4] = {};
  UINT32 args[4] = {};
  UINT32 ops1[4] = {};
  UINT32 args1[4] = {};
  float factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  bool stage1 = false;
  bool transform0 = false;
  float tex0[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  // stage 1's D3DTSS_TEXTURETRANSFORMFLAGS (0 disabled, 2..4 COUNT2..COUNT4, 256 the PROJECTED bit) and matrix
  UINT32 transform1 = 0;
  float tex1[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  // what each stage samples (x: 0 a 2D texture, 1 a cube, 2 a volume), which picks the sampling instruction: a cube's
  // coordinate is a direction and a volume's a point in its box, so neither is read through the 2D declaration
  UINT32 dims[2][4] = {};
};

struct LightConstants;

// the eight-stage combiner's drive (d3d9_ff_eight_stage_shaders.hpp): the stages' operations, arguments and texture
// matrices, the texture factor, the fog, the alpha test and the specular add, as one constant buffer of exactly the
// size the eight-stage pixel shader declares at b0. every operation and argument stays the raw D3D9 value it was set
// with, and the shader decodes modifiers itself (tests/d3d9/fixed_function_shaders.cpp).
struct FixedFunctionSampling8 {
  UINT32 ops[8][4] = {};
  UINT32 args[8][4] = {};
  UINT32 args0[8][4] = {};
  float constants8[8][4] = {};
  float factor[4] = {};
  float fog[4] = {};
  float fogcolor[4] = {};
  UINT32 alpha[4] = {};
  UINT32 misc[4] = {};
  float tex[8][16] = {};
  // what each stage samples (x: 0 a 2D texture, 1 a cube, 2 a volume), as d3d9_ff_eight_stage_shaders.hpp reads it
  UINT32 dims[8][4] = {};
  FogCoordinate fog_coordinate;
  float unused = 0.0f;
};

static_assert(offsetof(FixedFunctionSampling8, tex) == 37 * 16, "the board the eight-stage pixel shader reads");
static_assert(offsetof(FixedFunctionSampling8, fog_coordinate) == 77 * 16 && sizeof(FixedFunctionSampling8) == 78 * 16,
              "exactly what the eight-stage pixel shader declares at b0");

// the draw-time caddy of an eight-stage draw: the shader's board and the binding outside it, which must never sit in
// the constant buffer itself
struct FixedFunctionEightStage {
  FixedFunctionSampling8 board;

  // the eight stages' views and samplers, all non-null: a stage with no texture bound gets the device's white texel
  ID3D11ShaderResourceView *views[8] = {};
  ID3D11SamplerState *samplers[8] = {};
  // which pixel combination the draw reads: the FVF carries texture coordinates, D3DFVF_SPECULAR (COLOR1 data), or is lit
  bool textured = false;
  bool vertex_specular = false;
  bool lit = false;
};

// a D3DCOLOR supplies three normalized weights in one word, with or without a palette index element.
struct BlendWeights {
  BYTE type = D3DDECLTYPE_UNUSED;
  UINT
  count() const {
    if (type == D3DDECLTYPE_UNUSED)
      return 0;
    return type == D3DDECLTYPE_D3DCOLOR ? 3 : type - D3DDECLTYPE_FLOAT1 + 1;
  }
  // the generated-coordinate shader reads a constant float4 zero when no weights are supplied.
  BYTE
  input() const {
    return type == D3DDECLTYPE_UNUSED ? D3DDECLTYPE_FLOAT4 : type;
  }
};

// what a draw's fixed-function stages pass between them besides COLOR0. a coordinate follows COLOR1 where there is one
enum class FixedInputs { Coordinate, CoordinatePair, Specular, Generated };

// what one fixed-function draw is, as the pipeline needs it to bind: the viewport it is placed and clipped by, the stage
// it samples and the two constants a transformed or lit vertex reads -- which between them pick the shader and layout.
// The draw path works this out from the device state (d3d9_device_draw.cpp); nothing here is D3D11 state.
struct TextureCoordinates;

struct FixedFunctionDraw {
  TextureCoordinates *coordinates = nullptr;
  D3DVIEWPORT9 viewport{};
  // D3DSHADE_FLAT takes one vertex's colour for the whole triangle
  bool flat_shaded = false;
  // the FVF the draw came from, or 0 for a vertex declaration: it picks the lit format's colour inputs
  DWORD fvf = 0;
  // a game pixel shader is bound over this draw (its TEXCOORD0 reads the FVF's coordinate, not the fixed-function fill)
  bool user_pixel = false;
  // the texture stage a format with texture coordinates draws through, or null for one without (or for a stage whose
  // first colour argument is the texture and which has none, which is not processed at all)
  const FixedFunctionSampling *sampling = nullptr;
  // the eight-stage combiner's board a draw needs more than the two stages the extended shader carries takes, or null
  // for a draw that goes through the two-stage paths above
  const FixedFunctionEightStage *eight_stage = nullptr;
  // view * projection after palette blending, world * view * projection otherwise. null for screen space.
  const float *projection = nullptr;
  // what a lit format's vertex colour is computed from, or null for a format with no normal (d3d9_lights.hpp)
  const LightConstants *lighting = nullptr;
  // the vertex goes through a lighting shader, which writes the specular before the texture coordinates
  bool lit = false;
  // D3D9's six user clip planes in clip space, a disabled one zero, for a vertex the device transforms while
  // D3DRS_CLIPPLANEENABLE names any; null draws unclipped (a vertex already in screen space is never clipped by them)
  const float *clip_planes = nullptr;
  bool fog_enabled = false;
  float fog_start = 0.0f;
  float fog_end = 1.0f;
  float fog_density = 1.0f;
  // D3DFOG_NONE, LINEAR, EXP or EXP2: the extended pixel shader reads it in the alpha constant's w
  DWORD fog_table_mode = D3DFOG_NONE;
  FogCoordinate fog_coordinate;
  float fog_color[4] = {};
  bool alpha_test = false;
  DWORD alpha_func = D3DCMP_ALWAYS;
  DWORD alpha_ref = 0;
  // D3DRS_SPECULARENABLE on a lit draw: the lighting's specular sum (the lit vertex shader's COLOR1) is added to the
  // colour after the last blend stage, unclamped (Microsoft Learn, D3DRS_SPECULARENABLE)
  bool spec_add = false;
  // indexed layouts carry a DWORD of matrix indices even with indexed blending switched off.
  enum class Blend { Weights, SkipIndices, Indexed };
  Blend blend = Blend::Weights;
  BlendWeights blend_weights;
  UINT blend_active = 0;
  std::span<const D3DMATRIX> blend_worlds;
  std::span<const D3DMATRIX> blend_normals;
  // two-stage inputs select independent coordinate sets in the source vertex.
  std::optional<std::array<UINT, 2>> uv_pair;
  // the FVF carries D3DFVF_DIFFUSE, which moves the texture coordinate after the colour in the no-diffuse layouts
  bool diffuse = false;
};

class FixedFunctionPipeline {
public:
  // whether the fixed-function path of this build transforms a vertex format, whether the device transforms its
  // vertices (rather than their being in screen space already), whether they are lit (D3DFVF_NORMAL, whose normals the
  // lighting reads), whether they carry texture coordinates, and how many bytes one of them takes
  static bool supports(DWORD fvf);
  static bool
  transformed(DWORD fvf) {
    return fvf && (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW;
  }
  static UINT blend_slots(DWORD fvf);
  static bool blend_indices(DWORD fvf) {
    return (fvf & (D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR)) != 0;
  }
  static bool
  packed_weights(DWORD fvf) {
    return (fvf & D3DFVF_LASTBETA_D3DCOLOR) && (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZB2;
  }
  static BlendWeights
  blend_weights(DWORD fvf, UINT words) {
    if (!words)
      return {};
    if (packed_weights(fvf))
      return {D3DDECLTYPE_D3DCOLOR};
    return {BYTE(D3DDECLTYPE_FLOAT1 + words - 1)};
  }
  static bool
  lit(DWORD fvf) {
    // a position without normals still receives the ambient and emissive terms.
    return (fvf & D3DFVF_NORMAL) || (fvf & ~(D3DFVF_DIFFUSE | D3DFVF_SPECULAR | 0x70000u)) == D3DFVF_XYZ;
  }
  static bool
  textured(DWORD fvf) {
    return fvf & D3DFVF_TEXCOUNT_MASK;
  }
  static UINT stride(DWORD fvf);
  // an unlit transformed format with multiple two-component coordinate sets
  static bool pair_format(DWORD fvf);

  HRESULT bind(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw);
  HRESULT bind_pixel(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw);
  HRESULT white_view(ID3D11Device *device, ID3D11ShaderResourceView *&view);
  HRESULT colour_pixel_shader(ID3D11Device *device, bool flat, bool extra, ID3D11PixelShader *&shader);
  HRESULT bind_stage_constants(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw);

  // the pixel stage's textures or samplers were bound by another path, or are other objects now
  void
  forget_textures() {
    bound_textures_.reset();
  }

private:
  struct Vertex {
    ComPtr<ID3D11VertexShader> shader;
    ComPtr<ID3D11InputLayout> layout[2];

    HRESULT create(
        ID3D11Device *device, const void *code, size_t size, std::span<const D3D11_INPUT_ELEMENT_DESC> input,
        bool diffuse
    );
  };
  struct Pixel {
    ComPtr<ID3D11PixelShader> variants[2];
    HRESULT get(ID3D11Device *device, bool flat, std::span<const unsigned char> smooth_code,
                std::span<const unsigned char> flat_code, ID3D11PixelShader *&shader);
  };

  HRESULT
  select_vertex(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw, Vertex *&vertex);
  HRESULT select_pixel(ID3D11Device *device, const FixedFunctionDraw &draw, bool extra, ID3D11PixelShader *&shader);
  HRESULT bind_textures(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw, bool extra);
  HRESULT bind_transform(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw);

  ComPtr<ID3D11Buffer> defaults_;
  std::unordered_map<DWORD, Vertex> texgen_[2];
  Pixel generated_texture_;
  std::map<std::array<UINT, 2>, Vertex> uv_pairs_;
  Vertex pre_[2], transform_vs_[2], transformed_user_, volume_[2], lit_[2], no_normal_[4];
  Vertex clipped_transform_[2], clipped_lit_[2];
  Vertex pre_spec_[2], transform_spec_[2], extended_pre_, extended_transform_, transform_u1_;
  Vertex clipped_spec_[2], clipped_extended_[2], lit_spec_[2], clipped_lit_spec_[2];
  Vertex wide_[3][2];
  Vertex blend_[static_cast<UINT>(FixedFunctionDraw::Blend::Indexed) + 1][D3DDECLTYPE_D3DCOLOR + 1][4];

  Pixel colour_, texture_, extended_colour_, extended_texture_, spec_colour_, spec_texture_, pair_texture_;
  Pixel eight_[2][2];

  ConstantBlock viewport_, transform_, clip_planes_, lighting_, blend_constants_, palette_, normals_, coordinates_,
      stage_, stage8_;
  ComPtr<ID3D11ShaderResourceView> white_view_;

  // what the last draw bound. the pointers are only compared, and forget_textures comes before any of them is released
  struct Textures {
    // the bytecode puts 2D, cube and volume textures in consecutive banks of eight registers
    static constexpr UINT kBank = std::extent_v<decltype(FixedFunctionEightStage::views)>;
    std::array<ID3D11ShaderResourceView *, 3 * kBank> views{};
    std::array<ID3D11SamplerState *, kBank> samplers{};
    UINT view_count = 1, sampler_count = 0;
    bool operator==(const Textures &) const = default;
  };
  std::optional<Textures> bound_textures_;
};

} // namespace mullion::d3d9
