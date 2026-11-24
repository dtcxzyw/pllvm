// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Engine.h"

#include "pllvm/Meta/JITExecutor.h"

#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>
#include <cctype>

namespace pllvm::meta {

namespace {

enum class FloatType {
  Half,
  BFloat,
  Float,
  Double,
  X86_FP80,
  FP128,
  PPC_FP128,
};

const llvm::fltSemantics &floatSemantics(FloatType type) {
  switch (type) {
  case FloatType::Half:
    return llvm::APFloat::IEEEhalf();
  case FloatType::BFloat:
    return llvm::APFloat::BFloat();
  case FloatType::Float:
    return llvm::APFloat::IEEEsingle();
  case FloatType::Double:
    return llvm::APFloat::IEEEdouble();
  case FloatType::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case FloatType::FP128:
    return llvm::APFloat::IEEEquad();
  case FloatType::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  return llvm::APFloat::IEEEdouble();
}

bool isIntegerName(llvm::StringRef spelling, unsigned &bits) {
  if (!spelling.starts_with("i") || spelling.size() < 2)
    return false;
  uint64_t value = 0;
  if (spelling.drop_front().getAsInteger(10, value) || value == 0 ||
      value > (1u << 23))
    return false;
  bits = static_cast<unsigned>(value);
  return true;
}

bool isByteName(llvm::StringRef spelling, unsigned &bits) {
  if (!spelling.starts_with("b") || spelling.size() < 2)
    return false;
  uint64_t value = 0;
  if (spelling.drop_front().getAsInteger(10, value) || value == 0 ||
      value > (1u << 23))
    return false;
  bits = static_cast<unsigned>(value);
  return true;
}

bool isFloatName(llvm::StringRef spelling, FloatType &type) {
  if (spelling == "half")
    type = FloatType::Half;
  else if (spelling == "bfloat")
    type = FloatType::BFloat;
  else if (spelling == "float")
    type = FloatType::Float;
  else if (spelling == "double")
    type = FloatType::Double;
  else if (spelling == "x86_fp80")
    type = FloatType::X86_FP80;
  else if (spelling == "fp128")
    type = FloatType::FP128;
  else if (spelling == "ppc_fp128")
    type = FloatType::PPC_FP128;
  else
    return false;
  return true;
}

std::optional<ValueKind> metaKindForName(llvm::StringRef name) {
  return llvm::StringSwitch<std::optional<ValueKind>>(name)
      .Case("module", ValueKind::Module)
      .Case("function", ValueKind::Function)
      .Case("global", ValueKind::Global)
      .Case("block", ValueKind::Block)
      .Case("value", ValueKind::Value)
      .Case("type", ValueKind::Type)
      .Case("attribute", ValueKind::Attribute)
      .Case("metadata", ValueKind::Metadata)
      .Case("debug", ValueKind::DebugMetadata)
      .Case("code", ValueKind::Code)
      .Case("symbol", ValueKind::Symbol)
      .Case("label", ValueKind::Value)
      .Case("token", ValueKind::Value)
      .Default(std::nullopt);
}

struct TypeSpec {
  enum class Kind {
    Void,
    Integer,
    Float,
    Pointer,
    Aggregate,
    Meta,
    String,
    List,
  };

  Kind TypeKind = Kind::Integer;
  unsigned Bits = 64;
  FloatType Float = FloatType::Double;
  ValueKind Meta = ValueKind::Value;
  std::string Spelling;
  std::vector<TypeSpec> Elements;
  uint64_t ArrayCount = 0;
  bool Packed = false;

  bool isVoid() const { return TypeKind == Kind::Void; }
  bool isInteger() const { return TypeKind == Kind::Integer; }
  bool isFloat() const { return TypeKind == Kind::Float; }
  bool isAggregate() const { return TypeKind == Kind::Aggregate; }
  bool isMeta() const { return TypeKind == Kind::Meta; }
};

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

struct Instruction {
  TokenIndex Begin;
  TokenIndex End;
};

struct Block {
  std::string Label;
  llvm::SmallVector<Instruction, 0> Instructions;
};

struct ParsedBody {
  llvm::SmallVector<Block, 0> Blocks;
  llvm::StringMap<unsigned> BlockIndex;
};

bool skipBalanced(Cursor &cursor, TokenKind open, TokenKind close) {
  if (!cursor.at(open))
    return false;
  unsigned depth = 0;
  do {
    if (cursor.at(open))
      ++depth;
    else if (cursor.at(close)) {
      --depth;
      if (depth == 0) {
        cursor.advance();
        return true;
      }
    }
    cursor.advance();
  } while (!cursor.atEnd());
  return false;
}

bool parseTypeSpec(Cursor &cursor, TypeSpec &type);

bool parseTypeSpec(Cursor &cursor, TypeSpec &type) {
  type = TypeSpec();
  if (cursor.atEnd())
    return false;
  if (cursor.atKeyword("void")) {
    type.TypeKind = TypeSpec::Kind::Void;
    type.Spelling = "void";
    cursor.advance();
    return true;
  }
  if (cursor.atKeyword("ptr")) {
    type.TypeKind = TypeSpec::Kind::Pointer;
    type.Bits = 64;
    type.Spelling = "ptr";
    cursor.advance();
    return true;
  }
  if (cursor.atKeyword("str")) {
    type.TypeKind = TypeSpec::Kind::String;
    type.Spelling = "str";
    cursor.advance();
    return true;
  }
  if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
      cursor.at(TokenKind::Less)) {
    TokenKind opener = cursor.peek().Kind;
    if (opener == TokenKind::LBracket) {
      type.TypeKind = TypeSpec::Kind::Aggregate;
      type.Spelling = "[";
      cursor.advance();
      if (cursor.at(TokenKind::Integer)) {
        cursor.spelling().getAsInteger(10, type.ArrayCount);
        cursor.advance();
      }
      cursor.consumeKeyword("x");
      TypeSpec element;
      if (parseTypeSpec(cursor, element))
        type.Elements.push_back(std::move(element));
      cursor.consume(TokenKind::RBracket);
      return true;
    }
    if (opener == TokenKind::Less && cursor.peek(1).Kind == TokenKind::LBrace) {
      type.TypeKind = TypeSpec::Kind::Aggregate;
      type.Packed = true;
      cursor.advance(2);
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
        TypeSpec element;
        if (!parseTypeSpec(cursor, element))
          break;
        type.Elements.push_back(std::move(element));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBrace);
      cursor.consume(TokenKind::Greater);
      return true;
    }
    if (opener == TokenKind::LBrace) {
      type.TypeKind = TypeSpec::Kind::Aggregate;
      cursor.advance();
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
        TypeSpec element;
        if (!parseTypeSpec(cursor, element))
          break;
        type.Elements.push_back(std::move(element));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBrace);
      return true;
    }
    type.TypeKind = TypeSpec::Kind::Aggregate;
    skipBalanced(cursor, TokenKind::Less, TokenKind::Greater);
    return true;
  }
  if (cursor.at(TokenKind::LocalName)) {
    type.TypeKind = TypeSpec::Kind::Aggregate;
    type.Spelling = cursor.spelling().str();
    cursor.advance();
    return true;
  }
  if (!cursor.at(TokenKind::Identifier))
    return false;

  llvm::StringRef spelling = cursor.spelling();
  unsigned bits = 0;
  if (isIntegerName(spelling, bits) || isByteName(spelling, bits)) {
    type.TypeKind = TypeSpec::Kind::Integer;
    type.Bits = bits;
    type.Spelling = spelling.str();
    cursor.advance();
    return true;
  }
  FloatType floatType;
  if (isFloatName(spelling, floatType)) {
    type.TypeKind = TypeSpec::Kind::Float;
    type.Float = floatType;
    type.Bits = llvm::APFloat::semanticsSizeInBits(floatSemantics(floatType));
    type.Spelling = spelling.str();
    cursor.advance();
    return true;
  }
  if (auto meta = metaKindForName(spelling)) {
    type.TypeKind = TypeSpec::Kind::Meta;
    type.Meta = *meta;
    type.Spelling = spelling.str();
    cursor.advance();
    return true;
  }
  if (spelling == "list") {
    type.TypeKind = TypeSpec::Kind::List;
    type.Spelling = "list";
    cursor.advance();
    if (cursor.at(TokenKind::Less))
      skipBalanced(cursor, TokenKind::Less, TokenKind::Greater);
    return true;
  }
  // Named or target-extension type spelling.
  type.TypeKind = TypeSpec::Kind::Aggregate;
  type.Spelling = spelling.str();
  cursor.advance();
  if (cursor.at(TokenKind::LParen))
    skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
  return true;
}

Value zeroValue(const TypeSpec &type) {
  if (type.isFloat())
    return Value::floating(llvm::APFloat::getZero(floatSemantics(type.Float)));
  if (type.isAggregate()) {
    std::vector<Value> elements;
    for (const TypeSpec &element : type.Elements)
      elements.push_back(zeroValue(element));
    return Value::aggregate(std::move(elements));
  }
  if (type.isVoid())
    return Value();
  unsigned bits = type.Bits ? type.Bits : 1;
  return Value::integer(llvm::APInt(bits, 0));
}

uint64_t typeSize(const TypeSpec &type) {
  switch (type.TypeKind) {
  case TypeSpec::Kind::Void:
    return 0;
  case TypeSpec::Kind::Integer:
    return (type.Bits + 7) / 8;
  case TypeSpec::Kind::Float:
    return (llvm::APFloat::semanticsSizeInBits(floatSemantics(type.Float)) +
            7) /
           8;
  case TypeSpec::Kind::Pointer:
    return 8;
  case TypeSpec::Kind::Aggregate: {
    if (type.ArrayCount != 0)
      return type.ArrayCount *
             (type.Elements.empty() ? 1 : typeSize(type.Elements.front()));
    uint64_t size = 0;
    for (const TypeSpec &element : type.Elements)
      size += typeSize(element);
    return size;
  }
  default:
    return 1;
  }
}

TokenKind classifySpelling(llvm::StringRef text) {
  if (text.empty())
    return TokenKind::Identifier;
  if (text.starts_with("%"))
    return TokenKind::LocalName;
  if (text.starts_with("@"))
    return TokenKind::GlobalName;
  if (text.starts_with("$"))
    return TokenKind::MetaName;
  if (text.starts_with("!"))
    return TokenKind::MetadataName;
  if (text.starts_with("#"))
    return TokenKind::AttrGroup;
  if (text.starts_with("\"") || text.starts_with("c\""))
    return TokenKind::String;
  if (llvm::isDigit(text.front()) ||
      ((text.front() == '-' || text.front() == '+') && text.size() > 1 &&
       llvm::isDigit(text[1])))
    return text.contains('.') || text.contains('e') || text.contains('E')
               ? TokenKind::Float
               : TokenKind::Integer;
  return TokenKind::Identifier;
}

Token syntheticToken(llvm::StringRef text) {
  return Token{classifySpelling(text), 0, static_cast<uint32_t>(text.size())};
}

void appendTextPiece(uint64_t quote, llvm::StringRef text, uint32_t line) {
  Token token = syntheticToken(text);
  ::pllvm_meta_quote_append(quote, static_cast<uint64_t>(token.Kind),
                            text.data(), text.size(), line);
}

void appendFragmentPiece(uint64_t quote,
                         std::shared_ptr<const CodeFragment> source,
                         bool isCode, uint32_t line) {
  if (!source)
    return;
  Value value;
  value.Kind = isCode ? ValueKind::Code : ValueKind::Symbol;
  value.Fragment = std::move(source);
  uint64_t handle = boxValue(std::move(value));
  ::pllvm_meta_quote_splice(quote, handle, line);
}

} // namespace

static std::string renderFloat(const llvm::APFloat &value) {
  llvm::SmallString<64> text;
  value.toString(text);
  return text.str().str();
}

llvm::Expected<llvm::SmallVector<Token, 0>>
renderValueTokens(const Value &value, DiagnosticEngine &diagnostics,
                  TokenIndex location) {
  llvm::SmallVector<Token, 0> tokens;
  switch (value.Kind) {
  case ValueKind::Type:
  case ValueKind::Symbol:
  case ValueKind::String:
    if (!value.Text.empty()) {
      tokens.push_back(syntheticToken(value.Text));
      return tokens;
    }
    break;
  case ValueKind::Integer: {
    llvm::SmallString<64> text;
    value.Integer.toString(text, 10, true);
    tokens.push_back(syntheticToken(text));
    return tokens;
  }
  case ValueKind::Float: {
    std::string text = renderFloat(value.Float);
    tokens.push_back(syntheticToken(text));
    return tokens;
  }
  default:
    break;
  }
  (void)diagnostics;
  (void)location;
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "value has no source representation");
}

struct Engine::Impl {
  Impl(Runtime &runtime, DiagnosticEngine &diagnostics)
      : RuntimeRef(runtime), Diagnostics(diagnostics) {}

  Runtime &RuntimeRef;
  DiagnosticEngine &Diagnostics;
  const TokenizedBuffer *ActiveTokens = nullptr;
  const FunctionDefinition *ActiveDefinition = nullptr;
  std::string ActiveFunctionName;

  llvm::Error error(const llvm::Twine &message) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   message.str().c_str());
  }

  llvm::Error errorAt(const llvm::Twine &message, TokenIndex location) {
    if (ActiveTokens && location.isValid()) {
      uint32_t line = ActiveTokens->getLine(location);
      uint32_t column = 1;
      const Token &token = ActiveTokens->getToken(location);
      const SourceManager &manager = ActiveTokens->getSourceManager();
      SourceLocation sourceLocation =
          manager.getLocation(ActiveTokens->getFileID(), token.Offset);
      column = manager.getLineCol(sourceLocation).column;
      return error(message + " at line " + llvm::Twine(line) + ":" +
                   llvm::Twine(column));
    }
    return error(message);
  }

  llvm::Expected<ParsedBody> parseBody(const FunctionDefinition &definition) {
    if (definition.Tokens == nullptr)
      return error("compile-time function '" + definition.Name +
                   "' has no token buffer");
    ParsedBody body;
    const TokenizedBuffer &tokens = *definition.Tokens;
    uint32_t begin = definition.BodyOpen.getRawEncoding() + 1;
    uint32_t end = definition.BodyClose.getRawEncoding();
    if (begin > end)
      begin = end;
    Block *current = nullptr;
    uint32_t index = begin;
    while (index < end) {
      TokenIndex token(index);
      if ((tokens.getToken(token).Kind == TokenKind::Identifier ||
           tokens.getToken(token).Kind == TokenKind::String ||
           tokens.getToken(token).Kind == TokenKind::Integer) &&
          index + 1 < end &&
          tokens.getToken(TokenIndex(index + 1)).Kind == TokenKind::Colon) {
        Block block;
        block.Label = tokens.getSpelling(token).str();
        body.Blocks.push_back(std::move(block));
        body.BlockIndex[body.Blocks.back().Label] =
            static_cast<unsigned>(body.Blocks.size() - 1);
        current = &body.Blocks.back();
        index += 2;
        continue;
      }
      if (!current) {
        Block block;
        block.Label = "entry";
        body.Blocks.push_back(std::move(block));
        body.BlockIndex[body.Blocks.back().Label] = 0;
        current = &body.Blocks.back();
      }
      TokenIndex start(index);
      uint32_t line = tokens.getLine(start);
      unsigned depth = 0;
      bool inQuote = false;
      TokenIndex last(index);
      while (index < end) {
        const Token &next = tokens.getToken(TokenIndex(index));
        if (!inQuote && depth == 0 && index != start.getRawEncoding() &&
            tokens.getLine(TokenIndex(index)) > line)
          break;
        if (next.Kind == TokenKind::Identifier &&
            tokens.getSpelling(TokenIndex(index)) == "quote" &&
            index + 1 < end &&
            tokens.getToken(TokenIndex(index + 1)).Kind == TokenKind::LBrace) {
          inQuote = true;
        }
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
          if (inQuote && depth == 0 && next.Kind == TokenKind::RBrace)
            inQuote = false;
        }
        last = TokenIndex(index);
        ++index;
        if (!inQuote && depth == 0 && index < end &&
            (tokens.getToken(TokenIndex(index)).Kind == TokenKind::Identifier ||
             tokens.getToken(TokenIndex(index)).Kind == TokenKind::String ||
             tokens.getToken(TokenIndex(index)).Kind == TokenKind::Integer) &&
            index + 1 < end &&
            tokens.getToken(TokenIndex(index + 1)).Kind == TokenKind::Colon)
          break;
      }
      current->Instructions.push_back({start, last});
    }
    if (body.Blocks.empty()) {
      Block block;
      block.Label = "entry";
      body.Blocks.push_back(std::move(block));
      body.BlockIndex["entry"] = 0;
    }
    return body;
  }

  llvm::Expected<Value> parseValue(Cursor &cursor, const TypeSpec &type,
                                   const llvm::StringMap<Value> &ssaValues,
                                   const llvm::StringMap<Value> &metaValues,
                                   TokenIndex location) {
    if (type.isInteger() && type.Bits == 1 && startsConfigPredicate(cursor))
      return parseConfigPredicate(cursor, location);
    if (type.isMeta() && type.Meta == ValueKind::Code &&
        cursor.atKeyword("quote"))
      return evaluateQuoteAfterKeyword(cursor, metaValues, location);
    if (cursor.at(TokenKind::LocalName)) {
      llvm::StringRef name = cursor.spelling().drop_front();
      TokenIndex use = cursor.getIndex();
      cursor.advance();
      auto found = ssaValues.find(name);
      if (found == ssaValues.end())
        return errorAt("unknown meta value '%" + name.str() + "'", use);
      return found->second;
    }
    if (cursor.at(TokenKind::MetaName)) {
      llvm::StringRef name = cursor.spelling().drop_front();
      cursor.advance();
      auto found = metaValues.find(name);
      if (found != metaValues.end())
        return found->second;
      auto constant = RuntimeRef.findConstant(name);
      if (!constant)
        return constant.takeError();
      return *constant;
    }
    if (cursor.at(TokenKind::GlobalName)) {
      Value value = Value::text(ValueKind::Symbol, cursor.spelling().str());
      cursor.advance();
      return value;
    }
    if (cursor.at(TokenKind::MetadataName)) {
      Value value = Value::handle(ValueKind::Metadata,
                                  llvm::hash_value(cursor.spelling().str()));
      value.Text = cursor.spelling().str();
      cursor.advance();
      return value;
    }
    if (cursor.at(TokenKind::String) || cursor.at(TokenKind::CString)) {
      Value value = Value::text(ValueKind::String, cursor.spelling().str());
      cursor.advance();
      return value;
    }
    if (cursor.atKeyword("blockaddress")) {
      cursor.advance();
      skipBalanced(cursor, TokenKind::LParen, TokenKind::RParen);
      return Value::integer(llvm::APInt(64, 0));
    }
    if (cursor.atKeyword("null")) {
      cursor.advance();
      Value value;
      value.Kind = ValueKind::Null;
      return value;
    }
    if (cursor.atKeyword("true") || cursor.atKeyword("false")) {
      bool truth = cursor.atKeyword("true");
      cursor.advance();
      unsigned bits = type.isInteger() && type.Bits ? type.Bits : 1;
      return Value::integer(llvm::APInt(bits, truth ? 1 : 0));
    }
    if (cursor.atKeyword("zeroinitializer") || cursor.atKeyword("undef") ||
        cursor.atKeyword("poison")) {
      cursor.advance();
      return zeroValue(type);
    }
    if (cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
        cursor.at(TokenKind::Less)) {
      bool packed = false;
      TokenKind opener = cursor.peek().Kind;
      TokenKind closer = opener == TokenKind::LBrace     ? TokenKind::RBrace
                         : opener == TokenKind::LBracket ? TokenKind::RBracket
                                                         : TokenKind::Greater;
      if (opener == TokenKind::Less &&
          cursor.peek(1).Kind == TokenKind::LBrace) {
        packed = true;
        cursor.advance(2);
        closer = TokenKind::RBrace;
      } else {
        cursor.advance();
      }
      std::vector<Value> elements;
      size_t index = 0;
      while (!cursor.atEnd() && !cursor.at(closer)) {
        TypeSpec elementType =
            index < type.Elements.size() ? type.Elements[index] : TypeSpec();
        TypeSpec explicitElement;
        TokenIndex elementBegin = cursor.getIndex();
        Cursor savedCursor = cursor;
        bool haveType = parseTypeSpec(cursor, explicitElement);
        if (haveType)
          elementType = std::move(explicitElement);
        else
          cursor = savedCursor;
        llvm::Expected<Value> element = Value();
        if (haveType && !startsValue(cursor)) {
          element = RuntimeRef.resolveType(
              tokenRangeText(elementBegin, cursor.previousIndex()), location);
        } else {
          element =
              parseValue(cursor, elementType, ssaValues, metaValues, location);
        }
        if (!element)
          return element.takeError();
        elements.push_back(*element);
        ++index;
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(closer);
      if (packed)
        cursor.consume(TokenKind::Greater);
      return Value::aggregate(std::move(elements));
    }
    bool negative = false;
    if (cursor.at(TokenKind::Minus)) {
      negative = true;
      cursor.advance();
    } else if (cursor.at(TokenKind::Plus)) {
      cursor.advance();
    }
    if (type.isFloat()) {
      if (cursor.at(TokenKind::Float) || cursor.at(TokenKind::Integer)) {
        llvm::StringRef text = cursor.spelling();
        cursor.advance();
        llvm::APFloat value(floatSemantics(type.Float));
        if (text.starts_with("0x") && text.size() > 2) {
          unsigned width =
              llvm::APFloat::semanticsSizeInBits(floatSemantics(type.Float));
          llvm::APInt bits(width, text.drop_front(2), 16);
          value = llvm::APFloat(floatSemantics(type.Float), bits);
        } else {
          auto status =
              value.convertFromString(text, llvm::APFloat::rmNearestTiesToEven);
          if (!status) {
            llvm::consumeError(status.takeError());
            return errorAt("invalid floating-point meta value", location);
          }
        }
        if (negative)
          value.changeSign();
        return Value::floating(std::move(value));
      }
      return errorAt("expected a floating-point meta value", location);
    }
    if (cursor.at(TokenKind::Integer)) {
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
      unsigned bits = type.isInteger() && type.Bits ? type.Bits : 64;
      llvm::APInt value(bits, text, radix);
      if (negative)
        value = -value;
      return Value::integer(std::move(value));
    }
    return errorAt("expected a meta value, found '" + cursor.spelling() + "'",
                   cursor.getIndex());
  }

  bool startsValue(const Cursor &cursor) const {
    switch (cursor.peek().Kind) {
    case TokenKind::LocalName:
    case TokenKind::MetaName:
    case TokenKind::GlobalName:
    case TokenKind::MetadataName:
    case TokenKind::String:
    case TokenKind::CString:
    case TokenKind::Integer:
    case TokenKind::Float:
    case TokenKind::Minus:
    case TokenKind::Plus:
    case TokenKind::LBrace:
    case TokenKind::LBracket:
    case TokenKind::Less:
      return true;
    case TokenKind::Identifier:
      return llvm::StringSwitch<bool>(cursor.spelling())
          .Cases({"true", "false", "null", "undef", "poison", "zeroinitializer",
                  "blockaddress"},
                 true)
          .Default(false);
    default:
      return false;
    }
  }

  std::string tokenRangeText(TokenIndex begin, TokenIndex end) const {
    std::string text;
    for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
      if (!text.empty())
        text += " ";
      text += ActiveTokens->getSpelling(TokenIndex(i));
    }
    return text;
  }

  bool startsConfigPredicate(const Cursor &cursor) const {
    size_t offset = cursor.peek().Kind == TokenKind::Exclaim ? 1 : 0;
    if (cursor.peek(offset).Kind != TokenKind::Identifier)
      return false;
    return llvm::StringSwitch<bool>(cursor.spelling(offset))
        .Cases({"cfg", "llvm_version", "target_arch", "target_os", "target_env",
                "target_pointer_width", "target_feature", "feature"},
               true)
        .Default(false);
  }

  llvm::Expected<Value> parseConfigPredicate(Cursor &cursor,
                                             TokenIndex location) {
    TokenIndex begin = cursor.getIndex();
    if (cursor.at(TokenKind::Exclaim))
      cursor.advance();
    llvm::StringRef name = cursor.spelling();
    cursor.advance();
    if (name == "cfg") {
      if (!cursor.consume(TokenKind::LParen))
        return errorAt("expected '(' after cfg", location);
      unsigned depth = 1;
      while (!cursor.atEnd()) {
        if (cursor.at(TokenKind::LParen))
          ++depth;
        else if (cursor.at(TokenKind::RParen)) {
          if (--depth == 0) {
            cursor.advance();
            break;
          }
        }
        cursor.advance();
      }
    } else {
      if (cursor.at(TokenKind::EqualEqual) || cursor.at(TokenKind::NotEqual) ||
          cursor.at(TokenKind::Less) || cursor.at(TokenKind::LessEqual) ||
          cursor.at(TokenKind::Greater) || cursor.at(TokenKind::GreaterEqual) ||
          cursor.at(TokenKind::Equal))
        cursor.advance();
      if (cursor.at(TokenKind::Integer) || cursor.at(TokenKind::String) ||
          cursor.at(TokenKind::CString))
        cursor.advance();
    }
    return RuntimeRef.evaluatePredicate(
        tokenRangeText(begin, cursor.previousIndex()), location);
  }

  llvm::Expected<Value>
  parseTypedValue(Cursor &cursor, const llvm::StringMap<Value> &ssaValues,
                  const llvm::StringMap<Value> &metaValues,
                  TokenIndex location) {
    if (startsConfigPredicate(cursor))
      return parseConfigPredicate(cursor, location);
    // Untyped value forms.
    if (cursor.at(TokenKind::LocalName) || cursor.at(TokenKind::MetaName) ||
        cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::String) ||
        cursor.at(TokenKind::CString) || cursor.at(TokenKind::MetadataName) ||
        cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::LBracket) ||
        cursor.at(TokenKind::Less) || cursor.atKeyword("null") ||
        cursor.atKeyword("true") || cursor.atKeyword("false") ||
        cursor.atKeyword("zeroinitializer") || cursor.atKeyword("undef") ||
        cursor.atKeyword("poison") || cursor.atKeyword("blockaddress")) {
      TypeSpec inferred;
      return parseValue(cursor, inferred, ssaValues, metaValues, location);
    }
    TokenIndex typeBegin = cursor.getIndex();
    TypeSpec type;
    if (!parseTypeSpec(cursor, type))
      return errorAt("expected a typed meta call argument", location);
    if (type.isMeta() && type.Meta == ValueKind::Type &&
        !cursor.at(TokenKind::LocalName) && !cursor.at(TokenKind::MetaName)) {
      TokenIndex referencedBegin = cursor.getIndex();
      TypeSpec referenced;
      if (parseTypeSpec(cursor, referenced))
        return RuntimeRef.resolveType(
            tokenRangeText(referencedBegin, cursor.previousIndex()), location);
    }
    if (!startsValue(cursor) && !cursor.at(TokenKind::DoubleColon)) {
      // A bare type spelling is a type value.
      return RuntimeRef.resolveType(
          tokenRangeText(typeBegin, cursor.previousIndex()), location);
    }
    auto value = parseValue(cursor, type, ssaValues, metaValues, location);
    if (!value)
      return value.takeError();
    if (type.isInteger() && value->Kind == ValueKind::Integer &&
        value->Integer.getBitWidth() != type.Bits)
      value->Integer = value->Integer.sextOrTrunc(type.Bits);
    return *value;
  }

  llvm::Expected<Value>
  evaluateQuoteAfterKeyword(Cursor &cursor,
                            const llvm::StringMap<Value> &metaValues,
                            TokenIndex location) {
    if (!cursor.consumeKeyword("quote"))
      return errorAt("expected quote", location);
    return evaluateQuote(cursor, metaValues, location);
  }

  llvm::Expected<Value> evaluateQuote(Cursor &cursor,
                                      const llvm::StringMap<Value> &metaValues,
                                      TokenIndex location) {
    if (!cursor.consume(TokenKind::LBrace))
      return errorAt("expected '{' after quote", location);
    uint32_t open = cursor.getIndex().getRawEncoding() - 1;
    uint32_t close = findMatchingBrace(open);
    if (close == UINT32_MAX)
      return errorAt("unterminated quote", location);
    uint64_t templateId = 0;
    if (ActiveDefinition)
      templateId = ActiveDefinition->QuoteTemplates.lookup(open);
    uint64_t quote = ::pllvm_meta_quote_begin(templateId);
    const TokenizedBuffer &tokens = *ActiveTokens;
    for (uint32_t index = open + 1; index < close; ++index) {
      TokenIndex token(index);
      if (tokens.getToken(token).Kind == TokenKind::Identifier &&
          tokens.getSpelling(token) == "quote" && index + 1 < close &&
          tokens.getToken(TokenIndex(index + 1)).Kind == TokenKind::LBrace)
        return errorAt("quotes do not nest", token);
      if (tokens.getToken(token).Kind == TokenKind::MetaName) {
        llvm::StringRef name = tokens.getSpelling(token).drop_front();
        auto found = metaValues.find(name);
        if (found == metaValues.end()) {
          auto constant = RuntimeRef.findConstant(name);
          if (!constant) {
            llvm::consumeError(constant.takeError());
            return errorAt("unknown macro parameter '$" + name.str() + "'",
                           token);
          }
          if (auto append = appendValue(quote, *constant, token))
            return append;
        } else {
          if (auto append = appendValue(quote, found->second, token))
            return append;
        }
        continue;
      }
      ::pllvm_meta_quote_append(
          quote, static_cast<uint64_t>(tokens.getToken(token).Kind),
          tokens.getSpelling(token).data(), tokens.getSpelling(token).size(),
          tokens.getLine(token));
    }
    // Position the cursor after the closing brace.
    while (!cursor.atEnd() && cursor.getIndex().getRawEncoding() <= close)
      cursor.advance();
    uint64_t result = ::pllvm_meta_quote_finish(quote);
    Value *boxed = getValue(result);
    if (!boxed)
      return errorAt("failed to construct quote", location);
    return *boxed;
  }

  uint32_t findMatchingBrace(uint32_t open) const {
    unsigned depth = 0;
    const TokenizedBuffer &tokens = *ActiveTokens;
    for (uint32_t i = open; i < tokens.size(); ++i) {
      TokenKind kind = tokens.getToken(TokenIndex(i)).Kind;
      if (kind == TokenKind::LBrace)
        ++depth;
      else if (kind == TokenKind::RBrace) {
        --depth;
        if (depth == 0)
          return i;
      }
    }
    return UINT32_MAX;
  }

  llvm::Error appendValue(uint64_t quote, const Value &value,
                          TokenIndex location) {
    if (value.Kind == ValueKind::Code) {
      if (!value.Fragment)
        return llvm::Error::success();
      appendFragmentPiece(quote, value.Fragment, true,
                          ActiveTokens->getLine(location));
      return llvm::Error::success();
    }
    switch (value.Kind) {
    case ValueKind::Type:
    case ValueKind::Symbol:
    case ValueKind::String:
    case ValueKind::Value: {
      if (value.Fragment) {
        appendFragmentPiece(quote, value.Fragment, false,
                            ActiveTokens->getLine(location));
        return llvm::Error::success();
      }
      if (value.Text.empty())
        return errorAt("value cannot be spliced into a quote", location);
      appendTextPiece(quote, value.Text, ActiveTokens->getLine(location));
      return llvm::Error::success();
    }
    case ValueKind::Integer: {
      llvm::SmallString<64> text;
      value.Integer.toString(text, 10, true);
      appendTextPiece(quote, text, ActiveTokens->getLine(location));
      return llvm::Error::success();
    }
    case ValueKind::Float:
      appendTextPiece(quote, renderFloat(value.Float),
                      ActiveTokens->getLine(location));
      return llvm::Error::success();
    case ValueKind::Aggregate:
    case ValueKind::List: {
      appendTextPiece(quote, "{", ActiveTokens->getLine(location));
      bool first = true;
      for (const Value &element : value.Elements) {
        if (!first)
          appendTextPiece(quote, ",", ActiveTokens->getLine(location));
        first = false;
        if (auto append = appendValue(quote, element, location))
          return append;
      }
      appendTextPiece(quote, "}", ActiveTokens->getLine(location));
      return llvm::Error::success();
    }
    case ValueKind::Null:
      appendTextPiece(quote, "null", ActiveTokens->getLine(location));
      return llvm::Error::success();
    default:
      return errorAt("builder handle cannot be spliced into a quote", location);
    }
  }

  llvm::Expected<Value> evaluateCall(Cursor &cursor,
                                     const llvm::StringMap<Value> &ssaValues,
                                     const llvm::StringMap<Value> &metaValues,
                                     TokenIndex location) {
    while (cursor.at(TokenKind::Identifier) &&
           llvm::StringSwitch<bool>(cursor.spelling())
               .Cases({"tail", "musttail", "notail", "fastcc", "coldcc", "fast",
                       "nnan", "ninf", "nsz", "arcp", "contract", "afn",
                       "reassoc", "nsw", "nuw", "exact"},
                      true)
               .Default(false))
      cursor.advance();
    TypeSpec returnType;
    if (!parseTypeSpec(cursor, returnType))
      return errorAt("expected a call return type", location);
    while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
      cursor.advance();
    if (!cursor.at(TokenKind::GlobalName))
      return errorAt("expected a meta function callee", location);
    std::string callee = cursor.spelling().str();
    cursor.advance();
    llvm::SmallVector<Value, 4> arguments;
    if (!cursor.consume(TokenKind::LParen))
      return errorAt("expected '(' in a compile-time call", location);
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      auto argument = parseTypedValue(cursor, ssaValues, metaValues, location);
      if (!argument)
        return argument.takeError();
      arguments.push_back(std::move(*argument));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RParen);
    auto result = RuntimeRef.call(callee, arguments, location);
    if (!result)
      return result.takeError();
    if (returnType.isInteger() && result->Kind == ValueKind::Integer &&
        result->Integer.getBitWidth() != returnType.Bits)
      result->Integer = result->Integer.sextOrTrunc(returnType.Bits);
    if (returnType.isFloat() && result->Kind == ValueKind::Integer) {
      llvm::APFloat value(floatSemantics(returnType.Float));
      value.convertFromAPInt(result->Integer, false,
                             llvm::APFloat::rmNearestTiesToEven);
      result = Value::floating(std::move(value));
    }
    return result;
  }

  llvm::Expected<Value> executeBody(const FunctionDefinition &definition,
                                    llvm::ArrayRef<Value> args) {
    auto bodyOrErr = parseBody(definition);
    if (!bodyOrErr)
      return bodyOrErr.takeError();
    ParsedBody &body = *bodyOrErr;
    llvm::SmallVector<Parameter, 0> parameters = definition.Parameters;
    if (parameters.empty()) {
      auto parsed = parseParameters(*definition.Tokens, definition.ParamsBegin,
                                    definition.ParamsEnd, false);
      if (!parsed)
        return parsed.takeError();
      parameters = std::move(*parsed);
    }
    if (parameters.size() != args.size())
      return error("compile-time function '" + definition.Name +
                   "' argument count mismatch");
    llvm::StringMap<Value> ssaValues;
    llvm::StringMap<Value> metaValues;
    for (size_t i = 0; i != parameters.size(); ++i) {
      const Parameter &parameter = parameters[i];
      Value value = args[i];
      switch (parameter.ParamKind) {
      case Parameter::Kind::SSAContainer:
        if (value.Kind == ValueKind::Integer && parameter.Bits)
          value.Integer = value.Integer.sextOrTrunc(parameter.Bits);
        else if (value.Kind != ValueKind::Integer &&
                 value.Kind != ValueKind::Float)
          return errorAt("parameter '%" + parameter.Name + "' expects a scalar",
                         definition.ParamsBegin);
        ssaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::Integer:
        if (value.Kind != ValueKind::Integer)
          return error("parameter '$" + parameter.Name +
                       "' expects an integer");
        value.Integer =
            value.Integer.sextOrTrunc(parameter.Bits ? parameter.Bits : 64);
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::Float:
        if (value.Kind != ValueKind::Float)
          return error("parameter '$" + parameter.Name +
                       "' expects a floating-point value");
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::String:
        if (value.Kind != ValueKind::String && value.Kind != ValueKind::Symbol)
          return error("parameter '$" + parameter.Name + "' expects a string");
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::Symbol:
        if (value.Kind != ValueKind::Symbol && value.Kind != ValueKind::String)
          return error("parameter '$" + parameter.Name + "' expects a symbol");
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::Type:
        if (value.Kind != ValueKind::Type)
          return error("parameter '$" + parameter.Name + "' expects a type");
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::Code:
        if (value.Kind != ValueKind::Code)
          return error("parameter '$" + parameter.Name + "' expects code");
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::Value:
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::Handle:
        if (!value.isHandle() && value.Kind != ValueKind::Type &&
            value.Kind != ValueKind::Symbol && value.Kind != ValueKind::Code)
          return error("parameter '$" + parameter.Name +
                       "' expects a meta value");
        metaValues[parameter.Name] = std::move(value);
        break;
      case Parameter::Kind::List:
        if (value.Kind != ValueKind::List && value.Kind != ValueKind::Aggregate)
          return error("parameter '$" + parameter.Name + "' expects a list");
        metaValues[parameter.Name] = std::move(value);
        break;
      }
    }

    struct ActiveGuard {
      Impl &Self;
      const TokenizedBuffer *PreviousTokens;
      const FunctionDefinition *PreviousDefinition;
      std::string PreviousName;
      ActiveGuard(Impl &self, const FunctionDefinition &definition)
          : Self(self), PreviousTokens(self.ActiveTokens),
            PreviousDefinition(self.ActiveDefinition),
            PreviousName(self.ActiveFunctionName) {
        Self.ActiveTokens = definition.Tokens;
        Self.ActiveDefinition = &definition;
        Self.ActiveFunctionName = definition.Name;
      }
      ~ActiveGuard() {
        Self.ActiveTokens = PreviousTokens;
        Self.ActiveDefinition = PreviousDefinition;
        Self.ActiveFunctionName = std::move(PreviousName);
      }
    } guard(*this, definition);

    Value implicitResult;
    bool hasImplicitResult = false;
    unsigned blockIndex = 0;
    std::string predecessor;
    unsigned steps = 0;
    while (steps++ < 1000000) {
      if (blockIndex >= body.Blocks.size())
        return error("compile-time function '" + definition.Name +
                     "' has no return block");
      Block &block = body.Blocks[blockIndex];
      bool returned = false;
      bool branched = false;
      unsigned nextBlock = 0;
      std::string nextPredecessor;
      for (const Instruction &instruction : block.Instructions) {
        Cursor cursor(*definition.Tokens, instruction.Begin, instruction.End);
        std::string resultName;
        bool metaResult = false;
        if ((cursor.at(TokenKind::LocalName) ||
             cursor.at(TokenKind::MetaName)) &&
            cursor.peek(1).Kind == TokenKind::Equal) {
          metaResult = cursor.at(TokenKind::MetaName);
          resultName = cursor.spelling().drop_front().str();
          cursor.advance(2);
        }
        if (cursor.atEnd())
          continue;
        llvm::StringRef opcode = cursor.spelling();
        TokenIndex location = cursor.getIndex();
        cursor.advance();

        if (opcode == "ret") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a return type", location);
          if (type.isVoid())
            return implicitResult;
          auto value =
              parseValue(cursor, type, ssaValues, metaValues, location);
          if (!value)
            return value.takeError();
          Value result = *value;
          if (type.isInteger() && result.Kind == ValueKind::Integer &&
              result.Integer.getBitWidth() != type.Bits)
            result.Integer = result.Integer.sextOrTrunc(type.Bits);
          return result;
        }
        if (opcode == "br") {
          if (cursor.consumeKeyword("label")) {
            if (!cursor.at(TokenKind::LocalName))
              return errorAt("expected a branch target", location);
            nextPredecessor = block.Label;
            auto found = body.BlockIndex.find(cursor.spelling().drop_front());
            if (found == body.BlockIndex.end())
              return errorAt("unknown block", location);
            cursor.advance();
            nextBlock = found->second;
            branched = true;
            returned = true;
            break;
          }
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a branch condition type", location);
          auto condition =
              parseValue(cursor, type, ssaValues, metaValues, location);
          if (!condition)
            return condition.takeError();
          if (condition->Kind != ValueKind::Integer)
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
          cursor.advance();
          std::string target =
              condition->Integer.isZero() ? falseTarget : trueTarget;
          auto found = body.BlockIndex.find(target);
          if (found == body.BlockIndex.end())
            return errorAt("unknown block", location);
          nextBlock = found->second;
          nextPredecessor = block.Label;
          branched = true;
          returned = true;
          break;
        }
        if (opcode == "unreachable")
          return errorAt("reached unreachable in a compile-time function",
                         location);
        if (opcode == "quote") {
          auto value = evaluateQuote(cursor, metaValues, location);
          if (!value)
            return value.takeError();
          if (!resultName.empty()) {
            if (metaResult)
              metaValues[resultName] = *value;
            else
              ssaValues[resultName] = *value;
            continue;
          }
          if (definition.AccumulateQuoteStatements) {
            if (!hasImplicitResult) {
              implicitResult = *value;
              hasImplicitResult = true;
            } else if (implicitResult.Kind == ValueKind::Code &&
                       value->Kind == ValueKind::Code) {
              uint64_t combined = ::pllvm_meta_quote_begin(0);
              appendFragmentPiece(combined, implicitResult.Fragment, true, 0);
              appendFragmentPiece(combined, value->Fragment, true, 0);
              uint64_t finished = ::pllvm_meta_quote_finish(combined);
              if (Value *boxed = getValue(finished))
                implicitResult = *boxed;
            }
            continue;
          }
          return *value;
        }
        if (opcode == "phi") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a phi type", location);
          Value selected = zeroValue(type);
          bool foundValue = false;
          while (!cursor.atEnd()) {
            if (!cursor.consume(TokenKind::LBracket))
              break;
            auto value =
                parseValue(cursor, type, ssaValues, metaValues, location);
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
          if (!predecessor.empty() && !foundValue)
            return errorAt("phi has no incoming value", location);
          if (metaResult)
            metaValues[resultName] = std::move(selected);
          else
            ssaValues[resultName] = std::move(selected);
          continue;
        }
        if (opcode == "icmp" || opcode == "fcmp") {
          llvm::StringRef predicate = cursor.spelling();
          cursor.advance();
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a comparison operand type", location);
          auto lhs = parseValue(cursor, type, ssaValues, metaValues, location);
          if (!lhs)
            return lhs.takeError();
          cursor.consume(TokenKind::Comma);
          auto rhs = parseValue(cursor, type, ssaValues, metaValues, location);
          if (!rhs)
            return rhs.takeError();
          bool result = false;
          if (opcode == "icmp") {
            if (lhs->Kind != ValueKind::Integer ||
                rhs->Kind != ValueKind::Integer)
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
            if (lhs->Kind != ValueKind::Float || rhs->Kind != ValueKind::Float)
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
          ssaValues[resultName] =
              Value::integer(llvm::APInt(1, result ? 1 : 0));
          continue;
        }
        if (opcode == "select") {
          TypeSpec conditionType;
          if (!parseTypeSpec(cursor, conditionType))
            return errorAt("expected a select condition type", location);
          auto condition = parseValue(cursor, conditionType, ssaValues,
                                      metaValues, location);
          if (!condition)
            return condition.takeError();
          if (condition->Kind != ValueKind::Integer ||
              condition->Integer.getBitWidth() != 1)
            return errorAt("select condition must be i1", location);
          cursor.consume(TokenKind::Comma);
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a select value type", location);
          auto trueValue =
              parseValue(cursor, type, ssaValues, metaValues, location);
          if (!trueValue)
            return trueValue.takeError();
          cursor.consume(TokenKind::Comma);
          TypeSpec falseType;
          if (!parseTypeSpec(cursor, falseType))
            return errorAt("expected a select value type", location);
          auto falseValue =
              parseValue(cursor, falseType, ssaValues, metaValues, location);
          if (!falseValue)
            return falseValue.takeError();
          ssaValues[resultName] =
              condition->Integer.isZero() ? *falseValue : *trueValue;
          continue;
        }
        if (opcode == "call") {
          auto value = evaluateCall(cursor, ssaValues, metaValues, location);
          if (!value)
            return value.takeError();
          if (!resultName.empty()) {
            if (metaResult)
              metaValues[resultName] = *value;
            else
              ssaValues[resultName] = *value;
          }
          continue;
        }
        if (opcode == "switch") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a switch condition type", location);
          auto condition =
              parseValue(cursor, type, ssaValues, metaValues, location);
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
              TypeSpec caseType;
              if (!parseTypeSpec(cursor, caseType))
                break;
              auto caseValue =
                  parseValue(cursor, caseType, ssaValues, metaValues, location);
              if (!caseValue)
                return caseValue.takeError();
              cursor.consume(TokenKind::Comma);
              cursor.consumeKeyword("label");
              if (!cursor.at(TokenKind::LocalName))
                break;
              std::string caseTarget = cursor.spelling().drop_front().str();
              cursor.advance();
              if (condition->Kind == ValueKind::Integer &&
                  caseValue->Kind == ValueKind::Integer &&
                  caseValue->Integer == condition->Integer)
                target = caseTarget;
              cursor.consume(TokenKind::Comma);
            }
          }
          auto found = body.BlockIndex.find(target);
          if (found == body.BlockIndex.end())
            return errorAt("unknown block", location);
          nextBlock = found->second;
          nextPredecessor = block.Label;
          branched = true;
          returned = true;
          break;
        }
        if (opcode == "alloca") {
          TypeSpec allocatedType;
          if (!parseTypeSpec(cursor, allocatedType))
            return errorAt("expected an allocated type", location);
          uint64_t count = 1;
          if (cursor.consume(TokenKind::Comma)) {
            if (cursor.consumeKeyword("align")) {
              if (cursor.at(TokenKind::Integer))
                cursor.advance();
            } else {
              TypeSpec countType;
              if (parseTypeSpec(cursor, countType)) {
                auto value = parseValue(cursor, countType, ssaValues,
                                        metaValues, location);
                if (!value)
                  return value.takeError();
                if (value->Kind == ValueKind::Integer && value->Integer != 0)
                  count = value->Integer.getZExtValue();
              }
            }
          }
          uint64_t elementSize = std::max<uint64_t>(typeSize(allocatedType), 1);
          uint64_t address = nextAddress;
          for (uint64_t i = 0; i != count; ++i)
            memory[address + i * elementSize] = zeroValue(allocatedType);
          nextAddress += count * elementSize;
          ssaValues[resultName] = Value::integer(llvm::APInt(64, address));
          continue;
        }
        if (opcode == "load") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a loaded type", location);
          cursor.consume(TokenKind::Comma);
          TypeSpec pointerType;
          parseTypeSpec(cursor, pointerType);
          auto pointer =
              parseValue(cursor, pointerType, ssaValues, metaValues, location);
          if (!pointer)
            return pointer.takeError();
          if (pointer->Kind != ValueKind::Integer)
            return errorAt("load pointer must be an integer address", location);
          auto found = memory.find(pointer->Integer.getZExtValue());
          if (found == memory.end()) {
            ssaValues[resultName] = zeroValue(type);
          } else if (type.isInteger() &&
                     found->second.Kind == ValueKind::Integer) {
            ssaValues[resultName] = Value::integer(
                found->second.Integer.sextOrTrunc(type.Bits ? type.Bits : 64));
          } else if (type.isFloat() && found->second.Kind == ValueKind::Float) {
            llvm::APFloat value = found->second.Float;
            bool losesInfo = false;
            value.convert(floatSemantics(type.Float),
                          llvm::APFloat::rmNearestTiesToEven, &losesInfo);
            ssaValues[resultName] = Value::floating(std::move(value));
          } else {
            ssaValues[resultName] = found->second;
          }
          continue;
        }
        if (opcode == "store") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a stored type", location);
          auto value =
              parseValue(cursor, type, ssaValues, metaValues, location);
          if (!value)
            return value.takeError();
          cursor.consume(TokenKind::Comma);
          TypeSpec pointerType;
          parseTypeSpec(cursor, pointerType);
          auto pointer =
              parseValue(cursor, pointerType, ssaValues, metaValues, location);
          if (!pointer)
            return pointer.takeError();
          if (pointer->Kind != ValueKind::Integer)
            return errorAt("store pointer must be an integer address",
                           location);
          memory[pointer->Integer.getZExtValue()] = *value;
          continue;
        }
        if (opcode == "getelementptr") {
          while (cursor.at(TokenKind::Identifier) &&
                 cursor.spelling() == "inbounds")
            cursor.advance();
          TypeSpec sourceType;
          if (!parseTypeSpec(cursor, sourceType))
            return errorAt("expected a gep source type", location);
          cursor.consume(TokenKind::Comma);
          TypeSpec pointerType;
          parseTypeSpec(cursor, pointerType);
          auto pointer =
              parseValue(cursor, pointerType, ssaValues, metaValues, location);
          if (!pointer)
            return pointer.takeError();
          uint64_t offset = 0;
          bool first = true;
          TypeSpec currentType = sourceType;
          while (cursor.consume(TokenKind::Comma)) {
            TypeSpec indexType;
            if (!parseTypeSpec(cursor, indexType))
              break;
            auto index =
                parseValue(cursor, indexType, ssaValues, metaValues, location);
            if (!index)
              return index.takeError();
            if (index->Kind == ValueKind::Integer) {
              uint64_t value = index->Integer.getSExtValue();
              if (first) {
                offset += value * typeSize(sourceType);
              } else if (!currentType.Elements.empty()) {
                offset += value * typeSize(currentType.Elements[0]);
                currentType = currentType.Elements[0];
              } else {
                offset += value;
              }
            }
            first = false;
          }
          uint64_t address = pointer->Kind == ValueKind::Integer
                                 ? pointer->Integer.getZExtValue()
                                 : 0;
          ssaValues[resultName] =
              Value::integer(llvm::APInt(64, address + offset));
          continue;
        }
        if (opcode == "freeze") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a freeze type", location);
          auto value =
              parseValue(cursor, type, ssaValues, metaValues, location);
          if (!value)
            return value.takeError();
          ssaValues[resultName] = *value;
          continue;
        }
        if (opcode == "extractvalue" || opcode == "insertvalue" ||
            opcode == "extractelement" || opcode == "insertelement" ||
            opcode == "shufflevector") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a vector or aggregate type", location);
          auto aggregate =
              parseValue(cursor, type, ssaValues, metaValues, location);
          if (!aggregate)
            return aggregate.takeError();
          if (opcode == "extractvalue") {
            Value selected = *aggregate;
            while (cursor.consume(TokenKind::Comma)) {
              uint64_t index = 0;
              if (cursor.at(TokenKind::Integer)) {
                cursor.spelling().getAsInteger(10, index);
                cursor.advance();
              } else {
                TypeSpec indexType;
                if (!parseTypeSpec(cursor, indexType))
                  return errorAt("expected an extractvalue index", location);
                auto value = parseValue(cursor, indexType, ssaValues,
                                        metaValues, location);
                if (!value || value->Kind != ValueKind::Integer)
                  return errorAt("extractvalue index must be an integer",
                                 location);
                index = value->Integer.getZExtValue();
              }
              if (selected.Kind != ValueKind::Aggregate ||
                  index >= selected.Elements.size())
                return errorAt("extractvalue index out of range", location);
              selected = selected.Elements[index];
            }
            ssaValues[resultName] = std::move(selected);
            continue;
          }
          if (opcode == "extractelement") {
            cursor.consume(TokenKind::Comma);
            uint64_t index = 0;
            if (cursor.at(TokenKind::Integer)) {
              cursor.spelling().getAsInteger(10, index);
              cursor.advance();
            } else {
              TypeSpec indexType;
              if (parseTypeSpec(cursor, indexType)) {
                auto value = parseValue(cursor, indexType, ssaValues,
                                        metaValues, location);
                if (value && value->Kind == ValueKind::Integer)
                  index = value->Integer.getZExtValue();
              }
            }
            if (aggregate->Kind != ValueKind::Aggregate ||
                index >= aggregate->Elements.size())
              return errorAt("extract index out of range", location);
            ssaValues[resultName] = aggregate->Elements[index];
            continue;
          }
          if (opcode == "shufflevector") {
            cursor.consume(TokenKind::Comma);
            TypeSpec secondType;
            parseTypeSpec(cursor, secondType);
            auto second =
                parseValue(cursor, secondType, ssaValues, metaValues, location);
            if (!second)
              return second.takeError();
            cursor.consume(TokenKind::Comma);
            TypeSpec maskType;
            parseTypeSpec(cursor, maskType);
            auto mask =
                parseValue(cursor, maskType, ssaValues, metaValues, location);
            if (!mask)
              return mask.takeError();
            std::vector<Value> combined = aggregate->Elements;
            combined.insert(combined.end(), second->Elements.begin(),
                            second->Elements.end());
            std::vector<Value> result;
            for (const Value &entry : mask->Elements) {
              if (entry.Kind != ValueKind::Integer)
                return errorAt("shuffle mask must contain integers", location);
              uint64_t index = entry.Integer.getZExtValue();
              if (entry.Integer.isAllOnes() || index >= combined.size())
                result.push_back(Value::integer(llvm::APInt(1, 0)));
              else
                result.push_back(combined[index]);
            }
            ssaValues[resultName] = Value::aggregate(std::move(result));
            continue;
          }
          cursor.consume(TokenKind::Comma);
          TypeSpec elementType;
          if (!parseTypeSpec(cursor, elementType))
            return errorAt("expected an inserted element type", location);
          auto element =
              parseValue(cursor, elementType, ssaValues, metaValues, location);
          if (!element)
            return element.takeError();
          std::vector<uint64_t> path;
          while (cursor.consume(TokenKind::Comma)) {
            uint64_t index = 0;
            if (cursor.at(TokenKind::Integer)) {
              cursor.spelling().getAsInteger(10, index);
              cursor.advance();
            } else {
              TypeSpec indexType;
              if (!parseTypeSpec(cursor, indexType))
                return errorAt("expected an insertvalue index", location);
              auto value = parseValue(cursor, indexType, ssaValues, metaValues,
                                      location);
              if (!value || value->Kind != ValueKind::Integer)
                return errorAt("insertvalue index must be an integer",
                               location);
              index = value->Integer.getZExtValue();
            }
            path.push_back(index);
          }
          if (path.empty())
            path.push_back(0);
          if (aggregate->Kind != ValueKind::Aggregate)
            return errorAt("insert requires an aggregate", location);
          std::function<llvm::Expected<Value>(const Value &, size_t)> insert =
              [&](const Value &source, size_t depth) -> llvm::Expected<Value> {
            if (source.Kind != ValueKind::Aggregate)
              return errorAt("insertvalue path is not an aggregate", location);
            std::vector<Value> elements = source.Elements;
            uint64_t index = path[depth];
            while (elements.size() <= index)
              elements.push_back(Value::integer(llvm::APInt(1, 0)));
            if (depth + 1 == path.size()) {
              elements[index] = *element;
            } else {
              auto nested = insert(elements[index], depth + 1);
              if (!nested)
                return nested.takeError();
              elements[index] = *nested;
            }
            return Value::aggregate(std::move(elements));
          };
          auto inserted = insert(*aggregate, 0);
          if (!inserted)
            return inserted.takeError();
          ssaValues[resultName] = *inserted;
          continue;
        }

        llvm::StringRef operation = opcode;
        bool flagNUW = false;
        bool flagNSW = false;
        bool flagExact = false;
        while (cursor.at(TokenKind::Identifier) &&
               llvm::StringSwitch<bool>(cursor.spelling())
                   .Cases({"nuw", "nsw", "exact", "nneg", "disjoint",
                           "samesign", "inbounds", "fast", "nnan", "ninf",
                           "nsz", "arcp", "contract", "afn", "reassoc"},
                          true)
                   .Default(false)) {
          if (cursor.spelling() == "nuw")
            flagNUW = true;
          else if (cursor.spelling() == "nsw")
            flagNSW = true;
          else if (cursor.spelling() == "exact")
            flagExact = true;
          cursor.advance();
        }
        if (operation == "fneg") {
          TypeSpec type;
          if (!parseTypeSpec(cursor, type))
            return errorAt("expected a float type", location);
          auto operand =
              parseValue(cursor, type, ssaValues, metaValues, location);
          if (!operand)
            return operand.takeError();
          if (operand->Kind != ValueKind::Float)
            return errorAt("fneg requires a float", location);
          llvm::APFloat result = operand->Float;
          result.changeSign();
          ssaValues[resultName] = Value::floating(std::move(result));
          continue;
        }
        TypeSpec type;
        if (!parseTypeSpec(cursor, type))
          return errorAt("expected an integer type in '" + operation + "'",
                         location);
        if (operation == "fadd" || operation == "fsub" || operation == "fmul" ||
            operation == "fdiv" || operation == "frem") {
          auto lhs = parseValue(cursor, type, ssaValues, metaValues, location);
          if (!lhs)
            return lhs.takeError();
          cursor.consume(TokenKind::Comma);
          auto rhs = parseValue(cursor, type, ssaValues, metaValues, location);
          if (!rhs)
            return rhs.takeError();
          if (lhs->Kind != ValueKind::Float || rhs->Kind != ValueKind::Float)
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
          ssaValues[resultName] = Value::floating(std::move(value));
          continue;
        }
        auto lhs = parseValue(cursor, type, ssaValues, metaValues, location);
        if (!lhs)
          return lhs.takeError();
        if (operation == "zext" || operation == "sext" ||
            operation == "trunc" || operation == "bitcast" ||
            operation == "fptrunc" || operation == "fpext" ||
            operation == "ptrtoint" || operation == "ptrtoaddr" ||
            operation == "inttoptr" || operation == "addrspacecast") {
          TypeSpec target = type;
          if (cursor.consumeKeyword("to")) {
            if (!parseTypeSpec(cursor, target))
              return errorAt("expected a cast target type", location);
          }
          if (lhs->Kind == ValueKind::Integer && target.isInteger()) {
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
            ssaValues[resultName] = Value::integer(std::move(result));
          } else if (lhs->Kind == ValueKind::Float && target.isFloat()) {
            llvm::APFloat result = lhs->Float;
            bool losesInfo = false;
            result.convert(floatSemantics(target.Float),
                           llvm::APFloat::rmNearestTiesToEven, &losesInfo);
            ssaValues[resultName] = Value::floating(std::move(result));
          } else if (operation == "bitcast") {
            if (lhs->Kind == ValueKind::Float && target.isInteger()) {
              llvm::APInt bits = lhs->Float.bitcastToAPInt();
              ssaValues[resultName] =
                  Value::integer(bits.sextOrTrunc(target.Bits));
            } else if (lhs->Kind == ValueKind::Integer && target.isFloat()) {
              llvm::APInt bits = lhs->Integer;
              unsigned width = llvm::APFloat::semanticsSizeInBits(
                  floatSemantics(target.Float));
              llvm::APFloat value(floatSemantics(target.Float),
                                  bits.sextOrTrunc(width));
              ssaValues[resultName] = Value::floating(std::move(value));
            } else {
              ssaValues[resultName] = *lhs;
            }
          } else {
            return errorAt("unsupported cast", location);
          }
          continue;
        }
        if (operation == "sitofp" || operation == "uitofp") {
          TypeSpec target = type;
          if (cursor.consumeKeyword("to"))
            parseTypeSpec(cursor, target);
          if (lhs->Kind != ValueKind::Integer || !target.isFloat())
            return errorAt("integer-to-float cast requires an integer",
                           location);
          llvm::APFloat value(floatSemantics(target.Float));
          value.convertFromAPInt(lhs->Integer, operation == "sitofp",
                                 llvm::APFloat::rmNearestTiesToEven);
          ssaValues[resultName] = Value::floating(std::move(value));
          continue;
        }
        if (operation == "fptosi" || operation == "fptoui") {
          TypeSpec target = type;
          if (cursor.consumeKeyword("to"))
            parseTypeSpec(cursor, target);
          if (lhs->Kind != ValueKind::Float || !target.isInteger())
            return errorAt("float-to-integer cast requires a float", location);
          llvm::APSInt result(target.Bits, operation == "fptoui");
          bool exact = false;
          lhs->Float.convertToInteger(result, llvm::APFloat::rmTowardZero,
                                      &exact);
          ssaValues[resultName] =
              Value::integer(llvm::APInt(target.Bits, result.getZExtValue()));
          continue;
        }
        cursor.consume(TokenKind::Comma);
        auto rhs = parseValue(cursor, type, ssaValues, metaValues, location);
        if (!rhs)
          return rhs.takeError();
        if (lhs->Kind != ValueKind::Integer || rhs->Kind != ValueKind::Integer)
          return errorAt("integer operation requires integers", location);
        unsigned width = type.Bits ? type.Bits : 64;
        llvm::APInt result(width, 0);
        if (operation == "add") {
          bool overflow = false;
          result = lhs->Integer.sadd_ov(rhs->Integer, overflow);
          if (flagNUW)
            overflow = overflow || result.ult(lhs->Integer);
          if (overflow)
            return errorAt("signed overflow under nuw/nsw", location);
          if (flagNSW && overflow)
            return errorAt("signed overflow under nsw", location);
        } else if (operation == "sub") {
          bool overflow = false;
          result = lhs->Integer.ssub_ov(rhs->Integer, overflow);
          if (flagNUW)
            overflow = overflow || lhs->Integer.ult(rhs->Integer);
          if (overflow)
            return errorAt("signed overflow under nuw/nsw", location);
        } else if (operation == "mul") {
          bool overflow = false;
          result = lhs->Integer.smul_ov(rhs->Integer, overflow);
          if (flagNUW)
            overflow = overflow || (rhs->Integer != 0 &&
                                    result.udiv(rhs->Integer) != lhs->Integer);
          if (flagNSW && overflow)
            return errorAt("signed overflow under nsw", location);
          if (flagNUW && overflow)
            return errorAt("unsigned overflow under nuw", location);
        } else if (operation == "udiv")
          result = rhs->Integer.isZero() ? llvm::APInt(width, 0)
                                         : lhs->Integer.udiv(rhs->Integer);
        else if (operation == "sdiv")
          result = rhs->Integer.isZero() ? llvm::APInt(width, 0)
                                         : lhs->Integer.sdiv(rhs->Integer);
        else if (operation == "urem")
          result = rhs->Integer.isZero() ? llvm::APInt(width, 0)
                                         : lhs->Integer.urem(rhs->Integer);
        else if (operation == "srem")
          result = rhs->Integer.isZero() ? llvm::APInt(width, 0)
                                         : lhs->Integer.srem(rhs->Integer);
        else if (operation == "shl") {
          result = lhs->Integer.shl(
              rhs->Integer.getLimitedValue(width ? width - 1 : 0));
          if (flagNUW && result.lshr(rhs->Integer.getLimitedValue(
                             width ? width - 1 : 0)) != lhs->Integer)
            return errorAt("shift overflow under nuw", location);
          if (flagNSW) {
            llvm::APInt restored = result.ashr(
                rhs->Integer.getLimitedValue(width ? width - 1 : 0));
            if (restored != lhs->Integer)
              return errorAt("shift overflow under nsw", location);
          }
        } else if (operation == "lshr")
          result = lhs->Integer.lshr(
              rhs->Integer.getLimitedValue(width ? width - 1 : 0));
        else if (operation == "ashr")
          result = lhs->Integer.ashr(
              rhs->Integer.getLimitedValue(width ? width - 1 : 0));
        else if (operation == "and")
          result = lhs->Integer & rhs->Integer;
        else if (operation == "or")
          result = lhs->Integer | rhs->Integer;
        else if (operation == "xor")
          result = lhs->Integer ^ rhs->Integer;
        else
          return errorAt("unsupported compile-time instruction '" + operation +
                             "'",
                         location);
        if ((operation == "udiv" || operation == "sdiv" ||
             operation == "urem" || operation == "srem") &&
            rhs->Integer.isZero())
          return errorAt("division by zero in a compile-time function",
                         location);
        if (flagExact && (operation == "udiv" || operation == "sdiv" ||
                          operation == "urem" || operation == "srem")) {
          llvm::APInt remainder = operation == "udiv" || operation == "urem"
                                      ? lhs->Integer.urem(rhs->Integer)
                                      : lhs->Integer.srem(rhs->Integer);
          if (!remainder.isZero())
            return errorAt("inexact division under exact", location);
        }
        ssaValues[resultName] = Value::integer(std::move(result));
      }
      if (returned) {
        if (!branched)
          return implicitResult;
        predecessor = nextPredecessor;
        blockIndex = nextBlock;
        continue;
      }
      if (definition.AccumulateQuoteStatements && hasImplicitResult)
        return implicitResult;
      return error("compile-time function '" + definition.Name +
                   "' fell off the end of block '" + block.Label + "'");
    }
    return error("compile-time function '" + definition.Name +
                 "' exceeded the evaluation step limit");
  }

  uint64_t nextAddress = 1;
  llvm::DenseMap<uint64_t, Value> memory;

  llvm::Expected<Value> execute(const FunctionDefinition &definition,
                                llvm::ArrayRef<Value> arguments) {
    auto result = executeBody(definition, arguments);
    if (!result)
      return result;
    Value value = std::move(*result);
    if (definition.ReturnKind == ValueKind::Void)
      return value;
    if (definition.ReturnKind == ValueKind::Code &&
        value.Kind != ValueKind::Code)
      return error("compile-time function '" + definition.Name +
                   "' must return code");
    if (definition.ReturnKind == ValueKind::Integer &&
        value.Kind != ValueKind::Integer)
      return error("compile-time function '" + definition.Name +
                   "' must return an integer");
    if (definition.ReturnKind == ValueKind::Float &&
        value.Kind != ValueKind::Float)
      return error("compile-time function '" + definition.Name +
                   "' must return a floating-point value");
    if (definition.ReturnKind == ValueKind::Integer &&
        definition.ReturnBits != 0 &&
        value.Integer.getBitWidth() != definition.ReturnBits)
      value.Integer = value.Integer.sextOrTrunc(definition.ReturnBits);
    return value;
  }
};

Engine::Engine(Runtime &runtime, DiagnosticEngine &diagnostics)
    : P(std::make_unique<Impl>(runtime, diagnostics)) {}

Engine::~Engine() = default;

llvm::Expected<Value> Engine::execute(const FunctionDefinition &definition,
                                      llvm::ArrayRef<Value> arguments) {
  JITExecutor executor(P->RuntimeRef, P->Diagnostics);
  return executor.execute(definition, arguments);
}

llvm::Expected<llvm::SmallVector<Parameter, 0>>
parseParameters(const TokenizedBuffer &tokens, TokenIndex begin, TokenIndex end,
                bool macroStyle) {
  llvm::SmallVector<Parameter, 0> parameters;
  if (!begin.isValid() || !end.isValid() ||
      begin.getRawEncoding() > end.getRawEncoding())
    return parameters;
  Cursor cursor(tokens, begin, end);
  while (!cursor.atEnd()) {
    Parameter parameter;
    if (macroStyle) {
      if (cursor.at(TokenKind::MetaName)) {
        parameter.Name = cursor.spelling().drop_front().str();
        cursor.advance();
      } else if (cursor.atKeyword("type") || cursor.atKeyword("symbol") ||
                 cursor.atKeyword("value") || cursor.atKeyword("code")) {
        // Accept the `<kind> $name` spelling for symmetry.
        llvm::StringRef kind = cursor.spelling();
        cursor.advance();
        if (cursor.at(TokenKind::MetaName)) {
          parameter.Name = cursor.spelling().drop_front().str();
          cursor.advance();
        }
        if (kind == "type")
          parameter.ParamKind = Parameter::Kind::Type;
        else if (kind == "symbol")
          parameter.ParamKind = Parameter::Kind::Symbol;
        else if (kind == "value")
          parameter.ParamKind = Parameter::Kind::Value;
        else
          parameter.ParamKind = Parameter::Kind::Code;
      }
      if (!cursor.consume(TokenKind::Colon)) {
        if (parameter.Name.empty())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "macro parameter requires a name");
        // A bare `$name` parameter is code, as documented.
        std::string name = parameter.Name;
        parameters.push_back(std::move(parameter));
        if (cursor.consume(TokenKind::Comma))
          continue;
        if (!cursor.atEnd())
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "unexpected token after macro parameter '$" + name + "'");
        break;
      }
      llvm::StringRef kind = cursor.spelling();
      cursor.advance();
      if (kind == "type")
        parameter.ParamKind = Parameter::Kind::Type;
      else if (kind == "symbol")
        parameter.ParamKind = Parameter::Kind::Symbol;
      else if (kind == "value")
        parameter.ParamKind = Parameter::Kind::Value;
      else if (kind == "code")
        parameter.ParamKind = Parameter::Kind::Code;
      else if (kind == "list")
        parameter.ParamKind = Parameter::Kind::List;
      else if (kind == "integer") {
        parameter.ParamKind = Parameter::Kind::Integer;
        parameter.Bits = 64;
      } else if (kind.starts_with("i") && kind.size() > 1 &&
                 llvm::all_of(kind.drop_front(),
                              [](char c) { return c >= '0' && c <= '9'; })) {
        unsigned bits = 0;
        if (kind.drop_front().getAsInteger(10, bits)) {
          parameter.ParamKind = Parameter::Kind::Integer;
          parameter.Bits = 64;
        } else {
          parameter.ParamKind = Parameter::Kind::Integer;
          parameter.Bits = bits;
        }
      } else if (kind == "float" || kind == "double" || kind == "half" ||
                 kind == "bfloat" || kind == "fp128" || kind == "x86_fp80" ||
                 kind == "ppc_fp128") {
        parameter.ParamKind = Parameter::Kind::Float;
        if (kind == "half" || kind == "bfloat")
          parameter.Bits = 16;
        else if (kind == "float")
          parameter.Bits = 32;
        else if (kind == "x86_fp80")
          parameter.Bits = 80;
        else if (kind == "fp128" || kind == "ppc_fp128")
          parameter.Bits = 128;
        else
          parameter.Bits = 64;
      } else if (kind == "str" || kind == "string")
        parameter.ParamKind = Parameter::Kind::String;
      else
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "unknown macro parameter kind '" +
                                           kind.str() + "'");
      if (parameter.Name.empty())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "macro parameter requires a name");
      std::string name = parameter.Name;
      parameters.push_back(std::move(parameter));
      if (cursor.consume(TokenKind::Comma))
        continue;
      if (!cursor.atEnd())
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "unexpected token after macro parameter '$" + name + "'");
      break;
    }

    TypeSpec type;
    if (!parseTypeSpec(cursor, type)) {
      cursor.advance();
      if (!cursor.consume(TokenKind::Comma))
        break;
      continue;
    }
    if (cursor.at(TokenKind::LocalName)) {
      parameter.ParamKind = Parameter::Kind::SSAContainer;
      parameter.Name = cursor.spelling().drop_front().str();
      parameter.Bits = type.Bits;
      cursor.advance();
    } else if (cursor.at(TokenKind::MetaName)) {
      parameter.Name = cursor.spelling().drop_front().str();
      if (type.isInteger()) {
        parameter.ParamKind = Parameter::Kind::Integer;
        parameter.Bits = type.Bits;
      } else if (type.isFloat()) {
        parameter.ParamKind = Parameter::Kind::Float;
      } else if (type.TypeKind == TypeSpec::Kind::String ||
                 type.Spelling == "string") {
        parameter.ParamKind = Parameter::Kind::String;
      } else if (type.TypeKind == TypeSpec::Kind::List) {
        parameter.ParamKind = Parameter::Kind::List;
      } else if (type.isMeta()) {
        switch (type.Meta) {
        case ValueKind::Type:
          parameter.ParamKind = Parameter::Kind::Type;
          break;
        case ValueKind::Symbol:
          parameter.ParamKind = Parameter::Kind::Symbol;
          break;
        case ValueKind::Code:
          parameter.ParamKind = Parameter::Kind::Code;
          break;
        case ValueKind::Value:
          parameter.ParamKind = Parameter::Kind::Value;
          break;
        default:
          parameter.ParamKind = Parameter::Kind::Handle;
          parameter.HandleKind = type.Meta;
          break;
        }
      } else if (type.isAggregate()) {
        parameter.ParamKind = Parameter::Kind::List;
      } else {
        parameter.ParamKind = Parameter::Kind::Value;
      }
      cursor.advance();
    } else {
      cursor.advance();
    }
    std::string name = parameter.Name;
    parameters.push_back(std::move(parameter));
    if (cursor.consume(TokenKind::Comma))
      continue;
    if (!cursor.atEnd())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unexpected token after parameter '" +
                                         name + "'");
    break;
  }
  return parameters;
}

} // namespace pllvm::meta
