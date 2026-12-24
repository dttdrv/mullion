#include "AIRTyping.h"
#include "../air_typed.hpp"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/TypedPointerType.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace mullion::air::bitcode {

namespace {

[[noreturn]] void
fail(const Twine &What, const Value *V = nullptr) {
  std::string S;
  raw_string_ostream OS(S);
  OS << "airconv: AIR bitcode: " << What;
  if (V) {
    OS << ": ";
    V->print(OS);
  }
  report_fatal_error(Twine(OS.str()));
}

// each constant expression an instruction uses becomes an instruction of its own, before it (a phi's, at the end of
// the block it comes from), so that its pointers are typed as an instruction's are
void
expandConstantExpressions(Function &F) {
  SmallVector<Instruction *, 64> Work;
  for (auto &I : instructions(F))
    Work.push_back(&I);
  while (!Work.empty()) {
    auto I = Work.pop_back_val();
    for (auto &U : I->operands()) {
      auto CE = dyn_cast<ConstantExpr>(U.get());
      if (!CE)
        continue;
      auto Expanded = CE->getAsInstruction();
      if (auto Phi = dyn_cast<PHINode>(I))
        Expanded->insertBefore(Phi->getIncomingBlock(U)->getTerminatorOrNull()->getIterator());
      else
        Expanded->insertBefore(I->getIterator());
      U.set(Expanded);
      Work.push_back(Expanded);
    }
  }
}

} // namespace

bool
Typing::hasPointer(Type *T) {
  if (T->isPointerTy())
    return true;
  if (auto S = dyn_cast<StructType>(T))
    return S->isLiteral() && any_of(S->elements(), hasPointer);
  if (auto A = dyn_cast<ArrayType>(T))
    return hasPointer(A->getElementType());
  if (auto V = dyn_cast<VectorType>(T))
    return hasPointer(V->getElementType());
  if (auto F = dyn_cast<FunctionType>(T))
    return hasPointer(F->getReturnType()) || any_of(F->params(), hasPointer);
  return false;
}

Type *
Typing::pointee(Type *T) {
  if (auto P = dyn_cast_or_null<TypedPointerType>(T))
    return P->getElementType();
  return nullptr;
}

Type *
Typing::typed(Type *T) const {
  if (auto Found = Typed.find(T); Found != Typed.end())
    return Found->second;
  Type *Result = T;
  auto &C = T->getContext();
  if (auto P = dyn_cast<PointerType>(T))
    Result = TypedPointerType::get(Type::getInt8Ty(C), P->getAddressSpace());
  else if (auto P = dyn_cast<TypedPointerType>(T))
    Result = TypedPointerType::get(typed(P->getElementType()), P->getAddressSpace());
  else if (auto S = dyn_cast<StructType>(T)) {
    if (auto Owner = typed::TypedOwner(S))
      Result = Owner;
    else if (S->isLiteral()) {
      SmallVector<Type *, 8> Elements;
      for (auto E : S->elements())
        Elements.push_back(typed(E));
      Result = StructType::get(C, Elements, S->isPacked());
    }
  } else if (auto A = dyn_cast<ArrayType>(T))
    Result = ArrayType::get(typed(A->getElementType()), A->getNumElements());
  else if (auto V = dyn_cast<VectorType>(T)) {
    if (V->getElementType()->isPointerTy())
      fail("a vector of pointers");
  } else if (auto F = dyn_cast<FunctionType>(T)) {
    SmallVector<Type *, 8> Params;
    for (auto P : F->params())
      Params.push_back(typed(P));
    Result = FunctionType::get(typed(F->getReturnType()), Params, F->isVarArg());
  }
  Typed[T] = Result;
  return Result;
}

Type *
Typing::ir(Type *T) const {
  auto &C = T->getContext();
  if (auto P = dyn_cast<TypedPointerType>(T))
    return PointerType::get(C, P->getAddressSpace());
  if (auto S = dyn_cast<StructType>(T)) {
    if (auto Owner = typed::TypedOwner(S))
      return Owner;
    if (!S->isLiteral())
      return S;
    SmallVector<Type *, 8> Elements;
    for (auto E : S->elements())
      Elements.push_back(ir(E));
    return StructType::get(C, Elements, S->isPacked());
  }
  if (auto A = dyn_cast<ArrayType>(T))
    return ArrayType::get(ir(A->getElementType()), A->getNumElements());
  if (auto F = dyn_cast<FunctionType>(T)) {
    SmallVector<Type *, 8> Params;
    for (auto P : F->params())
      Params.push_back(ir(P));
    return FunctionType::get(ir(F->getReturnType()), Params, F->isVarArg());
  }
  return T;
}

ArrayRef<Type *>
Typing::body(StructType *S) const {
  auto Found = Bodies.find(S);
  if (Found != Bodies.end())
    return Found->second;
  SmallVector<Type *, 8> Elements;
  auto Typed = dyn_cast<StructType>(typed::Typed(S));
  for (auto E : (Typed && Typed != S && !Typed->isOpaque() ? Typed : S)->elements())
    Elements.push_back(typed(E));
  return Bodies[S] = std::move(Elements);
}

Type *
Typing::of(const Value *V) const {
  if (auto Found = Types.find(V); Found != Types.end())
    return Found->second;
  return typed(V->getType());
}

FunctionType *
Typing::function(const Function *F) const {
  if (auto Found = Functions.find(F); Found != Functions.end())
    return Found->second;
  return cast<FunctionType>(typed(F->getFunctionType()));
}

namespace {
// two IR types the same but for which of two structs of one body each names, as one module's and the linked library's
// { <2 x float>, i8, i8 }: LLVM 15's linker made them one type, LLVM 23's leaves a call of the one through the other
bool
alike(Type *A, Type *B) {
  if (A == B)
    return true;
  if (A->getTypeID() != B->getTypeID() || A->getNumContainedTypes() != B->getNumContainedTypes())
    return false;
  if (auto SA = dyn_cast<StructType>(A)) {
    auto SB = cast<StructType>(B);
    if (SA->isOpaque() || SB->isOpaque() || SA->isPacked() != SB->isPacked())
      return false;
  } else if (auto VA = dyn_cast<VectorType>(A)) {
    if (VA->getElementCount() != cast<VectorType>(B)->getElementCount())
      return false;
  } else if (auto AA = dyn_cast<ArrayType>(A)) {
    if (AA->getNumElements() != cast<ArrayType>(B)->getNumElements())
      return false;
  } else if (auto FA = dyn_cast<FunctionType>(A)) {
    if (FA->isVarArg() != cast<FunctionType>(B)->isVarArg())
      return false;
  } else if (A->isIntegerTy() || A->isPointerTy()) {
    return false; // another width or address space
  } else if (!A->getNumContainedTypes()) {
    return false;
  }
  for (unsigned i = 0; i < A->getNumContainedTypes(); i++)
    if (!alike(A->getContainedType(i), B->getContainedType(i)))
      return false;
  return true;
}
} // namespace

FunctionType *
Typing::call(const CallBase *CB) const {
  // (getCalledFunction is null where the call's type is not the function's own)
  if (auto F = dyn_cast<Function>(CB->getCalledOperand()); F && alike(F->getFunctionType(), CB->getFunctionType()))
    return function(F);
  return cast<FunctionType>(typed(CB->getFunctionType()));
}

Type *
Typing::source(const GetElementPtrInst *GEP) const {
  if (auto Found = Sources.find(GEP); Found != Sources.end())
    return Found->second;
  return typed(GEP->getSourceElementType());
}

Type *
Typing::walk(Type *T, const GetElementPtrInst *GEP) const {
  for (unsigned i = 2; i < GEP->getNumOperands(); i++) {
    if (auto S = dyn_cast<StructType>(T)) {
      auto Index = cast<ConstantInt>(GEP->getOperand(i))->getZExtValue();
      T = S->isLiteral() ? S->getElementType(Index) : body(S)[Index];
    } else if (auto A = dyn_cast<ArrayType>(T))
      T = A->getElementType();
    else if (auto V = dyn_cast<VectorType>(T))
      T = V->getElementType();
    else
      fail("a GEP indexes past its type", GEP);
  }
  return T;
}

Type *
Typing::demand(const Use &U) const {
  auto User = cast<Instruction>(U.getUser());
  auto N = U.getOperandNo();
  auto PointerTo = [&](Type *T) -> Type * { return TypedPointerType::get(T, U->getType()->getPointerAddressSpace()); };
  if (auto Load = dyn_cast<LoadInst>(User))
    return PointerTo(of(Load));
  if (auto Store = dyn_cast<StoreInst>(User))
    return N == Store->getPointerOperandIndex() ? PointerTo(of(Store->getValueOperand())) : nullptr;
  if (auto GEP = dyn_cast<GetElementPtrInst>(User))
    return N == 0 ? PointerTo(source(GEP)) : nullptr;
  if (auto CB = dyn_cast<CallBase>(User)) {
    if (CB->isArgOperand(&U))
      return call(CB)->getParamType(CB->getArgOperandNo(&U));
    if (CB->isCallee(&U) && !CB->getCalledFunction())
      return PointerTo(call(CB));
    return nullptr;
  }
  if (isa<ReturnInst>(User))
    return function(User->getFunction())->getReturnType();
  if (isa<PHINode>(User))
    return of(User);
  if (isa<SelectInst>(User))
    return N == 0 ? nullptr : of(User);
  if (isa<ICmpInst>(User))
    return N == 1 ? of(User->getOperand(0)) : nullptr;
  if (auto RMW = dyn_cast<AtomicRMWInst>(User))
    return N == RMW->getPointerOperandIndex() ? PointerTo(of(RMW->getValOperand())) : nullptr;
  if (auto CmpXchg = dyn_cast<AtomicCmpXchgInst>(User))
    return N == CmpXchg->getPointerOperandIndex() ? PointerTo(of(CmpXchg->getCompareOperand())) : nullptr;
  if (auto Insert = dyn_cast<InsertValueInst>(User)) {
    if (N == 0)
      return of(Insert);
    Type *T = of(Insert);
    for (auto Index : Insert->indices())
      T = isa<StructType>(T) ? (cast<StructType>(T)->isLiteral() ? cast<StructType>(T)->getElementType(Index)
                                                                 : body(cast<StructType>(T))[Index])
                             : cast<ArrayType>(T)->getElementType();
    return T;
  }
  return nullptr;
}

Type *
Typing::wanted(const Value *V) const {
  // what a call, a return or a store of a typed value wants decides; else what a load or a GEP reads there
  Type *Weak = nullptr;
  for (auto &U : V->uses()) {
    auto User = cast<Instruction>(U.getUser());
    if (isa<CallBase>(User) || isa<ReturnInst>(User)) {
      if (auto D = demand(U))
        return D;
    } else if (auto Store = dyn_cast<StoreInst>(User);
               Store && U.getOperandNo() == Store->getPointerOperandIndex() &&
               (!hasPointer(Store->getValueOperand()->getType()) || Types.count(Store->getValueOperand()))) {
      return demand(U);
    } else if (!Weak && (isa<GetElementPtrInst>(User) || isa<LoadInst>(User)) && U.getOperandNo() == 0 &&
               !hasPointer(User->getType())) {
      Weak = demand(U);
    }
  }
  return Weak;
}

void
Typing::typeFunction(Function &F) {
  auto FT = function(&F);
  for (auto &A : F.args())
    if (hasPointer(A.getType()))
      Types[&A] = FT->getParamType(A.getArgNo());

  SmallVector<BasicBlock *, 32> Order;
  SmallPtrSet<BasicBlock *, 32> Seen;
  for (auto BB : ReversePostOrderTraversal<Function *>(&F))
    Order.push_back(BB), Seen.insert(BB);
  for (auto &BB : F)
    if (!Seen.count(&BB))
      Order.push_back(&BB);

  for (auto BB : Order)
    for (auto &I : *BB) {
      if (auto GEP = dyn_cast<GetElementPtrInst>(&I)) {
        if (GEP->getType()->isVectorTy())
          fail("a vector GEP", GEP);
        auto Pointee = pointee(of(GEP->getPointerOperand()));
        auto Source = Pointee && fits(Pointee, GEP->getSourceElementType()) ? Pointee : typed(GEP->getSourceElementType());
        Sources[GEP] = Source;
        Types[GEP] = TypedPointerType::get(walk(Source, GEP), GEP->getAddressSpace());
        continue;
      }
      if (!hasPointer(I.getType()))
        continue;
      Type *T = nullptr;
      if (auto Alloca = dyn_cast<AllocaInst>(&I))
        T = TypedPointerType::get(typed(Alloca->getAllocatedType()), Alloca->getAddressSpace());
      else if (auto Load = dyn_cast<LoadInst>(&I)) {
        auto Pointee = pointee(of(Load->getPointerOperand()));
        T = Pointee && fits(Pointee, Load->getType()) ? Pointee : wanted(Load);
      } else if (auto CB = dyn_cast<CallBase>(&I))
        T = call(CB)->getReturnType();
      else if (auto Phi = dyn_cast<PHINode>(&I)) {
        for (auto &In : Phi->incoming_values())
          if (Types.count(In)) {
            T = Types[In];
            break;
          }
        if (!T)
          T = wanted(Phi);
      } else if (auto Select = dyn_cast<SelectInst>(&I)) {
        T = Types.count(Select->getTrueValue())    ? of(Select->getTrueValue())
            : Types.count(Select->getFalseValue()) ? of(Select->getFalseValue())
                                                   : wanted(Select);
      } else if (isa<BitCastInst>(I) || isa<IntToPtrInst>(I)) {
        T = wanted(&I);
        if (!T && isa<BitCastInst>(I))
          T = of(I.getOperand(0));
      } else if (auto Cast = dyn_cast<AddrSpaceCastInst>(&I)) {
        // the same type in another address space; a use that wants another one has a cast of its own
        if (auto Pointee = pointee(of(Cast->getPointerOperand())))
          T = TypedPointerType::get(Pointee, Cast->getDestAddressSpace());
      } else if (isa<FreezeInst>(I))
        T = of(I.getOperand(0));
      else if (auto Extract = dyn_cast<ExtractValueInst>(&I)) {
        Type *E = of(Extract->getAggregateOperand());
        for (auto Index : Extract->indices())
          E = isa<StructType>(E) ? (cast<StructType>(E)->isLiteral() ? cast<StructType>(E)->getElementType(Index)
                                                                     : body(cast<StructType>(E))[Index])
                                 : cast<ArrayType>(E)->getElementType();
        T = E;
      } else if (isa<InsertValueInst>(I))
        T = of(I.getOperand(0));
      if (!T || !fits(T, I.getType()))
        T = typed(I.getType());
      Types[&I] = T;
    }
}

void
Typing::refineDeclarations() {
  // a converter's declaration made from a value's IR type (FunctionType::get(..., {V->getType()})) has an untyped
  // pointer where LLVM 15's typed pointers gave it the value's own type: Metal does not take an i8 pointer for an
  // interpolant, a texture or a mesh. such a parameter takes the type every call passes it, as LLVM 15's did
  for (auto &F : M) {
    if (!F.isDeclaration() || F.isIntrinsic() || F.use_empty())
      continue;
    auto IRType = F.getFunctionType();
    auto Signature = typed::Signature(&F);
    if (Signature && ir(Signature) != IRType)
      Signature = nullptr;
    auto Current = function(&F);
    SmallVector<Type *, 8> Params(Current->params());
    bool Changed = false;
    for (unsigned i = 0; i < Params.size(); i++) {
      auto Given = Signature ? Signature->getParamType(i) : IRType->getParamType(i);
      if (!isa<PointerType>(Given))
        continue; // typed by the converter, or no pointer
      Type *Seen = nullptr;
      bool One = true;
      for (auto User : F.users()) {
        auto CB = dyn_cast<CallBase>(User);
        if (!CB || CB->getCalledOperand() != &F) {
          One = false;
          break;
        }
        auto T = of(CB->getArgOperand(i));
        if (Seen && Seen != T)
          One = false;
        Seen = T;
      }
      if (One && Seen && Seen != Params[i] && fits(Seen, IRType->getParamType(i))) {
        Params[i] = Seen;
        Changed = true;
      }
    }
    if (!Changed)
      continue;
    Functions[&F] = FunctionType::get(Current->getReturnType(), Params, Current->isVarArg());
    Types[&F] = TypedPointerType::get(Functions[&F], F.getAddressSpace());
  }
}

void
Typing::castFunction(Function &F) {
  SmallVector<Instruction *, 256> All;
  for (auto &I : instructions(F))
    All.push_back(&I);
  // a value is cast once to each type, where it is made (an argument at the function's start), as LLVM 15's typed
  // values were: Metal's compiler aborts making a mesh pipeline (bad_optional_access in
  // AIRNTEmitPipelineImageInternal) whose device write goes through a buffer pointer cast again in each block that
  // writes (d3d12_mesh_groups_dxil, d3d12_operations_dxil's amplification stage)
  DenseMap<std::pair<Value *, Type *>, BitCastInst *> Shared;
  for (auto I : All)
    for (auto &U : I->operands()) {
      if (!hasPointer(U->getType()) || (isa<Function>(U.get()) && cast<CallBase>(I)->isCallee(&U)))
        continue;
      auto D = demand(U);
      if (!D || D == of(U.get()))
        continue;
      if (!U->getType()->isPointerTy())
        fail("an aggregate of pointers of another type", I);
      if (ir(D) != U->getType())
        fail("a pointer used in another address space", I);
      if (isa<Argument>(U.get()) || isa<Instruction>(U.get())) {
        auto &Cast = Shared[{U.get(), D}];
        if (!Cast) {
          Cast = new BitCastInst(U.get(), U->getType());
          if (auto Made = dyn_cast<Instruction>(U.get()))
            Cast->insertBefore(isa<PHINode>(Made) ? Made->getParent()->getFirstInsertionPt()
                                                  : std::next(Made->getIterator()));
          else
            Cast->insertBefore(F.getEntryBlock().getFirstInsertionPt());
          Types[Cast] = D;
        }
        U.set(Cast);
        continue;
      }
      auto Cast = new BitCastInst(U.get(), U->getType());
      if (auto Phi = dyn_cast<PHINode>(I))
        Cast->insertBefore(Phi->getIncomingBlock(U)->getTerminatorOrNull()->getIterator());
      else
        Cast->insertBefore(I->getIterator());
      Types[Cast] = D;
      U.set(Cast);
    }
}

Typing::Typing(Module &M) : M(M) {
  for (auto &F : M)
    if (!F.isDeclaration())
      expandConstantExpressions(F);

  // a signature the converter made, where the function still has it
  for (auto &F : M)
    if (auto Signature = typed::Signature(&F); Signature && ir(Signature) == F.getFunctionType())
      Functions[&F] = cast<FunctionType>(typed(Signature));
  for (auto &F : M)
    Types[&F] = TypedPointerType::get(function(&F), F.getAddressSpace());
  for (auto &G : M.globals())
    Types[&G] = TypedPointerType::get(typed(G.getValueType()), G.getAddressSpace());

  for (auto &F : M)
    if (!F.isDeclaration())
      typeFunction(F);
  refineDeclarations();
  for (auto &F : M)
    if (!F.isDeclaration())
      castFunction(F);
}

} // namespace mullion::air::bitcode
