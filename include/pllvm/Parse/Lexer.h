// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_LEXER_H
#define PLLVM_PARSE_LEXER_H

#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/StringRef.h"

namespace pllvm {

/// Hand-written lexer for LLVM IR lexical forms plus pllvm meta notation.
class Lexer {
public:
  static TokenizedBuffer tokenize(SourceManager &sourceManager, FileID file,
                                  DiagnosticEngine &diagnostics);

private:
  Lexer(SourceManager &sourceManager, FileID file,
        DiagnosticEngine &diagnostics);

  void run();
  void lexToken();
  void skipWhitespaceAndComments();

  bool atEnd() const { return Position >= Buffer.size(); }
  char peek(size_t offset = 0) const {
    return Position + offset < Buffer.size() ? Buffer[Position + offset] : '\0';
  }

  void emit(TokenKind kind, size_t begin, size_t end);
  void emitSimple(TokenKind kind);
  void lexName(TokenKind sigilKind, TokenKind nameKind);
  void lexNumber();
  bool lexSpecialFloat();
  void lexString(bool isCString);
  void lexIdentifier();

  static bool isNameStart(char c);
  static bool isNameChar(char c);
  static bool isDigit(char c);
  static bool isHexDigit(char c);
  static bool isValidStringEscape(char first, char second);

  SourceManager &SourceManagerRef;
  FileID File;
  DiagnosticEngine &Diagnostics;
  llvm::StringRef Buffer;
  size_t Position = 0;
  llvm::SmallVector<Token, 0> Tokens;
};

} // namespace pllvm

#endif // PLLVM_PARSE_LEXER_H
