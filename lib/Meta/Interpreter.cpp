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

#include <algorithm>
#include <optional>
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
  /// True when the element layout is known, i.e. the type was spelled as an
  /// explicit aggregate rather than a named type.
  bool Complete = false;
  bool Packed = false;
  uint64_t ArrayCount = 0;
  std::vector<TypeInfo> Elements;

  bool isInteger() const { return Kind == Kind::Integer; }
  bool isFloat() const { return Kind == Kind::Float; }
  bool isVoid() const { return Kind == Kind::Void; }
  bool isAggregate() const { return Kind == Kind::Aggregate; }
};

} // namespace

static uint64_t alignTo(uint64_t Value, uint64_t Alignment) {
  return (Value + Alignment - 1) / Alignment * Alignment;
}

static std::optional<uint64_t> typeAlign(const TypeInfo &Type) {
  switch (Type.Kind) {
  case TypeInfo::Kind::Void:
    return 1;
  case TypeInfo::Kind::Integer: {
    uint64_t Size = (Type.Bits + 7) / 8;
    uint64_t Alignment = 1;
    while (Alignment < Size)
      Alignment <<= 1;
    return Alignment;
  }
  case TypeInfo::Kind::Float:
    switch (Type.FloatKind) {
    case semir::FloatKind::Half:
    case semir::FloatKind::BFloat:
      return 2;
    case semir::FloatKind::Float:
      return 4;
    case semir::FloatKind::Double:
      return 8;
    case semir::FloatKind::X86_FP80:
    case semir::FloatKind::FP128:
    case semir::FloatKind::PPC_FP128:
      return 16;
    }
    return std::nullopt;
  case TypeInfo::Kind::Aggregate:
    if (!Type.Complete)
      return std::nullopt;
    if (Type.Packed)
      return 1;
    if (Type.ArrayCount != 0 && Type.Elements.size() == 1)
      return typeAlign(Type.Elements[0]);
    {
      uint64_t Alignment = 1;
      for (const TypeInfo &Element : Type.Elements) {
        auto ElementAlign = typeAlign(Element);
        if (!ElementAlign)
          return std::nullopt;
        Alignment = std::max(Alignment, *ElementAlign);
      }
      return Alignment;
    }
  }
  return std::nullopt;
}

static std::optional<uint64_t> typeSize(const TypeInfo &Type) {
  switch (Type.Kind) {
  case TypeInfo::Kind::Void:
    return 0;
  case TypeInfo::Kind::Integer:
    return (Type.Bits + 7) / 8;
  case TypeInfo::Kind::Float:
    switch (Type.FloatKind) {
    case semir::FloatKind::Half:
    case semir::FloatKind::BFloat:
      return 2;
    case semir::FloatKind::Float:
      return 4;
    case semir::FloatKind::Double:
      return 8;
    case semir::FloatKind::X86_FP80:
    case semir::FloatKind::FP128:
    case semir::FloatKind::PPC_FP128:
      return 16;
    }
    return std::nullopt;
  case TypeInfo::Kind::Aggregate:
    if (!Type.Complete)
      return std::nullopt;
    if (Type.ArrayCount != 0 && Type.Elements.size() == 1) {
      auto ElementSize = typeSize(Type.Elements[0]);
      auto ElementAlign = typeAlign(Type.Elements[0]);
      if (!ElementSize || !ElementAlign)
        return std::nullopt;
      return Type.ArrayCount * alignTo(*ElementSize, *ElementAlign);
    }
    {
      uint64_t Size = 0;
      for (const TypeInfo &Element : Type.Elements) {
        auto ElementSize = typeSize(Element);
        auto ElementAlign = typeAlign(Element);
        if (!ElementSize || !ElementAlign)
          return std::nullopt;
        if (!Type.Packed)
          Size = alignTo(Size, *ElementAlign);
        Size += *ElementSize;
      }
      if (!Type.Packed) {
        auto Alignment = typeAlign(Type);
        if (!Alignment)
          return std::nullopt;
        Size = alignTo(Size, *Alignment);
      }
      return Size;
    }
  }
  return std::nullopt;
}

namespace {

struct Value {
  enum class Kind { Integer, Float, Aggregate } Kind = Kind::Integer;
  llvm::APInt Integer;
  llvm::APFloat Float;
  std::vector<Value> Elements;

  Value() : Integer(64, 0), Float(llvm::APFloat::IEEEdouble()) {}

  static Value integer(llvm::APInt IntValue) {
    Value Result;
    Result.Kind = Kind::Integer;
    Result.Integer = std::move(IntValue);
    return Result;
  }
  static Value floating(llvm::APFloat FloatValue) {
    Value Result;
    Result.Kind = Kind::Float;
    Result.Float = std::move(FloatValue);
    return Result;
  }
  static Value aggregate(std::vector<Value> Elements) {
    Value Result;
    Result.Kind = Kind::Aggregate;
    Result.Elements = std::move(Elements);
    return Result;
  }
};

} // namespace

static const llvm::fltSemantics &floatSemantics(semir::FloatKind Kind) {
  switch (Kind) {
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

static bool isIntegerTypeName(llvm::StringRef Spelling, unsigned &Bits) {
  if (!Spelling.starts_with("i") || Spelling.size() < 2)
    return false;
  uint64_t Value = 0;
  if (Spelling.drop_front().getAsInteger(10, Value) || Value == 0 ||
      Value > (1u << 23))
    return false;
  Bits = static_cast<unsigned>(Value);
  return true;
}

static bool isFloatTypeName(llvm::StringRef Spelling, semir::FloatKind &Kind) {
  if (Spelling == "half")
    Kind = semir::FloatKind::Half;
  else if (Spelling == "bfloat")
    Kind = semir::FloatKind::BFloat;
  else if (Spelling == "float")
    Kind = semir::FloatKind::Float;
  else if (Spelling == "double")
    Kind = semir::FloatKind::Double;
  else if (Spelling == "x86_fp80")
    Kind = semir::FloatKind::X86_FP80;
  else if (Spelling == "fp128")
    Kind = semir::FloatKind::FP128;
  else if (Spelling == "ppc_fp128")
    Kind = semir::FloatKind::PPC_FP128;
  else
    return false;
  return true;
}

static Value zeroValue(const TypeInfo &Type) {
  if (Type.isFloat()) {
    llvm::APFloat Value =
        llvm::APFloat::getZero(floatSemantics(Type.FloatKind));
    return Value::floating(std::move(Value));
  }
  if (Type.isAggregate())
    return Value::aggregate({});
  if (Type.isVoid())
    return Value::integer(llvm::APInt(1, 0));
  return Value::integer(llvm::APInt(Type.Bits ? Type.Bits : 1, 0));
}

namespace {

class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}

  bool atEnd() const { return Current.getRawEncoding() > End.getRawEncoding(); }
  TokenIndex getIndex() const { return Current; }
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

struct Interpreter::Impl {
  Impl(InterpreterHost &Host, DiagnosticEngine &Diagnostics)
      : Host(Host), Diagnostics(Diagnostics) {}

  InterpreterHost &Host;
  DiagnosticEngine &Diagnostics;
  const TokenizedBuffer *ActiveTokens = nullptr;
  std::string ActiveFunctionName;

  static uint64_t blockAddressValue(llvm::StringRef Function,
                                    llvm::StringRef Block) {
    uint64_t Hash = 1469598103934665603ull;
    for (char C : Function) {
      Hash ^= static_cast<unsigned char>(C);
      Hash *= 1099511628211ull;
    }
    Hash ^= 0xff;
    Hash *= 1099511628211ull;
    for (char C : Block) {
      Hash ^= static_cast<unsigned char>(C);
      Hash *= 1099511628211ull;
    }
    return Hash;
  }
  llvm::StringMap<Value> Cache;
  llvm::StringSet<> Active;
  llvm::DenseMap<const MetaFunctionDefinition *,
                 std::unique_ptr<ParsedFunction>>
      Parsed;

  llvm::Error error(const llvm::Twine &Message) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   Message.str().c_str());
  }

  llvm::Error errorAt(const llvm::Twine &Message, TokenIndex Location) {
    if (ActiveTokens && Location.isValid()) {
      uint32_t Line = ActiveTokens->getLine(Location);
      const Token &Token = ActiveTokens->getToken(Location);
      uint32_t Column = 1;
      if (const SourceManager *Manager = &ActiveTokens->getSourceManager()) {
        SourceLocation SourceLocation =
            Manager->getLocation(ActiveTokens->getFileID(), Token.Offset);
        Column = Manager->getLineCol(SourceLocation).Column;
      }
      return error(Message + " at line " + llvm::Twine(Line) + ":" +
                   llvm::Twine(Column));
    }
    return error(Message);
  }

  std::string valueKey(const Value &InputValue) const {
    switch (InputValue.Kind) {
    case Value::Kind::Integer: {
      llvm::SmallString<32> Text;
      InputValue.Integer.toString(Text, 10, true);
      return "i" + std::to_string(InputValue.Integer.getBitWidth()) + ":" +
             Text.str().str();
    }
    case Value::Kind::Float: {
      llvm::APInt Bits = InputValue.Float.bitcastToAPInt();
      llvm::SmallString<32> Text;
      Bits.toString(Text, 16, false);
      return "f" + std::to_string(Bits.getBitWidth()) + ":" + Text.str().str();
    }
    case Value::Kind::Aggregate: {
      std::string Key = "a[";
      for (const Value &Element : InputValue.Elements)
        Key += valueKey(Element) + ",";
      Key += "]";
      return Key;
    }
    }
    return {};
  }

  std::string makeCacheKey(llvm::StringRef Name,
                           llvm::ArrayRef<Value> Arguments) const {
    std::string Key = Name.str();
    for (const Value &Argument : Arguments)
      Key += ":" + valueKey(Argument);
    return Key;
  }

  llvm::Expected<Value> evaluate(llvm::StringRef Name,
                                 llvm::ArrayRef<Value> Arguments) {
    const MetaFunctionDefinition *Definition = Host.findMetaFunction(Name);
    if (!Definition)
      return error("unknown meta function '" + Name.str() + "'");
    std::string Key = makeCacheKey(Name, Arguments);
    if (auto It = Cache.find(Key); It != Cache.end())
      return It->second;
    if (!Active.insert(Key).second)
      return error("recursive meta function '" + Name.str() + "'");
    auto Result = evaluateDefinition(*Definition, Arguments);
    Active.erase(Key);
    if (!Result)
      return Result.takeError();
    Cache[Key] = *Result;
    return *Result;
  }

  llvm::Expected<ParsedFunction *>
  parseFunction(const MetaFunctionDefinition &Definition) {
    if (Definition.Tokens == nullptr)
      return error("meta function has no token buffer");
    auto &Slot = Parsed[&Definition];
    if (Slot)
      return Slot.get();
    auto Parsed = std::make_unique<ParsedFunction>();
    const TokenizedBuffer &Tokens = *Definition.Tokens;
    TokenCursor Params(Tokens,
                       Definition.ParamsBegin.isValid() ? Definition.ParamsBegin
                                                        : TokenIndex(0),
                       Definition.ParamsEnd.isValid() ? Definition.ParamsEnd
                                                      : TokenIndex(0));
    if (Definition.ParamsBegin.isValid() &&
        Definition.ParamsBegin.getRawEncoding() <=
            Definition.ParamsEnd.getRawEncoding()) {
      while (!Params.atEnd()) {
        TypeInfo Type;
        if (!parseType(Params, Type))
          break;
        if (!Params.at(TokenKind::LocalName)) {
          Params.advance();
          continue;
        }
        Parsed->ParameterNames.push_back(Params.spelling().drop_front().str());
        Parsed->ParameterTypes.push_back(
            Type.isFloat()
                ? (0x80000000u | static_cast<unsigned>(Type.FloatKind))
                : Type.Bits);
        Params.advance();
        Params.consume(TokenKind::Comma);
      }
    }

    uint32_t Begin = Definition.BodyOpen.getRawEncoding() + 1;
    uint32_t End = Definition.BodyClose.getRawEncoding();
    if (Begin > End)
      Begin = End;
    Block *Current = nullptr;
    uint32_t Index = Begin;
    while (Index < End) {
      TokenIndex CurrentToken(Index);
      const Token &Kind = Tokens.getToken(CurrentToken);
      if (Kind.Kind == TokenKind::Identifier && Index + 1 < End &&
          Tokens.getToken(TokenIndex(Index + 1)).Kind == TokenKind::Colon) {
        Block NewBlock;
        NewBlock.Label = Tokens.getSpelling(CurrentToken).str();
        Parsed->Blocks.push_back(std::move(NewBlock));
        Parsed->BlockIndex[Parsed->Blocks.back().Label] =
            static_cast<unsigned>(Parsed->Blocks.size() - 1);
        Current = &Parsed->Blocks.back();
        Index += 2;
        continue;
      }
      if (!Current) {
        Block NewBlock;
        NewBlock.Label = "entry";
        Parsed->Blocks.push_back(std::move(NewBlock));
        Parsed->BlockIndex[Parsed->Blocks.back().Label] = 0;
        Current = &Parsed->Blocks.back();
      }
      TokenIndex Start(Index);
      uint32_t Line = Tokens.getLine(Start);
      unsigned Depth = 0;
      TokenIndex Last(Index);
      while (Index < End) {
        const Token &Next = Tokens.getToken(TokenIndex(Index));
        if (Depth == 0 && Index != Start.getRawEncoding() &&
            Tokens.getLine(TokenIndex(Index)) > Line)
          break;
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
        }
        Last = TokenIndex(Index);
        ++Index;
        if (Depth == 0 && Index < End &&
            Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::Identifier &&
            Index + 1 < End &&
            Tokens.getToken(TokenIndex(Index + 1)).Kind == TokenKind::Colon)
          break;
      }
      Current->Instructions.push_back({Start, Last});
    }
    if (Parsed->Blocks.empty())
      Parsed->Blocks.push_back(Block{"entry", {}});
    Slot = std::move(Parsed);
    return Slot.get();
  }

  llvm::Expected<ParsedFunction *>
  getFunction(const MetaFunctionDefinition &Definition) {
    return parseFunction(Definition);
  }

  llvm::Expected<Value>
  evaluateDefinition(const MetaFunctionDefinition &Definition,
                     llvm::ArrayRef<Value> Arguments) {
    auto FunctionOrErr = getFunction(Definition);
    if (!FunctionOrErr)
      return FunctionOrErr.takeError();
    ParsedFunction &Function = **FunctionOrErr;
    if (Function.ParameterNames.size() != Arguments.size())
      return error("meta function '" + Definition.Name +
                   "' argument count mismatch");
    const TokenizedBuffer &Tokens = *Definition.Tokens;
    llvm::StringMap<Value> Values;
    for (size_t I = 0; I != Arguments.size(); ++I) {
      unsigned EncodedType = Function.ParameterTypes[I];
      Value Value = Arguments[I];
      if ((EncodedType & 0x80000000u) == 0 &&
          Value.Kind == Value::Kind::Integer)
        Value.Integer = Value.Integer.sextOrTrunc(EncodedType);
      Values[Function.ParameterNames[I]] = std::move(Value);
    }
    llvm::DenseMap<uint64_t, Value> Memory;
    uint64_t NextAddress = 1;
    ActiveTokens = &Tokens;
    ActiveFunctionName = Definition.Name;

    unsigned BlockIndex = 0;
    std::string Predecessor;
    unsigned Steps = 0;
    while (Steps++ < 1000000) {
      if (BlockIndex >= Function.Blocks.size())
        return error("meta function '" + Definition.Name +
                     "' has no return block");
      Block &Block = Function.Blocks[BlockIndex];
      bool Returned = false;
      bool Branched = false;
      unsigned NextBlock = 0;
      std::string NextPredecessor;
      for (const Instruction &Instruction : Block.Instructions) {
        TokenCursor Cursor(Tokens, Instruction.Begin, Instruction.End);
        std::string ResultName;
        if (Cursor.at(TokenKind::LocalName) &&
            Cursor.peek(1).Kind == TokenKind::Equal) {
          ResultName = Cursor.spelling().drop_front().str();
          Cursor.advance(2);
        }
        if (Cursor.atEnd())
          continue;
        llvm::StringRef Opcode = Cursor.spelling();
        TokenIndex Location = Cursor.getIndex();
        Cursor.advance();

        if (Opcode == "ret") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a meta return type", Location);
          if (Type.isVoid())
            return Value::integer(llvm::APInt(1, 0));
          auto Value =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Value)
            return Value.takeError();
          return *Value;
        }
        if (Opcode == "br") {
          if (Cursor.consumeKeyword("label")) {
            if (!Cursor.at(TokenKind::LocalName))
              return errorAt("expected a branch target", Location);
            NextPredecessor = Block.Label;
            auto Found =
                Function.BlockIndex.find(Cursor.spelling().drop_front());
            if (Found == Function.BlockIndex.end())
              return errorAt("unknown block", Location);
            Cursor.advance();
            NextBlock = Found->second;
            Branched = true;
            Returned = true;
            break;
          }
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a branch condition type", Location);
          auto Condition =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Condition)
            return Condition.takeError();
          if (Condition->Kind != Value::Kind::Integer)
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
          std::string Target =
              Condition->Integer.isZero() ? FalseTarget : TrueTarget;
          auto Found = Function.BlockIndex.find(Target);
          if (Found == Function.BlockIndex.end())
            return errorAt("unknown block", Location);
          NextBlock = Found->second;
          NextPredecessor = Block.Label;
          Branched = true;
          Returned = true;
          break;
        }
        if (Opcode == "unreachable")
          return errorAt("reached unreachable in meta function", Location);
        if (Opcode == "phi") {
          if (Predecessor.empty())
            return errorAt("phi without a predecessor", Location);
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a phi type", Location);
          Value Selected = zeroValue(Type);
          bool FoundValue = false;
          while (!Cursor.atEnd()) {
            if (!Cursor.consume(TokenKind::LBracket))
              break;
            auto Value =
                parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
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
          if (!FoundValue)
            return errorAt("phi has no incoming value", Location);
          Values[ResultName] = std::move(Selected);
          continue;
        }
        if (Opcode == "icmp" || Opcode == "fcmp") {
          llvm::StringRef Predicate = Cursor.spelling();
          Cursor.advance();
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a comparison operand type", Location);
          auto Lhs =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Lhs)
            return Lhs.takeError();
          Cursor.consume(TokenKind::Comma);
          auto Rhs =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Rhs)
            return Rhs.takeError();
          bool Result = false;
          if (Opcode == "icmp") {
            if (Lhs->Kind != Value::Kind::Integer ||
                Rhs->Kind != Value::Kind::Integer)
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
            if (Lhs->Kind != Value::Kind::Float ||
                Rhs->Kind != Value::Kind::Float)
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
          Values[ResultName] = Value::integer(llvm::APInt(1, Result ? 1 : 0));
          continue;
        }
        if (Opcode == "select") {
          TypeInfo ConditionType;
          if (!parseType(Cursor, ConditionType))
            return errorAt("expected a select condition type", Location);
          auto Condition = parseValue(Cursor, ConditionType, Values, Memory,
                                      NextAddress, Location);
          if (!Condition)
            return Condition.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a select value type", Location);
          auto TrueValue =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!TrueValue)
            return TrueValue.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo FalseType;
          if (!parseType(Cursor, FalseType))
            return errorAt("expected a select value type", Location);
          auto FalseValue = parseValue(Cursor, FalseType, Values, Memory,
                                       NextAddress, Location);
          if (!FalseValue)
            return FalseValue.takeError();
          Values[ResultName] = Condition->Kind == Value::Kind::Integer &&
                                       !Condition->Integer.isZero()
                                   ? *TrueValue
                                   : *FalseValue;
          continue;
        }
        if (Opcode == "call") {
          auto Value =
              evaluateCall(Cursor, Values, Memory, NextAddress, Location);
          if (!Value)
            return Value.takeError();
          if (!ResultName.empty())
            Values[ResultName] = *Value;
          continue;
        }
        if (Opcode == "switch") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a switch condition type", Location);
          auto Condition =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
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
              TypeInfo CaseType;
              if (!parseType(Cursor, CaseType))
                break;
              auto CaseValue = parseValue(Cursor, CaseType, Values, Memory,
                                          NextAddress, Location);
              if (!CaseValue)
                return CaseValue.takeError();
              Cursor.consume(TokenKind::Comma);
              Cursor.consumeKeyword("label");
              if (!Cursor.at(TokenKind::LocalName))
                break;
              std::string CaseTarget = Cursor.spelling().drop_front().str();
              Cursor.advance();
              if (Condition->Kind == Value::Kind::Integer &&
                  CaseValue->Kind == Value::Kind::Integer &&
                  CaseValue->Integer == Condition->Integer)
                Target = CaseTarget;
              Cursor.consume(TokenKind::Comma);
            }
          }
          auto Found = Function.BlockIndex.find(Target);
          if (Found == Function.BlockIndex.end())
            return errorAt("unknown block", Location);
          NextBlock = Found->second;
          NextPredecessor = Block.Label;
          Branched = true;
          Returned = true;
          break;
        }

        if (Opcode == "indirectbr") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected an indirectbr address type", Location);
          auto Address =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Address)
            return Address.takeError();
          if (Address->Kind != Value::Kind::Integer)
            return errorAt("indirectbr address must be an integer", Location);
          Cursor.consume(TokenKind::Comma);
          std::string Target;
          if (Cursor.consume(TokenKind::LBracket)) {
            uint64_t Wanted = Address->Integer.getZExtValue();
            while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
              if (Cursor.consumeKeyword("label") &&
                  Cursor.at(TokenKind::LocalName)) {
                std::string Label = Cursor.spelling().drop_front().str();
                if (blockAddressValue(Definition.Name, Label) == Wanted)
                  Target = Label;
                Cursor.advance();
              }
              if (!Cursor.consume(TokenKind::Comma))
                break;
            }
            Cursor.consume(TokenKind::RBracket);
          }
          if (Target.empty())
            return errorAt("indirectbr target is not in the destination list",
                           Location);
          auto Found = Function.BlockIndex.find(Target);
          if (Found == Function.BlockIndex.end())
            return errorAt("unknown block", Location);
          NextBlock = Found->second;
          NextPredecessor = Block.Label;
          Branched = true;
          Returned = true;
          break;
        }

        if (Opcode == "extractvalue") {
          TypeInfo AggregateType;
          if (!parseType(Cursor, AggregateType))
            return errorAt("expected an aggregate type", Location);
          auto Aggregate = parseValue(Cursor, AggregateType, Values, Memory,
                                      NextAddress, Location);
          if (!Aggregate)
            return Aggregate.takeError();
          Cursor.consume(TokenKind::Comma);
          uint64_t Index = 0;
          if (Cursor.at(TokenKind::Integer))
            Cursor.spelling().getAsInteger(10, Index);
          Cursor.advance();
          if (Aggregate->Kind != Value::Kind::Aggregate ||
              Index >= Aggregate->Elements.size())
            return errorAt("extractvalue index out of range", Location);
          Values[ResultName] = Aggregate->Elements[Index];
          continue;
        }
        if (Opcode == "insertvalue") {
          TypeInfo AggregateType;
          if (!parseType(Cursor, AggregateType))
            return errorAt("expected an aggregate type", Location);
          auto Aggregate = parseValue(Cursor, AggregateType, Values, Memory,
                                      NextAddress, Location);
          if (!Aggregate)
            return Aggregate.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo ElementType;
          if (!parseType(Cursor, ElementType))
            return errorAt("expected an inserted element type", Location);
          auto Element = parseValue(Cursor, ElementType, Values, Memory,
                                    NextAddress, Location);
          if (!Element)
            return Element.takeError();
          Cursor.consume(TokenKind::Comma);
          uint64_t Index = 0;
          if (Cursor.at(TokenKind::Integer))
            Cursor.spelling().getAsInteger(10, Index);
          Cursor.advance();
          if (Aggregate->Kind != Value::Kind::Aggregate)
            return errorAt("insertvalue requires an aggregate", Location);
          std::vector<Value> Elements = Aggregate->Elements;
          while (Elements.size() <= Index)
            Elements.push_back(zeroValue(TypeInfo()));
          Elements[Index] = *Element;
          Values[ResultName] = Value::aggregate(std::move(Elements));
          continue;
        }
        if (Opcode == "extractelement") {
          TypeInfo VectorType;
          if (!parseType(Cursor, VectorType))
            return errorAt("expected a vector type", Location);
          auto Vector = parseValue(Cursor, VectorType, Values, Memory,
                                   NextAddress, Location);
          if (!Vector)
            return Vector.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo IndexType;
          if (!parseType(Cursor, IndexType))
            return errorAt("expected an index type", Location);
          auto Index = parseValue(Cursor, IndexType, Values, Memory,
                                  NextAddress, Location);
          if (!Index)
            return Index.takeError();
          if (Vector->Kind != Value::Kind::Aggregate ||
              Index->Kind != Value::Kind::Integer)
            return errorAt("extractelement requires a vector and an integer",
                           Location);
          uint64_t Position = Index->Integer.getZExtValue();
          if (Position >= Vector->Elements.size())
            return errorAt("extractelement index out of range", Location);
          Values[ResultName] = Vector->Elements[Position];
          continue;
        }
        if (Opcode == "insertelement") {
          TypeInfo VectorType;
          if (!parseType(Cursor, VectorType))
            return errorAt("expected a vector type", Location);
          auto Vector = parseValue(Cursor, VectorType, Values, Memory,
                                   NextAddress, Location);
          if (!Vector)
            return Vector.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo ElementType;
          if (!parseType(Cursor, ElementType))
            return errorAt("expected an element type", Location);
          auto Element = parseValue(Cursor, ElementType, Values, Memory,
                                    NextAddress, Location);
          if (!Element)
            return Element.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo IndexType;
          if (!parseType(Cursor, IndexType))
            return errorAt("expected an index type", Location);
          auto Index = parseValue(Cursor, IndexType, Values, Memory,
                                  NextAddress, Location);
          if (!Index)
            return Index.takeError();
          if (Vector->Kind != Value::Kind::Aggregate ||
              Index->Kind != Value::Kind::Integer)
            return errorAt("insertelement requires a vector and an integer",
                           Location);
          uint64_t Position = Index->Integer.getZExtValue();
          std::vector<Value> Elements = Vector->Elements;
          while (Elements.size() <= Position)
            Elements.push_back(zeroValue(TypeInfo()));
          Elements[Position] = *Element;
          Values[ResultName] = Value::aggregate(std::move(Elements));
          continue;
        }
        if (Opcode == "shufflevector") {
          TypeInfo VectorType;
          if (!parseType(Cursor, VectorType))
            return errorAt("expected a vector type", Location);
          auto First = parseValue(Cursor, VectorType, Values, Memory,
                                  NextAddress, Location);
          if (!First)
            return First.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo SecondType;
          if (!parseType(Cursor, SecondType))
            return errorAt("expected a second vector type", Location);
          auto Second = parseValue(Cursor, SecondType, Values, Memory,
                                   NextAddress, Location);
          if (!Second)
            return Second.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo MaskType;
          if (!parseType(Cursor, MaskType))
            return errorAt("expected a mask type", Location);
          auto Mask = parseValue(Cursor, MaskType, Values, Memory, NextAddress,
                                 Location);
          if (!Mask)
            return Mask.takeError();
          if (First->Kind != Value::Kind::Aggregate ||
              Second->Kind != Value::Kind::Aggregate ||
              Mask->Kind != Value::Kind::Aggregate)
            return errorAt("shufflevector requires vectors and a mask",
                           Location);
          std::vector<Value> Combined = First->Elements;
          Combined.insert(Combined.end(), Second->Elements.begin(),
                          Second->Elements.end());
          std::vector<Value> Result;
          for (const Value &Entry : Mask->Elements) {
            if (Entry.Kind != Value::Kind::Integer)
              return errorAt("shuffle mask must contain integers", Location);
            uint64_t Index = Entry.Integer.getZExtValue();
            if ((Entry.Integer.getBitWidth() > 0 &&
                 Entry.Integer.isAllOnes()) ||
                Index >= Combined.size()) {
              Result.push_back(zeroValue(TypeInfo()));
              continue;
            }
            Result.push_back(Combined[Index]);
          }
          Values[ResultName] = Value::aggregate(std::move(Result));
          continue;
        }
        if (Opcode == "alloca") {
          TypeInfo AllocatedType;
          if (!parseType(Cursor, AllocatedType))
            return errorAt("expected an allocated type", Location);
          uint64_t Address = NextAddress++;
          Memory[Address] = zeroValue(AllocatedType);
          Values[ResultName] = Value::integer(llvm::APInt(64, Address));
          continue;
        }
        if (Opcode == "load") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a loaded type", Location);
          Cursor.consume(TokenKind::Comma);
          TypeInfo PointerType;
          parseType(Cursor, PointerType);
          auto Pointer = parseValue(Cursor, PointerType, Values, Memory,
                                    NextAddress, Location);
          if (!Pointer)
            return Pointer.takeError();
          if (Pointer->Kind != Value::Kind::Integer)
            return errorAt("load pointer must be an integer address", Location);
          auto Found = Memory.find(Pointer->Integer.getZExtValue());
          Values[ResultName] =
              Found == Memory.end() ? zeroValue(Type) : Found->second;
          continue;
        }
        if (Opcode == "store") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a stored type", Location);
          auto Value =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Value)
            return Value.takeError();
          Cursor.consume(TokenKind::Comma);
          TypeInfo PointerType;
          parseType(Cursor, PointerType);
          auto Pointer = parseValue(Cursor, PointerType, Values, Memory,
                                    NextAddress, Location);
          if (!Pointer)
            return Pointer.takeError();
          if (Pointer->Kind != Value::Kind::Integer)
            return errorAt("store pointer must be an integer address",
                           Location);
          Memory[Pointer->Integer.getZExtValue()] = *Value;
          continue;
        }
        if (Opcode == "getelementptr") {
          while (Cursor.at(TokenKind::Identifier) &&
                 (Cursor.spelling() == "inbounds" ||
                  Cursor.spelling() == "nusw" || Cursor.spelling() == "nuw" ||
                  Cursor.spelling() == "nsw"))
            Cursor.advance();
          TypeInfo SourceType;
          if (!parseType(Cursor, SourceType))
            return errorAt("expected a gep source type", Location);
          Cursor.consume(TokenKind::Comma);
          TypeInfo PointerType;
          parseType(Cursor, PointerType);
          auto Pointer = parseValue(Cursor, PointerType, Values, Memory,
                                    NextAddress, Location);
          if (!Pointer)
            return Pointer.takeError();
          uint64_t Offset = 0;
          bool FirstIndex = true;
          const TypeInfo *Current = &SourceType;
          while (Cursor.consume(TokenKind::Comma)) {
            TypeInfo IndexType;
            if (!parseType(Cursor, IndexType))
              break;
            auto Index = parseValue(Cursor, IndexType, Values, Memory,
                                    NextAddress, Location);
            if (!Index)
              return Index.takeError();
            if (Index->Kind != Value::Kind::Integer)
              return errorAt("getelementptr index must be an integer",
                             Location);
            uint64_t IndexValue = Index->Integer.getZExtValue();
            if (FirstIndex) {
              auto Size = typeSize(*Current);
              if (!Size)
                return errorAt(
                    "cannot compute getelementptr offset for this type",
                    Location);
              Offset += IndexValue * *Size;
              FirstIndex = false;
              continue;
            }
            if (!Current->Complete)
              return errorAt(
                  "cannot compute getelementptr offset for this type",
                  Location);
            if (Current->ArrayCount != 0 && Current->Elements.size() == 1) {
              auto Size = typeSize(Current->Elements[0]);
              if (!Size)
                return errorAt(
                    "cannot compute getelementptr offset for this type",
                    Location);
              Offset += IndexValue * *Size;
              Current = &Current->Elements[0];
              continue;
            }
            if (IndexValue >= Current->Elements.size()) {
              if (Current->Elements.empty() && IndexValue == 0)
                continue;
              return errorAt("getelementptr index out of range", Location);
            }
            uint64_t FieldOffset = 0;
            for (uint64_t Field = 0; Field != IndexValue; ++Field) {
              auto Size = typeSize(Current->Elements[Field]);
              auto Alignment = typeAlign(Current->Elements[Field]);
              if (!Size || !Alignment)
                return errorAt(
                    "cannot compute getelementptr offset for this type",
                    Location);
              if (!Current->Packed)
                FieldOffset = alignTo(FieldOffset, *Alignment);
              FieldOffset += *Size;
            }
            if (!Current->Packed) {
              auto Alignment = typeAlign(Current->Elements[IndexValue]);
              if (!Alignment)
                return errorAt(
                    "cannot compute getelementptr offset for this type",
                    Location);
              FieldOffset = alignTo(FieldOffset, *Alignment);
            }
            Offset += FieldOffset;
            Current = &Current->Elements[IndexValue];
          }
          uint64_t Address = Pointer->Kind == Value::Kind::Integer
                                 ? Pointer->Integer.getZExtValue()
                                 : 0;
          Values[ResultName] =
              Value::integer(llvm::APInt(64, Address + Offset));
          continue;
        }
        if (Opcode == "freeze") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a freeze type", Location);
          auto Value =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Value)
            return Value.takeError();
          Values[ResultName] = *Value;
          continue;
        }

        llvm::StringRef Operation = Opcode;
        while (Cursor.at(TokenKind::Identifier) &&
               llvm::StringSwitch<bool>(Cursor.spelling())
                   .Cases({"nuw", "nsw", "exact", "nneg"}, true)
                   .Default(false))
          Cursor.advance();
        if (Operation == "fneg") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a float type", Location);
          auto Operand =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Operand)
            return Operand.takeError();
          if (Operand->Kind != Value::Kind::Float)
            return errorAt("fneg requires a float", Location);
          llvm::APFloat Result = Operand->Float;
          Result.changeSign();
          Values[ResultName] = Value::floating(std::move(Result));
          continue;
        }
        TypeInfo Type;
        if (!parseType(Cursor, Type))
          return errorAt("expected an integer type in '" + Operation + "'",
                         Location);
        if (Operation == "fadd" || Operation == "fsub" || Operation == "fmul" ||
            Operation == "fdiv" || Operation == "frem") {
          auto Lhs =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Lhs)
            return Lhs.takeError();
          Cursor.consume(TokenKind::Comma);
          auto Rhs =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Rhs)
            return Rhs.takeError();
          if (Lhs->Kind != Value::Kind::Float ||
              Rhs->Kind != Value::Kind::Float)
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
          Values[ResultName] = Value::floating(std::move(Value));
          continue;
        }
        auto Lhs =
            parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
        if (!Lhs)
          return Lhs.takeError();
        if (Operation == "zext" || Operation == "sext" ||
            Operation == "trunc" || Operation == "bitcast" ||
            Operation == "fptrunc" || Operation == "fpext" ||
            Operation == "ptrtoint" || Operation == "ptrtoaddr" ||
            Operation == "inttoptr" || Operation == "addrspacecast") {
          TypeInfo Target = Type;
          if (Cursor.consumeKeyword("to")) {
            if (!parseType(Cursor, Target))
              return errorAt("expected a cast target type", Location);
          }
          if (Lhs->Kind == Value::Kind::Integer &&
              Target.Kind == TypeInfo::Kind::Integer) {
            unsigned SourceBits = Lhs->Integer.getBitWidth();
            if (Operation == "trunc" && Target.Bits >= SourceBits)
              return errorAt(
                  "trunc destination type is not narrower than its source",
                  Location);
            if ((Operation == "zext" || Operation == "sext") &&
                Target.Bits <= SourceBits)
              return errorAt(
                  Operation == "zext"
                      ? "zext destination type is not wider than its source"
                      : "sext destination type is not wider than its source",
                  Location);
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
            Values[ResultName] = Value::integer(std::move(Result));
          } else if (Lhs->Kind == Value::Kind::Float &&
                     Target.Kind == TypeInfo::Kind::Float) {
            llvm::APFloat Result = Lhs->Float;
            bool LosesInfo = false;
            Result.convert(floatSemantics(Target.FloatKind),
                           llvm::APFloat::rmNearestTiesToEven, &LosesInfo);
            Values[ResultName] = Value::floating(std::move(Result));
          } else if (Operation == "bitcast") {
            if (Lhs->Kind == Value::Kind::Float &&
                Target.Kind == TypeInfo::Kind::Integer) {
              llvm::APInt Bits = Lhs->Float.bitcastToAPInt();
              Values[ResultName] =
                  Value::integer(Bits.sextOrTrunc(Target.Bits));
            } else if (Lhs->Kind == Value::Kind::Integer &&
                       Target.Kind == TypeInfo::Kind::Float) {
              llvm::APInt Bits = Lhs->Integer;
              unsigned Width = llvm::APFloat::semanticsSizeInBits(
                  floatSemantics(Target.FloatKind));
              llvm::APFloat Value(floatSemantics(Target.FloatKind),
                                  Bits.sextOrTrunc(Width));
              Values[ResultName] = Value::floating(std::move(Value));
            } else {
              Values[ResultName] = *Lhs;
            }
          } else {
            return errorAt("unsupported cast", Location);
          }
          continue;
        }
        if (Operation == "sitofp" || Operation == "uitofp") {
          TypeInfo Target = Type;
          if (Cursor.consumeKeyword("to"))
            parseType(Cursor, Target);
          if (Lhs->Kind != Value::Kind::Integer ||
              Target.Kind != TypeInfo::Kind::Float)
            return errorAt("integer-to-float cast requires an integer",
                           Location);
          llvm::APFloat Value(floatSemantics(Target.FloatKind));
          Value.convertFromAPInt(Lhs->Integer, Operation == "sitofp",
                                 llvm::APFloat::rmNearestTiesToEven);
          Values[ResultName] = Value::floating(std::move(Value));
          continue;
        }
        if (Operation == "fptosi" || Operation == "fptoui") {
          TypeInfo Target = Type;
          if (Cursor.consumeKeyword("to"))
            parseType(Cursor, Target);
          if (Lhs->Kind != Value::Kind::Float ||
              Target.Kind != TypeInfo::Kind::Integer)
            return errorAt("float-to-integer cast requires a float", Location);
          llvm::APSInt Result(Target.Bits, Operation == "fptoui");
          bool Exact = false;
          Lhs->Float.convertToInteger(Result, llvm::APFloat::rmTowardZero,
                                      &Exact);
          Values[ResultName] =
              Value::integer(llvm::APInt(Target.Bits, Result.getZExtValue()));
          continue;
        }
        Cursor.consume(TokenKind::Comma);
        auto Rhs =
            parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
        if (!Rhs)
          return Rhs.takeError();
        if (Lhs->Kind != Value::Kind::Integer ||
            Rhs->Kind != Value::Kind::Integer)
          return errorAt("integer operation requires integers", Location);
        llvm::APInt Result(widthOf(Type), 0);
        if (Operation == "add")
          Result = Lhs->Integer + Rhs->Integer;
        else if (Operation == "sub")
          Result = Lhs->Integer - Rhs->Integer;
        else if (Operation == "mul")
          Result = Lhs->Integer * Rhs->Integer;
        else if (Operation == "udiv")
          Result = Rhs->Integer.isZero() ? llvm::APInt(widthOf(Type), 0)
                                         : Lhs->Integer.udiv(Rhs->Integer);
        else if (Operation == "sdiv")
          Result = Rhs->Integer.isZero() ? llvm::APInt(widthOf(Type), 0)
                                         : Lhs->Integer.sdiv(Rhs->Integer);
        else if (Operation == "urem")
          Result = Rhs->Integer.isZero() ? llvm::APInt(widthOf(Type), 0)
                                         : Lhs->Integer.urem(Rhs->Integer);
        else if (Operation == "srem")
          Result = Rhs->Integer.isZero() ? llvm::APInt(widthOf(Type), 0)
                                         : Lhs->Integer.srem(Rhs->Integer);
        else if (Operation == "shl")
          Result =
              Lhs->Integer.shl(Rhs->Integer.getLimitedValue(widthOf(Type) - 1));
        else if (Operation == "lshr")
          Result = Lhs->Integer.lshr(
              Rhs->Integer.getLimitedValue(widthOf(Type) - 1));
        else if (Operation == "ashr")
          Result = Lhs->Integer.ashr(
              Rhs->Integer.getLimitedValue(widthOf(Type) - 1));
        else if (Operation == "and")
          Result = Lhs->Integer & Rhs->Integer;
        else if (Operation == "or")
          Result = Lhs->Integer | Rhs->Integer;
        else if (Operation == "xor")
          Result = Lhs->Integer ^ Rhs->Integer;
        else
          return errorAt("unsupported meta instruction", Location);
        if ((Operation == "udiv" || Operation == "sdiv" ||
             Operation == "urem" || Operation == "srem") &&
            Rhs->Integer.isZero())
          return errorAt("division by zero in meta function", Location);
        Values[ResultName] = Value::integer(std::move(Result));
      }
      if (Returned) {
        if (!Branched)
          return Value::integer(llvm::APInt(1, 0));
        Predecessor = NextPredecessor;
        BlockIndex = NextBlock;
        continue;
      }
      return error("meta function '" + Definition.Name +
                   "' fell off the end of block '" + Block.Label + "'");
    }
    return error("meta function '" + Definition.Name +
                 "' exceeded the evaluation step limit");
  }

  static unsigned widthOf(const TypeInfo &Type) {
    return Type.Bits ? Type.Bits : 1;
  }

  bool parseType(TokenCursor &Cursor, TypeInfo &Type) {
    Type = TypeInfo();
    if (Cursor.atEnd())
      return false;
    if (Cursor.atKeyword("void")) {
      Type.Kind = TypeInfo::Kind::Void;
      Cursor.advance();
      return true;
    }
    if (Cursor.atKeyword("ptr")) {
      Type.Kind = TypeInfo::Kind::Integer;
      Type.Bits = 64;
      Cursor.advance();
      if (Cursor.consumeKeyword("addrspace")) {
        Cursor.consume(TokenKind::LParen);
        Cursor.advance();
        Cursor.consume(TokenKind::RParen);
      }
      return true;
    }
    if (Cursor.at(TokenKind::LBrace)) {
      Type.Kind = TypeInfo::Kind::Aggregate;
      Type.Complete = true;
      Cursor.advance();
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
        TypeInfo Element;
        if (!parseType(Cursor, Element))
          break;
        Type.Elements.push_back(std::move(Element));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBrace);
      return true;
    }
    if (Cursor.at(TokenKind::LBracket)) {
      Type.Kind = TypeInfo::Kind::Aggregate;
      Type.Complete = true;
      Cursor.advance();
      if (Cursor.at(TokenKind::Integer)) {
        Cursor.spelling().getAsInteger(10, Type.ArrayCount);
        Cursor.advance();
      }
      (void)Cursor.consumeKeyword("x");
      TypeInfo Element;
      if (parseType(Cursor, Element))
        Type.Elements.push_back(std::move(Element));
      else
        Type.Complete = false;
      Cursor.consume(TokenKind::RBracket);
      return true;
    }
    if (Cursor.at(TokenKind::Less)) {
      Type.Kind = TypeInfo::Kind::Aggregate;
      if (Cursor.peek(1).Kind == TokenKind::LBrace) {
        Type.Complete = true;
        Type.Packed = true;
        Cursor.advance(2);
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
          TypeInfo Element;
          if (!parseType(Cursor, Element))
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
        Cursor.advance();
        Cursor.spelling().getAsInteger(10, Type.ArrayCount);
        Cursor.advance();
        (void)Cursor.consumeKeyword("x");
        TypeInfo Element;
        if (parseType(Cursor, Element))
          Type.Elements.push_back(std::move(Element));
        else
          Type.Complete = false;
        Cursor.consume(TokenKind::Greater);
        return true;
      }
      skipBalancedType(Cursor);
      return true;
    }
    if (!Cursor.at(TokenKind::Identifier))
      return false;
    unsigned Bits = 0;
    if (isIntegerTypeName(Cursor.spelling(), Bits)) {
      Type.Kind = TypeInfo::Kind::Integer;
      Type.Bits = Bits;
      Cursor.advance();
      return true;
    }
    semir::FloatKind Kind;
    if (isFloatTypeName(Cursor.spelling(), Kind)) {
      Type.Kind = TypeInfo::Kind::Float;
      Type.FloatKind = Kind;
      Type.Bits = llvm::APFloat::semanticsSizeInBits(floatSemantics(Kind));
      Cursor.advance();
      return true;
    }
    // Named and opaque meta types.
    Type.Kind = TypeInfo::Kind::Aggregate;
    Cursor.advance();
    if (Cursor.at(TokenKind::LParen))
      skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
    return true;
  }

  void skipBalanced(TokenCursor &Cursor, TokenKind Open, TokenKind Close) {
    if (!Cursor.at(Open))
      return;
    unsigned Depth = 0;
    do {
      if (Cursor.at(Open))
        ++Depth;
      else if (Cursor.at(Close)) {
        if (--Depth == 0) {
          Cursor.advance();
          return;
        }
      }
      Cursor.advance();
    } while (!Cursor.atEnd());
  }

  void skipBalancedType(TokenCursor &Cursor) {
    TokenKind Opener = Cursor.peek().Kind;
    if (Opener == TokenKind::Less && Cursor.peek(1).Kind == TokenKind::LBrace) {
      Cursor.advance(2);
      skipBalanced(Cursor, TokenKind::LBrace, TokenKind::RBrace);
      Cursor.consume(TokenKind::Greater);
      return;
    }
    TokenKind Closer = Opener == TokenKind::LBrace     ? TokenKind::RBrace
                       : Opener == TokenKind::LBracket ? TokenKind::RBracket
                                                       : TokenKind::Greater;
    skipBalanced(Cursor, Opener, Closer);
  }

  llvm::Expected<llvm::APFloat> parseFloat(llvm::StringRef Spelling,
                                           const llvm::fltSemantics &Semantics,
                                           TokenIndex Location) {
    llvm::APFloat Value(Semantics);
    if (Spelling.starts_with("f0x") || Spelling.starts_with("f0X")) {
      llvm::StringRef Digits = Spelling.drop_front(3);
      unsigned Bits = llvm::APFloat::semanticsSizeInBits(Semantics);
      if (Digits.size() * 4 != Bits ||
          !llvm::all_of(Digits, [](char C) { return llvm::isHexDigit(C); }))
        return errorAt("invalid floating-point meta value", Location);
      Value = llvm::APFloat(Semantics, llvm::APInt(Bits, Digits, 16));
      return Value;
    }
    if (Spelling.starts_with("0x") && Spelling.size() > 2) {
      llvm::StringRef Pattern = Spelling.drop_front(2);
      unsigned Bits = llvm::APFloat::semanticsSizeInBits(Semantics);
      if (Pattern.size() * 4 == Bits &&
          llvm::all_of(Pattern, [](char C) { return llvm::isHexDigit(C); })) {
        Value = llvm::APFloat(Semantics, llvm::APInt(Bits, Pattern, 16));
        return Value;
      }
    }
    llvm::Expected<llvm::APFloat::opStatus> Status =
        Value.convertFromString(Spelling, llvm::APFloat::rmNearestTiesToEven);
    if (!Status) {
      llvm::consumeError(Status.takeError());
      return errorAt("invalid floating-point meta value", Location);
    }
    return Value;
  }

  llvm::Expected<Value> parseValue(TokenCursor &Cursor, const TypeInfo &Type,
                                   const llvm::StringMap<Value> &Values,
                                   llvm::DenseMap<uint64_t, Value> &Memory,
                                   uint64_t &NextAddress, TokenIndex Location) {
    if (Cursor.at(TokenKind::LocalName)) {
      llvm::StringRef Name = Cursor.spelling().drop_front();
      Cursor.advance();
      auto Found = Values.find(Name);
      if (Found == Values.end())
        return errorAt("unknown meta value '%" + Name.str() + "'", Location);
      return Found->second;
    }
    if (Cursor.at(TokenKind::MetaName)) {
      llvm::StringRef Name = Cursor.spelling().drop_front();
      Cursor.advance();
      auto Constant = Host.findMetaConstant(Name);
      if (!Constant)
        return errorAt("unknown meta constant '$" + Name.str() + "'", Location);
      return Value::integer(*Constant);
    }
    if (Cursor.atKeyword("blockaddress")) {
      Cursor.advance();
      if (!Cursor.consume(TokenKind::LParen))
        return errorAt("expected '(' in blockaddress", Location);
      std::string FunctionName;
      if (Cursor.at(TokenKind::GlobalName)) {
        FunctionName = Cursor.spelling().drop_front().str();
        Cursor.advance();
      }
      Cursor.consume(TokenKind::Comma);
      std::string BlockName;
      if (Cursor.at(TokenKind::LocalName)) {
        BlockName = Cursor.spelling().drop_front().str();
        Cursor.advance();
      }
      Cursor.consume(TokenKind::RParen);
      if (FunctionName.empty())
        FunctionName = ActiveFunctionName;
      return Value::integer(
          llvm::APInt(64, blockAddressValue(FunctionName, BlockName)));
    }
    if (Type.isVoid())
      return errorAt("void is not a meta value", Location);
    if (Type.isAggregate()) {
      if (Cursor.atKeyword("zeroinitializer") || Cursor.atKeyword("undef") ||
          Cursor.atKeyword("poison")) {
        Cursor.advance();
        return Value::aggregate({});
      }
      if (Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::LBracket) ||
          Cursor.at(TokenKind::Less))
        return parseAggregate(Cursor, Values, Memory, NextAddress, Location);
      Cursor.advance();
      return Value::aggregate({});
    }
    bool Negative = false;
    if (Cursor.at(TokenKind::Minus) || Cursor.at(TokenKind::Plus)) {
      Negative = Cursor.at(TokenKind::Minus);
      Cursor.advance();
    }
    if (Type.isFloat()) {
      if (Cursor.at(TokenKind::Float) || Cursor.at(TokenKind::Integer)) {
        llvm::StringRef Spelling = Cursor.spelling();
        Cursor.advance();
        auto Value =
            parseFloat(Spelling, floatSemantics(Type.FloatKind), Location);
        if (!Value)
          return Value.takeError();
        if (Negative)
          Value->changeSign();
        return Value::floating(std::move(*Value));
      }
      if (Cursor.atKeyword("true") || Cursor.atKeyword("false")) {
        bool Truth = Cursor.atKeyword("true");
        Cursor.advance();
        llvm::APFloat Value =
            llvm::APFloat::getZero(floatSemantics(Type.FloatKind));
        if (Truth)
          Value.convertFromAPInt(llvm::APInt(1, 1), false,
                                 llvm::APFloat::rmNearestTiesToEven);
        return Value::floating(std::move(Value));
      }
      if (Cursor.atKeyword("undef") || Cursor.atKeyword("poison")) {
        Cursor.advance();
        return zeroValue(Type);
      }
      return errorAt("expected a floating-point meta value", Location);
    }
    if (Cursor.atKeyword("true") || Cursor.atKeyword("false")) {
      bool Truth = Cursor.atKeyword("true");
      Cursor.advance();
      return Value::integer(
          llvm::APInt(Type.Bits ? Type.Bits : 1, Truth ? 1 : 0));
    }
    if (Cursor.atKeyword("undef") || Cursor.atKeyword("poison")) {
      Cursor.advance();
      return zeroValue(Type);
    }
    if (!Cursor.at(TokenKind::Integer))
      return errorAt("expected an integer meta value", Location);
    llvm::StringRef Text = Cursor.spelling();
    Cursor.advance();
    bool Negated = Negative;
    if (!Text.empty() && (Text.front() == '-' || Text.front() == '+')) {
      Negated |= Text.front() == '-';
      Text = Text.drop_front();
    }
    unsigned Radix = 10;
    if (Text.consume_front("u0x") || Text.consume_front("s0x") ||
        Text.consume_front("u0X") || Text.consume_front("s0X") ||
        Text.consume_front("0x") || Text.consume_front("0X"))
      Radix = 16;
    llvm::APInt Value(Type.Bits ? Type.Bits : 64, Text, Radix);
    if (Negated)
      Value = -Value;
    return Value::integer(std::move(Value));
  }

  llvm::Expected<Value> parseAggregate(TokenCursor &Cursor,
                                       const llvm::StringMap<Value> &Values,
                                       llvm::DenseMap<uint64_t, Value> &Memory,
                                       uint64_t &NextAddress,
                                       TokenIndex Location) {
    bool Packed = false;
    TokenKind Opener = Cursor.peek().Kind;
    TokenKind Closer = Opener == TokenKind::LBrace     ? TokenKind::RBrace
                       : Opener == TokenKind::LBracket ? TokenKind::RBracket
                                                       : TokenKind::Greater;
    if (Opener == TokenKind::Less && Cursor.peek(1).Kind == TokenKind::LBrace) {
      Packed = true;
      Cursor.advance(2);
      Closer = TokenKind::RBrace;
    } else {
      Cursor.advance();
    }
    std::vector<Value> Elements;
    while (!Cursor.atEnd() && !Cursor.at(Closer)) {
      TypeInfo ElementType;
      if (!parseType(Cursor, ElementType))
        ElementType = TypeInfo();
      auto Value = parseValue(Cursor, ElementType, Values, Memory, NextAddress,
                              Location);
      if (!Value)
        return Value.takeError();
      Elements.push_back(*Value);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(Closer);
    if (Packed)
      Cursor.consume(TokenKind::Greater);
    return Value::aggregate(std::move(Elements));
  }

  llvm::Expected<Value> evaluateCall(TokenCursor &Cursor,
                                     const llvm::StringMap<Value> &Values,
                                     llvm::DenseMap<uint64_t, Value> &Memory,
                                     uint64_t &NextAddress,
                                     TokenIndex Location) {
    TypeInfo ReturnType;
    if (Cursor.at(TokenKind::Identifier) || Cursor.at(TokenKind::LBrace) ||
        Cursor.at(TokenKind::LBracket) || Cursor.at(TokenKind::Less)) {
      if (!parseType(Cursor, ReturnType))
        return errorAt("expected a call return type", Location);
    }
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName))
      Cursor.advance();
    if (!Cursor.at(TokenKind::GlobalName))
      return errorAt("expected a meta function callee", Location);
    std::string Callee = Cursor.spelling().drop_front().str();
    Cursor.advance();
    llvm::SmallVector<Value, 4> Arguments;
    if (!Cursor.consume(TokenKind::LParen))
      return errorAt("expected '(' in a meta call", Location);
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      TypeInfo ArgumentType;
      if (!parseType(Cursor, ArgumentType))
        return errorAt("meta call arguments must be typed", Location);
      auto Value = parseValue(Cursor, ArgumentType, Values, Memory, NextAddress,
                              Location);
      if (!Value)
        return Value.takeError();
      Arguments.push_back(*Value);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    auto Result = evaluate(Callee, Arguments);
    if (!Result)
      return Result.takeError();
    if (!ReturnType.isVoid() && !ReturnType.isAggregate()) {
      if (ReturnType.isFloat() && Result->Kind == Value::Kind::Integer) {
        llvm::APFloat Value(floatSemantics(ReturnType.FloatKind),
                            Result->Integer);
        return Value::floating(std::move(Value));
      }
      if (ReturnType.isInteger() && Result->Kind == Value::Kind::Float) {
        llvm::APSInt Converted(ReturnType.Bits, false);
        bool Exact = false;
        Result->Float.convertToInteger(Converted, llvm::APFloat::rmTowardZero,
                                       &Exact);
        return Value::integer(
            llvm::APInt(ReturnType.Bits, Converted.getZExtValue()));
      }
    }
    return Result;
  }
};

Interpreter::Interpreter(InterpreterHost &Host, DiagnosticEngine &Diagnostics)
    : P(std::make_unique<Impl>(Host, Diagnostics)) {}

Interpreter::~Interpreter() = default;

llvm::Expected<llvm::APInt>
Interpreter::evaluate(llvm::StringRef Name,
                      llvm::ArrayRef<llvm::APInt> Arguments) {
  llvm::SmallVector<Value, 4> Converted;
  for (const llvm::APInt &Argument : Arguments)
    Converted.push_back(Value::integer(Argument));
  auto Result = P->evaluate(Name, Converted);
  if (!Result)
    return Result.takeError();
  if (Result->Kind == Value::Kind::Integer)
    return Result->Integer;
  if (Result->Kind == Value::Kind::Float)
    return Result->Float.bitcastToAPInt();
  return P->error("aggregate meta function results are not scalar values");
}

} // namespace pllvm::meta
