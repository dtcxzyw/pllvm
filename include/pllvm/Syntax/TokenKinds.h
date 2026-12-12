// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SYNTAX_TOKENKINDS_H
#define PLLVM_SYNTAX_TOKENKINDS_H

#include "llvm/ADT/StringRef.h"

#include <cstdint>

using namespace llvm;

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

StringRef getTokenKindName(TokenKind Kind);

bool isNameToken(TokenKind Kind);
bool isLiteralToken(TokenKind Kind);
bool isPunctuationToken(TokenKind Kind);

} // namespace pllvm

#endif // PLLVM_SYNTAX_TOKENKINDS_H
