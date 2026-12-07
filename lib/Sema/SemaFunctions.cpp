// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

void Sema::Impl::resolveDeferredFunctions() {
  for (const auto &Entry : DeferredFunctions) {
    llvm::StringRef Name = Entry.getKey();
    semir::FunctionId Placeholder = Entry.getValue();
    auto Real = FunctionNames.find(Name);
    if (Real == FunctionNames.end()) {
      // A skipped C macro was already diagnosed at the call site.
      if (CImporterState && CImporterState->isSkippedMacro(Name))
        continue;
      auto Location = DeferredLocations.find(Placeholder.getRawEncoding());
      error(DiagnosticID::err_unknown_symbol,
            Location == DeferredLocations.end() ? TokenIndex()
                                                : Location->second,
            {Name.str()});
      continue;
    }
    semir::Function &Target = Module.Functions[Real->second.getRawEncoding()];
    semir::TypeId TargetType = Target.Type;
    semir::ConstantId Replacement =
        Module.Constants.addFunction(TargetType, Real->second);
    for (semir::Function &Function : Module.Functions)
      for (semir::BlockId Block : Function.Blocks)
        for (semir::InstId Instance : Module.Blocks.get(Block).Insts) {
          auto ReferencesPlaceholder = [&](semir::ValueId Operand) {
            if (!Operand.isValid())
              return false;
            const semir::Value &Value = Module.Values.get(Operand);
            if (Value.Kind != semir::ValueKind::Constant)
              return false;
            const semir::Constant &Constant =
                Module.Constants.get(semir::ConstantId(Value.Data));
            return Constant.Kind == semir::ConstantKind::Function &&
                   Constant.Data0 == Placeholder.getRawEncoding();
          };
          if (llvm::none_of(Module.Insts.getOperands(Instance),
                            ReferencesPlaceholder))
            continue;
          llvm::SmallVector<semir::ValueId, 4> Operands(
              Module.Insts.getOperands(Instance));
          for (semir::ValueId &Operand : Operands)
            if (ReferencesPlaceholder(Operand))
              Operand =
                  Module.Values.add(semir::ValueKind::Constant, TargetType,
                                    Replacement.getRawEncoding());
          Module.Insts.setOperands(Instance, Operands);
          semir::Inst &Inst = Module.Insts.get(Instance);
          if (Inst.Kind == semir::Opcode::Call ||
              Inst.Kind == semir::Opcode::Invoke ||
              Inst.Kind == semir::Opcode::CallBr) {
            semir::InstExtra &Extra = Module.Insts.getExtra(Instance);
            Extra.Extra1 = static_cast<uint32_t>(Operands.size() - 1);
          }
        }
    Module.Functions[Placeholder.getRawEncoding()].IsPlaceholder = true;
  }

  llvm::SmallVector<uint32_t, 0> Remap(Module.Functions.size(), ~0u);
  llvm::SmallVector<semir::Function, 0> Compacted;
  for (size_t I = 0; I != Module.Functions.size(); ++I) {
    if (Module.Functions[I].IsPlaceholder)
      continue;
    Remap[I] = static_cast<uint32_t>(Compacted.size());
    Compacted.push_back(std::move(Module.Functions[I]));
  }
  Module.Functions = std::move(Compacted);
  Module.Constants.remapFunctions(Remap);
  for (size_t I = 0; I != Module.Blocks.size(); ++I) {
    semir::BlockId Block(I);
    semir::FunctionId Parent = Module.Blocks.get(Block).Parent;
    if (Parent.isValid() && Parent.getRawEncoding() < Remap.size() &&
        Remap[Parent.getRawEncoding()] != ~0u)
      Module.Blocks.get(Block).Parent =
          semir::FunctionId(Remap[Parent.getRawEncoding()]);
  }
  auto RemapFunctionMap = [&](auto &Map) {
    for (auto &Entry : Map) {
      uint32_t Index = Entry.getValue().getRawEncoding();
      if (Index < Remap.size() && Remap[Index] != ~0u)
        Entry.setValue(semir::FunctionId(Remap[Index]));
    }
  };
  RemapFunctionMap(FunctionNames);
  RemapFunctionMap(TemplateDependencyFunctions);
  auto RemapFunctionId = [&](semir::FunctionId Id) {
    uint32_t Index = Id.getRawEncoding();
    if (Index >= Remap.size() || Remap[Index] == ~0u)
      return semir::FunctionId();
    return semir::FunctionId(Remap[Index]);
  };
  // FunctionInfos outlives the placeholder removal: inline export below walks
  // it again. A placeholder that prepareFunctionNames registered for a
  // malformed function shifts every later id, so remap the stored ids instead
  // of indexing the compacted vector with an old one.
  for (FunctionInfo &Info : FunctionInfos)
    Info.ID = RemapFunctionId(Info.ID);
  for (auto &Entry : InstantiationCache)
    Entry.setValue(RemapFunctionId(Entry.getValue()));
}

void Sema::Impl::prepareFunctionNames() {
  // Register every function name before parsing headers so a prefix or
  // prologue constant can reference a function defined later in the module.
  // parseFunctionHeader replaces these placeholders with the definition.
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (Kind != NodeKind::FunctionDecl && Kind != NodeKind::FunctionDefinition)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName) &&
           !Cursor.at(TokenKind::LBrace))
      Cursor.advance();
    if (!Cursor.at(TokenKind::GlobalName))
      continue;
    std::string Name = stripSigil(Cursor.spelling());
    if (Name.empty() || FunctionNames.count(Name) ||
        ImportedSymbols.contains(Name) || GlobalNames.count(Name) ||
        AliasNames.contains(Name))
      continue;
    semir::TypeId Type = Module.Types.addFunction(Module.VoidType, {}, false);
    semir::Function Function;
    Function.Name = Module.Names.add(Name);
    Function.Type = Type;
    Function.IsDeclaration = true;
    Function.IsExternal = true;
    Function.IsPlaceholder = true;
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    FunctionNames[Name] = Id;
  }
}

void Sema::Impl::prepareFunctions() {
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (Kind != NodeKind::FunctionDecl && Kind != NodeKind::FunctionDefinition)
      continue;
    if (!isEnabled(Item))
      continue;
    FunctionInfo Info;
    Info.Node = Item;
    Info.HasBody = Kind == NodeKind::FunctionDefinition;
    parseFunctionHeader(Item, Info);
    if (Info.ID.isValid())
      FunctionInfos.push_back(std::move(Info));
  }
}

void Sema::Impl::parseLinkageAndVisibility(TokenCursor &Cursor,
                                           semir::Linkage &Linkage,
                                           semir::Visibility &Visibility,
                                           semir::DLLStorageClass &DllStorage,
                                           bool &DsoLocal) {
  while (!Cursor.atEnd()) {
    llvm::StringRef Word = Cursor.spelling();
    if (Word == "private") {
      Linkage = semir::Linkage::Private;
      Cursor.advance();
    } else if (Word == "internal") {
      Linkage = semir::Linkage::Internal;
      Cursor.advance();
    } else if (Word == "available_externally") {
      Linkage = semir::Linkage::AvailableExternally;
      Cursor.advance();
    } else if (Word == "linkonce") {
      Linkage = semir::Linkage::LinkOnceAny;
      Cursor.advance();
      if (Cursor.atKeyword("odr")) {
        Linkage = semir::Linkage::LinkOnceODR;
        Cursor.advance();
      }
    } else if (Word == "linkonce_odr") {
      Linkage = semir::Linkage::LinkOnceODR;
      Cursor.advance();
    } else if (Word == "weak") {
      Linkage = semir::Linkage::WeakAny;
      Cursor.advance();
      if (Cursor.atKeyword("odr")) {
        Linkage = semir::Linkage::WeakODR;
        Cursor.advance();
      }
    } else if (Word == "weak_odr") {
      Linkage = semir::Linkage::WeakODR;
      Cursor.advance();
    } else if (Word == "common") {
      Linkage = semir::Linkage::Common;
      Cursor.advance();
    } else if (Word == "appending") {
      Linkage = semir::Linkage::Appending;
      Cursor.advance();
    } else if (Word == "extern_weak") {
      Linkage = semir::Linkage::ExternalWeak;
      Cursor.advance();
    } else if (Word == "hidden") {
      Visibility = semir::Visibility::Hidden;
      Cursor.advance();
    } else if (Word == "protected") {
      Visibility = semir::Visibility::Protected;
      Cursor.advance();
    } else if (Word == "default") {
      Visibility = semir::Visibility::Default;
      Cursor.advance();
    } else if (Word == "dso_local") {
      DsoLocal = true;
      Cursor.advance();
    } else if (Word == "dso_preemptable") {
      DsoLocal = false;
      Cursor.advance();
    } else if (Word == "dllimport") {
      DllStorage = semir::DLLStorageClass::Import;
      Cursor.advance();
    } else if (Word == "dllexport") {
      DllStorage = semir::DLLStorageClass::Export;
      Cursor.advance();
    } else {
      break;
    }
  }
}

void Sema::Impl::parseFunctionHeader(NodeId Node, FunctionInfo &Info) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  bool IsDefinition =
      this->syntax().Tree.getNodeKind(Node) == NodeKind::FunctionDefinition;
  bool IsPublic = Cursor.consumeKeyword("pub");
  if (!Cursor.consumeKeyword(IsDefinition ? "define" : "declare")) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {IsDefinition ? "define" : "declare", Cursor.spelling().str()});
    return;
  }

  semir::Linkage Linkage = semir::Linkage::External;
  semir::Visibility Visibility = semir::Visibility::Default;
  semir::DLLStorageClass DllStorage = semir::DLLStorageClass::Default;
  bool DsoLocal = false;
  parseLinkageAndVisibility(Cursor, Linkage, Visibility, DllStorage, DsoLocal);

  semir::CallingConv Cc = semir::CallingConv::C;
  while (!Cursor.atEnd()) {
    llvm::StringRef Convention = Cursor.spelling();
    if (Convention == "cc") {
      Cursor.advance();
      uint64_t Value = 0;
      Cursor.spelling().getAsInteger(10, Value);
      Cc = static_cast<semir::CallingConv>(Value);
      Cursor.advance();
      continue;
    }
    auto Named = llvm::StringSwitch<std::optional<unsigned>>(Convention)
                     .Case("ccc", 0)
                     .Case("fastcc", 8)
                     .Case("coldcc", 9)
                     .Case("ghccc", 10)
                     .Case("anyregcc", 13)
                     .Case("preserve_mostcc", 14)
                     .Case("preserve_allcc", 15)
                     .Case("swiftcc", 16)
                     .Case("cxx_fast_tlscc", 17)
                     .Case("tailcc", 18)
                     .Case("cfguard_checkcc", 19)
                     .Case("swifttailcc", 20)
                     .Case("preserve_nonecc", 21)
                     .Case("x86_stdcallcc", 64)
                     .Case("x86_fastcallcc", 65)
                     .Case("arm_apcscc", 66)
                     .Case("arm_aapcscc", 67)
                     .Case("arm_aapcs_vfpcc", 68)
                     .Case("msp430_intrcc", 69)
                     .Case("x86_thiscallcc", 70)
                     .Case("ptx_kernel", 71)
                     .Case("ptx_device", 72)
                     .Case("spir_func", 75)
                     .Case("spir_kernel", 76)
                     .Case("intel_ocl_bicc", 77)
                     .Case("x86_64_sysvcc", 78)
                     .Case("win64cc", 79)
                     .Case("x86_vectorcallcc", 80)
                     .Case("x86_intrcc", 83)
                     .Case("avr_intrcc", 84)
                     .Case("avr_signalcc", 85)
                     .Case("amdgpu_vs", 87)
                     .Case("amdgpu_gs", 88)
                     .Case("amdgpu_ps", 89)
                     .Case("amdgpu_cs", 90)
                     .Case("amdgpu_kernel", 91)
                     .Case("x86_regcallcc", 92)
                     .Case("amdgpu_hs", 93)
                     .Case("amdgpu_ls", 95)
                     .Case("amdgpu_es", 96)
                     .Case("aarch64_vector_pcs", 97)
                     .Case("aarch64_sve_vector_pcs", 98)
                     .Case("wasm_emscripten_invokecc", 99)
                     .Case("amdgpu_gfx", 100)
                     .Case("m68k_rtdcc", 106)
                     .Case("graalcc", 107)
                     .Default(std::nullopt);
    if (!Named) {
      // An identifier between the linkage and the return type that looks like
      // a calling convention is a misspelling. Do not silently fall back to
      // ccc, but do not treat type spellings such as x86_amx as conventions.
      bool LooksLikeCallingConv =
          Convention.ends_with("cc") || Convention.ends_with("ccx");
      if (Cursor.at(TokenKind::Identifier) && LooksLikeCallingConv &&
          !isAttributeKeyword(Convention) && !isTypeKeyword(Convention) &&
          isTypeStart(Cursor.peek()))
        error(DiagnosticID::err_invalid_instruction, Cursor.getIndex(),
              {"unknown calling convention '" + Convention.str() + "'"});
      break;
    }
    Cc = static_cast<semir::CallingConv>(*Named);
    Cursor.advance();
  }

  auto ConsumeAttributeNodes =
      [&](llvm::SmallVectorImpl<semir::AttributeId> &Attributes,
          bool StopAtBrace) -> bool {
    for (NodeId Child : this->syntax().Tree.children(Node)) {
      if (this->syntax().Tree.getNodeKind(Child) != NodeKind::AttributeList)
        continue;
      if (Cursor.getIndex().getRawEncoding() <
              this->syntax().Tree.getTokenIndex(Child).getRawEncoding() ||
          Cursor.getIndex().getRawEncoding() >
              this->syntax().Tree.getEndTokenIndex(Child).getRawEncoding())
        continue;
      TokenCursor AttributeCursor(this->syntax().Tokens,
                                  this->syntax().Tree.getTokenIndex(Child),
                                  this->syntax().Tree.getEndTokenIndex(Child));
      parseAttributes(AttributeCursor, Attributes, StopAtBrace);
      Cursor.advanceTo(TokenIndex(
          this->syntax().Tree.getEndTokenIndex(Child).getRawEncoding() + 1));
      return true;
    }
    return false;
  };

  uint8_t HeaderUnnamedAddr = 0;
  while (!Cursor.atEnd()) {
    if (Cursor.atKeyword("unnamed_addr")) {
      HeaderUnnamedAddr = 1;
      Cursor.advance();
    } else if (Cursor.atKeyword("local_unnamed_addr")) {
      HeaderUnnamedAddr = 2;
      Cursor.advance();
    } else {
      break;
    }
  }

  llvm::SmallVector<semir::AttributeId, 0> ReturnAttrs;
  if (!ConsumeAttributeNodes(ReturnAttrs, false)) {
    while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
           !isTypeStart(Cursor.peek())) {
      semir::AttributeId Attr = parseSingleAttribute(Cursor);
      if (Attr.isValid())
        ReturnAttrs.push_back(Attr);
    }
    // Attribute keywords can also precede the type; parse them conservatively.
    while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
           !isIntegerTypeName(Cursor.spelling()) &&
           !isFloatTypeName(Cursor.spelling()) && Cursor.spelling() != "void" &&
           Cursor.spelling() != "ptr" && Cursor.spelling() != "label" &&
           Cursor.spelling() != "token" && Cursor.spelling() != "metadata") {
      semir::AttributeId Attr = parseSingleAttribute(Cursor);
      if (Attr.isValid())
        ReturnAttrs.push_back(Attr);
      else
        break;
    }
  }

  if (Cursor.atEnd()) {
    error(DiagnosticID::err_unexpected_eof, Cursor.getIndex());
    return;
  }
  NodeId ReturnTypeNode;
  for (NodeId Child : this->syntax().Tree.children(Node)) {
    if (this->syntax().Tree.getNodeKind(Child) != NodeKind::Type)
      continue;
    ReturnTypeNode = Child;
  }
  if (ReturnTypeNode.isValid())
    Cursor = TokenCursor(this->syntax().Tokens,
                         this->syntax().Tree.getTokenIndex(ReturnTypeNode),
                         this->syntax().Tree.getEndTokenIndex(Node));
  TokenIndex ReturnTypeLocation = Cursor.getIndex();
  semir::TypeId ReturnType = parseType(Cursor);
  validateRuntimeType(ReturnType, Cursor.getIndex());
  if (!Cursor.at(TokenKind::GlobalName)) {
    error(DiagnosticID::err_expected_global, Cursor.getIndex());
    return;
  }
  std::string Name = stripSigil(Cursor.spelling());
  TokenIndex NameIndex = Cursor.getIndex();
  if (llvm::StringRef(Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, NameIndex, {Name});
  if (llvm::StringRef(Name).starts_with("llvm.")) {
    llvm::Intrinsic::ID Intrinsic = llvm::Intrinsic::lookupIntrinsicID(Name);
    if (Intrinsic == llvm::Intrinsic::not_intrinsic) {
      error(DiagnosticID::err_invalid_intrinsic, NameIndex, {Name});
    } else {
      llvm::StringRef Triple = Options.TargetTriple;
      auto CheckTarget = [&](llvm::StringRef Prefix, llvm::StringRef Arch) {
        if (llvm::StringRef(Name).starts_with(Prefix) &&
            !Triple.starts_with(Arch))
          error(DiagnosticID::err_invalid_intrinsic, NameIndex,
                {Name + " is not available for target " + Triple.str()});
      };
      CheckTarget("llvm.x86.", "x86_64");
      CheckTarget("llvm.aarch64.", "aarch64");
      CheckTarget("llvm.riscv.", "riscv");
    }
  }
  if (GlobalNames.count(Name) || AliasNames.contains(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  Cursor.advance();
  // Template arguments on a definition are not part of ordinary function
  // syntax; skip them and diagnose later in the template path.
  if (Cursor.at(TokenKind::Less)) {
    unsigned Depth = 0;
    do {
      if (Cursor.at(TokenKind::Less))
        ++Depth;
      else if (Cursor.at(TokenKind::Greater))
        --Depth;
      Cursor.advance();
    } while (!Cursor.atEnd() && Depth != 0);
  }

  llvm::SmallVector<semir::TypeId, 0> ParamTypes;
  llvm::SmallVector<std::string, 0> ParamNames;
  llvm::SmallVector<TokenIndex, 0> ParamLocations;
  llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0> ParamAttrs;
  bool VarArg = false;
  NodeId ParameterListNode;
  for (NodeId Child : this->syntax().Tree.children(Node))
    if (this->syntax().Tree.getNodeKind(Child) == NodeKind::ParameterList)
      ParameterListNode = Child;
  if (ParameterListNode.isValid()) {
    if (!expect(Cursor, TokenKind::LParen, "("))
      return;
    for (uint32_t I = this->syntax()
                          .Tree.getTokenIndex(ParameterListNode)
                          .getRawEncoding();
         I <= this->syntax()
                  .Tree.getEndTokenIndex(ParameterListNode)
                  .getRawEncoding();
         ++I)
      if (this->syntax().Tokens.getToken(TokenIndex(I)).Kind ==
          TokenKind::Ellipsis)
        VarArg = true;
    for (NodeId Parameter : this->syntax().Tree.children(ParameterListNode)) {
      if (this->syntax().Tree.getNodeKind(Parameter) != NodeKind::Parameter)
        continue;
      llvm::SmallVector<semir::AttributeId, 0> Attrs;
      NodeId TypeNode;
      for (NodeId Child : this->syntax().Tree.children(Parameter)) {
        NodeKind Kind = this->syntax().Tree.getNodeKind(Child);
        if (Kind == NodeKind::AttributeList) {
          TokenCursor AttributeCursor(
              this->syntax().Tokens, this->syntax().Tree.getTokenIndex(Child),
              this->syntax().Tree.getEndTokenIndex(Child));
          parseAttributes(AttributeCursor, Attrs, false);
        } else if (Kind == NodeKind::Type) {
          if (this->syntax().Tree.getTokenIndex(Child) ==
              this->syntax().Tree.getTokenIndex(Parameter))
            TypeNode = Child;
        }
      }
      semir::TypeId ParamType = Module.VoidType;
      if (TypeNode.isValid()) {
        TokenCursor TypeCursor(this->syntax().Tokens,
                               this->syntax().Tree.getTokenIndex(TypeNode),
                               this->syntax().Tree.getEndTokenIndex(TypeNode));
        ParamType = parseType(TypeCursor);
      }
      std::string ParamName;
      // The parameter name follows the type and any attributes. Type names
      // and typed attribute payloads are also LocalName tokens, so only
      // accept a LocalName at the top level after the type.
      uint32_t NameStart =
          this->syntax().Tree.getTokenIndex(Parameter).getRawEncoding();
      if (TypeNode.isValid())
        NameStart =
            this->syntax().Tree.getEndTokenIndex(TypeNode).getRawEncoding() + 1;
      unsigned NameDepth = 0;
      for (uint32_t I = NameStart;
           I <=
           this->syntax().Tree.getEndTokenIndex(Parameter).getRawEncoding();
           ++I) {
        TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
        if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket) {
          ++NameDepth;
          continue;
        }
        if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket) {
          if (NameDepth != 0)
            --NameDepth;
          continue;
        }
        if (Kind == TokenKind::LocalName && NameDepth == 0)
          ParamName =
              stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(I)));
      }
      validateRuntimeType(ParamType, Cursor.getIndex());
      ParamTypes.push_back(ParamType);
      ParamNames.push_back(ParamName);
      ParamLocations.push_back(
          TypeNode.isValid() ? this->syntax().Tree.getTokenIndex(TypeNode)
                             : this->syntax().Tree.getTokenIndex(Parameter));
      ParamAttrs.push_back(std::move(Attrs));
    }
    Cursor.advanceTo(TokenIndex(this->syntax()
                                    .Tree.getEndTokenIndex(ParameterListNode)
                                    .getRawEncoding() +
                                1));
  } else if (expect(Cursor, TokenKind::LParen, "(")) {
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      if (Cursor.at(TokenKind::Ellipsis)) {
        VarArg = true;
        Cursor.advance();
        break;
      }
      llvm::SmallVector<semir::AttributeId, 0> Attrs;
      while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
             !isTypeKeyword(Cursor.spelling()))
        if (semir::AttributeId Attr = parseSingleAttribute(Cursor);
            Attr.isValid())
          Attrs.push_back(Attr);
      TokenIndex ParamTypeLocation = Cursor.getIndex();
      semir::TypeId ParamType = parseType(Cursor);
      while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
             !Cursor.at(TokenKind::LocalName) &&
             !isTypeKeyword(Cursor.spelling())) {
        if (semir::AttributeId Attr = parseSingleAttribute(Cursor);
            Attr.isValid())
          Attrs.push_back(Attr);
        else
          break;
      }
      std::string ParamName;
      if (Cursor.at(TokenKind::LocalName)) {
        ParamName = stripSigil(Cursor.spelling());
        Cursor.advance();
      }
      validateRuntimeType(ParamType, Cursor.getIndex());
      ParamTypes.push_back(ParamType);
      ParamNames.push_back(ParamName);
      ParamLocations.push_back(ParamTypeLocation);
      ParamAttrs.push_back(std::move(Attrs));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    expect(Cursor, TokenKind::RParen, ")");
  }

  // Parameters, instruction results, and block labels share LLVM's single
  // local value namespace. Reject duplicates at the signature instead of
  // letting the later definition silently shadow the earlier one.
  llvm::StringSet<> SeenParamNames;
  for (size_t I = 0; I != ParamNames.size(); ++I) {
    if (ParamNames[I].empty() || SeenParamNames.insert(ParamNames[I]).second)
      continue;
    TokenIndex Location =
        I < ParamLocations.size() ? ParamLocations[I] : NameIndex;
    error(DiagnosticID::err_duplicate_definition, Location, {ParamNames[I]});
  }

  semir::TypeId FunctionType =
      Module.Types.addFunction(ReturnType, ParamTypes, VarArg);
  // LLVM rejects label and metadata returns and void, label, and function
  // parameters. Diagnose them at the signature instead of letting the type
  // builder or lowering assert.
  validateTypePosition(ReturnType, TypePosition::Return, ReturnTypeLocation);
  for (size_t I = 0; I != ParamTypes.size(); ++I)
    if (I < ParamLocations.size())
      validateTypePosition(ParamTypes[I], TypePosition::Parameter,
                           ParamLocations[I]);
  if (llvm::StringRef(Name).starts_with("llvm."))
    validateIntrinsicSignature(FunctionType, Name, NameIndex);
  semir::Function Function;
  Function.Name = Module.Names.add(Name);
  Function.Type = FunctionType;
  Function.Link = Linkage;
  Function.Vis = Visibility;
  Function.DLLStorage = DllStorage;
  Function.CC = Cc;
  Function.IsDeclaration = !IsDefinition;
  Function.IsExternal = !IsDefinition;
  Function.IsExported = IsPublic;
  Function.DsoLocal = DsoLocal;
  Function.UnnamedAddr = HeaderUnnamedAddr;
  Function.ReturnAttributes = std::move(ReturnAttrs);
  {
    SourceLocation SourceLocation = this->syntax().Tokens.getLocation(
        this->syntax().Tree.getTokenIndex(Node));
    LineCol LineCol = SourceManagerRef.getLineCol(SourceLocation);
    Function.DebugLine = LineCol.Line;
    Function.DebugColumn = LineCol.Column;
    Function.DebugSource = SourceLocation;
  }

  if (ImportedSymbols.contains(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  if (!FunctionNames.count(Name)) {
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    FunctionNames[Name] = Id;
    Info.ID = Id;
  } else {
    Info.ID = FunctionNames[Name];
    semir::Function &Existing = Module.Functions[Info.ID.getRawEncoding()];
    if (Existing.IsDeclaration && Existing.IsExternal) {
      // The definition supersedes the forward declaration. Replace the whole
      // record so attributes, metadata attachments, linkage properties, and
      // the signature all come from the definition instead of leaking from
      // the declaration.
      Existing = Function;
    } else {
      error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    }
  }

  semir::Function &Stored = Module.Functions[Info.ID.getRawEncoding()];
  for (size_t I = 0; I != ParamTypes.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, ParamTypes[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add(ParamNames[I]));
    Stored.ParamAttributes.push_back(std::move(ParamAttrs[I]));
    Info.ParamNames.push_back(std::move(ParamNames[I]));
  }

  // Function-level attributes and trailing syntax.
  while (!Cursor.atEnd() && !(IsDefinition && Cursor.at(TokenKind::LBrace))) {
    if (ConsumeAttributeNodes(Stored.Attributes, IsDefinition))
      continue;
    if (Cursor.atKeyword("fastmath") &&
        Cursor.peek(1).Kind == TokenKind::LParen) {
      uint16_t Flags = 0;
      parseFastMath(Cursor, Flags);
      Stored.HasFastMathDefaults = true;
      Stored.FastMathFlags = Flags;
      continue;
    }
    if (Cursor.atKeyword("align") &&
        (Cursor.peek(1).Kind == TokenKind::Integer ||
         Cursor.peek(1).Kind == TokenKind::LParen)) {
      // Function alignment is a function property in LLVM, not an attribute.
      semir::AttributeId Attr = parseSingleAttribute(Cursor);
      if (Attr.isValid())
        Stored.Alignment = Module.Attributes.get(Attr).Value;
      continue;
    }
    if (Cursor.atKeyword("prefalign") &&
        Cursor.peek(1).Kind == TokenKind::LParen) {
      // Preferred alignment is a function property in LLVM, not an attribute.
      TokenIndex Location = Cursor.getIndex();
      Cursor.advance(2);
      uint64_t Value = 0;
      bool Parsed = Cursor.at(TokenKind::Integer) &&
                    !Cursor.spelling().getAsInteger(10, Value);
      if (Cursor.at(TokenKind::Integer))
        Cursor.advance();
      Cursor.consume(TokenKind::RParen);
      if (!Parsed || !isValidAlignment(Value))
        error(DiagnosticID::err_invalid_attribute, Location,
              {"preferred alignment must be a non-zero power of two"});
      else
        Stored.PreferredAlignment = Value;
      continue;
    }
    if (Cursor.at(TokenKind::AttrGroup) || Cursor.at(TokenKind::String) ||
        (Cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(Cursor.spelling()))) {
      llvm::SmallVector<semir::AttributeId, 0> Parsed;
      parseAttributes(Cursor, Parsed, IsDefinition);
      Stored.Attributes.append(Parsed.begin(), Parsed.end());
      continue;
    }
    if (Cursor.atKeyword("addrspace")) {
      Cursor.advance();
      expect(Cursor, TokenKind::LParen, "(");
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        Stored.AddressSpace = static_cast<uint32_t>(Value);
        Cursor.advance();
      }
      expect(Cursor, TokenKind::RParen, ")");
      continue;
    }
    if (Cursor.atKeyword("section")) {
      Cursor.advance();
      Stored.Section = Module.Names.add(parseString(Cursor));
      continue;
    }
    if (Cursor.atKeyword("partition")) {
      Cursor.advance();
      Stored.Partition = Module.Names.add(parseString(Cursor));
      continue;
    }
    if (Cursor.atKeyword("comdat")) {
      Cursor.advance();
      if (Cursor.at(TokenKind::LParen)) {
        Cursor.advance();
        std::string Comdat = stripSigil(Cursor.spelling());
        Cursor.advance();
        Cursor.consume(TokenKind::RParen);
        Stored.Comdat = Module.Names.add(Comdat);
      } else {
        Stored.Comdat = Module.Names.add(stripSigil(Cursor.spelling()));
        Cursor.advance();
      }
      continue;
    }
    if (Cursor.atKeyword("unnamed_addr")) {
      Stored.UnnamedAddr = 1;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("local_unnamed_addr")) {
      Stored.UnnamedAddr = 2;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("dso_local")) {
      Stored.DsoLocal = true;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("dso_preemptable")) {
      Stored.DsoLocal = false;
      Cursor.advance();
      continue;
    }
    if (Cursor.at(TokenKind::MetadataName)) {
      parseMetadataAttachment(Cursor, Stored.MetadataAttachments);
      continue;
    }
    if (Cursor.atKeyword("gc")) {
      Cursor.advance();
      if (Cursor.at(TokenKind::String))
        Stored.GC = Module.Names.add(unquote(Cursor.spelling()));
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("prefix") || Cursor.atKeyword("prologue")) {
      bool Prefix = Cursor.atKeyword("prefix");
      Cursor.advance();
      auto Constant = parseTypedConstant(Cursor);
      if (Prefix)
        Stored.PrefixData = Constant.second;
      else
        Stored.PrologueData = Constant.second;
      continue;
    }
    if (Cursor.atKeyword("personality")) {
      Cursor.advance();
      // The personality is a full typed constant, not a name. Parsing only up
      // to the next global name used to swallow `ptr null` and bind whatever
      // symbol followed it, such as the first callee in the body.
      TokenIndex PersonalityLocation = Cursor.getIndex();
      auto Personality = parseTypedConstant(Cursor);
      if (!Personality.first.isValid()) {
        error(DiagnosticID::err_invalid_constant, PersonalityLocation,
              {"personality expects a typed constant"});
      } else if (Module.Types.get(Personality.first).Kind !=
                 semir::TypeKind::Pointer) {
        error(DiagnosticID::err_invalid_constant, PersonalityLocation,
              {"personality must have pointer type"});
      } else if (Personality.second.isValid()) {
        const semir::Constant &Record =
            Module.Constants.get(Personality.second);
        if (Record.Kind == semir::ConstantKind::Null) {
          Stored.PersonalityIsNull = true;
        } else if (Record.Kind == semir::ConstantKind::Function) {
          Stored.Personality = Module.Functions[Record.Data0].Name;
        } else {
          error(DiagnosticID::err_invalid_constant, PersonalityLocation,
                {"personality must be a function or null"});
        }
      }
      continue;
    }
    if (Cursor.atKeyword("readwrite")) {
      error(DiagnosticID::err_invalid_attribute, Cursor.getIndex(),
            {"'readwrite' is not a valid LLVM 24 attribute; use memory(...)"});
      Cursor.advance();
      continue;
    }
    Cursor.advance();
  }

  // Function alignment is a function property in LLVM, not an attribute, so
  // move it out of the attribute list before lowering.
  for (size_t I = 0; I != Stored.Attributes.size();) {
    const semir::Attribute &Attr = Module.Attributes.get(Stored.Attributes[I]);
    if (Attr.Kind != semir::AttributeKind::Alignment) {
      ++I;
      continue;
    }
    Stored.Alignment = Attr.Value;
    Stored.Attributes.erase(Stored.Attributes.begin() + I);
  }

  if (Stored.DLLStorage != semir::DLLStorageClass::Default) {
    if (Linkage == semir::Linkage::Internal ||
        Linkage == semir::Linkage::Private)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"local linkage cannot have a DLL storage class"});
    else if (Stored.DLLStorage == semir::DLLStorageClass::Import &&
             IsDefinition)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"dllimport requires a function declaration"});
  }
  validateAttributePlacement(Stored.ReturnAttributes, AttributePosition::Return,
                             NameIndex);
  for (const auto &ParameterAttributes : Stored.ParamAttributes)
    validateAttributePlacement(ParameterAttributes,
                               AttributePosition::Parameter, NameIndex);
  validateAttributePlacement(Stored.Attributes, AttributePosition::Function,
                             NameIndex);
  validateTargetAttributeTargets(Stored.ReturnAttributes, NameIndex);
  validateTargetAttributeTargets(Stored.Attributes, NameIndex);
  for (const auto &ParameterAttributes : Stored.ParamAttributes)
    validateTargetAttributeTargets(ParameterAttributes, NameIndex);
  applyLLVMTargetAttributes(Stored);

  bool StrictFp = false;
  for (semir::AttributeId Id : Stored.Attributes)
    if (Module.Names.get(Module.Attributes.get(Id).Name) == "strictfp")
      StrictFp = true;
  if (StrictFp && Stored.HasFastMathDefaults) {
    error(DiagnosticID::err_conflicting_attributes, Node,
          {"strictfp", "fastmath"});
    Stored.HasFastMathDefaults = false;
    Stored.FastMathFlags = 0;
  }

  if (IsDefinition) {
    if (!Cursor.at(TokenKind::LBrace)) {
      error(DiagnosticID::err_expected_token, Cursor.getIndex(),
            {"{", Cursor.spelling().str()});
      Info.HasBody = false;
    } else {
      Info.BodyOpen = Cursor.getIndex();
      Info.BodyEnd = this->syntax().Tree.getEndTokenIndex(Node);
      Info.HasBody = true;
    }
  }

  if (hasAttribute(Node, "c_export")) {
    if (!IsDefinition)
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_export] requires a function definition"});
    else if (Linkage == semir::Linkage::Internal ||
             Linkage == semir::Linkage::Private)
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_export] requires external linkage"});
    else {
      std::string Cname = getAttributeString(Node, "c_export");
      if (Cname.empty() || Cname == "c_export")
        Cname = Module.Names.get(Stored.Name).str();
      if (!isValidCName(Cname)) {
        error(DiagnosticID::err_c_abi, Node,
              {"invalid C export name '" + Cname + "'"});
      } else if (CLinkNames.count(Cname)) {
        error(
            DiagnosticID::err_c_abi, Node,
            {"C name '" + Cname + "' is already used by " + CLinkNames[Cname]});
      } else if (auto Clash = CIdentifierNames.find(Cname);
                 Clash != CIdentifierNames.end()) {
        error(DiagnosticID::err_c_abi, Node,
              {"C name '" + Cname + "' is already used by " + Clash->second});
      } else {
        CLinkNames[Cname] = "another exported symbol";
        Stored.HasCExport = true;
        Module.HasCExports = true;
        if (Cname != Module.Names.get(Stored.Name))
          Stored.CExportName = Module.Names.add(Cname);
      }
    }
  }
  if (hasAttribute(Node, "target")) {
    if (!IsDefinition)
      error(DiagnosticID::err_target_attribute, Node,
            {"#[target] is only allowed on function definitions"});
    else if (Stored.HasCExport)
      error(DiagnosticID::err_target_attribute, Node,
            {"#[target] cannot be combined with #[c_export]"});
    else {
      parseTargetAttribute(Node, Stored);
      validateTargetSettings(Node, Stored);
    }
  }
  bool IsTest = hasAttribute(Node, "test");
  bool IsIgnored = hasAttribute(Node, "ignore");
  if (IsTest) {
    Stored.IsTest = true;
    if (!IsDefinition) {
      error(DiagnosticID::err_invalid_attribute, Node,
            {"#[test] requires a function definition"});
    } else {
      const semir::Type &FunctionTypeRecord = Module.Types.get(Stored.Type);
      semir::TypeId ResultType(FunctionTypeRecord.Data0);
      bool HasTestSignature =
          FunctionTypeRecord.Kind == semir::TypeKind::Function &&
          FunctionTypeRecord.Data2 == 0 && FunctionTypeRecord.Flags == 0 &&
          Module.Types.get(ResultType).Kind == semir::TypeKind::Void;
      if (!HasTestSignature)
        error(DiagnosticID::err_invalid_attribute, Node,
              {"#[test] requires the signature 'void ()'"});
    }
  }
  if (IsIgnored) {
    if (!IsTest)
      error(DiagnosticID::err_invalid_attribute, Node,
            {"#[ignore] requires #[test]"});
    else
      Stored.IsTestIgnored = true;
  }
  llvm::StringRef TargetTriple = Options.TargetTriple;
  for (semir::AttributeId Attribute : Stored.Attributes) {
    llvm::StringRef Name =
        Module.Names.get(Module.Attributes.get(Attribute).Name);
    auto CheckTarget = [&](llvm::StringRef Prefix, llvm::StringRef Expected) {
      if (Name.starts_with(Prefix) && !TargetTriple.starts_with(Expected))
        error(DiagnosticID::err_target_attribute, Node,
              {"attribute '" + Name.str() + "' is not valid for target '" +
               TargetTriple.str() + "'"});
    };
    CheckTarget("aarch64_", "aarch64");
    CheckTarget("x86_", "x86_64");
    CheckTarget("riscv_", "riscv");
    CheckTarget("amdgpu_", "amdgcn");
  }
  applyDefaultAttributes(Stored);
  getCImporter().addTargetExtensionAttributes(Stored);
}

void Sema::Impl::parseFunctionBody(FunctionInfo &Info) {
  semir::Function &Function = Module.Functions[Info.ID.getRawEncoding()];
  NodeId Item = Info.Node;
  NamedValues.clear();
  NamedBlocks.clear();
  NamedBlockLabels.clear();
  semir::FunctionId SavedFunction = CurrentFunction;
  CurrentFunction = Info.ID;
  llvm::scope_exit RestoreFunction([&] { CurrentFunction = SavedFunction; });
  size_t SavedConstScopes = LocalConstScopes.size();
  LocalConstScopes.push_back(ConstScope{});
  llvm::scope_exit RestoreConstScopes(
      [&] { LocalConstScopes.resize(SavedConstScopes); });
  evaluateFunctionConstants(Info);

  // Add argument names before instructions.
  for (size_t I = 0; I != Info.ParamNames.size(); ++I) {
    if (!Info.ParamNames[I].empty() && I < Function.Params.size())
      NamedValues[Info.ParamNames[I]] = Function.Params[I];
  }

  // Pre-register blocks so forward branches and phi nodes resolve.
  const ParseTree &Tree = this->syntax().Tree;
  const TokenizedBuffer &Tokens = this->syntax().Tokens;
  auto BlockLabelName = [&](NodeId Block) -> std::string {
    TokenIndex LabelIndex = Tree.getTokenIndex(Block);
    bool HasLabel =
        LabelIndex.getRawEncoding() + 1 < Tokens.size() &&
        Tokens.getToken(TokenIndex(LabelIndex.getRawEncoding() + 1)).Kind ==
            TokenKind::Colon;
    if (!HasLabel)
      return {};
    return stripSigil(Tokens.getSpelling(LabelIndex));
  };
  struct BlockEntry {
    NodeId Child;
    semir::BlockId Block;
  };
  llvm::SmallVector<BlockEntry, 0> Blocks;
  NamedBlockLabels.reserve(Tree.getChildCount(Item));
  for (NodeId Child : Tree.children(Item)) {
    if (Tree.getNodeKind(Child) != NodeKind::BasicBlock)
      continue;
    TokenIndex LabelIndex = Tree.getTokenIndex(Child);
    std::string Label = BlockLabelName(Child);
    // Reserve above keeps these owning views stable. NamedBlocks is cleared
    // above, so it also detects duplicate labels.
    NamedBlockLabels.push_back(std::move(Label));
    llvm::StringRef StoredLabel = NamedBlockLabels.back();
    if (!StoredLabel.empty() && NamedValues.count(StoredLabel))
      error(DiagnosticID::err_duplicate_definition, LabelIndex,
            {StoredLabel.str()});
    auto Inserted = NamedBlocks.try_emplace(StoredLabel, semir::BlockId());
    if (!Inserted.second) {
      error(DiagnosticID::err_duplicate_definition, LabelIndex,
            {StoredLabel.str()});
      NamedBlockLabels.pop_back();
      continue;
    }
    semir::NameId Name = Module.Names.add(StoredLabel);
    semir::BlockId Block = Module.Blocks.add(Name, Info.ID);
    Function.Blocks.push_back(Block);
    Inserted.first->second = Block;
    Blocks.push_back({Child, Block});
  }

  if (Function.Blocks.empty()) {
    error(DiagnosticID::err_expected_token, Item,
          {"basic block", "function body"});
    return;
  }

  llvm::SmallVector<NodeId, 32> BlockInstructions;
  for (const BlockEntry &Entry : Blocks) {
    NodeId Child = Entry.Child;
    semir::BlockId Block = Entry.Block;
    llvm::SmallVector<semir::BlockId, 2> CheckBlocks{Block};
    bool SawTerminator = false;
    collectChildNodes(Tree, Child, BlockInstructions);
    for (NodeId Instruction : BlockInstructions) {
      if (!isInstructionEnabled(Instruction))
        continue;
      if (SawTerminator) {
        error(DiagnosticID::err_terminator_not_last, Instruction);
        continue;
      }
      TokenIndex InstructionStart = Tree.getTokenIndex(Instruction);
      TokenKind StartKind = Tokens.getToken(InstructionStart).Kind;
      if (StartKind == TokenKind::Identifier) {
        llvm::StringRef InstructionWord = Tokens.getSpelling(InstructionStart);
        if (InstructionWord == "const" || InstructionWord == "static_assert")
          continue;
      }
      if (StartKind == TokenKind::GlobalName &&
          InstructionStart.getRawEncoding() + 1 < Tokens.size() &&
          Tokens.getToken(TokenIndex(InstructionStart.getRawEncoding() + 1))
                  .Kind == TokenKind::Exclaim) {
        TokenCursor Invocation(Tokens, InstructionStart,
                               Tree.getEndTokenIndex(Instruction));
        std::string MacroName = stripSigil(Invocation.spelling());
        Invocation.advance(2);
        llvm::SmallVector<meta::Value, 4> Arguments;
        if (!parseProcMacroArguments(MacroName, Invocation, InstructionStart,
                                     Arguments))
          continue;
        size_t InsertIndex = Module.Blocks.get(Block).Insts.size();
        executeProcMacroWithArguments(MacroName, Arguments, Block, InsertIndex,
                                      InstructionStart);
        if (ActiveSplitContinuation.isValid()) {
          Block = ActiveSplitContinuation;
          ActiveSplitContinuation = semir::BlockId();
          CheckBlocks.push_back(Block);
        }
        const semir::Block &Current = Module.Blocks.get(Block);
        if (!Current.Insts.empty() &&
            semir::isTerminator(Module.Insts.get(Current.Insts.back()).Kind))
          SawTerminator = true;
        continue;
      }
      parseInstruction(Instruction, Info, Block);
      if (isTerminatorNode(Instruction))
        SawTerminator = true;
    }
    for (semir::BlockId Check : CheckBlocks) {
      const semir::Block &Record = Module.Blocks.get(Check);
      if (!Record.Insts.empty() &&
          semir::isTerminator(Module.Insts.get(Record.Insts.back()).Kind))
        continue;
      std::string Label = BlockLabelName(Child);
      error(DiagnosticID::err_expected_terminator, Child,
            {Label.empty() ? "entry" : Label});
    }
  }
}

void Sema::Impl::parseInstruction(NodeId Node, const FunctionInfo &Info,
                                  semir::BlockId Block) {
  ActiveFunctionInfo = &Info;
  InstructionParserContext Context{Module,
                                   Module.Functions[Info.ID.getRawEncoding()],
                                   this->syntax().Tokens,
                                   this->syntax().Tree,
                                   SourceManagerRef,
                                   *this,
                                   NamedValues,
                                   MetadataDefs,
                                   FileFastMathSeen,
                                   FileFastMathFlags};
  InstructionParser Parser(Context);
  Parser.parse(Node, Block);
  ActiveFunctionInfo = nullptr;
}

// The predicate names are used by lowering; keep them in one place.

} // namespace pllvm
