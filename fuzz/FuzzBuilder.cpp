// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Host.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pllvm;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  llvm::LLVMContext context;
  builder::Builder builder(context, "fuzz",
                           llvm::sys::getDefaultTargetTriple());
  llvm::StringRef bytes(reinterpret_cast<const char *>(data), size);
  unsigned width = 1 + (size ? data[0] % 128 : 32);
  builder::Handle integer = builder.integerType(width);
  builder::Handle returnType = integer;
  llvm::SmallVector<builder::Handle, 4> params;
  params.push_back(integer);
  builder::Handle functionType = builder.functionType(returnType, params);
  std::string name = bytes.empty() ? "f" : bytes.take_front(32).str();
  builder::Handle function = builder.function(functionType, name);
  builder::Handle block = builder.block(function, "entry");
  builder::Handle arg = builder.parameter(block, integer, "arg");
  builder::Handle sum = builder.add(block, arg, arg, "sum");
  builder.ret(block, sum);
  builder.metadataString(name);
  builder.metadataInteger(size ? data[size - 1] : 0);
  return 0;
}
