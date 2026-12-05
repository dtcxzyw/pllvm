// SPDX-License-Identifier: Apache-2.0
#include "JITExecutorInternal.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/Support/Error.h"

#include <cassert>
#include <string>
#include <utility>

namespace pllvm::meta {

static bool isNestedBuilderCall(TokenCursor &Cursor) {
  if (!Cursor.at(TokenKind::GlobalName) ||
      Cursor.peek(1).Kind != TokenKind::LParen)
    return false;
  return stripSigil(Cursor.spelling()).starts_with("pllvm.");
}

static const llvm::fltSemantics &metaFloatSemantics(semir::FloatKind Kind) {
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
  llvm_unreachable("unknown meta floating-point kind");
}

builder::Handle Compiler::zeroMetaValue(const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Void:
    return Emitter->boxConstant(Value::integer(llvm::APInt(64, 0)));
  case MetaType::Kind::Integer:
    return Emitter->boxConstant(
        Value::integer(llvm::APInt(Type.Bits ? Type.Bits : 64, 0)));
  case MetaType::Kind::Float:
    return Emitter->boxConstant(Value::floating(
        llvm::APFloat::getZero(metaFloatSemantics(Type.FloatKind))));
  case MetaType::Kind::Pointer:
    return Emitter->boxConstant(Value::integer(llvm::APInt(64, 0)));
  case MetaType::Kind::Aggregate: {
    llvm::SmallVector<builder::Handle, 4> Elements;
    if (Type.IsArray || Type.IsVector) {
      if (!Type.Elements.empty())
        for (uint64_t I = 0; I != Type.ArrayCount; ++I)
          Elements.push_back(zeroMetaValue(Type.Elements.front()));
    } else {
      for (const MetaType &Element : Type.Elements)
        Elements.push_back(zeroMetaValue(Element));
    }
    return Emitter->emitList(Current, Elements);
  }
  }
  llvm_unreachable("unknown meta type kind");
}

static bool isValueAbiCall(llvm::StringRef Callee, unsigned &ParamCount) {
  if (Callee == "pllvm.meta.value_text_length" ||
      Callee == "pllvm.meta.value_text_data" ||
      Callee == "pllvm.meta.value_integer_data" ||
      Callee == "pllvm.meta.value_float_data" ||
      Callee == "pllvm.meta.value_kind" ||
      Callee == "pllvm.meta.value_element_count" ||
      Callee == "pllvm.value_text_length" ||
      Callee == "pllvm.value_text_data" ||
      Callee == "pllvm.value_integer_data" ||
      Callee == "pllvm.value_float_data" || Callee == "pllvm.value_kind" ||
      Callee == "pllvm.value_element_count") {
    ParamCount = 1;
    return true;
  }
  if (Callee == "pllvm.meta.value_element" || Callee == "pllvm.value_element") {
    ParamCount = 2;
    return true;
  }
  return false;
}

static std::optional<uint64_t> parseSwitchCase(TokenCursor &Cursor) {
  bool Negative = Cursor.at(TokenKind::Minus);
  if (Negative)
    Cursor.advance();
  if (!Cursor.at(TokenKind::Integer))
    return std::nullopt;
  llvm::StringRef Text = Cursor.spelling();
  if (!Negative && Text.starts_with("-")) {
    Negative = true;
    Text = Text.drop_front();
  }
  uint64_t Value = 0;
  if (Text.getAsInteger(10, Value))
    return std::nullopt;
  Cursor.advance();
  return Negative ? -Value : Value;
}

llvm::Expected<bool> Compiler::compileBody(const FunctionDefinition &Definition,
                                           builder::Handle Function,
                                           builder::Handle Entry,
                                           llvm::ArrayRef<Value> Arguments,
                                           unsigned &ParameterCount) {
  assert(Emitter && "compiler emitter must be configured before lowering");
  CurrentDefinition = &Definition;
  llvm::ArrayRef<Parameter> ParameterList = Definition.Parameters;
  llvm::SmallVector<Parameter, 0> ParsedParameters;
  if (ParameterList.empty()) {
    auto Parsed = parseParameters(*Definition.Tokens, Definition.ParamsBegin,
                                  Definition.ParamsEnd, false);
    if (!Parsed)
      return Parsed.takeError();
    ParsedParameters = std::move(*Parsed);
    ParameterList = ParsedParameters;
  }
  ParameterCount = ParameterList.size();
  if (ParameterList.size() != Arguments.size())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta argument count mismatch");
  builder::Handle ArgsPointer = Builder.parameter(Entry, Ptr, "args");
  for (size_t I = 0; I != ParameterList.size(); ++I) {
    builder::Handle Index = Builder.constantInteger(I64, I);
    builder::Handle Slot = Builder.gep(Entry, I64, ArgsPointer, {Index});
    builder::Handle Value = Builder.load(Entry, I64, Slot);
    if (Value == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot load meta argument");
    Values[ParameterList[I].Name] = Value;
  }

  Blocks["entry"] = Entry;
  {
    TokenCursor Scan(*Definition.Tokens,
                     TokenIndex(Definition.BodyOpen.getRawEncoding() + 1),
                     Definition.BodyClose);
    while (!Scan.atEnd()) {
      // Labels inside a quote belong to the fragment, not to the meta
      // function. Skip the quoted region so its blocks are not created here.
      if (Scan.at(TokenKind::Identifier) && Scan.spelling() == "quote" &&
          Scan.peek(1).Kind == TokenKind::LBrace) {
        Scan.advance(2);
        unsigned Depth = 1;
        while (!Scan.atEnd() && Depth != 0) {
          if (Scan.at(TokenKind::LBrace))
            ++Depth;
          else if (Scan.at(TokenKind::RBrace))
            --Depth;
          Scan.advance();
        }
        continue;
      }
      if (Scan.at(TokenKind::Identifier) &&
          Scan.peek(1).Kind == TokenKind::Colon) {
        llvm::StringRef Label = Scan.spelling();
        Scan.advance(2);
        auto Inserted = Blocks.try_emplace(Label);
        if (Inserted.second) {
          builder::Handle Block = Builder.block(Function, Label);
          if (Block == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot create meta block");
          Inserted.first->second = Block;
        }
        continue;
      }
      Scan.advance();
    }
  }

  Current = Entry;
  bool CurrentTerminated = false;
  builder::Handle ImplicitQuote = builder::InvalidHandle;
  bool HasImplicitQuote = false;
  bool SawReturn = false;
  TokenCursor Body(*Definition.Tokens,
                   TokenIndex(Definition.BodyOpen.getRawEncoding() + 1),
                   Definition.BodyClose);
  while (!Body.atEnd()) {
    if (Body.at(TokenKind::Identifier) &&
        Body.peek(1).Kind == TokenKind::Colon) {
      llvm::StringRef Label = Body.spelling();
      auto Found = Blocks.find(Label);
      if (Found == Blocks.end())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "unknown meta block");
      if (Found->second != Current) {
        if (!CurrentTerminated) {
          if (Definition.AccumulateQuoteStatements && HasImplicitQuote) {
            Builder.ret(Current, ImplicitQuote);
          } else {
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "meta block fell off the end without a terminator");
          }
        }
        Current = Found->second;
        CurrentTerminated = false;
        ImplicitQuote = builder::InvalidHandle;
        HasImplicitQuote = false;
      }
      Body.advance(2);
      continue;
    }
    if (Body.atKeyword("const") || Body.atKeyword("static_assert")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("quote")) {
      if (evaluateQuote(Body, ImplicitQuote, HasImplicitQuote, true) ==
          builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       CompileError.empty()
                                           ? "cannot evaluate quote"
                                           : CompileError.c_str());
      continue;
    }
    if (Body.atKeyword("ret")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      if (Body.atKeyword("void")) {
        Body.advance();
        // The JIT wrapper always returns i64; use a zero handle for a void
        // meta result.
        builder::Handle Zero = Builder.constantInteger(I64, 0);
        Builder.ret(Current, Zero);
      } else {
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        // `ret type <spelling>` returns the type as a meta value. Parsing it
        // through the scalar-type path would consume the `type` keyword and
        // leave an aggregate spelling to be read as a value list. A `%value`
        // after `type` is a meta handle, not a type spelling.
        bool TypeKeyword = Body.atKeyword("type");
        bool TypeValue =
            TypeKeyword && (Body.peek(1).Kind == TokenKind::MetaName ||
                            Body.peek(1).Kind == TokenKind::LocalName);
        if (TypeValue)
          Body.advance();
        else if (!TypeKeyword)
          readScalarType(Body, ValueBits, ValueFloat);
        if (Body.atKeyword("quote")) {
          builder::Handle Quote =
              evaluateQuote(Body, ImplicitQuote, HasImplicitQuote, false);
          if (Quote == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           CompileError.empty()
                                               ? "cannot evaluate quote"
                                               : CompileError.c_str());
          Builder.ret(Current, Quote);
        } else {
          auto Value = operand(Body, ValueBits, ValueFloat);
          if (!Value || Builder.ret(Current, *Value) != builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot emit return");
        }
      }
      SawReturn = true;
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("unreachable")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      Builder.unreachable(Current);
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("store")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      unsigned ValueBits = 0;
      unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
      readScalarType(Body, ValueBits, ValueFloat);
      auto Value = operand(Body, ValueBits, ValueFloat);
      if (!Value || !Body.consume(TokenKind::Comma))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed store");
      if (Body.at(TokenKind::Identifier))
        skipType(Body);
      auto Pointer = operand(Body);
      if (!Pointer ||
          Builder.store(Current, *Value, *Pointer) != builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit store");
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("br")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      if (Body.consumeKeyword("label")) {
        if (!Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected branch target");
        llvm::StringRef Target = stripSigil(Body.spelling());
        Body.advance();
        auto Found = Blocks.find(Target);
        if (Found == Blocks.end() ||
            Builder.br(Current, Found->second) != builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit branch");
        CurrentTerminated = true;
      } else {
        unsigned ConditionBits = 0;
        unsigned ConditionFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ConditionBits, ConditionFloat);
        auto Condition = operand(Body, ConditionBits, ConditionFloat);
        if (!Condition || !Body.consume(TokenKind::Comma) ||
            !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed conditional branch");
        llvm::StringRef YesName = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::Comma) || !Body.consumeKeyword("label") ||
            !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed conditional branch");
        llvm::StringRef NoName = stripSigil(Body.spelling());
        Body.advance();
        auto Yes = Blocks.find(YesName);
        auto No = Blocks.find(NoName);
        if (Yes == Blocks.end() || No == Blocks.end())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown branch target");
        builder::Handle Truthy = Emitter->emitTruthy(Current, *Condition);
        if (Truthy == builder::InvalidHandle ||
            Builder.condBr(Current, Truthy, Yes->second, No->second) !=
                builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit conditional branch");
        CurrentTerminated = true;
      }
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("switch")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      unsigned ConditionBits = 0;
      unsigned ConditionFloat = static_cast<unsigned>(FloatKind::Double);
      readScalarType(Body, ConditionBits, ConditionFloat);
      auto Condition = operand(Body, ConditionBits, ConditionFloat);
      if (!Condition || !Body.consume(TokenKind::Comma) ||
          !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed switch");
      llvm::StringRef DefaultName = stripSigil(Body.spelling());
      Body.advance();
      auto Default = Blocks.find(DefaultName);
      if (Default == Blocks.end())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "unknown switch default");
      if (!Body.consume(TokenKind::LBracket))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected '[' in switch");

      llvm::SmallVector<builder::Handle, 4> CaseValues;
      llvm::SmallVector<builder::Handle, 4> CaseBlocks;
      while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
        unsigned CaseBits = 0;
        unsigned CaseFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, CaseBits, CaseFloat);
        auto CaseValue = parseSwitchCase(Body);
        if (!CaseValue || !Body.consume(TokenKind::Comma) ||
            !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed switch case");
        llvm::StringRef CaseName = stripSigil(Body.spelling());
        Body.advance();
        auto CaseBlock = Blocks.find(CaseName);
        if (CaseBlock == Blocks.end())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown switch case target");
        builder::Handle Constant = Builder.constantInteger(I64, *CaseValue);
        if (Constant == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit switch case");
        CaseValues.push_back(Constant);
        CaseBlocks.push_back(CaseBlock->second);
        Body.consume(TokenKind::Comma);
      }
      if (!Body.consume(TokenKind::RBracket))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected ']' in switch");

      builder::Handle RawCondition =
          Emitter->emitIntegerData(Current, *Condition);
      if (RawCondition == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit switch condition");
      if (Builder.switchInst(Current, RawCondition, Default->second, CaseValues,
                             CaseBlocks) == builder::InvalidHandle) {
        std::string Message = "cannot emit switch";
        if (!Builder.lastError().empty())
          Message += ": " + Builder.lastError().str();
        return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                       Message.c_str());
      }
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.at(TokenKind::LocalName) || Body.at(TokenKind::MetaName)) {
      if (Body.peek(1).Kind != TokenKind::Equal) {
        Body.advance();
        continue;
      }
      llvm::StringRef Result = stripSigil(Body.spelling());
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance(2);
      if (Body.atKeyword("quote")) {
        builder::Handle Quote =
            evaluateQuote(Body, ImplicitQuote, HasImplicitQuote, false);
        if (Quote == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         CompileError.empty()
                                             ? "cannot evaluate quote"
                                             : CompileError.c_str());
        Values[Result] = Quote;
        while (!Body.atEnd() &&
               Body.getTokens().getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
      llvm::StringRef Opcode = Body.spelling();
      Body.advance();
      builder::Handle Value = builder::InvalidHandle;
      if (Opcode == "alloca") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        Value = Builder.createAlloca(Current, I64);
        if (Value != builder::InvalidHandle)
          RawPointers.insert(Value);
      } else if (Opcode == "load") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        Body.consume(TokenKind::Comma);
        auto Pointer = operand(Body);
        if (!Pointer)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed load");
        Value = Builder.load(Current, I64, *Pointer);
      } else if (Opcode == "icmp") {
        llvm::StringRef Predicate = Body.spelling();
        Body.advance();
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed icmp");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed icmp");
        unsigned Pred = 0;
        if (Predicate == "eq")
          Pred = llvm::CmpInst::ICMP_EQ;
        else if (Predicate == "ne")
          Pred = llvm::CmpInst::ICMP_NE;
        else if (Predicate == "slt")
          Pred = llvm::CmpInst::ICMP_SLT;
        else if (Predicate == "sle")
          Pred = llvm::CmpInst::ICMP_SLE;
        else if (Predicate == "sgt")
          Pred = llvm::CmpInst::ICMP_SGT;
        else if (Predicate == "sge")
          Pred = llvm::CmpInst::ICMP_SGE;
        else if (Predicate == "ult")
          Pred = llvm::CmpInst::ICMP_ULT;
        else if (Predicate == "ule")
          Pred = llvm::CmpInst::ICMP_ULE;
        else if (Predicate == "ugt")
          Pred = llvm::CmpInst::ICMP_UGT;
        else if (Predicate == "uge")
          Pred = llvm::CmpInst::ICMP_UGE;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown icmp predicate");
        Value = Emitter->emitICmp(Current, Pred, *Lhs, *Rhs);
      } else if (Opcode == "fcmp") {
        llvm::StringRef Predicate = Body.spelling();
        Body.advance();
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed fcmp");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed fcmp");
        unsigned Pred = 0;
        if (Predicate == "oeq")
          Pred = llvm::CmpInst::FCMP_OEQ;
        else if (Predicate == "one")
          Pred = llvm::CmpInst::FCMP_ONE;
        else if (Predicate == "olt")
          Pred = llvm::CmpInst::FCMP_OLT;
        else if (Predicate == "ole")
          Pred = llvm::CmpInst::FCMP_OLE;
        else if (Predicate == "ogt")
          Pred = llvm::CmpInst::FCMP_OGT;
        else if (Predicate == "oge")
          Pred = llvm::CmpInst::FCMP_OGE;
        else if (Predicate == "ueq")
          Pred = llvm::CmpInst::FCMP_UEQ;
        else if (Predicate == "une")
          Pred = llvm::CmpInst::FCMP_UNE;
        else if (Predicate == "ult")
          Pred = llvm::CmpInst::FCMP_ULT;
        else if (Predicate == "ule")
          Pred = llvm::CmpInst::FCMP_ULE;
        else if (Predicate == "ugt")
          Pred = llvm::CmpInst::FCMP_UGT;
        else if (Predicate == "uge")
          Pred = llvm::CmpInst::FCMP_UGE;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown fcmp predicate");
        Value = Emitter->emitFCmp(Current, Pred, *Lhs, *Rhs);
      } else if (Opcode == "select") {
        auto Condition = operand(Body);
        if (!Condition || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        auto Yes = operand(Body);
        if (!Yes || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        auto No = operand(Body);
        if (!No)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        Value = Emitter->emitSelect(Current, *Condition, *Yes, *No);
      } else if (Opcode == "insertelement") {
        uint64_t Count = 0;
        bool IsFloat = false;
        unsigned Bits = 64;
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement type");
        builder::Handle Aggregate = builder::InvalidHandle;
        if (Body.atKeyword("zeroinitializer")) {
          Body.advance();
          Aggregate = Emitter->zeroVector(Count, IsFloat, Bits);
        } else {
          auto Found = operand(Body);
          if (!Found)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed insertelement");
          Aggregate = *Found;
        }
        if (!Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement");
        auto Element = operand(Body);
        if (!Element || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement");
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::Integer))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "insertelement needs a constant index");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = Emitter->emitInsert(Current, Aggregate, *Element,
                                    static_cast<unsigned>(Index));
      } else if (Opcode == "extractelement") {
        uint64_t Count = 0;
        bool IsFloat = false;
        unsigned Bits = 64;
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractelement type");
        auto Aggregate = operand(Body);
        if (!Aggregate || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractelement");
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::Integer))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "extractelement needs a constant index");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = Emitter->emitExtract(Current, *Aggregate,
                                     static_cast<unsigned>(Index));
      } else if (Opcode == "shufflevector") {
        uint64_t Count = 0;
        bool IsFloat = false;
        unsigned Bits = 64;
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector type");
        auto First = operand(Body);
        if (!First || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector");
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector type");
        auto Second = operand(Body);
        if (!Second || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector");
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector mask");
        auto Mask = operand(Body);
        if (!Mask)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector mask");
        Value = Emitter->emitShuffle(Current, *First, *Second, *Mask);
      } else if (Opcode == "extractvalue") {
        MetaType AggregateType;
        if (!parseMetaType(Body, AggregateType))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractvalue type");
        builder::Handle Aggregate = builder::InvalidHandle;
        if (Body.atKeyword("zeroinitializer") || Body.atKeyword("undef")) {
          Body.advance();
          Aggregate = zeroMetaValue(AggregateType);
        } else {
          auto Found = operand(Body);
          if (Found)
            Aggregate = *Found;
        }
        if (Aggregate == builder::InvalidHandle ||
            !Body.consume(TokenKind::Comma) || !Body.at(TokenKind::Integer))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractvalue");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = Emitter->emitExtract(Current, Aggregate,
                                     static_cast<unsigned>(Index));
      } else if (Opcode == "insertvalue") {
        MetaType AggregateType;
        if (!parseMetaType(Body, AggregateType))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue type");
        builder::Handle Aggregate = builder::InvalidHandle;
        if (Body.atKeyword("zeroinitializer") || Body.atKeyword("undef")) {
          Body.advance();
          Aggregate = zeroMetaValue(AggregateType);
        } else {
          auto Found = operand(Body);
          if (Found)
            Aggregate = *Found;
        }
        if (Aggregate == builder::InvalidHandle ||
            !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue");
        MetaType ElementType;
        if (!parseMetaType(Body, ElementType))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue element type");
        auto Element = operand(Body);
        if (!Element || !Body.consume(TokenKind::Comma) ||
            !Body.at(TokenKind::Integer))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = Emitter->emitInsert(Current, Aggregate, *Element,
                                    static_cast<unsigned>(Index));
      } else if (Opcode == "call") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::GlobalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected meta callee");
        llvm::StringRef Callee = stripSigil(Body.spelling());
        TokenIndex Location = Body.getIndex();
        Body.advance();
        if (!Body.consume(TokenKind::LParen))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected call arguments");
        llvm::SmallVector<builder::Handle, 4> Arguments;
        while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
          if (isNestedBuilderCall(Body))
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "nested builder calls are not supported; assign the result to "
                "a meta handle first");
          auto Argument = operand(Body);
          if (!Argument)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed call argument");
          Arguments.push_back(*Argument);
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        if (!Body.consume(TokenKind::RParen))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed call");
        unsigned AbiParams = 0;
        if (isValueAbiCall(Callee, AbiParams)) {
          if (Arguments.size() != AbiParams)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed value ABI call");
          if (Callee.ends_with("value_element") && Arguments.size() == 2)
            Arguments[1] = Emitter->emitIntegerData(Current, Arguments[1]);
          llvm::SmallVector<builder::Handle, 4> Params(AbiParams, I64);
          builder::Handle ResultType =
              Callee.ends_with("value_float_data")
                  ? Builder.floatType(
                        static_cast<unsigned>(semir::FloatKind::Double))
                  : I64;
          Value = Emitter->emitHostCall(Current, Callee, ResultType, Params,
                                        Arguments);
          if (Value != builder::InvalidHandle &&
              !Callee.ends_with("value_element")) {
            Value = Callee.ends_with("value_float_data")
                        ? Emitter->emitBoxFloat(Current, Value)
                        : Emitter->emitBoxInteger(Current, Value);
          }
        } else {
          Value =
              Emitter->emitRuntimeCall(Current, Callee, Arguments, Location);
        }
      } else if (Opcode == "phi") {
        unsigned PhiBits = 0;
        unsigned PhiFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, PhiBits, PhiFloat);
        llvm::SmallVector<builder::Handle, 4> Incoming;
        llvm::SmallVector<builder::Handle, 4> IncomingBlocks;
        llvm::SmallVector<std::pair<unsigned, llvm::StringRef>, 4> Deferred;
        while (Body.consume(TokenKind::LBracket)) {
          builder::Handle IncomingValue = builder::InvalidHandle;
          llvm::StringRef DeferredName;
          if (Body.at(TokenKind::LocalName) || Body.at(TokenKind::MetaName)) {
            llvm::StringRef Name = stripSigil(Body.spelling());
            auto Found = Values.find(Name);
            Body.advance();
            if (Found != Values.end()) {
              IncomingValue = Found->second;
            } else {
              DeferredName = Name;
              IncomingValue = Builder.constantInteger(I64, 0);
            }
          } else {
            auto Operand = operand(Body, PhiBits, PhiFloat);
            if (!Operand)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed phi");
            IncomingValue = *Operand;
          }
          if (!Body.consume(TokenKind::Comma) || !Body.at(TokenKind::LocalName))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed phi");
          llvm::StringRef Label = stripSigil(Body.spelling());
          Body.advance();
          if (!Body.consume(TokenKind::RBracket))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed phi");
          auto Block = Blocks.find(Label);
          if (Block == Blocks.end())
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "unknown phi block");
          Incoming.push_back(IncomingValue);
          IncomingBlocks.push_back(Block->second);
          if (!DeferredName.empty())
            Deferred.push_back({Incoming.size() - 1, DeferredName});
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        builder::Handle Phi =
            Builder.phi(Current, I64, Incoming, IncomingBlocks);
        if (Phi == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot create phi");
        for (auto &Entry : Deferred)
          DeferredPhiIncomings.push_back({Phi, Entry.first, Entry.second});
        Value = Phi;
      } else if (Opcode == "getelementptr") {
        while (Body.at(TokenKind::Identifier) &&
               (Body.spelling() == "inbounds" || Body.spelling() == "nusw" ||
                Body.spelling() == "nuw" || Body.spelling() == "nsw"))
          Body.advance();
        MetaType SourceType;
        if (!parseMetaType(Body, SourceType))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "expected a getelementptr source type");
        auto SourceSize = Layout.typeSize(SourceType);
        if (!SourceSize)
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "cannot compute getelementptr offset for this type");
        if (!Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed getelementptr");
        auto Base = operand(Body);
        if (!Base)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed getelementptr base");
        if (RawPointers.contains(*Base))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "getelementptr over an alloca pointer is not supported by the "
              "meta JIT");
        llvm::SmallVector<builder::Handle, 4> Indices;
        llvm::SmallVector<uint64_t, 4> Scales;
        uint64_t ConstantOffset = 0;
        bool FirstIndex = true;
        const MetaType *CurrentType = &SourceType;
        while (Body.consume(TokenKind::Comma)) {
          unsigned IndexBits = 0;
          unsigned IndexFloat = static_cast<unsigned>(FloatKind::Double);
          readScalarType(Body, IndexBits, IndexFloat);
          if (FirstIndex) {
            auto Index = operand(Body, IndexBits, IndexFloat);
            if (!Index)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed getelementptr index");
            Indices.push_back(*Index);
            Scales.push_back(*SourceSize);
            FirstIndex = false;
            continue;
          }
          if (!CurrentType->Complete)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "cannot compute getelementptr offset for this type");
          if ((CurrentType->IsArray || CurrentType->IsVector) &&
              CurrentType->Elements.size() == 1) {
            auto ElementSize = Layout.typeSize(CurrentType->Elements[0]);
            if (!ElementSize)
              return llvm::createStringError(
                  llvm::inconvertibleErrorCode(),
                  "cannot compute getelementptr offset for this type");
            auto Index = operand(Body, IndexBits, IndexFloat);
            if (!Index)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed getelementptr index");
            Indices.push_back(*Index);
            Scales.push_back(*ElementSize);
            CurrentType = &CurrentType->Elements[0];
            continue;
          }
          uint64_t IndexValue = 0;
          if (!readConstantIndex(Body, IndexValue))
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "getelementptr structure index must be a constant integer");
          if (IndexValue >= CurrentType->Elements.size()) {
            if (CurrentType->Elements.empty() && IndexValue == 0)
              continue;
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "getelementptr index out of range");
          }
          auto FieldOffset = Layout.structFieldOffset(*CurrentType, IndexValue);
          if (!FieldOffset)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "cannot compute getelementptr offset for this type");
          ConstantOffset += *FieldOffset;
          CurrentType = &CurrentType->Elements[IndexValue];
        }
        Value =
            Emitter->emitGep(Current, *Base, Indices, Scales, ConstantOffset);
        if (Value == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit getelementptr");
      } else if (Opcode == "trunc" || Opcode == "zext" || Opcode == "sext" ||
                 Opcode == "fptosi" || Opcode == "fptoui" ||
                 Opcode == "sitofp" || Opcode == "uitofp" ||
                 Opcode == "bitcast" || Opcode == "fptrunc" ||
                 Opcode == "fpext" || Opcode == "ptrtoint" ||
                 Opcode == "ptrtoaddr" || Opcode == "inttoptr" ||
                 Opcode == "addrspacecast") {
        llvm::StringRef SourceType;
        unsigned SourceFloat = static_cast<unsigned>(FloatKind::Double);
        unsigned SourceBits = 0;
        if (Body.at(TokenKind::Identifier)) {
          SourceType = Body.spelling();
          floatKindForName(SourceType, SourceFloat);
          (void)integerTypeBits(SourceType, SourceBits);
          skipType(Body);
        }
        auto Source = operand(Body, SourceBits, SourceFloat);
        if (!Source || !Body.consumeKeyword("to"))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cast");
        unsigned TargetFloat = static_cast<unsigned>(FloatKind::Double);
        unsigned Bits = 64;
        llvm::StringRef Target = Body.spelling();
        Body.advance();
        bool TargetIsFloat = floatKindForName(Target, TargetFloat);
        if (!TargetIsFloat)
          (void)integerTypeBits(Target, Bits);
        unsigned Kind = static_cast<unsigned>(CastKind::Integer);
        unsigned CastOpcode = llvm::Instruction::BitCast;
        if (Opcode == "trunc") {
          CastOpcode = llvm::Instruction::Trunc;
        } else if (Opcode == "zext") {
          CastOpcode = llvm::Instruction::ZExt;
        } else if (Opcode == "sext") {
          CastOpcode = llvm::Instruction::SExt;
        } else if (Opcode == "fptosi") {
          Kind = static_cast<unsigned>(CastKind::FloatToSignedInteger);
        } else if (Opcode == "fptoui") {
          Kind = static_cast<unsigned>(CastKind::FloatToUnsignedInteger);
        } else if (Opcode == "sitofp") {
          Kind = static_cast<unsigned>(CastKind::SignedIntegerToFloat);
        } else if (Opcode == "uitofp") {
          Kind = static_cast<unsigned>(CastKind::UnsignedIntegerToFloat);
        } else if (Opcode == "fptrunc" || Opcode == "fpext") {
          Kind = static_cast<unsigned>(CastKind::FloatToFloat);
        } else if (Opcode == "bitcast") {
          unsigned Ignored = 0;
          bool SourceIsFloat = floatKindForName(SourceType, Ignored);
          if (SourceIsFloat && !TargetIsFloat)
            Kind = static_cast<unsigned>(CastKind::FloatToIntegerBits);
          else if (!SourceIsFloat && TargetIsFloat)
            Kind = static_cast<unsigned>(CastKind::IntegerToFloatBits);
          else if (SourceIsFloat)
            Kind = static_cast<unsigned>(CastKind::FloatToFloat);
        }
        Value = Emitter->emitCast(Current, CastOpcode, *Source, Kind, Bits,
                                  SourceFloat, TargetFloat);
      } else {
        unsigned InstructionOpcode = 0;
        if (Opcode == "add")
          InstructionOpcode = llvm::Instruction::Add;
        else if (Opcode == "sub")
          InstructionOpcode = llvm::Instruction::Sub;
        else if (Opcode == "mul")
          InstructionOpcode = llvm::Instruction::Mul;
        else if (Opcode == "udiv")
          InstructionOpcode = llvm::Instruction::UDiv;
        else if (Opcode == "sdiv")
          InstructionOpcode = llvm::Instruction::SDiv;
        else if (Opcode == "urem")
          InstructionOpcode = llvm::Instruction::URem;
        else if (Opcode == "srem")
          InstructionOpcode = llvm::Instruction::SRem;
        else if (Opcode == "and")
          InstructionOpcode = llvm::Instruction::And;
        else if (Opcode == "or")
          InstructionOpcode = llvm::Instruction::Or;
        else if (Opcode == "xor")
          InstructionOpcode = llvm::Instruction::Xor;
        else if (Opcode == "shl")
          InstructionOpcode = llvm::Instruction::Shl;
        else if (Opcode == "lshr")
          InstructionOpcode = llvm::Instruction::LShr;
        else if (Opcode == "ashr")
          InstructionOpcode = llvm::Instruction::AShr;
        else if (Opcode == "fadd")
          InstructionOpcode = llvm::Instruction::FAdd;
        else if (Opcode == "fsub")
          InstructionOpcode = llvm::Instruction::FSub;
        else if (Opcode == "fmul")
          InstructionOpcode = llvm::Instruction::FMul;
        else if (Opcode == "fdiv")
          InstructionOpcode = llvm::Instruction::FDiv;
        else if (Opcode == "frem")
          InstructionOpcode = llvm::Instruction::FRem;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unsupported meta opcode '" + Opcode +
                                             "'");
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed binary operation");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed binary operation");
        Value = Emitter->emitBinary(Current, InstructionOpcode, *Lhs, *Rhs);
      }
      if (Value == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "meta instruction failed");
      Values[Result] = Value;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("call")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      if (Body.at(TokenKind::Identifier))
        skipType(Body);
      if (!Body.at(TokenKind::GlobalName))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected meta callee");
      llvm::StringRef Callee = stripSigil(Body.spelling());
      TokenIndex Location = Body.getIndex();
      Body.advance();
      if (!Body.consume(TokenKind::LParen))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected call arguments");
      llvm::SmallVector<builder::Handle, 4> Arguments;
      while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
        if (isNestedBuilderCall(Body))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "nested builder calls are not supported; assign the result to "
              "a meta handle first");
        auto Argument = operand(Body);
        if (!Argument)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed call argument");
        Arguments.push_back(*Argument);
        if (!Body.consume(TokenKind::Comma))
          break;
      }
      if (!Body.consume(TokenKind::RParen))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed call");
      unsigned AbiParams = 0;
      builder::Handle CallResult = builder::InvalidHandle;
      if (isValueAbiCall(Callee, AbiParams)) {
        if (Arguments.size() != AbiParams)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed value ABI call");
        if (Callee.ends_with("value_element") && Arguments.size() == 2)
          Arguments[1] = Emitter->emitIntegerData(Current, Arguments[1]);
        llvm::SmallVector<builder::Handle, 4> Params(AbiParams, I64);
        builder::Handle ResultType =
            Callee.ends_with("value_float_data")
                ? Builder.floatType(
                      static_cast<unsigned>(semir::FloatKind::Double))
                : I64;
        CallResult = Emitter->emitHostCall(Current, Callee, ResultType, Params,
                                           Arguments);
      } else {
        CallResult =
            Emitter->emitRuntimeCall(Current, Callee, Arguments, Location);
      }
      if (CallResult == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "call failed");
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    Body.advance();
  }

  if (!SawReturn && HasImplicitQuote) {
    if (!CurrentTerminated)
      Builder.ret(Current, ImplicitQuote);
    SawReturn = true;
  }
  if (!SawReturn && Definition.ReturnKind == ValueKind::Void) {
    builder::Handle Zero = Builder.constantInteger(I64, 0);
    if (!CurrentTerminated)
      Builder.ret(Current, Zero);
    SawReturn = true;
  }
  return SawReturn;
}

} // namespace pllvm::meta
