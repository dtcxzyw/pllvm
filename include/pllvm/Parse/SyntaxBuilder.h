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
#include <memory>

#include <string>

namespace pllvm {

struct ParsedFile;
class DiagnosticEngine;

/// A mutable token-level code fragment used by quote and hygienic macros.
struct SyntaxFragment {
  llvm::SmallVector<Token, 0> Tokens;
  llvm::SmallVector<std::string, 0> Spellings;
  llvm::DenseMap<uint32_t, uint32_t> Lines;
  /// Parsed tree for this fragment when it has been validated in a module or
  /// function context.
  std::shared_ptr<ParsedFile> Parsed;
  bool ParsedAsFunctionBody = false;
  /// Maps a token index in `Parsed` to the corresponding token in `Tokens`.
  /// Context wrappers use `TokenIndex::InvalidIndex`.
  llvm::SmallVector<uint32_t, 0> ParsedToRaw;
};

/// Builds syntax fragments without reparsing generated text. The builder is
/// the runtime side of quote/splice code generation and can be called from
/// JIT-compiled macro code.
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

  /// Parses a fragment in a module or function-body context and attaches the
  /// resulting ParseTree. Returns false if the fragment is malformed.
  bool parse(SyntaxFragment &fragment, SourceManager &sourceManager,
             FileID file, DiagnosticEngine &diagnostics, bool functionBody);
};

} // namespace pllvm

#endif // PLLVM_PARSE_SYNTAXBUILDER_H
