// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/SyntaxBuilder.h"

#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"

namespace pllvm {

SyntaxFragment SyntaxBuilder::collect(const TokenizedBuffer &tokens,
                                      TokenIndex begin, TokenIndex end) {
  SyntaxFragment fragment;
  for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
    TokenIndex index(i);
    fragment.Tokens.push_back(tokens.getToken(index));
    uint32_t position = static_cast<uint32_t>(fragment.Tokens.size() - 1);
    fragment.Spellings.push_back(tokens.getSpelling(index).str());
    fragment.Lines[position] = tokens.getLine(index);
  }
  return fragment;
}

void SyntaxBuilder::append(SyntaxFragment &fragment, Token token,
                           llvm::StringRef spelling, uint32_t line) {
  fragment.Tokens.push_back(token);
  uint32_t position = static_cast<uint32_t>(fragment.Tokens.size() - 1);
  fragment.Spellings.push_back(spelling.str());
  fragment.Lines[position] = line;
}

void SyntaxBuilder::splice(SyntaxFragment &destination,
                           const SyntaxFragment &source,
                           llvm::StringRef prefix) {
  llvm::StringMap<std::string> renames;
  for (uint32_t i = 0; i != source.Tokens.size(); ++i) {
    Token token = source.Tokens[i];
    std::string text = i < source.Spellings.size() ? source.Spellings[i] : "";
    if (token.Kind == TokenKind::LocalName && !text.empty()) {
      auto inserted = renames.try_emplace(text, text);
      if (inserted.second)
        inserted.first->second = prefix.str() + text;
      text = inserted.first->second;
      token.Offset = 0;
      token.Length = static_cast<uint32_t>(text.size());
    }
    uint32_t line = source.Lines.lookup(i);
    destination.Tokens.push_back(token);
    uint32_t position = static_cast<uint32_t>(destination.Tokens.size() - 1);
    destination.Spellings.push_back(text);
    destination.Lines[position] = line;
  }
}

bool SyntaxBuilder::parse(SyntaxFragment &fragment,
                          SourceManager &sourceManager, FileID file,
                          DiagnosticEngine &diagnostics, bool functionBody) {
  (void)file;
  std::string text;
  if (functionBody)
    text = "define void @__pllvm_fragment() {\nentry:\n";
  uint32_t previousLine = 0;
  for (size_t i = 0; i != fragment.Spellings.size(); ++i) {
    uint32_t line = fragment.Lines.lookup(static_cast<uint32_t>(i));
    if (i)
      text += (line != previousLine ? '\n' : ' ');
    text += fragment.Spellings[i];
    previousLine = line;
  }
  if (functionBody)
    text += "\n}\n";
  FileID fragmentFile = sourceManager.addBuffer("pllvm-fragment", text);
  ParsedFile parsed = Parser::parse(sourceManager, fragmentFile, diagnostics);
  if (diagnostics.hasErrors())
    return false;
  fragment.Parsed = std::make_shared<ParsedFile>(std::move(parsed));
  fragment.ParsedAsFunctionBody = functionBody;
  return true;
}

TokenizedBuffer SyntaxBuilder::materialize(SourceManager &sourceManager,
                                           FileID file, SyntaxFragment fragment,
                                           uint32_t eofOffset) const {
  fragment.Tokens.push_back(Token{TokenKind::Eof, eofOffset, 0});
  llvm::DenseMap<uint32_t, std::string> spellings;
  for (uint32_t i = 0; i != fragment.Spellings.size(); ++i)
    spellings[i] = std::move(fragment.Spellings[i]);
  return TokenizedBuffer(sourceManager, file, std::move(fragment.Tokens),
                         std::move(spellings), std::move(fragment.Lines));
}

} // namespace pllvm
