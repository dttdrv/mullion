//===- Bitcode/Writer/ValueEnumerator.h - Number values ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_BITCODE_WRITER_VALUEENUMERATOR_H
#define LLVM_LIB_BITCODE_WRITER_VALUEENUMERATOR_H

#include "AIRTyping.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Attributes.h"
#include <cassert>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace llvm {

class BasicBlock;
class Constant;
class Function;
class Instruction;
class MDNode;
class Metadata;
class Module;
class Type;
class Value;

namespace airbc {

class ValueEnumerator {
public:
  using TypeList = std::vector<Type *>;
  using ValueList = std::vector<std::pair<const Value *, unsigned>>;
  using IndexAndAttrSet = std::pair<unsigned, AttributeSet>;

private:
  DenseMap<Type *, unsigned> TypeMap;
  TypeList Types;

  DenseMap<const Value *, unsigned> ValueMap;
  ValueList Values;

  std::vector<const Metadata *> MDs;
  std::vector<const Metadata *> FunctionMDs;

  struct MDIndex {
    unsigned F = 0;
    unsigned ID = 0;

    MDIndex() = default;
    explicit MDIndex(unsigned F) : F(F) {}

    bool hasDifferentFunction(unsigned NewF) const { return F && F != NewF; }

    const Metadata *get(ArrayRef<const Metadata *> MDs) const {
      assert(ID && ID <= MDs.size() && "Expected valid ID");
      return MDs[ID - 1];
    }
  };

  using MetadataMapType = DenseMap<const Metadata *, MDIndex>;
  MetadataMapType MetadataMap;
  SmallSetVector<unsigned, 4> MetadataKinds;

  struct MDRange {
    unsigned First = 0;
    unsigned Last = 0;
    unsigned NumStrings = 0;
  };
  SmallDenseMap<unsigned, MDRange, 1> FunctionMDInfo;

  DenseMap<IndexAndAttrSet, unsigned> AttributeGroupMap;
  std::vector<IndexAndAttrSet> AttributeGroups;

  DenseMap<AttributeList, unsigned> AttributeListMap;
  std::vector<AttributeList> AttributeLists;

  DenseMap<const Instruction *, unsigned> InstructionMap;
  unsigned InstructionCount = 0;

  std::vector<const BasicBlock *> BasicBlocks;

  unsigned NumModuleValues = 0;
  unsigned NumModuleMDs = 0;
  unsigned NumMDStrings = 0;
  unsigned FirstFuncConstantID = 0;
  unsigned FirstInstID = 0;

  std::string Refused;
  void refuse(const Twine &What) {
    if (Refused.empty())
      Refused = ("airconv: an AIR module cannot hold " + What).str();
  }
  void checkInstruction(const Instruction &I);
  void checkConstant(const Constant *C);

public:
  // every type is enumerated, and looked up, as `Typing` types it (AIRTyping.h)
  const mullion::air::bitcode::Typing &TY;
  ValueEnumerator(const Module &M, const mullion::air::bitcode::Typing &TY);
  ValueEnumerator(const ValueEnumerator &) = delete;
  ValueEnumerator &operator=(const ValueEnumerator &) = delete;

  // what the module has that the writer has no record for, empty where it can be written: asked before it is
  StringRef refused() const { return Refused; }

  unsigned getValueID(const Value *V) const;

  unsigned getMetadataID(const Metadata *MD) const {
    auto ID = getMetadataOrNullID(MD);
    assert(ID != 0 && "Metadata not in slotcalculator!");
    return ID - 1;
  }

  unsigned getMetadataOrNullID(const Metadata *MD) const { return MetadataMap.lookup(MD).ID; }

  unsigned getTypeID(Type *T) const {
    auto I = TypeMap.find(TY.typed(T));
    assert(I != TypeMap.end() && "Type not in ValueEnumerator!");
    return I->second - 1;
  }

  unsigned getInstructionID(const Instruction *Inst) const {
    auto I = InstructionMap.find(Inst);
    assert(I != InstructionMap.end() && "Instruction is not mapped!");
    return I->second;
  }
  void setInstructionID(const Instruction *I) { InstructionMap[I] = InstructionCount++; }

  unsigned getAttributeListID(AttributeList PAL) const {
    if (PAL.isEmpty())
      return 0;
    auto I = AttributeListMap.find(PAL);
    assert(I != AttributeListMap.end() && "Attribute not in ValueEnumerator!");
    return I->second;
  }

  unsigned getAttributeGroupID(IndexAndAttrSet Group) const {
    if (!Group.second.hasAttributes())
      return 0;
    auto I = AttributeGroupMap.find(Group);
    assert(I != AttributeGroupMap.end() && "Attribute not in ValueEnumerator!");
    return I->second;
  }

  void getFunctionConstantRange(unsigned &Start, unsigned &End) const {
    Start = FirstFuncConstantID;
    End = FirstInstID;
  }

  const ValueList &getValues() const { return Values; }
  bool hasMDs() const { return NumModuleMDs < MDs.size(); }
  ArrayRef<const Metadata *> getMDStrings() const { return ArrayRef(MDs).slice(NumModuleMDs, NumMDStrings); }
  ArrayRef<const Metadata *> getNonMDStrings() const { return ArrayRef(MDs).slice(NumModuleMDs).slice(NumMDStrings); }
  const TypeList &getTypes() const { return Types; }
  ArrayRef<unsigned> getMetadataKinds() const { return MetadataKinds.getArrayRef(); }
  const std::vector<const BasicBlock *> &getBasicBlocks() const { return BasicBlocks; }
  const std::vector<AttributeList> &getAttributeLists() const { return AttributeLists; }
  const std::vector<IndexAndAttrSet> &getAttributeGroups() const { return AttributeGroups; }

  void incorporateFunction(const Function &F);
  void purgeFunction();
  uint64_t computeBitsRequiredForTypeIndices() const;

private:
  void OptimizeConstants(unsigned CstStart, unsigned CstEnd);
  void organizeMetadata();
  void dropFunctionFromMetadata(MetadataMapType::value_type &FirstMD);
  void incorporateFunctionMetadata(const Function &F);
  const MDNode *enumerateMetadataImpl(unsigned F, const Metadata *MD);
  void EnumerateMetadata(const Function *F, const Metadata *MD);
  void EnumerateValue(const Value *V);
  void EnumerateType(Type *T);
  void EnumerateOperandType(const Value *V);
  void EnumerateAttributes(AttributeList PAL);
};

} // end namespace airbc
} // end namespace llvm

#endif // LLVM_LIB_BITCODE_WRITER_VALUEENUMERATOR_H
