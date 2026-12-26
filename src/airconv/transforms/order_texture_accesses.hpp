#pragma once
#include "llvm/IR/PassManager.h"

/**
 * Direct3D keeps one thread's accesses to a texel in program order. Metal does not for a read of a texture or a typed
 * buffer and a store after it, whose value the read can return, nor for an atomic and a plain read or store after it.
 * a fence of texture memory at the device's scope orders both (measured on Apple10; the texture's own fence and one of
 * the threadgroup's scope leave wrong texels after an atomic). A store that uses the first access's result waits for it.
 */

namespace llvm::air {
class OrderTextureAccessesPass : public PassInfoMixin<OrderTextureAccessesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
