// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/ConstantSyntax.h"

#include "llvm/ADT/StringSwitch.h"

namespace pllvm {

namespace {

bool isIntegerTypeName(llvm::StringRef spelling, unsigned &bits) {
  if (!spelling.starts_with("i") || spelling.size() < 2)
    return false;
  uint64_t value = 0;
  if (spelling.drop_front().getAsInteger(10, value) || value == 0)
    return false;
  bits = static_cast<unsigned>(value);
  return true;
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
    unsigned bits = 0;
    return spelling == "void" || spelling == "ptr" || spelling == "label" ||
           spelling == "token" || spelling == "metadata" || spelling == "str" ||
           spelling == "list" || spelling == "target" ||
           isIntegerTypeName(spelling, bits) || isFloatTypeName(spelling);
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

std::unique_ptr<ConstantSyntax> parseTypeAtom(Cursor &cursor) {
  TokenIndex begin = cursor.getIndex();
  if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
      cursor.at(TokenKind::Less)) {
    TokenKind opener = cursor.peek().Kind;
    if (opener == TokenKind::Less && cursor.peek(1).Kind == TokenKind::LBrace) {
      cursor.advance(2);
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
  auto type = std::make_unique<ConstantSyntax>();
  type->SyntaxKind = ConstantSyntax::Kind::Type;
  type->Begin = begin;
  type->End = TokenIndex(cursor.getIndex().getRawEncoding() - 1);
  return type;
}

std::unique_ptr<ConstantSyntax> parseConstant(Cursor &cursor, unsigned depth);

std::unique_ptr<ConstantSyntax> parseAggregate(Cursor &cursor, unsigned depth) {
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
  auto aggregate = std::make_unique<ConstantSyntax>();
  aggregate->SyntaxKind = ConstantSyntax::Kind::Aggregate;
  aggregate->Begin = begin;
  while (!cursor.atEnd() && !cursor.at(closer)) {
    if (isTypeStart(cursor) && cursor.peek().Kind == TokenKind::Identifier) {
      if (auto type = parseTypeAtom(cursor))
        aggregate->Children.push_back(std::move(type));
    }
    auto value = parseConstant(cursor, depth + 1);
    if (!value)
      break;
    aggregate->Children.push_back(std::move(value));
    if (!cursor.consume(TokenKind::Comma))
      break;
  }
  cursor.consume(closer);
  if (packed)
    cursor.consume(TokenKind::Greater);
  aggregate->End = TokenIndex(cursor.getIndex().getRawEncoding() - 1);
  return aggregate;
}

std::unique_ptr<ConstantSyntax> parseExpression(Cursor &cursor,
                                                unsigned depth) {
  TokenIndex begin = cursor.getIndex();
  std::string opcode = cursor.spelling().str();
  cursor.advance();
  if (opcode == "dso_local_equivalent" || opcode == "no_cfi") {
    auto expression = std::make_unique<ConstantSyntax>();
    expression->SyntaxKind = ConstantSyntax::Kind::Expression;
    expression->Begin = begin;
    expression->Opcode = opcode;
    if (auto child = parseConstant(cursor, depth + 1))
      expression->Children.push_back(std::move(child));
    expression->End = TokenIndex(cursor.getIndex().getRawEncoding() - 1);
    return expression;
  }
  std::string prefix = opcode;
  while (!cursor.atEnd() && !cursor.at(TokenKind::LParen)) {
    if (cursor.at(TokenKind::Greater) || cursor.at(TokenKind::LBrace) ||
        cursor.at(TokenKind::Comma))
      break;
    prefix += " ";
    prefix += cursor.spelling().str();
    cursor.advance();
  }
  if (!cursor.consume(TokenKind::LParen))
    return nullptr;
  auto expression = std::make_unique<ConstantSyntax>();
  expression->SyntaxKind = ConstantSyntax::Kind::Expression;
  expression->Begin = begin;
  expression->Opcode = prefix;
  bool expectType = true;
  while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
    if (expectType && isTypeStart(cursor)) {
      if (auto type = parseTypeAtom(cursor))
        expression->Children.push_back(std::move(type));
      expectType = false;
      if (cursor.consume(TokenKind::Comma))
        expectType = true;
      continue;
    }
    auto value = parseConstant(cursor, depth + 1);
    if (!value)
      break;
    expression->Children.push_back(std::move(value));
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
  expression->End = TokenIndex(cursor.getIndex().getRawEncoding() - 1);
  return expression;
}

std::unique_ptr<ConstantSyntax> parseConstant(Cursor &cursor, unsigned depth) {
  if (depth > 256 || cursor.atEnd())
    return nullptr;
  TokenIndex begin = cursor.getIndex();
  if (cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Plus)) {
    TokenKind sign = cursor.peek().Kind;
    cursor.advance();
    if (!cursor.at(TokenKind::Integer) && !cursor.at(TokenKind::Float))
      return nullptr;
    cursor.advance();
    auto leaf = std::make_unique<ConstantSyntax>();
    leaf->Begin = begin;
    leaf->End = TokenIndex(cursor.getIndex().getRawEncoding() - 1);
    if (sign == TokenKind::Minus)
      leaf->Opcode = "-";
    else
      leaf->Opcode = "+";
    return leaf;
  }
  if (cursor.at(TokenKind::Integer) || cursor.at(TokenKind::Float) ||
      cursor.at(TokenKind::String) || cursor.at(TokenKind::CString) ||
      cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::MetaName) ||
      cursor.at(TokenKind::LocalName)) {
    auto leaf = std::make_unique<ConstantSyntax>();
    leaf->Begin = begin;
    leaf->End = begin;
    cursor.advance();
    return leaf;
  }
  if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
      cursor.at(TokenKind::Less))
    return parseAggregate(cursor, depth);
  if (cursor.at(TokenKind::Identifier)) {
    if (cursor.atKeyword("dso_local_equivalent") || cursor.atKeyword("no_cfi"))
      return parseExpression(cursor, depth);
    if (cursor.atKeyword("blockaddress")) {
      cursor.advance();
      if (cursor.at(TokenKind::LParen))
        skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
      auto leaf = std::make_unique<ConstantSyntax>();
      leaf->Begin = begin;
      leaf->End = TokenIndex(cursor.getIndex().getRawEncoding() - 1);
      return leaf;
    }
    Cursor probe(cursor);
    probe.advance();
    while (!probe.atEnd() && probe.at(TokenKind::Identifier))
      probe.advance();
    if (probe.at(TokenKind::LParen))
      return parseExpression(cursor, depth);
    cursor.advance();
    auto leaf = std::make_unique<ConstantSyntax>();
    leaf->Begin = begin;
    leaf->End = begin;
    return leaf;
  }
  return nullptr;
}

} // namespace

std::unique_ptr<ConstantSyntax>
parseConstantSyntax(const TokenizedBuffer &tokens, TokenIndex begin,
                    TokenIndex end, TokenIndex &next) {
  Cursor cursor(tokens, begin, end);
  auto result = parseConstant(cursor, 0);
  next = cursor.getIndex();
  return result;
}

std::unique_ptr<ConstantSyntax> parseValueSyntax(const TokenizedBuffer &tokens,
                                                 TokenIndex begin,
                                                 TokenIndex end,
                                                 TokenIndex &next) {
  Cursor cursor(tokens, begin, end);
  if (cursor.at(TokenKind::LocalName) || cursor.at(TokenKind::GlobalName) ||
      cursor.at(TokenKind::MetaName)) {
    auto leaf = std::make_unique<ConstantSyntax>();
    leaf->Begin = begin;
    leaf->End = begin;
    cursor.advance();
    next = cursor.getIndex();
    return leaf;
  }
  auto result = parseConstant(cursor, 0);
  next = cursor.getIndex();
  return result;
}

std::unique_ptr<ConstantSyntax> parseTypeSyntax(const TokenizedBuffer &tokens,
                                                TokenIndex begin,
                                                TokenIndex end,
                                                TokenIndex &next) {
  Cursor cursor(tokens, begin, end);
  if (!isTypeStart(cursor)) {
    next = begin;
    return nullptr;
  }
  auto result = parseTypeAtom(cursor);
  next = cursor.getIndex();
  return result;
}

} // namespace pllvm
