// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"

#include "ParserInternal.h"

#include "pllvm/Parse/Lexer.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

namespace pllvm::detail {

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
    ParserTokenCursor Scan(Tokens, Start);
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
  ParserTokenCursor Cursor(Tokens, Start);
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
  ParserTokenCursor Cursor(Tokens, Start);
  while (!Cursor.isAtEnd() && !Cursor.at(Kind))
    Cursor.advance();
  return Cursor.getIndex();
}

TokenIndex ParserImpl::findEndOfLine(TokenIndex Start, bool TrackAngles) {
  ParserTokenCursor Cursor(Tokens, Start);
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
    if (llvm::StringSwitch<bool>(Spelling)
            .Cases({"void", "ptr", "label", "token", "metadata", "str", "list",
                    "target", "x86_amx", "half", "bfloat", "float", "double",
                    "x86_fp80", "fp128", "ppc_fp128"},
                   true)
            .Default(false))
      return true;
    if (Spelling.size() > 1 &&
        (Spelling.front() == 'i' || Spelling.front() == 'b')) {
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
                   return llvm::isDigit(C);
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

} // namespace pllvm::detail

namespace pllvm {

ParsedFile Parser::parse(SourceManager &SourceManager, FileID File,
                         DiagnosticEngine &Diagnostics) {
  TokenizedBuffer Tokens = Lexer::tokenize(SourceManager, File, Diagnostics);
  return parseTokens(SourceManager, std::move(Tokens), Diagnostics);
}

ParsedFile Parser::parseTokens(SourceManager &SourceManager,
                               TokenizedBuffer Tokens,
                               DiagnosticEngine &Diagnostics,
                               llvm::ArrayRef<MacroInsertion> Insertions) {
  detail::ParserImpl Parser(SourceManager, std::move(Tokens), Diagnostics,
                            Insertions);
  return Parser.parse();
}

} // namespace pllvm
