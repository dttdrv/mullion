// contract: Mullion emulates warp-coherent threadgroup reads (simdgroup_implicit_membarrier.hpp).
// the Metal Shading Language specification, Synchronization Functions, gives mem_threadgroup ordering
// for threadgroup memory. a workgroup barrier with that flag covers the load at the join only on the
// paths which execute it. the condition models a uniform branch across the workgroup.
#include "nt/air_builder.hpp"
#include "transforms/simdgroup_implicit_membarrier.hpp"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include <cstdio>

using namespace llvm;

static bool
check(air::MemFlags left, air::MemFlags right, unsigned expected, bool overwrite = false) {
  LLVMContext context;
  Module module("barriers", context);
  module.getOrInsertNamedMetadata("air.kernel");
  IRBuilder<> builder(context);
  auto type = builder.getInt32Ty();
  auto shared = new GlobalVariable(module, type, false, GlobalValue::InternalLinkage, UndefValue::get(type), "g0",
                                   nullptr, GlobalValue::NotThreadLocal, 3);
  auto kernel = Function::Create(FunctionType::get(type, {builder.getInt1Ty()}, false), GlobalValue::ExternalLinkage,
                                 "kernel", module);
  auto entry = BasicBlock::Create(context, "entry", kernel);
  auto first = BasicBlock::Create(context, "first", kernel);
  auto second = BasicBlock::Create(context, "second", kernel);
  auto join = BasicBlock::Create(context, "join", kernel);
  builder.SetInsertPoint(entry);
  auto store = builder.CreateStore(builder.getInt32(1), shared);
  builder.CreateCondBr(kernel->getArg(0), first, second);
  air::AIRBuilder air(builder, errs());
  for (auto [block, flags] : {std::pair{first, left}, std::pair{second, right}}) {
    builder.SetInsertPoint(block);
    if (overwrite && block == first)
      builder.CreateStore(builder.getInt32(2), shared);
    if (flags != air::MemFlags::None)
      air.CreateBarrier(flags);
    builder.CreateBr(join);
  }
  builder.SetInsertPoint(join);
  builder.CreateRet(builder.CreateLoad(type, shared));

  LoopAnalysisManager loops;
  FunctionAnalysisManager functions;
  CGSCCAnalysisManager sccs;
  ModuleAnalysisManager modules;
  PassBuilder passes;
  passes.registerModuleAnalyses(modules);
  passes.registerCGSCCAnalyses(sccs);
  passes.registerFunctionAnalyses(functions);
  passes.registerLoopAnalyses(loops);
  passes.crossRegisterProxies(loops, functions, sccs, modules);
  air::SimdgroupImplicitMemBarrierPass().run(*kernel, functions);
  auto barrier = module.getFunction("air.simdgroup.barrier");
  auto count = barrier ? barrier->getNumUses() : 0;
  if (!verifyModule(module, &errs()) && count == expected &&
      (!expected || *barrier->user_begin() == store->getNextNode()))
    return true;
  std::printf("branch flags %u/%u: found %u implicit barriers, want %u immediately after the store\n",
              unsigned(left), unsigned(right), count, expected);
  return false;
}

int
main() {
  using air::MemFlags;
  unsigned wrong = !check(MemFlags::Threadgroup, MemFlags::Threadgroup, 0);
  wrong += !check(MemFlags::Threadgroup, MemFlags::None, 1);
  wrong += !check(MemFlags::None, MemFlags::Threadgroup, 1);
  wrong += !check(MemFlags::Device, MemFlags::Threadgroup, 1);
  wrong += !check(MemFlags::None, MemFlags::None, 1);
  // only stores shared by both paths qualify for a barrier before the branch.
  wrong += !check(MemFlags::None, MemFlags::Threadgroup, 0, true);
  std::printf("%u of 6 wrong\n", wrong);
  return wrong != 0;
}
