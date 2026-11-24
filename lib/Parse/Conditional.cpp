// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Conditional.h"

#include "pllvm/Meta/Engine.h"
#include "pllvm/Parse/Parser.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <cctype>

namespace pllvm {

namespace {

struct ConfigFunction {
  std::string Name;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  uint32_t DefinitionIndex = 0;
  bool ReturnsBool = true;
};

class Pruner;

class ConfigRuntime : public meta::Runtime {
public:
  ConfigRuntime(Pruner &pruner, uint32_t useIndex, unsigned depth)
      : P(&pruner), UseIndex(useIndex), Depth(depth) {}

  llvm::Expected<meta::Value> findConstant(llvm::StringRef name) override;
  llvm::Expected<meta::Value> call(llvm::StringRef callee,
                                   llvm::ArrayRef<meta::Value> arguments,
                                   TokenIndex location) override;
  llvm::Expected<meta::Value> evaluatePredicate(llvm::StringRef expression,
                                                TokenIndex location) override;
  bool allowsBuilderCalls() const override { return false; }

private:
  Pruner *P;
  uint32_t UseIndex = 0;
  unsigned Depth = 0;
};

class Pruner {
public:
  Pruner(const TokenizedBuffer &tokens, const Config &config,
         DiagnosticEngine &diagnostics)
      : Tokens(tokens), ConfigRef(config), Diagnostics(diagnostics) {}

  TokenizedBuffer run() {
    collectConfigFunctions();
    diagnoseMetaIfInMetaBodies();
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
  friend class ConfigRuntime;

  void diagnoseMetaIfInMetaBodies() const {
    auto bodyOpenFor = [&](uint32_t start) -> uint32_t {
      bool quoteBody = keyword(start, "quote");
      uint32_t index = start + 1;
      if (quoteBody) {
        while (index < Tokens.size() && !at(index, TokenKind::LBrace))
          ++index;
        return index < Tokens.size() ? index : UINT32_MAX;
      }
      // Skip the name and any parenthesized parameter list. Braces inside
      // parameter types are nested in parentheses.
      while (index < Tokens.size() && !at(index, TokenKind::LParen) &&
             !at(index, TokenKind::LBrace))
        ++index;
      if (at(index, TokenKind::LParen)) {
        index = findMatching(index, TokenKind::LParen, TokenKind::RParen);
        if (index >= Tokens.size())
          return UINT32_MAX;
        ++index;
      }
      while (index < Tokens.size() && !at(index, TokenKind::LBrace))
        ++index;
      return index < Tokens.size() ? index : UINT32_MAX;
    };

    llvm::SmallVector<std::pair<uint32_t, uint32_t>, 0> ranges;
    for (uint32_t i = 0; i + 1 < Tokens.size(); ++i) {
      bool definition =
          (keyword(i, "meta") && keyword(i + 1, "define")) ||
          (keyword(i, "proc_macro") && keyword(i + 1, "define")) ||
          keyword(i, "macro");
      if (!definition && !keyword(i, "quote"))
        continue;
      uint32_t open = bodyOpenFor(i);
      if (open == UINT32_MAX)
        continue;
      uint32_t close = findMatching(open, TokenKind::LBrace, TokenKind::RBrace);
      if (close >= Tokens.size() || close <= open)
        continue;
      ranges.push_back({open + 1, close});
    }
    llvm::DenseSet<uint32_t> reported;
    for (const auto &range : ranges) {
      for (uint32_t i = range.first; i < range.second; ++i) {
        if (!keyword(i, "meta") || !keyword(i + 1, "if") ||
            !reported.insert(i).second)
          continue;
        Diagnostics.report(
            DiagnosticID::err_unsupported_construct,
            Tokens.getLocation(TokenIndex(i)),
            {"meta if is not allowed inside meta code; use LLVM branches"});
      }
    }
  }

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

  static bool isTypeSpelling(llvm::StringRef spelling) {
    if (spelling == "str" || spelling == "ptr" || spelling == "void" ||
        spelling == "float" || spelling == "double" || spelling == "half" ||
        spelling == "bfloat" || spelling == "fp128" || spelling == "x86_fp80" ||
        spelling == "ppc_fp128" || spelling == "type" || spelling == "symbol" ||
        spelling == "value" || spelling == "code" || spelling == "list")
      return true;
    if (!spelling.starts_with("i") || spelling.size() < 2)
      return false;
    for (char c : spelling.drop_front())
      if (!std::isdigit(static_cast<unsigned char>(c)))
        return false;
    return true;
  }

  static std::string unquote(llvm::StringRef text) {
    if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
      text = text.slice(1, text.size() - 1);
    std::string result;
    for (size_t i = 0; i != text.size(); ++i) {
      if (text[i] != '\\' || i + 1 == text.size()) {
        result.push_back(text[i]);
        continue;
      }
      char escaped = text[++i];
      switch (escaped) {
      case 'n':
        result.push_back('\n');
        break;
      case 't':
        result.push_back('\t');
        break;
      case 'r':
        result.push_back('\r');
        break;
      case '0':
        result.push_back('\0');
        break;
      default:
        result.push_back(escaped);
        break;
      }
    }
    return result;
  }

  static llvm::Error reportedError() {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "pllvm-config-reported");
  }

  llvm::Expected<meta::Value> evaluateValue(uint32_t begin, uint32_t end,
                                            uint32_t useIndex);
  llvm::Expected<meta::Value>
  callConfigFunction(llvm::StringRef callee,
                     llvm::ArrayRef<meta::Value> arguments, TokenIndex location,
                     uint32_t useIndex, unsigned depth);
  llvm::Expected<meta::Value>
  evaluateBuiltin(llvm::StringRef name, llvm::ArrayRef<meta::Value> arguments,
                  SourceLocation location);
  bool configFunctionImpure(const ConfigFunction &definition) const;

  bool evaluate(uint32_t begin, uint32_t end, uint32_t useIndex) {
    bool negate = false;
    if (begin < end && at(begin, TokenKind::Exclaim)) {
      negate = true;
      ++begin;
    }
    if (begin < end && at(begin, TokenKind::GlobalName)) {
      auto value = evaluateValue(begin, end, useIndex);
      if (!value) {
        std::string message = llvm::toString(value.takeError());
        if (message.find("pllvm-config-reported") != std::string::npos)
          return negate;
        Diagnostics.report(DiagnosticID::err_meta_type,
                           Tokens.getLocation(TokenIndex(begin)), {message});
        return negate;
      }
      if (value->Kind != meta::ValueKind::Integer) {
        Diagnostics.report(DiagnosticID::err_meta_type,
                           Tokens.getLocation(TokenIndex(begin)),
                           {"config condition must evaluate to an integer"});
        return negate;
      }
      bool result = value->Integer.getBoolValue();
      return negate ? !result : result;
    }
    bool result = ConfigRef.evaluate(conditionText(begin, end));
    return negate ? !result : result;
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
            else
              validateBranch(next + 1, groupClose, FunctionBody);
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
        bool takeThen = evaluate(conditionBegin, open, i);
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

  bool hasCfgAttributeBefore(uint32_t index) const {
    uint32_t i = index;
    while (i > 0 && at(i - 1, TokenKind::RBracket)) {
      uint32_t close = i - 1;
      uint32_t open = close;
      unsigned depth = 0;
      while (open > 0) {
        --open;
        if (at(open, TokenKind::RBracket))
          ++depth;
        else if (at(open, TokenKind::LBracket)) {
          if (depth == 0)
            break;
          --depth;
        }
      }
      if (!at(open, TokenKind::LBracket))
        return false;
      for (uint32_t j = open + 1; j < close; ++j)
        if (keyword(j, "cfg"))
          return true;
      i = open;
      if (i > 0 && at(i - 1, TokenKind::Hash))
        --i;
    }
    return false;
  }

  void collectConfigFunctions() {
    unsigned braceDepth = 0;
    for (uint32_t i = 0; i + 2 < Tokens.size(); ++i) {
      if (at(i, TokenKind::LBrace)) {
        ++braceDepth;
        continue;
      }
      if (at(i, TokenKind::RBrace)) {
        if (braceDepth)
          --braceDepth;
        continue;
      }
      if (braceDepth != 0 || !keyword(i, "meta") || !keyword(i + 1, "define"))
        continue;
      if (hasCfgAttributeBefore(i))
        continue;
      uint32_t nameIndex = i + 2;
      bool returnsBool = false;
      while (nameIndex < Tokens.size() &&
             !at(nameIndex, TokenKind::GlobalName)) {
        if (at(nameIndex, TokenKind::LBrace))
          break;
        if (keyword(nameIndex, "i1"))
          returnsBool = true;
        ++nameIndex;
      }
      if (nameIndex >= Tokens.size() || !at(nameIndex, TokenKind::GlobalName))
        continue;
      std::string name = Tokens.getSpelling(TokenIndex(nameIndex)).str();
      name = name.substr(1);
      uint32_t openParen = nameIndex;
      while (openParen < Tokens.size() && !at(openParen, TokenKind::LParen)) {
        if (at(openParen, TokenKind::LBrace))
          break;
        ++openParen;
      }
      if (openParen >= Tokens.size() || !at(openParen, TokenKind::LParen))
        continue;
      uint32_t closeParen =
          findMatching(openParen, TokenKind::LParen, TokenKind::RParen);
      uint32_t openBrace = closeParen + 1;
      while (openBrace < Tokens.size() && !at(openBrace, TokenKind::LBrace)) {
        if (at(openBrace, TokenKind::Semicolon))
          break;
        ++openBrace;
      }
      if (openBrace >= Tokens.size() || !at(openBrace, TokenKind::LBrace))
        continue;
      uint32_t closeBrace =
          findMatching(openBrace, TokenKind::LBrace, TokenKind::RBrace);
      ConfigFunction function;
      function.Name = name;
      function.ParamsBegin = TokenIndex(openParen + 1);
      function.ParamsEnd = TokenIndex(closeParen - 1);
      function.BodyOpen = TokenIndex(openBrace);
      function.BodyClose = TokenIndex(closeBrace);
      function.DefinitionIndex = i;
      function.ReturnsBool = returnsBool;
      ConfigFunctions[name] = std::move(function);
    }
  }

  const TokenizedBuffer &Tokens;
  const Config &ConfigRef;
  DiagnosticEngine &Diagnostics;
  llvm::StringMap<ConfigFunction> ConfigFunctions;
  bool FunctionBody = false;
  bool PendingFunction = false;
  unsigned BraceDepth = 0;
  unsigned FunctionDepth = 0;
};

llvm::Expected<meta::Value> Pruner::evaluateValue(uint32_t begin, uint32_t end,
                                                  uint32_t useIndex) {
  while (begin < end && at(begin, TokenKind::Identifier) &&
         isTypeSpelling(Tokens.getSpelling(TokenIndex(begin))))
    ++begin;
  if (begin >= end)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "expected a configuration value");
  if (at(begin, TokenKind::GlobalName)) {
    std::string callee = Tokens.getSpelling(TokenIndex(begin)).str();
    uint32_t index = begin + 1;
    llvm::SmallVector<meta::Value, 4> arguments;
    if (index < end && at(index, TokenKind::LParen)) {
      ++index;
      while (index < end && !at(index, TokenKind::RParen)) {
        uint32_t argumentBegin = index;
        unsigned depth = 0;
        while (index < end) {
          if (at(index, TokenKind::LParen)) {
            ++depth;
            ++index;
          } else if (at(index, TokenKind::RParen)) {
            if (depth == 0)
              break;
            --depth;
            ++index;
          } else if (depth == 0 && at(index, TokenKind::Comma)) {
            break;
          } else {
            ++index;
          }
        }
        auto argument = evaluateValue(argumentBegin, index, useIndex);
        if (!argument)
          return argument;
        arguments.push_back(std::move(*argument));
        if (index < end && at(index, TokenKind::Comma))
          ++index;
      }
    }
    return callConfigFunction(callee, arguments, TokenIndex(begin), useIndex,
                              0);
  }
  bool negative = false;
  if (at(begin, TokenKind::Minus) || at(begin, TokenKind::Plus)) {
    negative = at(begin, TokenKind::Minus);
    ++begin;
  }
  if (begin < end && at(begin, TokenKind::Integer)) {
    uint64_t value = 0;
    if (Tokens.getSpelling(TokenIndex(begin)).getAsInteger(10, value))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "invalid integer in config condition");
    llvm::APInt integer(64, value);
    if (negative)
      integer = -integer;
    return meta::Value::integer(integer);
  }
  if (begin < end &&
      (at(begin, TokenKind::String) || at(begin, TokenKind::CString)))
    return meta::Value::text(meta::ValueKind::String,
                             unquote(Tokens.getSpelling(TokenIndex(begin))));
  if (keyword(begin, "true"))
    return meta::Value::integer(llvm::APInt(1, 1));
  if (keyword(begin, "false"))
    return meta::Value::integer(llvm::APInt(1, 0));
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "unsupported configuration value");
}

llvm::Expected<meta::Value> Pruner::callConfigFunction(
    llvm::StringRef callee, llvm::ArrayRef<meta::Value> arguments,
    TokenIndex location, uint32_t useIndex, unsigned depth) {
  if (depth > 64)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "recursive config function");
  SourceLocation sourceLocation = Tokens.getLocation(location);
  std::string name = callee.str();
  if (llvm::StringRef(name).starts_with("@"))
    name.erase(0, 1);
  if (llvm::StringRef(name).starts_with("pllvm.")) {
    if (name == "pllvm.cfg" || name == "pllvm.cfg_value" ||
        name == "pllvm.llvm_version" || name == "pllvm.llvm_version_full" ||
        name == "pllvm.llvm_version_at_least" ||
        name == "pllvm.target_triple" || name == "pllvm.target_arch" ||
        name == "pllvm.target_os" || name == "pllvm.target_env" ||
        name == "pllvm.target_pointer_width" || name == "pllvm.target_cpu" ||
        name == "pllvm.target_feature" || name == "pllvm.feature" ||
        name == "pllvm.target_arch_is" || name == "pllvm.target_os_is" ||
        name == "pllvm.target_env_is" || name == "pllvm.str_eq")
      return evaluateBuiltin(name, arguments, sourceLocation);
    Diagnostics.report(DiagnosticID::err_config_function_impure, sourceLocation,
                       {name});
    return reportedError();
  }
  auto it = ConfigFunctions.find(name);
  if (it == ConfigFunctions.end()) {
    Diagnostics.report(DiagnosticID::err_unknown_symbol, sourceLocation,
                       {name});
    return reportedError();
  }
  const ConfigFunction &definition = it->second;
  if (!definition.ReturnsBool) {
    Diagnostics.report(DiagnosticID::err_meta_type, sourceLocation,
                       {"config function '@" + name + "' must return i1"});
    return reportedError();
  }
  if (definition.DefinitionIndex >= useIndex) {
    Diagnostics.report(DiagnosticID::err_config_function_order, sourceLocation,
                       {name});
    return reportedError();
  }
  if (configFunctionImpure(definition)) {
    Diagnostics.report(DiagnosticID::err_config_function_impure, sourceLocation,
                       {name});
    return reportedError();
  }
  meta::FunctionDefinition function;
  function.Name = definition.Name;
  function.Tokens = &Tokens;
  function.ParamsBegin = definition.ParamsBegin;
  function.ParamsEnd = definition.ParamsEnd;
  function.BodyOpen = definition.BodyOpen;
  function.BodyClose = definition.BodyClose;
  function.ReturnKind = meta::ValueKind::Integer;
  function.ReturnBits = 1;
  ConfigRuntime runtime(*this, useIndex, depth + 1);
  meta::Engine engine(runtime, Diagnostics);
  return engine.execute(function, arguments);
}

llvm::Expected<meta::Value>
Pruner::evaluateBuiltin(llvm::StringRef name,
                        llvm::ArrayRef<meta::Value> arguments,
                        SourceLocation location) {
  auto stringArgument = [&](size_t index) -> std::optional<std::string> {
    if (index >= arguments.size() ||
        (arguments[index].Kind != meta::ValueKind::String &&
         arguments[index].Kind != meta::ValueKind::Symbol))
      return std::nullopt;
    return unquote(arguments[index].Text);
  };
  auto integerArgument = [&](size_t index) -> std::optional<uint64_t> {
    if (index >= arguments.size() ||
        arguments[index].Kind != meta::ValueKind::Integer)
      return std::nullopt;
    return arguments[index].Integer.getZExtValue();
  };
  auto invalid = [&](llvm::StringRef expected) {
    Diagnostics.report(
        DiagnosticID::err_meta_type, location,
        {"invalid arguments to '@" + name.str() + "': " + expected.str()});
    return reportedError();
  };
  auto boolValue = [](bool value) {
    return meta::Value::integer(llvm::APInt(1, value ? 1 : 0));
  };
  if (name == "pllvm.cfg") {
    auto value = stringArgument(0);
    if (!value)
      return invalid("expected a string");
    return boolValue(ConfigRef.has(*value));
  }
  if (name == "pllvm.cfg_value") {
    auto value = stringArgument(0);
    if (!value)
      return invalid("expected a string");
    auto configured = ConfigRef.get(*value);
    return meta::Value::text(meta::ValueKind::String,
                             configured ? configured->str() : std::string());
  }
  if (name == "pllvm.llvm_version")
    return meta::Value::integer(llvm::APInt(64, ConfigRef.getLLVMVersion()));
  if (name == "pllvm.llvm_version_full")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getLLVMVersionFull().str());
  if (name == "pllvm.llvm_version_at_least") {
    auto version = integerArgument(0);
    if (!version)
      return invalid("expected an integer");
    return boolValue(ConfigRef.getLLVMVersion() >= *version);
  }
  if (name == "pllvm.target_triple")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getTargetTriple().str());
  if (name == "pllvm.target_arch")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getArch().str());
  if (name == "pllvm.target_os")
    return meta::Value::text(meta::ValueKind::String, ConfigRef.getOS().str());
  if (name == "pllvm.target_env")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getEnvironment().str());
  if (name == "pllvm.target_pointer_width")
    return meta::Value::integer(llvm::APInt(64, ConfigRef.getPointerWidth()));
  if (name == "pllvm.target_cpu")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getTargetCPU().str());
  if (name == "pllvm.target_feature") {
    auto feature = stringArgument(0);
    if (!feature)
      return invalid("expected a string");
    return boolValue(ConfigRef.hasTargetFeature(*feature));
  }
  if (name == "pllvm.feature") {
    auto feature = stringArgument(0);
    if (!feature)
      return invalid("expected a string");
    return boolValue(ConfigRef.evaluate("feature(" + *feature + ")"));
  }
  if (name == "pllvm.target_arch_is") {
    auto value = stringArgument(0);
    if (!value)
      return invalid("expected a string");
    return boolValue(ConfigRef.getArch() == *value);
  }
  if (name == "pllvm.target_os_is") {
    auto value = stringArgument(0);
    if (!value)
      return invalid("expected a string");
    return boolValue(ConfigRef.getOS() == *value);
  }
  if (name == "pllvm.target_env_is") {
    auto value = stringArgument(0);
    if (!value)
      return invalid("expected a string");
    return boolValue(ConfigRef.getEnvironment() == *value);
  }
  if (name == "pllvm.str_eq") {
    auto lhs = stringArgument(0);
    auto rhs = stringArgument(1);
    if (!lhs || !rhs)
      return invalid("expected two strings");
    return boolValue(*lhs == *rhs);
  }
  return invalid("unknown predicate");
}

bool Pruner::configFunctionImpure(const ConfigFunction &definition) const {
  for (uint32_t i = definition.BodyOpen.getRawEncoding() + 1;
       i < definition.BodyClose.getRawEncoding(); ++i) {
    if (keyword(i, "alloca") || keyword(i, "load") || keyword(i, "store") ||
        keyword(i, "quote") || keyword(i, "macro") ||
        keyword(i, "proc_macro") || keyword(i, "template") ||
        keyword(i, "invoke"))
      return true;
  }
  return false;
}

llvm::Expected<meta::Value> ConfigRuntime::findConstant(llvm::StringRef name) {
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "unknown compile-time constant '$" +
                                     name.str() + "'");
}

llvm::Expected<meta::Value>
ConfigRuntime::call(llvm::StringRef callee,
                    llvm::ArrayRef<meta::Value> arguments,
                    TokenIndex location) {
  return P->callConfigFunction(callee, arguments, location, UseIndex, Depth);
}

llvm::Expected<meta::Value>
ConfigRuntime::evaluatePredicate(llvm::StringRef expression,
                                 TokenIndex location) {
  (void)location;
  return meta::Value::integer(
      llvm::APInt(1, P->ConfigRef.evaluate(expression) ? 1 : 0));
}

} // namespace

TokenizedBuffer pruneConditionalTokens(const TokenizedBuffer &tokens,
                                       const Config &config,
                                       DiagnosticEngine &diagnostics) {
  Pruner pruner(tokens, config, diagnostics);
  return pruner.run();
}

} // namespace pllvm
