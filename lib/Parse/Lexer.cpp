// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Lexer.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"

namespace pllvm {

Lexer::Lexer(SourceManager &SourceManager, FileID File,
             DiagnosticEngine &Diagnostics)
    : SourceManagerRef(SourceManager), File(File), Diagnostics(Diagnostics),
      Buffer(SourceManager.getBuffer(File)) {}

TokenizedBuffer Lexer::tokenize(SourceManager &SourceManager, FileID File,
                                DiagnosticEngine &Diagnostics) {
  Lexer Lexer(SourceManager, File, Diagnostics);
  Lexer.run();
  return TokenizedBuffer(SourceManager, File, std::move(Lexer.Tokens));
}

bool Lexer::isNameStart(char C) {
  return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || C == '_' ||
         C == '$' || C == '.';
}

bool Lexer::isNameChar(char C) {
  return isNameStart(C) || isDigit(C) || C == '-';
}

bool Lexer::isDigit(char C) { return C >= '0' && C <= '9'; }

bool Lexer::isHexDigit(char C) {
  return isDigit(C) || (C >= 'a' && C <= 'f') || (C >= 'A' && C <= 'F');
}

bool Lexer::isValidStringEscape(char First, char Second) {
  return (First == '\\' && (Second == '\\' || Second == '"')) ||
         (isHexDigit(First) && isHexDigit(Second));
}

void Lexer::emit(TokenKind Kind, size_t Begin, size_t End) {
  Tokens.push_back(Token{Kind, static_cast<uint32_t>(Begin),
                         static_cast<uint32_t>(End - Begin)});
  Position = End;
}

void Lexer::emitSimple(TokenKind Kind) { emit(Kind, Position, Position + 1); }

void Lexer::skipWhitespaceAndComments() {
  while (!atEnd()) {
    char C = peek();
    if (C == ' ' || C == '\t' || C == '\n' || C == '\r' || C == '\f' ||
        C == '\v') {
      ++Position;
      continue;
    }
    if (C == ';') {
      while (!atEnd() && peek() != '\n')
        ++Position;
      continue;
    }
    // LLVM's textual IR also permits C-style block comments, and clang uses
    // them in generated operand annotations such as
    // `@llvm.is.fpclass.f64(..., /* (nan) */ i32 3)`.
    if (C == '/' && peek(1) == '*') {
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

void Lexer::lexName(TokenKind SigilKind, TokenKind NameKind) {
  size_t Begin = Position;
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
                         SourceManagerRef.getLocation(File, Begin));
      emit(NameKind, Begin, Position);
      return;
    }
    ++Position;
    emit(NameKind, Begin, Position);
    return;
  }
  if (Position >= Buffer.size() || !isNameChar(peek())) {
    emit(SigilKind, Begin, Begin + 1);
    return;
  }
  while (!atEnd() && isNameChar(peek()))
    ++Position;
  emit(NameKind, Begin, Position);
}

void Lexer::lexNumber() {
  size_t Begin = Position;
  if ((peek() == 'u' || peek() == 's') && peek(1) == '0' &&
      (peek(2) == 'x' || peek(2) == 'X'))
    ++Position;
  if (peek() == '+' || peek() == '-')
    ++Position;

  bool IsFloat = false;
  if (peek() == 'f' && peek(1) == '0' && (peek(2) == 'x' || peek(2) == 'X')) {
    // LLVM 24 spells a hexadecimal float/double bit pattern as f0x....
    Position += 3;
    while (isHexDigit(peek()))
      ++Position;
    emit(TokenKind::Float, Begin, Position);
    return;
  }
  if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
    Position += 2;
    if ((peek() == 'K' || peek() == 'L' || peek() == 'M' || peek() == 'H' ||
         peek() == 'R') &&
        isHexDigit(peek(1))) {
      IsFloat = true;
      ++Position;
    }
    while (isHexDigit(peek()))
      ++Position;
    if (peek() == '.' && peek(1) != '.') {
      IsFloat = true;
      ++Position;
      while (isHexDigit(peek()))
        ++Position;
    }
    if (peek() == 'p' || peek() == 'P') {
      IsFloat = true;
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
      IsFloat = true;
      ++Position;
      while (isDigit(peek()))
        ++Position;
    }
    if (peek() == 'e' || peek() == 'E') {
      IsFloat = true;
      ++Position;
      if (peek() == '+' || peek() == '-')
        ++Position;
      while (isDigit(peek()))
        ++Position;
    }
  }
  emit(IsFloat ? TokenKind::Float : TokenKind::Integer, Begin, Position);
}

bool Lexer::lexSpecialFloat() {
  size_t Begin = Position;
  size_t Cursor = Position + 1;
  size_t LabelBegin = Cursor;
  while (Cursor < Buffer.size() && isNameChar(Buffer[Cursor]))
    ++Cursor;
  llvm::StringRef Label = Buffer.slice(LabelBegin, Cursor);
  if (Label != "inf" && Label != "qnan" && Label != "nan" && Label != "snan")
    return false;
  size_t End = Cursor;
  if (Label == "nan" || Label == "snan") {
    if (Cursor >= Buffer.size() || Buffer[Cursor] != '(')
      return false;
    size_t PayloadBegin = Cursor + 1;
    size_t Close = PayloadBegin;
    while (Close < Buffer.size() && Buffer[Close] != ')')
      ++Close;
    if (Close >= Buffer.size()) {
      emit(TokenKind::Float, Begin, Buffer.size());
      return true;
    }
    llvm::StringRef Payload = Buffer.slice(PayloadBegin, Close);
    if (!Payload.consume_front("0x") || Payload.empty() ||
        !llvm::all_of(Payload,
                      [](char Character) { return isHexDigit(Character); })) {
      Diagnostics.report(DiagnosticID::err_invalid_float,
                         SourceManagerRef.getLocation(File, Begin),
                         {Buffer.slice(Begin, Close + 1).str()});
      emit(TokenKind::Float, Begin, Close + 1);
      return true;
    }
    End = Close + 1;
  }
  emit(TokenKind::Float, Begin, End);
  return true;
}

void Lexer::lexString(bool IsCString) {
  size_t Begin = Position;
  if (IsCString)
    ++Position;
  ++Position; // opening quote

  while (!atEnd()) {
    char C = peek();
    if (C == '"') {
      ++Position;
      emit(IsCString ? TokenKind::CString : TokenKind::String, Begin, Position);
      return;
    }
    if (C == '\n') {
      Diagnostics.report(DiagnosticID::err_unterminated_string,
                         SourceManagerRef.getLocation(File, Begin));
      emit(IsCString ? TokenKind::CString : TokenKind::String, Begin, Position);
      return;
    }
    if (C == '\\') {
      if (Position + 1 >= Buffer.size()) {
        ++Position;
        break;
      }
      char First = peek(1);
      if (First == '\\' || First == '"') {
        Position += 2;
        continue;
      }
      if (Position + 2 < Buffer.size() && isHexDigit(First) &&
          isHexDigit(peek(2))) {
        Position += 3;
        continue;
      }
      std::string Escaped;
      Escaped.push_back('\\');
      Escaped.push_back(First);
      Diagnostics.report(DiagnosticID::err_invalid_escape,
                         SourceManagerRef.getLocation(File, Position),
                         {Escaped});
      Position += 2;
      continue;
    }
    ++Position;
  }

  Diagnostics.report(DiagnosticID::err_unterminated_string,
                     SourceManagerRef.getLocation(File, Begin));
  emit(IsCString ? TokenKind::CString : TokenKind::String, Begin, Position);
}

void Lexer::lexIdentifier() {
  size_t Begin = Position;
  while (!atEnd() && (isNameChar(peek()) || peek() == '.'))
    ++Position;
  emit(TokenKind::Identifier, Begin, Position);
}

void Lexer::lexToken() {
  char C = peek();
  size_t Begin = Position;

  if (isDigit(C) || ((C == '-' || C == '+') && isDigit(peek(1))) ||
      ((C == 'u' || C == 's') && peek(1) == '0' &&
       (peek(2) == 'x' || peek(2) == 'X')) ||
      (C == 'f' && peek(1) == '0' && (peek(2) == 'x' || peek(2) == 'X'))) {
    lexNumber();
    return;
  }

  if ((C == '+' || C == '-') && lexSpecialFloat())
    return;

  if (C == 'c' && peek(1) == '"') {
    lexString(true);
    return;
  }

  switch (C) {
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
      emit(TokenKind::AttrGroup, Begin, Position);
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
    // LLVM labels may start with a dot, as in `.Lentry:`.  Lex the whole name
    // so that the parser sees a single label token instead of `.` followed by
    // an identifier.
    if (peek(1) != '\0') {
      size_t End = Position;
      while (End < Buffer.size() && isNameChar(Buffer[End]))
        ++End;
      if (End > Position + 1 && End < Buffer.size() && Buffer[End] == ':') {
        lexIdentifier();
        return;
      }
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

  if (isNameStart(C) || C == '_') {
    lexIdentifier();
    return;
  }

  std::string Spelling;
  Spelling.push_back(C);
  Diagnostics.report(DiagnosticID::err_invalid_character,
                     SourceManagerRef.getLocation(File, Begin), {Spelling});
  emitSimple(TokenKind::Underscore);
}

} // namespace pllvm
