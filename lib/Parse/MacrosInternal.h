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

using namespace llvm;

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
  SmallVector<meta::Parameter, 0> Parameters;
  SmallVector<std::shared_ptr<QuoteTemplate>, 0> Quotes;
  DenseMap<uint32_t, uint64_t> QuoteIds;
  SourceLocation Location;
};

struct MetaDefinition {
  std::string Name;
  std::shared_ptr<TokenizedBuffer> Buffer;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  SmallVector<meta::Parameter, 0> Parameters;
  SmallVector<std::shared_ptr<QuoteTemplate>, 0> Quotes;
  DenseMap<uint32_t, uint64_t> QuoteIds;
  ValueKind ReturnKind = ValueKind::Integer;
  unsigned ReturnBits = 64;
};

struct Argument {
  meta::Parameter::Kind Kind = meta::Parameter::Kind::Code;
  SmallVector<Token, 0> Tokens;
  SmallVector<std::pair<uint32_t, std::string>, 0> Synthetic;
  SmallVector<uint32_t, 0> Lines;
};

class Expander;

class ExpansionRuntime : public meta::Runtime {
public:
  explicit ExpansionRuntime(Expander &Expander) : ExpanderRef(Expander) {}
  Expected<Value> findConstant(StringRef Name) override;
  Expected<Value> call(StringRef Callee, ArrayRef<Value> Arguments,
                       TokenIndex Location) override;
  Expected<Value> resolveType(StringRef Spelling, TokenIndex Location) override;
  StringRef dataLayout() const override;

private:
  Expander &ExpanderRef;
};

class Expander {
public:
  Expander(const TokenizedBuffer &Tokens, DiagnosticEngine &Diagnostics,
           StringMap<MacroDefinition> &Macros,
           StringMap<MetaDefinition> &MetaFunctions,
           ArrayRef<MacroOrigin> Origins, ArrayRef<MacroInsertion> Inherited,
           StringRef DataLayout, size_t TokenLimit)
      : Tokens(Tokens), Diagnostics(Diagnostics), Origins(Origins),
        Inherited(Inherited), Macros(Macros), MetaFunctions(MetaFunctions),
        DataLayout(DataLayout), TokenLimit(TokenLimit), RuntimeImpl(*this),
        Engine(RuntimeImpl, Diagnostics) {}

  ExpandedTokens run();
  bool didExpand() const { return DidExpand; }
  bool tooLarge() const { return TooLarge; }

  Expected<Value> findConstant(StringRef Name);
  Expected<Value> callFunction(StringRef Callee, ArrayRef<Value> Arguments,
                               TokenIndex Location);
  Expected<Value> resolveType(StringRef Spelling);
  StringRef dataLayout() const { return DataLayout; }

private:
  uint32_t findMatching(uint32_t Open, TokenKind OpenKind,
                        TokenKind CloseKind) const;
  bool at(uint32_t Index, TokenKind Kind) const {
    return Index < Tokens.size() &&
           Tokens.getToken(TokenIndex(Index)).Kind == Kind;
  }
  bool keyword(uint32_t Index, StringRef Text) const {
    return at(Index, TokenKind::Identifier) &&
           Tokens.getSpelling(TokenIndex(Index)) == Text;
  }
  std::string spelling(uint32_t Index) const {
    return Tokens.getSpelling(TokenIndex(Index)).str();
  }
  void collectDefinitions();
  std::shared_ptr<TokenizedBuffer> copyRange(uint32_t Begin, uint32_t End);
  void collectMacroDefinitions();
  void
  buildQuoteTemplates(TokenizedBuffer &Buffer, TokenIndex BodyOpen,
                      TokenIndex BodyClose,
                      ArrayRef<meta::Parameter> Parameters,
                      SmallVectorImpl<std::shared_ptr<QuoteTemplate>> &Quotes,
                      DenseMap<uint32_t, uint64_t> &QuoteIds);
  void collectMetaDefinitions();
  void collectNamedTypes();
  bool parseInvocation(uint32_t Start, uint32_t &End,
                       ArrayRef<meta::Parameter> Parameters,
                       SmallVector<Argument, 0> &Arguments) const;
  void buildEnclosingBraces();
  bool isInsideFunction(uint32_t Index);
  Value argumentValue(const Argument &Argument,
                      const meta::Parameter &Parameter, TokenIndex Location);
  std::shared_ptr<const CodeFragment>
  argumentFragment(const Argument &Argument) const;
  Argument fragmentArgument(const CodeFragment &Fragment) const;
  void materialize(const CodeFragment &Fragment, StringRef ExpansionId,
                   TokenIndex Invocation, SmallVectorImpl<Token> &Output,
                   DenseMap<uint32_t, std::string> &Synthetic,
                   DenseMap<uint32_t, uint32_t> &Lines, uint32_t LineBase);
  void materializeLiteral(const CodeFragment &Fragment, StringRef ExpansionId,
                          bool RenameLocals, TokenIndex Invocation,
                          unsigned &SpliceCounter,
                          StringMap<std::string> &Renames,
                          StringMap<std::string> &LabelRenames,
                          const DenseMap<uint32_t, std::string> &TypeRenames,
                          SmallVectorImpl<Token> &Output,
                          DenseMap<uint32_t, std::string> &Synthetic,
                          DenseMap<uint32_t, uint32_t> &Lines,
                          uint32_t LineBase);
  void appendSplice(const Argument &Argument, StringRef ExpansionId,
                    unsigned SpliceIndex, TokenIndex Invocation,
                    SmallVectorImpl<Token> &Output,
                    DenseMap<uint32_t, std::string> &Synthetic,
                    DenseMap<uint32_t, uint32_t> &Lines, uint32_t LineBase);
  std::string remapMacroError(const MacroDefinition &Macro,
                              StringRef Message) const;
  void appendExpansion(const CodeFragment &Fragment,
                       const MacroDefinition &Macro, TokenIndex Invocation,
                       bool InFunction, StringRef ExpansionId,
                       SmallVectorImpl<Token> &Output,
                       DenseMap<uint32_t, std::string> &Synthetic,
                       DenseMap<uint32_t, uint32_t> &Lines,
                       DenseMap<uint32_t, SourceLocation> &Locations,
                       SmallVectorImpl<MacroInsertion> &Insertions,
                       unsigned ExpansionLineBase);
  SyntaxBuilder::ParsedCodeArgument
  buildParsedCodeArgument(const CodeFragment &Argument, ArrayRef<Token> Tokens,
                          const DenseMap<uint32_t, std::string> &Synthetics,
                          const DenseMap<uint32_t, uint32_t> &Lines,
                          bool InFunction);
  bool codePieceContext(const CodeFragment::Piece &Piece, bool Fallback) const;

  const TokenizedBuffer &Tokens;
  DiagnosticEngine &Diagnostics;
  ArrayRef<MacroOrigin> Origins;
  ArrayRef<MacroInsertion> Inherited;
  StringMap<MacroDefinition> &Macros;
  StringMap<MetaDefinition> &MetaFunctions;
  StringSet<> NamedTypeNames;
  StringRef DataLayout;
  size_t TokenLimit;
  bool TooLarge = false;
  ExpansionRuntime RuntimeImpl;
  meta::Engine Engine;
  StringMap<Value> ConstantCache;
  StringMap<Value> CallCache;
  DenseMap<uint64_t, std::shared_ptr<QuoteTemplate>> Templates;
  StringSet<> ActiveCalls;
  SmallVector<bool, 0> Removed;
  /// For every token, the innermost brace opened before it, or InvalidIndex.
  /// Built on the first function-body query so macro-heavy modules answer each
  /// invocation in constant time instead of scanning backwards to the start of
  /// the enclosing function.
  SmallVector<uint32_t, 0> EnclosingBraces;
  /// Owner kind of each brace: -1 unknown, 0 not a function body, 1 function
  /// body.
  SmallVector<int8_t, 0> BraceOwners;
  bool BracesBuilt = false;
  unsigned ExpansionCounter = 0;
  bool DidExpand = false;
};

std::string valueKey(const Value &InputValue);
std::string joinSpellings(const TokenizedBuffer &Tokens, uint32_t Begin,
                          uint32_t End);
StringRef argumentSpelling(const Argument &Argument, size_t Index);
std::string joinArgumentSpellings(const Argument &Argument);
StringRef syntheticSpelling(const DenseMap<uint32_t, std::string> &Synthetics,
                            uint32_t Index);
uint32_t fragmentTokenCount(const CodeFragment &Fragment);

} // namespace pllvm::detail

#endif // PLLVM_LIB_PARSE_MACROSINTERNAL_H
