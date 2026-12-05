// SPDX-License-Identifier: Apache-2.0
#include "JITExecutorInternal.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/AtomicOrdering.h"
#include "llvm/Support/Error.h"

#include <algorithm>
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

llvm::Expected<builder::Handle> Compiler::unboxValue(builder::Handle Value,
                                                     const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Integer: {
    builder::Handle Raw = Emitter->emitIntegerData(Current, Value);
    if (Raw == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot unbox integer");
    unsigned Bits = Type.Bits ? Type.Bits : 64;
    if (Bits == 64)
      return Raw;
    if (Bits > 64)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "meta JIT cannot pass integers wider than 64 bits to an intrinsic");
    builder::Handle TypeHandle = Builder.integerType(Bits);
    builder::Handle Truncated =
        Builder.cast(llvm::Instruction::Trunc, Current, Raw, TypeHandle);
    if (Truncated == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot truncate intrinsic argument");
    return Truncated;
  }
  case MetaType::Kind::Float: {
    builder::Handle Raw = Emitter->emitFloatData(Current, Value);
    if (Raw == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot unbox float");
    builder::Handle TypeHandle = builderType(Type);
    if (TypeHandle == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "invalid intrinsic float type");
    if (Type.FloatKind == semir::FloatKind::Double)
      return Raw;
    if (Type.FloatKind == semir::FloatKind::X86_FP80 ||
        Type.FloatKind == semir::FloatKind::FP128 ||
        Type.FloatKind == semir::FloatKind::PPC_FP128)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "meta JIT cannot pass extended-precision floats to an intrinsic");
    builder::Handle Converted =
        Builder.cast(llvm::Instruction::FPTrunc, Current, Raw, TypeHandle);
    if (Converted == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot convert intrinsic float argument");
    return Converted;
  }
  case MetaType::Kind::Pointer:
    if (!RawPointers.contains(Value))
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "meta JIT intrinsic pointer argument must be an alloca or cast");
    return Value;
  case MetaType::Kind::Void:
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "void value cannot be an intrinsic argument");
  case MetaType::Kind::Aggregate:
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "meta JIT cannot pass aggregates to an intrinsic");
  }
  llvm_unreachable("unknown meta type kind");
}

llvm::Expected<builder::Handle> Compiler::boxRawValue(builder::Handle Value,
                                                      const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Integer: {
    unsigned Bits = Type.Bits ? Type.Bits : 64;
    return Emitter->emitBoxIntegerWidth(Current, Bits, Value);
  }
  case MetaType::Kind::Float: {
    builder::Handle Double =
        Builder.floatType(static_cast<unsigned>(semir::FloatKind::Double));
    builder::Handle Converted = Value;
    if (Type.FloatKind != semir::FloatKind::Double) {
      if (Type.FloatKind == semir::FloatKind::X86_FP80 ||
          Type.FloatKind == semir::FloatKind::FP128 ||
          Type.FloatKind == semir::FloatKind::PPC_FP128)
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "meta JIT cannot return extended-precision floats from an "
            "intrinsic");
      Converted =
          Builder.cast(llvm::Instruction::FPExt, Current, Value, Double);
      if (Converted == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot convert intrinsic float result");
    }
    return Emitter->emitBoxFloat(Current, Converted);
  }
  case MetaType::Kind::Pointer:
    RawPointers.insert(Value);
    return Value;
  case MetaType::Kind::Aggregate:
    return Value;
  case MetaType::Kind::Void:
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "void intrinsic result");
  }
  llvm_unreachable("unknown meta type kind");
}

llvm::Error Compiler::emitIntrinsicCall(TokenCursor &Cursor,
                                        const MetaType &ResultType,
                                        builder::Handle ResultTypeHandle,
                                        llvm::StringRef Callee,
                                        bool ResultIsVoid,
                                        builder::Handle &Value) {
  if (!Cursor.consume(TokenKind::LParen))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "expected intrinsic arguments");
  llvm::SmallVector<builder::Handle, 4> ArgumentTypes;
  llvm::SmallVector<builder::Handle, 4> Arguments;
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
    MetaType ArgumentType;
    if (!parseMetaType(Cursor, ArgumentType))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed intrinsic argument type");
    builder::Handle ArgumentTypeHandle = builderType(ArgumentType);
    if (ArgumentTypeHandle == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "invalid intrinsic argument type");
    builder::Handle RawArgument = builder::InvalidHandle;
    bool IsConstant = false;
    TokenCursor Probe = Cursor;
    bool Negative = Probe.at(TokenKind::Minus);
    if (Negative)
      Probe.advance();
    if (Probe.at(TokenKind::Integer) &&
        ArgumentType.Kind == MetaType::Kind::Integer) {
      llvm::APInt Integer;
      if (!parseIntegerLiteral(Probe.spelling(),
                               ArgumentType.Bits ? ArgumentType.Bits : 64,
                               Integer))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed intrinsic integer");
      if (Negative)
        Integer = -Integer;
      if (Integer.getBitWidth() > 64)
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "meta JIT cannot pass integers wider than 64 bits to an intrinsic");
      Probe.advance();
      Cursor = Probe;
      RawArgument =
          Builder.constantInteger(ArgumentTypeHandle, Integer.getZExtValue());
      IsConstant = true;
    } else if (Probe.atKeyword("true") || Probe.atKeyword("false")) {
      bool Value = Probe.atKeyword("true");
      Probe.advance();
      Cursor = Probe;
      RawArgument = Builder.constantInteger(ArgumentTypeHandle, Value ? 1 : 0);
      IsConstant = true;
    } else if (Probe.atKeyword("null") &&
               ArgumentType.Kind == MetaType::Kind::Pointer) {
      Probe.advance();
      Cursor = Probe;
      RawArgument = Builder.constantNull(ArgumentTypeHandle);
      IsConstant = true;
    } else if (Probe.atKeyword("zeroinitializer")) {
      Probe.advance();
      Cursor = Probe;
      RawArgument = Builder.constantZero(ArgumentTypeHandle);
      IsConstant = true;
    }
    if (!IsConstant) {
      auto Argument = operand(Cursor);
      if (!Argument)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed intrinsic argument");
      auto Unboxed = unboxValue(*Argument, ArgumentType);
      if (!Unboxed)
        return Unboxed.takeError();
      RawArgument = *Unboxed;
    }
    if (RawArgument == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot build intrinsic argument");
    ArgumentTypes.push_back(ArgumentTypeHandle);
    Arguments.push_back(RawArgument);
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  if (!Cursor.consume(TokenKind::RParen))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "malformed intrinsic arguments");
  builder::Handle FunctionType =
      Builder.functionType(ResultTypeHandle, ArgumentTypes);
  if (FunctionType == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot build intrinsic type");
  builder::Handle Function = Builder.function(FunctionType, Callee);
  if (Function == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot declare intrinsic");
  builder::Handle Call = Builder.call(Current, Function, Arguments);
  if (ResultIsVoid) {
    Value = builder::InvalidHandle;
    return llvm::Error::success();
  }
  if (Call == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot call intrinsic");
  auto Boxed = boxRawValue(Call, ResultType);
  if (!Boxed)
    return Boxed.takeError();
  Value = *Boxed;
  return llvm::Error::success();
}

static bool readOrdering(TokenCursor &Cursor, unsigned &Ordering) {
  if (Cursor.atKeyword("unordered"))
    Ordering = static_cast<unsigned>(llvm::AtomicOrdering::Unordered);
  else if (Cursor.atKeyword("monotonic"))
    Ordering = static_cast<unsigned>(llvm::AtomicOrdering::Monotonic);
  else if (Cursor.atKeyword("acquire"))
    Ordering = static_cast<unsigned>(llvm::AtomicOrdering::Acquire);
  else if (Cursor.atKeyword("release"))
    Ordering = static_cast<unsigned>(llvm::AtomicOrdering::Release);
  else if (Cursor.atKeyword("acq_rel"))
    Ordering = static_cast<unsigned>(llvm::AtomicOrdering::AcquireRelease);
  else if (Cursor.atKeyword("seq_cst"))
    Ordering =
        static_cast<unsigned>(llvm::AtomicOrdering::SequentiallyConsistent);
  else
    return false;
  Cursor.advance();
  return true;
}

static void skipSyncScope(TokenCursor &Cursor) {
  if (!Cursor.atKeyword("syncscope") ||
      Cursor.peek(1).Kind != TokenKind::LParen)
    return;
  Cursor.advance();
  skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
}

static std::optional<llvm::AtomicRMWInst::BinOp>
atomicRMWOpcode(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<llvm::AtomicRMWInst::BinOp>>(Name)
      .Case("xchg", llvm::AtomicRMWInst::Xchg)
      .Case("add", llvm::AtomicRMWInst::Add)
      .Case("sub", llvm::AtomicRMWInst::Sub)
      .Case("and", llvm::AtomicRMWInst::And)
      .Case("nand", llvm::AtomicRMWInst::Nand)
      .Case("or", llvm::AtomicRMWInst::Or)
      .Case("xor", llvm::AtomicRMWInst::Xor)
      .Case("max", llvm::AtomicRMWInst::Max)
      .Case("min", llvm::AtomicRMWInst::Min)
      .Case("umax", llvm::AtomicRMWInst::UMax)
      .Case("umin", llvm::AtomicRMWInst::UMin)
      .Case("fadd", llvm::AtomicRMWInst::FAdd)
      .Case("fsub", llvm::AtomicRMWInst::FSub)
      .Case("fmax", llvm::AtomicRMWInst::FMax)
      .Case("fmin", llvm::AtomicRMWInst::FMin)
      .Case("fmaximum", llvm::AtomicRMWInst::FMaximum)
      .Case("fminimum", llvm::AtomicRMWInst::FMinimum)
      .Case("fmaximumnum", llvm::AtomicRMWInst::FMaximumNum)
      .Case("fminimumnum", llvm::AtomicRMWInst::FMinimumNum)
      .Case("uinc_wrap", llvm::AtomicRMWInst::UIncWrap)
      .Case("udec_wrap", llvm::AtomicRMWInst::UDecWrap)
      .Case("usub_cond", llvm::AtomicRMWInst::USubCond)
      .Case("usub_sat", llvm::AtomicRMWInst::USubSat)
      .Default(std::nullopt);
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
                                           unsigned &ParameterCount,
                                           bool &VarArg) {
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
  IsVarArg = false;
  if (Definition.ParamsBegin.isValid() && Definition.ParamsEnd.isValid()) {
    TokenCursor Params(*Definition.Tokens, Definition.ParamsBegin,
                       Definition.ParamsEnd);
    while (!Params.atEnd()) {
      if (Params.at(TokenKind::Ellipsis)) {
        IsVarArg = true;
        break;
      }
      Params.advance();
    }
  }
  VarArg = IsVarArg;
  if (Arguments.size() < ParameterList.size() ||
      (!IsVarArg && Arguments.size() != ParameterList.size()))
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
  if (IsVarArg) {
    llvm::SmallVector<builder::Handle, 4> ExtraArguments;
    for (size_t I = ParameterList.size(); I != Arguments.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle Slot = Builder.gep(Entry, I64, ArgsPointer, {Index});
      builder::Handle Value = Builder.load(Entry, I64, Slot);
      if (Value == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot load variadic meta argument");
      ExtraArguments.push_back(Value);
    }
    builder::Handle List = Emitter->emitList(Entry, ExtraArguments);
    if (List == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot build variadic meta list");
    VarArgsSlot = Builder.createAlloca(Entry, I64);
    if (VarArgsSlot == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot initialize variadic meta list");
    Builder.store(Entry, List, VarArgsSlot);
  }

  Blocks["entry"] = Entry;
  BlockIndices["entry"] = 0;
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
          BlockIndices[Label] = static_cast<unsigned>(BlockIndices.size());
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
    if (Body.atKeyword("indirectbr")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      unsigned AddressBits = 0;
      unsigned AddressFloat = static_cast<unsigned>(FloatKind::Double);
      readScalarType(Body, AddressBits, AddressFloat);
      auto Address = operand(Body, AddressBits, AddressFloat);
      if (!Address || !Body.consume(TokenKind::Comma) ||
          !Body.consume(TokenKind::LBracket))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed indirectbr");
      llvm::SmallVector<llvm::StringRef, 4> DestinationLabels;
      llvm::SmallVector<builder::Handle, 4> Destinations;
      while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
        if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed indirectbr destination");
        llvm::StringRef Label = stripSigil(Body.spelling());
        Body.advance();
        auto Found = Blocks.find(Label);
        if (Found == Blocks.end())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown indirectbr target");
        DestinationLabels.push_back(Label);
        Destinations.push_back(Found->second);
        if (!Body.consume(TokenKind::Comma))
          break;
      }
      if (Destinations.empty() || !Body.consume(TokenKind::RBracket))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed indirectbr");
      builder::Handle Index =
          Emitter->emitIndirectIndex(Current, *Address, Destinations.size());
      if (Index == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit indirectbr");
      llvm::SmallVector<builder::Handle, 4> CaseValues;
      llvm::SmallVector<builder::Handle, 4> CaseBlocks;
      for (size_t I = 0; I != Destinations.size(); ++I) {
        auto Found = BlockIndices.find(DestinationLabels[I]);
        if (Found == BlockIndices.end())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown indirectbr target");
        CaseValues.push_back(Builder.constantInteger(I64, Found->second));
        CaseBlocks.push_back(Destinations[I]);
      }
      if (Builder.switchInst(Current, Index, Destinations.front(), CaseValues,
                             CaseBlocks) == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit indirectbr");
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("resume")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      unsigned ValueBits = 0;
      unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
      readScalarType(Body, ValueBits, ValueFloat);
      auto Value = operand(Body, ValueBits, ValueFloat);
      if (!Value)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit resume");
      Emitter->emitResume(Current, *Value);
      builder::Handle Zero = Builder.constantInteger(I64, 0);
      Builder.ret(Current, Zero);
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("fence")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      skipSyncScope(Body);
      unsigned Ordering = 0;
      if (!readOrdering(Body, Ordering))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed fence");
      Emitter->emitFence(Current, Ordering);
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("catchswitch")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      while (!Body.atEnd() && !Body.at(TokenKind::LBracket)) {
        if (Body.atKeyword("unwind") &&
            Body.peek(1).Kind == TokenKind::Identifier &&
            Body.spelling(1) == "to")
          break;
        Body.advance();
      }
      llvm::SmallVector<builder::Handle, 4> Handlers;
      if (Body.consume(TokenKind::LBracket)) {
        while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
          if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed catchswitch");
          llvm::StringRef Label = stripSigil(Body.spelling());
          Body.advance();
          auto Found = Blocks.find(Label);
          if (Found == Blocks.end())
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "unknown catchswitch target");
          Handlers.push_back(Found->second);
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        Body.consume(TokenKind::RBracket);
      }
      if (Handlers.empty())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "catchswitch requires a handler");
      Builder.br(Current, Handlers.front());
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("catchret")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      while (!Body.atEnd() && !Body.atKeyword("label"))
        Body.advance();
      if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed catchret");
      llvm::StringRef Label = stripSigil(Body.spelling());
      Body.advance();
      auto Found = Blocks.find(Label);
      if (Found == Blocks.end())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit catchret");
      Builder.br(Current, Found->second);
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("cleanupret")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      while (!Body.atEnd() && !Body.atKeyword("unwind"))
        Body.advance();
      if (!Body.consumeKeyword("unwind"))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed cleanupret");
      if (Body.consumeKeyword("to")) {
        Body.consumeKeyword("caller");
        builder::Handle Zero = Builder.constantInteger(I64, 0);
        Builder.ret(Current, Zero);
      } else {
        if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cleanupret");
        llvm::StringRef Label = stripSigil(Body.spelling());
        Body.advance();
        auto Found = Blocks.find(Label);
        if (Found == Blocks.end())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit cleanupret");
        Builder.br(Current, Found->second);
      }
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
      if (Opcode == "blockaddress") {
        if (!Body.consume(TokenKind::LParen) || !Body.at(TokenKind::GlobalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed blockaddress");
        llvm::StringRef Function = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::Comma) || !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed blockaddress");
        llvm::StringRef Label = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::RParen))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed blockaddress");
        if (!CurrentDefinition || Function != CurrentDefinition->Name)
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "blockaddress must name the enclosing meta function");
        auto Found = BlockIndices.find(Label);
        if (Found == BlockIndices.end())
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "blockaddress names an unknown block '" + Label.str() + "'");
        Value = Emitter->boxConstant(
            Value::integer(llvm::APInt(64, Found->second)));
      } else if (Opcode == "freeze") {
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ValueBits, ValueFloat);
        auto Found = operand(Body, ValueBits, ValueFloat);
        if (!Found)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed freeze");
        Value = *Found;
      } else if (Opcode == "fneg") {
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ValueBits, ValueFloat);
        auto Found = operand(Body, ValueBits, ValueFloat);
        if (!Found)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed fneg");
        Value = Emitter->emitFneg(Current, *Found);
      } else if (Opcode == "va_arg") {
        unsigned ListBits = 0;
        unsigned ListFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ListBits, ListFloat);
        auto ListPointer = operand(Body, ListBits, ListFloat);
        if (!ListPointer || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed va_arg");
        MetaType ResultType;
        if (!parseMetaType(Body, ResultType))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed va_arg type");
        if (VarArgsSlot == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "va_arg requires a variadic define");
        builder::Handle Index = Builder.load(Current, I64, *ListPointer);
        builder::Handle List = Builder.load(Current, I64, VarArgsSlot);
        if (Index == builder::InvalidHandle || List == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot load va_list state");
        Value = Emitter->emitVaArg(Current, List, Index);
        builder::Handle One = Builder.constantInteger(I64, 1);
        builder::Handle NextIndex = Builder.add(Current, Index, One);
        if (NextIndex == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot advance va_list");
        Builder.store(Current, NextIndex, *ListPointer);
      } else if (Opcode == "cmpxchg") {
        bool Weak = false;
        while (Body.atKeyword("weak") || Body.atKeyword("volatile")) {
          if (Body.atKeyword("weak"))
            Weak = true;
          Body.advance();
        }
        unsigned PointerBits = 0;
        unsigned PointerFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, PointerBits, PointerFloat);
        auto Pointer = operand(Body, PointerBits, PointerFloat);
        if (!Pointer || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cmpxchg");
        unsigned CompareBits = 0;
        unsigned CompareFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, CompareBits, CompareFloat);
        auto Compare = operand(Body, CompareBits, CompareFloat);
        if (!Compare || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cmpxchg");
        unsigned NewBits = 0;
        unsigned NewFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, NewBits, NewFloat);
        auto NewValue = operand(Body, NewBits, NewFloat);
        if (!NewValue)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cmpxchg");
        skipSyncScope(Body);
        unsigned SuccessOrdering = 0;
        unsigned FailureOrdering = 0;
        if (!readOrdering(Body, SuccessOrdering) ||
            !readOrdering(Body, FailureOrdering))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cmpxchg ordering");
        bool RawPointer = RawPointers.contains(*Pointer);
        builder::Handle PointerArg = *Pointer;
        if (RawPointer)
          PointerArg =
              Builder.cast(llvm::Instruction::PtrToInt, Current, *Pointer, I64);
        if (PointerArg == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot convert cmpxchg pointer");
        Value = Emitter->emitCmpxchg(Current, PointerArg, *Compare, *NewValue,
                                     SuccessOrdering, FailureOrdering, Weak,
                                     RawPointer);
      } else if (Opcode == "atomicrmw") {
        if (Body.atKeyword("volatile"))
          Body.advance();
        std::optional<llvm::AtomicRMWInst::BinOp> Operation =
            atomicRMWOpcode(Body.spelling());
        if (!Operation)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown atomicrmw operation");
        Body.advance();
        unsigned PointerBits = 0;
        unsigned PointerFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, PointerBits, PointerFloat);
        auto Pointer = operand(Body, PointerBits, PointerFloat);
        if (!Pointer || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed atomicrmw");
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ValueBits, ValueFloat);
        auto AtomicValue = operand(Body, ValueBits, ValueFloat);
        if (!AtomicValue)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed atomicrmw value");
        skipSyncScope(Body);
        unsigned Ordering = 0;
        if (!readOrdering(Body, Ordering))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed atomicrmw ordering");
        bool RawPointer = RawPointers.contains(*Pointer);
        builder::Handle PointerArg = *Pointer;
        if (RawPointer)
          PointerArg =
              Builder.cast(llvm::Instruction::PtrToInt, Current, *Pointer, I64);
        if (PointerArg == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot convert atomicrmw pointer");
        Value = Emitter->emitAtomicRMW(
            Current, static_cast<unsigned>(*Operation), PointerArg,
            *AtomicValue, Ordering, RawPointer);
      } else if (Opcode == "invoke" || Opcode == "callbr") {
        bool IsInvoke = Opcode == "invoke";
        builder::Handle ResultType = builder::InvalidHandle;
        if (Body.at(TokenKind::Identifier) || Body.at(TokenKind::LBrace) ||
            Body.at(TokenKind::LBracket) || Body.at(TokenKind::Less)) {
          auto ParsedType = typeHandle(Body);
          if (ParsedType)
            ResultType = *ParsedType;
          else
            skipType(Body);
        }
        if (!IsInvoke && Body.atKeyword("asm")) {
          Body.advance();
          bool SideEffects = Body.consumeKeyword("sideeffect");
          if (Body.at(TokenKind::String) &&
              Body.peek(1).Kind == TokenKind::String)
            Body.advance();
          if (!Body.at(TokenKind::String) && !Body.at(TokenKind::CString))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed inline asm");
          llvm::StringRef Asm = Body.spelling();
          if (Asm.size() >= 2 && Asm.front() == '"' && Asm.back() == '"')
            Asm = Asm.slice(1, Asm.size() - 1);
          Body.advance();
          if (!Body.consume(TokenKind::Comma) ||
              (!Body.at(TokenKind::String) && !Body.at(TokenKind::CString)))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed inline asm constraints");
          llvm::StringRef Constraints = Body.spelling();
          if (Constraints.size() >= 2 && Constraints.front() == '"' &&
              Constraints.back() == '"')
            Constraints = Constraints.slice(1, Constraints.size() - 1);
          Body.advance();
          llvm::SmallVector<builder::Handle, 4> ArgumentTypes;
          llvm::SmallVector<builder::Handle, 4> Arguments;
          if (Body.consume(TokenKind::LParen)) {
            while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
              auto ArgumentType = typeHandle(Body);
              if (!ArgumentType)
                return llvm::createStringError(
                    llvm::inconvertibleErrorCode(),
                    "malformed inline asm argument type");
              auto Argument = operand(Body);
              if (!Argument)
                return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                               "malformed inline asm argument");
              ArgumentTypes.push_back(*ArgumentType);
              Arguments.push_back(*Argument);
              if (!Body.consume(TokenKind::Comma))
                break;
            }
            if (!Body.consume(TokenKind::RParen))
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed inline asm arguments");
          }
          if (ResultType == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "inline asm needs a result type");
          builder::Handle FunctionType =
              Builder.functionType(ResultType, ArgumentTypes);
          builder::Handle Callee = Builder.constantInlineAsm(
              FunctionType, Asm, Constraints, SideEffects);
          if (FunctionType == builder::InvalidHandle ||
              Callee == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot build inline asm");
          if (!Body.consumeKeyword("to") || !Body.consumeKeyword("label") ||
              !Body.at(TokenKind::LocalName))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "expected asm fallthrough");
          llvm::StringRef FallthroughLabel = stripSigil(Body.spelling());
          Body.advance();
          auto Fallthrough = Blocks.find(FallthroughLabel);
          if (Fallthrough == Blocks.end())
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "unknown callbr fallthrough");
          llvm::SmallVector<builder::Handle, 4> IndirectBlocks;
          if (Body.consume(TokenKind::LBracket)) {
            while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
              if (!Body.consumeKeyword("label") ||
                  !Body.at(TokenKind::LocalName))
                return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                               "malformed callbr destination");
              llvm::StringRef Label = stripSigil(Body.spelling());
              Body.advance();
              auto Found = Blocks.find(Label);
              if (Found == Blocks.end())
                return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                               "unknown callbr target");
              IndirectBlocks.push_back(Found->second);
              if (!Body.consume(TokenKind::Comma))
                break;
            }
            Body.consume(TokenKind::RBracket);
          }
          Value =
              Builder.callBr(Current, Callee, Arguments, Fallthrough->second,
                             IndirectBlocks, {}, FunctionType);
          if (Value == builder::InvalidHandle) {
            std::string Message = "cannot emit callbr";
            if (!Builder.lastError().empty())
              Message += ": " + Builder.lastError().str();
            return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                           Message.c_str());
          }
          CurrentTerminated = true;
        } else {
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
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "nested builder calls are not "
                                             "supported; assign the result to "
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
          if (!Body.consumeKeyword("to") || !Body.consumeKeyword("label") ||
              !Body.at(TokenKind::LocalName))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "expected normal destination");
          llvm::StringRef FirstLabel = stripSigil(Body.spelling());
          Body.advance();
          auto FirstBlock = Blocks.find(FirstLabel);
          if (FirstBlock == Blocks.end())
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "unknown branch target");
          if (IsInvoke) {
            if (!Body.consumeKeyword("unwind") ||
                !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "expected unwind destination");
            llvm::StringRef UnwindLabel = stripSigil(Body.spelling());
            Body.advance();
            auto UnwindBlock = Blocks.find(UnwindLabel);
            if (UnwindBlock == Blocks.end())
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "unknown unwind target");
            Value =
                Emitter->emitRuntimeCall(Current, Callee, Arguments, Location);
            builder::Handle HasError = Emitter->emitHasError(Current);
            if (HasError == builder::InvalidHandle)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "cannot emit invoke");
            Builder.condBr(Current, HasError, UnwindBlock->second,
                           FirstBlock->second);
          } else {
            Value =
                Emitter->emitRuntimeCall(Current, Callee, Arguments, Location);
            if (Body.consume(TokenKind::LBracket)) {
              while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
                if (!Body.consumeKeyword("label") ||
                    !Body.at(TokenKind::LocalName))
                  return llvm::createStringError(
                      llvm::inconvertibleErrorCode(),
                      "malformed callbr destination");
                llvm::StringRef Label = stripSigil(Body.spelling());
                Body.advance();
                if (!Blocks.contains(Label))
                  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                                 "unknown callbr target");
                if (!Body.consume(TokenKind::Comma))
                  break;
              }
              Body.consume(TokenKind::RBracket);
            }
            Builder.br(Current, FirstBlock->second);
          }
          CurrentTerminated = true;
        }
      } else if (Opcode == "catchswitch") {
        while (!Body.atEnd() && !Body.at(TokenKind::LBracket))
          Body.advance();
        llvm::SmallVector<builder::Handle, 4> Handlers;
        if (Body.consume(TokenKind::LBracket)) {
          while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
            if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed catchswitch");
            llvm::StringRef Label = stripSigil(Body.spelling());
            Body.advance();
            auto Found = Blocks.find(Label);
            if (Found == Blocks.end())
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "unknown catchswitch target");
            Handlers.push_back(Found->second);
            if (!Body.consume(TokenKind::Comma))
              break;
          }
          Body.consume(TokenKind::RBracket);
        }
        if (Handlers.empty())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "catchswitch requires a handler");
        Builder.br(Current, Handlers.front());
        CurrentTerminated = true;
        Value = Emitter->boxConstant(Value::integer(llvm::APInt(64, 0)));
      } else if (Opcode == "landingpad") {
        MetaType PadType;
        if (!parseMetaType(Body, PadType))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed landingpad type");
        uint32_t Line = Body.getTokens().getLine(Body.getIndex());
        while (!Body.atEnd() &&
               Body.getTokens().getLine(Body.getIndex()) == Line)
          Body.advance();
        Value = Emitter->emitLandingPad(Current);
      } else if (Opcode == "catchpad" || Opcode == "cleanuppad") {
        uint32_t Line = Body.getTokens().getLine(Body.getIndex());
        while (!Body.atEnd() &&
               Body.getTokens().getLine(Body.getIndex()) == Line)
          Body.advance();
        Value = Emitter->emitLandingPad(Current);
      } else if (Opcode == "alloca") {
        MetaType AllocatedType;
        uint64_t Bytes = 8;
        if (parseMetaType(Body, AllocatedType)) {
          if (auto Size = Layout.typeSize(AllocatedType))
            Bytes = std::max<uint64_t>(Bytes, *Size);
        }
        builder::Handle ByteArray = Builder.arrayType(I8, Bytes);
        Value = Builder.createAlloca(Current, ByteArray);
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
        if (Body.consumeKeyword("samesign"))
          ;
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
        MetaType CallResultType;
        bool HasResultType =
            Body.at(TokenKind::Identifier) || Body.at(TokenKind::LBrace) ||
            Body.at(TokenKind::LBracket) || Body.at(TokenKind::Less);
        if (HasResultType && !parseMetaType(Body, CallResultType))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed call result type");
        if (!Body.at(TokenKind::GlobalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected meta callee");
        llvm::StringRef Callee = stripSigil(Body.spelling());
        TokenIndex Location = Body.getIndex();
        Body.advance();
        if (Callee.starts_with("llvm.") && Callee != "llvm.va_start" &&
            Callee != "llvm.va_end" && Callee != "llvm.va_copy") {
          if (!HasResultType)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "intrinsic call needs a result type");
          builder::Handle ResultTypeHandle = builderType(CallResultType);
          if (ResultTypeHandle == builder::InvalidHandle)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "cannot lower intrinsic result type");
          bool ResultIsVoid = CallResultType.Kind == MetaType::Kind::Void;
          if (llvm::Error Error =
                  emitIntrinsicCall(Body, CallResultType, ResultTypeHandle,
                                    Callee, ResultIsVoid, Value))
            return Error;
          while (!Body.atEnd() &&
                 Body.getTokens().getLine(Body.getIndex()) == Line)
            Body.advance();
          if (ResultIsVoid)
            continue;
          Values[Result] = Value;
          continue;
        }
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
        bool Inbounds = false;
        while (Body.at(TokenKind::Identifier) &&
               (Body.spelling() == "inbounds" || Body.spelling() == "nusw" ||
                Body.spelling() == "nuw" || Body.spelling() == "nsw")) {
          if (Body.spelling() == "inbounds")
            Inbounds = true;
          Body.advance();
        }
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
        bool RawBase = RawPointers.contains(*Base);
        builder::Handle SourceTypeHandle = builder::InvalidHandle;
        if (RawBase) {
          SourceTypeHandle = builderType(SourceType);
          if (SourceTypeHandle == builder::InvalidHandle)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "cannot lower getelementptr source type");
        }
        llvm::SmallVector<builder::Handle, 4> Indices;
        llvm::SmallVector<builder::Handle, 4> RawIndices;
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
            if (RawBase) {
              builder::Handle Raw = Emitter->emitIntegerData(Current, *Index);
              if (Raw == builder::InvalidHandle)
                return llvm::createStringError(
                    llvm::inconvertibleErrorCode(),
                    "cannot lower getelementptr index");
              RawIndices.push_back(Raw);
            }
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
            if (RawBase) {
              builder::Handle Raw = Emitter->emitIntegerData(Current, *Index);
              if (Raw == builder::InvalidHandle)
                return llvm::createStringError(
                    llvm::inconvertibleErrorCode(),
                    "cannot lower getelementptr index");
              RawIndices.push_back(Raw);
            }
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
          if (RawBase)
            RawIndices.push_back(Builder.constantInteger(I64, IndexValue));
          auto FieldOffset = Layout.structFieldOffset(*CurrentType, IndexValue);
          if (!FieldOffset)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "cannot compute getelementptr offset for this type");
          ConstantOffset += *FieldOffset;
          CurrentType = &CurrentType->Elements[IndexValue];
        }
        if (RawBase) {
          Value = Builder.gepWithFacts(Current, SourceTypeHandle, *Base,
                                       RawIndices, [&] {
                                         builder::InstructionFacts Facts;
                                         if (Inbounds)
                                           Facts.Flags |= 8;
                                         return Facts;
                                       }());
          if (Value != builder::InvalidHandle)
            RawPointers.insert(Value);
        } else {
          Value =
              Emitter->emitGep(Current, *Base, Indices, Scales, ConstantOffset);
        }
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
        MetaType SourceMeta;
        bool HasSourceType =
            Body.at(TokenKind::Identifier) || Body.at(TokenKind::LBrace) ||
            Body.at(TokenKind::LBracket) || Body.at(TokenKind::Less);
        if (HasSourceType && !parseMetaType(Body, SourceMeta))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cast source type");
        auto Source = operand(Body);
        if (!Source || !Body.consumeKeyword("to"))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cast");
        MetaType TargetMeta;
        if (!parseMetaType(Body, TargetMeta))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cast target type");
        unsigned Bits =
            TargetMeta.Kind == MetaType::Kind::Integer ? TargetMeta.Bits : 64;
        bool TargetIsPointer = TargetMeta.isPointer();
        bool SourceRaw = RawPointers.contains(*Source);
        unsigned SourceFloat = static_cast<unsigned>(FloatKind::Double);
        if (HasSourceType && SourceMeta.Kind == MetaType::Kind::Float)
          SourceFloat = static_cast<unsigned>(SourceMeta.FloatKind);
        unsigned TargetFloat = static_cast<unsigned>(FloatKind::Double);
        if (TargetMeta.Kind == MetaType::Kind::Float)
          TargetFloat = static_cast<unsigned>(TargetMeta.FloatKind);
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
          bool SourceIsFloat =
              HasSourceType && SourceMeta.Kind == MetaType::Kind::Float;
          bool TargetIsFloat = TargetMeta.Kind == MetaType::Kind::Float;
          if (SourceIsFloat && !TargetIsFloat)
            Kind = static_cast<unsigned>(CastKind::FloatToIntegerBits);
          else if (!SourceIsFloat && TargetIsFloat)
            Kind = static_cast<unsigned>(CastKind::IntegerToFloatBits);
          else if (SourceIsFloat)
            Kind = static_cast<unsigned>(CastKind::FloatToFloat);
        }
        bool RawCast = SourceRaw || Opcode == "inttoptr";
        if (RawCast) {
          builder::Handle TargetTypeHandle = builderType(TargetMeta);
          if (TargetTypeHandle == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot lower cast target type");
          if (!SourceRaw) {
            builder::Handle Integer =
                Emitter->emitIntegerData(Current, *Source);
            if (Integer == builder::InvalidHandle)
              return llvm::createStringError(
                  llvm::inconvertibleErrorCode(),
                  "cannot unbox integer for inttoptr");
            Value = Builder.cast(llvm::Instruction::IntToPtr, Current, Integer,
                                 TargetTypeHandle);
            if (Value != builder::InvalidHandle)
              RawPointers.insert(Value);
          } else if (TargetIsPointer) {
            Value = Builder.cast(Opcode == "addrspacecast"
                                     ? llvm::Instruction::AddrSpaceCast
                                     : llvm::Instruction::BitCast,
                                 Current, *Source, TargetTypeHandle);
            if (Value != builder::InvalidHandle)
              RawPointers.insert(Value);
          } else {
            builder::Handle Integer = Builder.cast(llvm::Instruction::PtrToInt,
                                                   Current, *Source, I64);
            if (Integer == builder::InvalidHandle)
              return llvm::createStringError(
                  llvm::inconvertibleErrorCode(),
                  "cannot convert pointer to integer");
            if (Bits < 64)
              Integer = Builder.cast(llvm::Instruction::Trunc, Current, Integer,
                                     TargetTypeHandle);
            else if (Bits > 64)
              Integer = Builder.cast(llvm::Instruction::ZExt, Current, Integer,
                                     TargetTypeHandle);
            if (Integer == builder::InvalidHandle)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "cannot truncate pointer integer");
            Value = Emitter->emitBoxIntegerWidth(Current, Bits, Integer);
          }
        } else {
          Value = Emitter->emitCast(Current, CastOpcode, *Source, Kind, Bits,
                                    SourceFloat, TargetFloat);
        }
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
        while (Body.at(TokenKind::Identifier) &&
               (Body.spelling() == "nuw" || Body.spelling() == "nsw" ||
                Body.spelling() == "exact" || Body.spelling() == "disjoint"))
          Body.advance();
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
      if (Value == builder::InvalidHandle) {
        std::string Message = "meta instruction failed";
        if (!Builder.lastError().empty())
          Message += ": " + Builder.lastError().str();
        return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                       Message.c_str());
      }
      Values[Result] = Value;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("call")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      MetaType CallResultType;
      bool HasResultType =
          Body.at(TokenKind::Identifier) || Body.at(TokenKind::LBrace) ||
          Body.at(TokenKind::LBracket) || Body.at(TokenKind::Less);
      if (HasResultType && !parseMetaType(Body, CallResultType))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed call result type");
      if (!Body.at(TokenKind::GlobalName))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected meta callee");
      llvm::StringRef Callee = stripSigil(Body.spelling());
      TokenIndex Location = Body.getIndex();
      Body.advance();
      if (Callee.starts_with("llvm.") && Callee != "llvm.va_start" &&
          Callee != "llvm.va_end" && Callee != "llvm.va_copy") {
        if (!HasResultType)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "intrinsic call needs a result type");
        builder::Handle ResultTypeHandle = builderType(CallResultType);
        if (ResultTypeHandle == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot lower intrinsic result type");
        bool ResultIsVoid = CallResultType.Kind == MetaType::Kind::Void;
        builder::Handle IntrinsicValue = builder::InvalidHandle;
        if (llvm::Error Error =
                emitIntrinsicCall(Body, CallResultType, ResultTypeHandle,
                                  Callee, ResultIsVoid, IntrinsicValue))
          return Error;
        while (!Body.atEnd() &&
               Body.getTokens().getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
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
      if (Callee == "llvm.va_start" || Callee == "llvm.va_end" ||
          Callee == "llvm.va_copy") {
        if (Callee == "llvm.va_start") {
          if (Arguments.size() != 1 || VarArgsSlot == builder::InvalidHandle)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "va_start requires a variadic define and one pointer");
          builder::Handle Zero = Builder.constantInteger(I64, 0);
          Builder.store(Current, Zero, Arguments[0]);
        } else if (Callee == "llvm.va_copy") {
          if (Arguments.size() != 2)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "va_copy requires two pointers");
          builder::Handle Index = Builder.load(Current, I64, Arguments[1]);
          if (Index == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot copy va_list");
          Builder.store(Current, Index, Arguments[0]);
        }
        while (!Body.atEnd() &&
               Body.getTokens().getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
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
