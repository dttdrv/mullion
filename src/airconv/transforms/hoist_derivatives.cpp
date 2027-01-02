#include "hoist_derivatives.hpp"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"

namespace llvm::air {

// a derivative across the quad, as AIRBuilder::CreateDerivative takes one
static bool
Derivative(const CallInst &Call) {
  auto *Callee = Call.getCalledFunction();
  return Callee && (Callee->getName().starts_with("air.dfdx.") || Callee->getName().starts_with("air.dfdy."));
}

// an instruction whose value comes from its operands alone and that every lane may run: what LLVM speculates, and
// Metal's math functions (air.fma and the like), which LLVM does not know to be speculatable. not a call that reads
// other lanes, as a derivative does
static bool
Pure(const Instruction &I) {
  if (isa<PHINode>(I) || I.mayReadOrWriteMemory())
    return false;
  if (auto *Call = dyn_cast<CallInst>(&I); Call && !isa<IntrinsicInst>(Call)) {
    auto *Callee = Call->getCalledFunction();
    return Callee && Callee->isDeclaration() && Callee->getName().starts_with("air.") && Call->doesNotAccessMemory() &&
           !Call->isConvergent();
  }
  return isSafeToSpeculativelyExecute(&I);
}

// whether `V` can be computed at the end of the entry block: it is an argument, a constant or a value of the entry
// block, or a pure instruction outside it whose operands can. those instructions go to `Moved`, each after its
// operands. an instruction that reaches itself, as one of unreachable code can, cannot
static bool
Available(
    Value *V, BasicBlock &Entry, SmallVectorImpl<Instruction *> &Moved, SmallPtrSetImpl<Instruction *> &Seen,
    SmallPtrSetImpl<Instruction *> &Open
) {
  auto *I = dyn_cast<Instruction>(V);
  if (!I || I->getParent() == &Entry || Seen.contains(I))
    return true;
  if (!Pure(*I) || !Open.insert(I).second)
    return false;
  for (auto &Op : I->operands())
    if (!Available(Op.get(), Entry, Moved, Seen, Open))
      return false;
  Seen.insert(I);
  Moved.push_back(I);
  return true;
}

bool
HoistToEntry(Value *V, BasicBlock &Entry) {
  SmallVector<Instruction *, 8> Moved;
  SmallPtrSet<Instruction *, 8> Seen, Open;
  if (!Available(V, Entry, Moved, Seen, Open))
    return false;
  for (auto *I : Moved)
    I->moveBefore(Entry.getTerminator()->getIterator());
  return true;
}

// whether `V` is the same in every lane of the draw: a constant, a constant buffer or argument buffer, what is read
// from one at an address that is, and pure instructions of such values. reading the same constant memory, the lanes
// of a quad get the same value whether or not they all run
static bool
Uniform(Value *V, DenseMap<Value *, bool> &Known) {
  if (isa<Constant>(V))
    return true;
  if (auto *Argument = dyn_cast<llvm::Argument>(V)) {
    auto *Pointer = dyn_cast<PointerType>(Argument->getType());
    return Pointer && Pointer->getAddressSpace() == 2;
  }
  auto *I = dyn_cast<Instruction>(V);
  if (!I)
    return false;
  if (auto Found = Known.find(I); Found != Known.end())
    return Found->second;
  // an instruction that reaches itself is taken as varying
  Known[I] = false;
  bool Result;
  if (auto *Load = dyn_cast<LoadInst>(I))
    Result = Load->isSimple() && Load->getPointerAddressSpace() == 2 && Uniform(Load->getPointerOperand(), Known);
  else
    Result = Pure(*I) && all_of(I->operands(), [&](Value *Op) { return Uniform(Op, Known); });
  Known[I] = Result;
  return Result;
}

bool
IsUniform(Value *V) {
  DenseMap<Value *, bool> Known;
  return Uniform(V, Known);
}

PreservedAnalyses
HoistDerivativesPass::run(Function &F, FunctionAnalysisManager &AM) {
  // the shader's function starts with the whole quad; a function of the module's own starts where it is called
  if (F.isDeclaration() || F.hasLocalLinkage())
    return PreservedAnalyses::all();
  auto &Entry = F.getEntryBlock();
  SmallVector<CallInst *, 8> Calls;
  for (auto &BB : F)
    for (auto &I : BB)
      if (auto *Call = dyn_cast<CallInst>(&I); Call && Derivative(*Call))
        Calls.push_back(Call);
  if (Calls.empty())
    return PreservedAnalyses::all();
  bool Changed = false;
  // the derivative of a value the same in every lane is 0, as FXC folds it: taken where not every lane runs, Metal's
  // would read lanes that left. a uniform infinity or NaN gives 0 for the NaN the subtraction would
  DenseMap<Value *, bool> Known;
  SmallVector<CallInst *, 8> Varying;
  for (auto *Call : Calls) {
    if (Uniform(Call->getArgOperand(0), Known)) {
      Call->replaceAllUsesWith(Constant::getNullValue(Call->getType()));
      Call->eraseFromParent();
      Changed = true;
    } else if (Call->getParent() != &Entry) {
      Varying.push_back(Call);
    }
  }
  if (!Varying.empty()) {
    auto &PostDominators = AM.getResult<PostDominatorTreeAnalysis>(F);
    auto &Loops = AM.getResult<LoopAnalysis>(F);
    for (auto *Call : Varying) {
      auto *BB = Call->getParent();
      // every lane reaches a block that post-dominates the entry, and outside a loop all of them reach it together
      if (PostDominators.dominates(BB, &Entry) && !Loops.getLoopFor(BB))
        continue;
      if (!HoistToEntry(Call->getArgOperand(0), Entry))
        continue;
      Call->moveBefore(Entry.getTerminator()->getIterator());
      Changed = true;
    }
  }
  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses Preserved;
  Preserved.preserveSet<CFGAnalyses>();
  return Preserved;
}

} // namespace llvm::air
