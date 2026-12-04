// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_PARSE_MACROSINTERNAL_H
#define PLLVM_LIB_PARSE_MACROSINTERNAL_H

#include "pllvm/Meta/Engine.h"
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/SyntaxBuilder.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"

#include <memory>
#include <string>

namespace pllvm::detail {

using meta::CodeFragment;
using meta::Value;
using meta::ValueKind;

struct MacroDefinition {
  std::string Name;
  std::string Origin;
  std::string OriginFile;
  uint32_t OriginLine = 0;
  uint32_t DefinitionLine = 0;
  std::shared_ptr<TokenizedBuffer> Buffer;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  llvm::SmallVector<meta::Parameter, 0> Parameters;
  llvm::SmallVector<std::shared_ptr<QuoteTemplate>, 0> Quotes;
  llvm::DenseMap<uint32_t, uint64_t> QuoteIds;
  SourceLocation Location;
};

struct MetaDefinition {
  std::string Name;
  std::shared_ptr<TokenizedBuffer> Buffer;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  llvm::SmallVector<meta::Parameter, 0> Parameters;
  llvm::SmallVector<std::shared_ptr<QuoteTemplate>, 0> Quotes;
  llvm::DenseMap<uint32_t, uint64_t> QuoteIds;
  ValueKind ReturnKind = ValueKind::Integer;
  unsigned ReturnBits = 64;
};

struct Argument {
  meta::Parameter::Kind Kind = meta::Parameter::Kind::Code;
  llvm::SmallVector<Token, 0> Tokens;
  llvm::SmallVector<std::pair<uint32_t, std::string>, 0> Synthetic;
  llvm::SmallVector<uint32_t, 0> Lines;
};

class Expander;

class ExpansionRuntime : public meta::Runtime {
public:
  explicit ExpansionRuntime(Expander &Expander) : ExpanderRef(Expander) {}
  llvm::Expected<Value> findConstant(llvm::StringRef Name) override;
  llvm::Expected<Value> call(llvm::StringRef Callee,
                             llvm::ArrayRef<Value> Arguments,
                             TokenIndex Location) override;
  llvm::Expected<Value> resolveType(llvm::StringRef Spelling,
                                    TokenIndex Location) override;
  llvm::StringRef dataLayout() const override;

private:
  Expander &ExpanderRef;
};

class Expander {
public:
  Expander(const TokenizedBuffer &Tokens, DiagnosticEngine &Diagnostics,
           llvm::StringMap<MacroDefinition> &Macros,
           llvm::StringMap<MetaDefinition> &MetaFunctions,
           llvm::ArrayRef<MacroOrigin> Origins,
           llvm::ArrayRef<MacroInsertion> Inherited, llvm::StringRef DataLayout,
           size_t TokenLimit)
      : Tokens(Tokens), Diagnostics(Diagnostics), Origins(Origins),
        Inherited(Inherited), Macros(Macros), MetaFunctions(MetaFunctions),
        DataLayout(DataLayout), TokenLimit(TokenLimit), RuntimeImpl(*this),
        Engine(RuntimeImpl, Diagnostics) {}

  ExpandedTokens run();
  bool didExpand() const { return DidExpand; }
  bool tooLarge() const { return TooLarge; }

  llvm::Expected<Value> findConstant(llvm::StringRef Name);
  llvm::Expected<Value> callFunction(llvm::StringRef Callee,
                                     llvm::ArrayRef<Value> Arguments,
                                     TokenIndex Location);
  llvm::Expected<Value> resolveType(llvm::StringRef Spelling);
  llvm::StringRef dataLayout() const { return DataLayout; }

private:
  uint32_t findMatching(uint32_t Open, TokenKind OpenKind,
                        TokenKind CloseKind) const;
  bool at(uint32_t Index, TokenKind Kind) const {
    return Index < Tokens.size() &&
           Tokens.getToken(TokenIndex(Index)).Kind == Kind;
  }
  bool keyword(uint32_t Index, llvm::StringRef Text) const {
    return at(Index, TokenKind::Identifier) &&
           Tokens.getSpelling(TokenIndex(Index)) == Text;
  }
  std::string spelling(uint32_t Index) const {
    return Tokens.getSpelling(TokenIndex(Index)).str();
  }
  void collectDefinitions();
  std::shared_ptr<TokenizedBuffer> copyRange(uint32_t Begin, uint32_t End);
  void collectMacroDefinitions();
  void buildQuoteTemplates(
      TokenizedBuffer &Buffer, TokenIndex BodyOpen, TokenIndex BodyClose,
      llvm::ArrayRef<meta::Parameter> Parameters,
      llvm::SmallVectorImpl<std::shared_ptr<QuoteTemplate>> &Quotes,
      llvm::DenseMap<uint32_t, uint64_t> &QuoteIds);
  void collectMetaDefinitions();
  void collectNamedTypes();
  bool parseInvocation(uint32_t Start, uint32_t &End,
                       llvm::ArrayRef<meta::Parameter> Parameters,
                       llvm::SmallVector<Argument, 0> &Arguments) const;
  void buildEnclosingBraces();
  bool isInsideFunction(uint32_t Index);
  Value argumentValue(const Argument &Argument,
                      const meta::Parameter &Parameter, TokenIndex Location);
  std::shared_ptr<const CodeFragment>
  argumentFragment(const Argument &Argument) const;
  Argument fragmentArgument(const CodeFragment &Fragment) const;
  void materialize(const CodeFragment &Fragment, llvm::StringRef ExpansionId,
                   TokenIndex Invocation, llvm::SmallVectorImpl<Token> &Output,
                   llvm::DenseMap<uint32_t, std::string> &Synthetic,
                   llvm::DenseMap<uint32_t, uint32_t> &Lines,
                   uint32_t LineBase);
  void materializeLiteral(
      const CodeFragment &Fragment, llvm::StringRef ExpansionId,
      bool RenameLocals, TokenIndex Invocation, unsigned &SpliceCounter,
      llvm::StringMap<std::string> &Renames,
      llvm::StringMap<std::string> &LabelRenames,
      const llvm::DenseMap<uint32_t, std::string> &TypeRenames,
      llvm::SmallVectorImpl<Token> &Output,
      llvm::DenseMap<uint32_t, std::string> &Synthetic,
      llvm::DenseMap<uint32_t, uint32_t> &Lines, uint32_t LineBase);
  void appendSplice(const Argument &Argument, llvm::StringRef ExpansionId,
                    unsigned SpliceIndex, TokenIndex Invocation,
                    llvm::SmallVectorImpl<Token> &Output,
                    llvm::DenseMap<uint32_t, std::string> &Synthetic,
                    llvm::DenseMap<uint32_t, uint32_t> &Lines,
                    uint32_t LineBase);
  std::string remapMacroError(const MacroDefinition &Macro,
                              llvm::StringRef Message) const;
  void appendExpansion(const CodeFragment &Fragment,
                       const MacroDefinition &Macro, TokenIndex Invocation,
                       bool InFunction, llvm::StringRef ExpansionId,
                       llvm::SmallVectorImpl<Token> &Output,
                       llvm::DenseMap<uint32_t, std::string> &Synthetic,
                       llvm::DenseMap<uint32_t, uint32_t> &Lines,
                       llvm::DenseMap<uint32_t, SourceLocation> &Locations,
                       llvm::SmallVectorImpl<MacroInsertion> &Insertions,
                       unsigned ExpansionLineBase);
  SyntaxBuilder::ParsedCodeArgument buildParsedCodeArgument(
      const CodeFragment &Argument, llvm::ArrayRef<Token> Tokens,
      const llvm::DenseMap<uint32_t, std::string> &Synthetics,
      const llvm::DenseMap<uint32_t, uint32_t> &Lines, bool InFunction);
  bool codePieceContext(const CodeFragment::Piece &Piece, bool Fallback) const;

  const TokenizedBuffer &Tokens;
  DiagnosticEngine &Diagnostics;
  llvm::ArrayRef<MacroOrigin> Origins;
  llvm::ArrayRef<MacroInsertion> Inherited;
  llvm::StringMap<MacroDefinition> &Macros;
  llvm::StringMap<MetaDefinition> &MetaFunctions;
  llvm::StringSet<> NamedTypeNames;
  llvm::StringRef DataLayout;
  size_t TokenLimit;
  bool TooLarge = false;
  ExpansionRuntime RuntimeImpl;
  meta::Engine Engine;
  llvm::StringMap<Value> ConstantCache;
  llvm::StringMap<Value> CallCache;
  llvm::DenseMap<uint64_t, std::shared_ptr<QuoteTemplate>> Templates;
  llvm::StringSet<> ActiveCalls;
  llvm::SmallVector<bool, 0> Removed;
  /// For every token, the innermost brace opened before it, or InvalidIndex.
  /// Built on the first function-body query so macro-heavy modules answer each
  /// invocation in constant time instead of scanning backwards to the start of
  /// the enclosing function.
  llvm::SmallVector<uint32_t, 0> EnclosingBraces;
  /// Owner kind of each brace: -1 unknown, 0 not a function body, 1 function
  /// body.
  llvm::SmallVector<int8_t, 0> BraceOwners;
  bool BracesBuilt = false;
  unsigned ExpansionCounter = 0;
  bool DidExpand = false;
};

std::string valueKey(const Value &InputValue);
std::string joinSpellings(const TokenizedBuffer &Tokens, uint32_t Begin,
                          uint32_t End);
llvm::StringRef argumentSpelling(const Argument &Argument, size_t Index);
std::string joinArgumentSpellings(const Argument &Argument);
llvm::StringRef
syntheticSpelling(const llvm::DenseMap<uint32_t, std::string> &Synthetics,
                  uint32_t Index);
uint32_t fragmentTokenCount(const CodeFragment &Fragment);

} // namespace pllvm::detail

#endif // PLLVM_LIB_PARSE_MACROSINTERNAL_H
