// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Host.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pllvm;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  llvm::LLVMContext Context;
  builder::Builder Builder(Context, "fuzz",
                           llvm::sys::getDefaultTargetTriple());
  llvm::StringRef Bytes(reinterpret_cast<const char *>(Data), Size);
  unsigned Width = 1 + (Size ? Data[0] % 128 : 32);
  builder::Handle Integer = Builder.integerType(Width);
  builder::Handle ReturnType = Integer;
  llvm::SmallVector<builder::Handle, 4> Params;
  Params.push_back(Integer);
  builder::Handle FunctionType = Builder.functionType(ReturnType, Params);
  std::string Name = Bytes.empty() ? "f" : Bytes.take_front(32).str();
  builder::Handle Function = Builder.function(FunctionType, Name);
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Arg = Builder.parameter(Block, Integer, "arg");
  builder::Handle Sum = Builder.add(Block, Arg, Arg, "sum");
  Builder.ret(Block, Sum);
  if (Size > 0) {
    unsigned Opcode = llvm::Instruction::Add + (Data[0] % 13);
    builder::Handle Operands[] = {Arg, Arg};
    (void)Builder.instruction(Opcode, Block, Operands, Integer, "fuzz");
  }
  Builder.metadataString(Name);
  Builder.metadataInteger(Size ? Data[Size - 1] : 0);
  return 0;
}
