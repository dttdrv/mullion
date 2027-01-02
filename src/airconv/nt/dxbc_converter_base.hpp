/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once
#include <cmath>
#include <optional>
#include "../air_signature.hpp"
#include "llvm/IR/Constants.h"
#include "llvm/IR/FMF.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Value.h"

#include "../airconv_public.h"
#include "../dxbc_instructions.hpp"
#include "adt.hpp"
#include "air_builder.hpp"
#include "dxbc_binding_map.hpp"
#include "tl/generator.hpp"
#include "ftl.hpp"

namespace mullion::dxbc {

using mask_t = uint32_t;

constexpr mask_t kMaskAll = 0b1111;
constexpr mask_t kMaskComponentX = 0b1;
constexpr mask_t kMaskComponentY = 0b10;
constexpr mask_t kMaskComponentZ = 0b100;
constexpr mask_t kMaskComponentW = 0b1000;
constexpr mask_t kMaskVecXY = 0b11;
constexpr mask_t kMaskVecXYZ = 0b111;

struct io_binding_map;
struct context;

struct TextureResourceHandle {
  llvm::air::Texture Texture;
  llvm::air::Texture::ResourceKind Logical;
  llvm::Value *Handle;
  llvm::Value *Metadata;
  Swizzle Swizzle;
  bool GlobalCoherent;
  llvm::Value *Range = nullptr;
  bool IsUAV = false;
};

struct BufferHandle {
  llvm::Value *Pointer;
  llvm::Value *Metadata;    // can be null
  uint32_t StructureStride; // 0 if not structured
  bool GlobalCoherent = false;
  bool Bounded = true; // BufferDescriptor::Bounded
  // the metadata an access is checked against, where it has to be
  llvm::Value *Bounds() const { return Bounded ? Metadata : nullptr; }
};

struct BufferResourceHandle : BufferHandle {
  Swizzle Swizzle;
};

struct AtomicBufferResourceHandle : BufferHandle {
  mask_t Mask;
};

struct UAVCounterHandle {
  llvm::Value *Pointer;
};

struct SamplerHandle {
  llvm::Value *Handle;
  llvm::Value *HandleCube;
  llvm::Value *Bias;
  llvm::Value *Metadata;
  llvm::Value *Border;
};

// a register's interpolants, one per component the shader takes of it
struct InterpolantHandle {
  std::array<llvm::Value *, 4> Component;
  bool Perspective;
};

enum class TessellatorPartitioning {
  integer,
  pow2,
  fractional_odd,
  fractional_even,
};

enum class TessellatorOutputPrimitive {
  point,
  line,
  triangle,
  triangle_ccw,
};

// an atomic's binary operation, as the AIR builder takes it
inline llvm::AtomicRMWInst::BinOp
to_air_binop(AtomicBinaryOp op) {
  switch (op) {
  case AtomicBinaryOp::And:
    return llvm::AtomicRMWInst::And;
  case AtomicBinaryOp::Or:
    return llvm::AtomicRMWInst::Or;
  case AtomicBinaryOp::Xor:
    return llvm::AtomicRMWInst::Xor;
  case AtomicBinaryOp::Add:
    return llvm::AtomicRMWInst::Add;
  case AtomicBinaryOp::IMax:
    return llvm::AtomicRMWInst::Max;
  case AtomicBinaryOp::IMin:
    return llvm::AtomicRMWInst::Min;
  case AtomicBinaryOp::UMax:
    return llvm::AtomicRMWInst::UMax;
  case AtomicBinaryOp::UMin:
    return llvm::AtomicRMWInst::UMin;
  case AtomicBinaryOp::Xchg:
    return llvm::AtomicRMWInst::Xchg;
  }
  llvm_unreachable("unhandled atomic binary op");
}

class Converter {
public:
  Converter(llvm::air::AIRBuilder &air, context &ctx_legacy, io_binding_map &res_legacy) :
      air(air),
      ir(air.builder),
      ctx(ctx_legacy),
      res(res_legacy) {}

  /* Load Operands */

  llvm::Value *
  LoadOperandIndex(const uint32_t &SrcOpIndex) {
    return ir.getInt32(SrcOpIndex);
  }
  llvm::Value *LoadOperandIndex(const IndexByIndexableTempComponent &SrcOpIndex);
  llvm::Value *LoadOperandIndex(const IndexByTempComponent &SrcOpIndex);
  llvm::Value *LoadOperandIndex(const IndexByOutputControlPointId &SrcOpIndex);

  llvm::Value *
  LoadOperandIndex(const OperandIndex &SrcOpIndex) {
    return std::visit([this](auto &SrcOpIndex) { return this->LoadOperandIndex(SrcOpIndex); }, SrcOpIndex);
  }
  llvm::Value *LoadOperand(const SrcOperandConstantBuffer &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandImmediateConstantBuffer &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandImmediate32 &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandInput &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandIndexableInput &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandTemp &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandAttribute &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandIndexableTemp &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandInputICP &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandInputPC &SrcOp, mask_t Mask);
  llvm::Value *LoadOperand(const SrcOperandInputOCP &SrcOp, mask_t Mask);
  llvm::Value *LoadIndexedOperand(
      llvm::Type *TyHandle, llvm::Value *Handle, llvm::ArrayRef<llvm::Value *> Indices, SrcOperandCommon C, mask_t Mask
  );
  llvm::Value *LoadComponentOperand(
      llvm::Type *TyHandle, llvm::Value *Handle, llvm::Type *TyVec, SrcOperandCommon C, mask_t Mask,
      llvm::function_ref<llvm::Value *(int)> IndexOf
  );

  llvm::Value *
  LoadOperand(const SrcOperand &SrcOp, mask_t Mask) {
    return std::visit([Mask, this](auto &SrcOp) { return this->LoadOperand(SrcOp, Mask); }, SrcOp);
  }

  llvm::Value *ApplySrcModifier(SrcOperandCommon C, llvm::Value *Value, mask_t Mask);

  std::optional<TextureResourceHandle> LoadTexture(const SrcOperandResource &SrcOp);
  std::optional<TextureResourceHandle> LoadTexture(const SrcOperandUAV &SrcOp);
  std::optional<TextureResourceHandle> LoadTexture(const AtomicDstOperandUAV &DstOp);
  std::optional<TextureResourceHandle>
  LoadTexture(const std::variant<SrcOperandResource, SrcOperandUAV> &SrcOp) {
    return std::visit([this](auto &SrcOp) { return this->LoadTexture(SrcOp); }, SrcOp);
  }
  std::optional<TextureResourceHandle>
  LoadTexture(const std::variant<AtomicDstOperandUAV, AtomicOperandTGSM> &SrcOp) {
    return std::visit(
        patterns{
            [](AtomicOperandTGSM &) { return std::optional<TextureResourceHandle>(); },
            [this](auto &DstOp) { return this->LoadTexture(DstOp); }
        },
        SrcOp
    );
  }

  std::optional<SamplerHandle> LoadSampler(const SrcOperandSampler &SrcOp);

  std::optional<BufferResourceHandle> LoadBuffer(const SrcOperandResource &SrcOp);
  std::optional<BufferResourceHandle> LoadBuffer(const SrcOperandUAV &SrcOp);
  std::optional<AtomicBufferResourceHandle> LoadBuffer(const AtomicDstOperandUAV &DstOp);
  std::optional<BufferResourceHandle> LoadBuffer(const SrcOperandTGSM &SrcOp);
  std::optional<AtomicBufferResourceHandle> LoadBuffer(const AtomicOperandTGSM &DstOp);
  std::optional<BufferResourceHandle>
  LoadBuffer(const std::variant<SrcOperandResource, SrcOperandUAV> &SrcOp) {
    return std::visit([this](auto &SrcOp) { return this->LoadBuffer(SrcOp); }, SrcOp);
  }
  std::optional<BufferResourceHandle>
  LoadBuffer(const std::variant<SrcOperandResource, SrcOperandUAV, SrcOperandTGSM> &SrcOp) {
    return std::visit([this](auto &SrcOp) { return this->LoadBuffer(SrcOp); }, SrcOp);
  }
  std::optional<AtomicBufferResourceHandle>
  LoadBuffer(const std::variant<AtomicDstOperandUAV, AtomicOperandTGSM> &SrcOp) {
    return std::visit([this](auto &DstOp) { return this->LoadBuffer(DstOp); }, SrcOp);
  }

  std::optional<UAVCounterHandle> LoadCounter(const AtomicDstOperandUAV &SrcOp);

  llvm::Value *LoadAtomicOpAddress(const AtomicBufferResourceHandle &Handle, const SrcOperand &Address);

  std::optional<InterpolantHandle> LoadInterpolant(uint32_t Index);

  /* Store Operands */

  void
  StoreOperand(const DstOperandNull &DstOp, llvm::Value *Value) {
    // NOP
  }
  void
  StoreOperand(const DstOperandSideEffect &DstOp, llvm::Value *Value) {
    // NOP
  }
  void StoreOperand(const DstOperandOutput &DstOp, llvm::Value *Value);
  void StoreOperand(const DstOperandOutputCoverageMask &DstOp, llvm::Value *Value);
  void StoreOperand(const DstOperandOutputStencilRef &DstOp, llvm::Value *Value);
  void StoreOperand(const DstOperandOutputDepth &DstOp, llvm::Value *Value);
  void StoreOperand(const DstOperandIndexableOutput &DstOp, llvm::Value *Value);
  void StoreOperand(const DstOperandTemp &DstOp, llvm::Value *Value);
  void StoreOperand(const DstOperandIndexableTemp &DstOp, llvm::Value *Value);
  // a register of the stage's outputs, or of the patch's in a hull shader's fork or join `Phase`
  void StoreOutput(uint32_t Phase, llvm::Value *Register, mask_t Mask, llvm::Value *Value);
  // the components of a register that is not a vector in memory, each at `IndexOf` it
  void StoreComponents(
      llvm::Type *TyHandle, llvm::Value *Handle, mask_t Mask, llvm::Value *Value,
      llvm::function_ref<llvm::Value *(int)> IndexOf
  );

  void
  StoreOperand(const DstOperand &DstOp, llvm::Value *Value, bool Saturate = false) {
    std::visit(
        [=, this](auto &DstOp) {
          auto Value_ = Value;
          // sat(NaN) is 0 (D3D11.3 22.19.1). MSL leaves Metal's fast variant undefined for a NaN, and d3d12_minmax
          // checks that the GPU gives it
          if (DstOp._.write_type == OperandDataType::Float && Saturate)
            Value_ = air.CreateFPUnOp(llvm::air::AIRBuilder::saturate, Value);
          this->StoreOperand(DstOp, Value_);
        },
        DstOp
    );
  }

  void StoreFeedback(const std::optional<DstOperand> &Feedback, llvm::Value *Residency);

  /* Instructions */

  void
  operator()(const InstNop &) {
    // just do nothing
  }

  void
  operator()(const InstPixelDiscard &) {
    air.CreateDiscard();
  }

  void
  operator()(const InstSync &sync) {
    using namespace llvm::air;
    MemFlags mem_flag = sync.tgsm_memory_barrier ? MemFlags::Threadgroup : MemFlags::None;
    // HLSL's globallycoherent: "memory barriers and syncs flush data across the entire GPU", which a threadgroup
    // barrier does not do on Apple7
    auto uav_boundary =
        sync.tgsm_execution_barrier && CoherentGroupSync() ? InstSync::UAVBoundary::global : sync.uav_boundary;
    if (uav_boundary != InstSync::UAVBoundary::none) {
      mem_flag |= MemFlags::Device | MemFlags::Texture;
      air.CreateAtomicFence(
          mem_flag,
          // scopes are an enumeration: the device's contains the threadgroup's
          uav_boundary == InstSync::UAVBoundary::global ? ThreadScope::Device : ThreadScope::Threadgroup
      );
      if (sync.tgsm_execution_barrier)
        air.CreateBarrier(MemFlags::None);
    } else if (sync.tgsm_execution_barrier) {
      air.CreateBarrier(mem_flag);
    } else if (sync.tgsm_memory_barrier) {
      air.CreateAtomicFence(mem_flag, ThreadScope::Threadgroup);
    }
  }

  void operator()(const InstMov &);
  void operator()(const InstMovConditional &);
  void operator()(const InstSwapConditional &);
  void operator()(const InstDotProduct &);
  void operator()(const InstFloatUnaryOp &);
  void operator()(const InstFloatBinaryOp &);
  void operator()(const InstIntegerUnaryOp &);
  void operator()(const InstIntegerBinaryOp &);
  void operator()(const InstPartialDerivative &);

  void operator()(const InstConvert &);

  void operator()(const InstFloatCompare &);
  void operator()(const InstFloatMAD &);
  void operator()(const InstSinCos &);
  void operator()(const InstIntegerCompare &);
  void operator()(const InstIntegerMAD &);
  void operator()(const InstIntegerBinaryOpWithTwoDst &);

  void operator()(const InstExtractBits &);
  void operator()(const InstBitFiledInsert &);

  void operator()(const InstLoad &);
  void operator()(const InstLoadUAVTyped &);
  void operator()(const InstStoreUAVTyped &);

  void operator()(const InstSample &);
  void operator()(const InstGather &);
  void operator()(const InstCalcLOD &);
  void operator()(const InstResourceInfo &);

  void operator()(const InstSampleInfo &);
  void operator()(const InstSamplePos &);
  void operator()(const InstBufferInfo &);

  void operator()(const InstLoadRaw &);
  void operator()(const InstStoreRaw &);
  void operator()(const InstLoadStructured &);
  void operator()(const InstStoreStructured &);

  void operator()(const InstAtomicBinOp &);
  void operator()(const InstAtomicImmCmpExchange &);
  void operator()(const InstAtomicImmCounter &);

  void operator()(const InstInterpolateCentroid &);
  void operator()(const InstInterpolateSample &);
  void operator()(const InstInterpolateOffset &);

  void operator()(const InstMaskedSumOfAbsDiff &);
  void operator()(const InstEmit &);
  void operator()(const InstCut &);

  /* Utils */

  bool
  IsNull(const DstOperand &DstOp) {
    return std::visit(patterns{[](DstOperandNull &) { return true; }, [](auto &) { return false; }}, DstOp);
  }

  mask_t
  GetMask(const DstOperand &DstOp) {
    return std::visit(
        patterns{
            [](DstOperandNull) { return (uint32_t)0b1111; },
            [](DstOperandSideEffect) { return (uint32_t)0b1111; },
            [](auto dst) { return dst._.mask; },
        },
        DstOp
    );
  }

  llvm::Value *
  MaxIfInMask(uint64_t Mask, llvm::Value *Value) {
    llvm::Value *Max = llvm::ConstantInt::getAllOnesValue(Value->getType());
    return ir.CreateSelect(ir.CreateIsNull(ir.CreateAnd(Value, Mask)), Value, Max);
  }

  int32_t
  ComponentFromScalarMask(mask_t Mask, Swizzle Swizzle) {
    switch (Mask) {
    case 0b1:
      return Swizzle[0];
    case 0b10:
      return Swizzle[1];
    case 0b100:
      return Swizzle[2];
    case 0b1000:
      return Swizzle[3];
    default: {
      // e.g. mov r1.xyzw v1.xxxx
      mask_t AccessMask = MemoryAccessMask(Mask, Swizzle);
      switch (AccessMask) {
      case 0b1:
      case 0b10:
      case 0b100:
      case 0b1000:
        return __builtin_ctz(AccessMask);
      default:
        break;
      }
      break;
    }
    }
    return -1;
  }

  llvm::Value *BitcastToFloat(llvm::Value *Value);
  llvm::Value *BitcastToInt32(llvm::Value *Value);
  llvm::Value *TruncAndBitcastToHalf(llvm::Value *Value);
  llvm::Value *ZExtAndBitcastToInt32(llvm::Value *Value);
  llvm::Value *ZExtAndBitcastToFloat(llvm::Value *Value);

  llvm::Value *MaskSwizzle(llvm::Value *Value, mask_t Mask, Swizzle Swizzle = swizzle_identity);

  llvm::Value *
  ExtractElement(llvm::Value *MaybeVector, uint64_t Element) {
    if (llvm::isa<llvm::VectorType>(MaybeVector->getType())) {
      return ir.CreateExtractElement(MaybeVector, Element);
    }
    return MaybeVector;
  }

  llvm::Value *
  VectorSplat(uint32_t ElementCount, llvm::Value *MaybeScaler) {
    if (auto VecTy = llvm::dyn_cast<llvm::FixedVectorType>(MaybeScaler->getType())) {
      if (VecTy->getNumElements() == ElementCount) {
        return MaybeScaler;
      }
      assert(0 && "invalid vector type");
    }
    return ir.CreateVectorSplat(ElementCount, MaybeScaler);
  }

  tl::generator<std::pair<uint32_t, uint32_t>>
  EnumerateComponents(mask_t Mask) {
    Mask &= kMaskAll;
    unsigned Index = 0;
    while (Mask) {
      co_yield std::pair{__builtin_ctz(Mask), Index++};
      Mask &= Mask - 1; // clear lowest set bit
    }
  }

  llvm::Value *
  ExtractFromCombinedMask(llvm::Value *Value, mask_t CombinedMask, mask_t Mask) {
    if (Mask == CombinedMask)
      return Value;

    switch (Mask) {
      case 0b1:
      case 0b10:
      case 0b100:
      case 0b1000:
        // the value holds only the combined mask's components, packed
        return ir.CreateExtractElement(Value, __builtin_popcount(CombinedMask & (Mask - 1)));
      default:
        break;
    }

    llvm::SmallVector<int, 4> Idx;
    unsigned SrcIdx = 0;
    for (unsigned Bit = 0; Bit < 4; ++Bit) {
      if (CombinedMask & (1 << Bit)) {
        if (Mask & (1 << Bit))
          Idx.push_back(SrcIdx);
        SrcIdx++;
      }
    }

    return ir.CreateShuffleVector(Value, Idx);
  }

  mask_t
  MemoryAccessMask(mask_t Mask, Swizzle Swizzle) {
    mask_t Ret = 0;
    for (unsigned Bit = 0; Bit < 4; ++Bit) {
      if (Mask & (1 << Bit)) {
        Ret |= (1 << Swizzle[Bit]);
      }
    }
    return Ret;
  }

  llvm::Value *
  DecodeTextureBufferOffset(llvm::Value *Metadata) {
    return ir.CreateTrunc(Metadata, air.getIntTy());
  }

  llvm::Value *
  DecodeTextureMinLODClamp(llvm::Value *Metadata) {
    return ir.CreateBitCast(ir.CreateTrunc(Metadata, air.getIntTy()), air.getFloatTy());
  }

  llvm::Value *
  DecodeSamplerBias(llvm::Value *Metadata) {
    auto Bias = ir.CreateFMul(
        ir.CreateSIToFP(ir.CreateTrunc(Metadata, ir.getInt16Ty()), air.getFloatTy()),
        llvm::ConstantFP::get(air.getFloatTy(), std::ldexp(1.0, -SM50_SAMPLER_METADATA_LOD_FRACTION_BITS))
    );
    SamplerBiases[Bias] = Metadata;
    return Bias;
  }

  // the resource's min-LOD clamp, raised by a shader clamp or applied to an explicit LOD (D3D11.3 5.8.2)
  llvm::Value *
  ClampMinLOD(llvm::Value *Metadata, llvm::Value *LOD) {
    auto Clamp = DecodeTextureMinLODClamp(Metadata);
    return LOD ? air.CreateFPBinOp(llvm::air::AIRBuilder::fmax, Clamp, LOD) : Clamp;
  }

  // a view min-LOD clamp past the view's last mip removes every mip (D3D11.3 5.8.5), so a sample returns 0; the
  // runtime stores the mip count for such a clamp
  llvm::Value *
  ClampSample(const TextureResourceHandle &Tex, llvm::Value *Value) {
    auto Mips = air.CreateTextureQuery(Tex.Texture, Tex.Handle, llvm::air::Texture::num_mip_levels, ir.getInt32(0));
    auto Empty = ir.CreateFCmpOGE(
        DecodeTextureMinLODClamp(Tex.Metadata), air.CreateConvertToFloat(Mips, llvm::air::Signedness::Unsigned)
    );
    return ir.CreateSelect(Empty, llvm::Constant::getNullValue(Value->getType()), Value);
  }

  // what a sample or a gather reads: a texture, through a sampler of its form, at an address of its form
  struct SampleAccess {
    TextureResourceHandle Tex;
    llvm::Value *Sampler, *SamplerMetadata, *SamplerBias, *Border;
    llvm::Value *Coord, *ArrayIndex; // the index is null for a kind without one
    std::array<int32_t, 3> Offset = {};
  };

  // how a sample chooses its LOD (D3D11.3 7.18.11). `Bias` is the sampler's and the sample's own together, `MinLOD` the
  // view's clamp and the sample's own
  struct QuadLOD { // from its quad's derivatives, in a pixel shader
    llvm::Value *Bias, *MinLOD;
  };
  struct GradientLOD { // from gradients, not biased yet
    llvm::Value *DDX, *DDY, *Bias, *MinLOD;
  };
  struct ExplicitLOD { // `LOD`, biased and clamped, made from `Level`, which only a sample that does not compare needs
    llvm::Value *LOD, *Level = nullptr;
  };
  using SampleLOD = std::variant<QuadLOD, GradientLOD, ExplicitLOD>;

  // a sample's value, compared with `Reference` (CompareReference) if there is one, and its status, which is only right
  // when `Feedback` asks for it
  std::pair<llvm::Value *, llvm::Value *>
  Sample(const SampleAccess &S, const SampleLOD &LOD, llvm::Value *Reference, bool Feedback);

  // D3D's lod: the LOD a sample would use and the LOD before any clamp, both with the sampler's bias (D3D11.3
  // 22.5.6, 7.18.11). the clamp is the sampler's MinLOD and MaxLOD, the view's min-LOD clamp and its mips. `Level`,
  // unbiased, replaces Metal's where it has no derivatives
  std::pair<llvm::Value *, llvm::Value *>
  CalculateLOD(const SampleAccess &S, llvm::Value *Level = nullptr, bool Conservative = false);

  // a sample whose LOD comes from its quad's derivatives, with `Bias` and `MinLOD`, of `Reference` when it compares.
  // Metal biases the footprint's minor axis before an anisotropic filter clamps the footprint's ratio, which can undo
  // the bias; D3D biases the LOD of the clamped footprint ("biasedLOD = output.LOD + MipLODBias", D3D11.3 7.18.11).
  // so a pixel shader's sample of a 2D texture through a sampler that may be anisotropic scales its gradients
  // instead, which keeps the ratio, and one through a sampler that is not keeps Metal's LOD and bias. a static
  // sampler's anisotropy and bias are known when the pipeline is made (SamplerDescriptor): KnownSamplers holds them by
  // the sampler's metadata, and SamplerBiases the metadata each bias DecodeSamplerBias made was read from, which a
  // sample may add its own to. a descriptor's sampler is known only from its metadata, and its quad branches on it
  struct KnownSampler {
    bool Anisotropic, Biased;
  };
  std::map<llvm::Value *, KnownSampler> KnownSamplers;
  std::map<llvm::Value *, llvm::Value *> SamplerBiases;
  // a static sampler's reduction, known when the pipeline is made, by its metadata: whether it is a minimum or
  // maximum filter (MinMaxFilter)
  std::map<llvm::Value *, bool> KnownReductions;
  void
  NoteSampler(const SamplerDescriptor &Descriptor) {
    if (Descriptor.Anisotropic && Descriptor.Biased)
      KnownSamplers[Descriptor.Metadata] = {*Descriptor.Anisotropic, *Descriptor.Biased};
    if (Descriptor.Reduces)
      KnownReductions[Descriptor.Metadata] = *Descriptor.Reduces;
  }

  std::pair<llvm::Value *, llvm::Value *>
  SampleImplicit(const SampleAccess &S, llvm::Value *Sampler, llvm::Value *Reference, const QuadLOD &LOD);

  // `Filtered`, the value and status of a sample, with D3D's minimum and maximum filters: "fetches the same set of
  // texels that a normal texture filter would fetch, but ... returns the min() or max() of the texels fetched, on a
  // per-component basis", and a texel the filter weights 0 "still do[es] not contribute" (D3D11.3 5.9.4.5.6). Metal's
  // samplers average where the metadata asks for a reduction (SM50_SAMPLER_REDUCTION), so those samples read the
  // texels themselves. a static sampler that does not reduce costs nothing; any other sampler costs a branch
  std::pair<llvm::Value *, llvm::Value *>
  MinMaxFilter(const SampleAccess &S, const SampleLOD &How, std::pair<llvm::Value *, llvm::Value *> Filtered);

  // a sample's texels and status, where Metal's own are wrong: a reserved texture a shader can write reports no
  // texel mapped, and filters as if magnified, when the level is past its last mip (D3D11.3 7.18.10: the level is
  // "clamped to available miplevels"). `Read` reads the value again
  std::pair<llvm::Value *, llvm::Value *> SamplingResidency(
      const SampleAccess &S, const SampleLOD &How, std::pair<llvm::Value *, llvm::Value *> Sample,
      llvm::function_ref<llvm::Value *()> Read
  );

  // D3D's gather, with `Reference` its comparison (D3D11.3 22.4.2-22.4.5). an offset is the low 6 bits of each
  // component, signed; Metal's native offset reaches [-8, 7], so other offsets move the coordinate by whole texels of
  // the view's first mip. gather reads only that mip: a view min-LOD clamp that removes it gives the out-of-bounds 0,
  // compared against the reference with the sampler's comparison function (5.8.6.1)
  std::pair<llvm::Value *, llvm::Value *>
  Gather(SampleAccess S, llvm::Value *Offset, llvm::Value *Component, llvm::Value *Reference);

  // 1.0 when `Reference` passes the sampler's comparison function against `Texel`, else 0.0
  llvm::Value *SamplerCompare(llvm::Value *SamplerMetadata, llvm::Value *Reference, llvm::Value *Texel);
  llvm::Value *CompareReference(llvm::Value *SamplerMetadata, llvm::Value *Reference);
  llvm::Value *ComparePointAtZero(
      const SampleAccess &S, llvm::Value *Reference, llvm::Value *Value, llvm::function_ref<llvm::Value *()> Read
  );

  // the custom border color (SM50_SAMPLER_BORDER at `Border`) as a texture of `Type` reads it, four channels: a float
  // color clamped to the format's range at `Range` (D3D11.3 7.18.9.1), converted for an integer texture; an integer
  // color's bits (D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR), which an integer texture takes as they are, unclamped
  // (HLSL_SM_6_7_Advanced_Texture_Ops, Integer Sampling), and a float one as unsigned values, clamped
  llvm::Value *BorderTexel(llvm::Value *Border, llvm::Value *Range, llvm::air::Texture::SampleType Type);

  // `Value`, what `Sampler` read (a sample, a gather of `Component`, or a comparison of either with `Reference`), with
  // the sampler's custom border color (SM50_SAMPLER_BORDER). `Read(Sampler)` repeats the read without its comparison
  llvm::Value *CustomBorder(
      const SampleAccess &S, llvm::Value *Value, llvm::function_ref<llvm::Value *(llvm::Value *)> Read,
      llvm::Value *Reference = nullptr, llvm::Value *Component = nullptr
  );

  // LOD is log2 of the gradient length, so a sampler bias b scales the gradients by 2^b (D3D11.3 7.18.11)
  llvm::Value *
  BiasGradient(llvm::Value *Gradient, llvm::Value *Bias) {
    auto Scale = air.CreateFPUnOp(llvm::air::AIRBuilder::exp2, Bias);
    auto Ty = llvm::dyn_cast<llvm::FixedVectorType>(Gradient->getType());
    return ir.CreateFMul(Gradient, Ty ? ir.CreateVectorSplat(Ty->getNumElements(), Scale) : Scale);
  }

  llvm::Value *
  LoadConstantBuffer(const ConstantBufferDescriptor &Buffer, llvm::Value *Row, int Component = -1, mask_t Dwords = kMaskAll);
  // a row of zeros in the shader's constant memory, which constant buffer reads past the bound size read instead
  llvm::GlobalVariable *ZeroRow();

  // a D3D texel address (texel coordinates, then the array slice) as Metal's position and array index. texel
  // buffers are addressed inside their view. a position past the view, or at a `Level` below the view's min-LOD
  // clamp (D3D11.3 5.8.5), becomes all ones: Metal reads zero there and drops the write. a multisample UAV's address
  // is its `Sample`'s layer, sample 0 where it is null. `RawView`: the caller reads or writes the texel with
  // ReadTexel or WriteTexel, which take a raw or structured view's descriptor in a typed slot (ReadRawTexel); every
  // position of such a descriptor is past the view otherwise, as its texture handle is none
  std::pair<llvm::Value *, llvm::Value *> TexelAddress(
      const TextureResourceHandle &Tex, llvm::Value *Coord, const int32_t Offset[3], llvm::Value *Level,
      llvm::Value *Sample = nullptr, bool RawView = false
  );

  // D3D converts float to half toward zero, with overflow to the largest finite half (D3D11.3 3.2.2)
  llvm::Value *ConvertToHalfTowardZero(llvm::Value *Value);

  llvm::Value *FirstBit(IntegerUnaryOp Op, llvm::Value *Value);
  // frc and DXIL's Frc: the value less its floor (D3D11.3 22.10.7), NaN for an infinity or a NaN
  llvm::Value *Fraction(llvm::Value *Value);
  llvm::Value *SinCos(llvm::air::AIRBuilder::FPUnOp Op, llvm::Value *Value);
  llvm::Value *MultiplyAdd(llvm::Value *A, llvm::Value *B, llvm::Value *C, bool Precise);
  llvm::Value *WritableResidency(
      const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *ArrayIndex, llvm::Value *Level,
      llvm::Value *Residency
  );
  // `Used`: the components the caller takes of the texel. `Feedback`: whether it takes the residency
  std::pair<llvm::Value *, llvm::Value *> ReadTexel(
      const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *ArrayIndex, llvm::Value *SampleIndex,
      llvm::Value *Level, bool Feedback, mask_t Used = kMaskAll
  );
  void WriteTexel(
      const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *ArrayIndex, llvm::Value *Value
  );
  void WriteTextureTexel(
      const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *ArrayIndex, llvm::Value *Value
  );
  llvm::Value *SparseTexel(const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *Stored);
  // a raw or structured view's descriptor in a typed slot (DecodeTextureBufferRaw), read and written as texels of its
  // memory (SM50_TEXEL_BUFFER_RAW_COMPONENTS): the texel, and with `Feedback` its residency as BufferResidency gives it
  std::pair<llvm::Value *, llvm::Value *>
  ReadRawTexel(const TextureResourceHandle &Tex, llvm::Value *Address, bool Feedback);
  void WriteRawTexel(const TextureResourceHandle &Tex, llvm::Value *Address, llvm::Value *Value);
  llvm::Value *ExtractBits(llvm::Value *Width, llvm::Value *Offset, llvm::Value *Src, bool Signed);
  llvm::Value *InsertBits(llvm::Value *Width, llvm::Value *Offset, llvm::Value *Src, llvm::Value *Dst);
  llvm::Value *MaskedSumOfAbsDiff(llvm::Value *Ref, llvm::Value *Src, llvm::Value *Accum);
  // an eval_snapped offset in 1/16 pixel steps, [-8, 7]
  llvm::Value *InterpolateAtOffset(const InterpolantHandle &Itp, llvm::Value *Offset);
  // the register, each of its interpolants evaluated by `At`
  llvm::Value *
  Interpolate(const InterpolantHandle &Itp, auto &&At) {
    llvm::Value *Value = llvm::ConstantAggregateZero::get(air.getFloatTy(4));
    for (unsigned i = 0; i < 4; i++)
      if (Itp.Component[i])
        Value = ir.CreateInsertElement(Value, At(Itp.Component[i]), i);
    return Value;
  }

  // width, height, depth or array length, and mip count, as the D3D resinfo instruction returns them
  llvm::Value *TextureDimensions(const TextureResourceHandle &Tex, llvm::Value *Level);
  // how many sizes the texture has: a cube reports the size of a face
  static unsigned
  SizeDimension(llvm::air::Texture::ResourceKind Logical) {
    auto &Info = llvm::air::AIRBuilder::getTextureInfo(Logical);
    return Info.is_cube ? 2 : Info.coord_dimension;
  }

  BufferHandle
  MakeBufferHandle(const BufferDescriptor &Descriptor) {
    return {
        Descriptor.Pointer, Descriptor.Metadata, Descriptor.StructureStride, Descriptor.GlobalCoherent,
        Descriptor.Bounded
    };
  }
  BufferResourceHandle
  MakeBufferHandle(const BufferDescriptor &Descriptor, Swizzle Swizzle) {
    return {MakeBufferHandle(Descriptor), Swizzle};
  }

  TextureResourceHandle
  MakeTextureHandle(const TextureDescirptor &Descriptor, Swizzle Swizzle) {
    llvm::air::Texture Texture;
    Texture.kind = Descriptor.ResourceKind;
    Texture.memory_access = Descriptor.MemoryAccess;
    Texture.StoresOnly = Descriptor.StoresOnly;
    Texture.sample_type = Descriptor.SampleType;
    if (llvm::air::AIRBuilder::getTextureInfo(Texture.kind).is_ms) {
      Texture.SingleSample = ir.CreateICmpNE(
          ir.CreateAnd(Descriptor.Metadata, SM50_TEXTURE_MULTISAMPLE_METADATA_SINGLE), ir.getInt64(0)
      );
      // planes hold the resource's samples, unpaired
      Texture.Planes = DecodeTexturePlanes(Descriptor.Metadata);
      Texture.Paired = ir.CreateAnd(
          ir.CreateICmpNE(ir.CreateAnd(Descriptor.Metadata, SM50_TEXTURE_MULTISAMPLE_METADATA_PAIRED), ir.getInt64(0)),
          ir.CreateIsNull(Texture.Planes)
      );
    }
    Texture.Unbound = ir.CreateICmpNE(ir.CreateAnd(Descriptor.Metadata, SM50_TEXTURE_METADATA_UNBOUND), ir.getInt64(0));
    return {Texture, Descriptor.ResourceKindLogical, Descriptor.ResourceHandle, Descriptor.Metadata,
            Swizzle, Descriptor.GlobalCoherent,      Descriptor.Range,          Descriptor.IsUAV};
  }

  // a multisample texture's sample offset, of D3D's count and index: the pattern of no samples places every one at
  // the center, and paired samples are the texture's half as many
  llvm::Value *
  TextureSamplePos(const TextureResourceHandle &Tex, llvm::Value *Samples, llvm::Value *Index) {
    auto Centered =
        ir.CreateICmpNE(ir.CreateAnd(Tex.Metadata, SM50_TEXTURE_MULTISAMPLE_METADATA_CENTERED), ir.getInt64(0));
    // a view of planes keeps the flag: its samples lie where the texture's do
    if (llvm::air::AIRBuilder::getTextureInfo(Tex.Logical).is_ms) {
      auto Paired =
          ir.CreateICmpNE(ir.CreateAnd(Tex.Metadata, SM50_TEXTURE_MULTISAMPLE_METADATA_PAIRED), ir.getInt64(0));
      Samples = ir.CreateSelect(Paired, ir.CreateLShr(Samples, 1), Samples);
      Index = ir.CreateSelect(Paired, ir.CreateLShr(Index, 1), Index);
    }
    return air.CreateSamplePos(ir.CreateSelect(Centered, ir.getInt32(0), Samples), Index);
  }

  // a 3D UAV's W range, which a Metal view cannot select: its metadata holds the first W slice where a texture holds
  // its array length, and the W size in the low half (0: the whole texture). null for other textures
  llvm::Value *
  UAVWSize(const TextureResourceHandle &Tex) {
    if (Tex.Logical != llvm::air::Texture::texture3d || !Tex.IsUAV)
      return nullptr;
    return ir.CreateTrunc(Tex.Metadata, air.getIntTy());
  }

  // a multisample view's plane count (SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT), 0 where it is no view of planes
  llvm::Value *
  DecodeTexturePlanes(llvm::Value *Metadata) {
    return ir.CreateTrunc(
        ir.CreateAnd(
            ir.CreateLShr(Metadata, uint64_t(SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT)),
            uint64_t(SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT_MASK)
        ),
        air.getIntTy()
    );
  }

  // a multisample UAV, a view of planes whose texture is their 2D array
  static bool
  PlanesUAV(const TextureResourceHandle &Tex) {
    return Tex.IsUAV && llvm::air::AIRBuilder::getTextureInfo(Tex.Logical).is_ms;
  }

  // D3D's sample count of a multisample texture
  llvm::Value *
  TextureSamples(const TextureResourceHandle &Tex) {
    return PlanesUAV(Tex) ? DecodeTexturePlanes(Tex.Metadata)
                          : air.CreateTextureQuery(Tex.Texture, Tex.Handle, llvm::air::Texture::num_samples, ir.getInt32(0));
  }

  llvm::Value *
  DecodeTextureArrayLength(llvm::Value *Metadata) {
    return ir.CreateTrunc(ir.CreateLShr(Metadata, 32uLL), air.getIntTy());
  }

  llvm::Value *
  DecodeRawBufferByteLength(llvm::Value *Metadata) {
    return ir.CreateTrunc(Metadata, air.getIntTy());
  }

  llvm::Value *
  DecodeTextureBufferElement(llvm::Value *Metadata) {
    return ir.CreateAnd(
        ir.CreateTrunc(ir.CreateLShr(Metadata, 32uLL), air.getIntTy()),
        ~(SM50_TEXEL_BUFFER_METADATA_RGB32 | uint32_t(SM50_TEXTURE_METADATA_UNBOUND >> 32))
    );
  }

  llvm::Value *
  DecodeTextureBufferRGB32(llvm::Value *Metadata) {
    return ir.CreateICmpNE(ir.CreateAnd(Metadata, uint64_t(SM50_TEXEL_BUFFER_METADATA_RGB32) << 32), ir.getInt64(0));
  }

  llvm::Value *
  DecodeTextureBufferSparse(llvm::Value *Metadata) {
    return ir.CreateICmpNE(ir.CreateAnd(Metadata, uint64_t(SM50_TEXEL_BUFFER_METADATA_SPARSE)), ir.getInt64(0));
  }

  // the last qword of a texel buffer's descriptor in a descriptor table (Tex.Range)
  llvm::Value *
  LoadTextureBufferLast(const TextureResourceHandle &Tex) {
    return ir.CreateLoad(ir.getInt64Ty(), ir.CreateConstGEP1_32(ir.getInt64Ty(), Tex.Range, 1));
  }

  // whether a texel buffer's descriptor in a descriptor table is a raw or structured view's (SM50_TEXEL_BUFFER_RAW)
  llvm::Value *
  DecodeTextureBufferRaw(const TextureResourceHandle &Tex) {
    return ir.CreateICmpEQ(ir.CreateLShr(LoadTextureBufferLast(Tex), 32uLL), ir.getInt64(SM50_TEXEL_BUFFER_RAW >> 32));
  }

  // how many 32-bit components a texel of a raw or structured view's descriptor holds, 1 to 4
  llvm::Value *
  DecodeTextureBufferRawComponents(const TextureResourceHandle &Tex) {
    auto Low = ir.CreateTrunc(LoadTextureBufferLast(Tex), air.getIntTy());
    return ir.CreateAdd(ir.CreateAnd(Low, SM50_TEXEL_BUFFER_RAW_COMPONENTS), air.getInt(1));
  }

  llvm::Value *ClampArrayIndex(llvm::Value *ShaderValue, llvm::Value *Metadata);

  // an operand in the form a sampler of this texture kind takes it: its X in a vec2 for a 1D kind, its XY
  // or XYZ components otherwise; null for a kind that takes no sample address here
  llvm::Value *LoadSampleForm(const TextureResourceHandle &Tex, const SrcOperand &operand);
  // a sample address's array index component, clamped; null for a kind with no array index
  llvm::Value *LoadSampleArrayIndex(const TextureResourceHandle &Tex, const SrcOperand &address);
  // an instruction's sample or gather; none through a null descriptor, of a texture that is not sampled, or comparing
  // where Metal compares depth textures only
  std::optional<SampleAccess> LoadSampleAccess(
      const SrcOperandResource &Resource, const SrcOperandSampler &SamplerOp, const SrcOperand &Address, bool Compares
  );


  // `Domain`: quad, triangle or isoline. `Capacity`: the workloads `DataPtr` has room for. `TessFactors`: the inside's,
  // then the edges'; an isoline's density, then its detail
  void HullGenerateWorkload(
      const char *Domain, llvm::Value *PatchIndex, llvm::Value *CountPtr, llvm::Value *DataPtr, uint32_t Capacity,
      TessellatorPartitioning Partitioning, llvm::ArrayRef<llvm::Value *> TessFactors
  );
  // writes a patch's record and returns the mesh threadgroups that make it, each a part (air_tessellation.metal's
  // tess_record). `Templates`: the device's tessellation templates (SM50_BINDING_INDEX_TESSELLATION_TEMPLATES)
  llvm::Value *HullWritePatch(
      const char *Domain, llvm::Value *RecordPtr, TessellatorOutputPrimitive Primitive, TessellatorPartitioning Partitioning,
      llvm::ArrayRef<llvm::Value *> TessFactors, llvm::Value *Templates
  );

  // part `Index` of the patch whose record is at `RecordPtr`, kept in `PartPtr`, kPartWords words of the thread's:
  // returns its vertices. `Domain`: a patch's sides, or 2 for an isoline's
  static constexpr uint32_t kPartWords = 23;
  llvm::Value *DomainTakePart(
      llvm::Value *RecordPtr, uint32_t Domain, llvm::Value *Index, TessellatorOutputPrimitive Primitive,
      llvm::Value *Templates, llvm::Value *PartPtr
  );
  // the domain location of the part's vertex `VertexIndex`
  llvm::Value *
  DomainGetPartPoint(llvm::Value *PartPtr, uint32_t Domain, llvm::Value *VertexIndex, llvm::Value *Templates);
  // what a mesh threadgroup keeps of each vertex for its primitives (air_tessellation.metal's tess_kept), in threadgroup
  // memory, each null where the domain shader has no such output
  struct DomainKept {
    llvm::Value *Behind, *Layers, *Viewports;
  };
  // the part's primitives, which all its threads make together, `Lane` being each one's
  void DomainGeneratePart(
      llvm::Value *PartPtr, uint32_t Domain, TessellatorOutputPrimitive Primitive, const DomainKept &Kept,
      llvm::Value *Lane, llvm::Value *Templates, llvm::Value *PatchId
  );

  llvm::Value *DomainGetPatchIndex(llvm::Value *WorkloadIndex, llvm::Value *DataPtr);
  std::pair<llvm::Value *, llvm::Value *> DomainGetPrimitiveLocation(
      llvm::Value *WorkloadIndex, llvm::Value *PrimitiveIndex, llvm::Value *Corner, TessellatorOutputPrimitive Primitive,
      llvm::Value *DataPtr
  );

  std::tuple<llvm::Value *, llvm::Value *, llvm::Value *>
  DomainGetLocation(llvm::Value *WorkloadIndex, llvm::Value *ThreadIndex, llvm::Value *DataPtr);

  // the same for a threadgroup that makes `Count` of the workload's primitives, from `First`, each of vertices of
  // its own
  std::tuple<llvm::Value *, llvm::Value *, llvm::Value *> DomainGetPieceLocation(
      llvm::Value *WorkloadIndex, llvm::Value *First, llvm::Value *ThreadIndex, uint32_t Count,
      TessellatorOutputPrimitive Primitive, llvm::Value *DataPtr
  );
  void DomainGeneratePiece(
      llvm::Value *WorkloadIndex, llvm::Value *First, uint32_t Count, llvm::Value *DataPtr,
      TessellatorOutputPrimitive Primitive, const DomainKept &Kept
  );

  void DomainGeneratePrimitives(
      llvm::Value *WorkloadIndex, llvm::Value *DataPtr, TessellatorOutputPrimitive Primitive, const DomainKept &Kept
  );

  // `Inside`: the unit is known to be in bounds, and is reached and loaded as it is
  llvm::Value * CreateGEPInt32WithBoundCheck(const BufferHandle &Buffer, llvm::Value* Index, bool Inside = false);

  static bool
  IsThreadgroup(const BufferHandle &Buffer) {
    return Buffer.Pointer->getType()->getPointerAddressSpace() == uint32_t(air::AddressSpace::threadgroup);
  }
  // whether StoreWords stores the masked words as one vector
  static bool StoresVector(const AtomicBufferResourceHandle &Buffer);
  // the words of the buffer's mask from `Index` on. `Whole` says they are all inside; where it does not hold, each is
  // checked if they can be `Partly` inside. without it each is
  void StoreWords(
      const AtomicBufferResourceHandle &Buffer, llvm::Value *Index, llvm::Value *Value, llvm::Value *Whole, bool Partly
  );

  llvm::Value *BufferResidency(llvm::Value *Pointer);
  // Then() where Condition holds and Else() where it does not
  llvm::Value *LoadBufferValue(BufferResourceHandle &Buffer, llvm::Type *Type, llvm::Value *Ptr, bool Inside = false);
  llvm::Value *LoadBufferUnits(
      BufferResourceHandle &Buffer, llvm::Value *Base, llvm::Value *Last, uint32_t UnitBytes,
      llvm::function_ref<llvm::Value *(llvm::Value *, bool)> Read
  );
  llvm::Value *
  LoadRawUnits(BufferResourceHandle &Buffer, llvm::IntegerType *Unit, llvm::Value *First, unsigned Count);
  // Within, when given, bounds the whole load in place of each word's own bound (InstLoadStructured), and Index is at
  // the view's start where it fails
  void LoadBufferWords(
      BufferResourceHandle &Buf, llvm::Value *Index, const DstOperand &Dst, const std::optional<DstOperand> &Feedback,
      llvm::Value *Within = nullptr
  );


  [[nodiscard]]
  std::unique_ptr<llvm::IRBuilder<>::FastMathFlagGuard> UseFastMath(bool OptOut);

  // whether the shader's group syncs also make globallycoherent memory visible to the whole GPU
  bool CoherentGroupSync() const;

private:
  llvm::air::AIRBuilder &air;
  llvm::IRBuilderBase &ir;

  /* Legacy */
  context &ctx;
  io_binding_map &res;
};

} // namespace mullion::dxbc