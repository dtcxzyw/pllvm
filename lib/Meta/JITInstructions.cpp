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

using namespace llvm;

namespace pllvm::meta {

static bool isNestedBuilderCall(TokenCursor &Cursor) {
  if (!Cursor.at(TokenKind::GlobalName) ||
      Cursor.peek(1).Kind != TokenKind::LParen)
    return false;
  return stripSigil(Cursor.spelling()).starts_with("pllvm.");
}

static const fltSemantics &metaFloatSemantics(semir::FloatKind Kind) {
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

builder::Handle Compiler::zeroMetaValue(const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Void:
    return Emitter->boxConstant(Value::integer(APInt(64, 0)));
  case MetaType::Kind::Integer:
    return Emitter->boxConstant(
        Value::integer(APInt(Type.Bits ? Type.Bits : 64, 0)));
  case MetaType::Kind::Float:
    return Emitter->boxConstant(
        Value::floating(APFloat::getZero(metaFloatSemantics(Type.FloatKind))));
  case MetaType::Kind::Pointer:
    return Emitter->boxConstant(Value::integer(APInt(64, 0)));
  case MetaType::Kind::Aggregate: {
    SmallVector<builder::Handle, 4> Elements;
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

Expected<builder::Handle> Compiler::unboxValue(builder::Handle Value,
                                               const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Integer: {
    builder::Handle Raw = Emitter->emitIntegerData(Current, Value);
    if (Raw == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "cannot unbox integer");
    unsigned Bits = Type.Bits ? Type.Bits : 64;
    if (Bits == 64)
      return Raw;
    if (Bits > 64)
      return createStringError(
          inconvertibleErrorCode(),
          "meta JIT cannot pass integers wider than 64 bits to an intrinsic");
    builder::Handle TypeHandle = Builder.integerType(Bits);
    builder::Handle Truncated =
        Builder.cast(llvm::Instruction::Trunc, Current, Raw, TypeHandle);
    if (Truncated == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "cannot truncate intrinsic argument");
    return Truncated;
  }
  case MetaType::Kind::Float: {
    builder::Handle Raw = Emitter->emitFloatData(Current, Value);
    if (Raw == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(), "cannot unbox float");
    builder::Handle TypeHandle = builderType(Type);
    if (TypeHandle == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "invalid intrinsic float type");
    if (Type.FloatKind == semir::FloatKind::Double)
      return Raw;
    if (Type.FloatKind == semir::FloatKind::X86_FP80 ||
        Type.FloatKind == semir::FloatKind::FP128 ||
        Type.FloatKind == semir::FloatKind::PPC_FP128)
      return createStringError(
          inconvertibleErrorCode(),
          "meta JIT cannot pass extended-precision floats to an intrinsic");
    builder::Handle Converted =
        Builder.cast(llvm::Instruction::FPTrunc, Current, Raw, TypeHandle);
    if (Converted == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "cannot convert intrinsic float argument");
    return Converted;
  }
  case MetaType::Kind::Pointer:
    if (!RawPointers.contains(Value))
      return createStringError(
          inconvertibleErrorCode(),
          "meta JIT intrinsic pointer argument must be an alloca or cast");
    return Value;
  case MetaType::Kind::Void:
    return createStringError(inconvertibleErrorCode(),
                             "void value cannot be an intrinsic argument");
  case MetaType::Kind::Aggregate:
    return createStringError(inconvertibleErrorCode(),
                             "meta JIT cannot pass aggregates to an intrinsic");
  }
  llvm_unreachable("unknown meta type kind");
}

Expected<builder::Handle> Compiler::boxRawValue(builder::Handle Value,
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
        return createStringError(
            inconvertibleErrorCode(),
            "meta JIT cannot return extended-precision floats from an "
            "intrinsic");
      Converted =
          Builder.cast(llvm::Instruction::FPExt, Current, Value, Double);
      if (Converted == builder::InvalidHandle)
        return createStringError(inconvertibleErrorCode(),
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
    return createStringError(inconvertibleErrorCode(), "void intrinsic result");
  }
  llvm_unreachable("unknown meta type kind");
}

llvm::Error Compiler::emitIntrinsicCall(TokenCursor &Cursor,
                                        const MetaType &ResultType,
                                        builder::Handle ResultTypeHandle,
                                        StringRef Callee, bool ResultIsVoid,
                                        builder::Handle &Value) {
  if (!Cursor.consume(TokenKind::LParen))
    return createStringError(inconvertibleErrorCode(),
                             "expected intrinsic arguments");
  SmallVector<builder::Handle, 4> ArgumentTypes;
  SmallVector<builder::Handle, 4> Arguments;
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
    MetaType ArgumentType;
    if (!parseMetaType(Cursor, ArgumentType))
      return createStringError(inconvertibleErrorCode(),
                               "malformed intrinsic argument type");
    builder::Handle ArgumentTypeHandle = builderType(ArgumentType);
    if (ArgumentTypeHandle == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "invalid intrinsic argument type");
    builder::Handle RawArgument = builder::InvalidHandle;
    bool IsConstant = false;
    TokenCursor Probe = Cursor;
    bool Negative = Probe.at(TokenKind::Minus);
    if (Negative)
      Probe.advance();
    if (Probe.at(TokenKind::Integer) &&
        ArgumentType.Kind == MetaType::Kind::Integer) {
      APInt Integer;
      if (!parseIntegerLiteral(Probe.spelling(),
                               ArgumentType.Bits ? ArgumentType.Bits : 64,
                               Integer))
        return createStringError(inconvertibleErrorCode(),
                                 "malformed intrinsic integer");
      if (Negative)
        Integer = -Integer;
      if (Integer.getBitWidth() > 64)
        return createStringError(
            inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(),
                                 "malformed intrinsic argument");
      auto Unboxed = unboxValue(*Argument, ArgumentType);
      if (!Unboxed)
        return Unboxed.takeError();
      RawArgument = *Unboxed;
    }
    if (RawArgument == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "cannot build intrinsic argument");
    ArgumentTypes.push_back(ArgumentTypeHandle);
    Arguments.push_back(RawArgument);
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  if (!Cursor.consume(TokenKind::RParen))
    return createStringError(inconvertibleErrorCode(),
                             "malformed intrinsic arguments");
  builder::Handle FunctionType =
      Builder.functionType(ResultTypeHandle, ArgumentTypes);
  if (FunctionType == builder::InvalidHandle)
    return createStringError(inconvertibleErrorCode(),
                             "cannot build intrinsic type");
  builder::Handle Function = Builder.function(FunctionType, Callee);
  if (Function == builder::InvalidHandle)
    return createStringError(inconvertibleErrorCode(),
                             "cannot declare intrinsic");
  builder::Handle Call = Builder.call(Current, Function, Arguments);
  if (ResultIsVoid) {
    Value = builder::InvalidHandle;
    return llvm::Error::success();
  }
  if (Call == builder::InvalidHandle)
    return createStringError(inconvertibleErrorCode(), "cannot call intrinsic");
  auto Boxed = boxRawValue(Call, ResultType);
  if (!Boxed)
    return Boxed.takeError();
  Value = *Boxed;
  return llvm::Error::success();
}

static bool readOrdering(TokenCursor &Cursor, unsigned &Ordering) {
  if (Cursor.atKeyword("unordered"))
    Ordering = static_cast<unsigned>(AtomicOrdering::Unordered);
  else if (Cursor.atKeyword("monotonic"))
    Ordering = static_cast<unsigned>(AtomicOrdering::Monotonic);
  else if (Cursor.atKeyword("acquire"))
    Ordering = static_cast<unsigned>(AtomicOrdering::Acquire);
  else if (Cursor.atKeyword("release"))
    Ordering = static_cast<unsigned>(AtomicOrdering::Release);
  else if (Cursor.atKeyword("acq_rel"))
    Ordering = static_cast<unsigned>(AtomicOrdering::AcquireRelease);
  else if (Cursor.atKeyword("seq_cst"))
    Ordering = static_cast<unsigned>(AtomicOrdering::SequentiallyConsistent);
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

static std::optional<AtomicRMWInst::BinOp> atomicRMWOpcode(StringRef Name) {
  return StringSwitch<std::optional<AtomicRMWInst::BinOp>>(Name)
      .Case("xchg", AtomicRMWInst::Xchg)
      .Case("add", AtomicRMWInst::Add)
      .Case("sub", AtomicRMWInst::Sub)
      .Case("and", AtomicRMWInst::And)
      .Case("nand", AtomicRMWInst::Nand)
      .Case("or", AtomicRMWInst::Or)
      .Case("xor", AtomicRMWInst::Xor)
      .Case("max", AtomicRMWInst::Max)
      .Case("min", AtomicRMWInst::Min)
      .Case("umax", AtomicRMWInst::UMax)
      .Case("umin", AtomicRMWInst::UMin)
      .Case("fadd", AtomicRMWInst::FAdd)
      .Case("fsub", AtomicRMWInst::FSub)
      .Case("fmax", AtomicRMWInst::FMax)
      .Case("fmin", AtomicRMWInst::FMin)
      .Case("fmaximum", AtomicRMWInst::FMaximum)
      .Case("fminimum", AtomicRMWInst::FMinimum)
      .Case("fmaximumnum", AtomicRMWInst::FMaximumNum)
      .Case("fminimumnum", AtomicRMWInst::FMinimumNum)
      .Case("uinc_wrap", AtomicRMWInst::UIncWrap)
      .Case("udec_wrap", AtomicRMWInst::UDecWrap)
      .Case("usub_cond", AtomicRMWInst::USubCond)
      .Case("usub_sat", AtomicRMWInst::USubSat)
      .Default(std::nullopt);
}

static bool isValueAbiCall(StringRef Callee, unsigned &ParamCount) {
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
  StringRef Text = Cursor.spelling();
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

Expected<bool> Compiler::compileBody(const FunctionDefinition &Definition,
                                     builder::Handle Function,
                                     builder::Handle Entry,
                                     ArrayRef<Value> Arguments,
                                     unsigned &ParameterCount, bool &VarArg) {
  assert(Emitter && "compiler emitter must be configured before lowering");
  CurrentDefinition = &Definition;
  ArrayRef<Parameter> ParameterList = Definition.Parameters;
  SmallVector<Parameter, 0> ParsedParameters;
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
    return createStringError(inconvertibleErrorCode(),
                             "meta argument count mismatch");
  builder::Handle ArgsPointer = Builder.parameter(Entry, Ptr, "args");
  for (size_t I = 0; I != ParameterList.size(); ++I) {
    builder::Handle Index = Builder.constantInteger(I64, I);
    builder::Handle Slot = Builder.gep(Entry, I64, ArgsPointer, {Index});
    builder::Handle Value = Builder.load(Entry, I64, Slot);
    if (Value == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "cannot load meta argument");
    Values[ParameterList[I].Name] = Value;
  }
  if (IsVarArg) {
    SmallVector<builder::Handle, 4> ExtraArguments;
    for (size_t I = ParameterList.size(); I != Arguments.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle Slot = Builder.gep(Entry, I64, ArgsPointer, {Index});
      builder::Handle Value = Builder.load(Entry, I64, Slot);
      if (Value == builder::InvalidHandle)
        return createStringError(inconvertibleErrorCode(),
                                 "cannot load variadic meta argument");
      ExtraArguments.push_back(Value);
    }
    builder::Handle List = Emitter->emitList(Entry, ExtraArguments);
    if (List == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
                               "cannot build variadic meta list");
    VarArgsSlot = Builder.createAlloca(Entry, I64);
    if (VarArgsSlot == builder::InvalidHandle)
      return createStringError(inconvertibleErrorCode(),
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
        StringRef Label = Scan.spelling();
        Scan.advance(2);
        auto Inserted = Blocks.try_emplace(Label);
        if (Inserted.second) {
          builder::Handle Block = Builder.block(Function, Label);
          if (Block == builder::InvalidHandle)
            return createStringError(inconvertibleErrorCode(),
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
      StringRef Label = Body.spelling();
      auto Found = Blocks.find(Label);
      if (Found == Blocks.end())
        return createStringError(inconvertibleErrorCode(),
                                 "unknown meta block");
      if (Found->second != Current) {
        if (!CurrentTerminated) {
          if (Definition.AccumulateQuoteStatements && HasImplicitQuote) {
            Builder.ret(Current, ImplicitQuote);
          } else {
            return createStringError(
                inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(),
                                 CompileError.empty() ? "cannot evaluate quote"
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
            return createStringError(inconvertibleErrorCode(),
                                     CompileError.empty()
                                         ? "cannot evaluate quote"
                                         : CompileError.c_str());
          Builder.ret(Current, Quote);
        } else {
          auto Value = operand(Body, ValueBits, ValueFloat);
          if (!Value || Builder.ret(Current, *Value) != builder::InvalidHandle)
            return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(),
                                 "malformed indirectbr");
      SmallVector<StringRef, 4> DestinationLabels;
      SmallVector<builder::Handle, 4> Destinations;
      while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
        if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed indirectbr destination");
        StringRef Label = stripSigil(Body.spelling());
        Body.advance();
        auto Found = Blocks.find(Label);
        if (Found == Blocks.end())
          return createStringError(inconvertibleErrorCode(),
                                   "unknown indirectbr target");
        DestinationLabels.push_back(Label);
        Destinations.push_back(Found->second);
        if (!Body.consume(TokenKind::Comma))
          break;
      }
      if (Destinations.empty() || !Body.consume(TokenKind::RBracket))
        return createStringError(inconvertibleErrorCode(),
                                 "malformed indirectbr");
      builder::Handle Index =
          Emitter->emitIndirectIndex(Current, *Address, Destinations.size());
      if (Index == builder::InvalidHandle)
        return createStringError(inconvertibleErrorCode(),
                                 "cannot emit indirectbr");
      SmallVector<builder::Handle, 4> CaseValues;
      SmallVector<builder::Handle, 4> CaseBlocks;
      for (size_t I = 0; I != Destinations.size(); ++I) {
        auto Found = BlockIndices.find(DestinationLabels[I]);
        if (Found == BlockIndices.end())
          return createStringError(inconvertibleErrorCode(),
                                   "unknown indirectbr target");
        CaseValues.push_back(Builder.constantInteger(I64, Found->second));
        CaseBlocks.push_back(Destinations[I]);
      }
      if (Builder.switchInst(Current, Index, Destinations.front(), CaseValues,
                             CaseBlocks) == builder::InvalidHandle)
        return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(), "malformed fence");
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
      SmallVector<builder::Handle, 4> Handlers;
      if (Body.consume(TokenKind::LBracket)) {
        while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
          if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
            return createStringError(inconvertibleErrorCode(),
                                     "malformed catchswitch");
          StringRef Label = stripSigil(Body.spelling());
          Body.advance();
          auto Found = Blocks.find(Label);
          if (Found == Blocks.end())
            return createStringError(inconvertibleErrorCode(),
                                     "unknown catchswitch target");
          Handlers.push_back(Found->second);
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        Body.consume(TokenKind::RBracket);
      }
      if (Handlers.empty())
        return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(),
                                 "malformed catchret");
      StringRef Label = stripSigil(Body.spelling());
      Body.advance();
      auto Found = Blocks.find(Label);
      if (Found == Blocks.end())
        return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(),
                                 "malformed cleanupret");
      if (Body.consumeKeyword("to")) {
        Body.consumeKeyword("caller");
        builder::Handle Zero = Builder.constantInteger(I64, 0);
        Builder.ret(Current, Zero);
      } else {
        if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed cleanupret");
        StringRef Label = stripSigil(Body.spelling());
        Body.advance();
        auto Found = Blocks.find(Label);
        if (Found == Blocks.end())
          return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(), "malformed store");
      if (Body.at(TokenKind::Identifier))
        skipType(Body);
      auto Pointer = operand(Body);
      if (!Pointer ||
          Builder.store(Current, *Value, *Pointer) != builder::InvalidHandle)
        return createStringError(inconvertibleErrorCode(), "cannot emit store");
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("br")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      if (Body.consumeKeyword("label")) {
        if (!Body.at(TokenKind::LocalName))
          return createStringError(inconvertibleErrorCode(),
                                   "expected branch target");
        StringRef Target = stripSigil(Body.spelling());
        Body.advance();
        auto Found = Blocks.find(Target);
        if (Found == Blocks.end() ||
            Builder.br(Current, Found->second) != builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
                                   "cannot emit branch");
        CurrentTerminated = true;
      } else {
        unsigned ConditionBits = 0;
        unsigned ConditionFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ConditionBits, ConditionFloat);
        auto Condition = operand(Body, ConditionBits, ConditionFloat);
        if (!Condition || !Body.consume(TokenKind::Comma) ||
            !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed conditional branch");
        StringRef YesName = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::Comma) || !Body.consumeKeyword("label") ||
            !Body.at(TokenKind::LocalName))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed conditional branch");
        StringRef NoName = stripSigil(Body.spelling());
        Body.advance();
        auto Yes = Blocks.find(YesName);
        auto No = Blocks.find(NoName);
        if (Yes == Blocks.end() || No == Blocks.end())
          return createStringError(inconvertibleErrorCode(),
                                   "unknown branch target");
        builder::Handle Truthy = Emitter->emitTruthy(Current, *Condition);
        if (Truthy == builder::InvalidHandle ||
            Builder.condBr(Current, Truthy, Yes->second, No->second) !=
                builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(), "malformed switch");
      StringRef DefaultName = stripSigil(Body.spelling());
      Body.advance();
      auto Default = Blocks.find(DefaultName);
      if (Default == Blocks.end())
        return createStringError(inconvertibleErrorCode(),
                                 "unknown switch default");
      if (!Body.consume(TokenKind::LBracket))
        return createStringError(inconvertibleErrorCode(),
                                 "expected '[' in switch");

      SmallVector<builder::Handle, 4> CaseValues;
      SmallVector<builder::Handle, 4> CaseBlocks;
      while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
        unsigned CaseBits = 0;
        unsigned CaseFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, CaseBits, CaseFloat);
        auto CaseValue = parseSwitchCase(Body);
        if (!CaseValue || !Body.consume(TokenKind::Comma) ||
            !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed switch case");
        StringRef CaseName = stripSigil(Body.spelling());
        Body.advance();
        auto CaseBlock = Blocks.find(CaseName);
        if (CaseBlock == Blocks.end())
          return createStringError(inconvertibleErrorCode(),
                                   "unknown switch case target");
        builder::Handle Constant = Builder.constantInteger(I64, *CaseValue);
        if (Constant == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
                                   "cannot emit switch case");
        CaseValues.push_back(Constant);
        CaseBlocks.push_back(CaseBlock->second);
        Body.consume(TokenKind::Comma);
      }
      if (!Body.consume(TokenKind::RBracket))
        return createStringError(inconvertibleErrorCode(),
                                 "expected ']' in switch");

      builder::Handle RawCondition =
          Emitter->emitIntegerData(Current, *Condition);
      if (RawCondition == builder::InvalidHandle)
        return createStringError(inconvertibleErrorCode(),
                                 "cannot emit switch condition");
      if (Builder.switchInst(Current, RawCondition, Default->second, CaseValues,
                             CaseBlocks) == builder::InvalidHandle) {
        std::string Message = "cannot emit switch";
        if (!Builder.lastError().empty())
          Message += ": " + Builder.lastError().str();
        return createStringError(inconvertibleErrorCode(), "%s",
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
      StringRef Result = stripSigil(Body.spelling());
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance(2);
      if (Body.atKeyword("quote")) {
        builder::Handle Quote =
            evaluateQuote(Body, ImplicitQuote, HasImplicitQuote, false);
        if (Quote == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
                                   CompileError.empty()
                                       ? "cannot evaluate quote"
                                       : CompileError.c_str());
        Values[Result] = Quote;
        while (!Body.atEnd() &&
               Body.getTokens().getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
      StringRef Opcode = Body.spelling();
      Body.advance();
      builder::Handle Value = builder::InvalidHandle;
      if (Opcode == "blockaddress") {
        if (!Body.consume(TokenKind::LParen) || !Body.at(TokenKind::GlobalName))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed blockaddress");
        StringRef Function = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::Comma) || !Body.at(TokenKind::LocalName))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed blockaddress");
        StringRef Label = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::RParen))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed blockaddress");
        if (!CurrentDefinition || Function != CurrentDefinition->Name)
          return createStringError(
              inconvertibleErrorCode(),
              "blockaddress must name the enclosing meta function");
        auto Found = BlockIndices.find(Label);
        if (Found == BlockIndices.end())
          return createStringError(inconvertibleErrorCode(),
                                   "blockaddress names an unknown block '" +
                                       Label.str() + "'");
        Value = Emitter->boxConstant(Value::integer(APInt(64, Found->second)));
      } else if (Opcode == "freeze") {
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ValueBits, ValueFloat);
        auto Found = operand(Body, ValueBits, ValueFloat);
        if (!Found)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed freeze");
        Value = *Found;
      } else if (Opcode == "fneg") {
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ValueBits, ValueFloat);
        auto Found = operand(Body, ValueBits, ValueFloat);
        if (!Found)
          return createStringError(inconvertibleErrorCode(), "malformed fneg");
        Value = Emitter->emitFneg(Current, *Found);
      } else if (Opcode == "va_arg") {
        unsigned ListBits = 0;
        unsigned ListFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ListBits, ListFloat);
        auto ListPointer = operand(Body, ListBits, ListFloat);
        if (!ListPointer || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed va_arg");
        MetaType ResultType;
        if (!parseMetaType(Body, ResultType))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed va_arg type");
        if (VarArgsSlot == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
                                   "va_arg requires a variadic define");
        builder::Handle Index = Builder.load(Current, I64, *ListPointer);
        builder::Handle List = Builder.load(Current, I64, VarArgsSlot);
        if (Index == builder::InvalidHandle || List == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
                                   "cannot load va_list state");
        Value = Emitter->emitVaArg(Current, List, Index);
        builder::Handle One = Builder.constantInteger(I64, 1);
        builder::Handle NextIndex = Builder.add(Current, Index, One);
        if (NextIndex == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed cmpxchg");
        unsigned CompareBits = 0;
        unsigned CompareFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, CompareBits, CompareFloat);
        auto Compare = operand(Body, CompareBits, CompareFloat);
        if (!Compare || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed cmpxchg");
        unsigned NewBits = 0;
        unsigned NewFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, NewBits, NewFloat);
        auto NewValue = operand(Body, NewBits, NewFloat);
        if (!NewValue)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed cmpxchg");
        skipSyncScope(Body);
        unsigned SuccessOrdering = 0;
        unsigned FailureOrdering = 0;
        if (!readOrdering(Body, SuccessOrdering) ||
            !readOrdering(Body, FailureOrdering))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed cmpxchg ordering");
        bool RawPointer = RawPointers.contains(*Pointer);
        builder::Handle PointerArg = *Pointer;
        if (RawPointer)
          PointerArg =
              Builder.cast(llvm::Instruction::PtrToInt, Current, *Pointer, I64);
        if (PointerArg == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
                                   "cannot convert cmpxchg pointer");
        Value = Emitter->emitCmpxchg(Current, PointerArg, *Compare, *NewValue,
                                     SuccessOrdering, FailureOrdering, Weak,
                                     RawPointer);
      } else if (Opcode == "atomicrmw") {
        if (Body.atKeyword("volatile"))
          Body.advance();
        std::optional<AtomicRMWInst::BinOp> Operation =
            atomicRMWOpcode(Body.spelling());
        if (!Operation)
          return createStringError(inconvertibleErrorCode(),
                                   "unknown atomicrmw operation");
        Body.advance();
        unsigned PointerBits = 0;
        unsigned PointerFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, PointerBits, PointerFloat);
        auto Pointer = operand(Body, PointerBits, PointerFloat);
        if (!Pointer || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed atomicrmw");
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ValueBits, ValueFloat);
        auto AtomicValue = operand(Body, ValueBits, ValueFloat);
        if (!AtomicValue)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed atomicrmw value");
        skipSyncScope(Body);
        unsigned Ordering = 0;
        if (!readOrdering(Body, Ordering))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed atomicrmw ordering");
        bool RawPointer = RawPointers.contains(*Pointer);
        builder::Handle PointerArg = *Pointer;
        if (RawPointer)
          PointerArg =
              Builder.cast(llvm::Instruction::PtrToInt, Current, *Pointer, I64);
        if (PointerArg == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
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
            return createStringError(inconvertibleErrorCode(),
                                     "malformed inline asm");
          StringRef Asm = Body.spelling();
          if (Asm.size() >= 2 && Asm.front() == '"' && Asm.back() == '"')
            Asm = Asm.slice(1, Asm.size() - 1);
          Body.advance();
          if (!Body.consume(TokenKind::Comma) ||
              (!Body.at(TokenKind::String) && !Body.at(TokenKind::CString)))
            return createStringError(inconvertibleErrorCode(),
                                     "malformed inline asm constraints");
          StringRef Constraints = Body.spelling();
          if (Constraints.size() >= 2 && Constraints.front() == '"' &&
              Constraints.back() == '"')
            Constraints = Constraints.slice(1, Constraints.size() - 1);
          Body.advance();
          SmallVector<builder::Handle, 4> ArgumentTypes;
          SmallVector<builder::Handle, 4> Arguments;
          if (Body.consume(TokenKind::LParen)) {
            while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
              auto ArgumentType = typeHandle(Body);
              if (!ArgumentType)
                return createStringError(inconvertibleErrorCode(),
                                         "malformed inline asm argument type");
              auto Argument = operand(Body);
              if (!Argument)
                return createStringError(inconvertibleErrorCode(),
                                         "malformed inline asm argument");
              ArgumentTypes.push_back(*ArgumentType);
              Arguments.push_back(*Argument);
              if (!Body.consume(TokenKind::Comma))
                break;
            }
            if (!Body.consume(TokenKind::RParen))
              return createStringError(inconvertibleErrorCode(),
                                       "malformed inline asm arguments");
          }
          if (ResultType == builder::InvalidHandle)
            return createStringError(inconvertibleErrorCode(),
                                     "inline asm needs a result type");
          builder::Handle FunctionType =
              Builder.functionType(ResultType, ArgumentTypes);
          builder::Handle Callee = Builder.constantInlineAsm(
              FunctionType, Asm, Constraints, SideEffects);
          if (FunctionType == builder::InvalidHandle ||
              Callee == builder::InvalidHandle)
            return createStringError(inconvertibleErrorCode(),
                                     "cannot build inline asm");
          if (!Body.consumeKeyword("to") || !Body.consumeKeyword("label") ||
              !Body.at(TokenKind::LocalName))
            return createStringError(inconvertibleErrorCode(),
                                     "expected asm fallthrough");
          StringRef FallthroughLabel = stripSigil(Body.spelling());
          Body.advance();
          auto Fallthrough = Blocks.find(FallthroughLabel);
          if (Fallthrough == Blocks.end())
            return createStringError(inconvertibleErrorCode(),
                                     "unknown callbr fallthrough");
          SmallVector<builder::Handle, 4> IndirectBlocks;
          if (Body.consume(TokenKind::LBracket)) {
            while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
              if (!Body.consumeKeyword("label") ||
                  !Body.at(TokenKind::LocalName))
                return createStringError(inconvertibleErrorCode(),
                                         "malformed callbr destination");
              StringRef Label = stripSigil(Body.spelling());
              Body.advance();
              auto Found = Blocks.find(Label);
              if (Found == Blocks.end())
                return createStringError(inconvertibleErrorCode(),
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
            return createStringError(inconvertibleErrorCode(), "%s",
                                     Message.c_str());
          }
          CurrentTerminated = true;
        } else {
          if (!Body.at(TokenKind::GlobalName))
            return createStringError(inconvertibleErrorCode(),
                                     "expected meta callee");
          StringRef Callee = stripSigil(Body.spelling());
          TokenIndex Location = Body.getIndex();
          Body.advance();
          if (!Body.consume(TokenKind::LParen))
            return createStringError(inconvertibleErrorCode(),
                                     "expected call arguments");
          SmallVector<builder::Handle, 4> Arguments;
          while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
            if (isNestedBuilderCall(Body))
              return createStringError(inconvertibleErrorCode(),
                                       "nested builder calls are not "
                                       "supported; assign the result to "
                                       "a meta handle first");
            auto Argument = operand(Body);
            if (!Argument)
              return createStringError(inconvertibleErrorCode(),
                                       "malformed call argument");
            Arguments.push_back(*Argument);
            if (!Body.consume(TokenKind::Comma))
              break;
          }
          if (!Body.consume(TokenKind::RParen))
            return createStringError(inconvertibleErrorCode(),
                                     "malformed call");
          if (!Body.consumeKeyword("to") || !Body.consumeKeyword("label") ||
              !Body.at(TokenKind::LocalName))
            return createStringError(inconvertibleErrorCode(),
                                     "expected normal destination");
          StringRef FirstLabel = stripSigil(Body.spelling());
          Body.advance();
          auto FirstBlock = Blocks.find(FirstLabel);
          if (FirstBlock == Blocks.end())
            return createStringError(inconvertibleErrorCode(),
                                     "unknown branch target");
          if (IsInvoke) {
            if (!Body.consumeKeyword("unwind") ||
                !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
              return createStringError(inconvertibleErrorCode(),
                                       "expected unwind destination");
            StringRef UnwindLabel = stripSigil(Body.spelling());
            Body.advance();
            auto UnwindBlock = Blocks.find(UnwindLabel);
            if (UnwindBlock == Blocks.end())
              return createStringError(inconvertibleErrorCode(),
                                       "unknown unwind target");
            Value =
                Emitter->emitRuntimeCall(Current, Callee, Arguments, Location);
            builder::Handle HasError = Emitter->emitHasError(Current);
            if (HasError == builder::InvalidHandle)
              return createStringError(inconvertibleErrorCode(),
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
                  return createStringError(inconvertibleErrorCode(),
                                           "malformed callbr destination");
                StringRef Label = stripSigil(Body.spelling());
                Body.advance();
                if (!Blocks.contains(Label))
                  return createStringError(inconvertibleErrorCode(),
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
        SmallVector<builder::Handle, 4> Handlers;
        if (Body.consume(TokenKind::LBracket)) {
          while (!Body.atEnd() && !Body.at(TokenKind::RBracket)) {
            if (!Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
              return createStringError(inconvertibleErrorCode(),
                                       "malformed catchswitch");
            StringRef Label = stripSigil(Body.spelling());
            Body.advance();
            auto Found = Blocks.find(Label);
            if (Found == Blocks.end())
              return createStringError(inconvertibleErrorCode(),
                                       "unknown catchswitch target");
            Handlers.push_back(Found->second);
            if (!Body.consume(TokenKind::Comma))
              break;
          }
          Body.consume(TokenKind::RBracket);
        }
        if (Handlers.empty())
          return createStringError(inconvertibleErrorCode(),
                                   "catchswitch requires a handler");
        Builder.br(Current, Handlers.front());
        CurrentTerminated = true;
        Value = Emitter->boxConstant(Value::integer(APInt(64, 0)));
      } else if (Opcode == "landingpad") {
        MetaType PadType;
        if (!parseMetaType(Body, PadType))
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(), "malformed load");
        Value = Builder.load(Current, I64, *Pointer);
      } else if (Opcode == "icmp") {
        StringRef Predicate = Body.spelling();
        Body.advance();
        if (Body.consumeKeyword("samesign"))
          ;
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(), "malformed icmp");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return createStringError(inconvertibleErrorCode(), "malformed icmp");
        unsigned Pred = 0;
        if (Predicate == "eq")
          Pred = CmpInst::ICMP_EQ;
        else if (Predicate == "ne")
          Pred = CmpInst::ICMP_NE;
        else if (Predicate == "slt")
          Pred = CmpInst::ICMP_SLT;
        else if (Predicate == "sle")
          Pred = CmpInst::ICMP_SLE;
        else if (Predicate == "sgt")
          Pred = CmpInst::ICMP_SGT;
        else if (Predicate == "sge")
          Pred = CmpInst::ICMP_SGE;
        else if (Predicate == "ult")
          Pred = CmpInst::ICMP_ULT;
        else if (Predicate == "ule")
          Pred = CmpInst::ICMP_ULE;
        else if (Predicate == "ugt")
          Pred = CmpInst::ICMP_UGT;
        else if (Predicate == "uge")
          Pred = CmpInst::ICMP_UGE;
        else
          return createStringError(inconvertibleErrorCode(),
                                   "unknown icmp predicate");
        Value = Emitter->emitICmp(Current, Pred, *Lhs, *Rhs);
      } else if (Opcode == "fcmp") {
        StringRef Predicate = Body.spelling();
        Body.advance();
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(), "malformed fcmp");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return createStringError(inconvertibleErrorCode(), "malformed fcmp");
        unsigned Pred = 0;
        if (Predicate == "oeq")
          Pred = CmpInst::FCMP_OEQ;
        else if (Predicate == "one")
          Pred = CmpInst::FCMP_ONE;
        else if (Predicate == "olt")
          Pred = CmpInst::FCMP_OLT;
        else if (Predicate == "ole")
          Pred = CmpInst::FCMP_OLE;
        else if (Predicate == "ogt")
          Pred = CmpInst::FCMP_OGT;
        else if (Predicate == "oge")
          Pred = CmpInst::FCMP_OGE;
        else if (Predicate == "ueq")
          Pred = CmpInst::FCMP_UEQ;
        else if (Predicate == "une")
          Pred = CmpInst::FCMP_UNE;
        else if (Predicate == "ult")
          Pred = CmpInst::FCMP_ULT;
        else if (Predicate == "ule")
          Pred = CmpInst::FCMP_ULE;
        else if (Predicate == "ugt")
          Pred = CmpInst::FCMP_UGT;
        else if (Predicate == "uge")
          Pred = CmpInst::FCMP_UGE;
        else
          return createStringError(inconvertibleErrorCode(),
                                   "unknown fcmp predicate");
        Value = Emitter->emitFCmp(Current, Pred, *Lhs, *Rhs);
      } else if (Opcode == "select") {
        auto Condition = operand(Body);
        if (!Condition || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed select");
        auto Yes = operand(Body);
        if (!Yes || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed select");
        auto No = operand(Body);
        if (!No)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed select");
        Value = Emitter->emitSelect(Current, *Condition, *Yes, *No);
      } else if (Opcode == "insertelement") {
        uint64_t Count = 0;
        bool IsFloat = false;
        unsigned Bits = 64;
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed insertelement type");
        builder::Handle Aggregate = builder::InvalidHandle;
        if (Body.atKeyword("zeroinitializer")) {
          Body.advance();
          Aggregate = Emitter->zeroVector(Count, IsFloat, Bits);
        } else {
          auto Found = operand(Body);
          if (!Found)
            return createStringError(inconvertibleErrorCode(),
                                     "malformed insertelement");
          Aggregate = *Found;
        }
        if (!Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed insertelement");
        auto Element = operand(Body);
        if (!Element || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed insertelement");
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::Integer))
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed extractelement type");
        auto Aggregate = operand(Body);
        if (!Aggregate || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed extractelement");
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::Integer))
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed shufflevector type");
        auto First = operand(Body);
        if (!First || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed shufflevector");
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed shufflevector type");
        auto Second = operand(Body);
        if (!Second || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed shufflevector");
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed shufflevector mask");
        auto Mask = operand(Body);
        if (!Mask)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed shufflevector mask");
        Value = Emitter->emitShuffle(Current, *First, *Second, *Mask);
      } else if (Opcode == "extractvalue") {
        MetaType AggregateType;
        if (!parseMetaType(Body, AggregateType))
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed extractvalue");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = Emitter->emitExtract(Current, Aggregate,
                                     static_cast<unsigned>(Index));
      } else if (Opcode == "insertvalue") {
        MetaType AggregateType;
        if (!parseMetaType(Body, AggregateType))
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed insertvalue");
        MetaType ElementType;
        if (!parseMetaType(Body, ElementType))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed insertvalue element type");
        auto Element = operand(Body);
        if (!Element || !Body.consume(TokenKind::Comma) ||
            !Body.at(TokenKind::Integer))
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed call result type");
        if (!Body.at(TokenKind::GlobalName))
          return createStringError(inconvertibleErrorCode(),
                                   "expected meta callee");
        StringRef Callee = stripSigil(Body.spelling());
        TokenIndex Location = Body.getIndex();
        Body.advance();
        if (Callee.starts_with("llvm.") && Callee != "llvm.va_start" &&
            Callee != "llvm.va_end" && Callee != "llvm.va_copy") {
          if (!HasResultType)
            return createStringError(inconvertibleErrorCode(),
                                     "intrinsic call needs a result type");
          builder::Handle ResultTypeHandle = builderType(CallResultType);
          if (ResultTypeHandle == builder::InvalidHandle)
            return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "expected call arguments");
        SmallVector<builder::Handle, 4> Arguments;
        while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
          if (isNestedBuilderCall(Body))
            return createStringError(
                inconvertibleErrorCode(),
                "nested builder calls are not supported; assign the result to "
                "a meta handle first");
          auto Argument = operand(Body);
          if (!Argument)
            return createStringError(inconvertibleErrorCode(),
                                     "malformed call argument");
          Arguments.push_back(*Argument);
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        if (!Body.consume(TokenKind::RParen))
          return createStringError(inconvertibleErrorCode(), "malformed call");
        unsigned AbiParams = 0;
        if (isValueAbiCall(Callee, AbiParams)) {
          if (Arguments.size() != AbiParams)
            return createStringError(inconvertibleErrorCode(),
                                     "malformed value ABI call");
          if (Callee.ends_with("value_element") && Arguments.size() == 2)
            Arguments[1] = Emitter->emitIntegerData(Current, Arguments[1]);
          SmallVector<builder::Handle, 4> Params(AbiParams, I64);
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
        SmallVector<builder::Handle, 4> Incoming;
        SmallVector<builder::Handle, 4> IncomingBlocks;
        SmallVector<std::pair<unsigned, StringRef>, 4> Deferred;
        while (Body.consume(TokenKind::LBracket)) {
          builder::Handle IncomingValue = builder::InvalidHandle;
          StringRef DeferredName;
          if (Body.at(TokenKind::LocalName) || Body.at(TokenKind::MetaName)) {
            StringRef Name = stripSigil(Body.spelling());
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
              return createStringError(inconvertibleErrorCode(),
                                       "malformed phi");
            IncomingValue = *Operand;
          }
          if (!Body.consume(TokenKind::Comma) || !Body.at(TokenKind::LocalName))
            return createStringError(inconvertibleErrorCode(), "malformed phi");
          StringRef Label = stripSigil(Body.spelling());
          Body.advance();
          if (!Body.consume(TokenKind::RBracket))
            return createStringError(inconvertibleErrorCode(), "malformed phi");
          auto Block = Blocks.find(Label);
          if (Block == Blocks.end())
            return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "expected a getelementptr source type");
        auto SourceSize = Layout.typeSize(SourceType);
        if (!SourceSize)
          return createStringError(
              inconvertibleErrorCode(),
              "cannot compute getelementptr offset for this type");
        if (!Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed getelementptr");
        auto Base = operand(Body);
        if (!Base)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed getelementptr base");
        bool RawBase = RawPointers.contains(*Base);
        builder::Handle SourceTypeHandle = builder::InvalidHandle;
        if (RawBase) {
          SourceTypeHandle = builderType(SourceType);
          if (SourceTypeHandle == builder::InvalidHandle)
            return createStringError(inconvertibleErrorCode(),
                                     "cannot lower getelementptr source type");
        }
        SmallVector<builder::Handle, 4> Indices;
        SmallVector<builder::Handle, 4> RawIndices;
        SmallVector<uint64_t, 4> Scales;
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
              return createStringError(inconvertibleErrorCode(),
                                       "malformed getelementptr index");
            Indices.push_back(*Index);
            if (RawBase) {
              builder::Handle Raw = Emitter->emitIntegerData(Current, *Index);
              if (Raw == builder::InvalidHandle)
                return createStringError(inconvertibleErrorCode(),
                                         "cannot lower getelementptr index");
              RawIndices.push_back(Raw);
            }
            Scales.push_back(*SourceSize);
            FirstIndex = false;
            continue;
          }
          if (!CurrentType->Complete)
            return createStringError(
                inconvertibleErrorCode(),
                "cannot compute getelementptr offset for this type");
          if ((CurrentType->IsArray || CurrentType->IsVector) &&
              CurrentType->Elements.size() == 1) {
            auto ElementSize = Layout.typeSize(CurrentType->Elements[0]);
            if (!ElementSize)
              return createStringError(
                  inconvertibleErrorCode(),
                  "cannot compute getelementptr offset for this type");
            auto Index = operand(Body, IndexBits, IndexFloat);
            if (!Index)
              return createStringError(inconvertibleErrorCode(),
                                       "malformed getelementptr index");
            Indices.push_back(*Index);
            if (RawBase) {
              builder::Handle Raw = Emitter->emitIntegerData(Current, *Index);
              if (Raw == builder::InvalidHandle)
                return createStringError(inconvertibleErrorCode(),
                                         "cannot lower getelementptr index");
              RawIndices.push_back(Raw);
            }
            Scales.push_back(*ElementSize);
            CurrentType = &CurrentType->Elements[0];
            continue;
          }
          uint64_t IndexValue = 0;
          if (!readConstantIndex(Body, IndexValue))
            return createStringError(
                inconvertibleErrorCode(),
                "getelementptr structure index must be a constant integer");
          if (IndexValue >= CurrentType->Elements.size()) {
            if (CurrentType->Elements.empty() && IndexValue == 0)
              continue;
            return createStringError(inconvertibleErrorCode(),
                                     "getelementptr index out of range");
          }
          if (RawBase)
            RawIndices.push_back(Builder.constantInteger(I64, IndexValue));
          auto FieldOffset = Layout.structFieldOffset(*CurrentType, IndexValue);
          if (!FieldOffset)
            return createStringError(
                inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed cast source type");
        auto Source = operand(Body);
        if (!Source || !Body.consumeKeyword("to"))
          return createStringError(inconvertibleErrorCode(), "malformed cast");
        MetaType TargetMeta;
        if (!parseMetaType(Body, TargetMeta))
          return createStringError(inconvertibleErrorCode(),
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
            return createStringError(inconvertibleErrorCode(),
                                     "cannot lower cast target type");
          if (!SourceRaw) {
            builder::Handle Integer =
                Emitter->emitIntegerData(Current, *Source);
            if (Integer == builder::InvalidHandle)
              return createStringError(inconvertibleErrorCode(),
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
              return createStringError(inconvertibleErrorCode(),
                                       "cannot convert pointer to integer");
            if (Bits < 64)
              Integer = Builder.cast(llvm::Instruction::Trunc, Current, Integer,
                                     TargetTypeHandle);
            else if (Bits > 64)
              Integer = Builder.cast(llvm::Instruction::ZExt, Current, Integer,
                                     TargetTypeHandle);
            if (Integer == builder::InvalidHandle)
              return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "unsupported meta opcode '" + Opcode + "'");
        while (Body.at(TokenKind::Identifier) &&
               (Body.spelling() == "nuw" || Body.spelling() == "nsw" ||
                Body.spelling() == "exact" || Body.spelling() == "disjoint"))
          Body.advance();
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return createStringError(inconvertibleErrorCode(),
                                   "malformed binary operation");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed binary operation");
        Value = Emitter->emitBinary(Current, InstructionOpcode, *Lhs, *Rhs);
      }
      if (Value == builder::InvalidHandle) {
        std::string Message = "meta instruction failed";
        if (!Builder.lastError().empty())
          Message += ": " + Builder.lastError().str();
        return createStringError(inconvertibleErrorCode(), "%s",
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
        return createStringError(inconvertibleErrorCode(),
                                 "malformed call result type");
      if (!Body.at(TokenKind::GlobalName))
        return createStringError(inconvertibleErrorCode(),
                                 "expected meta callee");
      StringRef Callee = stripSigil(Body.spelling());
      TokenIndex Location = Body.getIndex();
      Body.advance();
      if (Callee.starts_with("llvm.") && Callee != "llvm.va_start" &&
          Callee != "llvm.va_end" && Callee != "llvm.va_copy") {
        if (!HasResultType)
          return createStringError(inconvertibleErrorCode(),
                                   "intrinsic call needs a result type");
        builder::Handle ResultTypeHandle = builderType(CallResultType);
        if (ResultTypeHandle == builder::InvalidHandle)
          return createStringError(inconvertibleErrorCode(),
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
        return createStringError(inconvertibleErrorCode(),
                                 "expected call arguments");
      SmallVector<builder::Handle, 4> Arguments;
      while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
        if (isNestedBuilderCall(Body))
          return createStringError(
              inconvertibleErrorCode(),
              "nested builder calls are not supported; assign the result to "
              "a meta handle first");
        auto Argument = operand(Body);
        if (!Argument)
          return createStringError(inconvertibleErrorCode(),
                                   "malformed call argument");
        Arguments.push_back(*Argument);
        if (!Body.consume(TokenKind::Comma))
          break;
      }
      if (!Body.consume(TokenKind::RParen))
        return createStringError(inconvertibleErrorCode(), "malformed call");
      if (Callee == "llvm.va_start" || Callee == "llvm.va_end" ||
          Callee == "llvm.va_copy") {
        if (Callee == "llvm.va_start") {
          if (Arguments.size() != 1 || VarArgsSlot == builder::InvalidHandle)
            return createStringError(
                inconvertibleErrorCode(),
                "va_start requires a variadic define and one pointer");
          builder::Handle Zero = Builder.constantInteger(I64, 0);
          Builder.store(Current, Zero, Arguments[0]);
        } else if (Callee == "llvm.va_copy") {
          if (Arguments.size() != 2)
            return createStringError(inconvertibleErrorCode(),
                                     "va_copy requires two pointers");
          builder::Handle Index = Builder.load(Current, I64, Arguments[1]);
          if (Index == builder::InvalidHandle)
            return createStringError(inconvertibleErrorCode(),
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
          return createStringError(inconvertibleErrorCode(),
                                   "malformed value ABI call");
        if (Callee.ends_with("value_element") && Arguments.size() == 2)
          Arguments[1] = Emitter->emitIntegerData(Current, Arguments[1]);
        SmallVector<builder::Handle, 4> Params(AbiParams, I64);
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
        return createStringError(inconvertibleErrorCode(), "call failed");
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
