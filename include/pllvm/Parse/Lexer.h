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
  static TokenizedBuffer tokenize(SourceManager &SourceManager, FileID File,
                                  DiagnosticEngine &Diagnostics);

private:
  Lexer(SourceManager &SourceManager, FileID File,
        DiagnosticEngine &Diagnostics);

  void run();
  void lexToken();
  void skipWhitespaceAndComments();

  bool atEnd() const { return Position >= Buffer.size(); }
  char peek(size_t Offset = 0) const {
    return Position + Offset < Buffer.size() ? Buffer[Position + Offset] : '\0';
  }

  void emit(TokenKind Kind, size_t Begin, size_t End);
  void emitSimple(TokenKind Kind);
  void lexName(TokenKind SigilKind, TokenKind NameKind);
  void lexNumber();
  bool lexSpecialFloat();
  void lexString(bool IsCString);
  void lexIdentifier();

  static bool isNameStart(char C);
  static bool isNameChar(char C);
  static bool isDigit(char C);
  static bool isHexDigit(char C);
  static bool isValidStringEscape(char First, char Second);

  SourceManager &SourceManagerRef;
  FileID File;
  DiagnosticEngine &Diagnostics;
  llvm::StringRef Buffer;
  size_t Position = 0;
  llvm::SmallVector<Token, 0> Tokens;
};

} // namespace pllvm

#endif // PLLVM_PARSE_LEXER_H
