// what LLVM 23's optimizer makes that Metal's compiler does not take, written as what it does: before the module is
// typed and written (AIRBitcodeWriter.cpp), each such instruction is replaced by ones LLVM 15 made of the same code
//   - llvm.scmp and llvm.ucmp (LLVM 19's three-way compares): two compares and two selects
//   - a bitcast to or from a vector of i1 (InstCombine reads one bit of a vector so: <4 x i32> to <128 x i1>), which
//     Metal's compiler crashes on: the bits are shifted out of, or into, integers
//   - a float comparison that tells a NaN or an infinity apart: Metal compiles with fast math, which assumes neither,
//     so it folds them (x != x, x == inf). the converter tests a float's class on its bits for that reason
//     (AIRBuilder::CreateIsFPClass), and LLVM 23's InstCombine makes those integer tests float ones again: |x| < inf
//     as `fcmp one x, +inf`, NaN or infinite as `fcmp ueq x, +inf`. a comparison with an infinity, and one/ueq/uno/ord
//     of any two floats, is made of integer tests of the bits again, which D3D's NaNs and infinities then survive
//   - llvm.fabs (what InstCombine makes of the bit mask of such a test) and llvm.copysign: the mask of the bits again
//     where the result is read as bits, AIR's fabs where it is a number; copysign on the bits
//   - nnan and ninf, which LLVM 23 infers (the converter clears both: dxil_converter.cpp, after DXC's fast flags):
//     Metal's compiler folds an operation with them as if no NaN or infinity reached it, and D3D's shaders compute
//     with both. each operation keeps only the flags the converter gave it
//   - llvm.is.fpclass (what InstCombine makes of some class tests), which Metal does not define: tests of the bits
//   - llvm.lifetime.start and .end, whose LLVM 23 form (no size) Metal's compiler crashes on: dropped, being hints
//   - an address indexed in bytes, as gep [N x i8], p, i or gep i8, p, i << k (InstCombine's forms of gep i32, p, i),
//     which Metal's compiler crashes on in an object shader (d3d12_packed_dxil's and d3d12_wave_types_dxil's
//     amplification stage): indexed in i32s, or i16s, again

#include "AIRLegalize.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

using namespace llvm;

namespace mullion::air::bitcode {

namespace {

bool
IsBoolVector(Type *T) {
  auto V = dyn_cast<FixedVectorType>(T);
  return V && V->getElementType()->isIntegerTy(1);
}

// llvm.is.fpclass(x, mask) as integer tests of x's bits, each class of the mask (FPClassTest) one test
void
LowerIsFPClass(IntrinsicInst *I) {
  IRBuilder<> B(I);
  auto X = I->getArgOperand(0);
  auto Mask = FPClassTest(cast<ConstantInt>(I->getArgOperand(1))->getZExtValue());
  auto FT = X->getType();
  auto &Sem = FT->getScalarType()->getFltSemantics();
  unsigned Width = FT->getScalarSizeInBits();
  auto IT = FT->getWithNewType(B.getIntNTy(Width));
  auto Bits = B.CreateBitCast(X, IT);
  auto C = [&](const APInt &V) { return ConstantInt::get(IT, V); };
  auto Inf = APFloat::getInf(Sem).bitcastToAPInt();
  auto Quiet = APInt::getOneBitSet(Width, APFloat::semanticsPrecision(Sem) - 2);
  auto MinNormal = APFloat::getSmallestNormalized(Sem).bitcastToAPInt();
  auto Abs = B.CreateAnd(Bits, C(APInt::getSignedMaxValue(Width)));
  auto Negative = B.CreateICmpSLT(Bits, ConstantInt::getNullValue(IT));
  auto Positive = B.CreateNot(Negative);
  Value *Result = ConstantInt::getFalse(I->getType());
  auto Add = [&](Value *Test) { Result = B.CreateOr(Result, Test); };
  auto Signed = [&](FPClassTest Pos, FPClassTest Neg, Value *Test) {
    bool P = Mask & Pos, N = Mask & Neg;
    if (P && N)
      Add(Test);
    else if (P)
      Add(B.CreateAnd(Test, Positive));
    else if (N)
      Add(B.CreateAnd(Test, Negative));
  };
  auto NaN = B.CreateICmpUGT(Abs, C(Inf));
  auto QuietBit = B.CreateICmpNE(B.CreateAnd(Abs, C(Quiet)), ConstantInt::getNullValue(IT));
  if ((Mask & fcNan) == fcNan)
    Add(NaN);
  else if (Mask & fcQNan)
    Add(B.CreateAnd(NaN, QuietBit));
  else if (Mask & fcSNan)
    Add(B.CreateAnd(NaN, B.CreateNot(QuietBit)));
  Signed(fcPosInf, fcNegInf, B.CreateICmpEQ(Abs, C(Inf)));
  // a normal number's magnitude is in [smallest normal, infinity), a subnormal's in (0, smallest normal)
  Signed(fcPosNormal, fcNegNormal, B.CreateICmpULT(B.CreateSub(Abs, C(MinNormal)), C(Inf - MinNormal)));
  Signed(fcPosSubnormal, fcNegSubnormal, B.CreateICmpULT(B.CreateSub(Abs, C(APInt(Width, 1))), C(MinNormal - 1)));
  Signed(fcPosZero, fcNegZero, B.CreateICmpEQ(Abs, ConstantInt::getNullValue(IT)));
  Result->takeName(I);
  I->replaceAllUsesWith(Result);
  I->eraseFromParent();
}

// a three-way compare: -1 where A < B, 1 where A > B, else 0
void
LowerCompare(IntrinsicInst *I) {
  IRBuilder<> B(I);
  bool Signed = I->getIntrinsicID() == Intrinsic::scmp;
  auto A = I->getArgOperand(0), C = I->getArgOperand(1);
  auto Less = B.CreateICmp(Signed ? CmpInst::ICMP_SLT : CmpInst::ICMP_ULT, A, C);
  auto Greater = B.CreateICmp(Signed ? CmpInst::ICMP_SGT : CmpInst::ICMP_UGT, A, C);
  auto Type = I->getType();
  auto Result = B.CreateSelect(Less, Constant::getAllOnesValue(Type),
                               B.CreateSelect(Greater, ConstantInt::get(Type, 1), Constant::getNullValue(Type)));
  Result->takeName(I);
  I->replaceAllUsesWith(Result);
  I->eraseFromParent();
}

// the source of a cast to bools as one integer per element of its own: <N x iM> (a float vector's bits as integers)
struct Bits {
  Value *Source;
  unsigned Elements, Width;
};

Bits
SourceBits(IRBuilder<> &B, Value *Source) {
  auto T = Source->getType();
  unsigned Elements = 1;
  auto Scalar = T;
  if (auto V = dyn_cast<FixedVectorType>(T)) {
    Elements = V->getNumElements();
    Scalar = V->getElementType();
  }
  unsigned Width = Scalar->getPrimitiveSizeInBits();
  if (!Scalar->isIntegerTy()) {
    auto Int = B.getIntNTy(Width);
    Source = B.CreateBitCast(Source, Elements == 1 ? (Type *)Int : FixedVectorType::get(Int, Elements));
  }
  return {Source, Elements, Width};
}

// bit `Index` of the bits, as an i1
Value *
Bit(IRBuilder<> &B, const Bits &S, Value *Index) {
  Value *Element = S.Source, *Shift = Index;
  auto IndexType = Index->getType();
  if (S.Elements > 1) {
    auto Width = ConstantInt::get(IndexType, S.Width);
    Element = B.CreateExtractElement(S.Source, B.CreateUDiv(Index, Width));
    Shift = B.CreateURem(Index, Width);
  }
  auto Int = Element->getType();
  Shift = B.CreateZExtOrTrunc(Shift, Int);
  return B.CreateICmpNE(B.CreateAnd(B.CreateLShr(Element, Shift), ConstantInt::get(Int, 1)),
                        Constant::getNullValue(Int));
}

// a cast of some bits to <K x i1>: each extract of it reads its bit, and other uses get the vector built of the bits
void
LowerToBools(BitCastInst *Cast) {
  IRBuilder<> B(Cast);
  auto S = SourceBits(B, Cast->getOperand(0));
  Value *Built = nullptr;
  for (auto &U : make_early_inc_range(Cast->uses())) {
    auto User = cast<Instruction>(U.getUser());
    if (auto Extract = dyn_cast<ExtractElementInst>(User); Extract && Extract->getVectorOperand() == Cast) {
      IRBuilder<> At(Extract);
      auto Result = Bit(At, S, Extract->getIndexOperand());
      Result->takeName(Extract);
      Extract->replaceAllUsesWith(Result);
      Extract->eraseFromParent();
      continue;
    }
    if (!Built) {
      auto Type = cast<FixedVectorType>(Cast->getType());
      Built = PoisonValue::get(Type);
      for (unsigned i = 0; i < Type->getNumElements(); i++)
        Built = B.CreateInsertElement(Built, Bit(B, S, B.getInt32(i)), B.getInt32(i));
    }
    U.set(Built);
  }
  Cast->eraseFromParent();
}

// a cast of <K x i1> to other bits: the bools shifted into a K-bit integer, which is cast to what the cast made
void
LowerFromBools(BitCastInst *Cast) {
  IRBuilder<> B(Cast);
  auto Bools = Cast->getOperand(0);
  unsigned K = cast<FixedVectorType>(Bools->getType())->getNumElements();
  auto Int = B.getIntNTy(K);
  Value *Result = Constant::getNullValue(Int);
  for (unsigned i = 0; i < K; i++)
    Result = B.CreateOr(Result, B.CreateShl(B.CreateZExt(B.CreateExtractElement(Bools, B.getInt32(i)), Int), i));
  Result = B.CreateBitCast(Result, Cast->getType());
  Result->takeName(Cast);
  Cast->replaceAllUsesWith(Result);
  Cast->eraseFromParent();
}

// the bits of a float (or float vector) as integers of its width
Value *
FloatBits(IRBuilder<> &B, Value *V) {
  auto T = V->getType();
  auto Int = B.getIntNTy(T->getScalarSizeInBits());
  return B.CreateBitCast(V, T->isVectorTy() ? (Type *)VectorType::get(Int, cast<VectorType>(T)->getElementCount()) : Int);
}

// an integer constant of `Bits`' type, each element `Value`
Constant *
IntLike(Value *Bits, const APInt &Value) {
  return ConstantInt::get(Bits->getType(), Value);
}

// the sign and magnitude of a float as integers: |x| is the bits without the sign, and llvm.fabs(x) is |x| of x
struct FloatWord {
  Value *Bits;      // the bits of the value compared
  Value *Magnitude; // the bits without the sign
  unsigned Width;
  const fltSemantics *Semantics;
};

FloatWord
WordOf(IRBuilder<> &B, Value *V) {
  bool Abs = false;
  if (auto Call = dyn_cast<IntrinsicInst>(V); Call && Call->getIntrinsicID() == Intrinsic::fabs) {
    V = Call->getArgOperand(0);
    Abs = true;
  }
  auto Scalar = V->getType()->getScalarType();
  unsigned Width = Scalar->getScalarSizeInBits();
  auto Bits = FloatBits(B, V);
  auto Magnitude = B.CreateAnd(Bits, IntLike(Bits, APInt::getSignedMaxValue(Width)));
  return {Abs ? Magnitude : Bits, Magnitude, Width, &Scalar->getFltSemantics()};
}

// whether the float is a NaN: its magnitude is above an infinity's
Value *
IsNaN(IRBuilder<> &B, const FloatWord &W) {
  return B.CreateICmpUGT(W.Magnitude, IntLike(W.Bits, APFloat::getInf(*W.Semantics).bitcastToAPInt()));
}

// a constant infinity (or a vector of one): +1 or -1, else 0
int
InfinityOf(Value *V) {
  auto C = dyn_cast<Constant>(V);
  if (!C)
    return 0;
  if (V->getType()->isVectorTy())
    C = C->getSplatValue();
  auto F = dyn_cast_or_null<ConstantFP>(C);
  if (!F || !F->getValueAPF().isInfinity())
    return 0;
  return F->getValueAPF().isNegative() ? -1 : 1;
}

// one float comparison of integer tests: `Less`, `Equal` and `Greater` hold where the operands are ordered so
Value *
Relation(IRBuilder<> &B, CmpInst::Predicate P, Value *NaN, Value *Less, Value *Equal, Value *Greater) {
  auto Or = [&](Value *X, Value *Y) { return B.CreateOr(X, Y); };
  switch (P) {
  case CmpInst::FCMP_FALSE: return ConstantInt::getFalse(NaN->getType());
  case CmpInst::FCMP_TRUE: return ConstantInt::getTrue(NaN->getType());
  case CmpInst::FCMP_OEQ: return Equal;
  case CmpInst::FCMP_OGT: return Greater;
  case CmpInst::FCMP_OGE: return Or(Greater, Equal);
  case CmpInst::FCMP_OLT: return Less;
  case CmpInst::FCMP_OLE: return Or(Less, Equal);
  case CmpInst::FCMP_ONE: return Or(Less, Greater);
  case CmpInst::FCMP_ORD: return B.CreateNot(NaN);
  case CmpInst::FCMP_UNO: return NaN;
  case CmpInst::FCMP_UEQ: return Or(NaN, Equal);
  case CmpInst::FCMP_UGT: return Or(NaN, Greater);
  case CmpInst::FCMP_UGE: return Or(NaN, Or(Greater, Equal));
  case CmpInst::FCMP_ULT: return Or(NaN, Less);
  case CmpInst::FCMP_ULE: return Or(NaN, Or(Less, Equal));
  case CmpInst::FCMP_UNE: return Or(NaN, Or(Less, Greater));
  default: llvm_unreachable("not a float predicate");
  }
}

// a comparison that tells a NaN or an infinity apart, of integer tests; null for one Metal computes as written
Value *
LowerFloatCompare(FCmpInst *I) {
  auto P = I->getPredicate();
  auto A = I->getOperand(0), C = I->getOperand(1);
  if (InfinityOf(A) && !InfinityOf(C)) {
    std::swap(A, C);
    P = CmpInst::getSwappedPredicate(P);
  }
  IRBuilder<> B(I);
  if (int Sign = InfinityOf(C)) {
    // with an infinity: every other number is on one side of it
    auto W = WordOf(B, A);
    auto NaN = IsNaN(B, W);
    auto Equal = B.CreateICmpEQ(W.Bits, IntLike(W.Bits, APFloat::getInf(*W.Semantics, Sign < 0).bitcastToAPInt()));
    auto Other = B.CreateNot(B.CreateOr(NaN, Equal));
    auto False = ConstantInt::getFalse(NaN->getType());
    return Relation(B, P, NaN, Sign > 0 ? Other : False, Equal, Sign > 0 ? False : Other);
  }
  if (P != CmpInst::FCMP_ONE && P != CmpInst::FCMP_UEQ && P != CmpInst::FCMP_UNO && P != CmpInst::FCMP_ORD)
    return nullptr;
  // of two floats: what Metal compares as written (oeq, une), and whether either is a NaN on its bits
  auto NaN = B.CreateOr(IsNaN(B, WordOf(B, A)), IsNaN(B, WordOf(B, C)));
  switch (P) {
  case CmpInst::FCMP_ONE: return B.CreateAnd(B.CreateFCmpUNE(A, C), B.CreateNot(NaN));
  case CmpInst::FCMP_UEQ: return B.CreateOr(B.CreateFCmpOEQ(A, C), NaN);
  case CmpInst::FCMP_UNO: return NaN;
  default: return B.CreateNot(NaN);
  }
}

// llvm.fabs as AIR's fabs; llvm.copysign on the bits
void
LowerFloatIntrinsic(IntrinsicInst *I) {
  IRBuilder<> B(I);
  Value *Result;
  auto T = I->getType();
  bool ReadAsBits = any_of(I->users(), [](User *U) { return isa<BitCastInst>(U); });
  if (I->getIntrinsicID() == Intrinsic::fabs && ReadAsBits) {
    // the magnitude a class test reads (the converter's mask of the bits): exact for a NaN and an infinity, which
    // Metal's fast fabs need not keep
    unsigned Width = T->getScalarSizeInBits();
    auto Bits = FloatBits(B, I->getArgOperand(0));
    Result = B.CreateBitCast(B.CreateAnd(Bits, IntLike(Bits, APInt::getSignedMaxValue(Width))), T);
  } else if (I->getIntrinsicID() == Intrinsic::fabs) {
    std::string Name = "air.fast_fabs";
    Name += I->getCalledFunction()->getName().drop_front(strlen("llvm.fabs"));
    auto &Context = I->getContext();
    auto Attrs = AttributeList::get(Context, {{~0U, Attribute::get(Context, Attribute::NoUnwind)},
                                              {~0U, Attribute::get(Context, Attribute::WillReturn)},
                                              {~0U, Attribute::getWithMemoryEffects(Context, MemoryEffects::none())}});
    auto Fn = I->getModule()->getOrInsertFunction(Name, FunctionType::get(T, {T}, false), Attrs);
    Result = B.CreateCall(Fn, {I->getArgOperand(0)});
  } else {
    unsigned Width = T->getScalarSizeInBits();
    auto Magnitude = FloatBits(B, I->getArgOperand(0)), Sign = FloatBits(B, I->getArgOperand(1));
    Magnitude = B.CreateAnd(Magnitude, IntLike(Magnitude, APInt::getSignedMaxValue(Width)));
    Sign = B.CreateAnd(Sign, IntLike(Sign, APInt::getSignMask(Width)));
    Result = B.CreateBitCast(B.CreateOr(Magnitude, Sign), T);
  }
  Result->takeName(I);
  I->replaceAllUsesWith(Result);
  I->eraseFromParent();
}

// gep [N x i8], p, i (one index) as gep i32, p, i * N/4 (or i16, N/2), and gep i8, p, x << k (or x * C) as gep i32,
// p, x << k-2 (or x * C/4; i16 likewise): the same address. a constant byte offset (gep i8, p, 4) stays
bool
LowerByteArrayIndex(GetElementPtrInst *GEP) {
  if (GEP->getNumIndices() != 1)
    return false;
  auto Source = GEP->getSourceElementType();
  Value *Index = GEP->getOperand(1);
  IRBuilder<> B(GEP);
  unsigned Width = 0;
  if (auto Array = dyn_cast<ArrayType>(Source); Array && Array->getElementType()->isIntegerTy(8)) {
    auto Size = Array->getNumElements();
    Width = Size % 4 == 0 ? 4 : Size % 2 == 0 ? 2 : 0;
    if (!Width)
      return false;
    if (Size / Width != 1)
      Index = B.CreateMul(Index, ConstantInt::get(Index->getType(), Size / Width));
  } else if (Source->isIntegerTy(8) && !isa<Constant>(Index)) {
    auto Scaled = dyn_cast<BinaryOperator>(Index);
    auto Factor = Scaled ? dyn_cast<ConstantInt>(Scaled->getOperand(1)) : nullptr;
    if (!Factor)
      return false;
    auto X = Scaled->getOperand(0);
    if (Scaled->getOpcode() == Instruction::Shl) {
      auto Shift = Factor->getZExtValue();
      Width = Shift >= 2 ? 4 : Shift == 1 ? 2 : 0;
      if (!Width)
        return false;
      auto Left = Shift - (Width == 4 ? 2 : 1);
      Index = Left ? B.CreateShl(X, Left) : X;
    } else if (Scaled->getOpcode() == Instruction::Mul) {
      auto C = Factor->getZExtValue();
      Width = C % 4 == 0 ? 4 : C % 2 == 0 ? 2 : 0;
      if (!Width)
        return false;
      Index = C / Width != 1 ? B.CreateMul(X, ConstantInt::get(X->getType(), C / Width)) : X;
    } else {
      return false;
    }
  } else {
    return false;
  }
  auto Result = B.CreateGEP(B.getIntNTy(Width * 8), GEP->getPointerOperand(), Index, "", GEP->getNoWrapFlags());
  auto Old = dyn_cast<Instruction>(GEP->getOperand(1));
  Result->takeName(GEP);
  GEP->replaceAllUsesWith(Result);
  GEP->eraseFromParent();
  if (Old && Old->use_empty())
    Old->eraseFromParent();
  return true;
}

} // namespace

void
Legalize(Module &M) {
  SmallVector<IntrinsicInst *, 8> Compares;
  SmallVector<BitCastInst *, 8> ToBools, FromBools;
  SmallVector<FCmpInst *, 32> FloatCompares;
  SmallVector<IntrinsicInst *, 32> FloatIntrinsics;
  SmallVector<IntrinsicInst *, 8> Lifetimes, ClassTests;
  SmallVector<GetElementPtrInst *, 32> ByteArrayIndices;
  for (auto &F : M)
    for (auto &I : instructions(F)) {
      if (auto GEP = dyn_cast<GetElementPtrInst>(&I))
        ByteArrayIndices.push_back(GEP);
      if (isa<FPMathOperator>(&I)) {
        I.setHasNoNaNs(false);
        I.setHasNoInfs(false);
      }
      if (auto Call = dyn_cast<IntrinsicInst>(&I)) {
        auto ID = Call->getIntrinsicID();
        if (ID == Intrinsic::scmp || ID == Intrinsic::ucmp)
          Compares.push_back(Call);
        else if (ID == Intrinsic::fabs || ID == Intrinsic::copysign)
          FloatIntrinsics.push_back(Call);
        else if (ID == Intrinsic::lifetime_start || ID == Intrinsic::lifetime_end)
          Lifetimes.push_back(Call);
        else if (ID == Intrinsic::is_fpclass)
          ClassTests.push_back(Call);
      } else if (auto Compare = dyn_cast<FCmpInst>(&I)) {
        FloatCompares.push_back(Compare);
      } else if (auto Cast = dyn_cast<BitCastInst>(&I)) {
        bool To = IsBoolVector(Cast->getDestTy()), From = IsBoolVector(Cast->getSrcTy());
        if (To && !From)
          ToBools.push_back(Cast);
        else if (From && !To)
          FromBools.push_back(Cast);
      }
    }
  // LLVM 23's lifetime markers take the pointer alone, where LLVM 15's (and Metal's) take a size first: Metal's
  // compiler crashes on the one-operand form. they are hints, so they go
  for (auto I : Lifetimes)
    I->eraseFromParent();
  for (auto I : ClassTests)
    LowerIsFPClass(I);
  for (auto GEP : ByteArrayIndices)
    LowerByteArrayIndex(GEP);
  for (auto I : Compares)
    LowerCompare(I);
  for (auto Cast : ToBools)
    LowerToBools(Cast);
  for (auto Cast : FromBools)
    LowerFromBools(Cast);
  // the comparisons first: one of |x| reads x's bits, and the fabs may then have no use left
  for (auto Compare : FloatCompares)
    if (auto Result = LowerFloatCompare(Compare)) {
      Result->takeName(Compare);
      Compare->replaceAllUsesWith(Result);
      Compare->eraseFromParent();
    }
  for (auto I : FloatIntrinsics) {
    if (I->use_empty())
      I->eraseFromParent();
    else
      LowerFloatIntrinsic(I);
  }
  // the intrinsics' declarations, now without a call
  for (auto &F : make_early_inc_range(M))
    if (F.isIntrinsic() && F.use_empty())
      F.eraseFromParent();
}

} // namespace mullion::air::bitcode
