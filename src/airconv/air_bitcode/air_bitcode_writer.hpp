#pragma once

// writes a module as Metal reads AIR: LLVM bitcode of LLVM 15's records, whose pointers are typed (AIRTyping.h).
// the module is changed first: a no-op cast is inserted where a use wants a pointer of another type

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace mullion::air::bitcode {
void WriteAIRBitcode(llvm::Module &M, llvm::raw_ostream &Out);
}
