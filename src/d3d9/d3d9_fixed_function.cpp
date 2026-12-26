#include "d3d9_fixed_function.hpp"
#include "d3d9_clip_blit_shaders.hpp"
#include "d3d9_dxbc.hpp"
#include "d3d9_fixed_function_shaders.hpp"
#include "d3d9_ff_eight_stage_shaders.hpp"
#include "d3d9_ff_extended_shaders.hpp"
#include "d3d9_ff_ext_vs_shaders.hpp"
#include "d3d9_lights.hpp"
#include "d3d9_device_state.hpp"
#include "d3d9_lighting_shaders.hpp"
#include "d3d9_shader.hpp"
#include "d3d9_texgen_shaders.hpp"
#include "d3d9_transform_shaders.hpp"
#include "d3d9_transform_user_shader.hpp"
#include "d3d9_transform3d_shaders.hpp"
#include <algorithm>
#include <cstring>

namespace mullion::d3d9 {

namespace {

// the vertex shader's input: the position and the vertex colour, which D3DFVF_XYZRHW | D3DFVF_DIFFUSE is
const D3D11_INPUT_ELEMENT_DESC kPreTransformedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// a vertex the device transforms reads its position and colour, and the textured one the stage's coordinates: the
// transform shaders take three floats of position and two of texture coordinate, which is what D3DFVF_XYZ and
// D3DFVF_TEX1's default of two coordinates are
const D3D11_INPUT_ELEMENT_DESC kTransformedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

const D3D11_INPUT_ELEMENT_DESC kTransformedTexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// a one-component D3DTSS_TEXCOORDINDEX declaration (D3DFVF_TEXCOORDSIZE1) is still a device-transformed XYZ vertex;
// its v is D3D9's fill 1, which the gather supplies, and its w is 0, so the U1 shader writes (u, 1, 0, 0)
const D3D11_INPUT_ELEMENT_DESC kTransformedU1TexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// a volume stage's coordinate has a third component that selects the slice; the transform's volume shader carries it
// through, and these are its layouts with and without D3DFVF_DIFFUSE between the position and the coordinate
const D3D11_INPUT_ELEMENT_DESC kTransformed3dTexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

const D3D11_INPUT_ELEMENT_DESC kTransformed3dDiffuseTexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// the same with the stage's texture coordinates, which D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1 is
const D3D11_INPUT_ELEMENT_DESC kPreTransformedTexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// a vertex the device transforms and lights: the normal comes straight after the position, which is the order
// D3DFVF_XYZ | D3DFVF_NORMAL puts them in, and the colour and the stage's coordinates after it
const D3D11_INPUT_ELEMENT_DESC kLitLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// the pre-transformed and transformed families with D3DFVF_SPECULAR, which the eight-stage combiner reads as COLOR1.
// the specular DWORD sits straight after the diffuse, the order their FVF masks put them in, and the coordinates after
// both colours
const D3D11_INPUT_ELEMENT_DESC kPreSpecLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

const D3D11_INPUT_ELEMENT_DESC kPreSpecTexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

const D3D11_INPUT_ELEMENT_DESC kTransformSpecLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

const D3D11_INPUT_ELEMENT_DESC kTransformSpecTexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

const D3D11_INPUT_ELEMENT_DESC kLitTexturedLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// the normal-less lit formats: the colours the FVF carries, at the offsets D3DFVF_DIFFUSE and D3DFVF_SPECULAR put them
const D3D11_INPUT_ELEMENT_DESC kLitNoNormalLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
};
const D3D11_INPUT_ELEMENT_DESC kLitNoNormalDiffuseLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
};
const D3D11_INPUT_ELEMENT_DESC kLitNoNormalSpecularLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
};
const D3D11_INPUT_ELEMENT_DESC kLitNoNormalDiffuseSpecularLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

// the pixel shader's stage constants, as the shader declares them (d3d9_fixed_function_shaders.hpp)
struct StageConstants {
  UINT32 ops[4];
  UINT32 args[4];
  float factor[4];
};

struct StageConstantsExtended {
  UINT32 ops[4];
  UINT32 args[4];
  float factor[4];
  UINT32 ops1[4];
  UINT32 args1[4];
  float fog[4];
  float fogcolor[4];
  UINT32 alpha[4];
  float tex0[16];
  // stage 1's matrix and its D3DTSS_TEXTURETRANSFORMFLAGS (the extended two-stage shader applies each stage's own)
  float tex1[16];
  // x: D3DRS_SPECULARENABLE, the extended specular shaders' (the others leave it unread); y: texcoord count; z:
  // stage 0's matrix enabled; w: stage 1's flags (0 disabled, 2..4 COUNT2..COUNT4, 256 the PROJECTED bit)
  UINT32 misc[4];
  // per stage x: 0 a 2D texture, 1 a cube, 2 a volume, which is the sampling instruction the stage reads (the shader's
  // dims, d3d9_ff_extended_shaders.hpp)
  UINT32 dims[2][4];
};

void
fill_stage_constants(StageConstantsExtended &constants, const FixedFunctionDraw &draw, const FixedFunctionSampling *sampling) {
  if (sampling) {
    memcpy(constants.ops, sampling->ops, sizeof(constants.ops));
    memcpy(constants.args, sampling->args, sizeof(constants.args));
    memcpy(constants.factor, sampling->factor, sizeof(constants.factor));
    memcpy(constants.ops1, sampling->ops1, sizeof(constants.ops1));
    memcpy(constants.args1, sampling->args1, sizeof(constants.args1));
    memcpy(constants.tex0, sampling->tex0, sizeof(constants.tex0));
    memcpy(constants.tex1, sampling->tex1, sizeof(constants.tex1));
    memcpy(constants.dims, sampling->dims, sizeof(constants.dims));
  }
  constants.fog[0] = draw.fog_enabled ? 1.0f : 0.0f;
  constants.fog[1] = draw.fog_start;
  constants.fog[2] = draw.fog_end;
  constants.fog[3] = draw.fog_density;
  memcpy(constants.fogcolor, draw.fog_color, sizeof(constants.fogcolor));
  constants.alpha[0] = draw.alpha_test ? 1u : 0u;
  constants.alpha[1] = draw.alpha_func;
  constants.alpha[2] = draw.alpha_ref;
  constants.alpha[3] = draw.fog_table_mode;
  // x: the specular add, y: the declaration's texcoord component count (0 for a declaration draw, whose shader already
  // writes every component), z: whether stage 0's texture matrix is enabled (fixed_function_shaders.cpp's shade)
  const DWORD texcoord_format = (draw.fvf >> 16) & 3;
  constants.misc[0] = draw.spec_add ? 1u : 0u;
  constants.misc[1] = draw.fvf ? (texcoord_format == 1 ? 3u : texcoord_format == 2 ? 4u : texcoord_format == 3 ? 1u : 2u)
                                : 0u;
  constants.misc[2] = sampling && sampling->transform0 ? 1u : 0u;
  constants.misc[3] = sampling ? sampling->transform1 : 0u;
}

// a blended vertex: p' = sum(w_i * p * World_i) * View * Projection, the last weight being 1 minus the rest (Microsoft
// Learn, Vertex Blending). `active` is how many of the vertex's weights D3DRS_VERTEXBLEND applies: 0 is WORLD alone
// (D3DVBF_DISABLE, D3DVBF_0WEIGHTS, or a tween already baked into WORLD). One shader per count, so the count is not a
// constant the program has to branch on. indexed draws read their world palette at b1 independently of the view.
std::vector<DWORD>
blend_vertex_shader(UINT weights, UINT active, bool indexed) {
  using namespace dxbc;
  dxbc::Writer w(dxbc::Stage::Vertex);
  dxbc::SignatureElement position;
  position.semantic = "POSITION";
  position.reg = 0;
  position.mask = 0x7;
  w.input(position);
  dxbc::SignatureElement blend;
  blend.semantic = "BLENDWEIGHT";
  blend.reg = 1;
  blend.mask = (1u << weights) - 1;
  if (weights)
    w.input(blend);
  dxbc::SignatureElement colour;
  colour.semantic = "COLOR";
  colour.reg = 2;
  colour.mask = 0xF;
  w.input(colour);
  if (indexed)
    w.input({"BLENDINDICES", 0, 3, 0xF, D3D_NAME_UNDEFINED, D3D_REGISTER_COMPONENT_UINT32});
  dxbc::SignatureElement out_position;
  out_position.semantic = "SV_Position";
  out_position.reg = 0;
  out_position.mask = 0xF;
  out_position.system_value = D3D_NAME_POSITION;
  w.output(out_position);
  dxbc::SignatureElement out_colour;
  out_colour.semantic = "COLOR";
  out_colour.reg = 1;
  out_colour.mask = 0xF;
  w.output(out_colour);

  w.temps(indexed ? 5 : 4);
  w.declare_input(0, 0x7);
  if (weights)
    w.declare_input(1, (1u << weights) - 1);
  w.declare_input(2, 0xF);
  if (indexed)
    w.declare_input(3, 0xF);
  w.declare_output_siv(0, D3D_NAME_POSITION);
  w.declare_output(1);
  w.declare_constant_buffer(0, indexed ? 4 : 20);
  if (indexed) {
    w.declare_constant_buffer(1, std::extent_v<DeviceState::MatrixPalette> * 4);
    // the packed bytes index matrices, while DXBC addresses their four rows.
    w.instruction(D3D10_SB_OPCODE_ISHL, false,
                  {dxbc::dest_temp(4), dxbc::src_input(3), dxbc::src_immediate_int(2, 2, 2, 2)});
  }

  w.mov(dxbc::dest_temp(0, 0x7), dxbc::src_input(0));
  w.mov(dxbc::dest_temp(0, 0x8), dxbc::src_immediate(0, 0, 0, 1));

  // p' = p.x*row0 + p.y*row1 + p.z*row2 + p.w*row3. `matrix` 0..3 are the worlds, 4 is view*projection
  auto mul_matrix = [&](UINT source, UINT matrix, UINT dest) {
    w.mov(dxbc::dest_temp(dest), dxbc::src_immediate(0, 0, 0, 0));
    const DWORD component[4] = {0x00, 0x55, 0xAA, 0xFF};
    for (UINT row = 0; row < 4; row++) {
      auto values = !indexed ? dxbc::src_constant(0, matrix * 4 + row)
                  : matrix == 4 ? dxbc::src_constant(0, row)
                  : dxbc::src_constant_relative(1, row, 4, 0xE4, D3D10_SB_OPERAND_MODIFIER_NONE, matrix);
      w.instruction(D3D10_SB_OPCODE_MAD, false,
                    {dxbc::dest_temp(dest), dxbc::src_temp(source, component[row]), values, dxbc::src_temp(dest)});
    }
  };

  if (active == 0) {
    mul_matrix(0, 0, 1);
  } else {
    w.mov(dxbc::dest_temp(1), dxbc::src_immediate(0, 0, 0, 0));
    w.mov(dxbc::dest_temp(3, 0x1), dxbc::src_immediate(1, 0, 0, 0));
    for (UINT index = 0; index < active; index++) {
      const DWORD swizzle = index == 0 ? 0x00 : index == 1 ? 0x55 : 0xAA;
      mul_matrix(0, index, 2);
      w.instruction(
          D3D10_SB_OPCODE_MAD, false,
          {dxbc::dest_temp(1), dxbc::src_temp(2), dxbc::src_input(1, swizzle), dxbc::src_temp(1)}
      );
      w.instruction(
          D3D10_SB_OPCODE_ADD, false,
          {dxbc::dest_temp(3, 0x1), dxbc::src_temp(3, 0x00), dxbc::src_input(1, swizzle, D3D10_SB_OPERAND_MODIFIER_NEG)}
      );
    }
    // the weight the vertex does not carry: 1 minus the ones it does, applied to the next world matrix
    mul_matrix(0, active, 2);
    w.instruction(
        D3D10_SB_OPCODE_MAD, false,
        {dxbc::dest_temp(1), dxbc::src_temp(2), dxbc::src_temp(3, 0x00), dxbc::src_temp(1)}
    );
  }
  mul_matrix(1, 4, 2);
  w.mov(dxbc::dest_output(0), dxbc::src_temp(2));
  w.mov(dxbc::dest_output(1), dxbc::src_input(2));
  return w.container();
}

} // namespace

UINT
FixedFunctionPipeline::blend_slots(DWORD fvf) {
  const DWORD position = fvf & D3DFVF_POSITION_MASK;
  if (fvf & ~(D3DFVF_POSITION_MASK | D3DFVF_DIFFUSE | D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR))
    return 0;
  // LASTBETA_D3DCOLOR with XYZB2 packs its weights into a colour instead of a float.
  if ((fvf & D3DFVF_LASTBETA_D3DCOLOR) && (position == D3DFVF_XYZB2 || (fvf & D3DFVF_LASTBETA_UBYTE4)))
    return 0;
  if (position < D3DFVF_XYZB1 || position > (blend_indices(fvf) ? D3DFVF_XYZB4 : D3DFVF_XYZB3))
    return 0;
  return 1 + ((position - D3DFVF_XYZB1) >> 1);
}

bool
FixedFunctionPipeline::pair_format(DWORD fvf) {
  const UINT sets = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
  if (sets < 2 || sets > kMaxTexcoords)
    return false;
  for (UINT at = 0; at < sets; at++) {
    if (fvf_texcoord_width(fvf, at) != 2)
      return false;
  }
  const DWORD family = fvf & ~(D3DFVF_TEXCOUNT_MASK | 0xFFFF0000u);
  return family == D3DFVF_XYZ || family == (D3DFVF_XYZ | D3DFVF_DIFFUSE);
}

bool
FixedFunctionPipeline::supports(DWORD fvf) {
  if (blend_slots(fvf))
    return true;
  if (pair_format(fvf))
    return true;
  // D3DFVF_TEXCOORDSIZE*n* only changes the vertex's stride, not the shader or the layout: the families' coordinate
  // element reads the first two components at the same offset whatever the size, so every size 1..4 is supported
  // (0 is the default of two). a size the FVF does not declare leaves the family's own two-coordinate form
  const DWORD family = fvf & ~0x70000u;
  // only the three-component coordinate takes this path: the volume transform shader carries its slice, while the
  // other sizes keep the passthrough vertex shader's layout, which reads the components where the FVF puts them
  if (fvf_texcoord_width(fvf) == 3 &&
      (family == (kTransformedTexNoDiffuseFVF & ~0x70000u) || family == (kPreTransformedTexNoDiffuseFVF & ~0x70000u)))
    return true;
  // a one-component coordinate is the two-component family's vertex with its v left to the gather (Wine visual.c
  // texture_transform_flags_test's FLOAT1 declaration)
  const DWORD base = family & ~D3DFVF_TEXCOUNT_MASK;
  if (fvf_texcoord_width(fvf) == 1 && (base == D3DFVF_XYZ || base == (D3DFVF_XYZ | D3DFVF_DIFFUSE)))
    return true;
  return family == kPositionFVF || family == kPreTransformedFVF || family == kPreTransformedTexturedFVF ||
         family == kPreTransformedSpecFVF || family == kPreTransformedSpecTexturedFVF ||
         family == kPreTransformedTexNoDiffuseFVF || family == kTransformedTexNoDiffuseFVF ||
         family == kTransformedFVF || family == kTransformedTexturedFVF || family == kTransformedSpecFVF ||
         family == kTransformedSpecTexturedFVF || family == kLitFVF || family == kLitTexturedFVF ||
         family == kLitNoDiffuseFVF || family == kLitNoDiffuseTexturedFVF ||
         family == kLitNoNormalSpecularFVF;
}

bool
FixedFunctionPipeline::lit(DWORD fvf) {
  const DWORD family = fvf & ~0x70000u;
  return family == kLitFVF || family == kLitTexturedFVF || family == kLitNoDiffuseFVF ||
         family == kLitNoDiffuseTexturedFVF || family == kPositionFVF || family == kTransformedFVF ||
         family == kTransformedSpecFVF || family == kLitNoNormalSpecularFVF;
}

bool
FixedFunctionPipeline::transformed(DWORD fvf) {
  // a lit vertex is one the device transforms too: its position takes the same matrices. a blended vertex is
  // transformed by the world matrices its weights name
  if (blend_slots(fvf))
    return true;
  if (pair_format(fvf))
    return true;
  if (fvf_texcoord_width(fvf) == 3 && (fvf & ~0x70000u) == (kTransformedTexNoDiffuseFVF & ~0x70000u))
    return true;
  // a one-component coordinate is still an XYZ vertex: D3DFVF_TEXCOORDSIZE1 changes the stride, not the position
  // space (Wine visual.c texture_transform_flags_test's FLOAT1 declaration quad is XYZ, not XYZRHW)
  const DWORD float1_base = (fvf & ~0x70000u) & ~D3DFVF_TEXCOUNT_MASK;
  if (fvf_texcoord_width(fvf) == 1 && (float1_base == D3DFVF_XYZ || float1_base == (D3DFVF_XYZ | D3DFVF_DIFFUSE)))
    return true;
  const DWORD family = fvf & ~0x70000u;
  return family == kPositionFVF || family == kTransformedFVF || family == kTransformedTexturedFVF ||
         family == kTransformedTexNoDiffuseFVF || family == kTransformedSpecFVF ||
         family == kTransformedSpecTexturedFVF || lit(fvf);
}

bool
FixedFunctionPipeline::textured(DWORD fvf) {
  if (pair_format(fvf))
    return true;
  if (fvf_texcoord_width(fvf) == 3 && ((fvf & ~0x70000u) == (kTransformedTexNoDiffuseFVF & ~0x70000u) ||
                                       (fvf & ~0x70000u) == (kPreTransformedTexNoDiffuseFVF & ~0x70000u)))
    return true;
  const DWORD float1_base = (fvf & ~0x70000u) & ~D3DFVF_TEXCOUNT_MASK;
  if (fvf_texcoord_width(fvf) == 1 && (float1_base == D3DFVF_XYZ || float1_base == (D3DFVF_XYZ | D3DFVF_DIFFUSE)))
    return true;
  const DWORD family = fvf & ~0x70000u;
  return family == kPreTransformedTexturedFVF || family == kPreTransformedSpecTexturedFVF ||
         family == kPreTransformedTexNoDiffuseFVF || family == kTransformedTexturedFVF ||
         family == kTransformedTexNoDiffuseFVF || family == kTransformedSpecTexturedFVF ||
         family == kLitTexturedFVF || family == kLitNoDiffuseTexturedFVF;
}

UINT
FixedFunctionPipeline::stride(DWORD fvf) {
  // the stride is what the format's own layout is, composed in D3D9's order: the position (a blend weight after it),
  // the normal, the diffuse and specular colours, then each coordinate set's declared components. Deriving it rather
  // than listing the families keeps a size the list forgets from being read at another format's width (a four-component
  // no-diffuse coordinate is 28 bytes, not the 20 the pre-transformed family's own stride is).
  const DWORD position = fvf & D3DFVF_POSITION_MASK;
  UINT bytes = (position == D3DFVF_XYZRHW ? 4u : 3u + blend_slots(fvf)) * sizeof(float);
  if (fvf & D3DFVF_NORMAL)
    bytes += 12;
  if (fvf & D3DFVF_DIFFUSE)
    bytes += 4;
  if (fvf & D3DFVF_SPECULAR)
    bytes += 4;
  const UINT sets = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
  for (UINT set = 0; set < sets; ++set)
    bytes += sizeof(float) * fvf_texcoord_width(fvf, set);
  return bytes;
}

namespace {

using FixedShaderBytes = std::span<const unsigned char>;
using Layout = std::span<const D3D11_INPUT_ELEMENT_DESC>;

struct VertexSource {
  FixedShaderBytes code;
  Layout layout;
};

const D3D11_INPUT_ELEMENT_DESC kPairLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

} // namespace

HRESULT
FixedFunctionPipeline::Vertex::create(ID3D11Device *device, const void *code, size_t size, Layout input, bool diffuse) {
  if (!shader) {
    if (HRESULT hr = device->CreateVertexShader(code, size, nullptr, &shader); FAILED(hr))
      return hr;
  }
  return device->CreateInputLayout(input.data(), input.size(), code, size, &layout[diffuse]);
}

HRESULT
FixedFunctionPipeline::Pixel::get(ID3D11Device *device, bool flat, FixedShaderBytes smooth_code, FixedShaderBytes flat_code,
                                 ID3D11PixelShader *&shader) {
  auto &slot = variants[flat];
  if (!slot) {
    auto code = flat ? flat_code : smooth_code;
    if (HRESULT hr = device->CreatePixelShader(code.data(), code.size(), nullptr, &slot); FAILED(hr))
      return hr;
  }
  shader = slot.Get();
  return S_OK;
}

HRESULT
FixedFunctionPipeline::colour_pixel_shader(ID3D11Device *device, bool flat, bool extra, ID3D11PixelShader *&shader) {
  if (extra)
    return extended_colour_.get(device, flat, kExtendedColourPixelShader, kExtendedFlatColourPixelShader, shader);
  return colour_.get(device, flat, kVertexColourPixelShader, kFlatVertexColourPixelShader, shader);
}

HRESULT
FixedFunctionPipeline::select_pixel(ID3D11Device *device, const FixedFunctionDraw &draw, bool extra,
                                    ID3D11PixelShader *&shader) {
  const bool flat = draw.flat_shaded;
  if (draw.coordinates)
    return generated_texture_.get(device, flat, kTexgenPixelShader, kTexgenFlatPixelShader, shader);
  if (auto *stages = draw.eight_stage) {
    const bool spec = stages->lit || stages->vertex_specular;
    auto &pixel = eight_[spec][stages->textured];
    if (stages->textured)
      return spec ? pixel.get(device, flat, kEightStageTexturedSpecPixelShader, kEightStageFlatTexturedSpecPixelShader, shader)
                  : pixel.get(device, flat, kEightStageTexturedPixelShader, kEightStageFlatTexturedPixelShader, shader);
    return spec ? pixel.get(device, flat, kEightStageColourSpecPixelShader, kEightStageFlatColourSpecPixelShader, shader)
                : pixel.get(device, flat, kEightStageColourPixelShader, kEightStageFlatColourPixelShader, shader);
  }
  if (!draw.sampling) {
    if (draw.spec_add)
      return spec_colour_.get(device, flat, kExtendedSpecColourPixelShader, kExtendedSpecFlatColourPixelShader, shader);
    return colour_pixel_shader(device, flat, extra, shader);
  }
  if (!extra)
    return texture_.get(device, flat, kTexturedPixelShader, kFlatTexturedPixelShader, shader);
  if (draw.spec_add)
    return spec_texture_.get(device, flat, kExtendedSpecTexturedPixelShader, kExtendedSpecFlatTexturedPixelShader, shader);
  if (draw.uv_pair)
    return pair_texture_.get(device, flat, kExtendedTexturedUv1PixelShader, kExtendedFlatTexturedUv1PixelShader, shader);
  return extended_texture_.get(device, flat, kExtendedTexturedPixelShader, kExtendedFlatTexturedPixelShader, shader);
}

HRESULT
FixedFunctionPipeline::select_vertex(
    ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw, Vertex *&vertex
) {
  // a zero-stride stream beyond the application's slots supplies absent attributes for every index.
  constexpr UINT stream = std::tuple_size_v<StreamFrequencies>;
  static_assert(stream < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT);
  struct Defaults {
    D3DCOLOR diffuse;
    float zero[4];
  };
  auto bind_defaults = [&]() -> HRESULT {
    if (!defaults_) {
      constexpr Defaults values{D3DCOLOR_RGBA(255, 255, 255, 255), {}};
      const D3D11_BUFFER_DESC desc{sizeof(values), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
      const D3D11_SUBRESOURCE_DATA data{&values, 0, 0};
      if (HRESULT hr = device->CreateBuffer(&desc, &data, &defaults_); FAILED(hr))
        return hr;
      constexpr UINT zero = 0;
      context->IASetVertexBuffers(stream, 1, defaults_.GetAddressOf(), &zero, &zero);
    }
    return S_OK;
  };
  if (draw.coordinates) {
    texcoord_slot_ = 3;
    vertex = &texgen_[draw.fvf];
    if (vertex->layout[draw.diffuse])
      return S_OK;
    if (HRESULT hr = bind_defaults(); FAILED(hr))
      return hr;
    D3D11_INPUT_ELEMENT_DESC layout[4 + kMaxTexcoords];
    UINT offset = 0, count = 0;
    auto input = [&](const char *name, UINT index, DXGI_FORMAT format, UINT bytes) {
      layout[count++] = {name, index, format, bytes ? 0u : stream,
                         bytes ? offset : UINT(offsetof(Defaults, zero)), D3D11_INPUT_PER_VERTEX_DATA, 0};
      offset += bytes;
    };
    input("POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 3 * sizeof(float));
    input("NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, draw.fvf & D3DFVF_NORMAL ? 3 * sizeof(float) : 0);
    input("COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, draw.diffuse ? sizeof(D3DCOLOR) : 0);
    if (!draw.diffuse)
      layout[count - 1].AlignedByteOffset = offsetof(Defaults, diffuse);
    input("COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, draw.fvf & D3DFVF_SPECULAR ? sizeof(D3DCOLOR) : 0);
    for (UINT set = 0; set < kMaxTexcoords; ++set) {
      constexpr DXGI_FORMAT formats[] = {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
                                         DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
      const UINT width = fvf_texcoord_width(draw.fvf, set);
      input("TEXCOORD", set, formats[width], width * sizeof(float));
    }
    return vertex->create(device, kTexgenVertexShader, sizeof(kTexgenVertexShader), layout, draw.diffuse);
  }
  auto select = [&](Vertex &slot, const VertexSource &source) {
    vertex = &slot;
    if (slot.layout[draw.diffuse])
      return S_OK;
    Layout input = source.layout;
    std::vector<D3D11_INPUT_ELEMENT_DESC> adjusted;
    if (!draw.diffuse) {
      const auto colour = std::find_if(input.begin(), input.end(), [](const auto &element) {
        return !element.SemanticIndex && !strcmp(element.SemanticName, "COLOR");
      });
      if (colour != input.end()) {
        if (HRESULT hr = bind_defaults(); FAILED(hr))
          return hr;
        adjusted.assign(input.begin(), input.end());
        auto &constant = adjusted[colour - input.begin()];
        for (auto &element : adjusted) {
          if (element.AlignedByteOffset > constant.AlignedByteOffset)
            element.AlignedByteOffset -= sizeof(D3DCOLOR);
        }
        constant.InputSlot = stream;
        constant.AlignedByteOffset = 0;
        input = adjusted;
      }
    }
    return slot.create(device, source.code.data(), source.code.size(), input, draw.diffuse);
  };
  auto *stages = draw.eight_stage;
  const bool texture = stages ? stages->textured : draw.sampling != nullptr;
  const bool transform = draw.world_view_projection != nullptr;
  const bool clipped = transform && draw.clip_planes;
  const bool without_normal = draw.lighting && draw.fvf && !(draw.fvf & D3DFVF_NORMAL);
  const bool lighting = stages ? stages->lit : draw.lighting && (!without_normal || draw.lighting->flags[3] > 0.5f);
  const bool specular = stages && stages->vertex_specular;
  texcoord_slot_ = lighting || (specular && transform) ? 3 : 2;

  if (!draw.blend_worlds.empty()) {
    using Blend = FixedFunctionDraw::Blend;
    const UINT weights = draw.blend_weights;
    const UINT active = draw.blend_active;
    const bool indexed = draw.blend == Blend::Indexed;
    vertex = &blend_[static_cast<UINT>(draw.blend)][weights][active];
    if (vertex->layout[draw.diffuse])
      return S_OK;
    constexpr DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT};
    D3D11_INPUT_ELEMENT_DESC layout[4] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    UINT count = 1;
    UINT offset = 3 * sizeof(float);
    if (weights) {
      const bool packed = draw.blend == Blend::Packed;
      layout[count++] = {"BLENDWEIGHT", 0, packed ? DXGI_FORMAT_B8G8R8A8_UNORM : formats[weights - 1], 0, offset,
                         D3D11_INPUT_PER_VERTEX_DATA, 0};
      offset += packed ? sizeof(D3DCOLOR) : weights * sizeof(float);
    }
    if (indexed)
      layout[count++] = {"BLENDINDICES", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, offset, D3D11_INPUT_PER_VERTEX_DATA, 0};
    if (indexed || draw.blend == Blend::SkipIndices)
      offset += sizeof(DWORD);
    layout[count++] = {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, offset, D3D11_INPUT_PER_VERTEX_DATA, 0};
    const auto code = blend_vertex_shader(weights, active, indexed);
    return select(*vertex, {{reinterpret_cast<const unsigned char *>(code.data()), code.size() * sizeof(code[0])},
                            {layout, count}});
  }

  if (lighting) {
    if (stages) {
      static constexpr VertexSource lit[] = {
          {kLitSpecVertexShader, kLitLayout}, {kLitSpecTexturedVertexShader, kLitTexturedLayout}};
      static constexpr VertexSource clip[] = {
          {kClippedLitSpecVertexShader, kLitLayout}, {kClippedLitSpecTexturedVertexShader, kLitTexturedLayout}};
      return clipped ? select(clipped_lit_spec_[texture], clip[texture]) : select(lit_spec_[texture], lit[texture]);
    }
    if (clipped) {
      static constexpr VertexSource clip[] = {
          {kClippedLitVertexShader, kLitLayout}, {kClippedLitTexturedVertexShader, kLitTexturedLayout}};
      return select(clipped_lit_[texture], clip[texture]);
    }
    if (without_normal) {
      static constexpr VertexSource colours[] = {
          {kLitNoNormalVertexShader, kLitNoNormalLayout},
          {kLitNoNormalDiffuseVertexShader, kLitNoNormalDiffuseLayout},
          {kLitNoNormalSpecularVertexShader, kLitNoNormalSpecularLayout},
          {kLitNoNormalDiffuseSpecularVertexShader, kLitNoNormalDiffuseSpecularLayout},
      };
      const UINT index = draw.diffuse + ((draw.fvf & D3DFVF_SPECULAR) ? 2u : 0u);
      return select(no_normal_[index], colours[index]);
    }
    static constexpr VertexSource lit[] = {
        {kLitVertexShader, kLitLayout}, {kLitTexturedVertexShader, kLitTexturedLayout}};
    return select(lit_[texture], lit[texture]);
  }

  if (!transform) {
    if (specular) {
      static constexpr VertexSource spec[] = {
          {kPreExtVertexShaderSpec, kPreSpecLayout}, {kPreExtVertexShaderSpecU2, kPreSpecTexturedLayout}};
      return select(pre_spec_[texture], spec[texture]);
    }
    if (stages && texture)
      return select(extended_pre_, {kPreExtVertexShaderU2, kPreTransformedTexturedLayout});
    static constexpr VertexSource pre[] = {
        {kPreTransformedVertexShader, kPreTransformedLayout},
        {kPreTransformedTexturedVertexShader, kPreTransformedTexturedLayout}};
    return select(pre_[texture], pre[texture]);
  }

  if (clipped) {
    if (specular) {
      static constexpr VertexSource spec[] = {
          {kClippedTransformExtSpecVertexShader, kTransformSpecLayout},
          {kClippedTransformExtSpecTexturedVertexShader, kTransformSpecTexturedLayout}};
      return select(clipped_spec_[texture], spec[texture]);
    }
    if (stages) {
      static constexpr VertexSource ext[] = {
          {kClippedTransformExtVertexShader, kTransformedLayout},
          {kClippedTransformExtTexturedVertexShader, kTransformedTexturedLayout}};
      return select(clipped_extended_[texture], ext[texture]);
    }
    static constexpr VertexSource clip[] = {
        {kClippedTransformedVertexShader, kTransformedLayout},
        {kClippedTransformedTexturedVertexShader, kTransformedTexturedLayout}};
    return select(clipped_transform_[texture], clip[texture]);
  }

  const UINT width = fvf_texcoord_width(draw.fvf);
  const bool volume = stages ? texture && !specular && width == 3 && stages->board.dims[0][0] == 2
                             : draw.sampling && !draw.lighting && draw.sampling->dims[0][0] == 2;
  if (volume) {
    static constexpr VertexSource volume_inputs[] = {
        {kTransformed3dNoDiffuseTexturedVertexShader, kTransformed3dTexturedLayout},
        {kTransformed3dTexturedVertexShader, kTransformed3dDiffuseTexturedLayout}};
    return select(volume_[draw.diffuse], volume_inputs[draw.diffuse]);
  }
  if (stages && texture && width >= 3) {
    const UINT colours = specular ? 2 : draw.diffuse;
    vertex = &wide_[colours][width - 3];
    if (vertex->layout[draw.diffuse])
      return S_OK;
    static constexpr FixedShaderBytes wide[][2] = {
        {kTransformExtVertexShaderNoDiffuseU3, kTransformExtVertexShaderNoDiffuseU4},
        {kTransformExtVertexShaderU3, kTransformExtVertexShaderU4},
        {kTransformExtVertexShaderSpecU3, kTransformExtVertexShaderSpecU4},
    };
    auto code = wide[colours][width - 3];
    D3D11_INPUT_ELEMENT_DESC layout[4] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    for (UINT i = 0; i < colours; ++i)
      layout[i + 1] = {"COLOR", i, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 12 + i * 4, D3D11_INPUT_PER_VERTEX_DATA, 0};
    layout[colours + 1] = {"TEXCOORD", 0, width == 3 ? DXGI_FORMAT_R32G32B32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT,
                           0, 12 + colours * 4, D3D11_INPUT_PER_VERTEX_DATA, 0};
    return vertex->create(device, code.data(), code.size(), {layout, colours + 2}, draw.diffuse);
  }
  if (specular) {
    static constexpr VertexSource spec[] = {
        {kTransformExtVertexShaderSpec, kTransformSpecLayout},
        {kTransformExtVertexShaderSpecU2, kTransformSpecTexturedLayout}};
    return select(transform_spec_[texture], spec[texture]);
  }
  if (stages && texture) {
    if (width == 1)
      return select(transform_u1_, {kTransformExtVertexShaderU1, kTransformedU1TexturedLayout});
    return select(extended_transform_, {kTransformExtVertexShaderU2, kTransformedTexturedLayout});
  }
  if (draw.uv_pair) {
    auto &slot = uv_pairs_[*draw.uv_pair];
    if (slot.layout[draw.diffuse]) {
      vertex = &slot;
      return S_OK;
    }
    auto layout = std::to_array(kPairLayout);
    for (UINT stage = 0; stage < draw.uv_pair->size(); ++stage) {
      auto &uv = layout[2 + stage];
      const UINT set = (*draw.uv_pair)[stage];
      if (set < kMaxTexcoords)
        uv.AlignedByteOffset = kPairLayout[2].AlignedByteOffset + set * sizeof(float[2]);
      else {
        if (HRESULT hr = bind_defaults(); FAILED(hr))
          return hr;
        uv.InputSlot = stream;
        uv.AlignedByteOffset = offsetof(Defaults, zero);
      }
    }
    return select(slot, {kTransformedPairVertexShader, layout});
  }
  if (texture && draw.user_pixel)
    return select(transformed_user_, {kTransformedTexturedUserVertexShader, kTransformedTexturedLayout});
  static constexpr VertexSource regular[] = {
      {kTransformedVertexShader, kTransformedLayout}, {kTransformedTexturedVertexShader, kTransformedTexturedLayout}};
  return select(transform_vs_[texture], regular[texture]);
}

HRESULT
update_constants(
    ID3D11Device *device, ID3D11DeviceContext *context, ComPtr<ID3D11Buffer> &buffer, const void *data, UINT size,
    UINT used
) {
  if (!buffer) {
    const D3D11_BUFFER_DESC desc{size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    const D3D11_SUBRESOURCE_DATA initial{data, 0, 0};
    return device->CreateBuffer(&desc, &initial, &buffer);
  }
  D3D11_MAPPED_SUBRESOURCE mapped;
  if (HRESULT hr = context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped); FAILED(hr))
    return hr;
  memcpy(mapped.pData, data, used);
  context->Unmap(buffer.Get(), 0);
  return S_OK;
}

HRESULT
ConstantBlock::update(ID3D11Device *device, ID3D11DeviceContext *context, const void *data, UINT size) {
  if (contents_.size() == size && !memcmp(contents_.data(), data, size))
    return S_OK;
  if (HRESULT hr = update_constants(device, context, buffer_, data, size, size); FAILED(hr))
    return hr;
  const char *bytes = static_cast<const char *>(data);
  contents_.assign(bytes, bytes + size);
  return S_OK;
}

HRESULT
FixedFunctionPipeline::bind_transform(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw) {
  auto bind = [&](ConstantBlock &block, UINT slot, const void *data, UINT size) -> HRESULT {
    if (HRESULT hr = block.update(device, context, data, size); FAILED(hr))
      return hr;
    ID3D11Buffer *buffer = block.buffer();
    context->VSSetConstantBuffers(slot, 1, &buffer);
    return S_OK;
  };
  if (draw.blend == FixedFunctionDraw::Blend::Indexed) {
    if (HRESULT hr = bind(palette_, 1, draw.blend_worlds.data(), draw.blend_worlds.size_bytes()); FAILED(hr))
      return hr;
    return bind(transform_, 0, draw.view_projection, sizeof(D3DMATRIX));
  }
  if (!draw.blend_worlds.empty()) {
    struct {
      D3DMATRIX worlds[4];
      float view_projection[16];
    } blend{};
    memcpy(blend.worlds, draw.blend_worlds.data(), draw.blend_worlds.size_bytes());
    memcpy(blend.view_projection, draw.view_projection, sizeof(blend.view_projection));
    return bind(blend_constants_, 0, &blend, sizeof(blend));
  }
  if (!draw.world_view_projection) {
    const float viewport[] = {float(draw.viewport.X), float(draw.viewport.Y), float(draw.viewport.Width),
                              float(draw.viewport.Height)};
    return bind(viewport_, 0, viewport, sizeof(viewport));
  }
  if (HRESULT hr = bind(transform_, 0, draw.world_view_projection, sizeof(D3DMATRIX)); FAILED(hr))
    return hr;
  if (draw.clip_planes) {
    if (HRESULT hr = bind(clip_planes_, 2, draw.clip_planes, DeviceState::kClipPlanes * sizeof(float[4])); FAILED(hr))
      return hr;
  }
  if (draw.coordinates) {
    if (HRESULT hr = bind(coordinates_, 3, draw.coordinates, sizeof(TextureCoordinates)); FAILED(hr))
      return hr;
  }
  if (draw.lighting && (draw.coordinates || !draw.eight_stage || draw.eight_stage->lit))
    return bind(lighting_, 1, draw.lighting, sizeof(LightConstants));
  return S_OK;
}

HRESULT
FixedFunctionPipeline::bind_stage_constants(ID3D11Device *device, ID3D11DeviceContext *context,
                                           const FixedFunctionDraw &draw) {
  ID3D11Buffer *buffer;
  if (draw.eight_stage) {
    const auto &board = draw.eight_stage->board;
    if (HRESULT hr = stage8_.update(device, context, &board, sizeof(board)); FAILED(hr))
      return hr;
    buffer = stage8_.buffer();
    if (draw.coordinates)
      context->VSSetConstantBuffers(4, 1, &buffer);
  } else {
    StageConstantsExtended data{};
    fill_stage_constants(data, draw, draw.sampling);
    if (HRESULT hr = stage_.update(device, context, &data, sizeof(data)); FAILED(hr))
      return hr;
    buffer = stage_.buffer();
  }
  if (!draw.user_pixel)
    context->PSSetConstantBuffers(0, 1, &buffer);
  return S_OK;
}

HRESULT
FixedFunctionPipeline::white_view(ID3D11Device *device, ID3D11ShaderResourceView *&view) {
  if (!white_view_) {
    const DWORD white = 0xffffffff;
    const D3D11_SUBRESOURCE_DATA data{&white, sizeof(white), 0};
    const D3D11_TEXTURE2D_DESC desc{1, 1, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
                                    D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> texture;
    if (HRESULT hr = device->CreateTexture2D(&desc, &data, &texture); FAILED(hr))
      return hr;
    if (HRESULT hr = device->CreateShaderResourceView(texture.Get(), nullptr, &white_view_); FAILED(hr))
      return hr;
  }
  view = white_view_.Get();
  return S_OK;
}

HRESULT
FixedFunctionPipeline::bind_textures(ID3D11Device *device, ID3D11DeviceContext *context,
                                     const FixedFunctionDraw &draw, bool extra) {
  auto *eight = draw.eight_stage;
  auto *sampling = draw.sampling;
  if (eight || sampling || extra) {
    if (HRESULT hr = bind_stage_constants(device, context, draw); FAILED(hr))
      return hr;
  }
  // a draw that samples nothing empties the first slot
  Textures textures;
  if (eight || sampling) {
    constexpr UINT bank = Textures::kBank;
    textures.sampler_count = eight ? bank : extra ? 2 : 1;
    textures.view_count = eight ? 3 * bank : 2 * bank + 2;
    for (UINT i = 0; i < textures.sampler_count; ++i) {
      const UINT dim = eight ? eight->board.dims[i][0] : sampling->dims[i][0];
      auto *view = eight ? eight->views[i] : i ? sampling->texture1 : sampling->texture;
      if (!view) {
        if (dim)
          return D3DERR_INVALIDCALL;
        if (HRESULT hr = white_view(device, view); FAILED(hr))
          return hr;
      }
      textures.views[bank * dim + i] = view;
      textures.samplers[i] = eight                     ? eight->samplers[i]
                             : i && sampling->sampler1 ? sampling->sampler1
                                                       : sampling->sampler;
    }
  }
  if (bound_textures_ == textures)
    return S_OK;
  context->PSSetShaderResources(0, textures.view_count, textures.views.data());
  context->PSSetSamplers(0, textures.sampler_count, textures.samplers.data());
  bound_textures_ = textures;
  return S_OK;
}

HRESULT
FixedFunctionPipeline::bind(ID3D11Device *device, ID3D11DeviceContext *context, const FixedFunctionDraw &draw) {
  Vertex *vertex;
  if (HRESULT hr = select_vertex(device, context, draw, vertex); FAILED(hr))
    return hr;
  if (HRESULT hr = bind_transform(device, context, draw); FAILED(hr))
    return hr;

  if (!draw.user_pixel) {
    auto *sampling = draw.sampling;
    const bool extra = draw.fog_enabled || draw.alpha_test || draw.spec_add ||
                       (sampling && (sampling->stage1 || sampling->transform0 || sampling->dims[0][0] ||
                                     sampling->dims[1][0]));
    ID3D11PixelShader *pixel;
    if (HRESULT hr = select_pixel(device, draw, extra, pixel); FAILED(hr))
      return hr;
    if (HRESULT hr = bind_textures(device, context, draw, extra); FAILED(hr))
      return hr;
    context->PSSetShader(pixel, nullptr, 0);
  } else if (draw.coordinates) {
    if (HRESULT hr = bind_stage_constants(device, context, draw); FAILED(hr))
      return hr;
  }
  context->VSSetShader(vertex->shader.Get(), nullptr, 0);
  context->IASetInputLayout(vertex->layout[draw.diffuse].Get());
  return S_OK;
}

} // namespace mullion::d3d9
