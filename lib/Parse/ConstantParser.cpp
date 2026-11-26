// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/ConstantParser.h"

#include "llvm/ADT/StringSwitch.h"

namespace pllvm {

static bool isIntegerTypeName(llvm::StringRef Spelling) {
  if (!Spelling.starts_with("i") || Spelling.size() < 2)
    return false;
  uint64_t Bits = 0;
  return !Spelling.drop_front().getAsInteger(10, Bits) && Bits != 0;
}

static bool isByteTypeName(llvm::StringRef Spelling) {
  if (!Spelling.starts_with("b") || Spelling.size() < 2)
    return false;
  uint64_t Bits = 0;
  return !Spelling.drop_front().getAsInteger(10, Bits) && Bits != 0;
}

static bool isFloatTypeName(llvm::StringRef Spelling) {
  return llvm::StringSwitch<bool>(Spelling)
      .Cases({"half", "bfloat", "float", "double", "x86_fp80", "fp128",
              "ppc_fp128"},
             true)
      .Default(false);
}

namespace {

class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}

  bool atEnd() const { return Current.getRawEncoding() > End.getRawEncoding(); }
  TokenIndex getIndex() const { return Current; }
  const Token &peek(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return eofToken();
    return Tokens->getToken(TokenIndex(Index));
  }
  llvm::StringRef spelling(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return {};
    return Tokens->getSpelling(TokenIndex(Index));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(llvm::StringRef Text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == Text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t Count) {
    for (size_t I = 0; I != Count; ++I)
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

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

} // namespace

static bool isTypeStart(const TokenCursor &Cursor) {
  switch (Cursor.peek().Kind) {
  case TokenKind::LocalName:
  case TokenKind::MetaName:
  case TokenKind::LBrace:
  case TokenKind::LBracket:
  case TokenKind::Less:
    return true;
  case TokenKind::Identifier: {
    llvm::StringRef Spelling = Cursor.spelling();
    return Spelling == "void" || Spelling == "ptr" || Spelling == "label" ||
           Spelling == "token" || Spelling == "metadata" || Spelling == "str" ||
           Spelling == "list" || Spelling == "target" ||
           Spelling == "x86_amx" || isIntegerTypeName(Spelling) ||
           isByteTypeName(Spelling) || isFloatTypeName(Spelling);
  }
  default:
    return false;
  }
}

static void skipBalanced(TokenCursor &Cursor, TokenKind Open, TokenKind Close) {
  if (!Cursor.at(Open))
    return;
  unsigned Depth = 0;
  do {
    if (Cursor.at(Open))
      ++Depth;
    else if (Cursor.at(Close)) {
      if (--Depth == 0) {
        Cursor.advance();
        return;
      }
    }
    Cursor.advance();
  } while (!Cursor.atEnd());
}

static NodeId addNode(ParseTree &Tree, NodeKind Kind, TokenIndex Begin,
                      TokenIndex End, uint32_t FirstChild, uint16_t Flags) {
  NodeId Id = Tree.addNode(Kind, Begin, End, FirstChild);
  Tree.getNode(Id).Flags = Flags;
  return Id;
}

static NodeId parseTypeAtom(ParseTree &Tree, TokenCursor &Cursor) {
  TokenIndex Begin = Cursor.getIndex();
  if (Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::LBracket) ||
      Cursor.at(TokenKind::Less)) {
    TokenKind Opener = Cursor.peek().Kind;
    if (Opener == TokenKind::Less && Cursor.peek(1).Kind == TokenKind::LBrace) {
      // Packed struct type: `<{ ... }>`.  Leave the cursor on the opening
      // brace so skipBalanced consumes the whole brace list.
      Cursor.advance();
      skipBalanced(Cursor, TokenKind::LBrace, TokenKind::RBrace);
      Cursor.consume(TokenKind::Greater);
    } else {
      TokenKind Closer = Opener == TokenKind::LBrace     ? TokenKind::RBrace
                         : Opener == TokenKind::LBracket ? TokenKind::RBracket
                                                         : TokenKind::Greater;
      skipBalanced(Cursor, Opener, Closer);
    }
  } else {
    Cursor.advance();
    if (Cursor.atKeyword("addrspace")) {
      Cursor.advance();
      if (Cursor.at(TokenKind::LParen))
        skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
    } else if (Cursor.at(TokenKind::LParen)) {
      skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
    }
  }
  return addNode(Tree, NodeKind::Type, Begin,
                 TokenIndex(Cursor.getIndex().getRawEncoding() - 1),
                 static_cast<uint32_t>(Tree.size()), 0);
}

static NodeId parseConstant(ParseTree &Tree, TokenCursor &Cursor,
                            unsigned Depth);

static NodeId parseAggregate(ParseTree &Tree, TokenCursor &Cursor,
                             unsigned Depth) {
  TokenIndex Begin = Cursor.getIndex();
  bool Packed = false;
  TokenKind Opener = Cursor.peek().Kind;
  TokenKind Closer = Opener == TokenKind::LBrace     ? TokenKind::RBrace
                     : Opener == TokenKind::LBracket ? TokenKind::RBracket
                                                     : TokenKind::Greater;
  if (Opener == TokenKind::Less && Cursor.peek(1).Kind == TokenKind::LBrace) {
    Packed = true;
    Cursor.advance(2);
    Closer = TokenKind::RBrace;
  } else {
    Cursor.advance();
  }
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  while (!Cursor.atEnd() && !Cursor.at(Closer)) {
    // A named element is `.field = value`. The marker is a child node with the
    // NamedField flag; Sema matches it with the following type/value pair.
    bool AfterNamedField = false;
    if (Cursor.at(TokenKind::Dot)) {
      TokenIndex FieldBegin = Cursor.getIndex();
      Cursor.advance();
      if (Cursor.at(TokenKind::Identifier))
        Cursor.advance();
      Cursor.consume(TokenKind::Equal);
      (void)addNode(Tree, NodeKind::Constant, FieldBegin,
                    TokenIndex(Cursor.getIndex().getRawEncoding() - 1),
                    static_cast<uint32_t>(Tree.size()),
                    static_cast<uint16_t>(ConstantNodeKind::NamedField));
      AfterNamedField = true;
    }
    // Every positional element is written as `type value`. A named element has
    // a known field type, so only a named type (`%T`) or a type keyword can be
    // an explicit prefix; otherwise the token starts the value itself.
    bool ExplicitType =
        AfterNamedField
            ? Cursor.at(TokenKind::LocalName) ||
                  (Cursor.at(TokenKind::Identifier) && isTypeStart(Cursor))
            : isTypeStart(Cursor);
    if (ExplicitType)
      (void)parseTypeAtom(Tree, Cursor);
    NodeId Value = parseConstant(Tree, Cursor, Depth + 1);
    if (!Value.isValid())
      break;
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  Cursor.consume(Closer);
  if (Packed)
    Cursor.consume(TokenKind::Greater);
  return addNode(Tree, NodeKind::Constant, Begin,
                 TokenIndex(Cursor.getIndex().getRawEncoding() - 1), FirstChild,
                 static_cast<uint16_t>(ConstantNodeKind::Aggregate));
}

static NodeId parseExpression(ParseTree &Tree, TokenCursor &Cursor,
                              unsigned Depth) {
  TokenIndex Begin = Cursor.getIndex();
  std::string Opcode = Cursor.spelling().str();
  Cursor.advance();
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  bool HasRange = false;
  NodeId RangeStart;
  NodeId RangeEnd;
  if (Opcode == "getelementptr" && Cursor.atKeyword("inrange")) {
    Cursor.advance();
    if (Cursor.consume(TokenKind::LParen)) {
      RangeStart = parseConstant(Tree, Cursor, Depth + 1);
      Cursor.consume(TokenKind::Comma);
      RangeEnd = parseConstant(Tree, Cursor, Depth + 1);
      Cursor.consume(TokenKind::RParen);
      HasRange = true;
    }
  }
  if (Opcode == "dso_local_equivalent" || Opcode == "no_cfi") {
    (void)parseConstant(Tree, Cursor, Depth + 1);
    return addNode(Tree, NodeKind::Constant, Begin,
                   TokenIndex(Cursor.getIndex().getRawEncoding() - 1),
                   FirstChild,
                   static_cast<uint16_t>(ConstantNodeKind::Expression));
  }
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::LParen)) {
    if (Cursor.at(TokenKind::Greater) || Cursor.at(TokenKind::LBrace) ||
        Cursor.at(TokenKind::Comma))
      break;
    Cursor.advance();
  }
  if (!Cursor.consume(TokenKind::LParen))
    return {};
  bool ExpectType = true;
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
    if (ExpectType && isTypeStart(Cursor)) {
      (void)parseTypeAtom(Tree, Cursor);
      ExpectType = false;
      if (Cursor.consume(TokenKind::Comma))
        ExpectType = true;
      continue;
    }
    NodeId Value = parseConstant(Tree, Cursor, Depth + 1);
    if (!Value.isValid())
      break;
    if (Cursor.consumeKeyword("to")) {
      ExpectType = true;
      continue;
    }
    if (Cursor.consume(TokenKind::Comma)) {
      ExpectType = true;
      continue;
    }
    break;
  }
  Cursor.consume(TokenKind::RParen);
  uint16_t Kind =
      static_cast<uint16_t>(HasRange ? ConstantNodeKind::ExpressionInRange
                                     : ConstantNodeKind::Expression);
  (void)RangeStart;
  (void)RangeEnd;
  return addNode(Tree, NodeKind::Constant, Begin,
                 TokenIndex(Cursor.getIndex().getRawEncoding() - 1), FirstChild,
                 Kind);
}

static NodeId parseConstant(ParseTree &Tree, TokenCursor &Cursor,
                            unsigned Depth) {
  if (Depth > 256 || Cursor.atEnd())
    return {};
  TokenIndex Begin = Cursor.getIndex();
  if (Cursor.at(TokenKind::Minus) || Cursor.at(TokenKind::Plus)) {
    Cursor.advance();
    if (!Cursor.at(TokenKind::Integer) && !Cursor.at(TokenKind::Float))
      return {};
    Cursor.advance();
    return addNode(Tree, NodeKind::Constant, Begin,
                   TokenIndex(Cursor.getIndex().getRawEncoding() - 1),
                   static_cast<uint32_t>(Tree.size()), 0);
  }
  if (Cursor.at(TokenKind::Dot)) {
    Cursor.advance();
    if (Cursor.at(TokenKind::Identifier))
      Cursor.advance();
    return addNode(Tree, NodeKind::Constant, Begin,
                   TokenIndex(Cursor.getIndex().getRawEncoding() - 1),
                   static_cast<uint32_t>(Tree.size()), 0);
  }
  if (Cursor.at(TokenKind::Integer) || Cursor.at(TokenKind::Float) ||
      Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString) ||
      Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::MetaName) ||
      Cursor.at(TokenKind::LocalName)) {
    Cursor.advance();
    return addNode(Tree, NodeKind::Constant, Begin, Begin,
                   static_cast<uint32_t>(Tree.size()), 0);
  }
  if (Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::LBracket) ||
      Cursor.at(TokenKind::Less))
    return parseAggregate(Tree, Cursor, Depth);
  if (Cursor.at(TokenKind::Identifier)) {
    if (Cursor.atKeyword("dso_local_equivalent") || Cursor.atKeyword("no_cfi"))
      return parseExpression(Tree, Cursor, Depth);
    if (Cursor.atKeyword("blockaddress")) {
      Cursor.advance();
      if (Cursor.at(TokenKind::LParen))
        skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
      return addNode(Tree, NodeKind::Constant, Begin,
                     TokenIndex(Cursor.getIndex().getRawEncoding() - 1),
                     static_cast<uint32_t>(Tree.size()), 0);
    }
    TokenCursor Probe(Cursor);
    Probe.advance();
    while (!Probe.atEnd() && Probe.at(TokenKind::Identifier))
      Probe.advance();
    if (Probe.at(TokenKind::LParen))
      return parseExpression(Tree, Cursor, Depth);
    Cursor.advance();
    return addNode(Tree, NodeKind::Constant, Begin, Begin,
                   static_cast<uint32_t>(Tree.size()), 0);
  }
  return {};
}

NodeId parseConstantNode(ParseTree &Tree, const TokenizedBuffer &Tokens,
                         TokenIndex Begin, TokenIndex End, TokenIndex &Next) {
  TokenCursor Cursor(Tokens, Begin, End);
  NodeId Result = parseConstant(Tree, Cursor, 0);
  Next = Cursor.getIndex();
  return Result;
}

NodeId parseValueNode(ParseTree &Tree, const TokenizedBuffer &Tokens,
                      TokenIndex Begin, TokenIndex End, TokenIndex &Next) {
  TokenCursor Cursor(Tokens, Begin, End);
  if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::GlobalName) ||
      Cursor.at(TokenKind::MetaName)) {
    NodeId Result = addNode(Tree, NodeKind::Constant, Begin, Begin,
                            static_cast<uint32_t>(Tree.size()), 0);
    Cursor.advance();
    Next = Cursor.getIndex();
    return Result;
  }
  NodeId Result = parseConstant(Tree, Cursor, 0);
  Next = Cursor.getIndex();
  return Result;
}

} // namespace pllvm
