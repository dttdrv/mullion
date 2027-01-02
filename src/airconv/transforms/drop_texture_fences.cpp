#include "drop_texture_fences.hpp"
#include "../nt/air_builder.hpp"
#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/DomTreeUpdater.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Analysis/VectorUtils.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/SSAUpdater.h"
#include <map>

namespace llvm::air {

using namespace PatternMatch;

static constexpr const char *InvocationsMetadata = "mullion.invocations";

static StringRef
Callee(const CallInst &Call) {
  auto *F = Call.getCalledFunction();
  return F ? F->getName() : "";
}

static bool
IsStore(const CallInst &Call) {
  return Callee(Call).starts_with("air.write_texture");
}

// air.atomic.fence and the atomics on buffers have a dot after the atomic
static bool
IsAtomic(const CallInst &Call) {
  return Callee(Call).starts_with("air.atomic_");
}

static bool
IsTextureFence(const CallInst &Call) {
  return Callee(Call).starts_with("air.fence_texture");
}

// whether it reads a UAV the shader also writes, the only kind of texture bound read_write
static bool
IsRead(const CallInst &Call) {
  if (!Callee(Call).starts_with("air.read_texture"))
    return false;
  auto *Access = dyn_cast<ConstantInt>(Call.getArgOperand(Call.arg_size() - 1));
  return Access && Access->equalsInt(Texture::acesss_readwrite);
}

// the type Metal's function has for the texture it is given, which the pointer of the IR does not say
static Type *
HandleType(const CallInst &Access) {
  return mullion::air::typed::Signature(Access.getCalledFunction())->getParamType(0);
}

// puts texture.fence() before the access, on its texture
static void
TextureFenceBefore(CallInst *Access) {
  auto Kind = Callee(*Access);
  Kind = Kind.substr(Kind.find("texture")).split('.').first;
  auto *Handle = Access->getArgOperand(0);
  auto &Context = Access->getContext();
  auto Attributes = AttributeList()
                        .addParamAttribute(Context, 0, Attribute::getWithCaptureInfo(Context, CaptureInfo::none()))
                        .addFnAttribute(Context, Attribute::MustProgress)
                        .addFnAttribute(Context, Attribute::NoUnwind);
  auto Declared = mullion::air::typed::GetOrInsertFunction(
      *Access->getModule(), ("air.fence_" + Kind).str(),
      FunctionType::get(Type::getVoidTy(Context), {HandleType(*Access)}, false), Attributes
  );
  CallInst::Create(Declared, {Handle}, "", Access->getIterator());
}

// whether the GPU starts the function itself, once for a thread. a visible function is a ray tracing shader, before and
// after which other shaders run on the thread, or a dispatcher of them
static bool
StartsThread(const Function &F) {
  for (auto *Stage : {"air.kernel", "air.vertex", "air.fragment", "air.object", "air.mesh"})
    if (auto *Entries = F.getParent()->getNamedMetadata(Stage))
      for (auto *Entry : Entries->operands())
        if (mdconst::dyn_extract_or_null<Function>(Entry->getOperand(0)) == &F)
          return true;
  return false;
}

// whether long loops of fenced stores hang the GPU in the module's functions
static bool
LimitsLoops(const Module &M) {
  constexpr const char *Stages[] = {"air.vertex", "air.object", "air.mesh"};
  return any_of(Stages, [&](auto *Stage) {
    auto *Entries = M.getNamedMetadata(Stage);
    return Entries && Entries->getNumOperands();
  });
}

void
MarkInvocationLoop(CondBrInst *Back) {
  auto &Context = Back->getContext();
  auto *Mark = MDNode::get(Context, MDString::get(Context, InvocationsMetadata));
  auto *Id = MDNode::getDistinct(Context, {nullptr, Mark});
  Id->replaceOperandWith(0, Id);
  Back->setMetadata(LLVMContext::MD_loop, Id);
}

static bool
IsMarked(const BasicBlock &Latch) {
  auto *Id = Latch.getTerminator()->getMetadata(LLVMContext::MD_loop);
  return Id && any_of(drop_begin(Id->operands()), [](auto &Operand) {
           auto *Mark = dyn_cast<MDNode>(Operand);
           return Mark && Mark->getNumOperands() && isa<MDString>(Mark->getOperand(0)) &&
                  cast<MDString>(Mark->getOperand(0))->getString() == InvocationsMetadata;
         });
}

// whether both are the same pointer. one loaded from the constant address space, where the root arguments and most
// descriptor tables are, is the same each time it is loaded: the loads are not merged across a store
static bool
SamePointer(const Value *A, const Value *B, const DataLayout &DL) {
  if (A == B)
    return true;
  auto *LoadA = dyn_cast<LoadInst>(A), *LoadB = dyn_cast<LoadInst>(B);
  if (!LoadA || !LoadB || LoadA->getPointerAddressSpace() != 2 || LoadB->getPointerAddressSpace() != 2)
    return false;
  int64_t OffsetA = 0, OffsetB = 0;
  auto *BaseA = GetPointerBaseWithConstantOffset(LoadA->getPointerOperand(), OffsetA, DL);
  auto *BaseB = GetPointerBaseWithConstantOffset(LoadB->getPointerOperand(), OffsetB, DL);
  return OffsetA == OffsetB && SamePointer(BaseA, BaseB, DL);
}

// whether the handles are read from different descriptors of one table or from the tables of different root parameters.
// they are taken to be of different textures, as two UAVs of a shader are by the converter: two descriptors of one
// texture keep the order of a thread's stores only where the shader stores to one of them twice
bool
DifferentSlots(const Value *A, const Value *B, const DataLayout &DL) {
  auto *LoadA = dyn_cast<LoadInst>(A), *LoadB = dyn_cast<LoadInst>(B);
  if (!LoadA || !LoadB)
    return false;
  int64_t OffsetA = 0, OffsetB = 0;
  auto *BaseA = GetPointerBaseWithConstantOffset(LoadA->getPointerOperand(), OffsetA, DL);
  auto *BaseB = GetPointerBaseWithConstantOffset(LoadB->getPointerOperand(), OffsetB, DL);
  return SamePointer(BaseA, BaseB, DL) ? OffsetA != OffsetB : DifferentSlots(BaseA, BaseB, DL);
}

// whether one thread can run B after A
static bool
Follows(CallInst *A, CallInst *B, LoopInfo &LI) {
  return A == B ? LI.getLoopFor(A->getParent()) != nullptr : isPotentiallyReachable(A, B, nullptr, nullptr, &LI);
}

// the blocks a shader invocation can run after the block, which is one of them if it can run again. LLVM's query gives
// up after 32 blocks, and tessellation adds more. Invocations is the loop MarkInvocationLoop marked, or null
static df_iterator_default_set<BasicBlock *>
RunAfter(BasicBlock *Block, const Loop *Invocations) {
  df_iterator_default_set<BasicBlock *> Seen;
  // the header starts the next invocation
  const bool Inside = Invocations && Invocations->contains(Block);
  if (Inside)
    Seen.insert(Invocations->getHeader());
  for (auto *To : successors(Block))
    for (auto *Reached : depth_first_ext(To, Seen))
      (void)Reached;
  if (Inside)
    Seen.erase(Invocations->getHeader());
  return Seen;
}

// whether every turn of the loop has the same value: one from before the loop, from memory that does not change, or
// computed from such. Seen holds the values that are looked at already
static bool
SameInLoop(const Value *V, const Loop &L, SmallPtrSetImpl<const Value *> &Seen) {
  auto *I = dyn_cast<Instruction>(V);
  if (!I || !L.contains(I) || !Seen.insert(I).second)
    return true;
  if (isa<PHINode, CallBase, AllocaInst>(I) || I->mayWriteToMemory())
    return false;
  if (auto *Load = dyn_cast<LoadInst>(I); I->mayReadFromMemory() && !(Load && Load->getPointerAddressSpace() == 2))
    return false;
  return all_of(I->operands(), [&](const Use &Operand) { return SameInLoop(Operand, L, Seen); });
}

// the four components a store writes, which follow its coordinates, cube face and layer
static const Value *
StoredValue(const CallInst &Store) {
  return *find_if(drop_begin(Store.args(), 2), [](const Use &Operand) { return Operand->getType()->isVectorTy(); });
}

// whether both stores are through one view, each time they run in the loop, the outermost one A is in, or null
static bool
SameView(const CallInst &A, const CallInst &B, const Loop *L, const DataLayout &DL) {
  const Value *View = A.getArgOperand(0);
  SmallPtrSet<const Value *, 8> Seen;
  return SamePointer(View, B.getArgOperand(0), DL) && (!L || SameInLoop(View, *L, Seen));
}

// whether both stores write one value through one view each time they run in the loop. then it does not matter which of
// them Metal keeps. two views can have formats that make other bits of the value
static bool
SameValue(const CallInst &A, const CallInst &B, const Loop *L, const DataLayout &DL) {
  const Value *Stored = StoredValue(A);
  SmallPtrSet<const Value *, 8> Seen;
  return Stored == StoredValue(B) && SameView(A, B, L, DL) && (!L || SameInLoop(Stored, *L, Seen));
}

// the value, for which SameInLoop is true, before an instruction after the loop. Copies holds what is there already
static Value *
ValueAfter(
    Value *V, const Loop &L, const DominatorTree &DT, Instruction *Before, SmallDenseMap<Value *, Value *> &Copies
) {
  auto *I = dyn_cast<Instruction>(V);
  if (!I || !L.contains(I) || DT.dominates(I, Before))
    return V;
  if (auto *Copy = Copies.lookup(V))
    return Copy;
  auto *Copy = I->clone();
  for (auto &Operand : Copy->operands())
    Operand.set(ValueAfter(Operand, L, DT, Before, Copies));
  Copy->insertBefore(Before->getIterator());
  Copies[V] = Copy;
  return Copy;
}

namespace {
struct MovedFence {
  CallInst *Fence;
  Loop *Left;
  // of the stores to the texture in the loop
  SmallVector<BasicBlock *, 2> Stores;
};
} // namespace

// puts the fence behind the loop. it runs only if a store in the loop did: the shader can check an index before it reads
// the descriptor with it, and the descriptor of a texture it does not use need not be there
static void
FenceBehind(const MovedFence &Moved, DominatorTree &DT, LoopInfo &LI) {
  auto &L = *Moved.Left;
  // the block after the loop can be one that is reached without it
  formDedicatedExitBlocks(&L, &DT, &LI, nullptr, false);
  DomTreeUpdater Updater(DT, DomTreeUpdater::UpdateStrategy::Eager);
  auto &Context = Moved.Fence->getContext();
  SSAUpdater Stored;
  Stored.Initialize(Type::getInt1Ty(Context), "stored");
  for (auto *Before : predecessors(L.getHeader()))
    if (!L.contains(Before))
      Stored.AddAvailableValue(Before, ConstantInt::getFalse(Context));
  for (auto *Block : Moved.Stores)
    Stored.AddAvailableValue(Block, ConstantInt::getTrue(Context));
  SmallVector<BasicBlock *, 4> Exits;
  L.getUniqueExitBlocks(Exits);
  for (auto *Exit : Exits) {
    auto *Ran = Stored.GetValueInMiddleOfBlock(Exit);
    auto *Before = &*Exit->getFirstInsertionPt();
    if (!match(Ran, m_One()))
      Before = SplitBlockAndInsertIfThen(Ran, Before->getIterator(), false, nullptr, &Updater, &LI);
    SmallDenseMap<Value *, Value *> Copies;
    auto *After = cast<CallInst>(Moved.Fence->clone());
    After->setArgOperand(0, ValueAfter(Moved.Fence->getArgOperand(0), L, DT, Before, Copies));
    After->insertBefore(Before->getIterator());
  }
}

namespace {
class Texels {
public:
  // Invocations is the loop MarkInvocationLoop marked, or null
  Texels(ScalarEvolution &SE, LoopInfo &LI, const Loop *Invocations, const DataLayout &DL) :
      SE(SE),
      LI(LI),
      Invocations(Invocations),
      DL(DL) {}

  ~Texels() {
    for (auto *Element : Elements)
      Element->eraseFromParent();
  }

  // whether B's texel is another than A's each time B runs after A in the same invocation. Outermost is the loop
  // around all others A is in, or null
  bool
  Apart(CallInst *A, CallInst *B, const Loop *Outermost) {
    SmallVector<Loop *, 4> Common, Other;
    for (auto *L = LI.getLoopFor(A->getParent()); L && L != Invocations; L = L->getParentLoop())
      (L->contains(B->getParent()) ? Common : Other).push_back(L);
    for (auto *L = LI.getLoopFor(B->getParent()); L && L != Invocations; L = L->getParentLoop())
      if (!L->contains(A->getParent()))
        Other.push_back(L);
    if (A == B && Common.empty())
      return false;

    // the coordinates that stay the same in the loops only one of the two is in
    SmallVector<std::pair<const SCEV *, const SCEV *>, 4> Pairs;
    const bool Slices = SameView(*A, *B, Outermost, DL);
    for (auto [CoordA, CoordB] : zip(Coordinates(A, Slices), Coordinates(B, Slices)))
      if (CoordA && CoordB && FixedIn(CoordA, Other) && FixedIn(CoordB, Other))
        Pairs.push_back({CoordA, CoordB});

    // a coordinate differs in one turn of the loops they share
    if (A != B && none_of(Pairs, [&](auto &Pair) { return Unequal(Pair.first, Pair.second); }))
      return false;
    // one that no loop changes differs in any two turns
    if (any_of(Pairs, [&](auto &Pair) {
          return FixedIn(Pair.first, Common) && FixedIn(Pair.second, Common) && Unequal(Pair.first, Pair.second);
        }))
      return true;
    if (Common.size() == 1 && ApartInEachTurn(Common[0], Pairs))
      return true;
    // or two turns differ in one of the loops, and a coordinate that only this loop changes differs with it
    return all_of(Common, [&](Loop *L) {
      return any_of(Pairs, [&](auto &Pair) {
        auto *StepA = Step(Pair.first, L, Common), *StepB = Step(Pair.second, L, Common);
        if (!StepA || StepA != StepB)
          return false;
        auto *Distance = dyn_cast<SCEVConstant>(SE.getMinusSCEV(Pair.first, Pair.second));
        return Distance && (Distance->isZero() || Distance->getAPInt().srem(StepA->getAPInt()) != 0);
      });
    });
  }

private:
  ScalarEvolution &SE;
  LoopInfo &LI;
  const Loop *Invocations;
  const DataLayout &DL;
  std::map<std::pair<Value *, unsigned>, const SCEV *> Components;
  SmallVector<Instruction *, 8> Elements;

  bool
  FixedIn(const SCEV *S, ArrayRef<Loop *> Loops) {
    return all_of(Loops, [&](Loop *L) { return SE.isLoopInvariant(S, L); });
  }

  // what each turn of L adds to the coordinate, a constant, or null where another of the loops changes it as well. a
  // step past any texture's size could come around to a texel again within the turns a thread can take
  const SCEVConstant *
  Step(const SCEV *S, Loop *L, ArrayRef<Loop *> Loops) {
    auto *Sum = dyn_cast<SCEVAddRecExpr>(S);
    if (!Sum || Sum->getLoop() != L || !Sum->isAffine())
      return nullptr;
    auto *Each = dyn_cast<SCEVConstant>(Sum->getStepRecurrence(SE).getPointer());
    if (!Each || Each->isZero() || Each->getAPInt().abs().ugt(1 << 14))
      return nullptr;
    for (auto *Outer : Loops)
      if (Outer != L && !SE.isLoopInvariant(Sum->getStart(), Outer))
        return nullptr;
    return Each;
  }

  // whether a coordinate differs in any two turns of a loop of few turns, told by its value in each. no fixed step
  // leads to the four texels FidelityFX SPD takes with uint2(i % 2, i / 2) * 8
  bool
  ApartInEachTurn(Loop *L, ArrayRef<std::pair<const SCEV *, const SCEV *>> Pairs) {
    unsigned Turns = SE.getSmallConstantMaxTripCount(L);
    if (!Turns || Turns > 16)
      return false;
    auto In = [&](const SCEV *S, unsigned Turn) {
      LoopToScevMapT Map;
      Map[L] = SE.getConstant(APInt(32, Turn));
      return SCEVLoopAddRecRewriter::rewrite(S, Map, SE);
    };
    for (unsigned Later = 1; Later < Turns; Later++)
      for (unsigned Turn = 0; Turn < Later; Turn++)
        if (none_of(Pairs, [&](auto &Pair) {
              auto *First = In(Pair.first, Turn), *Second = In(Pair.second, Later);
              return SE.isLoopInvariant(First, L) && SE.isLoopInvariant(Second, L) && Unequal(First, Second);
            }))
          return false;
    return true;
  }

  // whether the values are a constant other than 0 apart, or equal but for low bits of values that are (LowBits)
  bool
  Unequal(const SCEV *A, const SCEV *B) {
    auto *Distance = SE.getMinusSCEV(A, B);
    if (auto *C = dyn_cast<SCEVConstant>(Distance))
      return !C->isZero();
    auto *Sum = dyn_cast<SCEVAddExpr>(Distance);
    if (!Sum || Sum->getNumOperands() != 2)
      return false;
    const SCEVZeroExtendExpr *Low[2] = {};
    for (const SCEV *Part : Sum->operands()) {
      auto *Negative = dyn_cast<SCEVMulExpr>(Part);
      if (Negative && Negative->getNumOperands() == 2 && Negative->getOperand(0)->isAllOnesValue())
        Low[1] = dyn_cast<SCEVZeroExtendExpr>(Negative->getOperand(1).getPointer());
      else
        Low[0] = dyn_cast<SCEVZeroExtendExpr>(Part);
    }
    return Low[0] && Low[1] && Low[0]->getOperand()->getType() == Low[1]->getOperand()->getType() &&
           Unequal(Low[0]->getOperand(), Low[1]->getOperand());
  }

  // InstCombine writes a sum without a carry as an or, which ScalarEvolution follows only below the lowest set bit
  bool
  IsSum(Value *V, Value *&A, Value *&B) {
    return match(V, m_AddLike(m_Value(A), m_Value(B))) ||
           (match(V, m_Or(m_Value(A), m_Value(B))) && haveNoCommonBitsSet(A, B, SimplifyQuery(DL)));
  }

  static bool
  IsProduct(Value *V, Value *&A, Value *&B) {
    return match(V, m_Mul(m_Value(A), m_Value(B))) || match(V, m_Shl(m_Value(A), m_Value(B)));
  }

  // null for a shift by a value that is not constant. InstCombine writes a product with a power of two as a shift
  const SCEV *
  Product(Value *V, const SCEV *Left, const SCEV *Right) {
    if (cast<BinaryOperator>(V)->getOpcode() == Instruction::Mul)
      return SE.getMulExpr(Left, Right);
    auto *Bits = dyn_cast<SCEVConstant>(Right);
    if (!Bits || Bits->getAPInt().uge(Bits->getAPInt().getBitWidth()))
      return nullptr;
    return SE.getMulExpr(Left, SE.getConstant(APInt(Bits->getAPInt().getBitWidth(), 1) << Bits->getAPInt()));
  }

  // InstCombine writes (x + 2^(n - 1)) & (2^n - 1) as an xor with that bit, also behind an or with bits above the mask.
  // `Value`, whose low bits LowBits follows, with the highest of them flipped, as the sum it was. null for another xor
  const SCEV *
  Flipped(const SCEV *Value, const SCEV *Bit) {
    auto *Constant = dyn_cast_or_null<SCEVConstant>(Bit);
    if (!Value || !Constant || !Constant->getAPInt().isPowerOf2())
      return nullptr;
    const unsigned Bits = Constant->getAPInt().countr_zero() + 1;
    auto IsLow = [&](const SCEV *Part) {
      auto *Low = dyn_cast<SCEVZeroExtendExpr>(Part);
      return Low && SE.getTypeSizeInBits(Low->getOperand()->getType()) == Bits;
    };
    const SCEV *Low = IsLow(Value) ? Value : nullptr;
    if (auto *Sum = dyn_cast<SCEVAddExpr>(Value))
      for (const SCEV *Part : Sum->operands())
        if (IsLow(Part))
          Low = Part;
    if (!Low)
      return nullptr;
    auto *High = SE.getMinusSCEV(Value, Low);
    if (SE.getMinTrailingZeros(High) < Bits)
      return nullptr;
    auto *Moved = SE.getAddExpr(cast<SCEVZeroExtendExpr>(Low)->getOperand(), SE.getConstant(APInt::getSignMask(Bits)));
    return SE.getAddExpr(High, SE.getZeroExtendExpr(Moved, Value->getType()));
  }

  // ScalarEvolution does not look into the elements a sum or a product takes from a vector
  const SCEV *
  Scalar(Value *V) {
    auto Seen = Components.find({V, 0});
    if (Seen != Components.end())
      return Seen->second;
    Value *A, *B;
    ConstantInt *At;
    const SCEV *Found = nullptr;
    if (match(V, m_ExtractElt(m_Value(A), m_ConstantInt(At))) && !isa<Constant>(A))
      Found = Component(A, At->getZExtValue());
    else if (IsSum(V, A, B))
      Found = SE.getAddExpr(Scalar(A), Scalar(B));
    else if (IsProduct(V, A, B))
      Found = Product(V, Scalar(A), Scalar(B));
    else if (match(V, m_Xor(m_Value(A), m_Value(B))))
      Found = Flipped(Scalar(A), Scalar(B));
    if (!Found)
      Found = SE.getSCEV(V);
    Components[{V, 0}] = Found;
    return Found;
  }

  // ScalarEvolution knows no vectors: an element of one that is not followed further is the value that extracts it, or
  // one that does while the analysis runs. it takes a value outside a loop for one the loop does not change, so an
  // extract after the loop V is in does not stand for V
  const SCEV *
  Element(Value *V, unsigned I) {
    auto *Def = dyn_cast<Instruction>(V);
    auto *Home = Def ? LI.getLoopFor(Def->getParent()) : nullptr;
    for (auto *User : V->users())
      if (match(User, m_ExtractElt(m_Specific(V), m_SpecificInt(I))) &&
          LI.getLoopFor(cast<Instruction>(User)->getParent()) == Home)
        return SE.getSCEV(User);
    auto &Block = Def ? *Def->getParent() : cast<Argument>(V)->getParent()->getEntryBlock();
    auto Before = Def && !isa<PHINode>(Def) ? std::next(Def->getIterator()) : Block.getFirstInsertionPt();
    Elements.push_back(
        ExtractElementInst::Create(V, ConstantInt::get(Type::getInt32Ty(V->getContext()), I), "", Before)
    );
    return SE.getSCEV(Elements.back());
  }

  const SCEV *
  Component(Value *V, unsigned I) {
    auto Seen = Components.find({V, I});
    if (Seen != Components.end())
      return Seen->second;
    auto *Found = Follow(V, I);
    Components[{V, I}] = Found;
    return Found;
  }

  const SCEV *
  Follow(Value *V, unsigned I) {
    if (auto *C = dyn_cast<Constant>(V)) {
      auto *Element = C->getAggregateElement(I);
      return Element ? SE.getSCEV(Element) : nullptr;
    }
    Value *A, *B;
    ConstantInt *At;
    if (match(V, m_InsertElt(m_Value(A), m_Value(B), m_ConstantInt(At))))
      return At->equalsInt(I) ? Scalar(B) : Component(A, I);
    if (auto *Shuffle = dyn_cast<ShuffleVectorInst>(V)) {
      int From = Shuffle->getMaskValue(I);
      int Size = cast<FixedVectorType>(Shuffle->getOperand(0)->getType())->getNumElements();
      if (From < 0)
        return nullptr;
      return From < Size ? Component(Shuffle->getOperand(0), From) : Component(Shuffle->getOperand(1), From - Size);
    }
    bool Sum = IsSum(V, A, B);
    if (Sum || IsProduct(V, A, B)) {
      auto *Left = Component(A, I), *Right = Component(B, I);
      if (!Left || !Right)
        return nullptr;
      if (auto *Found = Sum ? SE.getAddExpr(Left, Right) : Product(V, Left, Right))
        return Found;
    }
    if (auto *Masked = LowBits(V, I))
      return Masked;
    return Element(V, I);
  }

  // an element of x & (2^n - 1), as ScalarEvolution writes that of a scalar, or of an or of it and bits above it.
  // FidelityFX SPD takes its texels as group * 32 | (x & 31) and group * 32 | ((x + 16) & 31). IsSum does not see such
  // an or where another element of the vector is unused
  const SCEV *
  LowBits(Value *V, unsigned I) {
    Value *A, *B;
    if (match(V, m_Or(m_Value(A), m_Value(B)))) {
      auto *Left = Component(A, I), *Right = Component(B, I);
      auto Below = [&](const SCEV *Low, const SCEV *High) {
        return SE.getUnsignedRangeMax(Low).getActiveBits() <= SE.getMinTrailingZeros(High);
      };
      if (Left && Right && (Below(Left, Right) || Below(Right, Left)))
        return SE.getAddExpr(Left, Right);
    } else if (match(V, m_And(m_Value(A), m_Value(B)))) {
      auto *Left = Component(A, I);
      auto *Mask = dyn_cast_or_null<SCEVConstant>(Component(B, I));
      if (Left && Mask && Mask->getAPInt().isMask() && !Mask->getAPInt().isAllOnes())
        return SE.getZeroExtendExpr(
            SE.getTruncateExpr(Left, IntegerType::get(V->getContext(), Mask->getAPInt().countr_one())),
            Mask->getType()
        );
    } else if (match(V, m_Xor(m_Value(A), m_Value(B)))) {
      return Flipped(Component(A, I), Component(B, I));
    }
    return nullptr;
  }

  // TexelAddress scales by one or three texels and adds the view's offset, zero for a sparse view.
  // only accesses through the same view can be compared in elements.
  static Value *
  ElementInView(Value *Position) {
    auto One = m_SpecificInt(1), Three = m_SpecificInt(3), Zero = m_SpecificInt(0);
    auto Texels = m_CombineOr(m_Select(m_Value(), One, Three), m_Select(m_Value(), Three, One));
    auto First = m_CombineOr(m_Select(m_Value(), Zero, m_Value()), m_Select(m_Value(), m_Value(), Zero));
    Value *Element;
    if (!match(Position, m_c_Add(m_c_Mul(m_Value(Element), Texels), First)) || match(Element, Texels))
      return nullptr;
    return Element;
  }

  // the access's coordinates and, of an array, its layer. null is one the analysis does not follow. a layer, z of a 3D
  // texture and a typed buffer's element count from the first of their view, so without Slices, for two views, they are
  // left out
  SmallVector<const SCEV *, 4>
  Coordinates(CallInst *Access, bool Slices) {
    SmallVector<const SCEV *, 4> All;
    const auto Name = Callee(*Access);
    // a read can have a sampler before them, and an atomic store has its value there
    const unsigned At = Name.starts_with("air.atomic_store") || Access->getArgOperand(1)->getType()->isPointerTy() ? 2 : 1;
    Value *Position = Access->getArgOperand(At), *Inside;
    // the converter's bounds check: a store past the texture is dropped, so only the other address names a texel. below
    // a sum all ones can
    while (match(Position, m_Select(m_Value(), m_AllOnes(), m_Value(Inside))) ||
           match(Position, m_Select(m_Value(), m_Value(Inside), m_AllOnes())))
      Position = Inside;
    if (Name.contains("texture_buffer")) {
      auto *InView = Slices ? ElementInView(Position) : nullptr;
      return {InView ? Scalar(InView) : nullptr};
    }
    if (auto *Vector = dyn_cast<FixedVectorType>(Position->getType()))
      for (unsigned I = 0; I < (Slices ? Vector->getNumElements() : 2); I++)
        All.push_back(Component(Position, I));
    else
      All.push_back(Scalar(Position));
    if (Slices && (Name.contains("_array") || Name.contains("_cube")))
      All.push_back(Scalar(Access->getArgOperand(At + 1)));
    return All;
  }
};
} // namespace

// FXC adds a counter's step in one vector with other sums, where ScalarEvolution does not find it. such a counter
// gets a step of its own
static void
SplitCounters(LoopInfo &LI, ScalarEvolution &SE) {
  for (auto *L : LI.getLoopsInPreorder()) {
    auto *Latch = L->getLoopLatch();
    if (!Latch)
      continue;
    for (auto &Counter : L->getHeader()->phis()) {
      auto *Next = dyn_cast<ExtractElementInst>(Counter.getIncomingValueForBlock(Latch));
      Value *From;
      Constant *Steps;
      ConstantInt *At;
      if (!Next || !match(Next, m_ExtractElt(m_Add(m_Value(From), m_Constant(Steps)), m_ConstantInt(At))))
        continue;
      auto *Step = dyn_cast_or_null<ConstantInt>(Steps->getAggregateElement(At->getZExtValue()));
      if (!Step || findScalarElement(From, At->getZExtValue()) != &Counter)
        continue;
      SE.forgetLoop(L);
      Next->replaceAllUsesWith(BinaryOperator::CreateAdd(&Counter, Step, "", Next->getIterator()));
      Next->eraseFromParent();
    }
  }
}

// removes the fences no store needs. where long loops of fences hang the GPU, one behind a loop replaces those in it.
// true if the blocks of the function changed
static bool
PlaceFences(Function &F, ArrayRef<CallInst *> Fences, FunctionAnalysisManager &AM) {
  const bool Limit = LimitsLoops(*F.getParent()), Entry = StartsThread(F);
  // what the thread stores before and after the function is not seen here
  bool Known = Entry;
  SmallVector<CallInst *, 8> Stores;
  for (auto &I : instructions(F)) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call || isa<IntrinsicInst>(Call))
      continue;
    // a texture reaches a function of the module through its arguments or through a table, which is not followed
    auto *Called = Call->getCalledFunction();
    if (!Called || (!Called->isDeclaration() && any_of(instructions(*Called), [](Instruction &Inner) {
          auto *Next = dyn_cast<CallInst>(&Inner);
          return Next && (!Next->getCalledFunction() || !Next->getCalledFunction()->isDeclaration() || IsStore(*Next));
        })))
      Known = false;
    if (IsStore(*Call))
      Stores.push_back(Call);
  }
  auto &LI = AM.getResult<LoopAnalysis>(F);
  Loop *Invocations = nullptr;
  for (auto *L : LI) {
    SmallVector<BasicBlock *, 2> Latches;
    L->getLoopLatches(Latches);
    if (any_of(Latches, [](auto *Latch) { return IsMarked(*Latch); }))
      Invocations = L;
  }
  // an irreducible cycle is no loop to LoopInfo
  ReversePostOrderTraversal<Function *> Order(&F);
  if (!Known || containsIrreducibleCFG<BasicBlock *>(Order, LI)) {
    // a function that is called can be called in a loop
    for (auto *Fence : Fences)
      if (Limit && (!Entry || RunAfter(Fence->getParent(), Invocations).count(Fence->getParent())))
        Fence->eraseFromParent();
    return false;
  }

  auto &DL = F.getParent()->getDataLayout();
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  SmallVector<CallInst *, 8> Dropped;
  SmallVector<MovedFence, 8> Moved;
  {
    auto &SE = AM.getResult<ScalarEvolutionAnalysis>(F);
    SplitCounters(LI, SE);
    Texels Texels(SE, LI, Invocations, DL);
    for (auto *Fence : Fences) {
      auto *Store = dyn_cast_or_null<CallInst>(Fence->getPrevNode());
      auto *Handle = Fence->getArgOperand(0);
      Loop *Outermost = nullptr;
      for (auto *L = LI.getLoopFor(Fence->getParent()); L && L != Invocations; L = L->getParentLoop())
        Outermost = L;
      auto *Left = Limit ? Outermost : nullptr; // which the fence has to leave
      if (!Store || !IsStore(*Store) || Store->getArgOperand(0) != Handle) {
        if (Left)
          Dropped.push_back(Fence);
        continue;
      }
      auto After = Limit ? RunAfter(Store->getParent(), Invocations) : df_iterator_default_set<BasicBlock *>();
      auto Follow = [&](CallInst *Later) {
        if (!Limit)
          return Follows(Store, Later, LI);
        return !(Left && Left->contains(Later)) &&
               (After.count(Later->getParent()) ||
                (Store != Later && Store->getParent() == Later->getParent() && Store->comesBefore(Later)));
      };
      bool Needed = any_of(Stores, [&](CallInst *Later) {
        return Follow(Later) && !DifferentSlots(Handle, Later->getArgOperand(0), DL) &&
               !SameValue(*Store, *Later, Outermost, DL) && !Texels.Apart(Store, Later, Outermost);
      });
      if (!Needed || Left)
        Dropped.push_back(Fence);
      SmallPtrSet<const Value *, 8> Seen;
      if (!Needed || !Left || !SameInLoop(Handle, *Left, Seen))
        continue;
      auto *Same = find_if(Moved, [&](auto &Other) {
        return Other.Left == Left && SamePointer(Other.Fence->getArgOperand(0), Handle, DL);
      });
      if (Same == Moved.end())
        Same = Moved.insert(Same, {Fence, Left, {}});
      Same->Stores.push_back(Store->getParent());
    }
  }

  for (auto &Each : Moved)
    FenceBehind(Each, DT, LI);
  for (auto *Fence : Dropped)
    Fence->eraseFromParent();
  return !Moved.empty();
}

PreservedAnalyses
DropTextureFencesPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto Kind = F.getContext().getMDKindID(StoreFenceMetadata);
  SmallVector<CallInst *, 8> Fences;
  for (auto &I : instructions(F))
    if (I.getMetadata(Kind)) {
      Fences.push_back(cast<CallInst>(&I));
      I.setMetadata(Kind, nullptr);
    }
  bool Changed = !Fences.empty() && PlaceFences(F, Fences, AM);
  for (auto &Block : F)
    if (IsMarked(Block))
      Block.getTerminator()->setMetadata(LLVMContext::MD_loop, nullptr);
  if (Changed)
    return PreservedAnalyses::none();
  PreservedAnalyses Kept;
  Kept.preserveSet<CFGAnalyses>();
  return Fences.empty() ? PreservedAnalyses::all() : Kept;
}

// whether Metal has an atomic store in place of the write
static bool
HasAtomicStore(const CallInst &Write) {
  return Callee(Write).ends_with(".v4i32") && !Callee(Write).starts_with("air.write_texture_cube");
}

// writes an atomic store in place of the write. the two take the texel in another order, and the texel offset that some
// versions of AIR have is the atomic's, which is on the same texture
static void
StoreAtomically(CallInst *Write, CallInst *Atomic) {
  auto Kind = Callee(*Write).drop_front(strlen("air.write_")).str();
  if (auto At = Kind.find(".device_coherent"); At != Kind.npos)
    Kind.erase(At, strlen(".device_coherent"));
  auto *Position = Write->getArgOperand(1);
  const bool Array = Write->getArgOperand(2)->getType()->isIntegerTy();
  SmallVector<Value *> Ops{Write->getArgOperand(0), Write->getArgOperand(Array ? 3 : 2), Position};
  if (Array)
    Ops.push_back(Write->getArgOperand(2));
  if (auto *Offset = Atomic->getArgOperand(Array ? 3 : 2);
      Position->getType()->isVectorTy() && Offset->getType() == Position->getType())
    Ops.push_back(Offset);
  IRBuilder<> Builder(Write);
  Ops.push_back(Builder.getInt32(0)); // memory order relaxed
  Ops.push_back(Write->getArgOperand(Write->arg_size() - 1));
  SmallVector<Type *> Types{HandleType(*Write)};
  for (auto *Op : drop_begin(Ops))
    Types.push_back(Op->getType());
  auto Name = "air.atomic_store_explicit_" + Kind;
  auto Declared = mullion::air::typed::GetOrInsertFunction(
      *Write->getModule(), Name, FunctionType::get(Builder.getVoidTy(), Types, false),
      Atomic->getCalledFunction()->getAttributes()
  );
  auto *Store = Builder.CreateCall(Declared, Ops);
  Store->setAttributes(Atomic->getAttributes());
  Write->eraseFromParent();
}

// whether the thread always runs the atomic after the store. in a loop that is in the same turn: the descriptor both
// name can be another one in the next
static bool
AlwaysAfter(CallInst *Atomic, CallInst *Store, const DominatorTree &DT) {
  auto *Block = Store->getParent();
  if (Atomic->getParent() == Block)
    return Store->comesBefore(Atomic);
  df_iterator_default_set<BasicBlock *> Seen;
  Seen.insert(Atomic->getParent());
  for (auto *To : successors(Block))
    for (auto *Reached : depth_first_ext(To, Seen))
      if (succ_empty(Reached) || DT.dominates(Reached, Block))
        return false;
  return !succ_empty(Block);
}

PreservedAnalyses
OrderStoresAfterAtomicsPass::run(Function &F, FunctionAnalysisManager &AM) {
  SmallVector<CallInst *, 8> Atomics, Stores;
  for (auto &I : instructions(F)) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call || isa<IntrinsicInst>(Call))
      continue;
    if (IsAtomic(*Call))
      Atomics.push_back(Call);
    else if (IsStore(*Call))
      Stores.push_back(Call);
  }
  if (Atomics.empty() || Stores.empty())
    return PreservedAnalyses::all();

  auto &LI = AM.getResult<LoopAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &DL = F.getParent()->getDataLayout();
  auto Outermost = [&](CallInst *Call) {
    auto *L = LI.getLoopFor(Call->getParent());
    return L ? L->getOutermostLoop() : nullptr;
  };
  // an irreducible cycle is no loop to LoopInfo, and the texels of its turns are not told apart
  ReversePostOrderTraversal<Function *> Order(&F);
  const bool Irreducible = containsIrreducibleCFG<BasicBlock *>(Order, LI);
  // whether each thread that runs the store runs the atomic too. a discard between them shows: a fragment function has
  // each write in a branch that a discard goes around
  auto Together = [&](CallInst *Atomic, CallInst *Store) {
    return DT.dominates(Atomic, Store) || AlwaysAfter(Atomic, Store, DT);
  };
  // a store after an atomic, and the atomic that shows its texture's usage if it becomes an atomic store
  MapVector<CallInst *, CallInst *> Ordered;
  {
    Texels Texels(AM.getResult<ScalarEvolutionAnalysis>(F), LI, nullptr, DL);
    auto BecomesAtomic = [&](CallInst *Store) {
      auto *Handle = Store->getArgOperand(0);
      if (none_of(Atomics, [&](CallInst *Atomic) {
            return Follows(Atomic, Store, LI) && !DifferentSlots(Atomic->getArgOperand(0), Handle, DL) &&
                   (Irreducible || !Texels.Apart(Atomic, Store, Outermost(Atomic)));
          }))
        return false;
      // a 64-bit texel is stored as two halves, and its atomics are the only ones on it
      auto *Shows = find_if(Atomics, [&](CallInst *Atomic) {
        return Callee(*Atomic).ends_with(".v4i32") && HasAtomicStore(*Store) && Together(Atomic, Store) &&
               SamePointer(Atomic->getArgOperand(0), Handle, DL);
      });
      Ordered.insert({Store, nullptr});
      if (Shows == Atomics.end())
        return false;
      auto *First = Ordered.lookup(*Shows);
      Ordered[Store] = First ? First : *Shows;
      return true;
    };
    // an atomic store is an atomic to the stores after it: Metal does not order a write after it either
    for (size_t Known = 0; Known != Atomics.size();) {
      Known = Atomics.size();
      for (auto *Store : Stores)
        if (!Ordered.lookup(Store) && BecomesAtomic(Store))
          Atomics.push_back(Store);
    }
  }
  for (auto [Store, Shows] : Ordered) {
    if (Shows) {
      // it orders nothing after an atomic store: a read has a fence of its own (OrderReadsPass)
      if (auto *Fence = dyn_cast_or_null<CallInst>(Store->getNextNode());
          Fence && IsTextureFence(*Fence) && Fence->getArgOperand(0) == Store->getArgOperand(0))
        Fence->eraseFromParent();
      StoreAtomically(Store, Shows);
      continue;
    }
    IRBuilder<> Builder(Store);
    AIRBuilder(Builder, nulls()).CreateAtomicFence(MemFlags::Device, ThreadScope::Device);
  }
  if (Ordered.empty())
    return PreservedAnalyses::all();
  PreservedAnalyses Kept;
  Kept.preserveSet<CFGAnalyses>();
  return Kept;
}

// whether what the read returns can decide a branch in the loop, so the loop can wait for it. it can also get there
// through memory of the thread or its threadgroup, which is not followed. a loop that waits for a value it first wrote
// to device memory itself is not seen
static bool
DecidesBranch(CallInst *Read, const Loop &L) {
  constexpr unsigned Device = 1;
  SmallPtrSet<Instruction *, 16> Seen{Read};
  SmallVector<Instruction *, 16> Next{Read};
  while (!Next.empty()) {
    for (auto *User : Next.pop_back_val()->users()) {
      auto *I = cast<Instruction>(User);
      if (!L.contains(I) || !Seen.insert(I).second)
        continue;
      if (I->isTerminator())
        return true;
      if (auto *Store = dyn_cast<StoreInst>(I); Store && Store->getPointerAddressSpace() != Device)
        return true;
      if (auto *Call = dyn_cast<CallInst>(I)) {
        auto *Called = Call->getCalledFunction();
        if (!Called || !Called->isDeclaration() || Called->getName().starts_with("air.atomic.local."))
          return true;
      }
      Next.push_back(I);
    }
  }
  return false;
}

PreservedAnalyses
FenceCoherentReadsPass::run(Function &F, FunctionAnalysisManager &AM) {
  SmallVector<CallInst *, 8> Reads;
  for (auto &I : instructions(F))
    if (auto *Call = dyn_cast<CallInst>(&I);
        Call && IsRead(*Call) && Callee(*Call).contains(".device_coherent") && !Call->use_empty())
      Reads.push_back(Call);
  if (Reads.empty() || LimitsLoops(*F.getParent()))
    return PreservedAnalyses::all();

  auto &LI = AM.getResult<LoopAnalysis>(F);
  auto &DL = F.getParent()->getDataLayout();
  ReversePostOrderTraversal<Function *> Blocks(&F);
  if (!containsIrreducibleCFG<BasicBlock *>(Blocks, LI)) {
    Texels Texels(AM.getResult<ScalarEvolutionAnalysis>(F), LI, nullptr, DL);
    erase_if(Reads, [&](CallInst *Read) {
      auto *L = LI.getLoopFor(Read->getParent());
      return !L || !DecidesBranch(Read, *L->getOutermostLoop()) || Texels.Apart(Read, Read, L->getOutermostLoop());
    });
  }
  bool Any = false;
  for (auto *Read : Reads) {
    auto *Before = dyn_cast_or_null<CallInst>(Read->getPrevNode());
    if (Before && IsTextureFence(*Before) && SamePointer(Before->getArgOperand(0), Read->getArgOperand(0), DL))
      continue;
    TextureFenceBefore(Read);
    Any = true;
  }
  if (!Any)
    return PreservedAnalyses::all();
  PreservedAnalyses Kept;
  Kept.preserveSet<CFGAnalyses>();
  return Kept;
}

// whether the value is computed from what the read returned, each time the thread comes from the read to it without
// another run of the read. Known holds what is looked at already, false while it is
static bool
ComputedFrom(Value *V, CallInst *Read, SmallDenseMap<Value *, bool> &Known) {
  if (V == Read)
    return true;
  auto *I = dyn_cast<Instruction>(V);
  if (!I || I->mayReadOrWriteMemory())
    return false;
  if (auto [At, New] = Known.insert({V, false}); !New)
    return At->second;
  auto From = [&](Value *Part) { return ComputedFrom(Part, Read, Known); };
  bool Found;
  if (auto *Phi = dyn_cast<PHINode>(I)) {
    // the read of a typed buffer is in a branch
    auto *Block = Phi->getParent(), *Start = Read->getParent();
    SmallPtrSet<BasicBlock *, 1> Stop{Block};
    Found = all_of(Phi->blocks(), [&](BasicBlock *Before) {
      return From(Phi->getIncomingValueForBlock(Before)) ||
             (Before != Start && none_of(successors(Start), [&](BasicBlock *To) {
                return To != Block && isPotentiallyReachable(To, Before, &Stop);
              }));
    });
  } else {
    Found = any_of(I->operands(), [&](Use &Operand) { return From(Operand); });
  }
  return Known[V] = Found;
}

namespace {
class ReadOrder {
public:
  ReadOrder(LoopInfo &LI, Texels &Texels, bool Irreducible, const DataLayout &DL) :
      LI(LI),
      Tex(Texels),
      Irreducible(Irreducible),
      DL(DL) {}

  // puts a fence before each access the thread can come to from First, a read, atomic or atomic store, that Metal does
  // not order after it
  bool
  Order(CallInst *First) {
    auto *L = LI.getLoopFor(First->getParent());
    Outermost = L ? L->getOutermostLoop() : nullptr;
    // blocks to go through, and whether First ran again on the way
    SmallSetVector<std::pair<BasicBlock *, unsigned>, 16> Blocks;
    bool Any = false;
    auto From = [&](BasicBlock *Block, BasicBlock::iterator At, bool Again) {
      for (auto &I : make_range(At, Block->end())) {
        auto *Next = dyn_cast<CallInst>(&I);
        if (!Next)
          continue;
        if (Next == First) {
          // what follows an atomic is the same again
          if (!IsRead(*First))
            return;
          Again = true;
        } else if (Needs(First, Next, Again)) {
          FenceBefore(First, Next);
          Any = true;
          return;
        } else if (Orders(First, Next, Again)) {
          return;
        }
      }
      for (auto *To : successors(Block))
        Blocks.insert({To, Again});
    };
    From(First->getParent(), std::next(First->getIterator()), false);
    for (size_t I = 0; I < Blocks.size(); I++) {
      auto [Block, Again] = Blocks[I];
      From(Block, Block->begin(), Again);
    }
    return Any;
  }

private:
  LoopInfo &LI;
  Texels &Tex;
  bool Irreducible;
  const DataLayout &DL;
  const Loop *Outermost = nullptr;
  // what orders a read after an atomic
  static constexpr auto Both = MemFlags(uint32_t(MemFlags::Device) | uint32_t(MemFlags::Texture));

  static MemFlags
  MemoryFor(const CallInst &First) {
    return IsRead(First) ? MemFlags::Texture : Both;
  }

  static bool
  Uses(CallInst *Next, CallInst *Read) {
    SmallDenseMap<Value *, bool> Known;
    return any_of(Next->args(), [&](Use &Operand) { return ComputedFrom(Operand, Read, Known); });
  }

  // whether Next needs a fence to run after First. a read is over before what uses its value
  bool
  Needs(CallInst *First, CallInst *Next, bool Again) {
    if (IsRead(*First) ? !IsAtomic(*Next) && !IsStore(*Next) : !IsRead(*Next) || Next->use_empty())
      return false;
    if (DifferentSlots(First->getArgOperand(0), Next->getArgOperand(0), DL) ||
        (!Irreducible && Tex.Apart(First, Next, Outermost)))
      return false;
    return !IsRead(*First) || Again || !Uses(Next, First);
  }

  // whether every access to First's texel behind Next is in order after First
  bool
  Orders(CallInst *First, CallInst *Next, bool Again) {
    if (Callee(*Next) == "air.atomic.fence") {
      auto *Flags = dyn_cast<ConstantInt>(Next->getArgOperand(0)), *Scope = dyn_cast<ConstantInt>(Next->getArgOperand(2));
      const auto Needed = uint32_t(MemoryFor(*First));
      return Flags && Scope && (Flags->getZExtValue() & Needed) == Needed &&
             Scope->equalsInt(uint32_t(ThreadScope::Device));
    }
    if (!IsRead(*First))
      return false;
    if (IsTextureFence(*Next))
      return SameView(*First, *Next, Outermost, DL);
    // the read is over before an atomic that uses its value, and so before what is behind it, on another texel too
    return IsAtomic(*Next) && !Again && SameView(*First, *Next, Outermost, DL) && Uses(Next, First);
  }

  // behind a read, texture.fence() is enough, or a fence over texture memory if the two are through different views, as
  // either can be one that has no texture.fence()
  void
  FenceBefore(CallInst *First, CallInst *Next) {
    IRBuilder<> Builder(Next);
    if (!IsRead(*First) || !SameView(*First, *Next, Outermost, DL)) {
      AIRBuilder(Builder, nulls()).CreateAtomicFence(MemoryFor(*First), ThreadScope::Device);
      return;
    }
    TextureFenceBefore(Next);
  }
};
} // namespace

PreservedAnalyses
OrderReadsPass::run(Function &F, FunctionAnalysisManager &AM) {
  SmallVector<CallInst *, 8> Atomics, Reads;
  bool Stores = false;
  for (auto &I : instructions(F)) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call)
      continue;
    if (IsAtomic(*Call))
      Atomics.push_back(Call);
    else if (IsRead(*Call) && !Call->use_empty())
      Reads.push_back(Call);
    Stores |= IsStore(*Call);
  }
  if (Reads.empty() || (Atomics.empty() && !Stores))
    return PreservedAnalyses::all();

  auto &LI = AM.getResult<LoopAnalysis>(F);
  auto &DL = F.getParent()->getDataLayout();
  ReversePostOrderTraversal<Function *> Blocks(&F);
  const bool Irreducible = containsIrreducibleCFG<BasicBlock *>(Blocks, LI);
  bool Any = false;
  {
    Texels Texels(AM.getResult<ScalarEvolutionAnalysis>(F), LI, nullptr, DL);
    ReadOrder Order(LI, Texels, Irreducible, DL);
    for (auto *First : concat<CallInst *>(Atomics, Reads))
      Any |= Order.Order(First);
  }
  if (!Any)
    return PreservedAnalyses::all();
  PreservedAnalyses Kept;
  Kept.preserveSet<CFGAnalyses>();
  return Kept;
}

} // namespace llvm::air
