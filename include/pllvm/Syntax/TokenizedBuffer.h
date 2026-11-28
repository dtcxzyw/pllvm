// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SYNTAX_TOKENIZEDBUFFER_H
#define PLLVM_SYNTAX_TOKENIZEDBUFFER_H

#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/TokenKinds.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>

namespace pllvm {

class TokenIndex {
public:
  constexpr TokenIndex() = default;
  explicit constexpr TokenIndex(uint32_t Index) : Index(Index) {}

  uint32_t getRawEncoding() const { return Index; }
  bool isValid() const { return Index != InvalidIndex; }

  friend bool operator==(TokenIndex Lhs, TokenIndex Rhs) {
    return Lhs.Index == Rhs.Index;
  }
  friend bool operator!=(TokenIndex Lhs, TokenIndex Rhs) {
    return !(Lhs == Rhs);
  }
  friend bool operator<(TokenIndex Lhs, TokenIndex Rhs) {
    return Lhs.Index < Rhs.Index;
  }

  static constexpr uint32_t InvalidIndex = ~0u;

private:
  uint32_t Index = InvalidIndex;
};

/// One lexical token. The spelling is a view into the owning source buffer.
struct Token {
  TokenKind Kind = TokenKind::Eof;
  uint32_t Offset = 0;
  uint32_t Length = 0;

  bool is(TokenKind OtherKind) const { return Kind == OtherKind; }
};

/// The token visible when a parser looks ahead past the end of its range.
inline const Token &eofToken() {
  static const Token Eof;
  return Eof;
}

/// A dense token array for one source buffer. Comments and whitespace are not
/// tokens.
class TokenizedBuffer {
public:
  TokenizedBuffer(SourceManager &SourceManager, FileID File,
                  llvm::SmallVector<Token, 0> Tokens)
      : SourceManagerRef(&SourceManager), File(File),
        Source(SourceManager.getBuffer(File)), Tokens(std::move(Tokens)) {}
  TokenizedBuffer(SourceManager &SourceManager, FileID File,
                  llvm::SmallVector<Token, 0> Tokens,
                  llvm::DenseMap<uint32_t, std::string> SyntheticSpellings)
      : SourceManagerRef(&SourceManager), File(File),
        Source(SourceManager.getBuffer(File)), Tokens(std::move(Tokens)),
        SyntheticSpellings(std::move(SyntheticSpellings)) {}
  TokenizedBuffer(SourceManager &SourceManager, FileID File,
                  llvm::SmallVector<Token, 0> Tokens,
                  llvm::DenseMap<uint32_t, std::string> SyntheticSpellings,
                  llvm::DenseMap<uint32_t, uint32_t> SyntheticLines)
      : TokenizedBuffer(SourceManager, File, std::move(Tokens),
                        std::move(SyntheticSpellings),
                        std::move(SyntheticLines),
                        llvm::DenseMap<uint32_t, SourceLocation>()) {}
  TokenizedBuffer(SourceManager &SourceManager, FileID File,
                  llvm::SmallVector<Token, 0> Tokens,
                  llvm::DenseMap<uint32_t, std::string> SyntheticSpellings,
                  llvm::DenseMap<uint32_t, uint32_t> SyntheticLines,
                  llvm::DenseMap<uint32_t, SourceLocation> SyntheticLocations)
      : SourceManagerRef(&SourceManager), File(File),
        Source(SourceManager.getBuffer(File)), Tokens(std::move(Tokens)),
        SyntheticSpellings(std::move(SyntheticSpellings)),
        SyntheticLines(std::move(SyntheticLines)),
        SyntheticLocations(std::move(SyntheticLocations)) {}

  FileID getFileID() const { return File; }
  const SourceManager &getSourceManager() const { return *SourceManagerRef; }
  llvm::ArrayRef<Token> getTokens() const { return Tokens; }
  size_t size() const { return Tokens.size(); }
  bool empty() const { return Tokens.empty(); }

  const Token &getToken(TokenIndex Index) const {
    return Tokens[Index.getRawEncoding()];
  }
  llvm::StringRef getSpelling(TokenIndex Index) const {
    auto It = SyntheticSpellings.find(Index.getRawEncoding());
    if (It != SyntheticSpellings.end())
      return It->second;
    const Token &Token = getToken(Index);
    return Source.substr(Token.Offset, Token.Length);
  }
  llvm::StringRef getSpelling(const Token &Token) const {
    return Source.substr(Token.Offset, Token.Length);
  }
  bool hasSyntheticSpelling(TokenIndex Index) const {
    return SyntheticSpellings.contains(Index.getRawEncoding());
  }
  bool hasAnySyntheticLines() const { return !SyntheticLines.empty(); }
  bool hasSyntheticLine(TokenIndex Index) const {
    return SyntheticLines.contains(Index.getRawEncoding());
  }
  uint32_t getLine(TokenIndex Index) const {
    auto It = SyntheticLines.find(Index.getRawEncoding());
    if (It != SyntheticLines.end())
      return It->second;
    return SourceManagerRef
        ->getLineCol(
            SourceManagerRef->getLocation(File, getToken(Index).Offset))
        .Line;
  }
  SourceLocation getLocation(TokenIndex Index) const {
    auto It = SyntheticLocations.find(Index.getRawEncoding());
    if (It != SyntheticLocations.end())
      return It->second;
    return SourceManagerRef->getLocation(File, getToken(Index).Offset);
  }
  bool hasSyntheticLocation(TokenIndex Index) const {
    return SyntheticLocations.contains(Index.getRawEncoding());
  }
  SourceRange getRange(TokenIndex Index) const {
    auto It = SyntheticLocations.find(Index.getRawEncoding());
    const Token &Token = getToken(Index);
    SourceLocation Location =
        It != SyntheticLocations.end()
            ? It->second
            : SourceManagerRef->getLocation(File, Token.Offset);
    return SourceManagerRef->getRange(Location.getFile(), Location.getOffset(),
                                      Location.getOffset() + Token.Length);
  }
  SourceRange getRange(TokenIndex Begin, TokenIndex End) const {
    const Token &First = getToken(Begin);
    const Token &Last = getToken(End);
    return SourceManagerRef->getRange(File, First.Offset,
                                      Last.Offset + Last.Length);
  }

  TokenIndex getEofIndex() const {
    return TokenIndex(static_cast<uint32_t>(Tokens.size() - 1));
  }

private:
  SourceManager *SourceManagerRef;
  FileID File;
  /// The source buffer the token offsets refer to. Buffer storage outlives the
  /// tokenized buffer, so the view stays valid.
  llvm::StringRef Source;
  llvm::SmallVector<Token, 0> Tokens;
  llvm::DenseMap<uint32_t, std::string> SyntheticSpellings;
  llvm::DenseMap<uint32_t, uint32_t> SyntheticLines;
  llvm::DenseMap<uint32_t, SourceLocation> SyntheticLocations;
};

} // namespace pllvm

#endif // PLLVM_SYNTAX_TOKENIZEDBUFFER_H
