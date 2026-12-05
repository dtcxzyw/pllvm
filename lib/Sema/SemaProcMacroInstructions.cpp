// SPDX-License-Identifier: Apache-2.0

#include "SemaProcMacroContext.h"

namespace pllvm {

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcBlockCall(ProcMacroContext &Context,
                              llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.block") {
    if (!Context.require(2) ||
        !Context.requireKind(0, ProcValue::Kind::Function) ||
        (Args[1].ValueKind != ProcValue::Kind::String &&
         Args[1].ValueKind != ProcValue::Kind::Symbol)) {
      reportBuilderError(Location, {"block expects a function and a name"});
      return Result;
    }
    semir::FunctionId FunctionId(static_cast<uint32_t>(Args[0].ID));
    semir::Function &Function = Module.Functions[FunctionId.getRawEncoding()];
    std::string Name = Args[1].Text;
    semir::BlockId Block =
        Module.Blocks.add(Module.Names.add(Name), FunctionId);
    Function.Blocks.push_back(Block);
    Result.ValueKind = ProcValue::Kind::Block;
    Result.ID = Block.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.param") {
    semir::BlockId Block = Context.blockArg(0);
    semir::TypeId Type = Context.typeArg(1);
    if (!Context.require(2) || !Block.isValid() || !Type.isValid()) {
      reportBuilderError(Location, {"param expects a block and a type"});
      return Result;
    }
    if (Args.size() > 2 && Args[2].ValueKind != ProcValue::Kind::String &&
        Args[2].ValueKind != ProcValue::Kind::Symbol) {
      reportBuilderError(Location, {"param name must be a string or symbol"});
      return Result;
    }
    semir::FunctionId FunctionId = Module.Blocks.get(Block).Parent;
    semir::Function &Function = Module.Functions[FunctionId.getRawEncoding()];
    std::string Name = Args.size() > 2 ? Args[2].Text : "";
    semir::ValueId Value =
        Module.Values.add(semir::ValueKind::Argument, Type,
                          static_cast<uint32_t>(Function.Params.size()));
    Function.Params.push_back(Value);
    Function.ParamNames.push_back(Module.Names.add(Name));
    Function.ParamAttributes.emplace_back();
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    NamedValues[Name] = Value;
    resolveDeferredLocal(FunctionId, Name, Value);
    return Result;
  }
  return std::nullopt;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcInstructionCall(ProcMacroContext &Context,
                                    llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.current_insertion_point") {
    if (CurrentInsertionPoint == ~0u) {
      reportBuilderError(Location, {"current_insertion_point is not set"});
      return Result;
    }
    Result.ValueKind = ProcValue::Kind::InsertionPoint;
    Result.ID = CurrentInsertionPoint;
    return Result;
  }
  if (Callee == "@pllvm.insertion_point_at_end") {
    if (!Context.require(1) ||
        !Context.requireKind(0, ProcValue::Kind::Block)) {
      reportBuilderError(Location, {"insertion_point_at_end expects a block"});
      return Result;
    }
    semir::BlockId Block = Context.blockArg(0);
    Result.ValueKind = ProcValue::Kind::InsertionPoint;
    Result.ID = Context.makeInsertionPoint(
        Block, Module.Blocks.get(Block).Insts.size());
    return Result;
  }
  if (Callee == "@pllvm.insertion_point_before") {
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location, {"insertion_point_before expects an instruction result"});
      return Result;
    }
    semir::ValueId Value = Context.valueArg(0);
    const semir::Value &Record = Module.Values.get(Value);
    if (Record.Kind != semir::ValueKind::Instruction) {
      reportBuilderError(
          Location, {"insertion_point_before expects an instruction result"});
      return Result;
    }
    semir::InstId Inst(Record.Data);
    for (size_t I = 0; I != Module.Blocks.size(); ++I) {
      semir::BlockId Block(static_cast<uint32_t>(I));
      const semir::Block &Record = Module.Blocks.get(Block);
      for (size_t J = 0; J != Record.Insts.size(); ++J) {
        if (Record.Insts[J] != Inst)
          continue;
        Result.ValueKind = ProcValue::Kind::InsertionPoint;
        Result.ID = Context.makeInsertionPoint(Block, J);
        return Result;
      }
    }
    reportBuilderError(
        Location,
        {"insertion_point_before requires an instruction in a block"});
    return Result;
  }
  if (Callee == "@pllvm.set_insertion_point") {
    if (!Context.require(1) ||
        Args[0].ValueKind != ProcValue::Kind::InsertionPoint ||
        Args[0].ID >= InsertionPoints.size()) {
      reportBuilderError(Location,
                         {"set_insertion_point expects an insertion point"});
      return Result;
    }
    CurrentInsertionPoint = static_cast<uint32_t>(Args[0].ID);
    return Result;
  }
  if (Callee == "@pllvm.split_block") {
    if (CurrentInsertionPoint == ~0u) {
      reportBuilderError(Location,
                         {"split_block requires a current insertion point"});
      return Result;
    }
    InsertionPoint &Point =
        InsertionPoints[static_cast<size_t>(CurrentInsertionPoint)];
    semir::FunctionId Parent = Module.Blocks.get(Point.Block).Parent;
    std::string Name = "macro.split." + std::to_string(Module.Blocks.size());
    semir::BlockId Continuation =
        Module.Blocks.add(Module.Names.add(Name), Parent);
    Module.Functions[Parent.getRawEncoding()].Blocks.push_back(Continuation);
    size_t Index =
        std::min(Point.Index, Module.Blocks.get(Point.Block).Insts.size());
    auto &Original = Module.Blocks.get(Point.Block);
    auto &Moved = Module.Blocks.get(Continuation);
    Moved.Insts.append(Original.Insts.begin() + Index, Original.Insts.end());
    Original.Insts.resize(Index);
    if (CurrentInsertionPoint == ActiveProcInsertionPoint)
      ActiveSplitContinuation = Continuation;
    Result.ValueKind = ProcValue::Kind::Block;
    Result.ID = Continuation.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.set_name") {
    if (!Context.require(2) || Args[0].ValueKind != ProcValue::Kind::Value ||
        (Args[1].ValueKind != ProcValue::Kind::String &&
         Args[1].ValueKind != ProcValue::Kind::Symbol)) {
      reportBuilderError(Location,
                         {"set_name expects an instruction result and a name"});
      return Result;
    }
    semir::ValueId Value = Context.valueArg(0);
    const semir::Value &Record = Module.Values.get(Value);
    if (Record.Kind != semir::ValueKind::Instruction) {
      reportBuilderError(Location, {"set_name expects an instruction result"});
      return Result;
    }
    std::string Name = Args[1].Text;
    if (!Name.empty() && Name.front() == '@')
      Name.erase(Name.begin());
    semir::InstId Inst(Record.Data);
    Module.InstNames.resize(Module.Insts.size());
    Module.InstNames[Inst.getRawEncoding()] = Module.Names.add(Name);
    NamedValues[Name] = Value;
    for (size_t I = 0; I != Module.Blocks.size(); ++I) {
      semir::BlockId Block(static_cast<uint32_t>(I));
      const semir::Block &BlockRecord = Module.Blocks.get(Block);
      if (llvm::find(BlockRecord.Insts, Inst) == BlockRecord.Insts.end())
        continue;
      resolveDeferredLocal(BlockRecord.Parent, Name, Value);
      break;
    }
    return Result;
  }

  bool InstructionIntrinsic = llvm::StringSwitch<bool>(Callee)
                                  .Cases({"@pllvm.add",
                                          "@pllvm.sub",
                                          "@pllvm.mul",
                                          "@pllvm.udiv",
                                          "@pllvm.sdiv",
                                          "@pllvm.urem",
                                          "@pllvm.srem",
                                          "@pllvm.shl",
                                          "@pllvm.lshr",
                                          "@pllvm.ashr",
                                          "@pllvm.and",
                                          "@pllvm.or",
                                          "@pllvm.xor",
                                          "@pllvm.fadd",
                                          "@pllvm.fsub",
                                          "@pllvm.fmul",
                                          "@pllvm.fdiv",
                                          "@pllvm.frem",
                                          "@pllvm.fneg",
                                          "@pllvm.icmp",
                                          "@pllvm.fcmp",
                                          "@pllvm.select",
                                          "@pllvm.phi",
                                          "@pllvm.ret",
                                          "@pllvm.br",
                                          "@pllvm.cond_br",
                                          "@pllvm.switch",
                                          "@pllvm.indirectbr",
                                          "@pllvm.unreachable",
                                          "@pllvm.alloca",
                                          "@pllvm.load",
                                          "@pllvm.store",
                                          "@pllvm.getelementptr",
                                          "@pllvm.gep",
                                          "@pllvm.zext",
                                          "@pllvm.sext",
                                          "@pllvm.trunc",
                                          "@pllvm.bitcast",
                                          "@pllvm.fptrunc",
                                          "@pllvm.fpext",
                                          "@pllvm.ptrtoint",
                                          "@pllvm.ptrtoaddr",
                                          "@pllvm.inttoptr",
                                          "@pllvm.addrspacecast",
                                          "@pllvm.fptosi",
                                          "@pllvm.fptoui",
                                          "@pllvm.sitofp",
                                          "@pllvm.uitofp",
                                          "@pllvm.call",
                                          "@pllvm.invoke",
                                          "@pllvm.callbr",
                                          "@pllvm.freeze",
                                          "@pllvm.extractvalue",
                                          "@pllvm.insertvalue",
                                          "@pllvm.extractelement",
                                          "@pllvm.insertelement",
                                          "@pllvm.shufflevector",
                                          "@pllvm.va_arg",
                                          "@pllvm.resume",
                                          "@pllvm.instruction"},
                                         true)
                                  .Default(false);
  if (InstructionIntrinsic) {
    if (CurrentInsertionPoint == ~0u) {
      reportBuilderError(
          Location, {"no insertion point; call set_insertion_point first"});
      return Result;
    }
    ProcValue Position;
    Position.ValueKind = ProcValue::Kind::InsertionPoint;
    Position.ID = CurrentInsertionPoint;
    Args.insert(Args.begin(), Position);
  }

  // Integer and floating-point binary operations share the
  // (block, lhs, rhs, [flags], [name]) calling convention.
  {
    struct BinaryOperation {
      llvm::StringRef Name;
      semir::Opcode Op;
    };
    static const BinaryOperation Operations[] = {
        {"add", semir::Opcode::Add},   {"sub", semir::Opcode::Sub},
        {"mul", semir::Opcode::Mul},   {"udiv", semir::Opcode::UDiv},
        {"sdiv", semir::Opcode::SDiv}, {"urem", semir::Opcode::URem},
        {"srem", semir::Opcode::SRem}, {"shl", semir::Opcode::Shl},
        {"lshr", semir::Opcode::LShr}, {"ashr", semir::Opcode::AShr},
        {"and", semir::Opcode::And},   {"or", semir::Opcode::Or},
        {"xor", semir::Opcode::Xor},   {"fadd", semir::Opcode::FAdd},
        {"fsub", semir::Opcode::FSub}, {"fmul", semir::Opcode::FMul},
        {"fdiv", semir::Opcode::FDiv}, {"frem", semir::Opcode::FRem},
        {"fneg", semir::Opcode::FNeg},
    };
    for (const BinaryOperation &Operation : Operations) {
      if (Callee != ("@pllvm." + Operation.Name).str())
        continue;
      bool Unary = Operation.Op == semir::Opcode::FNeg;
      if (!Context.require(Unary ? 2 : 3) || !Context.isInsertPointArg(0)) {
        reportBuilderError(Location,
                           {("'" + Operation.Name +
                             "' expects an insertion point and operands")
                                .str()});
        return Result;
      }
      uint32_t Point = Context.insertionPointArg(0);
      semir::ValueId Lhs = Context.valueArg(1);
      llvm::SmallVector<semir::ValueId, 2> Operands{Lhs};
      size_t Next = 2;
      if (!Unary) {
        Operands.push_back(Context.valueArg(2));
        Next = 3;
      }
      if (!Context.isValidValueId(Lhs) ||
          (!Unary && !Context.isValidValueId(Operands[1]))) {
        reportBuilderError(
            Location,
            {("'" + Operation.Name + "' expects valid value handles").str()});
        return Result;
      }
      uint16_t Flags = Context.trailingFlags(Next);
      semir::TypeId Type = Module.Values.get(Lhs).Type;
      return emitProcInstruction(Point, Operation.Op, Type, Operands, Location,
                                 Flags, 0, 0, 0, 0, 0, 0, 0, 0);
    }
  }

  if (Callee == "@pllvm.icmp" || Callee == "@pllvm.fcmp") {
    if (!Context.require(3) || !Context.isInsertPointArg(0)) {
      reportBuilderError(
          Location,
          {"comparison expects an insertion point, predicate, and operands"});
      return Result;
    }
    bool FloatPredicate = Callee == "@pllvm.fcmp";
    std::optional<unsigned> ResolvedPredicate;
    if (Args[1].ValueKind == ProcValue::Kind::Integer) {
      uint64_t Raw = procInt(Args[1]);
      if ((FloatPredicate && (Raw < 10 || Raw > 25)) ||
          (!FloatPredicate && Raw > 9)) {
        reportBuilderError(Location, {"invalid comparison predicate encoding"});
        return Result;
      }
      ResolvedPredicate = static_cast<unsigned>(Raw);
    } else {
      ResolvedPredicate = getPredicate(Args[1].Text, FloatPredicate);
    }
    if (!ResolvedPredicate) {
      error(DiagnosticID::err_invalid_instruction, Location,
            {"invalid comparison predicate '" + Args[1].Text + "'"});
      return Result;
    }
    uint16_t Predicate = static_cast<uint16_t>(*ResolvedPredicate);
    semir::TypeId OperandType = Module.Types.addInteger(64);
    semir::ValueId TypeProbe;
    if (Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Value)
      TypeProbe = Context.valueArg(3);
    else if (Args[2].ValueKind == ProcValue::Kind::Value)
      TypeProbe = Context.valueArg(2);
    if (TypeProbe.isValid())
      OperandType = Module.Values.get(TypeProbe).Type;
    semir::ValueId Lhs = Args[2].ValueKind == ProcValue::Kind::Value
                             ? Context.valueArg(2)
                             : Context.coerceValue(2, OperandType);
    semir::ValueId Rhs =
        Args.size() > 3
            ? (Args[3].ValueKind == ProcValue::Kind::Value
                   ? Context.valueArg(3)
                   : Context.coerceValue(3, Lhs.isValid()
                                                ? Module.Values.get(Lhs).Type
                                                : OperandType))
            : semir::ValueId();
    llvm::SmallVector<semir::ValueId, 2> Operands{Lhs};
    if (Rhs.isValid())
      Operands.push_back(Rhs);
    uint16_t Flags = Args.size() > 4 ? Context.trailingFlags(4) : 0;
    semir::TypeId ResultType = Module.Types.addInteger(1);
    return emitProcInstruction(
        Context.insertionPointArg(0),
        Callee == "@pllvm.icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
        ResultType, Operands, Location, Flags, 0, Predicate, 0, 0, 0, 0, 0, 0);
  }

  if (Callee == "@pllvm.select") {
    if (!Context.require(4) || !Context.isInsertPointArg(0)) {
      reportBuilderError(
          Location,
          {"select expects an insertion point, condition, and two values"});
      return Result;
    }
    semir::ValueId Condition = Context.valueArg(1);
    semir::ValueId TrueValue = Context.valueArg(2);
    semir::ValueId FalseValue =
        Args.size() > 3 ? Context.valueArg(3) : semir::ValueId();
    if (!Condition.isValid() || !TrueValue.isValid() ||
        (Args.size() > 3 && !FalseValue.isValid())) {
      reportBuilderError(Location, {"select expects valid value handles"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 3> Operands{Condition, TrueValue};
    if (FalseValue.isValid())
      Operands.push_back(FalseValue);
    uint16_t Flags = Context.trailingFlags(4);
    return emitProcInstruction(
        Context.insertionPointArg(0), semir::Opcode::Select,
        Module.Values.get(TrueValue).Type, Operands, Location, Flags);
  }

  if (Callee == "@pllvm.phi") {
    if (!Context.require(3) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"phi expects an insertion point, type, and incoming pairs"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    for (size_t Index = 2; Index + 1 < Args.size(); Index += 2) {
      Operands.push_back(Context.valueArg(Index));
      Operands.push_back(Context.valueArg(Index + 1));
    }
    return emitProcInstruction(Context.insertionPointArg(0), semir::Opcode::Phi,
                               Context.typeArg(1), Operands, Location);
  }

  if (Callee == "@pllvm.ret") {
    if (!Context.require(1) || !Context.isInsertPointArg(0)) {
      reportBuilderError(Location, {"ret expects an insertion point"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 1> Operands;
    if (Args.size() > 1) {
      semir::TypeId ReturnType;
      semir::BlockId PointBlock = Context.insertionBlockArg(0);
      if (!PointBlock.isValid())
        return Result;
      semir::FunctionId Parent = Module.Blocks.get(PointBlock).Parent;
      if (Parent.isValid()) {
        semir::TypeId FunctionType =
            Module.Functions[Parent.getRawEncoding()].Type;
        if (FunctionType.isValid() &&
            Module.Types.get(FunctionType).Kind == semir::TypeKind::Function)
          ReturnType = semir::TypeId(Module.Types.get(FunctionType).Data0);
      }
      semir::ValueId Operand = Context.coerceValue(1, ReturnType);
      if (Operand.isValid())
        Operands.push_back(Operand);
    }
    return emitProcInstruction(Context.insertionPointArg(0), semir::Opcode::Ret,
                               Module.VoidType, Operands, Location);
  }

  if (Callee == "@pllvm.br") {
    if (!Context.require(2) || !Context.isInsertPointArg(0) ||
        !Context.requireKind(1, ProcValue::Kind::Block)) {
      reportBuilderError(Location,
                         {"br expects an insertion point and a target block"});
      return Result;
    }
    return emitProcInstruction(Context.insertionPointArg(0), semir::Opcode::Br,
                               Module.VoidType, {Context.valueArg(1)},
                               Location);
  }

  if (Callee == "@pllvm.cond_br") {
    if (!Context.require(4) || !Context.isInsertPointArg(0) ||
        !Context.requireKind(2, ProcValue::Kind::Block) ||
        !Context.requireKind(3, ProcValue::Kind::Block)) {
      reportBuilderError(
          Location,
          {"cond_br expects an insertion point, condition, and two target "
           "blocks"});
      return Result;
    }
    semir::TypeId ConditionType = Module.Types.addInteger(1);
    semir::ValueId Condition = Context.coerceValue(1, ConditionType);
    if (!Condition.isValid()) {
      reportBuilderError(Location, {"cond_br condition is not a value"});
      return Result;
    }
    return emitProcInstruction(
        Context.insertionPointArg(0), semir::Opcode::Br, Module.VoidType,
        {Condition, Context.valueArg(2), Context.valueArg(3)}, Location, 0, 0,
        0, 1);
  }

  if (Callee == "@pllvm.switch") {
    if (!Context.require(3) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value ||
        !Context.requireKind(2, ProcValue::Kind::Block)) {
      reportBuilderError(
          Location,
          {"switch expects an insertion point, condition, default block, and "
           "cases"});
      return Result;
    }
    semir::ValueId Condition =
        Args[1].ValueKind == ProcValue::Kind::Value
            ? Context.valueArg(1)
            : Context.coerceValue(
                  1, Module.Types.addInteger(Args[1].Integer.getBitWidth()));
    llvm::SmallVector<semir::ValueId, 6> Operands{Condition,
                                                  Context.valueArg(2)};
    uint32_t CaseCount = 0;
    for (size_t Index = 3; Index + 1 < Args.size(); Index += 2) {
      Operands.push_back(Context.valueArg(Index));
      Operands.push_back(Context.valueArg(Index + 1));
      ++CaseCount;
    }
    return emitProcInstruction(Context.insertionPointArg(0),
                               semir::Opcode::Switch, Module.VoidType, Operands,
                               Location, 0, 0, 0, CaseCount);
  }

  if (Callee == "@pllvm.indirectbr") {
    if (!Context.require(2) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location,
          {"indirectbr expects an insertion point, address, and targets"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands{Context.valueArg(1)};
    for (size_t Index = 2; Index < Args.size(); ++Index)
      Operands.push_back(Context.valueArg(Index));
    return emitProcInstruction(Context.insertionPointArg(0),
                               semir::Opcode::IndirectBr, Module.VoidType,
                               Operands, Location);
  }

  if (Callee == "@pllvm.unreachable") {
    if (!Context.require(1) || !Context.isInsertPointArg(0))
      return Result;
    return emitProcInstruction(Context.insertionPointArg(0),
                               semir::Opcode::Unreachable, Module.VoidType, {},
                               Location);
  }

  if (Callee == "@pllvm.alloca") {
    if (!Context.require(2) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"alloca expects an insertion point and an allocated type"});
      return Result;
    }
    semir::TypeId Allocated = Context.typeArg(1);
    unsigned AddressSpace =
        Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Integer
            ? static_cast<unsigned>(procInt(Args[3]))
            : 0;
    semir::TypeId PointerType = Module.Types.addPointer(AddressSpace);
    llvm::SmallVector<semir::ValueId, 1> Operands;
    if (Args.size() > 2 && Args[2].ValueKind == ProcValue::Kind::Value)
      Operands.push_back(Context.valueArg(2));
    uint16_t Flags = Args.size() > 4 ? Context.trailingFlags(4) : 0;
    uint32_t Alignment =
        Args.size() > 5 ? static_cast<uint32_t>(procInt(Args[5])) : 0;
    return emitProcInstruction(
        Context.insertionPointArg(0), semir::Opcode::Alloca, PointerType,
        Operands, Location, Flags, Alignment, 0, Allocated.getRawEncoding());
  }

  if (Callee == "@pllvm.load") {
    if (!Context.require(3) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"load expects an insertion point, loaded type, and pointer"});
      return Result;
    }
    uint16_t Flags = Args.size() > 3 ? Context.trailingFlags(3) : 0;
    uint32_t Alignment =
        Args.size() > 4 ? static_cast<uint32_t>(procInt(Args[4])) : 0;
    uint16_t Ordering =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 7;
    uint32_t Scope = Args.size() > 6 ? static_cast<uint32_t>(procInt(Args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId Pointer =
        Args[2].ValueKind == ProcValue::Kind::Value
            ? Context.valueArg(2)
            : Context.coerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(
        Context.insertionPointArg(0), semir::Opcode::Load, Context.typeArg(1),
        {Pointer}, Location, Flags, Alignment, Ordering, 0, Scope);
  }

  if (Callee == "@pllvm.store") {
    if (!Context.require(3) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location, {"store expects an insertion point, value, and pointer"});
      return Result;
    }
    uint16_t Flags = Args.size() > 3 ? Context.trailingFlags(3) : 0;
    uint32_t Alignment =
        Args.size() > 4 ? static_cast<uint32_t>(procInt(Args[4])) : 0;
    uint16_t Ordering =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 7;
    uint32_t Scope = Args.size() > 6 ? static_cast<uint32_t>(procInt(Args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId Pointer =
        Args[2].ValueKind == ProcValue::Kind::Value
            ? Context.valueArg(2)
            : Context.coerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(Context.insertionPointArg(0),
                               semir::Opcode::Store, Module.VoidType,
                               {Context.valueArg(1), Pointer}, Location, Flags,
                               Alignment, Ordering, 0, Scope);
  }

  if (Callee == "@pllvm.getelementptr" || Callee == "@pllvm.gep") {
    if (!Context.require(3) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type ||
        Args[2].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location,
          {"gep expects an insertion point, source type, pointer, and "
           "indices"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands{Context.valueArg(2)};
    size_t Index = 3;
    for (; Index < Args.size(); ++Index) {
      if (Args[Index].ValueKind != ProcValue::Kind::Value)
        break;
      Operands.push_back(Context.valueArg(Index));
    }
    uint16_t Flags = Context.trailingFlags(Index);
    semir::TypeId Source = Context.typeArg(1);
    semir::TypeId ResultType = Module.Types.addPointer(0);
    return emitProcInstruction(Context.insertionPointArg(0),
                               semir::Opcode::GetElementPtr, ResultType,
                               Operands, Location, Flags, 0, 0,
                               Source.getRawEncoding(), 0, 0, 0, 0, 0);
  }

  {
    struct CastOperation {
      llvm::StringRef Name;
      semir::Opcode Op;
    };
    static const CastOperation Casts[] = {
        {"zext", semir::Opcode::ZExt},
        {"sext", semir::Opcode::SExt},
        {"trunc", semir::Opcode::Trunc},
        {"bitcast", semir::Opcode::BitCast},
        {"fptrunc", semir::Opcode::FPTrunc},
        {"fpext", semir::Opcode::FPExt},
        {"ptrtoint", semir::Opcode::PtrToInt},
        {"ptrtoaddr", semir::Opcode::PtrToAddr},
        {"inttoptr", semir::Opcode::IntToPtr},
        {"addrspacecast", semir::Opcode::AddrSpaceCast},
        {"fptosi", semir::Opcode::FPToSI},
        {"fptoui", semir::Opcode::FPToUI},
        {"sitofp", semir::Opcode::SIToFP},
        {"uitofp", semir::Opcode::UIToFP},
    };
    for (const CastOperation &Cast : Casts) {
      if (Callee != ("@pllvm." + Cast.Name).str())
        continue;
      if (!Context.require(3) || !Context.isInsertPointArg(0) ||
          Args[1].ValueKind != ProcValue::Kind::Value ||
          Args[2].ValueKind != ProcValue::Kind::Type) {
        reportBuilderError(
            Location, {("'" + Cast.Name +
                        "' expects an insertion point, value, and target type")
                           .str()});
        return Result;
      }
      return emitProcInstruction(Context.insertionPointArg(0), Cast.Op,
                                 Context.typeArg(2), {Context.valueArg(1)},
                                 Location);
    }
  }

  if (Callee == "@pllvm.call" || Callee == "@pllvm.invoke" ||
      Callee == "@pllvm.callbr") {
    if (!Context.require(3) || !Context.isInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value ||
        Args[2].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"call expects an insertion point, callee, and return type"});
      return Result;
    }
    semir::ValueId CalleeValue = Context.valueArg(1);
    semir::TypeId ReturnType = Context.typeArg(2);
    llvm::SmallVector<semir::ValueId, 4> Operands{CalleeValue};
    size_t Index = 3;
    for (; Index < Args.size(); ++Index) {
      if (Args[Index].ValueKind != ProcValue::Kind::Value)
        break;
      Operands.push_back(Context.valueArg(Index));
    }
    uint32_t ArgumentCount = static_cast<uint32_t>(Operands.size() - 1);
    llvm::SmallVector<semir::TypeId, 0> ParameterTypes;
    for (size_t I = 0; I < Operands.size(); ++I) {
      if (!Context.isValidValueId(Operands[I])) {
        reportBuilderError(Location, {"call expects valid value handles"});
        return Result;
      }
      if (I != 0)
        ParameterTypes.push_back(Module.Values.get(Operands[I]).Type);
    }
    semir::TypeId FunctionType =
        Module.Types.addFunction(ReturnType, ParameterTypes, false);
    validateTypePosition(ReturnType, TypePosition::Return, Location);
    for (semir::TypeId Parameter : ParameterTypes)
      validateTypePosition(Parameter, TypePosition::Parameter, Location);
    uint16_t Flags = Args.size() > Index ? Context.trailingFlags(Index) : 0;
    if (Flags)
      ++Index;
    uint16_t CallingConv =
        Args.size() > Index ? static_cast<uint16_t>(procInt(Args[Index])) : 0;
    if (Args.size() > Index &&
        Args[Index].ValueKind == ProcValue::Kind::Integer)
      ++Index;
    semir::Opcode Opcode =
        Callee == "@pllvm.call"
            ? semir::Opcode::Call
            : (Callee == "@pllvm.invoke" ? semir::Opcode::Invoke
                                         : semir::Opcode::CallBr);
    if (Opcode != semir::Opcode::Call) {
      // Invoke and callbr append destination blocks.
      while (Index < Args.size()) {
        if (Args[Index].ValueKind == ProcValue::Kind::Block)
          Operands.push_back(Context.valueArg(Index));
        ++Index;
      }
    }
    return emitProcInstruction(Context.insertionPointArg(0), Opcode, ReturnType,
                               Operands, Location, Flags, 0, 0,
                               FunctionType.getRawEncoding(), ArgumentCount, 0,
                               0, CallingConv, 0);
  }

  if (Callee == "@pllvm.freeze") {
    semir::ValueId Operand = Context.valueArg(1);
    if (!Context.require(2) || !Context.isInsertPointArg(0) ||
        !Operand.isValid()) {
      reportBuilderError(Location,
                         {"freeze expects an insertion point and a value"});
      return Result;
    }
    return emitProcInstruction(
        Context.insertionPointArg(0), semir::Opcode::Freeze,
        Module.Values.get(Operand).Type, {Operand}, Location);
  }

  if (Callee == "@pllvm.extractvalue" || Callee == "@pllvm.insertvalue" ||
      Callee == "@pllvm.extractelement" || Callee == "@pllvm.insertelement" ||
      Callee == "@pllvm.shufflevector") {
    bool Insert =
        Callee == "@pllvm.insertvalue" || Callee == "@pllvm.insertelement";
    bool Shuffle = Callee == "@pllvm.shufflevector";
    size_t Needed = Shuffle ? 4 : (Insert ? 3 : 2);
    if (!Context.require(Needed) || !Context.isInsertPointArg(0))
      return Result;
    llvm::SmallVector<semir::ValueId, 4> Operands;
    size_t Index = 1;
    if (Callee == "@pllvm.extractvalue" || Callee == "@pllvm.insertvalue") {
      Operands.push_back(Context.valueArg(Index++));
      if (Insert)
        Operands.push_back(Context.valueArg(Index++));
      llvm::SmallVector<unsigned, 0> Indices;
      while (Index < Args.size() &&
             Args[Index].ValueKind == ProcValue::Kind::Integer) {
        Indices.push_back(static_cast<unsigned>(procInt(Args[Index])));
        ++Index;
      }
      for (semir::ValueId Operand : Operands) {
        if (!Context.isValidValueId(Operand)) {
          reportBuilderError(Location,
                             {(Callee + " expects valid value handles").str()});
          return Result;
        }
      }
      semir::TypeId ResultType = Module.Values.get(Operands[0]).Type;
      if (Callee == "@pllvm.extractvalue") {
        for (unsigned Position : Indices) {
          const semir::Type &Type = Module.Types.get(ResultType);
          if (Type.Kind == semir::TypeKind::Struct) {
            llvm::ArrayRef<semir::TypeId> Fields =
                Module.Types.getTypeList(Type.Data0, Type.Data1);
            if (Position < Fields.size())
              ResultType = Fields[Position];
          } else if (Type.Kind == semir::TypeKind::Array ||
                     Type.Kind == semir::TypeKind::Vector) {
            ResultType = semir::TypeId(Type.Data0);
          }
        }
      } else {
        ResultType = Module.Values.get(Operands[0]).Type;
      }
      ProcValue Emitted = emitProcInstruction(Context.insertionPointArg(0),
                                              Callee == "@pllvm.extractvalue"
                                                  ? semir::Opcode::ExtractValue
                                                  : semir::Opcode::InsertValue,
                                              ResultType, Operands, Location);
      if (Emitted.ValueKind == ProcValue::Kind::Value && !Indices.empty()) {
        semir::Value &Value = Module.Values.get(
            semir::ValueId(static_cast<uint32_t>(Emitted.ID)));
        if (Value.Kind == semir::ValueKind::Instruction) {
          semir::InstId Inst(Value.Data);
          Module.Insts.setIndices(Inst, Indices);
          Module.Insts.getExtra(Inst).Extra0 = Indices[0];
        }
      }
      return Emitted;
    }
    Operands.push_back(Context.valueArg(Index++));
    if (Shuffle) {
      Operands.push_back(Context.valueArg(Index++));
      Operands.push_back(Context.valueArg(Index++));
    } else {
      Operands.push_back(Context.valueArg(Index++));
      if (Insert)
        Operands.push_back(Context.valueArg(Index++));
    }
    for (semir::ValueId Operand : Operands) {
      if (!Context.isValidValueId(Operand)) {
        reportBuilderError(Location,
                           {(Callee + " expects valid value handles").str()});
        return Result;
      }
    }
    if (Shuffle) {
      semir::TypeId First = Module.Values.get(Operands[0]).Type;
      semir::TypeId Mask = Module.Values.get(Operands[2]).Type;
      semir::TypeId Element(Module.Types.get(First).Data0);
      semir::TypeId ResultType =
          Module.Types.addVector(Element, Module.Types.get(Mask).Data1, false);
      return emitProcInstruction(Context.insertionPointArg(0),
                                 semir::Opcode::ShuffleVector, ResultType,
                                 Operands, Location);
    }
    semir::TypeId VectorType = Module.Values.get(Operands[0]).Type;
    semir::TypeId ResultType =
        Insert ? VectorType
        : Module.Types.get(VectorType).Kind == semir::TypeKind::Vector
            ? semir::TypeId(Module.Types.get(VectorType).Data0)
            : VectorType;
    return emitProcInstruction(Context.insertionPointArg(0),
                               Insert ? semir::Opcode::InsertElement
                                      : semir::Opcode::ExtractElement,
                               ResultType, Operands, Location);
  }

  if (Callee == "@pllvm.va_arg") {
    if (!Context.require(2) || !Context.isInsertPointArg(0))
      return Result;
    return emitProcInstruction(Context.insertionPointArg(0),
                               semir::Opcode::VAArg, Context.typeArg(2),
                               {Context.valueArg(1)}, Location);
  }

  if (Callee == "@pllvm.resume") {
    if (!Context.require(2) || !Context.isInsertPointArg(0))
      return Result;
    return emitProcInstruction(Context.insertionPointArg(0),
                               semir::Opcode::Resume, Module.VoidType,
                               {Context.valueArg(1)}, Location);
  }
  if (InstructionIntrinsic)
    Args.erase(Args.begin());
  return std::nullopt;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcGenericInstructionCall(ProcMacroContext &Context,
                                           llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.instruction") {
    if (!Context.require(4) || !Context.isInsertPointArg(0) ||
        Args[3].ValueKind != ProcValue::Kind::Type ||
        !Context.listElementsAre(2, ProcValue::Kind::Value) ||
        !Context.listIdsInRange(2, Module.Values.size())) {
      reportBuilderError(
          Location,
          {"instruction expects an opcode, value operands, and result type"});
      return Result;
    }
    semir::Opcode Opcode = parseOpcode(Args[1].Text);
    if (Opcode == semir::Opcode::Unreachable && Args[1].Text != "unreachable") {
      reportBuilderError(Location, {"unknown opcode '" + Args[1].Text + "'"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (Args[2].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[2].Elements)
        Operands.push_back(semir::ValueId(static_cast<uint32_t>(Id)));
    llvm::SmallVector<unsigned, 0> Indices;
    if (Args.size() > 4 && Args[4].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[4].Elements)
        Indices.push_back(static_cast<unsigned>(Id));
    uint16_t Flags =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 0;
    uint16_t Predicate =
        Args.size() > 6 ? static_cast<uint16_t>(procInt(Args[6])) : 0;
    uint32_t Alignment =
        Args.size() > 7 ? static_cast<uint32_t>(procInt(Args[7])) : 0;
    uint32_t Extra0 =
        Args.size() > 8 ? static_cast<uint32_t>(procInt(Args[8])) : 0;
    uint32_t Extra1 =
        Args.size() > 9 ? static_cast<uint32_t>(procInt(Args[9])) : 0;
    uint32_t Extra2 =
        Args.size() > 10 ? static_cast<uint32_t>(procInt(Args[10])) : 0;
    uint16_t FastMath =
        Args.size() > 11 ? static_cast<uint16_t>(procInt(Args[11])) : 0;
    ProcValue Emitted = emitProcInstruction(
        Context.insertionPointArg(0), Opcode, Context.typeArg(3), Operands,
        Location, Flags, Alignment, Predicate, Extra0, Extra1, Extra2, 0, 0,
        FastMath);
    if (Emitted.ValueKind == ProcValue::Kind::Value && !Indices.empty()) {
      semir::Value &Value =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(Emitted.ID)));
      if (Value.Kind == semir::ValueKind::Instruction) {
        semir::InstId Inst(Value.Data);
        Module.Insts.setIndices(Inst, Indices);
        Module.Insts.getExtra(Inst).Extra0 = Indices.empty() ? 0 : Indices[0];
      }
    }
    return Emitted;
  }

  return std::nullopt;
}

} // namespace pllvm
