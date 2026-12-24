#pragma once

// the typed pointers of a module, for the AIR bitcode writer: Metal reads AIR as bitcode whose pointers have the type
// they point to, which LLVM's IR no longer keeps. each pointer of the module gets one: what the converter meant
// (air_typed.hpp: the functions' signatures, the structs' bodies), else what its definition gives it (an alloca's,
// a global's, a GEP's), else what its uses want of it. where a use wants another type than its operand has, a no-op
// cast (a bitcast of one pointer to the same IR pointer) is inserted before the use and given that type: the module
// is changed, and is only written afterwards

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/DerivedTypes.h"

namespace llvm {
class Module;
class Value;
class Function;
class CallBase;
class GetElementPtrInst;
class Use;
} // namespace llvm

namespace mullion::air::bitcode {

class Typing {
public:
  // types `M`'s pointers, inserting the casts their uses need
  explicit Typing(llvm::Module &M);

  // the typed type of `V`: its IR type where it has no pointer in it
  llvm::Type *of(const llvm::Value *V) const;
  // the typed type of a function, and of what a call calls
  llvm::FunctionType *function(const llvm::Function *F) const;
  llvm::FunctionType *call(const llvm::CallBase *CB) const;
  // the typed source type of a GEP: what its pointer operand points to
  llvm::Type *source(const llvm::GetElementPtrInst *GEP) const;
  // the typed elements of a named struct
  llvm::ArrayRef<llvm::Type *> body(llvm::StructType *S) const;
  // an IR type typed: each pointer in it an i8 pointer of its address space, a named struct itself (its body is
  // body's), and a type already typed itself
  llvm::Type *typed(llvm::Type *T) const;
  // what a typed pointer points to
  static llvm::Type *pointee(llvm::Type *T);
  // whether `T` has an IR pointer in it (an IR pointer, or an aggregate or function of one)
  static bool hasPointer(llvm::Type *T);

private:
  llvm::Module &M;
  llvm::DenseMap<const llvm::Value *, llvm::Type *> Types;
  llvm::DenseMap<const llvm::Function *, llvm::FunctionType *> Functions;
  llvm::DenseMap<const llvm::Value *, llvm::Type *> Sources;
  mutable llvm::DenseMap<llvm::Type *, llvm::Type *> Typed;
  mutable llvm::DenseMap<llvm::StructType *, llvm::SmallVector<llvm::Type *, 8>> Bodies;

  // the IR type a typed type lowers to
  llvm::Type *ir(llvm::Type *T) const;
  // whether the typed `T` is a typing of the IR type `IR`
  bool fits(llvm::Type *T, llvm::Type *IR) const { return ir(T) == IR; }
  // the type a GEP's indices reach in its typed source type
  llvm::Type *walk(llvm::Type *Source, const llvm::GetElementPtrInst *GEP) const;
  // what `V`'s uses want it to be, for a value whose definition does not tell
  llvm::Type *wanted(const llvm::Value *V) const;
  // what use `U` wants its operand to be, or null where any type does
  llvm::Type *demand(const llvm::Use &U) const;
  void typeFunction(llvm::Function &F);
  void castFunction(llvm::Function &F);
  // a declaration's pointer parameters the converter left untyped take what every call passes, where that is one type
  void refineDeclarations();
};

} // namespace mullion::air::bitcode
