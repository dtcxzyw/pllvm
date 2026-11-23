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
  explicit constexpr TokenIndex(uint32_t index) : Index(index) {}

  uint32_t getRawEncoding() const { return Index; }
  bool isValid() const { return Index != InvalidIndex; }

  friend bool operator==(TokenIndex lhs, TokenIndex rhs) {
    return lhs.Index == rhs.Index;
  }
  friend bool operator!=(TokenIndex lhs, TokenIndex rhs) {
    return !(lhs == rhs);
  }
  friend bool operator<(TokenIndex lhs, TokenIndex rhs) {
    return lhs.Index < rhs.Index;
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

  bool is(TokenKind kind) const { return Kind == kind; }
};

/// A dense token array for one source buffer. Comments and whitespace are not
/// tokens.
class TokenizedBuffer {
public:
  TokenizedBuffer(SourceManager &sourceManager, FileID file,
                  llvm::SmallVector<Token, 0> tokens)
      : SourceManagerRef(&sourceManager), File(file),
        Tokens(std::move(tokens)) {}
  TokenizedBuffer(SourceManager &sourceManager, FileID file,
                  llvm::SmallVector<Token, 0> tokens,
                  llvm::DenseMap<uint32_t, std::string> syntheticSpellings)
      : SourceManagerRef(&sourceManager), File(file), Tokens(std::move(tokens)),
        SyntheticSpellings(std::move(syntheticSpellings)) {}
  TokenizedBuffer(SourceManager &sourceManager, FileID file,
                  llvm::SmallVector<Token, 0> tokens,
                  llvm::DenseMap<uint32_t, std::string> syntheticSpellings,
                  llvm::DenseMap<uint32_t, uint32_t> syntheticLines)
      : TokenizedBuffer(sourceManager, file, std::move(tokens),
                        std::move(syntheticSpellings),
                        std::move(syntheticLines),
                        llvm::DenseMap<uint32_t, SourceLocation>()) {}
  TokenizedBuffer(SourceManager &sourceManager, FileID file,
                  llvm::SmallVector<Token, 0> tokens,
                  llvm::DenseMap<uint32_t, std::string> syntheticSpellings,
                  llvm::DenseMap<uint32_t, uint32_t> syntheticLines,
                  llvm::DenseMap<uint32_t, SourceLocation> syntheticLocations)
      : SourceManagerRef(&sourceManager), File(file), Tokens(std::move(tokens)),
        SyntheticSpellings(std::move(syntheticSpellings)),
        SyntheticLines(std::move(syntheticLines)),
        SyntheticLocations(std::move(syntheticLocations)) {}

  FileID getFileID() const { return File; }
  const SourceManager &getSourceManager() const { return *SourceManagerRef; }
  llvm::ArrayRef<Token> getTokens() const { return Tokens; }
  size_t size() const { return Tokens.size(); }
  bool empty() const { return Tokens.empty(); }

  const Token &getToken(TokenIndex index) const {
    return Tokens[index.getRawEncoding()];
  }
  llvm::StringRef getSpelling(TokenIndex index) const {
    auto it = SyntheticSpellings.find(index.getRawEncoding());
    if (it != SyntheticSpellings.end())
      return it->second;
    const Token &token = getToken(index);
    return SourceManagerRef->getBuffer(File).substr(token.Offset, token.Length);
  }
  llvm::StringRef getSpelling(const Token &token) const {
    return SourceManagerRef->getBuffer(File).substr(token.Offset, token.Length);
  }
  bool hasSyntheticSpelling(TokenIndex index) const {
    return SyntheticSpellings.contains(index.getRawEncoding());
  }
  uint32_t getLine(TokenIndex index) const {
    auto it = SyntheticLines.find(index.getRawEncoding());
    if (it != SyntheticLines.end())
      return it->second;
    return SourceManagerRef
        ->getLineCol(
            SourceManagerRef->getLocation(File, getToken(index).Offset))
        .line;
  }
  SourceLocation getLocation(TokenIndex index) const {
    auto it = SyntheticLocations.find(index.getRawEncoding());
    if (it != SyntheticLocations.end())
      return it->second;
    return SourceManagerRef->getLocation(File, getToken(index).Offset);
  }
  bool hasSyntheticLocation(TokenIndex index) const {
    return SyntheticLocations.contains(index.getRawEncoding());
  }
  SourceRange getRange(TokenIndex index) const {
    auto it = SyntheticLocations.find(index.getRawEncoding());
    const Token &token = getToken(index);
    SourceLocation location =
        it != SyntheticLocations.end()
            ? it->second
            : SourceManagerRef->getLocation(File, token.Offset);
    return SourceManagerRef->getRange(location.getFile(), location.getOffset(),
                                      location.getOffset() + token.Length);
  }
  SourceRange getRange(TokenIndex begin, TokenIndex end) const {
    const Token &first = getToken(begin);
    const Token &last = getToken(end);
    return SourceManagerRef->getRange(File, first.Offset,
                                      last.Offset + last.Length);
  }

  TokenIndex getEofIndex() const {
    return TokenIndex(static_cast<uint32_t>(Tokens.size() - 1));
  }

private:
  SourceManager *SourceManagerRef;
  FileID File;
  llvm::SmallVector<Token, 0> Tokens;
  llvm::DenseMap<uint32_t, std::string> SyntheticSpellings;
  llvm::DenseMap<uint32_t, uint32_t> SyntheticLines;
  llvm::DenseMap<uint32_t, SourceLocation> SyntheticLocations;
};

} // namespace pllvm

#endif // PLLVM_SYNTAX_TOKENIZEDBUFFER_H
