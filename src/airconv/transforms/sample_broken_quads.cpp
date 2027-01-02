#include "sample_broken_quads.hpp"
#include "hoist_derivatives.hpp"
#include "merge_sample_branches.hpp"
#include "../nt/air_builder.hpp"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

namespace llvm::air {

using namespace PatternMatch;

// the operand that is the address of a sample whose LOD Metal takes from the quad (AIRBuilder::CreateLookup), or 0 for any other call
static unsigned
ImplicitAddress(const CallInst &Call) {
  auto *Callee = Call.getCalledFunction();
  auto Name = Callee ? Callee->getName() : StringRef();
  if (!Name.starts_with("air.sample_") || Name.contains("_grad."))
    return 0;
  // the last four: whether the next one is a level, the bias or level, the min-LOD clamp, the access
  auto *IsLevel = dyn_cast<ConstantInt>(Call.getArgOperand(Call.arg_size() - 4));
  if (!IsLevel || !IsLevel->isZero())
    return 0;
  // a depth texture has one operand more in front of the address
  return Name.starts_with("air.sample_texture_") ? 2 : 3;
}

// whether `Test` is AIRBuilder::CreateIsNaN of `V`: its bits without the sign are above an infinity's. InstCombine
// takes the sign off with a mask, or with fabs where `V` is made as a float
static bool
IsNaN(Value *Test, Value *V) {
  Value *Magnitude, *Bits;
  const APInt *Infinity, *Mask;
  // DXBC's movc selects bits, which may be of floats
  if (!V->getType()->isFPOrFPVectorTy() ||
      !match(Test, m_SpecificICmp(CmpInst::ICMP_UGT, m_Value(Magnitude), m_APInt(Infinity))) ||
      Infinity->getBitWidth() != V->getType()->getScalarSizeInBits() ||
      *Infinity != APFloat::getInf(V->getType()->getScalarType()->getFltSemantics()).bitcastToAPInt())
    return false;
  if (match(Magnitude, m_BitCast(m_FAbs(m_Specific(V)))))
    return true;
  return match(Magnitude, m_And(m_Value(Bits), m_APInt(Mask))) && Mask->isMaxSignedValue() &&
         (match(Bits, m_BitCast(m_Specific(V))) || match(V, m_BitCast(m_Specific(Bits))));
}

// whether `V` is an input, or made of components of inputs and constants
static bool
IsInput(Value *V) {
  if (isa<Constant>(V))
    return true;
  if (isa<Argument>(V))
    return !V->getType()->isPointerTy();
  if (isa<ExtractElementInst, InsertElementInst, ShuffleVectorInst, BitCastInst>(V))
    return all_of(cast<Instruction>(V)->operands(), [](Use &Op) { return IsInput(Op.get()); });
  if (auto *Call = dyn_cast<CallInst>(V)) {
    auto *Callee = Call->getCalledFunction();
    return Callee && Callee->getName().starts_with("air.interpolate_");
  }
  if (auto *Select = dyn_cast<SelectInst>(V)) {
    auto *A = Select->getTrueValue(), *B = Select->getFalseValue();
    if (!IsInput(A) || !IsInput(B))
      return false;
    // AIRBuilder::CreateInterpolateAtCentroid's two places, or getNaNToZero's 0 for a NaN
    return (isa<CallInst>(A) && isa<CallInst>(B)) || (match(A, m_Zero()) && IsNaN(Select->getCondition(), B));
  }
  return false;
}

// the derivatives of addresses at the end of the entry block, which samples often share
class AddressGradients {
public:
  struct Gradient {
    Value *Address, *X, *Y; // X is null where the address cannot be computed in the entry block
  };

  explicit AddressGradients(BasicBlock &Entry) : Entry(Entry) {}

  Gradient
  get(Value *Address) {
    for (auto &Known : Gradients)
      if (Known.Address == Address || IsSame(Known.Address, Address))
        return Known;
    if (!HoistToEntry(Address, Entry))
      return {Address, nullptr, nullptr};
    IRBuilder<> Builder(Entry.getTerminator());
    AIRBuilder AIR(Builder, nulls());
    return Gradients.emplace_back(
        Gradient{Address, AIR.CreateDerivative(Address, false), AIR.CreateDerivative(Address, true)}
    );
  }

private:
  static bool
  IsSame(Value *A, Value *B) {
    auto *I = dyn_cast<Instruction>(A), *J = dyn_cast<Instruction>(B);
    return I && J && !I->mayReadOrWriteMemory() && I->isIdenticalTo(J);
  }

  BasicBlock &Entry;
  SmallVector<Gradient, 4> Gradients;
};

// whether the lanes of a quad that run the branch all go the same way
static bool
KeepsQuads(const Instruction &Terminator) {
  auto *Branch = dyn_cast<CondBrInst>(&Terminator);
  if (!Branch)
    return Terminator.getNumSuccessors() == 1;
  auto *Call = dyn_cast<CallInst>(Branch->getCondition());
  auto *Callee = Call ? Call->getCalledFunction() : nullptr;
  return (Callee && (Callee->getName() == "air.quad_all" || Callee->getName() == "air.quad_any")) ||
         IsUniform(Branch->getCondition());
}

// whether `BB` runs with the lanes that the shader started with, so that its quads are whole: they came to it through
// branches that keep quads together, as those of Converter::SampleImplicit, or met again in front of it
static bool
HasEveryLane(
    BasicBlock *BB, const DominatorTree &Dominators, const PostDominatorTree &PostDominators, const LoopInfo &Loops
) {
  auto *Entry = &BB->getParent()->getEntryBlock();
  while (BB != Entry) {
    if (auto *Before = BB->getSinglePredecessor(); Before && KeepsQuads(*Before->getTerminator())) {
      BB = Before;
      continue;
    }
    // the lanes may be in different turns of a loop
    auto *Node = Loops.getLoopFor(BB) ? nullptr : Dominators.getNode(BB);
    do
      Node = Node ? Node->getIDom() : nullptr;
    while (Node && Loops.getLoopFor(Node->getBlock()));
    if (!Node || !PostDominators.dominates(BB, Node->getBlock()))
      return false;
    BB = Node->getBlock();
  }
  return true;
}

// whether all four lanes of the quad run the instruction
static Value *
IsWholeQuad(Instruction &I) {
  IRBuilder<> Builder(&I);
  AIRBuilder AIR(Builder, nulls());
  auto *Lanes = AIR.AirCall(
      "air.quad_active_threads_mask", Builder.getInt16Ty(), {},
      AIR.AirAttributes({{~0U, Attribute::Convergent}}, MemoryEffects::none())
  );
  return Builder.CreateICmpEQ(Builder.CreateAnd(Lanes, 15), Builder.getInt16(15));
}

// the same sample with gradients in front of `Before`, as AIRBuilder::CreateSampleGrad makes it
static CallInst *
SampleWithGradients(CallInst &Call, Value *X, Value *Y, Instruction *Before) {
  const unsigned Control = Call.arg_size() - 4;
  auto *Address = Call.getArgOperand(ImplicitAddress(Call));
  auto *Bias = Call.getArgOperand(Control + 1), *MinLOD = Call.getArgOperand(Control + 2);
  // in front of the control are whether there is an offset, and the offset. a cube has neither
  const unsigned Offset = Call.getArgOperand(Control - 2)->getType()->isIntegerTy(1) ? Control - 2 : Control;

  IRBuilder<> Builder(Before);
  AIRBuilder AIR(Builder, nulls());
  if (auto *Known = dyn_cast<ConstantFP>(Bias); !Known || !Known->isZero()) {
    // a LOD is the logarithm of the gradients' length (Converter::BiasGradient)
    auto *Scale = AIR.CreateFPUnOp(AIRBuilder::exp2, Bias);
    if (auto *Vector = dyn_cast<FixedVectorType>(X->getType()))
      Scale = Builder.CreateVectorSplat(Vector->getNumElements(), Scale);
    X = Builder.CreateFMul(X, Scale);
    Y = Builder.CreateFMul(Y, Scale);
  }
  // AIRBuilder::SampleCoord reads a NaN of a derivative as 0 as well as one of the address
  if (auto *Clean = dyn_cast<SelectInst>(Address); Clean && IsNaN(Clean->getCondition(), Clean->getFalseValue())) {
    X = AIR.getNaNToZero(X);
    Y = AIR.getNaNToZero(Y);
  }

  SmallVector<Value *, 12> Ops(Call.arg_begin(), Call.arg_begin() + Offset);
  Ops.append({X, Y, MinLOD});
  Ops.append(Call.arg_begin() + Offset, Call.arg_begin() + Control);
  Ops.push_back(Call.getArgOperand(Control + 3));

  auto *Callee = Call.getCalledFunction();
  auto [Kind, Suffix] = Callee->getName().split('.').second.split('.');
  auto *Typed = mullion::air::typed::Signature(Callee);
  return cast<CallInst>(AIR.AirCall(
      ("air." + Kind + "_grad." + Suffix).str(), Call.getType(), Ops,
      Callee->getAttributes().removeFnAttribute(Call.getContext(), Attribute::Convergent),
      {Typed->getParamType(0), Typed->getParamType(1)}
  ));
}

// branches on the quad for the sample, whose fields its users extract
static void
SampleByQuad(CallInst &Call, Value *IsWhole, Value *X, Value *Y) {
  Instruction *Whole, *Broken;
  SplitBlockAndInsertIfThenElse(IsWhole, &Call, &Whole, &Broken);
  auto *Join = Call.getParent();
  Whole->getParent()->getSinglePredecessor()->getTerminator()->setMetadata(
      SampleBranchMetadata, MDNode::get(Call.getContext(), {})
  );
  auto *Gradient = SampleWithGradients(Call, X, Y, Broken);
  Call.moveBefore(Whole->getIterator());

  SmallVector<ExtractValueInst *, 4> Extracts;
  for (auto *User : Call.users())
    Extracts.push_back(cast<ExtractValueInst>(User));
  for (auto *Extract : Extracts) {
    auto *Result = PHINode::Create(Extract->getType(), 2, "", Join->begin());
    Extract->replaceAllUsesWith(Result);
    Extract->moveBefore(Whole->getIterator());
    auto *Other = cast<ExtractValueInst>(Extract->clone());
    Other->setOperand(0, Gradient);
    Other->insertBefore(Broken->getIterator());
    Result->addIncoming(Extract, Whole->getParent());
    Result->addIncoming(Other, Broken->getParent());
  }
}

PreservedAnalyses
SampleBrokenQuadsPass::run(Function &F, FunctionAnalysisManager &AM) {
  // as in HoistDerivativesPass
  if (F.isDeclaration() || F.hasLocalLinkage())
    return PreservedAnalyses::all();
  auto &Entry = F.getEntryBlock();
  SmallVector<CallInst *, 8> Calls;
  for (auto &I : instructions(F)) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call || Call->getParent() == &Entry)
      continue;
    if (auto Address = ImplicitAddress(*Call); Address && IsInput(Call->getArgOperand(Address)) &&
                                               all_of(Call->users(), [](User *U) { return isa<ExtractValueInst>(U); }))
      Calls.push_back(Call);
  }
  if (Calls.empty())
    return PreservedAnalyses::all();
  auto &Dominators = AM.getResult<DominatorTreeAnalysis>(F);
  auto &PostDominators = AM.getResult<PostDominatorTreeAnalysis>(F);
  auto &Loops = AM.getResult<LoopAnalysis>(F);
  AddressGradients Gradients(Entry);
  // the lanes are the same in all of a block, which each sample splits
  DenseMap<BasicBlock *, Value *> WholeIn;
  struct Sample {
    CallInst *Call;
    Value *IsWhole, *X, *Y;
  };
  SmallVector<Sample, 8> Samples;
  for (auto *Call : Calls) {
    auto *BB = Call->getParent();
    if (HasEveryLane(BB, Dominators, PostDominators, Loops))
      continue;
    auto [_, X, Y] = Gradients.get(Call->getArgOperand(ImplicitAddress(*Call)));
    if (!X)
      continue;
    auto &IsWhole = WholeIn[BB];
    if (!IsWhole)
      IsWhole = IsWholeQuad(*Call);
    Samples.push_back({Call, IsWhole, X, Y});
  }
  for (auto &[Call, IsWhole, X, Y] : Samples)
    SampleByQuad(*Call, IsWhole, X, Y);
  if (Samples.empty())
    return PreservedAnalyses::all();
  MergeSampleBranchesPass().run(F, AM);
  return PreservedAnalyses::none();
}

} // namespace llvm::air
