// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_IR_BUILDERINTERNAL_H
#define PLLVM_LIB_IR_BUILDERINTERNAL_H

#include "BuilderObjectStore.h"
#include "PredicateEncoding.h"
#include "pllvm/IR/Builder.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"

#include <string>

using namespace llvm;

namespace pllvm::builder {

struct Builder::Impl {
  ObjectStore Store;
  llvm::Instruction *LastInstruction = nullptr;
  std::string Error;
  DenseMap<const llvm::Function *, unsigned> ParameterCounts;

  void setError(StringRef Message) { Error = Message.str(); }
};

} // namespace pllvm::builder

#endif // PLLVM_LIB_IR_BUILDERINTERNAL_H
