#pragma once

// writes a module as Metal reads AIR: LLVM bitcode of LLVM 15's records, whose pointers are typed (AIRTyping.h).
// the module is changed first: a no-op cast is inserted where a use wants a pointer of another type

#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Error.h"

namespace llvm {
class Module;
} // namespace llvm

namespace mullion::air::bitcode {
// an error names what in the module AIR has no record for
llvm::Expected<llvm::SmallVector<char, 0>> WriteAIRBitcode(llvm::Module &M);
}
