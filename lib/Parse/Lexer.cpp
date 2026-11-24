// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Lexer.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"

namespace pllvm {

Lexer::Lexer(SourceManager &sourceManager, FileID file,
             DiagnosticEngine &diagnostics)
    : SourceManagerRef(sourceManager), File(file), Diagnostics(diagnostics),
      Buffer(sourceManager.getBuffer(file)) {}

TokenizedBuffer Lexer::tokenize(SourceManager &sourceManager, FileID file,
                                DiagnosticEngine &diagnostics) {
  Lexer lexer(sourceManager, file, diagnostics);
  lexer.run();
  return TokenizedBuffer(sourceManager, file, std::move(lexer.Tokens));
}

bool Lexer::isNameStart(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
         c == '$' || c == '.';
}

bool Lexer::isNameChar(char c) {
  return isNameStart(c) || isDigit(c) || c == '-';
}

bool Lexer::isDigit(char c) { return c >= '0' && c <= '9'; }

bool Lexer::isHexDigit(char c) {
  return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool Lexer::isValidStringEscape(char first, char second) {
  return (first == '\\' && (second == '\\' || second == '"')) ||
         (isHexDigit(first) && isHexDigit(second));
}

void Lexer::emit(TokenKind kind, size_t begin, size_t end) {
  Tokens.push_back(Token{kind, static_cast<uint32_t>(begin),
                         static_cast<uint32_t>(end - begin)});
  Position = end;
}

void Lexer::emitSimple(TokenKind kind) { emit(kind, Position, Position + 1); }

void Lexer::skipWhitespaceAndComments() {
  while (!atEnd()) {
    char c = peek();
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
        c == '\v') {
      ++Position;
      continue;
    }
    if (c == ';') {
      while (!atEnd() && peek() != '\n')
        ++Position;
      continue;
    }
    // LLVM's textual IR also permits C-style block comments, and clang uses
    // them in generated operand annotations such as
    // `@llvm.is.fpclass.f64(..., /* (nan) */ i32 3)`.
    if (c == '/' && peek(1) == '*') {
      Position += 2;
      while (!atEnd() && !(peek() == '*' && peek(1) == '/'))
        ++Position;
      if (atEnd()) {
        Diagnostics.report(DiagnosticID::err_unterminated_comment,
                           SourceManagerRef.getLocation(File, Position));
        break;
      }
      Position += 2;
      continue;
    }
    break;
  }
}

void Lexer::run() {
  while (true) {
    skipWhitespaceAndComments();
    if (atEnd())
      break;
    lexToken();
  }
  Tokens.push_back(
      Token{TokenKind::Eof, static_cast<uint32_t>(Buffer.size()), 0});
}

void Lexer::lexName(TokenKind sigilKind, TokenKind nameKind) {
  size_t begin = Position;
  ++Position;
  if (peek() == '"') {
    // Quoted names include the quotes so that the parser can unescape them.
    ++Position;
    while (!atEnd() && peek() != '"') {
      if (peek() == '\\' && Position + 1 < Buffer.size())
        ++Position;
      ++Position;
    }
    if (atEnd()) {
      Diagnostics.report(DiagnosticID::err_unterminated_string,
                         SourceManagerRef.getLocation(File, begin));
      emit(nameKind, begin, Position);
      return;
    }
    ++Position;
    emit(nameKind, begin, Position);
    return;
  }
  if (Position >= Buffer.size() || !isNameChar(peek())) {
    emit(sigilKind, begin, begin + 1);
    return;
  }
  while (!atEnd() && isNameChar(peek()))
    ++Position;
  emit(nameKind, begin, Position);
}

void Lexer::lexNumber() {
  size_t begin = Position;
  if ((peek() == 'u' || peek() == 's') && peek(1) == '0' &&
      (peek(2) == 'x' || peek(2) == 'X'))
    ++Position;
  if (peek() == '+' || peek() == '-')
    ++Position;

  bool isFloat = false;
  if (peek() == 'f' && peek(1) == '0' && (peek(2) == 'x' || peek(2) == 'X')) {
    // LLVM 24 spells a hexadecimal float/double bit pattern as f0x....
    Position += 3;
    while (isHexDigit(peek()))
      ++Position;
    emit(TokenKind::Float, begin, Position);
    return;
  }
  if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
    Position += 2;
    if ((peek() == 'K' || peek() == 'L' || peek() == 'M' || peek() == 'H' ||
         peek() == 'R') &&
        isHexDigit(peek(1))) {
      isFloat = true;
      ++Position;
    }
    while (isHexDigit(peek()))
      ++Position;
    if (peek() == '.' && peek(1) != '.') {
      isFloat = true;
      ++Position;
      while (isHexDigit(peek()))
        ++Position;
    }
    if (peek() == 'p' || peek() == 'P') {
      isFloat = true;
      ++Position;
      if (peek() == '+' || peek() == '-')
        ++Position;
      while (isDigit(peek()))
        ++Position;
    }
  } else {
    while (isDigit(peek()))
      ++Position;
    if (peek() == '.' && peek(1) != '.') {
      isFloat = true;
      ++Position;
      while (isDigit(peek()))
        ++Position;
    }
    if (peek() == 'e' || peek() == 'E') {
      isFloat = true;
      ++Position;
      if (peek() == '+' || peek() == '-')
        ++Position;
      while (isDigit(peek()))
        ++Position;
    }
  }
  emit(isFloat ? TokenKind::Float : TokenKind::Integer, begin, Position);
}

bool Lexer::lexSpecialFloat() {
  size_t begin = Position;
  size_t cursor = Position + 1;
  size_t labelBegin = cursor;
  while (cursor < Buffer.size() && isNameChar(Buffer[cursor]))
    ++cursor;
  llvm::StringRef label = Buffer.slice(labelBegin, cursor);
  if (label != "inf" && label != "qnan" && label != "nan" && label != "snan")
    return false;
  size_t end = cursor;
  if (label == "nan" || label == "snan") {
    if (cursor >= Buffer.size() || Buffer[cursor] != '(')
      return false;
    size_t payloadBegin = cursor + 1;
    size_t close = payloadBegin;
    while (close < Buffer.size() && Buffer[close] != ')')
      ++close;
    if (close >= Buffer.size()) {
      emit(TokenKind::Float, begin, Buffer.size());
      return true;
    }
    llvm::StringRef payload = Buffer.slice(payloadBegin, close);
    if (!payload.consume_front("0x") || payload.empty() ||
        !llvm::all_of(payload,
                      [](char character) { return isHexDigit(character); })) {
      Diagnostics.report(DiagnosticID::err_invalid_float,
                         SourceManagerRef.getLocation(File, begin),
                         {Buffer.slice(begin, close + 1).str()});
      emit(TokenKind::Float, begin, close + 1);
      return true;
    }
    end = close + 1;
  }
  emit(TokenKind::Float, begin, end);
  return true;
}

void Lexer::lexString(bool isCString) {
  size_t begin = Position;
  if (isCString)
    ++Position;
  ++Position; // opening quote

  while (!atEnd()) {
    char c = peek();
    if (c == '"') {
      ++Position;
      emit(isCString ? TokenKind::CString : TokenKind::String, begin, Position);
      return;
    }
    if (c == '\n') {
      Diagnostics.report(DiagnosticID::err_unterminated_string,
                         SourceManagerRef.getLocation(File, begin));
      emit(isCString ? TokenKind::CString : TokenKind::String, begin, Position);
      return;
    }
    if (c == '\\') {
      if (Position + 1 >= Buffer.size()) {
        ++Position;
        break;
      }
      char first = peek(1);
      if (first == '\\' || first == '"') {
        Position += 2;
        continue;
      }
      if (Position + 2 < Buffer.size() && isHexDigit(first) &&
          isHexDigit(peek(2))) {
        Position += 3;
        continue;
      }
      std::string escaped;
      escaped.push_back('\\');
      escaped.push_back(first);
      Diagnostics.report(DiagnosticID::err_invalid_escape,
                         SourceManagerRef.getLocation(File, Position),
                         {escaped});
      Position += 2;
      continue;
    }
    ++Position;
  }

  Diagnostics.report(DiagnosticID::err_unterminated_string,
                     SourceManagerRef.getLocation(File, begin));
  emit(isCString ? TokenKind::CString : TokenKind::String, begin, Position);
}

void Lexer::lexIdentifier() {
  size_t begin = Position;
  while (!atEnd() && (isNameChar(peek()) || peek() == '.'))
    ++Position;
  emit(TokenKind::Identifier, begin, Position);
}

void Lexer::lexToken() {
  char c = peek();
  size_t begin = Position;

  if (isDigit(c) || ((c == '-' || c == '+') && isDigit(peek(1))) ||
      ((c == 'u' || c == 's') && peek(1) == '0' &&
       (peek(2) == 'x' || peek(2) == 'X')) ||
      (c == 'f' && peek(1) == '0' && (peek(2) == 'x' || peek(2) == 'X'))) {
    lexNumber();
    return;
  }

  if ((c == '+' || c == '-') && lexSpecialFloat())
    return;

  if (c == 'c' && peek(1) == '"') {
    lexString(true);
    return;
  }

  switch (c) {
  case '"':
    lexString(false);
    return;
  case '%':
    lexName(TokenKind::Percent, TokenKind::LocalName);
    return;
  case '@':
    lexName(TokenKind::At, TokenKind::GlobalName);
    return;
  case '$':
    lexName(TokenKind::Dollar, TokenKind::MetaName);
    return;
  case '!':
    if (peek(1) != '{' && peek(1) != '[' && isNameChar(peek(1)))
      lexName(TokenKind::Exclaim, TokenKind::MetadataName);
    else
      emitSimple(TokenKind::Exclaim);
    return;
  case '#':
    if (isDigit(peek(1))) {
      ++Position;
      while (isDigit(peek()))
        ++Position;
      emit(TokenKind::AttrGroup, begin, Position);
    } else {
      emitSimple(TokenKind::Hash);
    }
    return;
  case '(':
    emitSimple(TokenKind::LParen);
    return;
  case ')':
    emitSimple(TokenKind::RParen);
    return;
  case '{':
    emitSimple(TokenKind::LBrace);
    return;
  case '}':
    emitSimple(TokenKind::RBrace);
    return;
  case '[':
    emitSimple(TokenKind::LBracket);
    return;
  case ']':
    emitSimple(TokenKind::RBracket);
    return;
  case '<':
    if (peek(1) == '=') {
      emit(TokenKind::LessEqual, Position, Position + 2);
      return;
    }
    if (peek(1) == '<') {
      emit(TokenKind::LessLess, Position, Position + 2);
      return;
    }
    emitSimple(TokenKind::Less);
    return;
  case '>':
    if (peek(1) == '=') {
      emit(TokenKind::GreaterEqual, Position, Position + 2);
      return;
    }
    if (peek(1) == '>') {
      emit(TokenKind::GreaterGreater, Position, Position + 2);
      return;
    }
    emitSimple(TokenKind::Greater);
    return;
  case ',':
    emitSimple(TokenKind::Comma);
    return;
  case '=':
    if (peek(1) == '=') {
      emit(TokenKind::EqualEqual, Position, Position + 2);
      return;
    }
    emitSimple(TokenKind::Equal);
    return;
  case '*':
    emitSimple(TokenKind::Star);
    return;
  case ':':
    if (peek(1) == ':') {
      emit(TokenKind::DoubleColon, Position, Position + 2);
      return;
    }
    emitSimple(TokenKind::Colon);
    return;
  case ';':
    // Handled by skipWhitespaceAndComments.
    ++Position;
    return;
  case '.':
    if (peek(1) == '.' && peek(2) == '.') {
      emit(TokenKind::Ellipsis, Position, Position + 3);
      return;
    }
    emitSimple(TokenKind::Dot);
    return;
  case '-':
    if (peek(1) == '>') {
      emit(TokenKind::Arrow, Position, Position + 2);
      return;
    }
    emitSimple(TokenKind::Minus);
    return;
  case '+':
    emitSimple(TokenKind::Plus);
    return;
  case '/':
    emitSimple(TokenKind::Slash);
    return;
  case '|':
    if (peek(1) == '|') {
      emit(TokenKind::PipePipe, Position, Position + 2);
      return;
    }
    emitSimple(TokenKind::Pipe);
    return;
  case '&':
    if (peek(1) == '&') {
      emit(TokenKind::AmpAmp, Position, Position + 2);
      return;
    }
    emitSimple(TokenKind::Ampersand);
    return;
  case '?':
    emitSimple(TokenKind::Question);
    return;
  case '~':
    emitSimple(TokenKind::Tilde);
    return;
  case '^':
    emitSimple(TokenKind::Caret);
    return;
  default:
    break;
  }

  if (isNameStart(c) || c == '_') {
    lexIdentifier();
    return;
  }

  std::string spelling;
  spelling.push_back(c);
  Diagnostics.report(DiagnosticID::err_invalid_character,
                     SourceManagerRef.getLocation(File, begin), {spelling});
  emitSimple(TokenKind::Underscore);
}

} // namespace pllvm
