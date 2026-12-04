// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

semir::ValueId Sema::Impl::makeConstantValue(semir::TypeId Type,
                                             semir::ConstantId Constant) {
  return Module.Values.add(semir::ValueKind::Constant, Type,
                           Constant.getRawEncoding());
}

semir::ValueId Sema::Impl::makeBlockValue(semir::BlockId Block) {
  return Module.Values.add(semir::ValueKind::BasicBlock, Module.LabelType,
                           Block.getRawEncoding());
}

void Sema::Impl::resolveDeferredLocal(semir::FunctionId Function,
                                      llvm::StringRef Name,
                                      semir::ValueId Definition) {
  auto FunctionIt = DeferredLocalUses.find(Function.getRawEncoding());
  if (FunctionIt == DeferredLocalUses.end())
    return;
  auto UseIt = FunctionIt->second.find(Name);
  if (UseIt == FunctionIt->second.end())
    return;
  const semir::Value &Defined = Module.Values.get(Definition);
  for (const DeferredLocalUse &Use : UseIt->second) {
    semir::Value &Placeholder = Module.Values.get(Use.Placeholder);
    if (!sameType(Placeholder.Type, Defined.Type)) {
      error(DiagnosticID::err_type_mismatch, Use.Location,
            {typeSpelling(Placeholder.Type), typeSpelling(Defined.Type)});
      continue;
    }
    Placeholder.Kind = Defined.Kind;
    Placeholder.Data = Defined.Data;
  }
  FunctionIt->second.erase(UseIt);
  if (FunctionIt->second.empty())
    DeferredLocalUses.erase(FunctionIt);
}

void Sema::Impl::reportUnresolvedDeferredLocals() {
  for (auto &Function : DeferredLocalUses)
    for (auto &Entry : Function.second)
      for (const DeferredLocalUse &Use : Entry.second)
        error(DiagnosticID::err_unknown_symbol, Use.Location,
              {Entry.getKey().str()});
  DeferredLocalUses.clear();
}

semir::ValueId Sema::Impl::lookupValue(llvm::StringRef Name, TokenIndex Index,
                                       semir::TypeId Expected) {
  auto It = NamedValues.find(Name);
  if (It != NamedValues.end())
    return It->second;
  // Block labels are values in branch and block-list positions only. A phi
  // incoming value or another ordinary operand that names a block must stay a
  // forward value reference; returning the block here would make lowering
  // produce a label where the operand type expects a scalar.
  if (Expected.isValid() &&
      Module.Types.get(Expected).Kind == semir::TypeKind::Label) {
    auto BlockIt = NamedBlocks.find(Name);
    if (BlockIt != NamedBlocks.end())
      return makeBlockValue(BlockIt->second);
  }
  if (CurrentFunction.isValid() && Expected.isValid()) {
    // A phi value may be defined by a later block in the same function.
    // Record the use and patch the placeholder when the definition appears.
    semir::ValueId Placeholder = makeConstantValue(
        Expected,
        Module.Constants.addSimple(semir::ConstantKind::Undef, Expected));
    DeferredLocalUses[CurrentFunction.getRawEncoding()][Name].push_back(
        DeferredLocalUse{Placeholder, Index});
    return Placeholder;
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

semir::ConstantId Sema::Impl::parseConstant(semir::TypeId Type,
                                            TokenCursor &Cursor,
                                            unsigned Depth) {
  if (Cursor.at(TokenKind::GlobalName) &&
      Cursor.peek(1).Kind == TokenKind::Less &&
      hasTemplate(stripSigil(Cursor.spelling())))
    return parseTemplateReference(Type, Cursor, Depth);
  TokenIndex Next;
  NodeId Node = parseConstantNode(this->syntax().Tree, this->syntax().Tokens,
                                  Cursor.getIndex(), Cursor.getEnd(), Next);
  if (!Node.isValid()) {
    error(DiagnosticID::err_unexpected_eof, Cursor.getIndex());
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  Cursor.advanceTo(Next);
  return lowerConstant(Node, Type, Depth);
}

semir::ValueId Sema::Impl::parseValue(semir::TypeId Type, TokenCursor &Cursor,
                                      unsigned Depth) {
  if (Module.Types.get(Type).Kind == semir::TypeKind::Metadata) {
    semir::MetadataId Metadata = parseMetadataOperand(Cursor, Depth);
    semir::Value Value;
    Value.Kind = semir::ValueKind::Metadata;
    Value.Type = Type;
    Value.Data = Metadata.getRawEncoding();
    return Module.Values.add(Value.Kind, Value.Type, Value.Data);
  }
  TokenIndex Next;
  NodeId Node = parseValueNode(this->syntax().Tree, this->syntax().Tokens,
                               Cursor.getIndex(), Cursor.getEnd(), Next);
  if (!Node.isValid()) {
    error(DiagnosticID::err_unexpected_eof, Cursor.getIndex());
    return makeConstantValue(
        Type, Module.Constants.addSimple(semir::ConstantKind::Undef, Type));
  }
  TokenIndex Start = this->syntax().Tree.getTokenIndex(Node);
  TokenKind Kind = this->syntax().Tokens.getToken(Start).Kind;
  bool Leaf = this->syntax().Tree.getNode(Node).Flags ==
              static_cast<uint16_t>(ConstantNodeKind::Leaf);
  std::string NameStorage;
  llvm::StringRef Name;
  if (Leaf && (Kind == TokenKind::LocalName || Kind == TokenKind::GlobalName ||
               Kind == TokenKind::MetaName))
    Name = stripSigilRef(this->syntax().Tokens.getSpelling(Start), NameStorage);
  if (Leaf && Kind == TokenKind::GlobalName &&
      Start.getRawEncoding() + 1 < this->syntax().Tokens.size() &&
      this->syntax()
              .Tokens.getToken(TokenIndex(Start.getRawEncoding() + 1))
              .Kind == TokenKind::Less &&
      hasTemplate(Name)) {
    TokenCursor ReferenceCursor(this->syntax().Tokens, Start, Cursor.getEnd());
    semir::ConstantId Constant =
        parseTemplateReference(Type, ReferenceCursor, Depth);
    Cursor.advanceTo(ReferenceCursor.getIndex());
    return makeConstantValue(Module.Constants.get(Constant).Type, Constant);
  }
  semir::ValueId Result;
  if (Leaf && Kind == TokenKind::LocalName) {
    Result = lookupValue(Name, Start, Type);
  } else if (Leaf && Kind == TokenKind::GlobalName) {
    Result = lookupGlobal(Name, Start, Type);
  } else if (Leaf && Kind == TokenKind::MetaName) {
    if (auto Value = getConstValue(Name))
      Result = makeConstantValue(Type, *Value);
    else {
      error(DiagnosticID::err_unknown_symbol, Start, {Name.str()});
      Result = makeConstantValue(
          Type, Module.Constants.addSimple(semir::ConstantKind::Undef, Type));
    }
  } else {
    semir::ConstantId Constant = lowerConstant(Node, Type, Depth);
    Result = makeConstantValue(Module.Constants.get(Constant).Type, Constant);
  }
  Cursor.advanceTo(Next);
  return Result;
}

semir::Opcode Sema::Impl::parseOpcode(llvm::StringRef Spelling) const {
  return llvm::StringSwitch<semir::Opcode>(Spelling)
      .Case("ret", semir::Opcode::Ret)
      .Cases({"br"}, semir::Opcode::Br)
      .Case("switch", semir::Opcode::Switch)
      .Case("indirectbr", semir::Opcode::IndirectBr)
      .Case("invoke", semir::Opcode::Invoke)
      .Case("callbr", semir::Opcode::CallBr)
      .Case("resume", semir::Opcode::Resume)
      .Case("unreachable", semir::Opcode::Unreachable)
      .Case("fneg", semir::Opcode::FNeg)
      .Case("add", semir::Opcode::Add)
      .Case("fadd", semir::Opcode::FAdd)
      .Case("sub", semir::Opcode::Sub)
      .Case("fsub", semir::Opcode::FSub)
      .Case("mul", semir::Opcode::Mul)
      .Case("fmul", semir::Opcode::FMul)
      .Case("udiv", semir::Opcode::UDiv)
      .Case("sdiv", semir::Opcode::SDiv)
      .Case("fdiv", semir::Opcode::FDiv)
      .Case("urem", semir::Opcode::URem)
      .Case("srem", semir::Opcode::SRem)
      .Case("frem", semir::Opcode::FRem)
      .Case("shl", semir::Opcode::Shl)
      .Case("lshr", semir::Opcode::LShr)
      .Case("ashr", semir::Opcode::AShr)
      .Case("and", semir::Opcode::And)
      .Case("or", semir::Opcode::Or)
      .Case("xor", semir::Opcode::Xor)
      .Case("extractelement", semir::Opcode::ExtractElement)
      .Case("insertelement", semir::Opcode::InsertElement)
      .Case("shufflevector", semir::Opcode::ShuffleVector)
      .Case("extractvalue", semir::Opcode::ExtractValue)
      .Case("insertvalue", semir::Opcode::InsertValue)
      .Case("alloca", semir::Opcode::Alloca)
      .Case("load", semir::Opcode::Load)
      .Case("store", semir::Opcode::Store)
      .Case("fence", semir::Opcode::Fence)
      .Case("cmpxchg", semir::Opcode::CmpXchg)
      .Case("atomicrmw", semir::Opcode::AtomicRMW)
      .Case("getelementptr", semir::Opcode::GetElementPtr)
      .Case("trunc", semir::Opcode::Trunc)
      .Case("zext", semir::Opcode::ZExt)
      .Case("sext", semir::Opcode::SExt)
      .Case("fptrunc", semir::Opcode::FPTrunc)
      .Case("fpext", semir::Opcode::FPExt)
      .Case("fptoui", semir::Opcode::FPToUI)
      .Case("fptosi", semir::Opcode::FPToSI)
      .Case("uitofp", semir::Opcode::UIToFP)
      .Case("sitofp", semir::Opcode::SIToFP)
      .Case("ptrtoint", semir::Opcode::PtrToInt)
      .Case("ptrtoaddr", semir::Opcode::PtrToAddr)
      .Case("inttoptr", semir::Opcode::IntToPtr)
      .Case("bitcast", semir::Opcode::BitCast)
      .Case("addrspacecast", semir::Opcode::AddrSpaceCast)
      .Case("icmp", semir::Opcode::ICmp)
      .Case("fcmp", semir::Opcode::FCmp)
      .Case("phi", semir::Opcode::Phi)
      .Case("select", semir::Opcode::Select)
      .Case("call", semir::Opcode::Call)
      .Case("va_arg", semir::Opcode::VAArg)
      .Case("landingpad", semir::Opcode::LandingPad)
      .Case("catchpad", semir::Opcode::CatchPad)
      .Case("cleanuppad", semir::Opcode::CleanupPad)
      .Case("cleanupret", semir::Opcode::CleanupRet)
      .Case("catchret", semir::Opcode::CatchRet)
      .Case("catchswitch", semir::Opcode::CatchSwitch)
      .Case("freeze", semir::Opcode::Freeze)
      .Case("dso_local_equivalent", semir::Opcode::DsoLocalEquivalent)
      .Case("no_cfi", semir::Opcode::NoCFI)
      .Case("ptrauth", semir::Opcode::PtrAuth)
      .Default(semir::Opcode::Unreachable);
}

bool Sema::Impl::parseFastMathFlags(TokenCursor &Cursor, uint16_t &Flags) {
  bool Any = false;
  if (Cursor.atKeyword("none")) {
    Flags = 0;
    Cursor.advance();
    return true;
  }
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
    if (Cursor.atKeyword("fast"))
      Flags |= FMFFast;
    else if (Cursor.atKeyword("nnan"))
      Flags |= FMFNoNaNs;
    else if (Cursor.atKeyword("ninf"))
      Flags |= FMFNoInfs;
    else if (Cursor.atKeyword("nsz"))
      Flags |= FMFNoSignedZeros;
    else if (Cursor.atKeyword("arcp"))
      Flags |= FMFAllowReciprocal;
    else if (Cursor.atKeyword("contract"))
      Flags |= FMFAllowContract;
    else if (Cursor.atKeyword("afn"))
      Flags |= FMFApproxFunc;
    else if (Cursor.atKeyword("reassoc"))
      Flags |= FMFReassoc;
    else {
      Cursor.advance();
      continue;
    }
    Any = true;
    Cursor.advance();
  }
  return Any;
}

bool Sema::Impl::parseFastMath(TokenCursor &Cursor, uint16_t &Flags) {
  if (Cursor.atKeyword("fastmath") &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    Cursor.advance(2);
    bool Parsed = parseFastMathFlags(Cursor, Flags);
    Cursor.consume(TokenKind::RParen);
    return Parsed;
  }
  bool Any = false;
  while (true) {
    uint16_t Previous = Flags;
    if (Cursor.atKeyword("fast"))
      Flags |= FMFFast;
    else if (Cursor.atKeyword("nnan"))
      Flags |= FMFNoNaNs;
    else if (Cursor.atKeyword("ninf"))
      Flags |= FMFNoInfs;
    else if (Cursor.atKeyword("nsz"))
      Flags |= FMFNoSignedZeros;
    else if (Cursor.atKeyword("arcp"))
      Flags |= FMFAllowReciprocal;
    else if (Cursor.atKeyword("contract"))
      Flags |= FMFAllowContract;
    else if (Cursor.atKeyword("afn"))
      Flags |= FMFApproxFunc;
    else if (Cursor.atKeyword("reassoc"))
      Flags |= FMFReassoc;
    else
      break;
    if (Flags != Previous)
      Any = true;
    Cursor.advance();
  }
  return Any;
}

void Sema::Impl::prepareFastMathDefault() {
  bool Seen = false;
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::ModuleItem)
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    if (!Cursor.consumeKeyword("fastmath_default"))
      continue;
    if (Seen) {
      error(DiagnosticID::err_duplicate_attribute, Item, {"fastmath_default"});
      continue;
    }
    Seen = true;
    if (Item != Parsed.Items.front())
      error(DiagnosticID::err_invalid_attribute, Item,
            {"fastmath_default must appear before other items"});
    if (!Cursor.consume(TokenKind::LParen)) {
      error(DiagnosticID::err_expected_token, Cursor.getIndex(),
            {"(", Cursor.spelling().str()});
      continue;
    }
    uint16_t Flags = 0;
    bool Any = parseFastMathFlags(Cursor, Flags);
    if (!Any)
      error(DiagnosticID::err_invalid_attribute, Item,
            {"fastmath_default requires at least one flag or 'none'"});
    Cursor.consume(TokenKind::RParen);
    FileFastMathSeen = true;
    FileFastMathFlags = Flags;
  }
}

std::string Sema::Impl::sourceText(const TokenizedBuffer &Tokens,
                                   TokenIndex Begin, TokenIndex End) {
  std::string Text;
  uint32_t PreviousLine = 0;
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    TokenIndex Index(I);
    uint32_t Line = Tokens.getLine(Index);
    if (!Text.empty())
      Text += Line != PreviousLine ? '\n' : ' ';
    Text += Tokens.getSpelling(Index).str();
    PreviousLine = Line;
  }
  return Text;
}

std::string Sema::Impl::templateSourceText(const TemplateDef &Definition) {
  return definitionSourceText(Definition.File ? *Definition.File : Parsed,
                              Definition.Node);
}

std::string Sema::Impl::definitionSourceText(const ParsedFile &File,
                                             NodeId Node) {
  const TokenizedBuffer &Tokens = File.Tokens;
  TokenIndex Begin = File.Tree.getTokenIndex(Node);
  uint32_t Position = Begin.getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (Tokens.getToken(TokenIndex(Close)).Kind != TokenKind::RBracket)
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      TokenKind Kind = Tokens.getToken(TokenIndex(Open)).Kind;
      if (Kind == TokenKind::RBracket)
        ++Depth;
      else if (Kind == TokenKind::LBracket) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 ||
        Tokens.getToken(TokenIndex(Open - 1)).Kind != TokenKind::Hash)
      break;
    Begin = TokenIndex(Open - 1);
    Position = Open - 1;
  }
  TokenIndex End = File.Tree.getEndTokenIndex(Node);
  std::string Text;
  for (NodeId Item : File.Items) {
    NodeKind Kind = File.Tree.getNodeKind(Item);
    if (Kind != NodeKind::MetadataDefinition && Kind != NodeKind::NamedMetadata)
      continue;
    Text += sourceText(Tokens, File.Tree.getTokenIndex(Item),
                       File.Tree.getEndTokenIndex(Item));
    Text += "\n";
  }
  uint32_t PreviousLine = 0;
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    TokenIndex Index(I);
    const Token &Token = Tokens.getToken(Index);
    uint32_t Line = Tokens.getLine(Index);
    if (!Text.empty())
      Text += Line != PreviousLine ? '\n' : ' ';
    if (Token.Kind == TokenKind::AttrGroup) {
      unsigned Group = 0;
      llvm::StringRef Number = Tokens.getSpelling(Index).drop_front();
      Number.getAsInteger(10, Group);
      auto Found = AttributeGroups.find(Group);
      bool First = true;
      if (Found != AttributeGroups.end()) {
        for (semir::AttributeId Id : Found->second) {
          const semir::Attribute &Attribute = Module.Attributes.get(Id);
          if (!First)
            Text += ' ';
          First = false;
          llvm::StringRef Name = Module.Names.get(Attribute.Name);
          if (Attribute.Kind == semir::AttributeKind::String) {
            Text += Name.empty()
                        ? ("\"" + Module.Names.get(Attribute.Text).str() + "\"")
                        : Name.str();
          } else {
            Text += Name.str();
            if (Attribute.Value)
              Text += "(" + std::to_string(Attribute.Value) + ")";
          }
        }
      }
      if (First)
        Text += Tokens.getSpelling(Index).str();
    } else {
      Text += Tokens.getSpelling(Index).str();
    }
    PreviousLine = Line;
  }
  return Text;
}

std::string Sema::Impl::parseString(TokenCursor &Cursor) {
  if (!Cursor.at(TokenKind::String) && !Cursor.at(TokenKind::CString)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"string", Cursor.spelling().str()});
    return {};
  }
  std::string Value = unquote(Cursor.spelling());
  Cursor.advance();
  return Value;
}

} // namespace pllvm
