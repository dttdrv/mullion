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

#include "dxbc_converter.hpp"
#include "../mullion/mullion_command_constants.hpp"
#include <format>

using namespace microsoft;
using namespace mullion::air;
using namespace mullion::shader::common;

namespace mullion::dxbc {

inline air::Interpolation
to_air_interpolation(microsoft::D3D10_SB_INTERPOLATION_MODE mode) {
  using namespace microsoft;
  switch (mode) {
  case D3D10_SB_INTERPOLATION_LINEAR_NOPERSPECTIVE_SAMPLE:
    return air::Interpolation::sample_no_perspective;
  case D3D10_SB_INTERPOLATION_LINEAR_SAMPLE:
    return air::Interpolation::sample_perspective;
  case D3D10_SB_INTERPOLATION_LINEAR_NOPERSPECTIVE_CENTROID:
    return air::Interpolation::centroid_no_perspective;
  case D3D10_SB_INTERPOLATION_LINEAR_CENTROID:
    return air::Interpolation::centroid_perspective;
  case D3D10_SB_INTERPOLATION_CONSTANT:
    return air::Interpolation::flat;
  case D3D10_SB_INTERPOLATION_LINEAR:
    return air::Interpolation::center_perspective;
  case D3D10_SB_INTERPOLATION_LINEAR_NOPERSPECTIVE:
    return air::Interpolation::center_no_perspective;
  default:
    Refuse("an unexpected interpolation mode");
    return air::Interpolation::center_perspective;
  }
}

// an output register's components as varyings, declared once however many elements the register has: `define` takes
// each component's name and type
static void
define_varyings(SM50ShaderInternal *sm50_shader, uint32_t reg, RegisterComponentType declared, auto &&define) {
  if (std::exchange(sm50_shader->varying_registers, sm50_shader->varying_registers | 1u << reg) >> reg & 1)
    return;
  auto types = sm50_shader->register_types(reg, declared);
  for (unsigned c = 0; c < 4; c++)
    define(c, varying_name(reg, c), varying_type(types[c]));
}

// the same from a stage that sets its vertices as a mesh's
static void
define_mesh_varyings(SM50ShaderInternal *sm50_shader, uint32_t reg, RegisterComponentType declared) {
  define_varyings(sm50_shader, reg, declared, [=](unsigned c, std::string name, air::MSLScalerOrVectorType type) {
    auto index = sm50_shader->num_mesh_vertex_data++;
    sm50_shader->func_signature.DefineMeshVertexOutput(OutputMeshData{.user = name, .type = type, .index = index});
    sm50_shader->mesh_output_handlers.push_back([=](MeshOutputContext &output) -> IREffect {
      return pop_mesh_output_vertex_data(reg, 1 << c, index, output.vertex_id, type);
    });
  });
}

// the first parameter of a signature that `matcher` takes, or an empty one
template <typename Matcher>
static Signature
FindElement(const CSignatureParser &parser, Matcher matcher) {
  const D3D11_SIGNATURE_PARAMETER *parameters;
  parser.GetParameters(&parameters);
  for (unsigned i = 0; i < parser.GetNumParameters(); i++)
    if (auto sig = Signature(parameters[i]); matcher(sig))
      return sig;
  return Signature();
}

static uint32_t
declared_register(const D3D10ShaderBinary::CInstruction &Inst) {
  return Inst.m_Operands[0].m_Index[0].m_RegIndex;
}

static uint32_t
declared_mask(const D3D10ShaderBinary::CInstruction &Inst) {
  return Inst.m_Operands[0].m_WriteMask >> 4;
}

// the element of a signature that a declaration without a system value is part of
static Signature
declared_element(const CSignatureParser &parser, const D3D10ShaderBinary::CInstruction &Inst) {
  return FindElement(parser, [reg = declared_register(Inst), mask = declared_mask(Inst)](Signature sig) {
    return sig.reg() == reg && (sig.mask() & mask);
  });
}

static void
count_register(uint32_t &registers, uint32_t reg) {
  registers = std::max(reg + 1, registers);
}

// the clip or cull distances among an output register's components
static void
add_distances(SM50ShaderInternal *sm50_shader, D3D10_SB_NAME name, uint32_t reg, uint32_t mask) {
  auto &scalars = name == D3D10_SB_NAME_CLIP_DISTANCE ? sm50_shader->clip_distance_scalars
                                                      : sm50_shader->cull_distance_scalars;
  for (unsigned i = 0; i < 4; i++)
    if (mask >> i & 1)
      scalars.push_back({.component = (uint8_t)i, .reg = (uint8_t)reg});
}

// the function's argument `index` is the resource map's `member`
static void
take_argument(SM50ShaderInternal *sm50_shader, uint32_t index, auto member) {
  sm50_shader->signature_handlers.push_back([=](SignatureContext &ctx) {
    ctx.prologue.push_back([=](struct context ctx) { ctx.resource.*member = ctx.function->getArg(index); });
  });
}

// what `value` finds is the input register's
static void
init_input_register(SM50ShaderInternal *sm50_shader, uint32_t reg, uint32_t mask, auto value) {
  sm50_shader->signature_handlers.push_back([=](SignatureContext &ctx) {
    ctx.prologue.push_back([=](struct context ctx) {
      store_at_vec4_array_masked(
          ctx, ctx.resource.input.type_int4, ctx.resource.input.ptr_int4, ctx.builder.getInt32(reg), value(ctx), mask
      );
    });
  });
}

// declarations that a stage has no case for are ignored, in every function below
static void
handle_signature_vs(
    const CSignatureParser &inputParser, const CSignatureParser &outputParser, D3D10ShaderBinary::CInstruction &Inst,
    SM50ShaderInternal *sm50_shader
) {
  auto &signature_handlers = sm50_shader->signature_handlers;
  auto &func_signature = sm50_shader->func_signature;
  auto reg = declared_register(Inst), mask = declared_mask(Inst);
  auto varyings = [&](RegisterComponentType declared) {
    define_varyings(sm50_shader, reg, declared, [&](unsigned c, std::string name, air::MSLScalerOrVectorType type) {
      uint32_t assigned_index = func_signature.DefineOutput(OutputVertex{.user = name, .type = type});
      signature_handlers.push_back([=](SignatureContext &ctx) {
        if (ctx.skip_vertex_output)
          return;
        ctx.epilogue.push_back(pop_output_reg(reg, 1 << c, assigned_index));
      });
    });
  };
  // an output that a stage without a rasterizer leaves out
  auto output = [&](IRStep step) {
    signature_handlers.push_back([=](SignatureContext &ctx) {
      if (!ctx.skip_vertex_output)
        ctx.epilogue.push_back(step);
    });
  };

  switch (Inst.m_OpCode) {
  case D3D10_SB_OPCODE_DCL_INPUT_SGV:
    count_register(sm50_shader->max_input_register, reg);
    if (Inst.m_InputDeclSGV.Name == D3D10_SB_NAME_VERTEX_ID) {
      sm50_shader->vertex_id = true;
      init_input_register(sm50_shader, reg, mask, [](struct context &ctx) { return ctx.resource.vertex_id; });
    } else if (Inst.m_InputDeclSGV.Name == D3D10_SB_NAME_INSTANCE_ID) {
      init_input_register(sm50_shader, reg, mask, [](struct context &ctx) { return ctx.resource.instance_id; });
    }
    break;
  case D3D10_SB_OPCODE_DCL_INPUT: {
    if (Inst.m_Operands[0].m_Type != D3D10_SB_OPERAND_TYPE_INPUT)
      break;
    count_register(sm50_shader->max_input_register, reg);
    auto sig = declared_element(inputParser, Inst);
    if (sig.mask() == 0)
      break;
    signature_handlers.push_back([=, type = (InputAttributeComponentType)sig.componentType(),
                                  name = sig.consistentAttributeName()](SignatureContext &ctx) {
      if (!ctx.ia_layout) {
        auto assigned_index =
            ctx.func_signature.DefineInput(InputVertexStageIn{.attribute = reg, .type = type, .name = name});
        ctx.prologue.push_back(init_input_reg(assigned_index, reg, mask));
        return;
      }
      for (unsigned i = 0; i < ctx.ia_layout->num_elements; i++) {
        if (ctx.ia_layout->elements[i].reg != reg)
          continue;
        ctx.prologue.push_back(
            pull_vertex_input(ctx.func_signature, reg, mask, ctx.ia_layout->elements[i], ctx.ia_layout->slot_mask)
        );
        break;
      }
    });
    break;
  }
  case D3D10_SB_OPCODE_DCL_OUTPUT_SIV:
    count_register(sm50_shader->max_output_register, reg);
    switch (auto name = Inst.m_OutputDeclSIV.Name) {
    case D3D10_SB_NAME_CLIP_DISTANCE:
    case D3D10_SB_NAME_CULL_DISTANCE:
      add_distances(sm50_shader, name, reg, mask);
      varyings(RegisterComponentType::Float);
      break;
    case D3D10_SB_NAME_POSITION:
      output(pop_output_reg_sanitize_pos(reg, mask, func_signature.DefineOutput(OutputPosition{.type = msl_float4})));
      break;
    case D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX:
      output(pop_output_view_index(reg, mask, func_signature.DefineOutput(OutputRenderTargetArrayIndex{}), false));
      break;
    case D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX:
      output(pop_output_view_index(reg, mask, func_signature.DefineOutput(OutputViewportArrayIndex{}), true));
      break;
    // a varying of the pixel shader's coarse shading variant (SM50_SHADER_PSO_PIXEL_SHADER_DATA's shading_rate_varying)
    case D3D12_SB_NAME_SHADING_RATE:
      varyings(RegisterComponentType::Uint);
      break;
    default:
      break;
    }
    break;
  case D3D10_SB_OPCODE_DCL_OUTPUT:
    if (Inst.m_Operands[0].m_Type != D3D10_SB_OPERAND_TYPE_OUTPUT)
      break;
    count_register(sm50_shader->max_output_register, reg);
    if (auto sig = declared_element(outputParser, Inst); sig.mask())
      varyings(sig.componentType());
    break;
  default:
    break;
  }
}

void define_barycentrics(
  SM50ShaderInternal *sm50_shader, uint32_t element, D3D10_SB_INTERPOLATION_MODE mode, bool evaluated
) {
  auto interpolation = to_air_interpolation(mode);
  bool perspective = interpolation == Interpolation::center_perspective ||
                     interpolation == Interpolation::centroid_perspective ||
                     interpolation == Interpolation::sample_perspective;
  bool sample = interpolation == Interpolation::sample_perspective || interpolation == Interpolation::sample_no_perspective;
  bool centroid =
      interpolation == Interpolation::centroid_perspective || interpolation == Interpolation::centroid_no_perspective;
  sm50_shader->shader_info.use_barycentrics = true;
  sm50_shader->ps_fine_shading |= sample || evaluated;
  sm50_shader->signature_handlers.push_back([=](SignatureContext &ctx) {
    bool rows = ctx.barycentric_rows, stepped = sample || centroid || evaluated;
    std::array<uint32_t, 3> coords{rows ? ~0u : ctx.func_signature.DefineInput(InputBarycentricCoord{.perspective = perspective})};
    for (uint32_t k = 0; rows && k < 3; k++)
      coords[k] = ctx.func_signature.DefineInput(InputFragmentStageIn{
          .user = "mullion_barycentrics" + std::to_string((perspective ? 0 : 3) + k),
          .type = msl_float,
          .interpolation = Interpolation::center_no_perspective,
          .pull_mode = false
      });
    auto position = stepped && perspective && !rows ? ctx.func_signature.DefineInput(InputPosition{Interpolation::center_no_perspective}) : ~0u;
    auto sample_index = sample ? ctx.func_signature.DefineInput(InputSampleIndex{}) : ~0u;
    auto coverage = centroid || evaluated ? ctx.func_signature.DefineInput(InputInputCoverage{}) : ~0u;
    ctx.prologue.push_back([=](struct context ctx) {
      auto &ir = ctx.builder;
      auto &b = ctx.resource.barycentrics[element];
      b.perspective = perspective;
      if (rows) {
        // already linear in the window, times 1/w where perspective
        b.center = llvm::ConstantAggregateZero::get(llvm::FixedVectorType::get(ir.getFloatTy(), 3));
        for (uint32_t k = 0; k < 3; k++)
          b.center = ir.CreateInsertElement(b.center, ctx.function->getArg(coords[k]), k);
        b.value = b.At(ir, nullptr);
      } else {
        b.value = b.center = ctx.function->getArg(coords[0]);
      }
      if (!stepped)
        return;
      if (perspective && !rows) {
        // Metal's position is where its own interpolation takes it, with 1/w there in w: 1/w is affine on the screen
        // too, so a step back along its derivatives gives the center's
        auto mtl_position = ctx.function->getArg(position);
        auto w = ir.CreateExtractElement(mtl_position, 3);
        auto xy = ir.CreateShuffleVector(mtl_position, {0, 1});
        auto off = ir.CreateFSub(ir.CreateFSub(xy, ctx.air.CreateFPUnOp(llvm::air::AIRBuilder::floor, xy)), ctx.air.getFloat2(0.5f, 0.5f));
        auto at_center = ir.CreateFSub(
            w, ir.CreateFAdd(
                   ir.CreateFMul(ctx.air.CreateDerivative(w, false), ir.CreateExtractElement(off, uint64_t(0))),
                   ir.CreateFMul(ctx.air.CreateDerivative(w, true), ir.CreateExtractElement(off, 1))
               )
        );
        b.center = ir.CreateFMul(b.center, ir.CreateVectorSplat(3, at_center));
      }
      b.ddx = ctx.air.CreateDerivative(b.center, false);
      b.ddy = ctx.air.CreateDerivative(b.center, true);
      if (~coverage)
        b.centroid = ctx.air.CreateCentroidOffset(ctx.function->getArg(coverage));
      if (sample)
        b.value = b.At(ir, ctx.air.CreateRasterizerSamplePos(ctx.function->getArg(sample_index)));
      else if (centroid)
        b.value = b.At(ir, b.centroid);
    });
  });
}

static void
handle_signature_ps(
    const CSignatureParser &inputParser, const CSignatureParser &outputParser, D3D10ShaderBinary::CInstruction &Inst,
    SM50ShaderInternal *sm50_shader
) {
  auto &signature_handlers = sm50_shader->signature_handlers;
  auto &func_signature = sm50_shader->func_signature;
  auto reg = declared_register(Inst), mask = declared_mask(Inst);
  auto type = Inst.m_Operands[0].m_Type;
  // the components of an input register the shader declares, as varyings
  auto varyings = [&](RegisterComponentType type, air::Interpolation interpolation) {
    if (interpolation == air::Interpolation::flat || type != RegisterComponentType::Float)
      sm50_shader->ps_flat_input_mask |= 1u << reg;
    else if (interpolation == air::Interpolation::center_no_perspective ||
             interpolation == air::Interpolation::centroid_no_perspective ||
             interpolation == air::Interpolation::sample_no_perspective)
      sm50_shader->ps_noperspective_input_mask |= 1u << reg;
    signature_handlers.push_back([=](SignatureContext &ctx) {
      bool centroid = interpolation == air::Interpolation::centroid_perspective ||
                      interpolation == air::Interpolation::centroid_no_perspective;
      bool pull_mode = (bool(ctx.pull_mode_reg_mask & (1 << reg)) || (ctx.pull_centroids && centroid)) &&
                       interpolation != air::Interpolation::flat;
      bool vertex_value = sm50_shader->shader_info.vertex_value_reg_mask >> reg & 1;
      for (unsigned c = 0; c < 4; c++) {
        if (!(mask >> c & 1))
          continue;
        auto assigned_index = ctx.func_signature.DefineInput(InputFragmentStageIn{
          .user = varying_name(reg, c), .type = varying_type(type), .interpolation = interpolation, .pull_mode = pull_mode,
          .vertex_value = vertex_value
        });
        if (vertex_value) {
          auto &values = ctx.resource.vertex_value_map[reg];
          values.component[c] = assigned_index;
          values.integers |= (type != RegisterComponentType::Float) << c;
          ctx.prologue.push_back(init_input_reg_at_vertex(assigned_index, reg, 1 << c, type != RegisterComponentType::Float));
          continue;
        }
        if (!pull_mode) {
          ctx.prologue.push_back(init_input_reg(assigned_index, reg, 1 << c));
          continue;
        }
        auto &interpolant = ctx.resource.interpolant_map[reg];
        interpolant.component[c] = assigned_index;
        interpolant.perspective = interpolation == air::Interpolation::sample_perspective ||
                                  interpolation == air::Interpolation::center_perspective ||
                                  interpolation == air::Interpolation::centroid_perspective;
        uint32_t sampleidx_at = ~0u;
        switch (interpolation) {
        case Interpolation::sample_perspective:
        case Interpolation::sample_no_perspective:
          sampleidx_at = ctx.func_signature.DefineInput(InputSampleIndex{});
          break;
        default:
          break;
        }
        ctx.prologue.push_back(init_input_reg_with_interpolation(assigned_index, reg, 1 << c, interpolation, sampleidx_at));
      }
    });
  };

  switch (Inst.m_OpCode) {
  case D3D10_SB_OPCODE_DCL_INPUT:
    if (type == D3D11_SB_OPERAND_TYPE_INPUT_COVERAGE_MASK) {
      sm50_shader->ps_has_coverage_input = 1;
      take_argument(
          sm50_shader, func_signature.DefineInput(InputInputCoverage{}), &io_binding_map::coverage_mask_arg
      );
    } else if (type == D3D11_SB_OPERAND_TYPE_INNER_COVERAGE) {
      // the conservative rasterizer's pixel test has it (conservative_overlap)
      sm50_shader->shader_info.use_inner_coverage = true;
    }
    break;
  case D3D10_SB_OPCODE_DCL_INPUT_PS_SIV: {
    // a system value without a case is ignored, its register still counted, as the shader may read it
    count_register(sm50_shader->max_input_register, reg);
    auto siv = Inst.m_InputPSDeclSIV.Name;
    auto interpolation =
      to_air_interpolation(Inst.m_InputPSDeclSIV.InterpolationMode);
    uint32_t assigned_index, place_at = ~0u;
    auto place = PositionPlace::center;
    sm50_shader->ps_fine_shading |=
        interpolation == Interpolation::sample_perspective || interpolation == Interpolation::sample_no_perspective;
    switch (siv) {
    case D3D10_SB_NAME_POSITION:
      if (interpolation == Interpolation::sample_no_perspective) {
        place = PositionPlace::sample;
        place_at = func_signature.DefineInput(InputSampleIndex{});
        interpolation = Interpolation::center_no_perspective;
      } else if (interpolation == Interpolation::centroid_no_perspective ||
                 interpolation == Interpolation::centroid_perspective) {
        place = PositionPlace::centroid;
        place_at = func_signature.DefineInput(InputInputCoverage{});
        interpolation = Interpolation::center_no_perspective;
      }
      assigned_index = func_signature.DefineInput(
        // the only supported interpolation for [[position]]
        InputPosition{.interpolation = interpolation}
      );
      sm50_shader->ps_position_reg = reg, sm50_shader->ps_position_mask = mask;
      break;
    case D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX:
      assert(interpolation == Interpolation::flat);
      assigned_index =
        func_signature.DefineInput(InputRenderTargetArrayIndex{});
      break;
    case D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX:
      assert(interpolation == Interpolation::flat);
      assigned_index = func_signature.DefineInput(InputViewportArrayIndex{});
      break;
    case D3D10_SB_NAME_CLIP_DISTANCE:
    case D3D10_SB_NAME_CULL_DISTANCE:
      varyings(RegisterComponentType::Float, interpolation);
      return;
    default:
      return;
    }
    signature_handlers.push_back([=](SignatureContext &ctx) {
      ctx.prologue.push_back(init_input_reg(
        assigned_index, reg, mask, siv == D3D10_SB_NAME_POSITION, place, place_at
      ));
    });
    break;
  }
  case D3D10_SB_OPCODE_DCL_INPUT_PS_SGV: {
    count_register(sm50_shader->max_input_register, reg);
    // these are not interpolated, so the declared mode is ignored: Wine's d3dcompiler_47 leaves it undefined
    uint32_t assigned_index;
    switch (Inst.m_InputPSDeclSIV.Name) {
    case D3D10_SB_NAME_IS_FRONT_FACE:
      assigned_index = func_signature.DefineInput(InputFrontFacing{});
      break;
    case D3D10_SB_NAME_SAMPLE_INDEX:
      assigned_index = func_signature.DefineInput(InputSampleIndex{});
      sm50_shader->ps_fine_shading = true;
      // D3D's number of the sample (AIRBuilder PairedSamples)
      init_input_register(sm50_shader, reg, mask, [=](struct context &ctx) {
        return ctx.air.D3DSampleIndex(ctx.function->getArg(assigned_index));
      });
      return;
    case D3D10_SB_NAME_PRIMITIVE_ID:
      sm50_shader->ps_primitive_id = true;
      signature_handlers.push_back([=](SignatureContext &ctx) {
        auto index = ctx.func_signature.DefineInput(InputPrimitiveID{});
        ctx.prologue.push_back(init_input_reg(index, reg, mask));
      });
      return;
    // the coarse pixel's rate, which the coarse shading variant finds (io_binding_map's shading_rate), 1x1 elsewhere
    case D3D12_SB_NAME_SHADING_RATE:
      init_input_register(sm50_shader, reg, mask, [](struct context &ctx) -> pvalue {
        return ctx.resource.shading_rate ? ctx.resource.shading_rate : ctx.builder.getInt32(0);
      });
      return;
    default:
      return;
    }
    signature_handlers.push_back([=](SignatureContext &ctx) {
      ctx.prologue.push_back(init_input_reg(assigned_index, reg, mask));
    });
    break;
  }
  case D3D10_SB_OPCODE_DCL_INPUT_PS: {
    count_register(sm50_shader->max_input_register, reg);
    auto interpolation = to_air_interpolation(Inst.m_InputPSDecl.InterpolationMode);
    auto sig = declared_element(inputParser, Inst);
    if (sig.mask() == 0)
      break;
    varyings(sig.componentType(), interpolation);
    sm50_shader->ps_fine_shading |=
        interpolation == Interpolation::sample_perspective || interpolation == Interpolation::sample_no_perspective;
    break;
  }
  case D3D10_SB_OPCODE_DCL_OUTPUT_SIV:
    count_register(sm50_shader->max_output_register, reg);
    break;
  case D3D10_SB_OPCODE_DCL_OUTPUT:
    switch (type) {
    case D3D10_SB_OPERAND_TYPE_OUTPUT_DEPTH:
    case D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_GREATER_EQUAL:
    case D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_LESS_EQUAL: {
      sm50_shader->ps_fine_shading = true;
      sm50_shader->ps_depth_output = true;
      signature_handlers.push_back([=](SignatureContext &ctx) {
        ctx.prologue.push_back([](struct context ctx) {
          assert(
            ctx.resource.depth_output_reg == nullptr &&
            "otherwise oDepth is defined twice"
          );
          ctx.resource.depth_output_reg =
            ctx.builder.CreateAlloca(ctx.types._float);
        });
      });
      signature_handlers.push_back([=](SignatureContext &ctx) {
        if (ctx.disable_depth_output)
          return;
        auto assigned_index = ctx.func_signature.DefineOutput(OutputDepth{
          .depth_argument =
            type == D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_GREATER_EQUAL
              ? DepthArgument::greater
            : type == D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_LESS_EQUAL
              ? DepthArgument::less
              : DepthArgument::any
        });
        // a written depth is clamped to its viewport's range (D3D11.3 17.10), and NaN to its MinDepth, which Metal
        // does only in its clamp mode and discards
        auto ranges = ctx.func_signature.DefineInput(ArgumentBindingBuffer{
          .location_index = SM50_BINDING_INDEX_DEPTH_RANGES,
          .array_size = 1,
          .memory_access = MemoryAccess::read,
          .address_space = AddressSpace::constant,
          .type = msl_float,
          .arg_name = "depth_ranges",
        });
        auto viewport = ctx.func_signature.DefineInput(InputViewportArrayIndex{});
        bool unorm24 = ctx.unorm24_depth;
        ctx.epilogue.push_back([=](struct context ctx, pvalue v) {
          auto &ir = ctx.builder;
          // an index past the last viewport selects the first ("Values outside [0..n-1] are treated as 0 for
          // indexing viewports", 15.8.1); the shader's own SV_ViewportArrayIndex input stays as written
          auto written = ctx.function->getArg(viewport);
          auto selected =
            ir.CreateSelect(ir.CreateICmpULT(written, ir.getInt32(SM50_VIEWPORTS)), written, ir.getInt32(0));
          auto range = [&](unsigned end) {
            auto index = ir.CreateAdd(ir.CreateShl(selected, 1), ir.getInt32(end));
            return ir.CreateLoad(ctx.types._float, ir.CreateGEP(ctx.types._float, ctx.function->getArg(ranges), index));
          };
          llvm::Value *depth = ir.CreateLoad(
            ctx.types._float, ir.CreateConstInBoundsGEP1_32(ctx.types._float, ctx.resource.depth_output_reg, 0)
          );
          using llvm::air::AIRBuilder;
          depth = ctx.air.CreateFPBinOp(
            AIRBuilder::fmin, range(1), ctx.air.CreateFPBinOp(AIRBuilder::fmax, range(0), depth, false), false
          );
          if (unorm24) {
            // "+0.5 and truncate" (17.11) as the floor and a carry: x + 0.5 rounds to even past 2^23. the code over
            // the maximum is the float D24's copies and clears take for it (mullion_command.metal's cs_unpack_d24)
            llvm::IRBuilderBase::FastMathFlagGuard exact(ir);
            ir.clearFastMathFlags();
            auto maximum = llvm::ConstantFP::get(ctx.types._float, double(mullion::kD24UnormMax));
            auto scaled = ir.CreateFMul(depth, maximum);
            auto floor = ctx.air.CreateFPUnOp(AIRBuilder::floor, scaled, false);
            auto carry = ir.CreateFCmpOGE(ir.CreateFSub(scaled, floor), llvm::ConstantFP::get(ctx.types._float, 0.5));
            auto code = ir.CreateFAdd(floor, ir.CreateUIToFP(carry, ctx.types._float));
            depth = ir.CreateFDiv(code, maximum);
          }
          return ir.CreateInsertValue(v, depth, {assigned_index});
        });
      });
      break;
    }
    case D3D11_SB_OPERAND_TYPE_OUTPUT_STENCIL_REF: {
      sm50_shader->ps_fine_shading = true;
      signature_handlers.push_back([=](SignatureContext &ctx) {
        ctx.prologue.push_back([](struct context ctx) {
          assert(ctx.resource.stencil_ref_reg == nullptr && "otherwise oStencil is defined twice");
          ctx.resource.stencil_ref_reg = ctx.builder.CreateAlloca(ctx.types._int);
        });
      });
      auto assigned_index = func_signature.DefineOutput(OutputStencilRef{});
      signature_handlers.push_back([=](SignatureContext &ctx) {
        ctx.epilogue.push_back([=](struct context ctx, pvalue v) {
          auto ostencil = ctx.builder.CreateLoad(
              ctx.types._int, ctx.builder.CreateConstInBoundsGEP1_32(ctx.types._int, ctx.resource.stencil_ref_reg, 0)
          );
          return ctx.builder.CreateInsertValue(v, ostencil, {assigned_index});
        });
      });
      break;
    }
    case D3D10_SB_OPERAND_TYPE_OUTPUT_COVERAGE_MASK: {
      signature_handlers.push_back([=](SignatureContext &ctx) {
        ctx.prologue.push_back([](struct context ctx) {
          assert(
            ctx.resource.coverage_mask_reg == nullptr &&
            "otherwise oMask is defined twice"
          );
          ctx.resource.coverage_mask_reg =
            ctx.builder.CreateAlloca(ctx.types._int);
        });
      });
      auto assigned_index = func_signature.DefineOutput(OutputCoverageMask{});
      signature_handlers.push_back([=](SignatureContext &ctx) {
        ctx.epilogue.push_back([=](struct context ctx, pvalue v) {
          llvm::Value *odepth = ctx.builder.CreateLoad(
            ctx.types._int,
            ctx.builder.CreateConstInBoundsGEP1_32(
              ctx.types._int, ctx.resource.coverage_mask_reg, 0
            )
          );
          if (ctx.resource.kept_samples)
            odepth = ctx.builder.CreateAnd(odepth, ctx.resource.kept_samples);
          return ctx.builder.CreateInsertValue(
            v,
            ctx.pso_sample_mask != 0xffffffff
              ? ctx.builder.CreateAnd(odepth, ctx.pso_sample_mask)
              : odepth,
            {assigned_index}
          );
        });
      });
      sm50_shader->ps_has_coverage_output = 1;
      break;
    }

    case D3D10_SB_OPERAND_TYPE_OUTPUT: {
      count_register(sm50_shader->max_output_register, reg);
      sm50_shader->pso_valid_output_reg_mask |= 1u << reg;
      auto sig = declared_element(outputParser, Inst);
      if (sig.mask() == 0) break;
      auto sig_type = sig.componentType();
      if (sig_type != RegisterComponentType::Float && sig_type != RegisterComponentType::Uint &&
          sig_type != RegisterComponentType::Int) {
        Refuse("a pixel shader output of an unknown component type");
        break;
      }
      signature_handlers.push_back([=](SignatureContext &ctx) {
        auto format = uint32_t(ctx.pixel_formats[reg]);
        auto type = component_type_from_pixel_format(air::MTLPixelFormat(format & 0xff));
        if (type == RegisterComponentType::Unknown)
          type = sig_type;
        if (ctx.dual_source_blending && reg > 1)
          return;
        auto assigned_index = ctx.func_signature.DefineOutput(OutputRenderTarget{
            .dual_source_blending = ctx.dual_source_blending,
            .index = reg,
            .type = to_msl_type(type),
        });
        if (format & SM50_PIXEL_FORMAT_CHANNELS)
          ctx.epilogue.push_back(pop_output_reg(reg, mask, assigned_index,
                                         {int(SM50_PIXEL_FORMAT_CHANNEL(format, 0)), int(SM50_PIXEL_FORMAT_CHANNEL(format, 1)),
                                          int(SM50_PIXEL_FORMAT_CHANNEL(format, 2)), int(SM50_PIXEL_FORMAT_CHANNEL(format, 3))}));
        else
          ctx.epilogue.push_back(pop_output_reg(reg, mask, assigned_index));
      });
      break;
    }
    default:
      break;
    }
    break;
  default:
    break;
  }
}

// a tessellation factor's place among its domain's, -1 for another system value
static int8_t
tess_factor_index(D3D10_SB_NAME name) {
  if (name < D3D11_SB_NAME_FINAL_QUAD_U_EQ_0_EDGE_TESSFACTOR || name > D3D11_SB_NAME_FINAL_LINE_DENSITY_TESSFACTOR)
    return -1;
  if (name <= D3D11_SB_NAME_FINAL_QUAD_V_INSIDE_TESSFACTOR)
    return name - D3D11_SB_NAME_FINAL_QUAD_U_EQ_0_EDGE_TESSFACTOR;
  if (name <= D3D11_SB_NAME_FINAL_TRI_INSIDE_TESSFACTOR)
    return name - D3D11_SB_NAME_FINAL_TRI_U_EQ_0_EDGE_TESSFACTOR;
  return name - D3D11_SB_NAME_FINAL_LINE_DETAIL_TESSFACTOR;
}

static void
handle_signature_hs(D3D10ShaderBinary::CInstruction &Inst, SM50ShaderInternal *sm50_shader, uint32_t phase) {
  auto reg = declared_register(Inst), mask = declared_mask(Inst);
  auto type = Inst.m_Operands[0].m_Type;
  bool system = Inst.m_OpCode == D3D10_SB_OPCODE_DCL_OUTPUT_SIV;
  if (Inst.m_OpCode == D3D10_SB_OPCODE_DCL_INPUT_SGV)
    count_register(sm50_shader->max_input_register, reg);
  if (Inst.m_OpCode == D3D10_SB_OPCODE_DCL_INPUT && type == D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT)
    sm50_shader->shader_info.output_control_point_read = true;
  if (!system && !(Inst.m_OpCode == D3D10_SB_OPCODE_DCL_OUTPUT && type == D3D10_SB_OPERAND_TYPE_OUTPUT))
    return;
  // the control point phase has none
  bool patch_constant = phase != ~0u;
  count_register(patch_constant ? sm50_shader->max_patch_constant_output_register : sm50_shader->max_output_register, reg);
  auto factor = system ? tess_factor_index(Inst.m_OutputDeclSIV.Name) : int8_t(-1);
  for (unsigned i = 0; i < 4 && (system ? factor >= 0 : patch_constant); i++)
    if (mask >> i & 1)
      sm50_shader->patch_constant_scalars.push_back(
          {.component = (uint8_t)i, .reg = (uint8_t)reg, .tess_factor_index = factor}
      );
}

// a domain or a geometry shader, whose function makes what it outputs a mesh's
static void
handle_signature_mesh(
    const CSignatureParser &outputParser, D3D10ShaderBinary::CInstruction &Inst, SM50ShaderInternal *sm50_shader
) {
  auto &func_signature = sm50_shader->func_signature;
  auto reg = declared_register(Inst), mask = declared_mask(Inst);
  auto type = Inst.m_Operands[0].m_Type;
  bool domain = sm50_shader->shader_type == D3D11_SB_DOMAIN_SHADER;
  auto output = [&](auto pop, pvalue MeshOutputContext::*id) {
    sm50_shader->mesh_output_handlers.push_back([=](MeshOutputContext &output) { return pop(reg, mask, output.*id); });
  };

  switch (Inst.m_OpCode) {
  // a domain shader's patch constants. its other inputs, and a geometry shader's, are in the function's signature
  // whether the shader declares them or not
  case D3D10_SB_OPCODE_DCL_INPUT_SIV:
    if (domain && tess_factor_index(Inst.m_InputDeclSIV.Name) >= 0)
      count_register(sm50_shader->max_input_register, reg);
    break;
  case D3D10_SB_OPCODE_DCL_INPUT:
    if (domain && type == D3D11_SB_OPERAND_TYPE_INPUT_PATCH_CONSTANT)
      count_register(sm50_shader->max_input_register, reg);
    break;
  // DXBC declares the primitive ID a geometry shader outputs as system generated, DXIL as the others
  case D3D10_SB_OPCODE_DCL_OUTPUT_SGV:
  case D3D10_SB_OPCODE_DCL_OUTPUT_SIV:
    count_register(sm50_shader->max_output_register, reg);
    switch (auto name = Inst.m_OpCode == D3D10_SB_OPCODE_DCL_OUTPUT_SGV ? Inst.m_OutputDeclSGV.Name
                                                                        : Inst.m_OutputDeclSIV.Name) {
    // what the pixel shader reads as the primitive ID (D3D11.3 8.17), a primitive's from its leading vertex. a domain
    // shader's function gives its primitives the patch's itself
    case D3D10_SB_NAME_PRIMITIVE_ID:
      if (domain)
        break;
      func_signature.DefineMeshPrimitiveOutput(OutputPrimitiveID{});
      output(pop_mesh_output_primitive_id, &MeshOutputContext::primitive_id);
      break;
    case D3D10_SB_NAME_CLIP_DISTANCE:
    case D3D10_SB_NAME_CULL_DISTANCE:
      add_distances(sm50_shader, name, reg, mask);
      define_mesh_varyings(sm50_shader, reg, RegisterComponentType::Float);
      break;
    case D3D10_SB_NAME_POSITION:
      func_signature.DefineMeshVertexOutput(OutputPosition{.type = msl_float4});
      output(pop_mesh_output_position, &MeshOutputContext::vertex_id);
      break;
    case D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX:
      func_signature.DefineMeshPrimitiveOutput(OutputRenderTargetArrayIndex{});
      output(pop_mesh_output_render_target_array_index, &MeshOutputContext::primitive_id);
      break;
    case D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX:
      func_signature.DefineMeshPrimitiveOutput(OutputViewportArrayIndex{});
      output(pop_mesh_output_viewport_array_index, &MeshOutputContext::primitive_id);
      break;
    // a varying, as the vertex shader's: flat in the pixel shader, so the primitive's first vertex's
    case D3D12_SB_NAME_SHADING_RATE:
      define_mesh_varyings(sm50_shader, reg, RegisterComponentType::Uint);
      break;
    default:
      break;
    }
    break;
  case D3D10_SB_OPCODE_DCL_OUTPUT:
    if (type != D3D10_SB_OPERAND_TYPE_OUTPUT)
      break;
    count_register(sm50_shader->max_output_register, reg);
    if (auto sig = declared_element(outputParser, Inst); sig.mask())
      define_mesh_varyings(sm50_shader, reg, sig.componentType());
    break;
  default:
    break;
  }
}

static void
handle_signature_cs(D3D10ShaderBinary::CInstruction &Inst, SM50ShaderInternal *sm50_shader) {
  auto &func_signature = sm50_shader->func_signature;
  if (Inst.m_OpCode != D3D10_SB_OPCODE_DCL_INPUT)
    return;
  switch (Inst.m_Operands[0].m_Type) {
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID:
    sm50_shader->reads_dispatch_position = true;
    take_argument(
        sm50_shader, func_signature.DefineInput(InputThreadPositionInGrid{}), &io_binding_map::thread_id_arg
    );
    break;
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_GROUP_ID:
    sm50_shader->reads_dispatch_position = true;
    take_argument(
        sm50_shader, func_signature.DefineInput(InputThreadgroupPositionInGrid{}), &io_binding_map::thread_group_id_arg
    );
    break;
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP:
    take_argument(
        sm50_shader, func_signature.DefineInput(InputThreadPositionInThreadgroup{}),
        &io_binding_map::thread_id_in_group_arg
    );
    break;
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP_FLATTENED:
    take_argument(
        sm50_shader, func_signature.DefineInput(InputThreadIndexInThreadgroup{}),
        &io_binding_map::thread_id_in_group_flat_arg
    );
    break;
  default:
    break;
  }
}

// a compute shader whose dispatch may come in parts (groups_work_together, device_atomics64) and that reads where its
// thread or group is in the dispatch: each part's groups are numbered from the stage-in grid's origin, which is in
// groups
void declare_dispatch_origin(SM50ShaderInternal *sm50_shader) {
  if (sm50_shader->shader_type != microsoft::D3D11_SB_COMPUTE_SHADER ||
      !(sm50_shader->groups_work_together || sm50_shader->device_atomics64) || !sm50_shader->reads_dispatch_position)
    return;
  auto index = sm50_shader->func_signature.DefineInput(InputStageInGridOrigin{});
  sm50_shader->signature_handlers.push_back([=](SignatureContext &ctx) {
    ctx.prologue.push_back([=](struct context ctx) {
      auto origin = ctx.function->getArg(index);
      auto &res = ctx.resource;
      if (res.thread_group_id_arg)
        res.thread_group_id_arg = ctx.builder.CreateAdd(res.thread_group_id_arg, origin);
      if (res.thread_id_arg)
        res.thread_id_arg = ctx.builder.CreateAdd(
            res.thread_id_arg,
            ctx.builder.CreateMul(
                origin, llvm::ConstantDataVector::get(ctx.llvm, llvm::ArrayRef<uint32_t>(sm50_shader->threadgroup_size))
            )
        );
    });
  });
}

void handle_signature(
  microsoft::CSignatureParser &inputParser,
  microsoft::CSignatureParser5 &outputParser,
  microsoft::D3D10ShaderBinary::CInstruction &Inst, SM50ShaderInternal *shader,
  uint32_t phase
) {
  switch (shader->shader_type) {
  case D3D10_SB_PIXEL_SHADER:
    return handle_signature_ps(inputParser, *outputParser.Signature(0), Inst, shader);
  case D3D10_SB_VERTEX_SHADER:
    return handle_signature_vs(inputParser, *outputParser.Signature(0), Inst, shader);
  case D3D11_SB_HULL_SHADER:
    return handle_signature_hs(Inst, shader, phase);
  case D3D11_SB_DOMAIN_SHADER:
  case D3D10_SB_GEOMETRY_SHADER:
    return handle_signature_mesh(*outputParser.Signature(0), Inst, shader);
  case D3D11_SB_COMPUTE_SHADER:
    return handle_signature_cs(Inst, shader);
  default:
    break;
  }
}

} // namespace mullion::dxbc