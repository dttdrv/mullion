// a DXBC container for the shaders this build makes out of a game's d3dbc program: the input and output signatures the
// two stages link through, the SHEX token stream this build emits (shader model 5, which is what the D3D11 device under
// this layer compiles through airconv), and the container that holds them. the token encodings are the format's own,
// from libs/DXBCParser/d3d12tokenizedprogramformat.hpp; a container needs no RDEF chunk for the shaders this build
// makes (a d3dbc program's samplers and textures are the registers its own declarations name, and the resource and
// sampler declarations this writer emits say which of them the program reads).
//
// header only, so the writer can be proved on its own by a test that hands its output straight to a D3D11 device
// (tests/d3d9/d3d9_dxbc.cpp) before any d3dbc translation is involved.
#pragma once
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "d3d9_common.hpp"
#include "util_md5.hpp"
#include <cstring>
#include <string>
#include <vector>

namespace mullion::d3d9::dxbc {

// the token format's names, which the header keeps in its own namespace (as the Windows SDK does)
using namespace microsoft;

// the two stages a d3dbc program names, as D3D10_SB_TOKENIZED_PROGRAM_TYPE does
enum class Stage : UINT { Vertex = D3D10_SB_VERTEX_SHADER, Pixel = D3D10_SB_PIXEL_SHADER };

// one signature element: what a register of the shader means to the stage on the other side of it. `system_value` is a
// D3D_NAME (POSITION for the vertex shader's SV_Position, UNDEFINED for a name of its own)
struct SignatureElement {
  std::string semantic;
  UINT index = 0;
  UINT reg = 0;
  UINT mask = 0xF;
  UINT system_value = D3D_NAME_UNDEFINED;
  UINT component_type = D3D_REGISTER_COMPONENT_FLOAT32;
};

namespace detail {

// the swizzle field d3dbc and DXBC share: two bits per component, x in the low two
inline DWORD swizzle_bits(DWORD swizzle) {
  return ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(
      swizzle & 3, (swizzle >> 2) & 3, (swizzle >> 4) & 3, (swizzle >> 6) & 3
  );
}

// an operand token: four components, `selection` bits (a mask or a swizzle), its type, and how many indices follow
inline DWORD operand_token(UINT type, DWORD selection, UINT index_dimension) {
  return ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | selection |
         ENCODE_D3D10_SB_OPERAND_TYPE(type) |
         ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(index_dimension) |
         ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32) |
         (index_dimension >= D3D10_SB_OPERAND_INDEX_2D
              ? ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
              : 0);
}

inline std::vector<DWORD> with_modifier(std::vector<DWORD> operand, D3D10_SB_OPERAND_MODIFIER modifier) {
  if (modifier == D3D10_SB_OPERAND_MODIFIER_NONE)
    return operand;
  // OperandToken1 follows OperandToken0, then the indices (d3d12tokenizedprogramformat.hpp, Extended Instruction
  // Operand Format). a push after the index is parsed as the register number.
  operand[0] |= D3D10_SB_OPERAND_EXTENDED_MASK;
  operand.insert(operand.begin() + 1, ENCODE_D3D10_SB_EXTENDED_OPERAND_MODIFIER(modifier));
  return operand;
}

} // namespace detail

// a destination: a write mask of the components the instruction writes
inline std::vector<DWORD> dest_temp(UINT reg, UINT mask = 0xF) {
  return {detail::operand_token(
              D3D10_SB_OPERAND_TYPE_TEMP,
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                  ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
              D3D10_SB_OPERAND_INDEX_1D
          ),
          reg};
}

// oDepth: the pixel shader's depth is its own operand type in the token format, not an output register with a system
// value (d3d12tokenizedprogramformat.hpp, D3D10_SB_OPERAND_TYPE_OUTPUT_DEPTH)
inline std::vector<DWORD> dest_output_depth(UINT mask = 0x1) {
  return {detail::operand_token(
              D3D10_SB_OPERAND_TYPE_OUTPUT_DEPTH,
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                  ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
              D3D10_SB_OPERAND_INDEX_1D
          ),
          0};
}

inline std::vector<DWORD> dest_output(UINT reg, UINT mask = 0xF) {
  return {detail::operand_token(
              D3D10_SB_OPERAND_TYPE_OUTPUT,
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                  ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
              D3D10_SB_OPERAND_INDEX_1D
          ),
          reg};
}

// a source: the swizzle its components are read with, and the modifier (negate, absolute) it is read through
inline std::vector<DWORD> src_temp(UINT reg, DWORD swizzle = 0xE4, D3D10_SB_OPERAND_MODIFIER modifier = D3D10_SB_OPERAND_MODIFIER_NONE) {
  return detail::with_modifier(
      {detail::operand_token(
           D3D10_SB_OPERAND_TYPE_TEMP,
           ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
               detail::swizzle_bits(swizzle),
           D3D10_SB_OPERAND_INDEX_1D
       ),
       reg},
      modifier
  );
}

inline std::vector<DWORD> src_input(
    UINT reg, DWORD swizzle = 0xE4, D3D10_SB_OPERAND_MODIFIER modifier = D3D10_SB_OPERAND_MODIFIER_NONE
) {
  return detail::with_modifier(
      {detail::operand_token(
           D3D10_SB_OPERAND_TYPE_INPUT,
           ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
               detail::swizzle_bits(swizzle),
           D3D10_SB_OPERAND_INDEX_1D
       ),
       reg},
      modifier
  );
}

// the resource (texture) and sampler a sampling instruction reads: a program's own registers, named by number. the
// texel's components are read through the resource's swizzle
inline std::vector<DWORD> src_resource(UINT reg, DWORD swizzle = 0xE4) {
  return {detail::operand_token(
              D3D10_SB_OPERAND_TYPE_RESOURCE,
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
                  detail::swizzle_bits(swizzle),
              D3D10_SB_OPERAND_INDEX_1D
          ),
          reg};
}

inline std::vector<DWORD> src_sampler(UINT reg) {
  return {detail::operand_token(
              D3D10_SB_OPERAND_TYPE_SAMPLER,
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
                  detail::swizzle_bits(0xE4),
              D3D10_SB_OPERAND_INDEX_1D
          ),
          reg};
}

// the sampler of a gather, which names the one channel it reads
inline std::vector<DWORD> src_gather_sampler(UINT reg, UINT channel) {
  return {detail::operand_token(
              D3D10_SB_OPERAND_TYPE_SAMPLER,
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE) |
                  ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(channel),
              D3D10_SB_OPERAND_INDEX_1D
          ),
          reg};
}

// a D3D9 constant register: `slot` is the constant buffer (0 float, 1 integer, 2 boolean), `element` the register
inline std::vector<DWORD> src_constant(
    UINT slot, UINT element, DWORD swizzle = 0xE4, D3D10_SB_OPERAND_MODIFIER modifier = D3D10_SB_OPERAND_MODIFIER_NONE
) {
  return detail::with_modifier(
      {detail::operand_token(
           D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER,
           ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
               detail::swizzle_bits(swizzle),
           D3D10_SB_OPERAND_INDEX_2D
       ),
       slot, element},
      modifier
  );
}

// c[a0.? + element]: the address register is an SM5 integer temp, read at `component` (Microsoft Learn, relative
// addressing)
inline std::vector<DWORD> src_constant_relative(
    UINT slot, UINT element, UINT index_temp, DWORD swizzle = 0xE4,
    D3D10_SB_OPERAND_MODIFIER modifier = D3D10_SB_OPERAND_MODIFIER_NONE, UINT component = 0
) {
  DWORD token = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
                ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
                detail::swizzle_bits(swizzle) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER) |
                ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) |
                ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32) |
                ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE);
  DWORD relative = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
                   ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE) |
                   ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1((D3D10_SB_4_COMPONENT_NAME)(component & 3)) |
                   ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP) |
                   ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) |
                   ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
  return detail::with_modifier({token, slot, element, relative, index_temp}, modifier);
}

// one component of a value: the immediate an instruction's single component is written from. its token says one
// component, not four (a compiler's own `mov o0.w, l(1.000000)` has exactly this token), because the count is what
// tells a reader how many words the operand follows with: a token that says four over a single word is a program whose
// instructions after it are read from the wrong place
inline std::vector<DWORD> src_immediate_value(float value) {
  DWORD word = 0;
  memcpy(&word, &value, 4);
  return {ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_1_COMPONENT) |
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
              ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32) |
              ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_0D),
          word};
}

inline std::vector<DWORD> src_immediate(float x, float y, float z, float w) {
  DWORD values[4];
  memcpy(values, &x, 4);
  memcpy(values + 1, &y, 4);
  memcpy(values + 2, &z, 4);
  memcpy(values + 3, &w, 4);
  return {detail::operand_token(
              D3D10_SB_OPERAND_TYPE_IMMEDIATE32,
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                  ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(0xF0),
              D3D10_SB_OPERAND_INDEX_0D
          ),
          values[0], values[1], values[2], values[3]};
}

inline std::vector<DWORD> src_immediate_int(int x, int y = 0, int z = 0, int w = 0) {
  float fx, fy, fz, fw;
  memcpy(&fx, &x, 4);
  memcpy(&fy, &y, 4);
  memcpy(&fz, &z, 4);
  memcpy(&fw, &w, 4);
  return src_immediate(fx, fy, fz, fw);
}

// the shader a stage draws with, as the tokens of its program and the signatures it links through
class Writer {
public:
  explicit Writer(Stage stage) : stage_(stage) {}

  // ---- signatures -----------------------------------------------------------------------------------------------
  void input(SignatureElement element) { inputs_.push_back(std::move(element)); }
  void output(SignatureElement element) { outputs_.push_back(std::move(element)); }

  // ---- instructions ---------------------------------------------------------------------------------------------
  // mov, which the prologue of a translation completes an input register with
  void mov(const std::vector<DWORD> &dest, const std::vector<DWORD> &src) { instruction(D3D10_SB_OPCODE_MOV, false, {dest, src}); }

  // ---- declarations ---------------------------------------------------------------------------------------------
  void temps(UINT count) {
    if (count < 1)
      count = 1;
    raw(D3D10_SB_OPCODE_DCL_TEMPS, {count});
  }
  // a stage's input: a vertex shader's is a declaration of the register the input signature fills, a pixel shader's
  // says how the value between the vertices is made, which for a game's d3dbc program is always linear interpolation of
  // the triangle's three values
  void declare_input(UINT reg, UINT mask = 0xF, UINT interpolation = D3D10_SB_INTERPOLATION_LINEAR) {
    if (stage_ == Stage::Pixel) {
      program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_INPUT_PS) |
                         ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(3) |
                         ENCODE_D3D10_SB_INPUT_INTERPOLATION_MODE(interpolation));
      program_.push_back(detail::operand_token(
          D3D10_SB_OPERAND_TYPE_INPUT,
          ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
              ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
          D3D10_SB_OPERAND_INDEX_1D
      ));
      program_.push_back(reg);
      return;
    }
    raw(D3D10_SB_OPCODE_DCL_INPUT, {detail::operand_token(
                                       D3D10_SB_OPERAND_TYPE_INPUT,
                                       ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(
                                           D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE
                                       ) |
                                           ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
                                       D3D10_SB_OPERAND_INDEX_1D
                                   ),
                                   reg});
  }
  void declare_output(UINT reg, UINT mask = 0xF) {
    raw(D3D10_SB_OPCODE_DCL_OUTPUT, {detail::operand_token(
                                        D3D10_SB_OPERAND_TYPE_OUTPUT,
                                        ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(
                                            D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE
                                        ) |
                                            ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
                                        D3D10_SB_OPERAND_INDEX_1D
                                    ),
                                    reg});
  }
  // a pixel-shader input that is a system interpreted value (SV_Position for table/vertex fog depth)
  void declare_input_ps_siv(UINT reg, UINT name, UINT mask = 0xF,
                            D3D10_SB_INTERPOLATION_MODE interpolation = D3D10_SB_INTERPOLATION_LINEAR_NOPERSPECTIVE) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_INPUT_PS_SIV) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(4) |
                       ENCODE_D3D10_SB_INPUT_INTERPOLATION_MODE(interpolation));
    program_.push_back(detail::operand_token(
        D3D10_SB_OPERAND_TYPE_INPUT,
        ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
            ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
        D3D10_SB_OPERAND_INDEX_1D
    ));
    program_.push_back(reg);
    program_.push_back(name);
  }
  // the face of the triangle the pixel is on, all bits set for the front one
  void declare_input_front_face(UINT reg) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_INPUT_PS_SGV) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(4) |
                       ENCODE_D3D10_SB_INPUT_INTERPOLATION_MODE(D3D10_SB_INTERPOLATION_CONSTANT));
    program_.push_back(detail::operand_token(
        D3D10_SB_OPERAND_TYPE_INPUT,
        ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
            ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(0x10),
        D3D10_SB_OPERAND_INDEX_1D
    ));
    program_.push_back(reg);
    program_.push_back(D3D10_SB_NAME_IS_FRONT_FACE);
  }
  // a pixel shader's depth: oDepth is declared as DCL_OUTPUT with the depth operand type, which is what a compiler
  // emits for SV_Depth and what the shader converter turns into the Metal fragment function's depth output
  void declare_output_depth() {
    raw(D3D10_SB_OPCODE_DCL_OUTPUT, {detail::operand_token(
                                        D3D10_SB_OPERAND_TYPE_OUTPUT_DEPTH,
                                        ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(
                                            D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE
                                        ) |
                                            ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(0x10),
                                        D3D10_SB_OPERAND_INDEX_1D
                                    ),
                                    0});
  }
  // an output that is a system value (the position), which the program has to say in its own declarations and not
  // only in the output signature: the shader the pipeline makes is read from them
  void declare_output_siv(UINT reg, UINT name, UINT mask = 0xF) {
    raw(D3D10_SB_OPCODE_DCL_OUTPUT_SIV, {detail::operand_token(
                                            D3D10_SB_OPERAND_TYPE_OUTPUT,
                                            ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(
                                                D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE
                                            ) |
                                                ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask << 4),
                                            D3D10_SB_OPERAND_INDEX_1D
                                        ),
                                        reg,
                                        name});
  }
  // the sampler a program samples through (its `s#` register), declared before the instruction that reads it
  void declare_sampler(UINT reg) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_SAMPLER) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(3) |
                       ENCODE_D3D10_SB_SAMPLER_MODE(D3D10_SB_SAMPLER_MODE_DEFAULT));
    program_.push_back(detail::operand_token(
        D3D10_SB_OPERAND_TYPE_SAMPLER, 0, D3D10_SB_OPERAND_INDEX_1D
    ));
    program_.push_back(reg);
  }
  // the two-dimensional texture a program samples (its `t#` register), whose texels come back as four floats: a
  // D3D9 texture's components are the format's, and a shader reads them sampled
  void declare_texture(UINT reg, D3D10_SB_RESOURCE_DIMENSION dimension) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_RESOURCE) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(4) |
                       ENCODE_D3D10_SB_RESOURCE_DIMENSION(dimension));
    program_.push_back(detail::operand_token(
        D3D10_SB_OPERAND_TYPE_RESOURCE, 0, D3D10_SB_OPERAND_INDEX_1D
    ));
    program_.push_back(reg);
    program_.push_back(ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_FLOAT, 0) |
                       ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_FLOAT, 1) |
                       ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_FLOAT, 2) |
                       ENCODE_D3D10_SB_RESOURCE_RETURN_TYPE(D3D10_SB_RETURN_TYPE_FLOAT, 3));
  }
  void declare_texture2d(UINT reg) { declare_texture(reg, D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D); }
  void declare_texturecube(UINT reg) { declare_texture(reg, D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBE); }
  void declare_texture3d(UINT reg) { declare_texture(reg, D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D); }
  // the constant buffer at `slot`, holding `count` four-component registers. DYNAMIC_INDEXED so c[a0.x] is a legal
  // index (Microsoft Learn, dcl_constantbuffer; d3d12tokenizedprogramformat.hpp D3D10_SB_CONSTANT_BUFFER_DYNAMIC_INDEXED)
  UINT declare_constant_buffer(UINT slot, UINT count) {
    if (buffer_mask_ & (1u << slot))
      return slot;
    buffer_mask_ |= 1u << slot;
    buffers_.push_back(
        ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER) |
        ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(4) |
        ENCODE_D3D10_SB_D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN(D3D10_SB_CONSTANT_BUFFER_DYNAMIC_INDEXED)
    );
    buffers_.push_back(detail::operand_token(
        D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER,
        ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
            ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(0xF0),
        D3D10_SB_OPERAND_INDEX_2D
    ));
    buffers_.push_back(slot);
    buffers_.push_back(count);
    return slot;
  }

  UINT buffer_mask() const { return buffer_mask_; }

  // a texture sample: the texels the resource holds at the coordinate, read through the sampler
  void sample(
      const std::vector<DWORD> &dest, const std::vector<DWORD> &coord, UINT resource, UINT sampler, DWORD swizzle = 0xE4
  ) {
    instruction(D3D10_SB_OPCODE_SAMPLE, false, {dest, coord, src_resource(resource, swizzle), src_sampler(sampler)});
  }
  // one channel of the four texels around the coordinate
  void gather4(
      const std::vector<DWORD> &dest, const std::vector<DWORD> &coord, UINT resource, UINT sampler, UINT channel,
      DWORD swizzle
  ) {
    instruction(
        D3D10_1_SB_OPCODE_GATHER4, false,
        {dest, coord, src_resource(resource, swizzle), src_gather_sampler(sampler, channel)}
    );
  }
  // the size of a texel of the top level, in coordinates
  void texel_size(const std::vector<DWORD> &dest, UINT resource) {
    const auto start = program_.size();
    instruction(D3D10_SB_OPCODE_RESINFO, false, {dest, src_immediate_int(0), src_resource(resource)});
    program_[start] |= ENCODE_D3D10_SB_RESINFO_INSTRUCTION_RETURN_TYPE(D3D10_SB_RESINFO_INSTRUCTION_RETURN_RCPFLOAT);
  }
  // texldl: the texels at an explicit level of detail (Microsoft Learn, texldl)
  void sample_l(
      const std::vector<DWORD> &dest, const std::vector<DWORD> &coord, UINT resource, UINT sampler,
      const std::vector<DWORD> &lod, DWORD swizzle
  ) {
    instruction(
        D3D10_SB_OPCODE_SAMPLE_L, false, {dest, coord, src_resource(resource, swizzle), src_sampler(sampler), lod}
    );
  }
  // texldd: the texels at an explicit gradient (Microsoft Learn, texldd)
  void sample_d(
      const std::vector<DWORD> &dest, const std::vector<DWORD> &coord, UINT resource, UINT sampler,
      const std::vector<DWORD> &ddx, const std::vector<DWORD> &ddy, DWORD swizzle
  ) {
    instruction(
        D3D10_SB_OPCODE_SAMPLE_D, false, {dest, coord, src_resource(resource, swizzle), src_sampler(sampler), ddx, ddy}
    );
  }

  void if_nz(const std::vector<DWORD> &value) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_IF) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((DWORD)(1 + value.size())) |
                       ENCODE_D3D10_SB_INSTRUCTION_TEST_BOOLEAN(D3D10_SB_INSTRUCTION_TEST_NONZERO));
    program_.insert(program_.end(), value.begin(), value.end());
  }
  void else_() {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_ELSE) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1));
  }
  void endif() {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_ENDIF) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1));
  }
  void loop() {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_LOOP) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1));
  }
  void endloop() {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_ENDLOOP) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1));
  }
  void break_() {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_BREAK) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1));
  }
  void breakc_nz(const std::vector<DWORD> &value) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_BREAKC) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((DWORD)(1 + value.size())) |
                       ENCODE_D3D10_SB_INSTRUCTION_TEST_BOOLEAN(D3D10_SB_INSTRUCTION_TEST_NONZERO));
    program_.insert(program_.end(), value.begin(), value.end());
  }
  void call(UINT label) {
    const std::vector<DWORD> operand = {
        ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_0_COMPONENT) |
            ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_LABEL) |
            ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) |
            ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32),
        label};
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_CALL) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((DWORD)(1 + operand.size())));
    program_.insert(program_.end(), operand.begin(), operand.end());
  }
  void label(UINT id) {
    const std::vector<DWORD> operand = {
        ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_0_COMPONENT) |
            ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_LABEL) |
            ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) |
            ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32),
        id};
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_LABEL) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((DWORD)(1 + operand.size())));
    program_.insert(program_.end(), operand.begin(), operand.end());
  }

  // the end of a pixel whose value is not zero: what D3D9's texkill is (the pixel is not written, and the target keeps
  // what it had there)
  void discard_if_nonzero(const std::vector<DWORD> &value) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DISCARD) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((DWORD)(1 + value.size())) |
                       ENCODE_D3D10_SB_INSTRUCTION_TEST_BOOLEAN(D3D10_SB_INSTRUCTION_TEST_NONZERO));
    program_.insert(program_.end(), value.begin(), value.end());
  }

  // ---- instructions ---------------------------------------------------------------------------------------------
  // one instruction: its opcode, whether it saturates its result, and the operands' tokens
  void instruction(
      D3D10_SB_OPCODE_TYPE opcode, bool saturate, std::initializer_list<std::vector<DWORD>> operands
  ) {
    const auto start = program_.size();
    program_.push_back(0);
    for (const auto &operand : operands)
      program_.insert(program_.end(), operand.begin(), operand.end());
    program_[start] = ENCODE_D3D10_SB_OPCODE_TYPE(opcode) |
                      ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((DWORD)(program_.size() - start)) |
                      ENCODE_D3D10_SB_INSTRUCTION_SATURATE(saturate) |
                      // factors stay in the order written: rcp(0) * 0 * 2 is 0, and (rcp(0) * 2) * 0 is NaN
                      ENCODE_D3D11_SB_INSTRUCTION_PRECISE_VALUES(opcode == D3D10_SB_OPCODE_MUL ? 0xF : 0);
  }

  // the container: the two signatures, then the program and its ret
  std::vector<DWORD> container() const {
    // buffer references become known while emitting the body. declarations precede its first instruction.
    const auto words = 2 + 1 + buffers_.size() + program_.size() + 1;
    std::vector<DWORD> shex;
    shex.reserve(words);
    shex.push_back(ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN((UINT)stage_, 5, 0));
    shex.push_back((DWORD)words);
    // as HLSL's compiler declares unless it is told /Gis. a position is still computed as written (airconv's UseFastMath)
    shex.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS) |
                   ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1) |
                   ENCODE_D3D10_SB_GLOBAL_FLAGS(D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED));
    shex.insert(shex.end(), buffers_.begin(), buffers_.end());
    shex.insert(shex.end(), program_.begin(), program_.end());
    shex.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_RET) |
                   ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1));

    const auto isgn = signature(inputs_, true);
    const auto osgn = signature(outputs_, false);

    struct Chunk {
      char fourcc[4];
      const std::vector<DWORD> *data;
    };
    const Chunk chunks[] = {{{'I', 'S', 'G', 'N'}, &isgn}, {{'O', 'S', 'G', 'N'}, &osgn}, {{'S', 'H', 'E', 'X'}, &shex}};

    // 'DXBC', the checksum (filled in below), the version, the container's size, and the offsets of the chunks
    constexpr UINT kHeaderWords = 4 + 1 + 1 + 1 + 1;
    std::vector<DWORD> container;
    container.reserve(kHeaderWords + std::size(chunks) * 3 + isgn.size() + osgn.size() + shex.size());
    container.push_back(0x43425844); // 'DXBC', little endian
    container.push_back(0);          // checksum[0]
    container.push_back(0);          // checksum[1]
    container.push_back(0);          // checksum[2]
    container.push_back(0);          // checksum[3]
    container.push_back(1);          // version
    const UINT size_word = (UINT)container.size();
    container.push_back(0);          // the container's size, filled in below
    container.push_back(ARRAYSIZE(chunks));
    const UINT offsets_word = (UINT)container.size();
    container.resize(container.size() + ARRAYSIZE(chunks), 0);

    UINT word = (UINT)container.size();
    for (UINT at = 0; at < ARRAYSIZE(chunks); at++) {
      container[offsets_word + at] = word * 4;
      container.push_back(((DWORD)(BYTE)chunks[at].fourcc[0]) | ((DWORD)(BYTE)chunks[at].fourcc[1] << 8) |
                          ((DWORD)(BYTE)chunks[at].fourcc[2] << 16) | ((DWORD)(BYTE)chunks[at].fourcc[3] << 24));
      container.push_back((DWORD)chunks[at].data->size() * 4);
      container.insert(container.end(), chunks[at].data->begin(), chunks[at].data->end());
      word = (UINT)container.size();
    }
    container[size_word] = (DWORD)container.size() * 4;

    // the checksum Direct3D refuses a container without, which this build's own check (d3d11_pipeline_cache.cpp) asks
    // for as well: the hash of what follows the checksum, which is the container's bytes from the version on
    const auto hash = md5::hashDxbcBinary(container.data(), container.size() * sizeof(DWORD));
    memcpy(&container[1], hash.data.data(), sizeof(hash.data));
    return container;
  }

private:
  void raw(D3D10_SB_OPCODE_TYPE opcode, std::initializer_list<DWORD> following) {
    program_.push_back(ENCODE_D3D10_SB_OPCODE_TYPE(opcode) |
                       ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((DWORD)(1 + following.size())));
    program_.insert(program_.end(), following.begin(), following.end());
  }

  // a signature chunk, as shader model 5 writes one (which is what a compiler's own container has: a signature of
  // chrome's, its count and the offset of the entries, then six words of each element, then the names): the elements,
  // each with the offset of its name, and the names themselves
  static std::vector<DWORD> signature(const std::vector<SignatureElement> &elements, bool input) {
    const UINT count = (UINT)elements.size();
    // the header is the count and the offset of the first element, which follows the two
    constexpr UINT kHeaderBytes = 2 * sizeof(DWORD);
    // an element is 24 bytes: the name's offset, its index, the system value, the component type, the register, and
    // the two mask bytes with the padding after them
    constexpr UINT kElementBytes = 6 * sizeof(DWORD);

    std::vector<DWORD> chunk;
    chunk.push_back(count);
    chunk.push_back(kHeaderBytes);

    std::vector<char> strings;
    for (UINT at = 0; at < count; at++) {
      const UINT name_offset = kHeaderBytes + kElementBytes * count + (UINT)strings.size();
      chunk.push_back(name_offset);
      chunk.push_back(elements[at].index);
      chunk.push_back(elements[at].system_value);
      chunk.push_back(elements[at].semantic.empty() ? D3D_REGISTER_COMPONENT_UNKNOWN : elements[at].component_type);
      chunk.push_back(elements[at].reg);
      const BYTE mask = (BYTE)elements[at].mask;
      // an input's second mask byte says which components the shader always reads, an output's which it never writes
      const BYTE mask_word[4] = {mask, (BYTE)(input ? mask : 0), 0, 0};
      DWORD packed = 0;
      memcpy(&packed, mask_word, sizeof(packed));
      chunk.push_back(packed);
      strings.insert(strings.end(), elements[at].semantic.begin(), elements[at].semantic.end());
      strings.push_back('\0');
      // the names are padded to four bytes with the byte a compiler pads them with
      while (strings.size() % 4)
        strings.push_back((char)0xAB);
    }
    const UINT words = (UINT)(strings.size() / 4);
    for (UINT at = 0; at < words; at++) {
      DWORD word = 0;
      memcpy(&word, strings.data() + at * 4, 4);
      chunk.push_back(word);
    }
    return chunk;
  }

  Stage stage_;
  std::vector<SignatureElement> inputs_;
  std::vector<SignatureElement> outputs_;
  UINT buffer_mask_ = 0;
  std::vector<DWORD> buffers_, program_;
};

} // namespace mullion::d3d9::dxbc
