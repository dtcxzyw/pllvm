// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_DEFINITIONS_H
#define PLLVM_META_DEFINITIONS_H

#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <string>

using namespace llvm;

namespace pllvm {

/// A compile-time function definition exported by a module. Token indices
/// refer to the module's token buffer, which must outlive the definition.
struct MetaFunctionDefinition {
  std::string Name;
  const TokenizedBuffer *Tokens = nullptr;
  TokenIndex Begin;
  TokenIndex End;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
};

/// A procedural macro definition exported by a module.
struct ProcMacroDefinition {
  std::string Name;
  const TokenizedBuffer *Tokens = nullptr;
  TokenIndex Begin;
  TokenIndex End;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
};

/// Compile-time definitions exported through a module interface. These are
/// kept outside SemIR because they carry source-level token ranges and are
/// consumed only while the importing module is being checked.
struct MetaExports {
  StringMap<MetaFunctionDefinition> MetaFunctions;
  StringMap<ProcMacroDefinition> ProcMacros;
};

} // namespace pllvm

#endif // PLLVM_META_DEFINITIONS_H
