// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SYNTAX_TOKENKINDS_H
#define PLLVM_SYNTAX_TOKENKINDS_H

#include "llvm/ADT/StringRef.h"

#include <cstdint>

namespace pllvm {

enum class TokenKind : uint8_t {
  Eof,
  Identifier,
  LocalName,
  GlobalName,
  MetadataName,
  MetaName,
  AttrGroup,
  Integer,
  Float,
  String,
  CString,

  LParen,
  RParen,
  LBrace,
  RBrace,
  LBracket,
  RBracket,
  Less,
  Greater,
  Comma,
  Equal,
  Star,
  Exclaim,
  Hash,
  Percent,
  At,
  Dollar,
  Colon,
  DoubleColon,
  Semicolon,
  Dot,
  Ellipsis,
  Arrow,
  Plus,
  Minus,
  Slash,
  Pipe,
  Question,
  Ampersand,
  Tilde,
  Caret,
  LessEqual,
  GreaterEqual,
  EqualEqual,
  NotEqual,
  LessLess,
  GreaterGreater,
  AmpAmp,
  PipePipe,
  Underscore,
};

llvm::StringRef getTokenKindName(TokenKind kind);

bool isNameToken(TokenKind kind);
bool isLiteralToken(TokenKind kind);
bool isPunctuationToken(TokenKind kind);

} // namespace pllvm

#endif // PLLVM_SYNTAX_TOKENKINDS_H
