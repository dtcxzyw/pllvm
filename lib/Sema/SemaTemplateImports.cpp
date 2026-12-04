// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

std::string Sema::Impl::dependencyTemplateKey(llvm::StringRef Name) {
  return ("\x01" + Name).str();
}

bool Sema::Impl::importTemplateDependencyType(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyTypes.count(Name))
    return true;
  for (const semir::ExportedType &Exported :
       ActiveTemplateModule->ExportedTypes) {
    if (ActiveTemplateModule->Names.get(Exported.Name) != Name)
      continue;
    TemplateDependencyTypes[Name] = importType(
        *ActiveTemplateModule, Exported.Type, TemplateTypeImportCache);
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyConstant(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyConstants.count(Name))
    return true;
  for (const semir::ExportedConstant &Exported :
       ActiveTemplateModule->ExportedConstants) {
    if (ActiveTemplateModule->Names.get(Exported.Name) != Name)
      continue;
    TemplateDependencyConstants[Name] =
        importConstant(*ActiveTemplateModule, Exported.Value,
                       TemplateConstantImportCache, TemplateTypeImportCache);
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyFunction(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyFunctions.count(Name))
    return true;
  for (const semir::Function &Function : ActiveTemplateModule->Functions) {
    if (ActiveTemplateModule->Names.get(Function.Name) != Name)
      continue;
    if (Function.Link == semir::Linkage::Internal ||
        Function.Link == semir::Linkage::Private)
      continue;
    const semir::Module &Source = *ActiveTemplateModule;
    semir::Function Declaration;
    Declaration.Name = Module.Names.add(Name);
    Declaration.Type =
        importType(Source, Function.Type, TemplateTypeImportCache);
    Declaration.Link = Function.Link;
    Declaration.Vis = Function.Vis;
    Declaration.DLLStorage = Function.DLLStorage;
    Declaration.CC = Function.CC;
    Declaration.DsoLocal = Function.DsoLocal;
    Declaration.UnnamedAddr = Function.UnnamedAddr;
    Declaration.AddressSpace = Function.AddressSpace;
    Declaration.HasFastMathDefaults = Function.HasFastMathDefaults;
    Declaration.FastMathFlags = Function.FastMathFlags;
    Declaration.MayUnwind = Function.MayUnwind;
    Declaration.NoDefaultAttributes = Function.NoDefaultAttributes;
    Declaration.IsDeclaration = true;
    Declaration.IsExternal = true;
    auto ImportName = [&](semir::NameId Imported) {
      return Imported.isValid() ? Module.Names.add(Source.Names.get(Imported))
                                : semir::NameId();
    };
    Declaration.Partition = ImportName(Function.Partition);
    Declaration.Section = ImportName(Function.Section);
    Declaration.Comdat = ImportName(Function.Comdat);
    Declaration.GC = ImportName(Function.GC);
    Declaration.Personality = ImportName(Function.Personality);
    if (Function.TargetCpu.isValid())
      Declaration.TargetCpu = ImportName(Function.TargetCpu);
    if (Function.TargetFeatures.isValid())
      Declaration.TargetFeatures = ImportName(Function.TargetFeatures);
    if (Function.TuneCpu.isValid())
      Declaration.TuneCpu = ImportName(Function.TuneCpu);
    llvm::DenseMap<uint32_t, semir::TypeId> AttributeTypeCache;
    for (semir::AttributeId Attribute : Function.Attributes)
      Declaration.Attributes.push_back(
          importAttribute(Source, Attribute, AttributeTypeCache));
    for (semir::AttributeId Attribute : Function.ReturnAttributes)
      Declaration.ReturnAttributes.push_back(
          importAttribute(Source, Attribute, AttributeTypeCache));
    const semir::Type &Type = Module.Types.get(Declaration.Type);
    llvm::ArrayRef<semir::TypeId> Parameters =
        Module.Types.getTypeList(Type.Data1, Type.Data2);
    for (size_t Index = 0; Index != Parameters.size(); ++Index) {
      semir::ValueId Value =
          Module.Values.add(semir::ValueKind::Argument, Parameters[Index],
                            static_cast<uint32_t>(Index));
      Declaration.Params.push_back(Value);
      Declaration.ParamNames.push_back(
          Module.Names.add(Index < Function.ParamNames.size()
                               ? Source.Names.get(Function.ParamNames[Index])
                               : llvm::StringRef()));
      llvm::SmallVector<semir::AttributeId, 0> ParamAttributes;
      if (Index < Function.ParamAttributes.size())
        for (semir::AttributeId Attribute : Function.ParamAttributes[Index])
          ParamAttributes.push_back(
              importAttribute(Source, Attribute, AttributeTypeCache));
      Declaration.ParamAttributes.push_back(std::move(ParamAttributes));
    }
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Declaration);
    TemplateDependencyFunctions[Name] = Id;
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyTemplate(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  std::string Key = dependencyTemplateKey(Name);
  if (TemplateDependencyTemplates.count(Key))
    return true;
  for (const semir::MetaItem &Item : ActiveTemplateModule->MetaItems) {
    if (Item.Kind != semir::MetaItemKind::Template ||
        ActiveTemplateModule->Names.get(Item.Name) != Name || Item.Text.empty())
      continue;
    FileID File = SourceManagerRef.addBuffer(
        ("<template>." + ActiveTemplateModule->ModulePath + "." + Name).str(),
        Item.Text);
    TokenizedBuffer Tokens =
        Lexer::tokenize(SourceManagerRef, File, Diagnostics);
    auto Parsed = std::make_unique<ParsedFile>(
        Parser::parseTokens(SourceManagerRef, std::move(Tokens), Diagnostics));
    NodeId TemplateNode;
    for (NodeId Node : Parsed->Items)
      if (Parsed->Tree.getNodeKind(Node) == NodeKind::MetaTemplate) {
        TemplateNode = Node;
        break;
      }
    if (!TemplateNode.isValid())
      return false;
    llvm::StringMap<semir::MetadataId> SavedMetadataDefs;
    SavedMetadataDefs.swap(MetadataDefs);
    ParsedFile *SavedMetadataFile = ActiveFile;
    ActiveFile = Parsed.get();
    prepareMetadata();
    ActiveFile = SavedMetadataFile;
    llvm::StringMap<semir::MetadataId> TemplateMetadata;
    TemplateMetadata.swap(MetadataDefs);
    MetadataDefs.swap(SavedMetadataDefs);
    llvm::StringMap<TemplateDef> SavedTemplates;
    SavedTemplates.swap(Templates);
    ParsedFile *SavedFile = ActiveFile;
    const semir::Module *SavedModule = ActiveTemplateModule;
    ActiveFile = Parsed.get();
    parseTemplateDefinition(TemplateNode);
    ActiveFile = SavedFile;
    ActiveTemplateModule = SavedModule;
    if (Templates.empty()) {
      Templates.swap(SavedTemplates);
      return false;
    }
    TemplateDef Definition = std::move(Templates.begin()->second);
    Templates.swap(SavedTemplates);
    Definition.File = Parsed.get();
    Definition.DefiningModule = ActiveTemplateModule->ModulePath;
    Definition.SourceModule = ActiveTemplateModule;
    Definition.MetadataDefs = std::move(TemplateMetadata);
    Definition.Imported = true;
    ImportedFiles.push_back(std::move(Parsed));
    Templates.try_emplace(Key, std::move(Definition));
    TemplateDependencyTemplates.insert(Key);
    return true;
  }
  return false;
}

} // namespace pllvm
