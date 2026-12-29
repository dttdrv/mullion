#pragma once
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"

// shared by MergeSampleBranchesPass and MergeMinMaxBranchesPass: both join a
// second marked diamond onto a first, moving what the first's value does not
// feed before the first branch and the rest after the second's join
namespace llvm::air {

// a derivative has no memory effects, though its declaration does not say so (AIRBuilder::CreateDerivative)
inline bool
IsDerivative(const Instruction &I) {
  auto Call = dyn_cast<CallInst>(&I);
  auto Callee = Call ? Call->getCalledFunction() : nullptr;
  return Callee && (Callee->getName().starts_with("air.dfdx") || Callee->getName().starts_with("air.dfdy"));
}

// whether `A` and `B` are the same value wherever both are: the same operations on the same values, reading only
// memory a shader cannot write (address space 2: argument buffers and descriptor heaps). two loads of one sampler's
// metadata are two instructions until something removes the second
struct ValuesEqual {
  DenseMap<std::pair<Value *, Value *>, bool> Known;

  bool
  operator()(Value *A, Value *B, unsigned Depth = 16) {
    if (A == B)
      return true;
    auto I = dyn_cast<Instruction>(A), J = dyn_cast<Instruction>(B);
    if (!I || !J || !Depth || isa<PHINode>(I) || !I->isSameOperationAs(J) ||
        I->getNumOperands() != J->getNumOperands() || I->mayWriteToMemory())
      return false;
    if (I->mayReadFromMemory()) {
      auto Load = dyn_cast<LoadInst>(I);
      if (!Load || Load->isVolatile() || Load->getPointerAddressSpace() != 2)
        return false;
    }
    if (auto Found = Known.find({A, B}); Found != Known.end())
      return Found->second;
    bool Same = true;
    for (unsigned i = 0; Same && i < I->getNumOperands(); i++)
      Same = (*this)(I->getOperand(i), J->getOperand(i), Depth - 1);
    return Known[{A, B}] = Same;
  }
};

struct JoinPartition {
  SmallPtrSet<Instruction *, 16> After;
  SmallVector<Instruction *, 16> Before, Later;
};

// whether `I` reads a value in `After`, or (with `Reduce`) one the first
// diamond's reduce block computes
inline bool
FeedsValue(const JoinPartition &P, const Instruction &I, BasicBlock *Reduce = nullptr) {
  return any_of(I.operands(), [&](Value *V) {
    auto D = dyn_cast<Instruction>(V);
    return D && (P.After.count(D) || (Reduce && D->getParent() == Reduce));
  });
}

// splits Between's instructions into those feeding the first diamond's value
// (Later, with the join's phis in After) and the rest (Before); false where
// one may have side effects past a derivative
inline bool
PartitionJoin(BasicBlock *Between, BasicBlock *Reduce, JoinPartition &P) {
  for (auto &Phi : Between->phis())
    P.After.insert(&Phi);
  for (auto &I : *Between) {
    if (isa<PHINode>(I) || I.isTerminator())
      continue;
    if (I.mayHaveSideEffects() && !IsDerivative(I))
      return false;
    if (FeedsValue(P, I, Reduce))
      P.After.insert(&I), P.Later.push_back(&I);
    else
      P.Before.push_back(&I);
  }
  return true;
}

template <typename MatchFn, typename JoinFn, typename PrepFn = void (*)(BasicBlock *)>
inline PreservedAnalyses
RunBranchMerge(
    Function &F, StringRef MetadataName, bool Merge, MatchFn &&match, JoinFn &&join,
    PrepFn &&prep = [](BasicBlock *) {}
) {
  auto Kind = F.getContext().getMDKindID(MetadataName);
  SmallVector<BasicBlock *, 16> Heads;
  for (auto &BB : F)
    if (auto Branch = dyn_cast_or_null<CondBrInst>(BB.getTerminatorOrNull()); Branch && Branch->getMetadata(Kind))
      Heads.push_back(&BB);
  bool Changed = false;
  if (Merge) {
    for (auto Head : Heads)
      prep(Head);
    SmallPtrSet<BasicBlock *, 16> Gone;
    for (auto Head : Heads) {
      if (Gone.count(Head))
        continue;
      auto First = match(Head, Kind);
      while (First) {
        auto Second = match(First->Join, Kind);
        auto Between = First->Join;
        if (!Second || !join(*First, *Second))
          break;
        Gone.insert(Between);
        Changed = true;
      }
    }
  }
  for (auto &BB : F)
    if (auto Branch = dyn_cast_or_null<CondBrInst>(BB.getTerminatorOrNull()); Branch && Branch->getMetadata(Kind))
      Branch->setMetadata(Kind, nullptr), Changed = true;
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
