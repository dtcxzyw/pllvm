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

/// Splice kinds stored in a pre-parsed quote template.
enum class TemplateSpliceKind : uint8_t {
  Type,
  Symbol,
  Value,
  Integer,
  Float,
  String,
  Code,
};

/// A quote template parsed at macro-definition time. Every splice is replaced
/// by a placeholder; the builder instantiates runtime splices into the stored
/// ParseTree without parsing the final materialized quote fragment. Slots
/// record whether a `code` splice occupies a module-item or function-body
/// position so nested splices are parsed and instantiated in the right
/// context.
struct QuoteTemplate {
  struct Slot {
    bool IsSplice = false;
    TemplateSpliceKind SpliceKind = TemplateSpliceKind::Type;
    /// True when the splice occupies a function-body position rather than a
    /// module-item position in this template.
    bool FunctionBodyContext = false;
    uint32_t Parameter = 0;
    uint32_t TemplateBegin = 0;
    uint32_t TemplateEnd = 0;
  };

  uint64_t Id = 0;
  uint32_t Open = 0;
  uint32_t Close = 0;
  llvm::SmallVector<Slot, 0> ModuleSlots;
  llvm::SmallVector<Slot, 0> BodySlots;
  llvm::SmallVector<uint32_t, 0> ModuleTokenSlot;
  llvm::SmallVector<uint32_t, 0> BodyTokenSlot;
  std::shared_ptr<ParsedFile> Module;
  std::shared_ptr<ParsedFile> Body;
  llvm::SmallVector<uint32_t, 0> ModuleToTemplate;
  llvm::SmallVector<uint32_t, 0> BodyToTemplate;
  bool ModuleValid = false;
  bool BodyValid = false;
};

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
  /// parsed argument fragment. `FunctionBodyContext` selects instruction
  /// sequence parsing and instantiation for splices inside a function body.
  struct TemplateSlot {
    bool Code = false;
    bool FunctionBodyContext = false;
    uint32_t RawBegin = 0;
    uint32_t RawEnd = 0;
  };

  /// A code splice argument already instantiated from its pre-parsed template
  /// (or parsed from a non-template source fragment).
  struct ParsedCodeArgument {
    std::shared_ptr<ParsedFile> Parsed;
    llvm::SmallVector<uint32_t, 0> ParsedToRaw;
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

  /// Instantiates a pre-parsed quote template with runtime splice tokens and
  /// parsed code-splice subtrees into `fragment`. Function definitions in a
  /// module template with body splices are instantiated as function-body
  /// fragments. The final materialized quote tokens are never reparsed as a
  /// whole.
  bool
  buildTemplateFragment(SyntaxFragment &fragment,
                        const QuoteTemplate &quoteTemplate,
                        llvm::ArrayRef<TemplateSlot> templateSlots,
                        llvm::ArrayRef<ParsedCodeArgument> codeArguments,
                        llvm::ArrayRef<Token> finalTokens,
                        const llvm::DenseMap<uint32_t, std::string> &synthetics,
                        const llvm::DenseMap<uint32_t, uint32_t> &lines,
                        SourceManager &sourceManager, FileID file,
                        DiagnosticEngine &diagnostics, FragmentContext context);

  /// Concatenates independently instantiated template sections into one parsed
  /// fragment. `ParsedToRaw` values in the sections are absolute argument token
  /// indices.
  static bool
  concatenateParsedFragments(llvm::ArrayRef<SyntaxFragment> sections,
                             bool functionBody, SourceManager &sourceManager,
                             FileID file, std::shared_ptr<ParsedFile> &parsed,
                             llvm::SmallVectorImpl<uint32_t> &parsedToRaw);
};

} // namespace pllvm

#endif // PLLVM_PARSE_SYNTAXBUILDER_H
