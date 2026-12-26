#pragma once
#include "llvm/IR/PassManager.h"

/**
 * Direct3D keeps one thread's accesses to a texel in program order. Metal does not for a texture atomic and a plain
 * read or write after it: only a fence of texture memory at the device's scope orders the two (measured on Apple10,
 * where the texture's own fence and one of the threadgroup's scope both leave wrong texels).
 */

namespace llvm::air {
class OrderTextureAtomicsPass : public PassInfoMixin<OrderTextureAtomicsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
