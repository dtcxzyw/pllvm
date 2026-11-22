// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SYNTAX_PARSETREEDUMP_H
#define PLLVM_SYNTAX_PARSETREEDUMP_H

#include "pllvm/Syntax/ParseTree.h"
#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm {

/// Prints a stable, indented summary of the parse tree. This is a debugging
/// and test helper, not a serialization format.
void dumpParseTree(const TokenizedBuffer &tokens, const ParseTree &tree,
                   llvm::raw_ostream &os);

} // namespace pllvm

#endif // PLLVM_SYNTAX_PARSETREEDUMP_H
