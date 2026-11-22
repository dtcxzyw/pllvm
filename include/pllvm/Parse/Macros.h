// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_MACROS_H
#define PLLVM_PARSE_MACROS_H

#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

namespace pllvm {

/// Expands hygienic `macro` definitions and `@name!(...)` invocations over the
/// token stream. The expansion operates on tokens and never re-enters the
/// lexer or builds IR. Definitions and invocations are erased from the result.
TokenizedBuffer expandHygienicMacros(const TokenizedBuffer &tokens,
                                     DiagnosticEngine &diagnostics);

/// Number of JIT-compiled macro functions invoked during expansion.
uint64_t macroJITCallCount();
void resetMacroJITCallCount();

} // namespace pllvm

#endif // PLLVM_PARSE_MACROS_H
