// Structural tests run on the host. No game shaders, platform driver or DXC required.
#include "transforms/switch_meld.hpp"
#include <llvm/IR/Verifier.h>
#include <cstdlib>
#include <cstdio>

namespace {
using namespace llvm;
enum class Case {
  Bounded, Unbounded, Last, SideEffect, Flags, Short, Metadata, Convergent, Wide,
  Span, Single, NonFragment, PhiArm, Strict, ExtraPred, Different, LiveOutside, UnsafeSuffix
};

[[noreturn]] void fail(Case test, const char *what) {
  fprintf(stderr, "meld test %d: %s\n", int(test), what);
  std::abort();
}

void check(Case test) {
  LLVMContext c;
  Module m("switch-test", c);
  IRBuilder<> ir(c);
  auto *i32 = ir.getInt32Ty();
  auto *kt = test == Case::Wide ? ir.getInt64Ty() : i32;
  auto *t = FunctionType::get(i32, {kt, i32, ir.getPtrTy()}, false);
  auto *fn = Function::Create(t, GlobalValue::ExternalLinkage, "shade", m);
  if (test == Case::Strict)
    fn->addFnAttr(Attribute::StrictFP);
  if (test != Case::NonFragment)
    m.getOrInsertNamedMetadata("air.fragment")->addOperand(MDNode::get(c, ValueAsMetadata::get(fn)));
  auto bb = [&] { return BasicBlock::Create(c, "", fn); };
  auto *entry = bb(), *left = bb(), *right = bb(), *fallback = bb(), *join = bb();
  ir.SetInsertPoint(entry);
  auto *key = test == Case::Bounded ? ir.CreateAnd(fn->getArg(0), 31) : fn->getArg(0);
  auto *sw = ir.CreateSwitch(key, fallback, 5);
  uint32_t base = test == Case::Unbounded ? 301 : test == Case::Last ? 0xffffffe0u : 0;
  auto add = [&](uint32_t n, BasicBlock *dest) { sw->addCase(ConstantInt::get(kt, base+n), dest); };
  for (uint32_t k : {0, 2, 8, 11})
    add(k, left);
  add(test == Case::Span ? 32 : 31, test == Case::Single ? left : right);
  if (test == Case::Metadata)
    sw->setMetadata("keep", MDNode::get(c, {}));
  auto *v = fn->getArg(1);
  auto arm = [&](BasicBlock *block) {
    ir.SetInsertPoint(block);
    if (test == Case::PhiArm && block == right)
      ir.CreatePHI(i32, 1)->addIncoming(v, entry);
    auto *a = ir.CreateAdd(v, ir.getInt32(37), "", test == Case::Flags && block == left);
    auto *b = ir.CreateMul(a, ir.getInt32(test == Case::Different && block == right ? 13 : 7));
    auto *h = ir.CreateXor(b, v);
    if (test != Case::Short)
      h = ir.CreateAdd(h, ir.getInt32(81));
    if (test == Case::SideEffect)
      ir.CreateStore(h, fn->getArg(2), true);
    if (test == Case::Convergent) {
      auto *helper = Function::Create(FunctionType::get(i32, {i32}, false),
                                      GlobalValue::ExternalLinkage, "air.dot.test", m);
      helper->setDoesNotAccessMemory();
      helper->setDoesNotThrow();
      helper->addFnAttr(Attribute::WillReturn);
      helper->addFnAttr(Attribute::Convergent);
      h = ir.CreateCall(helper, {h});
    }
    auto *result = block == left ? ir.CreateAdd(h, v) : ir.CreateSub(h, v);
    if (test == Case::UnsafeSuffix && block == right)
      result = ir.CreateUDiv(result, v);
    ir.CreateBr(join);
    return result;
  };
  auto *lhs = arm(left), *rhs = arm(right);
  ir.SetInsertPoint(fallback);
  ir.CreateBr(join);
  ir.SetInsertPoint(join);
  auto *phi = ir.CreatePHI(i32, 3);
  phi->addIncoming(lhs, left);
  phi->addIncoming(rhs, right);
  phi->addIncoming(v, fallback);
  ir.CreateRet(phi);
  if (test == Case::ExtraPred) {
    ir.SetInsertPoint(bb());
    ir.CreateBr(right);
  }
  if (test == Case::LiveOutside) {
    // An unreachable user is legal IR but cannot be left dangling after
    // eliminating one of the original arms.
    ir.SetInsertPoint(bb());
    ir.CreateRet(rhs);
  }
  if (verifyModule(m, &errs()))
    fail(test, "invalid fixture");
  bool expect = test == Case::Bounded || test == Case::Unbounded || test == Case::Last;
  auto plan = mullion::switch_meld::match(*sw);
  if (expect && (!plan || plan->prefix != 4 || plan->bounded != (test == Case::Bounded) ||
                 plan->base != base || plan->b != 0x80000000u))
    fail(test, "incorrect mask, range or prefix");
  if (mullion::switch_meld::run(m) != unsigned(expect))
    fail(test, "unexpected match");
  if (verifyModule(m, &errs()) || mullion::switch_meld::run(m))
    fail(test, "invalid or non-idempotent");
  if (expect) {
    auto *branch = dyn_cast<CondBrInst>(entry->getTerminator());
    if (!branch || branch->getSuccessor(1) != fallback)
      fail(test, "missing fallback");
    if (left->size() != 2 || right->size() != 2 || left->front().getOperand(0) != right->front().getOperand(0))
      fail(test, "prefix was not shared");
  }
}
} // namespace

int main() {
  for (auto c : {Case::Bounded, Case::Unbounded, Case::Last, Case::SideEffect, Case::Flags, Case::Short,
                 Case::Metadata, Case::Convergent, Case::Wide, Case::Span, Case::Single, Case::NonFragment,
                 Case::PhiArm, Case::Strict, Case::ExtraPred, Case::Different, Case::LiveOutside, Case::UnsafeSuffix}) {
    check(c);
  }
}
