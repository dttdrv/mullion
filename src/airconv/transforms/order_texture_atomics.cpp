#include "order_texture_atomics.hpp"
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

// the descriptor a handle is loaded from: one loaded again in another branch is the same texture
static std::pair<const Value *, int64_t>
descriptor(const Value *Handle, const DataLayout &DL) {
  auto *Load = dyn_cast<LoadInst>(Handle);
  if (!Load)
    return {Handle, 0};
  APInt Offset(DL.getIndexTypeSizeInBits(Load->getPointerOperandType()), 0);
  auto *Base = Load->getPointerOperand()->stripAndAccumulateConstantOffsets(DL, Offset, true);
  return {Base, Offset.getSExtValue()};
}

static bool
orders(const Instruction &I) {
  if (calleeName(I) != "air.atomic.fence")
    return false;
  auto operand = [&](unsigned Index) { return cast<ConstantInt>(cast<CallInst>(I).getArgOperand(Index))->getZExtValue(); };
  return (operand(0) & uint32_t(MemFlags::Texture)) && operand(1) && operand(2) == uint32_t(ThreadScope::Device);
}

// whether the instruction takes its value or its texel from the atomic's result of the same turn of its loop
static bool
usesResult(const Instruction &User, const CallInst *Atomic, const LoopInfo &Loops) {
  SmallPtrSet<const Value *, 16> Seen;
  SmallVector<const Value *, 16> Work(User.operand_values());
  while (!Work.empty()) {
    auto *V = Work.pop_back_val();
    if (V == Atomic)
      return true;
    auto *I = dyn_cast<Instruction>(V);
    if (!I || !Seen.insert(V).second)
      continue;
    auto *Loop = Loops.getLoopFor(I->getParent());
    bool Earlier = isa<PHINode>(I) && Loop && Loop->getHeader() == I->getParent() && Loop->contains(Atomic);
    if (!Earlier)
      Work.append(I->value_op_begin(), I->value_op_end());
  }
  return false;
}

// whether the thread can come from the atomic, with no fence between, to a read of its texture or to a store that does
// not wait for the atomic's result. a read needs the fence in any case: it can hit a line another thread cached
static bool
reachesUnorderedAccess(CallInst *Atomic, const LoopInfo &Loops) {
  auto &DL = Atomic->getDataLayout();
  auto Texture = descriptor(Atomic->getArgOperand(0), DL);
  SmallPtrSet<BasicBlock *, 16> Seen;
  SmallVector<BasicBlock::iterator, 16> Work{std::next(Atomic->getIterator())};
  while (!Work.empty()) {
    auto It = Work.pop_back_val();
    auto *Block = It->getParent();
    for (; It != Block->end() && !orders(*It); ++It) {
      auto Name = calleeName(*It);
      bool Read = Name.starts_with("air.read_texture");
      if (!Read && !Name.starts_with("air.write_texture"))
        continue;
      auto &Access = cast<CallInst>(*It);
      auto *Texel = Access.getArgOperand(1), *Own = Atomic->getArgOperand(1);
      bool Apart = isa<Constant>(Texel) && isa<Constant>(Own) && Texel != Own;
      if (!Apart && descriptor(Access.getArgOperand(0), DL) == Texture && (Read || !usesResult(Access, Atomic, Loops)))
        return true;
    }
    if (It == Block->end())
      for (auto *Next : successors(Block))
        if (Seen.insert(Next).second)
          Work.push_back(Next->begin());
  }
  return false;
}

PreservedAnalyses
OrderTextureAtomicsPass::run(Function &F, FunctionAnalysisManager &AM) {
  SmallVector<CallInst *, 4> Atomics;
  for (auto &I : instructions(F))
    if (auto Name = calleeName(I); Name.starts_with("air.atomic_") && Name.contains("_explicit_texture"))
      Atomics.push_back(cast<CallInst>(&I));

  if (Atomics.empty())
    return PreservedAnalyses::all();

  auto &Loops = AM.getResult<LoopAnalysis>(F);
  bool Changed = false;
  for (auto *Atomic : Atomics) {
    if (!reachesUnorderedAccess(Atomic, Loops))
      continue;
    IRBuilder<> Builder(Atomic->getNextNode());
    AIRBuilder(Builder, nulls()).CreateAtomicFence(
        MemFlags(uint32_t(MemFlags::Device) | uint32_t(MemFlags::Texture)), ThreadScope::Device
    );
    Changed = true;
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
