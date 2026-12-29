#pragma once
// Bit tests for a compact switch (Sayle, 2003), then share the
// identical prefix of two pure arms. Keep the default path separate.
// No operations are speculated and floating-point flags are preserved.
#include <llvm/ADT/DenseMap.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Module.h>
#include <bit>
#include <cstdint>
#include <algorithm>
#include <optional>
#include <memory>

namespace mullion::switch_meld {
using namespace llvm;

struct Plan {
  SwitchInst *dispatch;
  BasicBlock *left, *right, *fallback, *join;
  uint32_t base, a, b, prefix;
  bool bounded;
};

inline bool pure(const Instruction &i, bool speculate) {
  if (i.hasMetadataOtherThanDebugLoc() || i.mayHaveSideEffects() || i.mayReadOrWriteMemory() ||
      i.getType()->isPointerTy())
    return false;
  if (auto *call = dyn_cast<CallInst>(&i)) {
    auto *f = call->getCalledFunction();
    if (speculate || !f || !call->doesNotAccessMemory() || call->isConvergent() ||
        !call->doesNotThrow() || !call->hasFnAttr(Attribute::WillReturn) || call->hasOperandBundles() ||
        call->isTailCall() || !f->isDeclaration())
      return false;
    auto n = f->getName();
    return n.starts_with("air.dot.") || n.starts_with("air.fast_saturate.") ||
           n.starts_with("air.fast_sqrt.") || n.starts_with("air.fast_rsqrt.") ||
           n.starts_with("air.fast_fabs.") || n.starts_with("air.fma.") ||
           n.starts_with("air.fast_fmin.") || n.starts_with("air.fast_fmax.");
  }
  // No division, memory access, control-flow, freeze, strict floating
  // point or convergent operations may be speculated into another arm.
  switch (i.getOpcode()) {
  case Instruction::Add: case Instruction::Sub: case Instruction::Mul:
  case Instruction::And: case Instruction::Or: case Instruction::Xor:
  case Instruction::FAdd: case Instruction::FSub: case Instruction::FMul:
  case Instruction::FNeg: case Instruction::ICmp: case Instruction::FCmp:
  case Instruction::InsertElement: case Instruction::ExtractElement:
  case Instruction::Select: case Instruction::BitCast: case Instruction::ShuffleVector:
    return true;
  default:
    return false;
  }
}

inline bool fiveBits(Value *v, unsigned depth = 6) {
  if (!depth)
    return false;
  if (auto *k = dyn_cast<ConstantInt>(v))
    return k->getValue().ult(32);
  if (auto *op = dyn_cast<BinaryOperator>(v); op && op->getOpcode() == Instruction::And)
    return fiveBits(op->getOperand(1), depth - 1);
  if (auto *sel = dyn_cast<SelectInst>(v))
    return fiveBits(sel->getFalseValue(), depth - 1) && fiveBits(sel->getTrueValue(), depth - 1);
  return false;
}

inline std::optional<Plan> match(SwitchInst &sw) {
  auto *fn = sw.getFunction();
  if (!sw.getCondition()->getType()->isIntegerTy(32) || sw.getNumCases() < 4 || sw.getNumCases() > 32 ||
      sw.hasMetadataOtherThanDebugLoc() || fn->hasFnAttribute(Attribute::StrictFP))
    return {};
  BasicBlock *left = nullptr, *right = nullptr, *fallback = sw.getDefaultDest(), *join = nullptr;
  uint32_t lo = UINT32_MAX, hi = 0;
  for (auto c : sw.cases()) {
    auto *succ = c.getCaseSuccessor();
    if (succ == fallback)
      return {};
    if (!left)
      left = succ;
    else if (succ != left && !right)
      right = succ;
    else if (left != succ && right != succ)
      return {};
    auto k = uint32_t(c.getCaseValue()->getZExtValue());
    lo = std::min(lo, k);
    hi = std::max(hi, k);
  }
  if (!left || !right || hi - lo > 31)
    return {};
  uint32_t base = hi < 32 ? 0 : lo;
  uint32_t a = 0, b = 0;
  for (auto c : sw.cases()) {
    auto &group = c.getCaseSuccessor() == left ? a : b;
    group |= 1u << (uint32_t(c.getCaseValue()->getZExtValue()) - base);
  }
  if (std::popcount(a) < std::popcount(b)) {
    std::swap(a, b);
    std::swap(left, right);
  }
  if (std::popcount(a) < 3)
    return {};
  for (auto *arm : {left, right, fallback}) {
    if (arm == sw.getParent() || arm->hasAddressTaken() || arm->getUniquePredecessor() != sw.getParent() ||
        !arm->phis().empty() || !isa<UncondBrInst>(arm->getTerminator()) || arm->size() > 96)
      return {};
    if (!join)
      join = arm->getSingleSuccessor();
    if (arm->getSingleSuccessor() != join)
      return {};
    for (auto &i : *arm)
      if (!i.isTerminator() && !pure(i, false))
        return {};
  }
  if (!join || join == sw.getParent() || join == left || join == right || join == fallback || join->phis().empty() ||
      !join->hasNPredecessors(3))
    return {};
  for (auto &phi : join->phis())
    if (!phi.getType()->isIntOrIntVectorTy() && !phi.getType()->isFPOrFPVectorTy())
      return {};
  for (auto *arm : {left, right})
    for (auto &i : *arm)
      for (User *user : i.users()) {
        auto *use = dyn_cast<Instruction>(user);
        if (!use || (use->getParent() != arm && !(isa<PHINode>(use) && use->getParent() == join)))
          return {};
      }
  DenseMap<Value *, Value *> mapped;
  auto l = left->begin(), r = right->begin();
  uint32_t common = 0;
  while (!l->isTerminator() && !r->isTerminator()) {
    // Compare the entire operation, including all operands, flags and
    // call attributes after renaming matched SSA definitions. Metadata
    // other than debug locations is excluded above.
    std::unique_ptr<Instruction, ValueDeleter> copy(r->clone());
    for (auto &op : copy->operands())
      if (auto it = mapped.find(op.get()); it != mapped.end())
        op.set(it->second);
    if (!copy->isIdenticalTo(&*l))
      break;
    mapped[&*r] = &*l;
    ++l;
    ++r;
    ++common;
  }
  if (common < 4 || left->size() + right->size() - 2 * common > 18)
    return {};
  for (auto p : {l, r})
    for (; !p->isTerminator(); ++p)
      if (!pure(*p, true))
        return {};
  return Plan{&sw, left, right, fallback, join, base, a, b, common, !base && fiveBits(sw.getCondition())};
}

inline void apply(Plan p) {
  auto *sw = p.dispatch;
  auto *fn = sw->getFunction();
  IRBuilder<> ir(sw);
  auto *x = sw->getCondition();
  Value *offset = p.base ? ir.CreateSub(x, ir.getInt32(p.base)) : x;
  // A shift must be defined even for an out-of-range selector.  A mask
  // alone would wrap the key and choose a non-default case incorrectly.
  Value *index = p.bounded ? offset : ir.CreateAnd(offset, ir.getInt32(31));
  auto *bit = ir.CreateShl(ir.getInt32(1), index);
  auto test = [&](IRBuilder<> &b, uint32_t mask, bool checked) {
    if (std::has_single_bit(mask))
      return b.CreateICmpEQ(offset, b.getInt32(std::countr_zero(mask)));
    Value *hit = b.CreateICmpNE(b.CreateAnd(bit, b.getInt32(mask)), b.getInt32(0));
    if (!p.bounded && checked)
      hit = b.CreateAnd(b.CreateICmpULT(offset, b.getInt32(32)), hit);
    return hit;
  };
  auto *other = BasicBlock::Create(fn->getContext(), "case.group", fn, p.left);
  IRBuilder<> b(other);
  ir.CreateCondBr(test(ir, p.a | p.b, true), other, p.fallback);
  auto *chooseRight = test(b, p.b, false);
  sw->eraseFromParent();
  for (unsigned i = 0; i < p.prefix; ++i) {
    auto *lhs = &p.left->front(), *rhs = &p.right->front();
    lhs->moveBefore(*other, other->end());
    rhs->replaceAllUsesWith(lhs);
    rhs->eraseFromParent();
  }
  b.CreateCondBr(chooseRight, p.right, p.left);
}

inline unsigned run(Module &module) {
  if (!module.getNamedMetadata("air.fragment"))
    return 0;
  SmallVector<SwitchInst *, 8> switches;
  for (auto &f : module)
    if (!f.isDeclaration())
      for (auto &block : f)
        if (auto *sw = dyn_cast<SwitchInst>(block.getTerminator()))
          switches.push_back(sw);
  unsigned count = 0;
  for (auto *sw : switches)
    if (auto p = match(*sw)) {
      apply(*p);
      ++count;
    }
  return count;
}
} // namespace mullion::switch_meld
