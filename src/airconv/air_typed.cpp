#include "air_typed.hpp"
#include "llvm/IR/Module.h"
#include "llvm/IR/TypedPointerType.h"
#include <cassert>

using namespace llvm;

namespace mullion::air::typed {

// the CLI can enter a second context while reading a DXIL shader.
static thread_local Scope *Active;

Scope::Scope(LLVMContext &Context) : Context(Context), Previous(Active) {
  Active = this;
}

Scope::~Scope() {
  assert(Active == this);
  Active = Previous;
}

static Scope &
Of([[maybe_unused]] LLVMContext &Context) {
  assert(Active && &Active->Context == &Context);
  return *Active;
}

Type *
Pointer(Type *Pointee, unsigned AddressSpace) {
  return TypedPointerType::get(Pointee, AddressSpace);
}

bool
IsTyped(Type *T) {
  if (isa<TypedPointerType>(T))
    return true;
  if (auto S = dyn_cast<StructType>(T))
    return !S->hasName() && !S->isOpaque() && any_of(S->elements(), IsTyped);
  if (auto A = dyn_cast<ArrayType>(T))
    return IsTyped(A->getElementType());
  if (auto V = dyn_cast<VectorType>(T))
    return IsTyped(V->getElementType());
  if (auto F = dyn_cast<FunctionType>(T))
    return IsTyped(F->getReturnType()) || any_of(F->params(), IsTyped);
  return false;
}

Type *
Lower(Type *T) {
  auto &R = Of(T->getContext());
  if (auto Found = R.Lowered.find(T); Found != R.Lowered.end())
    return Found->second;
  Type *Result = T;
  if (auto P = dyn_cast<TypedPointerType>(T))
    Result = PointerType::get(T->getContext(), P->getAddressSpace());
  else if (auto S = dyn_cast<StructType>(T)) {
    if (auto Owner = R.Owners.find(S); Owner != R.Owners.end())
      Result = Owner->second;
    else if (S->isLiteral()) {
      SmallVector<Type *, 8> Fields;
      for (auto Field : S->elements())
        Fields.push_back(Lower(Field));
      Result = StructType::get(T->getContext(), Fields, S->isPacked());
    }
  } else if (auto A = dyn_cast<ArrayType>(T))
    Result = ArrayType::get(Lower(A->getElementType()), A->getNumElements());
  else if (auto V = dyn_cast<VectorType>(T))
    Result = VectorType::get(Lower(V->getElementType()), V->getElementCount());
  else if (auto F = dyn_cast<FunctionType>(T)) {
    SmallVector<Type *, 8> Params;
    for (auto Param : F->params())
      Params.push_back(Lower(Param));
    Result = FunctionType::get(Lower(F->getReturnType()), Params, F->isVarArg());
  }
  R.Lowered[T] = Result;
  return Result;
}

StructType *
CreateStruct(LLVMContext &Context, ArrayRef<Type *> Fields, StringRef Name, bool Packed) {
  SmallVector<Type *, 16> IR;
  for (auto Field : Fields)
    IR.push_back(Lower(Field));
  auto Struct = StructType::create(Context, IR, Name, Packed);
  if (any_of(Fields, IsTyped)) {
    // an identified struct without a name: unique to this one, and named as it is when written
    auto Body = StructType::create(Context);
    Body->setBody(Fields, Packed);
    auto &R = Of(Context);
    R.Bodies[Struct] = Body;
    R.Owners[Body] = Struct;
  }
  return Struct;
}

Type *
Typed(Type *T) {
  auto &R = Of(T->getContext());
  if (auto S = dyn_cast<StructType>(T)) {
    if (auto Body = R.Bodies.find(S); Body != R.Bodies.end())
      return Body->second;
    return T;
  }
  if (auto A = dyn_cast<ArrayType>(T)) {
    auto Element = Typed(A->getElementType());
    return Element == A->getElementType() ? T : ArrayType::get(Element, A->getNumElements());
  }
  return T;
}

StructType *
TypedOwner(Type *Body) {
  auto S = dyn_cast<StructType>(Body);
  if (!S)
    return nullptr;
  auto &R = Of(Body->getContext());
  auto Found = R.Owners.find(S);
  return Found == R.Owners.end() ? nullptr : Found->second;
}

Function *
CreateFunction(FunctionType *Type, GlobalValue::LinkageTypes Linkage, const Twine &Name, Module *M) {
  auto F = Function::Create(cast<FunctionType>(Lower(Type)), Linkage, Name, M);
  if (IsTyped(Type))
    Of(F->getContext()).Signatures[F] = Type;
  return F;
}

Function *
CreateFunction(FunctionType *Type, GlobalValue::LinkageTypes Linkage, const Twine &Name, Module &M) {
  return CreateFunction(Type, Linkage, Name, &M);
}

FunctionCallee
GetOrInsertFunction(Module &M, StringRef Name, FunctionType *Type, AttributeList Attributes) {
  auto Callee = M.getOrInsertFunction(Name, cast<FunctionType>(Lower(Type)), Attributes);
  if (auto F = dyn_cast<Function>(Callee.getCallee()); F && IsTyped(Type))
    Of(F->getContext()).Signatures.try_emplace(F, Type);
  return Callee;
}

FunctionType *
Signature(const Function *F) {
  auto &R = Of(F->getContext());
  auto Found = R.Signatures.find(F);
  return Found == R.Signatures.end() ? nullptr : Found->second;
}
} // namespace mullion::air::typed
