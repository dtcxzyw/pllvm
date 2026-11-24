// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/ConstantParser.h"

#include "llvm/ADT/StringSwitch.h"

namespace pllvm {

namespace {

bool isIntegerTypeName(llvm::StringRef spelling) {
  if (!spelling.starts_with("i") || spelling.size() < 2)
    return false;
  uint64_t bits = 0;
  return !spelling.drop_front().getAsInteger(10, bits) && bits != 0;
}

bool isByteTypeName(llvm::StringRef spelling) {
  if (!spelling.starts_with("b") || spelling.size() < 2)
    return false;
  uint64_t bits = 0;
  return !spelling.drop_front().getAsInteger(10, bits) && bits != 0;
}

bool isFloatTypeName(llvm::StringRef spelling) {
  return llvm::StringSwitch<bool>(spelling)
      .Cases({"half", "bfloat", "float", "double", "x86_fp80", "fp128",
              "ppc_fp128"},
             true)
      .Default(false);
}

class Cursor {
public:
  Cursor(const TokenizedBuffer &tokens, TokenIndex begin, TokenIndex end)
      : Tokens(&tokens), Current(begin), End(end) {}

  bool atEnd() const { return Current.getRawEncoding() > End.getRawEncoding(); }
  TokenIndex getIndex() const { return Current; }
  const Token &peek(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return Tokens->getToken(TokenIndex(index));
  }
  llvm::StringRef spelling(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return Tokens->getSpelling(TokenIndex(index));
  }
  bool at(TokenKind kind) const { return peek().Kind == kind; }
  bool atKeyword(llvm::StringRef text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t count) {
    for (size_t i = 0; i != count; ++i)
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

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

bool isTypeStart(const Cursor &cursor) {
  switch (cursor.peek().Kind) {
  case TokenKind::LocalName:
  case TokenKind::MetaName:
  case TokenKind::LBrace:
  case TokenKind::LBracket:
  case TokenKind::Less:
    return true;
  case TokenKind::Identifier: {
    llvm::StringRef spelling = cursor.spelling();
    return spelling == "void" || spelling == "ptr" || spelling == "label" ||
           spelling == "token" || spelling == "metadata" || spelling == "str" ||
           spelling == "list" || spelling == "target" ||
           spelling == "x86_amx" || isIntegerTypeName(spelling) ||
           isByteTypeName(spelling) || isFloatTypeName(spelling);
  }
  default:
    return false;
  }
}

void skipBalanced(Cursor &cursor, TokenKind open, TokenKind close) {
  if (!cursor.at(open))
    return;
  unsigned depth = 0;
  do {
    if (cursor.at(open))
      ++depth;
    else if (cursor.at(close)) {
      if (--depth == 0) {
        cursor.advance();
        return;
      }
    }
    cursor.advance();
  } while (!cursor.atEnd());
}

NodeId addNode(ParseTree &tree, NodeKind kind, TokenIndex begin, TokenIndex end,
               uint32_t firstChild, uint16_t flags) {
  NodeId id = tree.addNode(kind, begin, end, firstChild);
  tree.getNode(id).Flags = flags;
  return id;
}

NodeId parseTypeAtom(ParseTree &tree, Cursor &cursor) {
  TokenIndex begin = cursor.getIndex();
  if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
      cursor.at(TokenKind::Less)) {
    TokenKind opener = cursor.peek().Kind;
    if (opener == TokenKind::Less && cursor.peek(1).Kind == TokenKind::LBrace) {
      // Packed struct type: `<{ ... }>`.  Leave the cursor on the opening
      // brace so skipBalanced consumes the whole brace list.
      cursor.advance();
      skipBalanced(cursor, TokenKind::LBrace, TokenKind::RBrace);
      cursor.consume(TokenKind::Greater);
    } else {
      TokenKind closer = opener == TokenKind::LBrace     ? TokenKind::RBrace
                         : opener == TokenKind::LBracket ? TokenKind::RBracket
                                                         : TokenKind::Greater;
      skipBalanced(cursor, opener, closer);
    }
  } else {
    cursor.advance();
    if (cursor.atKeyword("addrspace")) {
      cursor.advance();
      if (cursor.at(TokenKind::LParen))
        skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
    } else if (cursor.at(TokenKind::LParen)) {
      skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
    }
  }
  return addNode(tree, NodeKind::Type, begin,
                 TokenIndex(cursor.getIndex().getRawEncoding() - 1),
                 static_cast<uint32_t>(tree.size()), 0);
}

NodeId parseConstant(ParseTree &tree, Cursor &cursor, unsigned depth);

NodeId parseAggregate(ParseTree &tree, Cursor &cursor, unsigned depth) {
  TokenIndex begin = cursor.getIndex();
  bool packed = false;
  TokenKind opener = cursor.peek().Kind;
  TokenKind closer = opener == TokenKind::LBrace     ? TokenKind::RBrace
                     : opener == TokenKind::LBracket ? TokenKind::RBracket
                                                     : TokenKind::Greater;
  if (opener == TokenKind::Less && cursor.peek(1).Kind == TokenKind::LBrace) {
    packed = true;
    cursor.advance(2);
    closer = TokenKind::RBrace;
  } else {
    cursor.advance();
  }
  uint32_t firstChild = static_cast<uint32_t>(tree.size());
  while (!cursor.atEnd() && !cursor.at(closer)) {
    // Every element of a canonical LLVM aggregate is written as `type value`.
    // The type can be an identifier (`i32`, `ptr`, `%T`) or an aggregate type
    // (`[N x T]`, `<N x T>`, `{...}`); parse all of them before the value.
    if (isTypeStart(cursor))
      (void)parseTypeAtom(tree, cursor);
    NodeId value = parseConstant(tree, cursor, depth + 1);
    if (!value.isValid())
      break;
    if (!cursor.consume(TokenKind::Comma))
      break;
  }
  cursor.consume(closer);
  if (packed)
    cursor.consume(TokenKind::Greater);
  return addNode(tree, NodeKind::Constant, begin,
                 TokenIndex(cursor.getIndex().getRawEncoding() - 1), firstChild,
                 static_cast<uint16_t>(ConstantNodeKind::Aggregate));
}

NodeId parseExpression(ParseTree &tree, Cursor &cursor, unsigned depth) {
  TokenIndex begin = cursor.getIndex();
  std::string opcode = cursor.spelling().str();
  cursor.advance();
  uint32_t firstChild = static_cast<uint32_t>(tree.size());
  bool hasRange = false;
  NodeId rangeStart;
  NodeId rangeEnd;
  if (opcode == "getelementptr" && cursor.atKeyword("inrange")) {
    cursor.advance();
    if (cursor.consume(TokenKind::LParen)) {
      rangeStart = parseConstant(tree, cursor, depth + 1);
      cursor.consume(TokenKind::Comma);
      rangeEnd = parseConstant(tree, cursor, depth + 1);
      cursor.consume(TokenKind::RParen);
      hasRange = true;
    }
  }
  if (opcode == "dso_local_equivalent" || opcode == "no_cfi") {
    (void)parseConstant(tree, cursor, depth + 1);
    return addNode(tree, NodeKind::Constant, begin,
                   TokenIndex(cursor.getIndex().getRawEncoding() - 1),
                   firstChild,
                   static_cast<uint16_t>(ConstantNodeKind::Expression));
  }
  while (!cursor.atEnd() && !cursor.at(TokenKind::LParen)) {
    if (cursor.at(TokenKind::Greater) || cursor.at(TokenKind::LBrace) ||
        cursor.at(TokenKind::Comma))
      break;
    cursor.advance();
  }
  if (!cursor.consume(TokenKind::LParen))
    return {};
  bool expectType = true;
  while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
    if (expectType && isTypeStart(cursor)) {
      (void)parseTypeAtom(tree, cursor);
      expectType = false;
      if (cursor.consume(TokenKind::Comma))
        expectType = true;
      continue;
    }
    NodeId value = parseConstant(tree, cursor, depth + 1);
    if (!value.isValid())
      break;
    if (cursor.consumeKeyword("to")) {
      expectType = true;
      continue;
    }
    if (cursor.consume(TokenKind::Comma)) {
      expectType = true;
      continue;
    }
    break;
  }
  cursor.consume(TokenKind::RParen);
  uint16_t kind =
      static_cast<uint16_t>(hasRange ? ConstantNodeKind::ExpressionInRange
                                     : ConstantNodeKind::Expression);
  (void)rangeStart;
  (void)rangeEnd;
  return addNode(tree, NodeKind::Constant, begin,
                 TokenIndex(cursor.getIndex().getRawEncoding() - 1), firstChild,
                 kind);
}

NodeId parseConstant(ParseTree &tree, Cursor &cursor, unsigned depth) {
  if (depth > 256 || cursor.atEnd())
    return {};
  TokenIndex begin = cursor.getIndex();
  if (cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Plus)) {
    cursor.advance();
    if (!cursor.at(TokenKind::Integer) && !cursor.at(TokenKind::Float))
      return {};
    cursor.advance();
    return addNode(tree, NodeKind::Constant, begin,
                   TokenIndex(cursor.getIndex().getRawEncoding() - 1),
                   static_cast<uint32_t>(tree.size()), 0);
  }
  if (cursor.at(TokenKind::Integer) || cursor.at(TokenKind::Float) ||
      cursor.at(TokenKind::String) || cursor.at(TokenKind::CString) ||
      cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::MetaName) ||
      cursor.at(TokenKind::LocalName)) {
    cursor.advance();
    return addNode(tree, NodeKind::Constant, begin, begin,
                   static_cast<uint32_t>(tree.size()), 0);
  }
  if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
      cursor.at(TokenKind::Less))
    return parseAggregate(tree, cursor, depth);
  if (cursor.at(TokenKind::Identifier)) {
    if (cursor.atKeyword("dso_local_equivalent") || cursor.atKeyword("no_cfi"))
      return parseExpression(tree, cursor, depth);
    if (cursor.atKeyword("blockaddress")) {
      cursor.advance();
      if (cursor.at(TokenKind::LParen))
        skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
      return addNode(tree, NodeKind::Constant, begin,
                     TokenIndex(cursor.getIndex().getRawEncoding() - 1),
                     static_cast<uint32_t>(tree.size()), 0);
    }
    Cursor probe(cursor);
    probe.advance();
    while (!probe.atEnd() && probe.at(TokenKind::Identifier))
      probe.advance();
    if (probe.at(TokenKind::LParen))
      return parseExpression(tree, cursor, depth);
    cursor.advance();
    return addNode(tree, NodeKind::Constant, begin, begin,
                   static_cast<uint32_t>(tree.size()), 0);
  }
  return {};
}

} // namespace

NodeId parseConstantNode(ParseTree &tree, const TokenizedBuffer &tokens,
                         TokenIndex begin, TokenIndex end, TokenIndex &next) {
  Cursor cursor(tokens, begin, end);
  NodeId result = parseConstant(tree, cursor, 0);
  next = cursor.getIndex();
  return result;
}

NodeId parseValueNode(ParseTree &tree, const TokenizedBuffer &tokens,
                      TokenIndex begin, TokenIndex end, TokenIndex &next) {
  Cursor cursor(tokens, begin, end);
  if (cursor.at(TokenKind::LocalName) || cursor.at(TokenKind::GlobalName) ||
      cursor.at(TokenKind::MetaName)) {
    NodeId result = addNode(tree, NodeKind::Constant, begin, begin,
                            static_cast<uint32_t>(tree.size()), 0);
    cursor.advance();
    next = cursor.getIndex();
    return result;
  }
  NodeId result = parseConstant(tree, cursor, 0);
  next = cursor.getIndex();
  return result;
}

} // namespace pllvm
