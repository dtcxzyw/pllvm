// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/SyntaxBuilder.h"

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

bool SyntaxBuilder::buildParsedFragment(SyntaxFragment &fragment,
                                        SourceManager &sourceManager,
                                        FileID file,
                                        DiagnosticEngine &diagnostics,
                                        FragmentContext context) {
  bool functionBody = context == FragmentContext::FunctionBody;
  llvm::SmallVector<Token, 0> tokens;
  llvm::DenseMap<uint32_t, std::string> spellings;
  llvm::DenseMap<uint32_t, uint32_t> lines;
  fragment.ParsedToRaw.clear();
  auto addToken = [&](TokenKind kind, llvm::StringRef spelling, uint32_t line,
                      uint32_t rawIndex) {
    uint32_t index = static_cast<uint32_t>(tokens.size());
    tokens.push_back(Token{kind, 0, 0});
    spellings[index] = spelling.str();
    lines[index] = line;
    fragment.ParsedToRaw.push_back(rawIndex);
  };
  if (functionBody) {
    addToken(TokenKind::Identifier, "define", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::Identifier, "void", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::GlobalName, "@__pllvm_fragment", 0,
             TokenIndex::InvalidIndex);
    addToken(TokenKind::LParen, "(", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::RParen, ")", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::LBrace, "{", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::Identifier, "entry", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::Colon, ":", 0, TokenIndex::InvalidIndex);
  }
  for (uint32_t i = 0; i != fragment.Tokens.size(); ++i) {
    uint32_t index = static_cast<uint32_t>(tokens.size());
    tokens.push_back(fragment.Tokens[i]);
    spellings[index] =
        i < fragment.Spellings.size() ? fragment.Spellings[i] : "";
    lines[index] = fragment.Lines.lookup(i);
    fragment.ParsedToRaw.push_back(i);
  }
  if (functionBody)
    addToken(TokenKind::RBrace, "}", 0, TokenIndex::InvalidIndex);
  tokens.push_back(Token{TokenKind::Eof, 0, 0});
  fragment.ParsedToRaw.push_back(TokenIndex::InvalidIndex);
  TokenizedBuffer buffer(sourceManager, file, std::move(tokens),
                         std::move(spellings), std::move(lines));
  ParsedFile parsed =
      Parser::parseTokens(sourceManager, std::move(buffer), diagnostics);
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
