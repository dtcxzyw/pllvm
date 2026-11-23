// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Conditional.h"

#include "pllvm/Parse/Parser.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

namespace pllvm {

namespace {

class Pruner {
public:
  Pruner(const TokenizedBuffer &tokens, const Config &config,
         DiagnosticEngine &diagnostics)
      : Tokens(tokens), ConfigRef(config), Diagnostics(diagnostics) {}

  TokenizedBuffer run() {
    collectConfigFunctions();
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
      auto it = ConfigFunctions.find(name);
      if (it != ConfigFunctions.end())
        return it->second;
      return ConfigRef.evaluate(text);
    }
    return ConfigRef.evaluate(text);
  }

  uint32_t endOfLine(uint32_t start, uint32_t end) const {
    uint32_t line = Tokens.getLine(TokenIndex(start));
    uint32_t i = start;
    while (i < end && Tokens.getLine(TokenIndex(i)) == line)
      ++i;
    return i;
  }

  bool cfgAttribute(uint32_t hash, uint32_t close, bool &hasCfg) const {
    for (uint32_t j = hash + 1; j < close; ++j) {
      if (!keyword(j, "cfg"))
        continue;
      hasCfg = true;
      uint32_t open = j + 1;
      if (open >= close || !at(open, TokenKind::LParen))
        continue;
      unsigned depth = 1;
      std::string predicate;
      for (uint32_t k = open + 1; k < close; ++k) {
        const Token &token = Tokens.getToken(TokenIndex(k));
        if (token.Kind == TokenKind::LParen)
          ++depth;
        else if (token.Kind == TokenKind::RParen) {
          if (--depth == 0)
            break;
        } else if (!predicate.empty()) {
          predicate += ' ';
        }
        if (token.Kind != TokenKind::LParen && token.Kind != TokenKind::RParen)
          predicate += Tokens.getSpelling(TokenIndex(k)).str();
      }
      if (!ConfigRef.evaluate(predicate))
        return false;
    }
    return true;
  }

  uint32_t skipConstruct(uint32_t start, uint32_t end) const {
    if (start >= end)
      return start;
    if (keyword(start, "import") || keyword(start, "importC") ||
        keyword(start, "declare") || keyword(start, "global") ||
        keyword(start, "constant") || keyword(start, "alias") ||
        keyword(start, "ifunc"))
      return endOfLine(start, end);
    uint32_t line = Tokens.getLine(TokenIndex(start));
    unsigned parens = 0;
    unsigned brackets = 0;
    for (uint32_t i = start; i < end; ++i) {
      TokenKind kind = Tokens.getToken(TokenIndex(i)).Kind;
      if (i != start && parens == 0 && brackets == 0 &&
          Tokens.getLine(TokenIndex(i)) > line)
        return i;
      if (kind == TokenKind::LParen)
        ++parens;
      else if (kind == TokenKind::RParen) {
        if (parens != 0)
          --parens;
      } else if (kind == TokenKind::LBracket)
        ++brackets;
      else if (kind == TokenKind::RBracket) {
        if (brackets != 0)
          --brackets;
      } else if (kind == TokenKind::LBrace && parens == 0 && brackets == 0) {
        uint32_t close = findMatching(i, TokenKind::LBrace, TokenKind::RBrace);
        return close + 1;
      }
    }
    return end;
  }

  void validateBranch(uint32_t begin, uint32_t end, bool functionBody) {
    if (begin >= end)
      return;
    llvm::SmallVector<Token, 0> tokens;
    auto addSynthetic = [&](llvm::StringRef text, TokenKind kind,
                            llvm::DenseMap<uint32_t, std::string> &spellings,
                            uint32_t offset, uint32_t line) {
      uint32_t index = static_cast<uint32_t>(tokens.size());
      tokens.push_back(Token{kind, offset, static_cast<uint32_t>(text.size())});
      spellings[index] = text.str();
      (void)line;
    };
    llvm::DenseMap<uint32_t, std::string> spellings;
    llvm::DenseMap<uint32_t, uint32_t> lines;
    uint32_t offset = Tokens.getToken(TokenIndex(begin)).Offset;
    uint32_t line = Tokens.getLine(TokenIndex(begin));
    if (functionBody) {
      addSynthetic("define", TokenKind::Identifier, spellings, offset, line);
      addSynthetic("void", TokenKind::Identifier, spellings, offset, line);
      addSynthetic("@__pllvm_validate_condition", TokenKind::GlobalName,
                   spellings, offset, line);
      addSynthetic("(", TokenKind::LParen, spellings, offset, line);
      addSynthetic(")", TokenKind::RParen, spellings, offset, line);
      addSynthetic("{", TokenKind::LBrace, spellings, offset, line);
      addSynthetic("entry", TokenKind::Identifier, spellings, offset, line);
      addSynthetic(":", TokenKind::Colon, spellings, offset, line);
    }
    uint32_t base = static_cast<uint32_t>(tokens.size());
    for (uint32_t i = begin; i < end; ++i) {
      tokens.push_back(Tokens.getToken(TokenIndex(i)));
      lines[base + i - begin] = Tokens.getLine(TokenIndex(i));
    }
    if (functionBody) {
      addSynthetic("}", TokenKind::RBrace, spellings, offset, line);
    }
    uint32_t eof = static_cast<uint32_t>(
        Tokens.getSourceManager().getBuffer(Tokens.getFileID()).size());
    tokens.push_back(Token{TokenKind::Eof, eof, 0});
    TokenizedBuffer buffer(
        const_cast<SourceManager &>(Tokens.getSourceManager()),
        Tokens.getFileID(), std::move(tokens), std::move(spellings),
        std::move(lines));
    (void)Parser::parseTokens(
        const_cast<SourceManager &>(Tokens.getSourceManager()),
        std::move(buffer), Diagnostics);
  }

  void filter(uint32_t begin, uint32_t end,
              llvm::SmallVectorImpl<Token> &output) {
    uint32_t i = begin;
    while (i < end) {
      if (at(i, TokenKind::Hash) && at(i + 1, TokenKind::LBracket)) {
        uint32_t runStart = i;
        uint32_t next = i;
        bool enabled = true;
        bool hasCfg = false;
        while (next + 1 < end && at(next, TokenKind::Hash) &&
               at(next + 1, TokenKind::LBracket)) {
          uint32_t close =
              findMatching(next + 1, TokenKind::LBracket, TokenKind::RBracket);
          if (!cfgAttribute(next, close, hasCfg))
            enabled = false;
          next = close + 1;
        }
        if (hasCfg) {
          if (next < end && at(next, TokenKind::LBrace)) {
            uint32_t groupClose =
                findMatching(next, TokenKind::LBrace, TokenKind::RBrace);
            if (enabled)
              filter(next + 1, groupClose, output);
            i = groupClose + 1;
            continue;
          }
          if (!enabled) {
            uint32_t constructEnd = skipConstruct(next, end);
            validateBranch(next, constructEnd, FunctionBody);
            i = constructEnd;
            continue;
          }
          for (uint32_t k = runStart; k < next; ++k)
            output.push_back(Tokens.getToken(TokenIndex(k)));
          i = next;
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
          if (hasElse)
            validateBranch(elseStart + 2, elseClose, FunctionBody);
          filter(open + 1, close, output);
        } else {
          validateBranch(open + 1, close, FunctionBody);
          if (hasElse)
            filter(elseStart + 2, elseClose, output);
        }
        i = hasElse ? elseClose + 1 : close + 1;
        continue;
      }
      if (keyword(i, "define"))
        PendingFunction = true;
      if (at(i, TokenKind::LBrace)) {
        ++BraceDepth;
        if (PendingFunction) {
          FunctionBody = true;
          FunctionDepth = BraceDepth;
          PendingFunction = false;
        }
      } else if (at(i, TokenKind::RBrace)) {
        if (FunctionBody && BraceDepth == FunctionDepth)
          FunctionBody = false;
        if (BraceDepth != 0)
          --BraceDepth;
      }
      output.push_back(Tokens.getToken(TokenIndex(i)));
      ++i;
    }
  }

  void collectConfigFunctions() {
    for (uint32_t i = 0; i + 2 < Tokens.size(); ++i) {
      if (!(keyword(i, "meta") && keyword(i + 1, "define")))
        continue;
      uint32_t nameIndex = i + 2;
      while (nameIndex < Tokens.size() && !at(nameIndex, TokenKind::GlobalName))
        ++nameIndex;
      if (nameIndex >= Tokens.size())
        continue;
      std::string name = Tokens.getSpelling(TokenIndex(nameIndex)).str();
      name = name.substr(1);
      uint32_t open = nameIndex;
      while (open < Tokens.size() && !at(open, TokenKind::LBrace))
        ++open;
      if (open >= Tokens.size())
        continue;
      uint32_t close = findMatching(open, TokenKind::LBrace, TokenKind::RBrace);
      for (uint32_t j = open + 1; j < close; ++j) {
        if (!keyword(j, "ret"))
          continue;
        uint32_t value = j + 1;
        while (value < close && at(value, TokenKind::Identifier) &&
               (Tokens.getSpelling(TokenIndex(value)) != "true" &&
                Tokens.getSpelling(TokenIndex(value)) != "false" &&
                Tokens.getSpelling(TokenIndex(value)) != "cfg"))
          ++value;
        if (value >= close)
          break;
        if (Tokens.getSpelling(TokenIndex(value)) == "true")
          ConfigFunctions[name] = true;
        else if (Tokens.getSpelling(TokenIndex(value)) == "false")
          ConfigFunctions[name] = false;
        else {
          uint32_t conditionBegin = value;
          uint32_t conditionEnd = value;
          while (conditionEnd < close && !at(conditionEnd, TokenKind::RBrace))
            ++conditionEnd;
          ConfigFunctions[name] =
              ConfigRef.evaluate(conditionText(conditionBegin, conditionEnd));
        }
        break;
      }
    }
  }

  const TokenizedBuffer &Tokens;
  const Config &ConfigRef;
  DiagnosticEngine &Diagnostics;
  llvm::StringMap<bool> ConfigFunctions;
  bool FunctionBody = false;
  bool PendingFunction = false;
  unsigned BraceDepth = 0;
  unsigned FunctionDepth = 0;
};

} // namespace

TokenizedBuffer pruneConditionalTokens(const TokenizedBuffer &tokens,
                                       const Config &config,
                                       DiagnosticEngine &diagnostics) {
  Pruner pruner(tokens, config, diagnostics);
  return pruner.run();
}

} // namespace pllvm
