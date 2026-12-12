// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Interpreter.h"

#include "Layout.h"

#include "pllvm/SemIR/SemIR.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace llvm;

namespace pllvm::meta {

namespace {

struct Instruction {
  TokenIndex Begin;
  TokenIndex End;
};

struct Block {
  std::string Label;
  SmallVector<Instruction, 0> Instructions;
};

struct ParsedFunction {
  SmallVector<Block, 0> Blocks;
  StringMap<unsigned> BlockIndex;
  SmallVector<std::string, 0> ParameterNames;
  SmallVector<unsigned, 0> ParameterTypes;
  /// Number of instructions that define a named value.
  unsigned ValueCount = 0;
};

using TypeInfo = MetaType;

} // namespace

namespace {

struct Value {
  enum class Kind { Integer, Float, Aggregate } Kind = Kind::Integer;
  APInt Integer;
  APFloat Float;
  std::vector<Value> Elements;

  Value() : Integer(64, 0), Float(APFloat::IEEEdouble()) {}

  static Value integer(APInt IntValue) {
    Value Result;
    Result.Kind = Kind::Integer;
    Result.Integer = std::move(IntValue);
    return Result;
  }
  static Value floating(APFloat FloatValue) {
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

/// Named meta values. Keys are stable views into the token buffer or the
/// cached parameter names, so the map never copies spelling bytes.
using ValueMap = DenseMap<StringRef, Value>;

} // namespace

static const fltSemantics &floatSemantics(semir::FloatKind Kind) {
  switch (Kind) {
  case semir::FloatKind::Half:
    return APFloat::IEEEhalf();
  case semir::FloatKind::BFloat:
    return APFloat::BFloat();
  case semir::FloatKind::Float:
    return APFloat::IEEEsingle();
  case semir::FloatKind::Double:
    return APFloat::IEEEdouble();
  case semir::FloatKind::X86_FP80:
    return APFloat::x87DoubleExtended();
  case semir::FloatKind::FP128:
    return APFloat::IEEEquad();
  case semir::FloatKind::PPC_FP128:
    return APFloat::PPCDoubleDouble();
  }
  llvm_unreachable("unknown meta floating-point kind");
}

static bool isIntegerTypeName(StringRef Spelling, unsigned &Bits) {
  if (!Spelling.starts_with("i") || Spelling.size() < 2)
    return false;
  uint64_t Value = 0;
  if (Spelling.drop_front().getAsInteger(10, Value) || Value == 0 ||
      Value > (1u << 23))
    return false;
  Bits = static_cast<unsigned>(Value);
  return true;
}

static bool isFloatTypeName(StringRef Spelling, semir::FloatKind &Kind) {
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
    APFloat Value = APFloat::getZero(floatSemantics(Type.FloatKind));
    return Value::floating(std::move(Value));
  }
  if (Type.isAggregate())
    return Value::aggregate({});
  if (Type.isVoid())
    return Value::integer(APInt(1, 0));
  return Value::integer(APInt(Type.Bits ? Type.Bits : 1, 0));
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
      return eofToken();
    return Tokens->getToken(TokenIndex(Index));
  }
  StringRef spelling(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return {};
    return Tokens->getSpelling(TokenIndex(Index));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(StringRef Text) const {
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
  bool consumeKeyword(StringRef Text) {
    if (!atKeyword(Text))
      return false;
    advance();
    return true;
  }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

} // namespace

struct Interpreter::Impl {
  Impl(InterpreterHost &Host, DiagnosticEngine &Diagnostics)
      : Host(Host), Layout(Host.dataLayout()), Diagnostics(Diagnostics) {}

  InterpreterHost &Host;
  MetaLayout Layout;
  DiagnosticEngine &Diagnostics;
  const TokenizedBuffer *ActiveTokens = nullptr;
  std::string ActiveFunctionName;

  static uint64_t blockAddressValue(StringRef Function, StringRef Block) {
    return hash_combine(Function, Block);
  }
  StringMap<Value> Cache;
  StringSet<> Active;
  DenseMap<const MetaFunctionDefinition *, std::unique_ptr<ParsedFunction>>
      Parsed;

  llvm::Error error(const Twine &Message) {
    return createStringError(inconvertibleErrorCode(), "%s",
                             Message.str().c_str());
  }

  llvm::Error errorAt(const Twine &Message, TokenIndex Location) {
    if (ActiveTokens && Location.isValid()) {
      uint32_t Line = ActiveTokens->getLine(Location);
      const Token &Token = ActiveTokens->getToken(Location);
      const SourceManager &Manager = ActiveTokens->getSourceManager();
      SourceLocation SourceLocation =
          Manager.getLocation(ActiveTokens->getFileID(), Token.Offset);
      uint32_t Column = Manager.getLineCol(SourceLocation).Column;
      return error(Message + " at line " + Twine(Line) + ":" + Twine(Column));
    }
    return error(Message);
  }

  static void appendValueKey(std::string &Key, const Value &InputValue) {
    switch (InputValue.Kind) {
    case Value::Kind::Integer: {
      SmallString<32> Text;
      InputValue.Integer.toString(Text, 10, true);
      Key += 'i';
      Key += std::to_string(InputValue.Integer.getBitWidth());
      Key += ':';
      Key.append(Text.data(), Text.size());
      return;
    }
    case Value::Kind::Float: {
      APInt Bits = InputValue.Float.bitcastToAPInt();
      SmallString<32> Text;
      Bits.toString(Text, 16, false);
      Key += 'f';
      Key += std::to_string(Bits.getBitWidth());
      Key += ':';
      Key.append(Text.data(), Text.size());
      return;
    }
    case Value::Kind::Aggregate: {
      Key += "a[";
      for (const Value &Element : InputValue.Elements) {
        appendValueKey(Key, Element);
        Key += ',';
      }
      Key += ']';
      return;
    }
    }
    llvm_unreachable("unknown meta value kind");
  }

  std::string makeCacheKey(StringRef Name, ArrayRef<Value> Arguments) const {
    std::string Key = Name.str();
    for (const Value &Argument : Arguments) {
      Key += ':';
      appendValueKey(Key, Argument);
    }
    return Key;
  }

  Expected<Value> evaluate(StringRef Name, ArrayRef<Value> Arguments) {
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
    auto Inserted = Cache.try_emplace(std::move(Key), std::move(*Result));
    return Inserted.first->second;
  }

  Expected<ParsedFunction *>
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
      if (Tokens.getToken(Start).Kind == TokenKind::LocalName &&
          Start.getRawEncoding() != Last.getRawEncoding() &&
          Tokens.getToken(TokenIndex(Start.getRawEncoding() + 1)).Kind ==
              TokenKind::Equal)
        ++Parsed->ValueCount;
    }
    if (Parsed->Blocks.empty())
      Parsed->Blocks.push_back(Block{"entry", {}});
    Slot = std::move(Parsed);
    return Slot.get();
  }

  Expected<Value> evaluateDefinition(const MetaFunctionDefinition &Definition,
                                     ArrayRef<Value> Arguments) {
    auto FunctionOrErr = parseFunction(Definition);
    if (!FunctionOrErr)
      return FunctionOrErr.takeError();
    ParsedFunction &Function = **FunctionOrErr;
    if (Function.ParameterNames.size() != Arguments.size())
      return error("meta function '" + Definition.Name +
                   "' argument count mismatch");
    const TokenizedBuffer &Tokens = *Definition.Tokens;
    ValueMap Values;
    Values.reserve(Function.ParameterNames.size() + Function.ValueCount);
    for (size_t I = 0; I != Arguments.size(); ++I) {
      unsigned EncodedType = Function.ParameterTypes[I];
      Value Value = Arguments[I];
      if ((EncodedType & 0x80000000u) == 0 &&
          Value.Kind == Value::Kind::Integer)
        Value.Integer = Value.Integer.sextOrTrunc(EncodedType);
      Values[Function.ParameterNames[I]] = std::move(Value);
    }
    DenseMap<uint64_t, Value> Memory;
    uint64_t NextAddress = 1;
    ActiveTokens = &Tokens;
    ActiveFunctionName = Definition.Name;

    unsigned BlockIndex = 0;
    StringRef Predecessor;
    unsigned Steps = 0;
    while (Steps++ < 1000000) {
      if (BlockIndex >= Function.Blocks.size())
        return error("meta function '" + Definition.Name +
                     "' has no return block");
      Block &Block = Function.Blocks[BlockIndex];
      bool Returned = false;
      bool Branched = false;
      unsigned NextBlock = 0;
      StringRef NextPredecessor;
      for (const Instruction &Instruction : Block.Instructions) {
        TokenCursor Cursor(Tokens, Instruction.Begin, Instruction.End);
        StringRef ResultName;
        if (Cursor.at(TokenKind::LocalName) &&
            Cursor.peek(1).Kind == TokenKind::Equal) {
          ResultName = Cursor.spelling().drop_front();
          Cursor.advance(2);
        }
        if (Cursor.atEnd())
          continue;
        StringRef Opcode = Cursor.spelling();
        TokenIndex Location = Cursor.getIndex();
        Cursor.advance();

        if (Opcode == "ret") {
          TypeInfo Type;
          if (!parseType(Cursor, Type))
            return errorAt("expected a meta return type", Location);
          if (Type.isVoid())
            return Value::integer(APInt(1, 0));
          auto Value =
              parseValue(Cursor, Type, Values, Memory, NextAddress, Location);
          if (!Value)
            return Value.takeError();
          return std::move(*Value);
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
          StringRef TrueTarget = Cursor.spelling().drop_front();
          Cursor.advance();
          Cursor.consume(TokenKind::Comma);
          Cursor.consumeKeyword("label");
          if (!Cursor.at(TokenKind::LocalName))
            return errorAt("expected a branch target", Location);
          StringRef FalseTarget = Cursor.spelling().drop_front();
          StringRef Target =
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
            StringRef Label = Cursor.spelling().drop_front();
            Cursor.advance();
            Cursor.consume(TokenKind::RBracket);
            if (Label == Predecessor) {
              Selected = std::move(*Value);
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
          StringRef Predicate = Cursor.spelling();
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
            APFloat::cmpResult Cmp = Lhs->Float.compare(Rhs->Float);
            bool Unordered = Cmp == APFloat::cmpUnordered;
            bool Equal = Cmp == APFloat::cmpEqual;
            bool Less = Cmp == APFloat::cmpLessThan;
            bool Greater = Cmp == APFloat::cmpGreaterThan;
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
          Values[ResultName] = Value::integer(APInt(1, Result ? 1 : 0));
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
                                   ? std::move(*TrueValue)
                                   : std::move(*FalseValue);
          continue;
        }
        if (Opcode == "call") {
          auto Value =
              evaluateCall(Cursor, Values, Memory, NextAddress, Location);
          if (!Value)
            return Value.takeError();
          if (!ResultName.empty())
            Values[ResultName] = std::move(*Value);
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
          StringRef Target = Cursor.spelling().drop_front();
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
              StringRef CaseTarget = Cursor.spelling().drop_front();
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
          StringRef Target;
          if (Cursor.consume(TokenKind::LBracket)) {
            uint64_t Wanted = Address->Integer.getZExtValue();
            while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
              if (Cursor.consumeKeyword("label") &&
                  Cursor.at(TokenKind::LocalName)) {
                StringRef Label = Cursor.spelling().drop_front();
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
          Values[ResultName] = std::move(Aggregate->Elements[Index]);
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
          std::vector<Value> Elements = std::move(Aggregate->Elements);
          while (Elements.size() <= Index)
            Elements.push_back(zeroValue(TypeInfo()));
          Elements[Index] = std::move(*Element);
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
          Values[ResultName] = std::move(Vector->Elements[Position]);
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
          std::vector<Value> Elements = std::move(Vector->Elements);
          while (Elements.size() <= Position)
            Elements.push_back(zeroValue(TypeInfo()));
          Elements[Position] = std::move(*Element);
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
          size_t FirstCount = First->Elements.size();
          size_t CombinedCount = FirstCount + Second->Elements.size();
          std::vector<Value> Result;
          Result.reserve(Mask->Elements.size());
          for (const Value &Entry : Mask->Elements) {
            if (Entry.Kind != Value::Kind::Integer)
              return errorAt("shuffle mask must contain integers", Location);
            uint64_t Index = Entry.Integer.getZExtValue();
            if ((Entry.Integer.getBitWidth() > 0 &&
                 Entry.Integer.isAllOnes()) ||
                Index >= CombinedCount) {
              Result.push_back(zeroValue(TypeInfo()));
              continue;
            }
            Result.push_back(Index < FirstCount
                                 ? First->Elements[Index]
                                 : Second->Elements[Index - FirstCount]);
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
          Values[ResultName] = Value::integer(APInt(64, Address));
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
          Memory[Pointer->Integer.getZExtValue()] = std::move(*Value);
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
              auto Size = Layout.typeSize(*Current);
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
            if ((Current->IsArray || Current->IsVector) &&
                Current->Elements.size() == 1) {
              auto Size = Layout.typeSize(Current->Elements[0]);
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
            auto FieldOffset = Layout.structFieldOffset(*Current, IndexValue);
            if (!FieldOffset)
              return errorAt(
                  "cannot compute getelementptr offset for this type",
                  Location);
            Offset += *FieldOffset;
            Current = &Current->Elements[IndexValue];
          }
          uint64_t Address = Pointer->Kind == Value::Kind::Integer
                                 ? Pointer->Integer.getZExtValue()
                                 : 0;
          Values[ResultName] = Value::integer(APInt(64, Address + Offset));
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
          Values[ResultName] = std::move(*Value);
          continue;
        }

        StringRef Operation = Opcode;
        while (Cursor.at(TokenKind::Identifier) &&
               StringSwitch<bool>(Cursor.spelling())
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
          APFloat Result = Operand->Float;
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
          APFloat Value = Lhs->Float;
          APFloat::opStatus Status = APFloat::opOK;
          if (Operation == "fadd")
            Status = Value.add(Rhs->Float, APFloat::rmNearestTiesToEven);
          else if (Operation == "fsub")
            Status = Value.subtract(Rhs->Float, APFloat::rmNearestTiesToEven);
          else if (Operation == "fmul")
            Status = Value.multiply(Rhs->Float, APFloat::rmNearestTiesToEven);
          else if (Operation == "fdiv")
            Status = Value.divide(Rhs->Float, APFloat::rmNearestTiesToEven);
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
          bool TargetIntegerLike = Target.Kind == TypeInfo::Kind::Integer ||
                                   Target.Kind == TypeInfo::Kind::Pointer;
          if (Lhs->Kind == Value::Kind::Integer && TargetIntegerLike) {
            unsigned SourceBits = Lhs->Integer.getBitWidth();
            unsigned TargetBits = widthOf(Target);
            if (Operation == "trunc" && TargetBits >= SourceBits)
              return errorAt(
                  "trunc destination type is not narrower than its source",
                  Location);
            if ((Operation == "zext" || Operation == "sext") &&
                TargetBits <= SourceBits)
              return errorAt(
                  Operation == "zext"
                      ? "zext destination type is not wider than its source"
                      : "sext destination type is not wider than its source",
                  Location);
            APInt Result = Lhs->Integer;
            if (Operation == "zext" || Operation == "ptrtoint" ||
                Operation == "ptrtoaddr" || Operation == "inttoptr" ||
                Operation == "addrspacecast")
              Result = Result.zextOrTrunc(TargetBits);
            else if (Operation == "sext")
              Result = Result.sext(TargetBits);
            else if (Operation == "trunc")
              Result = Result.trunc(TargetBits);
            else
              Result = Result.sextOrTrunc(TargetBits);
            Values[ResultName] = Value::integer(std::move(Result));
          } else if (Lhs->Kind == Value::Kind::Float &&
                     Target.Kind == TypeInfo::Kind::Float) {
            APFloat Result = Lhs->Float;
            bool LosesInfo = false;
            Result.convert(floatSemantics(Target.FloatKind),
                           APFloat::rmNearestTiesToEven, &LosesInfo);
            Values[ResultName] = Value::floating(std::move(Result));
          } else if (Operation == "bitcast") {
            if (Lhs->Kind == Value::Kind::Float &&
                Target.Kind == TypeInfo::Kind::Integer) {
              APInt Bits = Lhs->Float.bitcastToAPInt();
              Values[ResultName] =
                  Value::integer(Bits.sextOrTrunc(Target.Bits));
            } else if (Lhs->Kind == Value::Kind::Integer &&
                       Target.Kind == TypeInfo::Kind::Float) {
              APInt Bits = Lhs->Integer;
              unsigned Width = APFloat::semanticsSizeInBits(
                  floatSemantics(Target.FloatKind));
              APFloat Value(floatSemantics(Target.FloatKind),
                            Bits.sextOrTrunc(Width));
              Values[ResultName] = Value::floating(std::move(Value));
            } else {
              Values[ResultName] = std::move(*Lhs);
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
          APFloat Value(floatSemantics(Target.FloatKind));
          Value.convertFromAPInt(Lhs->Integer, Operation == "sitofp",
                                 APFloat::rmNearestTiesToEven);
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
          APSInt Result(Target.Bits, Operation == "fptoui");
          bool Exact = false;
          Lhs->Float.convertToInteger(Result, APFloat::rmTowardZero, &Exact);
          Values[ResultName] =
              Value::integer(APInt(Target.Bits, Result.getZExtValue()));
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
        APInt Result(widthOf(Type), 0);
        if (Operation == "add")
          Result = Lhs->Integer + Rhs->Integer;
        else if (Operation == "sub")
          Result = Lhs->Integer - Rhs->Integer;
        else if (Operation == "mul")
          Result = Lhs->Integer * Rhs->Integer;
        else if (Operation == "udiv")
          Result = Rhs->Integer.isZero() ? APInt(widthOf(Type), 0)
                                         : Lhs->Integer.udiv(Rhs->Integer);
        else if (Operation == "sdiv")
          Result = Rhs->Integer.isZero() ? APInt(widthOf(Type), 0)
                                         : Lhs->Integer.sdiv(Rhs->Integer);
        else if (Operation == "urem")
          Result = Rhs->Integer.isZero() ? APInt(widthOf(Type), 0)
                                         : Lhs->Integer.urem(Rhs->Integer);
        else if (Operation == "srem")
          Result = Rhs->Integer.isZero() ? APInt(widthOf(Type), 0)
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
          return Value::integer(APInt(1, 0));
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

  unsigned widthOf(const TypeInfo &Type) {
    if (Type.isPointer()) {
      auto Size = Layout.typeSize(Type);
      if (Size)
        return static_cast<unsigned>(*Size * 8);
      return Type.Bits ? Type.Bits : 64;
    }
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
      Type.Kind = TypeInfo::Kind::Pointer;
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
      Type.IsArray = true;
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
        Type.IsVector = true;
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
    if (Cursor.at(TokenKind::LocalName)) {
      Type.Kind = TypeInfo::Kind::Aggregate;
      Cursor.advance();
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
      Type.Bits = APFloat::semanticsSizeInBits(floatSemantics(Kind));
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

  Expected<APFloat> parseFloat(StringRef Spelling,
                               const fltSemantics &Semantics,
                               TokenIndex Location) {
    APFloat Value(Semantics);
    if (Spelling.starts_with("f0x") || Spelling.starts_with("f0X")) {
      StringRef Digits = Spelling.drop_front(3);
      unsigned Bits = APFloat::semanticsSizeInBits(Semantics);
      if (Digits.size() * 4 != Bits ||
          !all_of(Digits, [](char C) { return isHexDigit(C); }))
        return errorAt("invalid floating-point meta value", Location);
      Value = APFloat(Semantics, APInt(Bits, Digits, 16));
      return Value;
    }
    if (Spelling.starts_with("0x") && Spelling.size() > 2) {
      StringRef Pattern = Spelling.drop_front(2);
      unsigned Bits = APFloat::semanticsSizeInBits(Semantics);
      if (Pattern.size() * 4 == Bits &&
          all_of(Pattern, [](char C) { return isHexDigit(C); })) {
        Value = APFloat(Semantics, APInt(Bits, Pattern, 16));
        return Value;
      }
    }
    Expected<APFloat::opStatus> Status =
        Value.convertFromString(Spelling, APFloat::rmNearestTiesToEven);
    if (!Status) {
      consumeError(Status.takeError());
      return errorAt("invalid floating-point meta value", Location);
    }
    return Value;
  }

  Expected<Value> parseValue(TokenCursor &Cursor, const TypeInfo &Type,
                             const ValueMap &Values,
                             DenseMap<uint64_t, Value> &Memory,
                             uint64_t &NextAddress, TokenIndex Location) {
    if (Cursor.at(TokenKind::LocalName)) {
      StringRef Name = Cursor.spelling().drop_front();
      Cursor.advance();
      auto Found = Values.find(Name);
      if (Found == Values.end())
        return errorAt("unknown meta value '%" + Name.str() + "'", Location);
      return Found->second;
    }
    if (Cursor.at(TokenKind::MetaName)) {
      StringRef Name = Cursor.spelling().drop_front();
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
      StringRef FunctionName;
      if (Cursor.at(TokenKind::GlobalName)) {
        FunctionName = Cursor.spelling().drop_front();
        Cursor.advance();
      }
      Cursor.consume(TokenKind::Comma);
      StringRef BlockName;
      if (Cursor.at(TokenKind::LocalName)) {
        BlockName = Cursor.spelling().drop_front();
        Cursor.advance();
      }
      Cursor.consume(TokenKind::RParen);
      if (FunctionName.empty())
        FunctionName = ActiveFunctionName;
      return Value::integer(
          APInt(64, blockAddressValue(FunctionName, BlockName)));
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
        StringRef Spelling = Cursor.spelling();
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
        APFloat Value = APFloat::getZero(floatSemantics(Type.FloatKind));
        if (Truth)
          Value.convertFromAPInt(APInt(1, 1), false,
                                 APFloat::rmNearestTiesToEven);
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
      return Value::integer(APInt(Type.Bits ? Type.Bits : 1, Truth ? 1 : 0));
    }
    if (Cursor.atKeyword("undef") || Cursor.atKeyword("poison")) {
      Cursor.advance();
      return zeroValue(Type);
    }
    if (!Cursor.at(TokenKind::Integer))
      return errorAt("expected an integer meta value", Location);
    StringRef Text = Cursor.spelling();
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
    APInt Value(Type.Bits ? Type.Bits : 64, Text, Radix);
    if (Negated)
      Value = -Value;
    return Value::integer(std::move(Value));
  }

  Expected<Value> parseAggregate(TokenCursor &Cursor, const ValueMap &Values,
                                 DenseMap<uint64_t, Value> &Memory,
                                 uint64_t &NextAddress, TokenIndex Location) {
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
      Elements.push_back(std::move(*Value));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(Closer);
    if (Packed)
      Cursor.consume(TokenKind::Greater);
    return Value::aggregate(std::move(Elements));
  }

  Expected<Value> evaluateCall(TokenCursor &Cursor, const ValueMap &Values,
                               DenseMap<uint64_t, Value> &Memory,
                               uint64_t &NextAddress, TokenIndex Location) {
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
    StringRef Callee = Cursor.spelling().drop_front();
    Cursor.advance();
    SmallVector<Value, 4> Arguments;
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
      Arguments.push_back(std::move(*Value));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    auto Result = evaluate(Callee, Arguments);
    if (!Result)
      return Result.takeError();
    if (!ReturnType.isVoid() && !ReturnType.isAggregate()) {
      if (ReturnType.isFloat() && Result->Kind == Value::Kind::Integer) {
        APFloat Value(floatSemantics(ReturnType.FloatKind), Result->Integer);
        return Value::floating(std::move(Value));
      }
      if (ReturnType.isInteger() && Result->Kind == Value::Kind::Float) {
        APSInt Converted(ReturnType.Bits, false);
        bool Exact = false;
        Result->Float.convertToInteger(Converted, APFloat::rmTowardZero,
                                       &Exact);
        return Value::integer(APInt(ReturnType.Bits, Converted.getZExtValue()));
      }
    }
    return Result;
  }
};

Interpreter::Interpreter(InterpreterHost &Host, DiagnosticEngine &Diagnostics)
    : P(std::make_unique<Impl>(Host, Diagnostics)) {}

Interpreter::~Interpreter() = default;

Expected<APInt> Interpreter::evaluate(StringRef Name,
                                      ArrayRef<APInt> Arguments) {
  SmallVector<Value, 4> Converted;
  for (const APInt &Argument : Arguments)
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
