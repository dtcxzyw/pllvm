// SPDX-License-Identifier: Apache-2.0
#include "JITExecutorInternal.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/ErrorHandling.h"

#include <optional>
#include <utility>

namespace pllvm::meta {

static const llvm::fltSemantics &floatSemanticsForKind(unsigned Kind) {
  switch (static_cast<FloatKind>(Kind)) {
  case FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  case FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  llvm_unreachable("unknown meta floating-point kind");
}

void skipBalanced(TokenCursor &Cursor, TokenKind Open, TokenKind Close) {
  if (!Cursor.at(Open))
    return;
  unsigned Depth = 0;
  do {
    if (Cursor.at(Open))
      ++Depth;
    else if (Cursor.at(Close)) {
      --Depth;
      if (Depth == 0) {
        Cursor.advance();
        return;
      }
    }
    Cursor.advance();
  } while (!Cursor.atEnd());
}

void skipType(TokenCursor &Cursor) {
  if (Cursor.at(TokenKind::LBrace)) {
    skipBalanced(Cursor, TokenKind::LBrace, TokenKind::RBrace);
    return;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    skipBalanced(Cursor, TokenKind::LBracket, TokenKind::RBracket);
    return;
  }
  if (!Cursor.at(TokenKind::Identifier))
    return;
  Cursor.advance();
  if (Cursor.at(TokenKind::Less))
    skipBalanced(Cursor, TokenKind::Less, TokenKind::Greater);
  if (Cursor.at(TokenKind::LParen))
    skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
}

/// Consumes an optional scalar type token and reports its integer width and
/// floating-point kind. The type is consumed even when it is neither.
void readScalarType(TokenCursor &Cursor, unsigned &IntegerBits,
                    unsigned &FloatType) {
  IntegerBits = 0;
  FloatType = static_cast<unsigned>(FloatKind::Double);
  if (!Cursor.at(TokenKind::Identifier))
    return;
  llvm::StringRef Name = Cursor.spelling();
  (void)integerTypeBits(Name, IntegerBits);
  (void)floatKindForName(Name, FloatType);
  skipType(Cursor);
}

static semir::FloatKind semirFloatKind(unsigned Kind) {
  switch (static_cast<FloatKind>(Kind)) {
  case FloatKind::Half:
    return semir::FloatKind::Half;
  case FloatKind::BFloat:
    return semir::FloatKind::BFloat;
  case FloatKind::Float:
    return semir::FloatKind::Float;
  case FloatKind::Double:
    return semir::FloatKind::Double;
  case FloatKind::X86_FP80:
    return semir::FloatKind::X86_FP80;
  case FloatKind::FP128:
    return semir::FloatKind::FP128;
  case FloatKind::PPC_FP128:
    return semir::FloatKind::PPC_FP128;
  }
  llvm_unreachable("unknown meta floating-point kind");
}

/// Parses a type spelling into the layout description shared with the
/// interpreter.
bool parseMetaType(TokenCursor &Cursor, MetaType &Type) {
  Type = MetaType();
  if (Cursor.atEnd())
    return false;
  if (Cursor.atKeyword("void")) {
    Type.Kind = MetaType::Kind::Void;
    Cursor.advance();
    return true;
  }
  if (Cursor.atKeyword("ptr")) {
    Type.Kind = MetaType::Kind::Pointer;
    Cursor.advance();
    if (Cursor.consumeKeyword("addrspace")) {
      Cursor.consume(TokenKind::LParen);
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t AddressSpace = 0;
        Cursor.spelling().getAsInteger(10, AddressSpace);
        Type.AddressSpace = static_cast<unsigned>(AddressSpace);
        Cursor.advance();
      }
      Cursor.consume(TokenKind::RParen);
    }
    return true;
  }
  if (Cursor.at(TokenKind::LBrace)) {
    Type.Kind = MetaType::Kind::Aggregate;
    Type.Complete = true;
    Cursor.advance();
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      MetaType Element;
      if (!parseMetaType(Cursor, Element))
        break;
      Type.Elements.push_back(std::move(Element));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBrace);
    return true;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Type.Kind = MetaType::Kind::Aggregate;
    Type.Complete = true;
    Type.IsArray = true;
    Cursor.advance();
    if (Cursor.at(TokenKind::Integer)) {
      Cursor.spelling().getAsInteger(10, Type.ArrayCount);
      Cursor.advance();
    }
    (void)Cursor.consumeKeyword("x");
    MetaType Element;
    if (parseMetaType(Cursor, Element))
      Type.Elements.push_back(std::move(Element));
    else
      Type.Complete = false;
    Cursor.consume(TokenKind::RBracket);
    return true;
  }
  if (Cursor.at(TokenKind::Less)) {
    Type.Kind = MetaType::Kind::Aggregate;
    if (Cursor.peek(1).Kind == TokenKind::LBrace) {
      Type.Complete = true;
      Type.Packed = true;
      Cursor.advance(2);
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
        MetaType Element;
        if (!parseMetaType(Cursor, Element))
          break;
        Type.Elements.push_back(std::move(Element));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBrace);
      Cursor.consume(TokenKind::Greater);
      return true;
    }
    if (Cursor.peek(1).Kind == TokenKind::Integer) {
      Type.Complete = true;
      Type.IsVector = true;
      Cursor.advance();
      Cursor.spelling().getAsInteger(10, Type.ArrayCount);
      Cursor.advance();
      (void)Cursor.consumeKeyword("x");
      MetaType Element;
      if (parseMetaType(Cursor, Element))
        Type.Elements.push_back(std::move(Element));
      else
        Type.Complete = false;
      Cursor.consume(TokenKind::Greater);
      return true;
    }
    skipBalanced(Cursor, TokenKind::Less, TokenKind::Greater);
    return true;
  }
  if (Cursor.at(TokenKind::LocalName)) {
    Type.Kind = MetaType::Kind::Aggregate;
    Cursor.advance();
    return true;
  }
  if (!Cursor.at(TokenKind::Identifier))
    return false;
  unsigned FloatType = static_cast<unsigned>(FloatKind::Double);
  if (integerTypeBits(Cursor.spelling(), Type.Bits)) {
    Type.Kind = MetaType::Kind::Integer;
    Cursor.advance();
    return true;
  }
  if (floatKindForName(Cursor.spelling(), FloatType)) {
    Type.Kind = MetaType::Kind::Float;
    Type.FloatKind = semirFloatKind(FloatType);
    Type.Bits =
        llvm::APFloat::semanticsSizeInBits(floatSemanticsForKind(FloatType));
    Cursor.advance();
    return true;
  }
  Type.Kind = MetaType::Kind::Aggregate;
  Cursor.advance();
  if (Cursor.at(TokenKind::LParen))
    skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
  return true;
}

/// Reads a constant integer index, which structure getelementptr requires.
bool readConstantIndex(TokenCursor &Cursor, uint64_t &Value) {
  if (!Cursor.at(TokenKind::Integer))
    return false;
  llvm::APInt Integer;
  if (!parseIntegerLiteral(Cursor.spelling(), 64, Integer))
    return false;
  Cursor.advance();
  Value = Integer.getZExtValue();
  return true;
}

static void tokenText(const TokenizedBuffer &Tokens, TokenIndex Begin,
                      TokenIndex End, llvm::SmallVectorImpl<char> &Text) {
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    if (!Text.empty())
      Text.push_back(' ');
    llvm::StringRef Spelling = Tokens.getSpelling(TokenIndex(I));
    Text.append(Spelling.begin(), Spelling.end());
  }
}

builder::Handle Compiler::builderType(const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Void:
    return Builder.voidType();
  case MetaType::Kind::Integer:
    return Builder.integerType(Type.Bits ? Type.Bits : 64);
  case MetaType::Kind::Float:
    return Builder.floatType(static_cast<unsigned>(Type.FloatKind));
  case MetaType::Kind::Pointer:
    return Builder.pointerType(Type.AddressSpace);
  case MetaType::Kind::Aggregate: {
    if (!Type.Complete || Type.Elements.empty())
      return builder::InvalidHandle;
    if (Type.IsArray) {
      builder::Handle Element = builderType(Type.Elements.front());
      return Element == builder::InvalidHandle
                 ? builder::InvalidHandle
                 : Builder.arrayType(Element, Type.ArrayCount);
    }
    if (Type.IsVector) {
      builder::Handle Element = builderType(Type.Elements.front());
      return Element == builder::InvalidHandle
                 ? builder::InvalidHandle
                 : Builder.vectorType(Element, Type.ArrayCount);
    }
    llvm::SmallVector<builder::Handle, 4> Fields;
    for (const MetaType &Element : Type.Elements) {
      builder::Handle Field = builderType(Element);
      if (Field == builder::InvalidHandle)
        return builder::InvalidHandle;
      Fields.push_back(Field);
    }
    return Builder.structType(Fields, Type.Packed);
  }
  }
  llvm_unreachable("unknown meta type kind");
}

std::optional<builder::Handle> Compiler::typeHandle(TokenCursor &Cursor) {
  MetaType Type;
  if (!parseMetaType(Cursor, Type))
    return std::nullopt;
  builder::Handle Handle = builderType(Type);
  if (Handle == builder::InvalidHandle)
    return std::nullopt;
  return Handle;
}

bool Compiler::parseVectorType(TokenCursor &Cursor, uint64_t &Count,
                               bool &IsFloat, unsigned &Bits) {
  if (!Cursor.at(TokenKind::Less) || Cursor.peek(1).Kind != TokenKind::Integer)
    return false;
  TokenCursor Probe = Cursor;
  Probe.advance();
  uint64_t ElementCount = 0;
  if (Probe.spelling().getAsInteger(10, ElementCount))
    return false;
  Probe.advance();
  if (!Probe.consumeKeyword("x"))
    return false;
  if (!Probe.at(TokenKind::Identifier))
    return false;
  llvm::StringRef Element = Probe.spelling();
  Probe.advance();
  unsigned Width = 64;
  bool Floats = Element == "float" || Element == "double" ||
                Element == "half" || Element == "bfloat" ||
                Element == "x86_fp80" || Element == "fp128" ||
                Element == "ppc_fp128";
  if (Element.starts_with("i")) {
    uint64_t Parsed = 0;
    if (!Element.drop_front().getAsInteger(10, Parsed))
      Width = static_cast<unsigned>(Parsed);
  }
  if (!Probe.consume(TokenKind::Greater))
    return false;
  Cursor = Probe;
  Count = ElementCount;
  IsFloat = Floats;
  Bits = Width;
  return true;
}

std::optional<builder::Handle> Compiler::operand(TokenCursor &Cursor,
                                                 unsigned IntegerBits,
                                                 unsigned FloatType) {
  bool Negative = Cursor.at(TokenKind::Minus);
  if (Negative)
    Cursor.advance();
  if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName)) {
    llvm::StringRef Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    auto Found = Values.find(Name);
    if (Found == Values.end())
      return std::nullopt;
    return Found->second;
  }
  if (Cursor.at(TokenKind::Integer)) {
    llvm::APInt Integer;
    if (!parseIntegerLiteral(Cursor.spelling(), IntegerBits, Integer))
      return std::nullopt;
    Cursor.advance();
    if (Negative)
      Integer = -Integer;
    return Emitter->boxConstant(Value::integer(std::move(Integer)));
  }
  if (Cursor.at(TokenKind::Float)) {
    llvm::StringRef Spelling = Cursor.spelling();
    Cursor.advance();
    llvm::APFloat Floating(llvm::APFloat::IEEEdouble());
    if (Spelling.starts_with("f0x") || Spelling.starts_with("f0X")) {
      llvm::StringRef Digits = Spelling.drop_front(3);
      const llvm::fltSemantics &Semantics = floatSemanticsForKind(FloatType);
      unsigned Width = llvm::APFloat::semanticsSizeInBits(Semantics);
      if (Digits.size() * 4 != Width ||
          !llvm::all_of(Digits, [](char C) { return llvm::isHexDigit(C); }))
        return std::nullopt;
      llvm::APFloat Pattern(Semantics, llvm::APInt(Width, Digits, 16));
      bool LosesInfo = false;
      Pattern.convert(llvm::APFloat::IEEEdouble(),
                      llvm::APFloat::rmNearestTiesToEven, &LosesInfo);
      Floating = Pattern;
    } else {
      double Value = 0.0;
      if (Spelling.getAsDouble(Value))
        return std::nullopt;
      Floating = llvm::APFloat(Value);
    }
    if (Negative)
      Floating.changeSign();
    return Emitter->boxConstant(Value::floating(std::move(Floating)));
  }
  if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
    llvm::StringRef Text = Cursor.spelling();
    if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
      Text = Text.slice(1, Text.size() - 1);
    Cursor.advance();
    return Emitter->boxConstant(Value::text(ValueKind::String, Text.str()));
  }
  if (Cursor.atKeyword("true")) {
    Cursor.advance();
    return Emitter->boxConstant(Value::integer(llvm::APInt(1, 1)));
  }
  if (Cursor.atKeyword("false")) {
    Cursor.advance();
    return Emitter->boxConstant(Value::integer(llvm::APInt(1, 0)));
  }
  if (Cursor.atKeyword("null")) {
    Cursor.advance();
    Value NullValue;
    NullValue.Kind = ValueKind::Null;
    return Emitter->boxConstant(std::move(NullValue));
  }
  if (Cursor.atKeyword("zeroinitializer") || Cursor.atKeyword("undef") ||
      Cursor.atKeyword("poison")) {
    Cursor.advance();
    return Emitter->boxConstant(Value::integer(llvm::APInt(64, 0)));
  }
  if (Cursor.atKeyword("blockaddress") &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    TokenCursor Probe = Cursor;
    Probe.advance(2);
    if (!Probe.at(TokenKind::GlobalName))
      return std::nullopt;
    llvm::StringRef Function = stripSigil(Probe.spelling());
    Probe.advance();
    if (!Probe.consume(TokenKind::Comma) || !Probe.at(TokenKind::LocalName))
      return std::nullopt;
    llvm::StringRef Label = stripSigil(Probe.spelling());
    Probe.advance();
    if (!Probe.consume(TokenKind::RParen))
      return std::nullopt;
    if (!CurrentDefinition || Function != CurrentDefinition->Name) {
      CompileError = "blockaddress must name the enclosing meta function";
      return std::nullopt;
    }
    auto Found = BlockIndices.find(Label);
    if (Found == BlockIndices.end()) {
      CompileError =
          "blockaddress names an unknown block '" + Label.str() + "'";
      return std::nullopt;
    }
    Cursor = Probe;
    return Emitter->boxConstant(Value::integer(llvm::APInt(64, Found->second)));
  }
  if (Cursor.atKeyword("type")) {
    Cursor.advance();
    TokenIndex Begin = Cursor.getIndex();
    skipType(Cursor);
    TokenIndex End = Cursor.previousIndex();
    if (Begin.getRawEncoding() > End.getRawEncoding())
      return std::nullopt;
    llvm::SmallString<64> Text;
    tokenText(Cursor.getTokens(), Begin, End, Text);
    return Emitter->emitType(Current, Text, Begin);
  }
  if (Cursor.atKeyword("symbol")) {
    Cursor.advance();
    if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName)) {
      llvm::StringRef Text = stripSigil(Cursor.spelling());
      Cursor.advance();
      return Emitter->boxConstant(Value::text(ValueKind::Symbol, Text.str()));
    }
    if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
      llvm::StringRef Text = Cursor.spelling();
      if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
        Text = Text.slice(1, Text.size() - 1);
      Cursor.advance();
      return Emitter->boxConstant(Value::text(ValueKind::Symbol, Text.str()));
    }
    return std::nullopt;
  }
  if (Cursor.at(TokenKind::GlobalName)) {
    llvm::StringRef Name = stripSigil(Cursor.spelling());
    TokenIndex Location = Cursor.getIndex();
    Cursor.advance();
    if (Cursor.at(TokenKind::LParen)) {
      Cursor.advance();
      llvm::SmallVector<builder::Handle, 4> Arguments;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        auto Argument = operand(Cursor);
        if (!Argument)
          return std::nullopt;
        Arguments.push_back(*Argument);
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      if (!Cursor.consume(TokenKind::RParen))
        return std::nullopt;
      return Emitter->emitRuntimeCall(Current, Name, Arguments, Location);
    }
    return Emitter->boxConstant(Value::text(ValueKind::Symbol, Name.str()));
  }
  if (Cursor.at(TokenKind::Less)) {
    uint64_t Count = 0;
    bool IsFloat = false;
    unsigned Bits = 64;
    if (parseVectorType(Cursor, Count, IsFloat, Bits)) {
      if (Cursor.consumeKeyword("zeroinitializer"))
        return Emitter->zeroVector(Count, IsFloat, Bits);
      if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName))
        return operand(Cursor);
    }
    if (Cursor.consume(TokenKind::Less)) {
      llvm::SmallVector<builder::Handle, 4> Elements;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::Greater)) {
        auto Element = operand(Cursor);
        if (!Element)
          return std::nullopt;
        Elements.push_back(*Element);
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      if (!Cursor.consume(TokenKind::Greater))
        return std::nullopt;
      return Emitter->emitList(Current, Elements);
    }
    return std::nullopt;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Cursor.advance();
    llvm::SmallVector<builder::Handle, 4> Elements;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
      auto Element = operand(Cursor);
      if (!Element)
        return std::nullopt;
      Elements.push_back(*Element);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    if (!Cursor.consume(TokenKind::RBracket))
      return std::nullopt;
    return Emitter->emitList(Current, Elements);
  }
  if (Cursor.at(TokenKind::LBrace)) {
    Cursor.advance();
    llvm::SmallVector<builder::Handle, 4> Elements;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      auto Element = operand(Cursor);
      if (!Element)
        return std::nullopt;
      Elements.push_back(*Element);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    if (!Cursor.consume(TokenKind::RBrace))
      return std::nullopt;
    return Emitter->emitList(Current, Elements);
  }
  if (Cursor.at(TokenKind::Identifier)) {
    llvm::StringRef Name = Cursor.spelling();
    bool Predicate = Name == "cfg" || Name == "llvm_version" ||
                     Name == "target_arch" || Name == "target_os" ||
                     Name == "target_env" || Name == "target_pointer_width" ||
                     Name == "target_feature" || Name == "feature";
    if (Predicate) {
      TokenIndex Begin = Cursor.getIndex();
      unsigned Depth = 0;
      while (!Cursor.atEnd()) {
        TokenKind Kind = Cursor.peek().Kind;
        if (Kind == TokenKind::LParen)
          ++Depth;
        else if (Kind == TokenKind::RParen) {
          if (Depth == 0)
            break;
          --Depth;
        } else if (Depth == 0 &&
                   (Kind == TokenKind::Comma || Kind == TokenKind::RBrace)) {
          break;
        }
        Cursor.advance();
      }
      TokenIndex End = Cursor.previousIndex();
      llvm::SmallString<64> Text;
      tokenText(Cursor.getTokens(), Begin, End, Text);
      auto Result = RuntimeRef.evaluatePredicate(Text, Begin);
      if (!Result)
        return std::nullopt;
      return Emitter->boxConstant(*Result);
    }
    TokenIndex TypeBegin = Cursor.getIndex();
    unsigned LiteralBits = 0;
    unsigned LiteralFloat = static_cast<unsigned>(FloatKind::Double);
    (void)integerTypeBits(Name, LiteralBits);
    (void)floatKindForName(Name, LiteralFloat);
    skipType(Cursor);
    TokenKind Next = Cursor.peek().Kind;
    bool BareType = Next == TokenKind::Comma || Next == TokenKind::RParen ||
                    Next == TokenKind::RBracket || Next == TokenKind::RBrace ||
                    Cursor.atEnd();
    if (BareType) {
      llvm::SmallString<64> Text;
      tokenText(Cursor.getTokens(), TypeBegin, Cursor.previousIndex(), Text);
      return Emitter->emitType(Current, Text, TypeBegin);
    }
    return operand(Cursor, LiteralBits, LiteralFloat);
  }
  return std::nullopt;
}

} // namespace pllvm::meta
