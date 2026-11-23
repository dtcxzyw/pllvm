// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Interpreter.h"

#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <string>
#include <utility>

namespace pllvm::meta {

namespace {

struct Instruction {
  TokenIndex Begin;
  TokenIndex End;
};

struct Block {
  std::string Label;
  llvm::SmallVector<Instruction, 0> Instructions;
};

struct ParsedFunction {
  llvm::SmallVector<Block, 0> Blocks;
  llvm::StringMap<unsigned> BlockIndex;
  llvm::SmallVector<std::string, 0> ParameterNames;
  llvm::SmallVector<unsigned, 0> ParameterWidths;
};

bool isIntegerType(llvm::StringRef spelling, unsigned &width) {
  if (!spelling.starts_with("i") || spelling.size() < 2)
    return false;
  uint64_t bits = 0;
  if (spelling.drop_front().getAsInteger(10, bits) || bits == 0 ||
      bits > (1u << 23))
    return false;
  width = static_cast<unsigned>(bits);
  return true;
}

class Cursor {
public:
  Cursor(const TokenizedBuffer &tokens, TokenIndex begin, TokenIndex end)
      : Tokens(&tokens), Current(begin), End(end) {}

  bool atEnd() const { return Current.getRawEncoding() > End.getRawEncoding(); }
  TokenIndex getIndex() const { return Current; }
  const Token &peek(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return Tokens->getToken(TokenIndex(index));
  }
  llvm::StringRef spelling(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return Tokens->getSpelling(TokenIndex(index));
  }
  bool at(TokenKind kind) const { return peek().Kind == kind; }
  bool atKeyword(llvm::StringRef text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t count) {
    for (size_t i = 0; i != count; ++i)
      advance();
  }
  bool consume(TokenKind kind) {
    if (!at(kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef text) {
    if (!atKeyword(text))
      return false;
    advance();
    return true;
  }
  const TokenizedBuffer &getTokens() const { return *Tokens; }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

} // namespace

struct Interpreter::Impl {
  Impl(InterpreterHost &host, DiagnosticEngine &diagnostics)
      : Host(host), Diagnostics(diagnostics) {}

  InterpreterHost &Host;
  DiagnosticEngine &Diagnostics;
  llvm::StringMap<llvm::APInt> Cache;
  llvm::StringSet<> Active;
  llvm::DenseMap<const MetaFunctionDefinition *,
                 std::unique_ptr<ParsedFunction>>
      Parsed;

  llvm::Expected<llvm::APInt> evaluate(llvm::StringRef name,
                                       llvm::ArrayRef<llvm::APInt> arguments) {
    const MetaFunctionDefinition *definition = Host.findMetaFunction(name);
    if (!definition)
      return error("unknown meta function '" + name.str() + "'");
    std::string key = makeCacheKey(name, arguments);
    if (auto it = Cache.find(key); it != Cache.end())
      return it->second;
    if (!Active.insert(key).second)
      return error("recursive meta function '" + name.str() + "'");
    auto result = evaluateDefinition(*definition, arguments);
    Active.erase(key);
    if (!result)
      return result.takeError();
    Cache[key] = *result;
    return *result;
  }

  llvm::Error error(const llvm::Twine &message) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   message.str().c_str());
  }

  std::string makeCacheKey(llvm::StringRef name,
                           llvm::ArrayRef<llvm::APInt> arguments) const {
    std::string key = name.str();
    for (const llvm::APInt &argument : arguments) {
      llvm::SmallString<32> text;
      argument.toString(text, 10, true);
      key += ":";
      key += std::to_string(argument.getBitWidth());
      key += ":";
      key += text.str().str();
    }
    return key;
  }

  llvm::Expected<ParsedFunction *>
  parseFunction(const MetaFunctionDefinition &definition) {
    if (definition.Tokens == nullptr)
      return error("meta function has no token buffer");
    auto &slot = Parsed[&definition];
    if (slot)
      return slot.get();
    auto parsed = std::make_unique<ParsedFunction>();
    const TokenizedBuffer &tokens = *definition.Tokens;
    Cursor params(tokens,
                  definition.ParamsBegin.isValid() ? definition.ParamsBegin
                                                   : TokenIndex(0),
                  definition.ParamsEnd.isValid() ? definition.ParamsEnd
                                                 : TokenIndex(0));
    if (definition.ParamsBegin.isValid() &&
        definition.ParamsBegin.getRawEncoding() <=
            definition.ParamsEnd.getRawEncoding()) {
      while (!params.atEnd()) {
        unsigned width = 0;
        if (!isIntegerType(params.spelling(), width)) {
          params.advance();
          continue;
        }
        params.advance();
        if (!params.at(TokenKind::LocalName)) {
          params.advance();
          continue;
        }
        parsed->ParameterNames.push_back(params.spelling().drop_front().str());
        parsed->ParameterWidths.push_back(width);
        params.advance();
        params.consume(TokenKind::Comma);
      }
    }

    uint32_t begin = definition.BodyOpen.getRawEncoding() + 1;
    uint32_t end = definition.BodyClose.getRawEncoding();
    if (begin > end)
      begin = end;
    Block *current = nullptr;
    uint32_t index = begin;
    while (index < end) {
      TokenIndex token(index);
      const Token &kind = tokens.getToken(token);
      if (kind.Kind == TokenKind::Identifier && index + 1 < end &&
          tokens.getToken(TokenIndex(index + 1)).Kind == TokenKind::Colon) {
        Block block;
        block.Label = tokens.getSpelling(token).str();
        parsed->Blocks.push_back(std::move(block));
        parsed->BlockIndex[parsed->Blocks.back().Label] =
            static_cast<unsigned>(parsed->Blocks.size() - 1);
        current = &parsed->Blocks.back();
        index += 2;
        continue;
      }
      if (!current) {
        Block block;
        block.Label = "entry";
        parsed->Blocks.push_back(std::move(block));
        parsed->BlockIndex[parsed->Blocks.back().Label] = 0;
        current = &parsed->Blocks.back();
      }
      TokenIndex start(index);
      uint32_t line = tokens.getLine(start);
      unsigned depth = 0;
      TokenIndex last(index);
      while (index < end) {
        const Token &next = tokens.getToken(TokenIndex(index));
        if (depth == 0 && index != start.getRawEncoding() &&
            tokens.getLine(TokenIndex(index)) > line)
          break;
        if (next.Kind == TokenKind::LParen ||
            next.Kind == TokenKind::LBracket ||
            next.Kind == TokenKind::LBrace || next.Kind == TokenKind::Less)
          ++depth;
        else if (next.Kind == TokenKind::RParen ||
                 next.Kind == TokenKind::RBracket ||
                 next.Kind == TokenKind::RBrace ||
                 next.Kind == TokenKind::Greater) {
          if (depth != 0)
            --depth;
        }
        last = TokenIndex(index);
        ++index;
        if (depth == 0 && index < end &&
            tokens.getToken(TokenIndex(index)).Kind == TokenKind::Identifier &&
            index + 1 < end &&
            tokens.getToken(TokenIndex(index + 1)).Kind == TokenKind::Colon)
          break;
      }
      current->Instructions.push_back({start, last});
    }
    if (parsed->Blocks.empty())
      parsed->Blocks.push_back(Block{"entry", {}});
    slot = std::move(parsed);
    return slot.get();
  }

  llvm::Expected<ParsedFunction *>
  getFunction(const MetaFunctionDefinition &definition) {
    return parseFunction(definition);
  }

  llvm::Expected<llvm::APInt>
  evaluateDefinition(const MetaFunctionDefinition &definition,
                     llvm::ArrayRef<llvm::APInt> arguments) {
    auto functionOrErr = getFunction(definition);
    if (!functionOrErr)
      return functionOrErr.takeError();
    ParsedFunction &function = **functionOrErr;
    if (function.ParameterNames.size() != arguments.size())
      return error("meta function '" + definition.Name +
                   "' argument count mismatch");
    const TokenizedBuffer &tokens = *definition.Tokens;
    llvm::StringMap<llvm::APInt> values;
    for (size_t i = 0; i != arguments.size(); ++i) {
      llvm::APInt value = arguments[i];
      unsigned width = function.ParameterWidths[i];
      if (value.getBitWidth() != width)
        value = value.sextOrTrunc(width);
      values[function.ParameterNames[i]] = value;
    }

    unsigned blockIndex = 0;
    std::string predecessor;
    unsigned steps = 0;
    while (steps++ < 1000000) {
      if (blockIndex >= function.Blocks.size())
        return error("meta function '" + definition.Name +
                     "' has no return block");
      Block &block = function.Blocks[blockIndex];
      bool returned = false;
      bool branched = false;
      unsigned nextBlock = 0;
      std::string nextPredecessor;
      llvm::APInt returnValue(1, 0);
      for (const Instruction &instruction : block.Instructions) {
        Cursor cursor(tokens, instruction.Begin, instruction.End);
        std::string resultName;
        if (cursor.at(TokenKind::LocalName) &&
            cursor.peek(1).Kind == TokenKind::Equal) {
          resultName = cursor.spelling().drop_front().str();
          cursor.advance(2);
        }
        if (cursor.atEnd())
          continue;
        llvm::StringRef opcode = cursor.spelling();
        TokenIndex location = cursor.getIndex();
        cursor.advance();

        if (opcode == "ret") {
          if (cursor.atKeyword("void")) {
            return llvm::APInt(1, 0);
          }
          unsigned width = 0;
          if (!parseType(cursor, width))
            return errorAt("expected an integer return type", location);
          auto value = parseValue(cursor, width, values, location);
          if (!value)
            return value.takeError();
          return *value;
        }
        if (opcode == "br") {
          if (cursor.consumeKeyword("label")) {
            if (!cursor.at(TokenKind::LocalName))
              return errorAt("expected a branch target", location);
            nextPredecessor = block.Label;
            auto found =
                function.BlockIndex.find(cursor.spelling().drop_front().str());
            if (found == function.BlockIndex.end())
              return errorAt("unknown block '" + nextPredecessor + "'",
                             location);
            nextBlock = found->second;
            branched = true;
            returned = true;
            break;
          }
          unsigned width = 0;
          if (!parseType(cursor, width))
            return errorAt("expected a branch condition type", location);
          auto condition = parseValue(cursor, width, values, location);
          if (!condition)
            return condition.takeError();
          if (!cursor.consume(TokenKind::Comma))
            return errorAt("expected ',' in a conditional branch", location);
          if (!cursor.consumeKeyword("label"))
            return errorAt("expected 'label'", location);
          if (!cursor.at(TokenKind::LocalName))
            return errorAt("expected a branch target", location);
          std::string trueTarget = cursor.spelling().drop_front().str();
          cursor.advance();
          cursor.consume(TokenKind::Comma);
          cursor.consumeKeyword("label");
          if (!cursor.at(TokenKind::LocalName))
            return errorAt("expected a branch target", location);
          std::string falseTarget = cursor.spelling().drop_front().str();
          std::string target = condition->isZero() ? falseTarget : trueTarget;
          auto found = function.BlockIndex.find(target);
          if (found == function.BlockIndex.end())
            return errorAt("unknown block '" + target + "'", location);
          nextBlock = found->second;
          nextPredecessor = block.Label;
          branched = true;
          returned = true;
          break;
        }
        if (opcode == "unreachable")
          return errorAt("reached unreachable in meta function", location);
        if (opcode == "phi") {
          if (predecessor.empty())
            return errorAt("phi without a predecessor", location);
          unsigned width = 0;
          if (!parseType(cursor, width))
            return errorAt("expected a phi type", location);
          llvm::APInt selected(width, 0);
          bool foundValue = false;
          while (!cursor.atEnd()) {
            if (!cursor.consume(TokenKind::LBracket))
              break;
            auto value = parseValue(cursor, width, values, location);
            if (!value)
              return value.takeError();
            cursor.consume(TokenKind::Comma);
            if (!cursor.at(TokenKind::LocalName))
              return errorAt("expected a phi predecessor", location);
            std::string label = cursor.spelling().drop_front().str();
            cursor.advance();
            cursor.consume(TokenKind::RBracket);
            if (label == predecessor) {
              selected = *value;
              foundValue = true;
            }
            if (!cursor.consume(TokenKind::Comma))
              break;
          }
          if (!foundValue)
            return errorAt("phi has no incoming value for '" + predecessor +
                               "'",
                           location);
          values[resultName] = selected;
          continue;
        }
        if (opcode == "icmp") {
          llvm::StringRef predicate = cursor.spelling();
          cursor.advance();
          unsigned width = 0;
          if (!parseType(cursor, width))
            return errorAt("expected an icmp operand type", location);
          auto lhs = parseValue(cursor, width, values, location);
          if (!lhs)
            return lhs.takeError();
          cursor.consume(TokenKind::Comma);
          auto rhs = parseValue(cursor, width, values, location);
          if (!rhs)
            return rhs.takeError();
          bool result = false;
          if (predicate == "eq")
            result = *lhs == *rhs;
          else if (predicate == "ne")
            result = *lhs != *rhs;
          else if (predicate == "ugt")
            result = lhs->ugt(*rhs);
          else if (predicate == "uge")
            result = lhs->uge(*rhs);
          else if (predicate == "ult")
            result = lhs->ult(*rhs);
          else if (predicate == "ule")
            result = lhs->ule(*rhs);
          else if (predicate == "sgt")
            result = lhs->sgt(*rhs);
          else if (predicate == "sge")
            result = lhs->sge(*rhs);
          else if (predicate == "slt")
            result = lhs->slt(*rhs);
          else if (predicate == "sle")
            result = lhs->sle(*rhs);
          else
            return errorAt("unsupported icmp predicate '" + predicate + "'",
                           location);
          values[resultName] = llvm::APInt(1, result ? 1 : 0);
          continue;
        }
        if (opcode == "select") {
          unsigned conditionWidth = 0;
          if (!parseType(cursor, conditionWidth))
            return errorAt("expected a select condition type", location);
          auto condition = parseValue(cursor, conditionWidth, values, location);
          if (!condition)
            return condition.takeError();
          cursor.consume(TokenKind::Comma);
          unsigned width = 0;
          if (!parseType(cursor, width))
            return errorAt("expected a select value type", location);
          auto trueValue = parseValue(cursor, width, values, location);
          if (!trueValue)
            return trueValue.takeError();
          cursor.consume(TokenKind::Comma);
          auto falseValue = parseValue(cursor, width, values, location);
          if (!falseValue)
            return falseValue.takeError();
          values[resultName] = condition->isZero() ? *falseValue : *trueValue;
          continue;
        }
        if (opcode == "call") {
          auto value = evaluateCall(cursor, values, location);
          if (!value)
            return value.takeError();
          if (!resultName.empty())
            values[resultName] = *value;
          continue;
        }
        if (opcode == "switch") {
          unsigned width = 0;
          if (!parseType(cursor, width))
            return errorAt("expected a switch condition type", location);
          auto condition = parseValue(cursor, width, values, location);
          if (!condition)
            return condition.takeError();
          cursor.consume(TokenKind::Comma);
          cursor.consumeKeyword("label");
          if (!cursor.at(TokenKind::LocalName))
            return errorAt("expected a switch default target", location);
          std::string target = cursor.spelling().drop_front().str();
          cursor.advance();
          if (cursor.consume(TokenKind::LBracket)) {
            while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
              unsigned caseWidth = 0;
              if (!parseType(cursor, caseWidth))
                break;
              auto caseValue = parseValue(cursor, caseWidth, values, location);
              if (!caseValue)
                return caseValue.takeError();
              cursor.consume(TokenKind::Comma);
              cursor.consumeKeyword("label");
              if (!cursor.at(TokenKind::LocalName))
                break;
              std::string caseTarget = cursor.spelling().drop_front().str();
              cursor.advance();
              if (*caseValue == *condition)
                target = caseTarget;
              cursor.consume(TokenKind::Comma);
            }
          }
          auto found = function.BlockIndex.find(target);
          if (found == function.BlockIndex.end())
            return errorAt("unknown block '" + target + "'", location);
          nextBlock = found->second;
          nextPredecessor = block.Label;
          branched = true;
          returned = true;
          break;
        }

        llvm::StringRef operation = opcode;
        while (cursor.at(TokenKind::Identifier) &&
               llvm::StringSwitch<bool>(cursor.spelling())
                   .Cases({"nuw", "nsw", "exact", "nneg"}, true)
                   .Default(false))
          cursor.advance();
        unsigned width = 0;
        if (!parseType(cursor, width))
          return errorAt("expected an integer type in '" + operation + "'",
                         location);
        auto lhs = parseValue(cursor, width, values, location);
        if (!lhs)
          return lhs.takeError();
        if (operation == "zext" || operation == "sext" ||
            operation == "trunc" || operation == "bitcast" ||
            operation == "freeze") {
          unsigned targetWidth = width;
          if (cursor.consumeKeyword("to")) {
            if (parseType(cursor, targetWidth)) {
              width = targetWidth;
            }
          }
          llvm::APInt result = *lhs;
          if (operation == "zext")
            result = result.zext(width);
          else if (operation == "sext")
            result = result.sext(width);
          else if (operation == "trunc")
            result = result.trunc(width);
          else if (operation == "bitcast" && result.getBitWidth() != width)
            result = result.sextOrTrunc(width);
          values[resultName] = result;
          continue;
        }
        if (operation == "not") {
          values[resultName] = ~*lhs;
          continue;
        }
        cursor.consume(TokenKind::Comma);
        auto rhs = parseValue(cursor, width, values, location);
        if (!rhs)
          return rhs.takeError();
        llvm::APInt result(width, 0);
        if (operation == "add")
          result = *lhs + *rhs;
        else if (operation == "sub")
          result = *lhs - *rhs;
        else if (operation == "mul")
          result = *lhs * *rhs;
        else if (operation == "udiv")
          result = rhs->isZero() ? llvm::APInt(width, 0) : lhs->udiv(*rhs);
        else if (operation == "sdiv")
          result = rhs->isZero() ? llvm::APInt(width, 0) : lhs->sdiv(*rhs);
        else if (operation == "urem")
          result = rhs->isZero() ? llvm::APInt(width, 0) : lhs->urem(*rhs);
        else if (operation == "srem")
          result = rhs->isZero() ? llvm::APInt(width, 0) : lhs->srem(*rhs);
        else if (operation == "shl")
          result = lhs->shl(rhs->getLimitedValue(width - 1));
        else if (operation == "lshr")
          result = lhs->lshr(rhs->getLimitedValue(width - 1));
        else if (operation == "ashr")
          result = lhs->ashr(rhs->getLimitedValue(width - 1));
        else if (operation == "and")
          result = *lhs & *rhs;
        else if (operation == "or")
          result = *lhs | *rhs;
        else if (operation == "xor")
          result = *lhs ^ *rhs;
        else
          return errorAt("unsupported meta instruction '" + operation + "'",
                         location);
        if ((operation == "udiv" || operation == "sdiv" ||
             operation == "urem" || operation == "srem") &&
            rhs->isZero())
          return errorAt("division by zero in meta function", location);
        values[resultName] = result;
        continue;
      }
      if (returned) {
        if (!branched)
          return returnValue;
        predecessor = nextPredecessor;
        blockIndex = nextBlock;
        continue;
      }
      return error("meta function '" + definition.Name +
                   "' fell off the end of block '" + block.Label + "'");
    }
    return error("meta function '" + definition.Name +
                 "' exceeded the evaluation step limit");
  }

  bool parseType(Cursor &cursor, unsigned &width) {
    width = 0;
    if (cursor.atKeyword("void")) {
      cursor.advance();
      return false;
    }
    if (!cursor.at(TokenKind::Identifier))
      return false;
    if (!isIntegerType(cursor.spelling(), width))
      return false;
    cursor.advance();
    return true;
  }

  llvm::Expected<llvm::APInt>
  parseValue(Cursor &cursor, unsigned width,
             const llvm::StringMap<llvm::APInt> &values, TokenIndex location) {
    if (cursor.at(TokenKind::LocalName)) {
      llvm::StringRef name = cursor.spelling().drop_front();
      cursor.advance();
      auto found = values.find(name);
      if (found == values.end())
        return errorAt("unknown meta value '%" + name.str() + "'", location);
      llvm::APInt value = found->second;
      return value.sextOrTrunc(width);
    }
    if (cursor.at(TokenKind::MetaName)) {
      llvm::StringRef name = cursor.spelling().drop_front();
      cursor.advance();
      auto constant = Host.findMetaConstant(name);
      if (!constant)
        return errorAt("unknown meta constant '$" + name.str() + "'", location);
      return constant->sextOrTrunc(width);
    }
    bool negative = false;
    if (cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Plus)) {
      negative = cursor.at(TokenKind::Minus);
      cursor.advance();
    }
    if (cursor.atKeyword("true") || cursor.atKeyword("false")) {
      bool value = cursor.atKeyword("true");
      cursor.advance();
      return llvm::APInt(width, value ? 1 : 0);
    }
    if (cursor.atKeyword("undef") || cursor.atKeyword("poison")) {
      cursor.advance();
      return llvm::APInt(width, 0);
    }
    if (!cursor.at(TokenKind::Integer))
      return errorAt("expected an integer meta value", location);
    llvm::StringRef text = cursor.spelling();
    cursor.advance();
    unsigned radix = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
      text = text.drop_front(2);
      radix = 16;
    } else if (text.starts_with("u0x") || text.starts_with("s0x")) {
      text = text.drop_front(3);
      radix = 16;
    }
    llvm::APInt value(width, text, radix);
    if (negative)
      value = -value;
    return value;
  }

  llvm::Expected<llvm::APInt>
  evaluateCall(Cursor &cursor, const llvm::StringMap<llvm::APInt> &values,
               TokenIndex location) {
    while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
      cursor.advance();
    if (!cursor.at(TokenKind::GlobalName))
      return errorAt("expected a meta function callee", location);
    std::string callee = cursor.spelling().drop_front().str();
    cursor.advance();
    llvm::SmallVector<llvm::APInt, 4> arguments;
    if (!cursor.consume(TokenKind::LParen))
      return errorAt("expected '(' in a meta call", location);
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      unsigned width = 0;
      if (!parseType(cursor, width))
        return errorAt("meta call arguments must be integers", location);
      auto value = parseValue(cursor, width, values, location);
      if (!value)
        return value.takeError();
      arguments.push_back(*value);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    return evaluate(callee, arguments);
  }

  llvm::Error errorAt(const llvm::Twine &message, TokenIndex location) {
    (void)location;
    return error(message);
  }
};

Interpreter::Interpreter(InterpreterHost &host, DiagnosticEngine &diagnostics)
    : P(std::make_unique<Impl>(host, diagnostics)) {}

Interpreter::~Interpreter() = default;

llvm::Expected<llvm::APInt>
Interpreter::evaluate(llvm::StringRef name,
                      llvm::ArrayRef<llvm::APInt> arguments) {
  return P->evaluate(name, arguments);
}

} // namespace pllvm::meta
