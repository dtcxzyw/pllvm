// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

Sema::Impl::Impl(SourceManager &SourceManager, ParsedFile &Parsed,
                 DiagnosticEngine &Diagnostics, SemaOptions SemaConfig)
    : SourceManagerRef(SourceManager), Parsed(Parsed), Diagnostics(Diagnostics),
      Options(std::move(SemaConfig)) {
  llvm::StringRef Triple = Options.TargetTriple;
  std::string DefaultTriple;
  if (Triple.empty()) {
    DefaultTriple = llvm::sys::getDefaultTargetTriple();
    Triple = DefaultTriple;
  }
  PointerWidth = llvm::Triple(Triple).isArch64Bit() ? 64 : 32;
  ConfigData.setTarget(Options.TargetTriple);
  ConfigData.setTargetFeatures(Options.TargetFeatures);
  ConfigData.setTargetCPU(Options.TargetCPU);
  for (const std::string &Definition : Options.Config) {
    size_t Equals = Definition.find('=');
    if (Equals == std::string::npos) {
      ConfigData.define(Definition);
      continue;
    }
    llvm::StringRef Name = llvm::StringRef(Definition).take_front(Equals);
    llvm::StringRef Value = llvm::StringRef(Definition).drop_front(Equals + 1);
    if (Name == "feature")
      ConfigData.defineFeature(Value);
    else
      ConfigData.define(Name, Value);
  }
  Module.VoidType = Module.Types.addVoid();
  Module.LabelType = makeSimpleType(semir::TypeKind::Label);
  Module.TokenType = makeSimpleType(semir::TypeKind::Token);
  Module.MetadataType = makeSimpleType(semir::TypeKind::Metadata);
  Module.SourceFilename = Options.SourceFilename;
}

void Sema::Impl::run() {
  validateSourceAttributes();
  prepareTypes();
  bool HasCHeader = false;
  llvm::StringSet<> CIncludes;
  for (NodeId Item : Parsed.Items) {
    if (!isEnabled(Item))
      continue;
    llvm::SmallVector<std::string, 0> Headers =
        getAttributeStrings(Item, "c_header");
    if (Headers.size() > 1 || (Headers.size() == 1 && HasCHeader)) {
      error(DiagnosticID::err_duplicate_attribute, Item, {"c_header"});
    } else if (!Headers.empty()) {
      std::string Header = Headers.front();
      bool Invalid = Header.empty() || Header == "c_header" ||
                     Header.find('/') != std::string::npos ||
                     Header.find('\\') != std::string::npos || Header == "." ||
                     Header == "..";
      if (Invalid) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {"#[c_header] requires a file name without directory "
               "components"});
      } else {
        Module.CHeaderName = Header;
        HasCHeader = true;
      }
    }
    for (const std::string &Include : getAttributeStrings(Item, "c_include")) {
      bool Quoted = Include.size() >= 2 &&
                    ((Include.front() == '<' && Include.back() == '>') ||
                     (Include.front() == '"' && Include.back() == '"'));
      if (Include.empty() || Include == "c_include" || !Quoted) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {"#[c_include] requires a quoted or angled include name"});
      } else if (CIncludes.insert(Include).second) {
        Module.CIncludes.push_back(Module.Names.add(Include));
      }
    }
  }
  prepareAttributeGroups();
  collectCDeclarations();
  importCHeaders();
  importDeclarations();
  importInlineDefinitions();
  prepareFastMathDefault();
  prepareTemplates();
  prepareProcMacros();
  prepareMetaFunctions();
  importMetaDefinitions();
  prepareConstants();
  // Type bodies can use constants as array bounds, while constants can use
  // sizeof/offsetof of named types. Both directions resolve lazily.
  for (NodeId Node : TypeDefinitionNodes) {
    TokenIndex NameIndex = this->syntax().Tree.getTokenIndex(Node);
    ensureTypeBody(stripSigil(spelling(NameIndex)));
  }
  prepareMetadata();
  prepareFunctionNames();
  prepareGlobalNames();
  prepareFunctions();
  prepareGlobals();
  prepareBuiltinGlobals();
  for (const auto &Entry : Templates) {
    const TemplateDef &Definition = Entry.getValue();
    llvm::StringRef Name = Entry.getKey();
    if (!FunctionNames.count(Name) && !GlobalNames.count(Name) &&
        !AliasIds.count(Name))
      continue;
    const ParsedFile &File = Definition.File ? *Definition.File : Parsed;
    SourceLocation Location =
        File.Tokens.getLocation(File.Tree.getTokenIndex(Definition.Node));
    llvm::SmallVector<std::string, 1> Args{Name.str()};
    Diagnostics.report(DiagnosticID::err_template_name_collision, Location,
                       Args);
  }
  for (const ImportedModule &Import : Options.ImportedModules)
    if (!Import.Path.empty())
      Module.ImportPaths.push_back(Import.Path);

  preinstantiateTemplates();
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) == NodeKind::MetaStaticAssert &&
        isEnabled(Item))
      parseStaticAssert(Item);
  }
  validateCApi();
  for (FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody)
      continue;
    ParsedFile *SavedFile = ActiveFile;
    if (Info.File)
      ActiveFile = Info.File;
    const semir::Module *SavedModule = ActiveTemplateModule;
    if (Info.SourceModule)
      ActiveTemplateModule = Info.SourceModule;
    bool HasMetadata = !Info.MetadataDefs.empty();
    llvm::StringMap<semir::MetadataId> SavedMetadataDefs;
    if (HasMetadata) {
      SavedMetadataDefs.swap(MetadataDefs);
      MetadataDefs = Info.MetadataDefs;
    }
    parseFunctionBody(Info);
    if (HasMetadata)
      MetadataDefs.swap(SavedMetadataDefs);
    ActiveTemplateModule = SavedModule;
    ActiveFile = SavedFile;
  }
  if (Options.DefaultNounwind) {
    for (const FunctionInfo &Info : FunctionInfos) {
      if (!Info.HasBody || !Info.ID.isValid())
        continue;
      ParsedFile *SavedFile = ActiveFile;
      if (Info.File)
        ActiveFile = Info.File;
      llvm::scope_exit RestoreFile([&] { ActiveFile = SavedFile; });
      const semir::Function &Function =
          Module.Functions[Info.ID.getRawEncoding()];
      if (Function.MayUnwind)
        continue;
      bool MayUnwind = false;
      for (semir::BlockId BlockId : Function.Blocks) {
        const semir::Block &Block = Module.Blocks.get(BlockId);
        for (semir::InstId InstId : Block.Insts) {
          const semir::Inst &Inst = Module.Insts.get(InstId);
          if (Inst.Kind == semir::Opcode::Invoke) {
            MayUnwind = true;
            break;
          }
          for (semir::AttributeId Attribute :
               Module.Insts.getAttributes(InstId))
            if (Module.Names.get(Module.Attributes.get(Attribute).Name) ==
                "may_unwind") {
              MayUnwind = true;
              break;
            }
          if (MayUnwind)
            break;
          if (Inst.Kind != semir::Opcode::Call)
            continue;
          llvm::ArrayRef<semir::ValueId> Operands =
              Module.Insts.getOperands(InstId);
          if (Operands.empty())
            continue;
          if (!Operands[0].isValid())
            continue;
          const semir::Value &Callee = Module.Values.get(Operands[0]);
          if (Callee.Kind != semir::ValueKind::Constant)
            continue;
          const semir::Constant &Constant =
              Module.Constants.get(semir::ConstantId(Callee.Data));
          if (Constant.Kind == semir::ConstantKind::Function &&
              Module.Functions[Constant.Data0].MayUnwind)
            MayUnwind = true;
        }
        if (MayUnwind)
          break;
      }
      if (MayUnwind)
        Diagnostics.report(
            DiagnosticID::warn_may_unwind,
            this->syntax().Tree.getLocation(this->syntax().Tokens, Info.Node),
            {Module.Names.get(Function.Name).str()});
    }
  }

  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) == NodeKind::MetaTemplate &&
        isEnabled(Item) && hasAttribute(Item, "c_export")) {
      error(DiagnosticID::err_c_abi, Item,
            {"templates cannot be exported directly; provide a concrete "
             "wrapper function"});
    }
  }

  {
    llvm::StringMap<semir::ValueId> SavedValues;
    SavedValues.swap(NamedValues);
    std::vector<std::string> SavedBlockLabels = std::move(NamedBlockLabels);
    llvm::DenseMap<llvm::StringRef, semir::BlockId> SavedBlocks;
    SavedBlocks.swap(NamedBlocks);
    for (NodeId Item : Parsed.Items) {
      if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaItem)
        continue;
      if (!isEnabled(Item))
        continue;
      TokenCursor Cursor(this->syntax().Tokens,
                         this->syntax().Tree.getTokenIndex(Item),
                         this->syntax().Tree.getEndTokenIndex(Item));
      if (Cursor.at(TokenKind::GlobalName) &&
          Cursor.peek(1).Kind == TokenKind::Exclaim) {
        std::string Name = stripSigil(Cursor.spelling());
        Cursor.advance(2);
        executeProcMacro(Name, Cursor, semir::BlockId(), Cursor.getIndex());
      }
    }
    NamedValues.swap(SavedValues);
    NamedBlocks.swap(SavedBlocks);
    NamedBlockLabels = std::move(SavedBlockLabels);
  }

  reportUnresolvedDeferredLocals();
  createCExportWrappers();
  resolveDeferredFunctions();
  if (RanProcMacro && !Diagnostics.hasErrors())
    (void)evalProcCallValues("@pllvm.verify_module", {}, LastProcMacroLocation);

  // Named module asm items are kept as source-order strings for lowering.
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::ModuleAsm)
      continue;
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    (void)Kind;
    TokenIndex Start = this->syntax().Tree.getTokenIndex(Item);
    TokenIndex End = this->syntax().Tree.getEndTokenIndex(Item);
    for (TokenIndex I = Start; I.getRawEncoding() <= End.getRawEncoding();
         I = TokenIndex(I.getRawEncoding() + 1)) {
      if (this->syntax().Tokens.getToken(I).Kind == TokenKind::String) {
        Module.ModuleAsm.push_back(
            Module.Names.add(unquote(this->syntax().Tokens.getSpelling(I))));
        break;
      }
    }
  }

  if (!Diagnostics.hasErrors()) {
    for (const ImportedModule &Import : Options.ImportedModules) {
      if (llvm::StringRef(Import.Path).starts_with("pllvm."))
        continue;
      // Collect every name this import asks us to check, then scan the file
      // at most once for all of them.  Scanning per name made an unused glob
      // import quadratic in the number of exposed names.
      llvm::SmallVector<llvm::StringRef, 0> Keys;
      if (Import.Selected.empty()) {
        Keys.append(Import.ExposedNames.begin(), Import.ExposedNames.end());
      } else {
        for (const auto &Selected : Import.Selected)
          Keys.push_back(Selected.second.empty() ? Selected.first
                                                 : Selected.second);
      }
      llvm::SmallVector<bool, 0> Used(Keys.size(), false);
      size_t Remaining = 0;
      for (size_t I = 0; I != Keys.size(); ++I) {
        if (UsedImportedSymbols.contains(Keys[I]))
          Used[I] = true;
        else
          ++Remaining;
      }
      if (Remaining != 0) {
        llvm::StringMap<llvm::SmallVector<unsigned, 1>> Pending;
        for (size_t I = 0; I != Keys.size(); ++I)
          if (!Used[I])
            Pending[Keys[I]].push_back(static_cast<unsigned>(I));
        LineCol ImportLine = SourceManagerRef.getLineCol(Import.Location);
        auto Mark = [&](llvm::StringRef Candidate) {
          auto Found = Pending.find(Candidate);
          if (Found == Pending.end())
            return;
          for (unsigned Index : Found->second) {
            if (Used[Index])
              continue;
            Used[Index] = true;
            --Remaining;
          }
        };
        for (uint32_t I = 0; I != Parsed.Tokens.size() && Remaining != 0; ++I) {
          TokenIndex Index(I);
          if (Parsed.Tokens.getLine(Index) == ImportLine.Line)
            continue;
          llvm::StringRef Spelling = Parsed.Tokens.getSpelling(Index);
          if (!Spelling.empty() &&
              (Spelling.front() == '@' || Spelling.front() == '%' ||
               Spelling.front() == '$'))
            Spelling = Spelling.drop_front();
          Mark(Spelling);
          for (size_t Dot = Spelling.find('.'); Dot != llvm::StringRef::npos;
               Dot = Spelling.find('.', Dot + 1))
            Mark(Spelling.substr(Dot + 1));
        }
      }
      bool AnyUsed = false;
      for (bool IsUsed : Used)
        AnyUsed |= IsUsed;
      if (Import.Selected.empty() && !AnyUsed && Import.ExposedNames.empty())
        AnyUsed = true;
      if (!AnyUsed) {
        DiagnosticBuilder Builder = Diagnostics.report(
            DiagnosticID::warn_import_unused, Import.Location, {Import.Path});
        if (Import.Range.isValid())
          Builder.addFixIt(Import.Range, "");
        continue;
      }
      for (size_t I = 0; I != Import.Selected.size(); ++I) {
        if (Used[I])
          continue;
        SourceLocation Location = I < Import.SelectedRanges.size()
                                      ? Import.SelectedRanges[I].getBegin()
                                      : Import.Location;
        DiagnosticBuilder Builder = Diagnostics.report(
            DiagnosticID::warn_import_unused, Location, {Keys[I].str()});
        if (I < Import.SelectedRanges.size())
          Builder.addFixIt(Import.SelectedRanges[I], "");
      }
    }
  }
  llvm::SmallVector<llvm::StringRef, 0> MetaNames;
  for (const auto &Entry : Templates)
    MetaNames.push_back(Entry.getKey());
  llvm::sort(MetaNames);
  for (llvm::StringRef Name : MetaNames) {
    const TemplateDef &Definition = Templates.find(Name)->second;
    if (Definition.Imported)
      continue;
    semir::MetaItem Item;
    Item.Name = Module.Names.add(Name);
    Item.Kind = semir::MetaItemKind::Template;
    Item.FastMathFlags = Definition.FastMathFlags;
    Item.HasFastMathDefaults = Definition.HasFastMathDefaults;
    Item.Text = templateSourceText(Definition);
    Module.MetaItems.push_back(std::move(Item));
  }
  MetaNames.clear();
  for (const auto &Entry : MetaFunctions)
    if (Entry.getValue().Tokens == &this->syntax().Tokens)
      MetaNames.push_back(Entry.getKey());
  llvm::sort(MetaNames);
  for (llvm::StringRef Name : MetaNames) {
    const MetaFunctionDef &Definition = MetaFunctions.find(Name)->second;
    semir::MetaItem Item;
    Item.Name = Module.Names.add(Name);
    Item.Kind = semir::MetaItemKind::MetaFunction;
    Item.Text =
        sourceText(*Definition.Tokens, Definition.Begin, Definition.End);
    Module.MetaItems.push_back(std::move(Item));
  }
  MetaNames.clear();
  for (const auto &Entry : ProcMacros)
    if (Entry.getValue().Tokens == &this->syntax().Tokens)
      MetaNames.push_back(Entry.getKey());
  llvm::sort(MetaNames);
  for (llvm::StringRef Name : MetaNames) {
    const ProcMacroDef &Definition = ProcMacros.find(Name)->second;
    semir::MetaItem Item;
    Item.Name = Module.Names.add(Name);
    Item.Kind = semir::MetaItemKind::ProcMacro;
    Item.Text =
        sourceText(*Definition.Tokens, Definition.Begin, Definition.End);
    Module.MetaItems.push_back(std::move(Item));
  }
  auto IsInternalSymbol = [&](llvm::StringRef Name) {
    auto Fit = FunctionNames.find(Name);
    if (Fit != FunctionNames.end()) {
      semir::Linkage Link = Module.Functions[Fit->second.getRawEncoding()].Link;
      return Link == semir::Linkage::Internal ||
             Link == semir::Linkage::Private;
    }
    auto Git = GlobalNames.find(Name);
    if (Git != GlobalNames.end()) {
      semir::Linkage Link = Module.Globals[Git->second.getRawEncoding()].Link;
      return Link == semir::Linkage::Internal ||
             Link == semir::Linkage::Private;
    }
    auto Ait = AliasIds.find(Name);
    if (Ait != AliasIds.end()) {
      semir::Linkage Link = Module.Aliases[Ait->second.getRawEncoding()].Link;
      return Link == semir::Linkage::Internal ||
             Link == semir::Linkage::Private;
    }
    return false;
  };
  // An inline body is copied into importers, so declarations it references are
  // part of the body's interface even without an explicit `pub declare`.
  auto ExportReferencedDeclaration = [&](llvm::StringRef Name) {
    auto Fit = FunctionNames.find(Name);
    if (Fit != FunctionNames.end()) {
      semir::Function &Referenced =
          Module.Functions[Fit->second.getRawEncoding()];
      if (Referenced.IsDeclaration)
        Referenced.IsExported = true;
      return;
    }
    auto Git = GlobalNames.find(Name);
    if (Git != GlobalNames.end()) {
      semir::Global &Referenced = Module.Globals[Git->second.getRawEncoding()];
      if (Referenced.IsDeclaration)
        Referenced.IsExported = true;
    }
  };
  for (const FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody || !Info.Node.isValid() || !Info.ID.isValid())
      continue;
    const semir::Function &Function =
        Module.Functions[Info.ID.getRawEncoding()];
    if (Function.IsImported || Function.IsDeclaration ||
        Function.Link != semir::Linkage::LinkOnceODR)
      continue;
    bool AlwaysInline = false;
    for (semir::AttributeId Id : Function.Attributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == "alwaysinline") {
        AlwaysInline = true;
        break;
      }
    if (!AlwaysInline)
      continue;
    const ParsedFile &File = Info.File ? *Info.File : Parsed;
    llvm::StringRef FunctionName = Module.Names.get(Function.Name);
    // The interface carries only this function's source. Internal functions,
    // globals, and aliases referenced by the body stay in the defining object,
    // so an importer would parse the body with unresolved symbols.
    for (TokenIndex I = File.Tree.getTokenIndex(Info.Node);
         I.getRawEncoding() <=
         File.Tree.getEndTokenIndex(Info.Node).getRawEncoding();
         I = TokenIndex(I.getRawEncoding() + 1)) {
      if (File.Tokens.getToken(I).Kind != TokenKind::GlobalName)
        continue;
      std::string Reference = stripSigil(File.Tokens.getSpelling(I));
      if (IsInternalSymbol(Reference)) {
        Diagnostics.report(DiagnosticID::err_inline_local_reference,
                           File.Tokens.getLocation(I),
                           {FunctionName.str(), Reference});
        break;
      }
      ExportReferencedDeclaration(Reference);
    }
    semir::Module::InlineFunction Inline;
    Inline.Name = Function.Name;
    Inline.Text = definitionSourceText(File, Info.Node);
    Module.InlineFunctions.push_back(std::move(Inline));
  }
  llvm::sort(
      Module.InlineFunctions, [&](const semir::Module::InlineFunction &Left,
                                  const semir::Module::InlineFunction &Right) {
        return Module.Names.get(Left.Name) < Module.Names.get(Right.Name);
      });
}

Sema::Sema(SourceManager &SourceManager, ParsedFile &Parsed,
           DiagnosticEngine &Diagnostics, SemaOptions Options)
    : P(std::make_unique<Impl>(SourceManager, Parsed, Diagnostics,
                               std::move(Options))) {}

Sema::~Sema() = default;

llvm::Expected<semir::Module> Sema::run() {
  P->run();
  if (P->Diagnostics.hasErrors())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "semantic analysis failed");
  return std::move(P->Module);
}

std::unique_ptr<MetaExports> Sema::takeMetaExports() {
  auto Exports = std::make_unique<MetaExports>();
  for (auto &Entry : P->MetaFunctions)
    if (Entry.getValue().Tokens == &P->syntax().Tokens)
      Exports->MetaFunctions.try_emplace(Entry.getKey(),
                                         std::move(Entry.getValue()));
  for (auto &Entry : P->ProcMacros)
    if (Entry.getValue().Tokens == &P->syntax().Tokens)
      Exports->ProcMacros.try_emplace(Entry.getKey(),
                                      std::move(Entry.getValue()));
  return Exports;
}

} // namespace pllvm
