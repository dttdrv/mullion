#pragma once

namespace llvm {
class Module;
} // namespace llvm

namespace mullion::air::bitcode {

// replaces what LLVM 23's optimizer makes and Metal's compiler does not take (AIRLegalize.cpp) with what LLVM 15 made
void Legalize(llvm::Module &M);

} // namespace mullion::air::bitcode
