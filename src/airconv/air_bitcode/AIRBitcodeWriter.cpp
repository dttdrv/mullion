//===- Bitcode/Writer/BitcodeWriter.cpp - Bitcode Writer ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AIRLegalize.h"
#include "AIRTyping.h"
#include "AIRValueEnumerator.h"
#include "air_bitcode_writer.hpp"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Bitcode/BitcodeCommon.h"
#include "llvm/Bitcode/LLVMBitCodes.h"
#include "llvm/Bitstream/BitCodes.h"
#include "llvm/Bitstream/BitstreamWriter.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constant.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalObject.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/TypedPointerType.h"
#include "llvm/IR/Value.h"
#include "llvm/IR/ValueSymbolTable.h"
#include "llvm/MC/StringTableBuilder.h"
#include "llvm/Support/AtomicOrdering.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Triple.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace llvm;
using namespace llvm::airbc;

static constexpr unsigned IndexThreshold = 25;

namespace {

enum {
  // VALUE_SYMTAB_BLOCK abbrev id's.
  VST_ENTRY_8_ABBREV = bitc::FIRST_APPLICATION_ABBREV,
  VST_ENTRY_7_ABBREV,
  VST_ENTRY_6_ABBREV,
  VST_BBENTRY_6_ABBREV,

  // CONSTANTS_BLOCK abbrev id's.
  CONSTANTS_SETTYPE_ABBREV = bitc::FIRST_APPLICATION_ABBREV,
  CONSTANTS_INTEGER_ABBREV,
  CONSTANTS_BYTE_ABBREV,
  CONSTANTS_CE_CAST_Abbrev,
  CONSTANTS_NULL_Abbrev,

  // FUNCTION_BLOCK abbrev id's.
  FUNCTION_INST_LOAD_ABBREV = bitc::FIRST_APPLICATION_ABBREV,
  FUNCTION_INST_STORE_ABBREV,
  FUNCTION_INST_UNOP_ABBREV,
  FUNCTION_INST_UNOP_FLAGS_ABBREV,
  FUNCTION_INST_BINOP_ABBREV,
  FUNCTION_INST_BINOP_FLAGS_ABBREV,
  FUNCTION_INST_CAST_ABBREV,
  FUNCTION_INST_CAST_FLAGS_ABBREV,
  FUNCTION_INST_RET_VOID_ABBREV,
  FUNCTION_INST_RET_VAL_ABBREV,
  FUNCTION_INST_BR_UNCOND_ABBREV,
  FUNCTION_INST_BR_COND_ABBREV,
  FUNCTION_INST_UNREACHABLE_ABBREV,
  FUNCTION_INST_GEP_ABBREV,
  FUNCTION_INST_CMP_ABBREV,
  FUNCTION_INST_CMP_FLAGS_ABBREV,
  FUNCTION_DEBUG_RECORD_VALUE_ABBREV,
  FUNCTION_DEBUG_LOC_ABBREV,
};

BitCodeAbbrevOp Lit(uint64_t V) { return BitCodeAbbrevOp(V); }
BitCodeAbbrevOp Fixed(uint64_t N) { return BitCodeAbbrevOp(BitCodeAbbrevOp::Fixed, N); }
BitCodeAbbrevOp VBR(uint64_t N) { return BitCodeAbbrevOp(BitCodeAbbrevOp::VBR, N); }
const BitCodeAbbrevOp Arr(BitCodeAbbrevOp::Array);
const BitCodeAbbrevOp Char6(BitCodeAbbrevOp::Char6);
const BitCodeAbbrevOp Blob(BitCodeAbbrevOp::Blob);

std::shared_ptr<BitCodeAbbrev> makeAbbrev(std::initializer_list<BitCodeAbbrevOp> Ops) {
  auto Abbv = std::make_shared<BitCodeAbbrev>();
  for (const auto &Op : Ops)
    Abbv->Add(Op);
  return Abbv;
}

unsigned emitAbbrev(BitstreamWriter &Stream, std::initializer_list<BitCodeAbbrevOp> Ops) {
  return Stream.EmitAbbrev(makeAbbrev(Ops));
}

unsigned getEncodedCastOpcode(unsigned Opcode) {
  switch (Opcode) {
  case Instruction::Trunc: return bitc::CAST_TRUNC;
  case Instruction::ZExt: return bitc::CAST_ZEXT;
  case Instruction::SExt: return bitc::CAST_SEXT;
  case Instruction::FPToUI: return bitc::CAST_FPTOUI;
  case Instruction::FPToSI: return bitc::CAST_FPTOSI;
  case Instruction::UIToFP: return bitc::CAST_UITOFP;
  case Instruction::SIToFP: return bitc::CAST_SITOFP;
  case Instruction::FPTrunc: return bitc::CAST_FPTRUNC;
  case Instruction::FPExt: return bitc::CAST_FPEXT;
  case Instruction::PtrToInt: return bitc::CAST_PTRTOINT;
  case Instruction::IntToPtr: return bitc::CAST_INTTOPTR;
  case Instruction::BitCast: return bitc::CAST_BITCAST;
  case Instruction::AddrSpaceCast: return bitc::CAST_ADDRSPACECAST;
  default: llvm_unreachable("unsupported cast opcode");
  }
}

unsigned getEncodedBinaryOpcode(unsigned Opcode) {
  switch (Opcode) {
  case Instruction::Add:
  case Instruction::FAdd: return bitc::BINOP_ADD;
  case Instruction::Sub:
  case Instruction::FSub: return bitc::BINOP_SUB;
  case Instruction::Mul:
  case Instruction::FMul: return bitc::BINOP_MUL;
  case Instruction::UDiv: return bitc::BINOP_UDIV;
  case Instruction::FDiv:
  case Instruction::SDiv: return bitc::BINOP_SDIV;
  case Instruction::URem: return bitc::BINOP_UREM;
  case Instruction::FRem:
  case Instruction::SRem: return bitc::BINOP_SREM;
  case Instruction::Shl: return bitc::BINOP_SHL;
  case Instruction::LShr: return bitc::BINOP_LSHR;
  case Instruction::AShr: return bitc::BINOP_ASHR;
  case Instruction::And: return bitc::BINOP_AND;
  case Instruction::Or: return bitc::BINOP_OR;
  case Instruction::Xor: return bitc::BINOP_XOR;
  default: llvm_unreachable("unsupported binary opcode");
  }
}

unsigned getEncodedRMWOperation(const AtomicRMWInst &I) {
  switch (I.getOperation()) {
  case AtomicRMWInst::Xchg: return bitc::RMW_XCHG;
  case AtomicRMWInst::Add: return bitc::RMW_ADD;
  case AtomicRMWInst::Sub: return bitc::RMW_SUB;
  case AtomicRMWInst::And: return bitc::RMW_AND;
  case AtomicRMWInst::Nand: return bitc::RMW_NAND;
  case AtomicRMWInst::Or: return bitc::RMW_OR;
  case AtomicRMWInst::Xor: return bitc::RMW_XOR;
  case AtomicRMWInst::Max: return bitc::RMW_MAX;
  case AtomicRMWInst::Min: return bitc::RMW_MIN;
  case AtomicRMWInst::UMax: return bitc::RMW_UMAX;
  case AtomicRMWInst::UMin: return bitc::RMW_UMIN;
  case AtomicRMWInst::FAdd: return bitc::RMW_FADD;
  case AtomicRMWInst::FSub: return bitc::RMW_FSUB;
  case AtomicRMWInst::FMax: return bitc::RMW_FMAX;
  case AtomicRMWInst::FMin: return bitc::RMW_FMIN;
  default: llvm_unreachable("unsupported atomicrmw operation");
  }
}

unsigned getEncodedOrdering(AtomicOrdering Ordering) {
  switch (Ordering) {
  case AtomicOrdering::NotAtomic: return bitc::ORDERING_NOTATOMIC;
  case AtomicOrdering::Unordered: return bitc::ORDERING_UNORDERED;
  case AtomicOrdering::Monotonic: return bitc::ORDERING_MONOTONIC;
  case AtomicOrdering::Acquire: return bitc::ORDERING_ACQUIRE;
  case AtomicOrdering::Release: return bitc::ORDERING_RELEASE;
  case AtomicOrdering::AcquireRelease: return bitc::ORDERING_ACQREL;
  case AtomicOrdering::SequentiallyConsistent: return bitc::ORDERING_SEQCST;
  }
  llvm_unreachable("invalid atomic ordering");
}

void writeStringRecord(BitstreamWriter &Stream, unsigned Code, StringRef Str, unsigned AbbrevToUse) {
  SmallVector<unsigned, 64> Vals;
  for (char C : Str) {
    if (AbbrevToUse && !BitCodeAbbrevOp::isChar6(C))
      AbbrevToUse = 0;
    Vals.push_back(C);
  }
  Stream.EmitRecord(Code, Vals, AbbrevToUse);
}

// returns 0 for attribute kinds newer than LLVM 15 (omitted for Metal's LLVM 15 reader)
uint64_t getAttrKindEncoding(Attribute::AttrKind Kind) {
  switch (Kind) {
  case Attribute::Alignment: return bitc::ATTR_KIND_ALIGNMENT;
  case Attribute::AllocAlign: return bitc::ATTR_KIND_ALLOC_ALIGN;
  case Attribute::AllocSize: return bitc::ATTR_KIND_ALLOC_SIZE;
  case Attribute::AlwaysInline: return bitc::ATTR_KIND_ALWAYS_INLINE;
  case Attribute::Builtin: return bitc::ATTR_KIND_BUILTIN;
  case Attribute::ByVal: return bitc::ATTR_KIND_BY_VAL;
  case Attribute::Convergent: return bitc::ATTR_KIND_CONVERGENT;
  case Attribute::InAlloca: return bitc::ATTR_KIND_IN_ALLOCA;
  case Attribute::Cold: return bitc::ATTR_KIND_COLD;
  case Attribute::DisableSanitizerInstrumentation: return bitc::ATTR_KIND_DISABLE_SANITIZER_INSTRUMENTATION;
  case Attribute::FnRetThunkExtern: return bitc::ATTR_KIND_FNRETTHUNK_EXTERN;
  case Attribute::Hot: return bitc::ATTR_KIND_HOT;
  case Attribute::ElementType: return bitc::ATTR_KIND_ELEMENTTYPE;
  case Attribute::InlineHint: return bitc::ATTR_KIND_INLINE_HINT;
  case Attribute::InReg: return bitc::ATTR_KIND_IN_REG;
  case Attribute::JumpTable: return bitc::ATTR_KIND_JUMP_TABLE;
  case Attribute::MinSize: return bitc::ATTR_KIND_MIN_SIZE;
  case Attribute::AllocatedPointer: return bitc::ATTR_KIND_ALLOCATED_POINTER;
  case Attribute::AllocKind: return bitc::ATTR_KIND_ALLOC_KIND;
  case Attribute::Naked: return bitc::ATTR_KIND_NAKED;
  case Attribute::Nest: return bitc::ATTR_KIND_NEST;
  case Attribute::NoAlias: return bitc::ATTR_KIND_NO_ALIAS;
  case Attribute::NoBuiltin: return bitc::ATTR_KIND_NO_BUILTIN;
  case Attribute::NoCallback: return bitc::ATTR_KIND_NO_CALLBACK;
  case Attribute::NoDuplicate: return bitc::ATTR_KIND_NO_DUPLICATE;
  case Attribute::NoFree: return bitc::ATTR_KIND_NOFREE;
  case Attribute::NoImplicitFloat: return bitc::ATTR_KIND_NO_IMPLICIT_FLOAT;
  case Attribute::NoInline: return bitc::ATTR_KIND_NO_INLINE;
  case Attribute::NoRecurse: return bitc::ATTR_KIND_NO_RECURSE;
  case Attribute::NoMerge: return bitc::ATTR_KIND_NO_MERGE;
  case Attribute::NonLazyBind: return bitc::ATTR_KIND_NON_LAZY_BIND;
  case Attribute::NonNull: return bitc::ATTR_KIND_NON_NULL;
  case Attribute::Dereferenceable: return bitc::ATTR_KIND_DEREFERENCEABLE;
  case Attribute::DereferenceableOrNull: return bitc::ATTR_KIND_DEREFERENCEABLE_OR_NULL;
  case Attribute::NoRedZone: return bitc::ATTR_KIND_NO_RED_ZONE;
  case Attribute::NoReturn: return bitc::ATTR_KIND_NO_RETURN;
  case Attribute::NoSync: return bitc::ATTR_KIND_NOSYNC;
  case Attribute::NoCfCheck: return bitc::ATTR_KIND_NOCF_CHECK;
  case Attribute::NoProfile: return bitc::ATTR_KIND_NO_PROFILE;
  case Attribute::NoUnwind: return bitc::ATTR_KIND_NO_UNWIND;
  case Attribute::NoSanitizeBounds: return bitc::ATTR_KIND_NO_SANITIZE_BOUNDS;
  case Attribute::NoSanitizeCoverage: return bitc::ATTR_KIND_NO_SANITIZE_COVERAGE;
  case Attribute::NullPointerIsValid: return bitc::ATTR_KIND_NULL_POINTER_IS_VALID;
  case Attribute::OptForFuzzing: return bitc::ATTR_KIND_OPT_FOR_FUZZING;
  case Attribute::OptimizeForSize: return bitc::ATTR_KIND_OPTIMIZE_FOR_SIZE;
  case Attribute::OptimizeNone: return bitc::ATTR_KIND_OPTIMIZE_NONE;
  case Attribute::ReadNone: return bitc::ATTR_KIND_READ_NONE;
  case Attribute::ReadOnly: return bitc::ATTR_KIND_READ_ONLY;
  case Attribute::Returned: return bitc::ATTR_KIND_RETURNED;
  case Attribute::ReturnsTwice: return bitc::ATTR_KIND_RETURNS_TWICE;
  case Attribute::SExt: return bitc::ATTR_KIND_S_EXT;
  case Attribute::Speculatable: return bitc::ATTR_KIND_SPECULATABLE;
  case Attribute::StackAlignment: return bitc::ATTR_KIND_STACK_ALIGNMENT;
  case Attribute::StackProtect: return bitc::ATTR_KIND_STACK_PROTECT;
  case Attribute::StackProtectReq: return bitc::ATTR_KIND_STACK_PROTECT_REQ;
  case Attribute::StackProtectStrong: return bitc::ATTR_KIND_STACK_PROTECT_STRONG;
  case Attribute::SafeStack: return bitc::ATTR_KIND_SAFESTACK;
  case Attribute::ShadowCallStack: return bitc::ATTR_KIND_SHADOWCALLSTACK;
  case Attribute::StrictFP: return bitc::ATTR_KIND_STRICT_FP;
  case Attribute::StructRet: return bitc::ATTR_KIND_STRUCT_RET;
  case Attribute::SanitizeAddress: return bitc::ATTR_KIND_SANITIZE_ADDRESS;
  case Attribute::SanitizeHWAddress: return bitc::ATTR_KIND_SANITIZE_HWADDRESS;
  case Attribute::SanitizeThread: return bitc::ATTR_KIND_SANITIZE_THREAD;
  case Attribute::SanitizeMemory: return bitc::ATTR_KIND_SANITIZE_MEMORY;
  case Attribute::SpeculativeLoadHardening: return bitc::ATTR_KIND_SPECULATIVE_LOAD_HARDENING;
  case Attribute::SwiftError: return bitc::ATTR_KIND_SWIFT_ERROR;
  case Attribute::SwiftSelf: return bitc::ATTR_KIND_SWIFT_SELF;
  case Attribute::SwiftAsync: return bitc::ATTR_KIND_SWIFT_ASYNC;
  case Attribute::UWTable: return bitc::ATTR_KIND_UW_TABLE;
  case Attribute::VScaleRange: return bitc::ATTR_KIND_VSCALE_RANGE;
  case Attribute::WillReturn: return bitc::ATTR_KIND_WILLRETURN;
  case Attribute::WriteOnly: return bitc::ATTR_KIND_WRITEONLY;
  case Attribute::ZExt: return bitc::ATTR_KIND_Z_EXT;
  case Attribute::ImmArg: return bitc::ATTR_KIND_IMMARG;
  case Attribute::SanitizeMemTag: return bitc::ATTR_KIND_SANITIZE_MEMTAG;
  case Attribute::Preallocated: return bitc::ATTR_KIND_PREALLOCATED;
  case Attribute::NoUndef: return bitc::ATTR_KIND_NOUNDEF;
  case Attribute::ByRef: return bitc::ATTR_KIND_BYREF;
  case Attribute::MustProgress: return bitc::ATTR_KIND_MUSTPROGRESS;
  case Attribute::PresplitCoroutine: return bitc::ATTR_KIND_PRESPLIT_COROUTINE;
  default: return 0;
  }
}

void emitSignedInt64(SmallVectorImpl<uint64_t> &Vals, uint64_t V) {
  Vals.push_back((int64_t)V >= 0 ? (V << 1) : ((-V << 1) | 1));
}

void emitWideAPInt(SmallVectorImpl<uint64_t> &Vals, const APInt &A) {
  unsigned NumWords = A.getActiveWords();
  const uint64_t *RawData = A.getRawData();
  for (unsigned i = 0; i < NumWords; i++)
    emitSignedInt64(Vals, RawData[i]);
}

unsigned getEncodedLinkage(const GlobalValue &GV) {
  switch (GV.getLinkage()) {
  case GlobalValue::ExternalLinkage: return 0;
  case GlobalValue::WeakAnyLinkage: return 16;
  case GlobalValue::AppendingLinkage: return 2;
  case GlobalValue::InternalLinkage: return 3;
  case GlobalValue::LinkOnceAnyLinkage: return 18;
  case GlobalValue::ExternalWeakLinkage: return 7;
  case GlobalValue::CommonLinkage: return 8;
  case GlobalValue::PrivateLinkage: return 9;
  case GlobalValue::WeakODRLinkage: return 17;
  case GlobalValue::LinkOnceODRLinkage: return 19;
  case GlobalValue::AvailableExternallyLinkage: return 12;
  }
  llvm_unreachable("invalid linkage");
}

unsigned getEncodedVisibility(const GlobalValue &GV) {
  switch (GV.getVisibility()) {
  case GlobalValue::DefaultVisibility: return 0;
  case GlobalValue::HiddenVisibility: return 1;
  case GlobalValue::ProtectedVisibility: return 2;
  }
  llvm_unreachable("invalid visibility");
}

unsigned getEncodedUnnamedAddr(const GlobalValue &GV) {
  switch (GV.getUnnamedAddr()) {
  case GlobalValue::UnnamedAddr::None: return 0;
  case GlobalValue::UnnamedAddr::Local: return 2;
  case GlobalValue::UnnamedAddr::Global: return 1;
  }
  llvm_unreachable("invalid unnamed_addr");
}

enum StringEncoding { SE_Char6, SE_Fixed7, SE_Fixed8 };

StringEncoding getStringEncoding(StringRef Str) {
  bool isChar6 = true;
  for (char C : Str) {
    if (isChar6)
      isChar6 = BitCodeAbbrevOp::isChar6(C);
    if ((unsigned char)C & 128)
      return SE_Fixed8;
  }
  return isChar6 ? SE_Char6 : SE_Fixed7;
}

uint64_t getOptimizationFlags(const Value *V) {
  uint64_t Flags = 0;
  if (const auto *OBO = dyn_cast<OverflowingBinaryOperator>(V)) {
    if (OBO->hasNoSignedWrap())
      Flags |= 1 << bitc::OBO_NO_SIGNED_WRAP;
    if (OBO->hasNoUnsignedWrap())
      Flags |= 1 << bitc::OBO_NO_UNSIGNED_WRAP;
  } else if (const auto *PEO = dyn_cast<PossiblyExactOperator>(V)) {
    if (PEO->isExact())
      Flags |= 1 << bitc::PEO_EXACT;
  } else if (isa<PossiblyDisjointInst>(V)) {
    // LLVM 15 has no disjoint or
  } else if (const auto *FPMO = dyn_cast<FPMathOperator>(V)) {
    if (FPMO->hasAllowReassoc())
      Flags |= bitc::AllowReassoc;
    if (FPMO->hasNoNaNs())
      Flags |= bitc::NoNaNs;
    if (FPMO->hasNoInfs())
      Flags |= bitc::NoInfs;
    if (FPMO->hasNoSignedZeros())
      Flags |= bitc::NoSignedZeros;
    if (FPMO->hasAllowReciprocal())
      Flags |= bitc::AllowReciprocal;
    if (FPMO->hasAllowContract())
      Flags |= bitc::AllowContract;
    if (FPMO->hasApproxFunc())
      Flags |= bitc::ApproxFunc;
  }
  // nneg, trunc nuw/nsw, GEP nusw/nuw, and icmp samesign are newer than LLVM 15
  return Flags;
}

class ModuleBitcodeWriter {
  BitstreamWriter &Stream;
  StringTableBuilder &StrtabBuilder;
  const Module &M;
  ValueEnumerator VE;
  uint64_t VSTOffsetPlaceholder = 0;
  uint64_t BitcodeStartBit;
  // attribute groups none of whose attributes LLVM 15 has: omitted from groups and lists
  DenseSet<unsigned> EmptyGroups;

  unsigned getEncodedAlign(MaybeAlign Alignment) { return encode(Alignment); }

  void writeAttributeGroupTable() {
    const auto &AttrGrps = VE.getAttributeGroups();
    if (AttrGrps.empty())
      return;

    Stream.EnterSubblock(bitc::PARAMATTR_GROUP_BLOCK_ID, 3);
    SmallVector<uint64_t, 64> Record;
    for (auto Pair : AttrGrps) {
      Record.push_back(VE.getAttributeGroupID(Pair));
      Record.push_back(Pair.first);

      for (Attribute Attr : Pair.second) {
        if (!Attr.isStringAttribute()) {
          auto Kind = Attr.getKindAsEnum();
          auto Legacy = [&](unsigned Code) {
            Record.push_back(0);
            Record.push_back(Code);
          };
          if (Kind == Attribute::Memory) {
            MemoryEffects ME = Attr.getMemoryEffects();
            if (ME.doesNotAccessMemory()) {
              Legacy(bitc::ATTR_KIND_READ_NONE);
              continue;
            }
            if (ME.onlyReadsMemory())
              Legacy(bitc::ATTR_KIND_READ_ONLY);
            else if (ME.onlyWritesMemory())
              Legacy(bitc::ATTR_KIND_WRITEONLY);
            if (ME.onlyAccessesArgPointees())
              Legacy(bitc::ATTR_KIND_ARGMEMONLY);
            else if (ME.onlyAccessesInaccessibleMem())
              Legacy(bitc::ATTR_KIND_INACCESSIBLEMEM_ONLY);
            else if (ME.onlyAccessesInaccessibleOrArgMem())
              Legacy(bitc::ATTR_KIND_INACCESSIBLEMEM_OR_ARGMEMONLY);
            continue;
          }
          if (Kind == Attribute::Captures) {
            if (capturesNothing(Attr.getCaptureInfo()))
              Legacy(bitc::ATTR_KIND_NO_CAPTURE);
            continue;
          }
          uint64_t Code = getAttrKindEncoding(Kind);
          if (!Code)
            continue;
          if (Attr.isEnumAttribute()) {
            Record.push_back(0);
            Record.push_back(Code);
          } else if (Attr.isIntAttribute()) {
            Record.push_back(1);
            Record.push_back(Code);
            Record.push_back(Attr.getValueAsInt());
          } else if (Attr.isTypeAttribute()) {
            Type *Ty = Attr.getValueAsType();
            Record.push_back(Ty ? 6 : 5);
            Record.push_back(Code);
            if (Ty)
              Record.push_back(VE.getTypeID(Ty));
          } else {
            llvm_unreachable("unsupported attribute form");
          }
          continue;
        }
        StringRef Kind = Attr.getKindAsString();
        StringRef Val = Attr.getValueAsString();
        Record.push_back(Val.empty() ? 3 : 4);
        Record.append(Kind.begin(), Kind.end());
        Record.push_back(0);
        if (!Val.empty()) {
          Record.append(Val.begin(), Val.end());
          Record.push_back(0);
        }
      }

      if (Record.size() > 2)
        Stream.EmitRecord(bitc::PARAMATTR_GRP_CODE_ENTRY, Record);
      else
        EmptyGroups.insert(Record[0]);
      Record.clear();
    }
    Stream.ExitBlock();
  }

  void writeAttributeTable() {
    const auto &Attrs = VE.getAttributeLists();
    if (Attrs.empty())
      return;

    Stream.EnterSubblock(bitc::PARAMATTR_BLOCK_ID, 3);
    SmallVector<uint64_t, 64> Record;
    for (const AttributeList &AL : Attrs) {
      for (unsigned i : AL.indexes()) {
        AttributeSet AS = AL.getAttributes(i);
        if (AS.hasAttributes())
          if (unsigned Group = VE.getAttributeGroupID({i, AS}); !EmptyGroups.contains(Group))
            Record.push_back(Group);
      }
      Stream.EmitRecord(bitc::PARAMATTR_CODE_ENTRY, Record);
      Record.clear();
    }
    Stream.ExitBlock();
  }

  void writeTypeTable() {
    const auto &TypeList = VE.getTypes();
    Stream.EnterSubblock(bitc::TYPE_BLOCK_ID_NEW, 4);

    uint64_t NumBits = VE.computeBitsRequiredForTypeIndices();
    // keep the opaque pointer abbrev in place so later abbrev IDs stay identical
    emitAbbrev(Stream, {Lit(bitc::TYPE_CODE_OPAQUE_POINTER), Lit(0)});
    unsigned FunctionAbbrev = emitAbbrev(Stream, {Lit(bitc::TYPE_CODE_FUNCTION), Fixed(1), Arr, Fixed(NumBits)});
    unsigned StructAnonAbbrev = emitAbbrev(Stream, {Lit(bitc::TYPE_CODE_STRUCT_ANON), Fixed(1), Arr, Fixed(NumBits)});
    unsigned StructNameAbbrev = emitAbbrev(Stream, {Lit(bitc::TYPE_CODE_STRUCT_NAME), Arr, Char6});
    unsigned StructNamedAbbrev = emitAbbrev(Stream, {Lit(bitc::TYPE_CODE_STRUCT_NAMED), Fixed(1), Arr, Fixed(NumBits)});
    unsigned ArrayAbbrev = emitAbbrev(Stream, {Lit(bitc::TYPE_CODE_ARRAY), VBR(8), Fixed(NumBits)});

    SmallVector<uint64_t, 64> TypeVals;
    TypeVals.push_back(TypeList.size());
    Stream.EmitRecord(bitc::TYPE_CODE_NUMENTRY, TypeVals);
    TypeVals.clear();

    for (Type *T : TypeList) {
      unsigned AbbrevToUse = 0;
      unsigned Code = 0;

      switch (T->getTypeID()) {
      case Type::VoidTyID: Code = bitc::TYPE_CODE_VOID; break;
      case Type::HalfTyID: Code = bitc::TYPE_CODE_HALF; break;
      case Type::FloatTyID: Code = bitc::TYPE_CODE_FLOAT; break;
      case Type::DoubleTyID: Code = bitc::TYPE_CODE_DOUBLE; break;
      case Type::LabelTyID: Code = bitc::TYPE_CODE_LABEL; break;
      case Type::MetadataTyID: Code = bitc::TYPE_CODE_METADATA; break;
      case Type::IntegerTyID:
        Code = bitc::TYPE_CODE_INTEGER;
        TypeVals.push_back(cast<IntegerType>(T)->getBitWidth());
        break;
      case Type::TypedPointerTyID: {
        auto *PTy = cast<TypedPointerType>(T);
        Code = bitc::TYPE_CODE_POINTER;
        TypeVals.push_back(VE.getTypeID(PTy->getElementType()));
        TypeVals.push_back(PTy->getAddressSpace());
        break;
      }
      case Type::FunctionTyID: {
        auto *FT = cast<FunctionType>(T);
        Code = bitc::TYPE_CODE_FUNCTION;
        TypeVals.push_back(FT->isVarArg());
        TypeVals.push_back(VE.getTypeID(FT->getReturnType()));
        for (Type *Param : FT->params())
          TypeVals.push_back(VE.getTypeID(Param));
        AbbrevToUse = FunctionAbbrev;
        break;
      }
      case Type::StructTyID: {
        auto *ST = cast<StructType>(T);
        TypeVals.push_back(ST->isPacked());
        for (Type *ET : ST->isLiteral() ? ST->elements() : VE.TY.body(ST))
          TypeVals.push_back(VE.getTypeID(ET));
        if (ST->isLiteral()) {
          Code = bitc::TYPE_CODE_STRUCT_ANON;
          AbbrevToUse = StructAnonAbbrev;
        } else {
          Code = ST->isOpaque() ? bitc::TYPE_CODE_OPAQUE : bitc::TYPE_CODE_STRUCT_NAMED;
          if (!ST->isOpaque())
            AbbrevToUse = StructNamedAbbrev;
          if (!ST->getName().empty())
            writeStringRecord(Stream, bitc::TYPE_CODE_STRUCT_NAME, ST->getName(), StructNameAbbrev);
        }
        break;
      }
      case Type::ArrayTyID: {
        auto *AT = cast<ArrayType>(T);
        Code = bitc::TYPE_CODE_ARRAY;
        TypeVals.push_back(AT->getNumElements());
        TypeVals.push_back(VE.getTypeID(AT->getElementType()));
        AbbrevToUse = ArrayAbbrev;
        break;
      }
      case Type::FixedVectorTyID: {
        auto *VT = cast<FixedVectorType>(T);
        Code = bitc::TYPE_CODE_VECTOR;
        TypeVals.push_back(VT->getNumElements());
        TypeVals.push_back(VE.getTypeID(VT->getElementType()));
        break;
      }
      default:
        llvm_unreachable("unsupported type in AIR bitcode");
      }

      Stream.EmitRecord(Code, TypeVals, AbbrevToUse);
      TypeVals.clear();
    }

    Stream.ExitBlock();
  }

  void writeValueSymbolTableForwardDecl() {
    unsigned VSTOffsetAbbrev = emitAbbrev(Stream, {Lit(bitc::MODULE_CODE_VSTOFFSET), Fixed(32)});
    uint64_t Vals[] = {bitc::MODULE_CODE_VSTOFFSET, 0};
    Stream.EmitRecordWithAbbrev(VSTOffsetAbbrev, Vals);
    VSTOffsetPlaceholder = Stream.GetCurrentBitNo() - 32;
  }

  void writeModuleInfo() {
    if (!M.getTargetTriple().empty())
      writeStringRecord(Stream, bitc::MODULE_CODE_TRIPLE, M.getTargetTriple().str(), 0);
    if (!M.getDataLayoutStr().empty())
      writeStringRecord(Stream, bitc::MODULE_CODE_DATALAYOUT, M.getDataLayoutStr(), 0);

    std::map<std::string, unsigned> SectionMap;
    auto AddSection = [&](StringRef Section) {
      unsigned &Entry = SectionMap[std::string(Section)];
      if (!Entry) {
        writeStringRecord(Stream, bitc::MODULE_CODE_SECTIONNAME, Section, 0);
        Entry = SectionMap.size();
      }
    };
    MaybeAlign MaxGVarAlignment;
    unsigned MaxGlobalType = 0;
    for (const GlobalVariable &GV : M.globals()) {
      if (MaybeAlign A = GV.getAlign())
        MaxGVarAlignment = !MaxGVarAlignment ? *A : std::max(*MaxGVarAlignment, *A);
      MaxGlobalType = std::max(MaxGlobalType, VE.getTypeID(GV.getValueType()));
      if (GV.hasSection())
        AddSection(GV.getSection());
    }
    for (const Function &F : M)
      if (F.hasSection())
        AddSection(F.getSection());

    unsigned SimpleGVarAbbrev = 0;
    if (!M.global_empty()) {
      BitCodeAbbrevOp AlignOp = MaxGVarAlignment ? Fixed(Log2_32_Ceil(getEncodedAlign(MaxGVarAlignment) + 1)) : Lit(0);
      BitCodeAbbrevOp SecOp = SectionMap.empty() ? Lit(0) : Fixed(Log2_32_Ceil(SectionMap.size() + 1));
      SimpleGVarAbbrev = emitAbbrev(Stream, {Lit(bitc::MODULE_CODE_GLOBALVAR), VBR(8), VBR(8),
                                             Fixed(Log2_32_Ceil(MaxGlobalType + 1)), VBR(6), VBR(6), Fixed(5),
                                             AlignOp, SecOp});
    }

    SmallVector<uint64_t, 64> Vals;
    {
      StringEncoding Bits = getStringEncoding(M.getSourceFileName());
      BitCodeAbbrevOp CharOp = Bits == SE_Char6 ? Char6 : Bits == SE_Fixed7 ? Fixed(7) : Fixed(8);
      unsigned FilenameAbbrev = emitAbbrev(Stream, {Lit(bitc::MODULE_CODE_SOURCE_FILENAME), Arr, CharOp});
      for (char P : M.getSourceFileName())
        Vals.push_back((unsigned char)P);
      Stream.EmitRecord(bitc::MODULE_CODE_SOURCE_FILENAME, Vals, FilenameAbbrev);
      Vals.clear();
    }

    for (const GlobalVariable &GV : M.globals()) {
      unsigned AbbrevToUse = 0;
      Vals.assign({StrtabBuilder.add(GV.getName()), GV.getName().size(), VE.getTypeID(GV.getValueType()),
                   uint64_t(GV.getType()->getAddressSpace()) << 2 | 2 | GV.isConstant(),
                   GV.isDeclaration() ? 0 : (VE.getValueID(GV.getInitializer()) + 1), getEncodedLinkage(GV),
                   getEncodedAlign(GV.getAlign()),
                   GV.hasSection() ? SectionMap[std::string(GV.getSection())] : 0});
      if (GV.getVisibility() != GlobalValue::DefaultVisibility ||
          GV.getUnnamedAddr() != GlobalValue::UnnamedAddr::None || GV.hasAttributes() || GV.isDSOLocal()) {
        auto AL = GV.getAttributesAsList(AttributeList::FunctionIndex);
        Vals.append({getEncodedVisibility(GV), 0, getEncodedUnnamedAddr(GV), 0, 0, 0, VE.getAttributeListID(AL),
                     GV.isDSOLocal(), StrtabBuilder.add(""), 0, 0, 0});
      } else {
        AbbrevToUse = SimpleGVarAbbrev;
      }
      Stream.EmitRecord(bitc::MODULE_CODE_GLOBALVAR, Vals, AbbrevToUse);
      Vals.clear();
    }

    for (const Function &F : M) {
      uint64_t Record[] = {
          StrtabBuilder.add(F.getName()), F.getName().size(), VE.getTypeID(VE.TY.function(&F)), F.getCallingConv(),
          F.isDeclaration(), getEncodedLinkage(F), VE.getAttributeListID(F.getAttributes()),
          getEncodedAlign(F.getAlign()), F.hasSection() ? SectionMap[std::string(F.getSection())] : 0,
          getEncodedVisibility(F), 0, getEncodedUnnamedAddr(F), 0, 0, 0, 0, 0, F.isDSOLocal(), F.getAddressSpace(),
          StrtabBuilder.add(""), 0, getEncodedAlign(F.getPreferredAlignment()),
      };
      Stream.EmitRecord(bitc::MODULE_CODE_FUNCTION, Record, 0);
    }

    writeValueSymbolTableForwardDecl();
  }

  void writeNamedMetadata(SmallVectorImpl<uint64_t> &Record) {
    if (M.named_metadata_empty())
      return;

    unsigned Abbrev = emitAbbrev(Stream, {Lit(bitc::METADATA_NAME), Arr, Fixed(8)});
    for (const NamedMDNode &NMD : M.named_metadata()) {
      StringRef Str = NMD.getName();
      Record.append(Str.bytes_begin(), Str.bytes_end());
      Stream.EmitRecord(bitc::METADATA_NAME, Record, Abbrev);
      Record.clear();

      for (const MDNode *N : NMD.operands())
        Record.push_back(VE.getMetadataID(N));
      Stream.EmitRecord(bitc::METADATA_NAMED_NODE, Record, 0);
      Record.clear();
    }
  }

  void writeMetadataStrings(ArrayRef<const Metadata *> Strings, SmallVectorImpl<uint64_t> &Record) {
    if (Strings.empty())
      return;

    Record.push_back(bitc::METADATA_STRINGS);
    Record.push_back(Strings.size());

    SmallString<256> StrBlob;
    {
      BitstreamWriter W(StrBlob);
      for (const Metadata *MD : Strings)
        W.EmitVBR(cast<MDString>(MD)->getLength(), 6);
      W.FlushToWord();
    }
    Record.push_back(StrBlob.size());
    for (const Metadata *MD : Strings)
      StrBlob.append(cast<MDString>(MD)->getString());

    unsigned Abbrev = emitAbbrev(Stream, {Lit(bitc::METADATA_STRINGS), VBR(6), VBR(6), Blob});
    Stream.EmitRecordWithBlob(Abbrev, Record, StrBlob);
    Record.clear();
  }

  void writeMetadataRecords(ArrayRef<const Metadata *> MDs, SmallVectorImpl<uint64_t> &Record,
                            std::vector<uint64_t> *IndexPos = nullptr) {
    for (const Metadata *MD : MDs) {
      if (IndexPos)
        IndexPos->push_back(Stream.GetCurrentBitNo());
      if (const auto *N = dyn_cast<MDTuple>(MD)) {
        assert(N->isResolved() && "Expected forward references to be resolved");
        for (const MDOperand &MDO : N->operands())
          Record.push_back(VE.getMetadataOrNullID(MDO));
        Stream.EmitRecord(N->isDistinct() ? bitc::METADATA_DISTINCT_NODE : bitc::METADATA_NODE, Record, 0);
      } else if (const auto *VAM = dyn_cast<ValueAsMetadata>(MD)) {
        Value *V = VAM->getValue();
        Record.push_back(VE.getTypeID(VE.TY.of(V)));
        Record.push_back(VE.getValueID(V));
        Stream.EmitRecord(bitc::METADATA_VALUE, Record, 0);
      } else {
        llvm_unreachable("unsupported metadata node in AIR bitcode");
      }
      Record.clear();
    }
  }

  void pushGlobalMetadataAttachment(SmallVectorImpl<uint64_t> &Record, const GlobalObject &GO) {
    SmallVector<std::pair<unsigned, MDNode *>, 4> MDs;
    GO.getAllMetadata(MDs);
    for (const auto &[ID, MD] : MDs) {
      Record.push_back(ID);
      Record.push_back(VE.getMetadataID(MD));
    }
  }

  void writeModuleMetadata() {
    if (!VE.hasMDs() && M.named_metadata_empty())
      return;

    Stream.EnterSubblock(bitc::METADATA_BLOCK_ID, 4);
    SmallVector<uint64_t, 64> Record;

    // keep the unused debug abbrevs so OffsetAbbrev and IndexAbbrev keep their exact IDs
    emitAbbrev(Stream, {Lit(bitc::METADATA_LOCATION), Fixed(1), VBR(6), VBR(8), VBR(6), VBR(6), Fixed(1), VBR(6),
                        Fixed(3)});
    emitAbbrev(Stream, {Lit(bitc::METADATA_GENERIC_DEBUG), Fixed(1), VBR(6), Fixed(1), VBR(6), Arr, VBR(6)});
    unsigned OffsetAbbrev = emitAbbrev(Stream, {Lit(bitc::METADATA_INDEX_OFFSET), Fixed(32), Fixed(32)});
    unsigned IndexAbbrev = emitAbbrev(Stream, {Lit(bitc::METADATA_INDEX), Arr, VBR(6)});

    writeMetadataStrings(VE.getMDStrings(), Record);

    if (VE.getNonMDStrings().size() > IndexThreshold) {
      uint64_t Vals[] = {0, 0};
      Stream.EmitRecord(bitc::METADATA_INDEX_OFFSET, Vals, OffsetAbbrev);
    }

    uint64_t IndexOffsetRecordBitPos = Stream.GetCurrentBitNo();
    std::vector<uint64_t> IndexPos;
    IndexPos.reserve(VE.getNonMDStrings().size());

    writeMetadataRecords(VE.getNonMDStrings(), Record, &IndexPos);

    if (VE.getNonMDStrings().size() > IndexThreshold) {
      Stream.BackpatchWord64(IndexOffsetRecordBitPos - 64, Stream.GetCurrentBitNo() - IndexOffsetRecordBitPos);
      uint64_t PreviousValue = IndexOffsetRecordBitPos;
      for (auto &Elt : IndexPos) {
        uint64_t Delta = Elt - PreviousValue;
        PreviousValue = Elt;
        Elt = Delta;
      }
      Stream.EmitRecord(bitc::METADATA_INDEX, IndexPos, IndexAbbrev);
    }

    writeNamedMetadata(Record);

    auto AddDeclAttachedMetadata = [&](const GlobalObject &GO) {
      SmallVector<uint64_t, 4> Rec;
      Rec.push_back(VE.getValueID(&GO));
      pushGlobalMetadataAttachment(Rec, GO);
      Stream.EmitRecord(bitc::METADATA_GLOBAL_DECL_ATTACHMENT, Rec);
    };
    for (const Function &F : M)
      if (F.isDeclaration() && F.hasMetadata())
        AddDeclAttachedMetadata(F);
    for (const GlobalVariable &GV : M.globals())
      if (GV.hasMetadata())
        AddDeclAttachedMetadata(GV);

    Stream.ExitBlock();
  }

  void writeFunctionMetadata() {
    if (!VE.hasMDs())
      return;
    Stream.EnterSubblock(bitc::METADATA_BLOCK_ID, 3);
    SmallVector<uint64_t, 64> Record;
    writeMetadataStrings(VE.getMDStrings(), Record);
    writeMetadataRecords(VE.getNonMDStrings(), Record);
    Stream.ExitBlock();
  }

  void writeFunctionMetadataAttachment(const Function &F) {
    Stream.EnterSubblock(bitc::METADATA_ATTACHMENT_ID, 3);
    SmallVector<uint64_t, 64> Record;

    if (F.hasMetadata()) {
      pushGlobalMetadataAttachment(Record, F);
      Stream.EmitRecord(bitc::METADATA_ATTACHMENT, Record, 0);
      Record.clear();
    }

    SmallVector<std::pair<unsigned, MDNode *>, 4> MDs;
    for (const BasicBlock &BB : F)
      for (const Instruction &I : BB) {
        MDs.clear();
        I.getAllMetadataOtherThanDebugLoc(MDs);
        if (MDs.empty())
          continue;
        Record.push_back(VE.getInstructionID(&I));
        for (const auto &[ID, MD] : MDs) {
          Record.push_back(ID);
          Record.push_back(VE.getMetadataID(MD));
        }
        Stream.EmitRecord(bitc::METADATA_ATTACHMENT, Record, 0);
        Record.clear();
      }

    Stream.ExitBlock();
  }

  void writeModuleMetadataKinds() {
    auto Kinds = VE.getMetadataKinds();
    if (Kinds.empty())
      return;

    SmallVector<StringRef, 8> Names;
    M.getMDKindNames(Names);
    Stream.EnterSubblock(bitc::METADATA_KIND_BLOCK_ID, 3);
    SmallVector<uint64_t, 64> Record;
    for (unsigned MDKindID : Kinds) {
      Record.push_back(MDKindID);
      StringRef KName = Names[MDKindID];
      Record.append(KName.begin(), KName.end());
      Stream.EmitRecord(bitc::METADATA_KIND, Record, 0);
      Record.clear();
    }
    Stream.ExitBlock();
  }

  void writeSyncScopeNames() {
    SmallVector<StringRef, 8> SSNs;
    M.getContext().getSyncScopeNames(SSNs);
    if (SSNs.empty())
      return;

    Stream.EnterSubblock(bitc::SYNC_SCOPE_NAMES_BLOCK_ID, 2);
    SmallVector<uint64_t, 64> Record;
    for (auto SSN : SSNs) {
      Record.append(SSN.begin(), SSN.end());
      Stream.EmitRecord(bitc::SYNC_SCOPE_NAME, Record, 0);
      Record.clear();
    }
    Stream.ExitBlock();
  }

  void writeConstants(unsigned FirstVal, unsigned LastVal, bool isGlobal) {
    if (FirstVal == LastVal)
      return;

    Stream.EnterSubblock(bitc::CONSTANTS_BLOCK_ID, 4);

    unsigned AggregateAbbrev = 0;
    unsigned String8Abbrev = 0;
    unsigned CString7Abbrev = 0;
    unsigned CString6Abbrev = 0;
    if (isGlobal) {
      AggregateAbbrev = emitAbbrev(Stream, {Lit(bitc::CST_CODE_AGGREGATE), Arr, Fixed(Log2_32_Ceil(LastVal + 1))});
      String8Abbrev = emitAbbrev(Stream, {Lit(bitc::CST_CODE_STRING), Arr, Fixed(8)});
      CString7Abbrev = emitAbbrev(Stream, {Lit(bitc::CST_CODE_CSTRING), Arr, Fixed(7)});
      CString6Abbrev = emitAbbrev(Stream, {Lit(bitc::CST_CODE_CSTRING), Arr, Char6});
    }

    SmallVector<uint64_t, 64> Record;
    const auto &Vals = VE.getValues();
    Type *LastTy = nullptr;
    for (unsigned i = FirstVal; i != LastVal; ++i) {
      const Value *V = Vals[i].first;
      if (VE.TY.of(V) != LastTy) {
        LastTy = VE.TY.of(V);
        Record.push_back(VE.getTypeID(LastTy));
        Stream.EmitRecord(bitc::CST_CODE_SETTYPE, Record, CONSTANTS_SETTYPE_ABBREV);
        Record.clear();
      }

      const Constant *C = cast<Constant>(V);
      unsigned Code = 0;
      unsigned AbbrevToUse = 0;
      if (C->isNullValue()) {
        Code = bitc::CST_CODE_NULL;
      } else if (isa<PoisonValue>(C)) {
        Code = bitc::CST_CODE_POISON;
      } else if (isa<UndefValue>(C)) {
        Code = bitc::CST_CODE_UNDEF;
      } else if ((isa<ConstantInt>(C) || isa<ConstantFP>(C)) && C->getType()->isVectorTy()) {
        // LLVM 15 reads a scalar record of a vector type as undef, so write a splat as an aggregate
        Code = bitc::CST_CODE_AGGREGATE;
        unsigned Element = VE.getValueID(C->getSplatValue());
        Record.assign(cast<FixedVectorType>(C->getType())->getNumElements(), Element);
        AbbrevToUse = AggregateAbbrev;
      } else if (const auto *IV = dyn_cast<ConstantInt>(C)) {
        if (IV->getBitWidth() <= 64) {
          emitSignedInt64(Record, IV->getSExtValue());
          Code = bitc::CST_CODE_INTEGER;
          AbbrevToUse = CONSTANTS_INTEGER_ABBREV;
        } else {
          emitWideAPInt(Record, IV->getValue());
          Code = bitc::CST_CODE_WIDE_INTEGER;
        }
      } else if (const auto *CFP = dyn_cast<ConstantFP>(C)) {
        Code = bitc::CST_CODE_FLOAT;
        Record.push_back(CFP->getValueAPF().bitcastToAPInt().getZExtValue());
      } else if (const auto *CDS = dyn_cast<ConstantDataSequential>(C)) {
        if (CDS->isString()) {
          uint64_t NumElts = CDS->getNumElements();
          if (CDS->isCString()) {
            Code = bitc::CST_CODE_CSTRING;
            --NumElts;
          } else {
            Code = bitc::CST_CODE_STRING;
            AbbrevToUse = String8Abbrev;
          }
          bool isCStr7 = Code == bitc::CST_CODE_CSTRING;
          bool isCStrChar6 = Code == bitc::CST_CODE_CSTRING;
          for (uint64_t j = 0; j != NumElts; ++j) {
            unsigned char Ch = CDS->getElementAsInteger(j);
            Record.push_back(Ch);
            isCStr7 &= (Ch & 128) == 0;
            if (isCStrChar6)
              isCStrChar6 = BitCodeAbbrevOp::isChar6(Ch);
          }
          if (isCStrChar6)
            AbbrevToUse = CString6Abbrev;
          else if (isCStr7)
            AbbrevToUse = CString7Abbrev;
        } else {
          Code = bitc::CST_CODE_DATA;
          bool IsInt = isa<IntegerType>(CDS->getElementType());
          for (uint64_t j = 0, e = CDS->getNumElements(); j != e; ++j)
            Record.push_back(IsInt ? CDS->getElementAsInteger(j)
                                   : CDS->getElementAsAPFloat(j).bitcastToAPInt().getLimitedValue());
        }
      } else if (isa<ConstantAggregate>(C)) {
        Code = bitc::CST_CODE_AGGREGATE;
        for (const Value *Op : C->operands())
          Record.push_back(VE.getValueID(Op));
        AbbrevToUse = AggregateAbbrev;
      } else {
        llvm_unreachable("unsupported constant in AIR bitcode");
      }
      Stream.EmitRecord(Code, Record, AbbrevToUse);
      Record.clear();
    }

    Stream.ExitBlock();
  }

  void writeModuleConstants() {
    const auto &Vals = VE.getValues();
    for (unsigned i = 0, e = Vals.size(); i != e; ++i)
      if (!isa<GlobalValue>(Vals[i].first)) {
        writeConstants(i, e, true);
        return;
      }
  }

  bool pushValueAndType(const Value *V, unsigned InstID, SmallVectorImpl<unsigned> &Vals) {
    unsigned ValID = VE.getValueID(V);
    Vals.push_back(InstID - ValID);
    if (ValID >= InstID) {
      Vals.push_back(VE.getTypeID(VE.TY.of(V)));
      return true;
    }
    return false;
  }

  void pushValue(const Value *V, unsigned InstID, SmallVectorImpl<unsigned> &Vals) {
    Vals.push_back(InstID - VE.getValueID(V));
  }

  void pushValueSigned(const Value *V, unsigned InstID, SmallVectorImpl<uint64_t> &Vals) {
    int64_t Diff = (int32_t)InstID - (int32_t)VE.getValueID(V);
    emitSignedInt64(Vals, Diff);
  }

  void writeInstruction(const Instruction &I, unsigned InstID, SmallVectorImpl<unsigned> &Vals) {
    unsigned Code = 0;
    unsigned AbbrevToUse = 0;
    VE.setInstructionID(&I);

    switch (I.getOpcode()) {
    default:
      if (Instruction::isCast(I.getOpcode())) {
        Code = bitc::FUNC_CODE_INST_CAST;
        if (!pushValueAndType(I.getOperand(0), InstID, Vals))
          AbbrevToUse = FUNCTION_INST_CAST_ABBREV;
        Vals.push_back(VE.getTypeID(VE.TY.of(&I)));
        Vals.push_back(getEncodedCastOpcode(I.getOpcode()));
      } else if (isa<BinaryOperator>(I)) {
        Code = bitc::FUNC_CODE_INST_BINOP;
        if (!pushValueAndType(I.getOperand(0), InstID, Vals))
          AbbrevToUse = FUNCTION_INST_BINOP_ABBREV;
        pushValue(I.getOperand(1), InstID, Vals);
        Vals.push_back(getEncodedBinaryOpcode(I.getOpcode()));
        if (uint64_t Flags = getOptimizationFlags(&I)) {
          if (AbbrevToUse == FUNCTION_INST_BINOP_ABBREV)
            AbbrevToUse = FUNCTION_INST_BINOP_FLAGS_ABBREV;
          Vals.push_back(Flags);
        }
      } else {
        llvm_unreachable("unsupported instruction in AIR bitcode");
      }
      break;
    case Instruction::FNeg:
      Code = bitc::FUNC_CODE_INST_UNOP;
      if (!pushValueAndType(I.getOperand(0), InstID, Vals))
        AbbrevToUse = FUNCTION_INST_UNOP_ABBREV;
      Vals.push_back(bitc::UNOP_FNEG);
      if (uint64_t Flags = getOptimizationFlags(&I)) {
        if (AbbrevToUse == FUNCTION_INST_UNOP_ABBREV)
          AbbrevToUse = FUNCTION_INST_UNOP_FLAGS_ABBREV;
        Vals.push_back(Flags);
      }
      break;
    case Instruction::GetElementPtr: {
      Code = bitc::FUNC_CODE_INST_GEP;
      AbbrevToUse = FUNCTION_INST_GEP_ABBREV;
      const auto &GEP = cast<GetElementPtrInst>(I);
      Vals.push_back(GEP.isInBounds());
      Vals.push_back(VE.getTypeID(VE.TY.source(&GEP)));
      for (const Value *Op : I.operands())
        pushValueAndType(Op, InstID, Vals);
      break;
    }
    case Instruction::ExtractValue: {
      Code = bitc::FUNC_CODE_INST_EXTRACTVAL;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      const auto &EVI = cast<ExtractValueInst>(I);
      Vals.append(EVI.idx_begin(), EVI.idx_end());
      break;
    }
    case Instruction::InsertValue: {
      Code = bitc::FUNC_CODE_INST_INSERTVAL;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      pushValueAndType(I.getOperand(1), InstID, Vals);
      const auto &IVI = cast<InsertValueInst>(I);
      Vals.append(IVI.idx_begin(), IVI.idx_end());
      break;
    }
    case Instruction::Select:
      Code = bitc::FUNC_CODE_INST_VSELECT;
      pushValueAndType(I.getOperand(1), InstID, Vals);
      pushValue(I.getOperand(2), InstID, Vals);
      pushValueAndType(I.getOperand(0), InstID, Vals);
      if (uint64_t Flags = getOptimizationFlags(&I))
        Vals.push_back(Flags);
      break;
    case Instruction::ExtractElement:
      Code = bitc::FUNC_CODE_INST_EXTRACTELT;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      pushValueAndType(I.getOperand(1), InstID, Vals);
      break;
    case Instruction::InsertElement:
      Code = bitc::FUNC_CODE_INST_INSERTELT;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      pushValue(I.getOperand(1), InstID, Vals);
      pushValueAndType(I.getOperand(2), InstID, Vals);
      break;
    case Instruction::ShuffleVector:
      Code = bitc::FUNC_CODE_INST_SHUFFLEVEC;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      pushValue(I.getOperand(1), InstID, Vals);
      pushValue(cast<ShuffleVectorInst>(I).getShuffleMaskForBitcode(), InstID, Vals);
      break;
    case Instruction::ICmp:
    case Instruction::FCmp:
      Code = bitc::FUNC_CODE_INST_CMP2;
      AbbrevToUse = pushValueAndType(I.getOperand(0), InstID, Vals) ? 0 : FUNCTION_INST_CMP_ABBREV;
      pushValue(I.getOperand(1), InstID, Vals);
      Vals.push_back(cast<CmpInst>(I).getPredicate());
      if (uint64_t Flags = getOptimizationFlags(&I)) {
        Vals.push_back(Flags);
        if (AbbrevToUse)
          AbbrevToUse = FUNCTION_INST_CMP_FLAGS_ABBREV;
      }
      break;
    case Instruction::Ret:
      Code = bitc::FUNC_CODE_INST_RET;
      if (I.getNumOperands() == 0)
        AbbrevToUse = FUNCTION_INST_RET_VOID_ABBREV;
      else if (!pushValueAndType(I.getOperand(0), InstID, Vals))
        AbbrevToUse = FUNCTION_INST_RET_VAL_ABBREV;
      break;
    case Instruction::UncondBr:
      Code = bitc::FUNC_CODE_INST_BR;
      AbbrevToUse = FUNCTION_INST_BR_UNCOND_ABBREV;
      Vals.push_back(VE.getValueID(cast<UncondBrInst>(I).getSuccessor(0)));
      break;
    case Instruction::CondBr: {
      Code = bitc::FUNC_CODE_INST_BR;
      AbbrevToUse = FUNCTION_INST_BR_COND_ABBREV;
      const auto &BI = cast<CondBrInst>(I);
      Vals.push_back(VE.getValueID(BI.getSuccessor(0)));
      Vals.push_back(VE.getValueID(BI.getSuccessor(1)));
      pushValue(BI.getCondition(), InstID, Vals);
      break;
    }
    case Instruction::Switch: {
      Code = bitc::FUNC_CODE_INST_SWITCH;
      const auto &SI = cast<SwitchInst>(I);
      Vals.push_back(VE.getTypeID(SI.getCondition()->getType()));
      pushValue(SI.getCondition(), InstID, Vals);
      Vals.push_back(VE.getValueID(SI.getDefaultDest()));
      for (auto Case : SI.cases()) {
        Vals.push_back(VE.getValueID(Case.getCaseValue()));
        Vals.push_back(VE.getValueID(Case.getCaseSuccessor()));
      }
      break;
    }
    case Instruction::Unreachable:
      Code = bitc::FUNC_CODE_INST_UNREACHABLE;
      AbbrevToUse = FUNCTION_INST_UNREACHABLE_ABBREV;
      break;
    case Instruction::PHI: {
      const auto &PN = cast<PHINode>(I);
      SmallVector<uint64_t, 128> Vals64;
      Vals64.push_back(VE.getTypeID(VE.TY.of(&PN)));
      for (unsigned i = 0, e = PN.getNumIncomingValues(); i != e; ++i) {
        pushValueSigned(PN.getIncomingValue(i), InstID, Vals64);
        Vals64.push_back(VE.getValueID(PN.getIncomingBlock(i)));
      }
      if (uint64_t Flags = getOptimizationFlags(&I))
        Vals64.push_back(Flags);
      Stream.EmitRecord(bitc::FUNC_CODE_INST_PHI, Vals64, 0);
      return;
    }
    case Instruction::Alloca: {
      Code = bitc::FUNC_CODE_INST_ALLOCA;
      const auto &AI = cast<AllocaInst>(I);
      Vals.push_back(VE.getTypeID(mullion::air::bitcode::Typing::pointee(VE.TY.of(&AI))));
      Vals.push_back(VE.getTypeID(VE.TY.of(I.getOperand(0))));
      Vals.push_back(VE.getValueID(I.getOperand(0)));
      using APV = AllocaPackedValues;
      unsigned Packed = 0;
      unsigned EncodedAlign = getEncodedAlign(AI.getAlign());
      Bitfield::set<APV::AlignLower>(Packed, EncodedAlign & ((1 << APV::AlignLower::Bits) - 1));
      Bitfield::set<APV::AlignUpper>(Packed, EncodedAlign >> APV::AlignLower::Bits);
      Bitfield::set<APV::ExplicitType>(Packed, true);
      Vals.push_back(Packed);
      if (unsigned AS = AI.getAddressSpace(); AS != M.getDataLayout().getAllocaAddrSpace())
        Vals.push_back(AS);
      break;
    }
    case Instruction::Load: {
      const auto &LI = cast<LoadInst>(I);
      if (LI.isAtomic()) {
        Code = bitc::FUNC_CODE_INST_LOADATOMIC;
        pushValueAndType(I.getOperand(0), InstID, Vals);
      } else {
        Code = bitc::FUNC_CODE_INST_LOAD;
        if (!pushValueAndType(I.getOperand(0), InstID, Vals))
          AbbrevToUse = FUNCTION_INST_LOAD_ABBREV;
      }
      Vals.push_back(VE.getTypeID(VE.TY.of(&I)));
      Vals.push_back(getEncodedAlign(LI.getAlign()));
      Vals.push_back(LI.isVolatile());
      if (LI.isAtomic()) {
        Vals.push_back(getEncodedOrdering(LI.getOrdering()));
        Vals.push_back(unsigned(LI.getSyncScopeID()));
      }
      break;
    }
    case Instruction::Store: {
      const auto &SI = cast<StoreInst>(I);
      Code = SI.isAtomic() ? bitc::FUNC_CODE_INST_STOREATOMIC : bitc::FUNC_CODE_INST_STORE;
      if (!SI.isAtomic())
        AbbrevToUse = FUNCTION_INST_STORE_ABBREV;
      if (pushValueAndType(I.getOperand(1), InstID, Vals))
        AbbrevToUse = 0;
      if (pushValueAndType(I.getOperand(0), InstID, Vals))
        AbbrevToUse = 0;
      Vals.push_back(getEncodedAlign(SI.getAlign()));
      Vals.push_back(SI.isVolatile());
      if (SI.isAtomic()) {
        Vals.push_back(getEncodedOrdering(SI.getOrdering()));
        Vals.push_back(unsigned(SI.getSyncScopeID()));
      }
      break;
    }
    case Instruction::AtomicCmpXchg: {
      const auto &CX = cast<AtomicCmpXchgInst>(I);
      Code = bitc::FUNC_CODE_INST_CMPXCHG;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      pushValueAndType(I.getOperand(1), InstID, Vals);
      pushValue(I.getOperand(2), InstID, Vals);
      Vals.push_back(CX.isVolatile());
      Vals.push_back(getEncodedOrdering(CX.getSuccessOrdering()));
      Vals.push_back(unsigned(CX.getSyncScopeID()));
      Vals.push_back(getEncodedOrdering(CX.getFailureOrdering()));
      Vals.push_back(CX.isWeak());
      Vals.push_back(getEncodedAlign(CX.getAlign()));
      break;
    }
    case Instruction::AtomicRMW: {
      const auto &RMW = cast<AtomicRMWInst>(I);
      Code = bitc::FUNC_CODE_INST_ATOMICRMW;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      pushValueAndType(I.getOperand(1), InstID, Vals);
      Vals.push_back(getEncodedRMWOperation(RMW));
      Vals.push_back(RMW.isVolatile());
      Vals.push_back(getEncodedOrdering(RMW.getOrdering()));
      Vals.push_back(unsigned(RMW.getSyncScopeID()));
      Vals.push_back(getEncodedAlign(RMW.getAlign()));
      break;
    }
    case Instruction::Fence: {
      const auto &FI = cast<FenceInst>(I);
      Code = bitc::FUNC_CODE_INST_FENCE;
      Vals.push_back(getEncodedOrdering(FI.getOrdering()));
      Vals.push_back(unsigned(FI.getSyncScopeID()));
      break;
    }
    case Instruction::Call: {
      const auto &CI = cast<CallInst>(I);
      FunctionType *FTy = VE.TY.call(&CI);
      Code = bitc::FUNC_CODE_INST_CALL;
      Vals.push_back(VE.getAttributeListID(CI.getAttributes()));
      unsigned Flags = getOptimizationFlags(&I);
      Vals.push_back(CI.getCallingConv() << bitc::CALL_CCONV | unsigned(CI.isTailCall()) << bitc::CALL_TAIL |
                     unsigned(CI.isMustTailCall()) << bitc::CALL_MUSTTAIL | 1 << bitc::CALL_EXPLICIT_TYPE |
                     unsigned(CI.isNoTailCall()) << bitc::CALL_NOTAIL | unsigned(Flags != 0) << bitc::CALL_FMF);
      if (Flags != 0)
        Vals.push_back(Flags);
      Vals.push_back(VE.getTypeID(FTy));
      pushValueAndType(CI.getCalledOperand(), InstID, Vals);
      for (unsigned i = 0, e = FTy->getNumParams(); i != e; ++i)
        pushValue(CI.getArgOperand(i), InstID, Vals);
      if (FTy->isVarArg())
        for (unsigned i = FTy->getNumParams(), e = CI.arg_size(); i != e; ++i)
          pushValueAndType(CI.getArgOperand(i), InstID, Vals);
      break;
    }
    case Instruction::Freeze:
      Code = bitc::FUNC_CODE_INST_FREEZE;
      pushValueAndType(I.getOperand(0), InstID, Vals);
      break;
    }

    Stream.EmitRecord(Code, Vals, AbbrevToUse);
    Vals.clear();
  }

  void writeGlobalValueSymbolTable(DenseMap<const Function *, uint64_t> &FunctionToBitcodeIndex) {
    uint64_t VSTOffset = Stream.GetCurrentBitNo() - BitcodeStartBit;
    assert((VSTOffset & 31) == 0 && "VST block not 32-bit aligned");
    Stream.BackpatchWord(VSTOffsetPlaceholder, VSTOffset / 32 + 1);

    Stream.EnterSubblock(bitc::VALUE_SYMTAB_BLOCK_ID, 4);
    unsigned FnEntryAbbrev = emitAbbrev(Stream, {Lit(bitc::VST_CODE_FNENTRY), VBR(8), VBR(8)});

    for (const Function &F : M) {
      if (F.isDeclaration())
        continue;
      uint64_t BitcodeIndex = FunctionToBitcodeIndex[&F] - BitcodeStartBit;
      assert((BitcodeIndex & 31) == 0 && "function block not 32-bit aligned");
      uint64_t Record[] = {VE.getValueID(&F), BitcodeIndex / 32 + 1};
      Stream.EmitRecord(bitc::VST_CODE_FNENTRY, Record, FnEntryAbbrev);
    }
    Stream.ExitBlock();
  }

  void writeFunctionLevelValueSymbolTable(const ValueSymbolTable &VST) {
    if (VST.empty())
      return;

    Stream.EnterSubblock(bitc::VALUE_SYMTAB_BLOCK_ID, 4);
    SmallVector<uint64_t, 64> NameVals;
    for (const ValueName &Name : VST) {
      StringEncoding Bits = getStringEncoding(Name.getKey());
      unsigned AbbrevToUse = VST_ENTRY_8_ABBREV;
      NameVals.push_back(VE.getValueID(Name.getValue()));
      unsigned Code;
      if (isa<BasicBlock>(Name.getValue())) {
        Code = bitc::VST_CODE_BBENTRY;
        if (Bits == SE_Char6)
          AbbrevToUse = VST_BBENTRY_6_ABBREV;
      } else {
        Code = bitc::VST_CODE_ENTRY;
        if (Bits == SE_Char6)
          AbbrevToUse = VST_ENTRY_6_ABBREV;
        else if (Bits == SE_Fixed7)
          AbbrevToUse = VST_ENTRY_7_ABBREV;
      }
      for (char P : Name.getKey())
        NameVals.push_back((unsigned char)P);
      Stream.EmitRecord(Code, NameVals, AbbrevToUse);
      NameVals.clear();
    }
    Stream.ExitBlock();
  }

  void writeFunction(const Function &F, DenseMap<const Function *, uint64_t> &FunctionToBitcodeIndex) {
    FunctionToBitcodeIndex[&F] = Stream.GetCurrentBitNo();

    Stream.EnterSubblock(bitc::FUNCTION_BLOCK_ID, 5);
    VE.incorporateFunction(F);

    SmallVector<unsigned, 64> Vals;
    Vals.push_back(VE.getBasicBlocks().size());
    Stream.EmitRecord(bitc::FUNC_CODE_DECLAREBLOCKS, Vals);
    Vals.clear();

    unsigned CstStart, CstEnd;
    VE.getFunctionConstantRange(CstStart, CstEnd);
    writeConstants(CstStart, CstEnd, false);
    writeFunctionMetadata();

    unsigned InstID = CstEnd;
    bool NeedsMetadataAttachment = F.hasMetadata();
    for (const BasicBlock &BB : F) {
      for (const Instruction &I : BB) {
        writeInstruction(I, InstID, Vals);
        if (!I.getType()->isVoidTy())
          ++InstID;
        NeedsMetadataAttachment |= I.hasMetadataOtherThanDebugLoc();
      }
    }

    if (auto *Symtab = F.getValueSymbolTable())
      writeFunctionLevelValueSymbolTable(*Symtab);
    if (NeedsMetadataAttachment)
      writeFunctionMetadataAttachment(F);

    VE.purgeFunction();
    Stream.ExitBlock();
  }

  void writeBlockInfo() {
    Stream.EnterBlockInfoBlock();
    BitCodeAbbrevOp TypeOp = Fixed(VE.computeBitsRequiredForTypeIndices());
    BitCodeAbbrevOp ValOp = VBR(6);
    auto Add = [&](unsigned BlockID, unsigned Expected, std::initializer_list<BitCodeAbbrevOp> Ops) {
      if (Stream.EmitBlockInfoAbbrev(BlockID, makeAbbrev(Ops)) != Expected)
        llvm_unreachable("Unexpected abbrev ordering!");
    };

    Add(bitc::VALUE_SYMTAB_BLOCK_ID, VST_ENTRY_8_ABBREV, {Fixed(3), VBR(8), Arr, Fixed(8)});
    Add(bitc::VALUE_SYMTAB_BLOCK_ID, VST_ENTRY_7_ABBREV, {Lit(bitc::VST_CODE_ENTRY), VBR(8), Arr, Fixed(7)});
    Add(bitc::VALUE_SYMTAB_BLOCK_ID, VST_ENTRY_6_ABBREV, {Lit(bitc::VST_CODE_ENTRY), VBR(8), Arr, Char6});
    Add(bitc::VALUE_SYMTAB_BLOCK_ID, VST_BBENTRY_6_ABBREV, {Lit(bitc::VST_CODE_BBENTRY), VBR(8), Arr, Char6});

    Add(bitc::CONSTANTS_BLOCK_ID, CONSTANTS_SETTYPE_ABBREV, {Lit(bitc::CST_CODE_SETTYPE), TypeOp});
    Add(bitc::CONSTANTS_BLOCK_ID, CONSTANTS_INTEGER_ABBREV, {Lit(bitc::CST_CODE_INTEGER), VBR(8)});
    Add(bitc::CONSTANTS_BLOCK_ID, CONSTANTS_BYTE_ABBREV, {Lit(bitc::CST_CODE_BYTE), VBR(8)});
    Add(bitc::CONSTANTS_BLOCK_ID, CONSTANTS_CE_CAST_Abbrev, {Lit(bitc::CST_CODE_CE_CAST), Fixed(4), TypeOp, VBR(8)});
    Add(bitc::CONSTANTS_BLOCK_ID, CONSTANTS_NULL_Abbrev, {Lit(bitc::CST_CODE_NULL)});

    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_LOAD_ABBREV, {Lit(bitc::FUNC_CODE_INST_LOAD), ValOp, TypeOp, VBR(4), Fixed(1)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_STORE_ABBREV, {Lit(bitc::FUNC_CODE_INST_STORE), ValOp, ValOp, VBR(4), Fixed(1)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_UNOP_ABBREV, {Lit(bitc::FUNC_CODE_INST_UNOP), ValOp, Fixed(4)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_UNOP_FLAGS_ABBREV, {Lit(bitc::FUNC_CODE_INST_UNOP), ValOp, Fixed(4), Fixed(8)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_BINOP_ABBREV, {Lit(bitc::FUNC_CODE_INST_BINOP), ValOp, ValOp, Fixed(4)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_BINOP_FLAGS_ABBREV, {Lit(bitc::FUNC_CODE_INST_BINOP), ValOp, ValOp, Fixed(4), Fixed(8)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_CAST_ABBREV, {Lit(bitc::FUNC_CODE_INST_CAST), ValOp, TypeOp, Fixed(4)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_CAST_FLAGS_ABBREV, {Lit(bitc::FUNC_CODE_INST_CAST), ValOp, TypeOp, Fixed(4), Fixed(9)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_RET_VOID_ABBREV, {Lit(bitc::FUNC_CODE_INST_RET)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_RET_VAL_ABBREV, {Lit(bitc::FUNC_CODE_INST_RET), ValOp});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_BR_UNCOND_ABBREV, {Lit(bitc::FUNC_CODE_INST_BR), ValOp});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_BR_COND_ABBREV, {Lit(bitc::FUNC_CODE_INST_BR), ValOp, ValOp, ValOp});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_UNREACHABLE_ABBREV, {Lit(bitc::FUNC_CODE_INST_UNREACHABLE)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_GEP_ABBREV, {Lit(bitc::FUNC_CODE_INST_GEP), Fixed(3), TypeOp, Arr, ValOp});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_CMP_ABBREV, {Lit(bitc::FUNC_CODE_INST_CMP2), ValOp, ValOp, Fixed(6)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_INST_CMP_FLAGS_ABBREV, {Lit(bitc::FUNC_CODE_INST_CMP2), ValOp, ValOp, Fixed(6), Fixed(8)});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_DEBUG_RECORD_VALUE_ABBREV,
        {Lit(bitc::FUNC_CODE_DEBUG_RECORD_VALUE_SIMPLE), VBR(7), VBR(7), VBR(7), ValOp});
    Add(bitc::FUNCTION_BLOCK_ID, FUNCTION_DEBUG_LOC_ABBREV,
        {Lit(bitc::FUNC_CODE_DEBUG_LOC), VBR(6), VBR(8), VBR(6), VBR(6), Fixed(1), VBR(6), VBR(3)});
    Stream.ExitBlock();
  }

public:
  StringRef refused() const { return VE.refused(); }

  ModuleBitcodeWriter(const Module &M, const mullion::air::bitcode::Typing &Types, StringTableBuilder &Strings,
                      BitstreamWriter &Stream)
      : Stream(Stream), StrtabBuilder(Strings), M(M), VE(M, Types), BitcodeStartBit(Stream.GetCurrentBitNo()) {}

  void write() {
    Stream.EnterSubblock(bitc::IDENTIFICATION_BLOCK_ID, 5);
    unsigned StringAbbrev = emitAbbrev(Stream, {Lit(bitc::IDENTIFICATION_CODE_STRING), Arr, Char6});
    writeStringRecord(Stream, bitc::IDENTIFICATION_CODE_STRING, "LLVM" LLVM_VERSION_STRING, StringAbbrev);
    unsigned EpochAbbrev = emitAbbrev(Stream, {Lit(bitc::IDENTIFICATION_CODE_EPOCH), VBR(6)});
    constexpr std::array<unsigned, 1> EpochVals = {{bitc::BITCODE_CURRENT_EPOCH}};
    Stream.EmitRecord(bitc::IDENTIFICATION_CODE_EPOCH, EpochVals, EpochAbbrev);
    Stream.ExitBlock();

    Stream.EnterSubblock(bitc::MODULE_BLOCK_ID, 3);
    Stream.EmitRecord(bitc::MODULE_CODE_VERSION, ArrayRef<uint64_t>{2});
    writeBlockInfo();
    writeTypeTable();
    writeAttributeGroupTable();
    writeAttributeTable();
    writeModuleInfo();
    writeModuleConstants();
    writeModuleMetadataKinds();
    writeModuleMetadata();
    writeSyncScopeNames();

    DenseMap<const Function *, uint64_t> FunctionToBitcodeIndex;
    for (const Function &F : M)
      if (!F.isDeclaration())
        writeFunction(F, FunctionToBitcodeIndex);

    writeGlobalValueSymbolTable(FunctionToBitcodeIndex);
    Stream.ExitBlock();
  }
};

void emitDarwinBCHeaderAndTrailer(SmallVectorImpl<char> &Buffer) {
  assert(Buffer.size() >= BWH_HeaderSize && "Expected header size to be reserved");
  uint32_t Header[5] = {0x0B17C0DE, 0, BWH_HeaderSize, uint32_t(Buffer.size() - BWH_HeaderSize), ~0U};
  for (unsigned i = 0; i < 5; ++i)
    support::endian::write32le(&Buffer[i * 4], Header[i]);
  while (Buffer.size() & 15)
    Buffer.push_back(0);
}

} // end anonymous namespace

Expected<SmallVector<char, 0>> mullion::air::bitcode::WriteAIRBitcode(Module &M) {
  Legalize(M);
  Typing Types(M);
  SmallVector<char, 0> Buffer;
  Triple TT(M.getTargetTriple());
  bool Wrapped = TT.isOSDarwin() || TT.isOSBinFormatMachO();
  // a Darwin target's bitcode has a wrapper header, made once the bitcode is known
  if (Wrapped)
    Buffer.insert(Buffer.begin(), BWH_HeaderSize, 0);
  {
    BitstreamWriter Stream(Buffer);
    Stream.Emit((unsigned)'B', 8);
    Stream.Emit((unsigned)'C', 8);
    Stream.Emit(0x0, 4);
    Stream.Emit(0xC, 4);
    Stream.Emit(0xE, 4);
    Stream.Emit(0xD, 4);

    StringTableBuilder StrtabBuilder(StringTableBuilder::RAW);
    {
      ModuleBitcodeWriter Writer(M, Types, StrtabBuilder, Stream);
      if (auto Refused = Writer.refused(); !Refused.empty())
        return createStringError(Refused);
      Writer.write();
    }
    std::vector<char> Strtab;
    StrtabBuilder.finalizeInOrder();
    Strtab.resize(StrtabBuilder.getSize());
    StrtabBuilder.write((uint8_t *)Strtab.data());
    Stream.EnterSubblock(bitc::STRTAB_BLOCK_ID, 3);
    unsigned AbbrevNo = emitAbbrev(Stream, {Lit(bitc::STRTAB_BLOB), Blob});
    Stream.EmitRecordWithBlob(AbbrevNo, ArrayRef<uint64_t>{bitc::STRTAB_BLOB},
                              StringRef(Strtab.data(), Strtab.size()));
    Stream.ExitBlock();
  }
  if (Wrapped)
    emitDarwinBCHeaderAndTrailer(Buffer);
  return Buffer;
}
