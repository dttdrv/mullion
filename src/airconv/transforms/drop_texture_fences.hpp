#pragma once
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"

/**
 * Drops the fence after a store to a texture the shader never reads when no later store of the same thread can name the
 * same texel. The converter fences every store to a texture that one thread stores to more than once
 * (UnorderedAccessViewInfo::stores_again), but most such threads store to texels of their own, as a downsampler does,
 * and a fence waits for the store before it: on an M5 Max, a pass of 16 stores a thread took 26.7 ms with a fence after
 * each and 1.4 ms without.
 *
 * Two stores of one value through one view need none either: a loop that clears a list of texels, which can name one
 * twice, has no fence.
 *
 * In a vertex, object or mesh function a long loop of fenced stores hangs the GPU (docs/workarounds.md). There one
 * fence behind the outermost loop takes the place of those in it. It keeps the order of a store in the loop and one
 * after it. Two stores to a texel within one loop keep none.
 *
 * Only a fence marked StoreFenceMetadata is touched (AIRBuilder::CreateWrite): the others are for a read. A ray tracing
 * shader keeps them all, as the shaders that run on its thread after it are not in its module.
 */

namespace llvm::air {
constexpr const char *StoreFenceMetadata = "mullion.store_fence";

// marks a loop, by its branch back, each turn of which is another shader invocation: Direct3D does not order their
// stores
void MarkInvocationLoop(CondBrInst *Back);

// whether the two texture handles or buffer addresses are read from different descriptors, whose resources are taken to be
// different
bool DifferentSlots(const Value *A, const Value *B, const DataLayout &DL);

class DropTextureFencesPass : public PassInfoMixin<DropTextureFencesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

/**
 * Keeps a thread's store to a texel after its own atomic on it, which Metal does not order even with a texture fence
 * between the two (docs/workarounds.md). A 32-bit store becomes an atomic store if the thread always runs an atomic
 * through the same descriptor as well, before or after it: on a texture made without WMTTextureUsageShaderAtomic an
 * atomic store can write nothing, and another descriptor, or an atomic in a branch not taken, does not tell that the
 * texture has it. An atomic store is an atomic to the stores after it.
 * Any other store an atomic can precede gets a fence over device memory. So does a 64-bit one, which has no atomic
 * store.
 *
 * Another shader of a ray is not seen here. Direct3D orders its stores only past a DeviceMemoryBarrier(), which is such
 * a fence.
 */
class OrderStoresAfterAtomicsPass : public PassInfoMixin<OrderStoresAfterAtomicsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

/**
 * Puts a texture fence before a read of a globally coherent texture in a loop that can wait for its value: without one
 * a loop that waits for another threadgroup's store may never see it, with a device-coherent read as well
 * (docs/workarounds.md). A loop that reads another texel each turn, or in which no branch depends on what it read,
 * waits for none and gets no fence. Neither does one in a vertex, object or mesh function, where a long loop of fences
 * hangs the GPU, nor a read of a texture the shader does not write, which has no texture.fence().
 */
class FenceCoherentReadsPass : public PassInfoMixin<FenceCoherentReadsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

/**
 * Orders a thread's reads of a texel, its atomics on it and its stores to it after a read, which Metal does not
 * (docs/workarounds.md). A read after one gets a fence over device and texture memory at device scope: a texture fence
 * does not help there. An atomic or store after a read, which can return what the later access leaves, gets a texture
 * fence, or one over texture memory at device scope if the two are through views not known to be the same. It gets none
 * if it uses the value read.
 */
class OrderReadsPass : public PassInfoMixin<OrderReadsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
