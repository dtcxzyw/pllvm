// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_PARSER_H
#define PLLVM_PARSE_PARSER_H

#include "pllvm/Parse/Macros.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/ParseTree.h"
#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

namespace pllvm {

/// The syntax of one source file: tokens, a postorder parse tree, and the
/// top-level item nodes.
struct ParsedFile {
  TokenizedBuffer Tokens;
  ParseTree Tree;
  llvm::SmallVector<NodeId, 0> Items;

  FileID getFileID() const { return Tokens.getFileID(); }
};

class Parser {
public:
  static ParsedFile parse(SourceManager &sourceManager, FileID file,
                          DiagnosticEngine &diagnostics);
  static ParsedFile parseTokens(SourceManager &sourceManager,
                                TokenizedBuffer tokens,
                                DiagnosticEngine &diagnostics,
                                llvm::ArrayRef<MacroInsertion> insertions = {});
};

} // namespace pllvm

#endif // PLLVM_PARSE_PARSER_H
