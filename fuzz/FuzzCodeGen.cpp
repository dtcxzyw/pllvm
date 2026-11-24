// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CodeGen.h"

#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBufferRef.h"

#include <cstddef>
#include <cstdint>
#include <memory>

using namespace pllvm;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  llvm::MemoryBufferRef Buffer(
      llvm::StringRef(reinterpret_cast<const char *>(Data), Size), "fuzz.bc");
  llvm::LLVMContext Context;
  auto Module = llvm::parseBitcodeFile(Buffer, Context);
  if (!Module) {
    llvm::consumeError(Module.takeError());
    return 0;
  }
  if (llvm::Error Error = codegen::verifyModule(**Module))
    llvm::consumeError(std::move(Error));
  return 0;
}
