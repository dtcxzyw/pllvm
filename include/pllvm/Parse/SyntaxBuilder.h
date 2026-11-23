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

/// Builds syntax fragments and their ParseTree-backed representations. The
/// builder owns context wrapping and parsed-token mapping; the main parser
/// splices the resulting tree instead of reparsing generated syntax.
class SyntaxBuilder {
public:
  enum class FragmentContext { Module, FunctionBody };

  /// Describes one top-level piece of a quote fragment. `Code` pieces are
  /// replaced by placeholders in the template and instantiated from their
  /// parsed argument fragment.
  struct TemplateSlot {
    bool Code = false;
    uint32_t RawBegin = 0;
    uint32_t RawEnd = 0;
  };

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

  /// Builds the fragment's ParseTree in the requested context and attaches the
  /// parsed representation. Returns false if the fragment is malformed.
  bool buildParsedFragment(SyntaxFragment &fragment,
                           SourceManager &sourceManager, FileID file,
                           DiagnosticEngine &diagnostics,
                           FragmentContext context);

  /// Builds a quote template with placeholders for code splices, parses the
  /// template once, and instantiates the parsed code-splice subtrees into
  /// `fragment`. The final materialized quote tokens are never reparsed as a
  /// whole.
  bool buildTemplateFragment(
      SyntaxFragment &fragment, llvm::ArrayRef<Token> finalTokens,
      const llvm::DenseMap<uint32_t, std::string> &synthetics,
      const llvm::DenseMap<uint32_t, uint32_t> &lines,
      llvm::ArrayRef<TemplateSlot> templateSlots, SourceManager &sourceManager,
      FileID file, DiagnosticEngine &diagnostics, FragmentContext context);
};

} // namespace pllvm

#endif // PLLVM_PARSE_SYNTAXBUILDER_H
