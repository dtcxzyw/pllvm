// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_MACROS_H
#define PLLVM_PARSE_MACROS_H

#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

#include <string>

namespace pllvm {

/// The source range and display name of an imported macro definition that
/// was appended to the token buffer.
struct MacroOrigin {
  uint32_t BeginOffset = 0;
  uint32_t EndOffset = 0;
  std::string Display;
};

/// Expands hygienic `macro` definitions and `@name!(...)` invocations over the
/// token stream. The expansion operates on tokens and never re-enters the
/// lexer or builds a separate syntax tree. Definitions and invocations are
/// erased from the result. Quote evaluation constructs fragments through the
/// quote builder ABI; the expander assembles those fragments with the syntax
/// builder and emits their tokens for the main parser to parse once.
TokenizedBuffer expandHygienicMacros(const TokenizedBuffer &tokens,
                                     DiagnosticEngine &diagnostics,
                                     llvm::ArrayRef<MacroOrigin> origins = {});

/// Number of JIT-compiled macro functions invoked during expansion.
uint64_t macroJITCallCount();
void resetMacroJITCallCount();

} // namespace pllvm

#endif // PLLVM_PARSE_MACROS_H
