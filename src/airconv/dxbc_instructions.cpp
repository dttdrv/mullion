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
  switch (O.m_Type) {
  case D3D10_SB_OPERAND_TYPE_IMMEDIATE32: {

    DXASSERT_DXBC(O.m_Modifier == D3D10_SB_OPERAND_MODIFIER_NONE);

    if (O.m_NumComponents == D3D10_SB_OPERAND_4_COMPONENT) {
      return SrcOperandImmediate32{
        ._ = {swizzle_identity, false, false, read_type},
        .uvalue =
          {
            O.m_Value[0],
            O.m_Value[1],
            O.m_Value[2],
            O.m_Value[3],
          },
      };
    } else {
      return SrcOperandImmediate32{
        ._ = {swizzle_identity, false, false, read_type},
        .uvalue =
          {
            O.m_Value[0],
            O.m_Value[0],
            O.m_Value[0],
            O.m_Value[0],
          },
      };
    }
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
    if (O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_2D) {
      return SrcOperandConstantBuffer{
        ._ = readSrcOperandCommon(O, read_type),
        .rangeid = O.m_Index[0].m_RegIndex,
        .rangeindex = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
        .regindex = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
      };
    }
    assert(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_3D);
    return SrcOperandConstantBuffer{
        ._ = readSrcOperandCommon(O, read_type),
        .rangeid = O.m_Index[0].m_RegIndex,
        .rangeindex = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
        .regindex = readOperandIndex(O.m_Index[2], O.m_IndexType[2], phase),
    };
  }
  case D3D10_SB_OPERAND_TYPE_IMMEDIATE_CONSTANT_BUFFER: {
    DXASSERT_DXBC(O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_1D);
    return SrcOperandImmediateConstantBuffer{
      ._ = readSrcOperandCommon(O, read_type),
      .regindex = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_GROUP_ID: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::ThreadGroupId,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::ThreadId,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::ThreadIdInGroup,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP_FLATTENED: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::ThreadIdInGroupFlatten,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_COVERAGE_MASK: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::CoverageMask,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INNER_COVERAGE: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::InnerCoverage,
    };
  }
  case D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT_ID: {
    return SrcOperandAttribute{
      // providing swizzle here because compiler emits
      // D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE for selection mode
      ._ =
        {
          .swizzle = swizzle_identity,
          .abs = (O.m_Modifier & microsoft::D3D10_SB_OPERAND_MODIFIER_ABS) != 0,
          .neg = (O.m_Modifier & microsoft::D3D10_SB_OPERAND_MODIFIER_NEG) != 0,
          .read_type = read_type,
        },
      .attribute = shader::common::InputAttribute::OutputControlPointId,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_FORK_INSTANCE_ID: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::ForkInstanceId,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_JOIN_INSTANCE_ID: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::JoinInstanceId,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_DOMAIN_POINT: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::Domain,
    };
  }
  case D3D10_SB_OPERAND_TYPE_INPUT_PRIMITIVEID: {
    return SrcOperandAttribute{
      ._ =
        {
          .swizzle = swizzle_identity,
          .abs = (O.m_Modifier & microsoft::D3D10_SB_OPERAND_MODIFIER_ABS) != 0,
          .neg = (O.m_Modifier & microsoft::D3D10_SB_OPERAND_MODIFIER_NEG) != 0,
          .read_type = read_type,
        },
      .attribute = shader::common::InputAttribute::PrimitiveId,
    };
  }
  case D3D11_SB_OPERAND_TYPE_INPUT_GS_INSTANCE_ID: {
    return SrcOperandAttribute{
      ._ = readSrcOperandCommon(O, read_type),
      .attribute = shader::common::InputAttribute::GSInstanceId,
    };
  }
  default:
    break;
  }
  Refuse("an unhandled source operand type");
  return SrcOperandImmediate32{._ = readSrcOperandCommon(O, read_type), .uvalue = {}};
};

auto readSrcOperandResource(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) -> SrcOperandResource {
  using namespace microsoft;
  assert(O.m_Type == D3D10_SB_OPERAND_TYPE_RESOURCE);
  if (O.m_IndexType[0] == D3D10_SB_OPERAND_INDEX_IMMEDIATE32) {
    if (O.m_IndexDimension == D3D10_SB_OPERAND_INDEX_1D) {
      return SrcOperandResource{
        .range_id = O.m_Index[0].m_RegIndex,
        .index = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
        .read_swizzle = readSrcOperandSwizzle(O)
      };
    } else {
      return SrcOperandResource{
        .range_id = O.m_Index[0].m_RegIndex,
        .index = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
        .read_swizzle = readSrcOperandSwizzle(O)
      };
    }
  } else {
    Refuse("an interface resource");
    return SrcOperandResource{
        .range_id = 0, .index = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase), .read_swizzle = {}
    };
  }
}

auto readSrcOperandSampler(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) -> SrcOperandSampler {
  if (O.m_IndexDimension == microsoft::D3D10_SB_OPERAND_INDEX_1D) {
    DXASSERT_DXBC(
      O.m_IndexType[0] == microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32
    );
    return SrcOperandSampler{
      .range_id = O.m_Index[0].m_RegIndex,
      .index = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
      .gather_channel = (uint8_t)O.m_ComponentName
    };
  } else {
    return SrcOperandSampler{
      .range_id = O.m_Index[0].m_RegIndex,
      .index = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
      .gather_channel = (uint8_t)O.m_ComponentName
    };
  }
}

auto readSrcOperandUAV(
  const microsoft::D3D10ShaderBinary::COperandBase &O, uint32_t phase
) -> SrcOperandUAV {
  if (O.m_IndexDimension == microsoft::D3D10_SB_OPERAND_INDEX_1D) {
    DXASSERT_DXBC(
      O.m_IndexType[0] == microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32
    );
    return SrcOperandUAV{
      .range_id = O.m_Index[0].m_RegIndex,
      .index = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
      .read_swizzle = readSrcOperandSwizzle(O)
    };
  } else {
    return SrcOperandUAV{
      .range_id = O.m_Index[0].m_RegIndex,
      .index = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
      .read_swizzle = readSrcOperandSwizzle(O)
    };
  }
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
  if (O.m_IndexDimension == microsoft::D3D10_SB_OPERAND_INDEX_1D) {
    DXASSERT_DXBC(
      O.m_IndexType[0] == microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32
    );
    return AtomicDstOperandUAV{
      .range_id = O.m_Index[0].m_RegIndex,
      .index = readOperandIndex(O.m_Index[0], O.m_IndexType[0], phase),
      .mask = O.m_WriteMask >> 4
    };
  } else {
    return AtomicDstOperandUAV{
      .range_id = O.m_Index[0].m_RegIndex,
      .index = readOperandIndex(O.m_Index[1], O.m_IndexType[1], phase),
      .mask = O.m_WriteMask >> 4
    };
  }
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

// a feedback sample's residency code, its destination after the value's
static std::optional<DstOperand>
Feedback(const microsoft::D3D10ShaderBinary::CInstruction &Inst, bool sparse, uint32_t phase) {
  if (!sparse)
    return {};
  return readDstOperand(Inst.m_Operands[1], phase, OperandDataType::Integer);
}

// a clamped sample's minimum LOD, which a null operand leaves out
static std::optional<SrcOperand>
MinLodClamp(const microsoft::D3D10ShaderBinary::CInstruction &Inst, bool clamped, unsigned at, uint32_t phase) {
  if (!clamped || Inst.m_Operands[at].OperandType() == microsoft::D3D10_SB_OPERAND_TYPE_NULL)
    return {};
  return readSrcOperand(Inst.m_Operands[at], phase, OperandDataType::Float);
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

static AtomicBinaryOp
AtomicBinaryOpOf(microsoft::D3D10_SB_OPCODE_TYPE opcode) {
  using namespace microsoft;
  switch (opcode) {
  case D3D11_SB_OPCODE_ATOMIC_AND:
  case D3D11_SB_OPCODE_IMM_ATOMIC_AND:
    return AtomicBinaryOp::And;
  case D3D11_SB_OPCODE_ATOMIC_OR:
  case D3D11_SB_OPCODE_IMM_ATOMIC_OR:
    return AtomicBinaryOp::Or;
  case D3D11_SB_OPCODE_ATOMIC_XOR:
  case D3D11_SB_OPCODE_IMM_ATOMIC_XOR:
    return AtomicBinaryOp::Xor;
  case D3D11_SB_OPCODE_ATOMIC_IADD:
  case D3D11_SB_OPCODE_IMM_ATOMIC_IADD:
    return AtomicBinaryOp::Add;
  case D3D11_SB_OPCODE_ATOMIC_IMAX:
  case D3D11_SB_OPCODE_IMM_ATOMIC_IMAX:
    return AtomicBinaryOp::IMax;
  case D3D11_SB_OPCODE_ATOMIC_IMIN:
  case D3D11_SB_OPCODE_IMM_ATOMIC_IMIN:
    return AtomicBinaryOp::IMin;
  case D3D11_SB_OPCODE_ATOMIC_UMAX:
  case D3D11_SB_OPCODE_IMM_ATOMIC_UMAX:
    return AtomicBinaryOp::UMax;
  case D3D11_SB_OPCODE_ATOMIC_UMIN:
  case D3D11_SB_OPCODE_IMM_ATOMIC_UMIN:
    return AtomicBinaryOp::UMin;
  default:
    return AtomicBinaryOp::Xchg;
  }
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
  // HACK: ENB will access temp register out of range
  for (unsigned i = 0; i < Inst.NumOperands(); i++) {
    auto &O = Inst.Operand(i);
    if (O.OperandType() == microsoft::D3D10_SB_OPERAND_TYPE_TEMP) {
      shader_info.tempRegisterCount =
        std::max(shader_info.tempRegisterCount, O.RegIndex(0) + 1);
    }
  }
  using namespace microsoft;
  switch (Inst.m_OpCode) {
  case microsoft::D3D10_SB_OPCODE_MOV: {
    return InstMov{
      ._ = readInstructionCommon(Inst, shader_info),
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3D10_SB_OPCODE_MOVC: {
    return InstMovConditional{
      ._ = readInstructionCommon(Inst, shader_info),
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src_cond = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Float),
      .src1 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3D11_SB_OPCODE_SWAPC: {
    return InstSwapConditional{
      .dst0 = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .dst1 = readDstOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .src_cond = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Float),
      .src1 = readSrcOperand(Inst.m_Operands[4], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK:
  case microsoft::D3D10_SB_OPCODE_SAMPLE: {
    bool sparse = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK;
    auto inst = InstSample{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src_address = readSrcOperand(Inst.m_Operands[1 + sparse], phase, OperandDataType::Float),
      .src_resource = readSrcOperandResource(Inst.m_Operands[2 + sparse], phase),
      .src_sampler = readSrcOperandSampler(Inst.m_Operands[3 + sparse], phase),
      .offsets =
        {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
      .min_lod_clamp = MinLodClamp(Inst, sparse, 4 + sparse, phase),
      .feedback = Feedback(Inst, sparse, phase),
    };
    shader_info.srvMap[inst.src_resource.range_id].sampled = true;
    return inst;
  };
  case microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK:
  case microsoft::D3D10_SB_OPCODE_SAMPLE_B: {
    bool sparse = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK;
    auto inst = InstSampleBias{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src_address = readSrcOperand(Inst.m_Operands[1 + sparse], phase, OperandDataType::Float),
      .src_resource = readSrcOperandResource(Inst.m_Operands[2 + sparse], phase),
      .src_sampler = readSrcOperandSampler(Inst.m_Operands[3 + sparse], phase),
      .src_bias = readSrcOperand(Inst.m_Operands[4 + sparse], phase, OperandDataType::Float),
      .offsets =
        {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
      .min_lod_clamp = MinLodClamp(Inst, sparse, 5 + sparse, phase),
      .feedback = Feedback(Inst, sparse, phase),
    };
    shader_info.srvMap[inst.src_resource.range_id].sampled = true;
    return inst;
  };
  case microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK:
  case microsoft::D3D10_SB_OPCODE_SAMPLE_D: {
    bool sparse = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK;
    auto inst = InstSampleDerivative{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src_address = readSrcOperand(Inst.m_Operands[1 + sparse], phase, OperandDataType::Float),
      .src_resource = readSrcOperandResource(Inst.m_Operands[2 + sparse], phase),
      .src_sampler = readSrcOperandSampler(Inst.m_Operands[3 + sparse], phase),
      .src_x_derivative = readSrcOperand(Inst.m_Operands[4 + sparse], phase, OperandDataType::Float),
      .src_y_derivative = readSrcOperand(Inst.m_Operands[5 + sparse], phase, OperandDataType::Float),
      .offsets =
        {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
      .min_lod_clamp = MinLodClamp(Inst, sparse, 6 + sparse, phase),
      .feedback = Feedback(Inst, sparse, phase),
    };
    shader_info.srvMap[inst.src_resource.range_id].sampled = true;
    return inst;
  };
  case microsoft::D3D10_SB_OPCODE_SAMPLE_L:
  case microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK: {
    bool sparse = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK;
    auto inst = InstSampleLOD{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src_address = readSrcOperand(Inst.m_Operands[1 + sparse], phase, OperandDataType::Float),
      .src_resource = readSrcOperandResource(Inst.m_Operands[2 + sparse], phase),
      .src_sampler = readSrcOperandSampler(Inst.m_Operands[3 + sparse], phase),
      .src_lod = readSrcOperand(Inst.m_Operands[4 + sparse], phase, OperandDataType::Float),
      .offsets =
        {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
      .feedback = Feedback(Inst, sparse, phase),
    };
    shader_info.srvMap[inst.src_resource.range_id].sampled = true;
    return inst;
  };
  case microsoft::D3D10_SB_OPCODE_SAMPLE_C_LZ:
  case microsoft::D3D10_SB_OPCODE_SAMPLE_C:
  case microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK:
  case microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK: {
    bool sparse = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK ||
                  Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK;
    bool sparse_clamp = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK;
    bool level_zero = Inst.m_OpCode == microsoft::D3D10_SB_OPCODE_SAMPLE_C_LZ ||
                      Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK;
    auto inst = InstSampleCompare{
        .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
        .src_address = readSrcOperand(Inst.m_Operands[1 + sparse], phase, OperandDataType::Float),
        .src_resource = readSrcOperandResource(Inst.m_Operands[2 + sparse], phase),
        .src_sampler = readSrcOperandSampler(Inst.m_Operands[3 + sparse], phase),
        .src_reference = readSrcOperand(Inst.m_Operands[4 + sparse], phase, OperandDataType::Float),
        .offsets = {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
        .min_lod_clamp = MinLodClamp(Inst, sparse_clamp, 5 + sparse, phase),
        .feedback = Feedback(Inst, sparse, phase),
        .level_zero = level_zero,
    };
    shader_info.srvMap[inst.src_resource.range_id].compared = true;
    return inst;
  };
  case microsoft::D3D10_1_SB_OPCODE_GATHER4:
  case microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK:
  case microsoft::D3D11_SB_OPCODE_GATHER4_PO:
  case microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK: {
    bool sparse = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK ||
                  Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK;
    // the programmable offset's forms take it as an operand after the address
    bool po = Inst.m_OpCode == microsoft::D3D11_SB_OPCODE_GATHER4_PO ||
              Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK;
    auto src_resource = readSrcOperandResource(Inst.m_Operands[2 + po + sparse], phase);
    auto sample_type = shader_info.srvMap[src_resource.range_id].scaler_type;
    auto inst = InstGather{
        .dst = readDstOperand(Inst.m_Operands[0], phase, TexelDataType(sample_type)),
        .src_address = readSrcOperand(Inst.m_Operands[1 + sparse], phase, OperandDataType::Float),
        .src_resource = src_resource,
        .src_sampler = readSrcOperandSampler(Inst.m_Operands[3 + po + sparse], phase),
        .offset = GatherOffset(Inst, po, sparse, phase),
        .feedback = Feedback(Inst, sparse, phase),
    };
    shader_info.srvMap[src_resource.range_id].sampled = true;
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_GATHER4_C:
  case microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK:
  case microsoft::D3D11_SB_OPCODE_GATHER4_PO_C:
  case microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK: {
    bool sparse = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK ||
                  Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK;
    bool po = Inst.m_OpCode == microsoft::D3D11_SB_OPCODE_GATHER4_PO_C ||
              Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK;
    auto inst = InstGatherCompare{
        .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
        .src_address = readSrcOperand(Inst.m_Operands[1 + sparse], phase, OperandDataType::Float),
        .src_resource = readSrcOperandResource(Inst.m_Operands[2 + po + sparse], phase),
        .src_sampler = readSrcOperandSampler(Inst.m_Operands[3 + po + sparse], phase),
        .src_reference = readSrcOperand(Inst.m_Operands[4 + po + sparse], phase, OperandDataType::Float),
        .offset = GatherOffset(Inst, po, sparse, phase),
        .feedback = Feedback(Inst, sparse, phase),
    };
    shader_info.srvMap[inst.src_resource.range_id].compared = true;
    return inst;
  };
  case microsoft::D3D10_1_SB_OPCODE_SAMPLE_INFO: {
    bool return_uint = Inst.m_InstructionReturnType == D3D10_SB_INSTRUCTION_RETURN_UINT;
    auto src = readRasterizerOrResource(Inst.m_Operands[1], phase, shader_info);
    return InstSampleInfo{
        .dst =
            readDstOperand(Inst.m_Operands[0], phase, return_uint ? OperandDataType::Integer : OperandDataType::Float),
        .src = src,
        .uint_result = return_uint,
        .read_swizzle = readSrcOperandSwizzle(Inst.m_Operands[1]),
    };
  };
  case microsoft::D3D10_1_SB_OPCODE_SAMPLE_POS: {
    auto src = readRasterizerOrResource(Inst.m_Operands[1], phase, shader_info);
    return InstSamplePos{
        .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
        .src = src,
        .src_sample_index = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
        .read_swizzle = readSrcOperandSwizzle(Inst.m_Operands[1]),
    };
  };
  case microsoft::D3D11_SB_OPCODE_BUFINFO: {
    auto inst = InstBufferInfo{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src = readSrcResourceOrUAV(Inst.m_Operands[1], phase),
    };
    Reads(shader_info, inst.src);
    return inst;
  };
  case microsoft::D3D10_SB_OPCODE_RESINFO: {
    InstResourceInfo::M modifier =
      (Inst.m_ResInfoReturnType ==
       microsoft::D3D10_SB_RESINFO_INSTRUCTION_RETURN_UINT)
        ? InstResourceInfo::M::uint
      : (Inst.m_ResInfoReturnType ==
         D3D10_SB_RESINFO_INSTRUCTION_RETURN_RCPFLOAT)
        ? InstResourceInfo::M::rcp
        : InstResourceInfo::M::none;
    auto inst = InstResourceInfo{
      .dst = readDstOperand(
        Inst.m_Operands[0], phase,
        modifier == InstResourceInfo::M::uint ? OperandDataType::Integer
                                              : OperandDataType::Float
      ),
      .src_mip_level = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src_resource = readSrcResourceOrUAV(Inst.m_Operands[2], phase),
      .modifier = modifier
    };
    Reads(shader_info, inst.src_resource);
    return inst;
  };
  case microsoft::D3D10_SB_OPCODE_LD:
  case microsoft::D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK: {
    bool s = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK;
    auto src_resource = readSrcOperandResource(Inst.m_Operands[2 + s], phase);
    auto sample_type = shader_info.srvMap[src_resource.range_id].scaler_type;
    auto inst = InstLoad{
        .dst = readDstOperand(Inst.m_Operands[0], phase, TexelDataType(sample_type)),
        .src_address = readSrcOperand(Inst.m_Operands[1 + s], phase, OperandDataType::Integer),
        .src_resource = src_resource,
        .src_sample_index = {},
        .offsets = {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
        .feedback = Feedback(Inst, s, phase),
    };
    shader_info.srvMap[src_resource.range_id].read = true;
    return inst;
  };
  case microsoft::D3D10_SB_OPCODE_LD_MS:
  case microsoft::D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK: {
    bool s = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK;
    auto src_resource = readSrcOperandResource(Inst.m_Operands[2 + s], phase);
    auto sample_type = shader_info.srvMap[src_resource.range_id].scaler_type;
    auto inst = InstLoad{
        .dst = readDstOperand(Inst.m_Operands[0], phase, TexelDataType(sample_type)),
        .src_address = readSrcOperand(Inst.m_Operands[1 + s], phase, OperandDataType::Integer),
        .src_resource = src_resource,
        .src_sample_index = readSrcOperand(Inst.m_Operands[3 + s], phase, OperandDataType::Integer),
        .offsets = {Inst.m_TexelOffset[0], Inst.m_TexelOffset[1], Inst.m_TexelOffset[2]},
        .feedback = Feedback(Inst, s, phase),
    };
    shader_info.srvMap[src_resource.range_id].read = true;
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_LD_UAV_TYPED:
  case microsoft::D3DWDDM1_3_SB_OPCODE_LD_UAV_TYPED_FEEDBACK: {
    bool s = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_LD_UAV_TYPED_FEEDBACK;
    auto src_uav = readSrcOperandUAV(Inst.m_Operands[2 + s], phase);
    auto sample_type = shader_info.uavMap[src_uav.range_id].scaler_type;
    auto inst = InstLoadUAVTyped{
        .dst = readDstOperand(Inst.m_Operands[0], phase, TexelDataType(sample_type)),
        .src_address = readSrcOperand(Inst.m_Operands[1 + s], phase, OperandDataType::Integer),
        .src_uav = src_uav,
        .feedback = Feedback(Inst, s, phase),
    };
    auto &uav = shader_info.uavMap[src_uav.range_id];
    uav.read = uav.loaded = true;
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_STORE_UAV_TYPED: {
    auto dst = readDstOperandUAV(Inst.m_Operands[0], phase);
    auto sample_type = shader_info.uavMap[dst.range_id].scaler_type;
    auto inst = InstStoreUAVTyped{
        .dst = dst,
        .src_address = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
        .src = readSrcOperand(Inst.m_Operands[2], phase, TexelDataType(sample_type)),
    };
    shader_info.uavMap[dst.range_id].written = true;
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_LD_RAW:
  case microsoft::D3DWDDM1_3_SB_OPCODE_LD_RAW_FEEDBACK: {
    bool s = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_LD_RAW_FEEDBACK;
    auto inst = InstLoadRaw{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src_byte_offset = readSrcOperand(Inst.m_Operands[1 + s], phase, OperandDataType::Integer),
      .src = readTypelessSrc(Inst.m_Operands[2 + s], phase),
      .opt_flag_offset_is_vec4_aligned = false,
      .feedback = Feedback(Inst, s, phase),
    };
    Reads(shader_info, inst.src);
    std::visit(
      patterns{
        [&](const SrcOperandImmediate32 &imm) {
          inst.opt_flag_offset_is_vec4_aligned = (imm.uvalue[0] & 0xF) == 0;
        },
        [](auto) {}
      },
      inst.src_byte_offset
    );
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_STORE_RAW: {
    auto inst = InstStoreRaw{
      .dst = readAtomicDst(Inst.m_Operands[0], phase),
      .dst_byte_offset = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
    };
    if (auto uav = std::get_if<AtomicDstOperandUAV>(&inst.dst))
      shader_info.uavMap[uav->range_id].written = true;
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_LD_STRUCTURED:
  case microsoft::D3DWDDM1_3_SB_OPCODE_LD_STRUCTURED_FEEDBACK: {
    bool s = Inst.m_OpCode == microsoft::D3DWDDM1_3_SB_OPCODE_LD_STRUCTURED_FEEDBACK;
    auto inst = InstLoadStructured{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src_address = readSrcOperand(Inst.m_Operands[1 + s], phase, OperandDataType::Integer),
      .src_byte_offset = readSrcOperand(Inst.m_Operands[2 + s], phase, OperandDataType::Integer),
      .src = readTypelessSrc(Inst.m_Operands[3 + s], phase),
      .opt_flag_offset_is_vec4_aligned = false,
      .feedback = Feedback(Inst, s, phase),
    };
    Reads(shader_info, inst.src);
    std::visit(
      patterns{
        [&](const SrcOperandImmediate32 &imm) {
          inst.opt_flag_offset_is_vec4_aligned = ((imm.uvalue[0] & 0xF) == 0);
        },
        [](auto) {}
      },
      inst.src_byte_offset
    );
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_STORE_STRUCTURED: {
    auto inst = InstStoreStructured{
      .dst = readAtomicDst(Inst.m_Operands[0], phase),
      .dst_address = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .dst_byte_offset = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .src = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Integer),
    };
    if (auto uav = std::get_if<AtomicDstOperandUAV>(&inst.dst))
      shader_info.uavMap[uav->range_id].written = true;
    return inst;
  };
  case microsoft::D3D10_SB_OPCODE_DP2:
  case microsoft::D3D10_SB_OPCODE_DP3:
  case microsoft::D3D10_SB_OPCODE_DP4: {
    return InstDotProduct{
      ._ = readInstructionCommon(Inst, shader_info),
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Float),
      .dimension = (uint8_t)(Inst.m_OpCode == microsoft::D3D10_SB_OPCODE_DP2 ? 2
                             : Inst.m_OpCode == microsoft::D3D10_SB_OPCODE_DP3 ? 3
                                                                                : 4),
    };
  };
  case microsoft::D3D10_SB_OPCODE_RSQ:
  case microsoft::D3D11_SB_OPCODE_RCP:
  case microsoft::D3D10_SB_OPCODE_LOG:
  case microsoft::D3D10_SB_OPCODE_EXP:
  case microsoft::D3D10_SB_OPCODE_SQRT:
  case microsoft::D3D10_SB_OPCODE_ROUND_Z:
  case microsoft::D3D10_SB_OPCODE_ROUND_PI:
  case microsoft::D3D10_SB_OPCODE_ROUND_NI:
  case microsoft::D3D10_SB_OPCODE_ROUND_NE:
  case microsoft::D3D10_SB_OPCODE_FRC: {
    FloatUnaryOp op = FloatUnaryOp::Fraction;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_RSQ: op = FloatUnaryOp::Rsq; break;
    case microsoft::D3D11_SB_OPCODE_RCP: op = FloatUnaryOp::Rcp; break;
    case microsoft::D3D10_SB_OPCODE_LOG: op = FloatUnaryOp::Log2; break;
    case microsoft::D3D10_SB_OPCODE_EXP: op = FloatUnaryOp::Exp2; break;
    case microsoft::D3D10_SB_OPCODE_SQRT: op = FloatUnaryOp::Sqrt; break;
    case microsoft::D3D10_SB_OPCODE_ROUND_Z: op = FloatUnaryOp::RoundZero; break;
    case microsoft::D3D10_SB_OPCODE_ROUND_PI: op = FloatUnaryOp::RoundPositiveInf; break;
    case microsoft::D3D10_SB_OPCODE_ROUND_NI: op = FloatUnaryOp::RoundNegativeInf; break;
    case microsoft::D3D10_SB_OPCODE_ROUND_NE: op = FloatUnaryOp::RoundNearestEven; break;
    default: break;
    }
    return InstFloatUnaryOp{
      ._ = readInstructionCommon(Inst, shader_info),
      .op = op,
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3D10_SB_OPCODE_ADD:
  case microsoft::D3D10_SB_OPCODE_MUL:
  case microsoft::D3D10_SB_OPCODE_DIV:
  case microsoft::D3D10_SB_OPCODE_MAX:
  case microsoft::D3D10_SB_OPCODE_MIN: {
    FloatBinaryOp op = FloatBinaryOp::Min;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_ADD: op = FloatBinaryOp::Add; break;
    case microsoft::D3D10_SB_OPCODE_MUL: op = FloatBinaryOp::Mul; break;
    case microsoft::D3D10_SB_OPCODE_DIV: op = FloatBinaryOp::Div; break;
    case microsoft::D3D10_SB_OPCODE_MAX: op = FloatBinaryOp::Max; break;
    default: break;
    }
    return InstFloatBinaryOp{
      ._ = readInstructionCommon(Inst, shader_info),
      .op = op,
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3D10_SB_OPCODE_MAD: {
    return InstFloatMAD{
      ._ = readInstructionCommon(Inst, shader_info),
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Float),
      .src2 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3D10_SB_OPCODE_IMAD:
  case microsoft::D3D10_SB_OPCODE_UMAD: {
    return InstIntegerMAD{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .src2 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Integer),
      .is_signed = Inst.m_OpCode == microsoft::D3D10_SB_OPCODE_IMAD,
    };
  };
  case microsoft::D3D11_1_SB_OPCODE_MSAD: {
    shader_info.use_msad = true;
    return InstMaskedSumOfAbsDiff{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .src2 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Integer),
    };
  };
  case microsoft::D3D10_SB_OPCODE_SINCOS: {
    return InstSinCos{
      ._ = readInstructionCommon(Inst, shader_info),
      .dst_sin = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .dst_cos = readDstOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .src = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3D10_SB_OPCODE_EQ:
  case microsoft::D3D10_SB_OPCODE_GE:
  case microsoft::D3D10_SB_OPCODE_LT:
  case microsoft::D3D10_SB_OPCODE_NE: {
    FloatComparison cmp = FloatComparison::NotEqual;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_EQ: cmp = FloatComparison::Equal; break;
    case microsoft::D3D10_SB_OPCODE_GE: cmp = FloatComparison::GreaterEqual; break;
    case microsoft::D3D10_SB_OPCODE_LT: cmp = FloatComparison::LessThan; break;
    default: break;
    }
    return InstFloatCompare{
      ._ = readInstructionCommon(Inst, shader_info),
      .cmp = cmp,
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Float),
    };
  };
  case microsoft::D3DWDDM1_3_SB_OPCODE_CHECK_ACCESS_FULLY_MAPPED: {
    // feedback is nonzero where every texel read was mapped
    return InstIntegerCompare{
      .cmp = IntegerComparison::NotEqual,
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src1 = SrcOperandImmediate32{._ = {swizzle_identity, false, false, OperandDataType::Integer}, .uvalue = {}},
    };
  };
  case microsoft::D3D10_SB_OPCODE_IEQ:
  case microsoft::D3D10_SB_OPCODE_INE:
  case microsoft::D3D10_SB_OPCODE_IGE:
  case microsoft::D3D10_SB_OPCODE_ILT:
  case microsoft::D3D10_SB_OPCODE_UGE:
  case microsoft::D3D10_SB_OPCODE_ULT: {
    IntegerComparison cmp = IntegerComparison::UnsignedLessThan;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_IEQ: cmp = IntegerComparison::Equal; break;
    case microsoft::D3D10_SB_OPCODE_INE: cmp = IntegerComparison::NotEqual; break;
    case microsoft::D3D10_SB_OPCODE_IGE: cmp = IntegerComparison::SignedGreaterEqual; break;
    case microsoft::D3D10_SB_OPCODE_ILT: cmp = IntegerComparison::SignedLessThan; break;
    case microsoft::D3D10_SB_OPCODE_UGE: cmp = IntegerComparison::UnsignedGreaterEqual; break;
    default: break;
    }
    return InstIntegerCompare{
      .cmp = cmp,
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
    };
  };
  case microsoft::D3D10_SB_OPCODE_NOT:
  case microsoft::D3D10_SB_OPCODE_INEG:
  case microsoft::D3D11_SB_OPCODE_BFREV:
  case microsoft::D3D11_SB_OPCODE_COUNTBITS:
  case microsoft::D3D11_SB_OPCODE_FIRSTBIT_HI:
  case microsoft::D3D11_SB_OPCODE_FIRSTBIT_SHI:
  case microsoft::D3D11_SB_OPCODE_FIRSTBIT_LO: {
    IntegerUnaryOp op = IntegerUnaryOp::FirstLowBit;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_NOT: op = IntegerUnaryOp::Not; break;
    case microsoft::D3D10_SB_OPCODE_INEG: op = IntegerUnaryOp::Neg; break;
    case microsoft::D3D11_SB_OPCODE_BFREV: op = IntegerUnaryOp::ReverseBits; break;
    case microsoft::D3D11_SB_OPCODE_COUNTBITS: op = IntegerUnaryOp::CountBits; break;
    case microsoft::D3D11_SB_OPCODE_FIRSTBIT_HI: op = IntegerUnaryOp::FirstHiBit; break;
    case microsoft::D3D11_SB_OPCODE_FIRSTBIT_SHI: op = IntegerUnaryOp::FirstHiBitSigned; break;
    default: break;
    }
    return InstIntegerUnaryOp{
      .op = op,
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
    };
  };
  case microsoft::D3D11_SB_OPCODE_BFI: {
    return InstBitFiledInsert{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .src2 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Integer),
      .src3 = readSrcOperand(Inst.m_Operands[4], phase, OperandDataType::Integer),
    };
  };
  case microsoft::D3D11_SB_OPCODE_UBFE:
  case microsoft::D3D11_SB_OPCODE_IBFE: {
    return InstExtractBits{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .src2 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Integer),
      .is_signed = Inst.m_OpCode == microsoft::D3D11_SB_OPCODE_IBFE
    };
  };
  case microsoft::D3D10_SB_OPCODE_ISHL:
  case microsoft::D3D10_SB_OPCODE_ISHR:
  case microsoft::D3D10_SB_OPCODE_USHR:
  case microsoft::D3D10_SB_OPCODE_XOR:
  case microsoft::D3D10_SB_OPCODE_OR:
  case microsoft::D3D10_SB_OPCODE_AND:
  case microsoft::D3D10_SB_OPCODE_UMIN:
  case microsoft::D3D10_SB_OPCODE_UMAX:
  case microsoft::D3D10_SB_OPCODE_IMIN:
  case microsoft::D3D10_SB_OPCODE_IMAX:
  case microsoft::D3D10_SB_OPCODE_IADD: {
    IntegerBinaryOp op = IntegerBinaryOp::Add;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_ISHL: op = IntegerBinaryOp::IShl; break;
    case microsoft::D3D10_SB_OPCODE_ISHR: op = IntegerBinaryOp::IShr; break;
    case microsoft::D3D10_SB_OPCODE_USHR: op = IntegerBinaryOp::UShr; break;
    case microsoft::D3D10_SB_OPCODE_XOR: op = IntegerBinaryOp::Xor; break;
    case microsoft::D3D10_SB_OPCODE_OR: op = IntegerBinaryOp::Or; break;
    case microsoft::D3D10_SB_OPCODE_AND: op = IntegerBinaryOp::And; break;
    case microsoft::D3D10_SB_OPCODE_UMIN: op = IntegerBinaryOp::UMin; break;
    case microsoft::D3D10_SB_OPCODE_UMAX: op = IntegerBinaryOp::UMax; break;
    case microsoft::D3D10_SB_OPCODE_IMIN: op = IntegerBinaryOp::IMin; break;
    case microsoft::D3D10_SB_OPCODE_IMAX: op = IntegerBinaryOp::IMax; break;
    default: break;
    }
    return InstIntegerBinaryOp{
      .op = op,
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src1 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
    };
  };
  case microsoft::D3D10_SB_OPCODE_IMUL:
  case microsoft::D3D10_SB_OPCODE_UMUL:
  case microsoft::D3D10_SB_OPCODE_UDIV:
  case microsoft::D3D11_SB_OPCODE_UADDC:
  case microsoft::D3D11_SB_OPCODE_USUBB: {
    IntegerBinaryOpWithTwoDst op = IntegerBinaryOpWithTwoDst::USubBorrow;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_IMUL: op = IntegerBinaryOpWithTwoDst::IMul; break;
    case microsoft::D3D10_SB_OPCODE_UMUL: op = IntegerBinaryOpWithTwoDst::UMul; break;
    case microsoft::D3D10_SB_OPCODE_UDIV: op = IntegerBinaryOpWithTwoDst::UDiv; break;
    case microsoft::D3D11_SB_OPCODE_UADDC: op = IntegerBinaryOpWithTwoDst::UAddCarry; break;
    default: break;
    }
    return InstIntegerBinaryOpWithTwoDst{
      ._ = readInstructionCommon(Inst, shader_info),
      .op = op,
      .dst_hi = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .dst_low = readDstOperand(Inst.m_Operands[1], phase, OperandDataType::Integer),
      .src0 = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .src1 = readSrcOperand(Inst.m_Operands[3], phase, OperandDataType::Integer),
    };
  };
  case microsoft::D3D11_SB_OPCODE_F16TOF32:
  case microsoft::D3D11_SB_OPCODE_F32TOF16:
  case microsoft::D3D10_SB_OPCODE_FTOI:
  case microsoft::D3D10_SB_OPCODE_FTOU:
  case microsoft::D3D10_SB_OPCODE_ITOF:
  case microsoft::D3D10_SB_OPCODE_UTOF: {
    ConversionOp op = ConversionOp::UnsignedToFloat;
    OperandDataType dst_type = OperandDataType::Float, src_type = OperandDataType::Integer;
    switch (Inst.m_OpCode) {
    case microsoft::D3D11_SB_OPCODE_F16TOF32:
      op = ConversionOp::HalfToFloat;
      src_type = OperandDataType::Half16X16;
      break;
    case microsoft::D3D11_SB_OPCODE_F32TOF16:
      op = ConversionOp::FloatToHalf;
      dst_type = OperandDataType::Half16X16;
      src_type = OperandDataType::Float;
      break;
    case microsoft::D3D10_SB_OPCODE_FTOI:
      op = ConversionOp::FloatToSigned;
      dst_type = OperandDataType::Integer;
      src_type = OperandDataType::Float;
      break;
    case microsoft::D3D10_SB_OPCODE_FTOU:
      op = ConversionOp::FloatToUnsigned;
      dst_type = OperandDataType::Integer;
      src_type = OperandDataType::Float;
      break;
    case microsoft::D3D10_SB_OPCODE_ITOF:
      op = ConversionOp::SignedToFloat;
      break;
    default: break;
    }
    return InstConvert{
      .op = op,
      .dst = readDstOperand(Inst.m_Operands[0], phase, dst_type),
      .src = readSrcOperand(Inst.m_Operands[1], phase, src_type),
    };
  };
  case microsoft::D3D10_SB_OPCODE_DERIV_RTX:
  case microsoft::D3D11_SB_OPCODE_DERIV_RTX_FINE:
  case microsoft::D3D10_SB_OPCODE_DERIV_RTY:
  case microsoft::D3D11_SB_OPCODE_DERIV_RTY_FINE:
  case microsoft::D3D11_SB_OPCODE_DERIV_RTX_COARSE:
  case microsoft::D3D11_SB_OPCODE_DERIV_RTY_COARSE: {
    bool ddy = true, coarse = true;
    switch (Inst.m_OpCode) {
    case microsoft::D3D10_SB_OPCODE_DERIV_RTX:
    case microsoft::D3D11_SB_OPCODE_DERIV_RTX_FINE:
      ddy = false;
      coarse = false;
      break;
    case microsoft::D3D10_SB_OPCODE_DERIV_RTY:
    case microsoft::D3D11_SB_OPCODE_DERIV_RTY_FINE:
      coarse = false;
      break;
    case microsoft::D3D11_SB_OPCODE_DERIV_RTX_COARSE:
      ddy = false;
      break;
    default: break;
    }
    return InstPartialDerivative{
      ._ = readInstructionCommon(Inst, shader_info),
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .ddy = ddy,
      .coarse = coarse,
    };
  };
  case microsoft::D3D10_1_SB_OPCODE_LOD: {
    return InstCalcLOD{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .src_address = readSrcOperand(Inst.m_Operands[1], phase, OperandDataType::Float),
      .src_resource = readSrcOperandResource(Inst.m_Operands[2], phase),
      .src_sampler = readSrcOperandSampler(Inst.m_Operands[3], phase),
    };
  };
  case microsoft::D3D10_SB_OPCODE_NOP: {
    return InstNop{};
  };
  case microsoft::D3D11_SB_OPCODE_SYNC: {
    return InstSync{
      .uav_boundary = Inst.m_SyncFlags.bUnorderedAccessViewMemoryGlobal
                        ? InstSync::UAVBoundary::global
                        : (Inst.m_SyncFlags.bUnorderedAccessViewMemoryGroup
                             ? InstSync::UAVBoundary::group
                             : InstSync::UAVBoundary::none),
      .tgsm_memory_barrier = Inst.m_SyncFlags.bThreadGroupSharedMemory,
      .tgsm_execution_barrier = Inst.m_SyncFlags.bThreadsInGroup
    };
  };
  case microsoft::D3D11_SB_OPCODE_ATOMIC_AND:
  case microsoft::D3D11_SB_OPCODE_ATOMIC_OR:
  case microsoft::D3D11_SB_OPCODE_ATOMIC_XOR:
  case microsoft::D3D11_SB_OPCODE_ATOMIC_IADD:
  case microsoft::D3D11_SB_OPCODE_ATOMIC_IMAX:
  case microsoft::D3D11_SB_OPCODE_ATOMIC_IMIN:
  case microsoft::D3D11_SB_OPCODE_ATOMIC_UMAX:
  case microsoft::D3D11_SB_OPCODE_ATOMIC_UMIN:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_EXCH:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_AND:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_OR:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_XOR:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_IADD:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_UMAX:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_UMIN:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_IMAX:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_IMIN: {
    // an immediate form's first operand takes the original value
    if (Inst.NumOperands() < 3 || Inst.NumOperands() > std::size(Inst.m_Operands)) {
      Refuse("malformed atomic instruction");
      return InstNop{};
    }
    unsigned first = Inst.NumOperands() - 3;
    auto inst = InstAtomicBinOp{
        .op = AtomicBinaryOpOf(Inst.m_OpCode),
        .dst = readAtomicDst(Inst.m_Operands[first], phase),
        .dst_address = readSrcOperand(Inst.m_Operands[first + 1], phase, OperandDataType::Integer),
        .src = readSrcOperand(Inst.m_Operands[first + 2], phase, OperandDataType::Integer),
        .dst_original =
            first ? readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer)
                  : DstOperand{DstOperandSideEffect{._ = {.mask = 0b1111, .write_type = OperandDataType::Integer}}},
    };
    ReadWrite(shader_info, inst.dst);
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_ATOMIC_CMP_STORE:
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_CMP_EXCH: {
    shader_info.use_cmp_exch = true;
    if (Inst.NumOperands() < 4 || Inst.NumOperands() > std::size(Inst.m_Operands)) {
      Refuse("malformed atomic compare-exchange instruction");
      return InstNop{};
    }
    unsigned first = Inst.NumOperands() - 4;
    auto inst = InstAtomicImmCmpExchange{
        .dst = first ? readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer)
                     : DstOperand{DstOperandSideEffect{._ = {.mask = 0b1111, .write_type = OperandDataType::Integer}}},
        .dst_resource = readAtomicDst(Inst.m_Operands[first], phase),
        .dst_address = readSrcOperand(Inst.m_Operands[first + 1], phase, OperandDataType::Integer),
        .src0 = readSrcOperand(Inst.m_Operands[first + 2], phase, OperandDataType::Integer),
        .src1 = readSrcOperand(Inst.m_Operands[first + 3], phase, OperandDataType::Integer),
    };
    ReadWrite(shader_info, inst.dst_resource);
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_ALLOC: {
    auto inst = InstAtomicImmIncrement{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .uav = readDstOperandUAV(Inst.m_Operands[1], phase)
    };
    shader_info.uavMap[inst.uav.range_id].with_counter = true;
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_IMM_ATOMIC_CONSUME: {
    auto inst = InstAtomicImmDecrement{
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Integer),
      .uav = readDstOperandUAV(Inst.m_Operands[1], phase)
    };
    shader_info.uavMap[inst.uav.range_id].with_counter = true;
    return inst;
  };
  case microsoft::D3D11_SB_OPCODE_EVAL_CENTROID: {
    assert(Inst.m_Operands[1].m_Type == microsoft::D3D10_SB_OPERAND_TYPE_INPUT);
    assert(Inst.m_Operands[1].m_IndexType[0] == microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
    auto regid = Inst.m_Operands[1].m_Index[0].m_RegIndex;
    shader_info.pull_mode_reg_mask |= (1 << regid);
    return InstInterpolateCentroid {
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .regid = regid,
      .read_swizzle = readSrcOperandSwizzle(Inst.m_Operands[1])
    };
  }
  case microsoft::D3D11_SB_OPCODE_EVAL_SAMPLE_INDEX: {
    assert(Inst.m_Operands[1].m_Type == microsoft::D3D10_SB_OPERAND_TYPE_INPUT);
    assert(Inst.m_Operands[1].m_IndexType[0] == microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
    auto regid = Inst.m_Operands[1].m_Index[0].m_RegIndex;
    shader_info.pull_mode_reg_mask |= (1 << regid);
    return InstInterpolateSample {
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .sample_index = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .regid = regid,
      .read_swizzle = readSrcOperandSwizzle(Inst.m_Operands[1])
    };
  }
  case microsoft::D3D11_SB_OPCODE_EVAL_SNAPPED: {
    assert(Inst.m_Operands[1].m_Type == microsoft::D3D10_SB_OPERAND_TYPE_INPUT);
    assert(Inst.m_Operands[1].m_IndexType[0] == microsoft::D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
    auto regid = Inst.m_Operands[1].m_Index[0].m_RegIndex;
    shader_info.pull_mode_reg_mask |= (1 << regid);
    return InstInterpolateOffset {
      .dst = readDstOperand(Inst.m_Operands[0], phase, OperandDataType::Float),
      .offset = readSrcOperand(Inst.m_Operands[2], phase, OperandDataType::Integer),
      .regid = regid,
      .read_swizzle = readSrcOperandSwizzle(Inst.m_Operands[1])
    };
  }
  case microsoft::D3D11_SB_OPCODE_ABORT:
  case microsoft::D3D11_SB_OPCODE_DEBUG_BREAK:
    // only a debug device acts on these ("abort", "debug_break": "Only valid in debug shaders"); a shader goes on
    return InstNop{};
  case microsoft::D3D11_SB_OPCODE_DADD:
  case microsoft::D3D11_SB_OPCODE_DMAX:
  case microsoft::D3D11_SB_OPCODE_DMIN:
  case microsoft::D3D11_SB_OPCODE_DMUL:
  case microsoft::D3D11_SB_OPCODE_DEQ:
  case microsoft::D3D11_SB_OPCODE_DGE:
  case microsoft::D3D11_SB_OPCODE_DLT:
  case microsoft::D3D11_SB_OPCODE_DNE:
  case microsoft::D3D11_SB_OPCODE_DMOV:
  case microsoft::D3D11_SB_OPCODE_DMOVC:
  case microsoft::D3D11_SB_OPCODE_DTOF:
  case microsoft::D3D11_SB_OPCODE_FTOD:
  case microsoft::D3D11_1_SB_OPCODE_DDIV:
  case microsoft::D3D11_1_SB_OPCODE_DFMA:
  case microsoft::D3D11_1_SB_OPCODE_DRCP:
  case microsoft::D3D11_1_SB_OPCODE_DTOI:
  case microsoft::D3D11_1_SB_OPCODE_DTOU:
  case microsoft::D3D11_1_SB_OPCODE_ITOD:
  case microsoft::D3D11_1_SB_OPCODE_UTOD:
    // the device has no DoublePrecisionFloatShaderOps
    Refuse("unsupported: a double-precision instruction");
    return InstNop{};
  case microsoft::D3D11_SB_OPCODE_INTERFACE_CALL:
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
