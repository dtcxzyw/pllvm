// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Conditional.h"

#include "llvm/ADT/StringRef.h"

namespace pllvm {

namespace {

class Pruner {
public:
  Pruner(const TokenizedBuffer &tokens, const Config &config,
         DiagnosticEngine &diagnostics)
      : Tokens(tokens), ConfigRef(config), Diagnostics(diagnostics) {}

  TokenizedBuffer run() {
    llvm::SmallVector<Token, 0> output;
    filter(0, static_cast<uint32_t>(Tokens.size() - 1), output);
    output.push_back(Token{
        TokenKind::Eof,
        static_cast<uint32_t>(
            Tokens.getSourceManager().getBuffer(Tokens.getFileID()).size()),
        0});
    return TokenizedBuffer(
        const_cast<SourceManager &>(Tokens.getSourceManager()),
        Tokens.getFileID(), std::move(output));
  }

private:
  bool at(uint32_t index, TokenKind kind) const {
    return index < Tokens.size() &&
           Tokens.getToken(TokenIndex(index)).Kind == kind;
  }
  bool keyword(uint32_t index, llvm::StringRef text) const {
    return at(index, TokenKind::Identifier) &&
           Tokens.getSpelling(TokenIndex(index)) == text;
  }
  uint32_t findMatching(uint32_t open, TokenKind openKind,
                        TokenKind closeKind) const {
    unsigned depth = 0;
    for (uint32_t i = open; i < Tokens.size(); ++i) {
      if (at(i, openKind))
        ++depth;
      else if (at(i, closeKind)) {
        if (--depth == 0)
          return i;
      }
    }
    return static_cast<uint32_t>(Tokens.size() - 1);
  }

  std::string conditionText(uint32_t begin, uint32_t end) const {
    std::string result;
    for (uint32_t i = begin; i < end; ++i) {
      if (!result.empty())
        result += ' ';
      result += Tokens.getSpelling(TokenIndex(i)).str();
    }
    return result;
  }

  bool evaluate(uint32_t begin, uint32_t end) const {
    std::string text = conditionText(begin, end);
    // A config function call is treated as a configuration predicate named by
    // the function. Config functions with bodies are evaluated by Sema.
    if (!text.empty() && text[0] == '@') {
      llvm::StringRef name(text);
      name = name.drop_front();
      size_t paren = name.find('(');
      if (paren != llvm::StringRef::npos)
        name = name.take_front(paren);
      name = name.trim();
      return ConfigRef.has(name);
    }
    return ConfigRef.evaluate(text);
  }

  void filter(uint32_t begin, uint32_t end,
              llvm::SmallVectorImpl<Token> &output) {
    uint32_t i = begin;
    while (i < end) {
      if (at(i, TokenKind::Hash) && at(i + 1, TokenKind::LBracket)) {
        uint32_t bracketClose =
            findMatching(i + 1, TokenKind::LBracket, TokenKind::RBracket);
        uint32_t groupOpen = bracketClose + 1;
        if (groupOpen < end && at(groupOpen, TokenKind::LBrace)) {
          std::string attribute = conditionText(i + 2, bracketClose);
          bool enabled = true;
          size_t cfg = attribute.find("cfg");
          if (cfg != std::string::npos) {
            llvm::StringRef predicate =
                llvm::StringRef(attribute).drop_front(cfg + 3);
            if (predicate.starts_with("(") && predicate.ends_with(")"))
              predicate = predicate.drop_front().drop_back();
            enabled = ConfigRef.evaluate(predicate);
          }
          uint32_t groupClose =
              findMatching(groupOpen, TokenKind::LBrace, TokenKind::RBrace);
          if (enabled)
            filter(groupOpen + 1, groupClose, output);
          i = groupClose + 1;
          continue;
        }
      }
      if (keyword(i, "meta") && keyword(i + 1, "if")) {
        uint32_t conditionBegin = i + 2;
        uint32_t open = conditionBegin;
        while (open < end && !at(open, TokenKind::LBrace))
          ++open;
        if (open >= end) {
          Diagnostics.report(DiagnosticID::err_expected_token,
                             Tokens.getLocation(TokenIndex(i)),
                             {"{", "end of file"});
          return;
        }
        uint32_t close =
            findMatching(open, TokenKind::LBrace, TokenKind::RBrace);
        bool takeThen = evaluate(conditionBegin, open);
        uint32_t elseStart = close + 1;
        bool hasElse = keyword(elseStart, "else");
        uint32_t elseClose = elseStart;
        if (hasElse) {
          while (elseClose < end && !at(elseClose, TokenKind::LBrace))
            ++elseClose;
          if (elseClose < end)
            elseClose =
                findMatching(elseClose, TokenKind::LBrace, TokenKind::RBrace);
        }
        if (takeThen) {
          filter(open + 1, close, output);
        } else if (hasElse) {
          filter(elseStart + 2, elseClose, output);
        }
        i = hasElse ? elseClose + 1 : close + 1;
        continue;
      }
      output.push_back(Tokens.getToken(TokenIndex(i)));
      ++i;
    }
  }

  const TokenizedBuffer &Tokens;
  const Config &ConfigRef;
  DiagnosticEngine &Diagnostics;
};

} // namespace

TokenizedBuffer pruneConditionalTokens(const TokenizedBuffer &tokens,
                                       const Config &config,
                                       DiagnosticEngine &diagnostics) {
  Pruner pruner(tokens, config, diagnostics);
  return pruner.run();
}

} // namespace pllvm
