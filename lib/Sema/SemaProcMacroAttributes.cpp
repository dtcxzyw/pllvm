// SPDX-License-Identifier: Apache-2.0

#include "SemaProcMacroContext.h"

namespace pllvm {

static bool isValidCallingConvValue(uint64_t Value) {
  switch (static_cast<semir::CallingConv>(Value)) {
  case semir::CallingConv::C:
  case semir::CallingConv::Fast:
  case semir::CallingConv::Cold:
  case semir::CallingConv::GHC:
  case semir::CallingConv::HiPE:
  case semir::CallingConv::AnyReg:
  case semir::CallingConv::PreserveMost:
  case semir::CallingConv::PreserveAll:
  case semir::CallingConv::Swift:
  case semir::CallingConv::CXX_FAST_TLS:
  case semir::CallingConv::Tail:
  case semir::CallingConv::CFGuard:
  case semir::CallingConv::SwiftTail:
  case semir::CallingConv::PreserveNone:
    return true;
  }
  return false;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcDebugCall(ProcMacroContext &Context,
                              llvm::StringRef Callee) {
  auto &Args = Context.Args;
  ProcValue Result;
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
    if (!Args.empty() &&
        (!Context.listElementsAre(0, ProcValue::Kind::DebugMetadata) ||
         !Context.listIdsInRange(0, Module.DebugMetadata.size()))) {
      reportBuilderError(Context.Location,
                         {"debug type list contains an invalid handle"});
      return Result;
    }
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
    if (Args.size() > 8 &&
        (!Context.listElementsAre(8, ProcValue::Kind::DebugMetadata) ||
         !Context.listIdsInRange(8, Module.DebugMetadata.size()))) {
      reportBuilderError(Context.Location,
                         {"debug type list contains an invalid handle"});
      return Result;
    }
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
  return std::nullopt;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcAliasCall(ProcMacroContext &Context,
                              llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.alias" || Callee == "@pllvm.ifunc") {
    size_t Base = Args.size() >= 4 ? 1 : 0;
    if (Args.size() < Base + 3 ||
        (Base != 0 && !Context.requireKind(0, ProcValue::Kind::Module)) ||
        Args[Base].ValueKind != ProcValue::Kind::Symbol ||
        Args[Base + 1].ValueKind != ProcValue::Kind::Type ||
        !Context.typeArg(Base + 1).isValid()) {
      reportBuilderError(Location, {"alias expects a name, type, and target"});
      return Result;
    }
    std::string Name = Args[Base].Text;
    semir::TypeId Type = Context.typeArg(Base + 1);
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
      if (!Args.empty() &&
          (!Context.listElementsAre(0, ProcValue::Kind::Metadata) ||
           !Context.listIdsInRange(0, Module.Metadata.size()))) {
        reportBuilderError(Location,
                           {"metadata node operands are not metadata handles"});
        return Result;
      }
      if (!Args.empty())
        for (uint64_t Id : Args[0].Elements) {
          if (Id >= Module.Metadata.size()) {
            reportBuilderError(Location,
                               {"metadata node operand is not a valid handle"});
            return Result;
          }
          Node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(Id)));
        }
    }
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.attach_metadata") {
    if (!Context.require(3) || Args[1].ValueKind != ProcValue::Kind::String ||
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
  return std::nullopt;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcPropertyCall(ProcMacroContext &Context,
                                 llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.global") {
    if (!Context.require(3) ||
        !Context.requireKind(0, ProcValue::Kind::Module) ||
        Args[1].ValueKind != ProcValue::Kind::Symbol ||
        Args[2].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(Location,
                         {"global expects a module, symbol, and type"});
      return Result;
    }
    if (!Context.typeArg(2).isValid()) {
      reportBuilderError(Location, {"global type is not a valid handle"});
      return Result;
    }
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
      reportBuilderError(Location,
                         {"function property expects a function handle"});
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
    if (Callee == "@pllvm.set_function_calling_conv" &&
        !isValidCallingConvValue(Value)) {
      reportBuilderError(Location, {"calling convention is out of range"});
      return Result;
    }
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
      reportBuilderError(Location, {"global property expects a global handle"});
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
      uint64_t Model = Args.size() > 2 ? procInt(Args[2]) : 0;
      if (Model > static_cast<uint64_t>(semir::TLSModel::LocalExec)) {
        reportBuilderError(Location, {"thread-local model is out of range"});
        return Result;
      }
      Global.IsThreadLocal = Value != 0;
      Global.TLS = static_cast<semir::TLSModel>(Model);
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
    if (Context.require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      Module.Functions[Args[0].ID].Partition =
          Module.Names.add(Context.symbolText(1));
    }
    return Result;
  }
  if (Callee == "@pllvm.set_function_dll_storage") {
    if (!Context.require(2) || !PropertyHandle(0, ProcValue::Kind::Function)) {
      reportBuilderError(Location,
                         {"function property expects a function handle"});
      return Result;
    }
    uint64_t Storage = procInt(Args[1]);
    if (Storage > static_cast<uint64_t>(semir::DLLStorageClass::Export)) {
      reportBuilderError(Location, {"DLL storage class is out of range"});
      return Result;
    }
    Module.Functions[Args[0].ID].DLLStorage =
        static_cast<semir::DLLStorageClass>(Storage);
    return Result;
  }
  if (Callee == "@pllvm.set_function_personality") {
    if (Context.require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].Personality =
          Module.Names.add(Context.symbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_function_gc") {
    if (Context.require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].GC = Module.Names.add(Context.symbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_function_prefix_data" ||
      Callee == "@pllvm.set_function_prologue_data") {
    if (Context.require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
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
    if (Context.require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      uint64_t Alignment = procInt(Args[1]);
      if (!isValidAlignment(Alignment)) {
        error(DiagnosticID::err_invalid_attribute, Location,
              {Callee == "@pllvm.set_function_alignment"
                   ? "alignment must be a non-zero power of two"
                   : "preferred alignment must be a non-zero power of two"});
        return Result;
      }
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Callee == "@pllvm.set_function_alignment")
        Function.Alignment = Alignment;
      else
        Function.PreferredAlignment = Alignment;
    }
    return Result;
  }
  if (Callee == "@pllvm.set_function_target_cpu" ||
      Callee == "@pllvm.set_function_target_features" ||
      Callee == "@pllvm.set_function_tune_cpu") {
    if (Context.require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      semir::Function &Function = Module.Functions[Args[0].ID];
      semir::NameId Name = Module.Names.add(Context.symbolText(1));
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
    if (Context.require(2) && PropertyHandle(0, ProcValue::Kind::Global))
      Module.Globals[Args[0].ID].Partition =
          Module.Names.add(Context.symbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_global_dll_storage") {
    if (!Context.require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    uint64_t Storage = procInt(Args[1]);
    if (Storage > static_cast<uint64_t>(semir::DLLStorageClass::Export)) {
      reportBuilderError(Location, {"DLL storage class is out of range"});
      return Result;
    }
    Module.Globals[Args[0].ID].DLLStorage =
        static_cast<semir::DLLStorageClass>(Storage);
    return Result;
  }
  if (Callee == "@pllvm.set_function_section" ||
      Callee == "@pllvm.set_function_comdat") {
    if (!Context.require(2) || !PropertyHandle(0, ProcValue::Kind::Function)) {
      reportBuilderError(Location,
                         {"function property expects a function handle"});
      return Result;
    }
    semir::NameId Value = Module.Names.add(Context.symbolText(1));
    if (Callee == "@pllvm.set_function_section")
      Module.Functions[Args[0].ID].Section = Value;
    else
      Module.Functions[Args[0].ID].Comdat = Value;
    return Result;
  }
  if (Callee == "@pllvm.set_global_section" ||
      Callee == "@pllvm.set_global_comdat") {
    if (!Context.require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    semir::NameId Value = Module.Names.add(Context.symbolText(1));
    if (Callee == "@pllvm.set_global_section")
      Module.Globals[Args[0].ID].Section = Value;
    else
      Module.Globals[Args[0].ID].Comdat = Value;
    return Result;
  }
  if (Callee == "@pllvm.set_global_externally_initialized") {
    if (!Context.require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    Module.Globals[Args[0].ID].ExternallyInitialized = procInt(Args[1]) != 0;
    return Result;
  }
  if (Callee == "@pllvm.set_global_initializer") {
    if (!Context.require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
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
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Alias ||
        Args[0].ID >= Module.Aliases.size()) {
      reportBuilderError(Location, {"alias property expects an alias handle"});
      return Result;
    }
    semir::Alias &Alias = Module.Aliases[Args[0].ID];
    auto InvalidEnum = [&](uint64_t Value, uint64_t Limit,
                           llvm::StringRef What) {
      if (Value <= Limit)
        return false;
      reportBuilderError(Location, {(What + " is out of range").str()});
      return true;
    };
    if (Callee == "@pllvm.set_alias_linkage") {
      uint64_t Value = procInt(Args[1]);
      if (InvalidEnum(Value, 10, "linkage"))
        return Result;
      Alias.Link = static_cast<semir::Linkage>(Value);
    } else if (Callee == "@pllvm.set_alias_visibility") {
      uint64_t Value = procInt(Args[1]);
      if (InvalidEnum(Value, 2, "visibility"))
        return Result;
      Alias.Vis = static_cast<semir::Visibility>(Value);
    } else if (Callee == "@pllvm.set_alias_dso_local")
      Alias.DsoLocal = procInt(Args[1]) != 0;
    else if (Callee == "@pllvm.set_alias_unnamed_addr") {
      uint64_t Value = procInt(Args[1]);
      if (InvalidEnum(Value, 2, "unnamed address kind"))
        return Result;
      Alias.UnnamedAddr = static_cast<uint8_t>(Value);
    } else if (Callee == "@pllvm.set_alias_partition")
      Alias.Partition = Module.Names.add(Context.symbolText(1));
    else if (Callee == "@pllvm.set_alias_thread_local") {
      Alias.IsThreadLocal = procInt(Args[1]) != 0;
      if (Alias.IsThreadLocal && Args.size() > 2) {
        uint64_t Model = procInt(Args[2]);
        if (InvalidEnum(Model,
                        static_cast<uint64_t>(semir::TLSModel::LocalExec),
                        "thread-local model"))
          return Result;
        Alias.TLS = static_cast<semir::TLSModel>(Model);
      }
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
      Attribute.Name = Module.Names.add(Context.symbolText(0));
    } else if (Callee == "@pllvm.attribute_string") {
      Attribute.Kind = semir::AttributeKind::String;
      Attribute.Name = Module.Names.add(Context.symbolText(0));
      Attribute.Text = Module.Names.add(Context.symbolText(1));
    } else if (Callee == "@pllvm.attribute_int") {
      Attribute.Name = Module.Names.add(Context.symbolText(0));
      uint64_t Number = Args.size() > 1 ? procInt(Args[1]) : 0;
      llvm::StringRef Name = Context.symbolText(0);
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
      Attribute.Name = Module.Names.add(Context.symbolText(0));
      if (Args.size() > 1) {
        if (Args[1].ValueKind != ProcValue::Kind::Type ||
            !Context.typeArg(1).isValid()) {
          reportBuilderError(Location,
                             {"attribute_type expects a valid type handle"});
          return Result;
        }
        Attribute.Type = Context.typeArg(1);
      }
      llvm::StringRef Name = Context.symbolText(0);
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
    Attribute.Text = Module.Names.add(Context.symbolText(0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_initializes") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Initializes;
    Attribute.Text = Module.Names.add(Context.symbolText(0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_denormal") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::DenormalFPEnv;
    Attribute.Name = Module.Names.add(Context.symbolText(0));
    Attribute.Text = Module.Names.add(Context.symbolText(1));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.add_function_attr" ||
      Callee == "@pllvm.add_return_attr" || Callee == "@pllvm.add_param_attr" ||
      Callee == "@pllvm.add_global_attr") {
    bool GlobalTarget = Callee == "@pllvm.add_global_attr";
    if (!Context.require(2) ||
        !Context.requireKind(0, GlobalTarget ? ProcValue::Kind::Global
                                             : ProcValue::Kind::Function) ||
        Args[1].ValueKind != ProcValue::Kind::Attribute) {
      reportBuilderError(
          Location, {"attribute attachment expects a matching entity and an "
                     "attribute handle"});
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
        if (Parameter > Function.Params.size()) {
          reportBuilderError(Location,
                             {"parameter attribute index is out of range"});
          return Result;
        }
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
    if (Context.require(2) && Args[0].ValueKind == ProcValue::Kind::Value &&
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
    if (!Context.require(3) || Args[0].ValueKind != ProcValue::Kind::Value ||
        !Context.listElementsAre(2, ProcValue::Kind::Value) ||
        !Context.listIdsInRange(2, Module.Values.size())) {
      reportBuilderError(Location,
                         {"operand bundle expects a call and value inputs"});
      return Result;
    }
    {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction) {
        llvm::SmallVector<semir::ValueId, 4> Inputs;
        for (uint64_t Id : Args[2].Elements)
          Inputs.push_back(semir::ValueId(static_cast<uint32_t>(Id)));
        Module.Insts.addOperandBundle(semir::InstId(Value.Data),
                                      Module.Names.add(Context.symbolText(1)),
                                      Inputs);
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.function_attr_count" ||
      Callee == "@pllvm.return_attr_count" ||
      Callee == "@pllvm.param_attr_count" ||
      Callee == "@pllvm.global_attr_count") {
    bool GlobalTarget = Callee == "@pllvm.global_attr_count";
    if (!Context.require(1) ||
        !Context.requireKind(0, GlobalTarget ? ProcValue::Kind::Global
                                             : ProcValue::Kind::Function)) {
      reportBuilderError(Location,
                         {"attribute count expects a matching entity handle"});
      return Result;
    }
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
    bool GlobalTarget = Callee == "@pllvm.global_attr";
    if (!Context.require(2) ||
        !Context.requireKind(0, GlobalTarget ? ProcValue::Kind::Global
                                             : ProcValue::Kind::Function)) {
      reportBuilderError(Location,
                         {"attribute query expects a matching entity handle"});
      return Result;
    }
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
  return std::nullopt;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcMetadataCall(ProcMacroContext &Context,
                                 llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.add_module_flag") {
    if (Context.require(3) && Args[0].ValueKind == ProcValue::Kind::Metadata &&
        Args[2].ValueKind == ProcValue::Kind::Integer) {
      semir::Module::ModuleFlag Flag;
      Flag.Name = Module.Names.add(Context.symbolText(1));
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
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Metadata)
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
      if (Context.require(2) && procInt(Args[1]) < Node.Operands.size()) {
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
    if (Width == 0 || Width > (1u << 23)) {
      reportBuilderError(Location, {"metadata integer width is out of range"});
      return Result;
    }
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
    if (!Args.empty() &&
        (!Context.listElementsAre(0, ProcValue::Kind::Metadata) ||
         !Context.listIdsInRange(0, Module.Metadata.size()))) {
      reportBuilderError(Location,
                         {"metadata node operands are not metadata handles"});
      return Result;
    }
    if (!Args.empty())
      for (uint64_t Id : Args[0].Elements) {
        if (Id >= Module.Metadata.size()) {
          reportBuilderError(Location,
                             {"metadata node operand is not a valid handle"});
          return Result;
        }
        Node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(Id)));
      }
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
    Node.Name = Module.Names.add(Context.symbolText(0));
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.named_metadata") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Named;
    Node.Name = Module.Names.add(Context.symbolText(0));
    if (Args.size() > 1 &&
        (!Context.listElementsAre(1, ProcValue::Kind::Metadata) ||
         !Context.listIdsInRange(1, Module.Metadata.size()))) {
      reportBuilderError(Location,
                         {"named metadata operands are not metadata handles"});
      return Result;
    }
    if (Args.size() > 1)
      for (uint64_t Id : Args[1].Elements) {
        if (Id >= Module.Metadata.size()) {
          reportBuilderError(Location,
                             {"named metadata operand is not a valid handle"});
          return Result;
        }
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
  return std::nullopt;
}

} // namespace pllvm
