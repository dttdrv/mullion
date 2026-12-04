#include "air_typed.hpp"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/TypedPointerType.h"
#include "llvm/Support/ErrorHandling.h"
#include <mutex>
#include <unordered_map>

using namespace llvm;

namespace mullion::air::typed {

namespace {

struct Registry {
  // an IR struct and its typed body, both ways
  DenseMap<StructType *, StructType *> Bodies, Owners;
  DenseMap<const Function *, FunctionType *> Signatures;
  DenseMap<const Value *, Type *> Pointees;
  // what Lower made of each type
  DenseMap<Type *, Type *> Lowered;
};

std::mutex Lock;
std::unordered_map<const LLVMContext *, Registry> Registries;

// the registry of `Context`: each conversion's context is used by one thread, and only Scope adds or removes one
Registry &
Of(LLVMContext &Context) {
  std::lock_guard<std::mutex> Guard(Lock);
  return Registries[&Context];
}

} // namespace

Scope::Scope(LLVMContext &Context) : Context(Context) { Of(Context); }

Scope::~Scope() {
  std::lock_guard<std::mutex> Guard(Lock);
  Registries.erase(&Context);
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
    SetSignature(F, Type);
  return F;
}

Function *
CreateFunction(FunctionType *Type, GlobalValue::LinkageTypes Linkage, const Twine &Name, Module &M) {
  return CreateFunction(Type, Linkage, Name, &M);
}

FunctionCallee
GetOrInsertFunction(Module &M, StringRef Name, FunctionType *Type, AttributeList Attributes) {
  auto Callee = M.getOrInsertFunction(Name, cast<FunctionType>(Lower(Type)), Attributes);
  if (auto F = dyn_cast<Function>(Callee.getCallee()); F && IsTyped(Type) && !Signature(F))
    SetSignature(F, Type);
  return Callee;
}

FunctionType *
Signature(const Function *F) {
  auto &R = Of(F->getContext());
  auto Found = R.Signatures.find(F);
  return Found == R.Signatures.end() ? nullptr : Found->second;
}

void
SetSignature(Function *F, FunctionType *Type) {
  Of(F->getContext()).Signatures[F] = Type;
}

void
SetPointee(Value *V, Type *Pointee) {
  Of(V->getContext()).Pointees[V] = Pointee;
}

Value *
Cast(IRBuilderBase &Builder, Value *V, Type *To, unsigned AddressSpace) {
  auto IR = PointerType::get(V->getContext(), AddressSpace);
  Instruction *Result;
  if (V->getType()->getPointerAddressSpace() == AddressSpace)
    Result = new BitCastInst(V, IR);
  else
    Result = new AddrSpaceCastInst(V, IR);
  Builder.Insert(Result);
  SetPointee(Result, Typed(To));
  return Result;
}

Type *
ResultElement(const GEPOperator *GEP) {
  Type *T = Typed(GEP->getSourceElementType());
  for (unsigned i = 2; i < GEP->getNumOperands(); i++) {
    if (auto S = dyn_cast<StructType>(T)) {
      auto Index = dyn_cast<ConstantInt>(GEP->getOperand(i));
      if (!Index)
        return Typed(GEP->getResultElementType());
      T = Typed(S->getElementType(Index->getZExtValue()));
    } else if (auto A = dyn_cast<ArrayType>(T))
      T = Typed(A->getElementType());
    else if (auto V = dyn_cast<VectorType>(T))
      T = V->getElementType();
    else
      return Typed(GEP->getResultElementType());
  }
  return T;
}

Type *
Pointee(const Value *V) {
  auto &R = Of(V->getContext());
  if (auto Found = R.Pointees.find(V); Found != R.Pointees.end())
    return Found->second;
  if (auto Alloca = dyn_cast<AllocaInst>(V))
    return Typed(Alloca->getAllocatedType());
  if (auto Global = dyn_cast<GlobalVariable>(V))
    return Typed(Global->getValueType());
  if (auto GEP = dyn_cast<GEPOperator>(V))
    return ResultElement(GEP);
  if (auto Argument = dyn_cast<llvm::Argument>(V)) {
    if (auto Type = Signature(Argument->getParent()))
      if (auto Pointer = dyn_cast<TypedPointerType>(Type->getParamType(Argument->getArgNo())))
        return Pointer->getElementType();
    return nullptr;
  }
  if (auto Load = dyn_cast<LoadInst>(V)) {
    // a pointer loaded from a typed struct's field
    if (auto GEP = dyn_cast<GEPOperator>(Load->getPointerOperand()))
      if (auto Pointer = dyn_cast<TypedPointerType>(ResultElement(GEP)))
        return Pointer->getElementType();
    return nullptr;
  }
  if (auto Cast = dyn_cast<Operator>(V);
      Cast && (Cast->getOpcode() == Instruction::BitCast || Cast->getOpcode() == Instruction::AddrSpaceCast))
    return Pointee(Cast->getOperand(0));
  return nullptr;
}

Type *
PointeeIR(const Value *V) {
  if (auto Type = Pointee(V))
    return Lower(Type);
  std::string Name;
  raw_string_ostream OS(Name);
  V->printAsOperand(OS, true);
  report_fatal_error(Twine("airconv: what the pointer ") + OS.str() + " points to is not known");
}

} // namespace mullion::air::typed
