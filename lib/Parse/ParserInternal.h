// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_PARSE_PARSERINTERNAL_H
#define PLLVM_LIB_PARSE_PARSERINTERNAL_H

#include "TokenLineResolver.h"

#include "pllvm/Parse/Parser.h"
#include "pllvm/Syntax/Attributes.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSet.h"

#include <utility>

namespace pllvm::detail {

class ParserTokenCursor {
public:
  explicit ParserTokenCursor(const TokenizedBuffer &Tokens,
                             TokenIndex Start = TokenIndex(0))
      : Tokens(&Tokens), Current(Start) {
    if (Tokens.empty())
      return;
    if (Current.getRawEncoding() >= Tokens.size())
      Current = TokenIndex(static_cast<uint32_t>(Tokens.size() - 1));
  }

  TokenIndex getIndex() const { return Current; }
  const TokenizedBuffer &getTokens() const { return *Tokens; }
  bool isAtEnd() const { return peek().Kind == TokenKind::Eof; }

  const Token &peek(size_t Offset = 0) const {
    return Tokens->getToken(peekIndex(Offset));
  }
  TokenIndex peekIndex(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding();
    uint32_t Limit = static_cast<uint32_t>(Tokens->size() - 1);
    return TokenIndex(Index + Offset > Limit ? Limit : Index + Offset);
  }
  llvm::StringRef spelling(size_t Offset = 0) const {
    return Tokens->getSpelling(peekIndex(Offset));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(llvm::StringRef Text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == Text;
  }
  bool atKeyword(size_t Offset, llvm::StringRef Text) const {
    return peek(Offset).Kind == TokenKind::Identifier &&
           spelling(Offset) == Text;
  }
  void advance() {
    if (!isAtEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t Count) {
    for (size_t I = 0; I != Count; ++I)
      advance();
  }
  void advanceTo(TokenIndex Target) {
    while (!isAtEnd() && Current < Target)
      advance();
  }
  void setIndex(TokenIndex Target) {
    uint32_t Limit = static_cast<uint32_t>(Tokens->size() - 1);
    Current = TokenIndex(
        Target.getRawEncoding() > Limit ? Limit : Target.getRawEncoding());
  }
  void advancePast(TokenIndex Target) {
    advanceTo(Target);
    if (Current == Target)
      advance();
  }
  bool consume(TokenKind Kind) {
    if (!at(Kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef Text) {
    if (!atKeyword(Text))
      return false;
    advance();
    return true;
  }
  TokenIndex previousIndex() const {
    uint32_t Index = Current.getRawEncoding();
    return TokenIndex(Index == 0 ? 0 : Index - 1);
  }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
};

class ParserImpl {
public:
  ParserImpl(SourceManager &SourceManager, TokenizedBuffer TokenBuffer,
             DiagnosticEngine &Diagnostics,
             llvm::ArrayRef<MacroInsertion> MacroInsertions)
      : Tokens(std::move(TokenBuffer)), Diagnostics(Diagnostics),
        Cursor(Tokens), LineSource(Tokens) {
    (void)SourceManager;
    SortedInsertions.reserve(MacroInsertions.size());
    for (const MacroInsertion &Insertion : MacroInsertions) {
      Insertions[Insertion.TokenStart].push_back(&Insertion);
      SortedInsertions.push_back(&Insertion);
    }
    llvm::sort(SortedInsertions,
               [](const MacroInsertion *Lhs, const MacroInsertion *Rhs) {
                 if (Lhs->TokenStart != Rhs->TokenStart)
                   return Lhs->TokenStart < Rhs->TokenStart;
                 return Lhs->TokenEnd > Rhs->TokenEnd;
               });
  }

  ParsedFile parse();

private:
  uint32_t lineOf(TokenIndex Index) { return LineSource.lineOf(Index); }
  bool isAttributeName(llvm::StringRef Name) {
    // An empty spelling is not an attribute and cannot key the cache because
    // DenseMap<StringRef> reserves empty strings for its sentinels.
    if (Name.empty())
      return isKnownAttributeName(Name);
    auto It = AttributeNames.find(Name);
    if (It != AttributeNames.end())
      return It->second;
    bool Known = isKnownAttributeName(Name);
    AttributeNames.try_emplace(Name, Known);
    return Known;
  }

  bool atItemStart(TokenIndex Index) const;
  bool continuesInstruction(TokenIndex Start, TokenIndex Index);
  void skipToNextItem();
  /// True when the global name at NameIndex lies inside the declaration that
  /// starts at Start, so clamping it against the declaration end is a no-op.
  bool nameIsInDeclaration(TokenIndex Start, TokenIndex NameIndex);

  TokenIndex findMatching(TokenKind Open, TokenKind Close,
                          TokenIndex Start) const;
  TokenIndex findEndOfLine(TokenIndex Start, bool TrackAngles = true);
  TokenIndex findFirstOf(TokenKind Kind, TokenIndex Start) const;
  void diagnoseExpected(llvm::StringRef Expected);
  void diagnoseRejected(TokenIndex Index);

  void parseTypeDefinition();
  bool isTypeStartToken(TokenIndex Index) const;
  bool isTypeKeywordToken(TokenIndex Index) const;
  NodeId parseTypeNode(TokenIndex Limit, bool Diagnose = true);
  void parseInstructionTypes(TokenIndex Start, TokenIndex End);
  void parseInstructionOperands(TokenIndex Start, TokenIndex End);
  void parseAttributeRange(TokenIndex Start, TokenIndex End, bool SkipLead);
  void parseFunctionHeaderNodes(TokenIndex Start, TokenIndex NameIndex,
                                TokenIndex HeaderEnd);
  void parseComdat();
  void parseAttributeGroup();
  void parseMetadataItem();
  void parseGlobalItem();
  void parseSimpleItem(NodeKind Kind);
  void parseDeclaration(bool IsDefinition);
  void parseMetaBody(NodeKind Kind);
  void parseMetaIf();
  void parseCfgGroup();
  bool isTerminator(TokenIndex Start, TokenIndex End) const;
  const MacroInsertion *
  insertionAt(TokenIndex Index, const MacroInsertion *Exclude = nullptr) const;
  llvm::SmallVector<const MacroInsertion *, 2>
  nestedInsertions(const MacroInsertion &Outer, uint32_t Begin,
                   uint32_t End) const;
  TokenIndex mapInsertionToken(const MacroInsertion &Insertion,
                               TokenIndex Token) const;
  bool spliceFunctionBody(const MacroInsertion &Insertion, bool &InBlock,
                          TokenIndex &BlockLabel, TokenIndex &BlockStart,
                          uint32_t &BlockFirstChild);
  bool appendFunctionItem(const MacroInsertion &Insertion, NodeId Function);

  NodeId addItem(NodeKind Kind, TokenIndex Start, TokenIndex End) {
    return addItemWithChildren(Kind, Start, End,
                               static_cast<uint32_t>(Tree.size()));
  }
  NodeId addItemWithChildren(NodeKind Kind, TokenIndex Start, TokenIndex End,
                             uint32_t FirstChild) {
    NodeId Id = Tree.addNode(Kind, Start, End, FirstChild);
    Items.push_back(Id);
    return Id;
  }

  TokenizedBuffer Tokens;
  DiagnosticEngine &Diagnostics;
  ParserTokenCursor Cursor;
  TokenLineResolver LineSource;
  ParseTree Tree;
  llvm::SmallVector<NodeId, 0> Items;
  llvm::DenseMap<uint32_t, llvm::SmallVector<const MacroInsertion *, 2>>
      Insertions;
  /// Insertions sorted by start token (and widest first), so a nested-splice
  /// query visits only the insertions inside the requested token range instead
  /// of every insertion in the module.
  llvm::SmallVector<const MacroInsertion *, 0> SortedInsertions;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 8> LastTypeRanges;
  llvm::StringSet<> TypeNames;
  /// Caches whether a spelling names a known attribute. Attribute lookups walk
  /// long name tables, and instruction scanning asks repeatedly for the same
  /// keywords. Keys point into the token buffer, which outlives the parser.
  llvm::DenseMap<llvm::StringRef, bool> AttributeNames;
};

} // namespace pllvm::detail

#endif // PLLVM_LIB_PARSE_PARSERINTERNAL_H
