//===- ValueEnumerator.cpp - Number values and types for bitcode writer ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AIRValueEnumerator.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Argument.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constant.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/Use.h"
#include "llvm/IR/Value.h"
#include "llvm/IR/ValueSymbolTable.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <tuple>

using namespace llvm;
using namespace llvm::airbc;

static bool isIntOrIntVectorValue(const std::pair<const Value *, unsigned> &V) {
  return V.first->getType()->isIntOrIntVectorTy();
}

void ValueEnumerator::checkInstruction(const Instruction &I) {
  if (I.hasDbgRecords() || I.getDebugLoc())
    refuse("debug info");
  if (I.isBinaryOp())
    return;
  switch (I.getOpcode()) {
  case Instruction::Trunc:
  case Instruction::ZExt:
  case Instruction::SExt:
  case Instruction::FPToUI:
  case Instruction::FPToSI:
  case Instruction::UIToFP:
  case Instruction::SIToFP:
  case Instruction::FPTrunc:
  case Instruction::FPExt:
  case Instruction::PtrToInt:
  case Instruction::IntToPtr:
  case Instruction::BitCast:
  case Instruction::AddrSpaceCast:
  case Instruction::FNeg:
  case Instruction::GetElementPtr:
  case Instruction::ExtractValue:
  case Instruction::InsertValue:
  case Instruction::Select:
  case Instruction::ExtractElement:
  case Instruction::InsertElement:
  case Instruction::ShuffleVector:
  case Instruction::ICmp:
  case Instruction::FCmp:
  case Instruction::Ret:
  case Instruction::UncondBr:
  case Instruction::CondBr:
  case Instruction::Switch:
  case Instruction::Unreachable:
  case Instruction::PHI:
  case Instruction::Load:
  case Instruction::Store:
  case Instruction::AtomicCmpXchg:
  case Instruction::Fence:
  case Instruction::Freeze: return;
  case Instruction::Alloca:
    if (cast<AllocaInst>(I).isUsedWithInAlloca() || cast<AllocaInst>(I).isSwiftError())
      refuse("an alloca of a calling convention");
    return;
  case Instruction::AtomicRMW:
    if (cast<AtomicRMWInst>(I).isElementwise() || cast<AtomicRMWInst>(I).getOperation() > AtomicRMWInst::FMin)
      refuse("this atomic operation: " + AtomicRMWInst::getOperationName(cast<AtomicRMWInst>(I).getOperation()));
    return;
  case Instruction::Call:
    if (cast<CallInst>(I).hasOperandBundles())
      refuse("operand bundles");
    return;
  default: refuse(Twine("the instruction ") + I.getOpcodeName());
  }
}

// constant expressions are instructions by now (AIRTyping.h)
void ValueEnumerator::checkConstant(const Constant *C) {
  if (!isa<ConstantData, ConstantAggregate, GlobalValue>(C))
    refuse("a constant expression or address");
}

ValueEnumerator::ValueEnumerator(const Module &M, const mullion::air::bitcode::Typing &TY) : TY(TY) {
  if (!M.getModuleInlineAsm().empty())
    refuse("inline assembly");
  if (M.getTargetTriple().getArch() != Triple::UnknownArch)
    refuse("code for a processor");
  for (const GlobalVariable &GV : M.globals()) {
    if (GV.isThreadLocal() || GV.isExternallyInitialized() ||
        GV.getDLLStorageClass() != GlobalValue::DefaultStorageClass || GV.hasComdat() || GV.hasPartition() ||
        GV.hasSanitizerMetadata() || GV.getCodeModel())
      refuse("a linker's properties of the global " + GV.getName());
    EnumerateValue(&GV);
    EnumerateType(GV.getValueType());
  }

  for (const Function &F : M) {
    // prefix, prologue and personality are its operands
    if (F.hasComdat() || F.getNumOperands() || F.hasGC() || F.hasPartition() ||
        F.getDLLStorageClass() != GlobalValue::DefaultStorageClass)
      refuse("a linker's or runtime's properties of the function " + F.getName());
    EnumerateValue(&F);
    EnumerateType(TY.function(&F));
    EnumerateAttributes(F.getAttributes());
  }

  if (!M.alias_empty() || !M.ifunc_empty())
    refuse("aliases");

  unsigned FirstConstant = Values.size();

  for (const GlobalVariable &GV : M.globals()) {
    if (GV.hasInitializer())
      EnumerateValue(GV.getInitializer());
    if (GV.hasAttributes())
      EnumerateAttributes(GV.getAttributesAsList(AttributeList::FunctionIndex));
  }

  // bitcode reader expects the metadata type in the type table
  EnumerateType(Type::getMetadataTy(M.getContext()));

  for (const auto &VI : M.getValueSymbolTable())
    EnumerateValue(VI.getValue());

  for (const auto &NMD : M.named_metadata())
    for (const MDNode *N : NMD.operands())
      EnumerateMetadata(nullptr, N);

  SmallVector<std::pair<unsigned, MDNode *>, 8> Attachments;
  auto EnumerateAttachments = [&](const Function *F) {
    for (const auto &[Kind, Node] : Attachments) {
      MetadataKinds.insert(Kind);
      EnumerateMetadata(F, Node);
    }
    Attachments.clear();
  };
  for (const GlobalVariable &GV : M.globals()) {
    GV.getAllMetadata(Attachments);
    EnumerateAttachments(nullptr);
  }

  for (const Function &F : M) {
    for (const Argument &A : F.args())
      EnumerateType(TY.of(&A));

    F.getAllMetadata(Attachments);
    EnumerateAttachments(F.isDeclaration() ? nullptr : &F);

    for (const BasicBlock &BB : F)
      for (const Instruction &I : BB) {
        checkInstruction(I);

        for (const Use &Op : I.operands()) {
          if (auto *MD = dyn_cast<MetadataAsValue>(&Op))
            EnumerateMetadata(&F, MD->getMetadata());
          else if (isa<InlineAsm>(Op))
            refuse("inline assembly");
          else
            EnumerateOperandType(Op);
        }
        if (auto *SVI = dyn_cast<ShuffleVectorInst>(&I))
          EnumerateType(SVI->getShuffleMaskForBitcode()->getType());
        if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
          EnumerateType(TY.source(GEP));
        if (auto *AI = dyn_cast<AllocaInst>(&I))
          EnumerateType(mullion::air::bitcode::Typing::pointee(TY.of(AI)));
        EnumerateType(TY.of(&I));
        if (const auto *Call = dyn_cast<CallBase>(&I)) {
          EnumerateAttributes(Call->getAttributes());
          EnumerateType(TY.call(Call));
        }

        I.getAllMetadataOtherThanDebugLoc(Attachments);
        EnumerateAttachments(&F);
      }
  }

  OptimizeConstants(FirstConstant, Values.size());
  organizeMetadata();
}

unsigned ValueEnumerator::getValueID(const Value *V) const {
  if (auto *MD = dyn_cast<MetadataAsValue>(V))
    return getMetadataID(MD->getMetadata());

  auto I = ValueMap.find(V);
  assert(I != ValueMap.end() && "Value not in slotcalculator!");
  return I->second - 1;
}

void ValueEnumerator::OptimizeConstants(unsigned CstStart, unsigned CstEnd) {
  if (CstStart == CstEnd || CstStart + 1 == CstEnd)
    return;

  std::stable_sort(Values.begin() + CstStart, Values.begin() + CstEnd,
                   [this](const std::pair<const Value *, unsigned> &LHS,
                          const std::pair<const Value *, unsigned> &RHS) {
                     if (LHS.first->getType() != RHS.first->getType())
                       return getTypeID(LHS.first->getType()) < getTypeID(RHS.first->getType());
                     return LHS.second > RHS.second;
                   });

  std::stable_partition(Values.begin() + CstStart, Values.begin() + CstEnd, isIntOrIntVectorValue);

  for (; CstStart != CstEnd; ++CstStart)
    ValueMap[Values[CstStart].first] = CstStart + 1;
}

void ValueEnumerator::dropFunctionFromMetadata(MetadataMapType::value_type &FirstMD) {
  SmallVector<const MDNode *, 64> Worklist;
  auto push = [&Worklist](MetadataMapType::value_type &MD) {
    auto &Entry = MD.second;
    if (!Entry.F)
      return;
    Entry.F = 0;
    if (Entry.ID)
      if (auto *N = dyn_cast<MDNode>(MD.first))
        Worklist.push_back(N);
  };
  push(FirstMD);
  while (!Worklist.empty())
    for (const Metadata *Op : Worklist.pop_back_val()->operands()) {
      if (!Op)
        continue;
      auto MD = MetadataMap.find(Op);
      if (MD != MetadataMap.end())
        push(*MD);
    }
}

void ValueEnumerator::EnumerateMetadata(const Function *Fn, const Metadata *MD) {
  unsigned F = Fn ? getValueID(Fn) + 1 : 0;
  SmallVector<const MDNode *, 32> DelayedDistinctNodes;
  SmallVector<std::pair<const MDNode *, MDNode::op_iterator>, 32> Worklist;
  if (const MDNode *N = enumerateMetadataImpl(F, MD))
    Worklist.push_back({N, N->op_begin()});

  while (!Worklist.empty()) {
    const MDNode *N = Worklist.back().first;
    auto I = std::find_if(Worklist.back().second, N->op_end(),
                          [&](const Metadata *Op) { return enumerateMetadataImpl(F, Op); });
    if (I != N->op_end()) {
      auto *Op = cast<MDNode>(*I);
      Worklist.back().second = ++I;
      if (Op->isDistinct() && !N->isDistinct())
        DelayedDistinctNodes.push_back(Op);
      else
        Worklist.push_back({Op, Op->op_begin()});
      continue;
    }

    Worklist.pop_back();
    MDs.push_back(N);
    MetadataMap[N].ID = MDs.size();

    if (Worklist.empty() || Worklist.back().first->isDistinct()) {
      for (const MDNode *D : DelayedDistinctNodes)
        Worklist.push_back({D, D->op_begin()});
      DelayedDistinctNodes.clear();
    }
  }
}

const MDNode *ValueEnumerator::enumerateMetadataImpl(unsigned F, const Metadata *MD) {
  if (!MD)
    return nullptr;

  if (!isa<MDTuple>(MD) && !isa<MDString>(MD) && !isa<ConstantAsMetadata>(MD))
    refuse("metadata other than strings, constants and lists");

  auto [It, Inserted] = MetadataMap.insert({MD, MDIndex(F)});
  if (!Inserted) {
    if (It->second.hasDifferentFunction(F))
      dropFunctionFromMetadata(*It);
    return nullptr;
  }

  if (auto *N = dyn_cast<MDNode>(MD))
    return N;

  MDs.push_back(MD);
  It->second.ID = MDs.size();
  if (auto *C = dyn_cast<ConstantAsMetadata>(MD))
    EnumerateValue(C->getValue());
  return nullptr;
}

static unsigned getMetadataTypeOrder(const Metadata *MD) {
  if (isa<MDString>(MD))
    return 0;
  auto *N = dyn_cast<MDNode>(MD);
  if (!N)
    return 1;
  return N->isDistinct() ? 2 : 3;
}

void ValueEnumerator::organizeMetadata() {
  assert(MetadataMap.size() == MDs.size() && "Metadata map and vector out of sync");
  if (MDs.empty())
    return;

  SmallVector<MDIndex, 64> Order;
  Order.reserve(MetadataMap.size());
  for (const Metadata *MD : MDs)
    Order.push_back(MetadataMap.lookup(MD));

  llvm::sort(Order, [this](MDIndex LHS, MDIndex RHS) {
    return std::make_tuple(LHS.F, getMetadataTypeOrder(LHS.get(MDs)), LHS.ID) <
           std::make_tuple(RHS.F, getMetadataTypeOrder(RHS.get(MDs)), RHS.ID);
  });

  std::vector<const Metadata *> OldMDs;
  MDs.swap(OldMDs);
  MDs.reserve(OldMDs.size());
  for (unsigned I = 0, E = Order.size(); I != E && !Order[I].F; ++I) {
    auto *MD = Order[I].get(OldMDs);
    MDs.push_back(MD);
    MetadataMap[MD].ID = I + 1;
    if (isa<MDString>(MD))
      ++NumMDStrings;
  }

  if (MDs.size() == Order.size())
    return;

  MDRange R;
  FunctionMDs.reserve(OldMDs.size());
  unsigned PrevF = 0;
  for (unsigned I = MDs.size(), E = Order.size(), ID = MDs.size(); I != E; ++I) {
    unsigned F = Order[I].F;
    if (!PrevF) {
      PrevF = F;
    } else if (PrevF != F) {
      R.Last = FunctionMDs.size();
      std::swap(R, FunctionMDInfo[PrevF]);
      R.First = FunctionMDs.size();
      ID = MDs.size();
      PrevF = F;
    }

    auto *MD = Order[I].get(OldMDs);
    FunctionMDs.push_back(MD);
    MetadataMap[MD].ID = ++ID;
    if (isa<MDString>(MD))
      ++R.NumStrings;
  }
  R.Last = FunctionMDs.size();
  FunctionMDInfo[PrevF] = R;
}

void ValueEnumerator::incorporateFunctionMetadata(const Function &F) {
  NumModuleMDs = MDs.size();
  auto R = FunctionMDInfo.lookup(getValueID(&F) + 1);
  NumMDStrings = R.NumStrings;
  MDs.insert(MDs.end(), FunctionMDs.begin() + R.First, FunctionMDs.begin() + R.Last);
}

void ValueEnumerator::EnumerateValue(const Value *V) {
  assert(!V->getType()->isVoidTy() && "Can't insert void values!");
  assert(!isa<MetadataAsValue>(V) && "EnumerateValue doesn't handle Metadata!");

  unsigned &ValueID = ValueMap[V];
  if (ValueID) {
    Values[ValueID - 1].second++;
    return;
  }

  EnumerateType(TY.of(V));

  if (const Constant *C = dyn_cast<Constant>(V)) {
    checkConstant(C);
    if (isa<GlobalValue>(C)) {
    } else if ((isa<ConstantInt>(C) || isa<ConstantFP>(C)) && C->getType()->isVectorTy()) {
      // a splat vector kept as one ConstantInt or ConstantFP is written as an aggregate of its element
      EnumerateValue(C->getSplatValue());
      Values.push_back({V, 1U});
      ValueMap[V] = Values.size();
      return;
    } else if (C->getNumOperands()) {
      for (const Use &U : C->operands())
        EnumerateValue(U);
      Values.push_back({V, 1U});
      ValueMap[V] = Values.size();
      return;
    }
  }

  Values.push_back({V, 1U});
  ValueID = Values.size();
}

void ValueEnumerator::EnumerateType(Type *Ty) {
  Ty = TY.typed(Ty);
  unsigned *TypeID = &TypeMap[Ty];
  if (*TypeID)
    return;

  switch (Ty->getTypeID()) {
  case Type::VoidTyID:
  case Type::HalfTyID:
  case Type::FloatTyID:
  case Type::DoubleTyID:
  case Type::LabelTyID:
  case Type::MetadataTyID:
  case Type::IntegerTyID:
  case Type::TypedPointerTyID:
  case Type::FunctionTyID:
  case Type::StructTyID:
  case Type::ArrayTyID:
  case Type::FixedVectorTyID: break;
  default: refuse("a type of this kind");
  }

  // non-anonymous structs may be recursive; mark visited so subtypes can reference them
  if (auto *STy = dyn_cast<StructType>(Ty); STy && !STy->isLiteral())
    *TypeID = ~0U;

  if (auto *STy = dyn_cast<StructType>(Ty); STy && !STy->isLiteral()) {
    for (Type *SubTy : TY.body(STy))
      EnumerateType(SubTy);
  } else {
    for (Type *SubTy : Ty->subtypes())
      EnumerateType(SubTy);
  }

  TypeID = &TypeMap[Ty];
  if (*TypeID && *TypeID != ~0U)
    return;

  Types.push_back(Ty);
  *TypeID = Types.size();
}

void ValueEnumerator::EnumerateOperandType(const Value *V) {
  EnumerateType(TY.of(V));
  assert(!isa<MetadataAsValue>(V) && "Unexpected metadata operand");

  const Constant *C = dyn_cast<Constant>(V);
  if (!C || ValueMap.count(C))
    return;
  checkConstant(C);
  for (const Value *Op : C->operands())
    EnumerateOperandType(Op);
}

void ValueEnumerator::EnumerateAttributes(AttributeList PAL) {
  if (PAL.isEmpty())
    return;

  unsigned &Entry = AttributeListMap[PAL];
  if (Entry == 0) {
    AttributeLists.push_back(PAL);
    Entry = AttributeLists.size();
  }

  for (unsigned i : PAL.indexes()) {
    AttributeSet AS = PAL.getAttributes(i);
    if (!AS.hasAttributes())
      continue;
    IndexAndAttrSet Pair = {i, AS};
    unsigned &GrpEntry = AttributeGroupMap[Pair];
    if (GrpEntry == 0) {
      AttributeGroups.push_back(Pair);
      GrpEntry = AttributeGroups.size();
      for (Attribute Attr : AS)
        if (Attr.isTypeAttribute())
          EnumerateType(Attr.getValueAsType());
    }
  }
}

void ValueEnumerator::incorporateFunction(const Function &F) {
  InstructionCount = 0;
  NumModuleValues = Values.size();

  incorporateFunctionMetadata(F);

  for (const auto &A : F.args())
    EnumerateValue(&A);
  FirstFuncConstantID = Values.size();

  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      for (const Use &OI : I.operands()) {
        if (isa<Constant>(OI) && !isa<GlobalValue>(OI))
          EnumerateValue(OI);
      }
      if (auto *SVI = dyn_cast<ShuffleVectorInst>(&I))
        EnumerateValue(SVI->getShuffleMaskForBitcode());
      if (auto *SI = dyn_cast<SwitchInst>(&I))
        for (const auto &Case : SI->cases())
          EnumerateValue(Case.getCaseValue());
    }
    BasicBlocks.push_back(&BB);
    ValueMap[&BB] = BasicBlocks.size();
  }

  OptimizeConstants(FirstFuncConstantID, Values.size());

  FirstInstID = Values.size();

  for (const BasicBlock &BB : F)
    for (const Instruction &I : BB)
      if (!I.getType()->isVoidTy())
        EnumerateValue(&I);
}

void ValueEnumerator::purgeFunction() {
  for (const auto &V : llvm::drop_begin(Values, NumModuleValues))
    ValueMap.erase(V.first);
  for (const Metadata *MD : llvm::drop_begin(MDs, NumModuleMDs))
    MetadataMap.erase(MD);
  for (const BasicBlock *BB : BasicBlocks)
    ValueMap.erase(BB);

  Values.resize(NumModuleValues);
  MDs.resize(NumModuleMDs);
  BasicBlocks.clear();
  NumMDStrings = 0;
}

uint64_t ValueEnumerator::computeBitsRequiredForTypeIndices() const {
  return Log2_32_Ceil(getTypes().size() + 1);
}
