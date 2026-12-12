// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/TokenKinds.h"

#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace pllvm {

StringRef getTokenKindName(TokenKind Kind) {
  switch (Kind) {
#define PLLVM_TOKEN(NAME, SPELLING)                                            \
  case TokenKind::NAME:                                                        \
    return SPELLING;
    PLLVM_TOKEN(Eof, "end of file")
    PLLVM_TOKEN(Identifier, "identifier")
    PLLVM_TOKEN(LocalName, "local name")
    PLLVM_TOKEN(GlobalName, "global name")
    PLLVM_TOKEN(MetadataName, "metadata name")
    PLLVM_TOKEN(MetaName, "meta name")
    PLLVM_TOKEN(AttrGroup, "attribute group")
    PLLVM_TOKEN(Integer, "integer literal")
    PLLVM_TOKEN(Float, "floating-point literal")
    PLLVM_TOKEN(String, "string literal")
    PLLVM_TOKEN(CString, "c string literal")
    PLLVM_TOKEN(LParen, "(")
    PLLVM_TOKEN(RParen, ")")
    PLLVM_TOKEN(LBrace, "{")
    PLLVM_TOKEN(RBrace, "}")
    PLLVM_TOKEN(LBracket, "[")
    PLLVM_TOKEN(RBracket, "]")
    PLLVM_TOKEN(Less, "<")
    PLLVM_TOKEN(Greater, ">")
    PLLVM_TOKEN(Comma, ",")
    PLLVM_TOKEN(Equal, "=")
    PLLVM_TOKEN(Star, "*")
    PLLVM_TOKEN(Exclaim, "!")
    PLLVM_TOKEN(Hash, "#")
    PLLVM_TOKEN(Percent, "%")
    PLLVM_TOKEN(At, "@")
    PLLVM_TOKEN(Dollar, "$")
    PLLVM_TOKEN(Colon, ":")
    PLLVM_TOKEN(DoubleColon, "::")
    PLLVM_TOKEN(Semicolon, ";")
    PLLVM_TOKEN(Dot, ".")
    PLLVM_TOKEN(Ellipsis, "...")
    PLLVM_TOKEN(Arrow, "->")
    PLLVM_TOKEN(Plus, "+")
    PLLVM_TOKEN(Minus, "-")
    PLLVM_TOKEN(Slash, "/")
    PLLVM_TOKEN(Pipe, "|")
    PLLVM_TOKEN(Question, "?")
    PLLVM_TOKEN(Ampersand, "&")
    PLLVM_TOKEN(Tilde, "~")
    PLLVM_TOKEN(Caret, "^")
    PLLVM_TOKEN(LessEqual, "<=")
    PLLVM_TOKEN(GreaterEqual, ">=")
    PLLVM_TOKEN(EqualEqual, "==")
    PLLVM_TOKEN(NotEqual, "!=")
    PLLVM_TOKEN(LessLess, "<<")
    PLLVM_TOKEN(GreaterGreater, ">>")
    PLLVM_TOKEN(AmpAmp, "&&")
    PLLVM_TOKEN(PipePipe, "||")
    PLLVM_TOKEN(Underscore, "_")
#undef PLLVM_TOKEN
  }
  llvm_unreachable("unknown token kind");
}

bool isNameToken(TokenKind Kind) {
  return Kind == TokenKind::Identifier || Kind == TokenKind::LocalName ||
         Kind == TokenKind::GlobalName || Kind == TokenKind::MetadataName ||
         Kind == TokenKind::MetaName || Kind == TokenKind::AttrGroup;
}

bool isLiteralToken(TokenKind Kind) {
  return Kind == TokenKind::Integer || Kind == TokenKind::Float ||
         Kind == TokenKind::String || Kind == TokenKind::CString;
}

bool isPunctuationToken(TokenKind Kind) {
  return !isNameToken(Kind) && !isLiteralToken(Kind) && Kind != TokenKind::Eof;
}

} // namespace pllvm
