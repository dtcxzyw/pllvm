// SPDX-License-Identifier: Apache-2.0

#include "MetaJITEvaluator.h"

#include "SemaInternal.h"

namespace pllvm {

MetaJITEvaluator::MetaJITEvaluator(const FunctionMap &Functions)
    : Functions(Functions) {}

std::optional<llvm::APInt>
MetaJITEvaluator::evaluate(const MetaFunctionDefinition &Definition,
                           llvm::ArrayRef<llvm::APInt> Arguments,
                           meta::ValueKind ReturnKind, unsigned ReturnBits) {
  if (ReturnKind != meta::ValueKind::Integer)
    return std::nullopt;
  auto JitOrErr = meta::JIT::create();
  if (!JitOrErr) {
    llvm::consumeError(JitOrErr.takeError());
    return std::nullopt;
  }
  std::unique_ptr<meta::JIT> Jit = std::move(*JitOrErr);
  builder::Builder Builder(Jit->getContext(), "pllvm-meta");
  builder::Handle I64 = Builder.integerType(64);
  if (I64 == builder::InvalidHandle)
    return std::nullopt;

  CompileContext Context(Builder, I64);

  if (compileFunction(Context, Definition) == builder::InvalidHandle) {
    if (llvm::sys::Process::GetEnv("PLLVM_DEBUG_JIT"))
      llvm::errs() << "JIT compile failed: " << Builder.lastError() << "\n";
    return std::nullopt;
  }
  std::string ErrorText;
  if (!Builder.verify(ErrorText)) {
    if (llvm::sys::Process::GetEnv("PLLVM_DEBUG_JIT"))
      llvm::errs() << "JIT verify failed: " << ErrorText << "\n";
    return std::nullopt;
  }
  if (llvm::Error Error = Jit->addModule(Builder.takeModule())) {
    llvm::consumeError(std::move(Error));
    return std::nullopt;
  }
  llvm::SmallVector<int64_t, 4> CallArguments;
  for (const llvm::APInt &Argument : Arguments)
    CallArguments.push_back(static_cast<int64_t>(Argument.getSExtValue()));
  auto Value = Jit->callInt(Definition.Name, CallArguments);
  if (!Value) {
    llvm::consumeError(Value.takeError());
    return std::nullopt;
  }
  return llvm::APInt(64, static_cast<uint64_t>(*Value), true)
      .sextOrTrunc(ReturnBits ? ReturnBits : 64);
}

builder::Handle
MetaJITEvaluator::compileFunction(CompileContext &Context,
                                  const MetaFunctionDefinition &Def) {
  // An active compilation means the function calls itself, directly or
  // through another meta function. Refuse to compile it so the interpreter
  // reports the recursion instead of emitting a self-call that recurses
  // forever at JIT time.
  if (Context.Compiling.contains(Def.Name))
    return builder::InvalidHandle;
  auto Existing = Context.FunctionHandles.find(Def.Name);
  if (Existing != Context.FunctionHandles.end())
    return Existing->second;
  if (!Context.Compiling.insert(Def.Name).second)
    return builder::InvalidHandle;
  auto Parameters =
      meta::parseParameters(*Def.Tokens, Def.ParamsBegin, Def.ParamsEnd, false);
  if (!Parameters) {
    Context.Compiling.erase(Def.Name);
    return builder::InvalidHandle;
  }
  llvm::SmallVector<builder::Handle, 4> ParameterTypes(Parameters->size(),
                                                       Context.I64);
  builder::Handle FunctionType =
      Context.Builder.functionType(Context.I64, ParameterTypes);
  builder::Handle Function = Context.Builder.function(FunctionType, Def.Name);
  if (FunctionType == builder::InvalidHandle ||
      Function == builder::InvalidHandle) {
    Context.Compiling.erase(Def.Name);
    return builder::InvalidHandle;
  }
  Context.FunctionHandles[Def.Name] = Function;
  builder::Handle Entry = Context.Builder.block(Function, "entry");
  if (Entry == builder::InvalidHandle) {
    Context.Compiling.erase(Def.Name);
    return builder::InvalidHandle;
  }

  llvm::StringMap<builder::Handle> Values;
  for (size_t I = 0; I != Parameters->size(); ++I) {
    builder::Handle Parameter =
        Context.Builder.parameter(Entry, Context.I64, (*Parameters)[I].Name);
    if (Parameter == builder::InvalidHandle) {
      Context.Compiling.erase(Def.Name);
      return builder::InvalidHandle;
    }
    Values[(*Parameters)[I].Name] = Parameter;
  }

  llvm::StringMap<builder::Handle> Blocks;
  Blocks["entry"] = Entry;
  {
    TokenCursor Scan(*Def.Tokens, TokenIndex(Def.BodyOpen.getRawEncoding() + 1),
                     Def.BodyClose);
    while (!Scan.atEnd()) {
      if (Scan.at(TokenKind::Identifier) &&
          Scan.peek(1).Kind == TokenKind::Colon) {
        std::string Label = Scan.spelling().str();
        Scan.advance(2);
        if (!Blocks.count(Label)) {
          builder::Handle LabelBlock = Context.Builder.block(Function, Label);
          if (LabelBlock == builder::InvalidHandle) {
            Context.Compiling.erase(Def.Name);
            return builder::InvalidHandle;
          }
          Blocks[Label] = LabelBlock;
        }
        continue;
      }
      Scan.advance();
    }
  }

  return compileBody(Context, Def, Function, Entry, Values, Blocks);
}

builder::Handle
MetaJITEvaluator::compileBody(CompileContext &Context,
                              const MetaFunctionDefinition &Def,
                              builder::Handle Function, builder::Handle Entry,
                              llvm::StringMap<builder::Handle> &Values,
                              llvm::StringMap<builder::Handle> &Blocks) {
  builder::Handle Current = Entry;
  TokenCursor Body(*Def.Tokens, TokenIndex(Def.BodyOpen.getRawEncoding() + 1),
                   Def.BodyClose);
  bool SawReturn = false;
  while (!Body.atEnd()) {
    if (Body.at(TokenKind::LocalName) &&
        Body.peek(1).Kind == TokenKind::Equal) {
      std::string Result = stripSigil(Body.spelling());
      uint32_t Line = Def.Tokens->getLine(Body.getIndex());
      Body.advance(2);
      std::string Opcode = Body.spelling().str();
      Body.advance();
      builder::Handle Value = builder::InvalidHandle;
      if (Opcode == "alloca") {
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        Value = Context.Builder.createAlloca(Current, Context.I64);
      } else if (Opcode == "load") {
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        Body.consumeKeyword("ptr");
        auto Pointer = parseOperand(Context, Body, Values);
        if (!Pointer)
          return builder::InvalidHandle;
        Value = Context.Builder.load(Current, Context.I64, *Pointer, 0, false);
      } else if (Opcode == "icmp") {
        std::string Predicate = Body.spelling().str();
        Body.advance();
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        auto Lhs = parseOperand(Context, Body, Values);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return builder::InvalidHandle;
        auto Rhs = parseOperand(Context, Body, Values);
        if (!Rhs)
          return builder::InvalidHandle;
        unsigned PredicateValue = 0;
        if (Predicate == "eq")
          PredicateValue = llvm::CmpInst::ICMP_EQ;
        else if (Predicate == "ne")
          PredicateValue = llvm::CmpInst::ICMP_NE;
        else if (Predicate == "slt")
          PredicateValue = llvm::CmpInst::ICMP_SLT;
        else if (Predicate == "sle")
          PredicateValue = llvm::CmpInst::ICMP_SLE;
        else if (Predicate == "sgt")
          PredicateValue = llvm::CmpInst::ICMP_SGT;
        else if (Predicate == "sge")
          PredicateValue = llvm::CmpInst::ICMP_SGE;
        else if (Predicate == "ult")
          PredicateValue = llvm::CmpInst::ICMP_ULT;
        else if (Predicate == "ule")
          PredicateValue = llvm::CmpInst::ICMP_ULE;
        else if (Predicate == "ugt")
          PredicateValue = llvm::CmpInst::ICMP_UGT;
        else if (Predicate == "uge")
          PredicateValue = llvm::CmpInst::ICMP_UGE;
        else
          return builder::InvalidHandle;
        Value = Context.Builder.icmp(PredicateValue, Current, *Lhs, *Rhs);
      } else if (Opcode == "select") {
        auto Condition = parseOperand(Context, Body, Values);
        if (!Condition || !Body.consume(TokenKind::Comma))
          return builder::InvalidHandle;
        auto TrueValue = parseOperand(Context, Body, Values);
        if (!TrueValue || !Body.consume(TokenKind::Comma))
          return builder::InvalidHandle;
        auto FalseValue = parseOperand(Context, Body, Values);
        if (!FalseValue)
          return builder::InvalidHandle;
        Value = Context.Builder.select(Current, *Condition, *TrueValue,
                                       *FalseValue);
      } else if (Opcode == "insertvalue") {
        builder::Handle AggregateType = parseType(Context, Body);
        if (AggregateType == builder::InvalidHandle)
          return builder::InvalidHandle;
        builder::Handle Aggregate;
        if (Body.atKeyword("zeroinitializer")) {
          Body.advance();
          Aggregate = Context.Builder.constantZero(AggregateType);
        } else if (Body.atKeyword("undef")) {
          Body.advance();
          Aggregate = Context.Builder.undef(AggregateType);
        } else {
          auto Found = parseOperand(Context, Body, Values);
          if (!Found)
            return builder::InvalidHandle;
          Aggregate = *Found;
        }
        if (!Body.consume(TokenKind::Comma))
          return builder::InvalidHandle;
        builder::Handle ElementType = parseType(Context, Body);
        if (ElementType == builder::InvalidHandle)
          return builder::InvalidHandle;
        auto Element = parseOperand(Context, Body, Values);
        if (!Element || !Body.consume(TokenKind::Comma) ||
            !Body.at(TokenKind::Integer))
          return builder::InvalidHandle;
        uint64_t Index = 0;
        if (Body.spelling().getAsInteger(10, Index))
          return builder::InvalidHandle;
        Body.advance();
        Value = Context.Builder.insertValue(Current, Aggregate, *Element,
                                            static_cast<unsigned>(Index));
      } else if (Opcode == "extractvalue") {
        builder::Handle AggregateType = parseType(Context, Body);
        if (AggregateType == builder::InvalidHandle)
          return builder::InvalidHandle;
        auto Aggregate = parseOperand(Context, Body, Values);
        if (!Aggregate || !Body.consume(TokenKind::Comma) ||
            !Body.at(TokenKind::Integer))
          return builder::InvalidHandle;
        uint64_t Index = 0;
        if (Body.spelling().getAsInteger(10, Index))
          return builder::InvalidHandle;
        Body.advance();
        Value = Context.Builder.extractValue(Current, *Aggregate,
                                             static_cast<unsigned>(Index));
      } else if (Opcode == "fadd" || Opcode == "fsub" || Opcode == "fmul" ||
                 Opcode == "fdiv" || Opcode == "frem") {
        builder::Handle Type = parseType(Context, Body);
        if (Type == builder::InvalidHandle)
          return builder::InvalidHandle;
        auto Lhs = parseOperand(Context, Body, Values);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return builder::InvalidHandle;
        auto Rhs = parseOperand(Context, Body, Values);
        if (!Rhs)
          return builder::InvalidHandle;
        unsigned InstructionOpcode = llvm::Instruction::FAdd;
        if (Opcode == "fsub")
          InstructionOpcode = llvm::Instruction::FSub;
        else if (Opcode == "fmul")
          InstructionOpcode = llvm::Instruction::FMul;
        else if (Opcode == "fdiv")
          InstructionOpcode = llvm::Instruction::FDiv;
        else if (Opcode == "frem")
          InstructionOpcode = llvm::Instruction::FRem;
        Value = Context.Builder.instruction(InstructionOpcode, Current,
                                            {*Lhs, *Rhs}, Type);
      } else if (Opcode == "fcmp") {
        std::string Predicate = Body.spelling().str();
        Body.advance();
        builder::Handle Type = parseType(Context, Body);
        if (Type == builder::InvalidHandle)
          return builder::InvalidHandle;
        auto Lhs = parseOperand(Context, Body, Values);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return builder::InvalidHandle;
        auto Rhs = parseOperand(Context, Body, Values);
        if (!Rhs)
          return builder::InvalidHandle;
        unsigned PredicateValue = 0;
        if (Predicate == "oeq")
          PredicateValue = llvm::CmpInst::FCMP_OEQ;
        else if (Predicate == "one")
          PredicateValue = llvm::CmpInst::FCMP_ONE;
        else if (Predicate == "olt")
          PredicateValue = llvm::CmpInst::FCMP_OLT;
        else if (Predicate == "ole")
          PredicateValue = llvm::CmpInst::FCMP_OLE;
        else if (Predicate == "ogt")
          PredicateValue = llvm::CmpInst::FCMP_OGT;
        else if (Predicate == "oge")
          PredicateValue = llvm::CmpInst::FCMP_OGE;
        else if (Predicate == "ueq")
          PredicateValue = llvm::CmpInst::FCMP_UEQ;
        else if (Predicate == "une")
          PredicateValue = llvm::CmpInst::FCMP_UNE;
        else if (Predicate == "ult")
          PredicateValue = llvm::CmpInst::FCMP_ULT;
        else if (Predicate == "ule")
          PredicateValue = llvm::CmpInst::FCMP_ULE;
        else if (Predicate == "ugt")
          PredicateValue = llvm::CmpInst::FCMP_UGT;
        else if (Predicate == "uge")
          PredicateValue = llvm::CmpInst::FCMP_UGE;
        else
          return builder::InvalidHandle;
        Value = Context.Builder.fcmp(PredicateValue, Current, *Lhs, *Rhs);
      } else if (Opcode == "call") {
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        if (!Body.at(TokenKind::GlobalName))
          return builder::InvalidHandle;
        std::string Callee = stripSigil(Body.spelling());
        Body.advance();
        builder::Handle CalleeFunction = builder::InvalidHandle;
        bool AbiFunction = false;
        unsigned AbiParamCount = 0;
        if (Callee == "pllvm.meta.value_text_length" ||
            Callee == "pllvm.meta.value_text_data" ||
            Callee == "pllvm.meta.value_integer_data" ||
            Callee == "pllvm.meta.value_float_data" ||
            Callee == "pllvm.meta.value_kind" ||
            Callee == "pllvm.meta.value_element_count") {
          AbiFunction = true;
          AbiParamCount = 1;
        } else if (Callee == "pllvm.meta.value_element") {
          AbiFunction = true;
          AbiParamCount = 2;
        }
        if (AbiFunction) {
          llvm::SmallVector<builder::Handle, 4> AbiParams(AbiParamCount,
                                                          Context.I64);
          builder::Handle AbiType =
              Context.Builder.functionType(Context.I64, AbiParams);
          CalleeFunction = Context.Builder.function(AbiType, Callee);
        } else {
          auto CalleeDef = Functions.find(Callee);
          if (CalleeDef == Functions.end())
            return builder::InvalidHandle;
          CalleeFunction = compileFunction(Context, CalleeDef->second);
        }
        if (CalleeFunction == builder::InvalidHandle)
          return builder::InvalidHandle;
        if (!Body.consume(TokenKind::LParen))
          return builder::InvalidHandle;
        llvm::SmallVector<builder::Handle, 4> CallArguments;
        while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
          while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                 isTypeKeyword(Body.spelling()))
            Body.advance();
          auto Argument = parseOperand(Context, Body, Values);
          if (!Argument)
            return builder::InvalidHandle;
          CallArguments.push_back(*Argument);
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        if (!Body.consume(TokenKind::RParen))
          return builder::InvalidHandle;
        Value = Context.Builder.call(Current, CalleeFunction, CallArguments);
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
        else
          return builder::InvalidHandle;
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        auto Lhs = parseOperand(Context, Body, Values);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return builder::InvalidHandle;
        auto Rhs = parseOperand(Context, Body, Values);
        if (!Rhs)
          return builder::InvalidHandle;
        Value = Context.Builder.instruction(InstructionOpcode, Current,
                                            {*Lhs, *Rhs}, Context.I64);
      }
      if (Value == builder::InvalidHandle)
        return builder::InvalidHandle;
      Values[Result] = Value;
      while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("ret")) {
      Body.advance();
      while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
             isTypeKeyword(Body.spelling()))
        Body.advance();
      auto Result = parseOperand(Context, Body, Values);
      if (!Result ||
          Context.Builder.ret(Current, *Result) != builder::InvalidHandle)
        return builder::InvalidHandle;
      SawReturn = true;
      uint32_t Line = Def.Tokens->getLine(Body.getIndex());
      while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("store")) {
      Body.advance();
      while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
             isTypeKeyword(Body.spelling()))
        Body.advance();
      auto Stored = parseOperand(Context, Body, Values);
      if (!Stored || !Body.consume(TokenKind::Comma) ||
          !Body.consumeKeyword("ptr"))
        return builder::InvalidHandle;
      auto Pointer = parseOperand(Context, Body, Values);
      if (!Pointer || Context.Builder.store(Current, *Stored, *Pointer, 0,
                                            false) == builder::InvalidHandle)
        return builder::InvalidHandle;
      uint32_t Line = Def.Tokens->getLine(Body.getIndex());
      while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("br")) {
      Body.advance();
      if (Body.consumeKeyword("label")) {
        if (!Body.at(TokenKind::LocalName))
          return builder::InvalidHandle;
        std::string Target = stripSigil(Body.spelling());
        auto Found = Blocks.find(Target);
        if (Found == Blocks.end() ||
            Context.Builder.br(Current, Found->second) !=
                builder::InvalidHandle)
          return builder::InvalidHandle;
      } else {
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        auto Condition = parseOperand(Context, Body, Values);
        if (!Condition || !Body.consume(TokenKind::Comma) ||
            !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return builder::InvalidHandle;
        std::string YesName = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::Comma) || !Body.consumeKeyword("label") ||
            !Body.at(TokenKind::LocalName))
          return builder::InvalidHandle;
        std::string NoName = stripSigil(Body.spelling());
        auto Yes = Blocks.find(YesName);
        auto No = Blocks.find(NoName);
        if (Yes == Blocks.end() || No == Blocks.end() ||
            Context.Builder.condBr(Current, *Condition, Yes->second,
                                   No->second) == builder::InvalidHandle)
          return builder::InvalidHandle;
      }
      uint32_t Line = Def.Tokens->getLine(Body.getIndex());
      while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.at(TokenKind::Identifier) &&
        Body.peek(1).Kind == TokenKind::Colon) {
      std::string Label = Body.spelling().str();
      auto Found = Blocks.find(Label);
      if (Found == Blocks.end())
        return builder::InvalidHandle;
      Current = Found->second;
      Body.advance(2);
      continue;
    }
    if (Body.at(TokenKind::Identifier) || Body.at(TokenKind::GlobalName) ||
        Body.at(TokenKind::LocalName))
      return builder::InvalidHandle;
    Body.advance();
  }
  if (!SawReturn) {
    Context.Compiling.erase(Def.Name);
    return builder::InvalidHandle;
  }
  Context.Compiling.erase(Def.Name);
  return Function;
}

builder::Handle MetaJITEvaluator::parseType(CompileContext &Context,
                                            TokenCursor &Cursor) {
  if (Cursor.consume(TokenKind::LBrace)) {
    llvm::SmallVector<builder::Handle, 4> Fields;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      builder::Handle Field = parseType(Context, Cursor);
      if (Field == builder::InvalidHandle)
        return builder::InvalidHandle;
      Fields.push_back(Field);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    if (!Cursor.consume(TokenKind::RBrace))
      return builder::InvalidHandle;
    return Context.Builder.structType(Fields, false);
  }
  if (Cursor.consume(TokenKind::LBracket)) {
    uint64_t Count = 0;
    if (Cursor.at(TokenKind::Integer)) {
      if (Cursor.spelling().getAsInteger(10, Count))
        return builder::InvalidHandle;
      Cursor.advance();
    }
    if (!Cursor.consumeKeyword("x"))
      return builder::InvalidHandle;
    builder::Handle Element = parseType(Context, Cursor);
    if (Element == builder::InvalidHandle)
      return builder::InvalidHandle;
    if (!Cursor.consume(TokenKind::RBracket))
      return builder::InvalidHandle;
    return Context.Builder.arrayType(Element, Count);
  }
  if (!Cursor.at(TokenKind::Identifier))
    return builder::InvalidHandle;
  llvm::StringRef Spelling = Cursor.spelling();
  Cursor.advance();
  if (Spelling == "float")
    return Context.Builder.floatType(2);
  if (Spelling == "double")
    return Context.Builder.floatType(3);
  if (Spelling == "half")
    return Context.Builder.floatType(0);
  if (Spelling == "bfloat")
    return Context.Builder.floatType(1);
  if (Spelling == "x86_fp80")
    return Context.Builder.floatType(4);
  if (Spelling == "fp128")
    return Context.Builder.floatType(5);
  if (Spelling == "ppc_fp128")
    return Context.Builder.floatType(6);
  if (Spelling == "ptr")
    return Context.Builder.pointerType();
  if (Spelling.starts_with("i") && Spelling.size() > 1) {
    unsigned Bits = 0;
    if (!Spelling.drop_front().getAsInteger(10, Bits))
      return Context.Builder.integerType(Bits);
  }
  return builder::InvalidHandle;
}

std::optional<builder::Handle>
MetaJITEvaluator::parseOperand(CompileContext &Context, TokenCursor &Cursor,
                               const llvm::StringMap<builder::Handle> &Values) {
  bool Negative = Cursor.at(TokenKind::Minus);
  if (Negative)
    Cursor.advance();
  if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName)) {
    std::string Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    auto It = Values.find(Name);
    if (It == Values.end())
      return builder::InvalidHandle;
    return It->second;
  }
  if (Cursor.at(TokenKind::Integer)) {
    llvm::StringRef Text = Cursor.spelling();
    Cursor.advance();
    uint64_t Value = 0;
    if (Text.getAsInteger(10, Value))
      return builder::InvalidHandle;
    llvm::APInt ConstantValue(64, Value);
    if (Negative)
      ConstantValue = -ConstantValue;
    builder::Handle Constant =
        Context.Builder.constantInteger(Context.I64, ConstantValue);
    return Constant == builder::InvalidHandle
               ? std::nullopt
               : std::optional<builder::Handle>(Constant);
  }
  return builder::InvalidHandle;
}

} // namespace pllvm
