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

#include "dxbc_instructions.hpp"
#include "dxbc_converter.hpp"
#include "shader_common.hpp"
#include "DXBCParser/ShaderBinary.h"

namespace mullion::dxbc {

static thread_local const char *refused;

void
Refuse(const char *reason) {
  if (!refused)
    refused = reason;
}

const char *
Refused() {
  return refused;
}

void
ResetRefused() {
  refused = nullptr;
}

auto readOperandRelativeIndex(
  const microsoft::D3D10ShaderBinary::COperandIndex &OpIndex, uint32_t phase,
  uint32_t offset = 0
) -> OperandIndex {
  using namespace microsoft;
  switch (OpIndex.m_RelRegType) {
  case D3D10_SB_OPERAND_TYPE_TEMP: {
    return IndexByTempComponent{
      .regid = OpIndex.m_RelIndex,
      .phase = phase,
      .component = (uint8_t)OpIndex.m_ComponentName,
      .offset = offset,
    };
  }

  case D3D10_SB_OPERAND_TYPE_INDEXABLE_TEMP: {
    return IndexByIndexableTempComponent{
      .regfile = OpIndex.m_RelIndex,
      .regid = OpIndex.m_RelIndex1,
      .phase = phase,
      .component = (uint8_t)OpIndex.m_ComponentName,
      .offset = offset,
    };
  }

  case D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT_ID:
    return IndexByOutputControlPointId{.offset = offset};

  default:
    break;
  };
  Refuse("an unhandled relative operand index");
  return OperandIndex{};
};

auto readOperandIndex(
  const microsoft::D3D10ShaderBinary::COperandIndex &OpIndex,
  const microsoft::D3D10_SB_OPERAND_INDEX_REPRESENTATION indexType,
  uint32_t phase
) -> OperandIndex {
  using namespace microsoft;

  switch (indexType) {
  case D3D10_SB_OPERAND_INDEX_IMMEDIATE32:
    DXASSERT_DXBC(OpIndex.m_RelRegType == D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
    return OpIndex.m_RegIndex;

  case D3D10_SB_OPERAND_INDEX_IMMEDIATE64:
    DXASSERT_DXBC(false);
    break;

  case D3D10_SB_OPERAND_INDEX_RELATIVE: {
    return readOperandRelativeIndex(OpIndex, phase, 0);
  };

  case D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE: {
    return readOperandRelativeIndex(OpIndex, phase, OpIndex.m_RegIndex);
  }

  default:
    break;
  }
  Refuse("an unhandled operand index");
  return OperandIndex{};
};

auto readDstOperand(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase, OperandDataType write_type
) -> DstOperand {
  using namespace microsoft;
  switch (O.m_Type) {
  case D3D10_SB_OPERAND_TYPE_TEMP: {
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_1D);
    unsigned Reg = O.m_Index[0].m_RegIndex;
    return DstOperandTemp{
      ._ = {.mask = O.m_WriteMask >> 4, .write_type = write_type},
      .regid = Reg,
      .phase = phase,
    };
    break;
  }

  case D3D10_SB_OPERAND_TYPE_INDEXABLE_TEMP: {
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_2D);
    DXASSERT_DXBC(O.m_IndexType[0] == D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
    unsigned Reg = O.m_Index[0].m_RegIndex;

    return DstOperandIndexableTemp{
      ._ = {.mask = O.m_WriteMask >> 4, .write_type = write_type},
      .regfile = Reg,
      .regindex = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
      .phase = phase,
    };
  }

  case D3D10_SB_OPERAND_TYPE_OUTPUT: {
    unsigned Reg = O.m_Index[0].m_RegIndex;
    if (O.m_IndexType[0] == D3D10_SB_OPERAND_INDEX_IMMEDIATE32) {
      return DstOperandOutput{
      ._ = {.mask = O.m_WriteMask >> 4, .write_type = write_type},
        .regid = Reg,
        .phase = phase,
      };
    }
    return DstOperandIndexableOutput{
      ._ = {.mask = O.m_WriteMask >> 4, .write_type = write_type},
      .regindex = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
      .phase = phase,
    };
  }

  case D3D10_SB_OPERAND_TYPE_OUTPUT_DEPTH:
  case D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_GREATER_EQUAL:
  case D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_LESS_EQUAL: {
    return DstOperandOutputDepth{
      ._ = {.mask = 1, .write_type = write_type},
    };
  }
  case D3D10_SB_OPERAND_TYPE_OUTPUT_COVERAGE_MASK: {
    return DstOperandOutputCoverageMask{
      ._ = {.mask = 1, .write_type = write_type},
    };
  }
  case D3D11_SB_OPERAND_TYPE_OUTPUT_STENCIL_REF: {
    return DstOperandOutputStencilRef{
      ._ = {.mask = 1, .write_type = write_type},
    };
  }

  case D3D10_SB_OPERAND_TYPE_NULL: {
    return DstOperandNull{
      ._ = {.mask = 0, .write_type = write_type},
    };
  }

  default:
    Refuse("an unhandled destination operand type");
    return DstOperandNull{._ = {.mask = 0, .write_type = write_type}};
  }
}

auto readSrcOperandSwizzle(const microsoft::D3D10ShaderBinary::COperandBase &O
) -> Swizzle {
  using namespace microsoft;
  switch (O.m_ComponentSelection) {
  case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE:
    return Swizzle{
      .x = O.m_Swizzle[0],
      .y = O.m_Swizzle[1],
      .z = O.m_Swizzle[2],
      .w = O.m_Swizzle[3],
    };
  case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE: {
    return Swizzle{
      .x = (uint8_t)O.m_ComponentName,
      .y = (uint8_t)O.m_ComponentName,
      .z = (uint8_t)O.m_ComponentName,
      .w = (uint8_t)O.m_ComponentName,
    };
  }
  case D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE: {
    DXASSERT_DXBC(false && "can not read swizzle from mask");
    // DXASSERT_DXBC(O.m_WriteMask >> 4 == 0b1111);
    // return swizzle_identity;
  }
  }
  Refuse("a swizzle read from a mask");
  return swizzle_identity;
}

auto readSrcOperandCommon(
  const microsoft::D3D10ShaderBinary::COperandBase &O, OperandDataType read_type
) -> SrcOperandCommon {
  return SrcOperandCommon{
    .swizzle = readSrcOperandSwizzle(O),
    .abs = (O.m_Modifier & microsoft::D3D10_SB_OPERAND_MODIFIER_ABS) != 0,
    .neg = (O.m_Modifier & microsoft::D3D10_SB_OPERAND_MODIFIER_NEG) != 0,
    .read_type = read_type,
  };
}

SrcOperand readSrcOperand(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase, OperandDataType read_type
) {
  using namespace microsoft;
  using shader::common::InputAttribute;
  auto attribute = [&](InputAttribute attribute) {
    return SrcOperandAttribute{._ = readSrcOperandCommon(O, read_type), .attribute = attribute};
  };
  // its operand selects components by a mask, which says nothing about the one value there is
  auto scalar_attribute = [&](InputAttribute attribute) {
    return SrcOperandAttribute{
      ._ =
        {
          .swizzle = swizzle_identity,
          .abs = (O.m_Modifier & D3D10_SB_OPERAND_MODIFIER_ABS) != 0,
          .neg = (O.m_Modifier & D3D10_SB_OPERAND_MODIFIER_NEG) != 0,
          .read_type = read_type,
        },
      .attribute = attribute,
    };
  };
  switch (O.m_Type) {
  case D3D10_SB_OPERAND_TYPE_IMMEDIATE32: {

    DXASSERT_DXBC(O.m_Modifier == D3D10_SB_OPERAND_MODIFIER_NONE);

    const bool one = O.m_NumComponents != D3D10_SB_OPERAND_4_COMPONENT;
    return SrcOperandImmediate32{
      ._ = {swizzle_identity, false, false, read_type},
      .uvalue = {O.m_Value[0], O.m_Value[one ? 0 : 1], O.m_Value[one ? 0 : 2], O.m_Value[one ? 0 : 3]},
    };
  }

  case D3D10_SB_OPERAND_TYPE_TEMP: {
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_1D);
    unsigned Reg = O.m_Index[0].m_RegIndex;
    return SrcOperandTemp{
      ._ = readSrcOperandCommon(O, read_type),
      .regid = Reg,
      .phase = phase,
    };
  }
  case D3D10_SB_OPERAND_TYPE_INPUT: {
    if (O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_2D) {
      DXASSERT_DXBC(phase == ~0u);
      return SrcOperandInputICP{
        ._ = readSrcOperandCommon(O, read_type),
        .cpid = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
        .regid = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
      };
    }
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_1D);
    if (O.m_IndexType[0] == D3D10_SB_OPERAND_INDEX_IMMEDIATE32) {

      unsigned Reg = O.m_Index[0].m_RegIndex;
      return SrcOperandInput{
        ._ = readSrcOperandCommon(O, read_type),
        .regid = Reg,
      };
    }
    return SrcOperandIndexableInput{
      ._ = readSrcOperandCommon(O, read_type),
      .regindex = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_CONTROL_POINT: {
    return SrcOperandInputICP{
      ._ = readSrcOperandCommon(O, read_type),
      .cpid = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
      .regid = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
    };
  }
  case D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT: {
    return SrcOperandInputOCP{
      ._ = readSrcOperandCommon(O, read_type),
      .cpid = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
      .regid = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_PATCH_CONSTANT: {
    return SrcOperandInputPC{
      ._ = readSrcOperandCommon(O, read_type),
      .regindex = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
    };
  }
  case D3D10_SB_OPERAND_TYPE_INDEXABLE_TEMP: {
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_2D);
    DXASSERT_DXBC(O.m_IndexType[0] == D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
    unsigned Reg = O.m_Index[0].m_RegIndex;
    return SrcOperandIndexableTemp{
      ._ = readSrcOperandCommon(O, read_type),
      .regfile = Reg,
      .regindex = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
      .phase = phase,
    };
  }

  case D3D10_SB_OPERAND_TYPE_RASTERIZER: {
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_0D);
    DXASSERT_DXBC(false); // ?
    break;
  }
  case D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER: {
    // shader model 5.1 names the range before the index into it
    const bool ranged = O.m_IndexDimension != D3D10_SB_OPERAND_INDEX_2D;
    assert(!ranged || O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_3D);
    return SrcOperandConstantBuffer{
      ._ = readSrcOperandCommon(O, read_type),
      .rangeid = O.m_Index[0].m_RegIndex,
      .rangeindex = readOperandIndex(O.m_Index[ranged], O.m_IndexType[ranged], phase),
      .regindex = readOperandIndex(O.m_Index[1 + ranged], O.m_IndexType[1 + ranged], phase),
    };
  }
  case D3D10_SB_OPERAND_TYPE_IMMEDIATE_CONSTANT_BUFFER: {
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_1D);
    return SrcOperandImmediateConstantBuffer{
      ._ = readSrcOperandCommon(O, read_type),
      .regindex = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_GROUP_ID: return attribute(InputAttribute::ThreadGroupId);
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID: return attribute(InputAttribute::ThreadId);
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP: return attribute(InputAttribute::ThreadIdInGroup);
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP_FLATTENED:
    return attribute(InputAttribute::ThreadIdInGroupFlatten);
  case D3D11_SB_OPERAND_TYPE_INPUT_COVERAGE_MASK: return attribute(InputAttribute::CoverageMask);
  case D3D11_SB_OPERAND_TYPE_INNER_COVERAGE: return attribute(InputAttribute::InnerCoverage);
  case D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT_ID: return scalar_attribute(InputAttribute::OutputControlPointId);
  case D3D11_SB_OPERAND_TYPE_INPUT_FORK_INSTANCE_ID: return attribute(InputAttribute::ForkInstanceId);
  case D3D11_SB_OPERAND_TYPE_INPUT_JOIN_INSTANCE_ID: return attribute(InputAttribute::JoinInstanceId);
  case D3D11_SB_OPERAND_TYPE_INPUT_DOMAIN_POINT: return attribute(InputAttribute::Domain);
  case D3D10_SB_OPERAND_TYPE_INPUT_PRIMITIVEID: return scalar_attribute(InputAttribute::PrimitiveId);
  case D3D11_SB_OPERAND_TYPE_INPUT_GS_INSTANCE_ID: return attribute(InputAttribute::GSInstanceId);
  default:
    break;
  }
  Refuse("an unhandled source operand type");
  return SrcOperandImmediate32{._ = readSrcOperandCommon(O, read_type), .uvalue = {}};
};

// the index into a range of descriptors, which shader model 5.1 gives after the range's own
static OperandIndex
readRangeIndex(const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase) {
  const bool ranged = O.m_IndexDimension != microsoft::D3D10_SB_OPERAND_INDEX_1D;
  DXASSERT_DXBC(ranged || O.m_IndexType[0] == microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
  return readOperandIndex(O.m_Index[ranged], O.m_IndexType[ranged], phase);
}

auto readSrcOperandResource(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) -> SrcOperandResource {
  assert(O.m_Type == microsoft::D3D10_SB_OPERAND_TYPE_RESOURCE);
  if (O.m_IndexType[0] != microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32) {
    Refuse("an interface resource");
    return SrcOperandResource{.range_id = 0, .index = {}, .read_swizzle = {}};
  }
  return SrcOperandResource{
    .range_id = O.m_Index[0].m_RegIndex,
    .index = readRangeIndex(O, phase),
    .read_swizzle = readSrcOperandSwizzle(O)
  };
}

auto readSrcOperandSampler(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) -> SrcOperandSampler {
  return SrcOperandSampler{
    .range_id = O.m_Index[0].m_RegIndex,
    .index = readRangeIndex(O, phase),
    .gather_channel = (uint8_t)O.m_ComponentName
  };
}

auto readSrcOperandUAV(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) -> SrcOperandUAV {
  return SrcOperandUAV{
    .range_id = O.m_Index[0].m_RegIndex,
    .index = readRangeIndex(O, phase),
    .read_swizzle = readSrcOperandSwizzle(O)
  };
}

auto readSrcOperandTGSM(const microsoft::D3D10ShaderBinary::COperandBase &O
) -> SrcOperandTGSM {
  assert(
    O.m_Type == microsoft::D3D11_SB_OPERAND_TYPE_THREAD_GROUP_SHARED_MEMORY
  );
  return SrcOperandTGSM{
    .id = O.m_Index[0].m_RegIndex, .read_swizzle = readSrcOperandSwizzle(O)
  };
}

auto readDstOperandUAV(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) -> AtomicDstOperandUAV {
  return AtomicDstOperandUAV{
    .range_id = O.m_Index[0].m_RegIndex,
    .index = readRangeIndex(O, phase),
    .mask = O.m_WriteMask >> 4
  };
}

std::variant<AtomicDstOperandUAV, AtomicOperandTGSM> readAtomicDst(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) {
  if (O.m_Type == microsoft::D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW) {
    return readDstOperandUAV(O, phase);
  } else if (O.m_Type ==
             microsoft::D3D11_SB_OPERAND_TYPE_THREAD_GROUP_SHARED_MEMORY) {
    return AtomicOperandTGSM{
      .id = O.m_Index[0].m_RegIndex, .mask = O.m_WriteMask >> 4
    };
  }
  Refuse("an atomic operation on what is neither a UAV nor groupshared memory");
  return AtomicOperandTGSM{.id = 0, .mask = 0};
}

// a gather's offset: its operand after the address in the programmable offset forms, else the immediate one
static SrcOperand
GatherOffset(const microsoft::D3D10ShaderBinary::CInstruction &Inst, bool po, bool sparse, uint32_t phase) {
  if (po)
    return readSrcOperand(Inst.m_Operands[2 + sparse], phase, OperandDataType::Integer);
  return SrcOperandImmediate32{
      ._ = {swizzle_identity, false, false, OperandDataType::Integer},
      .ivalue = {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], 0, 0},
  };
}

// a sample count's or position's operand: the rasterizer (none), or a resource the instruction reads
static std::optional<SrcOperandResource>
readRasterizerOrResource(const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase, ShaderInfo &shader_info) {
  if (O.m_Type == microsoft::D3D10_SB_OPERAND_TYPE_RASTERIZER)
    return {};
  auto src = readSrcOperandResource(O, phase);
  shader_info.srvMap[src.range_id].read = true;
  return src;
}

// what an instruction reads of a resource or UAV operand
template <typename Src>
static void
Reads(ShaderInfo &shader_info, const Src &src) {
  std::visit(
      patterns{
          [&](const SrcOperandResource &res) { shader_info.srvMap[res.range_id].read = true; },
          [&](const SrcOperandUAV &uav) {
            auto &info = shader_info.uavMap[uav.range_id];
            info.read = info.loaded = true;
          },
          [](auto) {}
      },
      src
  );
}

static OperandDataType
TexelDataType(shader::common::ScalerDataType type) {
  return type == shader::common::ScalerDataType::Uint || type == shader::common::ScalerDataType::Int
             ? OperandDataType::Integer
             : OperandDataType::Float;
}

// an atomic reads and writes its UAV
static void
ReadWrite(ShaderInfo &shader_info, const std::variant<AtomicDstOperandUAV, AtomicOperandTGSM> &dst) {
  if (auto uav = std::get_if<AtomicDstOperandUAV>(&dst))
    shader_info.uavMap[uav->range_id].read = shader_info.uavMap[uav->range_id].written = true;
}

std::variant<SrcOperandResource, SrcOperandUAV, SrcOperandTGSM> readTypelessSrc(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) {
  if (O.m_Type == microsoft::D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW) {
    return readSrcOperandUAV(O, phase);
  } else if (O.m_Type == microsoft::D3D10_SB_OPERAND_TYPE_RESOURCE) {
    return readSrcOperandResource(O, phase);
  } else if (O.m_Type ==
             microsoft::D3D11_SB_OPERAND_TYPE_THREAD_GROUP_SHARED_MEMORY) {
    return readSrcOperandTGSM(O);
  }
  Refuse("a typeless load or store of what is not a resource, a UAV or groupshared memory");
  return SrcOperandTGSM{};
}

std::variant<SrcOperandResource, SrcOperandUAV> readSrcResourceOrUAV(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) {
  if (O.m_Type == microsoft::D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW) {
    return readSrcOperandUAV(O, phase);
  } else if (O.m_Type == microsoft::D3D10_SB_OPERAND_TYPE_RESOURCE) {
    return readSrcOperandResource(O, phase);
  }
  Refuse("a resource operation on what is neither a resource nor a UAV");
  return SrcOperandResource{};
}

auto
readInstructionCommon(const microsoft::D3D10ShaderBinary::CInstruction &Inst, ShaderInfo &shader_info)
    -> InstructionCommon {
  return InstructionCommon{
      .saturate = Inst.m_bSaturate != 0,
      .precise_mask = shader_info.refactoringAllowed ? (uint8_t)Inst.m_PreciseMask : (uint8_t)0b1111
  };
};

Instruction readInstruction(
  const microsoft::D3D10ShaderBinary::CInstruction &Inst,
  ShaderInfo &shader_info, uint32_t phase
) {
  using namespace microsoft;
  // HACK: ENB will access temp register out of range
  for (unsigned i = 0; i < Inst.NumOperands(); i++) {
    auto &O = Inst.Operand(i);
    if (O.OperandType() == D3D10_SB_OPERAND_TYPE_TEMP) {
      shader_info.tempRegisterCount =
        std::max(shader_info.tempRegisterCount, O.RegIndex(0) + 1);
    }
  }
  using enum OperandDataType;
  const auto &operands = Inst.m_Operands;
  auto dst = [&](unsigned i, OperandDataType type) { return readDstOperand(operands[i], phase, type); };
  auto src = [&](unsigned i, OperandDataType type) { return readSrcOperand(operands[i], phase, type); };
  auto common = [&] { return readInstructionCommon(Inst, shader_info); };
  // a feedback form's residency code, its destination after the value's
  auto residency = [&](bool feedback) { return feedback ? std::optional(dst(1, Integer)) : std::nullopt; };
  auto float_unary = [&](FloatUnaryOp op) {
    return InstFloatUnaryOp{._ = common(), .op = op, .dst = dst(0, Float), .src = src(1, Float)};
  };
  auto float_binary = [&](FloatBinaryOp op) {
    return InstFloatBinaryOp{
      ._ = common(), .op = op, .dst = dst(0, Float), .src0 = src(1, Float), .src1 = src(2, Float)
    };
  };
  auto float_compare = [&](FloatComparison cmp) {
    return InstFloatCompare{
      ._ = common(), .cmp = cmp, .dst = dst(0, Integer), .src0 = src(1, Float), .src1 = src(2, Float)
    };
  };
  auto dot = [&](uint8_t dimension) {
    return InstDotProduct{
      ._ = common(), .dst = dst(0, Float), .src0 = src(1, Float), .src1 = src(2, Float), .dimension = dimension
    };
  };
  auto integer_unary = [&](IntegerUnaryOp op) {
    return InstIntegerUnaryOp{.op = op, .dst = dst(0, Integer), .src = src(1, Integer)};
  };
  auto integer_binary = [&](IntegerBinaryOp op) {
    return InstIntegerBinaryOp{.op = op, .dst = dst(0, Integer), .src0 = src(1, Integer), .src1 = src(2, Integer)};
  };
  auto integer_wide = [&](IntegerBinaryOpWithTwoDst op) {
    return InstIntegerBinaryOpWithTwoDst{
      ._ = common(),
      .op = op,
      .dst_hi = dst(0, Integer),
      .dst_low = dst(1, Integer),
      .src0 = src(2, Integer),
      .src1 = src(3, Integer),
    };
  };
  auto integer_compare = [&](IntegerComparison cmp) {
    return InstIntegerCompare{.cmp = cmp, .dst = dst(0, Integer), .src0 = src(1, Integer), .src1 = src(2, Integer)};
  };
  auto convert = [&](ConversionOp op, OperandDataType to, OperandDataType from) {
    return InstConvert{.op = op, .dst = dst(0, to), .src = src(1, from)};
  };
  auto derivative = [&](bool ddy, bool coarse) {
    return InstPartialDerivative{
      ._ = common(), .dst = dst(0, Float), .src = src(1, Float), .ddy = ddy, .coarse = coarse
    };
  };
  // an immediate form's first operand takes the original value
  auto original = [&](bool immediate) {
    return immediate ? dst(0, Integer) : DstOperandSideEffect{._ = {.mask = 0b1111, .write_type = Integer}};
  };
  auto atomic = [&](AtomicBinaryOp op) -> Instruction {
    if (Inst.NumOperands() < 3 || Inst.NumOperands() > std::size(operands)) {
      Refuse("malformed atomic instruction");
      return InstNop{};
    }
    unsigned first = Inst.NumOperands() - 3;
    auto inst = InstAtomicBinOp{
      .op = op,
      .dst = readAtomicDst(operands[first], phase),
      .dst_address = src(first + 1, Integer),
      .src = src(first + 2, Integer),
      .dst_original = original(first),
    };
    ReadWrite(shader_info, inst.dst);
    return inst;
  };
  // the register an instruction interpolates itself
  auto pulled = [&] {
    assert(operands[1].m_Type == D3D10_SB_OPERAND_TYPE_INPUT);
    assert(operands[1].m_IndexType[0] == D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
    auto regid = operands[1].m_Index[0].m_RegIndex;
    shader_info.pull_mode_reg_mask |= (1 << regid);
    return regid;
  };
  auto vec4_aligned = [](const SrcOperand &offset) {
    auto imm = std::get_if<SrcOperandImmediate32>(&offset);
    return imm && (imm->uvalue[0] & 0xF) == 0;
  };
  switch (Inst.m_OpCode) {
  case D3D10_SB_OPCODE_MOV: {
    return InstMov{
      ._ = common(),
      .dst = dst(0, Float),
      .src = src(1, Float),
    };
  }
  case D3D10_SB_OPCODE_MOVC: {
    return InstMovConditional{
      ._ = common(),
      .dst = dst(0, Float),
      .src_cond = src(1, Integer),
      .src0 = src(2, Float),
      .src1 = src(3, Float),
    };
  }
  case D3D11_SB_OPCODE_SWAPC: {
    return InstSwapConditional{
      .dst0 = dst(0, Float),
      .dst1 = dst(1, Float),
      .src_cond = src(2, Integer),
      .src0 = src(3, Float),
      .src1 = src(4, Float),
    };
  }
  case D3D10_SB_OPCODE_SAMPLE:
  case D3D10_SB_OPCODE_SAMPLE_B:
  case D3D10_SB_OPCODE_SAMPLE_D:
  case D3D10_SB_OPCODE_SAMPLE_L:
  case D3D10_SB_OPCODE_SAMPLE_C:
  case D3D10_SB_OPCODE_SAMPLE_C_LZ:
  case D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK: {
    auto is = [&](auto... op) { return ((Inst.m_OpCode == op) || ...); };
    bool clamps = is(
        D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK, D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK,
        D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK, D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK
    );
    bool feedback = clamps || is(D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK, D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK);
    bool level_zero = is(D3D10_SB_OPCODE_SAMPLE_C_LZ, D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK);
    bool compares = level_zero || is(D3D10_SB_OPCODE_SAMPLE_C, D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK);
    // after the sampler, in this order: the reference, what chooses the level, the clamp
    unsigned at = 4 + feedback;
    auto next = [&] { return src(at++, Float); };
    auto level = [&]() -> decltype(InstSample::level) {
      if (is(D3D10_SB_OPCODE_SAMPLE_B, D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK))
        return InstSample::Biased{next()};
      if (is(D3D10_SB_OPCODE_SAMPLE_D, D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK))
        return InstSample::Gradients{next(), next()};
      if (is(D3D10_SB_OPCODE_SAMPLE_L, D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK))
        return InstSample::Level{next()};
      if (level_zero)
        return InstSample::LevelZero{};
      return InstSample::Quad{};
    };
    auto inst = InstSample{
        .dst = dst(0, Float),
        .feedback = residency(feedback),
        .src_address = src(1 + feedback, Float),
        .src_resource = readSrcOperandResource(operands[2 + feedback], phase),
        .src_sampler = readSrcOperandSampler(operands[3 + feedback], phase),
        .offsets = {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
        .src_reference = compares ? std::optional(next()) : std::nullopt,
        .level = level(),
        // a null operand leaves it out
        .min_lod_clamp = clamps && operands[at].OperandType() != D3D10_SB_OPERAND_TYPE_NULL
                             ? std::optional(next())
                             : std::nullopt,
    };
    auto &srv = shader_info.srvMap[inst.src_resource.range_id];
    (compares ? srv.compared : srv.sampled) = true;
    return inst;
  }
  case D3D10_1_SB_OPCODE_GATHER4:
  case D3D11_SB_OPCODE_GATHER4_C:
  case D3D11_SB_OPCODE_GATHER4_PO:
  case D3D11_SB_OPCODE_GATHER4_PO_C:
  case D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK: {
    auto is = [&](auto... op) { return ((Inst.m_OpCode == op) || ...); };
    bool feedback = is(
        D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK, D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK,
        D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK, D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK
    );
    bool compares = is(
        D3D11_SB_OPCODE_GATHER4_C, D3D11_SB_OPCODE_GATHER4_PO_C, D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK,
        D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK
    );
    // the programmable offset's forms take it as an operand after the address
    bool po = is(
        D3D11_SB_OPCODE_GATHER4_PO, D3D11_SB_OPCODE_GATHER4_PO_C, D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK,
        D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK
    );
    auto src_resource = readSrcOperandResource(operands[2 + po + feedback], phase);
    auto &srv = shader_info.srvMap[src_resource.range_id];
    (compares ? srv.compared : srv.sampled) = true;
    return InstGather{
        .dst = dst(0, compares ? Float : TexelDataType(srv.scaler_type)),
        .feedback = residency(feedback),
        .src_address = src(1 + feedback, Float),
        .offset = GatherOffset(Inst, po, feedback, phase),
        .src_resource = src_resource,
        .src_sampler = readSrcOperandSampler(operands[3 + po + feedback], phase),
        .src_reference =
            compares ? std::optional(src(4 + po + feedback, Float)) : std::nullopt,
    };
  }
  case D3D10_1_SB_OPCODE_SAMPLE_INFO: {
    bool return_uint = Inst.m_InstructionReturnType == D3D10_SB_INSTRUCTION_RETURN_UINT;
    auto resource = readRasterizerOrResource(operands[1], phase, shader_info);
    return InstSampleInfo{
        .dst = dst(0, return_uint ? Integer : Float),
        .src = resource,
        .uint_result = return_uint,
        .read_swizzle = readSrcOperandSwizzle(operands[1]),
    };
  }
  case D3D10_1_SB_OPCODE_SAMPLE_POS: {
    auto resource = readRasterizerOrResource(operands[1], phase, shader_info);
    return InstSamplePos{
        .dst = dst(0, Float),
        .src = resource,
        .src_sample_index = src(2, Integer),
        .read_swizzle = readSrcOperandSwizzle(operands[1]),
    };
  }
  case D3D11_SB_OPCODE_BUFINFO: {
    auto inst = InstBufferInfo{
      .dst = dst(0, Integer),
      .src = readSrcResourceOrUAV(operands[1], phase),
    };
    Reads(shader_info, inst.src);
    return inst;
  }
  case D3D10_SB_OPCODE_RESINFO: {
    InstResourceInfo::M modifier =
      Inst.m_ResInfoReturnType == D3D10_SB_RESINFO_INSTRUCTION_RETURN_UINT       ? InstResourceInfo::M::uint
      : Inst.m_ResInfoReturnType == D3D10_SB_RESINFO_INSTRUCTION_RETURN_RCPFLOAT ? InstResourceInfo::M::rcp
                                                                                 : InstResourceInfo::M::none;
    auto inst = InstResourceInfo{
      .dst = dst(0, modifier == InstResourceInfo::M::uint ? Integer : Float),
      .src_mip_level = src(1, Integer),
      .src_resource = readSrcResourceOrUAV(operands[2], phase),
      .modifier = modifier
    };
    Reads(shader_info, inst.src_resource);
    return inst;
  }
  case D3D10_SB_OPCODE_LD:
  case D3D10_SB_OPCODE_LD_MS:
  case D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK:
  case D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK: {
    bool ms = Inst.m_OpCode == D3D10_SB_OPCODE_LD_MS || Inst.m_OpCode == D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK;
    bool s = Inst.m_OpCode == D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK || Inst.m_OpCode == D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK;
    auto src_resource = readSrcOperandResource(operands[2 + s], phase);
    auto sample_type = shader_info.srvMap[src_resource.range_id].scaler_type;
    auto inst = InstLoad{
        .dst = dst(0, TexelDataType(sample_type)),
        .src_address = src(1 + s, Integer),
        .src_resource = src_resource,
        .src_sample_index = ms ? std::optional(src(3 + s, Integer)) : std::nullopt,
        .offsets = {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
        .feedback = residency(s),
    };
    shader_info.srvMap[src_resource.range_id].read = true;
    return inst;
  }
  case D3D11_SB_OPCODE_LD_UAV_TYPED:
  case D3DWDDM1_3_SB_OPCODE_LD_UAV_TYPED_FEEDBACK: {
    bool s = Inst.m_OpCode == D3DWDDM1_3_SB_OPCODE_LD_UAV_TYPED_FEEDBACK;
    auto src_uav = readSrcOperandUAV(operands[2 + s], phase);
    auto sample_type = shader_info.uavMap[src_uav.range_id].scaler_type;
    auto inst = InstLoadUAVTyped{
        .dst = dst(0, TexelDataType(sample_type)),
        .src_address = src(1 + s, Integer),
        .src_uav = src_uav,
        .feedback = residency(s),
    };
    auto &uav = shader_info.uavMap[src_uav.range_id];
    uav.read = uav.loaded = true;
    return inst;
  }
  case D3D11_SB_OPCODE_STORE_UAV_TYPED: {
    auto dst = readDstOperandUAV(operands[0], phase);
    auto sample_type = shader_info.uavMap[dst.range_id].scaler_type;
    auto inst = InstStoreUAVTyped{
        .dst = dst,
        .src_address = src(1, Integer),
        .src = src(2, TexelDataType(sample_type)),
    };
    shader_info.uavMap[dst.range_id].written = true;
    return inst;
  }
  case D3D11_SB_OPCODE_LD_RAW:
  case D3DWDDM1_3_SB_OPCODE_LD_RAW_FEEDBACK: {
    bool s = Inst.m_OpCode == D3DWDDM1_3_SB_OPCODE_LD_RAW_FEEDBACK;
    auto inst = InstLoadRaw{
      .dst = dst(0, Integer),
      .src_byte_offset = src(1 + s, Integer),
      .src = readTypelessSrc(operands[2 + s], phase),
      .opt_flag_offset_is_vec4_aligned = false,
      .feedback = residency(s),
    };
    Reads(shader_info, inst.src);
    inst.opt_flag_offset_is_vec4_aligned = vec4_aligned(inst.src_byte_offset);
    return inst;
  }
  case D3D11_SB_OPCODE_STORE_RAW: {
    auto inst = InstStoreRaw{
      .dst = readAtomicDst(operands[0], phase),
      .dst_byte_offset = src(1, Integer),
      .src = src(2, Integer),
    };
    if (auto uav = std::get_if<AtomicDstOperandUAV>(&inst.dst))
      shader_info.uavMap[uav->range_id].written = true;
    return inst;
  }
  case D3D11_SB_OPCODE_LD_STRUCTURED:
  case D3DWDDM1_3_SB_OPCODE_LD_STRUCTURED_FEEDBACK: {
    bool s = Inst.m_OpCode == D3DWDDM1_3_SB_OPCODE_LD_STRUCTURED_FEEDBACK;
    auto inst = InstLoadStructured{
      .dst = dst(0, Integer),
      .src_address = src(1 + s, Integer),
      .src_byte_offset = src(2 + s, Integer),
      .src = readTypelessSrc(operands[3 + s], phase),
      .opt_flag_offset_is_vec4_aligned = false,
      .feedback = residency(s),
    };
    Reads(shader_info, inst.src);
    inst.opt_flag_offset_is_vec4_aligned = vec4_aligned(inst.src_byte_offset);
    return inst;
  }
  case D3D11_SB_OPCODE_STORE_STRUCTURED: {
    auto inst = InstStoreStructured{
      .dst = readAtomicDst(operands[0], phase),
      .dst_address = src(1, Integer),
      .dst_byte_offset = src(2, Integer),
      .src = src(3, Integer),
    };
    if (auto uav = std::get_if<AtomicDstOperandUAV>(&inst.dst))
      shader_info.uavMap[uav->range_id].written = true;
    return inst;
  }
  case D3D10_SB_OPCODE_DP2: return dot(2);
  case D3D10_SB_OPCODE_DP3: return dot(3);
  case D3D10_SB_OPCODE_DP4: return dot(4);
  case D3D10_SB_OPCODE_RSQ: return float_unary(FloatUnaryOp::Rsq);
  case D3D11_SB_OPCODE_RCP: return float_unary(FloatUnaryOp::Rcp);
  case D3D10_SB_OPCODE_LOG: return float_unary(FloatUnaryOp::Log2);
  case D3D10_SB_OPCODE_EXP: return float_unary(FloatUnaryOp::Exp2);
  case D3D10_SB_OPCODE_SQRT: return float_unary(FloatUnaryOp::Sqrt);
  case D3D10_SB_OPCODE_ROUND_Z: return float_unary(FloatUnaryOp::RoundZero);
  case D3D10_SB_OPCODE_ROUND_PI: return float_unary(FloatUnaryOp::RoundPositiveInf);
  case D3D10_SB_OPCODE_ROUND_NI: return float_unary(FloatUnaryOp::RoundNegativeInf);
  case D3D10_SB_OPCODE_ROUND_NE: return float_unary(FloatUnaryOp::RoundNearestEven);
  case D3D10_SB_OPCODE_FRC: return float_unary(FloatUnaryOp::Fraction);
  case D3D10_SB_OPCODE_ADD: return float_binary(FloatBinaryOp::Add);
  case D3D10_SB_OPCODE_MUL: return float_binary(FloatBinaryOp::Mul);
  case D3D10_SB_OPCODE_DIV: return float_binary(FloatBinaryOp::Div);
  case D3D10_SB_OPCODE_MAX: return float_binary(FloatBinaryOp::Max);
  case D3D10_SB_OPCODE_MIN: return float_binary(FloatBinaryOp::Min);
  case D3D10_SB_OPCODE_MAD: {
    return InstFloatMAD{
      ._ = common(),
      .dst = dst(0, Float),
      .src0 = src(1, Float),
      .src1 = src(2, Float),
      .src2 = src(3, Float),
    };
  }
  case D3D10_SB_OPCODE_IMAD:
  case D3D10_SB_OPCODE_UMAD: {
    return InstIntegerMAD{
      .dst = dst(0, Integer),
      .src0 = src(1, Integer),
      .src1 = src(2, Integer),
      .src2 = src(3, Integer),
      .is_signed = Inst.m_OpCode == D3D10_SB_OPCODE_IMAD,
    };
  }
  case D3D11_1_SB_OPCODE_MSAD: {
    shader_info.use_msad = true;
    return InstMaskedSumOfAbsDiff{
      .dst = dst(0, Integer),
      .src0 = src(1, Integer),
      .src1 = src(2, Integer),
      .src2 = src(3, Integer),
    };
  }
  case D3D10_SB_OPCODE_SINCOS: {
    return InstSinCos{
      ._ = common(),
      .dst_sin = dst(0, Float),
      .dst_cos = dst(1, Float),
      .src = src(2, Float),
    };
  }
  case D3D10_SB_OPCODE_EQ: return float_compare(FloatComparison::Equal);
  case D3D10_SB_OPCODE_GE: return float_compare(FloatComparison::GreaterEqual);
  case D3D10_SB_OPCODE_LT: return float_compare(FloatComparison::LessThan);
  case D3D10_SB_OPCODE_NE: return float_compare(FloatComparison::NotEqual);
  case D3DWDDM1_3_SB_OPCODE_CHECK_ACCESS_FULLY_MAPPED: {
    // feedback is nonzero where every texel read was mapped
    return InstIntegerCompare{
      .cmp = IntegerComparison::NotEqual,
      .dst = dst(0, Integer),
      .src0 = src(1, Integer),
      .src1 = SrcOperandImmediate32{._ = {swizzle_identity, false, false, Integer}, .uvalue = {}},
    };
  }
  case D3D10_SB_OPCODE_IEQ: return integer_compare(IntegerComparison::Equal);
  case D3D10_SB_OPCODE_INE: return integer_compare(IntegerComparison::NotEqual);
  case D3D10_SB_OPCODE_IGE: return integer_compare(IntegerComparison::SignedGreaterEqual);
  case D3D10_SB_OPCODE_ILT: return integer_compare(IntegerComparison::SignedLessThan);
  case D3D10_SB_OPCODE_UGE: return integer_compare(IntegerComparison::UnsignedGreaterEqual);
  case D3D10_SB_OPCODE_ULT: return integer_compare(IntegerComparison::UnsignedLessThan);
  case D3D10_SB_OPCODE_NOT: return integer_unary(IntegerUnaryOp::Not);
  case D3D10_SB_OPCODE_INEG: return integer_unary(IntegerUnaryOp::Neg);
  case D3D11_SB_OPCODE_BFREV: return integer_unary(IntegerUnaryOp::ReverseBits);
  case D3D11_SB_OPCODE_COUNTBITS: return integer_unary(IntegerUnaryOp::CountBits);
  case D3D11_SB_OPCODE_FIRSTBIT_HI: return integer_unary(IntegerUnaryOp::FirstHiBit);
  case D3D11_SB_OPCODE_FIRSTBIT_SHI: return integer_unary(IntegerUnaryOp::FirstHiBitSigned);
  case D3D11_SB_OPCODE_FIRSTBIT_LO: return integer_unary(IntegerUnaryOp::FirstLowBit);
  case D3D11_SB_OPCODE_BFI: {
    return InstBitFiledInsert{
      .dst = dst(0, Integer),
      .src0 = src(1, Integer),
      .src1 = src(2, Integer),
      .src2 = src(3, Integer),
      .src3 = src(4, Integer),
    };
  }
  case D3D11_SB_OPCODE_UBFE:
  case D3D11_SB_OPCODE_IBFE: {
    return InstExtractBits{
      .dst = dst(0, Integer),
      .src0 = src(1, Integer),
      .src1 = src(2, Integer),
      .src2 = src(3, Integer),
      .is_signed = Inst.m_OpCode == D3D11_SB_OPCODE_IBFE
    };
  }
  case D3D10_SB_OPCODE_ISHL: return integer_binary(IntegerBinaryOp::IShl);
  case D3D10_SB_OPCODE_ISHR: return integer_binary(IntegerBinaryOp::IShr);
  case D3D10_SB_OPCODE_USHR: return integer_binary(IntegerBinaryOp::UShr);
  case D3D10_SB_OPCODE_XOR: return integer_binary(IntegerBinaryOp::Xor);
  case D3D10_SB_OPCODE_OR: return integer_binary(IntegerBinaryOp::Or);
  case D3D10_SB_OPCODE_AND: return integer_binary(IntegerBinaryOp::And);
  case D3D10_SB_OPCODE_UMIN: return integer_binary(IntegerBinaryOp::UMin);
  case D3D10_SB_OPCODE_UMAX: return integer_binary(IntegerBinaryOp::UMax);
  case D3D10_SB_OPCODE_IMIN: return integer_binary(IntegerBinaryOp::IMin);
  case D3D10_SB_OPCODE_IMAX: return integer_binary(IntegerBinaryOp::IMax);
  case D3D10_SB_OPCODE_IADD: return integer_binary(IntegerBinaryOp::Add);
  case D3D10_SB_OPCODE_IMUL: return integer_wide(IntegerBinaryOpWithTwoDst::IMul);
  case D3D10_SB_OPCODE_UMUL: return integer_wide(IntegerBinaryOpWithTwoDst::UMul);
  case D3D10_SB_OPCODE_UDIV: return integer_wide(IntegerBinaryOpWithTwoDst::UDiv);
  case D3D11_SB_OPCODE_UADDC: return integer_wide(IntegerBinaryOpWithTwoDst::UAddCarry);
  case D3D11_SB_OPCODE_USUBB: return integer_wide(IntegerBinaryOpWithTwoDst::USubBorrow);
  case D3D11_SB_OPCODE_F16TOF32: return convert(ConversionOp::HalfToFloat, Float, Half16X16);
  case D3D11_SB_OPCODE_F32TOF16: return convert(ConversionOp::FloatToHalf, Half16X16, Float);
  case D3D10_SB_OPCODE_FTOI: return convert(ConversionOp::FloatToSigned, Integer, Float);
  case D3D10_SB_OPCODE_FTOU: return convert(ConversionOp::FloatToUnsigned, Integer, Float);
  case D3D10_SB_OPCODE_ITOF: return convert(ConversionOp::SignedToFloat, Float, Integer);
  case D3D10_SB_OPCODE_UTOF: return convert(ConversionOp::UnsignedToFloat, Float, Integer);
  case D3D10_SB_OPCODE_DERIV_RTX:
  case D3D11_SB_OPCODE_DERIV_RTX_FINE: return derivative(false, false);
  case D3D10_SB_OPCODE_DERIV_RTY:
  case D3D11_SB_OPCODE_DERIV_RTY_FINE: return derivative(true, false);
  case D3D11_SB_OPCODE_DERIV_RTX_COARSE: return derivative(false, true);
  case D3D11_SB_OPCODE_DERIV_RTY_COARSE: return derivative(true, true);
  case D3D10_1_SB_OPCODE_LOD: {
    return InstCalcLOD{
      .dst = dst(0, Float),
      .src_address = src(1, Float),
      .src_resource = readSrcOperandResource(operands[2], phase),
      .src_sampler = readSrcOperandSampler(operands[3], phase),
    };
  }
  case D3D10_SB_OPCODE_NOP: {
    return InstNop{};
  }
  case D3D11_SB_OPCODE_SYNC: {
    return InstSync{
      .uav_boundary = Inst.m_SyncFlags.bUnorderedAccessViewMemoryGlobal
                        ? InstSync::UAVBoundary::global
                        : (Inst.m_SyncFlags.bUnorderedAccessViewMemoryGroup
                             ? InstSync::UAVBoundary::group
                             : InstSync::UAVBoundary::none),
      .tgsm_memory_barrier = Inst.m_SyncFlags.bThreadGroupSharedMemory,
      .tgsm_execution_barrier = Inst.m_SyncFlags.bThreadsInGroup
    };
  }
  case D3D11_SB_OPCODE_ATOMIC_AND:
  case D3D11_SB_OPCODE_IMM_ATOMIC_AND: return atomic(AtomicBinaryOp::And);
  case D3D11_SB_OPCODE_ATOMIC_OR:
  case D3D11_SB_OPCODE_IMM_ATOMIC_OR: return atomic(AtomicBinaryOp::Or);
  case D3D11_SB_OPCODE_ATOMIC_XOR:
  case D3D11_SB_OPCODE_IMM_ATOMIC_XOR: return atomic(AtomicBinaryOp::Xor);
  case D3D11_SB_OPCODE_ATOMIC_IADD:
  case D3D11_SB_OPCODE_IMM_ATOMIC_IADD: return atomic(AtomicBinaryOp::Add);
  case D3D11_SB_OPCODE_ATOMIC_IMAX:
  case D3D11_SB_OPCODE_IMM_ATOMIC_IMAX: return atomic(AtomicBinaryOp::IMax);
  case D3D11_SB_OPCODE_ATOMIC_IMIN:
  case D3D11_SB_OPCODE_IMM_ATOMIC_IMIN: return atomic(AtomicBinaryOp::IMin);
  case D3D11_SB_OPCODE_ATOMIC_UMAX:
  case D3D11_SB_OPCODE_IMM_ATOMIC_UMAX: return atomic(AtomicBinaryOp::UMax);
  case D3D11_SB_OPCODE_ATOMIC_UMIN:
  case D3D11_SB_OPCODE_IMM_ATOMIC_UMIN: return atomic(AtomicBinaryOp::UMin);
  case D3D11_SB_OPCODE_IMM_ATOMIC_EXCH: return atomic(AtomicBinaryOp::Xchg);
  case D3D11_SB_OPCODE_ATOMIC_CMP_STORE:
  case D3D11_SB_OPCODE_IMM_ATOMIC_CMP_EXCH: {
    shader_info.use_cmp_exch = true;
    if (Inst.NumOperands() < 4 || Inst.NumOperands() > std::size(operands)) {
      Refuse("malformed atomic compare-exchange instruction");
      return InstNop{};
    }
    unsigned first = Inst.NumOperands() - 4;
    auto inst = InstAtomicImmCmpExchange{
        .dst = original(first),
        .dst_resource = readAtomicDst(operands[first], phase),
        .dst_address = src(first + 1, Integer),
        .src0 = src(first + 2, Integer),
        .src1 = src(first + 3, Integer),
    };
    ReadWrite(shader_info, inst.dst_resource);
    return inst;
  }
  case D3D11_SB_OPCODE_IMM_ATOMIC_ALLOC:
  case D3D11_SB_OPCODE_IMM_ATOMIC_CONSUME: {
    auto inst = InstAtomicImmCounter{
        .dst = dst(0, Integer),
        .uav = readDstOperandUAV(operands[1], phase),
        .consumes = Inst.m_OpCode == D3D11_SB_OPCODE_IMM_ATOMIC_CONSUME,
    };
    shader_info.uavMap[inst.uav.range_id].with_counter = true;
    return inst;
  }
  case D3D11_SB_OPCODE_EVAL_CENTROID: {
    shader_info.evaluates_centroid = true;
    return InstInterpolateCentroid{
      .dst = dst(0, Float),
      .regid = pulled(),
      .read_swizzle = readSrcOperandSwizzle(operands[1])
    };
  }
  case D3D11_SB_OPCODE_EVAL_SAMPLE_INDEX: {
    return InstInterpolateSample{
      .dst = dst(0, Float),
      .sample_index = src(2, Integer),
      .regid = pulled(),
      .read_swizzle = readSrcOperandSwizzle(operands[1])
    };
  }
  case D3D11_SB_OPCODE_EVAL_SNAPPED: {
    return InstInterpolateOffset{
      .dst = dst(0, Float),
      .offset = src(2, Integer),
      .regid = pulled(),
      .read_swizzle = readSrcOperandSwizzle(operands[1])
    };
  }
  case D3D11_SB_OPCODE_ABORT:
  case D3D11_SB_OPCODE_DEBUG_BREAK:
    // only a debug device acts on these ("abort", "debug_break": "Only valid in debug shaders"); a shader goes on
    return InstNop{};
  case D3D11_SB_OPCODE_DADD:
  case D3D11_SB_OPCODE_DMAX:
  case D3D11_SB_OPCODE_DMIN:
  case D3D11_SB_OPCODE_DMUL:
  case D3D11_SB_OPCODE_DEQ:
  case D3D11_SB_OPCODE_DGE:
  case D3D11_SB_OPCODE_DLT:
  case D3D11_SB_OPCODE_DNE:
  case D3D11_SB_OPCODE_DMOV:
  case D3D11_SB_OPCODE_DMOVC:
  case D3D11_SB_OPCODE_DTOF:
  case D3D11_SB_OPCODE_FTOD:
  case D3D11_1_SB_OPCODE_DDIV:
  case D3D11_1_SB_OPCODE_DFMA:
  case D3D11_1_SB_OPCODE_DRCP:
  case D3D11_1_SB_OPCODE_DTOI:
  case D3D11_1_SB_OPCODE_DTOU:
  case D3D11_1_SB_OPCODE_ITOD:
  case D3D11_1_SB_OPCODE_UTOD:
    // the device has no DoublePrecisionFloatShaderOps
    Refuse("unsupported: a double-precision instruction");
    return InstNop{};
  case D3D11_SB_OPCODE_INTERFACE_CALL:
    Refuse("unsupported: class linkage (fcall)");
    return InstNop{};
  default:
    Refuse("an unhandled instruction");
    return InstNop{};
  }
};

BasicBlockCondition readCondition(
  const microsoft::D3D10ShaderBinary::CInstruction &Inst, uint32_t OpIdx,
  uint32_t phase
) {
  using namespace microsoft;
  const microsoft::D3D10ShaderBinary::COperandBase &O = Inst.m_Operands[OpIdx];
  D3D10_SB_INSTRUCTION_TEST_BOOLEAN TestType = Inst.m_Test;

  return BasicBlockCondition{
    .operand = readSrcOperand(O, phase, OperandDataType::Integer),
    .test_nonzero = TestType == D3D10_SB_INSTRUCTION_TEST_NONZERO
  };
}
} // namespace mullion::dxbc
