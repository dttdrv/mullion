#include "simdgroup_implicit_membarrier.hpp"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "../nt/air_builder.hpp"

namespace llvm::air {

namespace {

bool
isThreadgroupWorkgroupBarrier(const Instruction &Inst) {
  auto *CI = dyn_cast<CallInst>(&Inst);
  if (!CI)
    return false;
  auto *Callee = CI->getCalledFunction();
  if (!Callee || Callee->getName() != "air.wg.barrier")
    return false;
  if (CI->arg_size() < 1)
    return false;
  if (auto *Flags = dyn_cast<ConstantInt>(CI->getArgOperand(0)))
    return (Flags->getZExtValue() & static_cast<uint64_t>(MemFlags::Threadgroup)) != 0;
  return false;
}

// Returns true if every control-flow path from Store to Load is already
// ordered by an explicit workgroup barrier (air.wg.barrier with MemFlags::Threadgroup).
bool
isCoveredByWorkgroupBarrier(StoreInst *Store, LoadInst *Load) {
  BasicBlock *StoreBB = Store->getParent();

  for (auto It = std::next(Store->getIterator()), End = StoreBB->end(); It != End; ++It) {
    if (&*It == Load)
      return false;
    if (isThreadgroupWorkgroupBarrier(*It))
      return true;
  }

  SmallVector<BasicBlock *, 16> Worklist;
  SmallPtrSet<BasicBlock *, 32> Visited;
  for (BasicBlock *Succ : successors(StoreBB)) {
    if (Visited.insert(Succ).second)
      Worklist.push_back(Succ);
  }

  while (!Worklist.empty()) {
    BasicBlock *BB = Worklist.pop_back_val();
    bool BarrierFound = false;
    for (Instruction &I : *BB) {
      if (&I == Load)
        return false;
      if (isThreadgroupWorkgroupBarrier(I)) {
        BarrierFound = true;
        break;
      }
    }
    if (BarrierFound)
      continue;
    for (BasicBlock *Succ : successors(BB)) {
      if (Visited.insert(Succ).second)
        Worklist.push_back(Succ);
    }
  }
  return true;
}

} // namespace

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
    auto DefAccess = MA->getDefiningAccess();
    /**
    * We are only checking the simplest case: MemoryDef is a store to threadgroup memory
    * It's not complete, but good enough for all games I known requiring such warp-coherency behavior
    * FIXME: uniformity can be a issue because we are using `simdgroup_barrier`
    */
    if (auto Def = llvm::dyn_cast<MemoryDef>(DefAccess)) {
      auto DefInst = Def->getMemoryInst();
      if (Fenced.contains(DefInst))
        continue;
      if (auto Store = llvm::dyn_cast<StoreInst>(DefInst)) {
        if (Store->getPointerAddressSpace() == 3) {
          if (isCoveredByWorkgroupBarrier(Store, Load))
            continue;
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