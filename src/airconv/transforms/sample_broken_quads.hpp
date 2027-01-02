#pragma once
#include "llvm/IR/PassManager.h"

/**
 * Gives a pixel shader's samples the LOD of their whole quad where not every lane of it runs, if their address is an
 * input, as D3D defines it in any flow control (D3D11.3 16.8.2): Metal takes an implicit LOD from the differences
 * between the lanes, and a lane that left before the sample, as by returning, gives it no address. in front of such a
 * sample the shader asks whether all four lanes are there (a helper lane is), and where one is missing it samples with
 * the gradients that HoistDerivativesPass' rule takes in the entry block. a whole quad keeps Metal's implicit LOD,
 * which differs from the one of gradients by up to a mip. the branch is marked for MergeSampleBranchesPass, which has
 * to follow. a sample that whole quads reach anyway is left alone: a branch on constant memory, or on air.quad_all as
 * those of Converter::SampleImplicit, does not split a quad. an address that the shader computes keeps the implicit LOD
 * in all quads, and so does a LOD query: it has no form with gradients, and what Metal returns for whole quads depends
 * on whether the sampler is anisotropic, which is not known here.
 */

namespace llvm::air {
class SampleBrokenQuadsPass : public PassInfoMixin<SampleBrokenQuadsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
