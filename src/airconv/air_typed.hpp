#pragma once

// Metal reads AIR as LLVM bitcode with typed pointers (a texture is a %struct._texture_2d_t addrspace(1)*), which
// LLVM no longer has: its IR has one pointer type per address space. the converter describes the types it means with
// LLVM's TypedPointerType, which no IR value has, and makes the IR of each one's lowered form (Lower). what it means
// by a function's signature and by a struct that holds pointers is kept here, by the LLVMContext the conversion
// uses, for the converter's own questions (Pointee) and for the AIR bitcode writer, which gives every pointer of the
// module its type (air_bitcode_writer.hpp)

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"

namespace llvm {
class Value;
class GEPOperator;
class IRBuilderBase;
} // namespace llvm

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
void SetSignature(llvm::Function *F, llvm::FunctionType *Type);

// what the converter means `V` to point to, typed, where it can tell: an alloca's, a global's, a GEP's result, an
// argument of a function with a typed signature, a pointer loaded from a typed struct's field, or what SetPointee
// gave it; null where it cannot
llvm::Type *Pointee(const llvm::Value *V);
// Pointee lowered, for the IR (a GEP's source type, a load's): fatal where it cannot tell
llvm::Type *PointeeIR(const llvm::Value *V);
void SetPointee(llvm::Value *V, llvm::Type *Pointee);
// `V` as a pointer to `Pointee` in `AddressSpace`, where the converter once cast one pointer type to another: a
// cast instruction even where the IR's types are the same (which IRBuilder's casts fold away), so that the two
// views of one pointer stay apart for Pointee. the optimizer removes it later
llvm::Value *Cast(llvm::IRBuilderBase &Builder, llvm::Value *V, llvm::Type *Pointee, unsigned AddressSpace = 0);
// the typed type a GEP's indices reach in its typed source type: its result element, as the converter means it
llvm::Type *ResultElement(const llvm::GEPOperator *GEP);

// what is kept for `Context` while a conversion uses it: forgotten when the scope ends, before the context is
class Scope {
  llvm::LLVMContext &Context;

public:
  explicit Scope(llvm::LLVMContext &Context);
  ~Scope();
  Scope(const Scope &) = delete;
  Scope &operator=(const Scope &) = delete;
};

} // namespace mullion::air::typed
