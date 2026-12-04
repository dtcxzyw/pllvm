// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

semir::AttributeId Sema::Impl::importAttribute(
    const semir::Module &Source, semir::AttributeId Id,
    llvm::DenseMap<uint32_t, semir::TypeId> &TypeCache) {
  const semir::Attribute &Attribute = Source.Attributes.get(Id);
  semir::Attribute Copy;
  Copy.Kind = Attribute.Kind;
  Copy.Name = Module.Names.add(Source.Names.get(Attribute.Name));
  Copy.Value = Attribute.Value;
  if (Attribute.Type.isValid())
    Copy.Type = importType(Source, Attribute.Type, TypeCache);
  Copy.Values = Attribute.Values;
  for (semir::TypeId Type : Attribute.Types)
    Copy.Types.push_back(importType(Source, Type, TypeCache));
  Copy.Data0 = Attribute.Data0;
  Copy.Data1 = Attribute.Data1;
  if (Attribute.Text.isValid())
    Copy.Text = Module.Names.add(Source.Names.get(Attribute.Text));
  return Module.Attributes.add(Copy);
}

semir::TypeId
Sema::Impl::importType(const semir::Module &Source, semir::TypeId Type,
                       llvm::DenseMap<uint32_t, semir::TypeId> &Cache) {
  auto Cached = Cache.find(Type.getRawEncoding());
  if (Cached != Cache.end())
    return Cached->second;
  const semir::Type &Record = Source.Types.get(Type);
  semir::TypeId Result;
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    Result = Module.VoidType;
    break;
  case semir::TypeKind::Integer:
    Result = Module.Types.addInteger(Record.Data0);
    break;
  case semir::TypeKind::Byte:
    Result = Module.Types.addByte(Record.Data0);
    break;
  case semir::TypeKind::X86AMX:
    Result = Module.Types.addX86AMX();
    break;
  case semir::TypeKind::Float:
    Result = Module.Types.addFloat(static_cast<semir::FloatKind>(Record.Data0));
    break;
  case semir::TypeKind::Pointer:
    Result = Module.Types.addPointer(Record.Data1);
    break;
  case semir::TypeKind::Array:
    Result = Module.Types.addArray(
        importType(Source, semir::TypeId(Record.Data0), Cache), Record.Data1);
    break;
  case semir::TypeKind::Vector:
    Result = Module.Types.addVector(
        importType(Source, semir::TypeId(Record.Data0), Cache), Record.Data1,
        (Record.Flags & 1) != 0);
    break;
  case semir::TypeKind::Struct: {
    llvm::StringRef Name = Source.Names.get(semir::NameId(Record.Data2));
    if (!Name.empty()) {
      auto Existing = NamedTypes.find(Name);
      if (Existing != NamedTypes.end()) {
        Result = Existing->second;
        break;
      }
      Result = Module.Types.addNamedStruct(Module.Names.add(Name));
      semir::NameId SourceModule = Source.Types.getStructModule(Type);
      llvm::StringRef ModuleName = SourceModule.isValid()
                                       ? Source.Names.get(SourceModule)
                                       : llvm::StringRef(Source.ModulePath);
      if (!ModuleName.empty())
        Module.Types.setStructModule(Result, Module.Names.add(ModuleName));
      Cache[Type.getRawEncoding()] = Result;
      llvm::SmallVector<semir::TypeId, 0> Fields;
      for (semir::TypeId Field :
           Source.Types.getTypeList(Record.Data0, Record.Data1))
        Fields.push_back(importType(Source, Field, Cache));
      llvm::SmallVector<semir::NameId, 0> FieldNames;
      for (semir::NameId Field : Source.Types.getStructFieldNames(Type))
        FieldNames.push_back(Field.isValid()
                                 ? Module.Names.add(Source.Names.get(Field))
                                 : semir::NameId());
      Module.Types.setStructBody(Result, Fields, (Record.Flags & 1) != 0,
                                 FieldNames);
      Module.Types.setStructOpaque(Result, (Record.Flags & 2) != 0);
      return Result;
    }
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (semir::TypeId Field :
         Source.Types.getTypeList(Record.Data0, Record.Data1))
      Fields.push_back(importType(Source, Field, Cache));
    Result = Module.Types.addStruct(Fields, (Record.Flags & 1) != 0,
                                    semir::NameId());
    break;
  }
  case semir::TypeKind::Function: {
    llvm::SmallVector<semir::TypeId, 0> Params;
    for (semir::TypeId Param :
         Source.Types.getTypeList(Record.Data1, Record.Data2))
      Params.push_back(importType(Source, Param, Cache));
    Result = Module.Types.addFunction(
        importType(Source, semir::TypeId(Record.Data0), Cache), Params,
        (Record.Flags & 1) != 0);
    break;
  }
  case semir::TypeKind::Label:
    Result = Module.LabelType;
    break;
  case semir::TypeKind::Token:
    Result = Module.TokenType;
    break;
  case semir::TypeKind::Metadata:
    Result = Module.MetadataType;
    break;
  case semir::TypeKind::TargetExt: {
    llvm::SmallVector<semir::TypeId, 0> Parameters;
    for (semir::TypeId Parameter :
         Source.Types.getTypeList(Record.Data1, Record.Data2))
      Parameters.push_back(importType(Source, Parameter, Cache));
    llvm::SmallVector<uint32_t, 0> Integers;
    for (uint32_t Value : Source.Types.getTargetExtIntegers(Type))
      Integers.push_back(Value);
    Result = Module.Types.addTargetExt(
        Module.Names.add(Source.Names.get(semir::NameId(Record.Data0))),
        Parameters, Integers);
    break;
  }
  }
  Cache[Type.getRawEncoding()] = Result;
  return Result;
}

semir::ConstantId
Sema::Impl::importConstant(const semir::Module &Source,
                           semir::ConstantId Constant,
                           llvm::DenseMap<uint32_t, semir::ConstantId> &Cache,
                           llvm::DenseMap<uint32_t, semir::TypeId> &TypeCache) {
  if (!Constant.isValid())
    return {};
  auto Cached = Cache.find(Constant.getRawEncoding());
  if (Cached != Cache.end())
    return Cached->second;
  const semir::Constant &Record = Source.Constants.get(Constant);
  semir::TypeId Type = importType(Source, Record.Type, TypeCache);
  semir::ConstantId Result;
  switch (Record.Kind) {
  case semir::ConstantKind::Integer:
    Result = Module.Constants.addInteger(Type,
                                         Source.Constants.getInteger(Constant));
    break;
  case semir::ConstantKind::Float:
    Result =
        Module.Constants.addFloat(Type, Source.Constants.getFloat(Constant));
    break;
  case semir::ConstantKind::Null:
  case semir::ConstantKind::Zero:
  case semir::ConstantKind::Undef:
  case semir::ConstantKind::Poison:
  case semir::ConstantKind::TokenNone:
    Result = Module.Constants.addSimple(Record.Kind, Type);
    break;
  case semir::ConstantKind::String:
    Result =
        Module.Constants.addString(Type, Source.Constants.getString(Constant));
    break;
  case semir::ConstantKind::List:
  case semir::ConstantKind::Splat:
  case semir::ConstantKind::Array:
  case semir::ConstantKind::Struct:
  case semir::ConstantKind::Vector: {
    llvm::SmallVector<semir::ConstantId, 0> Elements;
    for (semir::ConstantId Element : Source.Constants.getElements(Constant))
      Elements.push_back(importConstant(Source, Element, Cache, TypeCache));
    Result = Module.Constants.addAggregate(Record.Kind, Type, Elements);
    break;
  }
  case semir::ConstantKind::Global: {
    const semir::Global &Global = Source.Globals[Record.Data0];
    auto Found = GlobalNames.find(Source.Names.get(Global.Name));
    if (Found == GlobalNames.end()) {
      Result = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      break;
    }
    Result = Module.Constants.addGlobal(Type, Found->second);
    break;
  }
  case semir::ConstantKind::Function: {
    const semir::Function &Function = Source.Functions[Record.Data0];
    auto Found = FunctionNames.find(Source.Names.get(Function.Name));
    if (Found == FunctionNames.end()) {
      Result = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      break;
    }
    Result = Module.Constants.addFunction(Type, Found->second);
    break;
  }
  case semir::ConstantKind::Alias:
  case semir::ConstantKind::BlockAddress:
    Result = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    break;
  case semir::ConstantKind::InlineAsm:
    Result = Module.Constants.addInlineAsm(
        Type, Source.Constants.getString(Constant),
        Source.Constants.getInlineAsmConstraints(Constant), Record.Data2);
    break;
  case semir::ConstantKind::Expr: {
    llvm::SmallVector<semir::ConstantId, 0> Operands;
    for (semir::ConstantId Operand : Source.Constants.getElements(Constant))
      Operands.push_back(importConstant(Source, Operand, Cache, TypeCache));
    Result = Module.Constants.addExpr(Type, Record.Data0, Operands);
    Module.Constants.get(Result).Data3 = Record.Data3;
    Module.Constants.get(Result).Data4 = Record.Data4;
    Module.Constants.get(Result).HasRange = Record.HasRange;
    Module.Constants.get(Result).RangeStart = Record.RangeStart;
    Module.Constants.get(Result).RangeEnd = Record.RangeEnd;
    break;
  }
  }
  Cache[Constant.getRawEncoding()] = Result;
  return Result;
}

void Sema::Impl::importDeclarations() {
  llvm::StringMap<std::pair<semir::FunctionId, std::string>> ImportedFunctions;
  llvm::StringMap<std::pair<semir::GlobalId, std::string>> ImportedGlobals;
  for (ImportedModule &Import : Options.ImportedModules) {
    if (!Import.Module)
      continue;
    llvm::DenseMap<uint32_t, semir::TypeId> TypeCache;
    llvm::DenseMap<uint32_t, semir::ConstantId> ConstantCache;
    const semir::Module &Source = *Import.Module;
    llvm::StringSet<> InlineNames;
    for (const semir::Module::InlineFunction &Inline : Source.InlineFunctions)
      InlineNames.insert(Source.Names.get(Inline.Name));
    auto ImportAttribute = [&](semir::AttributeId Id) {
      return importAttribute(Source, Id, TypeCache);
    };
    llvm::StringSet<> SelectedNames;
    auto ReportCollision = [&](llvm::StringRef Name) {
      Diagnostics.report(DiagnosticID::err_import_collision, Import.Location,
                         {Name.str()});
    };

    auto ExposeName = [&](llvm::StringRef SourceName) -> std::string {
      for (const auto &Selected : Import.Selected)
        if (Selected.first == SourceName)
          return Selected.second.empty() ? Selected.first : Selected.second;
      return Import.Selected.empty() ? SourceName.str() : std::string();
    };
    auto RegisterType = [&](llvm::StringRef Key, semir::TypeId Type) {
      if (Key.empty())
        return;
      if (NamedTypes.count(Key)) {
        if (NamedTypes.lookup(Key) != Type)
          ReportCollision(Key);
        return;
      }
      NamedTypes.try_emplace(Key, Type);
    };
    auto RegisterConstant = [&](llvm::StringRef Key, ConstValue Value) {
      if (Key.empty())
        return;
      auto Existing = ConstValues.find(Key);
      if (Existing != ConstValues.end()) {
        if (Existing->second.Value != Value.Value)
          ReportCollision(Key);
        return;
      }
      ConstValues.try_emplace(Key, Value);
    };
    for (const semir::ExportedType &Exported : Source.ExportedTypes) {
      llvm::StringRef SourceName = Source.Names.get(Exported.Name);
      std::string Name = ExposeName(SourceName);
      if (Name.empty())
        continue;
      if (!Import.Selected.empty()) {
        SelectedNames.insert(SourceName);
        ImportedSymbols.insert(Name);
      }
      semir::TypeId Imported = importType(Source, Exported.Type, TypeCache);
      RegisterType(Name, Imported);
      if (Import.Selected.empty())
        Import.ExposedNames.push_back(Name);
      if (!Import.Path.empty())
        RegisterType(Import.Path + "." + SourceName.str(), Imported);
      if (!Import.Alias.empty())
        RegisterType(Import.Alias + "." + SourceName.str(), Imported);
    }
    for (const semir::ExportedConstant &Exported : Source.ExportedConstants) {
      llvm::StringRef SourceName = Source.Names.get(Exported.Name);
      std::string Name = ExposeName(SourceName);
      if (Name.empty())
        continue;
      if (!Import.Selected.empty()) {
        SelectedNames.insert(SourceName);
        ImportedSymbols.insert(Name);
      }
      ConstValue Value{
          importType(Source, Exported.Type, TypeCache),
          importConstant(Source, Exported.Value, ConstantCache, TypeCache)};
      RegisterConstant(Name, Value);
      if (Import.Selected.empty())
        Import.ExposedNames.push_back(Name);
      if (!Import.Path.empty())
        RegisterConstant(Import.Path + "." + SourceName.str(), Value);
      if (!Import.Alias.empty())
        RegisterConstant(Import.Alias + "." + SourceName.str(), Value);
    }

    auto RegisterFunction = [&](llvm::StringRef SourceName,
                                llvm::StringRef LocalName,
                                semir::FunctionId Id) {
      auto Add = [&](llvm::StringRef Key) {
        if (Key.empty())
          return;
        auto Existing = FunctionNames.find(Key);
        if (Existing != FunctionNames.end()) {
          if (Existing->second != Id)
            ReportCollision(Key);
          return;
        }
        FunctionNames.try_emplace(Key, Id);
        ImportedSymbols.insert(Key);
        if (Import.Selected.empty() && Key == LocalName)
          Import.ExposedNames.push_back(Key.str());
      };
      Add(LocalName);
      if (!Import.Path.empty())
        Add(Import.Path + "." + SourceName.str());
      if (!Import.Alias.empty())
        Add(Import.Alias + "." + SourceName.str());
    };
    auto RegisterGlobal = [&](llvm::StringRef SourceName,
                              llvm::StringRef LocalName, semir::GlobalId Id) {
      auto Add = [&](llvm::StringRef Key) {
        if (Key.empty())
          return;
        auto Existing = GlobalNames.find(Key);
        if (Existing != GlobalNames.end()) {
          if (Existing->second != Id)
            ReportCollision(Key);
          return;
        }
        GlobalNames.try_emplace(Key, Id);
        ImportedSymbols.insert(Key);
        if (Import.Selected.empty() && Key == LocalName)
          Import.ExposedNames.push_back(Key.str());
      };
      Add(LocalName);
      if (!Import.Path.empty())
        Add(Import.Path + "." + SourceName.str());
      if (!Import.Alias.empty())
        Add(Import.Alias + "." + SourceName.str());
    };
    for (const semir::Function &Function : Source.Functions) {
      if (Function.IsImported || Function.Link == semir::Linkage::Internal ||
          Function.Link == semir::Linkage::Private)
        continue;
      if (Function.IsDeclaration && !Function.IsExported &&
          !Import.FromInterface)
        continue;
      llvm::StringRef Name = Source.Names.get(Function.Name);
      if (Name.empty())
        continue;
      if (InlineNames.contains(Name)) {
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name)
            SelectedNames.insert(Name);
        continue;
      }
      llvm::StringRef LocalName = Name;
      if (!Import.Selected.empty()) {
        LocalName = {};
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name) {
            LocalName = Selected.second.empty() ? Name : Selected.second;
            SelectedNames.insert(Name);
          }
        if (LocalName.empty())
          continue;
      }
      semir::FunctionId Id;
      auto Existing = ImportedFunctions.find(Name);
      if (Existing != ImportedFunctions.end()) {
        if (Existing->second.second != Import.Path) {
          ReportCollision(Name);
          continue;
        }
        Id = Existing->second.first;
      } else {
        semir::Function Declaration;
        Declaration.Name = Module.Names.add(Name);
        Declaration.Type = importType(Source, Function.Type, TypeCache);
        const semir::Type &ImportedType = Module.Types.get(Declaration.Type);
        llvm::ArrayRef<semir::TypeId> ImportedParams =
            Module.Types.getTypeList(ImportedType.Data1, ImportedType.Data2);
        for (size_t Param = 0; Param != ImportedParams.size(); ++Param) {
          semir::ValueId Value = Module.Values.add(
              semir::ValueKind::Argument, ImportedParams[Param],
              static_cast<uint32_t>(Param));
          Declaration.Params.push_back(Value);
          Declaration.ParamNames.push_back(Module.Names.add(
              Param < Function.ParamNames.size()
                  ? Source.Names.get(Function.ParamNames[Param])
                  : llvm::StringRef()));
        }
        // A definition carried in an interface stays in the defining object.
        // The importing module only needs an external declaration for it.
        Declaration.Link =
            Function.IsDeclaration ? Function.Link : semir::Linkage::External;
        Declaration.Vis = Function.Vis;
        Declaration.DLLStorage = Function.DLLStorage;
        Declaration.CC = Function.CC;
        Declaration.DsoLocal = Function.DsoLocal;
        Declaration.UnnamedAddr = Function.UnnamedAddr;
        Declaration.IsDeclaration = true;
        Declaration.IsExternal = Function.IsDeclaration;
        Declaration.IsImported = true;
        Declaration.AddressSpace = Function.AddressSpace;
        auto ImportName = [&](semir::NameId Name) {
          return Name.isValid() ? Module.Names.add(Source.Names.get(Name))
                                : semir::NameId();
        };
        Declaration.Partition = ImportName(Function.Partition);
        Declaration.Section = ImportName(Function.Section);
        Declaration.Comdat = ImportName(Function.Comdat);
        Declaration.GC = ImportName(Function.GC);
        Declaration.Personality = ImportName(Function.Personality);
        if (Function.TargetCpu.isValid())
          Declaration.TargetCpu =
              Module.Names.add(Source.Names.get(Function.TargetCpu));
        if (Function.TargetFeatures.isValid())
          Declaration.TargetFeatures =
              Module.Names.add(Source.Names.get(Function.TargetFeatures));
        if (Function.TuneCpu.isValid())
          Declaration.TuneCpu =
              Module.Names.add(Source.Names.get(Function.TuneCpu));
        for (semir::AttributeId Attribute : Function.Attributes)
          Declaration.Attributes.push_back(ImportAttribute(Attribute));
        for (semir::AttributeId Attribute : Function.ReturnAttributes)
          Declaration.ReturnAttributes.push_back(ImportAttribute(Attribute));
        Declaration.ParamAttributes.resize(Function.ParamAttributes.size());
        for (size_t Param = 0; Param != Function.ParamAttributes.size();
             ++Param)
          for (semir::AttributeId Attribute : Function.ParamAttributes[Param])
            Declaration.ParamAttributes[Param].push_back(
                ImportAttribute(Attribute));
        Id = semir::FunctionId(static_cast<uint32_t>(Module.Functions.size()));
        Module.Functions.push_back(Declaration);
        ImportedFunctions[Name] = {Id, Import.Path};
      }
      RegisterFunction(Name, LocalName, Id);
    }
    for (const semir::Global &Global : Source.Globals) {
      if (Global.IsImported || Global.Link == semir::Linkage::Internal ||
          Global.Link == semir::Linkage::Private)
        continue;
      if (Global.IsDeclaration && !Global.IsExported && !Import.FromInterface)
        continue;
      llvm::StringRef Name = Source.Names.get(Global.Name);
      if (Name.empty())
        continue;
      llvm::StringRef LocalName = Name;
      if (!Import.Selected.empty()) {
        LocalName = {};
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name) {
            LocalName = Selected.second.empty() ? Name : Selected.second;
            SelectedNames.insert(Name);
          }
        if (LocalName.empty())
          continue;
      }
      semir::GlobalId Id;
      auto Existing = ImportedGlobals.find(Name);
      if (Existing != ImportedGlobals.end()) {
        if (Existing->second.second != Import.Path) {
          ReportCollision(Name);
          continue;
        }
        Id = Existing->second.first;
      } else {
        semir::Global Declaration;
        Declaration.Name = Module.Names.add(Name);
        Declaration.Type = importType(Source, Global.Type, TypeCache);
        Declaration.Link = semir::Linkage::External;
        Declaration.Vis = Global.Vis;
        Declaration.IsConstant = Global.IsConstant;
        Declaration.IsThreadLocal = Global.IsThreadLocal;
        Declaration.TLS = Global.TLS;
        Declaration.DsoLocal = Global.DsoLocal;
        Declaration.UnnamedAddr = Global.UnnamedAddr;
        Declaration.ExternallyInitialized = Global.ExternallyInitialized;
        Declaration.Alignment = Global.Alignment;
        Declaration.AddressSpace = Global.AddressSpace;
        if (Global.Section.isValid())
          Declaration.Section =
              Module.Names.add(Source.Names.get(Global.Section));
        if (Global.Partition.isValid())
          Declaration.Partition =
              Module.Names.add(Source.Names.get(Global.Partition));
        if (Global.Comdat.isValid())
          Declaration.Comdat =
              Module.Names.add(Source.Names.get(Global.Comdat));
        Declaration.IsDeclaration = true;
        Declaration.IsImported = true;
        Id = semir::GlobalId(static_cast<uint32_t>(Module.Globals.size()));
        Module.Globals.push_back(Declaration);
        ImportedGlobals[Name] = {Id, Import.Path};
      }
      RegisterGlobal(Name, LocalName, Id);
    }
    for (const semir::Comdat &Comdat : Source.Comdats) {
      llvm::StringRef Name = Source.Names.get(Comdat.Name);
      bool Exists = false;
      for (const semir::Comdat &Existing : Module.Comdats)
        if (Module.Names.get(Existing.Name) == Name) {
          Exists = true;
          break;
        }
      if (Exists)
        continue;
      Module.Comdats.push_back(
          {Module.Names.add(Name),
           Module.Names.add(Source.Names.get(Comdat.Kind))});
    }
    for (const semir::Alias &Alias : Source.Aliases) {
      if (Alias.IsImported || Alias.Link == semir::Linkage::Internal ||
          Alias.Link == semir::Linkage::Private)
        continue;
      llvm::StringRef Name = Source.Names.get(Alias.Name);
      if (Name.empty())
        continue;
      std::string LocalName = ExposeName(Name);
      if (LocalName.empty())
        continue;
      if (!Import.Selected.empty())
        SelectedNames.insert(Name);
      semir::TypeId Type = importType(Source, Alias.Type, TypeCache);
      auto ImportName = [&](semir::NameId SourceName) {
        return SourceName.isValid()
                   ? Module.Names.add(Source.Names.get(SourceName))
                   : semir::NameId();
      };
      // LLVM aliases must point to a definition, so an imported alias is
      // represented as an external declaration of the aliased symbol. The
      // definition, including the alias, comes from the dependency object.
      if (Module.Types.get(Type).Kind == semir::TypeKind::Function) {
        auto Existing = ImportedFunctions.find(Name);
        if (Existing != ImportedFunctions.end()) {
          if (Existing->second.second != Import.Path)
            ReportCollision(Name);
          else
            RegisterFunction(Name, LocalName, Existing->second.first);
          continue;
        }
        semir::Function Declaration;
        Declaration.Name = Module.Names.add(LocalName);
        Declaration.Type = Type;
        Declaration.Link = semir::Linkage::External;
        Declaration.Vis = Alias.Vis;
        Declaration.DLLStorage = Alias.DLLStorage;
        Declaration.IsDeclaration = true;
        Declaration.IsExternal = true;
        Declaration.IsImported = true;
        Declaration.DsoLocal = Alias.DsoLocal;
        Declaration.UnnamedAddr = Alias.UnnamedAddr;
        Declaration.Partition = ImportName(Alias.Partition);
        semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
        Module.Functions.push_back(std::move(Declaration));
        ImportedFunctions[Name] = {Id, Import.Path};
        RegisterFunction(Name, LocalName, Id);
      } else {
        auto Existing = ImportedGlobals.find(Name);
        if (Existing != ImportedGlobals.end()) {
          if (Existing->second.second != Import.Path)
            ReportCollision(Name);
          else
            RegisterGlobal(Name, LocalName, Existing->second.first);
          continue;
        }
        semir::Global Declaration;
        Declaration.Name = Module.Names.add(LocalName);
        Declaration.Type = Type;
        Declaration.Init =
            Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
        Declaration.Link = semir::Linkage::External;
        Declaration.Vis = Alias.Vis;
        Declaration.DLLStorage = Alias.DLLStorage;
        Declaration.IsDeclaration = true;
        Declaration.IsImported = true;
        Declaration.IsThreadLocal = Alias.IsThreadLocal;
        Declaration.TLS = Alias.TLS;
        Declaration.DsoLocal = Alias.DsoLocal;
        Declaration.UnnamedAddr = Alias.UnnamedAddr;
        Declaration.Partition = ImportName(Alias.Partition);
        semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
        Module.Globals.push_back(std::move(Declaration));
        ImportedGlobals[Name] = {Id, Import.Path};
        RegisterGlobal(Name, LocalName, Id);
      }
    }

    for (const auto &Selected : Import.Selected) {
      if (SelectedNames.contains(Selected.first))
        continue;
      bool IsMeta = false;
      if (Import.Meta) {
        IsMeta = Import.Meta->MetaFunctions.contains(Selected.first) ||
                 Import.Meta->ProcMacros.contains(Selected.first);
      }
      if (!IsMeta && Import.Module) {
        for (const semir::MetaItem &Item : Import.Module->MetaItems) {
          if (Import.Module->Names.get(Item.Name) != Selected.first)
            continue;
          if (Item.Kind == semir::MetaItemKind::Macro ||
              Item.Kind == semir::MetaItemKind::Template ||
              Item.Kind == semir::MetaItemKind::MetaFunction ||
              Item.Kind == semir::MetaItemKind::ProcMacro) {
            IsMeta = true;
            break;
          }
        }
      }
      if (!IsMeta)
        Diagnostics.report(DiagnosticID::err_import_name_not_found,
                           Import.Location, {Import.Path, Selected.first});
    }
  }
}

void Sema::Impl::importInlineDefinitions() {
  for (ImportedModule &Import : Options.ImportedModules) {
    if (!Import.Module || Import.Module->InlineFunctions.empty())
      continue;
    const semir::Module &Source = *Import.Module;
    for (const semir::Module::InlineFunction &Inline : Source.InlineFunctions) {
      llvm::StringRef Name = Source.Names.get(Inline.Name);
      if (Name.empty() || Inline.Text.empty())
        continue;
      std::string LocalName;
      if (Import.Selected.empty()) {
        LocalName = Name.str();
      } else {
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name)
            LocalName =
                Selected.second.empty() ? Selected.first : Selected.second;
        if (LocalName.empty())
          continue;
      }

      FileID File = SourceManagerRef.addBuffer(
          ("<inline>." + Source.ModulePath + "." + Name).str(), Inline.Text);
      TokenizedBuffer Tokens =
          Lexer::tokenize(SourceManagerRef, File, Diagnostics);
      auto ParsedInline = std::make_unique<ParsedFile>(Parser::parseTokens(
          SourceManagerRef, std::move(Tokens), Diagnostics));
      NodeId FunctionNode;
      for (NodeId Node : ParsedInline->Items)
        if (ParsedInline->Tree.getNodeKind(Node) ==
            NodeKind::FunctionDefinition) {
          FunctionNode = Node;
          break;
        }
      if (!FunctionNode.isValid()) {
        Diagnostics.report(DiagnosticID::err_invalid_interface, Import.Location,
                           {Name.str(), "malformed inline function"});
        continue;
      }

      ParsedFile *SavedFile = ActiveFile;
      const semir::Module *SavedModule = ActiveTemplateModule;
      llvm::StringMap<semir::MetadataId> SavedMetadataDefs;

      ActiveFile = ParsedInline.get();
      SavedMetadataDefs.swap(MetadataDefs);
      prepareMetadata();

      ActiveTemplateModule = Import.Module;
      FunctionInfo Info;
      Info.Node = FunctionNode;
      Info.HasBody = true;
      Info.File = ParsedInline.get();
      Info.SourceModule = Import.Module;
      parseFunctionHeader(FunctionNode, Info);
      Info.MetadataDefs = std::move(MetadataDefs);
      MetadataDefs.swap(SavedMetadataDefs);
      ActiveTemplateModule = SavedModule;
      ActiveFile = SavedFile;
      if (!Info.ID.isValid())
        continue;

      // Imported copies live in every module that calls the helper.  The
      // linkonce_odr linkage keeps a single copy after linking, and the body
      // is available in this module for the always inliner.
      semir::Function &Function = Module.Functions[Info.ID.getRawEncoding()];
      Function.Link = semir::Linkage::LinkOnceODR;
      Function.IsDeclaration = false;
      Function.IsExternal = false;
      Function.IsImported = true;
      ImportedSymbols.insert(Name);

      auto RegisterName = [&](llvm::StringRef Key) {
        if (Key.empty())
          return;
        auto Existing = FunctionNames.find(Key);
        if (Existing != FunctionNames.end()) {
          if (Existing->second != Info.ID)
            Diagnostics.report(DiagnosticID::err_import_collision,
                               Import.Location, {Key.str()});
          return;
        }
        FunctionNames.try_emplace(Key, Info.ID);
      };
      RegisterName(LocalName);
      if (!Import.Path.empty())
        RegisterName(Import.Path + "." + Name.str());
      if (!Import.Alias.empty())
        RegisterName(Import.Alias + "." + Name.str());
      if (Import.Selected.empty())
        Import.ExposedNames.push_back(Name.str());

      ImportedFiles.push_back(std::move(ParsedInline));
      FunctionInfos.push_back(std::move(Info));
    }
  }
}

} // namespace pllvm
