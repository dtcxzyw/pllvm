// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_CONDITIONAL_H
#define PLLVM_PARSE_CONDITIONAL_H

#include "pllvm/Support/Config.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/SmallVector.h"

using namespace llvm;

namespace pllvm {

/// Evaluates `meta if` conditions and removes the unselected token ranges
/// before parsing. Both branches are scanned for extent; only the selected
/// branch reaches the parse tree. `#[cfg]` attributes remain in the token
/// stream and are evaluated by Sema.
TokenizedBuffer pruneConditionalTokens(TokenizedBuffer Tokens,
                                       const Config &Config,
                                       DiagnosticEngine &Diagnostics);

} // namespace pllvm

#endif // PLLVM_PARSE_CONDITIONAL_H
