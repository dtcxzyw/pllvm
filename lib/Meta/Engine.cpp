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

} // namespace

static const llvm::fltSemantics &floatSemantics(FloatType Type) {
  switch (Type) {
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

static bool isIntegerName(llvm::StringRef Spelling, unsigned &Bits) {
  if (!Spelling.starts_with("i") || Spelling.size() < 2)
    return false;
  uint64_t Value = 0;
  if (Spelling.drop_front().getAsInteger(10, Value) || Value == 0 ||
      Value > (1u << 23))
    return false;
  Bits = static_cast<unsigned>(Value);
  return true;
}

static bool isByteName(llvm::StringRef Spelling, unsigned &Bits) {
  if (!Spelling.starts_with("b") || Spelling.size() < 2)
    return false;
  uint64_t Value = 0;
  if (Spelling.drop_front().getAsInteger(10, Value) || Value == 0 ||
      Value > (1u << 23))
    return false;
  Bits = static_cast<unsigned>(Value);
  return true;
}

static bool isFloatName(llvm::StringRef Spelling, FloatType &Type) {
  if (Spelling == "half")
    Type = FloatType::Half;
  else if (Spelling == "bfloat")
    Type = FloatType::BFloat;
  else if (Spelling == "float")
    Type = FloatType::Float;
  else if (Spelling == "double")
    Type = FloatType::Double;
  else if (Spelling == "x86_fp80")
    Type = FloatType::X86_FP80;
  else if (Spelling == "fp128")
    Type = FloatType::FP128;
  else if (Spelling == "ppc_fp128")
    Type = FloatType::PPC_FP128;
  else
    return false;
  return true;
}

static std::optional<ValueKind> metaKindForName(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<ValueKind>>(Name)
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

namespace {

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

class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}

  bool atEnd() const { return Current.getRawEncoding() > End.getRawEncoding(); }
  TokenIndex getIndex() const { return Current; }
  TokenIndex previousIndex() const {
    return Current.getRawEncoding() == 0
               ? TokenIndex(0)
               : TokenIndex(Current.getRawEncoding() - 1);
  }
  const Token &peek(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      Index = End.getRawEncoding();
    return Tokens->getToken(TokenIndex(Index));
  }
  llvm::StringRef spelling(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      Index = End.getRawEncoding();
    return Tokens->getSpelling(TokenIndex(Index));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(llvm::StringRef Text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == Text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t Count) {
    for (size_t I = 0; I != Count; ++I)
      advance();
  }
  bool consume(TokenKind Kind) {
    if (!at(Kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef Text) {
    if (!atKeyword(Text))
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

} // namespace

static bool skipBalanced(TokenCursor &Cursor, TokenKind Open, TokenKind Close) {
  if (!Cursor.at(Open))
    return false;
  unsigned Depth = 0;
  do {
    if (Cursor.at(Open))
      ++Depth;
    else if (Cursor.at(Close)) {
      --Depth;
      if (Depth == 0) {
        Cursor.advance();
        return true;
      }
    }
    Cursor.advance();
  } while (!Cursor.atEnd());
  return false;
}

static bool parseTypeSpec(TokenCursor &Cursor, TypeSpec &Type);

static bool parseTypeSpec(TokenCursor &Cursor, TypeSpec &Type) {
  Type = TypeSpec();
  if (Cursor.atEnd())
    return false;
  if (Cursor.atKeyword("void")) {
    Type.TypeKind = TypeSpec::Kind::Void;
    Type.Spelling = "void";
    Cursor.advance();
    return true;
  }
  if (Cursor.atKeyword("ptr")) {
    Type.TypeKind = TypeSpec::Kind::Pointer;
    Type.Bits = 64;
    Type.Spelling = "ptr";
    Cursor.advance();
    return true;
  }
  if (Cursor.atKeyword("str")) {
    Type.TypeKind = TypeSpec::Kind::String;
    Type.Spelling = "str";
    Cursor.advance();
    return true;
  }
  if (Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::LBracket) ||
      Cursor.at(TokenKind::Less)) {
    TokenKind Opener = Cursor.peek().Kind;
    if (Opener == TokenKind::LBracket) {
      Type.TypeKind = TypeSpec::Kind::Aggregate;
      Type.Spelling = "[";
      Cursor.advance();
      if (Cursor.at(TokenKind::Integer)) {
        Cursor.spelling().getAsInteger(10, Type.ArrayCount);
        Cursor.advance();
      }
      Cursor.consumeKeyword("x");
      TypeSpec Element;
      if (parseTypeSpec(Cursor, Element))
        Type.Elements.push_back(std::move(Element));
      Cursor.consume(TokenKind::RBracket);
      return true;
    }
    if (Opener == TokenKind::Less && Cursor.peek(1).Kind == TokenKind::LBrace) {
      Type.TypeKind = TypeSpec::Kind::Aggregate;
      Type.Packed = true;
      Cursor.advance(2);
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
        TypeSpec Element;
        if (!parseTypeSpec(Cursor, Element))
          break;
        Type.Elements.push_back(std::move(Element));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBrace);
      Cursor.consume(TokenKind::Greater);
      return true;
    }
    if (Opener == TokenKind::LBrace) {
      Type.TypeKind = TypeSpec::Kind::Aggregate;
      Cursor.advance();
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
        TypeSpec Element;
        if (!parseTypeSpec(Cursor, Element))
          break;
        Type.Elements.push_back(std::move(Element));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBrace);
      return true;
    }
    Type.TypeKind = TypeSpec::Kind::Aggregate;
    skipBalanced(Cursor, TokenKind::Less, TokenKind::Greater);
    return true;
  }
  if (Cursor.at(TokenKind::LocalName)) {
    Type.TypeKind = TypeSpec::Kind::Aggregate;
    Type.Spelling = Cursor.spelling().str();
    Cursor.advance();
    return true;
  }
  if (!Cursor.at(TokenKind::Identifier))
    return false;

  llvm::StringRef Spelling = Cursor.spelling();
  unsigned Bits = 0;
  if (isIntegerName(Spelling, Bits) || isByteName(Spelling, Bits)) {
    Type.TypeKind = TypeSpec::Kind::Integer;
    Type.Bits = Bits;
    Type.Spelling = Spelling.str();
    Cursor.advance();
    return true;
  }
  FloatType FloatType;
  if (isFloatName(Spelling, FloatType)) {
    Type.TypeKind = TypeSpec::Kind::Float;
    Type.Float = FloatType;
    Type.Bits = llvm::APFloat::semanticsSizeInBits(floatSemantics(FloatType));
    Type.Spelling = Spelling.str();
    Cursor.advance();
    return true;
  }
  if (auto Meta = metaKindForName(Spelling)) {
    Type.TypeKind = TypeSpec::Kind::Meta;
    Type.Meta = *Meta;
    Type.Spelling = Spelling.str();
    Cursor.advance();
    return true;
  }
  if (Spelling == "list") {
    Type.TypeKind = TypeSpec::Kind::List;
    Type.Spelling = "list";
    Cursor.advance();
    if (Cursor.at(TokenKind::Less))
      skipBalanced(Cursor, TokenKind::Less, TokenKind::Greater);
    return true;
  }
  // Named or target-extension type spelling.
  Type.TypeKind = TypeSpec::Kind::Aggregate;
  Type.Spelling = Spelling.str();
  Cursor.advance();
  if (Cursor.at(TokenKind::LParen))
    skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
  return true;
}

static Value zeroValue(const TypeSpec &Type) {
  if (Type.isFloat())
    return Value::floating(llvm::APFloat::getZero(floatSemantics(Type.Float)));
  if (Type.isAggregate()) {
    std::vector<Value> Elements;
    for (const TypeSpec &Element : Type.Elements)
      Elements.push_back(zeroValue(Element));
    return Value::aggregate(std::move(Elements));
  }
  if (Type.isVoid())
    return Value();
  unsigned Bits = Type.Bits ? Type.Bits : 1;
  return Value::integer(llvm::APInt(Bits, 0));
}

static uint64_t typeSize(const TypeSpec &Type) {
  switch (Type.TypeKind) {
  case TypeSpec::Kind::Void:
    return 0;
  case TypeSpec::Kind::Integer:
    return (Type.Bits + 7) / 8;
  case TypeSpec::Kind::Float:
    return (llvm::APFloat::semanticsSizeInBits(floatSemantics(Type.Float)) +
            7) /
           8;
  case TypeSpec::Kind::Pointer:
    return 8;
  case TypeSpec::Kind::Aggregate: {
    if (Type.ArrayCount != 0)
      return Type.ArrayCount *
             (Type.Elements.empty() ? 1 : typeSize(Type.Elements.front()));
    uint64_t Size = 0;
    for (const TypeSpec &Element : Type.Elements)
      Size += typeSize(Element);
    return Size;
  }
  default:
    return 1;
  }
}

static TokenKind classifySpelling(llvm::StringRef Text) {
  if (Text.empty())
    return TokenKind::Identifier;
  if (Text.starts_with("%"))
    return TokenKind::LocalName;
  if (Text.starts_with("@"))
    return TokenKind::GlobalName;
  if (Text.starts_with("$"))
    return TokenKind::MetaName;
  if (Text.starts_with("!"))
    return TokenKind::MetadataName;
  if (Text.starts_with("#"))
    return TokenKind::AttrGroup;
  if (Text.starts_with("\"") || Text.starts_with("c\""))
    return TokenKind::String;
  if (llvm::isDigit(Text.front()) ||
      ((Text.front() == '-' || Text.front() == '+') && Text.size() > 1 &&
       llvm::isDigit(Text[1])))
    return Text.contains('.') || Text.contains('e') || Text.contains('E')
               ? TokenKind::Float
               : TokenKind::Integer;
  return TokenKind::Identifier;
}

static Token syntheticToken(llvm::StringRef Text) {
  return Token{classifySpelling(Text), 0, static_cast<uint32_t>(Text.size())};
}

static void appendTextPiece(uint64_t Quote, llvm::StringRef Text,
                            uint32_t Line) {
  Token QuoteToken = syntheticToken(Text);
  ::pllvmMetaQuoteAppend(Quote, static_cast<uint64_t>(QuoteToken.Kind),
                         Text.data(), Text.size(), Line);
}

static void appendFragmentPiece(uint64_t Quote,
                                std::shared_ptr<const CodeFragment> Source,
                                bool IsCode, uint32_t Line) {
  if (!Source)
    return;
  Value FragmentValue;
  FragmentValue.Kind = IsCode ? ValueKind::Code : ValueKind::Symbol;
  FragmentValue.Fragment = std::move(Source);
  uint64_t Handle = boxValue(std::move(FragmentValue));
  ::pllvmMetaQuoteSplice(Quote, Handle, Line);
}

static std::string renderFloat(const llvm::APFloat &Value) {
  llvm::SmallString<64> Text;
  Value.toString(Text);
  return Text.str().str();
}

llvm::Expected<llvm::SmallVector<Token, 0>>
renderValueTokens(const Value &MetaValue, DiagnosticEngine &Diagnostics,
                  TokenIndex Location) {
  llvm::SmallVector<Token, 0> Tokens;
  switch (MetaValue.Kind) {
  case ValueKind::Type:
  case ValueKind::Symbol:
  case ValueKind::String:
    if (!MetaValue.Text.empty()) {
      Tokens.push_back(syntheticToken(MetaValue.Text));
      return Tokens;
    }
    break;
  case ValueKind::Integer: {
    llvm::SmallString<64> Text;
    MetaValue.Integer.toString(Text, 10, true);
    Tokens.push_back(syntheticToken(Text));
    return Tokens;
  }
  case ValueKind::Float: {
    std::string Text = renderFloat(MetaValue.Float);
    Tokens.push_back(syntheticToken(Text));
    return Tokens;
  }
  default:
    break;
  }
  (void)Diagnostics;
  (void)Location;
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "value has no source representation");
}

struct Engine::Impl {
  Impl(Runtime &Runtime, DiagnosticEngine &Diagnostics)
      : RuntimeRef(Runtime), Diagnostics(Diagnostics) {}

  Runtime &RuntimeRef;
  DiagnosticEngine &Diagnostics;
  const TokenizedBuffer *ActiveTokens = nullptr;
  const FunctionDefinition *ActiveDefinition = nullptr;
  std::string ActiveFunctionName;

  llvm::Error error(const llvm::Twine &Message) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   Message.str().c_str());
  }

  llvm::Error errorAt(const llvm::Twine &Message, TokenIndex Location) {
    if (ActiveTokens && Location.isValid()) {
      uint32_t Line = ActiveTokens->getLine(Location);
      uint32_t Column = 1;
      const Token &CurrentToken = ActiveTokens->getToken(Location);
      const SourceManager &Manager = ActiveTokens->getSourceManager();
      SourceLocation SourceLocation =
          Manager.getLocation(ActiveTokens->getFileID(), CurrentToken.Offset);
      Column = Manager.getLineCol(SourceLocation).Column;
      return error(Message + " at line " + llvm::Twine(Line) + ":" +
                   llvm::Twine(Column));
    }
    return error(Message);
  }

  llvm::Expected<ParsedBody> parseBody(const FunctionDefinition &Definition) {
    if (Definition.Tokens == nullptr)
      return error("compile-time function '" + Definition.Name +
                   "' has no token buffer");
    ParsedBody Body;
    const TokenizedBuffer &Tokens = *Definition.Tokens;
    uint32_t Begin = Definition.BodyOpen.getRawEncoding() + 1;
    uint32_t End = Definition.BodyClose.getRawEncoding();
    if (Begin > End)
      Begin = End;
    Block *Current = nullptr;
    uint32_t Index = Begin;
    while (Index < End) {
      TokenIndex CurrentToken(Index);
      if ((Tokens.getToken(CurrentToken).Kind == TokenKind::Identifier ||
           Tokens.getToken(CurrentToken).Kind == TokenKind::String ||
           Tokens.getToken(CurrentToken).Kind == TokenKind::Integer) &&
          Index + 1 < End &&
          Tokens.getToken(TokenIndex(Index + 1)).Kind == TokenKind::Colon) {
        Block Block;
        Block.Label = Tokens.getSpelling(CurrentToken).str();
        Body.Blocks.push_back(std::move(Block));
        Body.BlockIndex[Body.Blocks.back().Label] =
            static_cast<unsigned>(Body.Blocks.size() - 1);
        Current = &Body.Blocks.back();
        Index += 2;
        continue;
      }
      if (!Current) {
        Block Block;
        Block.Label = "entry";
        Body.Blocks.push_back(std::move(Block));
        Body.BlockIndex[Body.Blocks.back().Label] = 0;
        Current = &Body.Blocks.back();
      }
      TokenIndex Start(Index);
      uint32_t Line = Tokens.getLine(Start);
      unsigned Depth = 0;
      bool InQuote = false;
      TokenIndex Last(Index);
      while (Index < End) {
        const Token &Next = Tokens.getToken(TokenIndex(Index));
        if (!InQuote && Depth == 0 && Index != Start.getRawEncoding() &&
            Tokens.getLine(TokenIndex(Index)) > Line)
          break;
        if (Next.Kind == TokenKind::Identifier &&
            Tokens.getSpelling(TokenIndex(Index)) == "quote" &&
            Index + 1 < End &&
            Tokens.getToken(TokenIndex(Index + 1)).Kind == TokenKind::LBrace) {
          InQuote = true;
        }
        if (Next.Kind == TokenKind::LParen ||
            Next.Kind == TokenKind::LBracket ||
            Next.Kind == TokenKind::LBrace || Next.Kind == TokenKind::Less)
          ++Depth;
        else if (Next.Kind == TokenKind::RParen ||
                 Next.Kind == TokenKind::RBracket ||
                 Next.Kind == TokenKind::RBrace ||
                 Next.Kind == TokenKind::Greater) {
          if (Depth != 0)
            --Depth;
          if (InQuote && Depth == 0 && Next.Kind == TokenKind::RBrace)
            InQuote = false;
        }
        Last = TokenIndex(Index);
        ++Index;
        if (!InQuote && Depth == 0 && Index < End &&
            (Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::Identifier ||
             Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::String ||
             Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::Integer) &&
            Index + 1 < End &&
            Tokens.getToken(TokenIndex(Index + 1)).Kind == TokenKind::Colon)
          break;
      }
      Current->Instructions.push_back({Start, Last});
    }
    if (Body.Blocks.empty()) {
      Block Block;
      Block.Label = "entry";
      Body.Blocks.push_back(std::move(Block));
      Body.BlockIndex["entry"] = 0;
    }
    return Body;
  }

  llvm::Expected<Value> parseValue(TokenCursor &Cursor, const TypeSpec &Type,
                                   const llvm::StringMap<Value> &SsaValues,
                                   const llvm::StringMap<Value> &MetaValues,
                                   TokenIndex Location) {
    if (Type.isInteger() && Type.Bits == 1 && startsConfigPredicate(Cursor))
      return parseConfigPredicate(Cursor, Location);
    if (Type.isMeta() && Type.Meta == ValueKind::Code &&
        Cursor.atKeyword("quote"))
      return evaluateQuoteAfterKeyword(Cursor, MetaValues, Location);
    if (Cursor.at(TokenKind::LocalName)) {
      llvm::StringRef Name = Cursor.spelling().drop_front();
      TokenIndex Use = Cursor.getIndex();
      Cursor.advance();
      auto Found = SsaValues.find(Name);
      if (Found == SsaValues.end())
        return errorAt("unknown meta value '%" + Name.str() + "'", Use);
      return Found->second;
    }
    if (Cursor.at(TokenKind::MetaName)) {
      llvm::StringRef Name = Cursor.spelling().drop_front();
      Cursor.advance();
      auto Found = MetaValues.find(Name);
      if (Found != MetaValues.end())
        return Found->second;
      auto Constant = RuntimeRef.findConstant(Name);
      if (!Constant)
        return Constant.takeError();
      return *Constant;
    }
    if (Cursor.at(TokenKind::GlobalName)) {
      Value SymbolValue =
          Value::text(ValueKind::Symbol, Cursor.spelling().str());
      Cursor.advance();
      return SymbolValue;
    }
    if (Cursor.at(TokenKind::MetadataName)) {
      Value MetadataValue = Value::handle(
          ValueKind::Metadata, llvm::hash_value(Cursor.spelling().str()));
      MetadataValue.Text = Cursor.spelling().str();
      Cursor.advance();
      return MetadataValue;
    }
    if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
      Value StringValue =
          Value::text(ValueKind::String, Cursor.spelling().str());
      Cursor.advance();
      return StringValue;
    }
    if (Cursor.atKeyword("blockaddress")) {
      Cursor.advance();
      skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
      return Value::integer(llvm::APInt(64, 0));
    }
    if (Cursor.atKeyword("null")) {
      Cursor.advance();
      Value NullValue;
      NullValue.Kind = ValueKind::Null;
      return NullValue;
    }
    if (Cursor.atKeyword("true") || Cursor.atKeyword("false")) {
      bool Truth = Cursor.atKeyword("true");
      Cursor.advance();
      unsigned Bits = Type.isInteger() && Type.Bits ? Type.Bits : 1;
      return Value::integer(llvm::APInt(Bits, Truth ? 1 : 0));
    }
    if (Cursor.atKeyword("zeroinitializer") || Cursor.atKeyword("undef") ||
        Cursor.atKeyword("poison")) {
      Cursor.advance();
      return zeroValue(Type);
    }
    if (Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::LBracket) ||
        Cursor.at(TokenKind::Less)) {
      bool Packed = false;
      TokenKind Opener = Cursor.peek().Kind;
      TokenKind Closer = Opener == TokenKind::LBrace     ? TokenKind::RBrace
                         : Opener == TokenKind::LBracket ? TokenKind::RBracket
                                                         : TokenKind::Greater;
      if (Opener == TokenKind::Less &&
          Cursor.peek(1).Kind == TokenKind::LBrace) {
        Packed = true;
        Cursor.advance(2);
        Closer = TokenKind::RBrace;
      } else {
        Cursor.advance();
      }
      std::vector<Value> Elements;
      size_t Index = 0;
      while (!Cursor.atEnd() && !Cursor.at(Closer)) {
        TypeSpec ElementType =
            Index < Type.Elements.size() ? Type.Elements[Index] : TypeSpec();
        TypeSpec ExplicitElement;
        TokenIndex ElementBegin = Cursor.getIndex();
        TokenCursor SavedCursor = Cursor;
        bool HaveType = parseTypeSpec(Cursor, ExplicitElement);
        if (HaveType)
          ElementType = std::move(ExplicitElement);
        else
          Cursor = SavedCursor;
        llvm::Expected<Value> Element = Value();
        if (HaveType && !startsValue(Cursor)) {
          Element = RuntimeRef.resolveType(
              tokenRangeText(ElementBegin, Cursor.previousIndex()), Location);
        } else {
          Element =
              parseValue(Cursor, ElementType, SsaValues, MetaValues, Location);
        }
        if (!Element)
          return Element.takeError();
        Elements.push_back(*Element);
        ++Index;
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(Closer);
      if (Packed)
        Cursor.consume(TokenKind::Greater);
      return Value::aggregate(std::move(Elements));
    }
    bool Negative = false;
    if (Cursor.at(TokenKind::Minus)) {
      Negative = true;
      Cursor.advance();
    } else if (Cursor.at(TokenKind::Plus)) {
      Cursor.advance();
    }
    if (Type.isFloat()) {
      if (Cursor.at(TokenKind::Float) || Cursor.at(TokenKind::Integer)) {
        llvm::StringRef Text = Cursor.spelling();
        Cursor.advance();
        llvm::APFloat Value(floatSemantics(Type.Float));
        if (Text.starts_with("0x") && Text.size() > 2) {
          unsigned Width =
              llvm::APFloat::semanticsSizeInBits(floatSemantics(Type.Float));
          llvm::APInt Bits(Width, Text.drop_front(2), 16);
          Value = llvm::APFloat(floatSemantics(Type.Float), Bits);
        } else {
          auto Status =
              Value.convertFromString(Text, llvm::APFloat::rmNearestTiesToEven);
          if (!Status) {
            llvm::consumeError(Status.takeError());
            return errorAt("invalid floating-point meta value", Location);
          }
        }
        if (Negative)
          Value.changeSign();
        return Value::floating(std::move(Value));
      }
      return errorAt("expected a floating-point meta value", Location);
    }
    if (Cursor.at(TokenKind::Integer)) {
      llvm::StringRef Text = Cursor.spelling();
      Cursor.advance();
      unsigned Radix = 10;
      if (Text.starts_with("0x") || Text.starts_with("0X")) {
        Text = Text.drop_front(2);
        Radix = 16;
      } else if (Text.starts_with("u0x") || Text.starts_with("s0x")) {
        Text = Text.drop_front(3);
        Radix = 16;
      }
      unsigned Bits = Type.isInteger() && Type.Bits ? Type.Bits : 64;
      llvm::APInt Value(Bits, Text, Radix);
      if (Negative)
        Value = -Value;
      return Value::integer(std::move(Value));
    }
    return errorAt("expected a meta value, found '" + Cursor.spelling() + "'",
                   Cursor.getIndex());
  }

  bool startsValue(const TokenCursor &Cursor) const {
    switch (Cursor.peek().Kind) {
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
      return llvm::StringSwitch<bool>(Cursor.spelling())
          .Cases({"true", "false", "null", "undef", "poison", "zeroinitializer",
                  "blockaddress"},
                 true)
          .Default(false);
    default:
      return false;
    }
  }

  std::string tokenRangeText(TokenIndex Begin, TokenIndex End) const {
    std::string Text;
    for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
      if (!Text.empty())
        Text += " ";
      Text += ActiveTokens->getSpelling(TokenIndex(I));
    }
    return Text;
  }

  bool startsConfigPredicate(const TokenCursor &Cursor) const {
    size_t Offset = Cursor.peek().Kind == TokenKind::Exclaim ? 1 : 0;
    if (Cursor.peek(Offset).Kind != TokenKind::Identifier)
      return false;
    return llvm::StringSwitch<bool>(Cursor.spelling(Offset))
        .Cases({"cfg", "llvm_version", "target_arch", "target_os", "target_env",
                "target_pointer_width", "target_feature", "feature"},
               true)
        .Default(false);
  }

  llvm::Expected<Value> parseConfigPredicate(TokenCursor &Cursor,
                                             TokenIndex Location) {
    TokenIndex Begin = Cursor.getIndex();
    if (Cursor.at(TokenKind::Exclaim))
      Cursor.advance();
    llvm::StringRef Name = Cursor.spelling();
    Cursor.advance();
    if (Name == "cfg") {
      if (!Cursor.consume(TokenKind::LParen))
        return errorAt("expected '(' after cfg", Location);
      unsigned Depth = 1;
      while (!Cursor.atEnd()) {
        if (Cursor.at(TokenKind::LParen))
          ++Depth;
        else if (Cursor.at(TokenKind::RParen)) {
          if (--Depth == 0) {
            Cursor.advance();
            break;
          }
        }
        Cursor.advance();
      }
    } else {
      if (Cursor.at(TokenKind::EqualEqual) || Cursor.at(TokenKind::NotEqual) ||
          Cursor.at(TokenKind::Less) || Cursor.at(TokenKind::LessEqual) ||
          Cursor.at(TokenKind::Greater) || Cursor.at(TokenKind::GreaterEqual) ||
          Cursor.at(TokenKind::Equal))
        Cursor.advance();
      if (Cursor.at(TokenKind::Integer) || Cursor.at(TokenKind::String) ||
          Cursor.at(TokenKind::CString))
        Cursor.advance();
    }
    return RuntimeRef.evaluatePredicate(
        tokenRangeText(Begin, Cursor.previousIndex()), Location);
  }

  llvm::Expected<Value>
  parseTypedValue(TokenCursor &Cursor, const llvm::StringMap<Value> &SsaValues,
                  const llvm::StringMap<Value> &MetaValues,
                  TokenIndex Location) {
    if (startsConfigPredicate(Cursor))
      return parseConfigPredicate(Cursor, Location);
    // Untyped value forms.
    if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName) ||
        Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::String) ||
        Cursor.at(TokenKind::CString) || Cursor.at(TokenKind::MetadataName) ||
        Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::LBracket) ||
        Cursor.at(TokenKind::Less) || Cursor.atKeyword("null") ||
        Cursor.atKeyword("true") || Cursor.atKeyword("false") ||
        Cursor.atKeyword("zeroinitializer") || Cursor.atKeyword("undef") ||
        Cursor.atKeyword("poison") || Cursor.atKeyword("blockaddress")) {
      TypeSpec Inferred;
      return parseValue(Cursor, Inferred, SsaValues, MetaValues, Location);
    }
    TokenIndex TypeBegin = Cursor.getIndex();
    TypeSpec Type;
    if (!parseTypeSpec(Cursor, Type))
      return errorAt("expected a typed meta call argument", Location);
    if (Type.isMeta() && Type.Meta == ValueKind::Type &&
        !Cursor.at(TokenKind::LocalName) && !Cursor.at(TokenKind::MetaName)) {
      TokenIndex ReferencedBegin = Cursor.getIndex();
      TypeSpec Referenced;
      if (parseTypeSpec(Cursor, Referenced))
        return RuntimeRef.resolveType(
            tokenRangeText(ReferencedBegin, Cursor.previousIndex()), Location);
    }
    if (!startsValue(Cursor) && !Cursor.at(TokenKind::DoubleColon)) {
      // A bare type spelling is a type value.
      return RuntimeRef.resolveType(
          tokenRangeText(TypeBegin, Cursor.previousIndex()), Location);
    }
    auto Value = parseValue(Cursor, Type, SsaValues, MetaValues, Location);
    if (!Value)
      return Value.takeError();
    if (Type.isInteger() && Value->Kind == ValueKind::Integer &&
        Value->Integer.getBitWidth() != Type.Bits)
      Value->Integer = Value->Integer.sextOrTrunc(Type.Bits);
    return *Value;
  }

  llvm::Expected<Value>
  evaluateQuoteAfterKeyword(TokenCursor &Cursor,
                            const llvm::StringMap<Value> &MetaValues,
                            TokenIndex Location) {
    if (!Cursor.consumeKeyword("quote"))
      return errorAt("expected quote", Location);
    return evaluateQuote(Cursor, MetaValues, Location);
  }

  llvm::Expected<Value> evaluateQuote(TokenCursor &Cursor,
                                      const llvm::StringMap<Value> &MetaValues,
                                      TokenIndex Location) {
    if (!Cursor.consume(TokenKind::LBrace))
      return errorAt("expected '{' after quote", Location);
    uint32_t Open = Cursor.getIndex().getRawEncoding() - 1;
    uint32_t Close = findMatchingBrace(Open);
    if (Close == UINT32_MAX)
      return errorAt("unterminated quote", Location);
    uint64_t TemplateId = 0;
    if (ActiveDefinition)
      TemplateId = ActiveDefinition->QuoteTemplates.lookup(Open);
    uint64_t Quote = ::pllvmMetaQuoteBegin(TemplateId);
    const TokenizedBuffer &Tokens = *ActiveTokens;
    for (uint32_t Index = Open + 1; Index < Close; ++Index) {
      TokenIndex CurrentToken(Index);
      if (Tokens.getToken(CurrentToken).Kind == TokenKind::Identifier &&
          Tokens.getSpelling(CurrentToken) == "quote" && Index + 1 < Close &&
          Tokens.getToken(TokenIndex(Index + 1)).Kind == TokenKind::LBrace)
        return errorAt("quotes do not nest", CurrentToken);
      if (Tokens.getToken(CurrentToken).Kind == TokenKind::MetaName) {
        llvm::StringRef Name = Tokens.getSpelling(CurrentToken).drop_front();
        auto Found = MetaValues.find(Name);
        if (Found == MetaValues.end()) {
          auto Constant = RuntimeRef.findConstant(Name);
          if (!Constant) {
            llvm::consumeError(Constant.takeError());
            return errorAt("unknown macro parameter '$" + Name.str() + "'",
                           CurrentToken);
          }
          if (auto Append = appendValue(Quote, *Constant, CurrentToken))
            return Append;
        } else {
          if (auto Append = appendValue(Quote, Found->second, CurrentToken))
            return Append;
        }
        continue;
      }
      ::pllvmMetaQuoteAppend(
          Quote, static_cast<uint64_t>(Tokens.getToken(CurrentToken).Kind),
          Tokens.getSpelling(CurrentToken).data(),
          Tokens.getSpelling(CurrentToken).size(),
          Tokens.getLine(CurrentToken));
    }
    // Position the cursor after the closing brace.
    while (!Cursor.atEnd() && Cursor.getIndex().getRawEncoding() <= Close)
      Cursor.advance();
    uint64_t Result = ::pllvmMetaQuoteFinish(Quote);
    Value *Boxed = getValue(Result);
    if (!Boxed)
      return errorAt("failed to construct quote", Location);
    return *Boxed;
  }

  uint32_t findMatchingBrace(uint32_t Open) const {
    unsigned Depth = 0;
    const TokenizedBuffer &Tokens = *ActiveTokens;
    for (uint32_t I = Open; I < Tokens.size(); ++I) {
      TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LBrace)
        ++Depth;
      else if (Kind == TokenKind::RBrace) {
        --Depth;
        if (Depth == 0)
          return I;
      }
    }
    return UINT32_MAX;
  }

  llvm::Error appendValue(uint64_t Quote, const Value &MetaValue,
                          TokenIndex Location) {
    if (MetaValue.Kind == ValueKind::Code) {
      if (!MetaValue.Fragment)
        return llvm::Error::success();
      appendFragmentPiece(Quote, MetaValue.Fragment, true,
                          ActiveTokens->getLine(Location));
      return llvm::Error::success();
    }
    switch (MetaValue.Kind) {
    case ValueKind::Type:
    case ValueKind::Symbol:
    case ValueKind::String:
    case ValueKind::Value: {
      if (MetaValue.Fragment) {
        appendFragmentPiece(Quote, MetaValue.Fragment, false,
                            ActiveTokens->getLine(Location));
        return llvm::Error::success();
      }
      if (MetaValue.Text.empty())
        return errorAt("value cannot be spliced into a quote", Location);
      appendTextPiece(Quote, MetaValue.Text, ActiveTokens->getLine(Location));
      return llvm::Error::success();
    }
    case ValueKind::Integer: {
      llvm::SmallString<64> Text;
      MetaValue.Integer.toString(Text, 10, true);
      appendTextPiece(Quote, Text, ActiveTokens->getLine(Location));
      return llvm::Error::success();
    }
    case ValueKind::Float:
      appendTextPiece(Quote, renderFloat(MetaValue.Float),
                      ActiveTokens->getLine(Location));
      return llvm::Error::success();
    case ValueKind::Aggregate:
    case ValueKind::List: {
      appendTextPiece(Quote, "{", ActiveTokens->getLine(Location));
      bool First = true;
      for (const Value &Element : MetaValue.Elements) {
        if (!First)
          appendTextPiece(Quote, ",", ActiveTokens->getLine(Location));
        First = false;
        if (auto Append = appendValue(Quote, Element, Location))
          return Append;
      }
      appendTextPiece(Quote, "}", ActiveTokens->getLine(Location));
      return llvm::Error::success();
    }
    case ValueKind::Null:
      appendTextPiece(Quote, "null", ActiveTokens->getLine(Location));
      return llvm::Error::success();
    default:
      return errorAt("builder handle cannot be spliced into a quote", Location);
    }
  }

  llvm::Expected<Value> evaluateCall(TokenCursor &Cursor,
                                     const llvm::StringMap<Value> &SsaValues,
                                     const llvm::StringMap<Value> &MetaValues,
                                     TokenIndex Location) {
    while (Cursor.at(TokenKind::Identifier) &&
           llvm::StringSwitch<bool>(Cursor.spelling())
               .Cases({"tail", "musttail", "notail", "fastcc", "coldcc", "fast",
                       "nnan", "ninf", "nsz", "arcp", "contract", "afn",
                       "reassoc", "nsw", "nuw", "exact"},
                      true)
               .Default(false))
      Cursor.advance();
    TypeSpec ReturnType;
    if (!parseTypeSpec(Cursor, ReturnType))
      return errorAt("expected a call return type", Location);
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName))
      Cursor.advance();
    if (!Cursor.at(TokenKind::GlobalName))
      return errorAt("expected a meta function callee", Location);
    std::string Callee = Cursor.spelling().str();
    Cursor.advance();
    llvm::SmallVector<Value, 4> Arguments;
    if (!Cursor.consume(TokenKind::LParen))
      return errorAt("expected '(' in a compile-time call", Location);
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      auto Argument = parseTypedValue(Cursor, SsaValues, MetaValues, Location);
      if (!Argument)
        return Argument.takeError();
      Arguments.push_back(std::move(*Argument));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RParen);
    auto Result = RuntimeRef.call(Callee, Arguments, Location);
    if (!Result)
      return Result.takeError();
    if (ReturnType.isInteger() && Result->Kind == ValueKind::Integer &&
        Result->Integer.getBitWidth() != ReturnType.Bits)
      Result->Integer = Result->Integer.sextOrTrunc(ReturnType.Bits);
    if (ReturnType.isFloat() && Result->Kind == ValueKind::Integer) {
      llvm::APFloat Value(floatSemantics(ReturnType.Float));
      Value.convertFromAPInt(Result->Integer, false,
                             llvm::APFloat::rmNearestTiesToEven);
      Result = Value::floating(std::move(Value));
    }
    return Result;
  }

  llvm::Expected<Value> executeBody(const FunctionDefinition &Definition,
                                    llvm::ArrayRef<Value> Args) {
    auto BodyOrErr = parseBody(Definition);
    if (!BodyOrErr)
      return BodyOrErr.takeError();
    ParsedBody &Body = *BodyOrErr;
    llvm::SmallVector<Parameter, 0> Parameters = Definition.Parameters;
    if (Parameters.empty()) {
      auto Parsed = parseParameters(*Definition.Tokens, Definition.ParamsBegin,
                                    Definition.ParamsEnd, false);
      if (!Parsed)
        return Parsed.takeError();
      Parameters = std::move(*Parsed);
    }
    if (Parameters.size() != Args.size())
      return error("compile-time function '" + Definition.Name +
                   "' argument count mismatch");
    llvm::StringMap<Value> SsaValues;
    llvm::StringMap<Value> MetaValues;
    for (size_t I = 0; I != Parameters.size(); ++I) {
      const Parameter &Parameter = Parameters[I];
      Value ArgValue = Args[I];
      switch (Parameter.ParamKind) {
      case Parameter::Kind::SSAContainer:
        if (ArgValue.Kind == ValueKind::Integer && Parameter.Bits)
          ArgValue.Integer = ArgValue.Integer.sextOrTrunc(Parameter.Bits);
        else if (ArgValue.Kind != ValueKind::Integer &&
                 ArgValue.Kind != ValueKind::Float)
          return errorAt("parameter '%" + Parameter.Name + "' expects a scalar",
                         Definition.ParamsBegin);
        SsaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::Integer:
        if (ArgValue.Kind != ValueKind::Integer)
          return error("parameter '$" + Parameter.Name +
                       "' expects an integer");
        ArgValue.Integer =
            ArgValue.Integer.sextOrTrunc(Parameter.Bits ? Parameter.Bits : 64);
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::Float:
        if (ArgValue.Kind != ValueKind::Float)
          return error("parameter '$" + Parameter.Name +
                       "' expects a floating-point value");
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::String:
        if (ArgValue.Kind != ValueKind::String &&
            ArgValue.Kind != ValueKind::Symbol)
          return error("parameter '$" + Parameter.Name + "' expects a string");
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::Symbol:
        if (ArgValue.Kind != ValueKind::Symbol &&
            ArgValue.Kind != ValueKind::String)
          return error("parameter '$" + Parameter.Name + "' expects a symbol");
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::Type:
        if (ArgValue.Kind != ValueKind::Type)
          return error("parameter '$" + Parameter.Name + "' expects a type");
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::Code:
        if (ArgValue.Kind != ValueKind::Code)
          return error("parameter '$" + Parameter.Name + "' expects code");
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::Value:
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::Handle:
        if (!ArgValue.isHandle() && ArgValue.Kind != ValueKind::Type &&
            ArgValue.Kind != ValueKind::Symbol &&
            ArgValue.Kind != ValueKind::Code)
          return error("parameter '$" + Parameter.Name +
                       "' expects a meta value");
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      case Parameter::Kind::List:
        if (ArgValue.Kind != ValueKind::List &&
            ArgValue.Kind != ValueKind::Aggregate)
          return error("parameter '$" + Parameter.Name + "' expects a list");
        MetaValues[Parameter.Name] = std::move(ArgValue);
        break;
      }
    }

    struct ActiveGuard {
      Impl &Self;
      const TokenizedBuffer *PreviousTokens;
      const FunctionDefinition *PreviousDefinition;
      std::string PreviousName;
      ActiveGuard(Impl &Self, const FunctionDefinition &Definition)
          : Self(Self), PreviousTokens(Self.ActiveTokens),
            PreviousDefinition(Self.ActiveDefinition),
            PreviousName(Self.ActiveFunctionName) {
        Self.ActiveTokens = Definition.Tokens;
        Self.ActiveDefinition = &Definition;
        Self.ActiveFunctionName = Definition.Name;
      }
      ~ActiveGuard() {
        Self.ActiveTokens = PreviousTokens;
        Self.ActiveDefinition = PreviousDefinition;
        Self.ActiveFunctionName = std::move(PreviousName);
      }
    } Guard(*this, Definition);

    Value ImplicitResult;
    bool HasImplicitResult = false;
    unsigned BlockIndex = 0;
    std::string Predecessor;
    unsigned Steps = 0;
    while (Steps++ < 1000000) {
      if (BlockIndex >= Body.Blocks.size())
        return error("compile-time function '" + Definition.Name +
                     "' has no return block");
      Block &Block = Body.Blocks[BlockIndex];
      bool Returned = false;
      bool Branched = false;
      unsigned NextBlock = 0;
      std::string NextPredecessor;
      for (const Instruction &Instruction : Block.Instructions) {
        TokenCursor Cursor(*Definition.Tokens, Instruction.Begin,
                           Instruction.End);
        std::string ResultName;
        bool MetaResult = false;
        if ((Cursor.at(TokenKind::LocalName) ||
             Cursor.at(TokenKind::MetaName)) &&
            Cursor.peek(1).Kind == TokenKind::Equal) {
          MetaResult = Cursor.at(TokenKind::MetaName);
          ResultName = Cursor.spelling().drop_front().str();
          Cursor.advance(2);
        }
        if (Cursor.atEnd())
          continue;
        llvm::StringRef Opcode = Cursor.spelling();
        TokenIndex Location = Cursor.getIndex();
        Cursor.advance();

        if (Opcode == "ret") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a return type", Location);
          if (Type.isVoid())
            return ImplicitResult;
          auto ParsedValue =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!ParsedValue)
            return ParsedValue.takeError();
          Value Result = *ParsedValue;
          if (Type.isInteger() && Result.Kind == ValueKind::Integer &&
              Result.Integer.getBitWidth() != Type.Bits)
            Result.Integer = Result.Integer.sextOrTrunc(Type.Bits);
          return Result;
        }
        if (Opcode == "br") {
          if (Cursor.consumeKeyword("label")) {
            if (!Cursor.at(TokenKind::LocalName))
              return errorAt("expected a branch target", Location);
            NextPredecessor = Block.Label;
            auto Found = Body.BlockIndex.find(Cursor.spelling().drop_front());
            if (Found == Body.BlockIndex.end())
              return errorAt("unknown block", Location);
            Cursor.advance();
            NextBlock = Found->second;
            Branched = true;
            Returned = true;
            break;
          }
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a branch condition type", Location);
          auto Condition =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Condition)
            return Condition.takeError();
          if (Condition->Kind != ValueKind::Integer)
            return errorAt("branch condition must be an integer", Location);
          if (!Cursor.consume(TokenKind::Comma))
            return errorAt("expected ',' in a conditional branch", Location);
          if (!Cursor.consumeKeyword("label"))
            return errorAt("expected 'label'", Location);
          if (!Cursor.at(TokenKind::LocalName))
            return errorAt("expected a branch target", Location);
          std::string TrueTarget = Cursor.spelling().drop_front().str();
          Cursor.advance();
          Cursor.consume(TokenKind::Comma);
          Cursor.consumeKeyword("label");
          if (!Cursor.at(TokenKind::LocalName))
            return errorAt("expected a branch target", Location);
          std::string FalseTarget = Cursor.spelling().drop_front().str();
          Cursor.advance();
          std::string Target =
              Condition->Integer.isZero() ? FalseTarget : TrueTarget;
          auto Found = Body.BlockIndex.find(Target);
          if (Found == Body.BlockIndex.end())
            return errorAt("unknown block", Location);
          NextBlock = Found->second;
          NextPredecessor = Block.Label;
          Branched = true;
          Returned = true;
          break;
        }
        if (Opcode == "unreachable")
          return errorAt("reached unreachable in a compile-time function",
                         Location);
        if (Opcode == "quote") {
          auto QuoteValue = evaluateQuote(Cursor, MetaValues, Location);
          if (!QuoteValue)
            return QuoteValue.takeError();
          if (!ResultName.empty()) {
            if (MetaResult)
              MetaValues[ResultName] = *QuoteValue;
            else
              SsaValues[ResultName] = *QuoteValue;
            continue;
          }
          if (Definition.AccumulateQuoteStatements) {
            if (!HasImplicitResult) {
              ImplicitResult = *QuoteValue;
              HasImplicitResult = true;
            } else if (ImplicitResult.Kind == ValueKind::Code &&
                       QuoteValue->Kind == ValueKind::Code) {
              uint64_t Combined = ::pllvmMetaQuoteBegin(0);
              appendFragmentPiece(Combined, ImplicitResult.Fragment, true, 0);
              appendFragmentPiece(Combined, QuoteValue->Fragment, true, 0);
              uint64_t Finished = ::pllvmMetaQuoteFinish(Combined);
              if (Value *Boxed = getValue(Finished))
                ImplicitResult = *Boxed;
            }
            continue;
          }
          return *QuoteValue;
        }
        if (Opcode == "phi") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a phi type", Location);
          Value Selected = zeroValue(Type);
          bool FoundValue = false;
          while (!Cursor.atEnd()) {
            if (!Cursor.consume(TokenKind::LBracket))
              break;
            auto Value =
                parseValue(Cursor, Type, SsaValues, MetaValues, Location);
            if (!Value)
              return Value.takeError();
            Cursor.consume(TokenKind::Comma);
            if (!Cursor.at(TokenKind::LocalName))
              return errorAt("expected a phi predecessor", Location);
            std::string Label = Cursor.spelling().drop_front().str();
            Cursor.advance();
            Cursor.consume(TokenKind::RBracket);
            if (Label == Predecessor) {
              Selected = *Value;
              FoundValue = true;
            }
            if (!Cursor.consume(TokenKind::Comma))
              break;
          }
          if (!Predecessor.empty() && !FoundValue)
            return errorAt("phi has no incoming value", Location);
          if (MetaResult)
            MetaValues[ResultName] = std::move(Selected);
          else
            SsaValues[ResultName] = std::move(Selected);
          continue;
        }
        if (Opcode == "icmp" || Opcode == "fcmp") {
          llvm::StringRef Predicate = Cursor.spelling();
          Cursor.advance();
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a comparison operand type", Location);
          auto Lhs = parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Lhs)
            return Lhs.takeError();
          Cursor.consume(TokenKind::Comma);
          auto Rhs = parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Rhs)
            return Rhs.takeError();
          bool Result = false;
          if (Opcode == "icmp") {
            if (Lhs->Kind != ValueKind::Integer ||
                Rhs->Kind != ValueKind::Integer)
              return errorAt("icmp operands must be integers", Location);
            if (Predicate == "eq")
              Result = Lhs->Integer == Rhs->Integer;
            else if (Predicate == "ne")
              Result = Lhs->Integer != Rhs->Integer;
            else if (Predicate == "ugt")
              Result = Lhs->Integer.ugt(Rhs->Integer);
            else if (Predicate == "uge")
              Result = Lhs->Integer.uge(Rhs->Integer);
            else if (Predicate == "ult")
              Result = Lhs->Integer.ult(Rhs->Integer);
            else if (Predicate == "ule")
              Result = Lhs->Integer.ule(Rhs->Integer);
            else if (Predicate == "sgt")
              Result = Lhs->Integer.sgt(Rhs->Integer);
            else if (Predicate == "sge")
              Result = Lhs->Integer.sge(Rhs->Integer);
            else if (Predicate == "slt")
              Result = Lhs->Integer.slt(Rhs->Integer);
            else if (Predicate == "sle")
              Result = Lhs->Integer.sle(Rhs->Integer);
            else
              return errorAt("unsupported icmp predicate", Location);
          } else {
            if (Lhs->Kind != ValueKind::Float || Rhs->Kind != ValueKind::Float)
              return errorAt("fcmp operands must be floats", Location);
            llvm::APFloat::cmpResult Cmp = Lhs->Float.compare(Rhs->Float);
            bool Unordered = Cmp == llvm::APFloat::cmpUnordered;
            bool Equal = Cmp == llvm::APFloat::cmpEqual;
            bool Less = Cmp == llvm::APFloat::cmpLessThan;
            bool Greater = Cmp == llvm::APFloat::cmpGreaterThan;
            if (Predicate == "false")
              Result = false;
            else if (Predicate == "true")
              Result = true;
            else if (Predicate == "oeq")
              Result = !Unordered && Equal;
            else if (Predicate == "one")
              Result = !Unordered && !Equal;
            else if (Predicate == "olt")
              Result = !Unordered && Less;
            else if (Predicate == "ole")
              Result = !Unordered && (Less || Equal);
            else if (Predicate == "ogt")
              Result = !Unordered && Greater;
            else if (Predicate == "oge")
              Result = !Unordered && (Greater || Equal);
            else if (Predicate == "ord")
              Result = !Unordered;
            else if (Predicate == "ueq")
              Result = Unordered || Equal;
            else if (Predicate == "une")
              Result = Unordered || !Equal;
            else if (Predicate == "ult")
              Result = Unordered || Less;
            else if (Predicate == "ule")
              Result = Unordered || Less || Equal;
            else if (Predicate == "ugt")
              Result = Unordered || Greater;
            else if (Predicate == "uge")
              Result = Unordered || Greater || Equal;
            else if (Predicate == "uno")
              Result = Unordered;
            else
              return errorAt("unsupported fcmp predicate", Location);
          }
          SsaValues[ResultName] =
              Value::integer(llvm::APInt(1, Result ? 1 : 0));
          continue;
        }
        if (Opcode == "select") {
          TypeSpec ConditionType;
          if (!parseTypeSpec(Cursor, ConditionType))
            return errorAt("expected a select condition type", Location);
          auto Condition = parseValue(Cursor, ConditionType, SsaValues,
                                      MetaValues, Location);
          if (!Condition)
            return Condition.takeError();
          if (Condition->Kind != ValueKind::Integer ||
              Condition->Integer.getBitWidth() != 1)
            return errorAt("select condition must be i1", Location);
          Cursor.consume(TokenKind::Comma);
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a select value type", Location);
          auto TrueValue =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!TrueValue)
            return TrueValue.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeSpec FalseType;
          if (!parseTypeSpec(Cursor, FalseType))
            return errorAt("expected a select value type", Location);
          auto FalseValue =
              parseValue(Cursor, FalseType, SsaValues, MetaValues, Location);
          if (!FalseValue)
            return FalseValue.takeError();
          SsaValues[ResultName] =
              Condition->Integer.isZero() ? *FalseValue : *TrueValue;
          continue;
        }
        if (Opcode == "call") {
          auto Value = evaluateCall(Cursor, SsaValues, MetaValues, Location);
          if (!Value)
            return Value.takeError();
          if (!ResultName.empty()) {
            if (MetaResult)
              MetaValues[ResultName] = *Value;
            else
              SsaValues[ResultName] = *Value;
          }
          continue;
        }
        if (Opcode == "switch") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a switch condition type", Location);
          auto Condition =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Condition)
            return Condition.takeError();
          Cursor.consume(TokenKind::Comma);
          Cursor.consumeKeyword("label");
          if (!Cursor.at(TokenKind::LocalName))
            return errorAt("expected a switch default target", Location);
          std::string Target = Cursor.spelling().drop_front().str();
          Cursor.advance();
          if (Cursor.consume(TokenKind::LBracket)) {
            while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
              TypeSpec CaseType;
              if (!parseTypeSpec(Cursor, CaseType))
                break;
              auto CaseValue =
                  parseValue(Cursor, CaseType, SsaValues, MetaValues, Location);
              if (!CaseValue)
                return CaseValue.takeError();
              Cursor.consume(TokenKind::Comma);
              Cursor.consumeKeyword("label");
              if (!Cursor.at(TokenKind::LocalName))
                break;
              std::string CaseTarget = Cursor.spelling().drop_front().str();
              Cursor.advance();
              if (Condition->Kind == ValueKind::Integer &&
                  CaseValue->Kind == ValueKind::Integer &&
                  CaseValue->Integer == Condition->Integer)
                Target = CaseTarget;
              Cursor.consume(TokenKind::Comma);
            }
          }
          auto Found = Body.BlockIndex.find(Target);
          if (Found == Body.BlockIndex.end())
            return errorAt("unknown block", Location);
          NextBlock = Found->second;
          NextPredecessor = Block.Label;
          Branched = true;
          Returned = true;
          break;
        }
        if (Opcode == "alloca") {
          TypeSpec AllocatedType;
          if (!parseTypeSpec(Cursor, AllocatedType))
            return errorAt("expected an allocated type", Location);
          uint64_t Count = 1;
          if (Cursor.consume(TokenKind::Comma)) {
            if (Cursor.consumeKeyword("align")) {
              if (Cursor.at(TokenKind::Integer))
                Cursor.advance();
            } else {
              TypeSpec CountType;
              if (parseTypeSpec(Cursor, CountType)) {
                auto Value = parseValue(Cursor, CountType, SsaValues,
                                        MetaValues, Location);
                if (!Value)
                  return Value.takeError();
                if (Value->Kind == ValueKind::Integer && Value->Integer != 0)
                  Count = Value->Integer.getZExtValue();
              }
            }
          }
          uint64_t ElementSize = std::max<uint64_t>(typeSize(AllocatedType), 1);
          uint64_t Address = NextAddress;
          for (uint64_t I = 0; I != Count; ++I)
            Memory[Address + I * ElementSize] = zeroValue(AllocatedType);
          NextAddress += Count * ElementSize;
          SsaValues[ResultName] = Value::integer(llvm::APInt(64, Address));
          continue;
        }
        if (Opcode == "load") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a loaded type", Location);
          Cursor.consume(TokenKind::Comma);
          TypeSpec PointerType;
          parseTypeSpec(Cursor, PointerType);
          auto Pointer =
              parseValue(Cursor, PointerType, SsaValues, MetaValues, Location);
          if (!Pointer)
            return Pointer.takeError();
          if (Pointer->Kind != ValueKind::Integer)
            return errorAt("load pointer must be an integer address", Location);
          auto Found = Memory.find(Pointer->Integer.getZExtValue());
          if (Found == Memory.end()) {
            SsaValues[ResultName] = zeroValue(Type);
          } else if (Type.isInteger() &&
                     Found->second.Kind == ValueKind::Integer) {
            SsaValues[ResultName] = Value::integer(
                Found->second.Integer.sextOrTrunc(Type.Bits ? Type.Bits : 64));
          } else if (Type.isFloat() && Found->second.Kind == ValueKind::Float) {
            llvm::APFloat Value = Found->second.Float;
            bool LosesInfo = false;
            Value.convert(floatSemantics(Type.Float),
                          llvm::APFloat::rmNearestTiesToEven, &LosesInfo);
            SsaValues[ResultName] = Value::floating(std::move(Value));
          } else {
            SsaValues[ResultName] = Found->second;
          }
          continue;
        }
        if (Opcode == "store") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a stored type", Location);
          auto Value =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Value)
            return Value.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeSpec PointerType;
          parseTypeSpec(Cursor, PointerType);
          auto Pointer =
              parseValue(Cursor, PointerType, SsaValues, MetaValues, Location);
          if (!Pointer)
            return Pointer.takeError();
          if (Pointer->Kind != ValueKind::Integer)
            return errorAt("store pointer must be an integer address",
                           Location);
          Memory[Pointer->Integer.getZExtValue()] = *Value;
          continue;
        }
        if (Opcode == "getelementptr") {
          while (Cursor.at(TokenKind::Identifier) &&
                 Cursor.spelling() == "inbounds")
            Cursor.advance();
          TypeSpec SourceType;
          if (!parseTypeSpec(Cursor, SourceType))
            return errorAt("expected a gep source type", Location);
          Cursor.consume(TokenKind::Comma);
          TypeSpec PointerType;
          parseTypeSpec(Cursor, PointerType);
          auto Pointer =
              parseValue(Cursor, PointerType, SsaValues, MetaValues, Location);
          if (!Pointer)
            return Pointer.takeError();
          uint64_t Offset = 0;
          bool First = true;
          TypeSpec CurrentType = SourceType;
          while (Cursor.consume(TokenKind::Comma)) {
            TypeSpec IndexType;
            if (!parseTypeSpec(Cursor, IndexType))
              break;
            auto Index =
                parseValue(Cursor, IndexType, SsaValues, MetaValues, Location);
            if (!Index)
              return Index.takeError();
            if (Index->Kind == ValueKind::Integer) {
              uint64_t Value = Index->Integer.getSExtValue();
              if (First) {
                Offset += Value * typeSize(SourceType);
              } else if (!CurrentType.Elements.empty()) {
                Offset += Value * typeSize(CurrentType.Elements[0]);
                CurrentType = CurrentType.Elements[0];
              } else {
                Offset += Value;
              }
            }
            First = false;
          }
          uint64_t Address = Pointer->Kind == ValueKind::Integer
                                 ? Pointer->Integer.getZExtValue()
                                 : 0;
          SsaValues[ResultName] =
              Value::integer(llvm::APInt(64, Address + Offset));
          continue;
        }
        if (Opcode == "freeze") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a freeze type", Location);
          auto Value =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Value)
            return Value.takeError();
          SsaValues[ResultName] = *Value;
          continue;
        }
        if (Opcode == "extractvalue" || Opcode == "insertvalue" ||
            Opcode == "extractelement" || Opcode == "insertelement" ||
            Opcode == "shufflevector") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a vector or aggregate type", Location);
          auto Aggregate =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Aggregate)
            return Aggregate.takeError();
          if (Opcode == "extractvalue") {
            Value Selected = *Aggregate;
            while (Cursor.consume(TokenKind::Comma)) {
              uint64_t Index = 0;
              if (Cursor.at(TokenKind::Integer)) {
                Cursor.spelling().getAsInteger(10, Index);
                Cursor.advance();
              } else {
                TypeSpec IndexType;
                if (!parseTypeSpec(Cursor, IndexType))
                  return errorAt("expected an extractvalue index", Location);
                auto Value = parseValue(Cursor, IndexType, SsaValues,
                                        MetaValues, Location);
                if (!Value || Value->Kind != ValueKind::Integer)
                  return errorAt("extractvalue index must be an integer",
                                 Location);
                Index = Value->Integer.getZExtValue();
              }
              if (Selected.Kind != ValueKind::Aggregate ||
                  Index >= Selected.Elements.size())
                return errorAt("extractvalue index out of range", Location);
              Selected = Selected.Elements[Index];
            }
            SsaValues[ResultName] = std::move(Selected);
            continue;
          }
          if (Opcode == "extractelement") {
            Cursor.consume(TokenKind::Comma);
            uint64_t Index = 0;
            if (Cursor.at(TokenKind::Integer)) {
              Cursor.spelling().getAsInteger(10, Index);
              Cursor.advance();
            } else {
              TypeSpec IndexType;
              if (parseTypeSpec(Cursor, IndexType)) {
                auto Value = parseValue(Cursor, IndexType, SsaValues,
                                        MetaValues, Location);
                if (Value && Value->Kind == ValueKind::Integer)
                  Index = Value->Integer.getZExtValue();
              }
            }
            if (Aggregate->Kind != ValueKind::Aggregate ||
                Index >= Aggregate->Elements.size())
              return errorAt("extract index out of range", Location);
            SsaValues[ResultName] = Aggregate->Elements[Index];
            continue;
          }
          if (Opcode == "shufflevector") {
            Cursor.consume(TokenKind::Comma);
            TypeSpec SecondType;
            parseTypeSpec(Cursor, SecondType);
            auto Second =
                parseValue(Cursor, SecondType, SsaValues, MetaValues, Location);
            if (!Second)
              return Second.takeError();
            Cursor.consume(TokenKind::Comma);
            TypeSpec MaskType;
            parseTypeSpec(Cursor, MaskType);
            auto Mask =
                parseValue(Cursor, MaskType, SsaValues, MetaValues, Location);
            if (!Mask)
              return Mask.takeError();
            std::vector<Value> Combined = Aggregate->Elements;
            Combined.insert(Combined.end(), Second->Elements.begin(),
                            Second->Elements.end());
            std::vector<Value> Result;
            for (const Value &Entry : Mask->Elements) {
              if (Entry.Kind != ValueKind::Integer)
                return errorAt("shuffle mask must contain integers", Location);
              uint64_t Index = Entry.Integer.getZExtValue();
              if (Entry.Integer.isAllOnes() || Index >= Combined.size())
                Result.push_back(Value::integer(llvm::APInt(1, 0)));
              else
                Result.push_back(Combined[Index]);
            }
            SsaValues[ResultName] = Value::aggregate(std::move(Result));
            continue;
          }
          Cursor.consume(TokenKind::Comma);
          TypeSpec ElementType;
          if (!parseTypeSpec(Cursor, ElementType))
            return errorAt("expected an inserted element type", Location);
          auto Element =
              parseValue(Cursor, ElementType, SsaValues, MetaValues, Location);
          if (!Element)
            return Element.takeError();
          std::vector<uint64_t> Path;
          while (Cursor.consume(TokenKind::Comma)) {
            uint64_t Index = 0;
            if (Cursor.at(TokenKind::Integer)) {
              Cursor.spelling().getAsInteger(10, Index);
              Cursor.advance();
            } else {
              TypeSpec IndexType;
              if (!parseTypeSpec(Cursor, IndexType))
                return errorAt("expected an insertvalue index", Location);
              auto Value = parseValue(Cursor, IndexType, SsaValues, MetaValues,
                                      Location);
              if (!Value || Value->Kind != ValueKind::Integer)
                return errorAt("insertvalue index must be an integer",
                               Location);
              Index = Value->Integer.getZExtValue();
            }
            Path.push_back(Index);
          }
          if (Path.empty())
            Path.push_back(0);
          if (Aggregate->Kind != ValueKind::Aggregate)
            return errorAt("insert requires an aggregate", Location);
          std::function<llvm::Expected<Value>(const Value &, size_t)> Insert =
              [&](const Value &Source, size_t Depth) -> llvm::Expected<Value> {
            if (Source.Kind != ValueKind::Aggregate)
              return errorAt("insertvalue path is not an aggregate", Location);
            std::vector<Value> Elements = Source.Elements;
            uint64_t Index = Path[Depth];
            while (Elements.size() <= Index)
              Elements.push_back(Value::integer(llvm::APInt(1, 0)));
            if (Depth + 1 == Path.size()) {
              Elements[Index] = *Element;
            } else {
              auto Nested = Insert(Elements[Index], Depth + 1);
              if (!Nested)
                return Nested.takeError();
              Elements[Index] = *Nested;
            }
            return Value::aggregate(std::move(Elements));
          };
          auto Inserted = Insert(*Aggregate, 0);
          if (!Inserted)
            return Inserted.takeError();
          SsaValues[ResultName] = *Inserted;
          continue;
        }

        llvm::StringRef Operation = Opcode;
        bool FlagNuw = false;
        bool FlagNsw = false;
        bool FlagExact = false;
        while (Cursor.at(TokenKind::Identifier) &&
               llvm::StringSwitch<bool>(Cursor.spelling())
                   .Cases({"nuw", "nsw", "exact", "nneg", "disjoint",
                           "samesign", "inbounds", "fast", "nnan", "ninf",
                           "nsz", "arcp", "contract", "afn", "reassoc"},
                          true)
                   .Default(false)) {
          if (Cursor.spelling() == "nuw")
            FlagNuw = true;
          else if (Cursor.spelling() == "nsw")
            FlagNsw = true;
          else if (Cursor.spelling() == "exact")
            FlagExact = true;
          Cursor.advance();
        }
        if (Operation == "fneg") {
          TypeSpec Type;
          if (!parseTypeSpec(Cursor, Type))
            return errorAt("expected a float type", Location);
          auto Operand =
              parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Operand)
            return Operand.takeError();
          if (Operand->Kind != ValueKind::Float)
            return errorAt("fneg requires a float", Location);
          llvm::APFloat Result = Operand->Float;
          Result.changeSign();
          SsaValues[ResultName] = Value::floating(std::move(Result));
          continue;
        }
        TypeSpec Type;
        if (!parseTypeSpec(Cursor, Type))
          return errorAt("expected an integer type in '" + Operation + "'",
                         Location);
        if (Operation == "fadd" || Operation == "fsub" || Operation == "fmul" ||
            Operation == "fdiv" || Operation == "frem") {
          auto Lhs = parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Lhs)
            return Lhs.takeError();
          Cursor.consume(TokenKind::Comma);
          auto Rhs = parseValue(Cursor, Type, SsaValues, MetaValues, Location);
          if (!Rhs)
            return Rhs.takeError();
          if (Lhs->Kind != ValueKind::Float || Rhs->Kind != ValueKind::Float)
            return errorAt("floating operation requires floats", Location);
          llvm::APFloat Value = Lhs->Float;
          llvm::APFloat::opStatus Status = llvm::APFloat::opOK;
          if (Operation == "fadd")
            Status = Value.add(Rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else if (Operation == "fsub")
            Status =
                Value.subtract(Rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else if (Operation == "fmul")
            Status =
                Value.multiply(Rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else if (Operation == "fdiv")
            Status =
                Value.divide(Rhs->Float, llvm::APFloat::rmNearestTiesToEven);
          else
            Status = Value.mod(Rhs->Float);
          (void)Status;
          SsaValues[ResultName] = Value::floating(std::move(Value));
          continue;
        }
        auto Lhs = parseValue(Cursor, Type, SsaValues, MetaValues, Location);
        if (!Lhs)
          return Lhs.takeError();
        if (Operation == "zext" || Operation == "sext" ||
            Operation == "trunc" || Operation == "bitcast" ||
            Operation == "fptrunc" || Operation == "fpext" ||
            Operation == "ptrtoint" || Operation == "ptrtoaddr" ||
            Operation == "inttoptr" || Operation == "addrspacecast") {
          TypeSpec Target = Type;
          if (Cursor.consumeKeyword("to")) {
            if (!parseTypeSpec(Cursor, Target))
              return errorAt("expected a cast target type", Location);
          }
          if (Lhs->Kind == ValueKind::Integer && Target.isInteger()) {
            llvm::APInt Result = Lhs->Integer;
            if (Operation == "zext" || Operation == "ptrtoint" ||
                Operation == "ptrtoaddr" || Operation == "inttoptr" ||
                Operation == "addrspacecast")
              Result = Result.zextOrTrunc(Target.Bits);
            else if (Operation == "sext")
              Result = Result.sext(Target.Bits);
            else if (Operation == "trunc")
              Result = Result.trunc(Target.Bits);
            else
              Result = Result.sextOrTrunc(Target.Bits);
            SsaValues[ResultName] = Value::integer(std::move(Result));
          } else if (Lhs->Kind == ValueKind::Float && Target.isFloat()) {
            llvm::APFloat Result = Lhs->Float;
            bool LosesInfo = false;
            Result.convert(floatSemantics(Target.Float),
                           llvm::APFloat::rmNearestTiesToEven, &LosesInfo);
            SsaValues[ResultName] = Value::floating(std::move(Result));
          } else if (Operation == "bitcast") {
            if (Lhs->Kind == ValueKind::Float && Target.isInteger()) {
              llvm::APInt Bits = Lhs->Float.bitcastToAPInt();
              SsaValues[ResultName] =
                  Value::integer(Bits.sextOrTrunc(Target.Bits));
            } else if (Lhs->Kind == ValueKind::Integer && Target.isFloat()) {
              llvm::APInt Bits = Lhs->Integer;
              unsigned Width = llvm::APFloat::semanticsSizeInBits(
                  floatSemantics(Target.Float));
              llvm::APFloat Value(floatSemantics(Target.Float),
                                  Bits.sextOrTrunc(Width));
              SsaValues[ResultName] = Value::floating(std::move(Value));
            } else {
              SsaValues[ResultName] = *Lhs;
            }
          } else {
            return errorAt("unsupported cast", Location);
          }
          continue;
        }
        if (Operation == "sitofp" || Operation == "uitofp") {
          TypeSpec Target = Type;
          if (Cursor.consumeKeyword("to"))
            parseTypeSpec(Cursor, Target);
          if (Lhs->Kind != ValueKind::Integer || !Target.isFloat())
            return errorAt("integer-to-float cast requires an integer",
                           Location);
          llvm::APFloat Value(floatSemantics(Target.Float));
          Value.convertFromAPInt(Lhs->Integer, Operation == "sitofp",
                                 llvm::APFloat::rmNearestTiesToEven);
          SsaValues[ResultName] = Value::floating(std::move(Value));
          continue;
        }
        if (Operation == "fptosi" || Operation == "fptoui") {
          TypeSpec Target = Type;
          if (Cursor.consumeKeyword("to"))
            parseTypeSpec(Cursor, Target);
          if (Lhs->Kind != ValueKind::Float || !Target.isInteger())
            return errorAt("float-to-integer cast requires a float", Location);
          llvm::APSInt Result(Target.Bits, Operation == "fptoui");
          bool Exact = false;
          Lhs->Float.convertToInteger(Result, llvm::APFloat::rmTowardZero,
                                      &Exact);
          SsaValues[ResultName] =
              Value::integer(llvm::APInt(Target.Bits, Result.getZExtValue()));
          continue;
        }
        Cursor.consume(TokenKind::Comma);
        auto Rhs = parseValue(Cursor, Type, SsaValues, MetaValues, Location);
        if (!Rhs)
          return Rhs.takeError();
        if (Lhs->Kind != ValueKind::Integer || Rhs->Kind != ValueKind::Integer)
          return errorAt("integer operation requires integers", Location);
        unsigned Width = Type.Bits ? Type.Bits : 64;
        llvm::APInt Result(Width, 0);
        if (Operation == "add") {
          bool Overflow = false;
          Result = Lhs->Integer.sadd_ov(Rhs->Integer, Overflow);
          if (FlagNuw)
            Overflow = Overflow || Result.ult(Lhs->Integer);
          if (Overflow)
            return errorAt("signed overflow under nuw/nsw", Location);
          if (FlagNsw && Overflow)
            return errorAt("signed overflow under nsw", Location);
        } else if (Operation == "sub") {
          bool Overflow = false;
          Result = Lhs->Integer.ssub_ov(Rhs->Integer, Overflow);
          if (FlagNuw)
            Overflow = Overflow || Lhs->Integer.ult(Rhs->Integer);
          if (Overflow)
            return errorAt("signed overflow under nuw/nsw", Location);
        } else if (Operation == "mul") {
          bool Overflow = false;
          Result = Lhs->Integer.smul_ov(Rhs->Integer, Overflow);
          if (FlagNuw)
            Overflow = Overflow || (Rhs->Integer != 0 &&
                                    Result.udiv(Rhs->Integer) != Lhs->Integer);
          if (FlagNsw && Overflow)
            return errorAt("signed overflow under nsw", Location);
          if (FlagNuw && Overflow)
            return errorAt("unsigned overflow under nuw", Location);
        } else if (Operation == "udiv")
          Result = Rhs->Integer.isZero() ? llvm::APInt(Width, 0)
                                         : Lhs->Integer.udiv(Rhs->Integer);
        else if (Operation == "sdiv")
          Result = Rhs->Integer.isZero() ? llvm::APInt(Width, 0)
                                         : Lhs->Integer.sdiv(Rhs->Integer);
        else if (Operation == "urem")
          Result = Rhs->Integer.isZero() ? llvm::APInt(Width, 0)
                                         : Lhs->Integer.urem(Rhs->Integer);
        else if (Operation == "srem")
          Result = Rhs->Integer.isZero() ? llvm::APInt(Width, 0)
                                         : Lhs->Integer.srem(Rhs->Integer);
        else if (Operation == "shl") {
          Result = Lhs->Integer.shl(
              Rhs->Integer.getLimitedValue(Width ? Width - 1 : 0));
          if (FlagNuw && Result.lshr(Rhs->Integer.getLimitedValue(
                             Width ? Width - 1 : 0)) != Lhs->Integer)
            return errorAt("shift overflow under nuw", Location);
          if (FlagNsw) {
            llvm::APInt Restored = Result.ashr(
                Rhs->Integer.getLimitedValue(Width ? Width - 1 : 0));
            if (Restored != Lhs->Integer)
              return errorAt("shift overflow under nsw", Location);
          }
        } else if (Operation == "lshr")
          Result = Lhs->Integer.lshr(
              Rhs->Integer.getLimitedValue(Width ? Width - 1 : 0));
        else if (Operation == "ashr")
          Result = Lhs->Integer.ashr(
              Rhs->Integer.getLimitedValue(Width ? Width - 1 : 0));
        else if (Operation == "and")
          Result = Lhs->Integer & Rhs->Integer;
        else if (Operation == "or")
          Result = Lhs->Integer | Rhs->Integer;
        else if (Operation == "xor")
          Result = Lhs->Integer ^ Rhs->Integer;
        else
          return errorAt("unsupported compile-time instruction '" + Operation +
                             "'",
                         Location);
        if ((Operation == "udiv" || Operation == "sdiv" ||
             Operation == "urem" || Operation == "srem") &&
            Rhs->Integer.isZero())
          return errorAt("division by zero in a compile-time function",
                         Location);
        if (FlagExact && (Operation == "udiv" || Operation == "sdiv" ||
                          Operation == "urem" || Operation == "srem")) {
          llvm::APInt Remainder = Operation == "udiv" || Operation == "urem"
                                      ? Lhs->Integer.urem(Rhs->Integer)
                                      : Lhs->Integer.srem(Rhs->Integer);
          if (!Remainder.isZero())
            return errorAt("inexact division under exact", Location);
        }
        SsaValues[ResultName] = Value::integer(std::move(Result));
      }
      if (Returned) {
        if (!Branched)
          return ImplicitResult;
        Predecessor = NextPredecessor;
        BlockIndex = NextBlock;
        continue;
      }
      if (Definition.AccumulateQuoteStatements && HasImplicitResult)
        return ImplicitResult;
      return error("compile-time function '" + Definition.Name +
                   "' fell off the end of block '" + Block.Label + "'");
    }
    return error("compile-time function '" + Definition.Name +
                 "' exceeded the evaluation step limit");
  }

  uint64_t NextAddress = 1;
  llvm::DenseMap<uint64_t, Value> Memory;

  llvm::Expected<Value> execute(const FunctionDefinition &Definition,
                                llvm::ArrayRef<Value> Arguments) {
    auto Result = executeBody(Definition, Arguments);
    if (!Result)
      return Result;
    Value OutputValue = std::move(*Result);
    if (Definition.ReturnKind == ValueKind::Void)
      return OutputValue;
    if (Definition.ReturnKind == ValueKind::Code &&
        OutputValue.Kind != ValueKind::Code)
      return error("compile-time function '" + Definition.Name +
                   "' must return code");
    if (Definition.ReturnKind == ValueKind::Integer &&
        OutputValue.Kind != ValueKind::Integer)
      return error("compile-time function '" + Definition.Name +
                   "' must return an integer");
    if (Definition.ReturnKind == ValueKind::Float &&
        OutputValue.Kind != ValueKind::Float)
      return error("compile-time function '" + Definition.Name +
                   "' must return a floating-point value");
    if (Definition.ReturnKind == ValueKind::Integer &&
        Definition.ReturnBits != 0 &&
        OutputValue.Integer.getBitWidth() != Definition.ReturnBits)
      OutputValue.Integer =
          OutputValue.Integer.sextOrTrunc(Definition.ReturnBits);
    return OutputValue;
  }
};

Engine::Engine(Runtime &Runtime, DiagnosticEngine &Diagnostics)
    : P(std::make_unique<Impl>(Runtime, Diagnostics)) {}

Engine::~Engine() = default;

llvm::Expected<Value> Engine::execute(const FunctionDefinition &Definition,
                                      llvm::ArrayRef<Value> Arguments) {
  JITExecutor Executor(P->RuntimeRef, P->Diagnostics);
  return Executor.execute(Definition, Arguments);
}

llvm::Expected<llvm::SmallVector<Parameter, 0>>
parseParameters(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End,
                bool MacroStyle) {
  llvm::SmallVector<Parameter, 0> Parameters;
  if (!Begin.isValid() || !End.isValid() ||
      Begin.getRawEncoding() > End.getRawEncoding())
    return Parameters;
  TokenCursor Cursor(Tokens, Begin, End);
  while (!Cursor.atEnd()) {
    Parameter Parameter;
    if (MacroStyle) {
      if (Cursor.at(TokenKind::MetaName)) {
        Parameter.Name = Cursor.spelling().drop_front().str();
        Cursor.advance();
      } else if (Cursor.atKeyword("type") || Cursor.atKeyword("symbol") ||
                 Cursor.atKeyword("value") || Cursor.atKeyword("code")) {
        // Accept the `<kind> $name` spelling for symmetry.
        llvm::StringRef Kind = Cursor.spelling();
        Cursor.advance();
        if (Cursor.at(TokenKind::MetaName)) {
          Parameter.Name = Cursor.spelling().drop_front().str();
          Cursor.advance();
        }
        if (Kind == "type")
          Parameter.ParamKind = Parameter::Kind::Type;
        else if (Kind == "symbol")
          Parameter.ParamKind = Parameter::Kind::Symbol;
        else if (Kind == "value")
          Parameter.ParamKind = Parameter::Kind::Value;
        else
          Parameter.ParamKind = Parameter::Kind::Code;
      }
      if (!Cursor.consume(TokenKind::Colon)) {
        if (Parameter.Name.empty())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "macro parameter requires a name");
        // A bare `$name` parameter is code, as documented.
        std::string Name = Parameter.Name;
        Parameters.push_back(std::move(Parameter));
        if (Cursor.consume(TokenKind::Comma))
          continue;
        if (!Cursor.atEnd())
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "unexpected token after macro parameter '$" + Name + "'");
        break;
      }
      llvm::StringRef Kind = Cursor.spelling();
      Cursor.advance();
      if (Kind == "type")
        Parameter.ParamKind = Parameter::Kind::Type;
      else if (Kind == "symbol")
        Parameter.ParamKind = Parameter::Kind::Symbol;
      else if (Kind == "value")
        Parameter.ParamKind = Parameter::Kind::Value;
      else if (Kind == "code")
        Parameter.ParamKind = Parameter::Kind::Code;
      else if (Kind == "list")
        Parameter.ParamKind = Parameter::Kind::List;
      else if (Kind == "integer") {
        Parameter.ParamKind = Parameter::Kind::Integer;
        Parameter.Bits = 64;
      } else if (Kind.starts_with("i") && Kind.size() > 1 &&
                 llvm::all_of(Kind.drop_front(),
                              [](char C) { return C >= '0' && C <= '9'; })) {
        unsigned Bits = 0;
        if (Kind.drop_front().getAsInteger(10, Bits)) {
          Parameter.ParamKind = Parameter::Kind::Integer;
          Parameter.Bits = 64;
        } else {
          Parameter.ParamKind = Parameter::Kind::Integer;
          Parameter.Bits = Bits;
        }
      } else if (Kind == "float" || Kind == "double" || Kind == "half" ||
                 Kind == "bfloat" || Kind == "fp128" || Kind == "x86_fp80" ||
                 Kind == "ppc_fp128") {
        Parameter.ParamKind = Parameter::Kind::Float;
        if (Kind == "half" || Kind == "bfloat")
          Parameter.Bits = 16;
        else if (Kind == "float")
          Parameter.Bits = 32;
        else if (Kind == "x86_fp80")
          Parameter.Bits = 80;
        else if (Kind == "fp128" || Kind == "ppc_fp128")
          Parameter.Bits = 128;
        else
          Parameter.Bits = 64;
      } else if (Kind == "str" || Kind == "string")
        Parameter.ParamKind = Parameter::Kind::String;
      else
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "unknown macro parameter kind '" +
                                           Kind.str() + "'");
      if (Parameter.Name.empty())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "macro parameter requires a name");
      std::string Name = Parameter.Name;
      Parameters.push_back(std::move(Parameter));
      if (Cursor.consume(TokenKind::Comma))
        continue;
      if (!Cursor.atEnd())
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "unexpected token after macro parameter '$" + Name + "'");
      break;
    }

    TypeSpec Type;
    if (!parseTypeSpec(Cursor, Type)) {
      Cursor.advance();
      if (!Cursor.consume(TokenKind::Comma))
        break;
      continue;
    }
    if (Cursor.at(TokenKind::LocalName)) {
      Parameter.ParamKind = Parameter::Kind::SSAContainer;
      Parameter.Name = Cursor.spelling().drop_front().str();
      Parameter.Bits = Type.Bits;
      Cursor.advance();
    } else if (Cursor.at(TokenKind::MetaName)) {
      Parameter.Name = Cursor.spelling().drop_front().str();
      if (Type.isInteger()) {
        Parameter.ParamKind = Parameter::Kind::Integer;
        Parameter.Bits = Type.Bits;
      } else if (Type.isFloat()) {
        Parameter.ParamKind = Parameter::Kind::Float;
      } else if (Type.TypeKind == TypeSpec::Kind::String ||
                 Type.Spelling == "string") {
        Parameter.ParamKind = Parameter::Kind::String;
      } else if (Type.TypeKind == TypeSpec::Kind::List) {
        Parameter.ParamKind = Parameter::Kind::List;
      } else if (Type.isMeta()) {
        switch (Type.Meta) {
        case ValueKind::Type:
          Parameter.ParamKind = Parameter::Kind::Type;
          break;
        case ValueKind::Symbol:
          Parameter.ParamKind = Parameter::Kind::Symbol;
          break;
        case ValueKind::Code:
          Parameter.ParamKind = Parameter::Kind::Code;
          break;
        case ValueKind::Value:
          Parameter.ParamKind = Parameter::Kind::Value;
          break;
        default:
          Parameter.ParamKind = Parameter::Kind::Handle;
          Parameter.HandleKind = Type.Meta;
          break;
        }
      } else if (Type.isAggregate()) {
        Parameter.ParamKind = Parameter::Kind::List;
      } else {
        Parameter.ParamKind = Parameter::Kind::Value;
      }
      Cursor.advance();
    } else {
      Cursor.advance();
    }
    std::string Name = Parameter.Name;
    Parameters.push_back(std::move(Parameter));
    if (Cursor.consume(TokenKind::Comma))
      continue;
    if (!Cursor.atEnd())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unexpected token after parameter '" +
                                         Name + "'");
    break;
  }
  return Parameters;
}

} // namespace pllvm::meta
