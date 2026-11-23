// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_SYNTAXBUILDER_H
#define PLLVM_PARSE_SYNTAXBUILDER_H

#include "pllvm/Syntax/ParseTree.h"
#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/StringRef.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <string>

namespace pllvm {

/// A mutable token-level code fragment used by quote and hygienic macros.
struct SyntaxFragment {
  llvm::SmallVector<Token, 0> Tokens;
  llvm::SmallVector<std::string, 0> Spellings;
  llvm::DenseMap<uint32_t, uint32_t> Lines;
};

/// Builds token-level syntax fragments for hygienic macro expansion. The
/// builder never parses generated text; the main parser consumes the expanded
/// token stream once.
class SyntaxBuilder {
public:
  /// Collects a token range into a fragment, preserving synthetic spellings
  /// and source lines.
  static SyntaxFragment collect(const TokenizedBuffer &tokens, TokenIndex begin,
                                TokenIndex end);

  /// Appends one token with optional synthetic spelling and an explicit line.
  void append(SyntaxFragment &fragment, Token token, llvm::StringRef spelling,
              uint32_t line);

  /// Appends a fragment into another fragment. The splice prefix is used to
  /// keep local names distinct across repeated evaluations.
  void splice(SyntaxFragment &destination, const SyntaxFragment &source,
              llvm::StringRef prefix);

  /// Materializes a fragment into a token buffer. `eofOffset` supplies the
  /// source offset for the synthetic EOF token.
  TokenizedBuffer materialize(SourceManager &sourceManager, FileID file,
                              SyntaxFragment fragment,
                              uint32_t eofOffset) const;
};

} // namespace pllvm

#endif // PLLVM_PARSE_SYNTAXBUILDER_H
