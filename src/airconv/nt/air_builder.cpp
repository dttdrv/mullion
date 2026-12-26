#include "air_builder.hpp"
#include "llvm/IR/TypedPointerType.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include <cmath>
#include <format>

namespace llvm::air {

TextureOperationInfo TextureInfo[] = {
    // texture_buffer,
    {"texture_buffer_1d", false, 1, false, false, false, false},
    // texture1d,
    {"texture_1d", false, 1, false, false, false, true /* but only 0 is valid */},
    // texture1d_array,
    {"texture_1d_array", true, 1, false, false, false, true /* but only 0 is valid */},
    // texture2d,
    {"texture_2d", false, 2, false, false, false, true},
    // texture2d_array,
    {"texture_2d_array", true, 2, false, false, false, true},
    // texture3d,
    {"texture_3d", false, 3, false, false, false, true},
    // texturecube,
    {"texture_cube", false, 3, true, false, false, true},
    // texturecube_array,
    {"texture_cube_array", true, 3, true, false, false, true},
    // texture2d_ms,
    {"texture_2d_ms", false, 2, false, false, true, false},
    // texture2d_ms_array,
    {"texture_2d_ms_array", true, 2, false, false, true, false},
    // depth2d,
    {"depth_2d", false, 2, false, true, false, true},
    // depth2d_array,
    {"depth_2d_array", true, 2, false, true, false, true},
    // depthcube,
    {"depth_cube", false, 3, true, true, false, true},
    // depthcube_array,
    {"depth_cube_array", true, 3, true, true, false, true},
    // depth_2d_ms,
    {"depth_2d_ms", false, 2, false, true, true, false},
    // depth_2d_ms_array,
    {"depth_2d_ms_array", true, 2, false, true, true, false},
};

std::string
AIRBuilder::getTypeOverloadSuffix(Type *Ty, Signedness Sign, uint32_t PointerAddrSpace) {
  std::string Ret = ".";
  assert(!isa<PointerType>(Ty) && "pass pointee type and PointerAddrSpace explicitly");
  Type *TyScaler = Ty->getScalarType();
  uint32_t VectorSize = 0;
  if (isa<FixedVectorType>(Ty)) {
    VectorSize = cast<FixedVectorType>(Ty)->getNumElements();
  };
  if (TyScaler->isFloatTy()) {
    if (Sign != Signedness::DontCare)
      Ret += "f.";
    if (PointerAddrSpace != ~0u)
      Ret += std::format("p{}", PointerAddrSpace);
    if (VectorSize)
      Ret += std::format("v{}", VectorSize);
    Ret += "f32";
  } else if (TyScaler->isHalfTy()) {
    if (Sign != Signedness::DontCare)
      Ret += "f.";
    if (PointerAddrSpace != ~0u)
      Ret += std::format("p{}", PointerAddrSpace);
    if (VectorSize)
      Ret += std::format("v{}", VectorSize);
    Ret += "f16";
  } else if (TyScaler->isIntegerTy()) {
    if (Sign == Signedness::Signed)
      Ret += "s.";
    else if (Sign == Signedness::Unsigned)
      Ret += "u.";
    if (PointerAddrSpace != ~0u)
      Ret += std::format("p{}", PointerAddrSpace);
    if (VectorSize)
      Ret += std::format("v{}", VectorSize);
    Ret += std::format("i{}", cast<IntegerType>(TyScaler)->getBitWidth());
  } else {
    Ret += "unknown_type_overload";
  }
  return Ret;
}

// an unbound slot reads 0 and its queries answer 0 (D3D11.3 22.4.22: "If there is no resource bound to the specified
// slot, 0 is returned"). Metal leaves a null texture's functions undefined, so the runtime binds a texture of the
// slot's type in its place and a select drops what it answers: a branch round each call costs a sampling shader more
Value *
AIRBuilder::CreateTextureCall(
    const Texture &Texture, StringRef Name, Type *Result, ArrayRef<Value *> Ops, AttributeList Attrs
) {
  auto Handle = getTextureHandleType(Texture);
  Value *Call = Ops.size() > 1 && Ops[1]->getType()->isPointerTy()
                    ? AirCall(Name, Result, Ops, Attrs, {Handle, getSamplerHandleType()})
                    : AirCall(Name, Result, Ops, Attrs, {Handle});
  if (!Texture.Unbound || Call->getType()->isVoidTy())
    return Call;
  auto Drop = [&](Value *Answer) {
    return builder.CreateSelect(Texture.Unbound, Constant::getNullValue(Answer->getType()), Answer);
  };
  auto Struct = dyn_cast<StructType>(Call->getType());
  if (!Struct)
    return Drop(Call);
  Value *Answer = PoisonValue::get(Struct);
  for (unsigned i = 0; i < Struct->getNumElements(); i++)
    Answer = builder.CreateInsertValue(Answer, Drop(builder.CreateExtractValue(Call, i)), i);
  return Answer;
}

// from the module's air.version, which setup_metal_version gives it before any code is made in it. Apple's verifier
// refuses a module of 2.8 whose reads and texture atomics have the earlier arguments, and Metal's shader validation
// crashes compiling one such read in a function that takes the texture
bool
AIRBuilder::IsAIR28() {
  auto Version = getModule()->getNamedMetadata("air.version");
  if (!Version || !Version->getNumOperands())
    return false;
  auto Part = [&](unsigned i) {
    return mdconst::extract<ConstantInt>(Version->getOperand(0)->getOperand(i))->getZExtValue();
  };
  return std::pair(Part(0), Part(1)) >= std::pair<uint64_t, uint64_t>(2, 8);
}

// AIR 2.8 takes an offset (Metal 4's texel offset) where a sample takes one: 2D and 3D kinds, not cubes or
// multisampled kinds
void
AIRBuilder::PushTexelOffset(const Texture &Texture, SmallVectorImpl<Value *> &Ops) {
  auto &Info = TextureInfo[Texture.kind];
  if (Info.coord_dimension < 2 || Info.is_cube || Info.is_ms || !IsAIR28())
    return;
  Ops.push_back(Constant::getNullValue(getTextureRWPositionType(Texture)));
}

Value *
AIRBuilder::CreateAtomicRMW(
    const Texture &Texture, Value *Handle, AtomicRMWInst::BinOp Op, Value *Pos, Value *ValVec4, Value *ArrayIndex
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  if (Texture.sample_type != Texture::sample_int && Texture.sample_type != Texture::sample_uint) {
    debug << "invalid operation: atomic operation on non integer texture.\n";
    return nullptr; // TODO:
  }

  if (TexInfo.is_depth) {
    debug << "invalid operation: atomic operation on depth texture.\n";
    return nullptr; // TODO:
  }

  if (DiscardWrites) {
    Op = AtomicRMWInst::Or;
    ValVec4 = Constant::getNullValue(ValVec4->getType());
  }

  auto Attrs = AirAttributes({{1, Attribute::Captures}});

  SmallVector<Value *> Ops{Handle, Pos};

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }
  PushTexelOffset(Texture, Ops);

  Ops.push_back(ValVec4);
  Ops.push_back(getInt(0)); // memory order relaxed
  Ops.push_back(getInt(Texture.memory_access));

  std::string FnName = "air.atomic_";

  if (Op == llvm::AtomicRMWInst::Xchg) {
    FnName += "exchange_explicit_";
    FnName += TexInfo.air_symbol_suffix;
    FnName += getTypeOverloadSuffix(getTexelType(Texture), Signedness::Unsigned);
  } else {
    Signedness Sign = Signedness::Unsigned;
    FnName += "fetch_";
    switch (Op) {
    case llvm::AtomicRMWInst::Add:
      FnName += "add";
      break;
    case llvm::AtomicRMWInst::Sub:
      FnName += "sub";
      break;
    case llvm::AtomicRMWInst::And:
      FnName += "and";
      break;
    case llvm::AtomicRMWInst::Or:
      FnName += "or";
      break;
    case llvm::AtomicRMWInst::Xor:
      FnName += "xor";
      break;
    case llvm::AtomicRMWInst::Max:
      Sign = Signedness::Signed;
      FnName += "max";
      break;
    case llvm::AtomicRMWInst::Min:
      Sign = Signedness::Signed;
      FnName += "min";
      break;
    case llvm::AtomicRMWInst::UMax:
      FnName += "max";
      break;
    case llvm::AtomicRMWInst::UMin:
      FnName += "min";
      break;
    default:
      FnName += "<invalid atomic op>";
      break;
    }
    FnName += "_explicit_";
    FnName += TexInfo.air_symbol_suffix;
    FnName += getTypeOverloadSuffix(getTexelType(Texture), Sign);
  }

  return CreateTextureCall(Texture, FnName, getTexelType(Texture), Ops, Attrs);
}

std::pair<Value *, Value *>
AIRBuilder::CreateAtomicCmpXchg(
    const Texture &Texture, Value *Handle, Value *Pos, Value *CmpVec4, Value *NewVec4, Value *ArrayIndex
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  if (Texture.sample_type != Texture::sample_int && Texture.sample_type != Texture::sample_uint) {
    debug << "invalid operation: atomic operation on non integer texture.\n";
    return {nullptr, nullptr}; // TODO:
  }

  if (TexInfo.is_depth) {
    debug << "invalid operation: atomic operation on depth texture.\n";
    return {nullptr, nullptr}; // TODO:
  }

  if (DiscardWrites)
    return {CreateAtomicRMW(Texture, Handle, AtomicRMWInst::Or, Pos, CmpVec4, ArrayIndex), ConstantInt::getFalse(getContext())};

  auto Attrs = AirAttributes({{1, Attribute::Captures}});

  SmallVector<Value *> Ops;

  Type *TyTexel = getTexelType(Texture);

  Ops.push_back(Handle);
  Ops.push_back(Pos);

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }
  PushTexelOffset(Texture, Ops);

  AllocaInst *Alloca = builder.CreateAlloca(TyTexel, 0u);
  Value *Ptr = builder.CreateConstGEP1_64(TyTexel, Alloca, 0u);
  builder.CreateStore(CmpVec4, Ptr);

  Ops.push_back(Alloca);
  Ops.push_back(NewVec4);
  Ops.push_back(getInt(0)); // success: memory order relaxed
  Ops.push_back(getInt(0)); // failure: memory order relaxed
  Ops.push_back(getInt(Texture.memory_access));

  std::string FnName = "air.atomic_compare_exchange_weak_explicit_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelType(Texture), Signedness::Unsigned);

  auto Ret = CreateTextureCall(Texture, FnName, getBoolTy(), Ops, Attrs);

  auto Old = builder.CreateLoad(TyTexel, Ptr);
  return {Texture.Unbound ? builder.CreateSelect(Texture.Unbound, Constant::getNullValue(TyTexel), Old) : Old, Ret};
}

Type *
AIRBuilder::getTextureHandleType(Texture::ResourceKind Kind) {
  assert(Kind <= Texture::last_resource_kind);
  return mullion::air::typed::Pointer(
      getOrCreateStructType(std::format("struct._{}_t", TextureInfo[Kind].air_symbol_suffix)), 1
  );
};

Type *
AIRBuilder::getTexelType(const Texture &Texture) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &info = TextureInfo[Texture.kind];
  if (info.is_depth)
    return getFloatTy(); // depth texture must return a single float
  if (Texture.sample_type == Texture::sample_float)
    return getFloatTy(4);
  if (Texture.sample_type == Texture::sample_int)
    return getIntTy(4);
  if (Texture.sample_type == Texture::sample_uint)
    return getIntTy(4);
  llvm_unreachable("unhandled sample type");
}

Type *
AIRBuilder::getTexelGatherType(const Texture &Texture) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &info = TextureInfo[Texture.kind];
  if (info.is_depth)
    return getFloatTy(4); // depth texture gather must return float4
  return getTexelType(Texture);
}

Type *
AIRBuilder::getTextureSampleCoordType(const Texture &Texture) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &info = TextureInfo[Texture.kind];
  return getFloatTy(info.coord_dimension);
}

const TextureOperationInfo &
AIRBuilder::getTextureInfo(Texture::ResourceKind Kind) {
  assert(Kind <= Texture::last_resource_kind);
  return TextureInfo[Kind];
}

Type *
AIRBuilder::getTextureRWPositionType(const Texture &Texture) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &info = TextureInfo[Texture.kind];
  if (info.is_cube) {
    return getIntTy(2);
  }
  return getIntTy(info.coord_dimension);
}

std::pair<Value *, Value *>
AIRBuilder::CreateSampleCommon(
    const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Offset,
    bool ArgsControlBit, Value *Args1, Value *Args2
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}, {2, Attribute::Captures}, {2, Attribute::ReadOnly}, {~0U, Attribute::Convergent}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle, Sampler};

  if (TexInfo.is_depth) {
    Ops.push_back(getInt(1));
  }

  Ops.push_back(SampleCoord(Coord));

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  switch (Texture.kind) {
  case Texture::texture1d:
  case Texture::texture1d_array:
    Ops.push_back(getBool(false));
    Ops.push_back(Offset);
    break;
  case Texture::texture2d:
  case Texture::texture2d_array:
  case Texture::depth2d:
  case Texture::depth2d_array:
    Ops.push_back(getBool(true));
    Ops.push_back(Offset);
    break;
  case Texture::texture3d:
    Ops.push_back(getBool(true));
    Ops.push_back(Offset);
    break;
  default:
    break;
  }

  Ops.push_back(getBool(ArgsControlBit));
  Ops.push_back(Args1);
  Ops.push_back(Args2);

  /* access: always 0 = sample */
  Ops.push_back(getInt(0));

  std::string FnName = "air.sample_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Result = CreateTextureCall(Texture, FnName, getTextureSampleResultType(Texture), Ops, Attrs);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
};

std::pair<Value *, Value *>
AIRBuilder::CreateSampleCmpCommon(
    const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
    Value *Offset, bool ArgsControlBit, Value *Args1, Value *Args2
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  if (!TexInfo.is_depth) {
    debug << "invalid operation: compare on non depth texture.\n";
    return {nullptr, nullptr}; // TODO
  }

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}, {2, Attribute::Captures}, {2, Attribute::ReadOnly}, {~0U, Attribute::Convergent}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle, Sampler, getInt(1), SampleCoord(Coord)};

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  Ops.push_back(Reference);

  switch (Texture.kind) {
  case Texture::depth2d:
  case Texture::depth2d_array:
    Ops.push_back(getBool(true));
    Ops.push_back(Offset);
    break;
  default:
    break;
  }

  Ops.push_back(getBool(ArgsControlBit));
  Ops.push_back(Args1);
  Ops.push_back(Args2);

  /* access: always 0 = sample */
  Ops.push_back(getInt(0));

  std::string FnName = "air.sample_compare_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Result = CreateTextureCall(Texture, FnName, getTextureSampleResultType(Texture), Ops, Attrs);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
};

std::pair<Value *, Value *>
AIRBuilder::CreateSampleGrad(
    const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *DerivX,
    Value *DerivY, Value *MinLOD, const int32_t Offset[3], Value *Reference
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}, {2, Attribute::Captures}, {2, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle, Sampler};

  if (TexInfo.is_depth) {
    Ops.push_back(getInt(1));
  }

  Ops.push_back(SampleCoord(Coord));

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  if (Reference) {
    Ops.push_back(Reference);
  }

  Ops.push_back(SampleCoord(DerivX));
  Ops.push_back(SampleCoord(DerivY));
  Ops.push_back(MinLOD);

  switch (Texture.kind) {
  case Texture::texture1d:
  case Texture::texture1d_array:
    Ops.push_back(getBool(false));
    Ops.push_back(GetOffset(Texture, Offset)); // seems to be ignored?
    break;
  case Texture::texture2d:
  case Texture::texture2d_array:
  case Texture::depth2d:
  case Texture::depth2d_array:
    Ops.push_back(getBool(true));
    Ops.push_back(GetOffset(Texture, Offset));
    break;
  case Texture::texture3d:
    Ops.push_back(getBool(true));
    Ops.push_back(GetOffset(Texture, Offset));
    break;
  default:
    break;
  }

  /* access: always 0 = sample */
  Ops.push_back(getInt(0));

  std::string FnName = Reference ? "air.sample_compare_" : "air.sample_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += "_grad";
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Result = CreateTextureCall(Texture, FnName, getTextureSampleResultType(Texture), Ops, Attrs);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
}

SmallVector<Value *, 2>
AIRBuilder::Branch(Value *Cond, function_ref<SmallVector<Value *, 2>()> Then, function_ref<SmallVector<Value *, 2>()> Else) {
  auto Head = builder.GetInsertBlock();
  auto Fn = Head->getParent();
  BasicBlock *Tail;
  if (builder.GetInsertPoint() == Head->end()) {
    Tail = BasicBlock::Create(getContext(), "", Fn);
  } else {
    Tail = Head->splitBasicBlock(builder.GetInsertPoint());
    Head->getTerminator()->eraseFromParent();
  }
  auto ThenBlock = BasicBlock::Create(getContext(), "", Fn, Tail);
  auto ElseBlock = BasicBlock::Create(getContext(), "", Fn, Tail);
  builder.SetInsertPoint(Head);
  builder.CreateCondBr(Cond, ThenBlock, ElseBlock);
  // each arm may branch again: its values come from the block it ends in
  auto Arm = [&](BasicBlock *Block, auto &&Make) {
    builder.SetInsertPoint(Block);
    auto Values = Make();
    auto End = builder.GetInsertBlock();
    builder.CreateBr(Tail);
    return std::pair{Values, End};
  };
  auto [A, AEnd] = Arm(ThenBlock, Then);
  auto [B, BEnd] = Arm(ElseBlock, Else);
  builder.SetInsertPoint(Tail, Tail->begin());
  SmallVector<Value *, 2> Values;
  for (unsigned i = 0; i < A.size(); i++) {
    auto Phi = builder.CreatePHI(A[i]->getType(), 2);
    Phi->addIncoming(A[i], AEnd);
    Phi->addIncoming(B[i], BEnd);
    Values.push_back(Phi);
  }
  return Values;
}

std::pair<Value *, Value *>
AIRBuilder::CreateRead(
    const Texture &Texture, Value *Handle, Value *Pos, Value *ArrayIndex, Value *SampleIndexOrCubeFace, Value *Level,
    bool DeviceCoherent
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  // D3D's sample 2i and 2i + 1 are the texture's i
  if (Texture.Paired) {
    auto Own = Texture;
    Own.Paired = nullptr;
    auto Index = builder.CreateSelect(Texture.Paired, builder.CreateLShr(SampleIndexOrCubeFace, 1), SampleIndexOrCubeFace);
    return CreateRead(Own, Handle, Pos, ArrayIndex, Index, Level, DeviceCoherent);
  }

  // one sample reads a regular texture, and planes a 2D array of a layer per slice and sample, a sample past the
  // count outside it
  if (Texture.SingleSample) {
    auto Native = Texture;
    Native.SingleSample = Native.Planes = nullptr;
    auto Flat = Native;
    Flat.kind = TexInfo.is_depth ? (TexInfo.is_array ? Texture::depth2d_array : Texture::depth2d)
                                 : (TexInfo.is_array ? Texture::texture2d_array : Texture::texture2d);
    auto Read = [&](const class Texture &Tex, Value *Pos, Value *ArrayIndex, Value *Sample) {
      auto [Texel, Residency] = CreateRead(
          Tex, Handle, Pos, ArrayIndex, Sample, Sample ? Level : getInt(0), DeviceCoherent
      );
      return SmallVector<Value *, 2>{Texel, Residency};
    };
    auto One = [&] { return Read(Flat, Pos, ArrayIndex, nullptr); };
    auto Planes = [&] {
      auto Layers = Flat;
      Layers.kind = TexInfo.is_depth ? Texture::depth2d_array : Texture::texture2d_array;
      auto Slice = ArrayIndex ? ArrayIndex : getInt(0);
      // a slice from 2^24 on is past any array, and its layer could wrap into one
      auto Outside = builder.CreateOr(
          builder.CreateICmpUGE(SampleIndexOrCubeFace, Texture.Planes), builder.CreateICmpUGE(Slice, getInt(1 << 24))
      );
      auto Layer = builder.CreateAdd(builder.CreateMul(Slice, Texture.Planes), SampleIndexOrCubeFace);
      return Read(Layers, builder.CreateSelect(Outside, Constant::getAllOnesValue(Pos->getType()), Pos), Layer, nullptr);
    };
    auto Texel = Branch(
        Texture.SingleSample,
        [&] { return Texture.Planes ? Branch(builder.CreateIsNull(Texture.Planes), One, Planes) : One(); },
        [&] { return Read(Native, Pos, ArrayIndex, SampleIndexOrCubeFace); }
    );
    return {Texel[0], Texel[1]};
  }

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle};

  // AIR 2.8's reads take the read sampler after the texture, as Apple's compiler writes them
  if (IsAIR28()) {
    auto ReadSampler = mullion::air::typed::GetOrInsertFunction(*getModule(),
        "air.get_read_sampler", FunctionType::get(getSamplerHandleType(), false),
        AirAttributes({}, MemoryEffects::inaccessibleMemOnly(ModRefInfo::Ref))
    );
    Ops.push_back(builder.CreateCall(ReadSampler));
  }

  if (TexInfo.is_depth) {
    Ops.push_back(getInt(1));
  }

  Ops.push_back(Pos);

  if (TexInfo.is_cube) {
    Ops.push_back(SampleIndexOrCubeFace);
  }

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }
  PushTexelOffset(Texture, Ops);

  if (TexInfo.is_ms) {
    Ops.push_back(SampleIndexOrCubeFace);
  }

  if (TexInfo.is_mipmaped) {
    Ops.push_back(Level);
  }

  Ops.push_back(getInt(Texture.memory_access));

  std::string FnName = "air.read_";
  FnName += TexInfo.air_symbol_suffix;
  if (DeviceCoherent)
    FnName += ".device_coherent";
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Result = CreateTextureCall(Texture, FnName, getTextureSampleResultType(Texture), Ops, Attrs);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
}

CallInst *
AIRBuilder::CreateWrite(
    const Texture &Texture, Value *Handle, Value *Pos, Value *ArrayIndex, Value *CubeFace, Value *Level, Value *ValVec4,
    bool DeviceCoherent
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  if (DiscardWrites)
    return nullptr;

  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  SmallVector<Value *> Ops{Handle, Pos};

  if (TexInfo.is_cube) {
    Ops.push_back(CubeFace);
  }

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  Ops.push_back(ValVec4);

  if (TexInfo.is_mipmaped) {
    Ops.push_back(Level);
  }

  Ops.push_back(getInt(Texture.memory_access));

  std::string FnName = "air.write_";
  FnName += TexInfo.air_symbol_suffix;
  if (DeviceCoherent)
    FnName += ".device_coherent";
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Write = AirCall(FnName, getVoidTy(), Ops, Attrs, {getTextureHandleType(Texture)});
  if (Texture.memory_access == Texture::acesss_readwrite) // a thread reads what it wrote only past a fence
    CreateTextureFence(Texture, Handle);
  return Write;
}

std::pair<Value *, Value *>
AIRBuilder::CreateGather(
    const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Offset,
    Value *Component
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}, {2, Attribute::Captures}, {2, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle, Sampler};

  if (TexInfo.is_depth) {
    Ops.push_back(getInt(1));
  }

  Ops.push_back(SampleCoord(Coord));

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  switch (Texture.kind) {
  case Texture::texture2d:
  case Texture::texture2d_array:
  case Texture::depth2d:
  case Texture::depth2d_array:
    Ops.push_back(getBool(true));
    Ops.push_back(Offset);
    break;
  default: // cube doesn't support offset, and others don't support gather
    break;
  }

  if (!TexInfo.is_depth) {
    Ops.push_back(Component);
  }

  /* access: always 0 = sample */
  Ops.push_back(getInt(0));

  std::string FnName = "air.gather_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelGatherType(Texture), getTexelSign(Texture));

  auto Result = CreateTextureCall(Texture, FnName, getTextureGatherResultType(Texture), Ops, Attrs);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
};

std::pair<Value *, Value *>
AIRBuilder::CreateGatherCompare(
    const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *Reference,
    Value *Offset
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  if (!TexInfo.is_depth) {
    debug << "invalid operation: compare on non depth texture.\n";
    return {nullptr, nullptr}; // TODO
  }

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}, {2, Attribute::Captures}, {2, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle, Sampler, getInt(1), SampleCoord(Coord)};

  if (TexInfo.is_array) {
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  Ops.push_back(Reference);

  switch (Texture.kind) {
  case Texture::depth2d:
  case Texture::depth2d_array:
    Ops.push_back(getBool(true));
    Ops.push_back(Offset);
    break;
  default: // cube doesn't support offset, and others don't support gather_c
    break;
  }

  /* access: always 0 = sample */
  Ops.push_back(getInt(0));

  std::string FnName = "air.gather_compare_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += ".f32";

  auto Result = CreateTextureCall(Texture, FnName, getTextureGatherResultType(Texture), Ops, Attrs);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
};

Value *
AIRBuilder::CreateTextureQuery(const Texture &Texture, Value *Handle, Texture::Query Query, Value *Level) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  if (Texture.Paired) {
    auto Own = Texture;
    Own.Paired = nullptr;
    auto Value = CreateTextureQuery(Own, Handle, Query, Level);
    return Query == Texture::num_samples ? builder.CreateShl(Value, builder.CreateZExt(Texture.Paired, getIntTy()))
                                         : Value;
  }

  if (Texture.SingleSample) {
    auto Native = Texture;
    Native.SingleSample = Native.Planes = nullptr;
    auto Flat = Native;
    Flat.kind = TexInfo.is_depth ? (TexInfo.is_array ? Texture::depth2d_array : Texture::depth2d)
                                 : (TexInfo.is_array ? Texture::texture2d_array : Texture::texture2d);
    auto Ask = [&](const class Texture &Tex) {
      return CreateTextureQuery(Tex, Handle, Query, getInt(0));
    };
    auto One = [&]() -> SmallVector<Value *, 2> {
      return {Query == Texture::num_samples ? builder.CreateSelect(builder.CreateIsNull(Handle), getInt(0), getInt(1))
                                            : Ask(Flat)};
    };
    auto Planes = [&]() -> SmallVector<Value *, 2> {
      if (Query == Texture::num_samples)
        return {Texture.Planes};
      auto Layers = Flat;
      Layers.kind = TexInfo.is_depth ? Texture::depth2d_array : Texture::texture2d_array;
      auto Size = Ask(Layers);
      return {Query == Texture::array_length ? builder.CreateUDiv(Size, Texture.Planes) : Size};
    };
    return Branch(
        Texture.SingleSample,
        [&] { return Texture.Planes ? Branch(builder.CreateIsNull(Texture.Planes), One, Planes) : One(); },
        [&]() -> SmallVector<Value *, 2> { return {CreateTextureQuery(Native, Handle, Query, Level)}; }
    )[0];
  }

  static const char *QUERIES[] = {
      "get_width", "get_height", "get_depth", "get_array_size", "get_num_mip_levels", "get_num_samples",
  };

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle};

  switch (Query) {
  case Texture::width:
  case Texture::height:
  case Texture::depth:
    if (TexInfo.is_mipmaped) {
      Ops.push_back(Level);
    }
    break;
  default:
    break;
  }

  std::string FnName = "air.";
  FnName += QUERIES[Query];
  FnName += "_";
  FnName += TexInfo.air_symbol_suffix;

  return CreateTextureCall(Texture, FnName, getIntTy(), Ops, Attrs);
}

std::pair<Value *, Value *>
AIRBuilder::CreateCalculateLOD(const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}, {2, Attribute::Captures}, {2, Attribute::ReadOnly}, {~0U, Attribute::Convergent}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  SmallVector<Value *> Ops{Handle, Sampler, SampleCoord(Coord)};

  /* access: always 0 = sample */
  Ops.push_back(getInt(0));

  std::string FnName = "air.calculate_clamped_lod_";
  FnName += TexInfo.air_symbol_suffix;

  std::string FnUnclampedName = "air.calculate_unclamped_lod_";
  FnUnclampedName += TexInfo.air_symbol_suffix;

  return {
      CreateTextureCall(Texture, FnName, getFloatTy(), Ops, Attrs),
      CreateTextureCall(Texture, FnUnclampedName, getFloatTy(), Ops, Attrs)
  };
}

CallInst *
AIRBuilder::CreateTextureFence(const Texture &Texture, Value *Handle) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto Attrs = AirAttributes({{1, Attribute::Captures}, {~0U, Attribute::MustProgress}});

  SmallVector<Value *> Ops{Handle};

  std::string FnName = "air.fence_";
  FnName += TexInfo.air_symbol_suffix;

  return AirCall(FnName, getVoidTy(), Ops, Attrs, {getTextureHandleType(Texture)});
}

Value *
AIRBuilder::CreateGetNumSamples() {
  auto Attrs = AirAttributes({}, MemoryEffects::none());

  SmallVector<Value *> Ops{getInt(0)};

  return AirCall("air.get_num_samples.i32", getIntTy(), Ops, Attrs);
}

// the sample's offset from the pixel center (mullion.sample_pos, linked from air_samplepos.metal). Metal's own
// get_sample_position fails to compile in pipelines that support indirect command buffers, as Mullion's all do
Value *
AIRBuilder::CreateSamplePos(Value *SampleCount, Value *Index) {
  auto Attrs = AirAttributes({}, MemoryEffects::none());
  return AirCall("mullion.sample_pos.i32", getFloatTy(2), {SampleCount, Index}, Attrs);
}

// a render target sample's offset: the pattern of no samples places every one at the center
Value *
AIRBuilder::CreateRasterizerSamplePos(Value *Index) {
  return CreateSamplePos(CenteredSamples ? getInt(0) : CreateGetNumSamples(), Index);
}

Value *
AIRBuilder::CreateForcedSamplePos(Value *Index) {
  auto Attrs = AirAttributes({}, MemoryEffects::none());
  return AirCall(
      "mullion.forced_sample_pos.i32", getFloatTy(2),
      {getInt(ForcedSamples), Index, ProgrammedSamples, ProgrammedPattern}, Attrs
  );
}

// D3D's sample 2i and 2i + 1 are Metal's i
Value *
AIRBuilder::CreateD3DSampleCount() {
  return PairedSamples ? builder.CreateShl(CreateGetNumSamples(), 1) : CreateGetNumSamples();
}

Value *
AIRBuilder::D3DSampleIndex(Value *Index) {
  return PairedSamples ? builder.CreateShl(Index, 1) : Index;
}

Value *
AIRBuilder::MetalSampleIndex(Value *Index) {
  return PairedSamples ? builder.CreateLShr(Index, 1) : Index;
}

// each of Metal's covered samples covers both of D3D's: bit i to bits 2i and 2i + 1, of at most 4 samples
Value *
AIRBuilder::D3DCoverage(Value *Mask) {
  if (!PairedSamples)
    return Mask;
  auto Spread = builder.CreateAnd(builder.CreateOr(Mask, builder.CreateShl(Mask, 2)), 0x33);
  Spread = builder.CreateAnd(builder.CreateOr(Spread, builder.CreateShl(Spread, 1)), 0x55);
  return builder.CreateOr(Spread, builder.CreateShl(Spread, 1));
}

// a Metal sample is written where either of its D3D samples is
Value *
AIRBuilder::MetalCoverage(Value *Mask) {
  if (!PairedSamples)
    return Mask;
  auto Folded = builder.CreateAnd(builder.CreateOr(Mask, builder.CreateLShr(Mask, 1)), 0x55);
  Folded = builder.CreateAnd(builder.CreateOr(Folded, builder.CreateLShr(Folded, 1)), 0x33);
  return builder.CreateAnd(builder.CreateOr(Folded, builder.CreateLShr(Folded, 2)), 0x0f);
}

Value *
AIRBuilder::CreateDerivative(Value *Val, bool YAxis) {
  if (!Val->getType()->getScalarType()->isFloatingPointTy()) {
    debug << "invalid operation: derivative on non-fp type.\n";
    return nullptr; // TODO
  }
  auto Attrs = AirAttributes({{~0U, Attribute::Convergent}}, MemoryEffects::none());

  SmallVector<Value *> Ops{Val};

  std::string FnName = "air.";
  FnName += YAxis ? "dfdy" : "dfdx";
  FnName += getTypeOverloadSuffix(Val->getType(), Signedness::DontCare);

  return AirCall(FnName, Val->getType(), Ops, Attrs);
}

CallInst *
AIRBuilder::CreateDiscard() {
  if (Live)
    builder.CreateStore(builder.getFalse(), Live);
  if (Helper)
    builder.CreateStore(builder.getTrue(), Helper);
  auto Attrs = AirAttributes({});

  return AirCall("air.discard_fragment", getVoidTy(), {}, Attrs);
}

CallInst *
AIRBuilder::CreateBarrier(MemFlags Flags, bool SimdGroup) {
  auto Attrs = AirAttributes({{~0U, Attribute::Convergent}});

  SmallVector<Value *> Ops{getInt(uint32_t(Flags))};
  Ops.push_back(getInt(1)); // always 1 ?

  return AirCall(SimdGroup ? "air.simdgroup.barrier" : "air.wg.barrier", getVoidTy(), Ops, Attrs);
}

CallInst *
AIRBuilder::CreateAtomicFence(MemFlags Flags, ThreadScope Scope, bool Relaxed) {
  auto Attrs = AirAttributes({{~0U, Attribute::MustProgress}});

  SmallVector<Value *> Ops{getInt(uint32_t(Flags)), getInt(Relaxed ? 0 : 5), getInt(uint32_t(Scope))};

  return AirCall("air.atomic.fence", getVoidTy(), Ops, Attrs);
}

Value *
AIRBuilder::CreateFMA(Value *X, Value *Y, Value *Z) {
  if (!X->getType()->getScalarType()->isFloatingPointTy()) {
    debug << "invalid operation: fma on non-fp type.\n";
    return nullptr; // TODO
  }
  if (X->getType() != Y->getType() || X->getType() != Z->getType()) {
    debug << "invalid operation: fma has unmatched operand types.\n";
    return nullptr; // TODO
  }
  if (Has(SM50_SHADER_FLAG_DEFUSE_FMA)) {
    return builder.CreateFAdd(builder.CreateFMul(X, Y), Z);
  }
  auto Attrs = AirAttributes({}, MemoryEffects::none());

  SmallVector<Value *> Ops{X, Y, Z};

  std::string FnName = "air.fma";
  FnName += getTypeOverloadSuffix(X->getType());

  return AirCall(FnName, X->getType(), Ops, Attrs);
}

Value *
AIRBuilder::CreateDotProduct(Value *LHS, Value *RHS) {
  if (!LHS->getType()->getScalarType()->isFloatingPointTy()) {
    debug << "invalid operation: dotproduct on non-fp type.\n";
    return nullptr; // TODO
  }
  if (LHS->getType() != RHS->getType()) {
    debug << "invalid operation: dotproduct has unmatched operand types.\n";
    return nullptr; // TODO
  }

  // just in case
  if (!LHS->getType()->isVectorTy()) {
    return builder.CreateFMul(LHS, RHS);
  }

  auto Attrs = AirAttributes({}, MemoryEffects::none());

  SmallVector<Value *> Ops{LHS, RHS};

  std::string FnName = "air.dot";
  FnName += getTypeOverloadSuffix(LHS->getType());

  return AirCall(FnName, LHS->getType()->getScalarType(), Ops, Attrs);
}

Value *
AIRBuilder::CreateCountZero(Value *Val, bool TrailingZero) {
  auto Attrs = AirAttributes({}, MemoryEffects::none());

  SmallVector<Value *> Ops{Val, getBool(false)};

  std::string FnName = "air.";
  FnName += TrailingZero ? "ctz" : "clz";
  FnName += getTypeOverloadSuffix(Val->getType());

  return AirCall(FnName, Val->getType(), Ops, Attrs);
}

Value *
AIRBuilder::CreateConvertToFloat(Value *Val, Signedness SrcSign) {
  auto Attrs = AirAttributes({}, MemoryEffects::none());

  Type *TySrc = Val->getType();
  Type *TyDst = isa<FixedVectorType>(TySrc) ? getFloatTy(cast<FixedVectorType>(TySrc)->getNumElements()) : getFloatTy();

  std::string FnName = "air.convert";
  FnName += getTypeOverloadSuffix(TyDst, Signedness::Signed);
  FnName += getTypeOverloadSuffix(TySrc, SrcSign);

  return AirCall(FnName, TyDst, {Val}, Attrs);
}

Value *
AIRBuilder::CreateConvertToHalf(Value *Val, Signedness SrcSign) {
  auto Attrs = AirAttributes({}, MemoryEffects::none());

  Type *TySrc = Val->getType();
  Type *TyDst = isa<FixedVectorType>(TySrc) ? getHalfTy(cast<FixedVectorType>(TySrc)->getNumElements()) : getHalfTy();

  std::string FnName = "air.convert";
  FnName += getTypeOverloadSuffix(TyDst, Signedness::Signed);
  FnName += getTypeOverloadSuffix(TySrc, SrcSign);

  return AirCall(FnName, TyDst, {Val}, Attrs);
}

Value *
AIRBuilder::CreateConvertToInteger(Value *Val, Signedness Sign, uint32_t Bits) {
  auto &Context = getContext();
  auto Attrs = AirAttributes({}, MemoryEffects::none());

  Type *TySrc = Val->getType();
  Type *TyDst = IntegerType::get(Context, Bits);
  if (auto TyVec = dyn_cast<FixedVectorType>(TySrc))
    TyDst = FixedVectorType::get(TyDst, TyVec->getNumElements());

  std::string FnName = "air.convert";
  FnName += getTypeOverloadSuffix(TyDst, Sign);
  FnName += getTypeOverloadSuffix(TySrc, Sign);

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(TyDst, {TySrc}, false), Attrs);

  // Metal's compiler takes a conversion of a NaN or of a value past the integer's range as undefined, as LLVM's
  // fptosi and fptoui: it folds ftou(itof(ftoi(x))) to x, and drops a store of ftou(-FLT_MAX) (measured, the same on
  // D3DMetal). so the conversion only ever sees a value inside the range. the clamp puts it there: Metal's precise
  // min and max return the operand that is not a NaN, so a NaN takes the bound it is given, which for an unsigned
  // conversion is 0, the value D3D asks for; the top of the range is the largest float below Above, whose convert
  // is in range, and Above itself is chosen after. a signed NaN clamps to the low bound and converts to the least value,
  // so it is chosen 0 after. a low bound past the source type (a half to i32 or i64) is its infinity; the clamp
  // then uses the largest finite negation, and anything below it, only the infinity, is chosen the least value after.
  bool Signed = Sign == Signedness::Signed;
  // the value of the source type just below `Value` in its bit order: for a negative infinity, the largest finite
  // negation
  auto Before = [&](double Value) -> Constant * {
    auto Pattern = cast<ConstantFP>(ConstantFP::get(TySrc->getScalarType(), Value))->getValueAPF().bitcastToAPInt();
    auto Scalar =
        cast<ConstantFP>(ConstantExpr::getBitCast(ConstantInt::get(Context, Pattern - 1), TySrc->getScalarType()));
    if (auto TyVec = dyn_cast<FixedVectorType>(TySrc))
      return ConstantVector::getSplat(ElementCount::getFixed(TyVec->getNumElements()), Scalar);
    return Scalar;
  };
  double Low = Signed ? -std::ldexp(1.0, Bits - 1) : 0.0, High = std::ldexp(1.0, Signed ? Bits - 1 : Bits);
  auto Above = ConstantFP::get(TySrc, High);
  bool OverflowedBelow = cast<ConstantFP>(ConstantFP::get(TySrc->getScalarType(), Low))->isInfinity();
  Constant *LowBound = OverflowedBelow ? Before(Low) : ConstantFP::get(TySrc, Low);
  Constant *Top = Before(High);
  Value *Clamped = CreateFPBinOp(FPBinOp::fmax, Val, LowBound, false);
  Clamped = CreateFPBinOp(FPBinOp::fmin, Clamped, Top, false);
  Value *Converted = builder.CreateCall(Fn, {Clamped});
  auto Most = ConstantInt::get(TyDst, Signed ? APInt::getSignedMaxValue(Bits) : APInt::getMaxValue(Bits));
  Converted = builder.CreateSelect(builder.CreateFCmpOGE(Val, Above), Most, Converted);
  if (OverflowedBelow) {
    auto Least = ConstantInt::get(TyDst, Signed ? APInt::getSignedMinValue(Bits) : APInt::getMinValue(Bits));
    Converted = builder.CreateSelect(builder.CreateFCmpOLT(Val, LowBound), Least, Converted);
  }
  if (Signed)
    Converted = builder.CreateSelect(builder.CreateFCmpUNO(Val, Val), Constant::getNullValue(TyDst), Converted);
  return Converted;
}

CallInst *
AIRBuilder::CreateDeviceCoherentLoad(Type *Ty, Value *Ptr) {
  // a coherent load may give a word as it was before another threadgroup's store for the rest of a dispatch, also
  // after a fence of the device's scope (Apple GPUs, measured with Metal's own compiler's output); an atomic load
  // does not. Unreal's Nanite polls its work queue so, and threadgroups that never saw the work spun for seconds.
  // named and called as Metal's compiler does for atomic_load_explicit
  if (Ty->isIntegerTy(32))
    return builder.CreateCall(
        mullion::air::typed::GetOrInsertFunction(*getModule(),
            "air.atomic.global.load.i32",
            FunctionType::get(Ty, {mullion::air::typed::Pointer(Ty, Ptr->getType()->getPointerAddressSpace()), getIntTy(), getIntTy(), getBoolTy()}, false)
        ),
        {Ptr, getInt(0), getInt(uint32_t(ThreadScope::Device)), getBool(true)}
    );
  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}, {~0U, Attribute::NoFree}, {~0U, Attribute::NoSync}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  Type *TyPtr = mullion::air::typed::Pointer(Ty, Ptr->getType()->getPointerAddressSpace());

  std::string FnName = "air.load.device_coherent";
  FnName += getTypeOverloadSuffix(Ty, Signedness::DontCare);
  FnName += getTypeOverloadSuffix(Ty, Signedness::DontCare, Ptr->getType()->getPointerAddressSpace());

  return AirCall(FnName, Ty, {Ptr}, Attrs, {TyPtr});
}

CallInst *
AIRBuilder::CreateDeviceCoherentStore(Value *Val, Value *Ptr) {
  if (DiscardWrites)
    return nullptr;
  // and the store that such a load is to see (atomic_store_explicit)
  if (Val->getType()->isIntegerTy(32))
    return builder.CreateCall(
        mullion::air::typed::GetOrInsertFunction(*getModule(),
            "air.atomic.global.store.i32",
            FunctionType::get(
                getVoidTy(), {mullion::air::typed::Pointer(Val->getType(), Ptr->getType()->getPointerAddressSpace()), Val->getType(), getIntTy(), getIntTy(), getBoolTy()}, false
            )
        ),
        {Ptr, Val, getInt(0), getInt(uint32_t(ThreadScope::Device)), getBool(true)}
    );
  auto Attrs = AirAttributes({{2, Attribute::Captures}, {2, Attribute::WriteOnly}, {~0U, Attribute::NoFree}, {~0U, Attribute::NoSync}}, MemoryEffects::argMemOnly());

  Type *Ty = Val->getType();
  Type *TyPtr = mullion::air::typed::Pointer(Ty, Ptr->getType()->getPointerAddressSpace());

  std::string FnName = "air.store.device_coherent";
  FnName += getTypeOverloadSuffix(Ty, Signedness::DontCare);
  FnName += getTypeOverloadSuffix(Ty, Signedness::DontCare, Ptr->getType()->getPointerAddressSpace());

  return AirCall(FnName, getVoidTy(), {Val, Ptr}, Attrs, {Ty, TyPtr});
}

Value *
AIRBuilder::CreateInterpolateAtCenter(Value *Interpoant, bool Perspective) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  return AirCall(
      Perspective ? "air.interpolate_center_perspective.f32" : "air.interpolate_center_no_perspective.f32",
      getFloatTy(), {Interpoant}, Attrs, {getInterpolantType()}
  );
}

Value *
AIRBuilder::CreateInterpolateAtCentroid(Value *Interpoant, bool Perspective) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(),
      Perspective ? "air.interpolate_centroid_perspective.f32" : "air.interpolate_centroid_no_perspective.f32",
      FunctionType::get(getFloatTy(), {getInterpolantType()}, false), Attrs
  );
  if (!CentroidCoverage)
    return builder.CreateCall(Fn, {Interpoant});
  auto [center, first] = CreateCentroidSample(CentroidCoverage, CentroidMask);
  return builder.CreateSelect(
      center, CreateInterpolateAtCenter(Interpoant, Perspective), CreateInterpolateAtSample(Interpoant, first, Perspective)
  );
}

std::pair<Value *, Value *>
AIRBuilder::CreateCentroidSample(Value *Coverage, Value *Mask) {
  // the center when every sample is covered, else the first covered; a helper run covers none, and takes the
  // mask's first sample, or the center with all of them
  auto all = builder.CreateSub(builder.CreateShl(getInt(1), ForcedSamples ? getInt(ForcedSamples) : CreateGetNumSamples()), getInt(1));
  auto mask = builder.CreateAnd(Mask, all), covered = builder.CreateAnd(Coverage, mask);
  auto pick = builder.CreateSelect(builder.CreateICmpNE(covered, getInt(0)), covered, mask);
  auto ctz = mullion::air::typed::GetOrInsertFunction(*getModule(), "air.ctz.i32", FunctionType::get(getIntTy(), {getIntTy(), builder.getInt1Ty()}, false));
  return {builder.CreateICmpEQ(pick, all), builder.CreateCall(ctz, {pick, builder.getFalse()})};
}

Value *
AIRBuilder::CreateCentroidOffset(Value *Coverage) {
  auto [center, first] =
      CreateCentroidSample(CentroidCoverage ? CentroidCoverage : Coverage, CentroidMask ? CentroidMask : getInt(~0u));
  auto at = ForcedSamples ? CreateForcedSamplePos(first) : CreateRasterizerSamplePos(first);
  return builder.CreateSelect(center, ConstantAggregateZero::get(getFloatTy(2)), at);
}

Value *
AIRBuilder::CreateInterpolateAtSample(Value *Interpoant, Value *SampleIndex, bool Perspective) {
  // a forced sample count's samples are found in this shader from the pattern's offsets about the pixel's center,
  // and Metal takes an interpolation offset from the pixel's corner, as Converter::InterpolateAtOffset turns D3D's
  // own offsets about the center into one (D3D11.3 22.4.22, 15.4.5)
  if (ForcedSamples)
    return CreateInterpolateAtOffset(
        Interpoant, builder.CreateFAdd(CreateForcedSamplePos(SampleIndex), getFloat2(0.5f, 0.5f)),
        Perspective
    );
  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}}, MemoryEffects::argMemOnly());

  return AirCall(
      Perspective ? "air.interpolate_sample_perspective.f32" : "air.interpolate_sample_no_perspective.f32",
      getFloatTy(), {Interpoant, SampleIndex}, Attrs, {getInterpolantType()}
  );
}

Value *
AIRBuilder::CreateInterpolateAtOffset(Value *Interpoant, Value *Offset, bool Perspective) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));

  return AirCall(
      Perspective ? "air.interpolate_offset_perspective.f32" : "air.interpolate_offset_no_perspective.f32",
      getFloatTy(), {Interpoant, Offset}, Attrs, {getInterpolantType()}
  );
}

Value *
AIRBuilder::CreateGetVertexValue(Value *VertexValue, Type *Ty, Value *Index) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}, {1, Attribute::ReadOnly}}, MemoryEffects::argMemOnly(ModRefInfo::Ref));
  return AirCall(
      "air.get_vertex_value" +
          getTypeOverloadSuffix(Ty, Ty->isFloatingPointTy() ? Signedness::DontCare : Signedness::Unsigned),
      Ty, {VertexValue, Index}, Attrs
  );
}

CallInst *
AIRBuilder::CreateSetMeshProperties(Value *GridSizeVec3) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}, {~0U, Attribute::MustProgress}}, MemoryEffects::argMemOnly());

  return AirCall(
      "air.set_threadgroups_per_grid_mesh_properties", getVoidTy(), {getMeshGridProps(), GridSizeVec3}, Attrs, {getMeshGridPropsType()}
  );
}

CallInst *
AIRBuilder::CreateSetMeshRenderTargetArrayIndex(Value *Vertex, Value *ArrayIndex) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(),
      "air.set_render_target_array_index_mesh.i32",
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy()}, false), Attrs
  );

  if (ViewLayer)
    ArrayIndex = builder.CreateAdd(ArrayIndex, ViewLayer);
  return builder.CreateCall(Fn, {getMeshHandle(), Vertex, ArrayIndex});
}

CallInst *
AIRBuilder::CreateSetMeshViewportArrayIndex(Value *Vertex, Value *ArrayIndex) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(),
      "air.set_viewport_array_index_mesh.i32",
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy()}, false), Attrs
  );

  if (ViewViewport)
    ArrayIndex = builder.CreateAdd(ArrayIndex, ViewViewport);
  return builder.CreateCall(Fn, {getMeshHandle(), Vertex, ArrayIndex});
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveID(Value *Primitive, Value *ID) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());
  return AirCall("air.set_primitive_id_mesh", getVoidTy(), {getMeshHandle(), Primitive, ID}, Attrs, {getMeshHandleType()});
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveCulled(Value *Primitive, Value *Culled) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());
  return AirCall("air.set_primitive_culled_mesh", getVoidTy(), {getMeshHandle(), Primitive, Culled}, Attrs, {getMeshHandleType()});
}

CallInst *
AIRBuilder::CreateSetMeshPosition(Value *Vertex, Value *Position) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  return AirCall("air.set_position_mesh", getVoidTy(), {getMeshHandle(), Vertex, SanitizePosition(Position)}, Attrs, {getMeshHandleType()});
}

CallInst *
AIRBuilder::CreateSetMeshClipDistance(Value *Vertex, Value *Index, Value *Value) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  return AirCall("air.set_clip_distance_mesh", getVoidTy(), {getMeshHandle(), Index, Vertex, Value}, Attrs, {getMeshHandleType()});
}

CallInst *
AIRBuilder::CreateSetMeshVertexData(Value *Vertex, Value *DataIndex, Value *DataValue) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  std::string FnName = "air.set_vertex_data_mesh";
  FnName += getTypeOverloadSuffix(DataValue->getType());

  return AirCall(FnName, getVoidTy(), {getMeshHandle(), DataIndex, Vertex, DataValue}, Attrs, {getMeshHandleType()});
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveData(Value *Primitive, Value *DataIndex, Value *DataValue) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  std::string FnName = "air.set_primitive_data_mesh";
  FnName += getTypeOverloadSuffix(DataValue->getType());

  return AirCall(FnName, getVoidTy(), {getMeshHandle(), DataIndex, Primitive, DataValue}, Attrs, {getMeshHandleType()});
}

CallInst *
AIRBuilder::CreateSetMeshIndex(Value *Index, Value *Vertex) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  return AirCall(
      "air.set_index_mesh", getVoidTy(), {getMeshHandle(), Index, builder.CreateZExtOrTrunc(Vertex, getByteTy())}, Attrs, {getMeshHandleType()}
  );
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveCount(Value *Count) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  return AirCall("air.set_primitive_count_mesh", getVoidTy(), {getMeshHandle(), Count}, Attrs, {getMeshHandleType()});
}

CallInst *
AIRBuilder::CreateSetMeshPointSize(Value *Vertex, Value *Size) {
  auto Attrs = AirAttributes({{1, Attribute::Captures}}, MemoryEffects::argMemOnly());

  std::string FnName = "air.set_point_size_mesh";

  return AirCall(FnName, getVoidTy(), {getMeshHandle(), Vertex, Size}, Attrs, {getMeshHandleType()});
}

Value *
AIRBuilder::CreateFPUnOp(FPUnOp Op, Value *Operand, bool FastVariant) {
  static char const *FnNames[] = {
      "saturate", "log2", "exp2", "sqrt", "rsqrt", "fract", "rint", "floor", "ceil", "trunc", "cos", "sin", "fabs",
      "tan", "acos", "asin", "atan", "cosh", "sinh", "tanh",
  };

  if (uint32_t(Op) >= std::size(FnNames)) {
    debug << "invalid operation: unknown fp unary operation.\n";
    return nullptr; // TODO
  }

  auto Attrs = AirAttributes({}, MemoryEffects::none());
  auto OperandType = Operand->getType();

  std::string FnName = "air.";
  if (FastVariant)
    FnName += "fast_";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType);
  return AirCall(FnName, OperandType, {Operand}, Attrs);
}

Value *
AIRBuilder::CreateIsFPClass(FPClass Class, Value *Operand) {
  auto OperandType = Operand->getType();
  auto Width = OperandType->getScalarSizeInBits();
  llvm::Type *TyBits = llvm::IntegerType::get(getContext(), Width);
  if (auto TyVec = dyn_cast<llvm::FixedVectorType>(OperandType))
    TyBits = FixedVectorType::get(TyBits, TyVec->getNumElements());
  // an infinity's bits are the exponent field, all ones, over a fraction of zero (IEEE 754, 3.4)
  auto BitsInf =
      ConstantInt::get(TyBits, llvm::APFloat::getInf(OperandType->getScalarType()->getFltSemantics()).bitcastToAPInt());
  auto Bits = builder.CreateBitCast(Operand, TyBits);
  auto Magnitude = builder.CreateAnd(Bits, ConstantInt::get(TyBits, llvm::APInt::getSignedMaxValue(Width)));
  switch (Class) {
  case FPClass::nan:
    return builder.CreateICmpUGT(Magnitude, BitsInf);
  case FPClass::infinite:
    return builder.CreateICmpEQ(Magnitude, BitsInf);
  case FPClass::finite:
    return builder.CreateICmpULT(Magnitude, BitsInf);
  case FPClass::normal: {
    auto Exponent = builder.CreateAnd(Bits, BitsInf);
    return builder.CreateAnd(
        builder.CreateICmpNE(Exponent, Constant::getNullValue(TyBits)), builder.CreateICmpNE(Exponent, BitsInf)
    );
  }
  }
  llvm_unreachable("unknown floating-point class");
}

Value *
AIRBuilder::CreateFPBinOp(FPBinOp Op, Value *LHS, Value *RHS, bool FastVariant) {
  static char const *FnNames[] = {
      "fmax",
      "fmin",
  };

  if (uint32_t(Op) >= std::size(FnNames)) {
    debug << "invalid operation: unknown fp binary operation.\n";
    return nullptr; // TODO
  }

  auto Attrs = AirAttributes({}, MemoryEffects::none());
  auto OperandType = LHS->getType();

  std::string FnName = "air.";
  if (FastVariant)
    FnName += "fast_";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType);
  return AirCall(FnName, OperandType, {LHS, RHS}, Attrs);
}

Value *
AIRBuilder::CreateIntUnOp(IntUnOp Op, Value *Operand) {
  static char const *FnNames[] = {
      "reverse_bits",
      "popcount",
  };

  if (uint32_t(Op) >= std::size(FnNames)) {
    debug << "invalid operation: unknown integer unary operation.\n";
    return nullptr; // TODO
  }

  auto Attrs = AirAttributes({}, MemoryEffects::none());
  auto OperandType = Operand->getType();

  std::string FnName = "air.";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType);
  return AirCall(FnName, OperandType, {Operand}, Attrs);
}

Value *
AIRBuilder::CreateIntBinOp(IntBinOp Op, Value *LHS, Value *RHS, bool Signed) {
  static char const *FnNames[] = {
      "max",
      "min",
      "mul_hi",
  };

  if (uint32_t(Op) >= std::size(FnNames)) {
    debug << "invalid operation: unknown integer binary operation.\n";
    return nullptr; // TODO
  }

  auto Attrs = AirAttributes({}, MemoryEffects::none());
  auto OperandType = LHS->getType();

  std::string FnName = "air.";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType, Signed ? Signedness::Signed : Signedness::Unsigned);
  return AirCall(FnName, OperandType, {LHS, RHS}, Attrs);
}

Value *
AIRBuilder::CreateAtomicRMW(AtomicRMWInst::BinOp Op, Value *Ptr, Value *Val) {
  std::string FnName = "air.atomic.";
  auto TyIR = dyn_cast<PointerType>(Ptr->getType());
  if (!TyIR) {
    debug << "invalid operation: atomicrmw: not a pointer.\n";
    return nullptr; // TODO
  }
  auto TyOp = Val->getType();
  // the atomic's thread scope, as Metal's compiler writes it for memory of each address space
  Value *Scope = nullptr;
  switch (TyIR->getAddressSpace()) {
  case 1:
    FnName += "global.";
    Scope = getInt(uint32_t(ThreadScope::Device));
    if (DiscardWrites) {
      Op = AtomicRMWInst::Or;
      Val = Constant::getNullValue(Val->getType());
    }
    break;
  case 3:
    FnName += "local.";
    Scope = getInt(uint32_t(ThreadScope::Threadgroup));
    break;
  default:
    debug << "invalid operation: atomicrmw: not a valid address space.\n";
    return nullptr; // TODO
  }
  Signedness Sign = Signedness::Unsigned;
  switch (Op) {
  case llvm::AtomicRMWInst::Add:
    FnName += "add";
    break;
  case llvm::AtomicRMWInst::Sub:
    FnName += "sub";
    break;
  case llvm::AtomicRMWInst::And:
    FnName += "and";
    break;
  case llvm::AtomicRMWInst::Or:
    FnName += "or";
    break;
  case llvm::AtomicRMWInst::Xor:
    FnName += "xor";
    break;
  case llvm::AtomicRMWInst::Max:
    Sign = Signedness::Signed;
    FnName += "max";
    break;
  case llvm::AtomicRMWInst::Min:
    Sign = Signedness::Signed;
    FnName += "min";
    break;
  case llvm::AtomicRMWInst::UMax:
    FnName += "max";
    break;
  case llvm::AtomicRMWInst::UMin:
    FnName += "min";
    break;
  case llvm::AtomicRMWInst::Xchg:
    FnName += "xchg";
    Sign = Signedness::DontCare;
    break;
  default:
    FnName += "<invalid atomic op>";
    break;
  }
  FnName += getTypeOverloadSuffix(TyOp, Sign);

  auto Attrs = AirAttributes({{1, Attribute::Captures}});

  return AirCall(
      FnName, TyOp, {Ptr, Val, getInt(0), Scope, getBool(true)}, Attrs,
      {mullion::air::typed::Pointer(TyOp, TyIR->getAddressSpace())}
  );
}

void
AIRBuilder::CreateAtomicMinMax64(bool Max, Value *Ptr, Value *Val) {
  if (DiscardWrites)
    return;
  AirCall(
      Max ? "air.atomic.global.max.u.i64" : "air.atomic.global.min.u.i64", builder.getVoidTy(),
      {Ptr, Val, getInt(0), getInt(2), getBool(true)}, {}, {mullion::air::typed::Pointer(Val->getType(), 1)}
  );
}

void
AIRBuilder::CreateAtomicMinMax64(
    const Texture &Texture, Value *Handle, bool Max, Value *Pos, Value *ArrayIndex, Value *Val
) {
  if (DiscardWrites)
    return;
  auto &TexInfo = TextureInfo[Texture.kind];
  SmallVector<Value *> Ops{Handle, Pos};
  if (TexInfo.is_array)
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  PushTexelOffset(Texture, Ops);
  Ops.push_back(builder.CreateInsertElement(
      Constant::getNullValue(FixedVectorType::get(builder.getInt64Ty(), 4)), Val, (uint64_t)0
  ));
  Ops.push_back(getInt(0)); // memory order relaxed
  Ops.push_back(getInt(Texture.memory_access));
  AirCall(
      std::string("air.atomic_") + (Max ? "max" : "min") + "_explicit_" + TexInfo.air_symbol_suffix + ".u.v4i64",
      builder.getVoidTy(), Ops, {}, {getTextureHandleType(Texture)}
  );
}

llvm::Value *
AIRBuilder::SanitizePosition(llvm::Value *Pos) {
  // isfinite(Pos)
  auto Mask = builder.CreateICmpNE(
      builder.CreateAnd(builder.CreateBitCast(Pos, getIntTy(4)), 0x7f800000ull),
      getInt4(0x7f800000, 0x7f800000, 0x7f800000, 0x7f800000)
  );
  auto ValidPos = builder.CreateAnd(
      builder.CreateAnd(builder.CreateExtractElement(Mask, 0ull), builder.CreateExtractElement(Mask, 1ull)),
      builder.CreateAnd(builder.CreateExtractElement(Mask, 2ull), builder.CreateExtractElement(Mask, 3ull))
  );
  auto PosClipped = llvm::ConstantVector::get({getFloat(0.0f), getFloat(0.0f), getFloat(1.0f), getFloat(0.0f)});
  Pos = builder.CreateSelect(ValidPos, Pos, PosClipped);
  if (!RasterScale)
    return Pos;
  auto *f32 = getFloatTy();
  auto W = builder.CreateExtractElement(Pos, 3ull);
  auto remap = [&](uint64_t lane, unsigned scale_i, unsigned bias_i) {
    auto s = builder.CreateLoad(f32, scale_i ? builder.CreateConstGEP1_32(f32, RasterScale, scale_i) : RasterScale);
    auto b = builder.CreateLoad(f32, builder.CreateConstGEP1_32(f32, RasterScale, bias_i));
    return builder.CreateFAdd(builder.CreateFMul(builder.CreateExtractElement(Pos, lane), s), builder.CreateFMul(W, b));
  };
  Pos = builder.CreateInsertElement(Pos, remap(0, 0, SM50_RASTER_SCALE_TRANSFORM + 1), 0ull);
  Pos = builder.CreateInsertElement(Pos, remap(1, SM50_RASTER_SCALE_TRANSFORM, SM50_RASTER_SCALE_TRANSFORM + 2), 1ull);
  return Pos;
}

} // namespace llvm::air