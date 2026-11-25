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

Engine::Engine(Runtime &Runtime, DiagnosticEngine &Diagnostics)
    : RuntimeRef(Runtime), Diagnostics(Diagnostics) {}

Engine::~Engine() = default;

llvm::Expected<Value> Engine::execute(const FunctionDefinition &Definition,
                                      llvm::ArrayRef<Value> Arguments) {
  JITExecutor Executor(RuntimeRef, Diagnostics);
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
