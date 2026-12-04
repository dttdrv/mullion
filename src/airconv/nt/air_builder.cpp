#include "air_builder.hpp"
#include "llvm/IR/Module.h"
#include "llvm/IR/TypedPointerType.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Instructions.h"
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
AIRBuilder::getTypeOverloadSuffix(Type *Ty, Signedness Sign) {
  std::string Ret = ".";
  uint32_t PointerAddrSpace = ~0u;
  // a pointer's suffix is its pointee's, after its address space: the converter's typed pointer
  if (auto TyPtr = dyn_cast<TypedPointerType>(Ty)) {
    PointerAddrSpace = TyPtr->getAddressSpace();
    Ty = TyPtr->getElementType();
  }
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
AIRBuilder::CreateTextureCall(const Texture &Texture, FunctionCallee Fn, ArrayRef<Value *> Ops) {
  Value *Call = builder.CreateCall(Fn, Ops);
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
AIRBuilder::PushTexelOffset(const Texture &Texture, SmallVectorImpl<Type *> &Tys, SmallVectorImpl<Value *> &Ops) {
  auto &Info = TextureInfo[Texture.kind];
  if (Info.coord_dimension < 2 || Info.is_cube || Info.is_ms || !IsAIR28())
    return;
  Tys.push_back(getTextureRWPositionType(Texture));
  Ops.push_back(Constant::getNullValue(Tys.back()));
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getTextureRWPositionType(Texture));
  Ops.push_back(Pos);

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }
  PushTexelOffset(Texture, Tys, Ops);

  Tys.push_back(getTexelType(Texture));
  Ops.push_back(ValVec4);

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0)); // memory order relaxed

  Tys.push_back(getIntTy());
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

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(getTexelType(Texture), Tys, false), Attrs);

  return CreateTextureCall(Texture, Fn, Ops);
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Type *TyTexel = getTexelType(Texture);

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getTextureRWPositionType(Texture));
  Ops.push_back(Pos);

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }
  PushTexelOffset(Texture, Tys, Ops);

  AllocaInst *Alloca = builder.CreateAlloca(TyTexel, 0u);
  Value *Ptr = builder.CreateConstGEP1_64(TyTexel, Alloca, 0u);
  builder.CreateStore(CmpVec4, Ptr);

  Tys.push_back(mullion::air::typed::Pointer(TyTexel, 0));
  Ops.push_back(Alloca);

  Tys.push_back(TyTexel);
  Ops.push_back(NewVec4);

  Tys.push_back(getIntTy()); // success
  Ops.push_back(getInt(0));  // memory order relaxed
  Tys.push_back(getIntTy()); // failure
  Ops.push_back(getInt(0));  // memory order relaxed

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(Texture.memory_access));

  std::string FnName = "air.atomic_compare_exchange_weak_explicit_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelType(Texture), Signedness::Unsigned);

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(getBoolTy(), Tys, false), Attrs);

  auto Ret = CreateTextureCall(Texture, Fn, Ops);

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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {2U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::Convergent)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getSamplerHandleType());
  Ops.push_back(Sampler);

  if (TexInfo.is_depth) {
    Tys.push_back(getIntTy());
    Ops.push_back(getInt(1));
  }

  Tys.push_back(getTextureSampleCoordType(Texture));
  if (options.sampleNaNToZero) {
    Ops.push_back(getNaNToZero(Coord));
  } else {
    Ops.push_back(Coord);
  }

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  switch (Texture.kind) {
  case Texture::texture1d:
  case Texture::texture1d_array:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(false));
    Tys.push_back(getIntTy());
    Ops.push_back(Offset);
    break;
  case Texture::texture2d:
  case Texture::texture2d_array:
  case Texture::depth2d:
  case Texture::depth2d_array:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(true));
    Tys.push_back(getIntTy(2));
    Ops.push_back(Offset);
    break;
  case Texture::texture3d:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(true));
    Tys.push_back(getIntTy(3));
    Ops.push_back(Offset);
    break;
  default:
    break;
  }

  Tys.push_back(getBoolTy());
  Ops.push_back(getBool(ArgsControlBit));
  Tys.push_back(getFloatTy());
  Ops.push_back(Args1);
  Tys.push_back(getFloatTy());
  Ops.push_back(Args2);

  /* access: always 0 = sample */
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0));

  std::string FnName = "air.sample_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, FunctionType::get(getTextureSampleResultType(Texture), Tys, false), Attrs
  );

  auto Result = CreateTextureCall(Texture, Fn, Ops);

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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {2U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::Convergent)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getSamplerHandleType());
  Ops.push_back(Sampler);

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(1));

  Tys.push_back(getTextureSampleCoordType(Texture));
  if (options.sampleNaNToZero) {
    Ops.push_back(getNaNToZero(Coord));
  } else {
    Ops.push_back(Coord);
  }

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  Tys.push_back(getFloatTy());
  Ops.push_back(Reference);

  switch (Texture.kind) {
  case Texture::depth2d:
  case Texture::depth2d_array:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(true));
    Tys.push_back(getIntTy(2));
    Ops.push_back(Offset);
    break;
  default:
    break;
  }

  Tys.push_back(getBoolTy());
  Ops.push_back(getBool(ArgsControlBit));
  Tys.push_back(getFloatTy());
  Ops.push_back(Args1);
  Tys.push_back(getFloatTy());
  Ops.push_back(Args2);

  /* access: always 0 = sample */
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0));

  std::string FnName = "air.sample_compare_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, FunctionType::get(getTextureSampleResultType(Texture), Tys, false), Attrs
  );

  auto Result = CreateTextureCall(Texture, Fn, Ops);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
};

std::pair<Value *, Value *>
AIRBuilder::CreateSampleGrad(
    const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord, Value *ArrayIndex, Value *DerivX,
    Value *DerivY, Value *MinLOD, const int32_t Offset[3], Value *Reference
) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {2U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getSamplerHandleType());
  Ops.push_back(Sampler);

  if (TexInfo.is_depth) {
    Tys.push_back(getIntTy());
    Ops.push_back(getInt(1));
  }

  Tys.push_back(getTextureSampleCoordType(Texture));
  if (options.sampleNaNToZero) {
    Ops.push_back(getNaNToZero(Coord));
  } else {
    Ops.push_back(Coord);
  }

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  if (Reference) {
    Tys.push_back(getFloatTy());
    Ops.push_back(Reference);
  }

  Tys.push_back(getTextureSampleCoordType(Texture));
  Tys.push_back(getTextureSampleCoordType(Texture));
  if (options.sampleNaNToZero) {
    Ops.push_back(getNaNToZero(DerivX));
    Ops.push_back(getNaNToZero(DerivY));
  } else {
    Ops.push_back(DerivX);
    Ops.push_back(DerivY);
  }

  Tys.push_back(getFloatTy());
  Ops.push_back(MinLOD);

  switch (Texture.kind) {
  case Texture::texture1d:
  case Texture::texture1d_array:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(false));
    Tys.push_back(getIntTy());
    Ops.push_back(getInt(Offset[0])); // seems to be ignored?
    break;
  case Texture::texture2d:
  case Texture::texture2d_array:
  case Texture::depth2d:
  case Texture::depth2d_array:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(true));
    Tys.push_back(getIntTy(2));
    Ops.push_back(getInt2(Offset[0], Offset[1]));
    break;
  case Texture::texture3d:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(true));
    Tys.push_back(getIntTy(3));
    Ops.push_back(getInt3(Offset[0], Offset[1], Offset[2]));
    break;
  default:
    break;
  }

  /* access: always 0 = sample */
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0));

  std::string FnName = Reference ? "air.sample_compare_" : "air.sample_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += "_grad";
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, FunctionType::get(getTextureSampleResultType(Texture), Tys, false), Attrs
  );

  auto Result = CreateTextureCall(Texture, Fn, Ops);

  return {builder.CreateExtractValue(Result, {0u}), builder.CreateExtractValue(Result, {1u})};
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

  if (Texture.SingleSample) {
    auto Head = builder.GetInsertBlock();
    auto Fn = Head->getParent();
    auto Tail = builder.GetInsertPoint() == Head->end() ? BasicBlock::Create(getContext(), "", Fn)
                                                        : Head->splitBasicBlock(builder.GetInsertPoint());
    if (Head->getTerminatorOrNull())
      Head->getTerminatorOrNull()->eraseFromParent();
    auto Single = BasicBlock::Create(getContext(), "", Fn, Tail);
    auto Multiple = BasicBlock::Create(getContext(), "", Fn, Tail);
    builder.SetInsertPoint(Head);
    builder.CreateCondBr(Texture.SingleSample, Single, Multiple);
    auto Native = Texture;
    Native.SingleSample = nullptr;
    builder.SetInsertPoint(Multiple);
    auto Many = CreateRead(Native, Handle, Pos, ArrayIndex, SampleIndexOrCubeFace, Level, DeviceCoherent);
    builder.CreateBr(Tail);
    Native.kind = TexInfo.is_depth ? (TexInfo.is_array ? Texture::depth2d_array : Texture::depth2d)
                                   : (TexInfo.is_array ? Texture::texture2d_array : Texture::texture2d);
    builder.SetInsertPoint(Single);
    auto One = CreateRead(
        Native, mullion::air::typed::Cast(builder, Handle, llvm::cast<llvm::TypedPointerType>(getTextureHandleType(Native))->getElementType(), 1), Pos, ArrayIndex, nullptr, getInt(0),
        DeviceCoherent
    );
    builder.CreateBr(Tail);
    builder.SetInsertPoint(Tail, Tail->begin());
    auto Value = builder.CreatePHI(One.first->getType(), 2);
    Value->addIncoming(One.first, Single);
    Value->addIncoming(Many.first, Multiple);
    auto Residency = builder.CreatePHI(One.second->getType(), 2);
    Residency->addIncoming(One.second, Single);
    Residency->addIncoming(Many.second, Multiple);
    return {Value, Residency};
  }

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  // AIR 2.8's reads take the read sampler after the texture, as Apple's compiler writes them
  if (IsAIR28()) {
    auto ReadSampler = mullion::air::typed::GetOrInsertFunction(*getModule(), 
        "air.get_read_sampler", FunctionType::get(getSamplerHandleType(), false),
        AttributeList::get(
            Context, {{~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::inaccessibleMemOnly(ModRefInfo::Ref))},
                      {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                      {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
                      }
        )
    );
    Tys.push_back(getSamplerHandleType());
    Ops.push_back(builder.CreateCall(ReadSampler));
  }

  if (TexInfo.is_depth) {
    Tys.push_back(getIntTy());
    Ops.push_back(getInt(1));
  }

  Tys.push_back(getTextureRWPositionType(Texture));
  Ops.push_back(Pos);

  if (TexInfo.is_cube) {
    Tys.push_back(getIntTy());
    Ops.push_back(SampleIndexOrCubeFace);
  }

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }
  PushTexelOffset(Texture, Tys, Ops);

  if (TexInfo.is_ms) {
    Tys.push_back(getIntTy());
    Ops.push_back(SampleIndexOrCubeFace);
  }

  if (TexInfo.is_mipmaped) {
    Tys.push_back(getIntTy());
    Ops.push_back(Level);
  }

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(Texture.memory_access));

  std::string FnName = "air.read_";
  FnName += TexInfo.air_symbol_suffix;
  if (DeviceCoherent)
    FnName += ".device_coherent";
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, FunctionType::get(getTextureSampleResultType(Texture), Tys, false), Attrs
  );

  auto Result = CreateTextureCall(Texture, Fn, Ops);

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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getTextureRWPositionType(Texture));
  Ops.push_back(Pos);

  if (TexInfo.is_cube) {
    Tys.push_back(getIntTy());
    Ops.push_back(CubeFace);
  }

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  Tys.push_back(getTexelType(Texture));
  Ops.push_back(ValVec4);

  if (TexInfo.is_mipmaped) {
    Tys.push_back(getIntTy());
    Ops.push_back(Level);
  }

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(Texture.memory_access));

  std::string FnName = "air.write_";
  FnName += TexInfo.air_symbol_suffix;
  if (DeviceCoherent)
    FnName += ".device_coherent";
  FnName += getTypeOverloadSuffix(getTexelType(Texture), getTexelSign(Texture));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(getVoidTy(), Tys, false), Attrs);

  auto Write = builder.CreateCall(Fn, Ops);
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {2U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getSamplerHandleType());
  Ops.push_back(Sampler);

  if (TexInfo.is_depth) {
    Tys.push_back(getIntTy());
    Ops.push_back(getInt(1));
  }

  Tys.push_back(getTextureSampleCoordType(Texture));
  if (options.sampleNaNToZero) {
    Ops.push_back(getNaNToZero(Coord));
  } else {
    Ops.push_back(Coord);
  }

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  switch (Texture.kind) {
  case Texture::texture2d:
  case Texture::texture2d_array:
  case Texture::depth2d:
  case Texture::depth2d_array:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(true));
    Tys.push_back(getIntTy(2));
    Ops.push_back(Offset);
    break;
  default: // cube doesn't support offset, and others don't support gather
    break;
  }

  if (!TexInfo.is_depth) {
    Tys.push_back(getIntTy());
    Ops.push_back(Component);
  }

  /* access: always 0 = sample */
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0));

  std::string FnName = "air.gather_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += getTypeOverloadSuffix(getTexelGatherType(Texture), getTexelSign(Texture));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, FunctionType::get(getTextureGatherResultType(Texture), Tys, false), Attrs
  );

  auto Result = CreateTextureCall(Texture, Fn, Ops);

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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {2U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getSamplerHandleType());
  Ops.push_back(Sampler);

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(1));

  Tys.push_back(getTextureSampleCoordType(Texture));
  if (options.sampleNaNToZero) {
    Ops.push_back(getNaNToZero(Coord));
  } else {
    Ops.push_back(Coord);
  }

  if (TexInfo.is_array) {
    Tys.push_back(getIntTy());
    Ops.push_back(ArrayIndex ? ArrayIndex : getInt(0));
  }

  Tys.push_back(getFloatTy());
  Ops.push_back(Reference);

  switch (Texture.kind) {
  case Texture::depth2d:
  case Texture::depth2d_array:
    Tys.push_back(getBoolTy());
    Ops.push_back(getBool(true));
    Tys.push_back(getIntTy(2));
    Ops.push_back(Offset);
    break;
  default: // cube doesn't support offset, and others don't support gather_c
    break;
  }

  /* access: always 0 = sample */
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0));

  std::string FnName = "air.gather_compare_";
  FnName += TexInfo.air_symbol_suffix;
  FnName += ".f32";

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, FunctionType::get(getTextureGatherResultType(Texture), Tys, false), Attrs
  );

  auto Result = CreateTextureCall(Texture, Fn, Ops);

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
    auto Head = builder.GetInsertBlock();
    auto Fn = Head->getParent();
    auto Tail = builder.GetInsertPoint() == Head->end() ? BasicBlock::Create(getContext(), "", Fn)
                                                        : Head->splitBasicBlock(builder.GetInsertPoint());
    if (Head->getTerminatorOrNull())
      Head->getTerminatorOrNull()->eraseFromParent();
    auto Single = BasicBlock::Create(getContext(), "", Fn, Tail);
    auto Multiple = BasicBlock::Create(getContext(), "", Fn, Tail);
    builder.SetInsertPoint(Head);
    builder.CreateCondBr(Texture.SingleSample, Single, Multiple);
    auto Native = Texture;
    Native.SingleSample = nullptr;
    builder.SetInsertPoint(Multiple);
    auto Many = CreateTextureQuery(Native, Handle, Query, Level);
    builder.CreateBr(Tail);
    Native.kind = TexInfo.is_depth ? (TexInfo.is_array ? Texture::depth2d_array : Texture::depth2d)
                                   : (TexInfo.is_array ? Texture::texture2d_array : Texture::texture2d);
    builder.SetInsertPoint(Single);
    auto One =
        Query == Texture::num_samples
            ? builder.CreateSelect(builder.CreateIsNull(Handle), getInt(0), getInt(1))
            : CreateTextureQuery(Native, mullion::air::typed::Cast(builder, Handle, llvm::cast<llvm::TypedPointerType>(getTextureHandleType(Native))->getElementType(), 1), Query, getInt(0));
    builder.CreateBr(Tail);
    builder.SetInsertPoint(Tail, Tail->begin());
    auto Value = builder.CreatePHI(getIntTy(), 2);
    Value->addIncoming(One, Single);
    Value->addIncoming(Many, Multiple);
    return Value;
  }

  static const char *QUERIES[] = {
      "get_width", "get_height", "get_depth", "get_array_size", "get_num_mip_levels", "get_num_samples",
  };

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  switch (Query) {
  case Texture::width:
  case Texture::height:
  case Texture::depth:
    if (TexInfo.is_mipmaped) {
      Tys.push_back(getIntTy());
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

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(getIntTy(), Tys, false), Attrs);

  return CreateTextureCall(Texture, Fn, Ops);
}

std::pair<Value *, Value *>
AIRBuilder::CreateCalculateLOD(const Texture &Texture, Value *Handle, Value *Sampler, Value *Coord) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {2U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {2U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
          {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
          {~0U, Attribute::get(Context, Attribute::AttrKind::Convergent)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}
          
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  Tys.push_back(getSamplerHandleType());
  Ops.push_back(Sampler);

  Tys.push_back(getTextureSampleCoordType(Texture));
  if (options.sampleNaNToZero) {
    Ops.push_back(getNaNToZero(Coord));
  } else {
    Ops.push_back(Coord);
  }

  /* access: always 0 = sample */
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0));

  std::string FnName = "air.calculate_clamped_lod_";
  FnName += TexInfo.air_symbol_suffix;

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(getFloatTy(), Tys, false), Attrs);

  std::string FnUnclampedName = "air.calculate_unclamped_lod_";
  FnUnclampedName += TexInfo.air_symbol_suffix;

  auto FnUnclamped =
      mullion::air::typed::GetOrInsertFunction(*getModule(), FnUnclampedName, FunctionType::get(getFloatTy(), Tys, false), Attrs);

  return {CreateTextureCall(Texture, Fn, Ops), CreateTextureCall(Texture, FnUnclamped, Ops)};
}

CallInst *
AIRBuilder::CreateTextureFence(const Texture &Texture, Value *Handle) {
  assert(Texture.kind <= Texture::last_resource_kind);
  auto &TexInfo = TextureInfo[Texture.kind];

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context,
      {
          {1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
          {~0U, Attribute::get(Context, Attribute::AttrKind::MustProgress)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
          {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
      }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getTextureHandleType(Texture));
  Ops.push_back(Handle);

  std::string FnName = "air.fence_";
  FnName += TexInfo.air_symbol_suffix;

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(getVoidTy(), Tys, false), Attrs);

  return builder.CreateCall(Fn, Ops);
}

Value *
AIRBuilder::CreateGetNumSamples() {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {
                   {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                   {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                   {~0U, llvm::air::ReadNoneAttribute(Context)},
               }
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(0));

  auto Fn =
      mullion::air::typed::GetOrInsertFunction(*getModule(), "air.get_num_samples.i32", FunctionType::get(getIntTy(), Tys, false), Attrs);

  return builder.CreateCall(Fn, Ops);
}

// the sample's offset from the pixel center (mullion.sample_pos, linked from air_samplepos.metal). Metal's own
// get_sample_position fails to compile in pipelines that support indirect command buffers, as Mullion's all do
Value *
AIRBuilder::CreateSamplePos(Value *SampleCount, Value *Index) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, llvm::air::ReadNoneAttribute(Context)}}
  );
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "mullion.sample_pos.i32", FunctionType::get(getFloatTy(2), {getIntTy(), getIntTy()}, false), Attrs
  );
  return builder.CreateCall(Fn, {SampleCount, Index});
}

// a render target sample's offset: the pattern of no samples places every one at the center
Value *
AIRBuilder::CreateRasterizerSamplePos(Value *Index) {
  return CreateSamplePos(CenteredSamples ? getInt(0) : CreateGetNumSamples(), Index);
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
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::Convergent)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(Val->getType());
  Ops.push_back(Val);

  std::string FnName = "air.";
  FnName += YAxis ? "dfdy" : "dfdx";
  FnName += getTypeOverloadSuffix(Val->getType(), Signedness::DontCare);

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(Val->getType(), Tys, false), Attrs);

  return builder.CreateCall(Fn, Ops);
}

CallInst *
AIRBuilder::CreateDiscard() {
  if (Live)
    builder.CreateStore(builder.getFalse(), Live);
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), "air.discard_fragment", FunctionType::get(getVoidTy(), {}, false), Attrs);

  return builder.CreateCall(Fn, {});
}

CallInst *
AIRBuilder::CreateBarrier(MemFlags Flags, bool SimdGroup) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::Convergent)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(uint32_t(Flags)));
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(1)); // always 1 ?

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      SimdGroup ? "air.simdgroup.barrier" : "air.wg.barrier", FunctionType::get(getVoidTy(), Tys, false), Attrs
  );

  return builder.CreateCall(Fn, Ops);
}

CallInst *
AIRBuilder::CreateAtomicFence(MemFlags Flags, ThreadScope Scope, bool Relaxed) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::MustProgress)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(getIntTy());
  Ops.push_back(getInt(uint32_t(Flags)));
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(Relaxed ? 0 : 5));
  Tys.push_back(getIntTy());
  Ops.push_back(getInt(uint32_t(Scope)));

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), "air.atomic.fence", FunctionType::get(getVoidTy(), Tys, false), Attrs);

  return builder.CreateCall(Fn, Ops);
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
  if (options.defuseFma) {
    return builder.CreateFAdd(builder.CreateFMul(X, Y), Z);
  }
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(X->getType());
  Ops.push_back(X);
  Tys.push_back(Y->getType());
  Ops.push_back(Y);
  Tys.push_back(Z->getType());
  Ops.push_back(Z);

  std::string FnName = "air.fma";
  FnName += getTypeOverloadSuffix(X->getType());

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(X->getType(), Tys, false), Attrs);

  return builder.CreateCall(Fn, Ops);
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(LHS->getType());
  Ops.push_back(LHS);
  Tys.push_back(RHS->getType());
  Ops.push_back(RHS);

  std::string FnName = "air.dot";
  FnName += getTypeOverloadSuffix(LHS->getType());

  auto Fn =
      mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(LHS->getType()->getScalarType(), Tys, false), Attrs);

  return builder.CreateCall(Fn, Ops);
}

Value *
AIRBuilder::CreateCountZero(Value *Val, bool TrailingZero) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  SmallVector<Value *> Ops;
  SmallVector<Type *> Tys;

  Tys.push_back(Val->getType());
  Ops.push_back(Val);
  Tys.push_back(getBoolTy());
  Ops.push_back(getBool(false));

  std::string FnName = "air.";
  FnName += TrailingZero ? "ctz" : "clz";
  FnName += getTypeOverloadSuffix(Val->getType());

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(Val->getType(), Tys, false), Attrs);

  return builder.CreateCall(Fn, Ops);
}

Value *
AIRBuilder::CreateConvertToFloat(Value *Val, Signedness SrcSign) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  Type *TySrc = Val->getType();
  Type *TyDst = isa<FixedVectorType>(TySrc) ? getFloatTy(cast<FixedVectorType>(TySrc)->getNumElements()) : getFloatTy();

  std::string FnName = "air.convert";
  FnName += getTypeOverloadSuffix(TyDst, Signedness::Signed);
  FnName += getTypeOverloadSuffix(TySrc, SrcSign);

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(TyDst, {TySrc}, false), Attrs);

  return builder.CreateCall(Fn, {Val});
}

Value *
AIRBuilder::CreateConvertToHalf(Value *Val, Signedness SrcSign) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  Type *TySrc = Val->getType();
  Type *TyDst = isa<FixedVectorType>(TySrc) ? getHalfTy(cast<FixedVectorType>(TySrc)->getNumElements()) : getHalfTy();

  std::string FnName = "air.convert";
  FnName += getTypeOverloadSuffix(TyDst, Signedness::Signed);
  FnName += getTypeOverloadSuffix(TySrc, SrcSign);

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(TyDst, {TySrc}, false), Attrs);

  return builder.CreateCall(Fn, {Val});
}

Value *
AIRBuilder::CreateConvertToInteger(Value *Val, Signedness Sign, uint32_t Bits) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, llvm::air::ReadNoneAttribute(Context)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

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
  // D3DMetal). so the conversion only ever sees a value inside the range, and the range's ends and the NaN are chosen
  // here: the first values past each end, which a float holds exactly
  bool Signed = Sign == Signedness::Signed;
  auto Above = ConstantFP::get(TySrc, std::ldexp(1.0, Signed ? Bits - 1 : Bits));
  auto Below = ConstantFP::get(TySrc, Signed ? -std::ldexp(1.0, Bits - 1) : 0.0);
  auto Inside = builder.CreateAnd(builder.CreateFCmpOGT(Val, Below), builder.CreateFCmpOLT(Val, Above));
  Value *Converted = builder.CreateCall(Fn, {builder.CreateSelect(Inside, Val, Constant::getNullValue(TySrc))});
  auto Most = ConstantInt::get(TyDst, Signed ? APInt::getSignedMaxValue(Bits) : APInt::getMaxValue(Bits));
  auto Least = ConstantInt::get(TyDst, Signed ? APInt::getSignedMinValue(Bits) : APInt::getMinValue(Bits));
  Converted = builder.CreateSelect(builder.CreateFCmpOGE(Val, Above), Most, Converted);
  Converted = builder.CreateSelect(builder.CreateFCmpOLE(Val, Below), Least, Converted);
  return builder.CreateSelect(builder.CreateFCmpUNO(Val, Val), Constant::getNullValue(TyDst), Converted);
}

CallInst *
AIRBuilder::CreateDeviceCoherentLoad(Type *Ty, Value *Ptr) {
  auto &Context = getContext();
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
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))},
                
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoFree)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoSync)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  Type *TyPtr = mullion::air::typed::Pointer(Ty, Ptr->getType()->getPointerAddressSpace());

  std::string FnName = "air.load.device_coherent";
  FnName += getTypeOverloadSuffix(Ty, Signedness::DontCare);
  FnName += getTypeOverloadSuffix(TyPtr, Signedness::DontCare);

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(Ty, {TyPtr}, false), Attrs);

  return builder.CreateCall(Fn, {Ptr});
}

CallInst *
AIRBuilder::CreateDeviceCoherentStore(Value *Val, Value *Ptr) {
  if (DiscardWrites)
    return nullptr;
  auto &Context = getContext();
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
  auto Attrs = AttributeList::get(
      Context, {{2U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {2U, Attribute::get(Context, Attribute::AttrKind::WriteOnly)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoFree)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoSync)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  Type *Ty = Val->getType();
  Type *TyPtr = mullion::air::typed::Pointer(Ty, Ptr->getType()->getPointerAddressSpace());

  std::string FnName = "air.store.device_coherent";
  FnName += getTypeOverloadSuffix(Ty, Signedness::DontCare);
  FnName += getTypeOverloadSuffix(TyPtr, Signedness::DontCare);

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, FunctionType::get(getVoidTy(), {Ty, TyPtr}, false), Attrs);

  return builder.CreateCall(Fn, {Val, Ptr});
}

Value *
AIRBuilder::CreateInterpolateAtCenter(Value *Interpoant, bool Perspective) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))}
                }
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      Perspective ? "air.interpolate_center_perspective.f32" : "air.interpolate_center_no_perspective.f32",
      FunctionType::get(getFloatTy(), {getInterpolantType()}, false), Attrs
  );

  return builder.CreateCall(Fn, {Interpoant});
}

Value *
AIRBuilder::CreateInterpolateAtCentroid(Value *Interpoant, bool Perspective) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))}
                }
  );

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
  auto at = ForcedSamples ? CreateSamplePos(getInt(ForcedSamples), first) : CreateRasterizerSamplePos(first);
  return builder.CreateSelect(center, ConstantAggregateZero::get(getFloatTy(2)), at);
}

Value *
AIRBuilder::CreateInterpolateAtSample(Value *Interpoant, Value *SampleIndex, bool Perspective) {
  if (ForcedSamples)
    return CreateInterpolateAtOffset(Interpoant, CreateSamplePos(getInt(ForcedSamples), SampleIndex), Perspective);
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      Perspective ? "air.interpolate_sample_perspective.f32" : "air.interpolate_sample_no_perspective.f32",
      FunctionType::get(getFloatTy(), {getInterpolantType(), getIntTy()}, false), Attrs
  );

  return builder.CreateCall(Fn, {Interpoant, SampleIndex});
}

Value *
AIRBuilder::CreateInterpolateAtOffset(Value *Interpoant, Value *Offset, bool Perspective) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))}
                }
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      Perspective ? "air.interpolate_offset_perspective.f32" : "air.interpolate_offset_no_perspective.f32",
      FunctionType::get(getFloatTy(), {getInterpolantType(), getFloatTy(2)}, false), Attrs
  );

  return builder.CreateCall(Fn, {Interpoant, Offset});
}

Value *
AIRBuilder::CreateGetVertexValue(Value *VertexValue, Type *Ty, Value *Index) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {1U, Attribute::get(Context, Attribute::AttrKind::ReadOnly)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::Ref))}
                }
  );
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.get_vertex_value" +
          getTypeOverloadSuffix(Ty, Ty->isFloatingPointTy() ? Signedness::DontCare : Signedness::Unsigned),
      FunctionType::get(Ty, {VertexValue->getType(), getIntTy()}, false), Attrs
  );
  return builder.CreateCall(Fn, {VertexValue, Index});
}

CallInst *
AIRBuilder::CreateSetMeshProperties(Value *GridSizeVec3) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))},
                {~0U, Attribute::get(Context, Attribute::AttrKind::MustProgress)}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_threadgroups_per_grid_mesh_properties",
      FunctionType::get(getVoidTy(), {getMeshGridPropsType(), getIntTy(3)}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshGridProps(), GridSizeVec3});
}

CallInst *
AIRBuilder::CreateSetMeshRenderTargetArrayIndex(Value *Vertex, Value *ArrayIndex) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_render_target_array_index_mesh.i32",
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), Vertex, ArrayIndex});
}

CallInst *
AIRBuilder::CreateSetMeshViewportArrayIndex(Value *Vertex, Value *ArrayIndex) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_viewport_array_index_mesh.i32",
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), Vertex, ArrayIndex});
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveID(Value *Primitive, Value *ID) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_primitive_id_mesh", FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy()}, false),
      Attrs
  );
  return builder.CreateCall(Fn, {getMeshHandle(), Primitive, ID});
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveCulled(Value *Primitive, Value *Culled) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_primitive_culled_mesh",
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), Type::getInt1Ty(Context)}, false), Attrs
  );
  return builder.CreateCall(Fn, {getMeshHandle(), Primitive, Culled});
}

CallInst *
AIRBuilder::CreateSetMeshPosition(Value *Vertex, Value *Position) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_position_mesh", FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getFloatTy(4)}, false),
      Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), Vertex, SanitizePosition(Position)});
}

CallInst *
AIRBuilder::CreateSetMeshClipDistance(Value *Vertex, Value *Index, Value *Value) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_clip_distance_mesh",
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy(), getFloatTy()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), Index, Vertex, Value});
}

CallInst *
AIRBuilder::CreateSetMeshVertexData(Value *Vertex, Value *DataIndex, Value *DataValue) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  std::string FnName = "air.set_vertex_data_mesh";
  FnName += getTypeOverloadSuffix(DataValue->getType());

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName,
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy(), DataValue->getType()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), DataIndex, Vertex, DataValue});
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveData(Value *Primitive, Value *DataIndex, Value *DataValue) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  std::string FnName = "air.set_primitive_data_mesh";
  FnName += getTypeOverloadSuffix(DataValue->getType());

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName,
      FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getIntTy(), DataValue->getType()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), DataIndex, Primitive, DataValue});
}

CallInst *
AIRBuilder::CreateSetMeshIndex(Value *Index, Value *Vertex) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_index_mesh", FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getByteTy()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), Index, builder.CreateZExtOrTrunc(Vertex, getByteTy())});
}

CallInst *
AIRBuilder::CreateSetMeshPrimitiveCount(Value *Count) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      "air.set_primitive_count_mesh", FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), Count});
}

CallInst *
AIRBuilder::CreateSetMeshPointSize(Value *Vertex, Value *Size) {
  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::argMemOnly(ModRefInfo::ModRef))}}
  );

  std::string FnName = "air.set_point_size_mesh";

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, FunctionType::get(getVoidTy(), {getMeshHandleType(), getIntTy(), getFloatTy()}, false), Attrs
  );

  return builder.CreateCall(Fn, {getMeshHandle(), Vertex, Size});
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, llvm::air::ReadNoneAttribute(Context)}}
  );
  auto OperandType = Operand->getType();

  std::string FnName = "air.";
  if (FastVariant)
    FnName += "fast_";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType);
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, llvm::FunctionType::get(OperandType, {OperandType}, false), Attrs);
  return builder.CreateCall(Fn, {Operand});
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, llvm::air::ReadNoneAttribute(Context)}}
  );
  auto OperandType = LHS->getType();

  std::string FnName = "air.";
  if (FastVariant)
    FnName += "fast_";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType);
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, llvm::FunctionType::get(OperandType, {OperandType, OperandType}, false), Attrs
  );
  return builder.CreateCall(Fn, {LHS, RHS});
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, llvm::air::ReadNoneAttribute(Context)}}
  );
  auto OperandType = Operand->getType();

  std::string FnName = "air.";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType);
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), FnName, llvm::FunctionType::get(OperandType, {OperandType}, false), Attrs);
  return builder.CreateCall(Fn, {Operand});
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

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)},
                {~0U, llvm::air::ReadNoneAttribute(Context)}}
  );
  auto OperandType = LHS->getType();

  std::string FnName = "air.";
  FnName += FnNames[Op];
  FnName += getTypeOverloadSuffix(OperandType, Signed ? Signedness::Signed : Signedness::Unsigned);
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, llvm::FunctionType::get(OperandType, {OperandType, OperandType}, false), Attrs
  );
  return builder.CreateCall(Fn, {LHS, RHS});
}

Value *
AIRBuilder::CreateAtomicRMW(AtomicRMWInst::BinOp Op, Value *Ptr, Value *Val) {
  std::string FnName = "air.atomic.";
  auto TyIR = dyn_cast<PointerType>(Ptr->getType());
  if (!TyIR) {
    debug << "invalid operation: atomicrmw: not a pointer.\n";
    return nullptr; // TODO
  }
  // the atomic is of the value's type, at a pointer to it
  auto TyPtr = cast<TypedPointerType>(mullion::air::typed::Pointer(Val->getType(), TyIR->getAddressSpace()));
  // the atomic's thread scope, as Metal's compiler writes it for memory of each address space
  Value *Scope = nullptr;
  switch (TyPtr->getAddressSpace()) {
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
  auto TyOp = TyPtr->getElementType();
  FnName += getTypeOverloadSuffix(TyOp, Sign);

  auto &Context = getContext();
  auto Attrs = AttributeList::get(
      Context, {{1U, Attribute::getWithCaptureInfo(Context, CaptureInfo::none())},
                {~0U, Attribute::get(Context, Attribute::AttrKind::NoUnwind)},
                {~0U, Attribute::get(Context, Attribute::AttrKind::WillReturn)}}
  );

  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      FnName, llvm::FunctionType::get(TyOp, {TyPtr, TyOp, getIntTy(), getIntTy(), getBoolTy()}, false), Attrs
  );
  return builder.CreateCall(Fn, {Ptr, Val, getInt(0), Scope, getBool(true)});
}

void
AIRBuilder::CreateAtomicMinMax64(bool Max, Value *Ptr, Value *Val) {
  if (DiscardWrites)
    return;
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(), 
      Max ? "air.atomic.global.max.u.i64" : "air.atomic.global.min.u.i64",
      llvm::FunctionType::get(
          builder.getVoidTy(), {mullion::air::typed::Pointer(Val->getType(), Ptr->getType()->getPointerAddressSpace()), Val->getType(), getIntTy(), getIntTy(), getBoolTy()}, false
      )
  );
  builder.CreateCall(Fn, {Ptr, Val, getInt(0), getInt(2), getBool(true)});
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
  Ops.push_back(builder.CreateInsertElement(
      Constant::getNullValue(FixedVectorType::get(builder.getInt64Ty(), 4)), Val, (uint64_t)0
  ));
  Ops.push_back(getInt(0)); // memory order relaxed
  Ops.push_back(getInt(Texture.memory_access));
  // the handle is typed as the texture it is, as the other texture calls': with opaque pointers its IR type says only
  // `ptr addrspace(1)`, which Metal does not take as a texture
  SmallVector<Type *> Tys{getTextureHandleType(Texture.kind)};
  for (auto Op : ArrayRef(Ops).drop_front())
    Tys.push_back(Op->getType());
  auto Fn = mullion::air::typed::GetOrInsertFunction(*getModule(),
      std::string("air.atomic_") + (Max ? "max" : "min") + "_explicit_" + TexInfo.air_symbol_suffix + ".u.v4i64",
      FunctionType::get(builder.getVoidTy(), Tys, false)
  );
  builder.CreateCall(Fn, Ops);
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
  auto Scale = builder.CreateLoad(getFloatTy(), RasterScale);
  for (unsigned i = 0; i < 2; i++)
    Pos = builder.CreateInsertElement(Pos, builder.CreateFMul(builder.CreateExtractElement(Pos, i), Scale), i);
  return Pos;
}

} // namespace llvm::air