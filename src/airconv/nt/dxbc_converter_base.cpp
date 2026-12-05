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

#include "dxbc_converter_base.hpp"
#include "../dxbc_converter.hpp"
#include "air_builder.hpp"
#include "../transforms/merge_sample_branches.hpp"
#include <cstring>
#include "../transforms/merge_minmax_branches.hpp"
#include <format>
#include <limits>
#include <optional>
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Value.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Support/AtomicOrdering.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/ErrorHandling.h"

namespace mullion::dxbc {

llvm::ArrayType *
GetArrayType(llvm::Value *Array) {
  return llvm::cast<llvm::ArrayType>(llvm::cast<llvm::PointerType>(Array->getType())->getNonOpaquePointerElementType());
}

llvm::Value *
Converter::LoadOperandIndex(const IndexByTempComponent &SrcOpIndex) {
  auto Comp = SrcOpIndex.component;
  SrcOperandTemp RelReg{
      ._ = {{Comp, Comp, Comp, Comp}, false, false, OperandDataType::Integer},
      .regid = SrcOpIndex.regid,
      .phase = SrcOpIndex.phase,
  };
  auto Rel = LoadOperand(RelReg, 0b1);
  return ir.CreateAdd(Rel, ir.getInt32(SrcOpIndex.offset));
}

llvm::Value *
Converter::LoadOperandIndex(const IndexByIndexableTempComponent &SrcOpIndex) {
  auto Comp = SrcOpIndex.component;
  SrcOperandIndexableTemp RelReg{
      ._ = {{Comp, Comp, Comp, Comp}, false, false, OperandDataType::Integer},
      .regfile = SrcOpIndex.regfile,
      .regindex = SrcOpIndex.regid,
      .phase = SrcOpIndex.phase,
  };
  auto Rel = LoadOperand(RelReg, 0b1);
  return ir.CreateAdd(Rel, ir.getInt32(SrcOpIndex.offset));
}

llvm::Value *
Converter::LoadOperand(const SrcOperandConstantBuffer &SrcOp, mask_t Mask) {

  auto RangeId = SrcOp.rangeid;

  auto descriptor = ctx.binding.GetConstantBuffer(air, RangeId, LoadOperandIndex(SrcOp.rangeindex));
  if (!descriptor)
    return ApplySrcModifier(SrcOp._, llvm::ConstantAggregateZero::get(air.getIntTy(4)), Mask);
  auto Row = LoadOperandIndex(SrcOp.regindex);
  return ApplySrcModifier(
      SrcOp._,
      LoadConstantBuffer(
          *descriptor, Row, ComponentFromScalarMask(Mask, SrcOp._.swizzle), MemoryAccessMask(Mask, SrcOp._.swizzle)
      ),
      Mask
  );
}

llvm::Value *
Converter::LoadConstantBuffer(const ConstantBufferDescriptor &Buffer, llvm::Value *Row, int Component, mask_t Dwords) {
  auto TyIntVec4 = air.getIntTy(4);
  auto RowPointer = ir.CreateGEP(TyIntVec4, Buffer.Pointer, Row);
  // rows past the bound buffer's size read 0 (D3D11.3 7.5); root CBVs carry no size. such a row's address is a row of
  // zeros in the shader's own constant memory: Apple's compiler keeps a constant row's load a uniform load when only
  // its address is chosen, where choosing the value it loaded (or the row) made each load the threads' own, about 25
  // times the GPU time of a shader that reads hundreds of constant rows (tests/perf cbv_rows, dttdrv/mullion#32).
  // for ICB compute pipelines (SM50_SHADER_FLAG_GUARD_CBUFFER_LOADS), GuardOutOfBoundsPass lowers the zero-row select
  // to a guarded load so Metal shader validation does not report an invalid read of the shader-global zero row.
  // MULLION_AIRCONV_SKIP=cbuffer-bounds leaves the check out, to measure what it costs (it is in the shader cache's key)
  static const bool skip = [] {
    auto names = getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP");
    return names && strstr(names, "cbuffer-bounds");
  }();
  if (Buffer.Metadata && !skip) {
    auto InBounds = ir.CreateICmpULT(Row, ir.CreateTrunc(ir.CreateLShr(Buffer.Metadata, 4), air.getIntTy()));
    RowPointer = ir.CreateSelect(InBounds, RowPointer, ZeroRow());
  }
  auto Load = [&](unsigned Dword) -> llvm::Value * {
    auto Pointer = ir.CreateGEP(TyIntVec4, RowPointer, {ir.getInt32(0), ir.getInt32(Buffer.Fields ? Dword & ~1u : Dword)});
    if (!Buffer.Fields)
      return ir.CreateLoad(air.getIntTy(), Pointer);
    // a root constant is half of a 64-bit field of the root signature, which the shader declares as one (ulong): read
    // as its own 32 bits, Apple's compiler crashed making an object function that also writes its payload first
    // (vkd3d-proton's test_amplification_shader_execute_indirect_state), or made one that drew nothing
    auto Field = ir.CreateLoad(
        ir.getInt64Ty(), ir.CreatePointerCast(Pointer, ir.getInt64Ty()->getPointerTo(Pointer->getType()->getPointerAddressSpace()))
    );
    return ir.CreateTrunc(Dword & 1 ? ir.CreateLShr(Field, 32) : Field, air.getIntTy());
  };
  // a row's dwords load one by one, only those read: a vector load reads all four, and costs the shader more
  llvm::Value *Value = Component >= 0 ? Load(Component) : llvm::PoisonValue::get(TyIntVec4);
  for (unsigned i = 0; Component < 0 && i < 4; i++)
    if (Dwords & (1 << i))
      Value = ir.CreateInsertElement(Value, Load(i), i);
  return Value;
}

llvm::GlobalVariable *
Converter::ZeroRow() {
  auto &M = *ir.GetInsertBlock()->getModule();
  if (auto Zero = M.getGlobalVariable("mullion.zero_row", true))
    return Zero;
  auto TyIntVec4 = air.getIntTy(4);
  auto Zero = new llvm::GlobalVariable(
      M, TyIntVec4, true, llvm::GlobalValue::InternalLinkage, llvm::Constant::getNullValue(TyIntVec4),
      "mullion.zero_row", nullptr, llvm::GlobalValue::NotThreadLocal, 2
  );
  Zero->setAlignment(llvm::Align(16));
  return Zero;
}

llvm::Value *
Converter::LoadOperand(const SrcOperandImmediateConstantBuffer &SrcOp, mask_t Mask) {
  auto Handle = res.icb;
  auto TyHandle = GetArrayType(Handle);

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto TyInt = air.getIntTy();
    auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), LoadOperandIndex(SrcOp.regindex), ir.getInt32(Comp)});
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  auto TyIntVec4 = air.getIntTy(4);
  auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), LoadOperandIndex(SrcOp.regindex)});
  auto ValueIntVec4 = ir.CreateLoad(TyIntVec4, Ptr);
  return ApplySrcModifier(SrcOp._, ValueIntVec4, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandImmediate32 &SrcOp, mask_t Mask) {
  llvm::SmallVector<llvm::Constant *> Constants;
  switch (SrcOp._.read_type) {
  case OperandDataType::Float:
    switch (Mask) {
    case 0b1:
      return air.getFloat(SrcOp.fvalue[0]);
    case 0b10:
      return air.getFloat(SrcOp.fvalue[1]);
    case 0b100:
      return air.getFloat(SrcOp.fvalue[2]);
    case 0b1000:
      return air.getFloat(SrcOp.fvalue[3]);
    default:
      for (int i = 0; i < 4; i++) {
        if (Mask & (1 << i)) {
          Constants.push_back(air.getFloat(SrcOp.fvalue[i]));
        }
      }
      break;
    }
    break;
  case OperandDataType::Integer:
    switch (Mask) {
    case 0b1:
      return air.getInt(SrcOp.uvalue[0]);
    case 0b10:
      return air.getInt(SrcOp.uvalue[1]);
    case 0b100:
      return air.getInt(SrcOp.uvalue[2]);
    case 0b1000:
      return air.getInt(SrcOp.uvalue[3]);
    default:
      for (int i = 0; i < 4; i++) {
        if (Mask & (1 << i)) {
          Constants.push_back(air.getInt(SrcOp.uvalue[i]));
        }
      }
      break;
    }
    break;
  case OperandDataType::Half16X16:
    // in case f16to32 reads a literal (doesn't make much sense)
    switch (Mask) {
    case 0b1:
      return air.getHalf(SrcOp.uvalue[0]);
    case 0b10:
      return air.getHalf(SrcOp.uvalue[1]);
    case 0b100:
      return air.getHalf(SrcOp.uvalue[2]);
    case 0b1000:
      return air.getHalf(SrcOp.uvalue[3]);
    default:
      for (int i = 0; i < 4; i++) {
        if (Mask & (1 << i)) {
          Constants.push_back(air.getHalf(SrcOp.uvalue[i]));
        }
      }
      break;
    }
    break;
  default:
    llvm_unreachable("unhandled operand data type");
  }
  return llvm::ConstantVector::get(Constants);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandInput &SrcOp, mask_t Mask) {

  auto Handle = res.input.ptr_int4;
  auto TyHandle = GetArrayType(Handle);

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto TyInt = air.getIntTy();
    auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), ir.getInt32(SrcOp.regid), ir.getInt32(Comp)});
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  auto TyIntVec4 = air.getIntTy(4);
  auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), ir.getInt32(SrcOp.regid)});
  auto ValueIntVec4 = ir.CreateLoad(TyIntVec4, Ptr);
  return ApplySrcModifier(SrcOp._, ValueIntVec4, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandTemp &SrcOp, mask_t Mask) {

  auto Handle = res.temp.ptr_int4;

  if (SrcOp.phase != ~0u) {
    Handle = res.phases[SrcOp.phase].temp.ptr_int4;
  }
  auto TyHandle = GetArrayType(Handle);
  auto TyInt = air.getIntTy();

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto Ptr = ir.CreateGEP(
        TyHandle, Handle,
        {ir.getInt32(0), ir.CreateAdd(ir.CreateShl(ir.getInt32(SrcOp.regid), 2), ir.getInt32(Comp))}
    );
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  llvm::Value *ValueIntVec4 = llvm::PoisonValue::get(air.getIntTy(4));
  for (auto [DstComp, _] : EnumerateComponents(MemoryAccessMask(Mask, SrcOp._.swizzle))) {
    auto Ptr = ir.CreateGEP(
        TyHandle, Handle,
        {ir.getInt32(0), ir.CreateAdd(ir.CreateShl(ir.getInt32(SrcOp.regid), 2), ir.getInt32(DstComp))}
    );
    ValueIntVec4 = ir.CreateInsertElement(ValueIntVec4, ir.CreateLoad(TyInt, Ptr), DstComp);
  }
  return ApplySrcModifier(SrcOp._, ValueIntVec4, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandAttribute &SrcOp, mask_t Mask) {
  using shader::common::InputAttribute;
  llvm::Value *Ret = llvm::PoisonValue::get(air.getIntTy(4));
  switch (SrcOp.attribute) {
  case InputAttribute::VertexId:
  case InputAttribute::InstanceId:
    assert(0 && "never reached: should be handled separately");
    break;
  case InputAttribute::ThreadId: {
    Ret = res.thread_id_arg;
    break;
  }
  case InputAttribute::ThreadIdInGroup: {
    Ret = res.thread_id_in_group_arg;
    break;
  }
  case InputAttribute::ThreadGroupId: {
    Ret = res.thread_group_id_arg;
    break;
  }
  case InputAttribute::ThreadIdInGroupFlatten: {
    Ret = res.thread_id_in_group_flat_arg;
    break;
  }

  case InputAttribute::OutputControlPointId:
  case InputAttribute::ForkInstanceId:
  case InputAttribute::JoinInstanceId: {
    Ret = res.thread_id_in_patch;
    break;
  }
  case InputAttribute::CoverageMask: {
    // with one raster sample, input coverage is that sample's alone and the mask selects only output samples, as it
    // does a target-independent rasterizer's (D3D11.3 3.5.6.2)
    Ret = ctx.pso_single_raster_sample ? ir.CreateZExt(ir.CreateICmpNE(res.coverage_mask_arg, ir.getInt32(0)), ir.getInt32Ty())
          : ctx.pso_sample_mask != 0xffffffff && !ctx.pso_forced_samples ? ir.CreateAnd(res.coverage_mask_arg, ctx.pso_sample_mask)
                                                                         : res.coverage_mask_arg;
    Ret = air.D3DCoverage(Ret);
    break;
  }
  case InputAttribute::InnerCoverage: {
    Ret = res.inner_coverage ? res.inner_coverage : ir.getInt32(0);
    break;
  }
  case InputAttribute::Domain: {
    Ret = res.domain;
    break;
  }
  case InputAttribute::PrimitiveId: {
    Ret = res.patch_id;
    break;
  }
  case InputAttribute::GSInstanceId: {
    Ret = res.gs_instance_id;
    break;
  }
  }

  return ApplySrcModifier(SrcOp._, Ret, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandIndexableTemp &SrcOp, mask_t Mask) {

  indexable_register_file regfile;

  if (SrcOp.phase != ~0u) {
    regfile = res.phases[SrcOp.phase].indexable_temp_map[SrcOp.regfile];
  } else {
    regfile = res.indexable_temp_map[SrcOp.regfile];
  }

  auto Handle = regfile.ptr_int_vec;
  auto TyHandle = GetArrayType(Handle);
  auto Index = LoadOperandIndex(SrcOp.regindex);
  auto TyInt = air.getIntTy();

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto Ptr = ir.CreateGEP(
        TyHandle, Handle,
        {ir.getInt32(0), ir.CreateAdd(ir.CreateMul(Index, ir.getInt32(regfile.vec_size)), ir.getInt32(Comp))}
    );
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  auto TyIntVec = air.getIntTy(regfile.vec_size);
  llvm::Value *ValueIntVec = llvm::PoisonValue::get(TyIntVec);
  for (auto [DstComp, _] : EnumerateComponents(MemoryAccessMask(Mask, SrcOp._.swizzle))) {
    auto Ptr = ir.CreateGEP(
        TyHandle, Handle,
        {ir.getInt32(0), ir.CreateAdd(ir.CreateMul(Index, ir.getInt32(regfile.vec_size)), ir.getInt32(DstComp))}
    );
    ValueIntVec = ir.CreateInsertElement(ValueIntVec, ir.CreateLoad(TyInt, Ptr), DstComp);
  }
  return ApplySrcModifier(SrcOp._, ValueIntVec, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandIndexableInput &SrcOp, mask_t Mask) {

  auto Handle = res.input.ptr_int4;
  auto TyHandle = GetArrayType(Handle);

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto TyInt = air.getIntTy();
    auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), LoadOperandIndex(SrcOp.regindex), ir.getInt32(Comp)});
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  auto TyIntVec4 = air.getIntTy(4);
  auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), LoadOperandIndex(SrcOp.regindex)});
  auto ValueIntVec4 = ir.CreateLoad(TyIntVec4, Ptr);
  return ApplySrcModifier(SrcOp._, ValueIntVec4, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandInputICP &SrcOp, mask_t Mask) {
  /* applies to both hull and domain shader, in this case input is a "2d" array */
  auto Handle = res.input.ptr_int4;
  auto TyHandle = GetArrayType(Handle);

  auto CPId = LoadOperandIndex(SrcOp.cpid);
  auto RegId = LoadOperandIndex(SrcOp.regid);

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto TyInt = air.getIntTy();
    auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), CPId, RegId, ir.getInt32(Comp)});
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  auto TyIntVec4 = air.getIntTy(4);
  auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), CPId, RegId});
  auto ValueIntVec4 = ir.CreateLoad(TyIntVec4, Ptr);
  return ApplySrcModifier(SrcOp._, ValueIntVec4, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandInputPC &SrcOp, mask_t Mask) {

  auto Handle = res.patch_constant_output.ptr_int4;
  auto TyHandle = GetArrayType(Handle);

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto TyInt = air.getIntTy();
    auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), LoadOperandIndex(SrcOp.regindex), ir.getInt32(Comp)});
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  auto TyIntVec4 = air.getIntTy(4);
  auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), LoadOperandIndex(SrcOp.regindex)});
  auto ValueIntVec4 = ir.CreateLoad(TyIntVec4, Ptr);
  return ApplySrcModifier(SrcOp._, ValueIntVec4, Mask);
}

llvm::Value *
Converter::LoadOperand(const SrcOperandInputOCP &SrcOp, mask_t Mask) {
  /* applies to both hull and domain shader, in this case input is a "2d" array */
  auto Handle = res.output.ptr_int4;
  auto TyHandle = GetArrayType(Handle);

  auto CPId = LoadOperandIndex(SrcOp.cpid);
  auto RegId = LoadOperandIndex(SrcOp.regid);

  if (auto Comp = ComponentFromScalarMask(Mask, SrcOp._.swizzle); Comp >= 0) {
    auto TyInt = air.getIntTy();
    auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), CPId, RegId, ir.getInt32(Comp)});
    auto ValueInt = ir.CreateLoad(TyInt, Ptr);
    return ApplySrcModifier(SrcOp._, ValueInt, Mask);
  }

  auto TyIntVec4 = air.getIntTy(4);
  auto Ptr = ir.CreateGEP(TyHandle, Handle, {ir.getInt32(0), CPId, RegId});
  auto ValueIntVec4 = ir.CreateLoad(TyIntVec4, Ptr);
  return ApplySrcModifier(SrcOp._, ValueIntVec4, Mask);
}

llvm::Value *
Converter::ApplySrcModifier(SrcOperandCommon C, llvm::Value *Value, mask_t Mask) {
  using namespace llvm::air;

  Value = MaskSwizzle(Value, Mask, C.swizzle);
  switch (C.read_type) {
  case OperandDataType::Float:
    Value = BitcastToFloat(Value);
    if (C.abs)
      Value = air.CreateFPUnOp(AIRBuilder::fabs, Value);
    if (C.neg)
      Value = ir.CreateFNeg(Value);
    break;
  case OperandDataType::Integer:
    Value = BitcastToInt32(Value);
    if (C.neg)
      Value = ir.CreateNeg(Value);
    break;
  case OperandDataType::Half16X16:
    Value = TruncAndBitcastToHalf(Value);
    if (C.neg)
      Value = ir.CreateFNeg(Value);
    break;
  }
  return Value;
}

std::optional<TextureResourceHandle>
Converter::LoadTexture(const SrcOperandResource &SrcOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetSRVTexture(air, SrcOp.range_id, LoadOperandIndex(SrcOp.index));
  if (!descriptor)
    return {};

  return MakeTextureHandle(*descriptor, SrcOp.read_swizzle);
}

std::optional<TextureResourceHandle>
Converter::LoadTexture(const SrcOperandUAV &SrcOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetUAVTexture(air, SrcOp.range_id, LoadOperandIndex(SrcOp.index));
  if (!descriptor)
    return {};

  return MakeTextureHandle(*descriptor, SrcOp.read_swizzle);
}

std::optional<TextureResourceHandle>
Converter::LoadTexture(const AtomicDstOperandUAV &DstOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetUAVTexture(air, DstOp.range_id, LoadOperandIndex(DstOp.index));
  if (!descriptor)
    return {};

  return MakeTextureHandle(*descriptor, swizzle_identity);
}

std::optional<BufferResourceHandle>
Converter::LoadBuffer(const SrcOperandResource &SrcOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetSRVBuffer(air, SrcOp.range_id, LoadOperandIndex(SrcOp.index));

  if (!descriptor)
    return {};

  return MakeBufferHandle(*descriptor, SrcOp.read_swizzle);
}

std::optional<BufferResourceHandle>
Converter::LoadBuffer(const SrcOperandUAV &SrcOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetUAVBuffer(air, SrcOp.range_id, LoadOperandIndex(SrcOp.index));
  if (!descriptor)
    return {};

  return MakeBufferHandle(*descriptor, SrcOp.read_swizzle);
}

std::optional<AtomicBufferResourceHandle>
Converter::LoadBuffer(const AtomicDstOperandUAV &DstOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetUAVBuffer(air, DstOp.range_id, LoadOperandIndex(DstOp.index));
  if (!descriptor)
    return {};

  return AtomicBufferResourceHandle{
      descriptor->Pointer, descriptor->Metadata, descriptor->StructureStride, DstOp.mask,
      descriptor->GlobalCoherent && SupportsMemoryCoherency(), descriptor->Bounded
  };
}

std::optional<BufferResourceHandle>
Converter::LoadBuffer(const SrcOperandTGSM &SrcOp) {
  auto [stride, tgsm_h] = res.tgsm_map[SrcOp.id];

  llvm::Value *IntPtr = llvm::ConstantExpr::getInBoundsGetElementPtr(tgsm_h->getValueType(), tgsm_h, ir.getInt32(0));

  IntPtr = ir.CreatePointerCast(IntPtr, ir.getInt32Ty()->getPointerTo(tgsm_h->getAddressSpace()));

  return BufferResourceHandle{IntPtr, nullptr, stride, SrcOp.read_swizzle, false};
}
std::optional<AtomicBufferResourceHandle>
Converter::LoadBuffer(const AtomicOperandTGSM &DstOp) {
  auto [stride, tgsm_h] = res.tgsm_map[DstOp.id];

  llvm::Value *IntPtr = llvm::ConstantExpr::getInBoundsGetElementPtr(tgsm_h->getValueType(), tgsm_h, ir.getInt32(0));

  IntPtr = ir.CreatePointerCast(IntPtr, ir.getInt32Ty()->getPointerTo(tgsm_h->getAddressSpace()));

  return AtomicBufferResourceHandle{IntPtr, nullptr, stride, DstOp.mask, false};
}

std::optional<UAVCounterHandle>
Converter::LoadCounter(const AtomicDstOperandUAV &SrcOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetUAVCounter(air, SrcOp.range_id, LoadOperandIndex(SrcOp.index));
  if (!descriptor)
    return {};

  return UAVCounterHandle{descriptor->Pointer};
}

std::optional<SamplerHandle>
Converter::LoadSampler(const SrcOperandSampler &SrcOp) {
  using namespace llvm::air;

  auto descriptor = ctx.binding.GetSampler(air, SrcOp.range_id, LoadOperandIndex(SrcOp.index));
  if (!descriptor)
    return {};

  auto Bias = DecodeSamplerBias(descriptor->Metadata);
  NoteSampler(*descriptor);
  return SamplerHandle{
      descriptor->SamplerHandle, descriptor->CubeSamplerHandle, Bias, descriptor->Metadata, descriptor->Border
  };
}

void
Converter::StoreOperand(const DstOperandOutput &DstOp, llvm::Value *Value) {
  if (ctx.shader_type == microsoft::D3D11_SB_HULL_SHADER && DstOp.phase == ~0u)
    return StoreOperandHull(DstOp, Value);

  auto ValueInt = ZExtAndBitcastToInt32(Value);

  auto Handle = res.output.ptr_int4;
  if (DstOp.phase != ~0u) {
    Handle = res.patch_constant_output.ptr_int4;
  }
  auto TyHandle = GetArrayType(Handle);

  if ((DstOp._.mask & kMaskAll) == kMaskAll) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), ir.getInt32(DstOp.regid)});
    ir.CreateStore(VectorSplat(4, ValueInt), Ptr);
    return;
  }
  for (auto [DstComp, SrcComp] : EnumerateComponents(DstOp._.mask)) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), ir.getInt32(DstOp.regid), ir.getInt32(DstComp)});
    ir.CreateStore(ExtractElement(ValueInt, SrcComp), Ptr);
  }
}

void
Converter::StoreOperandHull(const DstOperandOutput &DstOp, llvm::Value *Value) {
  auto ValueInt = ZExtAndBitcastToInt32(Value);

  auto Handle = res.output.ptr_int4;
  auto TyHandle = GetArrayType(Handle);

  auto CPId = res.thread_id_in_patch;
  auto RegId = ir.getInt32(DstOp.regid);

  if ((DstOp._.mask & kMaskAll) == kMaskAll) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), CPId, RegId});
    ir.CreateStore(VectorSplat(4, ValueInt), Ptr);
    return;
  }
  for (auto [DstComp, SrcComp] : EnumerateComponents(DstOp._.mask)) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), CPId, RegId, ir.getInt32(DstComp)});
    ir.CreateStore(ExtractElement(ValueInt, SrcComp), Ptr);
  }
}

void
Converter::StoreOperand(const DstOperandOutputCoverageMask &DstOp, llvm::Value *Value) {
  auto ValueInt = ZExtAndBitcastToInt32(Value);
  auto Ptr = ir.CreateConstGEP1_32(ir.getInt32Ty(), res.coverage_mask_reg, 0);
  ir.CreateStore(air.MetalCoverage(ExtractElement(ValueInt, 0)), Ptr);
}

void
Converter::StoreOperand(const DstOperandOutputStencilRef &DstOp, llvm::Value *Value) {
  auto ValueInt = ZExtAndBitcastToInt32(Value);
  auto Ptr = ir.CreateConstGEP1_32(ir.getInt32Ty(), res.stencil_ref_reg, 0);
  ir.CreateStore(ExtractElement(ValueInt, 0), Ptr);
}

void
Converter::StoreOperand(const DstOperandOutputDepth &DstOp, llvm::Value *Value) {
  auto ValueFloat = ZExtAndBitcastToFloat(Value);
  auto Ptr = ir.CreateConstGEP1_32(ir.getFloatTy(), res.depth_output_reg, 0);
  ir.CreateStore(ExtractElement(ValueFloat, 0), Ptr);
}

void
Converter::StoreOperand(const DstOperandIndexableOutput &DstOp, llvm::Value *Value) {
  if (ctx.shader_type == microsoft::D3D11_SB_HULL_SHADER && DstOp.phase == ~0u)
    return StoreOperandHull(DstOp, Value);

  auto ValueInt = ZExtAndBitcastToInt32(Value);

  auto Handle = res.output.ptr_int4;
  if (DstOp.phase != ~0u) {
    Handle = res.patch_constant_output.ptr_int4;
  }
  auto TyHandle = GetArrayType(Handle);
  auto Index = LoadOperandIndex(DstOp.regindex);

  if ((DstOp._.mask & kMaskAll) == kMaskAll) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), Index});
    ir.CreateStore(VectorSplat(4, ValueInt), Ptr);
    return;
  }
  for (auto [DstComp, SrcComp] : EnumerateComponents(DstOp._.mask)) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), Index, ir.getInt32(DstComp)});
    ir.CreateStore(ExtractElement(ValueInt, SrcComp), Ptr);
  }
}

void
Converter::StoreOperandHull(const DstOperandIndexableOutput &DstOp, llvm::Value *Value) {
  auto ValueInt = ZExtAndBitcastToInt32(Value);

  auto Handle = res.output.ptr_int4;
  auto TyHandle = GetArrayType(Handle);
  auto Index = ir.CreateAdd(
      ir.CreateMul(res.thread_id_in_patch, ir.getInt32(res.output_element_count)), LoadOperandIndex(DstOp.regindex)
  );

  if ((DstOp._.mask & kMaskAll) == kMaskAll) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), Index});
    ir.CreateStore(VectorSplat(4, ValueInt), Ptr);
    return;
  }
  for (auto [DstComp, SrcComp] : EnumerateComponents(DstOp._.mask)) {
    auto Ptr = ir.CreateInBoundsGEP(TyHandle, Handle, {ir.getInt32(0), Index, ir.getInt32(DstComp)});
    ir.CreateStore(ExtractElement(ValueInt, SrcComp), Ptr);
  }
}

void
Converter::StoreOperand(const DstOperandTemp &DstOp, llvm::Value *Value) {
  auto ValueInt = ZExtAndBitcastToInt32(Value);

  auto Handle = res.temp.ptr_int4;

  if (DstOp.phase != ~0u) {
    Handle = res.phases[DstOp.phase].temp.ptr_int4;
  }
  auto TyHandle = GetArrayType(Handle);

  for (auto [DstComp, SrcComp] : EnumerateComponents(DstOp._.mask)) {
    auto Ptr = ir.CreateInBoundsGEP(
        TyHandle, Handle,
        {ir.getInt32(0), ir.CreateAdd(ir.CreateShl(ir.getInt32(DstOp.regid), 2), ir.getInt32(DstComp))}
    );
    ir.CreateStore(ExtractElement(ValueInt, SrcComp), Ptr);
  }
}

void
Converter::StoreOperand(const DstOperandIndexableTemp &DstOp, llvm::Value *Value) {
  auto ValueInt = ZExtAndBitcastToInt32(Value);

  indexable_register_file regfile;
  if (DstOp.phase != ~0u) {
    regfile = res.phases[DstOp.phase].indexable_temp_map[DstOp.regfile];
  } else {
    regfile = res.indexable_temp_map[DstOp.regfile];
  }

  auto Handle = regfile.ptr_int_vec;
  auto TyHandle = GetArrayType(Handle);
  auto Index = LoadOperandIndex(DstOp.regindex);

  for (auto [DstComp, SrcComp] : EnumerateComponents(DstOp._.mask)) {
    auto Ptr = ir.CreateInBoundsGEP(
        TyHandle, Handle,
        {ir.getInt32(0), ir.CreateAdd(ir.CreateMul(Index, ir.getInt32(regfile.vec_size)), ir.getInt32(DstComp))}
    );
    ir.CreateStore(ExtractElement(ValueInt, SrcComp), Ptr);
  }
}

llvm::Value *
Converter::BitcastToFloat(llvm::Value *Value) {
  auto Ty = Value->getType();
  if (Ty->getScalarType()->isFloatTy()) {
    return Value;
  }
  if (auto TyVec = llvm::dyn_cast<llvm::FixedVectorType>(Ty)) {
    return ir.CreateBitCast(Value, air.getFloatTy(TyVec->getNumElements()));
  }
  return ir.CreateBitCast(Value, ir.getFloatTy());
}

llvm::Value *
Converter::BitcastToInt32(llvm::Value *Value) {
  auto Ty = Value->getType();
  if (Ty->getScalarType()->isIntegerTy(32)) {
    return Value;
  }
  if (auto TyVec = llvm::dyn_cast<llvm::FixedVectorType>(Ty)) {
    return ir.CreateBitCast(Value, air.getIntTy(TyVec->getNumElements()));
  }
  return ir.CreateBitCast(Value, ir.getInt32Ty());
}

llvm::Value *
Converter::TruncAndBitcastToHalf(llvm::Value *Value) {
  auto Ty = Value->getType();
  if (Ty->getScalarType()->isHalfTy()) {
    return Value;
  }
  if (auto TyVec = llvm::dyn_cast<llvm::FixedVectorType>(Ty)) {
    auto ElementCount = TyVec->getNumElements();
    auto TyShortVec = llvm::FixedVectorType::get(ir.getInt16Ty(), ElementCount);
    if (!Ty->getScalarType()->isIntegerTy(32)) {
      Value = ir.CreateBitCast(Value, air.getIntTy(ElementCount));
    }
    return ir.CreateBitCast(ir.CreateTrunc(Value, TyShortVec), air.getHalfTy(ElementCount));
  }
  if (!Ty->getScalarType()->isIntegerTy(32)) {
    Value = ir.CreateBitCast(Value, ir.getInt32Ty());
  }
  return ir.CreateBitCast(ir.CreateTrunc(Value, ir.getInt16Ty()), air.getHalfTy());
}

llvm::Value *
Converter::ZExtAndBitcastToInt32(llvm::Value *Value) {
  auto Ty = Value->getType();
  if (Ty->getScalarType()->isHalfTy()) {
    if (auto TyVec = llvm::dyn_cast<llvm::FixedVectorType>(Ty)) {
      auto ElementCount = TyVec->getNumElements();
      auto TyShortVec = llvm::FixedVectorType::get(ir.getInt16Ty(), ElementCount);
      return ir.CreateZExt(ir.CreateBitCast(Value, TyShortVec), air.getIntTy(ElementCount));
    }
    return ir.CreateZExt(ir.CreateBitCast(Value, ir.getInt16Ty()), ir.getInt32Ty());
  }
  return BitcastToInt32(Value);
}

llvm::Value *
Converter::ZExtAndBitcastToFloat(llvm::Value *Value) {
  auto Ty = Value->getType();
  if (Ty->getScalarType()->isHalfTy()) {
    // doesn't make much sense but just in case
    Value = ZExtAndBitcastToInt32(Value);
  }
  return BitcastToFloat(Value);
}

llvm::Value *
Converter::MaskSwizzle(llvm::Value *Value, mask_t Mask, Swizzle Swizzle) {
  if (!isa<llvm::FixedVectorType>(Value->getType())) {
    switch (Mask) {
    case 0b1:
    case 0b10:
    case 0b100:
    case 0b1000:
      return Value;
    case 0b1100:
    case 0b0110:
    case 0b0011:
    case 0b1010:
    case 0b0101:
    case 0b1001:
      return ir.CreateVectorSplat(2, Value);
    case 0b1101:
    case 0b1011:
    case 0b1110:
    case 0b0111:
      return ir.CreateVectorSplat(3, Value);
    case 0b1111:
      return ir.CreateVectorSplat(4, Value);
    default:
      break;
    }
    return Value;
  }
  switch (Mask) {
  case 0b1:
    return ir.CreateExtractElement(Value, Swizzle[0]);
  case 0b10:
    return ir.CreateExtractElement(Value, Swizzle[1]);
  case 0b100:
    return ir.CreateExtractElement(Value, Swizzle[2]);
  case 0b1000:
    return ir.CreateExtractElement(Value, Swizzle[3]);
  case 0b1100:
    return ir.CreateShuffleVector(Value, {Swizzle[2], Swizzle[3]});
  case 0b0110:
    return ir.CreateShuffleVector(Value, {Swizzle[1], Swizzle[2]});
  case 0b0011:
    return ir.CreateShuffleVector(Value, {Swizzle[0], Swizzle[1]});
  case 0b1010:
    return ir.CreateShuffleVector(Value, {Swizzle[1], Swizzle[3]});
  case 0b0101:
    return ir.CreateShuffleVector(Value, {Swizzle[0], Swizzle[2]});
  case 0b1001:
    return ir.CreateShuffleVector(Value, {Swizzle[0], Swizzle[3]});
  case 0b1101:
    return ir.CreateShuffleVector(Value, {Swizzle[0], Swizzle[2], Swizzle[3]});
  case 0b1011:
    return ir.CreateShuffleVector(Value, {Swizzle[0], Swizzle[1], Swizzle[3]});
  case 0b1110:
    return ir.CreateShuffleVector(Value, {Swizzle[1], Swizzle[2], Swizzle[3]});
  case 0b0111:
    return ir.CreateShuffleVector(Value, {Swizzle[0], Swizzle[1], Swizzle[2]});
  case 0b1111:
    return ir.CreateShuffleVector(Value, {Swizzle[0], Swizzle[1], Swizzle[2], Swizzle[3]});
  default:
    break;
  }
  return Value;
}

void
Converter::operator()(const InstMov &mov) {
  auto FM = UseFastMath(mov._.precise_mask);
  mask_t Mask = GetMask(mov.dst);
  auto Value = LoadOperand(mov.src, Mask);
  StoreOperand(mov.dst, Value, mov._.saturate);
}

void
Converter::operator()(const InstMovConditional &movc) {
  auto FM = UseFastMath(movc._.precise_mask);
  mask_t Mask = GetMask(movc.dst);
  auto Src0 = LoadOperand(movc.src0, Mask);
  auto Src1 = LoadOperand(movc.src1, Mask);
  auto Cond = LoadOperand(movc.src_cond, Mask);
  auto CondZero = llvm::Constant::getNullValue(Cond->getType());
  auto Result = ir.CreateSelect(ir.CreateICmpNE(Cond, CondZero), Src0, Src1);
  StoreOperand(movc.dst, Result, movc._.saturate);
}
void
Converter::operator()(const InstSwapConditional &swapc) {
  mask_t Mask0 = GetMask(swapc.dst0);
  mask_t Mask1 = GetMask(swapc.dst1);
  mask_t MaskCombined = Mask0 | Mask1;

  auto Src0 = LoadOperand(swapc.src0, MaskCombined);
  auto Src1 = LoadOperand(swapc.src1, MaskCombined);
  auto Cond = LoadOperand(swapc.src_cond, MaskCombined);

  auto Result0 = ir.CreateSelect(
      ir.CreateIsNotNull(ExtractFromCombinedMask(Cond, MaskCombined, Mask0)),
      ExtractFromCombinedMask(Src1, MaskCombined, Mask0), ExtractFromCombinedMask(Src0, MaskCombined, Mask0)
  );
  auto Result1 = ir.CreateSelect(
      ir.CreateIsNotNull(ExtractFromCombinedMask(Cond, MaskCombined, Mask1)),
      ExtractFromCombinedMask(Src0, MaskCombined, Mask1), ExtractFromCombinedMask(Src1, MaskCombined, Mask1)
  );

  StoreOperand(swapc.dst0, Result0);
  StoreOperand(swapc.dst1, Result1);
}

void
Converter::operator()(const InstDotProduct &dot) {
  auto FM = UseFastMath(dot._.precise_mask);
  static mask_t DimensionMask[] = {kMaskVecXY, kMaskVecXYZ, kMaskAll};
  if (dot.dimension < 2 || dot.dimension > 4) {
    return;
  }
  mask_t Mask = DimensionMask[dot.dimension - 2];
  auto LHS = LoadOperand(dot.src0, Mask);
  auto RHS = LoadOperand(dot.src1, Mask);
  auto Result = air.CreateDotProduct(LHS, RHS);
  StoreOperand(dot.dst, Result, dot._.saturate);
}

void
Converter::operator()(const InstFloatUnaryOp &unary) {
  using namespace llvm::air;

  auto FM = UseFastMath(unary._.precise_mask);
  mask_t Mask = GetMask(unary.dst);
  auto Value = LoadOperand(unary.src, Mask);

  switch (unary.op) {
  case FloatUnaryOp::Log2:
    Value = air.CreateFPUnOp(AIRBuilder::log2, Value);
    break;
  case FloatUnaryOp::Exp2:
    Value = air.CreateFPUnOp(AIRBuilder::exp2, Value);
    break;
  case FloatUnaryOp::Rcp:
    Value = ir.CreateFDiv(llvm::ConstantFP::get(Value->getType(), 1.0), Value);
    break;
  case FloatUnaryOp::Rsq:
    Value = air.CreateFPUnOp(AIRBuilder::rsqrt, Value);
    break;
  case FloatUnaryOp::Sqrt:
    // Metal's fast square root is x * rsqrt(x), up to 1.7 ulp; D3D asks 1 (D3D11.3 22.10.21), which a precise shader
    // gets: the exact one is 4.7 times the cost
    Value = air.CreateFPUnOp(AIRBuilder::sqrt, Value, !unary._.precise_mask);
    break;
  case FloatUnaryOp::Fraction:
    Value = Fraction(Value);
    break;
  case FloatUnaryOp::RoundNearestEven:
    Value = air.CreateFPUnOp(AIRBuilder::rint, Value);
    break;
  case FloatUnaryOp::RoundNegativeInf:
    Value = air.CreateFPUnOp(AIRBuilder::floor, Value);
    break;
  case FloatUnaryOp::RoundPositiveInf:
    Value = air.CreateFPUnOp(AIRBuilder::ceil, Value);
    break;
  case FloatUnaryOp::RoundZero:
    Value = air.CreateFPUnOp(AIRBuilder::trunc, Value);
    break;
  }

  StoreOperand(unary.dst, Value, unary._.saturate);
}

void
Converter::operator()(const InstFloatBinaryOp &bin) {
  using namespace llvm::air;

  auto FM = UseFastMath(bin._.precise_mask);
  mask_t Mask = GetMask(bin.dst);
  auto LHS = LoadOperand(bin.src0, Mask);
  auto RHS = LoadOperand(bin.src1, Mask);

  llvm::Value *Result = llvm::PoisonValue::get(LHS->getType());

  switch (bin.op) {
  case FloatBinaryOp::Add:
    Result = ir.CreateFAdd(LHS, RHS);
    break;
  case FloatBinaryOp::Mul: {
    Result = ir.CreateFMul(LHS, RHS);
    break;
  }
  case FloatBinaryOp::Div:
    Result = ir.CreateFDiv(LHS, RHS);
    break;
  // the operand that is not NaN (D3D11.3 22.10.10). MSL leaves Metal's fast variants undefined for a NaN, and
  // d3d12_minmax checks that the GPU gives it
  case FloatBinaryOp::Min: {
    Result = air.CreateFPBinOp(AIRBuilder::fmin, LHS, RHS);
    break;
  }
  case FloatBinaryOp::Max: {
    Result = air.CreateFPBinOp(AIRBuilder::fmax, LHS, RHS);
    break;
  }
  }

  StoreOperand(bin.dst, Result, bin._.saturate);
}

void
Converter::operator()(const InstIntegerUnaryOp &unary) {
  using namespace llvm::air;

  mask_t Mask = GetMask(unary.dst);
  auto Value = LoadOperand(unary.src, Mask);

  switch (unary.op) {
  case IntegerUnaryOp::Neg:
    Value = ir.CreateNeg(Value);
    break;
  case IntegerUnaryOp::Not:
    Value = ir.CreateNot(Value);
    break;
  case IntegerUnaryOp::ReverseBits:
    Value = air.CreateIntUnOp(AIRBuilder::reverse_bits, Value);
    break;
  case IntegerUnaryOp::CountBits:
    Value = air.CreateIntUnOp(AIRBuilder::popcount, Value);
    break;
  case IntegerUnaryOp::FirstHiBitSigned:
  case IntegerUnaryOp::FirstHiBit:
  case IntegerUnaryOp::FirstLowBit:
    Value = FirstBit(unary.op, Value);
    break;
  }

  StoreOperand(unary.dst, Value);
}

llvm::Value *
Converter::FirstBit(IntegerUnaryOp Op, llvm::Value *Value) {
  switch (Op) {
  case IntegerUnaryOp::FirstHiBitSigned:
    Value = ir.CreateSelect(
        ir.CreateIsNotNeg(Value), air.CreateCountZero(Value, false),
        ir.CreateAdd(
            air.CreateCountZero(ir.CreateShl(ir.CreateNot(Value), 1ull), false),
            llvm::ConstantInt::get(Value->getType(), 1)
        )
    );
    break;
  case IntegerUnaryOp::FirstHiBit:
    Value = air.CreateCountZero(Value, false);
    break;
  default:
    Value = air.CreateCountZero(Value, true);
    break;
  }
  // a count of the operand's whole width, or more, says no bit was found
  auto Bits = Value->getType()->getScalarSizeInBits();
  return MaxIfInMask(llvm::maskTrailingOnes<uint64_t>(Bits) - (Bits - 1), Value);
}

llvm::Value *
Converter::Fraction(llvm::Value *Value) {
  // D3D's own definition, "dest = src0 - round_ni(src0)" (D3D11.3 22.10.7), as a subtraction that may not assume a
  // finite operand: an infinity less itself, and a NaN, are NaN, as TableFrc asks. On an Apple M4 it gives, bit for bit,
  // what Metal's fast fract with a NaN selected for a non-finite operand gives, for every 32-bit and 16-bit input,
  // without the bit test and the select (4-7% of the perf probe's math shaders). MULLION_AIRCONV_SKIP=frac-floor (in
  // the shader cache's key) takes the select instead
  using llvm::air::AIRBuilder;
  static const bool Select = [] {
    auto Skip = getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP");
    return Skip && strstr(Skip, "frac-floor");
  }();
  auto Type = Value->getType();
  if (!Select) {
    auto Floor = air.CreateFPUnOp(AIRBuilder::floor, Value, false);
    llvm::IRBuilder<>::FastMathFlagGuard Strict(ir);
    ir.clearFastMathFlags();
    return ir.CreateFSub(Value, Floor);
  }
  // integer selection survives fast math's cancellation
  auto Scalar = Type->getScalarType();
  auto Bits = ir.CreateBitCast(Value, Type->getWithNewType(ir.getIntNTy(Scalar->getScalarSizeInBits())));
  auto Inf = llvm::APFloat::getInf(Scalar->getFltSemantics()).bitcastToAPInt();
  auto NonFinite = ir.CreateICmpEQ(ir.CreateAnd(Bits, Inf), llvm::ConstantInt::get(Bits->getType(), Inf));
  auto Fraction = ir.CreateBitCast(air.CreateFPUnOp(AIRBuilder::fract, Value), Bits->getType());
  auto NaN = llvm::APFloat::getQNaN(Scalar->getFltSemantics()).bitcastToAPInt();
  return ir.CreateBitCast(ir.CreateSelect(NonFinite, llvm::ConstantInt::get(Bits->getType(), NaN), Fraction), Type);
}

llvm::Value *
Converter::SinCos(llvm::air::AIRBuilder::FPUnOp Op, llvm::Value *Value) {
  // sine and cosine use Metal's fast functions, which take a fraction of the precise ones' time, on the angle less its
  // whole turns, where Metal bounds their error (2^-13 in [-pi, pi], MSL specification, accuracy with fast math),
  // within what D3D asks up to 100 pi (D3D11.3 22.10.20); no branch splits the shader. the turns come off in two parts,
  // the second the first's rounding error. a huge angle keeps more than a turn, and is clamped into one: past 100 pi any
  // value is D3D's, and a DXBC tangent (a sine over a cosine) stays finite. an infinity or a NaN is NaN. A tangent stays
  // precise: Metal's fast one is NaN for large finite values. Sine and tangent of a zero are that zero, sign included,
  // and a 32-bit denormal counts as its sign's zero (D3D11.3 22.10.20; DXIL.rst, Sin and Tan), where Metal's keep the
  // denormal and lose a half zero's sign
  using llvm::air::AIRBuilder;
  auto Type = Value->getType();
  auto compute = [&](bool Fast) -> llvm::Value * {
    // a half one is computed as a float and rounded, as precise as D3D asks
    auto Float = Type->getWithNewType(ir.getFloatTy());
    llvm::Value *Angle = Float == Type ? Value : ir.CreateFPExt(Value, Float);
    if (Fast) {
      constexpr double Turn = 2 * llvm::numbers::pi;
      constexpr float Part = Turn, Rest = Turn - Part;
      llvm::APFloat Pi(llvm::numbers::pi);
      bool Lost;
      Pi.convert(llvm::APFloat::IEEEsingle(), llvm::APFloat::rmTowardZero, &Lost);
      auto Off = ir.CreateFNeg(air.CreateFPUnOp(AIRBuilder::rint, ir.CreateFMul(Angle, llvm::ConstantFP::get(Float, 1 / Turn))));
      Angle = air.CreateFMA(Off, llvm::ConstantFP::get(Float, Part), Angle);
      Angle = air.CreateFMA(Off, llvm::ConstantFP::get(Float, Rest), Angle);
      Angle = air.CreateFPBinOp(AIRBuilder::fmax, Angle, llvm::ConstantFP::get(Float, -Pi));
      Angle = air.CreateFPBinOp(AIRBuilder::fmin, Angle, llvm::ConstantFP::get(Float, Pi));
    }
    auto Result = air.CreateFPUnOp(Op, Angle, Fast);
    return Float == Type ? Result : ir.CreateFPTrunc(Result, Type);
  };
  auto Scalar = Type->getScalarType();
  auto Width = Scalar->getScalarSizeInBits();
  auto Bits = ir.CreateBitCast(Value, Type->getWithNewType(ir.getIntNTy(Width)));
  auto Sign = llvm::APInt::getSignMask(Width);
  auto Inf = llvm::APFloat::getInf(Scalar->getFltSemantics()).bitcastToAPInt();
  llvm::Value *Result;
  if (Op == AIRBuilder::tan) {
    Result = compute(false);
  } else {
    // integer selection survives fast math's cancellation
    auto NonFinite = ir.CreateICmpEQ(ir.CreateAnd(Bits, Inf), llvm::ConstantInt::get(Bits->getType(), Inf));
    auto NaN = llvm::APFloat::getQNaN(Scalar->getFltSemantics()).bitcastToAPInt();
    Result = ir.CreateBitCast(
        ir.CreateSelect(NonFinite, llvm::ConstantInt::get(Bits->getType(), NaN), ir.CreateBitCast(compute(true), Bits->getType())),
        Type
    );
  }
  if (Op == AIRBuilder::cos)
    return Result;
  // a 32-bit denormal has no exponent bits; 16-bit denormals are kept (D3D11.3 3.1.5), so there only a zero counts
  auto Counted = Scalar->isFloatTy() ? Inf : ~Sign;
  auto Zero = ir.CreateICmpEQ(ir.CreateAnd(Bits, Counted), llvm::ConstantInt::get(Bits->getType(), 0));
  return ir.CreateSelect(Zero, ir.CreateBitCast(ir.CreateAnd(Bits, Sign), Type), Result);
}

void
Converter::operator()(const InstIntegerBinaryOp &bin) {
  using namespace llvm::air;

  mask_t Mask = GetMask(bin.dst);
  auto LHS = LoadOperand(bin.src0, Mask);
  auto RHS = LoadOperand(bin.src1, Mask);

  llvm::Value *Result = llvm::PoisonValue::get(LHS->getType());

  switch (bin.op) {
  case IntegerBinaryOp::UMin:
    Result = air.CreateIntBinOp(AIRBuilder::min, LHS, RHS);
    break;
  case IntegerBinaryOp::UMax:
    Result = air.CreateIntBinOp(AIRBuilder::max, LHS, RHS);
    break;
  case IntegerBinaryOp::IMin:
    Result = air.CreateIntBinOp(AIRBuilder::min, LHS, RHS, true);
    break;
  case IntegerBinaryOp::IMax:
    Result = air.CreateIntBinOp(AIRBuilder::max, LHS, RHS, true);
    break;
  case IntegerBinaryOp::IShl:
    Result = ir.CreateShl(LHS, ir.CreateAnd(RHS, 0x1f));
    break;
  case IntegerBinaryOp::IShr:
    Result = ir.CreateAShr(LHS, ir.CreateAnd(RHS, 0x1f));
    break;
  case IntegerBinaryOp::UShr:
    Result = ir.CreateLShr(LHS, ir.CreateAnd(RHS, 0x1f));
    break;
  case IntegerBinaryOp::Xor:
    Result = ir.CreateXor(LHS, RHS);
    break;
  case IntegerBinaryOp::Or:
    Result = ir.CreateOr(LHS, RHS);
    break;
  case IntegerBinaryOp::And:
    Result = ir.CreateAnd(LHS, RHS);
    break;
  case IntegerBinaryOp::Add:
    Result = ir.CreateAdd(LHS, RHS);
    break;
  }

  StoreOperand(bin.dst, Result);
}

void
Converter::operator()(const InstPartialDerivative &deriv) {
  auto FM = UseFastMath(deriv._.precise_mask);
  mask_t Mask = GetMask(deriv.dst);
  auto SrcValue = LoadOperand(deriv.src, Mask);
  auto Result = air.CreateDerivative(SrcValue, deriv.ddy);
  StoreOperand(deriv.dst, Result, deriv._.saturate);
}

void
Converter::operator()(const InstConvert &convert) {
  using namespace llvm::air;

  mask_t Mask = GetMask(convert.dst);
  auto Value = LoadOperand(convert.src, Mask);

  switch (convert.op) {
  case ConversionOp::HalfToFloat:
    Value = air.CreateConvertToFloat(Value);
    break;
  case ConversionOp::FloatToHalf:
    Value = ConvertToHalfTowardZero(Value);
    break;
  case ConversionOp::FloatToSigned:
    Value = air.CreateConvertToSigned(Value);
    break;
  case ConversionOp::SignedToFloat:
    Value = air.CreateConvertToFloat(Value);
    break;
  case ConversionOp::FloatToUnsigned:
    Value = air.CreateConvertToUnsigned(Value);
    break;
  case ConversionOp::UnsignedToFloat:
    Value = air.CreateConvertToFloat(Value, Signedness::Unsigned);
    break;
  }

  StoreOperand(convert.dst, Value);
}

void
Converter::operator()(const InstFloatCompare &cmp) {
  // ne is true and eq, ge and lt are false when an operand is NaN (D3D11.3 3.1.3.1): the comparison carries no
  // fast-math flag, which would let the compiler assume there is no NaN
  llvm::IRBuilder<>::FastMathFlagGuard FM(ir);
  ir.clearFastMathFlags();
  mask_t Mask = GetMask(cmp.dst);
  auto LHS = LoadOperand(cmp.src0, Mask);
  auto RHS = LoadOperand(cmp.src1, Mask);

  llvm::CmpInst::Predicate Pred = {};

  switch (cmp.cmp) {
  case FloatComparison::Equal:
    Pred = llvm::CmpInst::FCMP_OEQ;
    break;
  case FloatComparison::NotEqual:
    Pred = llvm::CmpInst::FCMP_UNE;
    break;
  case FloatComparison::GreaterEqual:
    Pred = llvm::CmpInst::FCMP_OGE;
    break;
  case FloatComparison::LessThan:
    Pred = llvm::CmpInst::FCMP_OLT;
    break;
  }

  llvm::Value * Result = ir.CreateFCmp(Pred, LHS, RHS);

  StoreOperand(cmp.dst, ir.CreateSExt(Result, Result->getType()->getWithNewBitWidth(32)));
}

void
Converter::operator()(const InstFloatMAD &mad) {
  mask_t Mask = GetMask(mad.dst);
  auto A = LoadOperand(mad.src0, Mask);
  auto B = LoadOperand(mad.src1, Mask);
  auto C = LoadOperand(mad.src2, Mask);

  // precise mad keeps rounded intermediates for consistent results across shaders (HLSL mad function)
  auto Result = mad._.precise_mask ? ir.CreateFAdd(ir.CreateFMul(A, B), C) : air.CreateFMA(A, B, C);
  StoreOperand(mad.dst, Result, mad._.saturate);
}

void
Converter::operator()(const InstSinCos &sincos) {
  using namespace llvm::air;

  auto FM = UseFastMath(sincos._.precise_mask);
  mask_t MaskCos = GetMask(sincos.dst_cos);
  mask_t MaskSin = GetMask(sincos.dst_sin);
  mask_t MaskCombined = MaskCos | MaskSin;

  auto Src = LoadOperand(sincos.src, MaskCombined);

  auto SrcCos = ExtractFromCombinedMask(Src, MaskCombined, MaskCos);
  auto SrcSin = ExtractFromCombinedMask(Src, MaskCombined, MaskSin);

  if (!IsNull(sincos.dst_cos))
    StoreOperand(sincos.dst_cos, SinCos(AIRBuilder::cos, SrcCos), sincos._.saturate);
  if (!IsNull(sincos.dst_sin))
    StoreOperand(sincos.dst_sin, SinCos(AIRBuilder::sin, SrcSin), sincos._.saturate);
}

void
Converter::operator()(const InstIntegerCompare &cmp) {
  mask_t Mask = GetMask(cmp.dst);
  auto LHS = LoadOperand(cmp.src0, Mask);
  auto RHS = LoadOperand(cmp.src1, Mask);

  llvm::CmpInst::Predicate Pred = llvm::CmpInst::ICMP_EQ;

  switch (cmp.cmp) {
  case IntegerComparison::Equal:
    Pred = llvm::CmpInst::ICMP_EQ;
    break;
  case IntegerComparison::NotEqual:
    Pred = llvm::CmpInst::ICMP_NE;
    break;
  case IntegerComparison::SignedLessThan:
    Pred = llvm::CmpInst::ICMP_SLT;
    break;
  case IntegerComparison::SignedGreaterEqual:
    Pred = llvm::CmpInst::ICMP_SGE;
    break;
  case IntegerComparison::UnsignedLessThan:
    Pred = llvm::CmpInst::ICMP_ULT;
    break;
  case IntegerComparison::UnsignedGreaterEqual:
    Pred = llvm::CmpInst::ICMP_UGE;
    break;
  }

  auto Result = ir.CreateICmp(Pred, LHS, RHS);

  StoreOperand(cmp.dst, ir.CreateSExt(Result, Result->getType()->getWithNewBitWidth(32)));
}

void
Converter::operator()(const InstIntegerMAD &mad) {
  mask_t Mask = GetMask(mad.dst);
  auto A = LoadOperand(mad.src0, Mask);
  auto B = LoadOperand(mad.src1, Mask);
  auto C = LoadOperand(mad.src2, Mask);

  auto Result = ir.CreateAdd(ir.CreateMul(A, B), C);

  StoreOperand(mad.dst, Result);
}

void
Converter::operator()(const InstIntegerBinaryOpWithTwoDst &bin) {
  using namespace llvm;
  using namespace llvm::air;

  mask_t MaskHi = GetMask(bin.dst_hi);
  mask_t MaskLo = GetMask(bin.dst_low);
  mask_t MaskCombined = MaskHi | MaskLo;

  auto Src0 = LoadOperand(bin.src0, MaskCombined);
  auto Src1 = LoadOperand(bin.src1, MaskCombined);

  auto Src0Hi = ExtractFromCombinedMask(Src0, MaskCombined, MaskHi);
  auto Src0Lo = ExtractFromCombinedMask(Src0, MaskCombined, MaskLo);
  auto Src1Hi = ExtractFromCombinedMask(Src1, MaskCombined, MaskHi);
  auto Src1Lo = ExtractFromCombinedMask(Src1, MaskCombined, MaskLo);

  switch (bin.op) {
  case IntegerBinaryOpWithTwoDst::IMul:
  case IntegerBinaryOpWithTwoDst::UMul: {
    bool Signed = bin.op == IntegerBinaryOpWithTwoDst::IMul;
    if (!IsNull(bin.dst_hi))
      StoreOperand(bin.dst_hi, air.CreateIntBinOp(AIRBuilder::mul_hi, Src0Hi, Src1Hi, Signed));
    if (!IsNull(bin.dst_low))
      StoreOperand(bin.dst_low, ir.CreateMul(Src0Lo, Src1Lo));
    break;
  }
  case IntegerBinaryOpWithTwoDst::UDiv: {
    // "dividing by 0 produces 0xffffffff for both the quotient and remainder" (D3D11.3 22.13.43, udiv). LLVM's division
    // by zero is undefined, and a select after it does not make it defined: the passes may assume the divisor is not
    // zero and drop the select, which they did where a firstbithigh read the remainder (tests/fuzz.py). so a zero
    // divisor divides as one, as DXIL's division does here, and the select gives the all-ones
    auto Divide = [&](llvm::Value *Dividend, llvm::Value *Divisor, bool Remainder) {
      auto Zero = ir.CreateIsNull(Divisor);
      auto Safe = ir.CreateSelect(Zero, ConstantInt::get(Divisor->getType(), 1), Divisor);
      return ir.CreateSelect(
          Zero, ConstantInt::getAllOnesValue(Divisor->getType()),
          Remainder ? ir.CreateURem(Dividend, Safe) : ir.CreateUDiv(Dividend, Safe)
      );
    };
    if (!IsNull(bin.dst_hi))
      StoreOperand(bin.dst_hi, Divide(Src0Hi, Src1Hi, false));
    if (!IsNull(bin.dst_low))
      StoreOperand(bin.dst_low, Divide(Src0Lo, Src1Lo, true));
    break;
  }
  case IntegerBinaryOpWithTwoDst::UAddCarry: {
    if (!IsNull(bin.dst_hi))
      StoreOperand(bin.dst_hi, ir.CreateAdd(Src0Hi, Src1Hi));
    if (!IsNull(bin.dst_low)) {
      auto ResultTuple = ir.CreateBinaryIntrinsic(Intrinsic::uadd_with_overflow, Src0Lo, Src1Lo);
      StoreOperand(
          bin.dst_low, ir.CreateZExt(
                           ir.CreateExtractValue(ResultTuple, 1),
                           ResultTuple->getType()->getStructElementType(1)->getWithNewBitWidth(32)
                       )
      );
    }
    break;
  }
  case IntegerBinaryOpWithTwoDst::USubBorrow:
    if (!IsNull(bin.dst_hi))
      StoreOperand(bin.dst_hi, ir.CreateSub(Src0Hi, Src1Hi));
    if (!IsNull(bin.dst_low)) {
      auto ResultTuple = ir.CreateBinaryIntrinsic(Intrinsic::usub_with_overflow, Src0Lo, Src1Lo);
      StoreOperand(
          bin.dst_low, ir.CreateZExt(
                           ir.CreateExtractValue(ResultTuple, 1),
                           ResultTuple->getType()->getStructElementType(1)->getWithNewBitWidth(32)
                       )
      );
    }
    break;
  }
}

void
Converter::operator()(const InstExtractBits &extract) {
  mask_t Mask = GetMask(extract.dst);
  StoreOperand(
      extract.dst, ExtractBits(
                       LoadOperand(extract.src0, Mask), LoadOperand(extract.src1, Mask),
                       LoadOperand(extract.src2, Mask), extract.is_signed
                   )
  );
}

llvm::Value *
Converter::ExtractBits(llvm::Value *Src0, llvm::Value *Src1, llvm::Value *Src2, bool Signed) {
  auto Width = ir.CreateAnd(Src0, 0x1F);
  auto Offset = ir.CreateAnd(Src1, 0X1F);
  auto WidthAddOffset = ir.CreateAdd(Width, Offset);
  auto Constant_32 = llvm::ConstantInt::get(Width->getType(), 32);
  auto ClampedSrc2 = ir.CreateShl(Src2, ir.CreateSub(Constant_32, WidthAddOffset));

  llvm::Value *NeedClamp, *NoClamp, *Clamped;

  if (Signed) {
    NeedClamp = ir.CreateICmpSLT(WidthAddOffset, Constant_32);
    NoClamp = ir.CreateAShr(Src2, Offset);
    Clamped = ir.CreateAShr(ClampedSrc2, ir.CreateSub(Constant_32, Width));
  } else {
    NeedClamp = ir.CreateICmpULT(WidthAddOffset, Constant_32);
    NoClamp = ir.CreateLShr(Src2, Offset);
    Clamped = ir.CreateLShr(ClampedSrc2, ir.CreateSub(Constant_32, Width));
  }
  return ir.CreateSelect(
      ir.CreateIsNull(Width), llvm::ConstantInt::get(Width->getType(), 0), ir.CreateSelect(NeedClamp, Clamped, NoClamp)
  );
}
void
Converter::operator()(const InstBitFiledInsert &bfi) {
  mask_t Mask = GetMask(bfi.dst);
  StoreOperand(
      bfi.dst, InsertBits(
                   LoadOperand(bfi.src0, Mask), LoadOperand(bfi.src1, Mask), LoadOperand(bfi.src2, Mask),
                   LoadOperand(bfi.src3, Mask)
               )
  );
}

llvm::Value *
Converter::InsertBits(llvm::Value *Src0, llvm::Value *Src1, llvm::Value *Src2, llvm::Value *Src3) {
  auto Width = ir.CreateAnd(Src0, 0x1F);
  auto Offset = ir.CreateAnd(Src1, 0X1F);
  auto Constant_1 = llvm::ConstantInt::get(Width->getType(), 1);
  auto Bitmask = ir.CreateShl(ir.CreateSub(ir.CreateShl(Constant_1, Width), Constant_1), Offset);

  return ir.CreateOr(ir.CreateAnd(ir.CreateShl(Src2, Offset), Bitmask), ir.CreateAnd(Src3, ir.CreateNot(Bitmask)));
}

void
Converter::StoreFeedback(const std::optional<DstOperand> &Feedback, llvm::Value *Residency) {
  // Metal's residency sets bit 0 where a texel read was not mapped; D3D's feedback is nonzero where all were, as it is
  // for reads that report no residency
  if (Feedback)
    StoreOperand(
        *Feedback, Residency ? ir.CreateZExt(ir.CreateICmpEQ(ir.CreateAnd(Residency, 1), llvm::ConstantInt::get(Residency->getType(), 0)), ir.getInt32Ty())
                             : ir.getInt32(~0u)
    );
}

llvm::Value *
Converter::BufferResidency(llvm::Value *Pointer) {
  auto Table = ctx.binding.GetSparseBufferMappings(air);
  if (!Table)
    return ir.getInt32(0);
  auto Module = air.getModule();
  auto Function = Module->getFunction("mullion.buffer_residency");
  if (!Function) {
    Function = llvm::Function::Create(
        llvm::FunctionType::get(ir.getInt32Ty(), {Table->getType(), ir.getInt64Ty()}, false),
        llvm::GlobalValue::InternalLinkage, "mullion.buffer_residency", Module
    );
    Function->addFnAttr(llvm::Attribute::AlwaysInline);
    auto Entry = llvm::BasicBlock::Create(ctx.llvm, "entry", Function);
    auto Start = llvm::BasicBlock::Create(ctx.llvm, "start", Function);
    auto Loop = llvm::BasicBlock::Create(ctx.llvm, "loop", Function);
    auto Test = llvm::BasicBlock::Create(ctx.llvm, "test", Function);
    auto Hit = llvm::BasicBlock::Create(ctx.llvm, "hit", Function);
    auto Next = llvm::BasicBlock::Create(ctx.llvm, "next", Function);
    auto Mapped = llvm::BasicBlock::Create(ctx.llvm, "mapped", Function);
    llvm::IRBuilder<> B(Entry);
    auto Table = Function->getArg(0), Address = Function->getArg(1);
    B.CreateCondBr(B.CreateIsNull(Table), Mapped, Start);
    B.SetInsertPoint(Start);
    auto Count = B.CreateLoad(B.getInt64Ty(), Table);
    auto First = B.CreateGEP(B.getInt64Ty(), Table, B.getInt64(1));
    B.CreateBr(Loop);
    B.SetInsertPoint(Loop);
    auto Remaining = B.CreatePHI(B.getInt64Ty(), 2);
    auto Current = B.CreatePHI(Table->getType(), 2);
    Remaining->addIncoming(Count, Start);
    Current->addIncoming(First, Start);
    B.CreateCondBr(B.CreateICmpEQ(Remaining, B.getInt64(0)), Mapped, Test);
    B.SetInsertPoint(Test);
    auto Field = [&](size_t Offset) {
      return B.CreateLoad(B.getInt64Ty(), B.CreateGEP(B.getInt64Ty(), Current, B.getInt64(Offset / sizeof(uint64_t))));
    };
    auto Base = Field(offsetof(SM50_SPARSE_BUFFER_MAPPING, address));
    auto Tiles = Field(offsetof(SM50_SPARSE_BUFFER_MAPPING, tile_count));
    auto TileBytes = Field(offsetof(SM50_SPARSE_BUFFER_MAPPING, tile_bytes));
    auto Offset = B.CreateSub(Address, Base);
    auto Bits = B.CreateGEP(B.getInt64Ty(), Current, B.getInt64(sizeof(SM50_SPARSE_BUFFER_MAPPING) / sizeof(uint64_t)));
    B.CreateCondBr(B.CreateICmpULT(Offset, B.CreateMul(Tiles, TileBytes)), Hit, Next);
    B.SetInsertPoint(Hit);
    auto Tile = B.CreateGEP(B.getInt64Ty(), Bits, B.CreateUDiv(Offset, TileBytes));
    B.CreateRet(B.CreateZExt(B.CreateICmpEQ(B.CreateLoad(B.getInt64Ty(), Tile), B.getInt64(0)), B.getInt32Ty()));
    B.SetInsertPoint(Next);
    Remaining->addIncoming(B.CreateSub(Remaining, B.getInt64(1)), Next);
    Current->addIncoming(B.CreateGEP(B.getInt64Ty(), Bits, Tiles), Next);
    B.CreateBr(Loop);
    B.SetInsertPoint(Mapped);
    B.CreateRet(B.getInt32(0));
  }
  return ir.CreateCall(Function, {Table, ir.CreatePtrToInt(Pointer, ir.getInt64Ty())});
}

void
Converter::operator()(const InstLoad &load) {
  auto Tex = LoadTexture(load.src_resource);
  if (!Tex)
    return;
  auto Coord = LoadOperand(load.src_address, kMaskAll);
  auto SampleIndex = load.src_sample_index ? LoadOperand(load.src_sample_index.value(), kMaskComponentX) : nullptr;
  auto LOD = ir.CreateExtractElement(Coord, 3);
  auto [Address, ArrayIndex] = TexelAddress(*Tex, Coord, load.offsets, SampleIndex ? nullptr : LOD);

  mask_t Used = 0;
  for (uint8_t i = 0; i < 4; i++)
    if (GetMask(load.dst) & (1 << i))
      Used |= 1 << Tex->Swizzle[i];
  auto [Value, Residency] = ReadTexel(*Tex, Address, ArrayIndex, SampleIndex, LOD, Used);

  StoreOperand(load.dst, MaskSwizzle(Value, GetMask(load.dst), Tex->Swizzle));
  StoreFeedback(load.feedback, Residency);
}

// Metal takes a writable sparse texture's residency coordinates in tiles of a 16 KB page
llvm::Value *
Converter::WritableResidency(
    const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *ArrayIndex, llvm::Value *Level,
    llvm::Value *Residency
) {
  auto Place = ir.CreateLoad(ir.getInt64Ty(), ir.CreateConstGEP1_32(ir.getInt64Ty(), Tex.Range, 1));
  auto Bits = [&](unsigned Shift, unsigned Mask) {
    return ir.CreateAnd(ir.CreateTrunc(ir.CreateLShr(Place, Shift), ir.getInt32Ty()), ir.getInt32(Mask));
  };
  auto Width = Bits(SM50_TEXTURE_VIEW_METADATA_RESIDENCY_WIDTH, 7);
  auto From = ir.GetInsertBlock();
  auto Done = ir.GetInsertPoint() == From->end() ? llvm::BasicBlock::Create(ctx.llvm, "", From->getParent())
                                                 : llvm::SplitBlock(From, &*ir.GetInsertPoint());
  if (auto Branch = From->getTerminator())
    Branch->eraseFromParent();
  auto Tiles = llvm::BasicBlock::Create(ctx.llvm, "residency_tiles", From->getParent(), Done);
  ir.SetInsertPoint(From);
  auto Writable = ir.CreateICmpNE(ir.CreateAnd(Place, SM50_TEXTURE_VIEW_METADATA_SPARSE_WRITE), ir.getInt64(0));
  ir.CreateCondBr(ir.CreateAnd(Writable, ir.CreateICmpNE(Width, ir.getInt32(0))), Tiles, Done);
  ir.SetInsertPoint(Tiles);
  auto Scaled = Address;
  auto Count = llvm::cast<llvm::FixedVectorType>(Address->getType())->getNumElements();
  Scaled = ir.CreateInsertElement(Scaled, ir.CreateLShr(ir.CreateExtractElement(Scaled, uint64_t(0)), Width), uint64_t(0));
  Scaled = ir.CreateInsertElement(
      Scaled, ir.CreateLShr(ir.CreateExtractElement(Scaled, 1), Bits(SM50_TEXTURE_VIEW_METADATA_RESIDENCY_HEIGHT, 7)), 1
  );
  if (Count > 2) {
    auto Depth = ir.CreateOr(
        Bits(SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH0, 1),
        ir.CreateOr(
            ir.CreateShl(Bits(SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH1, 1), 1),
            ir.CreateShl(Bits(SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH2, 1), 2)
        )
    );
    Scaled = ir.CreateInsertElement(Scaled, ir.CreateLShr(ir.CreateExtractElement(Scaled, 2), Depth), 2);
  }
  auto InTiles = air.CreateRead(Tex.Texture, Tex.Handle, Scaled, ArrayIndex, nullptr, Level, Tex.GlobalCoherent).second;
  ir.CreateBr(Done);
  auto Last = ir.GetInsertBlock();
  ir.SetInsertPoint(Done, Done->begin());
  auto Merged = ir.CreatePHI(Residency->getType(), 2);
  Merged->addIncoming(Residency, From);
  Merged->addIncoming(InTiles, Last);
  ir.SetInsertPoint(Done, std::next(Done->begin()));
  return Merged;
}

llvm::Value *
Converter::ReadSparseTexelBuffer(const TextureResourceHandle &Tex, llvm::Value *Address) {
  auto TexelTy = air.getTexelType(Tex.Texture);
  bool IsFloat = Tex.Texture.sample_type == llvm::air::Texture::sample_float;
  auto Module = air.getModule();
  const char *FnName = IsFloat ? "mullion.sparse_texel_read.f32" : "mullion.sparse_texel_read.i32";
  auto Function = Module->getFunction(FnName);
  if (!Function) {
    auto I64 = ir.getInt64Ty();
    auto I32 = ir.getInt32Ty();
    auto I16 = ir.getInt16Ty();
    auto I8 = ir.getInt8Ty();
    auto F32 = ir.getFloatTy();
    auto F16 = ir.getHalfTy();
    Function = llvm::Function::Create(
        llvm::FunctionType::get(TexelTy, {I64, I32, I32}, false),
        llvm::GlobalValue::InternalLinkage, FnName, Module
    );
    auto Entry = llvm::BasicBlock::Create(ctx.llvm, "entry", Function);
    auto Dispatch = llvm::BasicBlock::Create(ctx.llvm, "dispatch", Function);
    auto DefaultBB = llvm::BasicBlock::Create(ctx.llvm, "default", Function);
    llvm::IRBuilder<> B(Entry);
    auto BaseAddr = Function->getArg(0);
    auto Fmt = Function->getArg(1);
    auto Idx = Function->getArg(2);
    auto ZeroVec = llvm::ConstantAggregateZero::get(TexelTy);
    auto OOB = B.CreateOr(B.CreateICmpEQ(Idx, B.getInt32(~0u)), B.CreateICmpEQ(BaseAddr, B.getInt64(0)));
    B.CreateCondBr(OOB, DefaultBB, Dispatch);

    B.SetInsertPoint(DefaultBB);
    B.CreateRet(ZeroVec);

    B.SetInsertPoint(Dispatch);
    auto Idx64 = B.CreateZExt(Idx, I64);
    auto Sw = B.CreateSwitch(Fmt, DefaultBB, 24);

    auto PtrAt = [&](llvm::IRBuilder<> &C, llvm::Type *ElemTy, uint64_t StrideBytes, uint64_t ElemOff = 0) {
      auto ByteOff = C.CreateAdd(C.CreateMul(Idx64, C.getInt64(StrideBytes)), C.getInt64(ElemOff));
      auto Addr = C.CreateAdd(BaseAddr, ByteOff);
      return C.CreateIntToPtr(Addr, llvm::PointerType::get(ElemTy, 1));
    };
    auto MakeVec = [&](llvm::IRBuilder<> &C, llvm::Value *r, llvm::Value *g, llvm::Value *b, llvm::Value *a) {
      llvm::Value *v = llvm::UndefValue::get(TexelTy);
      v = C.CreateInsertElement(v, r, uint64_t(0));
      v = C.CreateInsertElement(v, g, uint64_t(1));
      v = C.CreateInsertElement(v, b, uint64_t(2));
      v = C.CreateInsertElement(v, a, uint64_t(3));
      return v;
    };

    if (!IsFloat) {
      auto Z = B.getInt32(0), One = B.getInt32(1);
      auto AddIntCase = [&](uint32_t Code, llvm::Type *ElemTy, unsigned Comps, bool Signed) {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(Code), BB);
        llvm::IRBuilder<> C(BB);
        unsigned Bytes = ElemTy->getPrimitiveSizeInBits() / 8;
        llvm::Value *Vals[4] = {Z, Z, Z, One};
        for (unsigned i = 0; i < Comps; i++) {
          llvm::Value *v = C.CreateAlignedLoad(ElemTy, PtrAt(C, ElemTy, Bytes * Comps, Bytes * i), llvm::Align(Bytes));
          if (Bytes < 4)
            v = Signed ? C.CreateSExt(v, I32) : C.CreateZExt(v, I32);
          Vals[i] = v;
        }
        C.CreateRet(MakeVec(C, Vals[0], Vals[1], Vals[2], Vals[3]));
      };
      AddIntCase(13, I8, 1, false);   // R8Uint
      AddIntCase(14, I8, 1, true);    // R8Sint
      AddIntCase(23, I16, 1, false);  // R16Uint
      AddIntCase(24, I16, 1, true);   // R16Sint
      AddIntCase(33, I8, 2, false);   // RG8Uint
      AddIntCase(34, I8, 2, true);    // RG8Sint
      AddIntCase(53, I32, 1, false);  // R32Uint
      AddIntCase(54, I32, 1, true);   // R32Sint
      AddIntCase(63, I16, 2, false);  // RG16Uint
      AddIntCase(64, I16, 2, true);   // RG16Sint
      AddIntCase(73, I8, 4, false);   // RGBA8Uint
      AddIntCase(74, I8, 4, true);    // RGBA8Sint
      AddIntCase(103, I32, 2, false); // RG32Uint
      AddIntCase(104, I32, 2, true);  // RG32Sint
      AddIntCase(113, I16, 4, false); // RGBA16Uint
      AddIntCase(114, I16, 4, true);  // RGBA16Sint
      AddIntCase(123, I32, 4, false); // RGBA32Uint
      AddIntCase(124, I32, 4, true);  // RGBA32Sint
      // RGB10A2Uint (91)
      {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(91), BB);
        llvm::IRBuilder<> C(BB);
        auto w = C.CreateAlignedLoad(I32, PtrAt(C, I32, 4), llvm::Align(4));
        auto r = C.CreateAnd(w, C.getInt32(0x3ff));
        auto g = C.CreateAnd(C.CreateLShr(w, 10), C.getInt32(0x3ff));
        auto b = C.CreateAnd(C.CreateLShr(w, 20), C.getInt32(0x3ff));
        auto a = C.CreateLShr(w, 30);
        C.CreateRet(MakeVec(C, r, g, b, a));
      }
    } else {
      auto Zf = llvm::ConstantFP::get(F32, 0.0), Onef = llvm::ConstantFP::get(F32, 1.0);
      auto NegOnef = llvm::ConstantFP::get(F32, -1.0);
      auto UnpackUnorm = [&](llvm::IRBuilder<> &C, llvm::Value *v, double Scale) {
        return C.CreateFMul(C.CreateUIToFP(v, F32), llvm::ConstantFP::get(F32, Scale));
      };
      auto UnpackSnorm = [&](llvm::IRBuilder<> &C, llvm::Value *v, double Scale) {
        auto f = C.CreateFMul(C.CreateSIToFP(v, F32), llvm::ConstantFP::get(F32, Scale));
        return C.CreateSelect(C.CreateFCmpOLT(f, NegOnef), NegOnef, f);
      };
      auto AddNormCase = [&](uint32_t Code, llvm::Type *ElemTy, unsigned Comps, bool Signed, bool BGRA = false) {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(Code), BB);
        llvm::IRBuilder<> C(BB);
        unsigned Bytes = ElemTy->getPrimitiveSizeInBits() / 8;
        double Scale = Bytes == 1 ? (Signed ? 1.0 / 127.0 : 1.0 / 255.0) : (Signed ? 1.0 / 32767.0 : 1.0 / 65535.0);
        llvm::Value *Vals[4] = {Zf, Zf, Zf, Onef};
        for (unsigned i = 0; i < Comps; i++) {
          auto raw = C.CreateAlignedLoad(ElemTy, PtrAt(C, ElemTy, Bytes * Comps, Bytes * i), llvm::Align(Bytes));
          Vals[i] = Signed ? UnpackSnorm(C, raw, Scale) : UnpackUnorm(C, raw, Scale);
        }
        if (BGRA)
          std::swap(Vals[0], Vals[2]);
        C.CreateRet(MakeVec(C, Vals[0], Vals[1], Vals[2], Vals[3]));
      };
      auto AddFloatCase = [&](uint32_t Code, llvm::Type *ElemTy, unsigned Comps) {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(Code), BB);
        llvm::IRBuilder<> C(BB);
        unsigned Bytes = ElemTy->getPrimitiveSizeInBits() / 8;
        llvm::Value *Vals[4] = {Zf, Zf, Zf, Onef};
        for (unsigned i = 0; i < Comps; i++) {
          llvm::Value *v = C.CreateAlignedLoad(ElemTy, PtrAt(C, ElemTy, Bytes * Comps, Bytes * i), llvm::Align(Bytes));
          if (ElemTy == F16)
            v = C.CreateFPExt(v, F32);
          Vals[i] = v;
        }
        C.CreateRet(MakeVec(C, Vals[0], Vals[1], Vals[2], Vals[3]));
      };
      AddNormCase(10, I8, 1, false);  // R8Unorm
      AddNormCase(12, I8, 1, true);   // R8Snorm
      AddNormCase(20, I16, 1, false); // R16Unorm
      AddNormCase(22, I16, 1, true);  // R16Snorm
      AddFloatCase(25, F16, 1);       // R16Float
      AddNormCase(30, I8, 2, false);  // RG8Unorm
      AddNormCase(32, I8, 2, true);   // RG8Snorm
      AddFloatCase(55, F32, 1);       // R32Float
      AddNormCase(60, I16, 2, false); // RG16Unorm
      AddNormCase(62, I16, 2, true);  // RG16Snorm
      AddFloatCase(65, F16, 2);       // RG16Float
      AddNormCase(70, I8, 4, false);  // RGBA8Unorm
      AddNormCase(72, I8, 4, true);   // RGBA8Snorm
      AddNormCase(80, I8, 4, false, true); // BGRA8Unorm
      AddFloatCase(105, F32, 2);      // RG32Float
      AddNormCase(110, I16, 4, false); // RGBA16Unorm
      AddNormCase(112, I16, 4, true);  // RGBA16Snorm
      AddFloatCase(115, F16, 4);       // RGBA16Float
      AddFloatCase(125, F32, 4);       // RGBA32Float
      // RGB10A2Unorm (90)
      {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(90), BB);
        llvm::IRBuilder<> C(BB);
        auto w = C.CreateAlignedLoad(I32, PtrAt(C, I32, 4), llvm::Align(4));
        auto r = UnpackUnorm(C, C.CreateAnd(w, C.getInt32(0x3ff)), 1.0 / 1023.0);
        auto g = UnpackUnorm(C, C.CreateAnd(C.CreateLShr(w, 10), C.getInt32(0x3ff)), 1.0 / 1023.0);
        auto b = UnpackUnorm(C, C.CreateAnd(C.CreateLShr(w, 20), C.getInt32(0x3ff)), 1.0 / 1023.0);
        auto a = UnpackUnorm(C, C.CreateLShr(w, 30), 1.0 / 3.0);
        C.CreateRet(MakeVec(C, r, g, b, a));
      }
    }
  }
  auto BaseAddr = ir.CreateLoad(ir.getInt64Ty(), ir.CreateConstGEP1_32(ir.getInt64Ty(), Tex.Range, 1));
  auto Fmt = ir.CreateAnd(ir.CreateTrunc(Tex.Metadata, ir.getInt32Ty()), ir.getInt32(0x7fffffff));
  return ir.CreateCall(Function, {BaseAddr, Fmt, Address});
}

void
Converter::WriteSparseTexelBuffer(const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *Value) {
  if (air.DiscardWrites)
    return;
  auto TexelTy = Value->getType();
  bool IsFloat = Tex.Texture.sample_type == llvm::air::Texture::sample_float;
  auto Module = air.getModule();
  const char *FnName = IsFloat ? "mullion.sparse_texel_write.f32" : "mullion.sparse_texel_write.i32";
  auto Function = Module->getFunction(FnName);
  if (!Function) {
    auto I64 = ir.getInt64Ty();
    auto I32 = ir.getInt32Ty();
    auto I16 = ir.getInt16Ty();
    auto I8 = ir.getInt8Ty();
    auto F32 = ir.getFloatTy();
    auto F16 = ir.getHalfTy();
    Function = llvm::Function::Create(
        llvm::FunctionType::get(ir.getVoidTy(), {I64, I32, I32, TexelTy}, false),
        llvm::GlobalValue::InternalLinkage, FnName, Module
    );
    auto Entry = llvm::BasicBlock::Create(ctx.llvm, "entry", Function);
    auto Dispatch = llvm::BasicBlock::Create(ctx.llvm, "dispatch", Function);
    auto DoneBB = llvm::BasicBlock::Create(ctx.llvm, "done", Function);
    llvm::IRBuilder<> B(Entry);
    auto BaseAddr = Function->getArg(0);
    auto Fmt = Function->getArg(1);
    auto Idx = Function->getArg(2);
    auto Val = Function->getArg(3);
    auto OOB = B.CreateOr(B.CreateICmpEQ(Idx, B.getInt32(~0u)), B.CreateICmpEQ(BaseAddr, B.getInt64(0)));
    B.CreateCondBr(OOB, DoneBB, Dispatch);

    B.SetInsertPoint(DoneBB);
    B.CreateRetVoid();

    B.SetInsertPoint(Dispatch);
    auto Idx64 = B.CreateZExt(Idx, I64);
    auto Sw = B.CreateSwitch(Fmt, DoneBB, 24);

    auto PtrAt = [&](llvm::IRBuilder<> &C, llvm::Type *ElemTy, uint64_t StrideBytes, uint64_t ElemOff = 0) {
      auto ByteOff = C.CreateAdd(C.CreateMul(Idx64, C.getInt64(StrideBytes)), C.getInt64(ElemOff));
      auto Addr = C.CreateAdd(BaseAddr, ByteOff);
      return C.CreateIntToPtr(Addr, llvm::PointerType::get(ElemTy, 1));
    };

    if (!IsFloat) {
      auto AddIntCase = [&](uint32_t Code, llvm::Type *ElemTy, unsigned Comps) {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(Code), BB);
        llvm::IRBuilder<> C(BB);
        unsigned Bytes = ElemTy->getPrimitiveSizeInBits() / 8;
        for (unsigned i = 0; i < Comps; i++) {
          llvm::Value *v = C.CreateExtractElement(Val, uint64_t(i));
          if (Bytes < 4)
            v = C.CreateTrunc(v, ElemTy);
          C.CreateAlignedStore(v, PtrAt(C, ElemTy, Bytes * Comps, Bytes * i), llvm::Align(Bytes));
        }
        C.CreateRetVoid();
      };
      AddIntCase(13, I8, 1);  AddIntCase(14, I8, 1);
      AddIntCase(23, I16, 1); AddIntCase(24, I16, 1);
      AddIntCase(33, I8, 2);  AddIntCase(34, I8, 2);
      AddIntCase(53, I32, 1); AddIntCase(54, I32, 1);
      AddIntCase(63, I16, 2); AddIntCase(64, I16, 2);
      AddIntCase(73, I8, 4);  AddIntCase(74, I8, 4);
      AddIntCase(103, I32, 2); AddIntCase(104, I32, 2);
      AddIntCase(113, I16, 4); AddIntCase(114, I16, 4);
      AddIntCase(123, I32, 4); AddIntCase(124, I32, 4);
      {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(91), BB);
        llvm::IRBuilder<> C(BB);
        auto r = C.CreateAnd(C.CreateExtractElement(Val, uint64_t(0)), C.getInt32(0x3ff));
        auto g = C.CreateShl(C.CreateAnd(C.CreateExtractElement(Val, uint64_t(1)), C.getInt32(0x3ff)), 10);
        auto b = C.CreateShl(C.CreateAnd(C.CreateExtractElement(Val, uint64_t(2)), C.getInt32(0x3ff)), 20);
        auto a = C.CreateShl(C.CreateAnd(C.CreateExtractElement(Val, uint64_t(3)), C.getInt32(0x3)), 30);
        C.CreateAlignedStore(C.CreateOr(C.CreateOr(r, g), C.CreateOr(b, a)), PtrAt(C, I32, 4), llvm::Align(4));
        C.CreateRetVoid();
      }
    } else {
      auto Zf = llvm::ConstantFP::get(F32, 0.0), Onef = llvm::ConstantFP::get(F32, 1.0);
      auto NegOnef = llvm::ConstantFP::get(F32, -1.0), Halff = llvm::ConstantFP::get(F32, 0.5);
      auto Clamp = [&](llvm::IRBuilder<> &C, llvm::Value *x, llvm::Value *lo, llvm::Value *hi) {
        x = C.CreateSelect(C.CreateFCmpOLT(x, lo), lo, x);
        return C.CreateSelect(C.CreateFCmpOGT(x, hi), hi, x);
      };
      auto PackUnorm = [&](llvm::IRBuilder<> &C, llvm::Value *x, llvm::Type *DstTy, double MaxVal) {
        auto c = Clamp(C, x, Zf, Onef);
        return C.CreateFPToUI(C.CreateFAdd(C.CreateFMul(c, llvm::ConstantFP::get(F32, MaxVal)), Halff), DstTy);
      };
      auto PackSnorm = [&](llvm::IRBuilder<> &C, llvm::Value *x, llvm::Type *DstTy, double MaxVal) {
        auto c = Clamp(C, x, NegOnef, Onef);
        return C.CreateFPToSI(C.CreateFMul(c, llvm::ConstantFP::get(F32, MaxVal)), DstTy);
      };
      auto AddNormCase = [&](uint32_t Code, llvm::Type *ElemTy, unsigned Comps, bool Signed, bool BGRA = false) {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(Code), BB);
        llvm::IRBuilder<> C(BB);
        unsigned Bytes = ElemTy->getPrimitiveSizeInBits() / 8;
        double MaxVal = Bytes == 1 ? (Signed ? 127.0 : 255.0) : (Signed ? 32767.0 : 65535.0);
        for (unsigned i = 0; i < Comps; i++) {
          unsigned srcIdx = (BGRA && (i == 0 || i == 2)) ? (2 - i) : i;
          auto f = C.CreateExtractElement(Val, uint64_t(srcIdx));
          auto p = Signed ? PackSnorm(C, f, ElemTy, MaxVal) : PackUnorm(C, f, ElemTy, MaxVal);
          C.CreateAlignedStore(p, PtrAt(C, ElemTy, Bytes * Comps, Bytes * i), llvm::Align(Bytes));
        }
        C.CreateRetVoid();
      };
      auto AddFloatCase = [&](uint32_t Code, llvm::Type *ElemTy, unsigned Comps) {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(Code), BB);
        llvm::IRBuilder<> C(BB);
        unsigned Bytes = ElemTy->getPrimitiveSizeInBits() / 8;
        for (unsigned i = 0; i < Comps; i++) {
          llvm::Value *v = C.CreateExtractElement(Val, uint64_t(i));
          if (ElemTy == F16)
            v = C.CreateFPTrunc(v, F16);
          C.CreateAlignedStore(v, PtrAt(C, ElemTy, Bytes * Comps, Bytes * i), llvm::Align(Bytes));
        }
        C.CreateRetVoid();
      };
      AddNormCase(10, I8, 1, false);  AddNormCase(12, I8, 1, true);
      AddNormCase(20, I16, 1, false); AddNormCase(22, I16, 1, true);
      AddFloatCase(25, F16, 1);
      AddNormCase(30, I8, 2, false);  AddNormCase(32, I8, 2, true);
      AddFloatCase(55, F32, 1);
      AddNormCase(60, I16, 2, false); AddNormCase(62, I16, 2, true);
      AddFloatCase(65, F16, 2);
      AddNormCase(70, I8, 4, false);  AddNormCase(72, I8, 4, true);
      AddNormCase(80, I8, 4, false, true);
      AddFloatCase(105, F32, 2);
      AddNormCase(110, I16, 4, false); AddNormCase(112, I16, 4, true);
      AddFloatCase(115, F16, 4);
      AddFloatCase(125, F32, 4);
      {
        auto BB = llvm::BasicBlock::Create(ctx.llvm, "", Function);
        Sw->addCase(B.getInt32(90), BB);
        llvm::IRBuilder<> C(BB);
        auto r = PackUnorm(C, C.CreateExtractElement(Val, uint64_t(0)), I32, 1023.0);
        auto g = C.CreateShl(PackUnorm(C, C.CreateExtractElement(Val, uint64_t(1)), I32, 1023.0), 10);
        auto b = C.CreateShl(PackUnorm(C, C.CreateExtractElement(Val, uint64_t(2)), I32, 1023.0), 20);
        auto a = C.CreateShl(PackUnorm(C, C.CreateExtractElement(Val, uint64_t(3)), I32, 3.0), 30);
        C.CreateAlignedStore(C.CreateOr(C.CreateOr(r, g), C.CreateOr(b, a)), PtrAt(C, I32, 4), llvm::Align(4));
        C.CreateRetVoid();
      }
    }
  }
  auto BaseAddr = ir.CreateLoad(ir.getInt64Ty(), ir.CreateConstGEP1_32(ir.getInt64Ty(), Tex.Range, 1));
  auto Fmt = ir.CreateAnd(ir.CreateTrunc(Tex.Metadata, ir.getInt32Ty()), ir.getInt32(0x7fffffff));
  ir.CreateCall(Function, {BaseAddr, Fmt, Address, Value});
}

void
Converter::WriteTexel(
    const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *ArrayIndex, llvm::Value *Value
) {
  if (Tex.Logical == llvm::air::Texture::texture_buffer && Tex.Range) {
    auto From = ir.GetInsertBlock();
    auto Done = ir.GetInsertPoint() == From->end() ? llvm::BasicBlock::Create(ctx.llvm, "", From->getParent())
                                                   : llvm::SplitBlock(From, &*ir.GetInsertPoint());
    if (auto Branch = From->getTerminator())
      Branch->eraseFromParent();
    auto SparseBB = llvm::BasicBlock::Create(ctx.llvm, "", From->getParent(), Done);
    auto HWBB = llvm::BasicBlock::Create(ctx.llvm, "", From->getParent(), Done);
    ir.SetInsertPoint(From);
    ir.CreateCondBr(DecodeTextureBufferSparse(Tex.Metadata), SparseBB, HWBB);

    ir.SetInsertPoint(SparseBB);
    WriteSparseTexelBuffer(Tex, Address, Value);
    ir.CreateBr(Done);

    ir.SetInsertPoint(HWBB);
    air.CreateWrite(Tex.Texture, Tex.Handle, Address, ArrayIndex, nullptr, ir.getInt32(0), Value, Tex.GlobalCoherent);
    ir.CreateBr(Done);

    ir.SetInsertPoint(Done, Done->begin());
    return;
  }
  air.CreateWrite(Tex.Texture, Tex.Handle, Address, ArrayIndex, nullptr, ir.getInt32(0), Value, Tex.GlobalCoherent);
}

std::pair<llvm::Value *, llvm::Value *>
Converter::ReadTexel(
    const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *ArrayIndex, llvm::Value *SampleIndex,
    llvm::Value *Level, mask_t Used
) {
  if (Tex.Logical == llvm::air::Texture::texture_buffer && Tex.Range) {
    auto From = ir.GetInsertBlock();
    auto Done = ir.GetInsertPoint() == From->end() ? llvm::BasicBlock::Create(ctx.llvm, "", From->getParent())
                                                   : llvm::SplitBlock(From, &*ir.GetInsertPoint());
    if (auto Branch = From->getTerminator())
      Branch->eraseFromParent();
    auto SparseBB = llvm::BasicBlock::Create(ctx.llvm, "", From->getParent(), Done);
    auto HWBB = llvm::BasicBlock::Create(ctx.llvm, "", From->getParent(), Done);
    ir.SetInsertPoint(From);
    ir.CreateCondBr(DecodeTextureBufferSparse(Tex.Metadata), SparseBB, HWBB);

    ir.SetInsertPoint(SparseBB);
    auto SparseVal = ReadSparseTexelBuffer(Tex, Address);
    auto SparseEnd = ir.GetInsertBlock();
    ir.CreateBr(Done);

    ir.SetInsertPoint(HWBB);
    auto [HWVal, HWRes] =
        air.CreateRead(Tex.Texture, Tex.Handle, Address, ArrayIndex, SampleIndex, Level, Tex.GlobalCoherent);
    llvm::Value *HWOut = HWVal;
    if (!Tex.IsUAV && (Used & (kMaskComponentY | kMaskComponentZ))) {
      auto HWFrom = ir.GetInsertBlock();
      auto Three = llvm::BasicBlock::Create(ctx.llvm, "", From->getParent(), Done);
      auto HWMerge = llvm::BasicBlock::Create(ctx.llvm, "", From->getParent(), Done);
      ir.CreateCondBr(DecodeTextureBufferRGB32(Tex.Metadata), Three, HWMerge);
      ir.SetInsertPoint(Three);
      auto Past = ir.CreateICmpEQ(Address, llvm::ConstantInt::getAllOnesValue(Address->getType()));
      auto Wide = HWVal;
      for (unsigned i = 1; i < 3; i++) {
        if (!(Used & (1 << i)))
          continue;
        auto At = ir.CreateSelect(Past, Address, ir.CreateAdd(Address, air.getInt(i)));
        auto Texel = air.CreateRead(Tex.Texture, Tex.Handle, At, ArrayIndex, SampleIndex, Level, Tex.GlobalCoherent).first;
        Wide = ir.CreateInsertElement(Wide, ir.CreateExtractElement(Texel, uint64_t(0)), i);
      }
      auto ThreeEnd = ir.GetInsertBlock();
      ir.CreateBr(HWMerge);
      ir.SetInsertPoint(HWMerge);
      auto P = ir.CreatePHI(HWVal->getType(), 2);
      P->addIncoming(HWVal, HWFrom);
      P->addIncoming(Wide, ThreeEnd);
      HWOut = P;
    }
    auto HWEnd = ir.GetInsertBlock();
    ir.CreateBr(Done);

    ir.SetInsertPoint(Done, Done->begin());
    auto Merged = ir.CreatePHI(SparseVal->getType(), 2);
    Merged->addIncoming(SparseVal, SparseEnd);
    Merged->addIncoming(HWOut, HWEnd);
    llvm::Value *MergedRes = nullptr;
    if (HWRes) {
      auto ResPhi = ir.CreatePHI(HWRes->getType(), 2);
      ResPhi->addIncoming(llvm::ConstantInt::get(HWRes->getType(), 0), SparseEnd);
      ResPhi->addIncoming(HWRes, HWEnd);
      MergedRes = ResPhi;
    }
    return {Merged, MergedRes};
  }
  auto [Value, Residency] =
      air.CreateRead(Tex.Texture, Tex.Handle, Address, ArrayIndex, SampleIndex, Level, Tex.GlobalCoherent);
  if (Tex.Range && Residency && !Tex.IsUAV && !SampleIndex && Address->getType()->isVectorTy())
    Residency = WritableResidency(Tex, Address, ArrayIndex, Level, Residency);
  if (Tex.Logical != llvm::air::Texture::texture_buffer || Tex.IsUAV || !(Used & (kMaskComponentY | kMaskComponentZ)))
    return {Value, Residency};
  // an R32G32B32 element's green and blue are the next two R32 texels; its alpha is R32's 1, the default of a
  // missing A (D3D11.3 19.1.3.3). an address past the view stays past it
  auto From = ir.GetInsertBlock();
  auto Done = ir.GetInsertPoint() == From->end() ? llvm::BasicBlock::Create(ctx.llvm, "", From->getParent())
                                                 : llvm::SplitBlock(From, &*ir.GetInsertPoint());
  if (auto Branch = From->getTerminator())
    Branch->eraseFromParent();
  auto Three = llvm::BasicBlock::Create(ctx.llvm, "", From->getParent(), Done);
  ir.SetInsertPoint(From);
  ir.CreateCondBr(DecodeTextureBufferRGB32(Tex.Metadata), Three, Done);
  ir.SetInsertPoint(Three);
  auto Past = ir.CreateICmpEQ(Address, llvm::ConstantInt::getAllOnesValue(Address->getType()));
  auto Wide = Value;
  for (unsigned i = 1; i < 3; i++) {
    if (!(Used & (1 << i)))
      continue;
    auto At = ir.CreateSelect(Past, Address, ir.CreateAdd(Address, air.getInt(i)));
    auto Texel = air.CreateRead(Tex.Texture, Tex.Handle, At, ArrayIndex, SampleIndex, Level, Tex.GlobalCoherent).first;
    Wide = ir.CreateInsertElement(Wide, ir.CreateExtractElement(Texel, uint64_t(0)), i);
  }
  ir.CreateBr(Done);
  auto Read = ir.GetInsertBlock();
  ir.SetInsertPoint(Done, Done->begin());
  auto Merged = ir.CreatePHI(Value->getType(), 2);
  Merged->addIncoming(Value, From);
  Merged->addIncoming(Wide, Read);
  return {Merged, Residency};
}

void
Converter::operator()(const InstLoadUAVTyped &load) {
  using namespace llvm::air;

  auto Tex = LoadTexture(load.src_uav);
  if (!Tex)
    return;
  const int32_t NoOffset[3] = {};
  auto [Address, ArrayIndex] = TexelAddress(*Tex, LoadOperand(load.src_address, kMaskAll), NoOffset, nullptr);

  auto [Value, Residency] = ReadTexel(*Tex, Address, ArrayIndex, nullptr, air.getInt(0));

  StoreOperand(load.dst, MaskSwizzle(Value, GetMask(load.dst), Tex->Swizzle));
  StoreFeedback(load.feedback, Residency);
}

void
Converter::operator()(const InstStoreUAVTyped &store) {
  auto Tex = LoadTexture(store.dst);
  if (!Tex.has_value())
    return;
  const int32_t NoOffset[3] = {};
  auto [Address, ArrayIndex] = TexelAddress(*Tex, LoadOperand(store.src_address, kMaskAll), NoOffset, nullptr);

  auto Value = LoadOperand(store.src, kMaskAll);

  WriteTexel(*Tex, Address, ArrayIndex, Value);
}

std::pair<llvm::Value *, llvm::Value *>
Converter::TexelAddress(
    const TextureResourceHandle &Tex, llvm::Value *Coord, const int32_t Offset[3], llvm::Value *Level,
    llvm::Value *Sample
) {
  auto &Info = llvm::air::AIRBuilder::getTextureInfo(Tex.Logical);
  unsigned Dimension = Info.coord_dimension;
  auto Ty = air.getTextureRWPositionType(Tex.Texture); // 1d textures are 2d in Metal
  llvm::Value *Address =
      Dimension == 1 && !Ty->isVectorTy() ? ir.CreateExtractElement(Coord, 0ull) : llvm::Constant::getNullValue(Ty);
  llvm::SmallVector<int32_t, 3> Offsets(
      Offset, Offset + (Ty->isVectorTy() ? cast<llvm::FixedVectorType>(Ty)->getNumElements() : 1)
  );
  for (unsigned i = Dimension; i < Offsets.size(); i++)
    Offsets[i] = 0;
  if (Ty->isVectorTy())
    for (unsigned i = 0; i < Dimension; i++)
      Address = ir.CreateInsertElement(Address, ir.CreateExtractElement(Coord, i), i);
  auto OffsetValue = Ty->isVectorTy() ? llvm::ConstantDataVector::get(
                                            air.getContext(),
                                            llvm::ArrayRef<uint32_t>((const uint32_t *)Offsets.data(), Offsets.size())
                                        )
                                      : (llvm::Constant *)air.getInt(Offsets[0]);
  llvm::Value *OOB = nullptr;
  if (Tex.Logical == llvm::air::Texture::texture_buffer) {
    OOB = ir.CreateICmpUGE(ir.CreateAdd(Address, OffsetValue), DecodeTextureBufferElement(Tex.Metadata));
    auto Sparse = DecodeTextureBufferSparse(Tex.Metadata);
    auto Texels = ir.CreateSelect(DecodeTextureBufferRGB32(Tex.Metadata), air.getInt(3), air.getInt(1));
    auto HWAddr = ir.CreateAdd(ir.CreateMul(Address, Texels), DecodeTextureBufferOffset(Tex.Metadata));
    Address = ir.CreateSelect(Sparse, Address, HWAddr);
  } else if (!Tex.IsUAV && Level && Info.is_mipmaped) {
    // the view keeps the mip that holds its min-LOD clamp and every smaller one, and has no mip past its last ("out
    // of the range [0...(num miplevels in resource-1)]", ld): Metal reads a texture of one mip at any level as that mip
    auto MinLOD = DecodeTextureMinLODClamp(Tex.Metadata);
    if (auto *C = llvm::dyn_cast<llvm::ConstantInt>(Level); C && C->isZero()) {
      // mip 0 always exists on any bound Metal texture (unbound slots are zeroed by Texture.Unbound),
      // and 0 < uint(floor(MinLOD)) iff MinLOD >= 1.0f
      OOB = ir.CreateFCmpOGE(MinLOD, llvm::ConstantFP::get(MinLOD->getType(), 1.0f));
    } else {
      auto MinLevel = air.CreateFPUnOp(llvm::air::AIRBuilder::floor, MinLOD);
      auto Mips = air.CreateTextureQuery(Tex.Texture, Tex.Handle, llvm::air::Texture::num_mip_levels, ir.getInt32(0));
      OOB = ir.CreateOr(ir.CreateICmpULT(Level, air.CreateConvertToUnsigned(MinLevel)), ir.CreateICmpUGE(Level, Mips));
    }
  }
  if (!OffsetValue->isNullValue())
    Address = ir.CreateAdd(Address, OffsetValue);
  if (auto Size = UAVWSize(Tex)) {
    // z counts from the view's first W slice and ends at its size
    auto Z = ir.CreateExtractElement(Address, 2);
    auto Ranged = ir.CreateICmpNE(Size, air.getInt(0));
    auto Outside = ir.CreateAnd(Ranged, ir.CreateICmpUGE(Z, Size));
    OOB = OOB ? ir.CreateOr(OOB, Outside) : Outside;
    auto First = ir.CreateSelect(Ranged, DecodeTextureArrayLength(Tex.Metadata), air.getInt(0));
    Address = ir.CreateInsertElement(Address, ir.CreateAdd(Z, First), 2);
  }
  llvm::Value *ArrayIndex = Info.is_array ? ir.CreateExtractElement(Coord, Dimension) : nullptr;
  if (PlanesUAV(Tex)) {
    // the layer of the slice's sample; a slice from 2^24 on is past any array, and its layer could wrap into one
    auto Planes = DecodeTexturePlanes(Tex.Metadata);
    auto Slice = ArrayIndex ? ArrayIndex : air.getInt(0);
    Sample = Sample ? Sample : air.getInt(0);
    auto Outside = ir.CreateOr(ir.CreateICmpUGE(Sample, Planes), ir.CreateICmpUGE(Slice, air.getInt(1 << 24)));
    OOB = OOB ? ir.CreateOr(OOB, Outside) : Outside;
    ArrayIndex = ir.CreateAdd(ir.CreateMul(Slice, Planes), Sample);
  }
  if (OOB)
    Address = ir.CreateSelect(OOB, llvm::ConstantInt::getAllOnesValue(Address->getType()), Address);
  return {Address, ArrayIndex};
}

llvm::Value *
Converter::TextureDimensions(const TextureResourceHandle &Tex, llvm::Value *Level) {
  using namespace llvm::air;
  auto &Info = AIRBuilder::getTextureInfo(Tex.Logical);
  auto Query = [&](Texture::Query Query, llvm::Value *Level) {
    return air.CreateTextureQuery(Tex.Texture, Tex.Handle, Query, Level);
  };
  unsigned Dimension = SizeDimension(Tex.Logical);
  const Texture::Query Sizes[] = {Texture::width, Texture::height, Texture::depth};
  llvm::Value *Value = llvm::ConstantAggregateZero::get(air.getIntTy(4));
  for (unsigned i = 0; i < Dimension; i++)
    Value = ir.CreateInsertElement(Value, Query(Sizes[i], Level), i);
  if (auto Size = UAVWSize(Tex))
    Value = ir.CreateInsertElement(
        Value, ir.CreateSelect(ir.CreateICmpNE(Size, air.getInt(0)), Size, ir.CreateExtractElement(Value, 2)), 2
    );
  if (Info.is_array) {
    auto Length = Query(Texture::array_length, ir.getInt32(0));
    // a multisample UAV's array holds a layer per slice and sample; an unbound one has no layers and no count
    if (PlanesUAV(Tex)) {
      auto Planes = DecodeTexturePlanes(Tex.Metadata);
      Length = ir.CreateUDiv(Length, ir.CreateSelect(ir.CreateIsNull(Planes), air.getInt(1), Planes));
    }
    Value = ir.CreateInsertElement(Value, Length, Dimension);
  }
  // a null texture has no width, and a level past its last reads as a null texture (D3D11.3 22.4.14)
  auto Levels = Info.is_mipmaped ? Query(Texture::num_mip_levels, ir.getInt32(0))
                                 : ir.CreateZExt(ir.CreateICmpNE(Query(Texture::width, ir.getInt32(0)), ir.getInt32(0)),
                                                 ir.getInt32Ty());
  Value = ir.CreateSelect(ir.CreateICmpULT(Level, Levels), Value, llvm::ConstantAggregateZero::get(air.getIntTy(4)));
  return ir.CreateInsertElement(Value, Levels, 3);
}

llvm::Value *
Converter::ConvertToHalfTowardZero(llvm::Value *Value) {
  // Metal rounds to nearest even; step a result that rounded away from zero back by one ulp. that also turns the
  // overflow to infinity into the largest finite half
  auto Half = air.CreateConvertToHalf(Value);
  auto Bits = ir.CreateBitCast(Half, Value->getType()->getWithNewType(ir.getInt16Ty()));
  auto Away = ir.CreateFCmpOGT(
      air.CreateFPUnOp(llvm::air::AIRBuilder::fabs, air.CreateConvertToFloat(Half)),
      air.CreateFPUnOp(llvm::air::AIRBuilder::fabs, Value)
  );
  auto Stepped = ir.CreateSub(Bits, llvm::ConstantInt::get(Bits->getType(), 1));
  return ir.CreateBitCast(ir.CreateSelect(Away, Stepped, Bits), Half->getType());
}

llvm::Value *
Converter::ClampArrayIndex(llvm::Value *ShaderValue, llvm::Value *Metadata) {
  using namespace llvm::air;
  auto rounded = air.CreateFPUnOp(AIRBuilder::rint, ShaderValue);
  auto integer = air.CreateConvertToSigned(rounded);
  auto positive_integer = air.CreateIntBinOp(AIRBuilder::max, integer, ir.getInt32(0), true);
  auto max_index = ir.CreateSub(DecodeTextureArrayLength(Metadata), ir.getInt32(1));
  return air.CreateIntBinOp(AIRBuilder::min, positive_integer, max_index, true);
}

void
Converter::operator()(const InstSample &sample) {
  using namespace llvm::air;

  auto Tex = LoadTexture(sample.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(sample.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  auto MinLODClamp = DecodeTextureMinLODClamp(Tex->Metadata);
  if (sample.min_lod_clamp) {
    auto ShaderClamp = LoadOperand(sample.min_lod_clamp.value(), kMaskComponentX);
    MinLODClamp = air.CreateFPBinOp(AIRBuilder::fmax, MinLODClamp, ShaderClamp);
  }

  llvm::Value *Coord = nullptr;
  llvm::Value *ArrayIndex = nullptr;

  switch (Tex->Logical) {
  case Texture::texture1d:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    break;
  case Texture::texture1d_array:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentY);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::depth2d:
  case Texture::texture2d:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    break;
  case Texture::depth2d_array:
  case Texture::texture2d_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentZ);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::texture3d:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    break;
  case Texture::texturecube:
  case Texture::depthcube:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    break;
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentW);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    SamplerHandle = Sampler->HandleCube;
    break;
  default:
    return;
  }

  auto Read = [&](llvm::Value *S) {
    return SampleImplicit(
        *Tex, S, Sampler->Metadata, Coord, ArrayIndex, sample.offsets, nullptr, Sampler->Bias, MinLODClamp
    );
  };
  auto [Value, Residency] = Read(SamplerHandle);
  if (sample.feedback && !std::holds_alternative<DstOperandNull>(*sample.feedback))
    std::tie(Value, Residency) =
        SamplingResidency(*Tex, SamplerHandle, Sampler->Metadata, Coord, ArrayIndex, sample.offsets,
                          {Value, Residency}, Read, nullptr, Sampler->Bias, MinLODClamp);
  Value = CustomBorder(*Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Value, [&](auto S) { return Read(S).first; });
  std::tie(Value, Residency) = MinMaxFilter(
      *Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Coord, ArrayIndex, sample.offsets,
      {.Bias = Sampler->Bias, .MinLOD = MinLODClamp}, {Value, Residency}
  );
  Value = ClampSample(*Tex, Value);

  StoreOperand(sample.dst, MaskSwizzle(Value, GetMask(sample.dst), Tex->Swizzle));
  StoreFeedback(sample.feedback, Residency);
}

void
Converter::operator()(const InstSampleLOD &sample) {
  using namespace llvm::air;

  auto Tex = LoadTexture(sample.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(sample.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  llvm::Value *Coord = nullptr;
  llvm::Value *ArrayIndex = nullptr;

  switch (Tex->Logical) {
  case Texture::texture1d:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    break;
  case Texture::texture1d_array:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentY);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::depth2d:
  case Texture::texture2d:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    break;
  case Texture::depth2d_array:
  case Texture::texture2d_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentZ);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::texture3d:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    break;
  case Texture::texturecube:
  case Texture::depthcube:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    break;
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentW);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    SamplerHandle = Sampler->HandleCube;
    break;
  default:
    return;
  }

  auto Explicit = LoadOperand(sample.src_lod, kMaskComponentX);
  llvm::Value *LOD = ClampMinLOD(Tex->Metadata, ir.CreateFAdd(Explicit, Sampler->Bias));

  auto Read = [&](llvm::Value *S) {
    return air.CreateSample(Tex->Texture, Tex->Handle, S, Coord, ArrayIndex, sample.offsets, sample_level{LOD});
  };
  auto [Value, Residency] = Read(SamplerHandle);
  if (sample.feedback && !std::holds_alternative<DstOperandNull>(*sample.feedback))
    std::tie(Value, Residency) = SamplingResidency(*Tex, SamplerHandle, Sampler->Metadata, Coord, ArrayIndex,
                                                   sample.offsets, {Value, Residency}, Read, LOD);
  Value = CustomBorder(*Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Value, [&](auto S) { return Read(S).first; });
  std::tie(Value, Residency) = MinMaxFilter(
      *Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Coord, ArrayIndex, sample.offsets,
      {.Level = Explicit}, {Value, Residency}
  );
  Value = ClampSample(*Tex, Value);

  StoreOperand(sample.dst, MaskSwizzle(Value, GetMask(sample.dst), Tex->Swizzle));
  StoreFeedback(sample.feedback, Residency);
}

void
Converter::operator()(const InstSampleBias &sample) {
  using namespace llvm::air;

  auto Tex = LoadTexture(sample.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(sample.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  auto MinLODClamp = DecodeTextureMinLODClamp(Tex->Metadata);
  if (sample.min_lod_clamp) {
    auto ShaderClamp = LoadOperand(sample.min_lod_clamp.value(), kMaskComponentX);
    MinLODClamp = air.CreateFPBinOp(AIRBuilder::fmax, MinLODClamp, ShaderClamp);
  }

  llvm::Value *Coord = nullptr;
  llvm::Value *ArrayIndex = nullptr;

  switch (Tex->Logical) {
  case Texture::texture1d:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    break;
  case Texture::texture1d_array:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentY);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::depth2d:
  case Texture::texture2d:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    break;
  case Texture::depth2d_array:
  case Texture::texture2d_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentZ);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::texture3d:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    break;
  case Texture::texturecube:
  case Texture::depthcube:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    break;
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentW);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    SamplerHandle = Sampler->HandleCube;
    break;
  default:
    return;
  }

  auto Bias = ir.CreateFAdd(Sampler->Bias, LoadOperand(sample.src_bias, kMaskComponentX));

  auto Read = [&](llvm::Value *S) {
    return SampleImplicit(*Tex, S, Sampler->Metadata, Coord, ArrayIndex, sample.offsets, nullptr, Bias, MinLODClamp);
  };
  auto [Value, Residency] = Read(SamplerHandle);
  if (sample.feedback && !std::holds_alternative<DstOperandNull>(*sample.feedback))
    std::tie(Value, Residency) =
        SamplingResidency(*Tex, SamplerHandle, Sampler->Metadata, Coord, ArrayIndex, sample.offsets,
                          {Value, Residency}, Read, nullptr, Bias, MinLODClamp);
  Value = CustomBorder(*Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Value, [&](auto S) { return Read(S).first; });
  std::tie(Value, Residency) = MinMaxFilter(
      *Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Coord, ArrayIndex, sample.offsets,
      {.Bias = Bias, .MinLOD = MinLODClamp}, {Value, Residency}
  );
  Value = ClampSample(*Tex, Value);

  StoreOperand(sample.dst, MaskSwizzle(Value, GetMask(sample.dst), Tex->Swizzle));
  StoreFeedback(sample.feedback, Residency);
}

void
Converter::operator()(const InstSampleDerivative &sample) {
  using namespace llvm::air;

  auto Tex = LoadTexture(sample.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(sample.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  auto MinLODClamp = DecodeTextureMinLODClamp(Tex->Metadata);
  if (sample.min_lod_clamp) {
    auto ShaderClamp = LoadOperand(sample.min_lod_clamp.value(), kMaskComponentX);
    MinLODClamp = air.CreateFPBinOp(AIRBuilder::fmax, MinLODClamp, ShaderClamp);
  }

  llvm::Value *Coord = nullptr;
  llvm::Value *ArrayIndex = nullptr;
  llvm::Value *DDX = nullptr;
  llvm::Value *DDY = nullptr;

  switch (Tex->Logical) {
  case Texture::texture1d:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    DDX = LoadOperand(sample.src_x_derivative, kMaskComponentX);
    DDX = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), DDX, 0ull);
    DDY = LoadOperand(sample.src_y_derivative, kMaskComponentX);
    DDY = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), DDY, 0ull);
    break;
  case Texture::texture1d_array:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    DDX = LoadOperand(sample.src_x_derivative, kMaskComponentX);
    DDX = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), DDX, 0ull);
    DDY = LoadOperand(sample.src_y_derivative, kMaskComponentX);
    DDY = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), DDY, 0ull);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentY);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::depth2d:
  case Texture::texture2d:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    DDX = LoadOperand(sample.src_x_derivative, kMaskVecXY);
    DDY = LoadOperand(sample.src_y_derivative, kMaskVecXY);
    break;
  case Texture::depth2d_array:
  case Texture::texture2d_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    DDX = LoadOperand(sample.src_x_derivative, kMaskVecXY);
    DDY = LoadOperand(sample.src_y_derivative, kMaskVecXY);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentZ);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::texture3d:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    DDX = LoadOperand(sample.src_x_derivative, kMaskVecXYZ);
    DDY = LoadOperand(sample.src_y_derivative, kMaskVecXYZ);
    break;
  case Texture::texturecube:
  case Texture::depthcube:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    DDX = LoadOperand(sample.src_x_derivative, kMaskVecXYZ);
    DDY = LoadOperand(sample.src_y_derivative, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    break;
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    DDX = LoadOperand(sample.src_x_derivative, kMaskVecXYZ);
    DDY = LoadOperand(sample.src_y_derivative, kMaskVecXYZ);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentW);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    SamplerHandle = Sampler->HandleCube;
    break;
  default:
    return;
  }

  auto Read = [&](llvm::Value *S) {
    return air.CreateSampleGrad(
        Tex->Texture, Tex->Handle, S, Coord, ArrayIndex, BiasGradient(DDX, Sampler->Bias),
        BiasGradient(DDY, Sampler->Bias), MinLODClamp, sample.offsets
    );
  };
  auto [Value, Residency] = Read(SamplerHandle);
  if (sample.feedback && !std::holds_alternative<DstOperandNull>(*sample.feedback))
    std::tie(Value, Residency) = SamplingResidency(
        *Tex, SamplerHandle, Sampler->Metadata, Coord, ArrayIndex, sample.offsets, {Value, Residency}, Read, nullptr,
        nullptr, MinLODClamp, BiasGradient(DDX, Sampler->Bias), BiasGradient(DDY, Sampler->Bias));
  Value = CustomBorder(*Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Value, [&](auto S) { return Read(S).first; });
  std::tie(Value, Residency) = MinMaxFilter(
      *Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Coord, ArrayIndex, sample.offsets,
      {.DDX = DDX, .DDY = DDY, .Bias = Sampler->Bias, .MinLOD = MinLODClamp}, {Value, Residency}
  );
  Value = ClampSample(*Tex, Value);

  StoreOperand(sample.dst, MaskSwizzle(Value, GetMask(sample.dst), Tex->Swizzle));
  StoreFeedback(sample.feedback, Residency);
}

void
Converter::operator()(const InstSampleCompare &sample) {
  using namespace llvm::air;

  auto Tex = LoadTexture(sample.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(sample.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  auto MinLODClamp = DecodeTextureMinLODClamp(Tex->Metadata);
  if (sample.min_lod_clamp) {
    auto ShaderClamp = LoadOperand(sample.min_lod_clamp.value(), kMaskComponentX);
    MinLODClamp = air.CreateFPBinOp(AIRBuilder::fmax, MinLODClamp, ShaderClamp);
  }

  auto Reference = CompareReference(Sampler->Metadata, LoadOperand(sample.src_reference, kMaskComponentX));

  llvm::Value *Coord = nullptr;
  llvm::Value *ArrayIndex = nullptr;

  switch (Tex->Logical) {
  case Texture::texture1d:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    break;
  case Texture::texture1d_array:
    Coord = LoadOperand(sample.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentY);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::depth2d:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    break;
  case Texture::depth2d_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentZ);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    break;
  case Texture::texture3d:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    break;
  case Texture::depthcube:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    break;
  case Texture::depthcube_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentW);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    SamplerHandle = Sampler->HandleCube;
    break;
  default:
    return;
  }

  auto Read = [&](llvm::Value *S) {
    return sample.level_zero ? air.CreateSampleCmp(
                                   Tex->Texture, Tex->Handle, S, Coord, ArrayIndex, Reference, sample.offsets,
                                   sample_level{ClampMinLOD(Tex->Metadata, Sampler->Bias)}
                               )
                             : SampleImplicit(
                                   *Tex, S, Sampler->Metadata, Coord, ArrayIndex, sample.offsets, Reference,
                                   Sampler->Bias, MinLODClamp
                               );
  };
  auto [Value, Residency] = Read(SamplerHandle);
  if (sample.feedback && !std::holds_alternative<DstOperandNull>(*sample.feedback))
    std::tie(Value, Residency) = SamplingResidency(
        *Tex, SamplerHandle, Sampler->Metadata, Coord, ArrayIndex, sample.offsets, {Value, Residency}, Read,
        sample.level_zero ? ClampMinLOD(Tex->Metadata, Sampler->Bias) : nullptr, Sampler->Bias, MinLODClamp);
  if (sample.level_zero)
    Value = ComparePointAtZero(*Tex, Sampler->Metadata, Reference, Value, [&] {
      return air
          .CreateSample(
              Tex->Texture, Tex->Handle, SamplerHandle, Coord, ArrayIndex, sample.offsets,
              sample_level{ClampMinLOD(Tex->Metadata, Sampler->Bias)}
          )
          .first;
    });
  Value = CustomBorder(
      *Tex, SamplerHandle, Sampler->Border, Sampler->Metadata, Value,
      [&](llvm::Value *S) {
        return (sample.level_zero ? air.CreateSample(
                                        Tex->Texture, Tex->Handle, S, Coord, ArrayIndex, sample.offsets,
                                        sample_level{ClampMinLOD(Tex->Metadata, Sampler->Bias)}
                                    )
                                  : SampleImplicit(
                                        *Tex, S, Sampler->Metadata, Coord, ArrayIndex, sample.offsets, nullptr,
                                        Sampler->Bias, MinLODClamp
                                    ))
            .first;
      },
      Reference
  );
  Value = ClampSample(*Tex, Value);

  StoreOperand(sample.dst, MaskSwizzle(Value, GetMask(sample.dst), Tex->Swizzle));
  StoreFeedback(sample.feedback, Residency);
}

void
Converter::operator()(const InstGather &sample) {
  using namespace llvm::air;

  auto Tex = LoadTexture(sample.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(sample.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  auto Component = ir.getInt32(sample.src_sampler.gather_channel);

  llvm::Value *Coord = nullptr;
  llvm::Value *ArrayIndex = nullptr;
  llvm::Value *Offset = nullptr;

  switch (Tex->Logical) {
  case Texture::depth2d:
  case Texture::texture2d:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    Offset = LoadOperand(sample.offset, kMaskVecXY);
    break;
  case Texture::depth2d_array:
  case Texture::texture2d_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentZ);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    Offset = LoadOperand(sample.offset, kMaskVecXY);
    break;
  case Texture::texturecube:
  case Texture::depthcube:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    Offset = LoadOperand(sample.offset, kMaskVecXYZ);
    break;
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentW);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    SamplerHandle = Sampler->HandleCube;
    Offset = LoadOperand(sample.offset, kMaskVecXYZ);
    break;
  default:
    return;
  }

  auto [Value, Residency] =
      Gather(*Tex, SamplerHandle, Sampler->Metadata, Coord, ArrayIndex, Offset, Component, nullptr, Sampler->Border);

  StoreOperand(sample.dst, MaskSwizzle(Value, GetMask(sample.dst), Tex->Swizzle));
  StoreFeedback(sample.feedback, Residency);
}

void
Converter::operator()(const InstGatherCompare &sample) {
  using namespace llvm::air;

  auto Tex = LoadTexture(sample.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(sample.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  auto Reference = LoadOperand(sample.src_reference, kMaskComponentX);

  llvm::Value *Coord = nullptr;
  llvm::Value *ArrayIndex = nullptr;
  llvm::Value *Offset = nullptr;

  switch (Tex->Logical) {
  case Texture::depth2d:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    Offset = LoadOperand(sample.offset, kMaskVecXY);
    break;
  case Texture::depth2d_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXY);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentZ);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    Offset = LoadOperand(sample.offset, kMaskVecXY);
    break;
  case Texture::depthcube:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    Offset = LoadOperand(sample.offset, kMaskVecXYZ);
    break;
  case Texture::depthcube_array:
    Coord = LoadOperand(sample.src_address, kMaskVecXYZ);
    ArrayIndex = LoadOperand(sample.src_address, kMaskComponentW);
    ArrayIndex = ClampArrayIndex(ArrayIndex, Tex->Metadata);
    SamplerHandle = Sampler->HandleCube;
    Offset = LoadOperand(sample.offset, kMaskVecXYZ);
    break;
  default:
    return;
  }

  auto [Value, Residency] =
      Gather(*Tex, SamplerHandle, Sampler->Metadata, Coord, ArrayIndex, Offset, nullptr, Reference, Sampler->Border);

  StoreOperand(sample.dst, MaskSwizzle(Value, GetMask(sample.dst), Tex->Swizzle));
  StoreFeedback(sample.feedback, Residency);
}

void
Converter::operator()(const InstCalcLOD &lod) {
  using namespace llvm::air;

  auto Tex = LoadTexture(lod.src_resource);
  if (!Tex)
    return;

  auto Sampler = LoadSampler(lod.src_sampler);
  if (!Sampler)
    return;

  auto SamplerHandle = Sampler->Handle;

  llvm::Value *Coord = nullptr;

  switch (Tex->Logical) {
  case Texture::texture1d:
  case Texture::texture1d_array:
    Coord = LoadOperand(lod.src_address, kMaskComponentX);
    Coord = ir.CreateInsertElement(llvm::ConstantFP::getNullValue(air.getFloatTy(2)), Coord, 0ull);
    break;
  case Texture::depth2d:
  case Texture::texture2d:
  case Texture::depth2d_array:
  case Texture::texture2d_array:
    Coord = LoadOperand(lod.src_address, kMaskVecXY);
    break;
  case Texture::texture3d:
    Coord = LoadOperand(lod.src_address, kMaskVecXYZ);
    break;
  case Texture::texturecube:
  case Texture::depthcube:
  case Texture::texturecube_array:
  case Texture::depthcube_array:
    Coord = LoadOperand(lod.src_address, kMaskVecXYZ);
    SamplerHandle = Sampler->HandleCube;
    break;
  default:
    return;
  }

  auto [Clamped, Unclamped] = CalculateLOD(*Tex, SamplerHandle, Sampler->Metadata, Coord);

  StoreOperand(
      lod.dst,
      MaskSwizzle(
          ir.CreateInsertElement(
              ir.CreateInsertElement(llvm::ConstantAggregateZero::get(air.getFloatTy(4)), Clamped, (uint64_t)0),
              Unclamped, 1
          ),
          GetMask(lod.dst), Tex->Swizzle
      )
  );
}

std::pair<llvm::Value *, llvm::Value *>
Converter::CalculateLOD(
    const TextureResourceHandle &Tex, llvm::Value *Sampler, llvm::Value *SamplerMetadata, llvm::Value *Coord,
    llvm::Value *Level, bool Conservative
) {
  using namespace llvm::air;
  if (!Level)
    Level = air.CreateCalculateLOD(Tex.Texture, Tex.Handle, Sampler, Coord).second;
  auto Unclamped = ir.CreateFAdd(Level, DecodeSamplerBias(SamplerMetadata));
  // SM50_SAMPLER_METADATA: MaxLOD is stored as its distance from the largest field value
  auto FieldMax = ir.getInt32((1 << SM50_SAMPLER_METADATA_LOD_BITS) - 1);
  auto Field = [&](unsigned Shift) {
    return ir.CreateAnd(ir.CreateTrunc(ir.CreateLShr(SamplerMetadata, Shift), air.getIntTy()), FieldMax);
  };
  auto LOD = [&](llvm::Value *Field) {
    auto Value = ir.CreateFMul(
        air.CreateConvertToFloat(Field),
        llvm::ConstantFP::get(air.getFloatTy(), std::ldexp(1.0, -SM50_SAMPLER_METADATA_LOD_FRACTION_BITS)));
    // nearest encoding can raise a clamp by one fractional LOD step (D3D11.3 7.18.16.1); a bound rounds down.
    return Conservative
               ? ir.CreateFSub(Value, llvm::ConstantFP::get(air.getFloatTy(),
                                                            std::ldexp(1.0, -SM50_SAMPLER_METADATA_LOD_FRACTION_BITS)))
               : Value;
  };
  auto Mips = air.CreateTextureQuery(Tex.Texture, Tex.Handle, Texture::num_mip_levels, ir.getInt32(0));
  auto Last = air.CreateConvertToFloat(ir.CreateSub(Mips, ir.getInt32(1)), Signedness::Unsigned);
  // the sampler's clamp first, MinLOD over MaxLOD where they cross (D3D11.3 7.18.11), within the mips there are; then
  // the view's min-LOD clamp (5.8.6.1); a view clamp past the view's last mip leaves no mips, and 0 (5.8.5)
  auto Clamped = ClampMinLOD(
      Tex.Metadata,
      air.CreateFPBinOp(
          AIRBuilder::fmin,
          air.CreateFPBinOp(
              AIRBuilder::fmax, LOD(Field(SM50_SAMPLER_METADATA_MIN_LOD)),
              air.CreateFPBinOp(
                  AIRBuilder::fmin, Unclamped, LOD(ir.CreateSub(FieldMax, Field(SM50_SAMPLER_METADATA_MAX_LOD)))
              )
          ),
          Last
      )
  );
  auto Empty = ir.CreateFCmpOGT(DecodeTextureMinLODClamp(Tex.Metadata), Last);
  return {ir.CreateSelect(Empty, llvm::ConstantFP::get(air.getFloatTy(), 0.0), Clamped), Unclamped};
}

std::pair<llvm::Value *, llvm::Value *>
Converter::SampleImplicit(
    const TextureResourceHandle &Tex, llvm::Value *Sampler, llvm::Value *SamplerMetadata, llvm::Value *Coord,
    llvm::Value *ArrayIndex, const int32_t Offset[3], llvm::Value *Reference, llvm::Value *Bias, llvm::Value *MinLOD
) {
  using namespace llvm;
  using namespace llvm::air;
  auto Biased = [&] {
    return Reference ? air.CreateSampleCmp(Tex.Texture, Tex.Handle, Sampler, Coord, ArrayIndex, Reference, Offset,
                                           sample_bias{Bias}, sample_min_lod_clamp{MinLOD})
                     : air.CreateSample(Tex.Texture, Tex.Handle, Sampler, Coord, ArrayIndex, Offset, sample_bias{Bias},
                                        sample_min_lod_clamp{MinLOD});
  };
  // only 2D textures filter anisotropically (7.18.11), and only pixel shaders have derivatives
  bool Planar = Tex.Logical == Texture::texture2d || Tex.Logical == Texture::texture2d_array ||
                Tex.Logical == Texture::depth2d || Tex.Logical == Texture::depth2d_array;
  // MULLION_AIRCONV_SKIP=anisotropic-gradients: every sample reads Metal's own LOD, whose bias Metal drops once the
  // footprint passes the sampler's anisotropy, to measure what the gradients below cost
  static const bool Exact = [] {
    auto Skip = getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP");
    return !Skip || !strstr(Skip, "anisotropic-gradients");
  }();
  if (!Planar || ctx.shader_type != microsoft::D3D10_SB_PIXEL_SHADER || !Exact || air.noAnisoBias())
    return Biased();
  // a static sampler is known when the pipeline is made: one that is not anisotropic, or a sample whose only bias is
  // the sampler's own and that is none, reads Metal's own LOD. Metal's gradient sample below costs about twice its
  // implicit one (the probe's sample scenes on an M4)
  if (auto Known = KnownSamplers.find(SamplerMetadata); Known != KnownSamplers.end()) {
    auto Own = SamplerBiases.find(Bias);
    if (!Known->second.Anisotropic ||
        (!Known->second.Biased && Own != SamplerBiases.end() && Own->second == SamplerMetadata))
      return Biased();
  }
  auto Anisotropy = ir.CreateAnd(ir.CreateLShr(SamplerMetadata, SM50_SAMPLER_METADATA_ANISOTROPY),
                                 (1 << SM50_SAMPLER_METADATA_ANISOTROPY_BITS) - 1);
  auto Isotropic = ir.CreateICmpULE(Anisotropy, ir.getInt64(1));
  if (auto Known = dyn_cast<ConstantInt>(Isotropic); Known && Known->isOne())
    return Biased();
  // as for a static sampler, a sample whose only bias is the sampler's own and that is none reads Metal's own LOD
  if (auto Own = SamplerBiases.find(Bias); Own != SamplerBiases.end() && Own->second == SamplerMetadata)
    Isotropic =
        ir.CreateOr(Isotropic, ir.CreateICmpEQ(ir.CreateTrunc(SamplerMetadata, ir.getInt16Ty()), ir.getInt16(0)));
  // MULLION_AIRCONV_SKIP=table-sampler-implicit: a sampler not known here always takes the gradients
  static const bool Selects = [] {
    auto Skip = getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP");
    return !Skip || !strstr(Skip, "table-sampler-implicit");
  }();
  auto &Context = air.getContext();
  auto QuadAll = air.getModule()->getOrInsertFunction(
      "air.quad_all", FunctionType::get(ir.getInt1Ty(), {ir.getInt1Ty()}, false),
      AttributeList::get(Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::Convergent)},
                                   {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                                   {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}})
  );
  // the whole quad reads Metal's own LOD where `Fits` holds for all its lanes, as the derivatives an implicit sample
  // takes are its quad's and a lane's sampler need not be its quad's others' (NonUniformResourceIndex), and what
  // `Other` reads where not; the branch, with the sample's value and residency joined after it, is at the insert point
  auto Choose = [&](llvm::Value *Fits, auto &&Other, bool Mergeable) {
    auto Whole = ir.CreateCall(QuadAll, {Fits});
    Whole->setDoesNotAccessMemory();
    auto Head = ir.GetInsertBlock();
    auto Tail = ir.GetInsertPoint() == Head->end() ? llvm::BasicBlock::Create(ctx.llvm, "", Head->getParent())
                                                   : SplitBlock(Head, &*ir.GetInsertPoint());
    if (auto Branch = Head->getTerminator())
      Branch->eraseFromParent();
    auto Own = llvm::BasicBlock::Create(ctx.llvm, "sample_implicit", Head->getParent(), Tail);
    auto Scaled = llvm::BasicBlock::Create(ctx.llvm, "sample_gradients", Head->getParent(), Tail);
    ir.SetInsertPoint(Head);
    auto Branch = ir.CreateCondBr(Whole, Own, Scaled);
    if (Mergeable)
      Branch->setMetadata(llvm::air::SampleBranchMetadata, MDNode::get(Context, {}));
    ir.SetInsertPoint(Own);
    auto Implicit = Biased();
    ir.CreateBr(Tail);
    ir.SetInsertPoint(Scaled);
    auto Read = Other();
    auto End = ir.GetInsertBlock();
    ir.CreateBr(Tail);
    ir.SetInsertPoint(Tail, Tail->begin());
    auto Value = ir.CreatePHI(Implicit.first->getType(), 2);
    auto Residency = ir.CreatePHI(Implicit.second->getType(), 2);
    for (auto [Block, Sampled] : {std::pair{Own, Implicit}, std::pair{End, Read}}) {
      Value->addIncoming(Sampled.first, Block);
      Residency->addIncoming(Sampled.second, Block);
    }
    return std::pair<llvm::Value *, llvm::Value *>{Value, Residency};
  };
  // Metal adds a bias to the LOD of the footprint's minor axis and holds the result to the anisotropy's limit:
  // max(log2(minor) + bias, log2(major / limit)), a sampler's own bias and a sample's alike (an M5 Pro, macOS 27.3),
  // where Direct3D adds the bias to the limited LOD: max(log2(minor), log2(major / limit)) + bias (7.18.11). they are
  // the same while the footprint's ratio is within the limit, scaled by the bias where that is below zero, and there
  // the sample reads Metal's own LOD as well: only a longer footprint takes the gradients. the ratio r of the
  // footprint's axes, in texels, has r + 1 / r = (|dx|^2 + |dy|^2) / |dx x dy|, which is taken against the limit's
  // without a root: r is at least one, and so is the limit that is asked. a quad the check above sends to Metal's
  // LOD does not pay for this one
  auto Footprint = [&] {
    auto DDX = air.CreateDerivative(Coord, false), DDY = air.CreateDerivative(Coord, true);
    auto Gradients = [&] {
      return air.CreateSampleGrad(Tex.Texture, Tex.Handle, Sampler, Coord, ArrayIndex, BiasGradient(DDX, Bias),
                                  BiasGradient(DDY, Bias), MinLOD, Offset, Reference);
    };
    if (!Selects)
      return Gradients();
    auto Float = air.getFloatTy();
    auto Size = [&](Texture::Query Axis) {
      return ir.CreateUIToFP(air.CreateTextureQuery(Tex.Texture, Tex.Handle, Axis, ir.getInt32(0)), Float);
    };
    auto Width = Size(Texture::width), Height = Size(Texture::height);
    auto XU = ir.CreateFMul(ir.CreateExtractElement(DDX, uint64_t(0)), Width),
         XV = ir.CreateFMul(ir.CreateExtractElement(DDX, uint64_t(1)), Height),
         YU = ir.CreateFMul(ir.CreateExtractElement(DDY, uint64_t(0)), Width),
         YV = ir.CreateFMul(ir.CreateExtractElement(DDY, uint64_t(1)), Height);
    auto Squares = ir.CreateFAdd(
        ir.CreateFAdd(ir.CreateFMul(XU, XU), ir.CreateFMul(XV, XV)),
        ir.CreateFAdd(ir.CreateFMul(YU, YU), ir.CreateFMul(YV, YV))
    );
    auto Area = air.CreateFPUnOp(AIRBuilder::fabs, ir.CreateFSub(ir.CreateFMul(XU, YV), ir.CreateFMul(XV, YU)));
    auto Limit = ir.CreateFMul(
        ir.CreateUIToFP(Anisotropy, Float),
        air.CreateFPUnOp(
            AIRBuilder::exp2, air.CreateFPBinOp(AIRBuilder::fmin, Bias, llvm::ConstantFP::get(Float, 0.0))
        )
    );
    auto Within = ir.CreateAnd(
        ir.CreateFCmpOGE(Limit, llvm::ConstantFP::get(Float, 1.0)),
        ir.CreateFCmpOLE(
            Squares,
            ir.CreateFMul(ir.CreateFAdd(Limit, ir.CreateFDiv(llvm::ConstantFP::get(Float, 1.0), Limit)), Area)
        )
    );
    return Choose(ir.CreateOr(Isotropic, Within), Gradients, false);
  };
  if (!Selects || isa<Constant>(Isotropic))
    return Footprint();
  // what a descriptor's sampler is is known only when the shader runs, from its metadata: one that is not anisotropic,
  // or is unbiased as above, reads Metal's own LOD too, at several times the gradients' speed (#32: 2.23 against 8.29
  // ms on an M1 Max). MergeSampleBranchesPass joins the branches of a sampler's samples that follow each other
  return Choose(Isotropic, Footprint, true);
}

std::pair<llvm::Value *, llvm::Value *>
Converter::MinMaxFilter(
    const TextureResourceHandle &Tex, llvm::Value *Sampler, llvm::Value *Border, llvm::Value *SamplerMetadata,
    llvm::Value *Coord, llvm::Value *ArrayIndex, const int32_t Offset[3], const Footprint &Footprint,
    std::pair<llvm::Value *, llvm::Value *> Filtered
) {
  using namespace llvm;
  using namespace llvm::air;
  // MULLION_AIRCONV_SKIP=minmax-filters: every sampler averages, as Metal's do
  static const bool Emulates = [] {
    auto Skip = getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP");
    return !Skip || !strstr(Skip, "minmax-filters");
  }();
  auto &Info = AIRBuilder::getTextureInfo(Tex.Logical);
  if (!Emulates || !Filtered.first || Tex.Logical == Texture::texture_buffer || Info.is_ms)
    return Filtered;
  // a static sampler is known when the pipeline is made. one that reduces still asks its metadata, which says whether
  // Metal's sampler reduces for it (mullion::Sampler). a descriptor's emulates only once a sampler of the device
  // reduces where Metal cannot (SM50_SHADER_FLAG_NO_MINMAX_FILTER)
  auto Static = KnownReductions.find(SamplerMetadata);
  if (Static != KnownReductions.end() ? !Static->second : air.noMinMaxFilter())
    return Filtered;
  auto Field = [&](unsigned Shift, unsigned Bits) {
    return ir.CreateAnd(ir.CreateTrunc(ir.CreateLShr(SamplerMetadata, Shift), ir.getInt32Ty()), (1u << Bits) - 1);
  };
  auto Reduction = Field(SM50_SAMPLER_METADATA_REDUCTION, SM50_SAMPLER_METADATA_REDUCTION_BITS);
  auto Reduces = ir.CreateICmpNE(Reduction, ir.getInt32(SM50_SAMPLER_REDUCTION_NONE));
  if (auto Known = dyn_cast<ConstantInt>(Reduces); Known && Known->isZero())
    return Filtered;

  // a pixel shader's implicit LOD comes from its quad's derivatives, so its whole quad takes the branch when any lane
  // reduces (its sampler need not be its quad's others', NonUniformResourceIndex), and a lane that does not keeps
  // what it sampled
  bool Derivatives = !Footprint.Level && !Footprint.DDX && ctx.shader_type == microsoft::D3D10_SB_PIXEL_SHADER;
  Value *Taken = Reduces;
  if (Derivatives) {
    auto &Context = air.getContext();
    auto QuadAny = air.getModule()->getOrInsertFunction(
        "air.quad_any", FunctionType::get(ir.getInt1Ty(), {ir.getInt1Ty()}, false),
        AttributeList::get(
            Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::Convergent)},
                      {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                      {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
        )
    );
    auto Any = ir.CreateCall(QuadAny, {Reduces});
    Any->setDoesNotAccessMemory();
    Taken = Any;
  }
  auto Head = ir.GetInsertBlock();
  auto Tail = ir.GetInsertPoint() == Head->end() ? llvm::BasicBlock::Create(ctx.llvm, "", Head->getParent())
                                                 : SplitBlock(Head, &*ir.GetInsertPoint());
  if (auto Branch = Head->getTerminator())
    Branch->eraseFromParent();
  auto Reduce = llvm::BasicBlock::Create(ctx.llvm, "sample_minmax", Head->getParent(), Tail);
  ir.SetInsertPoint(Head);
  // rarely taken; MergeMinMaxBranchesPass joins the branches of samples that follow each other on one condition
  auto Branch = ir.CreateCondBr(Taken, Reduce, Tail, MDBuilder(ctx.llvm).createBranchWeights(1, 1 << 20));
  Branch->setMetadata(llvm::air::MinMaxBranchMetadata, MDNode::get(ctx.llvm, {}));
  ir.SetInsertPoint(Reduce);

  auto Real = [&](double V) { return ConstantFP::get(air.getFloatTy(), V); };
  auto FMin = [&](Value *A, Value *B) { return air.CreateFPBinOp(AIRBuilder::fmin, A, B); };
  auto FMax = [&](Value *A, Value *B) { return air.CreateFPBinOp(AIRBuilder::fmax, A, B); };
  auto Floor = [&](Value *V) { return air.CreateFPUnOp(AIRBuilder::floor, V); };
  auto Component = [&](Value *V, unsigned i) { return V->getType()->isVectorTy() ? ir.CreateExtractElement(V, i) : V; };
  // texel addresses and LODs are fixed point with 8 fractional bits, rounded to nearest even (D3D11.3 7.18.7,
  // 7.18.8, 7.18.10, 3.2.4.1)
  auto Fixed = [&](Value *V) {
    return ir.CreateFMul(air.CreateFPUnOp(AIRBuilder::rint, ir.CreateFMul(V, Real(256))), Real(1.0 / 256));
  };
  unsigned Dimension = SizeDimension(Tex.Logical);
  const Texture::Query Sizes[] = {Texture::width, Texture::height, Texture::depth};
  auto Size = [&](const TextureResourceHandle &T, unsigned Axis, Value *Level) {
    // a null texture has no texels; its reads give 0 wherever they are
    return air.CreateIntBinOp(
        AIRBuilder::max, air.CreateTextureQuery(T.Texture, T.Handle, Sizes[Axis], Level), ir.getInt32(1), false
    );
  };
  auto LastMip = [&](const TextureResourceHandle &T) {
    auto Mips = air.CreateTextureQuery(T.Texture, T.Handle, Texture::num_mip_levels, ir.getInt32(0));
    return ir.CreateSub(air.CreateIntBinOp(AIRBuilder::max, Mips, ir.getInt32(1), false), ir.getInt32(1));
  };

  // the LOD (7.18.11): the explicit one, or the gradients' isotropic one, "log2(max(lengthX,lengthY))" in texels of
  // the first mip, or the quad's, which Metal measures; then the sampler's bias and clamps (CalculateLOD)
  auto SamplerBias = DecodeSamplerBias(SamplerMetadata);
  Value *Level = Footprint.Level;
  if (!Level) {
    if (Footprint.DDX) {
      // a cube's, approximately: the whole gradient over the major axis, in texels of a face
      Value *FaceScale = nullptr;
      if (Info.is_cube) {
        auto Abs = [&](unsigned i) { return air.CreateFPUnOp(AIRBuilder::fabs, ir.CreateExtractElement(Coord, i)); };
        FaceScale = ir.CreateFDiv(Real(0.5), FMax(FMax(Abs(0), Abs(1)), Abs(2)));
      }
      Value *Lengths[2];
      for (unsigned d = 0; d < 2; d++) {
        auto Gradient = d ? Footprint.DDY : Footprint.DDX;
        Value *Sum = Real(0);
        for (unsigned i = 0; i < (Info.is_cube ? 3 : Dimension); i++) {
          auto Texels = air.CreateConvertToFloat(Size(Tex, Info.is_cube ? 0 : i, ir.getInt32(0)), Signedness::Unsigned);
          auto G = ir.CreateFMul(Component(Gradient, i), FaceScale ? ir.CreateFMul(Texels, FaceScale) : Texels);
          Sum = ir.CreateFAdd(Sum, ir.CreateFMul(G, G));
        }
        Lengths[d] = Sum;
      }
      Level = ir.CreateFMul(air.CreateFPUnOp(AIRBuilder::log2, FMax(Lengths[0], Lengths[1])), Real(0.5));
    } else if (Derivatives) {
      Level = air.CreateCalculateLOD(Tex.Texture, Tex.Handle, Sampler, Coord).second;
    } else {
      Level = Real(0);
    }
    if (Footprint.Bias)
      Level = ir.CreateFAdd(Level, ir.CreateFSub(Footprint.Bias, SamplerBias));
  }
  Value *LOD = CalculateLOD(Tex, Sampler, SamplerMetadata, Coord, Level).first;
  if (Footprint.MinLOD)
    LOD = FMin(FMax(LOD, Footprint.MinLOD), air.CreateConvertToFloat(LastMip(Tex), Signedness::Unsigned));
  LOD = Fixed(LOD);

  // the texels and their reduction are one function per kind of texture, border and offset, which every sample of
  // that kind calls: a sample's own code is its LOD and the call
  bool Custom = Border && !air.noCustomBorder() && Tex.Range;
  auto Module = air.getModule();
  auto Texel = Filtered.first->getType();
  // offsets computed at run time (AIRBuilder::TexelOffsets) are the function's last argument
  auto Offsets = air.TexelOffsets;
  auto Name = Offsets ? std::format(
                            "mullion.minmax.{}.{}.{}{}.offsets", unsigned(Tex.Texture.kind), unsigned(Tex.Logical),
                            unsigned(Tex.Texture.sample_type), Custom ? ".border" : ""
                        )
                      : std::format(
                            "mullion.minmax.{}.{}.{}{}.{}.{}.{}", unsigned(Tex.Texture.kind), unsigned(Tex.Logical),
                            unsigned(Tex.Texture.sample_type), Custom ? ".border" : "", Offset[0], Offset[1], Offset[2]
                        );
  auto Reducer = Module->getFunction(Name);
  if (!Reducer) {
    SmallVector<llvm::Type *, 9> Params = {
        air.getTextureHandleType(Tex.Texture),           air.getSamplerHandleType(), ir.getInt64Ty(), ir.getInt64Ty(),
        Custom ? Tex.Range->getType() : ir.getInt64Ty(), Coord->getType(),           ir.getInt32Ty(), air.getFloatTy()
    };
    if (Offsets)
      Params.push_back(Offsets->getType());
    Reducer = llvm::Function::Create(
        FunctionType::get(Texel, Params, false), llvm::GlobalValue::InternalLinkage, Name, Module
    );
    // its samples (the border color) are convergent; airconv's pipeline inlines only what is marked to be
    Reducer->addFnAttr(Attribute::NoInline);
    Reducer->addFnAttr(Attribute::Convergent);
    Reducer->addFnAttr(Attribute::NoUnwind);
    Reducer->addFnAttr(Attribute::WillReturn);
    Reducer->addFnAttr(Attribute::ReadOnly);
    IRBuilderBase::InsertPointGuard Guard(ir);
    ir.SetInsertPoint(llvm::BasicBlock::Create(ctx.llvm, "entry", Reducer));
    // the caller's values are not this function's
    struct Restore {
      Value *&Slot, *Kept;
      ~Restore() { Slot = Kept; }
    } KeptOffsets{air.TexelOffsets, std::exchange(air.TexelOffsets, nullptr)};
    TextureResourceHandle Own = Tex;
    Own.Handle = Reducer->getArg(0);
    Own.Range = Custom ? Reducer->getArg(4) : nullptr;
    Own.Metadata = nullptr;
    // an unbound texture's answers are dropped where it is called
    Own.Texture.Unbound = Own.Texture.SingleSample = Own.Texture.Paired = nullptr;
    Value *Sampler = Reducer->getArg(1), *Metadata = Reducer->getArg(2), *Border = Reducer->getArg(3);
    Value *Coord = Reducer->getArg(5), *ArrayIndex = Reducer->getArg(6), *LOD = Reducer->getArg(7);
    auto Field = [&](unsigned Shift, unsigned Bits) {
      return ir.CreateAnd(ir.CreateTrunc(ir.CreateLShr(Metadata, Shift), ir.getInt32Ty()), (1u << Bits) - 1);
    };
    auto Last = LastMip(Own);

    // a cube's direction selects a face by its major axis, Z then Y then X on a tie, and its other two components
    // over the major one place it on the face (7.18.7, 5.3.8)
    Value *Face = nullptr, *Direction = Coord;
    if (Info.is_cube) {
      auto C = [&](unsigned i) { return ir.CreateExtractElement(Direction, i); };
      auto Abs = [&](unsigned i) { return air.CreateFPUnOp(AIRBuilder::fabs, C(i)); };
      auto IsZ = ir.CreateAnd(ir.CreateFCmpOGE(Abs(2), Abs(0)), ir.CreateFCmpOGE(Abs(2), Abs(1)));
      auto IsY = ir.CreateAnd(ir.CreateNot(IsZ), ir.CreateFCmpOGE(Abs(1), Abs(0)));
      auto Major = ir.CreateSelect(IsZ, C(2), ir.CreateSelect(IsY, C(1), C(0)));
      auto Positive = ir.CreateFCmpOGE(Major, Real(0));
      Face = ir.CreateAdd(
          ir.CreateSelect(IsZ, ir.getInt32(4), ir.CreateSelect(IsY, ir.getInt32(2), ir.getInt32(0))),
          ir.CreateSelect(Positive, ir.getInt32(0), ir.getInt32(1))
      );
      // +X: (-z, -y), -X: (z, -y), +Y: (x, z), -Y: (x, -z), +Z: (x, -y), -Z: (-x, -y)
      auto Neg = [&](Value *V) { return ir.CreateFNeg(V); };
      auto S = ir.CreateSelect(
          IsZ, ir.CreateSelect(Positive, C(0), Neg(C(0))),
          ir.CreateSelect(IsY, C(0), ir.CreateSelect(Positive, Neg(C(2)), C(2)))
      );
      auto T = ir.CreateSelect(IsY, ir.CreateSelect(Positive, C(2), Neg(C(2))), Neg(C(1)));
      auto Scale = ir.CreateFDiv(Real(0.5), air.CreateFPUnOp(AIRBuilder::fabs, Major));
      auto Place = [&](Value *V) { return ir.CreateFAdd(ir.CreateFMul(V, Scale), Real(0.5)); };
      Coord = ir.CreateInsertElement(
          ir.CreateInsertElement(UndefValue::get(air.getFloatTy(2)), Place(S), uint64_t(0)), Place(T), 1
      );
    }

    // the magnification filter where the clamped LOD is 0 or less, else the minification filter (7.18.11); a point
    // mip filter takes the nearest mip, a linear one the two around the LOD weighted by its fraction (7.18.10)
    auto Bit = [&](unsigned Shift) { return ir.CreateICmpNE(Field(Shift, 1), ir.getInt32(0)); };
    auto Linear = ir.CreateSelect(
        ir.CreateFCmpOLE(LOD, Real(0)), Bit(SM50_SAMPLER_METADATA_MAG_LINEAR), Bit(SM50_SAMPLER_METADATA_MIN_LINEAR)
    );
    auto MipLinear = Bit(SM50_SAMPLER_METADATA_MIP_LINEAR);
    auto First = air.CreateConvertToUnsigned(Floor(ir.CreateSelect(MipLinear, LOD, ir.CreateFAdd(LOD, Real(0.5)))));
    First = air.CreateIntBinOp(AIRBuilder::min, First, Last, false);
    std::pair<Value *, Value *> Levels[2] = {
        {First, ir.getTrue()},
        {air.CreateIntBinOp(AIRBuilder::min, ir.CreateAdd(First, ir.getInt32(1)), Last, false),
         ir.CreateAnd(MipLinear, ir.CreateFCmpOGT(ir.CreateFSub(LOD, Floor(LOD)), Real(0)))},
    };

    // the address mode of each axis (SM50_SAMPLER_ADDRESS); a cube's faces have none (7.18.12), and keep their texels
    auto Modes = Field(SM50_SAMPLER_METADATA_ADDRESS, 5);
    Value *AxisModes[3] = {
        ir.CreateURem(Modes, ir.getInt32(SM50_SAMPLER_ADDRESS_COUNT)),
        ir.CreateUDiv(Modes, ir.getInt32(SM50_SAMPLER_ADDRESS_COUNT)),
        Field(SM50_SAMPLER_METADATA_ADDRESS_W, SM50_SAMPLER_METADATA_ADDRESS_W_BITS),
    };
    if (Info.is_cube)
      AxisModes[0] = AxisModes[1] = ir.getInt32(SM50_SAMPLER_ADDRESS_CLAMP);

    // the texels, as Metal reads them, and the border color, Metal's or the sampler's own (SM50_SAMPLER_BORDER)
    auto PositionTy = air.getTextureRWPositionType(Tex.Texture);
    Value *Color = nullptr;
    auto BorderColor = [&]() -> Value * {
      if (Color)
        return Color;
      auto Far = ConstantFP::get(Direction->getType(), -16);
      int32_t None[3] = {};
      Color = air.CreateSample(Own.Texture, Own.Handle, Sampler, Far, ArrayIndex, None, sample_level{Real(0)}).first;
      if (!Custom)
        return Color;
      auto From = ir.GetInsertBlock();
      auto Custom = llvm::BasicBlock::Create(ctx.llvm, "border", Reducer);
      auto Join = llvm::BasicBlock::Create(ctx.llvm, "", Reducer);
      ir.CreateCondBr(ir.CreateICmpNE(Border, ir.getInt64(0)), Custom, Join);
      ir.SetInsertPoint(Custom);
      bool Integers = Tex.Texture.sample_type == Texture::sample_int || Tex.Texture.sample_type == Texture::sample_uint;
      Value *Value = BorderTexel(Border, Own.Range, Integers ? Tex.Texture.sample_type : Texture::sample_float);
      if (!Color->getType()->isVectorTy())
        Value = ir.CreateExtractElement(Value, uint64_t(0));
      ir.CreateBr(Join);
      ir.SetInsertPoint(Join);
      auto Merged = ir.CreatePHI(Color->getType(), 2);
      Merged->addIncoming(Color, From);
      Merged->addIncoming(Value, Custom);
      return Color = Merged;
    };
    bool Integer = Tex.Texture.sample_type != Texture::sample_float;
    bool Signed = Tex.Texture.sample_type == Texture::sample_int;
    auto IsMaximum = ir.CreateICmpEQ(
        Field(SM50_SAMPLER_METADATA_REDUCTION, SM50_SAMPLER_METADATA_REDUCTION_BITS),
        ir.getInt32(SM50_SAMPLER_REDUCTION_MAXIMUM)
    );
    auto Reduced = [&](Value *A, Value *B) -> Value * {
      if (!Integer)
        return ir.CreateSelect(IsMaximum, FMax(A, B), FMin(A, B));
      auto Less = Signed ? ir.CreateICmpSLT(A, B) : ir.CreateICmpULT(A, B);
      auto Greater = Signed ? ir.CreateICmpSGT(A, B) : ir.CreateICmpUGT(A, B);
      auto Splat = [&](Value *V) {
        auto Ty = dyn_cast<FixedVectorType>(Less->getType());
        return Ty ? ir.CreateVectorSplat(Ty->getNumElements(), V) : V;
      };
      return ir.CreateSelect(ir.CreateSelect(Splat(IsMaximum), Greater, Less), A, B);
    };

    Value *Result = nullptr;
    for (auto &[Mip, MipKept] : Levels) {
      // per axis, the two texels around the sample (or the one it is in), each with whether the filter weights it
      // above 0 and whether its address is the border's (7.18.6, 7.18.7, 7.18.8, 7.18.9)
      struct Texel {
        Value *Index, *Kept, *Outside;
      } Texels[3][2];
      for (unsigned Axis = 0; Axis < Dimension; Axis++) {
        auto N = Size(Own, Axis, Mip);
        auto Mode = AxisModes[Axis];
        auto Is = [&](SM50_SAMPLER_ADDRESS M) { return ir.CreateICmpEQ(Mode, ir.getInt32(M)); };
        auto U = ir.CreateExtractElement(Coord, Axis);
        auto Half = ir.CreateFMul(U, Real(0.5));
        // the range is reduced before the coordinate is scaled, so one far out keeps its fraction
        auto Ranged = ir.CreateSelect(
            Is(SM50_SAMPLER_ADDRESS_REPEAT), ir.CreateFSub(U, Floor(U)),
            ir.CreateSelect(
                Is(SM50_SAMPLER_ADDRESS_MIRROR),
                ir.CreateFMul(ir.CreateFSub(Half, air.CreateFPUnOp(AIRBuilder::trunc, Half)), Real(2)),
                FMin(FMax(U, Real(-10)), Real(10))
            )
        );
        auto Scaled = ir.CreateFSub(
            ir.CreateFAdd(
                ir.CreateFMul(Ranged, air.CreateConvertToFloat(N, Signedness::Unsigned)),
                Info.is_cube ? Real(0)
                : Offsets    ? air.CreateConvertToFloat(ir.CreateExtractElement(Reducer->getArg(8), Axis), Signedness::Signed)
                             : Real(Offset[Axis])
            ),
            ir.CreateSelect(Linear, Real(0.5), Real(0))
        );
        Scaled = Fixed(Scaled);
        auto Below = Floor(Scaled);
        auto Weighted = ir.CreateAnd(Linear, ir.CreateFCmpOGT(ir.CreateFSub(Scaled, Below), Real(0)));
        auto Left = air.CreateConvertToSigned(Below);
        auto End = ir.CreateSub(N, ir.getInt32(1));
        auto Inside = [&](Value *V) {
          return air.CreateIntBinOp(
              AIRBuilder::min, air.CreateIntBinOp(AIRBuilder::max, V, ir.getInt32(0), true), End, true
          );
        };
        auto Wrapped = [&](Value *V, Value *Period) {
          auto R = ir.CreateSRem(V, Period);
          return ir.CreateSelect(ir.CreateICmpSLT(R, ir.getInt32(0)), ir.CreateAdd(R, Period), R);
        };
        for (unsigned k = 0; k < 2; k++) {
          auto I = ir.CreateAdd(Left, ir.getInt32(k));
          auto Twice = Wrapped(I, ir.CreateShl(N, 1));
          Value *ByMode[SM50_SAMPLER_ADDRESS_COUNT] = {
              Inside(I),
              Inside(ir.CreateSelect(ir.CreateICmpSLT(I, ir.getInt32(0)), ir.CreateNot(I), I)),
              Wrapped(I, N),
              ir.CreateSelect(ir.CreateICmpSLT(Twice, N), Twice, ir.CreateSub(ir.CreateAdd(N, End), Twice)),
              Inside(I),
          };
          Value *Index = ByMode[0];
          for (unsigned m = 1; m < SM50_SAMPLER_ADDRESS_COUNT; m++)
            Index = ir.CreateSelect(Is(SM50_SAMPLER_ADDRESS(m)), ByMode[m], Index);
          Texels[Axis][k] = {
              Index, k ? Weighted : ir.getTrue(),
              ir.CreateAnd(Is(SM50_SAMPLER_ADDRESS_BORDER), ir.CreateICmpNE(Inside(I), I))
          };
        }
      }
      for (unsigned Corner = 0; Corner < (1u << Dimension); Corner++) {
        Value *Position = Constant::getNullValue(PositionTy);
        Value *Kept = MipKept, *Outside = ir.getFalse();
        for (unsigned Axis = 0; Axis < Dimension; Axis++) {
          auto &T = Texels[Axis][Corner >> Axis & 1];
          Position = PositionTy->isVectorTy() ? ir.CreateInsertElement(Position, T.Index, Axis) : T.Index;
          Kept = ir.CreateAnd(Kept, T.Kept);
          Outside = ir.CreateOr(Outside, T.Outside);
        }
        Value *Read = air.CreateRead(Own.Texture, Own.Handle, Position, ArrayIndex, Face, Mip).first;
        if (!Info.is_cube)
          Read = ir.CreateSelect(Outside, BorderColor(), Read);
        // the first texel of the first mip always has weight
        Result = Result ? ir.CreateSelect(Kept, Reduced(Result, Read), Result) : Read;
      }
    }
    ir.CreateRet(Result);
  }
  SmallVector<Value *, 9> Args = {
      Tex.Handle, Sampler, SamplerMetadata, Border && Custom ? Border : ir.getInt64(0),
      Custom ? Tex.Range : (Value *)ir.getInt64(0), Coord, ArrayIndex ? ArrayIndex : ir.getInt32(0), LOD
  };
  if (Offsets)
    Args.push_back(Offsets);
  Value *Result = ir.CreateCall(Reducer, Args);
  if (Tex.Texture.Unbound)
    Result = ir.CreateSelect(Tex.Texture.Unbound, Constant::getNullValue(Texel), Result);
  if (Derivatives)
    Result = ir.CreateSelect(Reduces, Result, Filtered.first);
  auto From = ir.GetInsertBlock();
  ir.CreateBr(Tail);
  ir.SetInsertPoint(Tail, Tail->begin());
  auto Merged = ir.CreatePHI(Filtered.first->getType(), 2);
  Merged->addIncoming(Filtered.first, Head);
  Merged->addIncoming(Result, From);
  return {Merged, Filtered.second};
}

std::pair<llvm::Value *, llvm::Value *>
Converter::SamplingResidency(
    const TextureResourceHandle &Tex, llvm::Value *Sampler, llvm::Value *SamplerMetadata, llvm::Value *Coord,
    llvm::Value *ArrayIndex, const int32_t Offset[3], std::pair<llvm::Value *, llvm::Value *> Sample,
    llvm::function_ref<std::pair<llvm::Value *, llvm::Value *>(llvm::Value *)> Read, llvm::Value *Level,
    llvm::Value *Bias, llvm::Value *MinLOD, llvm::Value *DDX, llvm::Value *DDY
) {
  using namespace llvm;
  using namespace llvm::air;
  auto Residency = Sample.second;
  if (!Tex.Range || !Residency)
    return Sample;
  bool Explicit = Level != nullptr, Implicit = !Explicit && !DDX;
  if (Implicit) {
    // derivatives must precede the lane-dependent residency branch (D3D11.3 16.8).
    DDX = air.CreateDerivative(Coord, false);
    DDY = air.CreateDerivative(Coord, true);
  }
  auto Head = ir.GetInsertBlock();
  auto Tail = ir.GetInsertPoint() == Head->end() ? llvm::BasicBlock::Create(ctx.llvm, "", Head->getParent())
                                                 : SplitBlock(Head, &*ir.GetInsertPoint());
  if (auto Branch = Head->getTerminator())
    Branch->eraseFromParent();
  auto Check = llvm::BasicBlock::Create(ctx.llvm, "sample_residency", Head->getParent(), Tail);
  ir.SetInsertPoint(Head);
  auto Metadata = ir.CreateLoad(ir.getInt64Ty(), ir.CreateConstGEP1_32(ir.getInt64Ty(), Tex.Range, 1));
  auto Writable = ir.CreateICmpNE(ir.CreateAnd(Metadata, SM50_TEXTURE_VIEW_METADATA_SPARSE_WRITE), ir.getInt64(0));
  ir.CreateCondBr(
      ir.CreateAnd(Writable, ir.CreateICmpNE(ir.CreateAnd(Residency, 1), ConstantInt::get(Residency->getType(), 0))),
      Check, Tail);

  ir.SetInsertPoint(Check);
  // what such a texture reports wrongly it also filters wrongly, when its status is asked for: with one mip, a
  // minified read gets the magnification filter (tests/d3d12/d3d12_sample_residency). a read that asks for no
  // status has the right texels; one that takes its derivatives itself has none in this branch
  auto Again = Implicit ? Sample.first : Read(Sampler).first;
  auto Last = air.CreateConvertToFloat(
      ir.CreateSub(air.CreateTextureQuery(Tex.Texture, Tex.Handle, Texture::num_mip_levels, ir.getInt32(0)),
                   ir.getInt32(1)),
      Signedness::Unsigned);
  Value *Safe = ir.CreateFCmpOLE(DecodeTextureMinLODClamp(Tex.Metadata), Last);
  if (!Explicit) {
    // a component bounds the isotropic footprint from below (D3D11.3 7.18.11). its binary exponent avoids log
    // approximation; one exponent lower also bounds upward rounding when gradients are scaled to texels.
    Level = ConstantFP::get(air.getFloatTy(), -std::numeric_limits<float>::infinity());
    auto &Info = AIRBuilder::getTextureInfo(Tex.Logical);
    if (!Info.is_cube) {
      auto Size = air.CreateConvertToFloat(TextureDimensions(Tex, ir.getInt32(0)), Signedness::Unsigned);
      Value *Largest = ConstantFP::get(air.getFloatTy(), 0);
      for (unsigned i = 0; i < cast<FixedVectorType>(DDX->getType())->getNumElements(); i++)
        for (auto D : {DDX, DDY})
          Largest =
              air.CreateFPBinOp(AIRBuilder::fmax, Largest,
                                air.CreateFPUnOp(AIRBuilder::fabs, ir.CreateFMul(ir.CreateExtractElement(D, i),
                                                                                 ir.CreateExtractElement(Size, i))));
      auto &Semantics = Largest->getType()->getFltSemantics();
      unsigned Fraction = APFloat::semanticsPrecision(Semantics) - 1;
      unsigned Exponent = Largest->getType()->getScalarSizeInBits() - Fraction - 1;
      auto Bits = ir.CreateBitCast(Largest, ir.getIntNTy(Largest->getType()->getScalarSizeInBits()));
      auto Field = ir.CreateAnd(ir.CreateLShr(Bits, Fraction), llvm::maskTrailingOnes<uint64_t>(Exponent));
      auto ExponentBias = 1 - APFloat::semanticsMinExponent(Semantics);
      Level = ir.CreateSelect(
          ir.CreateICmpEQ(Field, ConstantInt::get(Field->getType(), 0)), Level,
          air.CreateConvertToFloat(ir.CreateSub(Field, ConstantInt::get(Field->getType(), ExponentBias + 1))));
      Safe = ir.CreateAnd(
          Safe, ir.CreateFCmpOLT(Largest, ConstantFP::get(air.getFloatTy(), std::numeric_limits<float>::infinity())));
    }
    if (Bias)
      Level = ir.CreateFAdd(Level, Bias);
    Level = CalculateLOD(Tex, Sampler, SamplerMetadata, Coord, ir.CreateFSub(Level, DecodeSamplerBias(SamplerMetadata)),
                         true)
                .first;
    if (MinLOD) {
      Level = air.CreateFPBinOp(AIRBuilder::fmax, Level, MinLOD);
      Safe = ir.CreateAnd(Safe, ir.CreateFCmpOLE(MinLOD, Last));
    }
    // an anisotropic footprint cannot be replaced by a single isotropic sample without losing texels.
    auto Anisotropy = ir.CreateAnd(ir.CreateLShr(SamplerMetadata, SM50_SAMPLER_METADATA_ANISOTROPY),
                                   (1 << SM50_SAMPLER_METADATA_ANISOTROPY_BITS) - 1);
    Safe =
        ir.CreateAnd(Safe, ir.CreateAnd(ir.CreateICmpULE(Anisotropy, ir.getInt64(1)), ir.CreateFCmpOGE(Level, Last)));
    Safe = ir.CreateAnd(Safe, ir.CreateFCmpOGT(Last, ConstantFP::get(air.getFloatTy(), 0)));
  }
  // the probe of a texture of one mip is a magnified read: where the filters differ its texels are other ones
  auto Filter = [&](unsigned Shift) { return ir.CreateAnd(ir.CreateLShr(SamplerMetadata, Shift), 1); };
  Safe = ir.CreateAnd(
      Safe, ir.CreateOr(ir.CreateFCmpOGT(Last, ConstantFP::get(air.getFloatTy(), 0)),
                        ir.CreateICmpEQ(Filter(SM50_SAMPLER_METADATA_MIN_LINEAR), Filter(SM50_SAMPLER_METADATA_MAG_LINEAR))));
  auto Probe = llvm::BasicBlock::Create(ctx.llvm, "sample_last_mip", Head->getParent(), Tail);
  ir.CreateCondBr(Safe, Probe, Tail);
  ir.SetInsertPoint(Probe);
  auto Fixed = air.CreateSample(Tex.Texture, Tex.Handle, Sampler, Coord, ArrayIndex, Offset,
                                sample_level{air.CreateFPBinOp(AIRBuilder::fmin, Level, Last)})
                   .second;
  ir.CreateBr(Tail);
  ir.SetInsertPoint(Tail, Tail->begin());
  auto Value = ir.CreatePHI(Sample.first->getType(), 3);
  auto Result = ir.CreatePHI(Residency->getType(), 3);
  for (auto [Block, Texels, Status] : {std::tuple{Head, Sample.first, Residency},
                                       std::tuple{Check, Again, Residency}, std::tuple{Probe, Again, Fixed}}) {
    Value->addIncoming(Texels, Block);
    Result->addIncoming(Status, Block);
  }
  return {Value, Result};
}

std::pair<llvm::Value *, llvm::Value *>
Converter::Gather(
    const TextureResourceHandle &Tex, llvm::Value *Sampler, llvm::Value *SamplerMetadata, llvm::Value *Coord,
    llvm::Value *ArrayIndex, llvm::Value *Offset, llvm::Value *Component, llvm::Value *Reference, llvm::Value *Border
) {
  using namespace llvm;
  // immediate texel offsets span [-8, 7] (D3D11_COMMONSHADER_TEXEL_OFFSET_MAX_NEGATIVE/POSITIVE), as Metal's native
  // offset does; gather4_po honors the low 6 bits of each offset, signed (D3D11.3 22.4.4)
  constexpr int64_t ImmediateOffsetMin = -8, ImmediateOffsetMax = 7;
  constexpr unsigned ProgrammableOffsetBits = 6;
  auto OffsetTy = cast<FixedVectorType>(Offset->getType());
  auto Native = [](Constant *C) {
    auto I = dyn_cast_or_null<ConstantInt>(C);
    return I && I->getSExtValue() >= ImmediateOffsetMin && I->getSExtValue() <= ImmediateOffsetMax;
  };
  bool InRange = isa<Constant>(Offset);
  for (unsigned i = 0; InRange && i < OffsetTy->getNumElements(); i++)
    InRange = Native(cast<Constant>(Offset)->getAggregateElement(i));
  if (!InRange && OffsetTy->getNumElements() == 2) {
    auto Shift = ConstantInt::get(OffsetTy, OffsetTy->getScalarSizeInBits() - ProgrammableOffsetBits);
    auto Texels = air.CreateConvertToFloat(ir.CreateAShr(ir.CreateShl(Offset, Shift), Shift));
    auto Size = air.CreateConvertToFloat(
        ir.CreateShuffleVector(TextureDimensions(Tex, ir.getInt32(0)), {0, 1}), llvm::air::Signedness::Unsigned
    );
    Coord = ir.CreateFAdd(Coord, ir.CreateFDiv(Texels, Size));
    Offset = Constant::getNullValue(OffsetTy);
  }
  auto Read = [&] {
    return air.CreateGather(Tex.Texture, Tex.Handle, Sampler, Coord, ArrayIndex, Offset,
                            Component ? Component : ir.getInt32(0));
  };
  auto Gathered = Reference ? std::pair<llvm::Value *, llvm::Value *>{} : Read();
  if (Reference) {
    // Metal orders denormal texels, which go into a comparison as zeros (D3D11.3 22.4.3), so only a zero reference tells
    // them apart. it is every format's zero texel, so the texels themselves are compared with it
    Reference = air.getDenormToZero(Reference);
    auto Head = ir.GetInsertBlock();
    auto Tail = ir.GetInsertPoint() == Head->end() ? llvm::BasicBlock::Create(ctx.llvm, "", Head->getParent())
                                                   : SplitBlock(Head, &*ir.GetInsertPoint());
    if (auto Branch = Head->getTerminator())
      Branch->eraseFromParent();
    auto Exact = llvm::BasicBlock::Create(ctx.llvm, "gather_zero_reference", Head->getParent(), Tail);
    auto Native = llvm::BasicBlock::Create(ctx.llvm, "gather_compare", Head->getParent(), Tail);
    ir.SetInsertPoint(Head);
    ir.CreateCondBr(ir.CreateFCmpOEQ(Reference, ConstantFP::get(air.getFloatTy(), 0)), Exact, Native);
    ir.SetInsertPoint(Exact);
    auto [Texels, Status] = Read();
    llvm::Value *Results = PoisonValue::get(Texels->getType());
    for (unsigned i = 0; i < cast<FixedVectorType>(Texels->getType())->getNumElements(); i++) {
      auto Texel = air.getDenormToZero(ir.CreateExtractElement(Texels, i));
      Results = ir.CreateInsertElement(Results, SamplerCompare(SamplerMetadata, Reference, Texel), i);
    }
    // an unbound resource returns 0 (D3D11.3 22.4.3), and has no width
    auto Width = air.CreateTextureQuery(Tex.Texture, Tex.Handle, llvm::air::Texture::width, ir.getInt32(0));
    Results = ir.CreateSelect(ir.CreateICmpEQ(Width, ir.getInt32(0)), Constant::getNullValue(Results->getType()), Results);
    ir.CreateBr(Tail);
    ir.SetInsertPoint(Native);
    auto Compared = air.CreateGatherCompare(Tex.Texture, Tex.Handle, Sampler, Coord, ArrayIndex, Reference, Offset);
    ir.CreateBr(Tail);
    ir.SetInsertPoint(Tail, Tail->begin());
    auto Value = ir.CreatePHI(Texels->getType(), 2), Residency = ir.CreatePHI(Status->getType(), 2);
    Value->addIncoming(Results, Exact);
    Value->addIncoming(Compared.first, Native);
    Residency->addIncoming(Status, Exact);
    Residency->addIncoming(Compared.second, Native);
    Gathered = {Value, Residency};
  }
  auto [Value, Residency] = Gathered;
  // a comparison gathers the red of depth
  Value = CustomBorder(
      Tex, Sampler, Border, SamplerMetadata, Value,
      [&](llvm::Value *S) {
        return air.CreateGather(Tex.Texture, Tex.Handle, S, Coord, ArrayIndex, Offset, Component ? Component : ir.getInt32(0))
            .first;
      },
      Reference, Component
  );
  // the reference against the out-of-bounds 0
  llvm::Value *OutOfBounds = Constant::getNullValue(Value->getType());
  if (Reference)
    OutOfBounds = ir.CreateVectorSplat(
        cast<FixedVectorType>(Value->getType())->getNumElements(),
        SamplerCompare(SamplerMetadata, Reference, ConstantFP::get(air.getFloatTy(), 0))
    );
  // the view's first mip, the only one a gather reads, is gone when the min-LOD clamp reaches the next mip, or passes
  // the view's last one (D3D11.3 5.8.5): 1, or anything above 0 for a single-mip view
  auto Clamp = DecodeTextureMinLODClamp(Tex.Metadata);
  auto LastMip = air.CreateConvertToFloat(
      ir.CreateSub(air.CreateTextureQuery(Tex.Texture, Tex.Handle, llvm::air::Texture::num_mip_levels, ir.getInt32(0)), ir.getInt32(1)),
      llvm::air::Signedness::Unsigned
  );
  auto Removed = ir.CreateOr(
      ir.CreateFCmpOGE(Clamp, ConstantFP::get(air.getFloatTy(), 1)), ir.CreateFCmpOGT(Clamp, LastMip)
  );
  return {ir.CreateSelect(Removed, OutOfBounds, Value), Residency};
}

llvm::Value *
Converter::SamplerCompare(llvm::Value *SamplerMetadata, llvm::Value *Reference, llvm::Value *Texel) {
  // WMTCompareFunction's bits are less, equal, greater, and a function passes an outcome when it has all of its bits.
  // an unordered (NaN) outcome counts as less and greater, so only NotEqual and Always pass it, as IEEE comparison does
  auto Outcome = ir.CreateSelect(
      ir.CreateFCmpOLT(Reference, Texel), ir.getInt32(1),
      ir.CreateSelect(
          ir.CreateFCmpOEQ(Reference, Texel), ir.getInt32(2),
          ir.CreateSelect(ir.CreateFCmpOGT(Reference, Texel), ir.getInt32(4), ir.getInt32(5))
      )
  );
  auto Function = ir.CreateTrunc(ir.CreateLShr(SamplerMetadata, SM50_SAMPLER_METADATA_COMPARE), air.getIntTy());
  return air.CreateConvertToFloat(
      ir.CreateZExt(ir.CreateICmpEQ(ir.CreateAnd(Function, Outcome), Outcome), air.getIntTy()),
      llvm::air::Signedness::Unsigned
  );
}

llvm::Value *
Converter::ComparePointAtZero(
    const TextureResourceHandle &Tex, llvm::Value *SamplerMetadata, llvm::Value *Reference, llvm::Value *Value,
    llvm::function_ref<llvm::Value *()> Read
) {
  using namespace llvm;
  if (Value->getType()->isVectorTy() || air.noComparePointZero())
    return Value;
  // CompareReference leaves a zero only for Equal and NotEqual, which no reference makes Metal flush a denormal texel
  // for (D3D11.3 22.4.3). a point read has one texel, which is compared here
  auto Filters = ir.CreateAnd(
      SamplerMetadata, (1ull << SM50_SAMPLER_METADATA_MIN_LINEAR) | (1ull << SM50_SAMPLER_METADATA_MAG_LINEAR)
  );
  auto Head = ir.GetInsertBlock();
  auto Tail = ir.GetInsertPoint() == Head->end() ? llvm::BasicBlock::Create(ctx.llvm, "", Head->getParent())
                                                 : SplitBlock(Head, &*ir.GetInsertPoint());
  if (auto Branch = Head->getTerminator())
    Branch->eraseFromParent();
  auto Exact = llvm::BasicBlock::Create(ctx.llvm, "sample_compare_zero", Head->getParent(), Tail);
  ir.SetInsertPoint(Head);
  ir.CreateCondBr(
      ir.CreateAnd(
          ir.CreateFCmpOEQ(Reference, ConstantFP::get(air.getFloatTy(), 0)), ir.CreateICmpEQ(Filters, ir.getInt64(0))
      ),
      Exact, Tail
  );
  ir.SetInsertPoint(Exact);
  auto Compared = SamplerCompare(SamplerMetadata, Reference, air.getDenormToZero(Read()));
  // an unbound resource returns 0 (D3D11.3 22.4.3), and has no width
  auto Width = air.CreateTextureQuery(Tex.Texture, Tex.Handle, llvm::air::Texture::width, ir.getInt32(0));
  Compared = ir.CreateSelect(ir.CreateICmpEQ(Width, ir.getInt32(0)), Constant::getNullValue(Compared->getType()), Compared);
  auto Last = ir.GetInsertBlock();
  ir.CreateBr(Tail);
  ir.SetInsertPoint(Tail, Tail->begin());
  auto Result = ir.CreatePHI(Value->getType(), 2);
  Result->addIncoming(Value, Head);
  Result->addIncoming(Compared, Last);
  return Result;
}

llvm::Value *
Converter::CompareReference(llvm::Value *SamplerMetadata, llvm::Value *Reference) {
  // a comparison takes denormal texels and references as zeros (D3D11.3 22.4.3), where Metal orders them. beside the
  // largest denormal such a texel compares as less or equal, and as greater or equal beside its negation: a function
  // that passes those outcomes as it passes equal gets D3D's result from that reference. Equal and NotEqual get zero
  using namespace llvm;
  auto Largest = APFloat::getSmallestNormalized(APFloat::IEEEsingle());
  Largest.next(true);
  auto Flushed = air.getDenormToZero(Reference);
  auto Function = ir.CreateTrunc(ir.CreateLShr(SamplerMetadata, SM50_SAMPLER_METADATA_COMPARE), ir.getInt32Ty());
  auto Passes = [&](unsigned Outcome) { return ir.CreateICmpNE(ir.CreateAnd(Function, Outcome), ir.getInt32(0)); };
  auto Equal = Passes(2);
  auto Nearest = ir.CreateSelect(
      ir.CreateICmpEQ(Equal, Passes(4)), ConstantFP::get(ir.getFloatTy(), Largest),
      ir.CreateSelect(ir.CreateICmpEQ(Equal, Passes(1)), ConstantFP::get(ir.getFloatTy(), neg(Largest)), Flushed)
  );
  return ir.CreateSelect(ir.CreateFCmpOEQ(Flushed, ConstantFP::get(ir.getFloatTy(), 0)), Nearest, Reference);
}

llvm::Value *
Converter::BorderTexel(llvm::Value *Border, llvm::Value *Range, llvm::air::Texture::SampleType Type) {
  using namespace llvm;
  using namespace llvm::air;
  auto TyBorder = StructType::get(ctx.llvm, {air.getSamplerHandleType(), ir.getInt64Ty(), air.getFloatTy(4)});
  auto Ptr = ir.CreateIntToPtr(Border, TyBorder->getPointerTo(2));
  auto Raw = ir.CreateLoad(TyBorder->getElementType(2), ir.CreateStructGEP(TyBorder, Ptr, 2));
  auto Bits = ir.CreateBitCast(Raw, air.getIntTy(4));
  auto IntegerColor =
      ir.CreateICmpNE(ir.CreateLoad(ir.getInt64Ty(), ir.CreateStructGEP(TyBorder, Ptr, 1)), ir.getInt64(0));
  auto Bounds = ir.CreateLoad(air.getFloatTy(2), ir.CreatePointerCast(Range, air.getFloatTy(2)->getPointerTo(2)));
  auto Bound = [&](uint64_t i) { return ir.CreateVectorSplat(4, ir.CreateExtractElement(Bounds, i)); };
  auto Clamped = air.CreateFPBinOp(
      AIRBuilder::fmin,
      air.CreateFPBinOp(
          AIRBuilder::fmax, ir.CreateSelect(IntegerColor, air.CreateConvertToFloat(Bits, Signedness::Unsigned), Raw),
          Bound(0)
      ),
      Bound(1)
  );
  if (Type == Texture::sample_float)
    return Clamped;
  return ir.CreateSelect(
      IntegerColor, Bits,
      Type == Texture::sample_int ? air.CreateConvertToSigned(Clamped) : air.CreateConvertToUnsigned(Clamped)
  );
}

llvm::Value *
Converter::CustomBorder(
    const TextureResourceHandle &Tex, llvm::Value *Sampler, llvm::Value *Border, llvm::Value *SamplerMetadata,
    llvm::Value *Value, const std::function<llvm::Value *(llvm::Value *)> &Read, llvm::Value *Reference,
    llvm::Value *Component
) {
  using namespace llvm;
  using namespace llvm::air;
  // D3D's cubes ignore address modes
  if (!Border || air.noCustomBorder() || !Tex.Range || AIRBuilder::getTextureInfo(Tex.Logical).is_cube)
    return Value;
  // only samplers with a border pay for it
  auto Head = ir.GetInsertBlock();
  auto Tail = ir.GetInsertPoint() == Head->end() ? llvm::BasicBlock::Create(ctx.llvm, "", Head->getParent())
                                                 : SplitBlock(Head, &*ir.GetInsertPoint());
  if (auto Branch = Head->getTerminator())
    Branch->eraseFromParent();
  auto Custom = llvm::BasicBlock::Create(ctx.llvm, "custom_border", Head->getParent(), Tail);
  ir.SetInsertPoint(Head);
  ir.CreateCondBr(ir.CreateICmpNE(Border, ir.getInt64(0)), Custom, Tail);

  ir.SetInsertPoint(Custom);
  auto TyBorder = StructType::get(ctx.llvm, {air.getSamplerHandleType(), ir.getInt64Ty(), air.getFloatTy(4)});
  auto White = ir.CreateLoad(
      TyBorder->getElementType(0), ir.CreateStructGEP(TyBorder, ir.CreateIntToPtr(Border, TyBorder->getPointerTo(2)), 0)
  );
  auto Integer = Tex.Texture.sample_type != Texture::sample_float && !Reference;
  auto Color = BorderTexel(Border, Tex.Range, Integer ? Tex.Texture.sample_type : Texture::sample_float);

  // per channel, the white and black reads differ by the border's weight
  auto Black = Reference ? Read(Sampler) : Value;
  auto Weight = Integer ? ir.CreateSub(Read(White), Black) : ir.CreateFSub(Read(White), Black);
  auto Splat = [&](llvm::Value *S) {
    auto Ty = dyn_cast<FixedVectorType>(Weight->getType());
    return Ty ? ir.CreateVectorSplat(Ty->getNumElements(), S) : S;
  };
  llvm::Value *Fixed;
  if (Reference) {
    // the border's weight moves from the comparison with Metal's 0 to the one with the color's red, the reference
    // clamped as the color is
    auto Range = ir.CreateLoad(air.getFloatTy(2), ir.CreatePointerCast(Tex.Range, air.getFloatTy(2)->getPointerTo(2)));
    auto Clamped = air.CreateFPBinOp(
        AIRBuilder::fmin, air.CreateFPBinOp(AIRBuilder::fmax, Reference, ir.CreateExtractElement(Range, uint64_t(0))),
        ir.CreateExtractElement(Range, 1)
    );
    auto Change = ir.CreateFSub(
        SamplerCompare(SamplerMetadata, Clamped, ir.CreateExtractElement(Color, uint64_t(0))),
        SamplerCompare(SamplerMetadata, Clamped, ConstantFP::get(air.getFloatTy(), 0))
    );
    Fixed = ir.CreateFAdd(Value, ir.CreateFMul(Weight, Splat(Change)));
  } else {
    // a gather reads one channel of each texel, a depth texture its red
    llvm::Value *Channel = Color;
    if (Component || !Weight->getType()->isVectorTy())
      Channel = Splat(ir.CreateExtractElement(Color, Component ? Component : ir.getInt32(0)));
    Fixed = Integer ? ir.CreateAdd(Value, ir.CreateMul(Weight, Channel))
                    : ir.CreateFAdd(Value, ir.CreateFMul(Weight, Channel));
  }
  auto From = ir.GetInsertBlock();
  ir.CreateBr(Tail);

  ir.SetInsertPoint(Tail, Tail->begin());
  auto Result = ir.CreatePHI(Value->getType(), 2);
  Result->addIncoming(Value, Head);
  Result->addIncoming(Fixed, From);
  return Result;
}

void
Converter::operator()(const InstResourceInfo &resinfo) {
  auto Tex = LoadTexture(resinfo.src_resource);
  if (!Tex || Tex->Logical == llvm::air::Texture::texture_buffer)
    return;

  auto Value = TextureDimensions(*Tex, LoadOperand(resinfo.src_mip_level, kMaskComponentX));
  if (resinfo.modifier != InstResourceInfo::M::uint)
    Value = air.CreateConvertToFloat(Value);
  // rcp inverts the sizes the texture has, not the array size, the mip count or the missing ones (D3D11.3 22.4.14)
  if (resinfo.modifier == InstResourceInfo::M::rcp) {
    auto Rcp = ir.CreateFDiv(llvm::ConstantFP::get(air.getFloatTy(4), 1.0), Value);
    for (unsigned i = 0; i < SizeDimension(Tex->Logical); i++)
      Value = ir.CreateInsertElement(Value, ir.CreateExtractElement(Rcp, i), i);
  }

  StoreOperand(resinfo.dst, MaskSwizzle(Value, GetMask(resinfo.dst), Tex->Swizzle));
}

void
Converter::operator()(const InstSampleInfo &sample) {
  using namespace llvm::air;

  std::optional<TextureResourceHandle> Tex =
      sample.src ? LoadTexture(sample.src.value()) : std::nullopt;

  llvm::Value *SampleCount = nullptr;

  if (!Tex) {
    if (sample.src.has_value()) {
      SampleCount = ir.getInt32(0);
    } else {
      SampleCount = air.CreateD3DSampleCount();
    }
  } else {
    SampleCount = air.CreateTextureQuery(Tex->Texture, Tex->Handle, Texture::num_samples, ir.getInt32(0));
  }

  if (!sample.uint_result) {
    SampleCount = air.CreateConvertToFloat(SampleCount);
  }

  llvm::Value *ValueVec4 = llvm::ConstantAggregateZero::get(sample.uint_result ? air.getIntTy(4) : air.getFloatTy(4));
  ValueVec4 = ir.CreateInsertElement(ValueVec4, SampleCount, (uint64_t)0);

  StoreOperand(sample.dst, MaskSwizzle(ValueVec4, GetMask(sample.dst), sample.read_swizzle));
}

void
Converter::operator()(const InstSamplePos &sample) {
  using namespace llvm::air;

  std::optional<TextureResourceHandle> Tex =
      sample.src ? LoadTexture(sample.src.value()) : std::nullopt;

  llvm::Value *Index = LoadOperand(sample.src_sample_index, kMaskComponentX);

  llvm::Value *ValueVec4 = llvm::ConstantAggregateZero::get(air.getFloatTy(2));
  llvm::Value *Pos =
      Tex          ? TextureSamplePos(
                         *Tex, air.CreateTextureQuery(Tex->Texture, Tex->Handle, Texture::num_samples, ir.getInt32(0)),
                         Index
                     )
      : sample.src ? air.CreateSamplePos(ir.getInt32(0), Index)
                   : air.CreateRasterizerSamplePos(air.MetalSampleIndex(Index));
  ValueVec4 = ir.CreateShuffleVector(Pos, ValueVec4, {0, 1, 2, 3});

  StoreOperand(sample.dst, MaskSwizzle(ValueVec4, GetMask(sample.dst), sample.read_swizzle));
}

void
Converter::operator()(const InstBufferInfo &bufinfo) {
  auto Buf = LoadBuffer(bufinfo.src);

  llvm::Value *Value = ir.getInt32(0);

  if (Buf && Buf->Metadata) {
    Value = DecodeRawBufferByteLength(Buf->Metadata);
    if (Buf->StructureStride) {
      Value = ir.CreateUDiv(Value, ir.getInt32(Buf->StructureStride));
    }
  } else if (auto Tex = LoadTexture(bufinfo.src); Tex) {
    Value = DecodeTextureBufferElement(Tex->Metadata);
  }

  StoreOperand(bufinfo.dst, Value);
}

void
Converter::LoadBufferWords(
    BufferResourceHandle &Buf, llvm::Value *Index, const DstOperand &Dst, const std::optional<DstOperand> &Feedback,
    llvm::Value *Within
) {
  mask_t Mask = GetMask(Dst), Words = MemoryAccessMask(Mask, Buf.Swizzle);
  llvm::Value *Residency = ir.getInt32(0);
  auto At = [&](unsigned Word, llvm::Value *Index) {
    return ir.CreateAdd(Index, llvm::ConstantInt::get(Index->getType(), Word));
  };
  auto Space = cast<llvm::PointerType>(Buf.Pointer->getType())->getAddressSpace();
  unsigned FirstWord = Words ? std::countr_zero(Words) : 0;
  unsigned LastWord = Words ? llvm::Log2_32(Words) : 0;
  unsigned SpanWords = Words ? (LastWord - FirstWord + 1) : 0;
  bool ContiguousVec = !Buf.GlobalCoherent && !Feedback && Space != 3 && SpanWords >= 2 &&
                       Words == (llvm::maskTrailingOnes<uint32_t>(SpanWords) << FirstWord);
  auto LoadVecWords = [&](llvm::Value *Idx) {
    auto VecTy = llvm::FixedVectorType::get(ir.getInt32Ty(), SpanWords);
    auto Ptr0 = CreateGEPInt32WithBoundCheck(Buf, At(FirstWord, Idx), true);
    auto Loaded = ir.CreateAlignedLoad(VecTy, ir.CreatePointerCast(Ptr0, VecTy->getPointerTo(Space)), llvm::Align(4));
    llvm::Value *ValueVec = llvm::PoisonValue::get(air.getIntTy(4));
    for (unsigned c = 0; c < SpanWords; c++)
      ValueVec = ir.CreateInsertElement(ValueVec, ir.CreateExtractElement(Loaded, c), FirstWord + c);
    return ValueVec;
  };
  if (Within) {
    llvm::Value *ValueVec = ContiguousVec ? LoadVecWords(Index) : [&] {
      llvm::Value *V = llvm::PoisonValue::get(air.getIntTy(4));
      for (auto [DstComp, _] : EnumerateComponents(Words))
        V = ir.CreateInsertElement(
            V, LoadBufferValue(Buf, ir.getInt32Ty(), CreateGEPInt32WithBoundCheck(Buf, At(DstComp, Index), true), true),
            DstComp
        );
      return V;
    }();
    auto Value = ir.CreateSelect(Within, ValueVec, llvm::Constant::getNullValue(ValueVec->getType()));
    return StoreOperand(Dst, MaskSwizzle(Value, Mask, Buf.Swizzle));
  }
  if (auto Comp = ComponentFromScalarMask(Mask, Buf.Swizzle); Comp >= 0) {
    auto Ptr = CreateGEPInt32WithBoundCheck(Buf, At(Comp, Index));
    if (Feedback)
      StoreFeedback(Feedback, BufferResidency(Ptr));
    return StoreOperand(Dst, MaskSwizzle(LoadBufferValue(Buf, ir.getInt32Ty(), Ptr), Mask));
  }
  if (Buf.Bounds() && !Buf.StructureStride && ContiguousVec) {
    auto TotalDwords = ir.CreateLShr(DecodeRawBufferByteLength(Buf.Metadata), 2);
    auto AllIn = ir.CreateICmpULE(
        ir.CreateAdd(ir.CreateZExt(Index, ir.getInt64Ty()), ir.getInt64(FirstWord + SpanWords)),
        ir.CreateZExt(TotalDwords, ir.getInt64Ty())
    );
    auto Head = ir.GetInsertBlock();
    auto Fast = llvm::BasicBlock::Create(air.getContext(), "load_vec", Head->getParent());
    auto Slow = llvm::BasicBlock::Create(air.getContext(), "load_oob", Head->getParent());
    auto Join = llvm::BasicBlock::Create(air.getContext(), "load_join", Head->getParent());
    ir.CreateCondBr(AllIn, Fast, Slow);
    ir.SetInsertPoint(Fast);
    auto FastVal = LoadVecWords(Index);
    auto FastEnd = ir.GetInsertBlock();
    ir.CreateBr(Join);
    ir.SetInsertPoint(Slow);
    llvm::Value *SlowVal = llvm::PoisonValue::get(air.getIntTy(4));
    for (auto [DstComp, _] : EnumerateComponents(Words)) {
      auto Ptr = CreateGEPInt32WithBoundCheck(Buf, At(DstComp, Index), false);
      SlowVal = ir.CreateInsertElement(SlowVal, LoadBufferValue(Buf, ir.getInt32Ty(), Ptr, false), DstComp);
    }
    auto SlowEnd = ir.GetInsertBlock();
    ir.CreateBr(Join);
    ir.SetInsertPoint(Join);
    auto Phi = ir.CreatePHI(air.getIntTy(4), 2);
    Phi->addIncoming(FastVal, FastEnd);
    Phi->addIncoming(SlowVal, SlowEnd);
    return StoreOperand(Dst, MaskSwizzle(Phi, Mask, Buf.Swizzle));
  }
  auto Last = Feedback ? nullptr : At(llvm::Log2_32(Words), Index);
  auto ValueVec = LoadBufferUnits(Buf, Index, Last, sizeof(uint32_t), [&](llvm::Value *Index, bool Inside) {
    if ((Inside || !Buf.Bounds()) && ContiguousVec)
      return LoadVecWords(Index);
    llvm::Value *ValueVec = llvm::PoisonValue::get(air.getIntTy(4));
    for (auto [DstComp, _] : EnumerateComponents(Words)) {
      auto Ptr = CreateGEPInt32WithBoundCheck(Buf, At(DstComp, Index), Inside);
      if (Feedback)
        Residency = ir.CreateOr(Residency, BufferResidency(Ptr));
      ValueVec = ir.CreateInsertElement(ValueVec, LoadBufferValue(Buf, ir.getInt32Ty(), Ptr, Inside), DstComp);
    }
    return ValueVec;
  });
  StoreOperand(Dst, MaskSwizzle(ValueVec, Mask, Buf.Swizzle));
  StoreFeedback(Feedback, Residency);
}

void
Converter::operator()(const InstLoadRaw &load) {
  if (auto Buf = LoadBuffer(load.src))
    LoadBufferWords(*Buf, ir.CreateLShr(LoadOperand(load.src_byte_offset, kMaskComponentX), 2), load.dst, load.feedback);
}

void
Converter::operator()(const InstLoadStructured &load) {
  auto Buf = LoadBuffer(load.src);
  if (!Buf)
    return;
  auto Element = LoadOperand(load.src_address, kMaskComponentX);
  auto Inner = LoadOperand(load.src_byte_offset, kMaskComponentX);
  // a load that a constant offset keeps inside its element is inside a bounded view where its element is (an offset
  // past the element is undefined, D3D11.3 22.4.12): one compare of the element index for every word, and the address
  // in 32 bits, which an element below the count of a view of 32-bit length keeps from wrapping. a view without bounds
  // may pass 4 GB and keeps the 64-bit address
  auto Words = MemoryAccessMask(GetMask(load.dst), Buf->Swizzle);
  if (auto Fixed = dyn_cast<llvm::ConstantInt>(Inner);
      Fixed && !load.feedback && Words && Buf->Bounds() &&
      Fixed->getZExtValue() + 4 * (llvm::Log2_32(Words) + 1) <= Buf->StructureStride) {
    auto At = ir.CreateLShr(ir.CreateAdd(ir.CreateMul(Element, ir.getInt32(Buf->StructureStride)), Fixed), 2);
    auto Within = ir.CreateICmpULT(
        Element, ir.CreateUDiv(DecodeRawBufferByteLength(Buf->Metadata), ir.getInt32(Buf->StructureStride))
    );
    At = ir.CreateSelect(Within, At, ir.getInt32(0));
    return LoadBufferWords(*Buf, ir.CreateZExt(At, ir.getInt64Ty()), load.dst, load.feedback, Within);
  }
  // in 64 bits: an element index scaled by the stride can wrap 32 and pass the bounds check
  auto IndexStruct = ir.CreateMul(ir.getInt64(Buf->StructureStride >> 2), ir.CreateZExt(Element, ir.getInt64Ty()));
  auto Offset = ir.CreateZExt(ir.CreateLShr(Inner, 2), ir.getInt64Ty());
  LoadBufferWords(*Buf, ir.CreateAdd(IndexStruct, Offset), load.dst, load.feedback);
}

void
Converter::operator()(const InstStoreRaw &store) {
  using namespace llvm::air;

  auto Buf = LoadBuffer(store.dst);
  if (!Buf)
    return;
  switch (Buf->Mask) {
  case 0b1:
  case 0b11:
  case 0b111:
  case 0b1111:
    break;
  default:
    return;
  }

  bool Volatile = cast<llvm::PointerType>(Buf->Pointer->getType())->getAddressSpace() == 3;
  if (air.DiscardWrites && !Volatile)
    return;

  auto Index = ir.CreateLShr(LoadOperand(store.dst_byte_offset, kMaskComponentX), 2);

  auto Value = LoadOperand(store.src, Buf->Mask);
  unsigned Span = std::popcount(Buf->Mask);
  auto Space = cast<llvm::PointerType>(Buf->Pointer->getType())->getAddressSpace();
  if (!Volatile && !Buf->GlobalCoherent && Span >= 2) {
    auto EmitVec = [&](llvm::Value *BaseIdx) {
      auto VecTy = llvm::FixedVectorType::get(ir.getInt32Ty(), Span);
      llvm::Value *Vec = llvm::UndefValue::get(VecTy);
      for (unsigned i = 0; i < Span; i++)
        Vec = ir.CreateInsertElement(Vec, ExtractElement(Value, i), i);
      auto Ptr0 = ir.CreateGEP(ir.getInt32Ty(), ir.CreatePointerCast(Buf->Pointer, ir.getInt32Ty()->getPointerTo(Space)), {BaseIdx});
      ir.CreateAlignedStore(Vec, ir.CreatePointerCast(Ptr0, VecTy->getPointerTo(Space)), llvm::Align(4));
    };
    if (!Buf->Bounds()) {
      EmitVec(Index);
      return;
    }
    auto TotalDwords = ir.CreateLShr(DecodeRawBufferByteLength(Buf->Metadata), 2);
    auto AllIn = ir.CreateICmpULE(
        ir.CreateAdd(ir.CreateZExt(Index, ir.getInt64Ty()), ir.getInt64(Span)),
        ir.CreateZExt(TotalDwords, ir.getInt64Ty())
    );
    auto Head = ir.GetInsertBlock();
    auto Fast = llvm::BasicBlock::Create(air.getContext(), "store_vec", Head->getParent());
    auto Slow = llvm::BasicBlock::Create(air.getContext(), "store_oob", Head->getParent());
    auto Join = llvm::BasicBlock::Create(air.getContext(), "store_join", Head->getParent());
    ir.CreateCondBr(AllIn, Fast, Slow);
    ir.SetInsertPoint(Fast);
    EmitVec(Index);
    ir.CreateBr(Join);
    ir.SetInsertPoint(Slow);
    for (auto [DstComp, _] : EnumerateComponents(Buf->Mask)) {
      auto Ptr = CreateGEPInt32WithBoundCheck(Buf.value(), ir.CreateAdd(Index, llvm::ConstantInt::get(Index->getType(), DstComp)));
      ir.CreateStore(ExtractElement(Value, DstComp), Ptr, false);
    }
    ir.CreateBr(Join);
    ir.SetInsertPoint(Join);
    return;
  }

  for (auto [DstComp, _] : EnumerateComponents(Buf->Mask)) {
    auto Ptr = CreateGEPInt32WithBoundCheck(Buf.value(), ir.CreateAdd(Index, llvm::ConstantInt::get(Index->getType(), DstComp)));
    if (Buf->GlobalCoherent)
      air.CreateDeviceCoherentStore(ExtractElement(Value, DstComp), Ptr);
    else
      ir.CreateStore(ExtractElement(Value, DstComp), Ptr, Volatile);
  }
}

void
Converter::operator()(const InstStoreStructured &store) {
  using namespace llvm::air;

  auto Buf = LoadBuffer(store.dst);
  if (!Buf)
    return;
  switch (Buf->Mask) {
  case 0b1:
  case 0b11:
  case 0b111:
  case 0b1111:
    break;
  default:
    return;
  }

  bool Volatile = cast<llvm::PointerType>(Buf->Pointer->getType())->getAddressSpace() == 3;
  if (air.DiscardWrites && !Volatile)
    return;

  auto Element = LoadOperand(store.dst_address, kMaskComponentX);
  auto Inner = LoadOperand(store.dst_byte_offset, kMaskComponentX);
  auto Value = LoadOperand(store.src, Buf->Mask);
  unsigned Span = std::popcount(Buf->Mask);
  auto Space = cast<llvm::PointerType>(Buf->Pointer->getType())->getAddressSpace();
  if (!Volatile && !Buf->GlobalCoherent && Span >= 2) {
    auto EmitVec = [&](llvm::Value *BaseIdx) {
      auto VecTy = llvm::FixedVectorType::get(ir.getInt32Ty(), Span);
      llvm::Value *Vec = llvm::UndefValue::get(VecTy);
      for (unsigned i = 0; i < Span; i++)
        Vec = ir.CreateInsertElement(Vec, ExtractElement(Value, i), i);
      auto Ptr0 = ir.CreateGEP(ir.getInt32Ty(), ir.CreatePointerCast(Buf->Pointer, ir.getInt32Ty()->getPointerTo(Space)), {BaseIdx});
      ir.CreateAlignedStore(Vec, ir.CreatePointerCast(Ptr0, VecTy->getPointerTo(Space)), llvm::Align(4));
    };
    if (!Buf->Bounds()) {
      auto IndexStruct = ir.CreateMul(ir.getInt64(Buf->StructureStride >> 2), ir.CreateZExt(Element, ir.getInt64Ty()));
      auto Index = ir.CreateAdd(IndexStruct, ir.CreateZExt(ir.CreateLShr(Inner, 2), ir.getInt64Ty()));
      EmitVec(Index);
      return;
    }
    if (auto Fixed = dyn_cast<llvm::ConstantInt>(Inner);
        Fixed && Fixed->getZExtValue() + 4 * Span <= Buf->StructureStride) {
      auto At = ir.CreateLShr(ir.CreateAdd(ir.CreateMul(Element, ir.getInt32(Buf->StructureStride)), Fixed), 2);
      auto Within = ir.CreateICmpULT(
          Element, ir.CreateUDiv(DecodeRawBufferByteLength(Buf->Metadata), ir.getInt32(Buf->StructureStride))
      );
      auto Head = ir.GetInsertBlock();
      auto Body = llvm::BasicBlock::Create(air.getContext(), "store_vec", Head->getParent());
      auto Join = llvm::BasicBlock::Create(air.getContext(), "store_join", Head->getParent());
      ir.CreateCondBr(Within, Body, Join);
      ir.SetInsertPoint(Body);
      EmitVec(ir.CreateZExt(At, ir.getInt64Ty()));
      ir.CreateBr(Join);
      ir.SetInsertPoint(Join);
      return;
    }
  }

  // in 64 bits: an element index scaled by the stride can wrap 32 and pass the bounds check
  auto IndexStruct = ir.CreateMul(ir.getInt64(Buf->StructureStride >> 2), ir.CreateZExt(Element, ir.getInt64Ty()));
  auto Index = ir.CreateAdd(IndexStruct, ir.CreateZExt(ir.CreateLShr(Inner, 2), ir.getInt64Ty()));

  for (auto [DstComp, _] : EnumerateComponents(Buf->Mask)) {
    auto Ptr = CreateGEPInt32WithBoundCheck(Buf.value(), ir.CreateAdd(Index, llvm::ConstantInt::get(Index->getType(), DstComp)));
    if (Buf->GlobalCoherent)
      air.CreateDeviceCoherentStore(ExtractElement(Value, DstComp), Ptr);
    else
      ir.CreateStore(ExtractElement(Value, DstComp), Ptr, Volatile);
  }
}

llvm::Value *
Converter::LoadAtomicOpAddress(const AtomicBufferResourceHandle &Handle, const SrcOperand &Address) {
  if (Handle.StructureStride > 0) {
    auto Address2D = LoadOperand(Address, kMaskVecXY);
    // in 64 bits, as for structured loads and stores
    return ir.CreateLShr(
        ir.CreateAdd(
            ir.CreateMul(ir.getInt64(Handle.StructureStride), ir.CreateZExt(ExtractElement(Address2D, 0), ir.getInt64Ty())),
            ir.CreateZExt(ExtractElement(Address2D, 1), ir.getInt64Ty())
        ),
        2
    );
  }
  auto Address1D = LoadOperand(Address, kMaskComponentX);
  return ir.CreateLShr(Address1D, 2);
}

void
Converter::operator()(const InstAtomicBinOp &atomic) {
  using namespace llvm;
  using namespace llvm::air;

  AtomicRMWInst::BinOp Op;

  switch (atomic.op) {
  case AtomicBinaryOp::And:
    Op = AtomicRMWInst::And;
    break;
  case AtomicBinaryOp::Or:
    Op = AtomicRMWInst::Or;
    break;
  case AtomicBinaryOp::Xor:
    Op = AtomicRMWInst::Xor;
    break;
  case AtomicBinaryOp::Add:
    Op = AtomicRMWInst::Add;
    break;
  case AtomicBinaryOp::IMax:
    Op = AtomicRMWInst::Max;
    break;
  case AtomicBinaryOp::IMin:
    Op = AtomicRMWInst::Min;
    break;
  case AtomicBinaryOp::UMax:
    Op = AtomicRMWInst::UMax;
    break;
  case AtomicBinaryOp::UMin:
    Op = AtomicRMWInst::UMin;
    break;
  case AtomicBinaryOp::Xchg:
    Op = AtomicRMWInst::Xchg;
    break;
  }

  auto Buf = LoadBuffer(atomic.dst);

  if (Buf) {
    auto IntPtrOffset = LoadAtomicOpAddress(Buf.value(), atomic.dst_address);
    auto Ptr = CreateGEPInt32WithBoundCheck(Buf.value(), IntPtrOffset);
    auto Value = air.CreateAtomicRMW(Op, Ptr, LoadOperand(atomic.src, kMaskComponentX));
    StoreOperand(atomic.dst_original, Value);
    return;
  }

  auto Tex = LoadTexture(atomic.dst);

  if (Tex) {
    const int32_t NoOffset[3] = {};
    auto [Address, ArrayIndex] = TexelAddress(*Tex, LoadOperand(atomic.dst_address, kMaskAll), NoOffset, nullptr);
    auto Value =
        air.CreateAtomicRMW(Tex->Texture, Tex->Handle, Op, Address, LoadOperand(atomic.src, kMaskAll), ArrayIndex);
    StoreOperand(atomic.dst_original, Value);
    return;
  }
}

void
Converter::operator()(const InstAtomicImmCmpExchange &atomic) {
  using namespace llvm;
  using namespace llvm::air;

  auto Buf = LoadBuffer(atomic.dst_resource);

  if (Buf) {
    auto IntPtrOffset = LoadAtomicOpAddress(Buf.value(), atomic.dst_address);
    auto Ptr = CreateGEPInt32WithBoundCheck(Buf.value(), IntPtrOffset);
    if (air.DiscardWrites && Ptr->getType()->getPointerAddressSpace() != 3) {
      StoreOperand(atomic.dst, ir.CreateLoad(ir.getInt32Ty(), Ptr));
      return;
    }
    auto Value = ir.CreateAtomicCmpXchg(
        Ptr, LoadOperand(atomic.src0, kMaskComponentX), LoadOperand(atomic.src1, kMaskComponentX), {},
        AtomicOrdering::Monotonic, AtomicOrdering::Monotonic
    );
    StoreOperand(atomic.dst, ir.CreateExtractValue(Value, 0));
    return;
  }

  auto Tex = LoadTexture(atomic.dst_resource);

  if (Tex) {
    const int32_t NoOffset[3] = {};
    auto [Address, ArrayIndex] = TexelAddress(*Tex, LoadOperand(atomic.dst_address, kMaskAll), NoOffset, nullptr);
    auto [Value, Flag_DISCARDED] = air.CreateAtomicCmpXchg(
        Tex->Texture, Tex->Handle, Address, LoadOperand(atomic.src0, kMaskAll), LoadOperand(atomic.src1, kMaskAll),
        ArrayIndex
    );
    StoreOperand(atomic.dst, Value);
    return;
  }
}

void
Converter::operator()(const InstAtomicImmIncrement &atomic) {
  using namespace llvm;
  using namespace llvm::air;

  auto Ctr = LoadCounter(atomic.uav);
  if (!Ctr)
    return;

  auto *ptr = Ctr->Pointer;
  auto *orig_bb = ir.GetInsertBlock();
  auto *merge_bb = ir.GetInsertPoint() == orig_bb->end() ? llvm::BasicBlock::Create(ctx.llvm, "", ctx.function)
                                                         : llvm::SplitBlock(orig_bb, &*ir.GetInsertPoint());
  if (auto *term = orig_bb->getTerminator())
    term->eraseFromParent();
  auto *then_bb = llvm::BasicBlock::Create(ctx.llvm, "", ctx.function, merge_bb);
  ir.SetInsertPoint(orig_bb);
  ir.CreateCondBr(ir.CreateIsNotNull(ptr), then_bb, merge_bb);
  ir.SetInsertPoint(then_bb);
  auto *Value = air.CreateAtomicRMW(AtomicRMWInst::Add, ptr, ir.getInt32(1));
  ir.CreateBr(merge_bb);
  merge_bb->empty() ? ir.SetInsertPoint(merge_bb) : ir.SetInsertPoint(&*merge_bb->getFirstInsertionPt());
  auto *phi = ir.CreatePHI(ir.getInt32Ty(), 2);
  phi->addIncoming(ir.getInt32(0), orig_bb);
  phi->addIncoming(Value, then_bb);
  StoreOperand(atomic.dst, phi);
}
void
Converter::operator()(const InstAtomicImmDecrement &atomic) {
  using namespace llvm;
  using namespace llvm::air;

  auto Ctr = LoadCounter(atomic.uav);
  if (!Ctr)
    return;

  auto *ptr = Ctr->Pointer;
  auto *orig_bb = ir.GetInsertBlock();
  auto *merge_bb = ir.GetInsertPoint() == orig_bb->end() ? llvm::BasicBlock::Create(ctx.llvm, "", ctx.function)
                                                         : llvm::SplitBlock(orig_bb, &*ir.GetInsertPoint());
  if (auto *term = orig_bb->getTerminator())
    term->eraseFromParent();
  auto *then_bb = llvm::BasicBlock::Create(ctx.llvm, "", ctx.function, merge_bb);
  ir.SetInsertPoint(orig_bb);
  ir.CreateCondBr(ir.CreateIsNotNull(ptr), then_bb, merge_bb);
  ir.SetInsertPoint(then_bb);
  auto *Value = air.CreateAtomicRMW(AtomicRMWInst::Sub, ptr, ir.getInt32(1));
  // imm_atomic_consume returns new value
  auto *Updated = ir.CreateSub(Value, ir.getInt32(1));
  ir.CreateBr(merge_bb);
  merge_bb->empty() ? ir.SetInsertPoint(merge_bb) : ir.SetInsertPoint(&*merge_bb->getFirstInsertionPt());
  auto *phi = ir.CreatePHI(ir.getInt32Ty(), 2);
  phi->addIncoming(ir.getInt32(0), orig_bb);
  phi->addIncoming(Updated, then_bb);
  StoreOperand(atomic.dst, phi);
}

std::optional<InterpolantHandle>
Converter::LoadInterpolant(uint32_t Index) {
  if (!res.interpolant_map.contains(Index))
    return {};

  auto &interpolant = res.interpolant_map[Index];
  InterpolantHandle handle{{}, interpolant.perspective};
  for (unsigned i = 0; i < 4; i++)
    if (~interpolant.component[i])
      handle.Component[i] = ctx.function->getArg(interpolant.component[i]);
  return handle;
}

void
Converter::operator()(const InstInterpolateCentroid &eval) {
  auto Itp = LoadInterpolant(eval.regid);
  if (!Itp)
    return;

  auto Value = Interpolate(*Itp, [&](auto Handle) { return air.CreateInterpolateAtCentroid(Handle, Itp->Perspective); });
  StoreOperand(eval.dst, MaskSwizzle(Value, GetMask(eval.dst), eval.read_swizzle));
}

void
Converter::operator()(const InstInterpolateSample &eval) {
  auto Itp = LoadInterpolant(eval.regid);
  if (!Itp)
    return;

  auto Sample = air.MetalSampleIndex(LoadOperand(eval.sample_index, kMaskComponentX));
  auto Value = Interpolate(*Itp, [&](auto Handle) { return air.CreateInterpolateAtSample(Handle, Sample, Itp->Perspective); });
  StoreOperand(eval.dst, MaskSwizzle(Value, GetMask(eval.dst), eval.read_swizzle));
}

void
Converter::operator()(const InstInterpolateOffset &eval) {
  auto Itp = LoadInterpolant(eval.regid);
  if (!Itp)
    return;

  auto Value = InterpolateAtOffset(*Itp, LoadOperand(eval.offset, kMaskVecXY));
  StoreOperand(eval.dst, MaskSwizzle(Value, GetMask(eval.dst), eval.read_swizzle));
}

llvm::Value *
Converter::InterpolateAtOffset(const InterpolantHandle &Itp, llvm::Value *Offset) {
  // truncated = (offset.xy + 8) & 0b1111
  auto Truncated = ir.CreateAnd(ir.CreateAdd(Offset, air.getInt2(8, 8)), air.getInt2(0b1111, 0b1111));
  auto OffsetFloat = ir.CreateFMul(air.CreateConvertToFloat(Truncated), air.getFloat2(1.0f / 16.0f, 1.0f / 16.0f));
  return Interpolate(Itp, [&](auto Handle) { return air.CreateInterpolateAtOffset(Handle, OffsetFloat, Itp.Perspective); });
}

void
Converter::operator()(const InstMaskedSumOfAbsDiff &msad) {
  using namespace llvm;

  mask_t Mask = GetMask(msad.dst);
  StoreOperand(
      msad.dst,
      MaskedSumOfAbsDiff(LoadOperand(msad.src0, Mask), LoadOperand(msad.src1, Mask), LoadOperand(msad.src2, Mask))
  );
}

llvm::Value *
Converter::MaskedSumOfAbsDiff(llvm::Value *Ref, llvm::Value *Src, llvm::Value *Accum) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(Ref->getType());
  Ops.push_back(Ref);
  Tys.push_back(Src->getType());
  Ops.push_back(Src);
  Tys.push_back(Accum->getType());
  Ops.push_back(Accum);

  std::string FnName = "mullion.msad";
  FnName += air.getTypeOverloadSuffix(Ref->getType());

  auto Fn = air.getModule()->getOrInsertFunction(FnName, FunctionType::get(Accum->getType(), Tys, false), Attrs);
  return ir.CreateCall(Fn, Ops);
}

void
Converter::operator()(const InstEmit &Inst) {
  if (res.call_emit(Inst.stream).build(ctx).takeError()) {
    // TODO
  }
}
void
Converter::operator()(const InstCut &Inst) {
  if (res.call_cut(Inst.stream).build(ctx).takeError()) {
    // TODO
  }
}

void
Converter::HullGenerateWorkload(
    const char *Domain, llvm::Value *PatchIndex, llvm::Value *CountPtr, llvm::Value *DataPtr, uint32_t Capacity,
    llvm::Value *GroupsPtr, uint32_t GroupLimit, TessellatorPartitioning Partitioning,
    llvm::ArrayRef<llvm::Value *> TessFactors, llvm::Value *Templates
) {
  using namespace llvm;

  auto &Context = air.getContext();
  // with groups the workloads are read back too (a workload's edges shared with the one before it)
  auto Attrs = GroupLimit ? AttributeList::get(
                                Context, {{5U, Attribute::get(Context, Attribute::AttrKind::WriteOnly)},
                                          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                                          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
                            )
                          : AttributeList::get(
                                Context, {{3U, Attribute::get(Context, Attribute::AttrKind::WriteOnly)},
                                          {5U, Attribute::get(Context, Attribute::AttrKind::WriteOnly)},
                                          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                                          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
                            );

  SmallVector<Value *> Ops{
      PatchIndex,
      CountPtr,
      DataPtr,
      ir.getInt32(Capacity),
      GroupsPtr ? GroupsPtr : llvm::Constant::getNullValue(DataPtr->getType()),
      ir.getInt32(GroupLimit),
      ir.getInt32((uint32_t)Partitioning)
  };
  Ops.append(TessFactors.begin(), TessFactors.end());
  Ops.push_back(Templates ? Templates : llvm::Constant::getNullValue(ir.getInt32Ty()->getPointerTo(1)));
  SmallVector<Type *> Tys;
  for (auto Op : Ops)
    Tys.push_back(Op->getType());

  auto Fn = air.getModule()->getOrInsertFunction(
      std::string("mullion.generate_workload.") + Domain, llvm::FunctionType::get(air.getVoidTy(), Tys, false), Attrs
  );
  ir.CreateCall(Fn, Ops);
}

llvm::Value *
Converter::DomainGetPatchIndex(llvm::Value *WorkloadIndex, llvm::Value *DataPtr) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {2U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(WorkloadIndex->getType());
  Ops.push_back(WorkloadIndex);
  Tys.push_back(DataPtr->getType());
  Ops.push_back(DataPtr);

  std::string FnName = "mullion.get_domain_patch_index";
  auto Fn = air.getModule()->getOrInsertFunction(FnName, llvm::FunctionType::get(air.getIntTy(), Tys, false), Attrs);
  return ir.CreateCall(Fn, Ops);
}

std::tuple<llvm::Value *, llvm::Value *, llvm::Value *>
Converter::DomainGetLocation(llvm::Value *WorkloadIndex, llvm::Value *ThreadIndex, llvm::Value *DataPtr) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{3U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {3U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(WorkloadIndex->getType());
  Ops.push_back(WorkloadIndex);
  Tys.push_back(ThreadIndex->getType());
  Ops.push_back(ThreadIndex);
  Tys.push_back(DataPtr->getType());
  Ops.push_back(DataPtr);

  auto Fn = air.getModule()->getOrInsertFunction(
      "mullion.get_domain_location",
      llvm::FunctionType::get(
          llvm::StructType::create(Context, {air.getFloatTy(2), air.getByteTy(), air.getByteTy()}, ""), Tys, false
      ),
      Attrs
  );
  auto Return = ir.CreateCall(Fn, Ops);
  return {
      ir.CreateExtractValue(Return, 0ull), ir.CreateIsNotNull(ir.CreateExtractValue(Return, 1)),
      ir.CreateIsNotNull(ir.CreateExtractValue(Return, 2))
  };
}

llvm::Value *
Converter::DomainGetGroupLayout(
    llvm::Value *First, llvm::Value *End, llvm::Value *Lane, llvm::Value *DataPtr, llvm::Value *Templates
) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{4U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {4U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)}}
  );
  SmallVector<Value *> Ops{
      First, End, Lane, DataPtr, Templates ? Templates : llvm::Constant::getNullValue(ir.getInt32Ty()->getPointerTo(1))
  };
  SmallVector<Type *> Tys;
  for (auto Op : Ops)
    Tys.push_back(Op->getType());
  auto Fn = air.getModule()->getOrInsertFunction(
      "mullion.get_group_layout", llvm::FunctionType::get(air.getIntTy(4), Tys, false), Attrs
  );
  return ir.CreateCall(Fn, Ops);
}

std::tuple<llvm::Value *, llvm::Value *, llvm::Value *>
Converter::DomainGetGroupLocation(
    llvm::Value *First, llvm::Value *End, llvm::Value *ThreadIndex, llvm::Value *Layout, llvm::Value *DataPtr,
    llvm::Value *Templates
) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{5U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {5U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)}}
  );
  SmallVector<Value *> Ops{
      First, End, ThreadIndex, Layout, DataPtr,
      Templates ? Templates : llvm::Constant::getNullValue(ir.getInt32Ty()->getPointerTo(1))
  };
  SmallVector<Type *> Tys;
  for (auto Op : Ops)
    Tys.push_back(Op->getType());
  auto Fn = air.getModule()->getOrInsertFunction(
      "mullion.get_group_location",
      llvm::FunctionType::get(
          llvm::StructType::create(Context, {air.getFloatTy(2), air.getByteTy(), air.getByteTy()}, ""), Tys, false
      ),
      Attrs
  );
  auto Return = ir.CreateCall(Fn, Ops);
  return {
      ir.CreateExtractValue(Return, 0ull), ir.CreateIsNotNull(ir.CreateExtractValue(Return, 1)),
      ir.CreateIsNotNull(ir.CreateExtractValue(Return, 2))
  };
}

void
Converter::DomainGenerateGroup(
    llvm::Value *First, llvm::Value *End, llvm::Value *DataPtr, TessellatorOutputPrimitive Primitive,
    llvm::Value *Behind, llvm::Value *Lane, llvm::Value *Templates
) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{3U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {3U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {5U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );
  auto TyBehind = ir.getInt32Ty()->getPointerTo(3);
  SmallVector<Value *> Ops{
      First, End, DataPtr, air.getMeshHandle(), Behind ? Behind : llvm::Constant::getNullValue(TyBehind), Lane,
      Templates ? Templates : llvm::Constant::getNullValue(ir.getInt32Ty()->getPointerTo(1))
  };
  SmallVector<Type *> Tys;
  for (auto Op : Ops)
    Tys.push_back(Op->getType());
  const char *Suffix = Primitive == TessellatorOutputPrimitive::point          ? ".point"
                       : Primitive == TessellatorOutputPrimitive::line         ? ".line"
                       : Primitive == TessellatorOutputPrimitive::triangle_ccw ? ".triangle_ccw"
                                                                               : ".triangle";
  auto Fn = air.getModule()->getOrInsertFunction(
      std::string("mullion.domain_generate_group") + Suffix, llvm::FunctionType::get(air.getVoidTy(), Tys, false), Attrs
  );
  ir.CreateCall(Fn, Ops);
}

// the domain location of a corner of the workload's primitive, and whether the workload has that primitive
std::pair<llvm::Value *, llvm::Value *>
Converter::DomainGetPrimitiveLocation(
    llvm::Value *WorkloadIndex, llvm::Value *PrimitiveIndex, llvm::Value *Corner, TessellatorOutputPrimitive Primitive,
    llvm::Value *DataPtr
) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{6U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {6U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)}}
  );

  uint32_t Vertices = Primitive == TessellatorOutputPrimitive::point ? 1
                      : Primitive == TessellatorOutputPrimitive::line ? 2
                                                                      : 3;
  SmallVector<Value *> Ops{
      WorkloadIndex, PrimitiveIndex, Corner, air.getInt(Vertices),
      air.getInt(Primitive == TessellatorOutputPrimitive::triangle_ccw), DataPtr
  };
  SmallVector<Type *> Tys;
  for (auto Op : Ops)
    Tys.push_back(Op->getType());

  auto Fn = air.getModule()->getOrInsertFunction(
      "mullion.get_domain_primitive_location",
      llvm::FunctionType::get(
          llvm::StructType::create(Context, {air.getFloatTy(2), air.getByteTy(), air.getByteTy()}, ""), Tys, false
      ),
      Attrs
  );
  auto Return = ir.CreateCall(Fn, Ops);
  return {ir.CreateExtractValue(Return, 0ull), ir.CreateIsNotNull(ir.CreateExtractValue(Return, 1))};
}

static uint32_t
PrimitiveVertices(TessellatorOutputPrimitive Primitive) {
  return Primitive == TessellatorOutputPrimitive::point ? 1 : Primitive == TessellatorOutputPrimitive::line ? 2 : 3;
}

std::tuple<llvm::Value *, llvm::Value *, llvm::Value *>
Converter::DomainGetPieceLocation(
    llvm::Value *WorkloadIndex, llvm::Value *First, llvm::Value *ThreadIndex, uint32_t Count,
    TessellatorOutputPrimitive Primitive, llvm::Value *DataPtr
) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{6U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {6U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)}}
  );
  SmallVector<Value *> Ops{
      WorkloadIndex, First, ThreadIndex, air.getInt(Count), air.getInt(PrimitiveVertices(Primitive)),
      air.getInt(Primitive == TessellatorOutputPrimitive::triangle_ccw), DataPtr
  };
  SmallVector<Type *> Tys;
  for (auto Op : Ops)
    Tys.push_back(Op->getType());
  auto Fn = air.getModule()->getOrInsertFunction(
      "mullion.get_domain_piece_location",
      llvm::FunctionType::get(
          llvm::StructType::create(Context, {air.getFloatTy(2), air.getByteTy(), air.getByteTy()}, ""), Tys, false
      ),
      Attrs
  );
  auto Return = ir.CreateCall(Fn, Ops);
  return {
      ir.CreateExtractValue(Return, 0ull), ir.CreateIsNotNull(ir.CreateExtractValue(Return, 1)),
      ir.CreateIsNotNull(ir.CreateExtractValue(Return, 2))
  };
}

void
Converter::DomainGeneratePiece(
    llvm::Value *WorkloadIndex, llvm::Value *First, uint32_t Count, llvm::Value *DataPtr,
    TessellatorOutputPrimitive Primitive, llvm::Value *Behind
) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{4U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {4U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {6U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );
  auto TyBehind = ir.getInt32Ty()->getPointerTo(3);
  SmallVector<Value *> Ops{
      WorkloadIndex, First, air.getInt(Count), air.getInt(PrimitiveVertices(Primitive)), DataPtr, air.getMeshHandle(),
      Behind ? Behind : llvm::Constant::getNullValue(TyBehind)
  };
  SmallVector<Type *> Tys;
  for (auto Op : Ops)
    Tys.push_back(Op->getType());
  auto Fn = air.getModule()->getOrInsertFunction(
      "mullion.domain_generate_piece", llvm::FunctionType::get(air.getVoidTy(), Tys, false), Attrs
  );
  ir.CreateCall(Fn, Ops);
}

void
Converter::DomainGeneratePrimitives(
    llvm::Value *WorkloadIndex, llvm::Value *DataPtr, TessellatorOutputPrimitive Primitive, llvm::Value *Behind
) {
  using namespace llvm;

  auto &Context = air.getContext();
  auto Attrs = AttributeList::get(
      Context, {{2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {2U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {3U, Attribute::get(Context, Attribute::AttrKind::NoCapture)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(WorkloadIndex->getType());
  Ops.push_back(WorkloadIndex);
  Tys.push_back(DataPtr->getType());
  Ops.push_back(DataPtr);
  Tys.push_back(air.getMeshHandleType());
  Ops.push_back(air.getMeshHandle());
  // threadgroup memory
  Tys.push_back(ir.getInt32Ty()->getPointerTo(3));
  Ops.push_back(Behind ? Behind : llvm::Constant::getNullValue(Tys.back()));

  std::string FnName = "mullion.domain_generate_primitives";
  switch (Primitive) {
  case TessellatorOutputPrimitive::point:
    FnName += ".point";
    break;
  case TessellatorOutputPrimitive::line:
    FnName += ".line";
    break;
  case TessellatorOutputPrimitive::triangle:
    FnName += ".triangle";
    break;
  case TessellatorOutputPrimitive::triangle_ccw:
    FnName += ".triangle_ccw";
    break;
  }
  auto Fn = air.getModule()->getOrInsertFunction(FnName, llvm::FunctionType::get(air.getVoidTy(), Tys, false), Attrs);
  ir.CreateCall(Fn, Ops);
}

llvm::Value *
Converter::CreateGEPInt32WithBoundCheck(BufferResourceHandle &Buffer, llvm::Value *Index, bool Inside) {
  if (!Buffer.StructureStride && !Inside)
    Index = ir.CreateAnd(Index, llvm::ConstantInt::get(Index->getType(), UINT32_MAX / sizeof(uint32_t)));
  auto Addr = ir.CreateGEP(ir.getInt32Ty(), Buffer.Pointer, {Index});
  if (!Buffer.Bounds() || Inside) {
    return Addr;
  }
  auto Dwords = ir.CreateLShr(DecodeRawBufferByteLength(Buffer.Metadata), 2);
  // a raw index is masked to 32 bits of bytes above, so it compares in the GPU's 32-bit integers
  auto Within = Buffer.StructureStride
                    ? ir.CreateICmpULT(Index, ir.CreateZExtOrTrunc(Dwords, Index->getType()))
                    : ir.CreateICmpULT(ir.CreateZExtOrTrunc(Index, Dwords->getType()), Dwords);
  return ir.CreateSelect(Within, Addr, llvm::Constant::getNullValue(Addr->getType()));
}

llvm::Value *
Converter::LoadBufferValue(BufferResourceHandle &Buffer, llvm::Type *Type, llvm::Value *Ptr, bool Inside) {
  auto Load = [&](llvm::Value *Ptr) -> llvm::Value * {
    return Buffer.GlobalCoherent ? (llvm::Value *)air.CreateDeviceCoherentLoad(Type, Ptr)
                                 : ir.CreateLoad(Type, Ptr, Ptr->getType()->getPointerAddressSpace() == 3);
  };
  if (!Buffer.Bounds() || Inside)
    return Load(Ptr);
  // a null pointer is a bounds result, not a zero-valued load (D3D11.3 22.4.10 and 22.4.12). the load reads the view's
  // first unit instead and its value is dropped: a branch round every load splits the shader into blocks whose live
  // values spill. a null view starts at the device's zero-filled buffer (GetNullBuffer)
  // the bounds check's own select (CreateGEPInt32WithBoundCheck, unit_ptr) says where it is without a null compare,
  // unless the builder folded it
  auto Check = llvm::dyn_cast<llvm::SelectInst>(Ptr);
  auto Within = Check ? Check->getCondition() : ir.CreateIsNotNull(Ptr);
  auto Value = Load(ir.CreateSelect(Within, Check ? Check->getTrueValue() : Ptr,
                                    ir.CreatePointerCast(Buffer.Pointer, Ptr->getType())));
  return ir.CreateSelect(Within, Value, llvm::Constant::getNullValue(Type));
}

// a load of several units from Base, which Read emits. a structured load whose last unit, at Last, is past the end is
// past it as a whole, or by its offset, which leaves it undefined (D3D11.3 22.4.12): it reads from the view's start
// and is zeros, so one compare stands for every unit and no branch splits the shader. a raw load may cross the end or
// wrap (22.4.10), so it, and a load with no Last, reads each unit by its own bound
llvm::Value *
Converter::LoadBufferUnits(
    BufferResourceHandle &Buffer, llvm::Value *Base, llvm::Value *Last, uint32_t UnitBytes,
    llvm::function_ref<llvm::Value *(llvm::Value *, bool)> Read
) {
  if (!Buffer.Bounds() || !Last || !Buffer.StructureStride)
    return Read(Base, false);
  auto Bytes = DecodeRawBufferByteLength(Buffer.Metadata);
  auto Units = ir.CreateZExtOrTrunc(ir.CreateUDiv(Bytes, llvm::ConstantInt::get(Bytes->getType(), UnitBytes)), Last->getType());
  auto Whole = ir.CreateICmpULT(Last, Units);
  auto Value = Read(ir.CreateSelect(Whole, Base, llvm::ConstantInt::get(Base->getType(), 0)), true);
  return ir.CreateSelect(Whole, Value, llvm::Constant::getNullValue(Value->getType()));
}

llvm::Value *
Converter::CreateGEPInt32WithBoundCheck(AtomicBufferResourceHandle &Buffer, llvm::Value *Index) {
  auto Addr = ir.CreateGEP(ir.getInt32Ty(), Buffer.Pointer, {Index});
  if (!Buffer.Bounds()) {
    return Addr;
  }
  auto ByteLength = DecodeRawBufferByteLength(Buffer.Metadata);
  auto Dwords = ir.CreateZExtOrTrunc(ir.CreateLShr(ByteLength, 2), Index->getType());
  return ir.CreateSelect(ir.CreateICmpULT(Index, Dwords), Addr, llvm::Constant::getNullValue(Addr->getType()));
}

std::unique_ptr<llvm::IRBuilder<>::FastMathFlagGuard>
Converter::UseFastMath(bool OptOut) {
  if (OptOut)
    return nullptr;
  auto Guard = std::make_unique<llvm::IRBuilder<>::FastMathFlagGuard>(ir);
  llvm::FastMathFlags FMF;

  /**
  TODO(airconv): provides option to allow NaN/INF
  a stage before the rasterizer computes each operation as written, so that two shaders that compute a position with
  the same expression give the same depth (a depth prepass's); ContractOutsidePosition (airconv_context.cpp) frees
  what the position, clip and cull distances do not depend on once the module is optimized. two versions of an
  expression (mul+add in one shader, mad in another, e.g. SotTR) still round differently
  */
  if (ctx.shader_type == microsoft::D3D11_SB_COMPUTE_SHADER || ctx.shader_type == microsoft::D3D10_SB_PIXEL_SHADER) {
    FMF.setAllowContract();
    FMF.setAllowReassoc();
    FMF.setAllowReciprocal();
  }

  FMF.setApproxFunc();
  FMF.setNoSignedZeros();
  ir.setFastMathFlags(FMF);
  return Guard;
}

bool
Converter::SupportsMemoryCoherency() const {
  return ctx.metal_version >= SM50_SHADER_METAL_320;
}

bool
Converter::SupportsNonExecutionBarrier() const {
  return ctx.metal_version >= SM50_SHADER_METAL_320;
}

bool
Converter::CoherentGroupSync() const {
  return ctx.coherent_group_sync;
}

} // namespace mullion::dxbc