// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JITExecutor.h"

#include "pllvm/IR/Builder.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/Support/Error.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

extern "C" {
size_t pllvm_meta_jit_pending_error(char *buffer, size_t capacity);
void pllvm_meta_jit_reset_error();
}

namespace pllvm::meta {

namespace {

std::string stripSigil(llvm::StringRef spelling) {
  if (!spelling.empty() && (spelling.front() == '@' ||
                            spelling.front() == '%' || spelling.front() == '$'))
    spelling = spelling.drop_front();
  return spelling.str();
}

class Cursor {
public:
  Cursor(const TokenizedBuffer &tokens, TokenIndex begin, TokenIndex end)
      : Tokens(&tokens), Current(begin), End(end) {}

  bool atEnd() const { return Current.getRawEncoding() > End.getRawEncoding(); }
  TokenIndex getIndex() const { return Current; }
  TokenIndex previousIndex() const {
    return Current.getRawEncoding() == 0
               ? TokenIndex(0)
               : TokenIndex(Current.getRawEncoding() - 1);
  }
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
  void advance(size_t count = 1) {
    for (size_t i = 0; i != count && !atEnd(); ++i)
      Current = TokenIndex(Current.getRawEncoding() + 1);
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

void skipBalanced(Cursor &cursor, TokenKind open, TokenKind close) {
  if (!cursor.at(open))
    return;
  unsigned depth = 0;
  do {
    if (cursor.at(open))
      ++depth;
    else if (cursor.at(close)) {
      --depth;
      if (depth == 0) {
        cursor.advance();
        return;
      }
    }
    cursor.advance();
  } while (!cursor.atEnd());
}

void skipType(Cursor &cursor) {
  if (cursor.at(TokenKind::LBrace)) {
    skipBalanced(cursor, TokenKind::LBrace, TokenKind::RBrace);
    return;
  }
  if (cursor.at(TokenKind::LBracket)) {
    skipBalanced(cursor, TokenKind::LBracket, TokenKind::RBracket);
    return;
  }
  if (!cursor.at(TokenKind::Identifier))
    return;
  cursor.advance();
  if (cursor.at(TokenKind::Less))
    skipBalanced(cursor, TokenKind::Less, TokenKind::Greater);
  if (cursor.at(TokenKind::LParen))
    skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
}

std::string tokenText(const TokenizedBuffer &tokens, TokenIndex begin,
                      TokenIndex end) {
  std::string text;
  for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
    if (!text.empty())
      text += ' ';
    text += tokens.getSpelling(TokenIndex(i));
  }
  return text;
}

class Compiler {
public:
  Compiler(Runtime &runtime, builder::Builder &builder)
      : RuntimeRef(runtime), Builder(builder) {}

  llvm::Expected<Value> compile(const FunctionDefinition &definition,
                                llvm::ArrayRef<Value> arguments);

private:
  builder::Handle makeString(llvm::StringRef text);
  builder::Handle boxConstant(Value value);
  builder::Handle declareHost(llvm::StringRef name, builder::Handle result,
                              llvm::ArrayRef<builder::Handle> params);
  builder::Handle emitHostCall(llvm::StringRef name, builder::Handle result,
                               llvm::ArrayRef<builder::Handle> params,
                               llvm::ArrayRef<builder::Handle> args);
  builder::Handle emitTruthy(builder::Handle value);
  builder::Handle emitBinary(unsigned opcode, builder::Handle lhs,
                             builder::Handle rhs);
  builder::Handle emitICmp(unsigned predicate, builder::Handle lhs,
                           builder::Handle rhs);
  builder::Handle emitFCmp(unsigned predicate, builder::Handle lhs,
                           builder::Handle rhs);
  builder::Handle emitSelect(builder::Handle condition, builder::Handle yes,
                             builder::Handle no);
  builder::Handle emitCast(unsigned opcode, builder::Handle value,
                           unsigned kind, unsigned bits);
  builder::Handle emitList(llvm::ArrayRef<builder::Handle> elements);
  builder::Handle emitInsert(builder::Handle aggregate, builder::Handle value,
                             unsigned index);
  builder::Handle emitExtract(builder::Handle aggregate, unsigned index);
  builder::Handle emitShuffle(builder::Handle first, builder::Handle second,
                              builder::Handle mask);
  bool parseVectorType(Cursor &cursor, uint64_t &count, bool &isFloat,
                       unsigned &bits);
  builder::Handle zeroVector(uint64_t count, bool isFloat, unsigned bits);
  builder::Handle emitRuntimeCall(llvm::StringRef callee,
                                  llvm::ArrayRef<builder::Handle> arguments,
                                  TokenIndex location);
  builder::Handle emitLookup(llvm::StringRef name, TokenIndex location);
  builder::Handle emitType(llvm::StringRef text, TokenIndex location);
  builder::Handle evaluateQuote(Cursor &cursor, TokenIndex location,
                                builder::Handle &implicitQuote,
                                bool &hasImplicitQuote, bool accumulate);

  std::optional<builder::Handle> operand(Cursor &cursor);
  llvm::Expected<bool> compileBody(const FunctionDefinition &definition,
                                   builder::Handle function,
                                   builder::Handle entry,
                                   llvm::ArrayRef<Value> arguments);

  Runtime &RuntimeRef;
  builder::Builder &Builder;
  builder::Handle I64 = builder::InvalidHandle;
  builder::Handle Ptr = builder::InvalidHandle;
  builder::Handle I8 = builder::InvalidHandle;
  builder::Handle I1 = builder::InvalidHandle;
  llvm::StringMap<builder::Handle> Values;
  llvm::StringMap<builder::Handle> Blocks;
  llvm::StringMap<builder::Handle> Declarations;
  builder::Handle Current = builder::InvalidHandle;
  const FunctionDefinition *CurrentDefinition = nullptr;
  unsigned StringCounter = 0;
  std::string CompileError;
};

builder::Handle Compiler::makeString(llvm::StringRef text) {
  builder::Handle arrayType = Builder.arrayType(I8, text.size() + 1);
  if (arrayType == builder::InvalidHandle)
    return builder::InvalidHandle;
  std::string name = "__pllvm_meta_str_" + std::to_string(StringCounter++);
  builder::Handle global = Builder.global(arrayType, name);
  if (global == builder::InvalidHandle)
    return builder::InvalidHandle;
  builder::Handle initializer = Builder.constantString(arrayType, text);
  if (initializer == builder::InvalidHandle ||
      !Builder.setGlobalInitializer(global, initializer))
    return builder::InvalidHandle;
  return global;
}

builder::Handle Compiler::boxConstant(Value value) {
  return Builder.constantInteger(I64, boxValue(std::move(value)));
}

builder::Handle Compiler::declareHost(llvm::StringRef name,
                                      builder::Handle result,
                                      llvm::ArrayRef<builder::Handle> params) {
  auto existing = Declarations.find(name);
  if (existing != Declarations.end())
    return existing->second;
  builder::Handle type = Builder.functionType(result, params);
  if (type == builder::InvalidHandle)
    return builder::InvalidHandle;
  builder::Handle function = Builder.function(type, name);
  if (function == builder::InvalidHandle)
    return builder::InvalidHandle;
  Declarations[name] = function;
  return function;
}

builder::Handle Compiler::emitHostCall(llvm::StringRef name,
                                       builder::Handle result,
                                       llvm::ArrayRef<builder::Handle> params,
                                       llvm::ArrayRef<builder::Handle> args) {
  builder::Handle function = declareHost(name, result, params);
  if (function == builder::InvalidHandle)
    return builder::InvalidHandle;
  return Builder.call(Current, function, args);
}

builder::Handle Compiler::emitTruthy(builder::Handle value) {
  return emitHostCall("pllvm_meta_jit_truthy", I1, {I64}, {value});
}

builder::Handle Compiler::emitBinary(unsigned opcode, builder::Handle lhs,
                                     builder::Handle rhs) {
  builder::Handle op = Builder.constantInteger(I64, opcode);
  return emitHostCall("pllvm_meta_jit_binary", I64, {I64, I64, I64},
                      {op, lhs, rhs});
}

builder::Handle Compiler::emitICmp(unsigned predicate, builder::Handle lhs,
                                   builder::Handle rhs) {
  builder::Handle pred = Builder.constantInteger(I64, predicate);
  return emitHostCall("pllvm_meta_jit_icmp", I64, {I64, I64, I64},
                      {pred, lhs, rhs});
}

builder::Handle Compiler::emitFCmp(unsigned predicate, builder::Handle lhs,
                                   builder::Handle rhs) {
  builder::Handle pred = Builder.constantInteger(I64, predicate);
  return emitHostCall("pllvm_meta_jit_fcmp", I64, {I64, I64, I64},
                      {pred, lhs, rhs});
}

builder::Handle Compiler::emitSelect(builder::Handle condition,
                                     builder::Handle yes, builder::Handle no) {
  return emitHostCall("pllvm_meta_jit_select", I64, {I64, I64, I64},
                      {condition, yes, no});
}

builder::Handle Compiler::emitCast(unsigned opcode, builder::Handle value,
                                   unsigned kind, unsigned bits) {
  builder::Handle op = Builder.constantInteger(I64, opcode);
  builder::Handle kindValue = Builder.constantInteger(I64, kind);
  builder::Handle bitsValue = Builder.constantInteger(I64, bits);
  return emitHostCall("pllvm_meta_jit_cast", I64, {I64, I64, I64, I64},
                      {op, value, kindValue, bitsValue});
}

builder::Handle Compiler::emitList(llvm::ArrayRef<builder::Handle> elements) {
  builder::Handle count = Builder.constantInteger(I64, elements.size());
  builder::Handle array = builder::InvalidHandle;
  if (elements.empty()) {
    array = Builder.constantNull(Ptr);
  } else {
    array = Builder.createAlloca(Current, I64, count);
    for (size_t i = 0; i != elements.size(); ++i) {
      builder::Handle index = Builder.constantInteger(I64, i);
      builder::Handle slot = Builder.gep(Current, I64, array, {index});
      Builder.store(Current, elements[i], slot);
    }
  }
  return emitHostCall("pllvm_meta_jit_list", I64, {Ptr, I64}, {array, count});
}

builder::Handle Compiler::emitInsert(builder::Handle aggregate,
                                     builder::Handle value, unsigned index) {
  builder::Handle indexValue = Builder.constantInteger(I64, index);
  return emitHostCall("pllvm_meta_jit_insert", I64, {I64, I64, I64},
                      {aggregate, value, indexValue});
}

builder::Handle Compiler::emitExtract(builder::Handle aggregate,
                                      unsigned index) {
  builder::Handle indexValue = Builder.constantInteger(I64, index);
  return emitHostCall("pllvm_meta_jit_extract", I64, {I64, I64},
                      {aggregate, indexValue});
}

builder::Handle Compiler::emitShuffle(builder::Handle first,
                                      builder::Handle second,
                                      builder::Handle mask) {
  return emitHostCall("pllvm_meta_jit_shuffle", I64, {I64, I64, I64},
                      {first, second, mask});
}

bool Compiler::parseVectorType(Cursor &cursor, uint64_t &count, bool &isFloat,
                               unsigned &bits) {
  if (!cursor.at(TokenKind::Less) || cursor.peek(1).Kind != TokenKind::Integer)
    return false;
  Cursor probe = cursor;
  probe.advance();
  uint64_t elementCount = 0;
  if (probe.spelling().getAsInteger(10, elementCount))
    return false;
  probe.advance();
  if (!probe.consumeKeyword("x"))
    return false;
  if (!probe.at(TokenKind::Identifier))
    return false;
  std::string element = probe.spelling().str();
  probe.advance();
  unsigned width = 64;
  bool floats = element == "float" || element == "double" ||
                element == "half" || element == "bfloat" ||
                element == "x86_fp80" || element == "fp128" ||
                element == "ppc_fp128";
  if (llvm::StringRef(element).starts_with("i")) {
    uint64_t parsed = 0;
    if (!llvm::StringRef(element).drop_front().getAsInteger(10, parsed))
      width = static_cast<unsigned>(parsed);
  }
  if (!probe.consume(TokenKind::Greater))
    return false;
  cursor = probe;
  count = elementCount;
  isFloat = floats;
  bits = width;
  return true;
}

builder::Handle Compiler::zeroVector(uint64_t count, bool isFloat,
                                     unsigned bits) {
  std::vector<Value> elements;
  elements.reserve(count);
  for (uint64_t i = 0; i != count; ++i) {
    if (isFloat)
      elements.push_back(Value::floating(llvm::APFloat(0.0)));
    else
      elements.push_back(Value::integer(llvm::APInt(bits ? bits : 64, 0)));
  }
  return boxConstant(Value::list(std::move(elements)));
}

builder::Handle
Compiler::emitRuntimeCall(llvm::StringRef callee,
                          llvm::ArrayRef<builder::Handle> arguments,
                          TokenIndex location) {
  builder::Handle calleeString = makeString(callee);
  builder::Handle length = Builder.constantInteger(I64, callee.size());
  builder::Handle count = Builder.constantInteger(I64, arguments.size());
  builder::Handle array = builder::InvalidHandle;
  if (arguments.empty()) {
    array = Builder.constantNull(Ptr);
  } else {
    array = Builder.createAlloca(Current, I64, count);
    for (size_t i = 0; i != arguments.size(); ++i) {
      builder::Handle index = Builder.constantInteger(I64, i);
      builder::Handle slot = Builder.gep(Current, I64, array, {index});
      Builder.store(Current, arguments[i], slot);
    }
  }
  builder::Handle runtime =
      Builder.constantInteger(I64, reinterpret_cast<uint64_t>(&RuntimeRef));
  builder::Handle locationValue =
      Builder.constantInteger(I64, location.getRawEncoding());
  return emitHostCall(
      "pllvm_meta_jit_call", I64, {I64, Ptr, I64, Ptr, I64, I64},
      {runtime, calleeString, length, array, count, locationValue});
}

builder::Handle Compiler::emitLookup(llvm::StringRef name,
                                     TokenIndex location) {
  builder::Handle nameString = makeString(name);
  builder::Handle length = Builder.constantInteger(I64, name.size());
  builder::Handle runtime =
      Builder.constantInteger(I64, reinterpret_cast<uint64_t>(&RuntimeRef));
  builder::Handle locationValue =
      Builder.constantInteger(I64, location.getRawEncoding());
  return emitHostCall("pllvm_meta_jit_lookup", I64, {I64, Ptr, I64, I64},
                      {runtime, nameString, length, locationValue});
}

builder::Handle Compiler::emitType(llvm::StringRef text, TokenIndex location) {
  builder::Handle textString = makeString(text);
  builder::Handle length = Builder.constantInteger(I64, text.size());
  builder::Handle runtime =
      Builder.constantInteger(I64, reinterpret_cast<uint64_t>(&RuntimeRef));
  builder::Handle locationValue =
      Builder.constantInteger(I64, location.getRawEncoding());
  return emitHostCall("pllvm_meta_jit_type", I64, {I64, Ptr, I64, I64},
                      {runtime, textString, length, locationValue});
}

std::optional<builder::Handle> Compiler::operand(Cursor &cursor) {
  bool negative = cursor.at(TokenKind::Minus);
  if (negative)
    cursor.advance();
  if (cursor.at(TokenKind::LocalName) || cursor.at(TokenKind::MetaName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    auto found = Values.find(name);
    if (found == Values.end())
      return std::nullopt;
    return found->second;
  }
  if (cursor.at(TokenKind::Integer)) {
    uint64_t value = 0;
    if (cursor.spelling().getAsInteger(10, value))
      return std::nullopt;
    cursor.advance();
    llvm::APInt integer(64, value);
    if (negative)
      integer = -integer;
    return boxConstant(Value::integer(std::move(integer)));
  }
  if (cursor.at(TokenKind::Float)) {
    double value = 0.0;
    if (cursor.spelling().getAsDouble(value))
      return std::nullopt;
    cursor.advance();
    llvm::APFloat floating(value);
    return boxConstant(Value::floating(std::move(floating)));
  }
  if (cursor.at(TokenKind::String) || cursor.at(TokenKind::CString)) {
    llvm::StringRef text = cursor.spelling();
    if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
      text = text.slice(1, text.size() - 1);
    cursor.advance();
    return boxConstant(Value::text(ValueKind::String, text.str()));
  }
  if (cursor.atKeyword("true")) {
    cursor.advance();
    return boxConstant(Value::integer(llvm::APInt(1, 1)));
  }
  if (cursor.atKeyword("false")) {
    cursor.advance();
    return boxConstant(Value::integer(llvm::APInt(1, 0)));
  }
  if (cursor.atKeyword("null")) {
    cursor.advance();
    Value value;
    value.Kind = ValueKind::Null;
    return boxConstant(std::move(value));
  }
  if (cursor.atKeyword("zeroinitializer") || cursor.atKeyword("undef") ||
      cursor.atKeyword("poison")) {
    cursor.advance();
    return boxConstant(Value::integer(llvm::APInt(64, 0)));
  }
  if (cursor.atKeyword("type")) {
    cursor.advance();
    TokenIndex begin = cursor.getIndex();
    skipType(cursor);
    TokenIndex end = cursor.previousIndex();
    if (begin.getRawEncoding() > end.getRawEncoding())
      return std::nullopt;
    std::string text = tokenText(cursor.getTokens(), begin, end);
    return emitType(text, begin);
  }
  if (cursor.atKeyword("symbol")) {
    cursor.advance();
    if (cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::LocalName)) {
      std::string text = stripSigil(cursor.spelling());
      cursor.advance();
      return boxConstant(Value::text(ValueKind::Symbol, std::move(text)));
    }
    if (cursor.at(TokenKind::String) || cursor.at(TokenKind::CString)) {
      llvm::StringRef text = cursor.spelling();
      if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
        text = text.slice(1, text.size() - 1);
      cursor.advance();
      return boxConstant(Value::text(ValueKind::Symbol, text.str()));
    }
    return std::nullopt;
  }
  if (cursor.at(TokenKind::GlobalName)) {
    std::string name = stripSigil(cursor.spelling());
    TokenIndex location = cursor.getIndex();
    cursor.advance();
    if (cursor.at(TokenKind::LParen)) {
      cursor.advance();
      llvm::SmallVector<builder::Handle, 4> arguments;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        auto argument = operand(cursor);
        if (!argument)
          return std::nullopt;
        arguments.push_back(*argument);
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      if (!cursor.consume(TokenKind::RParen))
        return std::nullopt;
      return emitRuntimeCall(name, arguments, location);
    }
    return boxConstant(Value::text(ValueKind::Symbol, name));
  }
  if (cursor.at(TokenKind::Less)) {
    uint64_t count = 0;
    bool isFloat = false;
    unsigned bits = 64;
    if (parseVectorType(cursor, count, isFloat, bits)) {
      if (cursor.consumeKeyword("zeroinitializer"))
        return zeroVector(count, isFloat, bits);
      if (cursor.at(TokenKind::LocalName) || cursor.at(TokenKind::MetaName))
        return operand(cursor);
    }
    if (cursor.consume(TokenKind::Less)) {
      llvm::SmallVector<builder::Handle, 4> elements;
      while (!cursor.atEnd() && !cursor.at(TokenKind::Greater)) {
        auto element = operand(cursor);
        if (!element)
          return std::nullopt;
        elements.push_back(*element);
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      if (!cursor.consume(TokenKind::Greater))
        return std::nullopt;
      return emitList(elements);
    }
    return std::nullopt;
  }
  if (cursor.at(TokenKind::LBracket)) {
    cursor.advance();
    llvm::SmallVector<builder::Handle, 4> elements;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
      auto element = operand(cursor);
      if (!element)
        return std::nullopt;
      elements.push_back(*element);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    if (!cursor.consume(TokenKind::RBracket))
      return std::nullopt;
    return emitList(elements);
  }
  if (cursor.at(TokenKind::LBrace)) {
    cursor.advance();
    llvm::SmallVector<builder::Handle, 4> elements;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      auto element = operand(cursor);
      if (!element)
        return std::nullopt;
      elements.push_back(*element);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    if (!cursor.consume(TokenKind::RBrace))
      return std::nullopt;
    return emitList(elements);
  }
  if (cursor.at(TokenKind::Identifier)) {
    llvm::StringRef name = cursor.spelling();
    bool predicate = name == "cfg" || name == "llvm_version" ||
                     name == "target_arch" || name == "target_os" ||
                     name == "target_env" || name == "target_pointer_width" ||
                     name == "target_feature" || name == "feature";
    if (predicate) {
      TokenIndex begin = cursor.getIndex();
      unsigned depth = 0;
      while (!cursor.atEnd()) {
        TokenKind kind = cursor.peek().Kind;
        if (kind == TokenKind::LParen)
          ++depth;
        else if (kind == TokenKind::RParen) {
          if (depth == 0)
            break;
          --depth;
        } else if (depth == 0 &&
                   (kind == TokenKind::Comma || kind == TokenKind::RBrace)) {
          break;
        }
        cursor.advance();
      }
      TokenIndex end = cursor.previousIndex();
      std::string text = tokenText(cursor.getTokens(), begin, end);
      auto result = RuntimeRef.evaluatePredicate(text, begin);
      if (!result)
        return std::nullopt;
      return boxConstant(*result);
    }
    TokenIndex typeBegin = cursor.getIndex();
    skipType(cursor);
    TokenKind next = cursor.peek().Kind;
    bool bareType = next == TokenKind::Comma || next == TokenKind::RParen ||
                    next == TokenKind::RBracket || next == TokenKind::RBrace ||
                    cursor.atEnd();
    if (bareType) {
      std::string text =
          tokenText(cursor.getTokens(), typeBegin, cursor.previousIndex());
      return emitType(text, typeBegin);
    }
    return operand(cursor);
  }
  return std::nullopt;
}

builder::Handle Compiler::evaluateQuote(Cursor &cursor, TokenIndex location,
                                        builder::Handle &implicitQuote,
                                        bool &hasImplicitQuote,
                                        bool accumulate) {
  (void)location;
  cursor.consumeKeyword("quote");
  if (!cursor.consume(TokenKind::LBrace))
    return builder::InvalidHandle;
  uint32_t open = cursor.getIndex().getRawEncoding() - 1;
  unsigned depth = 1;
  uint32_t close = open;
  const TokenizedBuffer &tokens = cursor.getTokens();
  for (uint32_t i = open + 1; i < tokens.size(); ++i) {
    TokenKind kind = tokens.getToken(TokenIndex(i)).Kind;
    if (kind == TokenKind::LBrace)
      ++depth;
    else if (kind == TokenKind::RBrace) {
      if (--depth == 0) {
        close = i;
        break;
      }
    }
  }
  if (close == open)
    return builder::InvalidHandle;
  uint64_t templateId = 0;
  if (CurrentDefinition)
    templateId = CurrentDefinition->QuoteTemplates.lookup(open);
  builder::Handle templateIdValue = Builder.constantInteger(I64, templateId);
  builder::Handle begin = declareHost("pllvm.meta.quote_begin", I64, {I64});
  builder::Handle quote = Builder.call(Current, begin, {templateIdValue});
  for (uint32_t i = open + 1; i < close; ++i) {
    TokenIndex token(i);
    if (tokens.getToken(token).Kind == TokenKind::Identifier &&
        tokens.getSpelling(token) == "quote" && i + 1 < close &&
        tokens.getToken(TokenIndex(i + 1)).Kind == TokenKind::LBrace) {
      CompileError = "quotes do not nest";
      return builder::InvalidHandle;
    }
    if (tokens.getToken(token).Kind == TokenKind::MetaName) {
      std::string name = stripSigil(tokens.getSpelling(token));
      auto found = Values.find(name);
      if (found == Values.end()) {
        CompileError = "unknown macro parameter '$" + name + "'";
        return builder::InvalidHandle;
      }
      builder::Handle line =
          Builder.constantInteger(I64, tokens.getLine(token));
      builder::Handle splice =
          emitHostCall("pllvm.meta.quote_splice", I64, {I64, I64, I64},
                       {quote, found->second, line});
      (void)splice;
      continue;
    }
    std::string spelling = tokens.getSpelling(token).str();
    builder::Handle text = makeString(spelling);
    builder::Handle kind = Builder.constantInteger(
        I64, static_cast<uint64_t>(tokens.getToken(token).Kind));
    builder::Handle length = Builder.constantInteger(I64, spelling.size());
    builder::Handle line = Builder.constantInteger(I64, tokens.getLine(token));
    builder::Handle append =
        emitHostCall("pllvm.meta.quote_append", I64, {I64, I64, Ptr, I64, I64},
                     {quote, kind, text, length, line});
    (void)append;
  }
  builder::Handle finish = declareHost("pllvm.meta.quote_finish", I64, {I64});
  builder::Handle result = Builder.call(Current, finish, {quote});
  if (accumulate) {
    if (hasImplicitQuote) {
      builder::Handle merge =
          declareHost("pllvm.meta.quote_merge_values", I64, {I64, I64});
      implicitQuote = Builder.call(Current, merge, {implicitQuote, result});
    } else {
      implicitQuote = result;
      hasImplicitQuote = true;
    }
  }
  while (!cursor.atEnd() && cursor.getIndex().getRawEncoding() <= close)
    cursor.advance();
  return result;
}

llvm::Expected<bool> Compiler::compileBody(const FunctionDefinition &definition,
                                           builder::Handle function,
                                           builder::Handle entry,
                                           llvm::ArrayRef<Value> arguments) {
  (void)function;
  CurrentDefinition = &definition;
  llvm::SmallVector<Parameter, 0> parameterList = definition.Parameters;
  if (parameterList.empty()) {
    auto parsed = parseParameters(*definition.Tokens, definition.ParamsBegin,
                                  definition.ParamsEnd, false);
    if (!parsed)
      return parsed.takeError();
    parameterList = std::move(*parsed);
  }
  if (parameterList.size() != arguments.size())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta argument count mismatch");
  builder::Handle argsPointer = Builder.parameter(entry, Ptr, "args");
  for (size_t i = 0; i != parameterList.size(); ++i) {
    builder::Handle index = Builder.constantInteger(I64, i);
    builder::Handle slot = Builder.gep(entry, I64, argsPointer, {index});
    builder::Handle value = Builder.load(entry, I64, slot);
    if (value == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot load meta argument");
    Values[parameterList[i].Name] = value;
  }

  Blocks["entry"] = entry;
  {
    Cursor scan(*definition.Tokens,
                TokenIndex(definition.BodyOpen.getRawEncoding() + 1),
                definition.BodyClose);
    while (!scan.atEnd()) {
      if (scan.at(TokenKind::Identifier) &&
          scan.peek(1).Kind == TokenKind::Colon) {
        std::string label = scan.spelling().str();
        scan.advance(2);
        if (!Blocks.count(label)) {
          builder::Handle block = Builder.block(function, label);
          if (block == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot create meta block");
          Blocks[label] = block;
        }
        continue;
      }
      scan.advance();
    }
  }

  Current = entry;
  bool currentTerminated = false;
  builder::Handle implicitQuote = builder::InvalidHandle;
  bool hasImplicitQuote = false;
  bool sawReturn = false;
  Cursor body(*definition.Tokens,
              TokenIndex(definition.BodyOpen.getRawEncoding() + 1),
              definition.BodyClose);
  while (!body.atEnd()) {
    if (body.at(TokenKind::Identifier) &&
        body.peek(1).Kind == TokenKind::Colon) {
      std::string label = body.spelling().str();
      auto found = Blocks.find(label);
      if (found == Blocks.end())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "unknown meta block");
      if (found->second != Current) {
        if (!currentTerminated) {
          if (definition.AccumulateQuoteStatements && hasImplicitQuote) {
            Builder.ret(Current, implicitQuote);
          } else {
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "meta block fell off the end without a terminator");
          }
        }
        Current = found->second;
        currentTerminated = false;
        implicitQuote = builder::InvalidHandle;
        hasImplicitQuote = false;
      }
      body.advance(2);
      continue;
    }
    if (body.atKeyword("const") || body.atKeyword("static_assert")) {
      uint32_t line = body.getTokens().getLine(body.getIndex());
      while (!body.atEnd() && body.getTokens().getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    if (body.atKeyword("quote")) {
      TokenIndex location = body.getIndex();
      if (evaluateQuote(body, location, implicitQuote, hasImplicitQuote,
                        true) == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       CompileError.empty()
                                           ? "cannot evaluate quote"
                                           : CompileError.c_str());
      continue;
    }
    if (body.atKeyword("ret")) {
      TokenIndex location = body.getIndex();
      uint32_t line = body.getTokens().getLine(body.getIndex());
      body.advance();
      if (body.atKeyword("void")) {
        body.advance();
        // The JIT wrapper always returns i64; use a zero handle for a void
        // meta result.
        builder::Handle zero = Builder.constantInteger(I64, 0);
        Builder.ret(Current, zero);
      } else {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        if (body.atKeyword("quote")) {
          builder::Handle quote = evaluateQuote(body, location, implicitQuote,
                                                hasImplicitQuote, false);
          if (quote == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           CompileError.empty()
                                               ? "cannot evaluate quote"
                                               : CompileError.c_str());
          Builder.ret(Current, quote);
        } else {
          auto value = operand(body);
          if (!value || Builder.ret(Current, *value) != builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot emit return");
        }
      }
      sawReturn = true;
      currentTerminated = true;
      (void)location;
      while (!body.atEnd() && body.getTokens().getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    if (body.atKeyword("unreachable")) {
      uint32_t line = body.getTokens().getLine(body.getIndex());
      body.advance();
      Builder.unreachable(Current);
      currentTerminated = true;
      while (!body.atEnd() && body.getTokens().getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    if (body.atKeyword("store")) {
      uint32_t line = body.getTokens().getLine(body.getIndex());
      body.advance();
      if (body.at(TokenKind::Identifier))
        skipType(body);
      auto value = operand(body);
      if (!value || !body.consume(TokenKind::Comma))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed store");
      if (body.at(TokenKind::Identifier))
        skipType(body);
      auto pointer = operand(body);
      if (!pointer ||
          Builder.store(Current, *value, *pointer) != builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit store");
      while (!body.atEnd() && body.getTokens().getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    if (body.atKeyword("br")) {
      uint32_t line = body.getTokens().getLine(body.getIndex());
      body.advance();
      if (body.consumeKeyword("label")) {
        if (!body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected branch target");
        std::string target = stripSigil(body.spelling());
        body.advance();
        auto found = Blocks.find(target);
        if (found == Blocks.end() ||
            Builder.br(Current, found->second) != builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit branch");
        currentTerminated = true;
      } else {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        auto condition = operand(body);
        if (!condition || !body.consume(TokenKind::Comma) ||
            !body.consumeKeyword("label") || !body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed conditional branch");
        std::string yesName = stripSigil(body.spelling());
        body.advance();
        if (!body.consume(TokenKind::Comma) || !body.consumeKeyword("label") ||
            !body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed conditional branch");
        std::string noName = stripSigil(body.spelling());
        body.advance();
        auto yes = Blocks.find(yesName);
        auto no = Blocks.find(noName);
        if (yes == Blocks.end() || no == Blocks.end())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown branch target");
        builder::Handle truthy = emitTruthy(*condition);
        if (truthy == builder::InvalidHandle ||
            Builder.condBr(Current, truthy, yes->second, no->second) !=
                builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit conditional branch");
        currentTerminated = true;
      }
      while (!body.atEnd() && body.getTokens().getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    if (body.at(TokenKind::LocalName) || body.at(TokenKind::MetaName)) {
      if (body.peek(1).Kind != TokenKind::Equal) {
        body.advance();
        continue;
      }
      std::string result = stripSigil(body.spelling());
      uint32_t line = body.getTokens().getLine(body.getIndex());
      body.advance(2);
      if (body.atKeyword("quote")) {
        TokenIndex location = body.getIndex();
        builder::Handle quote = evaluateQuote(body, location, implicitQuote,
                                              hasImplicitQuote, false);
        if (quote == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         CompileError.empty()
                                             ? "cannot evaluate quote"
                                             : CompileError.c_str());
        Values[result] = quote;
        while (!body.atEnd() &&
               body.getTokens().getLine(body.getIndex()) == line)
          body.advance();
        continue;
      }
      std::string opcode = body.spelling().str();
      body.advance();
      builder::Handle value = builder::InvalidHandle;
      if (opcode == "alloca") {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        value = Builder.createAlloca(Current, I64);
      } else if (opcode == "load") {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        body.consume(TokenKind::Comma);
        auto pointer = operand(body);
        if (!pointer)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed load");
        value = Builder.load(Current, I64, *pointer);
      } else if (opcode == "icmp") {
        std::string predicate = body.spelling().str();
        body.advance();
        if (body.at(TokenKind::Identifier))
          skipType(body);
        auto lhs = operand(body);
        if (!lhs || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed icmp");
        auto rhs = operand(body);
        if (!rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed icmp");
        unsigned pred = 0;
        if (predicate == "eq")
          pred = llvm::CmpInst::ICMP_EQ;
        else if (predicate == "ne")
          pred = llvm::CmpInst::ICMP_NE;
        else if (predicate == "slt")
          pred = llvm::CmpInst::ICMP_SLT;
        else if (predicate == "sle")
          pred = llvm::CmpInst::ICMP_SLE;
        else if (predicate == "sgt")
          pred = llvm::CmpInst::ICMP_SGT;
        else if (predicate == "sge")
          pred = llvm::CmpInst::ICMP_SGE;
        else if (predicate == "ult")
          pred = llvm::CmpInst::ICMP_ULT;
        else if (predicate == "ule")
          pred = llvm::CmpInst::ICMP_ULE;
        else if (predicate == "ugt")
          pred = llvm::CmpInst::ICMP_UGT;
        else if (predicate == "uge")
          pred = llvm::CmpInst::ICMP_UGE;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown icmp predicate");
        value = emitICmp(pred, *lhs, *rhs);
      } else if (opcode == "fcmp") {
        std::string predicate = body.spelling().str();
        body.advance();
        if (body.at(TokenKind::Identifier))
          skipType(body);
        auto lhs = operand(body);
        if (!lhs || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed fcmp");
        auto rhs = operand(body);
        if (!rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed fcmp");
        unsigned pred = 0;
        if (predicate == "oeq")
          pred = llvm::CmpInst::FCMP_OEQ;
        else if (predicate == "one")
          pred = llvm::CmpInst::FCMP_ONE;
        else if (predicate == "olt")
          pred = llvm::CmpInst::FCMP_OLT;
        else if (predicate == "ole")
          pred = llvm::CmpInst::FCMP_OLE;
        else if (predicate == "ogt")
          pred = llvm::CmpInst::FCMP_OGT;
        else if (predicate == "oge")
          pred = llvm::CmpInst::FCMP_OGE;
        else if (predicate == "ueq")
          pred = llvm::CmpInst::FCMP_UEQ;
        else if (predicate == "une")
          pred = llvm::CmpInst::FCMP_UNE;
        else if (predicate == "ult")
          pred = llvm::CmpInst::FCMP_ULT;
        else if (predicate == "ule")
          pred = llvm::CmpInst::FCMP_ULE;
        else if (predicate == "ugt")
          pred = llvm::CmpInst::FCMP_UGT;
        else if (predicate == "uge")
          pred = llvm::CmpInst::FCMP_UGE;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown fcmp predicate");
        value = emitFCmp(pred, *lhs, *rhs);
      } else if (opcode == "select") {
        auto condition = operand(body);
        if (!condition || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        auto yes = operand(body);
        if (!yes || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        auto no = operand(body);
        if (!no)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        value = emitSelect(*condition, *yes, *no);
      } else if (opcode == "insertelement") {
        uint64_t count = 0;
        bool isFloat = false;
        unsigned bits = 64;
        if (!parseVectorType(body, count, isFloat, bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement type");
        builder::Handle aggregate = builder::InvalidHandle;
        if (body.atKeyword("zeroinitializer")) {
          body.advance();
          aggregate = zeroVector(count, isFloat, bits);
        } else {
          auto found = operand(body);
          if (!found)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed insertelement");
          aggregate = *found;
        }
        if (!body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement");
        auto element = operand(body);
        if (!element || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement");
        if (body.at(TokenKind::Identifier))
          skipType(body);
        if (!body.at(TokenKind::Integer))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "insertelement needs a constant index");
        uint64_t index = 0;
        body.spelling().getAsInteger(10, index);
        body.advance();
        value = emitInsert(aggregate, *element, static_cast<unsigned>(index));
      } else if (opcode == "extractelement") {
        uint64_t count = 0;
        bool isFloat = false;
        unsigned bits = 64;
        if (!parseVectorType(body, count, isFloat, bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractelement type");
        auto aggregate = operand(body);
        if (!aggregate || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractelement");
        if (body.at(TokenKind::Identifier))
          skipType(body);
        if (!body.at(TokenKind::Integer))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "extractelement needs a constant index");
        uint64_t index = 0;
        body.spelling().getAsInteger(10, index);
        body.advance();
        value = emitExtract(*aggregate, static_cast<unsigned>(index));
      } else if (opcode == "shufflevector") {
        uint64_t count = 0;
        bool isFloat = false;
        unsigned bits = 64;
        if (!parseVectorType(body, count, isFloat, bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector type");
        auto first = operand(body);
        if (!first || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector");
        if (!parseVectorType(body, count, isFloat, bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector type");
        auto second = operand(body);
        if (!second || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector");
        if (!parseVectorType(body, count, isFloat, bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector mask");
        auto mask = operand(body);
        if (!mask)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector mask");
        value = emitShuffle(*first, *second, *mask);
      } else if (opcode == "extractvalue") {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        auto aggregate = operand(body);
        if (!aggregate || !body.consume(TokenKind::Comma) ||
            !body.at(TokenKind::Integer))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractvalue");
        uint64_t index = 0;
        body.spelling().getAsInteger(10, index);
        body.advance();
        value = emitExtract(*aggregate, static_cast<unsigned>(index));
      } else if (opcode == "insertvalue") {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        auto aggregate = operand(body);
        if (!aggregate || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue");
        if (body.at(TokenKind::Identifier))
          skipType(body);
        auto element = operand(body);
        if (!element || !body.consume(TokenKind::Comma) ||
            !body.at(TokenKind::Integer))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue");
        uint64_t index = 0;
        body.spelling().getAsInteger(10, index);
        body.advance();
        value = emitInsert(*aggregate, *element, static_cast<unsigned>(index));
      } else if (opcode == "call") {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        if (!body.at(TokenKind::GlobalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected meta callee");
        std::string callee = stripSigil(body.spelling());
        TokenIndex location = body.getIndex();
        body.advance();
        if (!body.consume(TokenKind::LParen))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected call arguments");
        llvm::SmallVector<builder::Handle, 4> arguments;
        while (!body.atEnd() && !body.at(TokenKind::RParen)) {
          auto argument = operand(body);
          if (!argument)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed call argument");
          arguments.push_back(*argument);
          if (!body.consume(TokenKind::Comma))
            break;
        }
        if (!body.consume(TokenKind::RParen))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed call");
        value = emitRuntimeCall(callee, arguments, location);
      } else if (opcode == "phi") {
        if (body.at(TokenKind::Identifier))
          skipType(body);
        llvm::SmallVector<builder::Handle, 4> incoming;
        llvm::SmallVector<builder::Handle, 4> incomingBlocks;
        while (body.consume(TokenKind::LBracket)) {
          auto incomingValue = operand(body);
          if (!incomingValue || !body.consume(TokenKind::Comma) ||
              !body.at(TokenKind::LocalName))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed phi");
          std::string label = stripSigil(body.spelling());
          body.advance();
          if (!body.consume(TokenKind::RBracket))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed phi");
          auto block = Blocks.find(label);
          if (block == Blocks.end())
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "unknown phi block");
          incoming.push_back(*incomingValue);
          incomingBlocks.push_back(block->second);
          if (!body.consume(TokenKind::Comma))
            break;
        }
        value = Builder.phi(Current, I64, incoming, incomingBlocks);
      } else if (opcode == "trunc" || opcode == "zext" || opcode == "sext" ||
                 opcode == "fptosi" || opcode == "sitofp" ||
                 opcode == "bitcast" || opcode == "fptrunc" ||
                 opcode == "fpext") {
        auto source = operand(body);
        if (!source || !body.consumeKeyword("to"))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cast");
        unsigned kind = 0;
        unsigned bits = 64;
        if (body.atKeyword("i")) {
          // unreachable; numeric types are identifiers like i32
        }
        std::string target = body.spelling().str();
        body.advance();
        if (target == "float" || target == "double" || target == "half" ||
            target == "bfloat" || target == "x86_fp80" || target == "fp128" ||
            target == "ppc_fp128")
          kind = 2;
        else if (llvm::StringRef(target).starts_with("i")) {
          uint64_t width = 0;
          if (!llvm::StringRef(target).drop_front().getAsInteger(10, width))
            bits = static_cast<unsigned>(width);
        }
        unsigned castOpcode = llvm::Instruction::BitCast;
        if (opcode == "trunc")
          castOpcode = llvm::Instruction::Trunc;
        else if (opcode == "zext")
          castOpcode = llvm::Instruction::ZExt;
        else if (opcode == "sext")
          castOpcode = llvm::Instruction::SExt;
        else if (opcode == "fptosi")
          castOpcode = 0; // host helper uses kind
        else if (opcode == "sitofp")
          castOpcode = 0;
        if (opcode == "fptosi")
          kind = 1;
        else if (opcode == "sitofp")
          kind = 2;
        value = emitCast(castOpcode, *source, kind, bits);
      } else {
        unsigned instructionOpcode = 0;
        if (opcode == "add")
          instructionOpcode = llvm::Instruction::Add;
        else if (opcode == "sub")
          instructionOpcode = llvm::Instruction::Sub;
        else if (opcode == "mul")
          instructionOpcode = llvm::Instruction::Mul;
        else if (opcode == "udiv")
          instructionOpcode = llvm::Instruction::UDiv;
        else if (opcode == "sdiv")
          instructionOpcode = llvm::Instruction::SDiv;
        else if (opcode == "urem")
          instructionOpcode = llvm::Instruction::URem;
        else if (opcode == "srem")
          instructionOpcode = llvm::Instruction::SRem;
        else if (opcode == "and")
          instructionOpcode = llvm::Instruction::And;
        else if (opcode == "or")
          instructionOpcode = llvm::Instruction::Or;
        else if (opcode == "xor")
          instructionOpcode = llvm::Instruction::Xor;
        else if (opcode == "shl")
          instructionOpcode = llvm::Instruction::Shl;
        else if (opcode == "lshr")
          instructionOpcode = llvm::Instruction::LShr;
        else if (opcode == "ashr")
          instructionOpcode = llvm::Instruction::AShr;
        else if (opcode == "fadd")
          instructionOpcode = llvm::Instruction::FAdd;
        else if (opcode == "fsub")
          instructionOpcode = llvm::Instruction::FSub;
        else if (opcode == "fmul")
          instructionOpcode = llvm::Instruction::FMul;
        else if (opcode == "fdiv")
          instructionOpcode = llvm::Instruction::FDiv;
        else if (opcode == "frem")
          instructionOpcode = llvm::Instruction::FRem;
        else
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              ("unsupported meta opcode '" + opcode + "'").c_str());
        if (body.at(TokenKind::Identifier))
          skipType(body);
        auto lhs = operand(body);
        if (!lhs || !body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed binary operation");
        auto rhs = operand(body);
        if (!rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed binary operation");
        value = emitBinary(instructionOpcode, *lhs, *rhs);
      }
      if (value == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "meta instruction failed");
      Values[result] = value;
      while (!body.atEnd() && body.getTokens().getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    if (body.atKeyword("call")) {
      uint32_t line = body.getTokens().getLine(body.getIndex());
      body.advance();
      if (body.at(TokenKind::Identifier))
        skipType(body);
      if (!body.at(TokenKind::GlobalName))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected meta callee");
      std::string callee = stripSigil(body.spelling());
      TokenIndex location = body.getIndex();
      body.advance();
      if (!body.consume(TokenKind::LParen))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected call arguments");
      llvm::SmallVector<builder::Handle, 4> arguments;
      while (!body.atEnd() && !body.at(TokenKind::RParen)) {
        auto argument = operand(body);
        if (!argument)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed call argument");
        arguments.push_back(*argument);
        if (!body.consume(TokenKind::Comma))
          break;
      }
      if (!body.consume(TokenKind::RParen))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed call");
      if (emitRuntimeCall(callee, arguments, location) ==
          builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "call failed");
      while (!body.atEnd() && body.getTokens().getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    body.advance();
  }

  if (!sawReturn && hasImplicitQuote) {
    if (!currentTerminated)
      Builder.ret(Current, implicitQuote);
    sawReturn = true;
  }
  if (!sawReturn && definition.ReturnKind == ValueKind::Void) {
    builder::Handle zero = Builder.constantInteger(I64, 0);
    if (!currentTerminated)
      Builder.ret(Current, zero);
    sawReturn = true;
  }
  return sawReturn;
}

llvm::Expected<Value> Compiler::compile(const FunctionDefinition &definition,
                                        llvm::ArrayRef<Value> arguments) {
  CompileError.clear();
  I8 = Builder.integerType(8);
  I1 = Builder.integerType(1);
  I64 = Builder.integerType(64);
  Ptr = Builder.pointerType();
  if (I8 == builder::InvalidHandle || I1 == builder::InvalidHandle ||
      I64 == builder::InvalidHandle || Ptr == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT types");
  builder::Handle functionType = Builder.functionType(I64, {Ptr});
  builder::Handle function = Builder.function(functionType, "__pllvm_meta_jit");
  if (function == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT function");
  builder::Handle entry = Builder.block(function, "entry");
  if (entry == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT entry");
  auto compiled = compileBody(definition, function, entry, arguments);
  if (!compiled)
    return compiled.takeError();
  if (!*compiled)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta function has no return");
  std::string error;
  if (!Builder.verify(error))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta JIT verification: " + error);
  return llvm::Expected<Value>(Value{});
}

} // namespace

JITExecutor::JITExecutor(Runtime &runtime, DiagnosticEngine &diagnostics)
    : RuntimeRef(runtime) {
  (void)diagnostics;
}

llvm::Expected<Value> JITExecutor::execute(const FunctionDefinition &definition,
                                           llvm::ArrayRef<Value> arguments) {
  auto jitOrErr = JIT::create();
  if (!jitOrErr)
    return jitOrErr.takeError();
  std::unique_ptr<JIT> jit = std::move(*jitOrErr);
  builder::Builder builder(jit->getContext(), "pllvm-meta");
  Compiler compiler(RuntimeRef, builder);
  auto compiled = compiler.compile(definition, arguments);
  if (!compiled)
    return compiled.takeError();
  auto module = builder.takeModule();
  if (llvm::Error error = jit->addModule(std::move(module)))
    return std::move(error);
  std::vector<uint64_t> boxed;
  boxed.reserve(arguments.size());
  for (const Value &argument : arguments)
    boxed.push_back(boxValue(argument));
  pllvm_meta_jit_reset_error();
  auto result = jit->callUInt(
      "__pllvm_meta_jit",
      {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(boxed.data()))});
  if (!result)
    return result.takeError();
  char errorBuffer[512] = {};
  size_t errorLength =
      pllvm_meta_jit_pending_error(errorBuffer, sizeof(errorBuffer));
  if (errorLength != 0)
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(), "%s",
        std::string(errorBuffer, errorLength).c_str());
  if (definition.ReturnKind == ValueKind::Void)
    return Value{};
  Value *value = getValue(*result);
  if (!value)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta JIT returned an invalid value");
  Value resultValue = *value;
  if (definition.ReturnKind == ValueKind::Integer &&
      resultValue.Kind == ValueKind::Integer && definition.ReturnBits != 0)
    resultValue.Integer =
        resultValue.Integer.sextOrTrunc(definition.ReturnBits);
  return resultValue;
}

} // namespace pllvm::meta
