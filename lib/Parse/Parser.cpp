// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"

#include "pllvm/Parse/Lexer.h"
#include "pllvm/Syntax/Attributes.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

namespace pllvm {

namespace {

class TokenCursor {
public:
  explicit TokenCursor(const TokenizedBuffer &tokens,
                       TokenIndex start = TokenIndex(0))
      : Tokens(&tokens), Current(start) {
    if (tokens.empty())
      return;
    if (Current.getRawEncoding() >= tokens.size())
      Current = TokenIndex(static_cast<uint32_t>(tokens.size() - 1));
  }

  TokenIndex getIndex() const { return Current; }
  const TokenizedBuffer &getTokens() const { return *Tokens; }
  bool isAtEnd() const { return peek().Kind == TokenKind::Eof; }

  const Token &peek(size_t offset = 0) const {
    return Tokens->getToken(peekIndex(offset));
  }
  TokenIndex peekIndex(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding();
    uint32_t limit = static_cast<uint32_t>(Tokens->size() - 1);
    return TokenIndex(index + offset > limit ? limit : index + offset);
  }
  llvm::StringRef spelling(size_t offset = 0) const {
    return Tokens->getSpelling(peekIndex(offset));
  }
  bool at(TokenKind kind) const { return peek().Kind == kind; }
  bool atKeyword(llvm::StringRef text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == text;
  }
  bool atKeyword(size_t offset, llvm::StringRef text) const {
    return peek(offset).Kind == TokenKind::Identifier &&
           spelling(offset) == text;
  }
  void advance() {
    if (!isAtEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t count) {
    for (size_t i = 0; i != count; ++i)
      advance();
  }
  void advanceTo(TokenIndex target) {
    while (!isAtEnd() && Current < target)
      advance();
  }
  void advancePast(TokenIndex target) {
    advanceTo(target);
    if (Current == target)
      advance();
  }
  bool consume(TokenKind kind) {
    if (!at(kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef text) {
    if (!atKeyword(text))
      return false;
    advance();
    return true;
  }
  TokenIndex previousIndex() const {
    uint32_t index = Current.getRawEncoding();
    return TokenIndex(index == 0 ? 0 : index - 1);
  }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
};

class ParserImpl {
public:
  ParserImpl(SourceManager &sourceManager, TokenizedBuffer tokens,
             DiagnosticEngine &diagnostics,
             llvm::ArrayRef<MacroInsertion> insertions)
      : Tokens(std::move(tokens)), Diagnostics(diagnostics), Cursor(Tokens) {
    (void)sourceManager;
    for (const MacroInsertion &insertion : insertions)
      Insertions[insertion.TokenStart].push_back(&insertion);
  }

  ParsedFile parse();

private:
  uint32_t lineOf(TokenIndex index) const { return Tokens.getLine(index); }

  bool atItemStart(TokenIndex index) const;
  void skipToNextItem();

  TokenIndex findMatching(TokenKind open, TokenKind close,
                          TokenIndex start) const;
  TokenIndex findEndOfLine(TokenIndex start, bool trackAngles = true) const;
  TokenIndex findFirstOf(TokenKind kind, TokenIndex start) const;
  void diagnoseExpected(llvm::StringRef expected);
  void diagnoseRejected(TokenIndex index);

  void parseTypeDefinition();
  bool isTypeStartToken(TokenIndex index) const;
  bool isTypeKeywordToken(TokenIndex index) const;
  NodeId parseTypeNode(TokenIndex limit);
  void parseInstructionTypes(TokenIndex start, TokenIndex end);
  void parseInstructionOperands(TokenIndex start, TokenIndex end);
  void parseAttributeRange(TokenIndex start, TokenIndex end, bool skipLead);
  void parseFunctionHeaderNodes(TokenIndex start, TokenIndex nameIndex,
                                TokenIndex headerEnd);
  void parseComdat();
  void parseAttributeGroup();
  void parseMetadataItem();
  void parseGlobalItem();
  void parseSimpleItem(NodeKind kind);
  void parseDeclaration(bool isDefinition);
  void parseMetaBody(NodeKind kind);
  void parseMetaIf();
  void parseCfgGroup();
  bool isTerminator(TokenIndex start, TokenIndex end) const;
  const MacroInsertion *
  insertionAt(TokenIndex index, const MacroInsertion *exclude = nullptr) const;
  llvm::SmallVector<const MacroInsertion *, 2>
  nestedInsertions(const MacroInsertion &outer, uint32_t begin,
                   uint32_t end) const;
  TokenIndex mapInsertionToken(const MacroInsertion &insertion,
                               TokenIndex token) const;
  bool spliceFunctionBody(const MacroInsertion &insertion, bool &inBlock,
                          TokenIndex &blockLabel, TokenIndex &blockStart,
                          uint32_t &blockFirstChild);
  bool appendFunctionItem(const MacroInsertion &insertion, NodeId function);

  NodeId addItem(NodeKind kind, TokenIndex start, TokenIndex end) {
    return addItemWithChildren(kind, start, end,
                               static_cast<uint32_t>(Tree.size()));
  }
  NodeId addItemWithChildren(NodeKind kind, TokenIndex start, TokenIndex end,
                             uint32_t firstChild) {
    NodeId id = Tree.addNode(kind, start, end, firstChild);
    Items.push_back(id);
    return id;
  }

  TokenizedBuffer Tokens;
  DiagnosticEngine &Diagnostics;
  TokenCursor Cursor;
  ParseTree Tree;
  llvm::SmallVector<NodeId, 0> Items;
  llvm::DenseMap<uint32_t, llvm::SmallVector<const MacroInsertion *, 2>>
      Insertions;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 8> LastTypeRanges;
  llvm::StringSet<> TypeNames;
};

bool ParserImpl::atItemStart(TokenIndex index) const {
  const Token &token = Tokens.getToken(index);
  switch (token.Kind) {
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

void ParserImpl::skipToNextItem() {
  uint32_t line = lineOf(Cursor.getIndex());
  while (!Cursor.isAtEnd()) {
    Cursor.advance();
    if (Cursor.isAtEnd())
      return;
    if (lineOf(Cursor.getIndex()) > line && atItemStart(Cursor.getIndex()))
      return;
  }
}

TokenIndex ParserImpl::findMatching(TokenKind open, TokenKind close,
                                    TokenIndex start) const {
  TokenCursor cursor(Tokens, start);
  if (!cursor.at(open))
    return start;
  unsigned depth = 0;
  while (!cursor.isAtEnd()) {
    if (cursor.at(open)) {
      ++depth;
    } else if (cursor.at(close)) {
      if (--depth == 0)
        return cursor.getIndex();
    }
    cursor.advance();
  }
  return TokenIndex(static_cast<uint32_t>(Tokens.size() - 1));
}

TokenIndex ParserImpl::findFirstOf(TokenKind kind, TokenIndex start) const {
  TokenCursor cursor(Tokens, start);
  while (!cursor.isAtEnd() && !cursor.at(kind))
    cursor.advance();
  return cursor.getIndex();
}

TokenIndex ParserImpl::findEndOfLine(TokenIndex start, bool trackAngles) const {
  TokenCursor cursor(Tokens, start);
  uint32_t startLine = lineOf(start);
  unsigned depth = 0;
  TokenIndex last = start;
  while (!cursor.isAtEnd()) {
    TokenKind kind = cursor.peek().Kind;
    if (kind == TokenKind::RBrace && depth == 0)
      break;
    if (depth == 0 && cursor.getIndex() != start &&
        lineOf(cursor.getIndex()) > startLine)
      break;
    if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
        kind == TokenKind::LBrace || (trackAngles && kind == TokenKind::Less)) {
      ++depth;
    } else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
               kind == TokenKind::RBrace ||
               (trackAngles && kind == TokenKind::Greater)) {
      if (depth != 0)
        --depth;
    }
    last = cursor.getIndex();
    cursor.advance();
  }
  return last;
}

void ParserImpl::diagnoseExpected(llvm::StringRef expected) {
  Diagnostics.report(DiagnosticID::err_expected_token,
                     Tokens.getLocation(Cursor.getIndex()),
                     {expected.str(), Cursor.spelling().str()});
}

void ParserImpl::diagnoseRejected(TokenIndex index) {
  Diagnostics.report(DiagnosticID::err_rejected_directive,
                     Tokens.getLocation(index),
                     {Tokens.getSpelling(index).str()});
}

void ParserImpl::parseTypeDefinition() {
  TokenIndex start = Cursor.getIndex();
  TypeNames.insert(Tokens.getSpelling(start).drop_front());
  Cursor.advance();
  if (!Cursor.consume(TokenKind::Equal)) {
    diagnoseExpected("=");
    skipToNextItem();
    return;
  }
  TokenIndex end = findEndOfLine(start);
  Cursor.consumeKeyword("type");
  uint32_t firstChild = static_cast<uint32_t>(Tree.size());
  if (Cursor.getIndex().getRawEncoding() <= end.getRawEncoding())
    parseTypeNode(TokenIndex(end.getRawEncoding() + 1));
  Cursor.advancePast(end);
  addItemWithChildren(NodeKind::TypeDefinition, start, end, firstChild);
}

bool ParserImpl::isTypeStartToken(TokenIndex index) const {
  switch (Tokens.getToken(index).Kind) {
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

bool ParserImpl::isTypeKeywordToken(TokenIndex index) const {
  const Token &token = Tokens.getToken(index);
  switch (token.Kind) {
  case TokenKind::LocalName:
  case TokenKind::MetaName:
  case TokenKind::LBracket:
  case TokenKind::LBrace:
  case TokenKind::Less:
    return true;
  case TokenKind::Identifier: {
    llvm::StringRef spelling = Tokens.getSpelling(index);
    if (spelling == "void" || spelling == "ptr" || spelling == "label" ||
        spelling == "token" || spelling == "metadata" || spelling == "str" ||
        spelling == "list" || spelling == "target" || spelling == "x86_amx" ||
        spelling == "half" || spelling == "bfloat" || spelling == "float" ||
        spelling == "double" || spelling == "x86_fp80" || spelling == "fp128" ||
        spelling == "ppc_fp128")
      return true;
    if (spelling.size() > 1 && spelling.front() == 'i') {
      uint64_t bits = 0;
      if (!spelling.drop_front().getAsInteger(10, bits) && bits != 0)
        return true;
    }
    if (spelling.size() > 1 && spelling.front() == 'b') {
      uint64_t bits = 0;
      if (!spelling.drop_front().getAsInteger(10, bits) && bits != 0)
        return true;
    }
    return false;
  }
  default:
    return false;
  }
}

void ParserImpl::parseFunctionHeaderNodes(TokenIndex start,
                                          TokenIndex nameIndex,
                                          TokenIndex headerEnd) {
  TokenCursor header(Tokens, TokenIndex(start.getRawEncoding() + 1));
  while (!header.isAtEnd() && header.getIndex() < nameIndex &&
         !isTypeKeywordToken(header.getIndex()))
    header.advance();
  TokenIndex returnTypeStart = header.getIndex();
  if (returnTypeStart < nameIndex) {
    Cursor.advanceTo(returnTypeStart);
    parseTypeNode(nameIndex);
    parseAttributeRange(TokenIndex(start.getRawEncoding() + 1),
                        TokenIndex(returnTypeStart.getRawEncoding() - 1),
                        false);
  }
  Cursor.advanceTo(nameIndex);
  if (!Cursor.consume(TokenKind::GlobalName))
    return;
  if (!Cursor.at(TokenKind::LParen))
    return;
  TokenIndex paramsOpen = Cursor.getIndex();
  Cursor.advance();
  uint32_t paramFirst = static_cast<uint32_t>(Tree.size());
  while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen)) {
    TokenIndex parameterRangeStart = Cursor.getIndex();
    while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen) &&
           !Cursor.at(TokenKind::Ellipsis) &&
           !isTypeKeywordToken(Cursor.getIndex()))
      Cursor.advance();
    if (Cursor.at(TokenKind::RParen) || Cursor.at(TokenKind::Ellipsis))
      break;
    TokenIndex paramStart = Cursor.getIndex();
    unsigned depth = 0;
    TokenIndex paramEnd = paramStart;
    TokenCursor scan(Tokens, paramStart);
    while (!scan.isAtEnd()) {
      TokenKind kind = scan.peek().Kind;
      if (depth == 0 && (kind == TokenKind::Comma || kind == TokenKind::RParen))
        break;
      if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
          kind == TokenKind::LBrace || kind == TokenKind::Less)
        ++depth;
      else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
               kind == TokenKind::RBrace || kind == TokenKind::Greater) {
        if (depth != 0)
          --depth;
      }
      paramEnd = scan.getIndex();
      scan.advance();
    }
    uint32_t firstChild = static_cast<uint32_t>(Tree.size());
    Cursor.advanceTo(paramStart);
    parseTypeNode(TokenIndex(paramEnd.getRawEncoding() + 1));
    parseAttributeRange(parameterRangeStart, paramEnd, false);
    Cursor.advanceTo(TokenIndex(paramEnd.getRawEncoding() + 1));
    while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::Comma) &&
           !Cursor.at(TokenKind::RParen))
      Cursor.advance();
    Tree.addNode(NodeKind::Parameter, paramStart, paramEnd, firstChild);
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  TokenIndex paramsEnd = Cursor.getIndex();
  Tree.addNode(NodeKind::ParameterList, paramsOpen, paramsEnd, paramFirst);
  if (paramsEnd.getRawEncoding() + 1 <= headerEnd.getRawEncoding())
    parseAttributeRange(TokenIndex(paramsEnd.getRawEncoding() + 1), headerEnd,
                        false);
  Cursor.advanceTo(nameIndex);
  Cursor.advance();
}

void ParserImpl::parseInstructionTypes(TokenIndex start, TokenIndex end) {
  LastTypeRanges.clear();
  TokenCursor scan(Tokens, start);
  while (!scan.isAtEnd() &&
         scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
    TokenKind kind = scan.peek().Kind;
    bool followsType = false;
    for (const auto &range : LastTypeRanges)
      if (range.second.getRawEncoding() + 1 ==
          scan.getIndex().getRawEncoding()) {
        followsType = true;
        break;
      }
    if (followsType &&
        (kind == TokenKind::LBrace || kind == TokenKind::LBracket ||
         kind == TokenKind::Less)) {
      scan.advance();
      continue;
    }
    bool knownNamedType = kind == TokenKind::LocalName &&
                          TypeNames.contains(scan.spelling().drop_front());
    if ((kind == TokenKind::LocalName && !knownNamedType) ||
        kind == TokenKind::MetaName || !isTypeKeywordToken(scan.getIndex()) ||
        Tokens.getSpelling(scan.getIndex()) == "label") {
      scan.advance();
      continue;
    }
    TokenIndex typeStart = scan.getIndex();
    Cursor.advanceTo(typeStart);
    parseTypeNode(TokenIndex(end.getRawEncoding() + 1));
    if (Cursor.getIndex().getRawEncoding() <= typeStart.getRawEncoding()) {
      scan.advance();
    } else {
      LastTypeRanges.push_back(
          {typeStart, TokenIndex(Cursor.getIndex().getRawEncoding() - 1)});
      scan.advanceTo(Cursor.getIndex());
    }
  }
}

void ParserImpl::parseAttributeRange(TokenIndex start, TokenIndex end,
                                     bool skipLead) {
  TokenCursor scan(Tokens, start);
  bool sawOpcode = false;
  TokenIndex firstAttribute;
  TokenIndex lastAttribute;
  uint32_t firstChild = 0;
  auto addAttribute = [&](TokenIndex begin, TokenIndex finish,
                          uint32_t childFirst) {
    if (!firstAttribute.isValid()) {
      firstAttribute = begin;
      firstChild = static_cast<uint32_t>(Tree.size());
    }
    lastAttribute = finish;
    Tree.addNode(NodeKind::Attribute, begin, finish, childFirst);
  };
  while (!scan.isAtEnd() &&
         scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
    TokenKind kind = scan.peek().Kind;
    if (skipLead && kind == TokenKind::LocalName &&
        scan.getIndex().getRawEncoding() + 1 <= end.getRawEncoding() &&
        Tokens.getToken(TokenIndex(scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::Equal) {
      scan.advance(2);
      continue;
    }
    if (skipLead && !sawOpcode && kind == TokenKind::Identifier) {
      sawOpcode = true;
      scan.advance();
      continue;
    }
    if (kind == TokenKind::AttrGroup) {
      addAttribute(scan.getIndex(), scan.getIndex(),
                   static_cast<uint32_t>(Tree.size()));
      scan.advance();
      continue;
    }
    if (kind != TokenKind::Identifier ||
        !isKnownAttributeName(scan.spelling())) {
      scan.advance();
      continue;
    }
    TokenIndex attrStart = scan.getIndex();
    TokenIndex attrEnd = attrStart;
    uint32_t childFirst = static_cast<uint32_t>(Tree.size());
    scan.advance();
    if (!scan.isAtEnd() &&
        scan.getIndex().getRawEncoding() <= end.getRawEncoding() &&
        scan.at(TokenKind::LParen)) {
      TokenIndex open = scan.getIndex();
      unsigned depth = 0;
      if (scan.getIndex().getRawEncoding() + 1 <= end.getRawEncoding() &&
          isTypeKeywordToken(
              TokenIndex(scan.getIndex().getRawEncoding() + 1))) {
        Cursor.advanceTo(TokenIndex(scan.getIndex().getRawEncoding() + 1));
        parseTypeNode(open);
        childFirst = static_cast<uint32_t>(Tree.size());
      }
      while (!scan.isAtEnd() &&
             scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
        if (scan.at(TokenKind::LParen))
          ++depth;
        else if (scan.at(TokenKind::RParen)) {
          if (--depth == 0) {
            attrEnd = scan.getIndex();
            break;
          }
        }
        scan.advance();
      }
      scan.advance();
    } else if (!scan.isAtEnd() &&
               scan.getIndex().getRawEncoding() <= end.getRawEncoding() &&
               (scan.at(TokenKind::Equal) || scan.at(TokenKind::Integer) ||
                scan.at(TokenKind::Float) || scan.at(TokenKind::String))) {
      if (scan.at(TokenKind::Equal))
        scan.advance();
      if (!scan.isAtEnd() &&
          scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
        attrEnd = scan.getIndex();
        scan.advance();
      }
    }
    addAttribute(attrStart, attrEnd, childFirst);
  }
  if (firstAttribute.isValid())
    Tree.addNode(NodeKind::AttributeList, firstAttribute, lastAttribute,
                 firstChild);
}

void ParserImpl::parseInstructionOperands(TokenIndex start, TokenIndex end) {
  TokenCursor scan(Tokens, start);
  bool sawOpcode = false;
  TokenIndex firstOperand;
  TokenIndex lastOperand;
  uint32_t firstChild = 0;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> attachments;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> bundles;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> blockLists;
  std::string opcodeName;
  auto addOperand = [&](TokenIndex begin, TokenIndex finish, bool literal) {
    if (!firstOperand.isValid()) {
      firstOperand = begin;
      firstChild = static_cast<uint32_t>(Tree.size());
    }
    lastOperand = finish;
    uint32_t operandFirst = static_cast<uint32_t>(Tree.size());
    if (literal)
      Tree.addNode(NodeKind::Constant, begin, finish,
                   static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::Operand, begin, finish, operandFirst);
  };
  auto afterType = [&]() {
    for (const auto &range : LastTypeRanges)
      if (range.second.getRawEncoding() + 1 == scan.getIndex().getRawEncoding())
        return true;
    return false;
  };
  auto inTypeRange = [&](TokenIndex index) {
    for (const auto &range : LastTypeRanges)
      if (index.getRawEncoding() >= range.first.getRawEncoding() &&
          index.getRawEncoding() <= range.second.getRawEncoding())
        return true;
    return false;
  };
  while (!scan.isAtEnd() &&
         scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
    TokenKind kind = scan.peek().Kind;
    bool followsType = afterType();
    if (kind == TokenKind::LocalName &&
        scan.getIndex().getRawEncoding() + 1 <= end.getRawEncoding() &&
        Tokens.getToken(TokenIndex(scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::Equal) {
      scan.advance(2);
      continue;
    }
    if (!sawOpcode && kind == TokenKind::Identifier) {
      sawOpcode = true;
      opcodeName = Tokens.getSpelling(scan.getIndex()).str();
      scan.advance();
      continue;
    }
    if (kind == TokenKind::Identifier &&
        Tokens.getSpelling(scan.getIndex()) == "label") {
      scan.advance();
      if (!scan.isAtEnd() &&
          scan.getIndex().getRawEncoding() <= end.getRawEncoding() &&
          scan.peek().Kind == TokenKind::LocalName) {
        addOperand(TokenIndex(scan.getIndex().getRawEncoding() - 1),
                   scan.getIndex(), false);
        scan.advance();
        continue;
      }
      continue;
    }
    if (kind == TokenKind::Comma &&
        scan.getIndex().getRawEncoding() + 2 <= end.getRawEncoding() &&
        Tokens.getToken(TokenIndex(scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::MetadataName &&
        Tokens.getToken(TokenIndex(scan.getIndex().getRawEncoding() + 2))
                .Kind == TokenKind::MetadataName) {
      attachments.push_back(
          {scan.getIndex(), TokenIndex(scan.getIndex().getRawEncoding() + 2)});
      scan.advance(3);
      continue;
    }
    if (kind == TokenKind::LBracket &&
        (opcodeName == "switch" || opcodeName == "indirectbr")) {
      TokenIndex open = scan.getIndex();
      unsigned depth = 0;
      TokenIndex close = open;
      while (!scan.isAtEnd() &&
             scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
        if (scan.at(TokenKind::LBracket))
          ++depth;
        else if (scan.at(TokenKind::RBracket)) {
          if (--depth == 0) {
            close = scan.getIndex();
            break;
          }
        }
        scan.advance();
      }
      blockLists.push_back({open, close});
      scan.advance();
      continue;
    }
    if (kind == TokenKind::LBracket &&
        scan.getIndex().getRawEncoding() + 1 <= end.getRawEncoding() &&
        Tokens.getToken(TokenIndex(scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::String) {
      TokenIndex open = scan.getIndex();
      unsigned depth = 0;
      TokenIndex close = open;
      while (!scan.isAtEnd() &&
             scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
        if (scan.at(TokenKind::LBracket))
          ++depth;
        else if (scan.at(TokenKind::RBracket)) {
          if (--depth == 0) {
            close = scan.getIndex();
            break;
          }
        }
        scan.advance();
      }
      bundles.push_back({open, close});
      scan.advance();
      continue;
    }
    if (followsType && opcodeName != "phi" &&
        (kind == TokenKind::LBrace || kind == TokenKind::LBracket ||
         kind == TokenKind::Less)) {
      TokenIndex open = scan.getIndex();
      TokenKind closer = kind == TokenKind::LBrace     ? TokenKind::RBrace
                         : kind == TokenKind::LBracket ? TokenKind::RBracket
                                                       : TokenKind::Greater;
      unsigned depth = 0;
      TokenIndex close = open;
      while (!scan.isAtEnd() &&
             scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
        TokenKind current = scan.peek().Kind;
        if (current == kind)
          ++depth;
        else if (current == closer) {
          if (--depth == 0) {
            close = scan.getIndex();
            break;
          }
        }
        scan.advance();
      }
      addOperand(open, close, true);
      scan.advance();
      continue;
    }
    if (followsType && kind == TokenKind::Identifier) {
      llvm::StringRef name = scan.spelling();
      bool constantExpression =
          llvm::StringSwitch<bool>(name)
              .Cases({"getelementptr", "bitcast", "ptrtoint", "inttoptr", "add",
                      "sub", "mul", "icmp", "fcmp", "select", "extractvalue",
                      "insertvalue", "shufflevector", "blockaddress"},
                     true)
              .Default(false);
      bool simpleConstant = llvm::StringSwitch<bool>(name)
                                .Cases({"zeroinitializer", "undef", "poison",
                                        "null", "true", "false"},
                                       true)
                                .Default(false);
      if (simpleConstant) {
        addOperand(scan.getIndex(), scan.getIndex(), true);
        scan.advance();
        continue;
      }
      if (constantExpression &&
          scan.getIndex().getRawEncoding() + 1 <= end.getRawEncoding() &&
          Tokens.getToken(TokenIndex(scan.getIndex().getRawEncoding() + 1))
                  .Kind == TokenKind::LParen) {
        TokenIndex open = scan.getIndex();
        unsigned depth = 0;
        TokenIndex close = open;
        while (!scan.isAtEnd() &&
               scan.getIndex().getRawEncoding() <= end.getRawEncoding()) {
          if (scan.at(TokenKind::LParen))
            ++depth;
          else if (scan.at(TokenKind::RParen)) {
            if (--depth == 0) {
              close = scan.getIndex();
              break;
            }
          }
          scan.advance();
        }
        addOperand(open, close, true);
        scan.advance();
        continue;
      }
    }
    if (kind == TokenKind::LocalName || kind == TokenKind::GlobalName ||
        kind == TokenKind::Integer || kind == TokenKind::Float ||
        kind == TokenKind::String || kind == TokenKind::CString) {
      if (inTypeRange(scan.getIndex())) {
        scan.advance();
        continue;
      }
      bool literal = kind == TokenKind::Integer || kind == TokenKind::Float ||
                     kind == TokenKind::String || kind == TokenKind::CString;
      addOperand(scan.getIndex(), scan.getIndex(), literal);
      scan.advance();
      continue;
    }
    scan.advance();
  }
  if (firstOperand.isValid())
    Tree.addNode(NodeKind::OperandList, firstOperand, lastOperand, firstChild);
  for (const auto &attachment : attachments) {
    uint32_t attachmentFirst = static_cast<uint32_t>(Tree.size());
    TokenIndex firstMetadata(attachment.first.getRawEncoding() + 1);
    TokenIndex secondMetadata(attachment.first.getRawEncoding() + 2);
    Tree.addNode(NodeKind::Metadata, firstMetadata, firstMetadata,
                 static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::Metadata, secondMetadata, secondMetadata,
                 static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::MetadataAttachment, attachment.first,
                 attachment.second, attachmentFirst);
  }
  for (const auto &bundle : bundles)
    Tree.addNode(NodeKind::OperandBundle, bundle.first, bundle.second,
                 static_cast<uint32_t>(Tree.size()));
  for (const auto &blockList : blockLists)
    Tree.addNode(NodeKind::BlockList, blockList.first, blockList.second,
                 static_cast<uint32_t>(Tree.size()));
}

NodeId ParserImpl::parseTypeNode(TokenIndex limit) {
  struct Task {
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
    size_t ValueBase = 0;
  };
  llvm::SmallVector<Task, 8> tasks;
  llvm::SmallVector<NodeId, 8> values;
  auto markType = [&](NodeId id, TypeNodeKind kind) {
    Tree.getNode(id).Flags = static_cast<uint16_t>(kind);
    return id;
  };
  auto atLimit = [&] {
    return Cursor.isAtEnd() ||
           Cursor.getIndex().getRawEncoding() >= limit.getRawEncoding();
  };
  auto pushPostfix = [&](NodeId type, TokenIndex start) {
    Task task;
    task.Action = Task::Action::Postfix;
    task.Result = type;
    task.Start = start;
    tasks.push_back(task);
  };
  auto pushParse = [&] {
    Task task;
    task.Action = Task::Action::Parse;
    tasks.push_back(task);
  };
  pushParse();

  while (!tasks.empty()) {
    Task task = tasks.pop_back_val();
    switch (task.Action) {
    case Task::Action::Parse: {
      if (atLimit()) {
        TokenIndex here = Cursor.getIndex();
        NodeId type = markType(Tree.addNode(NodeKind::Type, here, here,
                                            static_cast<uint32_t>(Tree.size())),
                               TypeNodeKind::Unknown);
        pushPostfix(type, here);
        break;
      }
      TokenIndex start = Cursor.getIndex();
      if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName)) {
        Cursor.advance();
        NodeId type =
            markType(Tree.addNode(NodeKind::Type, start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     TypeNodeKind::Named);
        pushPostfix(type, start);
        break;
      }
      if (Cursor.at(TokenKind::Identifier)) {
        std::string word = Cursor.spelling().str();
        Cursor.advance();
        if (word == "ptr" && Cursor.atKeyword("addrspace")) {
          Cursor.advance();
          if (Cursor.consume(TokenKind::LParen)) {
            while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen))
              Cursor.advance();
            Cursor.consume(TokenKind::RParen);
          }
        } else if (word == "target" && Cursor.at(TokenKind::LParen)) {
          Cursor.advance();
          while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen))
            Cursor.advance();
          Cursor.consume(TokenKind::RParen);
        }
        TypeNodeKind kind = TypeNodeKind::Named;
        if (word == "void")
          kind = TypeNodeKind::Void;
        else if (word == "ptr")
          kind = TypeNodeKind::Pointer;
        else if (word == "target" || word == "str" || word == "list")
          kind = TypeNodeKind::TargetExt;
        else if (llvm::StringRef(word).starts_with("i") && word.size() > 1 &&
                 llvm::all_of(llvm::StringRef(word).drop_front(),
                              [](char c) { return c >= '0' && c <= '9'; }))
          kind = TypeNodeKind::Integer;
        else if (word == "half" || word == "bfloat" || word == "float" ||
                 word == "double" || word == "x86_fp80" || word == "fp128" ||
                 word == "ppc_fp128")
          kind = TypeNodeKind::Float;
        if (word == "list" && Cursor.at(TokenKind::Less)) {
          unsigned depth = 0;
          TokenIndex close = Cursor.getIndex();
          while (!Cursor.isAtEnd()) {
            TokenKind tokenKind = Cursor.peek().Kind;
            if (tokenKind == TokenKind::Less)
              ++depth;
            else if (tokenKind == TokenKind::Greater) {
              if (--depth == 0) {
                close = Cursor.getIndex();
                Cursor.advance();
                break;
              }
            }
            Cursor.advance();
          }
          NodeId type =
              markType(Tree.addNode(NodeKind::Type, start, close,
                                    static_cast<uint32_t>(Tree.size())),
                       TypeNodeKind::TargetExt);
          pushPostfix(type, start);
          break;
        }
        NodeId type =
            markType(Tree.addNode(NodeKind::Type, start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     kind);
        pushPostfix(type, start);
        break;
      }
      if (Cursor.at(TokenKind::LBracket)) {
        Cursor.advance();
        TokenIndex countStart = Cursor.getIndex();
        while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RBracket) &&
               !Cursor.atKeyword("x"))
          Cursor.advance();
        TokenIndex countEnd = Cursor.previousIndex();
        NodeId count;
        if (countStart.getRawEncoding() <= countEnd.getRawEncoding()) {
          count = Tree.addNode(NodeKind::Constant, countStart, countEnd,
                               static_cast<uint32_t>(Tree.size()));
        }
        Cursor.consumeKeyword("x");
        Task end;
        end.Action = Task::Action::ArrayEnd;
        end.Start = start;
        end.FirstChild = count.isValid() ? count.getRawEncoding() : Tree.size();
        end.Count = count;
        tasks.push_back(end);
        pushParse();
        break;
      }
      if (Cursor.at(TokenKind::LBrace)) {
        Cursor.advance();
        Task end;
        end.Action = Task::Action::ListEnd;
        end.Start = start;
        end.FirstChild = static_cast<uint32_t>(Tree.size());
        end.Close = TokenKind::RBrace;
        if (Cursor.at(TokenKind::RBrace)) {
          tasks.push_back(end);
        } else {
          Task next;
          next.Action = Task::Action::ListNext;
          next.Start = start;
          next.FirstChild = end.FirstChild;
          next.Close = TokenKind::RBrace;
          tasks.push_back(next);
          pushParse();
        }
        break;
      }
      if (Cursor.at(TokenKind::Less)) {
        Cursor.advance();
        if (Cursor.at(TokenKind::LBrace)) {
          Cursor.advance();
          Task end;
          end.Action = Task::Action::ListEnd;
          end.Start = start;
          end.FirstChild = static_cast<uint32_t>(Tree.size());
          end.Close = TokenKind::RBrace;
          end.Packed = true;
          if (Cursor.at(TokenKind::RBrace)) {
            tasks.push_back(end);
          } else {
            Task next;
            next.Action = Task::Action::ListNext;
            next.Start = start;
            next.FirstChild = end.FirstChild;
            next.Close = TokenKind::RBrace;
            next.Packed = true;
            tasks.push_back(next);
            pushParse();
          }
          break;
        }
        bool vscale = Cursor.consumeKeyword("vscale");
        if (vscale)
          Cursor.consumeKeyword("x");
        while (!Cursor.isAtEnd() && !Cursor.atKeyword("x") &&
               !Cursor.at(TokenKind::Greater))
          Cursor.advance();
        Cursor.consumeKeyword("x");
        Task end;
        end.Action = Task::Action::VectorEnd;
        end.Start = start;
        end.FirstChild = static_cast<uint32_t>(Tree.size());
        end.Packed = vscale;
        tasks.push_back(end);
        pushParse();
        break;
      }
      Cursor.advance();
      NodeId type = Tree.addNode(NodeKind::Type, start, Cursor.previousIndex(),
                                 static_cast<uint32_t>(Tree.size()));
      pushPostfix(type, start);
      break;
    }
    case Task::Action::Postfix: {
      if (!atLimit() && Cursor.at(TokenKind::LParen) &&
          (Cursor.peek(1).Kind == TokenKind::RParen ||
           Cursor.peek(1).Kind == TokenKind::Ellipsis ||
           isTypeStartToken(Cursor.peekIndex(1)))) {
        Cursor.advance();
        Task end;
        end.Action = Task::Action::FunctionEnd;
        end.Start = task.Start;
        end.Result = task.Result;
        end.FirstChild = static_cast<uint32_t>(Tree.size());
        end.ValueBase = values.size();
        tasks.push_back(end);
        Task next;
        next.Action = Task::Action::FunctionNext;
        next.Start = task.Start;
        next.Result = task.Result;
        next.FirstChild = end.FirstChild;
        next.ValueBase = end.ValueBase;
        tasks.push_back(next);
        break;
      }
      values.push_back(task.Result);
      break;
    }
    case Task::Action::ArrayEnd: {
      Cursor.consume(TokenKind::RBracket);
      TokenIndex end = Cursor.previousIndex();
      NodeId type = markType(
          Tree.addNode(NodeKind::Type, task.Start, end, task.FirstChild),
          TypeNodeKind::Array);
      pushPostfix(type, task.Start);
      break;
    }
    case Task::Action::ListNext: {
      if (Cursor.consume(TokenKind::Comma)) {
        tasks.push_back(task);
        pushParse();
      } else {
        Task end;
        end.Action = Task::Action::ListEnd;
        end.Start = task.Start;
        end.FirstChild = task.FirstChild;
        end.Close = task.Close;
        end.Packed = task.Packed;
        tasks.push_back(end);
      }
      break;
    }
    case Task::Action::ListEnd: {
      Cursor.consume(task.Close);
      if (task.Packed)
        Cursor.consume(TokenKind::Greater);
      (void)Tree.addNode(NodeKind::TypeList, task.Start, Cursor.previousIndex(),
                         task.FirstChild);
      NodeId type =
          markType(Tree.addNode(NodeKind::Type, task.Start,
                                Cursor.previousIndex(), task.FirstChild),
                   TypeNodeKind::Struct);
      pushPostfix(type, task.Start);
      break;
    }
    case Task::Action::VectorEnd: {
      Cursor.consume(TokenKind::Greater);
      NodeId type =
          markType(Tree.addNode(NodeKind::Type, task.Start,
                                Cursor.previousIndex(), task.FirstChild),
                   static_cast<TypeNodeKind>(
                       static_cast<uint16_t>(TypeNodeKind::Vector) |
                       (task.Packed ? 0x100 : 0)));
      pushPostfix(type, task.Start);
      break;
    }
    case Task::Action::FunctionNext: {
      auto pushEnd = [&] {
        Task end;
        end.Action = Task::Action::FunctionEnd;
        end.Start = task.Start;
        end.Result = task.Result;
        end.FirstChild = task.FirstChild;
        end.ValueBase = task.ValueBase;
        tasks.push_back(end);
      };
      if (Cursor.consume(TokenKind::Ellipsis)) {
        pushEnd();
        break;
      }
      if (Cursor.at(TokenKind::RParen)) {
        pushEnd();
        break;
      }
      if (Cursor.consume(TokenKind::Comma)) {
        if (Cursor.consume(TokenKind::Ellipsis)) {
          pushEnd();
          break;
        }
        tasks.push_back(task);
        pushParse();
        break;
      }
      if (isTypeStartToken(Cursor.getIndex())) {
        tasks.push_back(task);
        pushParse();
        break;
      }
      pushEnd();
      break;
    }
    case Task::Action::FunctionEnd: {
      Cursor.consume(TokenKind::RParen);
      while (values.size() > task.ValueBase)
        (void)values.pop_back_val();
      NodeId list = Tree.addNode(NodeKind::TypeList, task.Start,
                                 Cursor.previousIndex(), task.FirstChild);
      NodeId function = markType(Tree.addNode(NodeKind::Type, task.Start,
                                              Cursor.previousIndex(),
                                              task.Result.getRawEncoding()),
                                 TypeNodeKind::Function);
      (void)list;
      values.push_back(function);
      break;
    }
    }
  }
  return values.empty() ? NodeId() : values.back();
}

void ParserImpl::parseComdat() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = findEndOfLine(start);
  Cursor.advancePast(end);
  addItem(NodeKind::Comdat, start, end);
}

void ParserImpl::parseAttributeGroup() {
  TokenIndex start = Cursor.getIndex();
  Cursor.advance();
  if (Cursor.at(TokenKind::AttrGroup))
    Cursor.advance();
  if (Cursor.consume(TokenKind::Equal) && Cursor.at(TokenKind::LBrace)) {
    TokenIndex end =
        findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
    Cursor.advancePast(end);
    addItem(NodeKind::AttributeGroup, start, end);
    return;
  }
  diagnoseExpected("{");
  skipToNextItem();
}

void ParserImpl::parseMetadataItem() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = findEndOfLine(start);
  llvm::StringRef name = Tokens.getSpelling(start);
  bool numeric = name.size() > 1 && llvm::all_of(name.drop_front(), [](char c) {
                   return c >= '0' && c <= '9';
                 });
  Cursor.advancePast(end);
  addItem(numeric ? NodeKind::MetadataDefinition : NodeKind::NamedMetadata,
          start, end);
}

void ParserImpl::parseGlobalItem() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = findEndOfLine(start);
  NodeKind kind = NodeKind::Global;
  TokenIndex typeStart;
  for (uint32_t i = start.getRawEncoding(); i < end.getRawEncoding(); ++i) {
    llvm::StringRef spelling = Tokens.getSpelling(TokenIndex(i));
    if (spelling == "alias") {
      kind = NodeKind::Alias;
      typeStart = TokenIndex(i + 1);
      break;
    }
    if (spelling == "ifunc") {
      kind = NodeKind::IFunc;
      typeStart = TokenIndex(i + 1);
      break;
    }
    if (spelling == "global" || spelling == "constant") {
      typeStart = TokenIndex(i + 1);
      break;
    }
  }
  uint32_t firstChild = static_cast<uint32_t>(Tree.size());
  if (typeStart.isValid() &&
      typeStart.getRawEncoding() <= end.getRawEncoding()) {
    Cursor.advanceTo(typeStart);
    parseTypeNode(TokenIndex(end.getRawEncoding() + 1));
  }
  Cursor.advancePast(end);
  addItemWithChildren(kind, start, end, firstChild);
}

void ParserImpl::parseSimpleItem(NodeKind kind) {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = kind == NodeKind::MetaStaticAssert
                       ? findEndOfLine(start, false)
                       : findEndOfLine(start);
  Cursor.advancePast(end);
  addItem(kind, start, end);
}

void ParserImpl::parseDeclaration(bool isDefinition) {
  TokenIndex start = Cursor.getIndex();
  Cursor.advance(); // define or declare

  TokenIndex end = findEndOfLine(start);
  TokenIndex nameIndex = findFirstOf(TokenKind::GlobalName, start);
  if (nameIndex.getRawEncoding() > end.getRawEncoding())
    nameIndex = start;
  TokenIndex bodyOpen;
  TokenIndex headerEnd = end;
  if (isDefinition) {
    TokenIndex search = nameIndex;
    TokenIndex params = findFirstOf(TokenKind::LParen, search);
    if (Tokens.getToken(params).Kind == TokenKind::LParen) {
      TokenIndex paramsEnd =
          findMatching(TokenKind::LParen, TokenKind::RParen, params);
      search = TokenIndex(paramsEnd.getRawEncoding() + 1);
    }
    bodyOpen = findFirstOf(TokenKind::LBrace, search);
    if (Tokens.getToken(bodyOpen).Kind == TokenKind::LBrace) {
      headerEnd = TokenIndex(bodyOpen.getRawEncoding() - 1);
    }
  }
  uint32_t firstChild = static_cast<uint32_t>(Tree.size());
  if (nameIndex.isValid() && nameIndex != start)
    parseFunctionHeaderNodes(start, nameIndex, headerEnd);

  if (!isDefinition) {
    Cursor.advancePast(end);
    addItemWithChildren(NodeKind::FunctionDecl, start, end, firstChild);
    return;
  }
  if (!Cursor.getTokens().getToken(bodyOpen).is(TokenKind::LBrace)) {
    TokenIndex end = findEndOfLine(start);
    Cursor.advancePast(end);
    addItem(NodeKind::FunctionDefinition, start, end);
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(start), {"{", "end of line"});
    return;
  }

  TokenIndex bodyEnd =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, bodyOpen);
  TokenIndex blockStart = TokenIndex(bodyOpen.getRawEncoding() + 1);
  TokenIndex blockLabel;
  uint32_t blockFirstChild = firstChild;
  bool inBlock = false;

  TokenCursor body(Tokens, blockStart);
  TokenIndex pendingAttributes;
  while (!body.isAtEnd() && body.getIndex() < bodyEnd) {
    if (const MacroInsertion *insertion = insertionAt(body.getIndex());
        insertion && insertion->FunctionBody &&
        spliceFunctionBody(*insertion, inBlock, blockLabel, blockStart,
                           blockFirstChild)) {
      body.advancePast(TokenIndex(insertion->TokenEnd));
      continue;
    }

    bool isLabel = body.getIndex().getRawEncoding() + 1 < Tokens.size() &&
                   (body.peek().Kind == TokenKind::Identifier ||
                    body.peek().Kind == TokenKind::String ||
                    body.peek().Kind == TokenKind::Integer ||
                    body.peek().Kind == TokenKind::LocalName) &&
                   body.peek(1).Kind == TokenKind::Colon;
    if (isLabel) {
      if (inBlock) {
        TokenIndex previous = body.previousIndex();
        if (previous < blockStart)
          previous = blockStart;
        Tree.addNode(NodeKind::BasicBlock, blockLabel, previous,
                     blockFirstChild);
      }
      blockLabel = body.getIndex();
      blockStart = body.getIndex();
      blockFirstChild = static_cast<uint32_t>(Tree.size());
      inBlock = true;
      pendingAttributes = TokenIndex();
      body.advance(2);
      continue;
    }

    if (body.at(TokenKind::RBrace))
      break;

    TokenIndex instructionStart = body.getIndex();
    uint32_t instructionLine = lineOf(instructionStart);
    TokenIndex instructionEnd = instructionStart;
    unsigned depth = 0;
    while (!body.isAtEnd() && body.getIndex() < bodyEnd) {
      TokenKind kind = body.peek().Kind;
      if (kind == TokenKind::RBrace &&
          (depth == 0 || body.getIndex() == bodyEnd))
        break;
      if (depth == 0 && body.getIndex() != instructionStart &&
          lineOf(body.getIndex()) > instructionLine)
        break;
      if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
          kind == TokenKind::LBrace || kind == TokenKind::Less) {
        ++depth;
      } else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
                 kind == TokenKind::RBrace || kind == TokenKind::Greater) {
        if (depth != 0)
          --depth;
      }
      instructionEnd = body.getIndex();
      body.advance();
    }
    if (depth != 0) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(instructionStart),
                         {")", Tokens.getSpelling(instructionEnd).str()});
    }
    if (instructionEnd < instructionStart)
      instructionEnd = instructionStart;
    if (Tokens.getToken(instructionStart).Kind == TokenKind::Hash) {
      bool onlyAttributes = true;
      TokenIndex scan = instructionStart;
      while (scan.getRawEncoding() <= instructionEnd.getRawEncoding()) {
        if (!Tokens.getToken(scan).is(TokenKind::Hash) ||
            scan.getRawEncoding() + 1 > instructionEnd.getRawEncoding() ||
            !Tokens.getToken(TokenIndex(scan.getRawEncoding() + 1))
                 .is(TokenKind::LBracket)) {
          onlyAttributes = false;
          break;
        }
        TokenIndex close =
            findMatching(TokenKind::LBracket, TokenKind::RBracket,
                         TokenIndex(scan.getRawEncoding() + 1));
        if (close.getRawEncoding() > instructionEnd.getRawEncoding()) {
          onlyAttributes = false;
          break;
        }
        scan = TokenIndex(close.getRawEncoding() + 1);
      }
      if (onlyAttributes) {
        if (!pendingAttributes.isValid())
          pendingAttributes = instructionStart;
        continue;
      }
    }
    if (pendingAttributes.isValid()) {
      instructionLine = lineOf(pendingAttributes);
      instructionStart = pendingAttributes;
      pendingAttributes = TokenIndex();
    }
    NodeKind kind = isTerminator(instructionStart, instructionEnd)
                        ? NodeKind::Terminator
                        : NodeKind::Instruction;
    uint32_t firstChild = static_cast<uint32_t>(Tree.size());
    parseInstructionTypes(instructionStart, instructionEnd);
    parseInstructionOperands(instructionStart, instructionEnd);
    parseAttributeRange(instructionStart, instructionEnd, true);
    Tree.addNode(kind, instructionStart, instructionEnd, firstChild);
  }

  if (inBlock) {
    TokenIndex previous = bodyEnd.getRawEncoding() == 0
                              ? bodyEnd
                              : TokenIndex(bodyEnd.getRawEncoding() - 1);
    if (previous < blockLabel)
      previous = blockLabel;
    Tree.addNode(NodeKind::BasicBlock, blockLabel, previous, blockFirstChild);
  }

  Cursor.advancePast(bodyEnd);
  addItemWithChildren(NodeKind::FunctionDefinition, start, bodyEnd, firstChild);
}

bool ParserImpl::isTerminator(TokenIndex start, TokenIndex end) const {
  TokenIndex first = start;
  while (first.getRawEncoding() + 1 <= end.getRawEncoding() &&
         Tokens.getToken(first).is(TokenKind::Hash) &&
         Tokens.getToken(TokenIndex(first.getRawEncoding() + 1))
             .is(TokenKind::LBracket)) {
    TokenIndex close = findMatching(TokenKind::LBracket, TokenKind::RBracket,
                                    TokenIndex(first.getRawEncoding() + 1));
    if (close.getRawEncoding() > end.getRawEncoding())
      return false;
    first = TokenIndex(close.getRawEncoding() + 1);
  }
  if (Tokens.getToken(first).Kind == TokenKind::LocalName &&
      first.getRawEncoding() + 1 <= end.getRawEncoding() &&
      Tokens.getToken(TokenIndex(first.getRawEncoding() + 1)).Kind ==
          TokenKind::Equal)
    first = TokenIndex(first.getRawEncoding() + 2);
  if (first.getRawEncoding() > end.getRawEncoding())
    return false;
  return llvm::StringSwitch<bool>(Tokens.getSpelling(first))
      .Cases({"ret", "br", "switch"}, true)
      .Cases({"indirectbr", "invoke", "callbr"}, true)
      .Cases({"resume", "unreachable", "cleanupret"}, true)
      .Cases({"catchret", "catchswitch"}, true)
      .Default(false);
}

const MacroInsertion *
ParserImpl::insertionAt(TokenIndex index, const MacroInsertion *exclude) const {
  auto it = Insertions.find(index.getRawEncoding());
  if (it == Insertions.end())
    return nullptr;
  const MacroInsertion *best = nullptr;
  for (const MacroInsertion *candidate : it->second) {
    if (candidate == exclude)
      continue;
    if (exclude && (candidate->TokenStart < exclude->TokenStart ||
                    candidate->TokenEnd > exclude->TokenEnd))
      continue;
    if (!best || candidate->TokenEnd > best->TokenEnd)
      best = candidate;
  }
  return best;
}

llvm::SmallVector<const MacroInsertion *, 2>
ParserImpl::nestedInsertions(const MacroInsertion &outer, uint32_t begin,
                             uint32_t end) const {
  llvm::SmallVector<const MacroInsertion *, 2> candidates;
  for (const auto &entry : Insertions) {
    uint32_t start = entry.first;
    if (start < begin || start >= end)
      continue;
    for (const MacroInsertion *candidate : entry.second) {
      if (candidate == &outer || !candidate->FunctionBody || !candidate->Parsed)
        continue;
      if (candidate->TokenStart < outer.TokenStart ||
          candidate->TokenEnd > outer.TokenEnd || candidate->TokenEnd >= end)
        continue;
      candidates.push_back(candidate);
    }
  }
  llvm::sort(candidates,
             [](const MacroInsertion *lhs, const MacroInsertion *rhs) {
               if (lhs->TokenStart != rhs->TokenStart)
                 return lhs->TokenStart < rhs->TokenStart;
               return lhs->TokenEnd > rhs->TokenEnd;
             });
  llvm::SmallVector<const MacroInsertion *, 2> result;
  for (const MacroInsertion *candidate : candidates) {
    bool contained = false;
    for (const MacroInsertion *selected : result)
      if (candidate->TokenStart >= selected->TokenStart &&
          candidate->TokenEnd <= selected->TokenEnd) {
        contained = true;
        break;
      }
    if (!contained)
      result.push_back(candidate);
  }
  return result;
}

TokenIndex ParserImpl::mapInsertionToken(const MacroInsertion &insertion,
                                         TokenIndex token) const {
  uint32_t index = token.getRawEncoding();
  if (index >= insertion.ParsedToFinal.size())
    return token;
  uint32_t mapped = insertion.ParsedToFinal[index];
  if (mapped == TokenIndex::InvalidIndex)
    return token;
  return TokenIndex(mapped);
}

bool ParserImpl::spliceFunctionBody(const MacroInsertion &insertion,
                                    bool &inBlock, TokenIndex &blockLabel,
                                    TokenIndex &blockStart,
                                    uint32_t &blockFirstChild) {
  if (!insertion.Parsed || !inBlock)
    return false;
  NodeId function;
  for (NodeId item : insertion.Parsed->Items) {
    if (insertion.Parsed->Tree.getNodeKind(item) ==
        NodeKind::FunctionDefinition) {
      function = item;
      break;
    }
  }
  if (!function.isValid())
    return false;
  ChildRange blocks = insertion.Parsed->Tree.children(function);
  llvm::SmallVector<NodeId, 0> bodyBlocks;
  for (NodeId block : blocks.Children) {
    NodeKind kind = insertion.Parsed->Tree.getNodeKind(block);
    if (kind == NodeKind::BasicBlock) {
      bodyBlocks.push_back(block);
      continue;
    }
    if (kind == NodeKind::Type || kind == NodeKind::ParameterList ||
        kind == NodeKind::Parameter || kind == NodeKind::Attribute ||
        kind == NodeKind::AttributeList || kind == NodeKind::Metadata ||
        kind == NodeKind::MetadataAttachment)
      continue;
    return false;
  }
  if (bodyBlocks.empty())
    return false;
  for (NodeId block : bodyBlocks) {
    for (NodeId instruction : insertion.Parsed->Tree.children(block)) {
      NodeKind kind = insertion.Parsed->Tree.getNodeKind(instruction);
      if (kind != NodeKind::Instruction && kind != NodeKind::Terminator)
        return false;
      for (NodeId child : insertion.Parsed->Tree.children(instruction)) {
        NodeKind childKind = insertion.Parsed->Tree.getNodeKind(child);
        if (childKind != NodeKind::Type && childKind != NodeKind::Operand &&
            childKind != NodeKind::OperandList &&
            childKind != NodeKind::AttributeList &&
            childKind != NodeKind::Attribute &&
            childKind != NodeKind::MetadataAttachment &&
            childKind != NodeKind::OperandBundle &&
            childKind != NodeKind::BlockList && childKind != NodeKind::Metadata)
          return false;
      }
    }
  }
  auto mapToken = [&](TokenIndex token) {
    return mapInsertionToken(insertion, token);
  };
  for (size_t blockIndex = 1; blockIndex < bodyBlocks.size(); ++blockIndex) {
    TokenIndex label =
        insertion.Parsed->Tree.getTokenIndex(bodyBlocks[blockIndex]);
    uint32_t raw = label.getRawEncoding();
    if (raw >= insertion.ParsedToFinal.size() ||
        insertion.ParsedToFinal[raw] == TokenIndex::InvalidIndex)
      return false;
  }

  for (size_t blockIndex = 0; blockIndex < bodyBlocks.size(); ++blockIndex) {
    if (blockIndex != 0) {
      TokenIndex label =
          insertion.Parsed->Tree.getTokenIndex(bodyBlocks[blockIndex]);
      label = mapInsertionToken(insertion, label);
      TokenIndex previous = label.getRawEncoding() > blockStart.getRawEncoding()
                                ? TokenIndex(label.getRawEncoding() - 1)
                                : blockLabel;
      if (previous < blockLabel)
        previous = blockLabel;
      Tree.addNode(NodeKind::BasicBlock, blockLabel, previous, blockFirstChild);
      blockLabel = label;
      blockStart = label;
      blockFirstChild = static_cast<uint32_t>(Tree.size());
    }
    ChildRange instructionList =
        insertion.Parsed->Tree.children(bodyBlocks[blockIndex]);
    llvm::ArrayRef<NodeId> instructions = instructionList.Children;
    for (size_t instructionIndex = 0; instructionIndex != instructions.size();
         ++instructionIndex) {
      NodeId instruction = instructions[instructionIndex];
      TokenIndex mappedStart = mapInsertionToken(
          insertion, insertion.Parsed->Tree.getTokenIndex(instruction));
      uint32_t limit =
          instructionIndex + 1 < instructions.size()
              ? mapInsertionToken(insertion,
                                  insertion.Parsed->Tree.getTokenIndex(
                                      instructions[instructionIndex + 1]))
                    .getRawEncoding()
              : insertion.TokenEnd + 1;
      auto nested =
          nestedInsertions(insertion, mappedStart.getRawEncoding(), limit);
      if (!nested.empty() &&
          nested.front()->TokenStart == mappedStart.getRawEncoding()) {
        bool ok = true;
        for (const MacroInsertion *candidate : nested)
          if (!spliceFunctionBody(*candidate, inBlock, blockLabel, blockStart,
                                  blockFirstChild)) {
            ok = false;
            break;
          }
        if (!ok)
          return false;
        continue;
      }
      Tree.appendSubtree(insertion.Parsed->Tree, instruction, mapToken);
    }
  }
  return true;
}

bool ParserImpl::appendFunctionItem(const MacroInsertion &insertion,
                                    NodeId function) {
  if (!insertion.Parsed)
    return false;
  const ParseTree &source = insertion.Parsed->Tree;
  auto mapToken = [&](TokenIndex token) {
    return mapInsertionToken(insertion, token);
  };
  uint32_t firstChild = static_cast<uint32_t>(Tree.size());
  bool inBlock = false;
  TokenIndex blockLabel;
  TokenIndex blockStart;
  uint32_t blockFirstChild = 0;
  auto closeBlock = [&]() {
    if (!inBlock)
      return;
    TokenIndex end = blockLabel;
    if (Tree.size() > blockFirstChild)
      end =
          Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
    Tree.addNode(NodeKind::BasicBlock, blockLabel, end, blockFirstChild);
    inBlock = false;
  };
  for (NodeId child : source.children(function)) {
    NodeKind kind = source.getNodeKind(child);
    if (kind != NodeKind::BasicBlock) {
      Tree.appendSubtree(source, child, mapToken);
      continue;
    }
    closeBlock();
    blockLabel = mapToken(source.getTokenIndex(child));
    blockStart = blockLabel;
    blockFirstChild = static_cast<uint32_t>(Tree.size());
    inBlock = true;
    ChildRange instructionList = source.children(child);
    llvm::ArrayRef<NodeId> instructions = instructionList.Children;
    for (size_t instructionIndex = 0; instructionIndex != instructions.size();
         ++instructionIndex) {
      NodeId instruction = instructions[instructionIndex];
      TokenIndex mappedStart = mapToken(source.getTokenIndex(instruction));
      uint32_t limit = instructionIndex + 1 < instructions.size()
                           ? mapToken(source.getTokenIndex(
                                          instructions[instructionIndex + 1]))
                                 .getRawEncoding()
                           : insertion.TokenEnd + 1;
      auto nested =
          nestedInsertions(insertion, mappedStart.getRawEncoding(), limit);
      if (!nested.empty() &&
          nested.front()->TokenStart == mappedStart.getRawEncoding()) {
        bool ok = true;
        for (const MacroInsertion *candidate : nested)
          if (!spliceFunctionBody(*candidate, inBlock, blockLabel, blockStart,
                                  blockFirstChild)) {
            ok = false;
            break;
          }
        if (!ok)
          return false;
        continue;
      }
      Tree.appendSubtree(source, instruction, mapToken);
    }
  }
  closeBlock();
  TokenIndex start = mapToken(source.getTokenIndex(function));
  TokenIndex end = start;
  if (Tree.size() > firstChild)
    end = Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
  NodeId copy =
      Tree.addNode(NodeKind::FunctionDefinition, start, end, firstChild);
  Items.push_back(copy);
  return true;
}

void ParserImpl::parseMetaBody(NodeKind kind) {
  TokenIndex start = Cursor.getIndex();
  uint32_t index = start.getRawEncoding() + 1;
  while (index < Tokens.size() &&
         Tokens.getToken(TokenIndex(index)).Kind != TokenKind::GlobalName)
    ++index;
  if (index < Tokens.size())
    ++index;
  if (index < Tokens.size() &&
      Tokens.getToken(TokenIndex(index)).Kind == TokenKind::Less) {
    index = findMatching(TokenKind::Less, TokenKind::Greater, TokenIndex(index))
                .getRawEncoding() +
            1;
  }
  if (index < Tokens.size() &&
      Tokens.getToken(TokenIndex(index)).Kind == TokenKind::LParen) {
    index =
        findMatching(TokenKind::LParen, TokenKind::RParen, TokenIndex(index))
            .getRawEncoding() +
        1;
  }
  TokenIndex open;
  while (index < Tokens.size()) {
    TokenKind tokenKind = Tokens.getToken(TokenIndex(index)).Kind;
    if (tokenKind == TokenKind::LBrace) {
      open = TokenIndex(index);
      break;
    }
    if (tokenKind == TokenKind::Eof || tokenKind == TokenKind::RBrace)
      break;
    ++index;
  }
  if (!open.isValid() || !Tokens.getToken(open).is(TokenKind::LBrace)) {
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(start), {"{", "end of file"});
    skipToNextItem();
    return;
  }
  TokenIndex close = findMatching(TokenKind::LBrace, TokenKind::RBrace, open);
  Cursor.advancePast(close);
  addItem(kind, start, close);
}

void ParserImpl::parseMetaIf() {
  TokenIndex start = Cursor.getIndex();
  Cursor.advance(2);
  TokenIndex open = findFirstOf(TokenKind::LBrace, start);
  if (!Tokens.getToken(open).is(TokenKind::LBrace)) {
    diagnoseExpected("{");
    skipToNextItem();
    return;
  }
  TokenIndex end = findMatching(TokenKind::LBrace, TokenKind::RBrace, open);
  Cursor.advancePast(end);
  if (Cursor.atKeyword("else")) {
    Cursor.advance();
    if (Cursor.at(TokenKind::LBrace)) {
      end =
          findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
      Cursor.advancePast(end);
    }
  }
  addItem(NodeKind::MetaIf, start, end);
}

void ParserImpl::parseCfgGroup() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
  Cursor.advancePast(end);
  addItem(NodeKind::MetaCfgGroup, start, end);
}

ParsedFile ParserImpl::parse() {
  while (!Cursor.isAtEnd()) {
    TokenIndex attributeStart = Cursor.getIndex();
    bool hadAttributes = false;
    while (Cursor.at(TokenKind::Hash) &&
           Cursor.peek(1).Kind == TokenKind::LBracket) {
      hadAttributes = true;
      Cursor.advance(2);
      TokenIndex close = findMatching(TokenKind::LBracket, TokenKind::RBracket,
                                      Cursor.previousIndex());
      Cursor.advancePast(close);
    }
    if (hadAttributes && Cursor.at(TokenKind::LBrace)) {
      parseCfgGroup();
      continue;
    }

    if (const MacroInsertion *insertion = insertionAt(Cursor.getIndex());
        insertion && !insertion->FunctionBody && insertion->Parsed) {
      auto mapToken = [&](TokenIndex token) {
        return mapInsertionToken(*insertion, token);
      };
      for (NodeId item : insertion->Parsed->Items) {
        if (insertion->Parsed->Tree.getNodeKind(item) ==
            NodeKind::FunctionDefinition) {
          if (!appendFunctionItem(*insertion, item))
            return ParsedFile{std::move(Tokens), std::move(Tree),
                              std::move(Items)};
          continue;
        }
        NodeId copied =
            Tree.appendSubtree(insertion->Parsed->Tree, item, mapToken);
        if (copied.isValid())
          Items.push_back(copied);
      }
      Cursor.advancePast(TokenIndex(insertion->TokenEnd));
      continue;
    }

    TokenIndex start = Cursor.getIndex();
    if (Cursor.isAtEnd())
      break;

    if (Cursor.atKeyword("target") || Cursor.atKeyword("source_filename") ||
        Cursor.atKeyword("uselistorder") ||
        Cursor.atKeyword("uselistorder_bb")) {
      diagnoseRejected(Cursor.getIndex());
      TokenIndex end = findEndOfLine(Cursor.getIndex());
      Cursor.advancePast(end);
      Tree.addNode(NodeKind::ModuleItem, attributeStart, end,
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
    if (Cursor.getIndex() == start)
      Cursor.advance();
  }

  Tree.addNode(NodeKind::File, TokenIndex(0), Tokens.getEofIndex(), 0);
  return ParsedFile{std::move(Tokens), std::move(Tree), std::move(Items)};
}

} // namespace

ParsedFile Parser::parse(SourceManager &sourceManager, FileID file,
                         DiagnosticEngine &diagnostics) {
  TokenizedBuffer tokens = Lexer::tokenize(sourceManager, file, diagnostics);
  return parseTokens(sourceManager, std::move(tokens), diagnostics);
}

ParsedFile Parser::parseTokens(SourceManager &sourceManager,
                               TokenizedBuffer tokens,
                               DiagnosticEngine &diagnostics,
                               llvm::ArrayRef<MacroInsertion> insertions) {
  ParserImpl parser(sourceManager, std::move(tokens), diagnostics, insertions);
  return parser.parse();
}

} // namespace pllvm
