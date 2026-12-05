// SPDX-License-Identifier: Apache-2.0

#include "SemaProcMacroContext.h"

namespace pllvm {

Sema::Impl::ProcValue Sema::Impl::evalProcArg(TokenCursor &Cursor) {
  ProcValue Value;
  if (Cursor.atEnd())
    return Value;
  if (Cursor.at(TokenKind::MetaName) || Cursor.at(TokenKind::LocalName)) {
    std::string Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    auto It = NamedValues.find(Name);
    if (It != NamedValues.end()) {
      Value.ValueKind = ProcValue::Kind::Value;
      Value.ID = It->second.getRawEncoding();
      return Value;
    }
    return Value;
  }
  if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
    Value.ValueKind = ProcValue::Kind::String;
    Value.Text = unquote(Cursor.spelling());
    Cursor.advance();
    return Value;
  }
  auto StartsTypeLiteral = [&]() -> bool {
    if (Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::Less))
      return true;
    if (Cursor.at(TokenKind::LBracket)) {
      TokenKind First = Cursor.peek(1).Kind;
      bool CountStart =
          First == TokenKind::Integer || First == TokenKind::MetaName;
      return CountStart && Cursor.peek(2).Kind == TokenKind::Identifier &&
             Cursor.spelling(2) == "x";
    }
    return false;
  };
  if (StartsTypeLiteral()) {
    Value.ValueKind = ProcValue::Kind::Type;
    Value.ID = parseType(Cursor).getRawEncoding();
    return Value;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Value.ValueKind = ProcValue::Kind::List;
    Cursor.advance();
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
      ProcValue Element = evalProcArg(Cursor);
      Value.Elements.push_back(Element.ID);
      Value.ElementKinds.push_back(Element.ValueKind);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBracket);
    return Value;
  }
  if (Cursor.atKeyword("type")) {
    Cursor.advance();
    return toHandle(parseType(Cursor));
  }
  if (Cursor.atKeyword("symbol")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Symbol;
    if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName))
      Value.Text = stripSigil(Cursor.spelling());
    Cursor.advance();
    return Value;
  }
  if (Cursor.atKeyword("module")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Module;
    return Value;
  }
  if (Cursor.atKeyword("function")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Function;
    if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName)) {
      std::string Name = stripSigil(Cursor.spelling());
      auto It = FunctionNames.find(Name);
      if (It != FunctionNames.end())
        Value.ID = It->second.getRawEncoding();
      Cursor.advance();
    }
    return Value;
  }
  if (Cursor.atKeyword("block")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Block;
    if (Cursor.at(TokenKind::LocalName)) {
      auto It = NamedBlocks.find(stripSigil(Cursor.spelling()));
      if (It != NamedBlocks.end())
        Value.ID = It->second.getRawEncoding();
      Cursor.advance();
    }
    return Value;
  }
  if (Cursor.at(TokenKind::GlobalName)) {
    Value.ValueKind = ProcValue::Kind::Symbol;
    Value.Text = stripSigil(Cursor.spelling());
    Cursor.advance();
    return Value;
  }
  if (Cursor.at(TokenKind::Identifier)) {
    if (isTypeKeyword(Cursor.spelling())) {
      semir::TypeId Type = parseType(Cursor);
      if (Cursor.at(TokenKind::Integer)) {
        Value.ValueKind = ProcValue::Kind::Integer;
        uint64_t Number = 0;
        Cursor.spelling().getAsInteger(10, Number);
        Value.ID = static_cast<uint32_t>(Number);
        Cursor.advance();
        (void)Type;
        return Value;
      }
      return toHandle(Type);
    }
    Value.ValueKind = ProcValue::Kind::String;
    Value.Text = Cursor.spelling().str();
    Cursor.advance();
    return Value;
  }
  Cursor.advance();
  return Value;
}

void Sema::Impl::reportBuilderError(TokenIndex Location,
                                    llvm::ArrayRef<std::string> Args) {
  if (!Args.empty())
    ProcLastError = Args[0];
  error(DiagnosticID::err_builder, Location, Args);
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcModuleQueryCall(ProcMacroContext &Context,
                                    llvm::StringRef Callee) {
  auto &Args = Context.Args;
  ProcValue Result;
  auto InstructionValue = [&](semir::InstId Instance) -> ProcValue {
    for (size_t I = 0; I != Module.Values.size(); ++I) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(I));
      if (Value.Kind == semir::ValueKind::Instruction &&
          Value.Data == Instance.getRawEncoding()) {
        ProcValue Result;
        Result.ValueKind = ProcValue::Kind::Value;
        Result.ID = I;
        return Result;
      }
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Instruction,
                                             Module.Insts.get(Instance).Type,
                                             Instance.getRawEncoding());
    ProcValue Result;
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  };
  if (Callee == "@pllvm.function_count" || Callee == "@pllvm.global_count") {
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Callee == "@pllvm.function_count"
                                         ? Module.Functions.size()
                                         : Module.Globals.size());
    return Result;
  }
  if (Callee == "@pllvm.module_function" || Callee == "@pllvm.module_global") {
    if (!Context.require(1))
      return Result;
    uint64_t Index = procInt(Args[0]);
    if (Callee == "@pllvm.module_function" && Index < Module.Functions.size()) {
      Result.ValueKind = ProcValue::Kind::Function;
      Result.ID = Index;
    } else if (Callee == "@pllvm.module_global" &&
               Index < Module.Globals.size()) {
      Result.ValueKind = ProcValue::Kind::Global;
      Result.ID = Index;
    }
    return Result;
  }
  if (Callee == "@pllvm.function_name" || Callee == "@pllvm.global_name") {
    if (!Context.require(1))
      return Result;
    if (Callee == "@pllvm.function_name" &&
        Args[0].ValueKind == ProcValue::Kind::Function) {
      Result.ValueKind = ProcValue::Kind::String;
      Result.Text = Module.Names.get(Module.Functions[Args[0].ID].Name).str();
    } else if (Callee == "@pllvm.global_name" &&
               Args[0].ValueKind == ProcValue::Kind::Global) {
      Result.ValueKind = ProcValue::Kind::String;
      Result.Text = Module.Names.get(Module.Globals[Args[0].ID].Name).str();
    }
    return Result;
  }
  if (Callee == "@pllvm.lookup_function" || Callee == "@pllvm.lookup_global") {
    if (!Context.require(1))
      return Result;
    llvm::StringRef Name = Context.symbolText(0);
    if (Callee == "@pllvm.lookup_function") {
      auto Found = FunctionNames.find(Name);
      if (Found != FunctionNames.end()) {
        Result.ValueKind = ProcValue::Kind::Function;
        Result.ID = Found->second.getRawEncoding();
      }
    } else {
      auto Found = GlobalNames.find(Name);
      if (Found != GlobalNames.end()) {
        Result.ValueKind = ProcValue::Kind::Global;
        Result.ID = Found->second.getRawEncoding();
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.function_param_count" ||
      Callee == "@pllvm.function_block_count" ||
      Callee == "@pllvm.block_instruction_count" ||
      Callee == "@pllvm.instruction_operand_count" ||
      Callee == "@pllvm.value_use_count") {
    if (!Context.require(1))
      return Result;
    uint64_t Count = 0;
    if (Callee == "@pllvm.function_param_count" &&
        Args[0].ValueKind == ProcValue::Kind::Function)
      Count = Module.Functions[Args[0].ID].Params.size();
    else if (Callee == "@pllvm.function_block_count" &&
             Args[0].ValueKind == ProcValue::Kind::Function)
      Count = Module.Functions[Args[0].ID].Blocks.size();
    else if (Callee == "@pllvm.block_instruction_count" &&
             Args[0].ValueKind == ProcValue::Kind::Block)
      Count = Module.Blocks.get(semir::BlockId(Args[0].ID)).Insts.size();
    else if (Callee == "@pllvm.instruction_operand_count" &&
             Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction)
        Count = Module.Insts.getOperandCount(semir::InstId(Value.Data));
    } else if (Callee == "@pllvm.value_use_count" &&
               Args[0].ValueKind == ProcValue::Kind::Value) {
      semir::ValueId Wanted(Args[0].ID);
      for (size_t F = 0; F != Module.Functions.size(); ++F)
        for (semir::BlockId Block : Module.Functions[F].Blocks)
          for (semir::InstId Instance : Module.Blocks.get(Block).Insts)
            for (semir::ValueId Operand : Module.Insts.getOperands(Instance))
              if (Operand == Wanted)
                ++Count;
    }
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Count);
    return Result;
  }
  if (Callee == "@pllvm.function_param" || Callee == "@pllvm.function_block" ||
      Callee == "@pllvm.block_instruction" ||
      Callee == "@pllvm.instruction_operand" || Callee == "@pllvm.value_use") {
    if (!Context.require(2))
      return Result;
    uint64_t Index = procInt(Args[1]);
    if (Callee == "@pllvm.function_param" &&
        Args[0].ValueKind == ProcValue::Kind::Function) {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Index < Function.Params.size()) {
        Result.ValueKind = ProcValue::Kind::Value;
        Result.ID = Function.Params[Index].getRawEncoding();
      }
    } else if (Callee == "@pllvm.function_block" &&
               Args[0].ValueKind == ProcValue::Kind::Function) {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Index < Function.Blocks.size()) {
        Result.ValueKind = ProcValue::Kind::Block;
        Result.ID = Function.Blocks[Index].getRawEncoding();
      }
    } else if (Callee == "@pllvm.block_instruction" &&
               Args[0].ValueKind == ProcValue::Kind::Block) {
      const semir::Block &Block = Module.Blocks.get(semir::BlockId(Args[0].ID));
      if (Index < Block.Insts.size())
        Result = InstructionValue(Block.Insts[Index]);
    } else if (Callee == "@pllvm.instruction_operand" &&
               Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction) {
        auto Operands = Module.Insts.getOperands(semir::InstId(Value.Data));
        if (Index < Operands.size()) {
          Result.ValueKind = ProcValue::Kind::Value;
          Result.ID = Operands[Index].getRawEncoding();
        }
      }
    } else if (Callee == "@pllvm.value_use" &&
               Args[0].ValueKind == ProcValue::Kind::Value) {
      semir::ValueId Wanted(Args[0].ID);
      uint64_t Seen = 0;
      bool Found = false;
      for (size_t F = 0; F != Module.Functions.size() && !Found; ++F)
        for (semir::BlockId Block : Module.Functions[F].Blocks) {
          for (semir::InstId Instance : Module.Blocks.get(Block).Insts)
            for (semir::ValueId Operand : Module.Insts.getOperands(Instance)) {
              if (Operand != Wanted)
                continue;
              if (Seen++ == Index) {
                Result = InstructionValue(Instance);
                Found = true;
                break;
              }
            }
          if (Found)
            break;
        }
    }
    return Result;
  }
  if (Callee == "@pllvm.instruction_opcode" ||
      Callee == "@pllvm.instruction_flags") {
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Value)
      return Result;
    const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
    if (Value.Kind != semir::ValueKind::Instruction)
      return Result;
    if (Callee == "@pllvm.instruction_opcode") {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(
          64, static_cast<uint32_t>(
                  Module.Insts.get(semir::InstId(Value.Data)).Kind));
    } else {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer =
          llvm::APInt(64, Module.Insts.get(semir::InstId(Value.Data)).Flags);
    }
    return Result;
  }
  if (Callee == "@pllvm.instruction_result_type") {
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Value)
      return Result;
    const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
    if (Value.Kind == semir::ValueKind::Instruction) {
      semir::TypeId Type = Module.Insts.get(semir::InstId(Value.Data)).Type;
      if (Type.isValid())
        Result = toHandle(Type);
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_instruction") {
    if (Context.require(1) && Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction) {
        semir::InstId Instance(Value.Data);
        for (semir::Function &Function : Module.Functions)
          for (semir::BlockId Block : Function.Blocks) {
            auto &Instructions = Module.Blocks.get(Block).Insts;
            llvm::erase_if(Instructions, [&](semir::InstId Candidate) {
              return Candidate == Instance;
            });
          }
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_block") {
    if (Context.require(1) && Args[0].ValueKind == ProcValue::Kind::Block) {
      semir::BlockId Block(Args[0].ID);
      semir::FunctionId Parent = Module.Blocks.get(Block).Parent;
      if (Parent.isValid()) {
        auto &Blocks = Module.Functions[Parent.getRawEncoding()].Blocks;
        llvm::erase_if(Blocks, [&](semir::BlockId Candidate) {
          return Candidate == Block;
        });
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_global") {
    if (Context.require(1) && Args[0].ValueKind == ProcValue::Kind::Global) {
      uint32_t Index = Args[0].ID;
      if (Index < Module.Globals.size()) {
        std::string Name = Module.Names.get(Module.Globals[Index].Name).str();
        GlobalNames.erase(Name);
        Module.Globals[Index].Name = semir::NameId();
        Module.Globals[Index].IsDeclaration = true;
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_function") {
    if (Context.require(1) && Args[0].ValueKind == ProcValue::Kind::Function) {
      uint32_t Index = Args[0].ID;
      if (Index < Module.Functions.size()) {
        std::string Name = Module.Names.get(Module.Functions[Index].Name).str();
        FunctionNames.erase(Name);
        Module.Functions[Index].Name = semir::NameId();
        Module.Functions[Index].IsDeclaration = true;
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.replace_all_uses") {
    if (!Context.require(2) || Args[0].ValueKind != ProcValue::Kind::Value ||
        Args[1].ValueKind != ProcValue::Kind::Value)
      return Result;
    semir::ValueId From(Args[0].ID);
    semir::ValueId To(Args[1].ID);
    for (size_t F = 0; F != Module.Functions.size(); ++F)
      for (semir::BlockId Block : Module.Functions[F].Blocks)
        for (semir::InstId Instance : Module.Blocks.get(Block).Insts) {
          llvm::SmallVector<semir::ValueId, 4> Operands(
              Module.Insts.getOperands(Instance));
          bool Changed = false;
          for (semir::ValueId &Operand : Operands)
            if (Operand == From) {
              Operand = To;
              Changed = true;
            }
          if (Changed)
            Module.Insts.setOperands(Instance, Operands);
        }
    return Result;
  }
  return std::nullopt;
}

Sema::Impl::ProcValue
Sema::Impl::evalProcCallValues(llvm::StringRef Callee,
                               llvm::ArrayRef<ProcValue> Arguments,
                               TokenIndex Location) {
  ProcValue Result;
  llvm::SmallVector<ProcValue, 8> Args(Arguments.begin(), Arguments.end());
  Location = normalizeExecutionLocation(Location);
  ProcMacroContext Context(*this, Args, Location);
  for (const ProcValue &Argument : Args) {
    // `is_valid` is the probe builders use to test a failed handle.
    if (Callee == "@pllvm.is_valid")
      break;
    if (!Context.isValidValue(Argument)) {
      reportBuilderError(Location, {"invalid compile-time handle"});
      return Result;
    }
  }

  std::string RewrittenCallee;
  if (Callee.starts_with("@pllvm.meta.")) {
    llvm::StringRef Suffix =
        Callee.drop_front(llvm::StringRef("@pllvm.meta.").size());
    auto TypeArgument = [&](size_t Index) -> std::optional<semir::TypeId> {
      if (Args.size() <= Index ||
          Args[Index].ValueKind != ProcValue::Kind::Type)
        return std::nullopt;
      return semir::TypeId(Args[Index].ID);
    };
    if (Suffix == "type_size" || Suffix == "type_align" ||
        Suffix.starts_with("type_is_")) {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type) {
        reportBuilderError(Location, {"meta reflection expects a type handle"});
        return Result;
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      if (Suffix == "type_size")
        Result.Integer = llvm::APInt(64, getTypeSize(*Type));
      else if (Suffix == "type_align")
        Result.Integer = llvm::APInt(64, getTypeAlign(*Type));
      else {
        semir::TypeKind Kind = Module.Types.get(*Type).Kind;
        bool Matches = false;
        if (Suffix == "type_is_void")
          Matches = Kind == semir::TypeKind::Void;
        else if (Suffix == "type_is_integer")
          Matches = Kind == semir::TypeKind::Integer;
        else if (Suffix == "type_is_float")
          Matches = Kind == semir::TypeKind::Float;
        else if (Suffix == "type_is_pointer")
          Matches = Kind == semir::TypeKind::Pointer;
        else if (Suffix == "type_is_array")
          Matches = Kind == semir::TypeKind::Array;
        else if (Suffix == "type_is_vector")
          Matches = Kind == semir::TypeKind::Vector;
        else if (Suffix == "type_is_struct")
          Matches = Kind == semir::TypeKind::Struct;
        else if (Suffix == "type_is_function")
          Matches = Kind == semir::TypeKind::Function;
        Result.Integer = llvm::APInt(64, Matches ? 1 : 0);
      }
      return Result;
    }
    if (Suffix == "size_is" || Suffix == "size_le" || Suffix == "size_ge" ||
        Suffix == "align_is" || Suffix == "align_le" || Suffix == "align_ge") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(Location,
                           {"meta reflection expects a type and an integer"});
        return Result;
      }
      uint64_t Actual =
          Suffix.starts_with("size") ? getTypeSize(*Type) : getTypeAlign(*Type);
      llvm::APInt ExpectedValue = Args[1].Integer;
      bool Matches;
      if (Suffix.ends_with("_is"))
        Matches = ExpectedValue == llvm::APInt(64, Actual);
      else if (Suffix.ends_with("_le"))
        Matches = llvm::APInt(64, Actual).ule(ExpectedValue);
      else
        Matches = llvm::APInt(64, Actual).uge(ExpectedValue);
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, Matches ? 1 : 0);
      return Result;
    }
    if (Suffix == "field_index_is" || Suffix == "field_offset_is") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 3 ||
          Args[1].ValueKind != ProcValue::Kind::String ||
          Args[2].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(
            Location,
            {"field reflection expects a type, a field name, and an integer"});
        return Result;
      }
      std::optional<unsigned> Index =
          semir::findStructFieldIndex(Module, *Type, Args[1].Text);
      if (!Index) {
        error(DiagnosticID::err_unknown_field, Location,
              {typeSpelling(*Type), Args[1].Text});
        return Result;
      }
      bool Matches = false;
      if (Suffix == "field_index_is") {
        Matches = Args[2].Integer == llvm::APInt(64, *Index);
      } else {
        std::optional<uint64_t> Offset = semir::getStructFieldOffset(
            Module, *Type, *Index, ConfigData.getPointerWidth());
        Matches = Offset && Args[2].Integer == llvm::APInt(64, *Offset);
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, Matches ? 1 : 0);
      return Result;
    }
    if (Suffix == "struct_field_count" || Suffix == "array_length" ||
        Suffix == "function_param_count") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type) {
        reportBuilderError(Location, {"meta reflection expects a type handle"});
        return Result;
      }
      const semir::Type &Record = Module.Types.get(*Type);
      Result.ValueKind = ProcValue::Kind::Integer;
      if (Suffix == "struct_field_count")
        Result.Integer = llvm::APInt(
            64, Record.Kind == semir::TypeKind::Struct ? Record.Data1 : 0);
      else if (Suffix == "array_length")
        Result.Integer = llvm::APInt(
            64, Record.Kind == semir::TypeKind::Array ? Record.Data1 : 0);
      else
        Result.Integer = llvm::APInt(
            64, Record.Kind == semir::TypeKind::Function ? Record.Data2 : 0);
      return Result;
    }
    if (Suffix == "field_index" || Suffix == "field_offset") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::String) {
        reportBuilderError(
            Location, {"field reflection expects a type and a field name"});
        return Result;
      }
      std::optional<unsigned> Index =
          semir::findStructFieldIndex(Module, *Type, Args[1].Text);
      if (!Index) {
        error(DiagnosticID::err_unknown_field, Location,
              {typeSpelling(*Type), Args[1].Text});
        return Result;
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      if (Suffix == "field_index") {
        Result.Integer = llvm::APInt(64, *Index);
      } else {
        std::optional<uint64_t> Offset = semir::getStructFieldOffset(
            Module, *Type, *Index, ConfigData.getPointerWidth());
        if (!Offset) {
          reportBuilderError(
              Location, {"cannot compute the offset of this struct field"});
          return Result;
        }
        Result.Integer = llvm::APInt(64, *Offset);
      }
      return Result;
    }
    if (Suffix == "struct_field_type") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      const semir::Type &Record =
          Type ? Module.Types.get(*Type) : semir::Type();
      if (!Type || Args.size() < 2 || Record.Kind != semir::TypeKind::Struct ||
          procInt(Args[1]) >= Record.Data1) {
        reportBuilderError(
            Location, {"struct_field_type expects a struct and a valid index"});
        return Result;
      }
      return toHandle(Module.Types.getTypeList(Record.Data0,
                                               Record.Data1)[procInt(Args[1])]);
    }
    if (Suffix == "function_return_type" || Suffix == "function_param_type") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      const semir::Type &Record =
          Type ? Module.Types.get(*Type) : semir::Type();
      if (!Type || Record.Kind != semir::TypeKind::Function) {
        reportBuilderError(Location,
                           {"meta reflection expects a function type"});
        return Result;
      }
      if (Suffix == "function_return_type")
        return toHandle(semir::TypeId(Record.Data0));
      if (Args.size() < 2 || procInt(Args[1]) >= Record.Data2) {
        reportBuilderError(
            Location, {"function_param_type expects a valid parameter index"});
        return Result;
      }
      return toHandle(Module.Types.getTypeList(Record.Data1,
                                               Record.Data2)[procInt(Args[1])]);
    }
    if (Suffix == "type_kind") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type) {
        reportBuilderError(Location, {"meta reflection expects a type handle"});
        return Result;
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer =
          llvm::APInt(64, static_cast<uint32_t>(Module.Types.get(*Type).Kind));
      return Result;
    }
    if (Suffix == "require_true" || Suffix == "require_false") {
      if (Args.empty() || Args[0].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(Location,
                           {"meta require expects an integer condition"});
        return Result;
      }
      bool Expected = Suffix == "require_true";
      if ((procInt(Args[0]) != 0) != Expected)
        reportBuilderError(Location, {"meta requirement failed"});
      return Result;
    }
    if (Suffix == "require_field_count" || Suffix == "require_array_length" ||
        Suffix == "require_param_count") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(
            Location, {"meta reflection check expects a type and an integer"});
        return Result;
      }
      const semir::Type &Record = Module.Types.get(*Type);
      uint64_t Actual = 0;
      if (Suffix == "require_field_count")
        Actual = Record.Kind == semir::TypeKind::Struct ? Record.Data1 : 0;
      else if (Suffix == "require_array_length")
        Actual = Record.Kind == semir::TypeKind::Array ? Record.Data1 : 0;
      else
        Actual = Record.Kind == semir::TypeKind::Function ? Record.Data2 : 0;
      if (Actual != procInt(Args[1]))
        reportBuilderError(Location,
                           {"meta reflection check failed: expected " +
                            std::to_string(procInt(Args[1])) + ", got " +
                            std::to_string(Actual)});
      return Result;
    }
    if (Suffix == "require_type_size" || Suffix == "require_type_align") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(
            Location, {"meta reflection check expects a type and an integer"});
        return Result;
      }
      uint64_t Actual = Suffix == "require_type_size" ? getTypeSize(*Type)
                                                      : getTypeAlign(*Type);
      if (Actual != procInt(Args[1])) {
        reportBuilderError(Location,
                           {"meta reflection check failed: expected " +
                            std::to_string(procInt(Args[1])) + ", got " +
                            std::to_string(Actual)});
      }
      return Result;
    }
    if (Suffix == "error" || Suffix == "warning") {
      std::string Message =
          Args.empty() ? "compile-time diagnostic" : Args[0].Text;
      if (Suffix == "error")
        error(DiagnosticID::err_meta_diagnostic, Location, {Message});
      else
        Diagnostics.report(DiagnosticID::warn_meta_diagnostic,
                           this->syntax().Tokens.getLocation(Location),
                           {Message});
      return Result;
    }
    RewrittenCallee = ("@pllvm." + Suffix).str();
    Callee = RewrittenCallee;
  }

  if (Callee == "@pllvm.current_module") {
    Result.ValueKind = ProcValue::Kind::Module;
    return Result;
  }
  if (Callee == "@pllvm.error") {
    std::string Message = Args.empty() ? "compile-time error" : Args[0].Text;
    error(DiagnosticID::err_meta_diagnostic, Location, {Message});
    return Result;
  }
  if (Callee == "@pllvm.last_error") {
    Result.ValueKind = ProcValue::Kind::String;
    Result.Text = ProcLastError;
    return Result;
  }
  if (Callee == "@pllvm.clear_error") {
    ProcLastError.clear();
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, 1);
    return Result;
  }
  if (Callee == "@pllvm.is_valid") {
    bool Valid = !Args.empty() && Context.isValidValue(Args[0]);
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Valid ? 1 : 0);
    return Result;
  }
  if (Callee == "@pllvm.verify_module") {
    llvm::LLVMContext Context;
    LoweringOptions LoweringOpts;
    LoweringOpts.TargetTriple = Options.TargetTriple;
    if (LoweringOpts.TargetTriple.empty())
      LoweringOpts.TargetTriple = llvm::sys::getDefaultTargetTriple();
    LoweringOpts.DataLayout = Options.DataLayout;
    LoweringOpts.ModuleName = Module.ModulePath;
    auto Lowered = lowerToLLVM(Module, Context, LoweringOpts);
    Result.ValueKind = ProcValue::Kind::Integer;
    if (!Lowered) {
      std::string Message = llvm::toString(Lowered.takeError());
      reportBuilderError(Location, {"verify_module: " + Message});
      Result.Integer = llvm::APInt(64, 0);
    } else {
      Result.Integer = llvm::APInt(64, 1);
    }
    return Result;
  }
  if (Callee == "@pllvm.current_block") {
    if (!ActiveProcBlock.isValid()) {
      reportBuilderError(
          Location, {"current_block is only available inside a function body"});
      return Result;
    }
    Result.ValueKind = ProcValue::Kind::Block;
    Result.ID = ActiveProcBlock.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.current_function") {
    if (!ActiveProcBlock.isValid()) {
      reportBuilderError(
          Location,
          {"current_function is only available inside a function body"});
      return Result;
    }
    Result.ValueKind = ProcValue::Kind::Function;
    Result.ID = Module.Blocks.get(ActiveProcBlock).Parent.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.function_type") {
    if (!Context.require(2) || !Context.requireKind(0, ProcValue::Kind::Type) ||
        !Context.listElementsAre(1, ProcValue::Kind::Type) ||
        !Context.listIdsInRange(1, Module.Types.size())) {
      reportBuilderError(
          Location, {"function_type expects a result type and parameter list"});
      return Result;
    }
    semir::TypeId ReturnType = Context.typeArg(0);
    if (!ReturnType.isValid()) {
      reportBuilderError(Location,
                         {"function_type result is not a valid type handle"});
      return Result;
    }
    llvm::SmallVector<semir::TypeId, 0> Params;
    for (uint64_t Id : Args[1].Elements) {
      if (Id >= Module.Types.size()) {
        reportBuilderError(Location,
                           {"function_type parameter is not a valid type"});
        return Result;
      }
      Params.push_back(semir::TypeId(static_cast<uint32_t>(Id)));
    }
    bool VarArg = Args.size() > 2 && procInt(Args[2]) != 0;
    semir::TypeId FunctionType =
        Module.Types.addFunction(ReturnType, Params, VarArg);
    validateTypePosition(ReturnType, TypePosition::Return, Location);
    for (semir::TypeId Param : Params)
      validateTypePosition(Param, TypePosition::Parameter, Location);
    return toHandle(FunctionType);
  }
  if (Callee == "@pllvm.function") {
    if (!Context.require(3) ||
        !Context.requireKind(0, ProcValue::Kind::Module) ||
        (Args[1].ValueKind != ProcValue::Kind::Symbol &&
         Args[1].ValueKind != ProcValue::Kind::String) ||
        Args[2].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location, {"function expects a module, symbol, and function type"});
      return Result;
    }
    semir::TypeId FunctionType = Context.typeArg(2);
    if (!FunctionType.isValid() ||
        Module.Types.get(FunctionType).Kind != semir::TypeKind::Function) {
      reportBuilderError(Location, {"function expects a function type"});
      return Result;
    }
    std::string Name = Args[1].Text;
    if (FunctionNames.count(Name)) {
      reportBuilderError(Location, {"redefinition of '" + Name + "'"});
      return Result;
    }
    semir::Function Function;
    Function.Name = Module.Names.add(Name);
    Function.Type = FunctionType;
    Function.IsExternal = false;
    if (Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Integer)
      Function.Link = static_cast<semir::Linkage>(procInt(Args[3]));
    if (Args.size() > 4 && Args[4].ValueKind == ProcValue::Kind::Integer)
      Function.AddressSpace = static_cast<uint32_t>(procInt(Args[4]));
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    FunctionNames[Name] = Id;
    Result.ValueKind = ProcValue::Kind::Function;
    Result.ID = Id.getRawEncoding();
    return Result;
  }

  // Domain evaluators return nullopt when the callee does not belong to
  // them.  Keep the call order aligned with the original builder dispatch so
  // argument rewriting and diagnostics stay stable.
  if (auto Evaluated = evalProcDebugCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcAliasCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcTypeConstructorCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcPropertyCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcConstantCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcBlockCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcInstructionCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcModuleQueryCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcTypeDefinitionCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcMetadataCall(Context, Callee))
    return *Evaluated;
  if (auto Evaluated = evalProcGenericInstructionCall(Context, Callee))
    return *Evaluated;

  reportBuilderError(Location,
                     {"unknown builder intrinsic '" + Callee.str() + "'"});
  return Result;
}

} // namespace pllvm
