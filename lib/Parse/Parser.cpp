// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"

#include "TokenLineResolver.h"

#include "pllvm/Parse/Lexer.h"
#include "pllvm/Syntax/Attributes.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

namespace pllvm {

/// Finds the matching closing token at or before `Limit`. Returns `Limit` when
/// the construct does not close inside the budget.
static uint32_t findMatchingBefore(const TokenizedBuffer &Tokens, uint32_t Open,
                                   TokenKind OpenKind, TokenKind CloseKind,
                                   uint32_t Limit) {
  unsigned Depth = 0;
  uint32_t Size = static_cast<uint32_t>(Tokens.size());
  for (uint32_t I = Open; I < Limit && I < Size; ++I) {
    TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == OpenKind)
      ++Depth;
    else if (Kind == CloseKind) {
      if (--Depth == 0)
        return I;
    }
  }
  return Limit;
}

namespace {

/// Meta definitions must name their function and open their body close to the
/// defining keyword. Bounding the search keeps malformed files from turning
/// every definition into a scan to the end of the file.
constexpr uint32_t MaxMetaHeaderTokens = 4096;

class TokenCursor {
public:
  explicit TokenCursor(const TokenizedBuffer &Tokens,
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
  TokenCursor Cursor;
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

} // namespace

bool ParserImpl::atItemStart(TokenIndex Index) const {
  const Token &Token = Tokens.getToken(Index);
  switch (Token.Kind) {
  case TokenKind::Eof:
  case TokenKind::GlobalName:
  case TokenKind::LocalName:
  case TokenKind::MetadataName:
  case TokenKind::MetaName:
  case TokenKind::Identifier:
  case TokenKind::Hash:
    return true;
  default:
    return false;
  }
}

bool ParserImpl::continuesInstruction(TokenIndex Start, TokenIndex Index) {
  const Token &Token = Tokens.getToken(Index);
  bool HasNext = Index.getRawEncoding() + 1 < Tokens.size();
  TokenKind Next =
      HasNext ? Tokens.getToken(TokenIndex(Index.getRawEncoding() + 1)).Kind
              : TokenKind::Eof;
  // A label definition begins a new basic block regardless of how its name
  // reads, so `catch:` must not be mistaken for a landingpad clause.
  if (Next == TokenKind::Colon)
    return false;
  switch (Token.Kind) {
  case TokenKind::LocalName:
    // A result name begins a new instruction; any other local name is an
    // operand of the instruction on the previous line.
    return Next != TokenKind::Equal;
  case TokenKind::Integer:
  case TokenKind::String:
    // Without a colon this is an operand of the previous line.
    return true;
  case TokenKind::GlobalName:
    // `@name!(...)` is a macro invocation.  Anything else is a callee or a
    // global operand that continues the previous line.
    return Next != TokenKind::Exclaim;
  case TokenKind::Hash:
    // Debug records and conditional-compilation attributes start new units.
    return false;
  case TokenKind::Identifier: {
    if (isTypeKeywordToken(Index) || isAttributeName(Tokens.getSpelling(Index)))
      return true;
    // Remaining instruction words can only be a continuation of the previous
    // line: clause keywords, fast-math and instruction flags, and atomics
    // details.  A different word starts a new instruction.
    if (llvm::StringSwitch<bool>(Tokens.getSpelling(Index))
            .Cases({"to",        "unwind",    "cleanup",    "catch",
                    "filter",    "within",    "from",       "label",
                    "caller",    "none",      "inrange",    "vscale",
                    "x",         "splat",     "syncscope",  "align",
                    "addrspace", "weak",      "atomic",     "volatile",
                    "seq_cst",   "acquire",   "release",    "acq_rel",
                    "unordered", "monotonic", "fast",       "nnan",
                    "ninf",      "nsz",       "arcp",       "contract",
                    "afn",       "reassoc",   "nuw",        "nsw",
                    "nusw",      "exact",     "inbounds",   "nneg",
                    "disjoint",  "samesign",  "sideeffect", "inteldialect",
                    "alignstack"},
                   true)
            .Default(false))
      return true;

    // Some instruction words are also opcodes or flags, as in
    // `atomicrmw\n  add ...` and `icmp\n  eq ...`.  Continue when the word
    // occupies the operation or predicate slot of the current instruction.
    TokenCursor Scan(Tokens, Start);
    while (Scan.at(TokenKind::Hash) &&
           Scan.peek(1).Kind == TokenKind::LBracket) {
      TokenIndex Close =
          findMatching(TokenKind::LBracket, TokenKind::RBracket,
                       TokenIndex(Scan.getIndex().getRawEncoding() + 1));
      Scan.advancePast(Close);
    }
    if (Scan.at(TokenKind::LocalName) && Scan.peek(1).Kind == TokenKind::Equal)
      Scan.advance(2);
    if (Scan.atKeyword("tail") || Scan.atKeyword("musttail") ||
        Scan.atKeyword("notail"))
      Scan.advance();
    llvm::StringRef Opcode = Scan.spelling();
    if (Scan.at(TokenKind::Identifier)) {
      Scan.advance();
      while (!Scan.isAtEnd() && Scan.getIndex() < Index) {
        llvm::StringRef Word = Scan.spelling();
        bool Modifier = (Opcode == "atomicrmw" &&
                         (Word == "volatile" || Word == "elementwise")) ||
                        (Opcode == "icmp" && Word == "samesign") ||
                        (Opcode == "fcmp" &&
                         llvm::StringSwitch<bool>(Word)
                             .Cases({"fast", "nnan", "ninf", "nsz", "arcp",
                                     "contract", "afn", "reassoc"},
                                    true)
                             .Default(false));
        if (!Modifier)
          break;
        Scan.advance();
      }
      if (Scan.getIndex() == Index)
        return true;
    }
    return false;
  }
  default:
    return true;
  }
}

void ParserImpl::skipToNextItem() {
  uint32_t Line = lineOf(Cursor.getIndex());
  while (!Cursor.isAtEnd()) {
    Cursor.advance();
    if (Cursor.isAtEnd())
      return;
    if (lineOf(Cursor.getIndex()) > Line && atItemStart(Cursor.getIndex()))
      return;
  }
}

bool ParserImpl::nameIsInDeclaration(TokenIndex Start, TokenIndex NameIndex) {
  if (!Tokens.getToken(NameIndex).is(TokenKind::GlobalName))
    return false;
  // Mirror findEndOfLine's break rules but stop at the name: if the scan
  // reaches the name without breaking, the declaration end is at or after it.
  uint32_t StartLine = lineOf(Start);
  unsigned Depth = 0;
  for (uint32_t I = Start.getRawEncoding() + 1; I < NameIndex.getRawEncoding();
       ++I) {
    TokenIndex Index(I);
    TokenKind Kind = Tokens.getToken(Index).Kind;
    if (Kind == TokenKind::RBrace && Depth == 0)
      return false;
    if (Depth == 0 && lineOf(Index) > StartLine)
      return false;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::LBrace || Kind == TokenKind::Less)
      ++Depth;
    else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
             Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
      if (Depth != 0)
        --Depth;
    }
  }
  // findEndOfLine also tests the name token itself before including it. A name
  // inside brackets is not affected by the line break.
  return Depth != 0 || lineOf(NameIndex) <= StartLine;
}

TokenIndex ParserImpl::findMatching(TokenKind Open, TokenKind Close,
                                    TokenIndex Start) const {
  TokenCursor Cursor(Tokens, Start);
  if (!Cursor.at(Open))
    return Start;
  unsigned Depth = 0;
  while (!Cursor.isAtEnd()) {
    if (Cursor.at(Open)) {
      ++Depth;
    } else if (Cursor.at(Close)) {
      if (--Depth == 0)
        return Cursor.getIndex();
    }
    Cursor.advance();
  }
  return TokenIndex(static_cast<uint32_t>(Tokens.size() - 1));
}

TokenIndex ParserImpl::findFirstOf(TokenKind Kind, TokenIndex Start) const {
  TokenCursor Cursor(Tokens, Start);
  while (!Cursor.isAtEnd() && !Cursor.at(Kind))
    Cursor.advance();
  return Cursor.getIndex();
}

TokenIndex ParserImpl::findEndOfLine(TokenIndex Start, bool TrackAngles) {
  TokenCursor Cursor(Tokens, Start);
  uint32_t StartLine = lineOf(Start);
  unsigned Depth = 0;
  TokenIndex Last = Start;
  while (!Cursor.isAtEnd()) {
    TokenKind Kind = Cursor.peek().Kind;
    if (Kind == TokenKind::RBrace && Depth == 0)
      break;
    if (Depth == 0 && Cursor.getIndex() != Start &&
        lineOf(Cursor.getIndex()) > StartLine)
      break;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::LBrace || (TrackAngles && Kind == TokenKind::Less)) {
      ++Depth;
    } else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::RBrace ||
               (TrackAngles && Kind == TokenKind::Greater)) {
      if (Depth != 0)
        --Depth;
    }
    Last = Cursor.getIndex();
    Cursor.advance();
  }
  return Last;
}

void ParserImpl::diagnoseExpected(llvm::StringRef Expected) {
  Diagnostics.report(DiagnosticID::err_expected_token,
                     Tokens.getLocation(Cursor.getIndex()),
                     {Expected.str(), Cursor.spelling().str()});
}

void ParserImpl::diagnoseRejected(TokenIndex Index) {
  Diagnostics.report(DiagnosticID::err_rejected_directive,
                     Tokens.getLocation(Index),
                     {Tokens.getSpelling(Index).str()});
}

void ParserImpl::parseTypeDefinition() {
  TokenIndex Start = Cursor.getIndex();
  TypeNames.insert(Tokens.getSpelling(Start).drop_front());
  Cursor.advance();
  if (!Cursor.consume(TokenKind::Equal)) {
    diagnoseExpected("=");
    skipToNextItem();
    return;
  }
  TokenIndex End = findEndOfLine(Start);
  Cursor.consumeKeyword("type");
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  if (Cursor.getIndex().getRawEncoding() <= End.getRawEncoding())
    parseTypeNode(TokenIndex(End.getRawEncoding() + 1));
  Cursor.advancePast(End);
  addItemWithChildren(NodeKind::TypeDefinition, Start, End, FirstChild);
}

bool ParserImpl::isTypeStartToken(TokenIndex Index) const {
  switch (Tokens.getToken(Index).Kind) {
  case TokenKind::LocalName:
  case TokenKind::MetaName:
  case TokenKind::Identifier:
  case TokenKind::LBracket:
  case TokenKind::LBrace:
  case TokenKind::Less:
    return true;
  default:
    return false;
  }
}

bool ParserImpl::isTypeKeywordToken(TokenIndex Index) const {
  const Token &Token = Tokens.getToken(Index);
  switch (Token.Kind) {
  case TokenKind::LocalName:
  case TokenKind::MetaName:
  case TokenKind::LBracket:
  case TokenKind::LBrace:
  case TokenKind::Less:
    return true;
  case TokenKind::Identifier: {
    llvm::StringRef Spelling = Tokens.getSpelling(Index);
    if (Spelling == "void" || Spelling == "ptr" || Spelling == "label" ||
        Spelling == "token" || Spelling == "metadata" || Spelling == "str" ||
        Spelling == "list" || Spelling == "target" || Spelling == "x86_amx" ||
        Spelling == "half" || Spelling == "bfloat" || Spelling == "float" ||
        Spelling == "double" || Spelling == "x86_fp80" || Spelling == "fp128" ||
        Spelling == "ppc_fp128")
      return true;
    if (Spelling.size() > 1 && Spelling.front() == 'i') {
      uint64_t Bits = 0;
      if (!Spelling.drop_front().getAsInteger(10, Bits) && Bits != 0)
        return true;
    }
    if (Spelling.size() > 1 && Spelling.front() == 'b') {
      uint64_t Bits = 0;
      if (!Spelling.drop_front().getAsInteger(10, Bits) && Bits != 0)
        return true;
    }
    return false;
  }
  default:
    return false;
  }
}

void ParserImpl::parseFunctionHeaderNodes(TokenIndex Start,
                                          TokenIndex NameIndex,
                                          TokenIndex HeaderEnd) {
  // Return attributes may carry a type argument before the result type, as in
  // `define range(i32 0, 10) i32 @f()`.  Only a type keyword at the top level
  // starts the result type; type keywords inside attribute arguments belong to
  // the attribute.
  TokenCursor Header(Tokens, TokenIndex(Start.getRawEncoding() + 1));
  unsigned HeaderDepth = 0;
  while (!Header.isAtEnd() && Header.getIndex() < NameIndex) {
    TokenKind Kind = Header.peek().Kind;
    if (HeaderDepth == 0 && isTypeKeywordToken(Header.getIndex()))
      break;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::LBrace || Kind == TokenKind::Less)
      ++HeaderDepth;
    else if ((Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
              Kind == TokenKind::RBrace || Kind == TokenKind::Greater) &&
             HeaderDepth != 0)
      --HeaderDepth;
    Header.advance();
  }
  TokenIndex ReturnTypeStart = Header.getIndex();
  if (ReturnTypeStart < NameIndex) {
    Cursor.advanceTo(ReturnTypeStart);
    parseTypeNode(NameIndex);
    parseAttributeRange(TokenIndex(Start.getRawEncoding() + 1),
                        TokenIndex(ReturnTypeStart.getRawEncoding() - 1),
                        false);
  }
  Cursor.advanceTo(NameIndex);
  if (!Cursor.consume(TokenKind::GlobalName))
    return;
  if (!Cursor.at(TokenKind::LParen))
    return;
  TokenIndex ParamsOpen = Cursor.getIndex();
  Cursor.advance();
  uint32_t ParamFirst = static_cast<uint32_t>(Tree.size());
  while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen)) {
    TokenIndex ParameterRangeStart = Cursor.getIndex();
    // The parameter type is the first type token at the top level.  Type
    // keywords inside attribute arguments, such as `range(i32 0, 10)`, do not
    // start the parameter type.
    unsigned ParameterDepth = 0;
    while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen) &&
           !Cursor.at(TokenKind::Ellipsis)) {
      TokenKind Kind = Cursor.peek().Kind;
      if (ParameterDepth == 0 && isTypeKeywordToken(Cursor.getIndex()))
        break;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || Kind == TokenKind::Less)
        ++ParameterDepth;
      else if ((Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
                Kind == TokenKind::RBrace || Kind == TokenKind::Greater) &&
               ParameterDepth != 0)
        --ParameterDepth;
      Cursor.advance();
    }
    if (Cursor.at(TokenKind::RParen) || Cursor.at(TokenKind::Ellipsis))
      break;
    TokenIndex ParamStart = Cursor.getIndex();
    unsigned Depth = 0;
    TokenIndex ParamEnd = ParamStart;
    TokenCursor Scan(Tokens, ParamStart);
    while (!Scan.isAtEnd()) {
      TokenKind Kind = Scan.peek().Kind;
      if (Depth == 0 && (Kind == TokenKind::Comma || Kind == TokenKind::RParen))
        break;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || Kind == TokenKind::Less)
        ++Depth;
      else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
        if (Depth != 0)
          --Depth;
      }
      ParamEnd = Scan.getIndex();
      Scan.advance();
    }
    uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
    Cursor.advanceTo(ParamStart);
    parseTypeNode(TokenIndex(ParamEnd.getRawEncoding() + 1));
    parseAttributeRange(ParameterRangeStart, ParamEnd, false);
    Cursor.advanceTo(TokenIndex(ParamEnd.getRawEncoding() + 1));
    while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::Comma) &&
           !Cursor.at(TokenKind::RParen))
      Cursor.advance();
    Tree.addNode(NodeKind::Parameter, ParamStart, ParamEnd, FirstChild);
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  TokenIndex ParamsEnd = Cursor.getIndex();
  Tree.addNode(NodeKind::ParameterList, ParamsOpen, ParamsEnd, ParamFirst);
  if (ParamsEnd.getRawEncoding() + 1 <= HeaderEnd.getRawEncoding())
    parseAttributeRange(TokenIndex(ParamsEnd.getRawEncoding() + 1), HeaderEnd,
                        false);
  Cursor.advanceTo(NameIndex);
  Cursor.advance();
}

void ParserImpl::parseInstructionTypes(TokenIndex Start, TokenIndex End) {
  LastTypeRanges.clear();
  TokenCursor Scan(Tokens, Start);
  while (!Scan.isAtEnd() &&
         Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
    TokenKind Kind = Scan.peek().Kind;
    bool FollowsType = false;
    for (const auto &Range : LastTypeRanges)
      if (Range.second.getRawEncoding() + 1 ==
          Scan.getIndex().getRawEncoding()) {
        FollowsType = true;
        break;
      }
    if (FollowsType &&
        (Kind == TokenKind::LBrace || Kind == TokenKind::LBracket ||
         Kind == TokenKind::Less)) {
      Scan.advance();
      continue;
    }
    bool KnownNamedType = Kind == TokenKind::LocalName &&
                          TypeNames.contains(Scan.spelling().drop_front());
    if ((Kind == TokenKind::LocalName && !KnownNamedType) ||
        Kind == TokenKind::MetaName || !isTypeKeywordToken(Scan.getIndex()) ||
        Tokens.getSpelling(Scan.getIndex()) == "label") {
      Scan.advance();
      continue;
    }
    TokenIndex TypeStart = Scan.getIndex();
    Cursor.advanceTo(TypeStart);
    parseTypeNode(TokenIndex(End.getRawEncoding() + 1), /*Diagnose=*/false);
    if (Cursor.getIndex().getRawEncoding() <= TypeStart.getRawEncoding()) {
      Scan.advance();
    } else {
      LastTypeRanges.push_back(
          {TypeStart, TokenIndex(Cursor.getIndex().getRawEncoding() - 1)});
      Scan.advanceTo(Cursor.getIndex());
    }
  }
}

void ParserImpl::parseAttributeRange(TokenIndex Start, TokenIndex End,
                                     bool SkipLead) {
  TokenCursor Scan(Tokens, Start);
  bool SawOpcode = false;
  TokenIndex FirstAttribute;
  TokenIndex LastAttribute;
  uint32_t FirstChild = 0;
  auto AddAttribute = [&](TokenIndex Begin, TokenIndex Finish,
                          uint32_t ChildFirst) {
    if (!FirstAttribute.isValid()) {
      FirstAttribute = Begin;
      // Start the attribute list at the first attribute's subtree, which may
      // already contain the type argument of a typed attribute.
      FirstChild = ChildFirst;
    }
    LastAttribute = Finish;
    Tree.addNode(NodeKind::Attribute, Begin, Finish, ChildFirst);
  };
  while (!Scan.isAtEnd() &&
         Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
    TokenKind Kind = Scan.peek().Kind;
    if (SkipLead && Kind == TokenKind::LocalName &&
        Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::Equal) {
      Scan.advance(2);
      continue;
    }
    if (SkipLead && !SawOpcode && Kind == TokenKind::Identifier) {
      SawOpcode = true;
      Scan.advance();
      continue;
    }
    if (Kind == TokenKind::AttrGroup) {
      AddAttribute(Scan.getIndex(), Scan.getIndex(),
                   static_cast<uint32_t>(Tree.size()));
      Scan.advance();
      continue;
    }
    if (Kind != TokenKind::Identifier || !isAttributeName(Scan.spelling())) {
      Scan.advance();
      continue;
    }
    TokenIndex AttrStart = Scan.getIndex();
    TokenIndex AttrEnd = AttrStart;
    uint32_t ChildFirst = static_cast<uint32_t>(Tree.size());
    Scan.advance();
    if (!Scan.isAtEnd() &&
        Scan.getIndex().getRawEncoding() <= End.getRawEncoding() &&
        Scan.at(TokenKind::LParen)) {
      TokenIndex Open = Scan.getIndex();
      unsigned Depth = 0;
      if (Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
          isTypeKeywordToken(
              TokenIndex(Scan.getIndex().getRawEncoding() + 1))) {
        // Typed attribute arguments such as `byval(%T)` and
        // `range(i32 0, 10)` parse as part of the attribute, not as a sibling
        // of the item that carries the attribute.
        TokenIndex Close =
            findMatching(TokenKind::LParen, TokenKind::RParen, Open);
        Cursor.setIndex(TokenIndex(Open.getRawEncoding() + 1));
        parseTypeNode(Close);
      }
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        if (Scan.at(TokenKind::LParen))
          ++Depth;
        else if (Scan.at(TokenKind::RParen)) {
          if (--Depth == 0) {
            AttrEnd = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      Scan.advance();
    } else if (!Scan.isAtEnd() &&
               Scan.getIndex().getRawEncoding() <= End.getRawEncoding() &&
               (Scan.at(TokenKind::Equal) || Scan.at(TokenKind::Integer) ||
                Scan.at(TokenKind::Float) || Scan.at(TokenKind::String))) {
      if (Scan.at(TokenKind::Equal))
        Scan.advance();
      if (!Scan.isAtEnd() &&
          Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        AttrEnd = Scan.getIndex();
        Scan.advance();
      }
    }
    AddAttribute(AttrStart, AttrEnd, ChildFirst);
  }
  if (FirstAttribute.isValid())
    Tree.addNode(NodeKind::AttributeList, FirstAttribute, LastAttribute,
                 FirstChild);
}

void ParserImpl::parseInstructionOperands(TokenIndex Start, TokenIndex End) {
  TokenCursor Scan(Tokens, Start);
  bool SawOpcode = false;
  TokenIndex FirstOperand;
  TokenIndex LastOperand;
  uint32_t FirstChild = 0;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> Attachments;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> Bundles;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> BlockLists;
  llvm::StringRef OpcodeName;
  auto AddOperand = [&](TokenIndex Begin, TokenIndex Finish, bool Literal) {
    if (!FirstOperand.isValid()) {
      FirstOperand = Begin;
      FirstChild = static_cast<uint32_t>(Tree.size());
    }
    LastOperand = Finish;
    uint32_t OperandFirst = static_cast<uint32_t>(Tree.size());
    if (Literal)
      Tree.addNode(NodeKind::Constant, Begin, Finish,
                   static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::Operand, Begin, Finish, OperandFirst);
  };
  auto AfterType = [&]() {
    for (const auto &Range : LastTypeRanges)
      if (Range.second.getRawEncoding() + 1 == Scan.getIndex().getRawEncoding())
        return true;
    return false;
  };
  auto InTypeRange = [&](TokenIndex Index) {
    for (const auto &Range : LastTypeRanges)
      if (Index.getRawEncoding() >= Range.first.getRawEncoding() &&
          Index.getRawEncoding() <= Range.second.getRawEncoding())
        return true;
    return false;
  };
  while (!Scan.isAtEnd() &&
         Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
    TokenKind Kind = Scan.peek().Kind;
    bool FollowsType = AfterType();
    if (Kind == TokenKind::LocalName &&
        Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::Equal) {
      Scan.advance(2);
      continue;
    }
    if (!SawOpcode && Kind == TokenKind::Identifier) {
      SawOpcode = true;
      OpcodeName = Tokens.getSpelling(Scan.getIndex());
      Scan.advance();
      continue;
    }
    if (Kind == TokenKind::Identifier &&
        Tokens.getSpelling(Scan.getIndex()) == "label") {
      Scan.advance();
      if (!Scan.isAtEnd() &&
          Scan.getIndex().getRawEncoding() <= End.getRawEncoding() &&
          Scan.peek().Kind == TokenKind::LocalName) {
        AddOperand(TokenIndex(Scan.getIndex().getRawEncoding() - 1),
                   Scan.getIndex(), false);
        Scan.advance();
        continue;
      }
      continue;
    }
    if (Kind == TokenKind::Comma &&
        Scan.getIndex().getRawEncoding() + 2 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::MetadataName &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 2))
                .Kind == TokenKind::MetadataName) {
      Attachments.push_back(
          {Scan.getIndex(), TokenIndex(Scan.getIndex().getRawEncoding() + 2)});
      Scan.advance(3);
      continue;
    }
    if (Kind == TokenKind::LBracket &&
        (OpcodeName == "switch" || OpcodeName == "indirectbr")) {
      TokenIndex Open = Scan.getIndex();
      unsigned Depth = 0;
      TokenIndex Close = Open;
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        if (Scan.at(TokenKind::LBracket))
          ++Depth;
        else if (Scan.at(TokenKind::RBracket)) {
          if (--Depth == 0) {
            Close = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      BlockLists.push_back({Open, Close});
      Scan.advance();
      continue;
    }
    if (Kind == TokenKind::LBracket &&
        Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::String) {
      TokenIndex Open = Scan.getIndex();
      unsigned Depth = 0;
      TokenIndex Close = Open;
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        if (Scan.at(TokenKind::LBracket))
          ++Depth;
        else if (Scan.at(TokenKind::RBracket)) {
          if (--Depth == 0) {
            Close = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      Bundles.push_back({Open, Close});
      Scan.advance();
      continue;
    }
    if (FollowsType && OpcodeName != "phi" &&
        (Kind == TokenKind::LBrace || Kind == TokenKind::LBracket ||
         Kind == TokenKind::Less)) {
      TokenIndex Open = Scan.getIndex();
      TokenKind Closer = Kind == TokenKind::LBrace     ? TokenKind::RBrace
                         : Kind == TokenKind::LBracket ? TokenKind::RBracket
                                                       : TokenKind::Greater;
      unsigned Depth = 0;
      TokenIndex Close = Open;
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        TokenKind Current = Scan.peek().Kind;
        if (Current == Kind)
          ++Depth;
        else if (Current == Closer) {
          if (--Depth == 0) {
            Close = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      AddOperand(Open, Close, true);
      Scan.advance();
      continue;
    }
    if (FollowsType && Kind == TokenKind::Identifier) {
      llvm::StringRef Name = Scan.spelling();
      bool ConstantExpression =
          llvm::StringSwitch<bool>(Name)
              .Cases({"getelementptr", "bitcast", "ptrtoint", "inttoptr", "add",
                      "sub", "mul", "icmp", "fcmp", "select", "extractvalue",
                      "insertvalue", "shufflevector", "blockaddress"},
                     true)
              .Default(false);
      bool SimpleConstant = llvm::StringSwitch<bool>(Name)
                                .Cases({"zeroinitializer", "undef", "poison",
                                        "null", "true", "false"},
                                       true)
                                .Default(false);
      if (SimpleConstant) {
        AddOperand(Scan.getIndex(), Scan.getIndex(), true);
        Scan.advance();
        continue;
      }
      if (ConstantExpression &&
          Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
          Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                  .Kind == TokenKind::LParen) {
        TokenIndex Open = Scan.getIndex();
        unsigned Depth = 0;
        TokenIndex Close = Open;
        while (!Scan.isAtEnd() &&
               Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
          if (Scan.at(TokenKind::LParen))
            ++Depth;
          else if (Scan.at(TokenKind::RParen)) {
            if (--Depth == 0) {
              Close = Scan.getIndex();
              break;
            }
          }
          Scan.advance();
        }
        AddOperand(Open, Close, true);
        Scan.advance();
        continue;
      }
    }
    if (Kind == TokenKind::LocalName || Kind == TokenKind::GlobalName ||
        Kind == TokenKind::Integer || Kind == TokenKind::Float ||
        Kind == TokenKind::String || Kind == TokenKind::CString) {
      if (InTypeRange(Scan.getIndex())) {
        Scan.advance();
        continue;
      }
      bool Literal = Kind == TokenKind::Integer || Kind == TokenKind::Float ||
                     Kind == TokenKind::String || Kind == TokenKind::CString;
      AddOperand(Scan.getIndex(), Scan.getIndex(), Literal);
      Scan.advance();
      continue;
    }
    Scan.advance();
  }
  if (FirstOperand.isValid())
    Tree.addNode(NodeKind::OperandList, FirstOperand, LastOperand, FirstChild);
  for (const auto &Attachment : Attachments) {
    uint32_t AttachmentFirst = static_cast<uint32_t>(Tree.size());
    TokenIndex FirstMetadata(Attachment.first.getRawEncoding() + 1);
    TokenIndex SecondMetadata(Attachment.first.getRawEncoding() + 2);
    Tree.addNode(NodeKind::Metadata, FirstMetadata, FirstMetadata,
                 static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::Metadata, SecondMetadata, SecondMetadata,
                 static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::MetadataAttachment, Attachment.first,
                 Attachment.second, AttachmentFirst);
  }
  for (const auto &Bundle : Bundles)
    Tree.addNode(NodeKind::OperandBundle, Bundle.first, Bundle.second,
                 static_cast<uint32_t>(Tree.size()));
  for (const auto &BlockList : BlockLists)
    Tree.addNode(NodeKind::BlockList, BlockList.first, BlockList.second,
                 static_cast<uint32_t>(Tree.size()));
}

NodeId ParserImpl::parseTypeNode(TokenIndex Limit, bool Diagnose) {
  struct ParseTask {
    enum class Action {
      Parse,
      Postfix,
      ArrayEnd,
      ListNext,
      ListEnd,
      VectorEnd,
      FunctionNext,
      FunctionEnd,
    } Action = Action::Parse;
    TokenIndex Start;
    uint32_t FirstChild = 0;
    NodeId Result;
    NodeId Count;
    TokenKind Close = TokenKind::RBrace;
    bool Packed = false;
    /// The task consumes a template argument list that looked like a vector.
    bool TemplateArgs = false;
    size_t ValueBase = 0;
  };
  llvm::SmallVector<ParseTask, 8> Tasks;
  llvm::SmallVector<NodeId, 8> Values;
  auto MarkType = [&](NodeId Id, TypeNodeKind Kind) {
    Tree.getNode(Id).Flags = static_cast<uint16_t>(Kind);
    return Id;
  };
  auto AtLimit = [&] {
    return Cursor.isAtEnd() ||
           Cursor.getIndex().getRawEncoding() >= Limit.getRawEncoding();
  };
  auto PushPostfix = [&](NodeId Type, TokenIndex Start) {
    ParseTask Task;
    Task.Action = ParseTask::Action::Postfix;
    Task.Result = Type;
    Task.Start = Start;
    Tasks.push_back(Task);
  };
  auto PushParse = [&] {
    ParseTask Task;
    Task.Action = ParseTask::Action::Parse;
    Tasks.push_back(Task);
  };
  PushParse();

  while (!Tasks.empty()) {
    ParseTask Task = Tasks.pop_back_val();
    switch (Task.Action) {
    case ParseTask::Action::Parse: {
      if (AtLimit()) {
        TokenIndex Here = Cursor.getIndex();
        NodeId Type = MarkType(Tree.addNode(NodeKind::Type, Here, Here,
                                            static_cast<uint32_t>(Tree.size())),
                               TypeNodeKind::Unknown);
        PushPostfix(Type, Here);
        break;
      }
      TokenIndex Start = Cursor.getIndex();
      if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName)) {
        Cursor.advance();
        NodeId Type =
            MarkType(Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     TypeNodeKind::Named);
        PushPostfix(Type, Start);
        break;
      }
      if (Cursor.at(TokenKind::GlobalName)) {
        Cursor.advance();
        if (Cursor.at(TokenKind::LParen)) {
          unsigned Depth = 0;
          while (!Cursor.isAtEnd()) {
            if (Cursor.at(TokenKind::LParen)) {
              ++Depth;
            } else if (Cursor.at(TokenKind::RParen)) {
              if (--Depth == 0) {
                Cursor.advance();
                break;
              }
            }
            Cursor.advance();
          }
        }
        NodeId Type =
            MarkType(Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     TypeNodeKind::Unknown);
        PushPostfix(Type, Start);
        break;
      }
      if (Cursor.at(TokenKind::Identifier)) {
        llvm::StringRef Word = Cursor.spelling();
        Cursor.advance();
        if (Word == "ptr" && Cursor.atKeyword("addrspace")) {
          Cursor.advance();
          if (Cursor.consume(TokenKind::LParen)) {
            while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen))
              Cursor.advance();
            Cursor.consume(TokenKind::RParen);
          }
        } else if (Word == "target" && Cursor.at(TokenKind::LParen)) {
          Cursor.advance();
          while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen))
            Cursor.advance();
          Cursor.consume(TokenKind::RParen);
        }
        TypeNodeKind Kind = TypeNodeKind::Named;
        if (Word == "void")
          Kind = TypeNodeKind::Void;
        else if (Word == "ptr")
          Kind = TypeNodeKind::Pointer;
        else if (Word == "target" || Word == "str" || Word == "list")
          Kind = TypeNodeKind::TargetExt;
        else if (Word.starts_with("i") && Word.size() > 1 &&
                 llvm::all_of(Word.drop_front(),
                              [](char C) { return C >= '0' && C <= '9'; }))
          Kind = TypeNodeKind::Integer;
        else if (Word == "half" || Word == "bfloat" || Word == "float" ||
                 Word == "double" || Word == "x86_fp80" || Word == "fp128" ||
                 Word == "ppc_fp128")
          Kind = TypeNodeKind::Float;
        if (Word == "list" && Cursor.at(TokenKind::Less)) {
          unsigned Depth = 0;
          TokenIndex Close = Cursor.getIndex();
          while (!Cursor.isAtEnd()) {
            TokenKind TokenKind = Cursor.peek().Kind;
            if (TokenKind == TokenKind::Less)
              ++Depth;
            else if (TokenKind == TokenKind::Greater) {
              if (--Depth == 0) {
                Close = Cursor.getIndex();
                Cursor.advance();
                break;
              }
            }
            Cursor.advance();
          }
          NodeId Type =
              MarkType(Tree.addNode(NodeKind::Type, Start, Close,
                                    static_cast<uint32_t>(Tree.size())),
                       TypeNodeKind::TargetExt);
          PushPostfix(Type, Start);
          break;
        }
        NodeId Type =
            MarkType(Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     Kind);
        PushPostfix(Type, Start);
        break;
      }
      if (Cursor.at(TokenKind::LBracket)) {
        Cursor.advance();
        TokenIndex CountStart = Cursor.getIndex();
        NodeId Count;
        if (Cursor.at(TokenKind::Integer) || Cursor.at(TokenKind::MetaName)) {
          Cursor.advance();
          Count = Tree.addNode(NodeKind::Constant, CountStart,
                               Cursor.previousIndex(),
                               static_cast<uint32_t>(Tree.size()));
        } else if (Diagnose) {
          Diagnostics.report(DiagnosticID::err_invalid_type_count,
                             Tokens.getLocation(CountStart),
                             {Cursor.spelling().str()});
        }
        if (!Cursor.consumeKeyword("x") && Diagnose)
          Diagnostics.report(DiagnosticID::err_expected_token,
                             Tokens.getLocation(Cursor.getIndex()),
                             {"x", Cursor.spelling().str()});
        ParseTask End;
        End.Action = ParseTask::Action::ArrayEnd;
        End.Start = Start;
        End.FirstChild = Count.isValid() ? Count.getRawEncoding() : Tree.size();
        End.Count = Count;
        Tasks.push_back(End);
        PushParse();
        break;
      }
      if (Cursor.at(TokenKind::LBrace)) {
        Cursor.advance();
        ParseTask End;
        End.Action = ParseTask::Action::ListEnd;
        End.Start = Start;
        End.FirstChild = static_cast<uint32_t>(Tree.size());
        End.Close = TokenKind::RBrace;
        if (Cursor.at(TokenKind::RBrace)) {
          Tasks.push_back(End);
        } else {
          ParseTask Next;
          Next.Action = ParseTask::Action::ListNext;
          Next.Start = Start;
          Next.FirstChild = End.FirstChild;
          Next.Close = TokenKind::RBrace;
          Tasks.push_back(Next);
          PushParse();
        }
        break;
      }
      if (Cursor.at(TokenKind::Less)) {
        Cursor.advance();
        if (Cursor.at(TokenKind::LBrace)) {
          Cursor.advance();
          ParseTask End;
          End.Action = ParseTask::Action::ListEnd;
          End.Start = Start;
          End.FirstChild = static_cast<uint32_t>(Tree.size());
          End.Close = TokenKind::RBrace;
          End.Packed = true;
          if (Cursor.at(TokenKind::RBrace)) {
            Tasks.push_back(End);
          } else {
            ParseTask Next;
            Next.Action = ParseTask::Action::ListNext;
            Next.Start = Start;
            Next.FirstChild = End.FirstChild;
            Next.Close = TokenKind::RBrace;
            Next.Packed = true;
            Tasks.push_back(Next);
            PushParse();
          }
          break;
        }
        // A '<' directly after a global symbol opens a template argument
        // list, not a vector type. Template parsing owns those tokens, so
        // keep consuming them without vector validation.
        bool TemplateArguments =
            Start.getRawEncoding() > 0 &&
            Tokens.getToken(TokenIndex(Start.getRawEncoding() - 1))
                .is(TokenKind::GlobalName);
        bool Vscale = Cursor.consumeKeyword("vscale");
        if (Vscale && !Cursor.consumeKeyword("x") && !TemplateArguments &&
            Diagnose)
          Diagnostics.report(DiagnosticID::err_expected_token,
                             Tokens.getLocation(Cursor.getIndex()),
                             {"x", Cursor.spelling().str()});
        if (TemplateArguments) {
          while (!Cursor.isAtEnd() && !Cursor.atKeyword("x") &&
                 !Cursor.at(TokenKind::Greater))
            Cursor.advance();
          Cursor.consumeKeyword("x");
        } else {
          if (!Cursor.at(TokenKind::Integer) &&
              !Cursor.at(TokenKind::MetaName)) {
            if (Diagnose)
              Diagnostics.report(DiagnosticID::err_invalid_type_count,
                                 Tokens.getLocation(Cursor.getIndex()),
                                 {Cursor.spelling().str()});
          } else {
            Cursor.advance();
          }
          if (!Cursor.consumeKeyword("x") && Diagnose)
            Diagnostics.report(DiagnosticID::err_expected_token,
                               Tokens.getLocation(Cursor.getIndex()),
                               {"x", Cursor.spelling().str()});
        }
        ParseTask End;
        End.Action = ParseTask::Action::VectorEnd;
        End.Start = Start;
        End.FirstChild = static_cast<uint32_t>(Tree.size());
        End.Packed = Vscale;
        End.TemplateArgs = TemplateArguments;
        Tasks.push_back(End);
        PushParse();
        break;
      }
      Cursor.advance();
      NodeId Type = Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                 static_cast<uint32_t>(Tree.size()));
      PushPostfix(Type, Start);
      break;
    }
    case ParseTask::Action::Postfix: {
      if (!AtLimit() && Cursor.at(TokenKind::LParen) &&
          (Cursor.peek(1).Kind == TokenKind::RParen ||
           Cursor.peek(1).Kind == TokenKind::Ellipsis ||
           isTypeStartToken(Cursor.peekIndex(1)))) {
        Cursor.advance();
        ParseTask End;
        End.Action = ParseTask::Action::FunctionEnd;
        End.Start = Task.Start;
        End.Result = Task.Result;
        End.FirstChild = static_cast<uint32_t>(Tree.size());
        End.ValueBase = Values.size();
        Tasks.push_back(End);
        ParseTask Next;
        Next.Action = ParseTask::Action::FunctionNext;
        Next.Start = Task.Start;
        Next.Result = Task.Result;
        Next.FirstChild = End.FirstChild;
        Next.ValueBase = End.ValueBase;
        Tasks.push_back(Next);
        break;
      }
      Values.push_back(Task.Result);
      break;
    }
    case ParseTask::Action::ArrayEnd: {
      if (!Cursor.consume(TokenKind::RBracket) && Diagnose)
        Diagnostics.report(DiagnosticID::err_expected_token,
                           Tokens.getLocation(Cursor.getIndex()),
                           {"]", Cursor.spelling().str()});
      TokenIndex End = Cursor.previousIndex();
      NodeId Type = MarkType(
          Tree.addNode(NodeKind::Type, Task.Start, End, Task.FirstChild),
          TypeNodeKind::Array);
      PushPostfix(Type, Task.Start);
      break;
    }
    case ParseTask::Action::ListNext: {
      // A struct field may carry a source-level name after its type. The name
      // is compile-time only and is not a type child; consuming it here keeps
      // the enclosing Type range covering the whole definition.
      Cursor.consume(TokenKind::Identifier);
      if (Cursor.consume(TokenKind::Comma)) {
        Tasks.push_back(Task);
        PushParse();
      } else {
        ParseTask End;
        End.Action = ParseTask::Action::ListEnd;
        End.Start = Task.Start;
        End.FirstChild = Task.FirstChild;
        End.Close = Task.Close;
        End.Packed = Task.Packed;
        Tasks.push_back(End);
      }
      break;
    }
    case ParseTask::Action::ListEnd: {
      Cursor.consume(Task.Close);
      if (Task.Packed)
        Cursor.consume(TokenKind::Greater);
      (void)Tree.addNode(NodeKind::TypeList, Task.Start, Cursor.previousIndex(),
                         Task.FirstChild);
      NodeId Type =
          MarkType(Tree.addNode(NodeKind::Type, Task.Start,
                                Cursor.previousIndex(), Task.FirstChild),
                   TypeNodeKind::Struct);
      PushPostfix(Type, Task.Start);
      break;
    }
    case ParseTask::Action::VectorEnd: {
      if (!Cursor.consume(TokenKind::Greater) && !Task.TemplateArgs && Diagnose)
        Diagnostics.report(DiagnosticID::err_expected_token,
                           Tokens.getLocation(Cursor.getIndex()),
                           {">", Cursor.spelling().str()});
      NodeId Type =
          MarkType(Tree.addNode(NodeKind::Type, Task.Start,
                                Cursor.previousIndex(), Task.FirstChild),
                   static_cast<TypeNodeKind>(
                       static_cast<uint16_t>(TypeNodeKind::Vector) |
                       (Task.Packed ? 0x100 : 0)));
      PushPostfix(Type, Task.Start);
      break;
    }
    case ParseTask::Action::FunctionNext: {
      auto PushEnd = [&] {
        ParseTask End;
        End.Action = ParseTask::Action::FunctionEnd;
        End.Start = Task.Start;
        End.Result = Task.Result;
        End.FirstChild = Task.FirstChild;
        End.ValueBase = Task.ValueBase;
        Tasks.push_back(End);
      };
      if (Cursor.consume(TokenKind::Ellipsis)) {
        PushEnd();
        break;
      }
      if (Cursor.at(TokenKind::RParen)) {
        PushEnd();
        break;
      }
      if (Cursor.consume(TokenKind::Comma)) {
        if (Cursor.consume(TokenKind::Ellipsis)) {
          PushEnd();
          break;
        }
        Tasks.push_back(Task);
        PushParse();
        break;
      }
      // A token beyond the end of the type range cannot start another
      // parameter; consuming it here would loop on the same token forever.
      if (!AtLimit() && isTypeStartToken(Cursor.getIndex())) {
        Tasks.push_back(Task);
        PushParse();
        break;
      }
      PushEnd();
      break;
    }
    case ParseTask::Action::FunctionEnd: {
      Cursor.consume(TokenKind::RParen);
      while (Values.size() > Task.ValueBase)
        (void)Values.pop_back_val();
      NodeId List = Tree.addNode(NodeKind::TypeList, Task.Start,
                                 Cursor.previousIndex(), Task.FirstChild);
      NodeId Function = MarkType(Tree.addNode(NodeKind::Type, Task.Start,
                                              Cursor.previousIndex(),
                                              Task.Result.getRawEncoding()),
                                 TypeNodeKind::Function);
      (void)List;
      Values.push_back(Function);
      break;
    }
    }
  }
  return Values.empty() ? NodeId() : Values.back();
}

void ParserImpl::parseComdat() {
  TokenIndex Start = Cursor.getIndex();
  TokenIndex End = findEndOfLine(Start);
  Cursor.advancePast(End);
  addItem(NodeKind::Comdat, Start, End);
}

void ParserImpl::parseAttributeGroup() {
  TokenIndex Start = Cursor.getIndex();
  Cursor.advance();
  if (Cursor.at(TokenKind::AttrGroup))
    Cursor.advance();
  if (Cursor.consume(TokenKind::Equal) && Cursor.at(TokenKind::LBrace)) {
    TokenIndex End =
        findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
    Cursor.advancePast(End);
    addItem(NodeKind::AttributeGroup, Start, End);
    return;
  }
  diagnoseExpected("{");
  skipToNextItem();
}

void ParserImpl::parseMetadataItem() {
  TokenIndex Start = Cursor.getIndex();
  TokenIndex End = findEndOfLine(Start);
  llvm::StringRef Name = Tokens.getSpelling(Start);
  bool Numeric = Name.size() > 1 && llvm::all_of(Name.drop_front(), [](char C) {
                   return C >= '0' && C <= '9';
                 });
  Cursor.advancePast(End);
  addItem(Numeric ? NodeKind::MetadataDefinition : NodeKind::NamedMetadata,
          Start, End);
}

void ParserImpl::parseGlobalItem() {
  TokenIndex Start = Cursor.getIndex();
  TokenIndex End = findEndOfLine(Start);
  NodeKind Kind = NodeKind::Global;
  TokenIndex TypeStart;
  for (uint32_t I = Start.getRawEncoding(); I < End.getRawEncoding(); ++I) {
    llvm::StringRef Spelling = Tokens.getSpelling(TokenIndex(I));
    if (Spelling == "alias") {
      Kind = NodeKind::Alias;
      TypeStart = TokenIndex(I + 1);
      break;
    }
    if (Spelling == "ifunc") {
      Kind = NodeKind::IFunc;
      TypeStart = TokenIndex(I + 1);
      break;
    }
    if (Spelling == "global" || Spelling == "constant") {
      TypeStart = TokenIndex(I + 1);
      break;
    }
  }
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  if (TypeStart.isValid() &&
      TypeStart.getRawEncoding() <= End.getRawEncoding()) {
    Cursor.advanceTo(TypeStart);
    parseTypeNode(TokenIndex(End.getRawEncoding() + 1));
  }
  Cursor.advancePast(End);
  addItemWithChildren(Kind, Start, End, FirstChild);
}

void ParserImpl::parseSimpleItem(NodeKind Kind) {
  TokenIndex Start = Cursor.getIndex();
  TokenIndex End = Kind == NodeKind::MetaStaticAssert
                       ? findEndOfLine(Start, false)
                       : findEndOfLine(Start);
  // A static assertion may put its message on the line after the separating
  // comma.
  if (Kind == NodeKind::MetaStaticAssert) {
    while (Tokens.getToken(End).is(TokenKind::Comma)) {
      TokenIndex Next = TokenIndex(End.getRawEncoding() + 1);
      if (Next.getRawEncoding() >= Tokens.size() ||
          Tokens.getToken(Next).is(TokenKind::Eof))
        break;
      End = findEndOfLine(Next, false);
    }
  }
  Cursor.advancePast(End);
  addItem(Kind, Start, End);
}

void ParserImpl::parseDeclaration(bool IsDefinition) {
  TokenIndex Start = Cursor.getIndex();
  if (Cursor.atKeyword("pub"))
    Cursor.advance();
  TokenIndex DeclStart = Cursor.getIndex();
  Cursor.advance(); // define or declare

  // The declaration ends at the first line break outside brackets. A function
  // definition's body keeps the bracket depth nonzero until it closes, so that
  // scan would walk the whole body. It only decides whether the name belongs to
  // the declaration; a name reached before the end needs no clamp, so skip the
  // scan unless the header has no name.
  TokenIndex NameIndex = findFirstOf(TokenKind::GlobalName, DeclStart);
  TokenIndex End;
  bool EndKnown = false;
  if (!IsDefinition || !nameIsInDeclaration(DeclStart, NameIndex)) {
    End = findEndOfLine(Start);
    EndKnown = true;
    if (NameIndex.getRawEncoding() > End.getRawEncoding())
      NameIndex = DeclStart;
  }
  TokenIndex BodyOpen;
  TokenIndex HeaderEnd;
  if (IsDefinition) {
    TokenIndex Search = NameIndex;
    TokenIndex Params = findFirstOf(TokenKind::LParen, Search);
    if (Tokens.getToken(Params).Kind == TokenKind::LParen) {
      TokenIndex ParamsEnd =
          findMatching(TokenKind::LParen, TokenKind::RParen, Params);
      Search = TokenIndex(ParamsEnd.getRawEncoding() + 1);
    }
    BodyOpen = findFirstOf(TokenKind::LBrace, Search);
    HeaderEnd = Tokens.getToken(BodyOpen).Kind == TokenKind::LBrace
                    ? TokenIndex(BodyOpen.getRawEncoding() - 1)
                    : (EndKnown ? End : findEndOfLine(Start));
  } else {
    HeaderEnd = End;
  }
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  if (NameIndex.isValid() && NameIndex != DeclStart)
    parseFunctionHeaderNodes(DeclStart, NameIndex, HeaderEnd);

  if (!IsDefinition) {
    Cursor.advancePast(End);
    addItemWithChildren(NodeKind::FunctionDecl, Start, End, FirstChild);
    return;
  }
  if (!Cursor.getTokens().getToken(BodyOpen).is(TokenKind::LBrace)) {
    TokenIndex End = findEndOfLine(Start);
    Cursor.advancePast(End);
    addItem(NodeKind::FunctionDefinition, Start, End);
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(Start), {"{", "end of line"});
    return;
  }

  TokenIndex BodyEnd =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, BodyOpen);
  TokenIndex BlockStart = TokenIndex(BodyOpen.getRawEncoding() + 1);
  TokenIndex BlockLabel;
  uint32_t BlockFirstChild = FirstChild;
  bool InBlock = false;

  TokenCursor Body(Tokens, BlockStart);
  TokenIndex PendingAttributes;
  while (!Body.isAtEnd() && Body.getIndex() < BodyEnd) {
    if (const MacroInsertion *Insertion = insertionAt(Body.getIndex());
        Insertion && Insertion->FunctionBody &&
        spliceFunctionBody(*Insertion, InBlock, BlockLabel, BlockStart,
                           BlockFirstChild)) {
      Body.advancePast(TokenIndex(Insertion->TokenEnd));
      continue;
    }

    bool IsLabel = Body.getIndex().getRawEncoding() + 1 < Tokens.size() &&
                   (Body.peek().Kind == TokenKind::Identifier ||
                    Body.peek().Kind == TokenKind::String ||
                    Body.peek().Kind == TokenKind::Integer ||
                    Body.peek().Kind == TokenKind::LocalName) &&
                   Body.peek(1).Kind == TokenKind::Colon;
    if (IsLabel) {
      if (InBlock) {
        TokenIndex Previous = Body.previousIndex();
        if (Previous < BlockStart)
          Previous = BlockStart;
        Tree.addNode(NodeKind::BasicBlock, BlockLabel, Previous,
                     BlockFirstChild);
      }
      BlockLabel = Body.getIndex();
      BlockStart = Body.getIndex();
      BlockFirstChild = static_cast<uint32_t>(Tree.size());
      InBlock = true;
      PendingAttributes = TokenIndex();
      Body.advance(2);
      continue;
    }

    if (Body.at(TokenKind::RBrace))
      break;

    TokenIndex InstructionStart = Body.getIndex();
    uint32_t PreviousLine = lineOf(InstructionStart);
    TokenIndex InstructionEnd = InstructionStart;
    unsigned Depth = 0;
    while (!Body.isAtEnd() && Body.getIndex() < BodyEnd) {
      TokenKind Kind = Body.peek().Kind;
      if (Kind == TokenKind::RBrace &&
          (Depth == 0 || Body.getIndex() == BodyEnd))
        break;
      uint32_t Line = lineOf(Body.getIndex());
      // An instruction may span several lines, for example a `switch` whose
      // case list is closed on a later line or an `invoke` whose destination
      // is written on the next line.  A new instruction starts only when the
      // first token on a line can begin one.
      if (Depth == 0 && Body.getIndex() != InstructionStart &&
          Line > PreviousLine &&
          !continuesInstruction(InstructionStart, Body.getIndex()))
        break;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || Kind == TokenKind::Less) {
        ++Depth;
      } else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
                 Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
        if (Depth != 0)
          --Depth;
      }
      PreviousLine = Line;
      InstructionEnd = Body.getIndex();
      Body.advance();
    }
    if (Depth != 0) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(InstructionStart),
                         {")", Tokens.getSpelling(InstructionEnd).str()});
    }
    if (InstructionEnd < InstructionStart)
      InstructionEnd = InstructionStart;
    if (Tokens.getToken(InstructionStart).Kind == TokenKind::Hash) {
      bool OnlyAttributes = true;
      TokenIndex Scan = InstructionStart;
      while (Scan.getRawEncoding() <= InstructionEnd.getRawEncoding()) {
        if (!Tokens.getToken(Scan).is(TokenKind::Hash) ||
            Scan.getRawEncoding() + 1 > InstructionEnd.getRawEncoding() ||
            !Tokens.getToken(TokenIndex(Scan.getRawEncoding() + 1))
                 .is(TokenKind::LBracket)) {
          OnlyAttributes = false;
          break;
        }
        TokenIndex Close =
            findMatching(TokenKind::LBracket, TokenKind::RBracket,
                         TokenIndex(Scan.getRawEncoding() + 1));
        if (Close.getRawEncoding() > InstructionEnd.getRawEncoding()) {
          OnlyAttributes = false;
          break;
        }
        Scan = TokenIndex(Close.getRawEncoding() + 1);
      }
      if (OnlyAttributes) {
        if (!PendingAttributes.isValid())
          PendingAttributes = InstructionStart;
        continue;
      }
    }
    if (PendingAttributes.isValid()) {
      InstructionStart = PendingAttributes;
      PendingAttributes = TokenIndex();
    }
    if (!InBlock) {
      // LLVM's entry block does not need a label.  Start a block at the first
      // instruction; Sema recognizes that its token is not followed by a
      // colon and gives it a fresh block name.
      BlockLabel = InstructionStart;
      BlockStart = InstructionStart;
      BlockFirstChild = static_cast<uint32_t>(Tree.size());
      InBlock = true;
    }
    NodeKind Kind = isTerminator(InstructionStart, InstructionEnd)
                        ? NodeKind::Terminator
                        : NodeKind::Instruction;
    uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
    parseInstructionTypes(InstructionStart, InstructionEnd);
    parseInstructionOperands(InstructionStart, InstructionEnd);
    parseAttributeRange(InstructionStart, InstructionEnd, true);
    Tree.addNode(Kind, InstructionStart, InstructionEnd, FirstChild);
  }

  if (InBlock) {
    TokenIndex Previous = BodyEnd.getRawEncoding() == 0
                              ? BodyEnd
                              : TokenIndex(BodyEnd.getRawEncoding() - 1);
    if (Previous < BlockLabel)
      Previous = BlockLabel;
    Tree.addNode(NodeKind::BasicBlock, BlockLabel, Previous, BlockFirstChild);
  }

  Cursor.advancePast(BodyEnd);
  addItemWithChildren(NodeKind::FunctionDefinition, Start, BodyEnd, FirstChild);
}

bool ParserImpl::isTerminator(TokenIndex Start, TokenIndex End) const {
  TokenIndex First = Start;
  while (First.getRawEncoding() + 1 <= End.getRawEncoding() &&
         Tokens.getToken(First).is(TokenKind::Hash) &&
         Tokens.getToken(TokenIndex(First.getRawEncoding() + 1))
             .is(TokenKind::LBracket)) {
    TokenIndex Close = findMatching(TokenKind::LBracket, TokenKind::RBracket,
                                    TokenIndex(First.getRawEncoding() + 1));
    if (Close.getRawEncoding() > End.getRawEncoding())
      return false;
    First = TokenIndex(Close.getRawEncoding() + 1);
  }
  if (Tokens.getToken(First).Kind == TokenKind::LocalName &&
      First.getRawEncoding() + 1 <= End.getRawEncoding() &&
      Tokens.getToken(TokenIndex(First.getRawEncoding() + 1)).Kind ==
          TokenKind::Equal)
    First = TokenIndex(First.getRawEncoding() + 2);
  if (First.getRawEncoding() > End.getRawEncoding())
    return false;
  return llvm::StringSwitch<bool>(Tokens.getSpelling(First))
      .Cases({"ret", "br", "switch"}, true)
      .Cases({"indirectbr", "invoke", "callbr"}, true)
      .Cases({"resume", "unreachable", "cleanupret"}, true)
      .Cases({"catchret", "catchswitch"}, true)
      .Default(false);
}

const MacroInsertion *
ParserImpl::insertionAt(TokenIndex Index, const MacroInsertion *Exclude) const {
  auto It = Insertions.find(Index.getRawEncoding());
  if (It == Insertions.end())
    return nullptr;
  const MacroInsertion *Best = nullptr;
  for (const MacroInsertion *Candidate : It->second) {
    if (Candidate == Exclude)
      continue;
    if (Exclude && (Candidate->TokenStart < Exclude->TokenStart ||
                    Candidate->TokenEnd > Exclude->TokenEnd))
      continue;
    if (!Best || Candidate->TokenEnd > Best->TokenEnd)
      Best = Candidate;
  }
  return Best;
}

llvm::SmallVector<const MacroInsertion *, 2>
ParserImpl::nestedInsertions(const MacroInsertion &Outer, uint32_t Begin,
                             uint32_t End) const {
  llvm::SmallVector<const MacroInsertion *, 2> Candidates;
  // The index is sorted by start token, so only insertions that can begin in
  // [Begin, End) need to be examined.
  const auto *First =
      llvm::lower_bound(SortedInsertions, Begin,
                        [](const MacroInsertion *Candidate, uint32_t Start) {
                          return Candidate->TokenStart < Start;
                        });
  for (const auto *It = First;
       It != SortedInsertions.end() && (*It)->TokenStart < End; ++It) {
    const MacroInsertion *Candidate = *It;
    if (Candidate == &Outer || !Candidate->FunctionBody || !Candidate->Parsed)
      continue;
    if (Candidate->TokenStart < Outer.TokenStart ||
        Candidate->TokenEnd > Outer.TokenEnd || Candidate->TokenEnd >= End)
      continue;
    Candidates.push_back(Candidate);
  }
  llvm::SmallVector<const MacroInsertion *, 2> Result;
  for (const MacroInsertion *Candidate : Candidates) {
    bool Contained = false;
    for (const MacroInsertion *Selected : Result)
      if (Candidate->TokenStart >= Selected->TokenStart &&
          Candidate->TokenEnd <= Selected->TokenEnd) {
        Contained = true;
        break;
      }
    if (!Contained)
      Result.push_back(Candidate);
  }
  return Result;
}

TokenIndex ParserImpl::mapInsertionToken(const MacroInsertion &Insertion,
                                         TokenIndex Token) const {
  uint32_t Index = Token.getRawEncoding();
  if (Index >= Insertion.ParsedToFinal.size())
    return Token;
  uint32_t Mapped = Insertion.ParsedToFinal[Index];
  if (Mapped == TokenIndex::InvalidIndex)
    return Token;
  return TokenIndex(Mapped);
}

bool ParserImpl::spliceFunctionBody(const MacroInsertion &Insertion,
                                    bool &InBlock, TokenIndex &BlockLabel,
                                    TokenIndex &BlockStart,
                                    uint32_t &BlockFirstChild) {
  if (!Insertion.Parsed || !InBlock)
    return false;
  NodeId Function;
  for (NodeId Item : Insertion.Parsed->Items) {
    if (Insertion.Parsed->Tree.getNodeKind(Item) ==
        NodeKind::FunctionDefinition) {
      Function = Item;
      break;
    }
  }
  if (!Function.isValid())
    return false;
  ChildRange Blocks = Insertion.Parsed->Tree.children(Function);
  llvm::SmallVector<NodeId, 0> BodyBlocks;
  for (NodeId Block : Blocks.Children) {
    NodeKind Kind = Insertion.Parsed->Tree.getNodeKind(Block);
    if (Kind == NodeKind::BasicBlock) {
      BodyBlocks.push_back(Block);
      continue;
    }
    if (Kind == NodeKind::Type || Kind == NodeKind::ParameterList ||
        Kind == NodeKind::Parameter || Kind == NodeKind::Attribute ||
        Kind == NodeKind::AttributeList || Kind == NodeKind::Metadata ||
        Kind == NodeKind::MetadataAttachment)
      continue;
    return false;
  }
  if (BodyBlocks.empty())
    return false;
  for (NodeId Block : BodyBlocks) {
    for (NodeId Instruction : Insertion.Parsed->Tree.children(Block)) {
      NodeKind Kind = Insertion.Parsed->Tree.getNodeKind(Instruction);
      if (Kind != NodeKind::Instruction && Kind != NodeKind::Terminator)
        return false;
      for (NodeId Child : Insertion.Parsed->Tree.children(Instruction)) {
        NodeKind ChildKind = Insertion.Parsed->Tree.getNodeKind(Child);
        if (ChildKind != NodeKind::Type && ChildKind != NodeKind::Operand &&
            ChildKind != NodeKind::OperandList &&
            ChildKind != NodeKind::AttributeList &&
            ChildKind != NodeKind::Attribute &&
            ChildKind != NodeKind::MetadataAttachment &&
            ChildKind != NodeKind::OperandBundle &&
            ChildKind != NodeKind::BlockList && ChildKind != NodeKind::Metadata)
          return false;
      }
    }
  }
  auto MapToken = [&](TokenIndex Token) {
    return mapInsertionToken(Insertion, Token);
  };
  for (size_t BlockIndex = 1; BlockIndex < BodyBlocks.size(); ++BlockIndex) {
    TokenIndex Label =
        Insertion.Parsed->Tree.getTokenIndex(BodyBlocks[BlockIndex]);
    uint32_t Raw = Label.getRawEncoding();
    if (Raw >= Insertion.ParsedToFinal.size() ||
        Insertion.ParsedToFinal[Raw] == TokenIndex::InvalidIndex)
      return false;
  }

  for (size_t BlockIndex = 0; BlockIndex < BodyBlocks.size(); ++BlockIndex) {
    if (BlockIndex != 0) {
      TokenIndex Label =
          Insertion.Parsed->Tree.getTokenIndex(BodyBlocks[BlockIndex]);
      Label = mapInsertionToken(Insertion, Label);
      TokenIndex Previous = Label.getRawEncoding() > BlockStart.getRawEncoding()
                                ? TokenIndex(Label.getRawEncoding() - 1)
                                : BlockLabel;
      if (Previous < BlockLabel)
        Previous = BlockLabel;
      Tree.addNode(NodeKind::BasicBlock, BlockLabel, Previous, BlockFirstChild);
      BlockLabel = Label;
      BlockStart = Label;
      BlockFirstChild = static_cast<uint32_t>(Tree.size());
    }
    ChildRange InstructionList =
        Insertion.Parsed->Tree.children(BodyBlocks[BlockIndex]);
    llvm::ArrayRef<NodeId> Instructions = InstructionList.Children;
    for (size_t InstructionIndex = 0; InstructionIndex != Instructions.size();
         ++InstructionIndex) {
      NodeId Instruction = Instructions[InstructionIndex];
      TokenIndex MappedStart = mapInsertionToken(
          Insertion, Insertion.Parsed->Tree.getTokenIndex(Instruction));
      uint32_t Limit =
          InstructionIndex + 1 < Instructions.size()
              ? mapInsertionToken(Insertion,
                                  Insertion.Parsed->Tree.getTokenIndex(
                                      Instructions[InstructionIndex + 1]))
                    .getRawEncoding()
              : Insertion.TokenEnd + 1;
      auto Nested =
          nestedInsertions(Insertion, MappedStart.getRawEncoding(), Limit);
      if (!Nested.empty() &&
          Nested.front()->TokenStart == MappedStart.getRawEncoding()) {
        bool Ok = true;
        for (const MacroInsertion *Candidate : Nested)
          if (!spliceFunctionBody(*Candidate, InBlock, BlockLabel, BlockStart,
                                  BlockFirstChild)) {
            Ok = false;
            break;
          }
        if (!Ok)
          return false;
        continue;
      }
      Tree.appendSubtree(Insertion.Parsed->Tree, Instruction, MapToken);
    }
  }
  return true;
}

bool ParserImpl::appendFunctionItem(const MacroInsertion &Insertion,
                                    NodeId Function) {
  if (!Insertion.Parsed)
    return false;
  const ParseTree &Source = Insertion.Parsed->Tree;
  auto MapToken = [&](TokenIndex Token) {
    return mapInsertionToken(Insertion, Token);
  };
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  bool InBlock = false;
  TokenIndex BlockLabel;
  TokenIndex BlockStart;
  uint32_t BlockFirstChild = 0;
  auto CloseBlock = [&]() {
    if (!InBlock)
      return;
    TokenIndex End = BlockLabel;
    if (Tree.size() > BlockFirstChild)
      End =
          Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
    Tree.addNode(NodeKind::BasicBlock, BlockLabel, End, BlockFirstChild);
    InBlock = false;
  };
  for (NodeId Child : Source.children(Function)) {
    NodeKind Kind = Source.getNodeKind(Child);
    if (Kind != NodeKind::BasicBlock) {
      Tree.appendSubtree(Source, Child, MapToken);
      continue;
    }
    CloseBlock();
    BlockLabel = MapToken(Source.getTokenIndex(Child));
    BlockStart = BlockLabel;
    BlockFirstChild = static_cast<uint32_t>(Tree.size());
    InBlock = true;
    ChildRange InstructionList = Source.children(Child);
    llvm::ArrayRef<NodeId> Instructions = InstructionList.Children;
    for (size_t InstructionIndex = 0; InstructionIndex != Instructions.size();
         ++InstructionIndex) {
      NodeId Instruction = Instructions[InstructionIndex];
      TokenIndex MappedStart = MapToken(Source.getTokenIndex(Instruction));
      uint32_t Limit = InstructionIndex + 1 < Instructions.size()
                           ? MapToken(Source.getTokenIndex(
                                          Instructions[InstructionIndex + 1]))
                                 .getRawEncoding()
                           : Insertion.TokenEnd + 1;
      auto Nested =
          nestedInsertions(Insertion, MappedStart.getRawEncoding(), Limit);
      if (!Nested.empty() &&
          Nested.front()->TokenStart == MappedStart.getRawEncoding()) {
        bool Ok = true;
        for (const MacroInsertion *Candidate : Nested)
          if (!spliceFunctionBody(*Candidate, InBlock, BlockLabel, BlockStart,
                                  BlockFirstChild)) {
            Ok = false;
            break;
          }
        if (!Ok)
          return false;
        continue;
      }
      Tree.appendSubtree(Source, Instruction, MapToken);
    }
  }
  CloseBlock();
  TokenIndex Start = MapToken(Source.getTokenIndex(Function));
  TokenIndex End = Start;
  if (Tree.size() > FirstChild)
    End = Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
  NodeId Copy =
      Tree.addNode(NodeKind::FunctionDefinition, Start, End, FirstChild);
  Items.push_back(Copy);
  return true;
}

void ParserImpl::parseMetaBody(NodeKind Kind) {
  TokenIndex Start = Cursor.getIndex();
  uint32_t Size = static_cast<uint32_t>(Tokens.size());
  uint32_t Index = Start.getRawEncoding() + 1;
  uint32_t NameLimit =
      std::min(Size, Start.getRawEncoding() + MaxMetaHeaderTokens);
  while (Index < NameLimit &&
         Tokens.getToken(TokenIndex(Index)).Kind != TokenKind::GlobalName)
    ++Index;
  if (Index >= NameLimit ||
      Tokens.getToken(TokenIndex(Index)).Kind != TokenKind::GlobalName) {
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(Start), {"{", "end of file"});
    skipToNextItem();
    return;
  }
  ++Index;
  if (Index < Size &&
      Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::Less) {
    uint32_t Limit = std::min(Size, Index + MaxMetaHeaderTokens);
    uint32_t Close = findMatchingBefore(Tokens, Index, TokenKind::Less,
                                        TokenKind::Greater, Limit);
    if (Close >= Limit) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(Start), {"{", "end of file"});
      skipToNextItem();
      return;
    }
    Index = Close + 1;
  }
  if (Index < Size &&
      Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::LParen) {
    uint32_t Limit = std::min(Size, Index + MaxMetaHeaderTokens);
    uint32_t Close = findMatchingBefore(Tokens, Index, TokenKind::LParen,
                                        TokenKind::RParen, Limit);
    if (Close >= Limit) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(Start), {"{", "end of file"});
      skipToNextItem();
      return;
    }
    Index = Close + 1;
  }
  uint32_t Open = Index;
  uint32_t BraceLimit = std::min(Size, Index + MaxMetaHeaderTokens);
  while (Open < BraceLimit &&
         Tokens.getToken(TokenIndex(Open)).Kind != TokenKind::LBrace) {
    TokenKind Current = Tokens.getToken(TokenIndex(Open)).Kind;
    if (Current == TokenKind::Eof || Current == TokenKind::RBrace)
      break;
    ++Open;
  }
  if (Open >= BraceLimit ||
      Tokens.getToken(TokenIndex(Open)).Kind != TokenKind::LBrace) {
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(Start), {"{", "end of file"});
    skipToNextItem();
    return;
  }
  TokenIndex Close =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, TokenIndex(Open));
  Cursor.advancePast(Close);
  addItem(Kind, Start, Close);
}

void ParserImpl::parseMetaIf() {
  TokenIndex Start = Cursor.getIndex();
  Cursor.advance(2);
  TokenIndex Open = findFirstOf(TokenKind::LBrace, Start);
  if (!Tokens.getToken(Open).is(TokenKind::LBrace)) {
    diagnoseExpected("{");
    skipToNextItem();
    return;
  }
  TokenIndex End = findMatching(TokenKind::LBrace, TokenKind::RBrace, Open);
  Cursor.advancePast(End);
  if (Cursor.atKeyword("else")) {
    Cursor.advance();
    if (Cursor.at(TokenKind::LBrace)) {
      End =
          findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
      Cursor.advancePast(End);
    }
  }
  addItem(NodeKind::MetaIf, Start, End);
}

void ParserImpl::parseCfgGroup() {
  TokenIndex Start = Cursor.getIndex();
  TokenIndex End =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
  Cursor.advancePast(End);
  addItem(NodeKind::MetaCfgGroup, Start, End);
}

ParsedFile ParserImpl::parse() {
  // Each token produces at least one node in the common case, so the token
  // count is a useful lower bound that avoids most vector growth.
  Tree.reserve(Tokens.size());
  while (!Cursor.isAtEnd()) {
    TokenIndex AttributeStart = Cursor.getIndex();
    bool HadAttributes = false;
    while (Cursor.at(TokenKind::Hash) &&
           Cursor.peek(1).Kind == TokenKind::LBracket) {
      HadAttributes = true;
      Cursor.advance(2);
      TokenIndex Close = findMatching(TokenKind::LBracket, TokenKind::RBracket,
                                      Cursor.previousIndex());
      Cursor.advancePast(Close);
    }
    if (HadAttributes && Cursor.at(TokenKind::LBrace)) {
      parseCfgGroup();
      continue;
    }

    if (const MacroInsertion *Insertion = insertionAt(Cursor.getIndex());
        Insertion && !Insertion->FunctionBody && Insertion->Parsed) {
      auto MapToken = [&](TokenIndex Token) {
        return mapInsertionToken(*Insertion, Token);
      };
      for (NodeId Item : Insertion->Parsed->Items) {
        if (Insertion->Parsed->Tree.getNodeKind(Item) ==
            NodeKind::FunctionDefinition) {
          if (!appendFunctionItem(*Insertion, Item))
            return ParsedFile{std::move(Tokens), std::move(Tree),
                              std::move(Items)};
          continue;
        }
        NodeId Copied =
            Tree.appendSubtree(Insertion->Parsed->Tree, Item, MapToken);
        if (Copied.isValid())
          Items.push_back(Copied);
      }
      Cursor.advancePast(TokenIndex(Insertion->TokenEnd));
      continue;
    }

    TokenIndex Start = Cursor.getIndex();
    if (Cursor.isAtEnd())
      break;

    if (Cursor.atKeyword("target") || Cursor.atKeyword("source_filename") ||
        Cursor.atKeyword("uselistorder") ||
        Cursor.atKeyword("uselistorder_bb")) {
      diagnoseRejected(Cursor.getIndex());
      TokenIndex End = findEndOfLine(Cursor.getIndex());
      Cursor.advancePast(End);
      Tree.addNode(NodeKind::ModuleItem, AttributeStart, End,
                   static_cast<uint32_t>(Tree.size()));
      continue;
    }
    if (Cursor.atKeyword("define")) {
      parseDeclaration(true);
      continue;
    }
    if (Cursor.atKeyword("declare")) {
      parseDeclaration(false);
      continue;
    }
    if (Cursor.atKeyword("pub") && Cursor.atKeyword(1, "declare")) {
      parseDeclaration(false);
      continue;
    }
    if (Cursor.atKeyword("pub") && Cursor.atKeyword(1, "importC")) {
      parseSimpleItem(NodeKind::MetaImportC);
      continue;
    }
    if (Cursor.atKeyword("pub") &&
        Cursor.peek(1).Kind == TokenKind::GlobalName &&
        Cursor.peek(2).Kind == TokenKind::Equal) {
      parseGlobalItem();
      continue;
    }
    if (Cursor.atKeyword("module") && Cursor.atKeyword(1, "asm")) {
      parseSimpleItem(NodeKind::ModuleAsm);
      continue;
    }
    if (Cursor.atKeyword("attributes") &&
        Cursor.peek(1).Kind == TokenKind::AttrGroup) {
      parseAttributeGroup();
      continue;
    }
    if (Cursor.atKeyword("importC")) {
      parseSimpleItem(NodeKind::MetaImportC);
      continue;
    }
    if (Cursor.atKeyword("import")) {
      parseSimpleItem(NodeKind::MetaImport);
      continue;
    }
    if (Cursor.atKeyword("const")) {
      parseSimpleItem(NodeKind::MetaConst);
      continue;
    }
    if (Cursor.atKeyword("static_assert")) {
      parseSimpleItem(NodeKind::MetaStaticAssert);
      continue;
    }
    if (Cursor.atKeyword("meta") && Cursor.atKeyword(1, "if")) {
      parseMetaIf();
      continue;
    }
    if (Cursor.atKeyword("meta") && Cursor.atKeyword(1, "define")) {
      parseMetaBody(NodeKind::MetaDefine);
      continue;
    }
    if (Cursor.atKeyword("template") && Cursor.atKeyword(1, "define")) {
      parseMetaBody(NodeKind::MetaTemplate);
      continue;
    }
    if (Cursor.atKeyword("macro")) {
      parseMetaBody(NodeKind::MetaMacro);
      continue;
    }
    if (Cursor.atKeyword("proc_macro")) {
      parseMetaBody(NodeKind::MetaProcMacro);
      continue;
    }
    if (Cursor.atKeyword("fastmath_default")) {
      parseSimpleItem(NodeKind::ModuleItem);
      continue;
    }
    if (Cursor.at(TokenKind::GlobalName) &&
        Cursor.peek(1).Kind == TokenKind::Exclaim) {
      parseSimpleItem(NodeKind::MetaItem);
      continue;
    }

    if (Cursor.at(TokenKind::LocalName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseTypeDefinition();
      continue;
    }
    if (Cursor.at(TokenKind::GlobalName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseGlobalItem();
      continue;
    }
    if (Cursor.at(TokenKind::MetaName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseComdat();
      continue;
    }
    if (Cursor.at(TokenKind::MetadataName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseMetadataItem();
      continue;
    }

    Diagnostics.report(DiagnosticID::err_expected_module_item,
                       Tokens.getLocation(Cursor.getIndex()));
    skipToNextItem();
    if (Cursor.getIndex() == Start)
      Cursor.advance();
  }

  Tree.addNode(NodeKind::File, TokenIndex(0), Tokens.getEofIndex(), 0);
  return ParsedFile{std::move(Tokens), std::move(Tree), std::move(Items)};
}

ParsedFile Parser::parse(SourceManager &SourceManager, FileID File,
                         DiagnosticEngine &Diagnostics) {
  TokenizedBuffer Tokens = Lexer::tokenize(SourceManager, File, Diagnostics);
  return parseTokens(SourceManager, std::move(Tokens), Diagnostics);
}

ParsedFile Parser::parseTokens(SourceManager &SourceManager,
                               TokenizedBuffer Tokens,
                               DiagnosticEngine &Diagnostics,
                               llvm::ArrayRef<MacroInsertion> Insertions) {
  ParserImpl Parser(SourceManager, std::move(Tokens), Diagnostics, Insertions);
  return Parser.parse();
}

} // namespace pllvm
