#include "simdgroup_implicit_membarrier.hpp"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "../nt/air_builder.hpp"

namespace llvm::air {

// a fence orders memory but does not make the threads of a SIMD group see each other's stores
static MemoryAccess *
beforeFences(MemoryAccess *Access) {
  while (auto *Def = dyn_cast<MemoryDef>(Access)) {
    auto *Call = dyn_cast_or_null<CallInst>(Def->getMemoryInst());
    if (!Call || !Call->getCalledFunction() || Call->getCalledFunction()->getName() != "air.atomic.fence")
      break;
    Access = Def->getDefiningAccess();
  }
  return Access;
}

// a workgroup barrier is itself a MemoryDef. if just one branch has one, the load at
// the join sees a MemoryPhi, even when both paths start at the same store.
// only fence a store common to all incoming edges, never one inside a divergent arm.
static MemoryDef *
uncoveredDefinition(MemoryAccess *Access) {
  Access = beforeFences(Access);
  auto *Join = dyn_cast<MemoryPhi>(Access);
  if (!Join)
    return dyn_cast<MemoryDef>(Access);

  MemoryDef *Common = nullptr;
  bool Covered = true;
  for (unsigned I = 0; I < Join->getNumIncomingValues(); ++I) {
    auto *Def = dyn_cast<MemoryDef>(beforeFences(Join->getIncomingValue(I)));
    if (!Def || !Def->getMemoryInst())
      return nullptr;
    if (auto *Call = dyn_cast<CallInst>(Def->getMemoryInst())) {
      auto *Callee = Call->getCalledFunction();
      if (!Callee || Callee->getName() != "air.wg.barrier" || Call->arg_empty())
        return nullptr;
      auto *Flags = dyn_cast<ConstantInt>(Call->getArgOperand(0));
      Covered &= Flags && (Flags->getZExtValue() & uint32_t(MemFlags::Threadgroup));
      Def = dyn_cast<MemoryDef>(Def->getDefiningAccess());
    } else {
      Covered = false;
    }
    if (!Def || !isa_and_nonnull<StoreInst>(Def->getMemoryInst()) || (Common && Common != Def))
      return nullptr;
    Common = Def;
  }
  return Covered ? nullptr : Common;
}

PreservedAnalyses
SimdgroupImplicitMemBarrierPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (!F.getParent()->getNamedMetadata("air.kernel"))
    return PreservedAnalyses::all();

  bool Changed = false;

  SmallVector<LoadInst *, 4> ToCheck;
  SmallDenseSet<Instruction *, 4> Fenced;

  auto &MemSSA = AM.getResult<MemorySSAAnalysis>(F).getMSSA();

  for (auto &BB : F) {
    for (auto &Inst : BB) {
      if (auto Load = llvm::dyn_cast<LoadInst>(&Inst)) {
        if (Load->getPointerAddressSpace() == 3)
          ToCheck.push_back(Load);
      }
    }
  }

  for (auto &Load : ToCheck) {
    auto MA = MemSSA.getMemoryAccess(Load);
    if (auto Def = uncoveredDefinition(MA->getDefiningAccess())) {
      auto DefInst = Def->getMemoryInst();
      if (Fenced.contains(DefInst))
        continue;
      if (auto Store = llvm::dyn_cast_or_null<StoreInst>(DefInst)) {
        if (Store->getPointerAddressSpace() == 3) {
          Fenced.insert(DefInst);
          IRBuilder<> builder(Store->getParent());
          if (Store->getNextNode())
            builder.SetInsertPoint(Store->getNextNode());
          AIRBuilder air(builder, nulls());
          // I expect atomic_thread_fence() to work, but no luck
          air.CreateBarrier(MemFlags::Threadgroup, true);
          Changed = true;
        }
      }
    }
  }

  return (Changed ? PreservedAnalyses::none() : PreservedAnalyses::all());
}
} // namespace llvm::air
