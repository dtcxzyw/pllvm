// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_TOKENLINERESOLVER_H
#define PLLVM_PARSE_TOKENLINERESOLVER_H

#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

using namespace llvm;

namespace pllvm {

/// Resolves token line numbers for one token buffer.
///
/// A source buffer maps offsets to lines through a binary search over the line
/// table, which is costly when a scan asks for the line of every token. The
/// resolver fills a per-token cache in order and advances a cursor to the next
/// line start, so the work is one comparison per token plus one line-table
/// lookup and one newline search per physical line.
///
/// Buffers with synthetic lines carry explicitly assigned line numbers that
/// need not follow source newlines, so those fall back to the token buffer.
class TokenLineResolver {
public:
  explicit TokenLineResolver(const TokenizedBuffer &Tokens) : Tokens(&Tokens) {
    if (Tokens.hasAnySyntheticLines())
      return;
    Cached = true;
    Source = Tokens.getSourceManager().getBuffer(Tokens.getFileID());
    Lines.assign(Tokens.size(), 0);
  }

  uint32_t lineOf(TokenIndex Index) {
    if (!Cached)
      return Tokens->getLine(Index);
    uint32_t Current = Index.getRawEncoding();
    while (NextFill <= Current) {
      uint32_t Position = NextFill++;
      const Token &Token = Tokens->getToken(TokenIndex(Position));
      if (Position != 0 &&
          Token.Offset < Tokens->getToken(TokenIndex(Position - 1)).Offset)
        Monotonic = false;
      if (!Monotonic) {
        Lines[Position] = Tokens->getLine(TokenIndex(Position));
        continue;
      }
      bool NewLine = false;
      while (Token.Offset >= NextLineStart) {
        NewLine = true;
        size_t Newline = Source.find('\n', NextLineStart);
        NextLineStart = Newline == StringRef::npos
                            ? static_cast<uint32_t>(Source.size() + 1)
                            : static_cast<uint32_t>(Newline + 1);
      }
      if (NewLine)
        Lines[Position] = Tokens->getLine(TokenIndex(Position));
      else
        Lines[Position] = Lines[Position - 1];
    }
    return Lines[Current];
  }

private:
  const TokenizedBuffer *Tokens;
  SmallVector<uint32_t, 0> Lines;
  StringRef Source;
  uint32_t NextLineStart = 0;
  uint32_t NextFill = 0;
  bool Cached = false;
  bool Monotonic = true;
};

} // namespace pllvm

#endif // PLLVM_PARSE_TOKENLINERESOLVER_H
