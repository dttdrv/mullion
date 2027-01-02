#include "count_exchanges.hpp"
#include "waiting_loops.hpp"
#include "../nt/air_builder.hpp"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

namespace llvm::air {

static constexpr unsigned Device = 1;

PreservedAnalyses
CountExchangesPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto &Module = *F.getParent();
  auto *Entries = Module.getNamedMetadata("air.fragment");
  if (!Entries || !Entries->getNumOperands())
    return PreservedAnalyses::all();
  AtomicCmpXchgInst *First = nullptr;
  for (auto &I : instructions(F))
    if (auto *Exchange = dyn_cast<AtomicCmpXchgInst>(&I); Exchange && Exchange->getPointerAddressSpace() == Device) {
      First = Exchange;
      break;
    }
  // Metal counts every other write
  if (!First || any_of(Module, [](Function &Other) {
        return any_of(instructions(Other), [](Instruction &I) { return Written(I) && !isa<AtomicCmpXchgInst>(I); });
      }))
    return PreservedAnalyses::all();
  // the exchange stays LLVM's cmpxchg: beside Metal's own compare-exchange, which counts, Metal's compiler takes loads
  // out of a loop that waits for them
  IRBuilder<> Builder(First);
  auto Attributes = AttributeList()
                        .addFnAttribute(F.getContext(), Attribute::Convergent)
                        .addFnAttribute(F.getContext(), Attribute::NoUnwind)
                        .addFnAttribute(F.getContext(), Attribute::WillReturn);
  auto *Active = Builder.CreateCall(Module.getOrInsertFunction(
      "air.simd_active_threads_mask.i64", FunctionType::get(Builder.getInt64Ty(), false), Attributes
  ));
  Active->setAttributes(Attributes);
  // a thread that runs is in the mask. should a helper not be, what it does to memory has no effect
  Builder.SetInsertPoint(
      SplitBlockAndInsertIfThen(Builder.CreateICmpEQ(Active, Builder.getInt64(0)), First->getIterator(), false)
  );
  AIRBuilder(Builder, nulls()).CreateAtomicRMW(AtomicRMWInst::Or, First->getPointerOperand(), Builder.getInt32(0));
  return PreservedAnalyses::none();
}

} // namespace llvm::air
