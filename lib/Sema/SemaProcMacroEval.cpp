// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

Sema::Impl::ProcValue Sema::Impl::evalProcArg(TokenCursor &Cursor) {
  ProcValue Value;
  if (Cursor.atEnd())
    return Value;
  if (Cursor.at(TokenKind::MetaName) || Cursor.at(TokenKind::LocalName)) {
    std::string Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    auto Handle = ProcValueHandles.find(Name);
    if (Handle != ProcValueHandles.end())
      return Handle->second;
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

Sema::Impl::ProcValue
Sema::Impl::evalProcCallValues(llvm::StringRef Callee,
                               llvm::ArrayRef<ProcValue> Arguments,
                               TokenIndex Location) {
  ProcValue Result;
  llvm::SmallVector<ProcValue, 8> Args(Arguments.begin(), Arguments.end());
  Location = normalizeExecutionLocation(Location);
  auto IsValidValue = [&](const ProcValue &Value) {
    switch (Value.ValueKind) {
    case ProcValue::Kind::Type:
      return Value.ID < Module.Types.size();
    case ProcValue::Kind::Function:
      return Value.ID < Module.Functions.size();
    case ProcValue::Kind::Global:
      return Value.ID < Module.Globals.size();
    case ProcValue::Kind::Block:
      return Value.ID < Module.Blocks.size();
    case ProcValue::Kind::Value:
      return Value.ID < Module.Values.size();
    case ProcValue::Kind::Attribute:
      return Value.ID < Module.Attributes.size();
    case ProcValue::Kind::Metadata:
      return Value.ID < Module.Metadata.size();
    case ProcValue::Kind::DebugMetadata:
      return Value.ID < Module.DebugMetadata.size();
    case ProcValue::Kind::Alias:
      return Value.ID < Module.Aliases.size();
    case ProcValue::Kind::Invalid:
      return false;
    default:
      return true;
    }
  };
  for (const ProcValue &Argument : Args) {
    // `is_valid` is the probe builders use to test a failed handle.
    if (Callee == "@pllvm.is_valid")
      break;
    if (!IsValidValue(Argument)) {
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

  auto Require = [&](size_t Count) { return Args.size() >= Count; };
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
    bool Valid = !Args.empty() && IsValidValue(Args[0]);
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
    if (!Require(2)) {
      reportBuilderError(
          Location, {"function_type expects a result type and parameter list"});
      return Result;
    }
    semir::TypeId ReturnType(Args[0].ID);
    llvm::SmallVector<semir::TypeId, 0> Params;
    if (Args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[1].Elements)
        Params.push_back(semir::TypeId(static_cast<uint32_t>(Id)));
    bool VarArg = Args.size() > 2 && procInt(Args[2]) != 0;
    semir::TypeId FunctionType =
        Module.Types.addFunction(ReturnType, Params, VarArg);
    validateTypePosition(ReturnType, TypePosition::Return, Location);
    for (semir::TypeId Param : Params)
      validateTypePosition(Param, TypePosition::Parameter, Location);
    return toHandle(FunctionType);
  }
  if (Callee == "@pllvm.function") {
    if (!Require(3)) {
      reportBuilderError(
          Location, {"function expects a module, symbol, and function type"});
      return Result;
    }
    semir::TypeId FunctionType(Args[2].ID);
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
  auto DebugArg = [&](size_t Index) -> semir::DebugMetadataId {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::DebugMetadata)
      return {};
    return semir::DebugMetadataId(Args[Index].ID);
  };
  auto DebugString = [&](size_t Index) -> llvm::StringRef {
    return Args.size() > Index ? llvm::StringRef(Args[Index].Text)
                               : llvm::StringRef();
  };
  auto DebugInteger = [&](size_t Index) -> uint32_t {
    return Args.size() > Index ? static_cast<uint32_t>(procInt(Args[Index]))
                               : 0;
  };
  if (Callee == "@pllvm.di_file") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::File;
    Node.Name = Module.Names.add(DebugString(0));
    Node.Directory = Module.Names.add(DebugString(1));
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_compile_unit") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::CompileUnit;
    Node.File = DebugArg(0);
    Node.Producer = Module.Names.add(DebugString(1));
    Node.Language = DebugInteger(2);
    Node.IsOptimized = DebugInteger(3) != 0;
    Node.Flags = Module.Names.add(DebugString(4));
    Node.RuntimeVersion = DebugInteger(5);
    Node.EmissionKind = DebugInteger(6);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_basic_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::BasicType;
    Node.Name = Module.Names.add(DebugString(0));
    Node.SizeInBits = DebugInteger(1);
    Node.Encoding = DebugInteger(2);
    Node.FlagsBits = DebugInteger(3);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_subroutine_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::SubroutineType;
    Node.FlagsBits = DebugInteger(1);
    if (!Args.empty())
      for (uint64_t Element : Args[0].Elements)
        Node.Elements.push_back(
            semir::DebugMetadataId(static_cast<uint32_t>(Element)));
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_composite_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::CompositeType;
    Node.Tag = DebugInteger(0);
    Node.Scope = DebugArg(1);
    Node.Name = Module.Names.add(DebugString(2));
    Node.File = DebugArg(3);
    Node.Line = DebugInteger(4);
    Node.SizeInBits = DebugInteger(5);
    Node.AlignInBits = DebugInteger(6);
    Node.FlagsBits = DebugInteger(7);
    if (Args.size() > 8)
      for (uint64_t Element : Args[8].Elements)
        Node.Elements.push_back(
            semir::DebugMetadataId(static_cast<uint32_t>(Element)));
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_member_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::MemberType;
    Node.Scope = DebugArg(0);
    Node.Name = Module.Names.add(DebugString(1));
    Node.File = DebugArg(2);
    Node.Line = DebugInteger(3);
    Node.SizeInBits = DebugInteger(4);
    Node.AlignInBits = DebugInteger(5);
    Node.OffsetInBits = DebugInteger(6);
    Node.FlagsBits = DebugInteger(7);
    Node.Type = DebugArg(8);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_derived_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::DerivedType;
    Node.Tag = DebugInteger(0);
    Node.Base = DebugArg(1);
    Node.Name = Module.Names.add(DebugString(2));
    Node.File = DebugArg(3);
    Node.Line = DebugInteger(4);
    Node.SizeInBits = DebugInteger(5);
    Node.AlignInBits = DebugInteger(6);
    Node.FlagsBits = DebugInteger(7);
    Node.Scope = DebugArg(8);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_subprogram") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::Subprogram;
    Node.Scope = DebugArg(0);
    Node.Name = Module.Names.add(DebugString(1));
    Node.LinkageName = Module.Names.add(DebugString(2));
    Node.File = DebugArg(3);
    Node.Line = DebugInteger(4);
    Node.Type = DebugArg(5);
    Node.FlagsBits = DebugInteger(7);
    Node.SubprogramFlags = DebugInteger(8);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_location") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::Location;
    Node.Line = DebugInteger(0);
    Node.Column = DebugInteger(1);
    Node.Scope = DebugArg(2);
    Node.InlinedAt = DebugArg(3);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_lexical_block") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::LexicalBlock;
    Node.Scope = DebugArg(0);
    Node.File = DebugArg(1);
    Node.Line = DebugInteger(2);
    Node.Column = DebugInteger(3);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_local_variable") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::LocalVariable;
    Node.Scope = DebugArg(0);
    Node.Name = Module.Names.add(DebugString(1));
    Node.File = DebugArg(2);
    Node.Line = DebugInteger(3);
    Node.Type = DebugArg(4);
    Node.ArgNumber = DebugInteger(5);
    Node.FlagsBits = DebugInteger(6);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.attach_subprogram") {
    if (Args.size() < 2 || Args[0].ValueKind != ProcValue::Kind::Function)
      return Result;
    Module.Functions[Args[0].ID].DebugSubprogram = DebugArg(1);
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.attach_debug_location") {
    if (Args.size() < 2 || Args[1].ValueKind != ProcValue::Kind::DebugMetadata)
      return Result;
    if (Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction)
        Module.Insts.getExtra(semir::InstId(Value.Data)).DebugLocation =
            Args[1].ID;
    }
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.finalize_debug_info") {
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.alias" || Callee == "@pllvm.ifunc") {
    size_t Base = Args.size() >= 4 ? 1 : 0;
    if (Args.size() < Base + 3 ||
        Args[Base].ValueKind != ProcValue::Kind::Symbol ||
        Args[Base + 1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(Location, {"alias expects a name, type, and target"});
      return Result;
    }
    std::string Name = Args[Base].Text;
    semir::TypeId Type =
        semir::TypeId(static_cast<uint32_t>(Args[Base + 1].ID));
    semir::ConstantId Aliasee;
    const ProcValue &Target = Args[Base + 2];
    if (Target.ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(Target.ID)));
      if (Value.Kind == semir::ValueKind::Constant)
        Aliasee = semir::ConstantId(Value.Data);
    } else if (Target.ValueKind == ProcValue::Kind::Global &&
               Target.ID < Module.Globals.size()) {
      Aliasee = Module.Constants.addGlobal(Type, semir::GlobalId(Target.ID));
    } else if (Target.ValueKind == ProcValue::Kind::Function &&
               Target.ID < Module.Functions.size()) {
      Aliasee =
          Module.Constants.addFunction(Type, semir::FunctionId(Target.ID));
    } else {
      auto Function = FunctionNames.find(Target.Text);
      auto Global = GlobalNames.find(Target.Text);
      if (Function != FunctionNames.end())
        Aliasee = Module.Constants.addFunction(Type, Function->second);
      else if (Global != GlobalNames.end())
        Aliasee = Module.Constants.addGlobal(Type, Global->second);
    }
    if (!Aliasee.isValid()) {
      error(DiagnosticID::err_unknown_symbol, Location, {Target.Text});
      return Result;
    }
    semir::Alias Alias;
    Alias.Name = Module.Names.add(Name);
    Alias.Type = Type;
    Alias.Aliasee = Module.Values.add(semir::ValueKind::Constant, Type,
                                      Aliasee.getRawEncoding());
    Alias.IsIFunc = Callee == "@pllvm.ifunc";
    Module.Aliases.push_back(Alias);
    Result.ValueKind = ProcValue::Kind::Alias;
    Result.ID = Module.Aliases.size() - 1;
    return Result;
  }
  if (Callee == "@pllvm.metadata_string" || Callee == "@pllvm.metadata_int" ||
      Callee == "@pllvm.metadata_node") {
    semir::Metadata Node;
    if (Callee == "@pllvm.metadata_string") {
      Node.Kind = semir::MetadataKind::String;
      Node.Name = Module.Names.add(Args.empty() ? "" : Args[0].Text);
    } else if (Callee == "@pllvm.metadata_int") {
      Node.Kind = semir::MetadataKind::Integer;
      Node.Data0 = 32;
      uint64_t Value = Args.empty() ? 0 : procInt(Args[0]);
      Node.IntValue = llvm::APInt(64, Value).zextOrTrunc(32);
    } else {
      Node.Kind = semir::MetadataKind::Node;
      if (!Args.empty())
        for (uint64_t Id : Args[0].Elements)
          Node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(Id)));
    }
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.attach_metadata") {
    if (!Require(3) || Args[1].ValueKind != ProcValue::Kind::String ||
        Args[2].ValueKind != ProcValue::Kind::Metadata)
      return Result;
    semir::MetadataId Metadata(Args[2].ID);
    if (!isMetadataNodeKind(Module.Metadata.get(Metadata).Kind)) {
      reportBuilderError(Location,
                         {"metadata attachment expects a metadata node"});
      return Result;
    }
    std::string Kind = Args[1].Text;
    if (!Kind.empty() && Kind.front() == '!')
      Kind.erase(0, 1);
    if (Kind.empty()) {
      reportBuilderError(Location,
                         {"metadata attachment kind must not be empty"});
      return Result;
    }
    if (Args[0].ValueKind == ProcValue::Kind::Function) {
      Module.Functions[Args[0].ID].MetadataAttachments.push_back(
          {Metadata, Module.Names.add(Kind)});
    } else if (Args[0].ValueKind == ProcValue::Kind::Global) {
      Module.Globals[Args[0].ID].MetadataAttachments.push_back(
          {Metadata, Module.Names.add(Kind)});
    } else if (Args[0].ValueKind == ProcValue::Kind::Alias) {
      if (Args[0].ID < Module.Aliases.size())
        Module.Aliases[Args[0].ID].MetadataAttachments.push_back(
            {Metadata, Module.Names.add(Kind)});
    } else if (Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind != semir::ValueKind::Instruction) {
        reportBuilderError(Location,
                           {"metadata attachment expects an instruction"});
        return Result;
      }
      Module.Insts.addMetadataAttachment(semir::InstId(Value.Data),
                                         {Metadata, Module.Names.add(Kind)});
    }
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.integer_type") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Integer)
      return Result;
    return toHandle(
        Module.Types.addInteger(static_cast<unsigned>(procInt(Args[0]))));
  }
  if (Callee == "@pllvm.float_type") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Integer)
      return Result;
    return toHandle(
        Module.Types.addFloat(static_cast<semir::FloatKind>(procInt(Args[0]))));
  }
  if (Callee == "@pllvm.pointer_type") {
    unsigned AddressSpace = Args.empty() ? 0 : procInt(Args[0]);
    return toHandle(Module.Types.addPointer(AddressSpace));
  }
  if (Callee == "@pllvm.array_type") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Type ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    semir::TypeId Element(Args[0].ID);
    validateTypePosition(Element, TypePosition::ArrayElement, Location);
    return toHandle(Module.Types.addArray(Element, procInt(Args[1])));
  }
  if (Callee == "@pllvm.vector_type") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Type ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    bool Scalable = Args.size() > 2 && procInt(Args[2]) != 0;
    semir::TypeId Element(Args[0].ID);
    validateTypePosition(Element, TypePosition::VectorElement, Location);
    return toHandle(
        Module.Types.addVector(Element, procInt(Args[1]), Scalable));
  }
  if (Callee == "@pllvm.struct_type") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::List ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      validateTypePosition(Field, TypePosition::StructField, Location);
      Fields.push_back(Field);
    }
    return toHandle(
        Module.Types.addStruct(Fields, procInt(Args[1]) != 0, semir::NameId()));
  }
  if (Callee == "@pllvm.global") {
    if (!Require(3) || Args[1].ValueKind != ProcValue::Kind::Symbol ||
        Args[2].ValueKind != ProcValue::Kind::Type)
      return Result;
    std::string Name = Args[1].Text;
    if (GlobalNames.count(Name)) {
      reportBuilderError(Location, {"redefinition of '" + Name + "'"});
      return Result;
    }
    semir::Global Global;
    Global.Name = Module.Names.add(Name);
    Global.Type = semir::TypeId(Args[2].ID);
    Global.Link = semir::Linkage::External;
    if (Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Integer)
      Global.Link = static_cast<semir::Linkage>(procInt(Args[3]));
    if (Args.size() > 4 && Args[4].ValueKind == ProcValue::Kind::Integer)
      Global.AddressSpace = static_cast<uint32_t>(procInt(Args[4]));
    Global.IsConstant = Args.size() > 5 && procInt(Args[5]) != 0;
    if (Args.size() > 6 && Args[6].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Initializer =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(Args[6].ID)));
      if (Initializer.Kind == semir::ValueKind::Constant)
        Global.Init = semir::ConstantId(Initializer.Data);
    }
    if (Args.size() > 7 && procInt(Args[7]) != 0) {
      Global.IsDeclaration = true;
      Global.Init = semir::ConstantId();
    }
    if (!Global.Init.isValid())
      Global.Init =
          Module.Constants.addSimple(semir::ConstantKind::Zero, Global.Type);
    semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
    Module.Globals.push_back(Global);
    GlobalNames[Name] = Id;
    Result.ValueKind = ProcValue::Kind::Global;
    Result.ID = Id.getRawEncoding();
    return Result;
  }
  auto PropertyHandle = [&](size_t Index, ProcValue::Kind Kind) -> bool {
    return Args.size() > Index && Args[Index].ValueKind == Kind;
  };
  if (Callee == "@pllvm.set_function_linkage" ||
      Callee == "@pllvm.set_function_visibility" ||
      Callee == "@pllvm.set_function_calling_conv" ||
      Callee == "@pllvm.set_function_dso_local" ||
      Callee == "@pllvm.set_function_unnamed_addr") {
    if (!PropertyHandle(0, ProcValue::Kind::Function) ||
        !PropertyHandle(1, ProcValue::Kind::Integer)) {
      reportBuilderError(Location, {});
      return Result;
    }
    semir::Function &Function = Module.Functions[Args[0].ID];
    uint32_t Value = static_cast<uint32_t>(procInt(Args[1]));
    auto InvalidEnum = [&](uint32_t Limit) {
      if (Value <= Limit)
        return false;
      reportBuilderError(Location, {"enum value out of range"});
      return true;
    };
    if (Callee == "@pllvm.set_function_linkage" && InvalidEnum(10))
      return Result;
    if (Callee == "@pllvm.set_function_visibility" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_function_dso_local" && InvalidEnum(1))
      return Result;
    if (Callee == "@pllvm.set_function_unnamed_addr" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_function_linkage")
      Function.Link = static_cast<semir::Linkage>(Value);
    else if (Callee == "@pllvm.set_function_visibility")
      Function.Vis = static_cast<semir::Visibility>(Value);
    else if (Callee == "@pllvm.set_function_calling_conv")
      Function.CC = static_cast<semir::CallingConv>(Value);
    else if (Callee == "@pllvm.set_function_dso_local")
      Function.DsoLocal = Value != 0;
    else
      Function.UnnamedAddr = static_cast<uint8_t>(Value);
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.set_global_linkage" ||
      Callee == "@pllvm.set_global_visibility" ||
      Callee == "@pllvm.set_global_thread_local" ||
      Callee == "@pllvm.set_global_dso_local" ||
      Callee == "@pllvm.set_global_unnamed_addr" ||
      Callee == "@pllvm.set_global_alignment") {
    if (!PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {});
      return Result;
    }
    semir::Global &Global = Module.Globals[Args[0].ID];
    uint32_t Value =
        Args.size() > 1 ? static_cast<uint32_t>(procInt(Args[1])) : 0;
    auto InvalidEnum = [&](uint32_t Limit) {
      if (Value <= Limit)
        return false;
      reportBuilderError(Location, {"enum value out of range"});
      return true;
    };
    if (Callee == "@pllvm.set_global_linkage" && InvalidEnum(10))
      return Result;
    if (Callee == "@pllvm.set_global_visibility" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_global_dso_local" && InvalidEnum(1))
      return Result;
    if (Callee == "@pllvm.set_global_unnamed_addr" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_global_linkage")
      Global.Link = static_cast<semir::Linkage>(Value);
    else if (Callee == "@pllvm.set_global_visibility")
      Global.Vis = static_cast<semir::Visibility>(Value);
    else if (Callee == "@pllvm.set_global_thread_local") {
      Global.IsThreadLocal = Value != 0;
      Global.TLS =
          static_cast<semir::TLSModel>(Args.size() > 2 ? procInt(Args[2]) : 0);
    } else if (Callee == "@pllvm.set_global_dso_local")
      Global.DsoLocal = Value != 0;
    else if (Callee == "@pllvm.set_global_unnamed_addr")
      Global.UnnamedAddr = static_cast<uint8_t>(Value);
    else if (isValidAlignment(Value))
      Global.Alignment = Value;
    else
      error(DiagnosticID::err_invalid_attribute, Location,
            {"alignment must be a non-zero power of two"});
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  auto SymbolText = [&](size_t Index) -> llvm::StringRef {
    if (Args.size() <= Index)
      return llvm::StringRef();
    return Args[Index].Text;
  };
  auto ConstantValue = [&](size_t Index) -> semir::ConstantId {
    if (Args.size() <= Index || Args[Index].ValueKind != ProcValue::Kind::Value)
      return {};
    const semir::Value &Value = Module.Values.get(
        semir::ValueId(static_cast<uint32_t>(Args[Index].ID)));
    if (Value.Kind != semir::ValueKind::Constant)
      return {};
    return semir::ConstantId(Value.Data);
  };
  if (Callee == "@pllvm.set_function_partition") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      Module.Functions[Args[0].ID].Partition = Module.Names.add(SymbolText(1));
    }
    return Result;
  }
  if (Callee == "@pllvm.set_function_dll_storage") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].DLLStorage =
          static_cast<semir::DLLStorageClass>(procInt(Args[1]));
    return Result;
  }
  if (Callee == "@pllvm.set_function_personality") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].Personality =
          Module.Names.add(SymbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_function_gc") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].GC = Module.Names.add(SymbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_function_prefix_data" ||
      Callee == "@pllvm.set_function_prologue_data") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      semir::ConstantId Constant = ConstantValue(1);
      if (Constant.isValid()) {
        if (Callee == "@pllvm.set_function_prefix_data")
          Module.Functions[Args[0].ID].PrefixData = Constant;
        else
          Module.Functions[Args[0].ID].PrologueData = Constant;
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.set_function_alignment" ||
      Callee == "@pllvm.set_function_preferred_alignment") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      (void)procInt(Args[1]);
    return Result;
  }
  if (Callee == "@pllvm.set_function_target_cpu" ||
      Callee == "@pllvm.set_function_target_features" ||
      Callee == "@pllvm.set_function_tune_cpu") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      semir::Function &Function = Module.Functions[Args[0].ID];
      semir::NameId Name = Module.Names.add(SymbolText(1));
      if (Callee == "@pllvm.set_function_target_cpu")
        Function.TargetCpu = Name;
      else if (Callee == "@pllvm.set_function_target_features")
        Function.TargetFeatures = Name;
      else
        Function.TuneCpu = Name;
    }
    return Result;
  }
  if (Callee == "@pllvm.set_global_partition") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Global))
      Module.Globals[Args[0].ID].Partition = Module.Names.add(SymbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_global_dll_storage") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Global))
      Module.Globals[Args[0].ID].DLLStorage =
          static_cast<semir::DLLStorageClass>(procInt(Args[1]));
    return Result;
  }
  if (Callee == "@pllvm.set_function_section" ||
      Callee == "@pllvm.set_function_comdat") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Function)) {
      reportBuilderError(Location,
                         {"function property expects a function handle"});
      return Result;
    }
    semir::NameId Value = Module.Names.add(SymbolText(1));
    if (Callee == "@pllvm.set_function_section")
      Module.Functions[Args[0].ID].Section = Value;
    else
      Module.Functions[Args[0].ID].Comdat = Value;
    return Result;
  }
  if (Callee == "@pllvm.set_global_section" ||
      Callee == "@pllvm.set_global_comdat") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    semir::NameId Value = Module.Names.add(SymbolText(1));
    if (Callee == "@pllvm.set_global_section")
      Module.Globals[Args[0].ID].Section = Value;
    else
      Module.Globals[Args[0].ID].Comdat = Value;
    return Result;
  }
  if (Callee == "@pllvm.set_global_externally_initialized") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    Module.Globals[Args[0].ID].ExternallyInitialized = procInt(Args[1]) != 0;
    return Result;
  }
  if (Callee == "@pllvm.set_global_initializer") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    semir::ConstantId Initializer = ConstantValue(1);
    if (!Initializer.isValid()) {
      reportBuilderError(Location,
                         {"global initializer expects a constant operand"});
      return Result;
    }
    Module.Globals[Args[0].ID].Init = Initializer;
    return Result;
  }
  if (Callee == "@pllvm.set_alias_linkage" ||
      Callee == "@pllvm.set_alias_visibility" ||
      Callee == "@pllvm.set_alias_dso_local" ||
      Callee == "@pllvm.set_alias_unnamed_addr" ||
      Callee == "@pllvm.set_alias_partition" ||
      Callee == "@pllvm.set_alias_thread_local") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Alias ||
        Args[0].ID >= Module.Aliases.size()) {
      reportBuilderError(Location, {"alias property expects an alias handle"});
      return Result;
    }
    semir::Alias &Alias = Module.Aliases[Args[0].ID];
    if (Callee == "@pllvm.set_alias_linkage")
      Alias.Link = static_cast<semir::Linkage>(procInt(Args[1]));
    else if (Callee == "@pllvm.set_alias_visibility")
      Alias.Vis = static_cast<semir::Visibility>(procInt(Args[1]));
    else if (Callee == "@pllvm.set_alias_dso_local")
      Alias.DsoLocal = procInt(Args[1]) != 0;
    else if (Callee == "@pllvm.set_alias_unnamed_addr")
      Alias.UnnamedAddr = static_cast<uint8_t>(procInt(Args[1]));
    else if (Callee == "@pllvm.set_alias_partition")
      Alias.Partition = Module.Names.add(SymbolText(1));
    else if (Callee == "@pllvm.set_alias_thread_local") {
      Alias.IsThreadLocal = procInt(Args[1]) != 0;
      if (Alias.IsThreadLocal && Args.size() > 2)
        Alias.TLS = static_cast<semir::TLSModel>(procInt(Args[2]));
    }
    return Result;
  }
  auto AddAttribute = [&](semir::Attribute Attribute) -> ProcValue {
    Module.Attributes.add(Attribute);
    ProcValue Value;
    Value.ValueKind = ProcValue::Kind::Attribute;
    Value.ID = Module.Attributes.size() - 1;
    return Value;
  };
  if (Callee.starts_with("@pllvm.attribute_")) {
    semir::Attribute Attribute;
    if (Callee == "@pllvm.attribute_enum") {
      Attribute.Kind = semir::AttributeKind::Enum;
      Attribute.Name = Module.Names.add(SymbolText(0));
    } else if (Callee == "@pllvm.attribute_string") {
      Attribute.Kind = semir::AttributeKind::String;
      Attribute.Name = Module.Names.add(SymbolText(0));
      Attribute.Text = Module.Names.add(SymbolText(1));
    } else if (Callee == "@pllvm.attribute_int") {
      Attribute.Name = Module.Names.add(SymbolText(0));
      uint64_t Number = Args.size() > 1 ? procInt(Args[1]) : 0;
      llvm::StringRef Name = SymbolText(0);
      if (Name == "align" || Name == "stackalign") {
        if (!isValidAlignment(Number)) {
          error(DiagnosticID::err_invalid_attribute, Location,
                {"alignment must be a non-zero power of two"});
          return Result;
        }
        Attribute.Kind = Name == "align" ? semir::AttributeKind::Alignment
                                         : semir::AttributeKind::StackAlignment;
        Attribute.Value = Number;
      } else if (Name == "dereferenceable") {
        Attribute.Kind = semir::AttributeKind::Dereferenceable;
        Attribute.Value = Number;
      } else if (Name == "dereferenceable_or_null") {
        Attribute.Kind = semir::AttributeKind::DereferenceableOrNull;
        Attribute.Value = Number;
      } else if (Name == "allocsize") {
        Attribute.Kind = semir::AttributeKind::AllocSize;
        Attribute.Value = Number;
      } else if (Name == "nofpclass") {
        Attribute.Kind = semir::AttributeKind::NoFPClass;
        Attribute.Data0 = static_cast<uint32_t>(Number);
      } else if (Name == "uwtable") {
        Attribute.Kind = semir::AttributeKind::UWTable;
        // Bare "uwtable" is the async form in LLVM 24; sync carries an
        // explicit value.
        Attribute.Value = Args.size() > 1 ? Number : 2;
      } else if (Name == "memory") {
        Attribute.Kind = semir::AttributeKind::Memory;
        Attribute.Data0 = static_cast<uint32_t>(Number);
      } else {
        Attribute.Kind = semir::AttributeKind::Integer;
        Attribute.Value = Number;
      }
    } else if (Callee == "@pllvm.attribute_type") {
      Attribute.Kind = semir::AttributeKind::Type;
      Attribute.Name = Module.Names.add(SymbolText(0));
      if (Args.size() > 1 && Args[1].ValueKind == ProcValue::Kind::Type)
        Attribute.Type = semir::TypeId(static_cast<uint32_t>(Args[1].ID));
      llvm::StringRef Name = SymbolText(0);
      if (Name == "byval")
        Attribute.Kind = semir::AttributeKind::ByVal;
      else if (Name == "byref")
        Attribute.Kind = semir::AttributeKind::ByRef;
      else if (Name == "sret")
        Attribute.Kind = semir::AttributeKind::StructRet;
      else if (Name == "preallocated")
        Attribute.Kind = semir::AttributeKind::Preallocated;
      else if (Name == "inalloca")
        Attribute.Kind = semir::AttributeKind::InAlloca;
      else if (Name == "elementtype")
        Attribute.Kind = semir::AttributeKind::ElementType;
      else if (Name == "initializes")
        Attribute.Kind = semir::AttributeKind::Initializes;
    } else {
      reportBuilderError(Location, {"unknown attribute constructor"});
      return Result;
    }
    Result = AddAttribute(std::move(Attribute));
    return Result;
  }
  if (Callee == "@pllvm.attribute_memory") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Memory;
    Attribute.Data0 =
        static_cast<uint32_t>(Args.empty() ? 0 : procInt(Args[0]));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_captures") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Captures;
    uint32_t Other = Args.empty() ? 0 : static_cast<uint32_t>(procInt(Args[0]));
    uint32_t Ret =
        Args.size() > 1 ? static_cast<uint32_t>(procInt(Args[1])) : 0;
    Attribute.Data0 = (Other << 4) | Ret;
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_allocsize") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::AllocSize;
    if (!Args.empty()) {
      Attribute.Value = procInt(Args[0]);
      if (Args.size() > 1)
        Attribute.Values.push_back(procInt(Args[1]));
    }
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_vscale_range") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::VScaleRange;
    Attribute.Value = Args.empty() ? 0 : procInt(Args[0]);
    if (Args.size() > 1)
      Attribute.Values.push_back(procInt(Args[1]));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_range") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Range;
    Attribute.Type = Module.Types.addInteger(64);
    Attribute.Text = Module.Names.add(
        std::to_string(Args.empty() ? 0 : procInt(Args[0])) + " " +
        std::to_string(Args.size() > 1 ? procInt(Args[1]) : 0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_dead_on_return") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::DeadOnReturn;
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_allockind") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::AllocKind;
    Attribute.Text = Module.Names.add(SymbolText(0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_initializes") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Initializes;
    Attribute.Text = Module.Names.add(SymbolText(0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_denormal") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::DenormalFPEnv;
    Attribute.Name = Module.Names.add(SymbolText(0));
    Attribute.Text = Module.Names.add(SymbolText(1));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.add_function_attr" ||
      Callee == "@pllvm.add_return_attr" || Callee == "@pllvm.add_param_attr" ||
      Callee == "@pllvm.add_global_attr") {
    if (!Require(2) ||
        (Args[0].ValueKind != ProcValue::Kind::Function &&
         Args[0].ValueKind != ProcValue::Kind::Global) ||
        Args[1].ValueKind != ProcValue::Kind::Attribute) {
      reportBuilderError(
          Location, {"attribute attachment expects a function or global and an "
                     "attribute"});
      return Result;
    }
    semir::AttributeId Attribute(static_cast<uint32_t>(Args[1].ID));
    if (Callee == "@pllvm.add_function_attr")
      Module.Functions[Args[0].ID].Attributes.push_back(Attribute);
    else if (Callee == "@pllvm.add_return_attr")
      Module.Functions[Args[0].ID].ReturnAttributes.push_back(Attribute);
    else if (Callee == "@pllvm.add_param_attr") {
      if (Args.size() > 2) {
        size_t Parameter = procInt(Args[2]);
        semir::Function &Function = Module.Functions[Args[0].ID];
        if (Parameter >= Function.ParamAttributes.size())
          Function.ParamAttributes.resize(Parameter + 1);
        Function.ParamAttributes[Parameter].push_back(Attribute);
      }
    } else {
      Module.Globals[Args[0].ID].Attributes.push_back(Attribute);
    }
    return Result;
  }
  if (Callee == "@pllvm.add_call_site_attr") {
    if (Require(2) && Args[0].ValueKind == ProcValue::Kind::Value &&
        Args[1].ValueKind == ProcValue::Kind::Attribute) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction)
        Module.Insts.addAttribute(
            semir::InstId(Value.Data),
            semir::AttributeId(static_cast<uint32_t>(Args[1].ID)));
    }
    return Result;
  }
  if (Callee == "@pllvm.add_operand_bundle") {
    if (Require(3) && Args[0].ValueKind == ProcValue::Kind::Value &&
        Args[2].ValueKind == ProcValue::Kind::List) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction) {
        llvm::SmallVector<semir::ValueId, 4> Inputs;
        for (uint64_t Id : Args[2].Elements)
          Inputs.push_back(semir::ValueId(static_cast<uint32_t>(Id)));
        Module.Insts.addOperandBundle(semir::InstId(Value.Data),
                                      Module.Names.add(SymbolText(1)), Inputs);
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.function_attr_count" ||
      Callee == "@pllvm.return_attr_count" ||
      Callee == "@pllvm.param_attr_count" ||
      Callee == "@pllvm.global_attr_count") {
    if (!Require(1))
      return Result;
    llvm::ArrayRef<semir::AttributeId> Attributes;
    if (Callee == "@pllvm.global_attr_count") {
      Attributes = Module.Globals[Args[0].ID].Attributes;
    } else {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Callee == "@pllvm.function_attr_count")
        Attributes = Function.Attributes;
      else if (Callee == "@pllvm.return_attr_count")
        Attributes = Function.ReturnAttributes;
      else if (Args.size() > 1) {
        size_t Parameter = procInt(Args[1]);
        if (Parameter < Function.ParamAttributes.size())
          Attributes = Function.ParamAttributes[Parameter];
      }
    }
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Attributes.size());
    return Result;
  }
  if (Callee == "@pllvm.function_attr" || Callee == "@pllvm.return_attr" ||
      Callee == "@pllvm.param_attr" || Callee == "@pllvm.global_attr") {
    if (!Require(2))
      return Result;
    llvm::ArrayRef<semir::AttributeId> Attributes;
    if (Callee == "@pllvm.global_attr") {
      Attributes = Module.Globals[Args[0].ID].Attributes;
    } else {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Callee == "@pllvm.function_attr")
        Attributes = Function.Attributes;
      else if (Callee == "@pllvm.return_attr")
        Attributes = Function.ReturnAttributes;
      else {
        size_t Parameter = Args.size() > 2 ? procInt(Args[1]) : 0;
        size_t Index = Args.size() > 2 ? procInt(Args[2]) : procInt(Args[1]);
        if (Parameter < Function.ParamAttributes.size() &&
            Index < Function.ParamAttributes[Parameter].size())
          Attributes = Function.ParamAttributes[Parameter];
        if (Index >= Attributes.size())
          return Result;
        Result.ValueKind = ProcValue::Kind::Attribute;
        Result.ID = Attributes[Index].getRawEncoding();
        return Result;
      }
    }
    size_t Index = Args.size() > 1 ? procInt(Args[1]) : 0;
    if (Index < Attributes.size()) {
      Result.ValueKind = ProcValue::Kind::Attribute;
      Result.ID = Attributes[Index].getRawEncoding();
    }
    return Result;
  }
  if (Callee == "@pllvm.constant_apint" ||
      Callee == "@pllvm.constant_float_bits") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Type)
      return Result;
    semir::TypeId Type(static_cast<uint32_t>(Args[0].ID));
    semir::ConstantId Constant;
    if (Callee == "@pllvm.constant_apint") {
      unsigned Bits = 64;
      if (Module.Types.get(Type).Kind == semir::TypeKind::Integer ||
          Module.Types.get(Type).Kind == semir::TypeKind::Byte)
        Bits = Module.Types.get(Type).Data0;
      llvm::StringRef Text = SymbolText(1);
      if (Text.starts_with("0x") || Text.starts_with("0X"))
        Text = Text.drop_front(2);
      Constant = Module.Constants.addInteger(Type, llvm::APInt(Bits, Text, 16));
    } else {
      unsigned Width =
          Args.size() > 2 ? static_cast<unsigned>(procInt(Args[2])) : 64;
      llvm::APInt Bits(Width ? Width : 64, procInt(Args[1]));
      const semir::Type &TypeRecord = Module.Types.get(Type);
      if (TypeRecord.Kind != semir::TypeKind::Float) {
        reportBuilderError(
            Location, {"constant_float_bits requires a floating-point type"});
        return Result;
      }
      llvm::APFloat Value(
          getFloatSemantics(static_cast<semir::FloatKind>(TypeRecord.Data0)),
          Bits);
      Constant = Module.Constants.addFloat(Type, Value);
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Constant, Type,
                                             Constant.getRawEncoding());
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.constant_int" || Callee == "@pllvm.constant_zero" ||
      Callee == "@pllvm.undef" || Callee == "@pllvm.poison") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Type)
      return Result;
    semir::TypeId Type(Args[0].ID);
    semir::ConstantId Constant;
    if (Callee == "@pllvm.constant_int") {
      uint64_t Value = Args.size() > 1 ? procInt(Args[1]) : 0;
      unsigned Bits = Module.Types.get(Type).Kind == semir::TypeKind::Integer
                          ? Module.Types.get(Type).Data0
                          : 64;
      Constant = Module.Constants.addInteger(Type, llvm::APInt(Bits, Value));
    } else if (Callee == "@pllvm.constant_zero") {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
    } else if (Callee == "@pllvm.undef") {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    } else {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Poison, Type);
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Constant, Type,
                                             Constant.getRawEncoding());
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.block") {
    if (!Require(2)) {
      reportBuilderError(Location, {"block expects a function and a name"});
      return Result;
    }
    semir::FunctionId FunctionId(Args[0].ID);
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
    if (!Require(2)) {
      reportBuilderError(Location, {"param expects a block and a type"});
      return Result;
    }
    semir::BlockId Block(Args[0].ID);
    semir::TypeId Type(Args[1].ID);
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
  auto BlockArg = [&](size_t Index) -> semir::BlockId {
    return semir::BlockId(static_cast<uint32_t>(Args[Index].ID));
  };
  auto ValueArg = [&](size_t Index) -> semir::ValueId {
    if (Args[Index].ValueKind == ProcValue::Kind::Block)
      return Module.Values.add(semir::ValueKind::BasicBlock, Module.LabelType,
                               static_cast<uint32_t>(Args[Index].ID));
    return semir::ValueId(static_cast<uint32_t>(Args[Index].ID));
  };
  auto MakeInsertionPoint = [&](semir::BlockId Block,
                                size_t Index) -> uint32_t {
    uint32_t Id = static_cast<uint32_t>(InsertionPoints.size());
    InsertionPoints.push_back({Block, Index});
    return Id;
  };
  auto IsInsertPointArg = [&](size_t Index) {
    return Args.size() > Index &&
           Args[Index].ValueKind == ProcValue::Kind::InsertionPoint;
  };
  auto InsertPointArg = [&](size_t Index) -> uint32_t {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::InsertionPoint)
      return ~0u;
    return static_cast<uint32_t>(Args[Index].ID);
  };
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
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(Location, {"insertion_point_at_end expects a block"});
      return Result;
    }
    semir::BlockId Block = BlockArg(0);
    Result.ValueKind = ProcValue::Kind::InsertionPoint;
    Result.ID =
        MakeInsertionPoint(Block, Module.Blocks.get(Block).Insts.size());
    return Result;
  }
  if (Callee == "@pllvm.insertion_point_before") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location, {"insertion_point_before expects an instruction result"});
      return Result;
    }
    semir::ValueId Value = ValueArg(0);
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
        Result.ID = MakeInsertionPoint(Block, J);
        return Result;
      }
    }
    reportBuilderError(
        Location,
        {"insertion_point_before requires an instruction in a block"});
    return Result;
  }
  if (Callee == "@pllvm.set_insertion_point") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::InsertionPoint) {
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
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Value ||
        (Args[1].ValueKind != ProcValue::Kind::String &&
         Args[1].ValueKind != ProcValue::Kind::Symbol)) {
      reportBuilderError(Location,
                         {"set_name expects an instruction result and a name"});
      return Result;
    }
    semir::ValueId Value = ValueArg(0);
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
  auto TypeArg = [&](size_t Index) -> semir::TypeId {
    return semir::TypeId(static_cast<uint32_t>(Args[Index].ID));
  };
  auto CoerceValue = [&](size_t Index, semir::TypeId Type) -> semir::ValueId {
    if (Args[Index].ValueKind == ProcValue::Kind::Value)
      return ValueArg(Index);
    if (Args[Index].ValueKind == ProcValue::Kind::Block)
      return ValueArg(Index);
    if (Args[Index].ValueKind == ProcValue::Kind::Integer) {
      unsigned Bits = 64;
      if (Type.isValid() &&
          Module.Types.get(Type).Kind == semir::TypeKind::Integer)
        Bits = Module.Types.get(Type).Data0;
      semir::ConstantId Constant = Module.Constants.addInteger(
          Type, Args[Index].Integer.sextOrTrunc(Bits));
      return Module.Values.add(semir::ValueKind::Constant, Type,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Float) {
      semir::ConstantId Constant =
          Module.Constants.addFloat(Type, Args[Index].Float);
      return Module.Values.add(semir::ValueKind::Constant, Type,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Global) {
      uint32_t Id = static_cast<uint32_t>(Args[Index].ID);
      if (Id >= Module.Globals.size())
        return {};
      semir::TypeId PointerType =
          Type.isValid() ? Type : Module.Types.addPointer(0);
      semir::ConstantId Constant =
          Module.Constants.addGlobal(PointerType, semir::GlobalId(Id));
      return Module.Values.add(semir::ValueKind::Constant, PointerType,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Function) {
      uint32_t Id = static_cast<uint32_t>(Args[Index].ID);
      if (Id >= Module.Functions.size())
        return {};
      semir::TypeId PointerType =
          Type.isValid() ? Type : Module.Types.addPointer(0);
      semir::ConstantId Constant =
          Module.Constants.addFunction(PointerType, semir::FunctionId(Id));
      return Module.Values.add(semir::ValueKind::Constant, PointerType,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Symbol) {
      llvm::StringRef Name = Args[Index].Text;
      auto Global = GlobalNames.find(Name);
      if (Global != GlobalNames.end()) {
        uint32_t Id = Global->second.getRawEncoding();
        semir::TypeId PointerType =
            Type.isValid() ? Type : Module.Types.addPointer(0);
        semir::ConstantId Constant =
            Module.Constants.addGlobal(PointerType, semir::GlobalId(Id));
        return Module.Values.add(semir::ValueKind::Constant, PointerType,
                                 Constant.getRawEncoding());
      }
      auto Function = FunctionNames.find(Name);
      if (Function != FunctionNames.end()) {
        uint32_t Id = Function->second.getRawEncoding();
        semir::TypeId PointerType =
            Type.isValid() ? Type : Module.Types.addPointer(0);
        semir::ConstantId Constant =
            Module.Constants.addFunction(PointerType, semir::FunctionId(Id));
        return Module.Values.add(semir::ValueKind::Constant, PointerType,
                                 Constant.getRawEncoding());
      }
      error(DiagnosticID::err_unknown_symbol, Location, {Name.str()});
    }
    return {};
  };
  auto TrailingFlags = [&](size_t Index) -> uint16_t {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::Integer)
      return 0;
    return static_cast<uint16_t>(procInt(Args[Index]));
  };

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
      if (!Require(Unary ? 2 : 3) || !IsInsertPointArg(0)) {
        reportBuilderError(Location,
                           {("'" + Operation.Name +
                             "' expects an insertion point and operands")
                                .str()});
        return Result;
      }
      uint32_t Point = InsertPointArg(0);
      semir::ValueId Lhs = ValueArg(1);
      llvm::SmallVector<semir::ValueId, 2> Operands{Lhs};
      size_t Next = 2;
      if (!Unary) {
        Operands.push_back(ValueArg(2));
        Next = 3;
      }
      uint16_t Flags = TrailingFlags(Next);
      semir::TypeId Type = Module.Values.get(Lhs).Type;
      return emitProcInstruction(Point, Operation.Op, Type, Operands, Location,
                                 Flags, 0, 0, 0, 0, 0, 0, 0, 0);
    }
  }

  if (Callee == "@pllvm.icmp" || Callee == "@pllvm.fcmp") {
    if (!Require(3) || !IsInsertPointArg(0)) {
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
    if (Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Value)
      OperandType = Module.Values.get(ValueArg(3)).Type;
    else if (Args[2].ValueKind == ProcValue::Kind::Value)
      OperandType = Module.Values.get(ValueArg(2)).Type;
    semir::ValueId Lhs = Args[2].ValueKind == ProcValue::Kind::Value
                             ? ValueArg(2)
                             : CoerceValue(2, OperandType);
    semir::ValueId Rhs =
        Args.size() > 3
            ? (Args[3].ValueKind == ProcValue::Kind::Value
                   ? ValueArg(3)
                   : CoerceValue(3, Lhs.isValid() ? Module.Values.get(Lhs).Type
                                                  : OperandType))
            : semir::ValueId();
    llvm::SmallVector<semir::ValueId, 2> Operands{Lhs};
    if (Rhs.isValid())
      Operands.push_back(Rhs);
    uint16_t Flags = Args.size() > 4 ? TrailingFlags(4) : 0;
    semir::TypeId ResultType = Module.Types.addInteger(1);
    return emitProcInstruction(
        InsertPointArg(0),
        Callee == "@pllvm.icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
        ResultType, Operands, Location, Flags, 0, Predicate, 0, 0, 0, 0, 0, 0);
  }

  if (Callee == "@pllvm.select") {
    if (!Require(4) || !IsInsertPointArg(0)) {
      reportBuilderError(
          Location,
          {"select expects an insertion point, condition, and two values"});
      return Result;
    }
    semir::ValueId Condition = ValueArg(1);
    semir::ValueId TrueValue = ValueArg(2);
    semir::ValueId FalseValue =
        Args.size() > 3 ? ValueArg(3) : semir::ValueId();
    llvm::SmallVector<semir::ValueId, 3> Operands{Condition, TrueValue};
    if (FalseValue.isValid())
      Operands.push_back(FalseValue);
    uint16_t Flags = TrailingFlags(4);
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Select,
                               Module.Values.get(TrueValue).Type, Operands,
                               Location, Flags);
  }

  if (Callee == "@pllvm.phi") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"phi expects an insertion point, type, and incoming pairs"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    for (size_t Index = 2; Index + 1 < Args.size(); Index += 2) {
      Operands.push_back(ValueArg(Index));
      Operands.push_back(ValueArg(Index + 1));
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Phi,
                               TypeArg(1), Operands, Location);
  }

  if (Callee == "@pllvm.ret") {
    if (!Require(1) || !IsInsertPointArg(0)) {
      reportBuilderError(Location, {"ret expects an insertion point"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 1> Operands;
    if (Args.size() > 1) {
      semir::TypeId ReturnType;
      semir::FunctionId Parent = Module.Blocks.get(BlockArg(0)).Parent;
      if (Parent.isValid()) {
        semir::TypeId FunctionType =
            Module.Functions[Parent.getRawEncoding()].Type;
        if (FunctionType.isValid() &&
            Module.Types.get(FunctionType).Kind == semir::TypeKind::Function)
          ReturnType = semir::TypeId(Module.Types.get(FunctionType).Data0);
      }
      semir::ValueId Operand = CoerceValue(1, ReturnType);
      if (Operand.isValid())
        Operands.push_back(Operand);
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Ret,
                               Module.VoidType, Operands, Location);
  }

  if (Callee == "@pllvm.br") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(Location,
                         {"br expects an insertion point and a target block"});
      return Result;
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Br,
                               Module.VoidType, {ValueArg(1)}, Location);
  }

  if (Callee == "@pllvm.cond_br") {
    if (!Require(4) || !IsInsertPointArg(0) ||
        Args[2].ValueKind != ProcValue::Kind::Block ||
        Args[3].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(
          Location,
          {"cond_br expects an insertion point, condition, and two target "
           "blocks"});
      return Result;
    }
    semir::TypeId ConditionType = Module.Types.addInteger(1);
    semir::ValueId Condition = CoerceValue(1, ConditionType);
    if (!Condition.isValid()) {
      reportBuilderError(Location, {"cond_br condition is not a value"});
      return Result;
    }
    return emitProcInstruction(
        InsertPointArg(0), semir::Opcode::Br, Module.VoidType,
        {Condition, ValueArg(2), ValueArg(3)}, Location, 0, 0, 0, 1);
  }

  if (Callee == "@pllvm.switch") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value ||
        Args[2].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(
          Location,
          {"switch expects an insertion point, condition, default block, and "
           "cases"});
      return Result;
    }
    semir::ValueId Condition =
        Args[1].ValueKind == ProcValue::Kind::Value
            ? ValueArg(1)
            : CoerceValue(
                  1, Module.Types.addInteger(Args[1].Integer.getBitWidth()));
    llvm::SmallVector<semir::ValueId, 6> Operands{Condition, ValueArg(2)};
    uint32_t CaseCount = 0;
    for (size_t Index = 3; Index + 1 < Args.size(); Index += 2) {
      Operands.push_back(ValueArg(Index));
      Operands.push_back(ValueArg(Index + 1));
      ++CaseCount;
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Switch,
                               Module.VoidType, Operands, Location, 0, 0, 0,
                               CaseCount);
  }

  if (Callee == "@pllvm.indirectbr") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location,
          {"indirectbr expects an insertion point, address, and targets"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands{ValueArg(1)};
    for (size_t Index = 2; Index < Args.size(); ++Index)
      Operands.push_back(ValueArg(Index));
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::IndirectBr,
                               Module.VoidType, Operands, Location);
  }

  if (Callee == "@pllvm.unreachable") {
    if (!Require(1) || !IsInsertPointArg(0))
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Unreachable,
                               Module.VoidType, {}, Location);
  }

  if (Callee == "@pllvm.alloca") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"alloca expects an insertion point and an allocated type"});
      return Result;
    }
    semir::TypeId Allocated = TypeArg(1);
    unsigned AddressSpace =
        Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Integer
            ? static_cast<unsigned>(procInt(Args[3]))
            : 0;
    semir::TypeId PointerType = Module.Types.addPointer(AddressSpace);
    llvm::SmallVector<semir::ValueId, 1> Operands;
    if (Args.size() > 2 && Args[2].ValueKind == ProcValue::Kind::Value)
      Operands.push_back(ValueArg(2));
    uint16_t Flags = Args.size() > 4 ? TrailingFlags(4) : 0;
    uint32_t Alignment =
        Args.size() > 5 ? static_cast<uint32_t>(procInt(Args[5])) : 0;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Alloca,
                               PointerType, Operands, Location, Flags,
                               Alignment, 0, Allocated.getRawEncoding());
  }

  if (Callee == "@pllvm.load") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"load expects an insertion point, loaded type, and pointer"});
      return Result;
    }
    uint16_t Flags = Args.size() > 3 ? TrailingFlags(3) : 0;
    uint32_t Alignment =
        Args.size() > 4 ? static_cast<uint32_t>(procInt(Args[4])) : 0;
    uint16_t Ordering =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 7;
    uint32_t Scope = Args.size() > 6 ? static_cast<uint32_t>(procInt(Args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId Pointer = Args[2].ValueKind == ProcValue::Kind::Value
                                 ? ValueArg(2)
                                 : CoerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Load,
                               TypeArg(1), {Pointer}, Location, Flags,
                               Alignment, Ordering, 0, Scope);
  }

  if (Callee == "@pllvm.store") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location, {"store expects an insertion point, value, and pointer"});
      return Result;
    }
    uint16_t Flags = Args.size() > 3 ? TrailingFlags(3) : 0;
    uint32_t Alignment =
        Args.size() > 4 ? static_cast<uint32_t>(procInt(Args[4])) : 0;
    uint16_t Ordering =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 7;
    uint32_t Scope = Args.size() > 6 ? static_cast<uint32_t>(procInt(Args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId Pointer = Args[2].ValueKind == ProcValue::Kind::Value
                                 ? ValueArg(2)
                                 : CoerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Store,
                               Module.VoidType, {ValueArg(1), Pointer},
                               Location, Flags, Alignment, Ordering, 0, Scope);
  }

  if (Callee == "@pllvm.getelementptr" || Callee == "@pllvm.gep") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type ||
        Args[2].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location,
          {"gep expects an insertion point, source type, pointer, and "
           "indices"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands{ValueArg(2)};
    size_t Index = 3;
    for (; Index < Args.size(); ++Index) {
      if (Args[Index].ValueKind != ProcValue::Kind::Value)
        break;
      Operands.push_back(ValueArg(Index));
    }
    uint16_t Flags = TrailingFlags(Index);
    semir::TypeId Source = TypeArg(1);
    semir::TypeId ResultType = Module.Types.addPointer(0);
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::GetElementPtr,
                               ResultType, Operands, Location, Flags, 0, 0,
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
      if (!Require(3) || !IsInsertPointArg(0) ||
          Args[1].ValueKind != ProcValue::Kind::Value ||
          Args[2].ValueKind != ProcValue::Kind::Type) {
        reportBuilderError(
            Location, {("'" + Cast.Name +
                        "' expects an insertion point, value, and target type")
                           .str()});
        return Result;
      }
      return emitProcInstruction(InsertPointArg(0), Cast.Op, TypeArg(2),
                                 {ValueArg(1)}, Location);
    }
  }

  if (Callee == "@pllvm.call" || Callee == "@pllvm.invoke" ||
      Callee == "@pllvm.callbr") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value ||
        Args[2].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"call expects an insertion point, callee, and return type"});
      return Result;
    }
    semir::ValueId CalleeValue = ValueArg(1);
    semir::TypeId ReturnType = TypeArg(2);
    llvm::SmallVector<semir::ValueId, 4> Operands{CalleeValue};
    size_t Index = 3;
    for (; Index < Args.size(); ++Index) {
      if (Args[Index].ValueKind != ProcValue::Kind::Value)
        break;
      Operands.push_back(ValueArg(Index));
    }
    uint32_t ArgumentCount = static_cast<uint32_t>(Operands.size() - 1);
    llvm::SmallVector<semir::TypeId, 0> ParameterTypes;
    for (size_t I = 1; I < Operands.size(); ++I)
      ParameterTypes.push_back(Module.Values.get(Operands[I]).Type);
    semir::TypeId FunctionType =
        Module.Types.addFunction(ReturnType, ParameterTypes, false);
    validateTypePosition(ReturnType, TypePosition::Return, Location);
    for (semir::TypeId Parameter : ParameterTypes)
      validateTypePosition(Parameter, TypePosition::Parameter, Location);
    uint16_t Flags = Args.size() > Index ? TrailingFlags(Index) : 0;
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
          Operands.push_back(ValueArg(Index));
        ++Index;
      }
    }
    return emitProcInstruction(
        InsertPointArg(0), Opcode, ReturnType, Operands, Location, Flags, 0, 0,
        FunctionType.getRawEncoding(), ArgumentCount, 0, 0, CallingConv, 0);
  }

  if (Callee == "@pllvm.freeze") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value)
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Freeze,
                               Module.Values.get(ValueArg(1)).Type,
                               {ValueArg(1)}, Location);
  }

  if (Callee == "@pllvm.extractvalue" || Callee == "@pllvm.insertvalue" ||
      Callee == "@pllvm.extractelement" || Callee == "@pllvm.insertelement" ||
      Callee == "@pllvm.shufflevector") {
    bool Insert =
        Callee == "@pllvm.insertvalue" || Callee == "@pllvm.insertelement";
    bool Shuffle = Callee == "@pllvm.shufflevector";
    size_t Needed = Shuffle ? 4 : (Insert ? 3 : 2);
    if (!Require(Needed) || !IsInsertPointArg(0))
      return Result;
    llvm::SmallVector<semir::ValueId, 4> Operands;
    size_t Index = 1;
    if (Callee == "@pllvm.extractvalue" || Callee == "@pllvm.insertvalue") {
      Operands.push_back(ValueArg(Index++));
      if (Insert)
        Operands.push_back(ValueArg(Index++));
      llvm::SmallVector<unsigned, 0> Indices;
      while (Index < Args.size() &&
             Args[Index].ValueKind == ProcValue::Kind::Integer) {
        Indices.push_back(static_cast<unsigned>(procInt(Args[Index])));
        ++Index;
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
      ProcValue Emitted = emitProcInstruction(InsertPointArg(0),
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
    Operands.push_back(ValueArg(Index++));
    if (Shuffle) {
      Operands.push_back(ValueArg(Index++));
      Operands.push_back(ValueArg(Index++));
      semir::TypeId First = Module.Values.get(Operands[0]).Type;
      semir::TypeId Mask = Module.Values.get(Operands[2]).Type;
      semir::TypeId Element(Module.Types.get(First).Data0);
      semir::TypeId ResultType =
          Module.Types.addVector(Element, Module.Types.get(Mask).Data1, false);
      return emitProcInstruction(InsertPointArg(0),
                                 semir::Opcode::ShuffleVector, ResultType,
                                 Operands, Location);
    }
    Operands.push_back(ValueArg(Index++));
    if (Insert)
      Operands.push_back(ValueArg(Index++));
    semir::TypeId VectorType = Module.Values.get(Operands[0]).Type;
    semir::TypeId ResultType =
        Insert ? VectorType
        : Module.Types.get(VectorType).Kind == semir::TypeKind::Vector
            ? semir::TypeId(Module.Types.get(VectorType).Data0)
            : VectorType;
    return emitProcInstruction(InsertPointArg(0),
                               Insert ? semir::Opcode::InsertElement
                                      : semir::Opcode::ExtractElement,
                               ResultType, Operands, Location);
  }

  if (Callee == "@pllvm.va_arg") {
    if (!Require(2) || !IsInsertPointArg(0))
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::VAArg,
                               TypeArg(2), {ValueArg(1)}, Location);
  }

  if (Callee == "@pllvm.resume") {
    if (!Require(2) || !IsInsertPointArg(0))
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Resume,
                               Module.VoidType, {ValueArg(1)}, Location);
  }
  if (InstructionIntrinsic)
    Args.erase(Args.begin());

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
    if (!Require(1))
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
    if (!Require(1))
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
    if (!Require(1))
      return Result;
    llvm::StringRef Name = SymbolText(0);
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
    if (!Require(1))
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
    if (!Require(2))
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
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Value)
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
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Value)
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
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Value) {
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
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Block) {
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
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Global) {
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
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Function) {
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
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Value ||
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
  if (Callee == "@pllvm.void_type" || Callee == "@pllvm.label_type" ||
      Callee == "@pllvm.token_type" || Callee == "@pllvm.metadata_type" ||
      Callee == "@pllvm.x86_amx_type") {
    if (Callee == "@pllvm.void_type")
      return toHandle(Module.VoidType);
    if (Callee == "@pllvm.label_type")
      return toHandle(Module.LabelType);
    if (Callee == "@pllvm.token_type")
      return toHandle(Module.TokenType);
    if (Callee == "@pllvm.metadata_type")
      return toHandle(Module.MetadataType);
    return toHandle(Module.Types.addX86AMX());
  }
  if (Callee == "@pllvm.byte_type") {
    if (!Require(1))
      return Result;
    return toHandle(
        Module.Types.addByte(static_cast<unsigned>(procInt(Args[0]))));
  }
  if (Callee == "@pllvm.target_ext_type") {
    if (!Require(1))
      return Result;
    llvm::SmallVector<semir::TypeId, 0> Types;
    llvm::SmallVector<uint32_t, 0> Integers;
    if (Args.size() > 1 && Args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[1].Elements)
        Types.push_back(semir::TypeId(static_cast<uint32_t>(Id)));
    if (Args.size() > 2 && Args[2].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[2].Elements)
        Integers.push_back(static_cast<uint32_t>(Id));
    return toHandle(Module.Types.addTargetExt(Module.Names.add(SymbolText(0)),
                                              Types, Integers));
  }
  if (Callee == "@pllvm.struct_type_named") {
    if (!Require(3) || Args[0].ValueKind != ProcValue::Kind::List ||
        Args[1].ValueKind != ProcValue::Kind::Integer ||
        Args[2].ValueKind != ProcValue::Kind::String || Args[2].Text.empty())
      return Result;
    semir::NameId Name = Module.Names.add(Args[2].Text);
    semir::TypeId Type = Module.Types.addNamedStruct(Name);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(Type, Module.Names.add(Options.ModulePath));
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      validateTypePosition(Field, TypePosition::StructField, Location);
      Fields.push_back(Field);
    }
    Module.Types.setStructBody(Type, Fields, procInt(Args[1]) != 0);
    if (!NamedTypes.count(Args[2].Text)) {
      NamedTypes[Args[2].Text] = Type;
      Module.ExportedTypes.push_back({Name, Type});
    }
    return toHandle(Type);
  }
  if (Callee == "@pllvm.struct_type" && Args.size() > 2 &&
      Args[2].ValueKind == ProcValue::Kind::String && !Args[2].Text.empty()) {
    if (!Require(3) || Args[0].ValueKind != ProcValue::Kind::List ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    semir::NameId Name = Module.Names.add(Args[2].Text);
    semir::TypeId Type = Module.Types.addNamedStruct(Name);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(Type, Module.Names.add(Options.ModulePath));
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      validateTypePosition(Field, TypePosition::StructField, Location);
      Fields.push_back(Field);
    }
    Module.Types.setStructBody(Type, Fields, procInt(Args[1]) != 0);
    return toHandle(Type);
  }
  if (Callee == "@pllvm.add_module_flag") {
    if (Require(3) && Args[0].ValueKind == ProcValue::Kind::Metadata &&
        Args[2].ValueKind == ProcValue::Kind::Integer) {
      semir::Module::ModuleFlag Flag;
      Flag.Name = Module.Names.add(SymbolText(1));
      Flag.Behavior = static_cast<uint32_t>(procInt(Args[2]));
      Flag.Metadata = semir::MetadataId(static_cast<uint32_t>(Args[0].ID));
      Module.ModuleFlags.push_back(Flag);
    }
    return Result;
  }
  if (Callee == "@pllvm.metadata_kind" ||
      Callee == "@pllvm.metadata_operand_count" ||
      Callee == "@pllvm.metadata_operand" ||
      Callee == "@pllvm.metadata_string_value" ||
      Callee == "@pllvm.metadata_int_value") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Metadata)
      return Result;
    const semir::Metadata &Node = Module.Metadata.get(
        semir::MetadataId(static_cast<uint32_t>(Args[0].ID)));
    if (Callee == "@pllvm.metadata_kind") {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, static_cast<uint32_t>(Node.Kind));
    } else if (Callee == "@pllvm.metadata_operand_count") {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, Node.Operands.size());
    } else if (Callee == "@pllvm.metadata_operand") {
      if (Require(2) && procInt(Args[1]) < Node.Operands.size()) {
        Result.ValueKind = ProcValue::Kind::Metadata;
        Result.ID = Node.Operands[procInt(Args[1])].getRawEncoding();
      }
    } else if (Callee == "@pllvm.metadata_string_value") {
      Result.ValueKind = ProcValue::Kind::String;
      Result.Text = Module.Names.get(Node.Name).str();
    } else {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = Node.IntValue.zextOrTrunc(64);
    }
    return Result;
  }
  if (Callee == "@pllvm.metadata_int_width") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Integer;
    unsigned Width =
        Args.empty() ? 32 : static_cast<unsigned>(procInt(Args[0]));
    Node.Data0 = Width;
    uint64_t Value = Args.size() > 1 ? procInt(Args[1]) : 0;
    Node.IntValue = llvm::APInt(64, Value).zextOrTrunc(Width);
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_distinct_node") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::DistinctNode;
    if (!Args.empty() && Args[0].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[0].Elements)
        Node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(Id)));
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_float") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Float;
    Node.Data0 = static_cast<uint32_t>(semir::FloatKind::Double);
    if (!Args.empty() && Args[0].ValueKind == ProcValue::Kind::Float)
      Node.IntValue = Args[0].Float.bitcastToAPInt();
    else
      Node.IntValue = llvm::APInt(64, 0);
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_null") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Null;
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_global") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Global;
    Node.Name = Module.Names.add(SymbolText(0));
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.named_metadata") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Named;
    Node.Name = Module.Names.add(SymbolText(0));
    if (Args.size() > 1 && Args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[1].Elements) {
        semir::MetadataId Operand(static_cast<uint32_t>(Id));
        if (!isMetadataNodeKind(Module.Metadata.get(Operand).Kind)) {
          reportBuilderError(
              Location, {"named metadata operand must be a metadata node"});
          return Result;
        }
        Node.Operands.push_back(Operand);
      }
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.instruction") {
    if (!Require(4) || !IsInsertPointArg(0) ||
        Args[3].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"instruction expects an opcode, operands, and result type"});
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
        InsertPointArg(0), Opcode, TypeArg(3), Operands, Location, Flags,
        Alignment, Predicate, Extra0, Extra1, Extra2, 0, 0, FastMath);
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

  reportBuilderError(Location,
                     {"unknown builder intrinsic '" + Callee.str() + "'"});
  return Result;
}

} // namespace pllvm
