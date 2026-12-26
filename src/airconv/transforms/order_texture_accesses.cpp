#include "order_texture_accesses.hpp"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "../nt/air_builder.hpp"

namespace llvm::air {

static StringRef
calleeName(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  return Call && Call->getCalledFunction() ? Call->getCalledFunction()->getName() : StringRef();
}

using Descriptor = std::pair<const Value *, int64_t>;

// the descriptor a handle is loaded from: one loaded again in another branch is the same texture
static Descriptor
descriptor(const Value *Handle, const DataLayout &DL) {
  auto *Load = dyn_cast<LoadInst>(Handle);
  if (!Load)
    return {Handle, 0};
  APInt Offset(DL.getIndexTypeSizeInBits(Load->getPointerOperandType()), 0);
  auto *Base = Load->getPointerOperand()->stripAndAccumulateConstantOffsets(DL, Offset, true);
  return {Base, Offset.getSExtValue()};
}

static bool
isAtomic(StringRef Name) {
  return Name.starts_with("air.atomic_") && Name.contains("_explicit_texture");
}

// whether the instruction orders the thread's access to the texture before those after it. the texture's own fence does
// for a read, not for an atomic
static bool
orders(const Instruction &I, bool Atomic, const Descriptor &Of, const DataLayout &DL) {
  auto Name = calleeName(I);
  if (Name.starts_with("air.fence_texture"))
    return !Atomic && descriptor(cast<CallInst>(I).getArgOperand(0), DL) == Of;
  if (Name != "air.atomic.fence")
    return false;
  auto operand = [&](unsigned Index) { return cast<ConstantInt>(cast<CallInst>(I).getArgOperand(Index))->getZExtValue(); };
  return (operand(0) & uint32_t(MemFlags::Texture)) && operand(1) && operand(2) == uint32_t(ThreadScope::Device);
}

// whether the instruction takes its value or its texel from the access's result of the same turn of its loop
static bool
usesResult(const Instruction &User, const CallInst &Access, const LoopInfo &Loops) {
  SmallPtrSet<const Value *, 16> Seen;
  SmallVector<const Value *, 16> Work(User.operand_values());
  while (!Work.empty()) {
    auto *V = Work.pop_back_val();
    if (V == &Access)
      return true;
    auto *I = dyn_cast<Instruction>(V);
    if (!I || !Seen.insert(V).second)
      continue;
    auto *Loop = Loops.getLoopFor(I->getParent());
    bool Earlier = isa<PHINode>(I) && Loop && Loop->getHeader() == I->getParent() && Loop->contains(&Access);
    if (!Earlier)
      Work.append(I->value_op_begin(), I->value_op_end());
  }
  return false;
}

// before the instruction, and before the loops around it that the access is not in: they need the fence once
static Instruction *
fencePoint(Instruction &Next, const CallInst &Access, const LoopInfo &Loops) {
  auto *At = &Next;
  for (auto *Loop = Loops.getLoopFor(Next.getParent()); Loop && !Loop->contains(&Access); Loop = Loop->getParentLoop())
    if (auto *Preheader = Loop->getLoopPreheader())
      At = Preheader->getTerminator();
  return At;
}

// puts a fence before each store the thread can come to from the access with none between, unless the store waits for
// the access's result anyway. after an atomic a read needs one too, in any case: it can hit a line another thread cached
static bool
orderAfter(CallInst &Access, const Descriptor &Of, const LoopInfo &Loops) {
  auto &DL = Access.getDataLayout();
  bool Atomic = isAtomic(calleeName(Access)), Changed = false;
  auto *Own = Access.getArgOperand(1);
  SmallPtrSet<BasicBlock *, 16> Seen;
  SmallVector<BasicBlock::iterator, 16> Work{std::next(Access.getIterator())};
  while (!Work.empty()) {
    auto It = Work.pop_back_val();
    auto *Block = It->getParent();
    for (; It != Block->end() && !orders(*It, Atomic, Of, DL); ++It) {
      auto Name = calleeName(*It);
      bool Read = Atomic && Name.starts_with("air.read_texture");
      if (!Read && !Name.starts_with("air.write_texture"))
        continue;
      auto &Next = cast<CallInst>(*It);
      auto *Texel = Next.getArgOperand(1);
      bool Apart = isa<Constant>(Texel) && isa<Constant>(Own) && Texel != Own;
      if (Apart || descriptor(Next.getArgOperand(0), DL) != Of || (!Read && usesResult(Next, Access, Loops)))
        continue;
      auto *At = fencePoint(Next, Access, Loops);
      if (auto *Before = At->getPrevNode(); !Before || !orders(*Before, Atomic, Of, DL)) {
        IRBuilder<> Builder(At);
        AIRBuilder(Builder, nulls()).CreateAtomicFence(
            MemFlags(uint32_t(MemFlags::Device) | uint32_t(MemFlags::Texture)), ThreadScope::Device
        );
      }
      Changed = true;
      break;
    }
    if (It == Block->end())
      for (auto *Next : successors(Block))
        if (Seen.insert(Next).second)
          Work.push_back(Next->begin());
  }
  return Changed;
}

PreservedAnalyses
OrderTextureAccessesPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto &DL = F.getDataLayout();
  SmallVector<std::pair<CallInst *, Descriptor>, 8> Accesses;
  SmallVector<Descriptor, 8> Written;
  for (auto &I : instructions(F)) {
    auto Name = calleeName(I);
    bool Atomic = isAtomic(Name), Store = Name.starts_with("air.write_texture");
    if (!Atomic && !Store && !Name.starts_with("air.read_texture"))
      continue;
    auto Of = descriptor(cast<CallInst>(I).getArgOperand(0), DL);
    if (Atomic || Store)
      Written.push_back(Of);
    if (!Store)
      Accesses.push_back({cast<CallInst>(&I), Of});
  }
  if (Written.empty())
    return PreservedAnalyses::all();

  auto &Loops = AM.getResult<LoopAnalysis>(F);
  bool Changed = false;
  for (auto &[Access, Of] : Accesses)
    if (is_contained(Written, Of))
      Changed |= orderAfter(*Access, Of, Loops);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
