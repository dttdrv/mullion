#pragma once

#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/Module.h"

namespace mullion::dxbc {

inline llvm::Expected<std::unique_ptr<llvm::Module>>
parseDXILBitcode(llvm::MemoryBufferRef bitcode, llvm::LLVMContext &context) {
  // DXIL's layout aligns an i8 to 32 bits, which LLVM no longer reads (an i8 is byte-aligned): DXIL has no i8 in
  // memory, and the module takes the AIR layout when it is linked
  llvm::ParserCallbacks callbacks([](llvm::StringRef, llvm::StringRef layout) -> std::optional<std::string> {
    auto fixed = layout.str();
    if (auto at = fixed.find("-i8:32"); at != std::string::npos)
      fixed.replace(at, 6, "-i8:8");
    return fixed;
  });
  return llvm::parseBitcodeFile(bitcode, context, callbacks);
}

} // namespace mullion::dxbc
