#include "merge_minmax_branches.hpp"
#include "merge_branches.hpp"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Transforms/Utils/Local.h"
#include <optional>

namespace llvm::air {

namespace {

// a sample's branch: Head branches to Reduce (the emulation) or straight to Join, which Reduce goes to as well
struct Diamond {
  BranchInst *Branch;
  BasicBlock *Head, *Reduce, *Join;
};

std::optional<Diamond>
Match(BasicBlock *Head, unsigned Kind) {
  auto Branch = dyn_cast_or_null<BranchInst>(Head->getTerminator());
  if (!Branch || !Branch->isConditional() || !Branch->getMetadata(Kind))
    return {};
  auto Reduce = Branch->getSuccessor(0), Join = Branch->getSuccessor(1);
  if (Reduce == Join || Reduce->getSinglePredecessor() != Head || Reduce->getSingleSuccessor() != Join ||
      !Join->hasNPredecessors(2))
    return {};
  return Diamond{Branch, Head, Reduce, Join};
}

// joins Second, whose head is First's join, to First
bool
Join(Diamond &First, const Diamond &Second) {
  auto Between = First.Join;
  if (!ValuesEqual()(First.Branch->getCondition(), Second.Branch->getCondition()))
    return false;
  // what the first sample's value feeds stays after it; the rest moves before the first branch. the emulation writes
  // no memory, so nothing moved past it reads otherwise
  JoinPartition Partition;
  if (!PartitionJoin(Between, First.Reduce, Partition))
    return false;
  auto &Before = Partition.Before, &Later = Partition.Later;
  // the second sample and its emulation do not read the first. the second branch's condition is the first's value
  // (ValuesEqual), which nothing after the first sample computes
  for (auto &I : *Second.Reduce)
    if (FeedsValue(Partition, I, First.Reduce))
      return false;
  for (auto &Phi : Second.Join->phis())
    if (FeedsValue(Partition, Phi, First.Reduce))
      return false;
  if (auto Condition = dyn_cast<Instruction>(Second.Branch->getCondition());
      Condition && Partition.After.count(Condition))
    return false;

  for (auto I : Before)
    I->moveBefore(First.Branch);
  // in their order, ahead of what followed the second sample
  auto At = Second.Join->getFirstNonPHI();
  for (auto &Phi : make_early_inc_range(Between->phis()))
    Phi.moveBefore(At);
  for (auto I : Later)
    I->moveBefore(At);
  // the first emulation runs on into the second, and both arms of the first branch go to the second join
  First.Reduce->getTerminator()->eraseFromParent();
  First.Reduce->getInstList().splice(First.Reduce->end(), Second.Reduce->getInstList());
  Second.Join->replacePhiUsesWith(Second.Reduce, First.Reduce);
  Second.Join->replacePhiUsesWith(Between, First.Head);
  First.Branch->setSuccessor(1, Second.Join);
  auto Condition = Second.Branch->getCondition();
  Second.Branch->eraseFromParent();
  Between->eraseFromParent();
  Second.Reduce->eraseFromParent();
  RecursivelyDeleteTriviallyDeadInstructions(Condition);
  First.Join = Second.Join;
  return true;
}

} // namespace

PreservedAnalyses
MergeMinMaxBranchesPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto Kind = F.getContext().getMDKindID(MinMaxBranchMetadata);
  SmallVector<BasicBlock *, 16> Heads;
  for (auto &BB : F)
    if (auto Branch = dyn_cast_or_null<BranchInst>(BB.getTerminator()); Branch && Branch->getMetadata(Kind))
      Heads.push_back(&BB);
  bool Changed = false;
  if (Merge) {
    SmallPtrSet<BasicBlock *, 16> Gone;
    for (auto Head : Heads) {
      if (Gone.count(Head))
        continue;
      auto First = Match(Head, Kind);
      while (First) {
        auto Second = Match(First->Join, Kind);
        auto Between = First->Join;
        if (!Second || !Join(*First, *Second))
          break;
        Gone.insert(Between);
        Changed = true;
      }
    }
  }
  for (auto &BB : F)
    if (auto Branch = dyn_cast_or_null<BranchInst>(BB.getTerminator()); Branch && Branch->getMetadata(Kind))
      Branch->setMetadata(Kind, nullptr), Changed = true;
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
