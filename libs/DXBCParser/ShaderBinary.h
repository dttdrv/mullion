// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
#pragma once

#include "d3d12tokenizedprogramformat.hpp"
#include "d3dcommon.h"
#include <cstring>

typedef UINT CShaderToken;

namespace microsoft::D3D10ShaderBinary {

constexpr UINT D3D10_SB_MAX_INSTRUCTION_OPERANDS = 8;

struct COperandIndex {
  UINT m_RegIndex = 0;
  D3D10_SB_OPERAND_TYPE m_RelRegType = D3D10_SB_OPERAND_TYPE_TEMP;
  D3D10_SB_4_COMPONENT_NAME m_ComponentName = D3D10_SB_4_COMPONENT_X;
  D3D10_SB_OPERAND_INDEX_DIMENSION m_IndexDimension = D3D10_SB_OPERAND_INDEX_0D;
  UINT m_RelIndex = 0;
  UINT m_RelIndex1 = 0;
};

struct COperandBase {
  D3D10_SB_OPERAND_TYPE OperandType() const { return m_Type; }
  const COperandIndex *OperandIndex(UINT Index) const { return &m_Index[Index]; }
  UINT RegIndex(UINT Dimension = 0) const { return m_Index[Dimension].m_RegIndex; }

  D3D10_SB_OPERAND_TYPE m_Type = D3D10_SB_OPERAND_TYPE_TEMP;
  COperandIndex m_Index[3]{};
  D3D10_SB_OPERAND_NUM_COMPONENTS m_NumComponents = D3D10_SB_OPERAND_0_COMPONENT;
  D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE m_ComponentSelection = D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE;
  D3D10_SB_OPERAND_MODIFIER m_Modifier = D3D10_SB_OPERAND_MODIFIER_NONE;
  union {
    UINT m_WriteMask = 0;
    BYTE m_Swizzle[4];
  };
  D3D10_SB_4_COMPONENT_NAME m_ComponentName = D3D10_SB_4_COMPONENT_X;
  UINT m_Value[4]{};
  D3D10_SB_OPERAND_INDEX_REPRESENTATION m_IndexType[3]{};
  D3D10_SB_OPERAND_INDEX_DIMENSION m_IndexDimension = D3D10_SB_OPERAND_INDEX_0D;
};

struct CInstruction {
  CInstruction() { memset(this, 0, sizeof(*this)); }
  CInstruction(D3D10_SB_OPCODE_TYPE OpCode) {
    memset(this, 0, sizeof(*this));
    m_OpCode = OpCode;
  }

  const COperandBase &Operand(UINT Index) const { return m_Operands[Index]; }
  D3D10_SB_OPCODE_TYPE OpCode() const { return m_OpCode; }
  UINT NumOperands() const { return m_NumOperands; }

  D3D10_SB_OPCODE_TYPE m_OpCode;
  COperandBase m_Operands[D3D10_SB_MAX_INSTRUCTION_OPERANDS];
  UINT m_NumOperands;
  UINT m_PreciseMask;
  INT8 m_TexelOffset[3];
  BOOL m_bSaturate;
  union {
    struct {
      D3D10_SB_NAME Name;
    } m_InputDeclSIV, m_InputDeclSGV, m_OutputDeclSIV, m_OutputDeclSGV;
    struct {
      D3D10_SB_INTERPOLATION_MODE InterpolationMode;
    } m_InputPSDecl;
    struct {
      D3D10_SB_NAME Name;
      D3D10_SB_INTERPOLATION_MODE InterpolationMode;
    } m_InputPSDeclSIV, m_InputPSDeclSGV;
    struct {
      D3D10_SB_RESOURCE_DIMENSION Dimension;
      D3D10_SB_RESOURCE_RETURN_TYPE ReturnType[4];
      UINT SampleCount;
      UINT Space;
    } m_ResourceDecl;
    struct {
      D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN AccessPattern;
      UINT Size;
      UINT Space;
    } m_ConstantBufferDecl;
    struct {
      D3D10_SB_PRIMITIVE Primitive;
    } m_InputPrimitiveDecl;
    struct {
      D3D10_SB_PRIMITIVE_TOPOLOGY Topology;
    } m_OutputTopologyDecl;
    struct {
      UINT MaxOutputVertexCount;
    } m_GSMaxOutputVertexCountDecl;
    struct {
      UINT InstanceCount;
    } m_GSInstanceCountDecl, m_HSForkPhaseInstanceCountDecl;
    struct {
      D3D10_SB_SAMPLER_MODE SamplerMode;
      UINT Space;
    } m_SamplerDecl;
    struct {
      UINT NumTemps;
    } m_TempsDecl;
    struct {
      UINT IndexableTempNumber;
      UINT NumRegisters;
      UINT Mask;
    } m_IndexableTempDecl;
    struct {
      UINT Flags;
    } m_GlobalFlagsDecl;
    struct {
      D3D10_SB_CUSTOMDATA_CLASS Type;
      UINT DataSizeInBytes;
      const void *pData;
    } m_CustomData;
    D3D10_SB_INSTRUCTION_TEST_BOOLEAN m_Test;
    D3D10_SB_RESINFO_INSTRUCTION_RETURN_TYPE m_ResInfoReturnType;
    D3D10_SB_INSTRUCTION_RETURN_TYPE m_InstructionReturnType;
    struct {
      UINT InputControlPointCount;
    } m_InputControlPointCountDecl;
    struct {
      UINT OutputControlPointCount;
    } m_OutputControlPointCountDecl;
    struct {
      D3D11_SB_TESSELLATOR_DOMAIN TessellatorDomain;
    } m_TessellatorDomainDecl;
    struct {
      D3D11_SB_TESSELLATOR_PARTITIONING TessellatorPartitioning;
    } m_TessellatorPartitioningDecl;
    struct {
      D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE TessellatorOutputPrimitive;
    } m_TessellatorOutputPrimitiveDecl;
    struct {
      float MaxTessFactor;
    } m_HSMaxTessFactorDecl;
    struct {
      UINT x;
      UINT y;
      UINT z;
    } m_ThreadGroupDecl;
    struct {
      D3D10_SB_RESOURCE_DIMENSION Dimension;
      D3D10_SB_RESOURCE_RETURN_TYPE ReturnType[4];
      UINT Flags;
      UINT Space;
    } m_TypedUAVDecl;
    struct {
      UINT ByteStride;
      UINT Flags;
      UINT Space;
    } m_StructuredUAVDecl;
    struct {
      UINT Flags;
      UINT Space;
    } m_RawUAVDecl;
    struct {
      UINT StructByteStride;
      UINT StructCount;
    } m_StructuredTGSMDecl;
    struct {
      UINT Space;
    } m_RawSRVDecl;
    struct {
      UINT ByteStride;
      UINT Space;
    } m_StructuredSRVDecl;
    struct {
      UINT ByteCount;
    } m_RawTGSMDecl;
    struct {
      bool bThreadsInGroup;
      bool bThreadGroupSharedMemory;
      bool bUnorderedAccessViewMemoryGlobal;
      bool bUnorderedAccessViewMemoryGroup;
    } m_SyncFlags;
  };
};

class CShaderCodeParser {
public:
  CShaderCodeParser() = default;
  CShaderCodeParser(const CShaderToken *pBuffer) { SetShader(pBuffer); }

  void SetShader(const CShaderToken *pBuffer);
  void ParseInstruction(CInstruction *pInstruction);
  bool EndOfShader() const { return m_pCurrentToken >= m_pShaderEndToken; }
  D3D10_SB_TOKENIZED_PROGRAM_TYPE ShaderType() const;
  UINT ShaderMinorVersion() const;
  UINT ShaderMajorVersion() const;

private:
  void ParseIndex(COperandIndex *pOperandIndex, D3D10_SB_OPERAND_INDEX_REPRESENTATION IndexType);
  void ParseOperand(COperandBase *pOperand);

  const CShaderToken *m_pCurrentToken = nullptr;
  const CShaderToken *m_pShaderCode = nullptr;
  const CShaderToken *m_pShaderEndToken = nullptr;
};

} // namespace microsoft::D3D10ShaderBinary
