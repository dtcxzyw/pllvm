// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

using namespace llvm;

namespace pllvm {

void Sema::Impl::prepareGlobalNames() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::Global)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    std::string Name = stripSigil(Cursor.spelling());
    if (Name.empty() || GlobalNames.count(Name))
      continue;
    if (ImportedSymbols.contains(Name)) {
      error(DiagnosticID::err_duplicate_definition, Item, {Name});
      continue;
    }
    Cursor.advance();
    Cursor.consume(TokenKind::Equal);
    semir::Linkage Linkage = semir::Linkage::External;
    semir::Visibility Visibility = semir::Visibility::Default;
    semir::DLLStorageClass DllStorage = semir::DLLStorageClass::Default;
    bool DsoLocal = false;
    parseLinkageAndVisibility(Cursor, Linkage, Visibility, DllStorage,
                              DsoLocal);
    while (!Cursor.atEnd() && !Cursor.atKeyword("global") &&
           !Cursor.atKeyword("constant"))
      Cursor.advance();
    Cursor.consumeKeyword("global");
    Cursor.consumeKeyword("constant");
    semir::TypeId Type = parseType(Cursor);
    semir::Global Placeholder;
    Placeholder.Name = Module.Names.add(Name);
    Placeholder.Type = Type;
    Placeholder.Init =
        Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
    Placeholder.IsDeclaration = true;
    semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
    Module.Globals.push_back(Placeholder);
    GlobalNames[Name] = Id;
  }
}

void Sema::Impl::prepareGlobals() {
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (!isEnabled(Item))
      continue;
    if (Kind == NodeKind::Alias || Kind == NodeKind::IFunc)
      parseGlobal(Item);
  }
  // Pre-register global names and types so initializers can refer forward.
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (!isEnabled(Item))
      continue;
    if (Kind == NodeKind::Alias || Kind == NodeKind::IFunc)
      continue;
    if (Kind == NodeKind::Global || Kind == NodeKind::Comdat) {
      if (Kind == NodeKind::Comdat) {
        TokenCursor Cursor(this->syntax().Tokens,
                           this->syntax().Tree.getTokenIndex(Item),
                           this->syntax().Tree.getEndTokenIndex(Item));
        std::string Name = stripSigil(Cursor.spelling());
        Cursor.advance();
        Cursor.consume(TokenKind::Equal);
        std::string ComdatKind;
        if (Cursor.atKeyword("comdat")) {
          Cursor.advance();
          ComdatKind = Cursor.spelling().str();
        }
        semir::Comdat Comdat;
        Comdat.Name = Module.Names.add(Name);
        Comdat.Kind = Module.Names.add(ComdatKind);
        semir::ComdatId Id(static_cast<uint32_t>(Module.Comdats.size()));
        Module.Comdats.push_back(Comdat);
        Comdats[Name] = Id;
        continue;
      }
      parseGlobal(Item);
    }
  }
}

void Sema::Impl::parseGlobal(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  semir::NameId NameId;
  bool IsPublic = Cursor.consumeKeyword("pub");
  std::string Name = stripSigil(Cursor.spelling());
  TokenIndex NameIndex = Cursor.getIndex();
  if (StringRef(Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, NameIndex, {Name});
  if (StringRef(Name).starts_with("llvm.")) {
    Intrinsic::ID Intrinsic = Intrinsic::lookupIntrinsicID(Name);
    if (Intrinsic == Intrinsic::not_intrinsic) {
      // clang emits these as special globals, not as functions.
      bool SpecialGlobal =
          Name == "llvm.used" || Name == "llvm.compiler.used" ||
          Name == "llvm.global_ctors" || Name == "llvm.global_dtors" ||
          Name == "llvm.global.annotations" || Name == "llvm.linker.options" ||
          Name == "llvm.embedded.module" || Name == "llvm.commandline";
      if (!SpecialGlobal)
        error(DiagnosticID::err_invalid_intrinsic, NameIndex, {Name});
    } else {
      StringRef Triple = Options.TargetTriple;
      auto CheckTarget = [&](StringRef Prefix, StringRef Arch) {
        if (StringRef(Name).starts_with(Prefix) && !Triple.starts_with(Arch))
          error(DiagnosticID::err_invalid_intrinsic, NameIndex,
                {Name + " is not available for target " + Triple.str()});
      };
      CheckTarget("llvm.x86.", "x86_64");
      CheckTarget("llvm.aarch64.", "aarch64");
      CheckTarget("llvm.riscv.", "riscv");
    }
  }
  if (FunctionNames.count(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  NameId = Module.Names.add(Name);
  Cursor.advance();
  if (!expect(Cursor, TokenKind::Equal, "="))
    return;

  semir::Linkage Linkage = semir::Linkage::External;
  semir::Visibility Visibility = semir::Visibility::Default;
  semir::DLLStorageClass DllStorage = semir::DLLStorageClass::Default;
  bool DsoLocal = false;
  bool IsThreadLocal = false;
  semir::TLSModel TlsModel = semir::TLSModel::GeneralDynamic;
  uint8_t UnnamedAddr = 0;
  bool ExternallyInitialized = false;
  unsigned AddressSpace = 0;
  bool IsDeclaration = false;
  auto ParseTlsModel = [&]() {
    IsThreadLocal = true;
    Cursor.advance();
    if (!Cursor.at(TokenKind::LParen))
      return;
    Cursor.advance();
    if (Cursor.atKeyword("localdynamic"))
      TlsModel = semir::TLSModel::LocalDynamic;
    else if (Cursor.atKeyword("initialexec"))
      TlsModel = semir::TLSModel::InitialExec;
    else if (Cursor.atKeyword("localexec"))
      TlsModel = semir::TLSModel::LocalExec;
    else
      TlsModel = semir::TLSModel::GeneralDynamic;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen))
      Cursor.advance();
    Cursor.consume(TokenKind::RParen);
  };
  while (!Cursor.atEnd()) {
    TokenIndex Before = Cursor.getIndex();
    if (Cursor.atKeyword("external")) {
      IsDeclaration = true;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("alias") || Cursor.atKeyword("ifunc"))
      break;
    parseLinkageAndVisibility(Cursor, Linkage, Visibility, DllStorage,
                              DsoLocal);
    if (Cursor.getIndex() != Before)
      continue;
    if (Cursor.atKeyword("thread_local")) {
      ParseTlsModel();
      continue;
    }
    if (Cursor.atKeyword("unnamed_addr")) {
      UnnamedAddr = 1;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("local_unnamed_addr")) {
      UnnamedAddr = 2;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("externally_initialized")) {
      ExternallyInitialized = true;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("addrspace")) {
      Cursor.advance();
      expect(Cursor, TokenKind::LParen, "(");
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        AddressSpace = static_cast<unsigned>(Value);
      }
      Cursor.advance();
      expect(Cursor, TokenKind::RParen, ")");
      continue;
    }
    break;
  }

  if (Cursor.atKeyword("alias") || Cursor.atKeyword("ifunc")) {
    if (GlobalNames.count(Name) || AliasNames.contains(Name)) {
      error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
      return;
    }
    AliasNames.insert(Name);
    bool IsIFunc = Cursor.atKeyword("ifunc");
    if (IsIFunc && IsThreadLocal)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"ifunc cannot be thread_local"});
    Cursor.advance();
    semir::TypeId Type = parseType(Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::TypeId AliaseeType = parseType(Cursor);
    semir::ValueId Aliasee = parseValue(AliaseeType, Cursor);
    semir::Alias Alias;
    Alias.Name = NameId;
    Alias.Type = Type;
    Alias.Aliasee = Aliasee;
    Alias.Link = Linkage;
    Alias.Vis = Visibility;
    Alias.DLLStorage = DllStorage;
    Alias.IsIFunc = IsIFunc;
    Alias.IsThreadLocal = IsThreadLocal;
    Alias.TLS = TlsModel;
    Alias.DsoLocal = DsoLocal;
    Alias.UnnamedAddr = UnnamedAddr;
    if (DllStorage != semir::DLLStorageClass::Default) {
      if (Linkage == semir::Linkage::Internal ||
          Linkage == semir::Linkage::Private)
        error(DiagnosticID::err_invalid_instruction, NameIndex,
              {"local linkage cannot have a DLL storage class"});
      else if (DllStorage == semir::DLLStorageClass::Import)
        error(DiagnosticID::err_invalid_instruction, NameIndex,
              {"dllimport on an alias is not supported by LLVM 24"});
    }
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("partition")) {
        Cursor.advance();
        Alias.Partition = Module.Names.add(parseString(Cursor));
      } else if (Cursor.at(TokenKind::MetadataName)) {
        if (!IsIFunc)
          error(DiagnosticID::err_invalid_instruction, Cursor.getIndex(),
                {"metadata attachments are only valid on ifunc"});
        else
          parseMetadataAttachment(Cursor, Alias.MetadataAttachments);
      } else {
        Cursor.advance();
      }
    }
    semir::AliasId AliasId(static_cast<uint32_t>(Module.Aliases.size()));
    Module.Aliases.push_back(Alias);
    AliasIds[Name] = AliasId;
    (void)AliasId;
    return;
  }

  bool IsConstant = false;
  if (Cursor.atKeyword("global")) {
    Cursor.advance();
  } else if (Cursor.atKeyword("constant")) {
    IsConstant = true;
    Cursor.advance();
  } else {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"global", Cursor.spelling().str()});
    return;
  }

  for (NodeId Child : this->syntax().Tree.children(Node)) {
    if (this->syntax().Tree.getNodeKind(Child) != NodeKind::Type)
      continue;
    TokenCursor TypeCursor(this->syntax().Tokens,
                           this->syntax().Tree.getTokenIndex(Child),
                           this->syntax().Tree.getEndTokenIndex(Child));
    Cursor = TokenCursor(this->syntax().Tokens, TypeCursor.getIndex(),
                         this->syntax().Tree.getEndTokenIndex(Node));
    break;
  }
  semir::TypeId Type = parseType(Cursor);
  validateRuntimeType(Type, Cursor.getIndex());
  semir::ConstantId Init =
      Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
  if (!IsDeclaration && !Cursor.atEnd() && !Cursor.at(TokenKind::Comma))
    Init = parseConstant(Type, Cursor);
  else if (!Cursor.atEnd() && Cursor.at(TokenKind::Comma))
    IsDeclaration = true;
  else if (Cursor.atEnd())
    IsDeclaration = true;

  semir::Global Global;
  Global.Name = NameId;
  Global.Type = Type;
  Global.Init = Init;
  Global.Link = Linkage;
  Global.Vis = Visibility;
  Global.DLLStorage = DllStorage;
  Global.IsConstant = IsConstant;
  Global.IsDeclaration = IsDeclaration;
  Global.IsExported = IsPublic;
  Global.IsThreadLocal = IsThreadLocal;
  Global.TLS = TlsModel;
  Global.AddressSpace = AddressSpace;
  Global.DsoLocal = DsoLocal;
  Global.ExternallyInitialized = ExternallyInitialized;
  Global.UnnamedAddr = UnnamedAddr;
  if (DllStorage != semir::DLLStorageClass::Default) {
    if (Linkage == semir::Linkage::Internal ||
        Linkage == semir::Linkage::Private)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"local linkage cannot have a DLL storage class"});
    else if (DllStorage == semir::DLLStorageClass::Import && !IsDeclaration)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"dllimport requires a global declaration"});
  }

  while (!Cursor.atEnd()) {
    if (Cursor.at(TokenKind::AttrGroup) || Cursor.at(TokenKind::String) ||
        (Cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(Cursor.spelling()))) {
      SmallVector<semir::AttributeId, 0> Attributes;
      parseAttributes(Cursor, Attributes, false);
      Global.Attributes.append(Attributes.begin(), Attributes.end());
      continue;
    }
    if (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        TokenIndex AlignmentIndex = Cursor.getIndex();
        uint64_t Alignment = 0;
        if (!Cursor.spelling().getAsInteger(10, Alignment) &&
            isValidAlignment(Alignment))
          Global.Alignment = static_cast<uint32_t>(Alignment);
        else
          error(DiagnosticID::err_invalid_attribute, AlignmentIndex,
                {"alignment must be a non-zero power of two"});
        Cursor.advance();
      } else if (Cursor.atKeyword("section")) {
        Cursor.advance();
        Global.Section = Module.Names.add(parseString(Cursor));
      } else if (Cursor.atKeyword("partition")) {
        Cursor.advance();
        Global.Partition = Module.Names.add(parseString(Cursor));
      } else if (Cursor.atKeyword("comdat")) {
        Cursor.advance();
        if (Cursor.at(TokenKind::LParen)) {
          Cursor.advance();
          std::string ComdatName = stripSigil(Cursor.spelling());
          Cursor.advance();
          Cursor.consume(TokenKind::RParen);
          Global.Comdat = Module.Names.add(ComdatName);
        } else {
          Global.Comdat = Module.Names.add(stripSigil(Cursor.spelling()));
          Cursor.advance();
        }
      } else if (Cursor.at(TokenKind::MetadataName)) {
        parseMetadataAttachment(Cursor, Global.MetadataAttachments);
      } else if (Cursor.atKeyword("no_sanitize_address") ||
                 Cursor.atKeyword("no_sanitize_hwaddress") ||
                 Cursor.atKeyword("sanitize_memtag") ||
                 Cursor.atKeyword("sanitize_address_dyninit") ||
                 Cursor.atKeyword("code_model") ||
                 Cursor.atKeyword("toc-data")) {
        // These are global properties in LLVM 24, not attribute-set entries.
        StringRef Property = Cursor.spelling();
        TokenIndex PropertyLocation = Cursor.getIndex();
        Cursor.advance();
        if (Property == "no_sanitize_address")
          Global.SanitizerMetadata |= 1;
        else if (Property == "no_sanitize_hwaddress")
          Global.SanitizerMetadata |= 2;
        else if (Property == "sanitize_memtag")
          Global.SanitizerMetadata |= 4;
        else if (Property == "sanitize_address_dyninit")
          Global.SanitizerMetadata |= 8;
        else if (Property == "code_model") {
          StringRef Model;
          if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString))
            Model = Cursor.spelling();
          if (Model.size() >= 2 && Model.front() == '"' && Model.back() == '"')
            Model = Model.slice(1, Model.size() - 1);
          // CodeModel::Model order.
          std::optional<int> CodeModel = StringSwitch<std::optional<int>>(Model)
                                             .Case("tiny", 0)
                                             .Case("small", 1)
                                             .Case("kernel", 2)
                                             .Case("medium", 3)
                                             .Case("large", 4)
                                             .Default(std::nullopt);
          if (!CodeModel) {
            error(DiagnosticID::err_invalid_attribute, PropertyLocation,
                  {"unknown code model '" + Model.str() + "'"});
          } else {
            Global.CodeModel = static_cast<int8_t>(*CodeModel);
          }
          if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString))
            Cursor.advance();
        } else {
          // LLVM 24 has no textual representation for toc-data.
          error(DiagnosticID::err_invalid_attribute, PropertyLocation,
                {"global property 'toc-data' is not supported in LLVM 24"});
          if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString))
            Cursor.advance();
        }
        Cursor.consume(TokenKind::RParen);
      } else {
        Cursor.advance();
      }
    } else {
      break;
    }
  }

  validateTargetAttributeTargets(Global.Attributes, NameIndex);

  if (hasAttribute(Node, "c_global")) {
    std::string Cname = getAttributeString(Node, "c_global");
    if (Cname.empty() || Cname == "c_global")
      Cname = Name;
    if (Linkage == semir::Linkage::Internal ||
        Linkage == semir::Linkage::Private) {
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_global] requires external linkage"});
    } else if (IsDeclaration) {
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_global] requires a global definition"});
    } else if (!isValidCName(Cname)) {
      error(DiagnosticID::err_c_abi, Node,
            {"invalid C global name '" + Cname + "'"});
    } else if (CLinkNames.count(Cname)) {
      error(DiagnosticID::err_c_abi, Node,
            {"C name '" + Cname + "' is already used by " + CLinkNames[Cname]});
    } else if (auto Clash = CIdentifierNames.find(Cname);
               Clash != CIdentifierNames.end()) {
      error(DiagnosticID::err_c_abi, Node,
            {"C name '" + Cname + "' is already used by " + Clash->second});
    } else if (llvm::Error TypeError = validateCGlobalType(Global.Type, Node)) {
      error(DiagnosticID::err_c_abi, Node, {toString(std::move(TypeError))});
    } else {
      auto Self = GlobalNames.find(Name);
      auto Occupying = GlobalNames.find(Cname);
      if (FunctionNames.count(Cname) ||
          (Occupying != GlobalNames.end() &&
           (Self == GlobalNames.end() || Occupying->second != Self->second))) {
        error(DiagnosticID::err_c_abi, Node,
              {"C name '" + Cname + "' conflicts with an existing symbol"});
      } else {
        CLinkNames[Cname] = "another exported symbol";
        Global.HasCExport = true;
        if (Cname != Name) {
          Global.Name = Module.Names.add(Cname);
          Global.CExportName = Global.Name;
        }
      }
    }
  }
  if (AliasNames.contains(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  auto Existing = GlobalNames.find(Name);
  if (Existing != GlobalNames.end()) {
    semir::Global &Stored = Module.Globals[Existing->second.getRawEncoding()];
    if (!Stored.IsDeclaration) {
      error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
      return;
    }
    Stored = Global;
    return;
  }
  semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(Global);
  GlobalNames[Name] = Id;
}

void Sema::Impl::prepareBuiltinGlobals() {
  if (GlobalNames.count("__FILE__") || FunctionNames.count("__FILE__"))
    return;
  bool Referenced = false;
  for (uint32_t Index = 0; Index < Parsed.Tokens.size(); ++Index) {
    TokenIndex CurrentTokenIndex(Index);
    if (Parsed.Tokens.getToken(CurrentTokenIndex).Kind ==
            TokenKind::GlobalName &&
        Parsed.Tokens.getSpelling(CurrentTokenIndex) == "@__FILE__") {
      Referenced = true;
      break;
    }
  }
  if (!Referenced)
    return;
  std::string Value = Options.SourceFilename;
  if (Value.empty())
    Value = Options.ModulePath;
  semir::TypeId I8 = Module.Types.addInteger(8);
  semir::TypeId Type = Module.Types.addArray(I8, Value.size() + 1);
  semir::Global Global;
  Global.Name = Module.Names.add("__FILE__");
  Global.Type = Type;
  Global.Init = Module.Constants.addString(Type, Value);
  Global.Link = semir::Linkage::Private;
  Global.IsConstant = true;
  Global.UnnamedAddr = 2;
  Global.Alignment = 1;
  semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(Global);
  GlobalNames["__FILE__"] = Id;
}

semir::ValueId Sema::Impl::lookupGlobal(StringRef Name, TokenIndex Index,
                                        semir::TypeId Expected) {
  auto MarkUsed = [&] {
    if (ImportedSymbols.contains(Name))
      UsedImportedSymbols.insert(Name);
  };
  auto Fit = FunctionNames.find(Name);
  if (Fit != FunctionNames.end()) {
    MarkUsed();
    semir::Function &Function = Module.Functions[Fit->second.getRawEncoding()];
    return makeConstantValue(Function.Type, Module.Constants.addFunction(
                                                Function.Type, Fit->second));
  }
  auto Git = GlobalNames.find(Name);
  if (Git != GlobalNames.end()) {
    MarkUsed();
    semir::Global &Global = Module.Globals[Git->second.getRawEncoding()];
    return makeConstantValue(
        Global.Type, Module.Constants.addGlobal(Global.Type, Git->second));
  }
  auto Ait = AliasIds.find(Name);
  if (Ait != AliasIds.end()) {
    MarkUsed();
    semir::Alias &Alias = Module.Aliases[Ait->second.getRawEncoding()];
    semir::ConstantId Constant =
        Module.Constants.addSimple(semir::ConstantKind::Alias, Alias.Type);
    Module.Constants.get(Constant).Data0 = Ait->second.getRawEncoding();
    return makeConstantValue(Alias.Type, Constant);
  }
  if (CImporterState && CImporterState->isSkippedMacro(Name))
    error(DiagnosticID::err_c_abi, Index,
          {"function-like C macro '" + Name.str() +
           "' cannot be imported; write a wrapper function"});
  else
    error(DiagnosticID::err_unknown_symbol, Index, {Name.str()});
  return makeConstantValue(Expected, Module.Constants.addSimple(
                                         semir::ConstantKind::Undef, Expected));
}

} // namespace pllvm
