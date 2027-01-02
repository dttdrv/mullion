#pragma once
#include "llvm/IR/Module.h"
#include "llvm/Passes/OptimizationLevel.h"

namespace mullion {

void initializeModule(llvm::Module &M);

// the function of one group of a kernel that runs several (run_resident_groups). it is optimized on its own, where no
// loop but the shader's own goes around it, then inlined
constexpr char kResidentGroup[] = "mullion.group";

// false, with the verifier's findings in Error, for a module that is not well formed
bool runOptimizationPasses(llvm::Module &M, llvm::raw_ostream &Error);

void linkMSAD(llvm::Module &M);

void linkDenorm(llvm::Module &M);

void linkSamplePos(llvm::Module &M);

void linkTessellation(llvm::Module &M);

bool linkRayQuery(llvm::Module &M);

} // namespace mullion