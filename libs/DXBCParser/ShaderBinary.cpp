// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "ShaderBinary.h"
#include <algorithm>
#include <array>
#include <cstdint>

namespace microsoft::D3D10ShaderBinary {

namespace {

constexpr uint32_t bits(uint32_t tok, unsigned shift, unsigned width) {
  return (tok >> shift) & ((1u << width) - 1u);
}

constexpr INT8 sign_extend_4(uint32_t v) {
  return static_cast<INT8>((v & 0x8u) ? (v | 0xf0u) : (v & 0xfu));
}

constexpr auto kOpcodeOperandCount = [] {
  std::array<uint8_t, D3D10_SB_NUM_OPCODES> n{};
  for (auto op : {
           D3D10_SB_OPCODE_BREAKC, D3D10_SB_OPCODE_CALL, D3D10_SB_OPCODE_CONTINUEC, D3D10_SB_OPCODE_CASE,
           D3D10_SB_OPCODE_DISCARD, D3D10_SB_OPCODE_IF, D3D10_SB_OPCODE_LABEL, D3D10_SB_OPCODE_RETC,
           D3D10_SB_OPCODE_SWITCH, D3D10_SB_OPCODE_DCL_INPUT, D3D10_SB_OPCODE_DCL_OUTPUT,
           D3D10_SB_OPCODE_DCL_INPUT_SGV, D3D10_SB_OPCODE_DCL_INPUT_PS_SGV, D3D10_SB_OPCODE_DCL_INPUT_PS,
           D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER, D3D10_SB_OPCODE_DCL_SAMPLER, D3D10_SB_OPCODE_DCL_RESOURCE,
           D3D10_SB_OPCODE_DCL_INPUT_SIV, D3D10_SB_OPCODE_DCL_INPUT_PS_SIV, D3D10_SB_OPCODE_DCL_OUTPUT_SIV,
           D3D10_SB_OPCODE_DCL_OUTPUT_SGV, D3D10_SB_OPCODE_DCL_INDEX_RANGE, D3D11_SB_OPCODE_EMIT_STREAM,
           D3D11_SB_OPCODE_CUT_STREAM, D3D11_SB_OPCODE_EMITTHENCUT_STREAM, D3D11_SB_OPCODE_INTERFACE_CALL,
           D3D11_SB_OPCODE_DCL_STREAM, D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED,
           D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_RAW, D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED,
           D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_RAW,
           D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_STRUCTURED, D3D11_SB_OPCODE_DCL_RESOURCE_RAW,
           D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED,
       })
    n[op] = 1;
  for (auto op : {
           D3D10_SB_OPCODE_CALLC, D3D10_SB_OPCODE_EXP, D3D10_SB_OPCODE_FRC, D3D10_SB_OPCODE_FTOI,
           D3D10_SB_OPCODE_FTOU, D3D10_SB_OPCODE_DERIV_RTX, D3D10_SB_OPCODE_DERIV_RTY, D3D10_SB_OPCODE_INEG,
           D3D10_SB_OPCODE_ITOF, D3D10_SB_OPCODE_LOG, D3D10_SB_OPCODE_MOV, D3D10_SB_OPCODE_NOT,
           D3D10_SB_OPCODE_ROUND_NE, D3D10_SB_OPCODE_ROUND_NI, D3D10_SB_OPCODE_ROUND_PI, D3D10_SB_OPCODE_ROUND_Z,
           D3D10_SB_OPCODE_RSQ, D3D10_SB_OPCODE_SQRT, D3D10_SB_OPCODE_UTOF, D3D10_1_SB_OPCODE_SAMPLE_INFO,
           D3D11_SB_OPCODE_BUFINFO, D3D11_SB_OPCODE_DERIV_RTX_COARSE, D3D11_SB_OPCODE_DERIV_RTX_FINE,
           D3D11_SB_OPCODE_DERIV_RTY_COARSE, D3D11_SB_OPCODE_DERIV_RTY_FINE, D3D11_SB_OPCODE_RCP,
           D3D11_SB_OPCODE_F32TOF16, D3D11_SB_OPCODE_F16TOF32, D3D11_SB_OPCODE_COUNTBITS,
           D3D11_SB_OPCODE_FIRSTBIT_HI, D3D11_SB_OPCODE_FIRSTBIT_LO, D3D11_SB_OPCODE_FIRSTBIT_SHI,
           D3D11_SB_OPCODE_BFREV, D3D11_SB_OPCODE_IMM_ATOMIC_ALLOC, D3D11_SB_OPCODE_IMM_ATOMIC_CONSUME,
           D3D11_SB_OPCODE_EVAL_CENTROID, D3D11_SB_OPCODE_DMOV, D3D11_SB_OPCODE_DTOF, D3D11_SB_OPCODE_FTOD,
           D3D11_1_SB_OPCODE_DRCP, D3D11_1_SB_OPCODE_DTOI, D3D11_1_SB_OPCODE_DTOU, D3D11_1_SB_OPCODE_ITOD,
           D3D11_1_SB_OPCODE_UTOD, D3DWDDM1_3_SB_OPCODE_CHECK_ACCESS_FULLY_MAPPED,
       })
    n[op] = 2;
  for (auto op : {
           D3D10_SB_OPCODE_ADD, D3D10_SB_OPCODE_AND, D3D10_SB_OPCODE_DIV, D3D10_SB_OPCODE_DP2, D3D10_SB_OPCODE_DP3,
           D3D10_SB_OPCODE_DP4, D3D10_SB_OPCODE_EQ, D3D10_SB_OPCODE_GE, D3D10_SB_OPCODE_IADD, D3D10_SB_OPCODE_IEQ,
           D3D10_SB_OPCODE_IGE, D3D10_SB_OPCODE_ILT, D3D10_SB_OPCODE_IMAX, D3D10_SB_OPCODE_IMIN, D3D10_SB_OPCODE_INE,
           D3D10_SB_OPCODE_ISHL, D3D10_SB_OPCODE_ISHR, D3D10_SB_OPCODE_LD, D3D10_SB_OPCODE_LT, D3D10_SB_OPCODE_MAX,
           D3D10_SB_OPCODE_MIN, D3D10_SB_OPCODE_MUL, D3D10_SB_OPCODE_NE, D3D10_SB_OPCODE_OR, D3D10_SB_OPCODE_RESINFO,
           D3D10_SB_OPCODE_SINCOS, D3D10_SB_OPCODE_ULT, D3D10_SB_OPCODE_UGE, D3D10_SB_OPCODE_UMAX,
           D3D10_SB_OPCODE_UMIN, D3D10_SB_OPCODE_USHR, D3D10_SB_OPCODE_XOR, D3D10_1_SB_OPCODE_SAMPLE_POS,
           D3D11_SB_OPCODE_LD_UAV_TYPED, D3D11_SB_OPCODE_STORE_UAV_TYPED, D3D11_SB_OPCODE_LD_RAW,
           D3D11_SB_OPCODE_STORE_RAW, D3D11_SB_OPCODE_ATOMIC_AND, D3D11_SB_OPCODE_ATOMIC_OR,
           D3D11_SB_OPCODE_ATOMIC_XOR, D3D11_SB_OPCODE_ATOMIC_IADD, D3D11_SB_OPCODE_ATOMIC_IMAX,
           D3D11_SB_OPCODE_ATOMIC_IMIN, D3D11_SB_OPCODE_ATOMIC_UMAX, D3D11_SB_OPCODE_ATOMIC_UMIN,
           D3D11_SB_OPCODE_EVAL_SNAPPED, D3D11_SB_OPCODE_EVAL_SAMPLE_INDEX, D3D11_SB_OPCODE_DADD,
           D3D11_SB_OPCODE_DMAX, D3D11_SB_OPCODE_DMIN, D3D11_SB_OPCODE_DMUL, D3D11_SB_OPCODE_DEQ,
           D3D11_SB_OPCODE_DGE, D3D11_SB_OPCODE_DLT, D3D11_SB_OPCODE_DNE, D3D11_1_SB_OPCODE_DDIV,
       })
    n[op] = 3;
  for (auto op : {
           D3D10_SB_OPCODE_IMAD, D3D10_SB_OPCODE_IMUL, D3D10_SB_OPCODE_LD_MS, D3D10_SB_OPCODE_MAD,
           D3D10_SB_OPCODE_MOVC, D3D10_SB_OPCODE_SAMPLE, D3D10_SB_OPCODE_UDIV, D3D10_SB_OPCODE_UMUL,
           D3D10_SB_OPCODE_UMAD, D3D10_1_SB_OPCODE_GATHER4, D3D10_1_SB_OPCODE_LOD, D3D11_SB_OPCODE_UADDC,
           D3D11_SB_OPCODE_USUBB, D3D11_SB_OPCODE_UBFE, D3D11_SB_OPCODE_IBFE, D3D11_SB_OPCODE_LD_STRUCTURED,
           D3D11_SB_OPCODE_STORE_STRUCTURED, D3D11_SB_OPCODE_ATOMIC_CMP_STORE, D3D11_SB_OPCODE_IMM_ATOMIC_IADD,
           D3D11_SB_OPCODE_IMM_ATOMIC_AND, D3D11_SB_OPCODE_IMM_ATOMIC_OR, D3D11_SB_OPCODE_IMM_ATOMIC_XOR,
           D3D11_SB_OPCODE_IMM_ATOMIC_EXCH, D3D11_SB_OPCODE_IMM_ATOMIC_IMAX, D3D11_SB_OPCODE_IMM_ATOMIC_IMIN,
           D3D11_SB_OPCODE_IMM_ATOMIC_UMAX, D3D11_SB_OPCODE_IMM_ATOMIC_UMIN, D3D11_SB_OPCODE_DMOVC,
           D3D11_1_SB_OPCODE_DFMA, D3D11_1_SB_OPCODE_MSAD, D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK,
           D3DWDDM1_3_SB_OPCODE_LD_UAV_TYPED_FEEDBACK, D3DWDDM1_3_SB_OPCODE_LD_RAW_FEEDBACK,
       })
    n[op] = 4;
  for (auto op : {
           D3D10_SB_OPCODE_SAMPLE_B, D3D10_SB_OPCODE_SAMPLE_L, D3D10_SB_OPCODE_SAMPLE_C, D3D10_SB_OPCODE_SAMPLE_C_LZ,
           D3D11_SB_OPCODE_GATHER4_C, D3D11_SB_OPCODE_GATHER4_PO, D3D11_SB_OPCODE_BFI, D3D11_SB_OPCODE_SWAPC,
           D3D11_SB_OPCODE_IMM_ATOMIC_CMP_EXCH, D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK,
           D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK, D3DWDDM1_3_SB_OPCODE_LD_STRUCTURED_FEEDBACK,
       })
    n[op] = 5;
  for (auto op : {
           D3D10_SB_OPCODE_SAMPLE_D, D3D11_SB_OPCODE_GATHER4_PO_C, D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK,
           D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK, D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK,
           D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK, D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK,
       })
    n[op] = 6;
  for (auto op : {
           D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK, D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK,
           D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK,
       })
    n[op] = 7;
  n[D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK] = 8;
  return n;
}();

void DecodeReturnTypes(CShaderToken tok, D3D10_SB_RESOURCE_RETURN_TYPE (&out)[4]) {
  for (unsigned i = 0; i < 4; ++i)
    out[i] = static_cast<D3D10_SB_RESOURCE_RETURN_TYPE>(bits(tok, i * 4, 4));
}

} // namespace

void CShaderCodeParser::SetShader(const CShaderToken *pBuffer) {
  m_pShaderCode = pBuffer;
  m_pShaderEndToken = pBuffer + pBuffer[1];
  m_pCurrentToken = pBuffer + 2;
}

D3D10_SB_TOKENIZED_PROGRAM_TYPE CShaderCodeParser::ShaderType() const {
  return DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(*m_pShaderCode);
}

UINT CShaderCodeParser::ShaderMajorVersion() const {
  return DECODE_D3D10_SB_TOKENIZED_PROGRAM_MAJOR_VERSION(*m_pShaderCode);
}

UINT CShaderCodeParser::ShaderMinorVersion() const {
  return DECODE_D3D10_SB_TOKENIZED_PROGRAM_MINOR_VERSION(*m_pShaderCode);
}

void CShaderCodeParser::ParseIndex(COperandIndex *pOperandIndex, D3D10_SB_OPERAND_INDEX_REPRESENTATION IndexType) {
  switch (IndexType) {
  case D3D10_SB_OPERAND_INDEX_IMMEDIATE32:
    pOperandIndex->m_RegIndex = *m_pCurrentToken++;
    pOperandIndex->m_ComponentName = D3D10_SB_4_COMPONENT_X;
    pOperandIndex->m_RelRegType = D3D10_SB_OPERAND_TYPE_IMMEDIATE32;
    return;
  case D3D10_SB_OPERAND_INDEX_IMMEDIATE64:
    pOperandIndex->m_RegIndex = *m_pCurrentToken++;
    m_pCurrentToken++;
    pOperandIndex->m_ComponentName = D3D10_SB_4_COMPONENT_X;
    pOperandIndex->m_RelRegType = D3D10_SB_OPERAND_TYPE_IMMEDIATE64;
    return;
  case D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE:
    pOperandIndex->m_RegIndex = *m_pCurrentToken++;
    [[fallthrough]];
  case D3D10_SB_OPERAND_INDEX_RELATIVE: {
    COperandBase operand;
    ParseOperand(&operand);
    pOperandIndex->m_RelIndex = operand.m_Index[0].m_RegIndex;
    pOperandIndex->m_RelIndex1 = operand.m_Index[1].m_RegIndex;
    pOperandIndex->m_RelRegType = operand.m_Type;
    pOperandIndex->m_IndexDimension = operand.m_IndexDimension;
    pOperandIndex->m_ComponentName = operand.m_ComponentName;
    return;
  }
  default:
    throw E_FAIL;
  }
}

void CShaderCodeParser::ParseOperand(COperandBase *pOperand) {
  CShaderToken token = *m_pCurrentToken++;
  pOperand->m_Type = DECODE_D3D10_SB_OPERAND_TYPE(token);
  pOperand->m_NumComponents = DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(token);
  const bool extended = (token & D3D10_SB_OPERAND_EXTENDED_MASK) != 0;

  UINT num_components = 0;
  if (pOperand->m_NumComponents == D3D10_SB_OPERAND_1_COMPONENT)
    num_components = 1;
  else if (pOperand->m_NumComponents == D3D10_SB_OPERAND_4_COMPONENT)
    num_components = 4;

  const bool immediate =
      pOperand->m_Type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 || pOperand->m_Type == D3D10_SB_OPERAND_TYPE_IMMEDIATE64;

  if (!immediate) {
    if (pOperand->m_NumComponents == D3D10_SB_OPERAND_4_COMPONENT) {
      pOperand->m_ComponentSelection = static_cast<D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE>(bits(token, 2, 2));
      switch (pOperand->m_ComponentSelection) {
      case D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE:
        pOperand->m_WriteMask = token & D3D10_SB_OPERAND_4_COMPONENT_MASK_MASK;
        break;
      case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE:
        for (unsigned c = 0; c < 4; ++c)
          pOperand->m_Swizzle[c] = static_cast<BYTE>(bits(token, 4 + 2 * c, 2));
        break;
      case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE: {
        auto comp = static_cast<D3D10_SB_4_COMPONENT_NAME>(bits(token, 4, 2));
        memset(pOperand->m_Swizzle, static_cast<BYTE>(comp), 4);
        pOperand->m_ComponentName = comp;
        break;
      }
      default:
        throw E_FAIL;
      }
    }
    pOperand->m_IndexDimension = static_cast<D3D10_SB_OPERAND_INDEX_DIMENSION>(bits(token, 20, 2));
    for (UINT i = 0; i < static_cast<UINT>(pOperand->m_IndexDimension); ++i)
      pOperand->m_IndexType[i] = static_cast<D3D10_SB_OPERAND_INDEX_REPRESENTATION>(bits(token, 22 + 3 * i, 2));
  }

  if (extended) {
    CShaderToken ext = *m_pCurrentToken++;
    if ((ext & 0x3fu) == 1)
      pOperand->m_Modifier = static_cast<D3D10_SB_OPERAND_MODIFIER>(bits(ext, 6, 8));
  }

  if (immediate) {
    for (UINT i = 0; i < num_components; ++i)
      pOperand->m_Value[i] = *m_pCurrentToken++;
  }

  for (UINT i = 0; i < static_cast<UINT>(pOperand->m_IndexDimension); ++i)
    ParseIndex(&pOperand->m_Index[i], pOperand->m_IndexType[i]);
}

void CShaderCodeParser::ParseInstruction(CInstruction *pInstruction) {
  memset(pInstruction, 0, sizeof(*pInstruction));
  const CShaderToken *start = m_pCurrentToken;
  const CShaderToken token = *m_pCurrentToken++;
  const auto op = DECODE_D3D10_SB_OPCODE_TYPE(token);
  pInstruction->m_OpCode = op;
  pInstruction->m_PreciseMask = bits(token, 19, 4);
  pInstruction->m_bSaturate = (token & 0x2000u) != 0;
  if (op >= D3D10_SB_NUM_OPCODES)
    throw E_FAIL;
  pInstruction->m_NumOperands = kOpcodeOperandCount[op];
  UINT length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);

  const bool sm51 = ShaderMajorVersion() > 5 || (ShaderMajorVersion() == 5 && ShaderMinorVersion() > 0);
  bool extended = (token >> 31) != 0;
  if (extended && (op == D3D11_SB_OPCODE_DCL_INTERFACE || op == D3D11_SB_OPCODE_DCL_FUNCTION_TABLE)) {
    length = *m_pCurrentToken++;
  } else {
    for (int i = 0; i < 3 && extended; ++i) {
      CShaderToken ext = *m_pCurrentToken++;
      extended = (ext >> 31) != 0;
      if ((ext & 0x3fu) == 1) {
        pInstruction->m_TexelOffset[0] = sign_extend_4(bits(ext, 9, 4));
        pInstruction->m_TexelOffset[1] = sign_extend_4(bits(ext, 13, 4));
        pInstruction->m_TexelOffset[2] = sign_extend_4(bits(ext, 17, 4));
      }
    }
  }

  switch (op) {
  case D3D10_SB_OPCODE_CUSTOMDATA:
    pInstruction->m_PreciseMask = 0;
    pInstruction->m_bSaturate = FALSE;
    pInstruction->m_NumOperands = 0;
    pInstruction->m_CustomData.Type = static_cast<D3D10_SB_CUSTOMDATA_CLASS>(token >> 11);
    length = *m_pCurrentToken;
    if (length < 2) {
      length = 2;
      pInstruction->m_CustomData.pData = nullptr;
      pInstruction->m_CustomData.DataSizeInBytes = 0;
    } else {
      pInstruction->m_CustomData.DataSizeInBytes = (length - 2) * 4;
      pInstruction->m_CustomData.pData = m_pCurrentToken + 1;
    }
    break;
  case D3D11_SB_OPCODE_DCL_FUNCTION_BODY:
  case D3D11_SB_OPCODE_DCL_FUNCTION_TABLE:
  case D3D11_SB_OPCODE_DCL_INTERFACE:
    break;
  case D3D11_SB_OPCODE_INTERFACE_CALL:
    // the function's index
    m_pCurrentToken++;
    ParseOperand(&pInstruction->m_Operands[0]);
    break;
  case D3D10_SB_OPCODE_DCL_RESOURCE:
    pInstruction->m_ResourceDecl.Dimension = static_cast<D3D10_SB_RESOURCE_DIMENSION>(bits(token, 11, 5));
    pInstruction->m_ResourceDecl.SampleCount = bits(token, 16, 7);
    ParseOperand(&pInstruction->m_Operands[0]);
    DecodeReturnTypes(*m_pCurrentToken++, pInstruction->m_ResourceDecl.ReturnType);
    if (sm51)
      pInstruction->m_ResourceDecl.Space = *m_pCurrentToken++;
    break;
  case D3D10_SB_OPCODE_DCL_SAMPLER:
    pInstruction->m_SamplerDecl.SamplerMode = static_cast<D3D10_SB_SAMPLER_MODE>(bits(token, 11, 4));
    ParseOperand(&pInstruction->m_Operands[0]);
    if (sm51)
      pInstruction->m_SamplerDecl.Space = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_STREAM:
  case D3D10_SB_OPCODE_DCL_INPUT:
  case D3D10_SB_OPCODE_DCL_OUTPUT:
    ParseOperand(&pInstruction->m_Operands[0]);
    break;
  case D3D10_SB_OPCODE_DCL_TEMPS:
    pInstruction->m_TempsDecl.NumTemps = *m_pCurrentToken++;
    break;
  case D3D10_SB_OPCODE_DCL_INDEXABLE_TEMP:
    pInstruction->m_IndexableTempDecl.IndexableTempNumber = *m_pCurrentToken++;
    pInstruction->m_IndexableTempDecl.NumRegisters = *m_pCurrentToken++;
    pInstruction->m_IndexableTempDecl.Mask = ((1u << std::clamp<UINT>(*m_pCurrentToken++, 1u, 4u)) - 1u) << 4;
    break;
  case D3D10_SB_OPCODE_DCL_INPUT_SIV:
  case D3D10_SB_OPCODE_DCL_INPUT_SGV:
    ParseOperand(&pInstruction->m_Operands[0]);
    pInstruction->m_InputDeclSIV.Name = static_cast<D3D10_SB_NAME>(*m_pCurrentToken++ & 0xffffu);
    break;
  case D3D10_SB_OPCODE_DCL_INPUT_PS:
    pInstruction->m_InputPSDecl.InterpolationMode = static_cast<D3D10_SB_INTERPOLATION_MODE>(bits(token, 11, 4));
    ParseOperand(&pInstruction->m_Operands[0]);
    break;
  case D3D10_SB_OPCODE_DCL_INPUT_PS_SIV:
  case D3D10_SB_OPCODE_DCL_INPUT_PS_SGV:
    pInstruction->m_InputPSDeclSIV.InterpolationMode = static_cast<D3D10_SB_INTERPOLATION_MODE>(bits(token, 11, 4));
    ParseOperand(&pInstruction->m_Operands[0]);
    pInstruction->m_InputPSDeclSIV.Name = static_cast<D3D10_SB_NAME>(*m_pCurrentToken++ & 0xffffu);
    break;
  case D3D10_SB_OPCODE_DCL_OUTPUT_SIV:
  case D3D10_SB_OPCODE_DCL_OUTPUT_SGV:
    ParseOperand(&pInstruction->m_Operands[0]);
    pInstruction->m_OutputDeclSIV.Name = static_cast<D3D10_SB_NAME>(*m_pCurrentToken++ & 0xffffu);
    break;
  case D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER:
    pInstruction->m_ConstantBufferDecl.AccessPattern =
        static_cast<D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN>(bits(token, 11, 1));
    ParseOperand(&pInstruction->m_Operands[0]);
    if (sm51) {
      pInstruction->m_ConstantBufferDecl.Size = *m_pCurrentToken++;
      pInstruction->m_ConstantBufferDecl.Space = *m_pCurrentToken++;
    } else {
      pInstruction->m_ConstantBufferDecl.Size = pInstruction->m_Operands[0].m_Index[1].m_RegIndex;
    }
    break;
  case D3D10_SB_OPCODE_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY:
    pInstruction->m_OutputTopologyDecl.Topology = static_cast<D3D10_SB_PRIMITIVE_TOPOLOGY>(bits(token, 11, 6));
    break;
  case D3D10_SB_OPCODE_DCL_GS_INPUT_PRIMITIVE:
    pInstruction->m_InputPrimitiveDecl.Primitive = static_cast<D3D10_SB_PRIMITIVE>(bits(token, 11, 6));
    break;
  case D3D10_SB_OPCODE_DCL_MAX_OUTPUT_VERTEX_COUNT:
    pInstruction->m_GSMaxOutputVertexCountDecl.MaxOutputVertexCount = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_GS_INSTANCE_COUNT:
  case D3D11_SB_OPCODE_DCL_HS_FORK_PHASE_INSTANCE_COUNT:
  case D3D11_SB_OPCODE_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
    pInstruction->m_GSInstanceCountDecl.InstanceCount = *m_pCurrentToken++;
    break;
  case D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS:
    pInstruction->m_GlobalFlagsDecl.Flags = token & 0x00fff800u;
    break;
  case D3D11_SB_OPCODE_DCL_INPUT_CONTROL_POINT_COUNT:
    pInstruction->m_InputControlPointCountDecl.InputControlPointCount = bits(token, 11, 6);
    break;
  case D3D11_SB_OPCODE_DCL_OUTPUT_CONTROL_POINT_COUNT:
    pInstruction->m_OutputControlPointCountDecl.OutputControlPointCount = bits(token, 11, 6);
    break;
  case D3D11_SB_OPCODE_DCL_TESS_DOMAIN:
    pInstruction->m_TessellatorDomainDecl.TessellatorDomain = static_cast<D3D11_SB_TESSELLATOR_DOMAIN>(bits(token, 11, 2));
    break;
  case D3D11_SB_OPCODE_DCL_TESS_PARTITIONING:
    pInstruction->m_TessellatorPartitioningDecl.TessellatorPartitioning =
        static_cast<D3D11_SB_TESSELLATOR_PARTITIONING>(bits(token, 11, 3));
    break;
  case D3D11_SB_OPCODE_DCL_TESS_OUTPUT_PRIMITIVE:
    pInstruction->m_TessellatorOutputPrimitiveDecl.TessellatorOutputPrimitive =
        static_cast<D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE>(bits(token, 11, 3));
    break;
  case D3D11_SB_OPCODE_DCL_HS_MAX_TESSFACTOR:
    memcpy(&pInstruction->m_HSMaxTessFactorDecl.MaxTessFactor, m_pCurrentToken++, sizeof(float));
    break;
  case D3D11_SB_OPCODE_DCL_THREAD_GROUP:
    pInstruction->m_ThreadGroupDecl.x = *m_pCurrentToken++;
    pInstruction->m_ThreadGroupDecl.y = *m_pCurrentToken++;
    pInstruction->m_ThreadGroupDecl.z = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED:
    pInstruction->m_TypedUAVDecl.Dimension = static_cast<D3D10_SB_RESOURCE_DIMENSION>(bits(token, 11, 5));
    pInstruction->m_TypedUAVDecl.Flags = token & 0x00830000u;
    ParseOperand(&pInstruction->m_Operands[0]);
    DecodeReturnTypes(*m_pCurrentToken++, pInstruction->m_TypedUAVDecl.ReturnType);
    if (sm51)
      pInstruction->m_TypedUAVDecl.Space = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_RAW:
    pInstruction->m_RawUAVDecl.Flags = token & 0x00830000u;
    ParseOperand(&pInstruction->m_Operands[0]);
    if (sm51)
      pInstruction->m_RawUAVDecl.Space = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED:
    pInstruction->m_StructuredUAVDecl.Flags = token & 0x00830000u;
    ParseOperand(&pInstruction->m_Operands[0]);
    pInstruction->m_StructuredUAVDecl.ByteStride = *m_pCurrentToken++;
    if (sm51)
      pInstruction->m_StructuredUAVDecl.Space = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_RAW:
    ParseOperand(&pInstruction->m_Operands[0]);
    pInstruction->m_RawTGSMDecl.ByteCount = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_STRUCTURED:
    ParseOperand(&pInstruction->m_Operands[0]);
    pInstruction->m_StructuredTGSMDecl.StructByteStride = *m_pCurrentToken++;
    pInstruction->m_StructuredTGSMDecl.StructCount = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_RESOURCE_RAW:
    ParseOperand(&pInstruction->m_Operands[0]);
    if (sm51)
      pInstruction->m_RawSRVDecl.Space = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED:
    ParseOperand(&pInstruction->m_Operands[0]);
    pInstruction->m_StructuredSRVDecl.ByteStride = *m_pCurrentToken++;
    if (sm51)
      pInstruction->m_StructuredSRVDecl.Space = *m_pCurrentToken++;
    break;
  case D3D11_SB_OPCODE_SYNC:
    pInstruction->m_SyncFlags.bThreadsInGroup = (token & 0x0800u) != 0;
    pInstruction->m_SyncFlags.bThreadGroupSharedMemory = (token & 0x1000u) != 0;
    pInstruction->m_SyncFlags.bUnorderedAccessViewMemoryGroup = (token & 0x2000u) != 0;
    pInstruction->m_SyncFlags.bUnorderedAccessViewMemoryGlobal = (token & 0x4000u) != 0;
    break;
  case D3D10_SB_OPCODE_RESINFO:
    pInstruction->m_ResInfoReturnType = static_cast<D3D10_SB_RESINFO_INSTRUCTION_RETURN_TYPE>(bits(token, 11, 2));
    for (UINT i = 0; i < 3; ++i)
      ParseOperand(&pInstruction->m_Operands[i]);
    break;
  case D3D10_1_SB_OPCODE_SAMPLE_INFO:
    pInstruction->m_InstructionReturnType = static_cast<D3D10_SB_INSTRUCTION_RETURN_TYPE>(bits(token, 11, 2));
    for (UINT i = 0; i < 2; ++i)
      ParseOperand(&pInstruction->m_Operands[i]);
    break;
  case D3D10_SB_OPCODE_IF:
  case D3D10_SB_OPCODE_BREAKC:
  case D3D10_SB_OPCODE_CONTINUEC:
  case D3D10_SB_OPCODE_RETC:
  case D3D10_SB_OPCODE_DISCARD:
  case D3D10_SB_OPCODE_CALLC:
    pInstruction->m_Test = static_cast<D3D10_SB_INSTRUCTION_TEST_BOOLEAN>(bits(token, 18, 1));
    for (UINT i = 0; i < pInstruction->m_NumOperands; ++i)
      ParseOperand(&pInstruction->m_Operands[i]);
    break;
  default:
    for (UINT i = 0; i < pInstruction->m_NumOperands; ++i)
      ParseOperand(&pInstruction->m_Operands[i]);
    break;
  }
  m_pCurrentToken = start + length;
}

} // namespace microsoft::D3D10ShaderBinary
