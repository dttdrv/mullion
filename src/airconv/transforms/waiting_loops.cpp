#include "waiting_loops.hpp"
#include "drop_texture_fences.hpp"
#include "../airconv_public.h"
#include "../nt/air_builder.hpp"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include <array>

namespace llvm::air {

static constexpr unsigned Device = 1, ReadOnly = 2; // address spaces

static StringRef
Callee(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  return Call && Call->getCalledFunction() ? Call->getCalledFunction()->getName() : StringRef();
}

static bool
IsTexelExchange(const Instruction &I) {
  return Callee(I).starts_with("air.atomic_compare_exchange_");
}

Value *
Written(Instruction &I) {
  Value *To = nullptr;
  auto Name = Callee(I);
  if (auto *Store = dyn_cast<StoreInst>(&I))
    To = Store->getPointerOperand();
  else if (isa<AtomicRMWInst, AtomicCmpXchgInst, AnyMemIntrinsic>(I))
    To = I.getOperand(0);
  else if (Name.starts_with("air.store."))
    To = I.getOperand(1);
  else if (
      Name.starts_with("air.write_") || Name.starts_with("air.atomic_") ||
      (Name.starts_with("air.atomic.global.") && !Name.starts_with("air.atomic.global.load."))
  )
    To = I.getOperand(0);
  return To && To->getType()->isPointerTy() && To->getType()->getPointerAddressSpace() == Device ? To : nullptr;
}

// whether it reads a texel of a texture the shader can also write
static bool
IsTexelRead(const Instruction &I) {
  if (!Callee(I).starts_with("air.read_texture"))
    return false;
  auto *Access = dyn_cast<ConstantInt>(cast<CallInst>(I).getArgOperand(cast<CallInst>(I).arg_size() - 1));
  return !Access || Access->equalsInt(Texture::acesss_readwrite);
}

// whether it reads a texel of a globallycoherent texture, which another shader can write while this one runs
static bool
IsCoherentRead(const Instruction &I) {
  return Callee(I).starts_with("air.read_texture") && Callee(I).contains(".device_coherent");
}

// whether it calls one of the converter's own functions, which take the address of a typed buffer as a number
static bool
IsOfConverter(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  return Call && Call->getCalledFunction() && !Call->getCalledFunction()->isDeclaration();
}

static bool
WritesDevice(Instruction &I) {
  // marking a texel reader readonly instead would let LLVM hoist it out of a waiting loop
  return Written(I) || (IsOfConverter(I) && !Callee(I).contains("_texel_read") && I.mayWriteToMemory());
}

static bool
MayShareMemory(Value *A, Value *B, const DataLayout &DL) {
  SmallVector<const Value *, 4> OfA, OfB;
  getUnderlyingObjects(A, OfA, nullptr, 0);
  getUnderlyingObjects(B, OfB, nullptr, 0);
  return any_of(OfA, [&](auto *BaseA) {
    return any_of(OfB, [&](auto *BaseB) { return !DifferentSlots(BaseA, BaseB, DL); });
  });
}

namespace {
// a scalar, or an element of a vector, as a turn of the loop has it
struct Element {
  Value *V = nullptr;
  unsigned Lane = 0, Turn = 0;
  bool operator==(const Element &) const = default;
};

// what the part was made of, through the instructions that put vectors together and take them apart
Element
Origin(Element Of) {
  while (true) {
    auto *Extract = dyn_cast<ExtractElementInst>(Of.V);
    auto *Insert = dyn_cast<InsertElementInst>(Of.V);
    auto *Shuffle = dyn_cast<ShuffleVectorInst>(Of.V);
    auto *Whole = dyn_cast<Constant>(Of.V);
    auto *Index = Extract  ? dyn_cast<ConstantInt>(Extract->getIndexOperand())
                  : Insert ? dyn_cast<ConstantInt>(Insert->getOperand(2))
                           : nullptr;
    if (Index && Extract) {
      Of = {Extract->getVectorOperand(), unsigned(Index->getZExtValue()), Of.Turn};
    } else if (Index) {
      Of = Index->equalsInt(Of.Lane) ? Element{Insert->getOperand(1), 0, Of.Turn}
                                     : Element{Insert->getOperand(0), Of.Lane, Of.Turn};
    } else if (Shuffle && Shuffle->getMaskValue(Of.Lane) >= 0) {
      const unsigned At = Shuffle->getMaskValue(Of.Lane);
      const unsigned Width = cast<FixedVectorType>(Shuffle->getOperand(0)->getType())->getNumElements();
      Of = {Shuffle->getOperand(At >= Width), At % Width, Of.Turn};
    } else {
      auto *One = Whole && Whole->getType()->isVectorTy() ? Whole->getAggregateElement(Of.Lane) : nullptr;
      return Whole ? Element{One ? One : Whole} : Of;
    }
  }
}

class Loops {
public:
  Loops(Function &F, FunctionAnalysisManager &AM, bool Coherent) :
      F(F),
      Coherent(Coherent),
      LI(AM.getResult<LoopAnalysis>(F)),
      PDT(AM.getResult<PostDominatorTreeAnalysis>(F)),
      SE(AM.getResult<ScalarEvolutionAnalysis>(F)) {}

  bool
  End() {
    FindDependent();
    return all_of(LI.getLoopsInPreorder(), [&](Loop *L) {
      return none_of(L->blocks(), [&](auto *Block) { return Dependent.contains(Block->getTerminator()); }) ||
             HasFewTurns(*L) || LeavesAtOnce(*L);
    });
  }

private:
  Function &F;
  const bool Coherent; // whether a globallycoherent texture that is only read can be one that the function writes
  const LoopInfo &LI;
  const PostDominatorTree &PDT;
  ScalarEvolution &SE;
  SmallPtrSet<Value *, 32> Dependent; // what the reads can decide: values, variables of the thread and branches
  SmallVector<Value *, 32> Next;      // those whose users are still to be added

  void
  Depend(Value *V) {
    if (Dependent.insert(V).second)
      Next.push_back(V);
  }

  // adds the variables of the thread that the instruction can write, each as a whole
  void
  DependVariablesOf(Instruction &I) {
    if (!I.mayWriteToMemory())
      return;
    auto *Call = dyn_cast<CallInst>(&I);
    for (Value *Operand : Call ? Call->args() : I.operands()) {
      if (!Operand->getType()->isPointerTy())
        continue;
      Depend(getUnderlyingObject(Operand, 0));
    }
  }

  // adds what depends on the way that the branch takes: the values and variables that its ways bring together or set,
  // and what a loop that it leaves changes in each turn
  void
  DependOnWayOf(Instruction &Branch) {
    auto *Block = Branch.getParent();
    auto *Node = PDT.getNode(Block);
    auto *Behind = Node && Node->getIDom() ? Node->getIDom()->getBlock() : nullptr;
    SmallPtrSet<BasicBlock *, 16> OnOne, OnSeveral;
    for (auto *Successor : successors(Block)) {
      SmallPtrSet<BasicBlock *, 16> Way{Successor};
      SmallVector<BasicBlock *, 16> Blocks{Successor};
      while (!Blocks.empty())
        if (auto *Reached = Blocks.pop_back_val(); Reached != Behind)
          for (auto *Following : successors(Reached))
            if (Way.insert(Following).second)
              Blocks.push_back(Following);
      for (auto *Reached : Way)
        if (!OnOne.insert(Reached).second)
          OnSeveral.insert(Reached);
    }
    for (auto *Reached : OnSeveral)
      for (auto &Phi : Reached->phis())
        Depend(&Phi);
    for (auto *Reached : OnOne) {
      if (Reached == Behind)
        continue;
      for (auto &I : *Reached)
        DependVariablesOf(I);
    }
    for (auto *L = LI.getLoopFor(Block); L; L = L->getParentLoop())
      if (L->isLoopExiting(Block))
        for (auto &Phi : L->getHeader()->phis())
          Depend(&Phi);
  }

  static bool
  IsOfTexture(const Instruction &I) {
    return Callee(I).contains("texture") && !Callee(I).contains("texture_buffer");
  }

  // whether the instruction can read what the other one writes. two views can be of one buffer or texture, and a loop
  // that waits through one of them sees what other runs store through the other
  bool
  MaySee(Instruction &Read, Instruction &Write) {
    if (!Read.mayReadFromMemory() || (!IsOfConverter(Read) && none_of(Read.operands(), [](Value *Of) {
          return Of->getType()->isPointerTy() && Of->getType()->getPointerAddressSpace() == Device;
        })))
      return false;
    auto Name = Callee(Read);
    const bool Writable = !Name.contains("texture") || IsTexelRead(Read) || (Coherent && IsCoherentRead(Read)) ||
                          Name.starts_with("air.atomic_");
    return Writable && IsOfTexture(Read) == IsOfTexture(Write);
  }

  void
  FindDependent() {
    SmallVector<Instruction *, 16> Writes;
    for (auto &I : instructions(F))
      if (WritesDevice(I))
        Writes.push_back(&I);
    for (auto &I : instructions(F))
      if (any_of(Writes, [&](Instruction *Write) { return MaySee(I, *Write); }))
        Depend(&I);
    while (!Next.empty()) {
      auto *V = Next.pop_back_val();
      if (auto *I = dyn_cast<Instruction>(V); I && I->isTerminator())
        DependOnWayOf(*I);
      for (auto *User : V->users())
        if (auto *I = dyn_cast<Instruction>(User)) {
          Depend(I);
          DependVariablesOf(*I);
        }
    }
  }

  // whether the loop is known to end after a number of turns that takes no long time, with the known ones around it
  bool
  HasFewTurns(const Loop &L) {
    uint64_t Turns = SE.getSmallConstantMaxTripCount(&L);
    for (auto *Around = L.getParentLoop(); Around; Around = Around->getParentLoop())
      Turns *= std::max(1u, SE.getSmallConstantMaxTripCount(Around));
    return Turns && Turns <= 4096;
  }

  // a way through the first turns of a loop
  struct Path {
    BasicBlock *Block = nullptr;
    unsigned Turn = 0;
    std::array<SmallDenseMap<BasicBlock *, BasicBlock *, 8>, 3> From; // the block that each was reached from
    SmallVector<std::pair<Element, bool>, 4> Known;                   // the conditions that are decided
  };

  // what a texel exchange compares with, if the load is from its variable, or null: the converter's exchange has one of
  // its own, which it sets before
  static Value *
  Compared(LoadInst &Load) {
    StoreInst *Only = nullptr;
    if (auto *Variable = dyn_cast<AllocaInst>(Load.getPointerOperand()))
      for (auto *User : Variable->users()) {
        auto *Store = dyn_cast<StoreInst>(User);
        if (Store ? Only || Store->getValueOperand()->getType() != Load.getType() : !isa<LoadInst>(User) && !IsTexelExchange(*cast<Instruction>(User)))
          return nullptr;
        if (Store)
          Only = Store;
      }
    return Only ? Only->getValueOperand() : nullptr;
  }

  // whether each turn has the same value, before anything moves it out of the loop
  static bool
  IsSameInEachTurn(Value *V, const Loop &L, unsigned Depth = 0) {
    auto *I = dyn_cast<Instruction>(V);
    if (!I || !L.contains(I))
      return true;
    auto *Load = dyn_cast<LoadInst>(I);
    if (Depth == 8 || isa<PHINode, CallInst>(I) ||
        (Load ? Load->getPointerAddressSpace() != ReadOnly : I->mayReadOrWriteMemory()))
      return false;
    return all_of(I->operands(), [&](Value *Operand) { return IsSameInEachTurn(Operand, L, Depth + 1); });
  }

  using OnPath = function_ref<Element(Value *, unsigned)>; // what a value of the turn is on a path

  // whether no part of a vector gets lost if one looks at the operands alone
  static bool
  IsScalar(const Instruction &I) {
    return !I.getType()->isVectorTy() && none_of(I.operands(), [](auto &Of) { return Of->getType()->isVectorTy(); });
  }

  // whether the values are equal, by what they are made of: the converter checks the bounds of a view for the value
  // loaded and for the address, and reads its table for each. of the loads only one of read-only memory has the same
  // value twice
  bool
  IsSame(Element A, Element B, OnPath Part, unsigned Depth = 0) {
    if (A == B)
      return true;
    auto *First = dyn_cast<Instruction>(A.V), *Second = dyn_cast<Instruction>(B.V);
    auto *Load = dyn_cast<LoadInst>(A.V);
    return First && Second && A.Lane == B.Lane && Depth < 8 && First->isSameOperationAs(Second) &&
           (Load ? Load->getPointerAddressSpace() == ReadOnly
                 : isa<ICmpInst, GetElementPtrInst, CastInst, BinaryOperator>(First) && IsScalar(*First)) &&
           equal(First->operands(), Second->operands(), [&](Value *Of, Value *Other) {
             return IsSame(Part(Of, A.Turn), Part(Other, B.Turn), Part, Depth + 1);
           });
  }

  static Element
  AsIs(Value *V, unsigned Turn) {
    return {V, 0, Turn};
  }

  // whether the address of a load is that of an exchange. where the load has the offset or 0, the exchange has the
  // address or null, and so no mask that the bounds of the path make needless
  bool
  IsSameAddress(Element Load, Element Exchange, const Path &On, OnPath Part) {
    using namespace PatternMatch;
    if (IsSame(Load, Exchange, Part))
      return true;
    Value *Masked;
    const APInt *Mask;
    auto *First = dyn_cast<Instruction>(Load.V), *Second = dyn_cast<Instruction>(Exchange.V);
    if (!First || !IsScalar(*First))
      return false;
    if (match(Load.V, m_And(m_Value(Masked), m_LowBitMask(Mask))))
      return IsSame(Part(Masked, Load.Turn), Exchange, Part) && any_of(On.Known, [&](auto &Known) {
               auto *Bounds = dyn_cast<ICmpInst>(Known.first.V);
               return Bounds && IsScalar(*Bounds) && Known.second && Bounds->getPredicate() == ICmpInst::ICMP_ULT &&
                      IsSame({Bounds->getOperand(0), 0, Known.first.Turn}, Exchange, AsIs) &&
                      SE.getUnsignedRangeMax(SE.getSCEV(Bounds->getOperand(1))).ule(*Mask);
             });
    return Second && isa<GetElementPtrInst, CastInst>(First) && First->isSameOperationAs(Second) &&
           equal(First->operands(), Second->operands(), [&](Value *Of, Value *Other) {
             return IsSameAddress(Part(Of, Load.Turn), Part(Other, Exchange.Turn), On, Part);
           });
  }

  // whether no other exchange and no 16-bit store to a coherent view is on the path from the instruction that got the
  // word's value to the exchange. every run does these, and through any view, as two can be of one buffer
  bool
  HoldsUntil(Instruction &From, unsigned Since, AtomicCmpXchgInst &Exchange, unsigned Turn, const Path &On) {
    for (Instruction *I = &Exchange;;) {
      if (auto *Before = I->getPrevNode()) {
        I = Before;
      } else {
        auto *Block = I->getParent(), *Previous = On.From[Turn].lookup(Block);
        if (!Previous)
          return false;
        Turn -= Block == LI.getLoopFor(Exchange.getParent())->getHeader();
        I = Previous->getTerminator();
      }
      if (I == &From && Turn == Since)
        return true;
      if ((isa<AtomicCmpXchgInst>(I) || Callee(*I).starts_with("air.store.")) && Written(*I))
        return false;
    }
  }

  // whether the exchange compares with what its word held in this turn or the one before: loaded from it, or returned
  // by the exchange itself. outside of the view it compares with 0, and gets it
  bool
  ComparesWithWord(
      AtomicCmpXchgInst &Exchange, unsigned Turn, const Path &On, const Loop &L, Element &Undecided, unsigned Depth
  ) {
    auto Part = [&](Value *V, unsigned Turn) { return Evaluate({V, 0, Turn}, On, L, Undecided, Depth + 1, false); };
    const auto With = Part(Exchange.getCompareOperand(), Turn), Word = Part(Exchange.getPointerOperand(), Turn);
    if (auto *Known = dyn_cast<Constant>(With.V))
      return Known->isNullValue() && isa<ConstantPointerNull>(Word.V);
    auto *Member = dyn_cast<ExtractValueInst>(With.V);
    const auto Whole = Member ? Part(Member->getAggregateOperand(), With.Turn) : With;
    auto *From = dyn_cast<Instruction>(Whole.V);
    // a globallycoherent view has a load of its own
    const bool Loads = From && (isa<LoadInst>(From) || Callee(*From).starts_with("air.atomic.global.load."));
    if (!From || !(Member ? From == &Exchange : Loads) ||
        With.V->getType() != Exchange.getCompareOperand()->getType())
      return false;
    return IsSameAddress(Part(From->getOperand(0), Whole.Turn), Word, On, Part) &&
           HoldsUntil(*From, Whole.Turn, Exchange, Turn, On);
  }

  // the constant or the instruction that the part is, on the path and if each exchange returned what it compared with.
  // Undecided is the condition of a select that keeps it from being known. without Exchanged, what an exchange on a
  // buffer returned stays that
  Element
  Evaluate(Element Of, const Path &On, const Loop &L, Element &Undecided, unsigned Depth = 0, bool Exchanged = true) {
    while (true) {
      Of = Origin(Of);
      auto *I = dyn_cast<Instruction>(Of.V);
      const bool Outside = !I || !L.contains(I);
      if (IsSameInEachTurn(Of.V, L))
        Of.Turn = 0;
      for (auto &[Condition, Is] : On.Known)
        if (IsSame(Condition, Of, AsIs))
          return {ConstantInt::getBool(F.getContext(), Is)};
      // a select from before the loop can be the address in a view
      if (Outside && !isa_and_nonnull<SelectInst>(I))
        return Of;
      if (Depth == 12)
        return Of;
      auto Operand = [&](unsigned At) {
        auto *From = I->getOperand(At);
        return Evaluate(
            {From, From->getType()->isVectorTy() ? Of.Lane : 0, Of.Turn}, On, L, Undecided, Depth + 1, Exchanged
        );
      };
      if (auto *Phi = dyn_cast<PHINode>(I)) {
        const bool Carried = Phi->getParent() == L.getHeader();
        auto *From = On.From[Of.Turn].lookup(Phi->getParent());
        if (!From)
          return Of;
        Of = {Phi->getIncomingValueForBlock(From), Of.Lane, Of.Turn - Carried};
      } else if (auto *Load = dyn_cast<LoadInst>(I)) {
        auto *Value = Compared(*Load);
        if (!Value)
          return Of;
        Of.V = Value;
      } else if (auto *Member = dyn_cast<ExtractValueInst>(I)) {
        // each run does an exchange on a buffer. one that compares with what its word held goes on until no other run
        // comes between. with any other value, as a lock's, it waits for another run to store it. one from before the
        // loop is not done again
        const auto Whole = Evaluate({Member->getAggregateOperand(), 0, Of.Turn}, On, L, Undecided, Depth + 1, Exchanged);
        auto *Exchange = dyn_cast<AtomicCmpXchgInst>(Whole.V);
        if (!Exchange || !Exchanged || !L.contains(Exchange) ||
            !ComparesWithWord(*Exchange, Whole.Turn, On, L, Undecided, Depth))
          return Of;
        if (Member->getIndices()[0])
          return {ConstantInt::getTrue(I->getContext())};
        Of = {Exchange->getCompareOperand(), 0, Whole.Turn};
      } else if (auto *Choice = dyn_cast<SelectInst>(I)) {
        // the converter's 0 for a view without a texture: every read and exchange gives it there
        using namespace PatternMatch;
        if (match(
                Choice,
                m_Select(
                    m_SpecificICmp(
                        ICmpInst::ICMP_EQ, m_And(m_Value(), m_SpecificInt(SM50_TEXTURE_METADATA_UNBOUND)), m_Zero()
                    ),
                    m_Value(), m_Zero()
                )
            )) {
          Of.V = Choice->getTrueValue();
          continue;
        }
        auto Condition = Operand(0);
        if (auto *Known = dyn_cast<ConstantInt>(Condition.V)) {
          auto *Arm = Known->isOne() ? Choice->getTrueValue() : Choice->getFalseValue();
          Of = {Arm, Arm->getType()->isVectorTy() ? Of.Lane : 0, Of.Turn};
          continue;
        }
        Undecided = Condition;
        return Of;
      } else {
        auto *Known = IsTexelExchange(*I) ? ConstantInt::getTrue(I->getContext()) : Fold(*I, Operand);
        return Known ? Element{Known} : Of;
      }
    }
  }

  Constant *
  Fold(Instruction &I, function_ref<Element(unsigned)> Operand) {
    if (!isa<ICmpInst, BinaryOperator, CastInst>(I) || !IsScalar(I))
      return nullptr;
    SmallVector<Element, 2> Of;
    SmallVector<Constant *, 2> Known;
    for (unsigned At = 0; At < I.getNumOperands(); At++) {
      Of.push_back(Operand(At));
      auto *One = dyn_cast<Constant>(Of[At].V);
      if (One && ((I.getOpcode() == Instruction::And && One->isNullValue()) ||
                  (I.getOpcode() == Instruction::Or && One->isAllOnesValue())))
        return One;
      if (One)
        Known.push_back(One);
    }
    if (auto *Comparison = dyn_cast<ICmpInst>(&I); Comparison && Of[0] == Of[1])
      return ConstantInt::getBool(I.getContext(), Comparison->isTrueWhenEqual());
    return Known.size() == Of.size() ? ConstantFoldInstOperands(&I, Known, F.getParent()->getDataLayout()) : nullptr;
  }

  // whether every way through the loop leaves it before a fourth turn if each exchange returns what it compared with.
  // not for a loop around another, whose turns a path does not tell apart
  bool
  LeavesAtOnce(const Loop &L) {
    if (!L.isInnermost())
      return false;
    SmallVector<Path, 8> Paths;
    Paths.emplace_back().Block = L.getHeader();
    for (unsigned Steps = 0; !Paths.empty(); Steps++) {
      if (Steps == 1024)
        return false;
      auto On = Paths.pop_back_val();
      auto *Branch = dyn_cast<CondBrInst>(On.Block->getTerminator());
      Element Undecided, Condition;
      if (Branch)
        Condition = Evaluate({Branch->getCondition(), 0, On.Turn}, On, L, Undecided);
      auto *Known = dyn_cast_or_null<ConstantInt>(Condition.V);
      // both outcomes, each with the condition known when the branch is looked at again
      if (Branch && !Known) {
        for (bool Is : {false, true}) {
          Paths.push_back(On);
          Paths.back().Known.push_back({Undecided.V ? Undecided : Condition, Is});
        }
        continue;
      }
      for (auto *To : successors(On.Block)) {
        if (!L.contains(To) || (Known && To != Branch->getSuccessor(Known->isZero())))
          continue;
        auto Way = On;
        if (To == L.getHeader() && ++Way.Turn == Way.From.size())
          return false;
        Way.From[Way.Turn][To] = On.Block;
        Way.Block = To;
        Paths.push_back(std::move(Way));
      }
    }
    return true;
  }
};
} // namespace

bool
EndsWithoutWrites(Function &F, FunctionAnalysisManager &AM, bool Coherent) {
  // the shader's own functions are inlined, and those of the converter end
  auto &LI = AM.getResult<LoopAnalysis>(F);
  ReversePostOrderTraversal<Function *> Order(&F);
  if (containsIrreducibleCFG<BasicBlock *>(Order, LI)) // a cycle that is no loop
    return false;
  return LI.empty() || Loops(F, AM, Coherent).End();
}

PreservedAnalyses
CheckLoopsPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (F.hasFnAttribute(kIfLoopsEnd) && EndsWithoutWrites(F, AM))
    F.removeFnAttr(kIfLoopsEnd);
  return PreservedAnalyses::all();
}

// the fragment function's sample index, or null
static Argument *
SampleIndex(const Function &F) {
  auto *Entries = F.getParent()->getNamedMetadata("air.fragment");
  if (!Entries)
    return nullptr;
  for (auto *Entry : Entries->operands())
    if (mdconst::dyn_extract_or_null<Function>(Entry->getOperand(0)) == &F)
      for (auto &Input : cast<MDNode>(Entry->getOperand(2))->operands())
        if (any_of(cast<MDNode>(Input)->operands(), [](auto &Part) {
              auto *Text = dyn_cast<MDString>(Part);
              return Text && Text->getString() == "air.sample_id";
            }))
          return F.getArg(mdconst::extract<ConstantInt>(cast<MDNode>(Input)->getOperand(0))->getZExtValue());
  return nullptr;
}

PreservedAnalyses
ReadPerSamplePass::run(Function &F, FunctionAnalysisManager &AM) {
  auto *Sample = SampleIndex(F);
  if (!Sample)
    return PreservedAnalyses::all();
  // Orders has what a coherent read stays behind: every write, whatever its memory, and the barriers
  SmallVector<Instruction *, 8> Writes, Exchanges, Orders, Reads;
  for (auto &I : instructions(F)) {
    if (Callee(I).starts_with("air.write_texture") || Callee(I).starts_with("air.atomic_"))
      Writes.push_back(&I);
    else if (isa<AtomicCmpXchgInst>(I) && Written(I))
      Exchanges.push_back(&I);
    if (WritesDevice(I) || Callee(I) == "air.atomic.fence")
      Orders.push_back(&I);
  }
  if (Orders.empty())
    return PreservedAnalyses::all();
  auto &DL = F.getParent()->getDataLayout();
  auto &LI = AM.getResult<LoopAnalysis>(F);
  auto IsBehindWrite = [&](Instruction &Read) {
    return any_of(Writes, [&](Instruction *Write) {
      return MayShareMemory(Write->getOperand(0), Read.getOperand(0), DL) &&
             isPotentiallyReachable(Write, &Read, nullptr, nullptr, &LI);
    });
  };
  auto IsOrdered = [&](Instruction &Read) {
    return any_of(Orders, [&](Instruction *Before) {
      return isPotentiallyReachable(Before, &Read, nullptr, nullptr, &LI);
    });
  };
  auto IsExchangedInLoop = [&](LoadInst &Load) {
    auto *L = Load.getPointerAddressSpace() == Device ? LI.getLoopFor(Load.getParent()) : nullptr;
    return L && any_of(Exchanges, [&](Instruction *Exchange) {
             return L->contains(Exchange) && MayShareMemory(Exchange->getOperand(0), Load.getPointerOperand(), DL);
           });
  };
  auto Finds = [&](bool Coherent) {
    Reads.clear();
    auto IsReadLate = [&](Instruction &I) {
      return (Coherent && IsCoherentRead(I) && IsOrdered(I)) || (IsTexelRead(I) && IsBehindWrite(I));
    };
    for (auto &I : instructions(F))
      if (auto *Load = dyn_cast<LoadInst>(&I); Load ? IsExchangedInLoop(*Load) : IsReadLate(I))
        Reads.push_back(&I);
    return !Reads.empty() && EndsWithoutWrites(F, AM, Coherent);
  };
  if (!Finds(true) && !Finds(false))
    return PreservedAnalyses::all();
  for (auto *I : Reads) {
    IRBuilder<> Builder(I);
    auto *Nothing = Builder.CreateLShr(Sample, 8);
    auto *Read = dyn_cast<CallInst>(I);
    if (!Read) {
      I->setOperand(0, Builder.CreateGEP(Builder.getInt8Ty(), I->getOperand(0), Nothing));
      continue;
    }
    // from AIR 2.8 on a read has a sampler before its position
    const unsigned At = Read->getArgOperand(1)->getType()->isPointerTy() ? 2 : 1;
    auto *Position = Read->getArgOperand(At);
    if (!Position->getType()->isVectorTy()) {
      Read->setArgOperand(At, Builder.CreateAdd(Position, Nothing));
      continue;
    }
    auto *First = Builder.CreateAdd(Builder.CreateExtractElement(Position, uint64_t(0)), Nothing);
    Read->setArgOperand(At, Builder.CreateInsertElement(Position, First, uint64_t(0)));
  }
  PreservedAnalyses Kept;
  Kept.preserveSet<CFGAnalyses>();
  return Kept;
}

} // namespace llvm::air
