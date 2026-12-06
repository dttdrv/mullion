#pragma once

#include "air_builder.hpp"
#include "llvm/IR/Function.h"
#include "llvm/IR/Value.h"
#include <optional>

namespace mullion::dxbc {

struct ConstantBufferDescriptor {
  llvm::Value *Pointer;
  llvm::Value *Metadata; // may be null
  // root constants: the root signature's 64-bit fields, each read whole (LoadConstantBuffer)
  bool Fields = false;
};

struct SamplerDescriptor {
  llvm::Value *SamplerHandle;
  llvm::Value *CubeSamplerHandle;
  llvm::Value *Metadata;
  llvm::Value *Border = nullptr; // SM50_SAMPLER_BORDER's address, when the binding can have one
  // a static sampler's, known when the pipeline is made: whether it filters anisotropically, whether its metadata
  // holds a LOD bias, and whether it is a minimum or maximum filter
  std::optional<bool> Anisotropic, Biased, Reduces;
};

struct TextureDescirptor {
  llvm::Value *ResourceHandle;
  llvm::Value *Metadata;
  bool GlobalCoherent;
  llvm::air::Texture::ResourceKind ResourceKind;
  llvm::air::Texture::ResourceKind ResourceKindLogical;
  llvm::air::Texture::MemoryAccess MemoryAccess;
  llvm::air::Texture::SampleType SampleType;
  llvm::Value *Range = nullptr; // where its format range is (SM50_SAMPLER_BORDER), when the binding has one
  bool IsUAV = false;
};

struct BufferDescriptor {
  llvm::Value *Pointer;
  llvm::Value *Metadata;
  uint32_t StructureStride;
  bool GlobalCoherent;
  // whether an access out of its bounds is defined: not through a root descriptor, nor through a descriptor root
  // signature 1.1 says is static ("Out of bounds accesses to any Buffer views ... are invalid and produce undefined
  // results", Root Signature Version 1.1, Static and Volatile Flags)
  bool Bounded = true;
};

struct CounterDescriptor {
  llvm::Value *Pointer;
};

using RangeId = uint32_t;

class BindingMap {
public:
  virtual ~BindingMap() = default;
  virtual std::optional<ConstantBufferDescriptor>
  GetConstantBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual std::optional<SamplerDescriptor>
  GetSampler(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual std::optional<TextureDescirptor>
  GetSRVTexture(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual std::optional<TextureDescirptor>
  GetUAVTexture(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual std::optional<BufferDescriptor>
  GetSRVBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual std::optional<BufferDescriptor>
  GetUAVBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual std::optional<CounterDescriptor>
  GetUAVCounter(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  // the device's table of lock words for 64-bit atomics (word 0 its index mask), where the binding carries one
  virtual llvm::Value *
  GetAtomicLocks(llvm::air::AIRBuilder &Builder) {
    return nullptr;
  }
  virtual llvm::Value *
  GetSparseBufferMappings(llvm::air::AIRBuilder &Builder) {
    return nullptr;
  }
  // AGXMetalG14G's backend compiler crashes (XPC_ERROR_CONNECTION_INTERRUPTED) when an object or mesh shader combines
  // air.payload with an air.indirect_buffer whose offset 0 is never loaded; touch offset 0 with a volatile load.
  virtual void
  TouchIndirectBuffers(llvm::Function *, llvm::IRBuilder<> &) {}

protected:
  static void
  TouchIndirectBufferArg(llvm::Function *Fn, uint32_t ArgIndex, llvm::IRBuilder<> &Builder) {
    if (~ArgIndex == 0 || ArgIndex >= Fn->arg_size())
      return;
    auto *Arg = Fn->getArg(ArgIndex);
    if (!Arg->getType()->isPointerTy() || Arg->getType()->getPointerAddressSpace() != 2u)
      return;
    auto *I32 = Builder.getInt32Ty();
    auto *Ptr = Builder.CreateBitCast(Arg, llvm::Type::getInt32PtrTy(Builder.getContext(), 2));
    Builder.CreateLoad(I32, Ptr, /*isVolatile=*/true);
  }
};

} // namespace mullion::dxbc