#pragma once

// LLVM IR uses one pointer type per address space. Metal AIR still needs the element types of
// struct fields and function signatures, so keep those with the conversion that built the IR.

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"

namespace mullion::air::typed {

// a pointer to `Pointee` in address space `AddressSpace`, as the converter means it
llvm::Type *Pointer(llvm::Type *Pointee, unsigned AddressSpace = 0);
// whether `T` has a typed pointer in it
bool IsTyped(llvm::Type *T);
// `T` as the IR has it: each typed pointer the IR's pointer of its address space, and a struct made by CreateStruct
// the IR's struct
llvm::Type *Lower(llvm::Type *T);

// a named struct of `Fields`, which may be typed: the IR's struct, whose typed body Typed gives
llvm::StructType *CreateStruct(llvm::LLVMContext &Context, llvm::ArrayRef<llvm::Type *> Fields, llvm::StringRef Name,
                               bool Packed = false);
// `T` as the converter means it: a struct made by CreateStruct its typed body (an unnamed struct the writer names
// as `T`), each element of an array, vector or literal struct likewise; any other type is itself
llvm::Type *Typed(llvm::Type *T);
// the struct whose typed body `Body` is, or null
llvm::StructType *TypedOwner(llvm::Type *Body);

// a function of the typed `Type`, whose IR type is its lowered form
llvm::Function *CreateFunction(llvm::FunctionType *Type, llvm::GlobalValue::LinkageTypes Linkage,
                               const llvm::Twine &Name, llvm::Module *Module);
llvm::Function *CreateFunction(llvm::FunctionType *Type, llvm::GlobalValue::LinkageTypes Linkage,
                               const llvm::Twine &Name, llvm::Module &Module);
// the function `Name` of the typed `Type` in `Module`, declared if it is not there (Module::getOrInsertFunction)
llvm::FunctionCallee GetOrInsertFunction(llvm::Module &Module, llvm::StringRef Name, llvm::FunctionType *Type,
                                         llvm::AttributeList Attributes = {});
// the typed signature `F` was made with, or null
llvm::FunctionType *Signature(const llvm::Function *F);

struct Scope {
  explicit Scope(llvm::LLVMContext &Context);
  ~Scope();
  Scope(const Scope &) = delete;
  Scope &operator=(const Scope &) = delete;

  llvm::LLVMContext &Context;
  llvm::DenseMap<llvm::StructType *, llvm::StructType *> Bodies, Owners;
  llvm::DenseMap<const llvm::Function *, llvm::FunctionType *> Signatures;
  llvm::DenseMap<llvm::Type *, llvm::Type *> Lowered;

private:
  Scope *Previous;
};

} // namespace mullion::air::typed
