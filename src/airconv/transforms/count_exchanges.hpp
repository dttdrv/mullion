#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Makes a fragment function that writes memory with compare-exchanges on buffers alone one that Metal knows to write
 * memory. Metal does not count LLVM's cmpxchg as a write, and leaves such a function out where a later opaque draw or a
 * nearer one hides the fragment. The function gets an atomic that Metal counts, in a branch that no thread takes.
 *
 * Metal's own compare-exchange counts too, but its compiler then takes loads out of a loop with one that it leaves there
 * beside LLVM's instruction, and a loop that waits for such a load does not end (docs/workarounds.md).
 */
class CountExchangesPass : public PassInfoMixin<CountExchangesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
