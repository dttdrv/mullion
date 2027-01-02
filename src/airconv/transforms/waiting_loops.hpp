#pragma once
#include "llvm/IR/Instruction.h"
#include "llvm/IR/PassManager.h"

namespace llvm::air {
/** the address or texture handle that the instruction writes through, or null if it writes no buffer or texture */
Value *Written(Instruction &I);

/**
 * Whether each loop of the function also ends in a run whose writes are left out: in a pixel shader's run for a sample
 * that is not the first of its pixel, or one that is discarded. Such a run sees what other runs write, and nothing of
 * its own. Its atomics return 0, and its compare-exchanges the value they compare with (dxbc_converter.cpp's
 * gate_writes).
 *
 * A loop ends if none of its branches depends on memory that the shader writes, if it has a fixed number of turns, or
 * if it leaves in its first three turns once its compare-exchanges return the value they compare with. What cannot
 * be followed counts as a loop that does not end.
 *
 * With `Coherent`, a globallycoherent texture that the function only reads counts as one it writes: it can be another
 * view of one, and once such a read is made anew in each turn, the loop sees what is stored through the other.
 */
bool EndsWithoutWrites(Function &F, FunctionAnalysisManager &AM, bool Coherent = false);

/**
 * On a function that the converter made in a way that is only right if EndsWithoutWrites. CheckLoopsPass takes it off
 * one for which that is true, and SM50Compile converts one that still has it again without what depends on it.
 */
constexpr const char *kIfLoopsEnd = "mullion.if-loops-end";

class CheckLoopsPass : public PassInfoMixin<CheckLoopsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

/**
 * Makes a fragment function's read of a texel anew for each sample where a store or atomic of the function to the same
 * texture can come before it. Metal's compiler does a read once for all samples of a pixel if they have the texel in
 * common, ahead of the shader's own writes and out of the loop it is in. Neither a fence nor a barrier keeps it in
 * place (docs/workarounds.md). So its first coordinate has sample_id >> 8 added, which is always 0. A buffer's load has
 * it added to its address in a loop that does a compare-exchange on the same buffer.
 *
 * A read of a globallycoherent texture is made anew behind any store, atomic or barrier of the function, also where the
 * function does not write the texture: what comes before it can show that another shader's store to the texel is done.
 *
 * A loop can end today by the old value alone. So nothing changes in a function for which EndsWithoutWrites is false.
 * If it is false only with `Coherent`, a globallycoherent read counts as any other: it is made anew only behind the
 * function's own write to the same texture.
 */
class ReadPerSamplePass : public PassInfoMixin<ReadPerSamplePass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
