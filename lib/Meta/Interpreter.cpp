// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Interpreter.h"

#include "pllvm/SemIR/SemIR.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/raw_ostream.h"

#include <string>
#include <utility>
#include <vector>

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
  llvm::SmallVector<unsigned, 0> ParameterTypes;
};

struct TypeInfo {
  enum class Kind { Integer, Float, Void, Aggregate } Kind = Kind::Integer;
  unsigned Bits = 64;
  semir::FloatKind FloatKind = semir::FloatKind::Double;

  bool isInteger() const { return Kind == Kind::Integer; }
  bool isFloat() const { return Kind == Kind::Float; }
  bool isVoid() const { return Kind == Kind::Void; }
  bool isAggregate() const { return Kind == Kind::Aggregate; }
};

struct Value {
  enum class Kind { Integer, Float, Aggregate } Kind = Kind::Integer;
  llvm::APInt Integer;
  llvm::APFloat Float;
  std::vector<Value> Elements;

  Value() : Integer(64, 0), Float(llvm::APFloat::IEEEdouble()) {}

  static Value integer(llvm::APInt value) {
    Value result;
    result.Kind = Kind::Integer;
    result.Integer = std::move(value);
    return result;
  }
  static Value floating(llvm::APFloat value) {
    Value result;
    result.Kind = Kind::Float;
    result.Float = std::move(value);
    return result;
  }
  static Value aggregate(std::vector<Value> elements) {
    Value result;
    result.Kind = Kind::Aggregate;
    result.Elements = std::move(elements);
    return result;
  }
};

const llvm::fltSemantics &floatSemantics(semir::FloatKind kind) {
  switch (kind) {
  case semir::FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case semir::FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case semir::FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case semir::FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  case semir::FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case semir::FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case semir::FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  return llvm::APFloat::IEEEdouble();
}

bool isIntegerTypeName(llvm::StringRef spelling, unsigned &bits) {
  if (!spelling.starts_with("i") || spelling.size() < 2)
    return false;
  uint64_t value = 0;
  if (spelling.drop_front().getAsInteger(10, value) || value == 0 ||
      value > (1u << 23))
    return false;
  bits = static_cast<unsigned>(value);
  return true;
}

bool isFloatTypeName(llvm::StringRef spelling, semir::FloatKind &kind) {
  if (spelling == "half")
    kind = semir::FloatKind::Half;
  else if (spelling == "bfloat")
    kind = semir::FloatKind::BFloat;
  else if (spelling == "float")
    kind = semir::FloatKind::Float;
  else if (spelling == "double")
    kind = semir::FloatKind::Double;
  else if (spelling == "x86_fp80")
    kind = semir::FloatKind::X86_FP80;
  else if (spelling == "fp128")
    kind = semir::FloatKind::FP128;
  else if (spelling == "ppc_fp128")
    kind = semir::FloatKind::PPC_FP128;
  else
    return false;
  return true;
}

Value zeroValue(const TypeInfo &type) {
  if (type.isFloat()) {
    llvm::APFloat value =
        llvm::APFloat::getZero(floatSemantics(type.FloatKind));
    return Value::floating(std::move(value));
  }
  if (type.isAggregate())
    return Value::aggregate({});
  if (type.isVoid())
    return Value::integer(llvm::APInt(1, 0));
  return Value::integer(llvm::APInt(type.Bits ? type.Bits : 1, 0));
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
  const TokenizedBuffer *ActiveTokens = nullptr;
  std::string ActiveFunctionName;

  static uint64_t blockAddressValue(llvm::StringRef function,
                                    llvm::StringRef block) {
    uint64_t hash = 1469598103934665603ull;
    for (char c : function) {
      hash ^= static_cast<unsigned char>(c);
      hash *= 1099511628211ull;
    }
    hash ^= 0xff;
    hash *= 1099511628211ull;
    for (char c : block) {
      hash ^= static_cast<unsigned char>(c);
      hash *= 1099511628211ull;
    }
    return hash;
  }
  llvm::StringMap<Value> Cache;
  llvm::StringSet<> Active;
  llvm::DenseMap<const MetaFunctionDefinition *,
                 std::unique_ptr<ParsedFunction>>
      Parsed;

  llvm::Error error(const llvm::Twine &message) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   message.str().c_str());
  }

  llvm::Error errorAt(const llvm::Twine &message, TokenIndex location) {
    if (ActiveTokens && location.isValid()) {
      uint32_t line = ActiveTokens->getLine(location);
      const Token &token = ActiveTokens->getToken(location);
      uint32_t column = 1;
      if (const SourceManager *manager = &ActiveTokens->getSourceManager()) {
        SourceLocation sourceLocation =
            manager->getLocation(ActiveTokens->getFileID(), token.Offset);
        column = manager->getLineCol(sourceLocation).column;
      }
      return error(message + " at line " + llvm::Twine(line) + ":" +
                   llvm::Twine(column));
    }
    return error(message);
  }

  std::string valueKey(const Value &value) const {
    switch (value.Kind) {
    case Value::Kind::Integer: {
      llvm::SmallString<32> text;
      value.Integer.toString(text, 10, true);
      return "i" + std::to_string(value.Integer.getBitWidth()) + ":" +
             text.str().str();
    }
    case Value::Kind::Float: {
      llvm::APInt bits = value.Float.bitcastToAPInt();
      llvm::SmallString<32> text;
      bits.toString(text, 16, false);
      return "f" + std::to_string(bits.getBitWidth()) + ":" + text.str().str();
    }
    case Value::Kind::Aggregate: {
      std::string key = "a[";
      for (const Value &element : value.Elements)
        key += valueKey(element) + ",";
      key += "]";
      return key;
    }
    }
    return {};
  }

  std::string makeCacheKey(llvm::StringRef name,
                           llvm::ArrayRef<Value> arguments) const {
    std::string key = name.str();
    for (const Value &argument : arguments)
      key += ":" + valueKey(argument);
    return key;
  }

  llvm::Expected<Value> evaluate(llvm::StringRef name,
                                 llvm::ArrayRef<Value> arguments) {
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
        TypeInfo type;
        if (!parseType(params, type))
          break;
        if (!params.at(TokenKind::LocalName)) {
          params.advance();
          continue;
        }
        parsed->ParameterNames.push_back(params.spelling().drop_front().str());
        parsed->ParameterTypes.push_back(
            type.isFloat()
                ? (0x80000000u | static_cast<unsigned>(type.FloatKind))
                : type.Bits);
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

  llvm::Expected<Value>
  evaluateDefinition(const MetaFunctionDefinition &definition,
                     llvm::ArrayRef<Value> arguments) {
    auto functionOrErr = getFunction(definition);
    if (!functionOrErr)
      return functionOrErr.takeError();
    ParsedFunction &function = **functionOrErr;
    if (function.ParameterNames.size() != arguments.size())
      return error("meta function '" + definition.Name +
                   "' argument count mismatch");
    const TokenizedBuffer &tokens = *definition.Tokens;
    llvm::StringMap<Value> values;
    for (size_t i = 0; i != arguments.size(); ++i) {
      unsigned encodedType = function.ParameterTypes[i];
      Value value = arguments[i];
      if ((encodedType & 0x80000000u) == 0 &&
          value.Kind == Value::Kind::Integer)
        value.Integer = value.Integer.sextOrTrunc(encodedType);
      values[function.ParameterNames[i]] = std::move(value);
    }
    llvm::DenseMap<uint64_t, Value> memory;
    uint64_t nextAddress = 1;
    ActiveTokens = &tokens;
    ActiveFunctionName = definition.Name;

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
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a meta return type", location);
          if (type.isVoid())
            return Value::integer(llvm::APInt(1, 0));
          auto value =
              parseValue(cursor, type, values, memory, nextAddress, location);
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
                function.BlockIndex.find(cursor.spelling().drop_front());
            if (found == function.BlockIndex.end())
              return errorAt("unknown block", location);
            cursor.advance();
            nextBlock = found->second;
            branched = true;
            returned = true;
            break;
          }
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a branch condition type", location);
          auto condition =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!condition)
            return condition.takeError();
          if (condition->Kind != Value::Kind::Integer)
            return errorAt("branch condition must be an integer", location);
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
          std::string target =
              condition->Integer.isZero() ? falseTarget : trueTarget;
          auto found = function.BlockIndex.find(target);
          if (found == function.BlockIndex.end())
            return errorAt("unknown block", location);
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
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a phi type", location);
          Value selected = zeroValue(type);
          bool foundValue = false;
          while (!cursor.atEnd()) {
            if (!cursor.consume(TokenKind::LBracket))
              break;
            auto value =
                parseValue(cursor, type, values, memory, nextAddress, location);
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
            return errorAt("phi has no incoming value", location);
          values[resultName] = std::move(selected);
          continue;
        }
        if (opcode == "icmp" || opcode == "fcmp") {
          llvm::StringRef predicate = cursor.spelling();
          cursor.advance();
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a comparison operand type", location);
          auto lhs =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!lhs)
            return lhs.takeError();
          cursor.consume(TokenKind::Comma);
          auto rhs =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!rhs)
            return rhs.takeError();
          bool result = false;
          if (opcode == "icmp") {
            if (lhs->Kind != Value::Kind::Integer ||
                rhs->Kind != Value::Kind::Integer)
              return errorAt("icmp operands must be integers", location);
            if (predicate == "eq")
              result = lhs->Integer == rhs->Integer;
            else if (predicate == "ne")
              result = lhs->Integer != rhs->Integer;
            else if (predicate == "ugt")
              result = lhs->Integer.ugt(rhs->Integer);
            else if (predicate == "uge")
              result = lhs->Integer.uge(rhs->Integer);
            else if (predicate == "ult")
              result = lhs->Integer.ult(rhs->Integer);
            else if (predicate == "ule")
              result = lhs->Integer.ule(rhs->Integer);
            else if (predicate == "sgt")
              result = lhs->Integer.sgt(rhs->Integer);
            else if (predicate == "sge")
              result = lhs->Integer.sge(rhs->Integer);
            else if (predicate == "slt")
              result = lhs->Integer.slt(rhs->Integer);
            else if (predicate == "sle")
              result = lhs->Integer.sle(rhs->Integer);
            else
              return errorAt("unsupported icmp predicate", location);
          } else {
            if (lhs->Kind != Value::Kind::Float ||
                rhs->Kind != Value::Kind::Float)
              return errorAt("fcmp operands must be floats", location);
            llvm::APFloat::cmpResult cmp = lhs->Float.compare(rhs->Float);
            bool unordered = cmp == llvm::APFloat::cmpUnordered;
            bool equal = cmp == llvm::APFloat::cmpEqual;
            bool less = cmp == llvm::APFloat::cmpLessThan;
            bool greater = cmp == llvm::APFloat::cmpGreaterThan;
            if (predicate == "false")
              result = false;
            else if (predicate == "true")
              result = true;
            else if (predicate == "oeq")
              result = !unordered && equal;
            else if (predicate == "one")
              result = !unordered && !equal;
            else if (predicate == "olt")
              result = !unordered && less;
            else if (predicate == "ole")
              result = !unordered && (less || equal);
            else if (predicate == "ogt")
              result = !unordered && greater;
            else if (predicate == "oge")
              result = !unordered && (greater || equal);
            else if (predicate == "ord")
              result = !unordered;
            else if (predicate == "ueq")
              result = unordered || equal;
            else if (predicate == "une")
              result = unordered || !equal;
            else if (predicate == "ult")
              result = unordered || less;
            else if (predicate == "ule")
              result = unordered || less || equal;
            else if (predicate == "ugt")
              result = unordered || greater;
            else if (predicate == "uge")
              result = unordered || greater || equal;
            else if (predicate == "uno")
              result = unordered;
            else
              return errorAt("unsupported fcmp predicate", location);
          }
          values[resultName] = Value::integer(llvm::APInt(1, result ? 1 : 0));
          continue;
        }
        if (opcode == "select") {
          TypeInfo conditionType;
          if (!parseType(cursor, conditionType))
            return errorAt("expected a select condition type", location);
          auto condition = parseValue(cursor, conditionType, values, memory,
                                      nextAddress, location);
          if (!condition)
            return condition.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a select value type", location);
          auto trueValue =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!trueValue)
            return trueValue.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo falseType;
          if (!parseType(cursor, falseType))
            return errorAt("expected a select value type", location);
          auto falseValue = parseValue(cursor, falseType, values, memory,
                                       nextAddress, location);
          if (!falseValue)
            return falseValue.takeError();
          values[resultName] = condition->Kind == Value::Kind::Integer &&
                                       !condition->Integer.isZero()
                                   ? *trueValue
                                   : *falseValue;
          continue;
        }
        if (opcode == "call") {
          auto value =
              evaluateCall(cursor, values, memory, nextAddress, location);
          if (!value)
            return value.takeError();
          if (!resultName.empty())
            values[resultName] = *value;
          continue;
        }
        if (opcode == "switch") {
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a switch condition type", location);
          auto condition =
              parseValue(cursor, type, values, memory, nextAddress, location);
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
              TypeInfo caseType;
              if (!parseType(cursor, caseType))
                break;
              auto caseValue = parseValue(cursor, caseType, values, memory,
                                          nextAddress, location);
              if (!caseValue)
                return caseValue.takeError();
              cursor.consume(TokenKind::Comma);
              cursor.consumeKeyword("label");
              if (!cursor.at(TokenKind::LocalName))
                break;
              std::string caseTarget = cursor.spelling().drop_front().str();
              cursor.advance();
              if (condition->Kind == Value::Kind::Integer &&
                  caseValue->Kind == Value::Kind::Integer &&
                  caseValue->Integer == condition->Integer)
                target = caseTarget;
              cursor.consume(TokenKind::Comma);
            }
          }
          auto found = function.BlockIndex.find(target);
          if (found == function.BlockIndex.end())
            return errorAt("unknown block", location);
          nextBlock = found->second;
          nextPredecessor = block.Label;
          branched = true;
          returned = true;
          break;
        }

        if (opcode == "indirectbr") {
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected an indirectbr address type", location);
          auto address =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!address)
            return address.takeError();
          if (address->Kind != Value::Kind::Integer)
            return errorAt("indirectbr address must be an integer", location);
          cursor.consume(TokenKind::Comma);
          std::string target;
          if (cursor.consume(TokenKind::LBracket)) {
            uint64_t wanted = address->Integer.getZExtValue();
            while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
              if (cursor.consumeKeyword("label") &&
                  cursor.at(TokenKind::LocalName)) {
                std::string label = cursor.spelling().drop_front().str();
                if (blockAddressValue(definition.Name, label) == wanted)
                  target = label;
                cursor.advance();
              }
              if (!cursor.consume(TokenKind::Comma))
                break;
            }
            cursor.consume(TokenKind::RBracket);
          }
          if (target.empty())
            return errorAt("indirectbr target is not in the destination list",
                           location);
          auto found = function.BlockIndex.find(target);
          if (found == function.BlockIndex.end())
            return errorAt("unknown block", location);
          nextBlock = found->second;
          nextPredecessor = block.Label;
          branched = true;
          returned = true;
          break;
        }

        if (opcode == "extractvalue") {
          TypeInfo aggregateType;
          if (!parseType(cursor, aggregateType))
            return errorAt("expected an aggregate type", location);
          auto aggregate = parseValue(cursor, aggregateType, values, memory,
                                      nextAddress, location);
          if (!aggregate)
            return aggregate.takeError();
          cursor.consume(TokenKind::Comma);
          uint64_t index = 0;
          if (cursor.at(TokenKind::Integer))
            cursor.spelling().getAsInteger(10, index);
          cursor.advance();
          if (aggregate->Kind != Value::Kind::Aggregate ||
              index >= aggregate->Elements.size())
            return errorAt("extractvalue index out of range", location);
          values[resultName] = aggregate->Elements[index];
          continue;
        }
        if (opcode == "insertvalue") {
          TypeInfo aggregateType;
          if (!parseType(cursor, aggregateType))
            return errorAt("expected an aggregate type", location);
          auto aggregate = parseValue(cursor, aggregateType, values, memory,
                                      nextAddress, location);
          if (!aggregate)
            return aggregate.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo elementType;
          if (!parseType(cursor, elementType))
            return errorAt("expected an inserted element type", location);
          auto element = parseValue(cursor, elementType, values, memory,
                                    nextAddress, location);
          if (!element)
            return element.takeError();
          cursor.consume(TokenKind::Comma);
          uint64_t index = 0;
          if (cursor.at(TokenKind::Integer))
            cursor.spelling().getAsInteger(10, index);
          cursor.advance();
          if (aggregate->Kind != Value::Kind::Aggregate)
            return errorAt("insertvalue requires an aggregate", location);
          std::vector<Value> elements = aggregate->Elements;
          while (elements.size() <= index)
            elements.push_back(zeroValue(TypeInfo()));
          elements[index] = *element;
          values[resultName] = Value::aggregate(std::move(elements));
          continue;
        }
        if (opcode == "extractelement") {
          TypeInfo vectorType;
          if (!parseType(cursor, vectorType))
            return errorAt("expected a vector type", location);
          auto vector = parseValue(cursor, vectorType, values, memory,
                                   nextAddress, location);
          if (!vector)
            return vector.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo indexType;
          if (!parseType(cursor, indexType))
            return errorAt("expected an index type", location);
          auto index = parseValue(cursor, indexType, values, memory,
                                  nextAddress, location);
          if (!index)
            return index.takeError();
          if (vector->Kind != Value::Kind::Aggregate ||
              index->Kind != Value::Kind::Integer)
            return errorAt("extractelement requires a vector and an integer",
                           location);
          uint64_t position = index->Integer.getZExtValue();
          if (position >= vector->Elements.size())
            return errorAt("extractelement index out of range", location);
          values[resultName] = vector->Elements[position];
          continue;
        }
        if (opcode == "insertelement") {
          TypeInfo vectorType;
          if (!parseType(cursor, vectorType))
            return errorAt("expected a vector type", location);
          auto vector = parseValue(cursor, vectorType, values, memory,
                                   nextAddress, location);
          if (!vector)
            return vector.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo elementType;
          if (!parseType(cursor, elementType))
            return errorAt("expected an element type", location);
          auto element = parseValue(cursor, elementType, values, memory,
                                    nextAddress, location);
          if (!element)
            return element.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo indexType;
          if (!parseType(cursor, indexType))
            return errorAt("expected an index type", location);
          auto index = parseValue(cursor, indexType, values, memory,
                                  nextAddress, location);
          if (!index)
            return index.takeError();
          if (vector->Kind != Value::Kind::Aggregate ||
              index->Kind != Value::Kind::Integer)
            return errorAt("insertelement requires a vector and an integer",
                           location);
          uint64_t position = index->Integer.getZExtValue();
          std::vector<Value> elements = vector->Elements;
          while (elements.size() <= position)
            elements.push_back(zeroValue(TypeInfo()));
          elements[position] = *element;
          values[resultName] = Value::aggregate(std::move(elements));
          continue;
        }
        if (opcode == "shufflevector") {
          TypeInfo vectorType;
          if (!parseType(cursor, vectorType))
            return errorAt("expected a vector type", location);
          auto first = parseValue(cursor, vectorType, values, memory,
                                  nextAddress, location);
          if (!first)
            return first.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo secondType;
          if (!parseType(cursor, secondType))
            return errorAt("expected a second vector type", location);
          auto second = parseValue(cursor, secondType, values, memory,
                                   nextAddress, location);
          if (!second)
            return second.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo maskType;
          if (!parseType(cursor, maskType))
            return errorAt("expected a mask type", location);
          auto mask = parseValue(cursor, maskType, values, memory, nextAddress,
                                 location);
          if (!mask)
            return mask.takeError();
          if (first->Kind != Value::Kind::Aggregate ||
              second->Kind != Value::Kind::Aggregate ||
              mask->Kind != Value::Kind::Aggregate)
            return errorAt("shufflevector requires vectors and a mask",
                           location);
          std::vector<Value> combined = first->Elements;
          combined.insert(combined.end(), second->Elements.begin(),
                          second->Elements.end());
          std::vector<Value> result;
          for (const Value &entry : mask->Elements) {
            if (entry.Kind != Value::Kind::Integer)
              return errorAt("shuffle mask must contain integers", location);
            uint64_t index = entry.Integer.getZExtValue();
            if ((entry.Integer.getBitWidth() > 0 &&
                 entry.Integer.isAllOnes()) ||
                index >= combined.size()) {
              result.push_back(zeroValue(TypeInfo()));
              continue;
            }
            result.push_back(combined[index]);
          }
          values[resultName] = Value::aggregate(std::move(result));
          continue;
        }
        if (opcode == "alloca") {
          TypeInfo allocatedType;
          if (!parseType(cursor, allocatedType))
            return errorAt("expected an allocated type", location);
          uint64_t address = nextAddress++;
          memory[address] = zeroValue(allocatedType);
          values[resultName] = Value::integer(llvm::APInt(64, address));
          continue;
        }
        if (opcode == "load") {
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a loaded type", location);
          cursor.consume(TokenKind::Comma);
          TypeInfo pointerType;
          parseType(cursor, pointerType);
          auto pointer = parseValue(cursor, pointerType, values, memory,
                                    nextAddress, location);
          if (!pointer)
            return pointer.takeError();
          if (pointer->Kind != Value::Kind::Integer)
            return errorAt("load pointer must be an integer address", location);
          auto found = memory.find(pointer->Integer.getZExtValue());
          values[resultName] =
              found == memory.end() ? zeroValue(type) : found->second;
          continue;
        }
        if (opcode == "store") {
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a stored type", location);
          auto value =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!value)
            return value.takeError();
          cursor.consume(TokenKind::Comma);
          TypeInfo pointerType;
          parseType(cursor, pointerType);
          auto pointer = parseValue(cursor, pointerType, values, memory,
                                    nextAddress, location);
          if (!pointer)
            return pointer.takeError();
          if (pointer->Kind != Value::Kind::Integer)
            return errorAt("store pointer must be an integer address",
                           location);
          memory[pointer->Integer.getZExtValue()] = *value;
          continue;
        }
        if (opcode == "getelementptr") {
          TypeInfo sourceType;
          if (!parseType(cursor, sourceType))
            return errorAt("expected a gep source type", location);
          cursor.consume(TokenKind::Comma);
          TypeInfo pointerType;
          parseType(cursor, pointerType);
          auto pointer = parseValue(cursor, pointerType, values, memory,
                                    nextAddress, location);
          if (!pointer)
            return pointer.takeError();
          uint64_t offset = 0;
          while (cursor.consume(TokenKind::Comma)) {
            TypeInfo indexType;
            if (!parseType(cursor, indexType))
              break;
            auto index = parseValue(cursor, indexType, values, memory,
                                    nextAddress, location);
            if (!index)
              return index.takeError();
            if (index->Kind == Value::Kind::Integer)
              offset += index->Integer.getZExtValue();
          }
          uint64_t address = pointer->Kind == Value::Kind::Integer
                                 ? pointer->Integer.getZExtValue()
                                 : 0;
          values[resultName] =
              Value::integer(llvm::APInt(64, address + offset));
          continue;
        }
        if (opcode == "freeze") {
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a freeze type", location);
          auto value =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!value)
            return value.takeError();
          values[resultName] = *value;
          continue;
        }

        llvm::StringRef operation = opcode;
        while (cursor.at(TokenKind::Identifier) &&
               llvm::StringSwitch<bool>(cursor.spelling())
                   .Cases({"nuw", "nsw", "exact", "nneg"}, true)
                   .Default(false))
          cursor.advance();
        if (operation == "fneg") {
          TypeInfo type;
          if (!parseType(cursor, type))
            return errorAt("expected a float type", location);
          auto operand =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!operand)
            return operand.takeError();
          if (operand->Kind != Value::Kind::Float)
            return errorAt("fneg requires a float", location);
          llvm::APFloat result = operand->Float;
          result.changeSign();
          values[resultName] = Value::floating(std::move(result));
          continue;
        }
        TypeInfo type;
        if (!parseType(cursor, type))
          return errorAt("expected an integer type in '" + operation + "'",
                         location);
        if (operation == "fadd" || operation == "fsub" || operation == "fmul" ||
            operation == "fdiv" || operation == "frem") {
          auto lhs =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!lhs)
            return lhs.takeError();
          cursor.consume(TokenKind::Comma);
          auto rhs =
              parseValue(cursor, type, values, memory, nextAddress, location);
          if (!rhs)
            return rhs.takeError();
          if (lhs->Kind != Value::Kind::Float ||
              rhs->Kind != Value::Kind::Float)
            return errorAt("floating operation requires floats", location);
          llvm::APFloat value = lhs->Float;
          llvm::APFloat::opStatus status = llvm::APFloat::opOK;
          if (operation == "fadd")
            status = value.add(rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else if (operation == "fsub")
            status =
                value.subtract(rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else if (operation == "fmul")
            status =
                value.multiply(rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else if (operation == "fdiv")
            status =
                value.divide(rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else
            status = value.mod(rhs->Float);
          (void)status;
          values[resultName] = Value::floating(std::move(value));
          continue;
        }
        auto lhs =
            parseValue(cursor, type, values, memory, nextAddress, location);
        if (!lhs)
          return lhs.takeError();
        if (operation == "zext" || operation == "sext" ||
            operation == "trunc" || operation == "bitcast" ||
            operation == "fptrunc" || operation == "fpext" ||
            operation == "ptrtoint" || operation == "ptrtoaddr" ||
            operation == "inttoptr" || operation == "addrspacecast") {
          TypeInfo target = type;
          if (cursor.consumeKeyword("to")) {
            if (!parseType(cursor, target))
              return errorAt("expected a cast target type", location);
          }
          if (lhs->Kind == Value::Kind::Integer &&
              target.Kind == TypeInfo::Kind::Integer) {
            llvm::APInt result = lhs->Integer;
            if (operation == "zext" || operation == "ptrtoint" ||
                operation == "ptrtoaddr" || operation == "inttoptr" ||
                operation == "addrspacecast")
              result = result.zextOrTrunc(target.Bits);
            else if (operation == "sext")
              result = result.sext(target.Bits);
            else if (operation == "trunc")
              result = result.trunc(target.Bits);
            else
              result = result.sextOrTrunc(target.Bits);
            values[resultName] = Value::integer(std::move(result));
          } else if (lhs->Kind == Value::Kind::Float &&
                     target.Kind == TypeInfo::Kind::Float) {
            llvm::APFloat result = lhs->Float;
            bool losesInfo = false;
            result.convert(floatSemantics(target.FloatKind),
                           llvm::APFloat::rmNearestTiesToEven, &losesInfo);
            values[resultName] = Value::floating(std::move(result));
          } else if (operation == "bitcast") {
            if (lhs->Kind == Value::Kind::Float &&
                target.Kind == TypeInfo::Kind::Integer) {
              llvm::APInt bits = lhs->Float.bitcastToAPInt();
              values[resultName] =
                  Value::integer(bits.sextOrTrunc(target.Bits));
            } else if (lhs->Kind == Value::Kind::Integer &&
                       target.Kind == TypeInfo::Kind::Float) {
              llvm::APInt bits = lhs->Integer;
              unsigned width = llvm::APFloat::semanticsSizeInBits(
                  floatSemantics(target.FloatKind));
              llvm::APFloat value(floatSemantics(target.FloatKind),
                                  bits.sextOrTrunc(width));
              values[resultName] = Value::floating(std::move(value));
            } else {
              values[resultName] = *lhs;
            }
          } else {
            return errorAt("unsupported cast", location);
          }
          continue;
        }
        if (operation == "sitofp" || operation == "uitofp") {
          TypeInfo target = type;
          if (cursor.consumeKeyword("to"))
            parseType(cursor, target);
          if (lhs->Kind != Value::Kind::Integer ||
              target.Kind != TypeInfo::Kind::Float)
            return errorAt("integer-to-float cast requires an integer",
                           location);
          llvm::APFloat value(floatSemantics(target.FloatKind));
          value.convertFromAPInt(lhs->Integer, operation == "sitofp",
                                 llvm::APFloat::rmNearestTiesToEven);
          values[resultName] = Value::floating(std::move(value));
          continue;
        }
        if (operation == "fptosi" || operation == "fptoui") {
          TypeInfo target = type;
          if (cursor.consumeKeyword("to"))
            parseType(cursor, target);
          if (lhs->Kind != Value::Kind::Float ||
              target.Kind != TypeInfo::Kind::Integer)
            return errorAt("float-to-integer cast requires a float", location);
          llvm::APSInt result(target.Bits, operation == "fptoui");
          bool exact = false;
          lhs->Float.convertToInteger(result, llvm::APFloat::rmTowardZero,
                                      &exact);
          values[resultName] =
              Value::integer(llvm::APInt(target.Bits, result.getZExtValue()));
          continue;
        }
        cursor.consume(TokenKind::Comma);
        auto rhs =
            parseValue(cursor, type, values, memory, nextAddress, location);
        if (!rhs)
          return rhs.takeError();
        if (lhs->Kind != Value::Kind::Integer ||
            rhs->Kind != Value::Kind::Integer)
          return errorAt("integer operation requires integers", location);
        llvm::APInt result(widthOf(type), 0);
        if (operation == "add")
          result = lhs->Integer + rhs->Integer;
        else if (operation == "sub")
          result = lhs->Integer - rhs->Integer;
        else if (operation == "mul")
          result = lhs->Integer * rhs->Integer;
        else if (operation == "udiv")
          result = rhs->Integer.isZero() ? llvm::APInt(widthOf(type), 0)
                                         : lhs->Integer.udiv(rhs->Integer);
        else if (operation == "sdiv")
          result = rhs->Integer.isZero() ? llvm::APInt(widthOf(type), 0)
                                         : lhs->Integer.sdiv(rhs->Integer);
        else if (operation == "urem")
          result = rhs->Integer.isZero() ? llvm::APInt(widthOf(type), 0)
                                         : lhs->Integer.urem(rhs->Integer);
        else if (operation == "srem")
          result = rhs->Integer.isZero() ? llvm::APInt(widthOf(type), 0)
                                         : lhs->Integer.srem(rhs->Integer);
        else if (operation == "shl")
          result =
              lhs->Integer.shl(rhs->Integer.getLimitedValue(widthOf(type) - 1));
        else if (operation == "lshr")
          result = lhs->Integer.lshr(
              rhs->Integer.getLimitedValue(widthOf(type) - 1));
        else if (operation == "ashr")
          result = lhs->Integer.ashr(
              rhs->Integer.getLimitedValue(widthOf(type) - 1));
        else if (operation == "and")
          result = lhs->Integer & rhs->Integer;
        else if (operation == "or")
          result = lhs->Integer | rhs->Integer;
        else if (operation == "xor")
          result = lhs->Integer ^ rhs->Integer;
        else
          return errorAt("unsupported meta instruction", location);
        if ((operation == "udiv" || operation == "sdiv" ||
             operation == "urem" || operation == "srem") &&
            rhs->Integer.isZero())
          return errorAt("division by zero in meta function", location);
        values[resultName] = Value::integer(std::move(result));
      }
      if (returned) {
        if (!branched)
          return Value::integer(llvm::APInt(1, 0));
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

  static unsigned widthOf(const TypeInfo &type) {
    return type.Bits ? type.Bits : 1;
  }

  bool parseType(Cursor &cursor, TypeInfo &type) {
    type = TypeInfo();
    if (cursor.atEnd())
      return false;
    if (cursor.atKeyword("void")) {
      type.Kind = TypeInfo::Kind::Void;
      cursor.advance();
      return true;
    }
    if (cursor.atKeyword("ptr")) {
      type.Kind = TypeInfo::Kind::Integer;
      type.Bits = 64;
      cursor.advance();
      if (cursor.consumeKeyword("addrspace")) {
        cursor.consume(TokenKind::LParen);
        cursor.advance();
        cursor.consume(TokenKind::RParen);
      }
      return true;
    }
    if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
        cursor.at(TokenKind::Less)) {
      skipBalancedType(cursor);
      type.Kind = TypeInfo::Kind::Aggregate;
      return true;
    }
    if (!cursor.at(TokenKind::Identifier))
      return false;
    unsigned bits = 0;
    if (isIntegerTypeName(cursor.spelling(), bits)) {
      type.Kind = TypeInfo::Kind::Integer;
      type.Bits = bits;
      cursor.advance();
      return true;
    }
    semir::FloatKind kind;
    if (isFloatTypeName(cursor.spelling(), kind)) {
      type.Kind = TypeInfo::Kind::Float;
      type.FloatKind = kind;
      type.Bits = llvm::APFloat::semanticsSizeInBits(floatSemantics(kind));
      cursor.advance();
      return true;
    }
    // Named and opaque meta types.
    type.Kind = TypeInfo::Kind::Aggregate;
    cursor.advance();
    if (cursor.at(TokenKind::LParen))
      skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
    return true;
  }

  void skipBalanced(Cursor &cursor, TokenKind open, TokenKind close) {
    if (!cursor.at(open))
      return;
    unsigned depth = 0;
    do {
      if (cursor.at(open))
        ++depth;
      else if (cursor.at(close)) {
        if (--depth == 0) {
          cursor.advance();
          return;
        }
      }
      cursor.advance();
    } while (!cursor.atEnd());
  }

  void skipBalancedType(Cursor &cursor) {
    TokenKind opener = cursor.peek().Kind;
    if (opener == TokenKind::Less && cursor.peek(1).Kind == TokenKind::LBrace) {
      cursor.advance(2);
      skipBalanced(cursor, TokenKind::LBrace, TokenKind::RBrace);
      cursor.consume(TokenKind::Greater);
      return;
    }
    TokenKind closer = opener == TokenKind::LBrace     ? TokenKind::RBrace
                       : opener == TokenKind::LBracket ? TokenKind::RBracket
                                                       : TokenKind::Greater;
    skipBalanced(cursor, opener, closer);
  }

  llvm::Expected<llvm::APFloat> parseFloat(llvm::StringRef spelling,
                                           const llvm::fltSemantics &semantics,
                                           TokenIndex location) {
    llvm::APFloat value(semantics);
    if (spelling.starts_with("0x") && spelling.size() > 2 &&
        llvm::all_of(spelling.drop_front(2),
                     [](char c) { return llvm::isHexDigit(c); })) {
      unsigned bits = llvm::APFloat::semanticsSizeInBits(semantics);
      llvm::APInt pattern(bits, spelling.drop_front(2), 16);
      value = llvm::APFloat(semantics, pattern);
      return value;
    }
    llvm::Expected<llvm::APFloat::opStatus> status =
        value.convertFromString(spelling, llvm::APFloat::rmNearestTiesToEven);
    if (!status) {
      llvm::consumeError(status.takeError());
      return errorAt("invalid floating-point meta value", location);
    }
    return value;
  }

  llvm::Expected<Value> parseValue(Cursor &cursor, const TypeInfo &type,
                                   const llvm::StringMap<Value> &values,
                                   llvm::DenseMap<uint64_t, Value> &memory,
                                   uint64_t &nextAddress, TokenIndex location) {
    if (cursor.at(TokenKind::LocalName)) {
      llvm::StringRef name = cursor.spelling().drop_front();
      cursor.advance();
      auto found = values.find(name);
      if (found == values.end())
        return errorAt("unknown meta value '%" + name.str() + "'", location);
      return found->second;
    }
    if (cursor.at(TokenKind::MetaName)) {
      llvm::StringRef name = cursor.spelling().drop_front();
      cursor.advance();
      auto constant = Host.findMetaConstant(name);
      if (!constant)
        return errorAt("unknown meta constant '$" + name.str() + "'", location);
      return Value::integer(*constant);
    }
    if (cursor.atKeyword("blockaddress")) {
      cursor.advance();
      if (!cursor.consume(TokenKind::LParen))
        return errorAt("expected '(' in blockaddress", location);
      std::string functionName;
      if (cursor.at(TokenKind::GlobalName)) {
        functionName = cursor.spelling().drop_front().str();
        cursor.advance();
      }
      cursor.consume(TokenKind::Comma);
      std::string blockName;
      if (cursor.at(TokenKind::LocalName)) {
        blockName = cursor.spelling().drop_front().str();
        cursor.advance();
      }
      cursor.consume(TokenKind::RParen);
      if (functionName.empty())
        functionName = ActiveFunctionName;
      return Value::integer(
          llvm::APInt(64, blockAddressValue(functionName, blockName)));
    }
    if (type.isVoid())
      return errorAt("void is not a meta value", location);
    if (type.isAggregate()) {
      if (cursor.atKeyword("zeroinitializer") || cursor.atKeyword("undef") ||
          cursor.atKeyword("poison")) {
        cursor.advance();
        return Value::aggregate({});
      }
      if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
          cursor.at(TokenKind::Less))
        return parseAggregate(cursor, values, memory, nextAddress, location);
      cursor.advance();
      return Value::aggregate({});
    }
    bool negative = false;
    if (cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Plus)) {
      negative = cursor.at(TokenKind::Minus);
      cursor.advance();
    }
    if (type.isFloat()) {
      if (cursor.at(TokenKind::Float) || cursor.at(TokenKind::Integer)) {
        llvm::StringRef spelling = cursor.spelling();
        cursor.advance();
        auto value =
            parseFloat(spelling, floatSemantics(type.FloatKind), location);
        if (!value)
          return value.takeError();
        if (negative)
          value->changeSign();
        return Value::floating(std::move(*value));
      }
      if (cursor.atKeyword("true") || cursor.atKeyword("false")) {
        bool truth = cursor.atKeyword("true");
        cursor.advance();
        llvm::APFloat value =
            llvm::APFloat::getZero(floatSemantics(type.FloatKind));
        if (truth)
          value.convertFromAPInt(llvm::APInt(1, 1), false,
                                 llvm::APFloat::rmNearestTiesToEven);
        return Value::floating(std::move(value));
      }
      if (cursor.atKeyword("undef") || cursor.atKeyword("poison")) {
        cursor.advance();
        return zeroValue(type);
      }
      return errorAt("expected a floating-point meta value", location);
    }
    if (cursor.atKeyword("true") || cursor.atKeyword("false")) {
      bool truth = cursor.atKeyword("true");
      cursor.advance();
      return Value::integer(
          llvm::APInt(type.Bits ? type.Bits : 1, truth ? 1 : 0));
    }
    if (cursor.atKeyword("undef") || cursor.atKeyword("poison")) {
      cursor.advance();
      return zeroValue(type);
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
    llvm::APInt value(type.Bits ? type.Bits : 64, text, radix);
    if (negative)
      value = -value;
    return Value::integer(std::move(value));
  }

  llvm::Expected<Value> parseAggregate(Cursor &cursor,
                                       const llvm::StringMap<Value> &values,
                                       llvm::DenseMap<uint64_t, Value> &memory,
                                       uint64_t &nextAddress,
                                       TokenIndex location) {
    bool packed = false;
    TokenKind opener = cursor.peek().Kind;
    TokenKind closer = opener == TokenKind::LBrace     ? TokenKind::RBrace
                       : opener == TokenKind::LBracket ? TokenKind::RBracket
                                                       : TokenKind::Greater;
    if (opener == TokenKind::Less && cursor.peek(1).Kind == TokenKind::LBrace) {
      packed = true;
      cursor.advance(2);
      closer = TokenKind::RBrace;
    } else {
      cursor.advance();
    }
    std::vector<Value> elements;
    while (!cursor.atEnd() && !cursor.at(closer)) {
      TypeInfo elementType;
      if (!parseType(cursor, elementType))
        elementType = TypeInfo();
      auto value = parseValue(cursor, elementType, values, memory, nextAddress,
                              location);
      if (!value)
        return value.takeError();
      elements.push_back(*value);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(closer);
    if (packed)
      cursor.consume(TokenKind::Greater);
    return Value::aggregate(std::move(elements));
  }

  llvm::Expected<Value> evaluateCall(Cursor &cursor,
                                     const llvm::StringMap<Value> &values,
                                     llvm::DenseMap<uint64_t, Value> &memory,
                                     uint64_t &nextAddress,
                                     TokenIndex location) {
    TypeInfo returnType;
    if (cursor.at(TokenKind::Identifier) || cursor.at(TokenKind::LBrace) ||
        cursor.at(TokenKind::LBracket) || cursor.at(TokenKind::Less)) {
      if (!parseType(cursor, returnType))
        return errorAt("expected a call return type", location);
    }
    while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
      cursor.advance();
    if (!cursor.at(TokenKind::GlobalName))
      return errorAt("expected a meta function callee", location);
    std::string callee = cursor.spelling().drop_front().str();
    cursor.advance();
    llvm::SmallVector<Value, 4> arguments;
    if (!cursor.consume(TokenKind::LParen))
      return errorAt("expected '(' in a meta call", location);
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      TypeInfo argumentType;
      if (!parseType(cursor, argumentType))
        return errorAt("meta call arguments must be typed", location);
      auto value = parseValue(cursor, argumentType, values, memory, nextAddress,
                              location);
      if (!value)
        return value.takeError();
      arguments.push_back(*value);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    auto result = evaluate(callee, arguments);
    if (!result)
      return result.takeError();
    if (!returnType.isVoid() && !returnType.isAggregate()) {
      if (returnType.isFloat() && result->Kind == Value::Kind::Integer) {
        llvm::APFloat value(floatSemantics(returnType.FloatKind),
                            result->Integer);
        return Value::floating(std::move(value));
      }
      if (returnType.isInteger() && result->Kind == Value::Kind::Float) {
        llvm::APSInt converted(returnType.Bits, false);
        bool exact = false;
        result->Float.convertToInteger(converted, llvm::APFloat::rmTowardZero,
                                       &exact);
        return Value::integer(
            llvm::APInt(returnType.Bits, converted.getZExtValue()));
      }
    }
    return result;
  }
};

Interpreter::Interpreter(InterpreterHost &host, DiagnosticEngine &diagnostics)
    : P(std::make_unique<Impl>(host, diagnostics)) {}

Interpreter::~Interpreter() = default;

llvm::Expected<llvm::APInt>
Interpreter::evaluate(llvm::StringRef name,
                      llvm::ArrayRef<llvm::APInt> arguments) {
  llvm::SmallVector<Value, 4> converted;
  for (const llvm::APInt &argument : arguments)
    converted.push_back(Value::integer(argument));
  auto result = P->evaluate(name, converted);
  if (!result)
    return result.takeError();
  if (result->Kind == Value::Kind::Integer)
    return result->Integer;
  if (result->Kind == Value::Kind::Float)
    return result->Float.bitcastToAPInt();
  return P->error("aggregate meta function results are not scalar values");
}

} // namespace pllvm::meta
