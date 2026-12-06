// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

bool Sema::Impl::evaluateAttributeRange(TokenIndex Begin,
                                        TokenIndex End) const {
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(I))
             .is(TokenKind::Identifier) ||
        this->syntax().Tokens.getSpelling(TokenIndex(I)) != "cfg")
      continue;
    uint32_t Open = I + 1;
    if (Open > End.getRawEncoding() ||
        !this->syntax().Tokens.getToken(TokenIndex(Open)).is(TokenKind::LParen))
      continue;
    unsigned Depth = 1;
    std::string Predicate;
    for (uint32_t J = Open + 1; J <= End.getRawEncoding(); ++J) {
      const Token &Token = this->syntax().Tokens.getToken(TokenIndex(J));
      if (Token.is(TokenKind::LParen))
        ++Depth;
      else if (Token.is(TokenKind::RParen)) {
        if (--Depth == 0)
          break;
      } else if (!Predicate.empty()) {
        Predicate += ' ';
      }
      if (!Token.is(TokenKind::LParen) && !Token.is(TokenKind::RParen))
        Predicate += this->syntax().Tokens.getSpelling(TokenIndex(J)).str();
    }
    if (!ConfigData.evaluate(Predicate))
      return false;
  }
  return true;
}

bool Sema::Impl::hasAttribute(NodeId Item, llvm::StringRef Name) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t I = Open + 1; I < Close; ++I) {
      if (this->syntax().Tokens.getToken(TokenIndex(I)).Kind !=
          TokenKind::Identifier)
        continue;
      // Only the attribute name counts. A predicate such as `#[cfg(test)]`
      // mentions `test` but does not apply the `#[test]` attribute.
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) == Name)
        return true;
      break;
    }
    Position = Open - 1;
  }
  return false;
}

void Sema::Impl::applyLLVMTargetAttributes(semir::Function &Function) {
  for (semir::AttributeId Id : Function.Attributes) {
    const semir::Attribute &Attribute = Module.Attributes.get(Id);
    if (Attribute.Kind != semir::AttributeKind::String)
      continue;
    llvm::StringRef Text = Module.Names.get(Attribute.Name);
    auto [Key, Value] = Text.split('=');
    if (Value.empty())
      continue;
    if (Key == "target-features")
      Function.TargetFeatures = Module.Names.add(Value);
    else if (Key == "target-cpu")
      Function.TargetCpu = Module.Names.add(Value);
    else if (Key == "tune-cpu")
      Function.TuneCpu = Module.Names.add(Value);
  }
}

void Sema::Impl::parseTargetAttribute(NodeId Item, semir::Function &Function) {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    uint32_t Target = 0;
    for (uint32_t I = Open + 1; I < Close; ++I)
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) == "target") {
        Target = I;
        break;
      }
    if (Target != 0) {
      TokenCursor Cursor(this->syntax().Tokens, TokenIndex(Target + 1),
                         TokenIndex(Close - 1));
      if (Cursor.consume(TokenKind::LParen)) {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
          std::string Key = Cursor.spelling().str();
          Cursor.advance();
          if (!Cursor.consume(TokenKind::Equal))
            break;
          if (Key == "features") {
            std::string Features;
            if (Cursor.consume(TokenKind::LBracket)) {
              while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
                if (Cursor.at(TokenKind::String)) {
                  if (!Features.empty())
                    Features += ',';
                  Features += unquote(Cursor.spelling());
                }
                Cursor.advance();
              }
              Cursor.consume(TokenKind::RBracket);
            }
            Function.TargetFeatures = Module.Names.add(Features);
          } else {
            std::string Value;
            if (Cursor.at(TokenKind::String))
              Value = unquote(Cursor.spelling());
            else
              Value = Cursor.spelling().str();
            Cursor.advance();
            if (Key == "cpu")
              Function.TargetCpu = Module.Names.add(Value);
            else if (Key == "tune")
              Function.TuneCpu = Module.Names.add(Value);
            else
              error(DiagnosticID::err_target_attribute, Item,
                    {"unknown target attribute key '" + Key + "'"});
          }
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
      }
    }
    Position = Open - 1;
  }
}

void Sema::Impl::validateTargetAttributeTargets(
    llvm::ArrayRef<semir::AttributeId> Attributes, TokenIndex Location) {
  llvm::Triple Triple(getEffectiveTriple());
  for (semir::AttributeId Id : Attributes) {
    const semir::Attribute &Attribute = Module.Attributes.get(Id);
    if (Attribute.Kind != semir::AttributeKind::String &&
        Attribute.Kind != semir::AttributeKind::Enum)
      continue;
    llvm::StringRef Name = Module.Names.get(Attribute.Name);
    size_t Dash = Name.find('-');
    if (Dash == llvm::StringRef::npos)
      continue;
    llvm::StringRef Prefix = Name.take_front(Dash);
    llvm::StringRef Arch;
    if (Prefix == "x86")
      Arch = "x86";
    else if (Prefix == "aarch64")
      Arch = "aarch64";
    else if (Prefix == "arm")
      Arch = "arm";
    else if (Prefix == "riscv")
      Arch = "riscv";
    else if (Prefix == "amdgpu")
      Arch = "amdgcn";
    else if (Prefix == "nvptx")
      Arch = "nvptx";
    else if (Prefix == "wasm")
      Arch = "wasm";
    else if (Prefix == "sparc")
      Arch = "sparc";
    else if (Prefix == "mips")
      Arch = "mips";
    else if (Prefix == "ppc" || Prefix == "powerpc")
      Arch = "ppc";
    else if (Prefix == "s390x")
      Arch = "systemz";
    else if (Prefix == "hexagon")
      Arch = "hexagon";
    else if (Prefix == "bpf")
      Arch = "bpf";
    else if (Prefix == "loongarch")
      Arch = "loongarch";
    if (Arch.empty())
      continue;
    if (!Triple.getArchName().starts_with(Arch))
      error(
          DiagnosticID::err_unsupported_construct, Location,
          {"attribute '" + Name.str() + "' for target " + Triple.getTriple()});
  }
}

void Sema::Impl::validateTargetSettings(NodeId Item,
                                        const semir::Function &Function) {
  if (!Function.TargetCpu.isValid() && !Function.TargetFeatures.isValid() &&
      !Function.TuneCpu.isValid())
    return;
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargetMCs();
  std::string Triple = Options.TargetTriple;
  if (Triple.empty())
    Triple = llvm::sys::getDefaultTargetTriple();
  std::string LookupError;
  llvm::Triple TripleValue(Triple);
  const llvm::Target *Target =
      llvm::TargetRegistry::lookupTarget(TripleValue, LookupError);
  if (!Target) {
    error(DiagnosticID::err_target_attribute, Item,
          {"unknown target '" + Triple + "'"});
    return;
  }
  std::string Cpu = Function.TargetCpu.isValid()
                        ? Module.Names.get(Function.TargetCpu).str()
                        : "";
  std::string Features = Function.TargetFeatures.isValid()
                             ? Module.Names.get(Function.TargetFeatures).str()
                             : "";
  std::string Tune = Function.TuneCpu.isValid()
                         ? Module.Names.get(Function.TuneCpu).str()
                         : "";
  std::unique_ptr<llvm::MCSubtargetInfo> Subtarget(
      Target->createMCSubtargetInfo(TripleValue, "", ""));
  if (!Subtarget) {
    error(DiagnosticID::err_target_attribute, Item,
          {"cannot validate target settings"});
    return;
  }
  if (!Cpu.empty() && !Subtarget->isCPUStringValid(Cpu))
    error(DiagnosticID::err_target_attribute, Item,
          {"unknown target CPU '" + Cpu + "'"});
  if (!Tune.empty() && !Subtarget->isCPUStringValid(Tune))
    error(DiagnosticID::err_target_attribute, Item,
          {"unknown tune CPU '" + Tune + "'"});
  llvm::ArrayRef<llvm::SubtargetFeatureKV> Available =
      Subtarget->getAllProcessorFeatures();
  llvm::SmallVector<llvm::StringRef, 8> FeatureList;
  llvm::StringRef(Features).split(FeatureList, ',');
  for (llvm::StringRef Feature : FeatureList) {
    Feature = Feature.trim();
    if (Feature.empty())
      continue;
    if (Feature[0] == '+' || Feature[0] == '-')
      Feature = Feature.drop_front();
    bool Known = false;
    for (const llvm::SubtargetFeatureKV &Entry : Available)
      if (llvm::StringRef(Entry.key()) == Feature) {
        Known = true;
        break;
      }
    if (!Known) {
      error(DiagnosticID::err_target_attribute, Item,
            {"unknown target feature '" + Feature.str() + "'"});
      break;
    }
  }
}

std::string Sema::Impl::getAttributeString(NodeId Item,
                                           llvm::StringRef Name) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t I = Open + 1; I < Close; ++I) {
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) != Name)
        continue;
      uint32_t Value = I + 1;
      if (Value < Close && this->syntax()
                               .Tokens.getToken(TokenIndex(Value))
                               .is(TokenKind::LParen)) {
        ++Value;
        if (Value < Close && this->syntax()
                                 .Tokens.getToken(TokenIndex(Value))
                                 .is(TokenKind::String))
          return unquote(this->syntax().Tokens.getSpelling(TokenIndex(Value)));
      }
      return Name.str();
    }
    Position = Open - 1;
  }
  return {};
}

llvm::SmallVector<std::string, 0>
Sema::Impl::getAttributeStrings(NodeId Item, llvm::StringRef Name) const {
  llvm::SmallVector<std::string, 0> Values;
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t I = Open + 1; I < Close; ++I) {
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) != Name)
        continue;
      uint32_t Value = I + 1;
      if (Value < Close && this->syntax()
                               .Tokens.getToken(TokenIndex(Value))
                               .is(TokenKind::LParen)) {
        ++Value;
        if (Value < Close && this->syntax()
                                 .Tokens.getToken(TokenIndex(Value))
                                 .is(TokenKind::String)) {
          Values.push_back(
              unquote(this->syntax().Tokens.getSpelling(TokenIndex(Value))));
          continue;
        }
      }
      Values.push_back(Name.str());
    }
    Position = Open - 1;
  }
  return Values;
}

bool Sema::Impl::isInstructionEnabled(NodeId Item) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  uint32_t End = this->syntax().Tree.getEndTokenIndex(Item).getRawEncoding();
  while (Position <= End &&
         this->syntax()
             .Tokens.getToken(TokenIndex(Position))
             .is(TokenKind::Hash) &&
         Position + 1 <= End &&
         this->syntax()
             .Tokens.getToken(TokenIndex(Position + 1))
             .is(TokenKind::LBracket)) {
    unsigned Depth = 0;
    uint32_t Close = Position + 1;
    for (; Close <= End; ++Close) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Close))
              .is(TokenKind::LBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Close))
                   .is(TokenKind::RBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Close > End)
      break;
    if (!evaluateAttributeRange(TokenIndex(Position + 2),
                                TokenIndex(Close - 1)))
      return false;
    Position = Close + 1;
  }
  return true;
}

bool Sema::Impl::isEnabled(NodeId Item) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  llvm::SmallVector<std::pair<uint32_t, uint32_t>, 2> Ranges;
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0)
      break;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Open - 1))
             .is(TokenKind::Hash))
      break;
    Ranges.push_back({Open + 1, Close - 1});
    Position = Open - 1;
  }
  for (auto Range : Ranges) {
    if (!evaluateAttributeRange(TokenIndex(Range.first),
                                TokenIndex(Range.second)))
      return false;
  }
  return true;
}

bool Sema::Impl::validateAttributePlacement(
    llvm::ArrayRef<semir::AttributeId> Attributes, AttributePosition Position,
    TokenIndex Location) {
  bool Valid = true;
  for (semir::AttributeId Id : Attributes) {
    llvm::StringRef Name = Module.Names.get(Module.Attributes.get(Id).Name);
    llvm::Attribute::AttrKind Kind = llvm::Attribute::getAttrKindFromName(Name);
    if (Kind == llvm::Attribute::None)
      continue;
    bool Allowed = false;
    llvm::StringRef PositionName;
    switch (Position) {
    case AttributePosition::Return:
      Allowed = llvm::Attribute::canUseAsRetAttr(Kind);
      PositionName = "return values";
      break;
    case AttributePosition::Parameter:
      Allowed = llvm::Attribute::canUseAsParamAttr(Kind);
      PositionName = "parameters";
      break;
    case AttributePosition::Function:
      Allowed = llvm::Attribute::canUseAsFnAttr(Kind);
      PositionName = "functions";
      break;
    }
    if (Allowed)
      continue;
    error(DiagnosticID::err_invalid_attribute, Location,
          {("attribute '" + Name + "' does not apply to " + PositionName.str())
               .str()});
    Valid = false;
  }
  return Valid;
}

void Sema::Impl::validateSourceAttributes() {
  auto IsSourceAttribute = [](llvm::StringRef Name) {
    return llvm::StringSwitch<bool>(Name)
        .Cases({"cfg", "target", "c_header", "c_include", "c_struct", "c_union",
                "c_enum", "c_typedef", "c_export", "c_global", "test",
                "ignore"},
               true)
        .Default(false);
  };
  auto MisplacedPseudoAttribute = [](llvm::StringRef Name) -> const char * {
    if (Name == "may_unwind")
      return "may_unwind is written after the function signature";
    if (Name == "maybe_undef")
      return "maybe_undef is written on a parameter or return";
    if (Name == "no_default_attributes")
      return "no_default_attributes is written after the function signature";
    if (Name == "fastmath_default")
      return "fastmath_default is a file directive, not a #[...] attribute";
    return nullptr;
  };
  const ParseTree &Tree = this->syntax().Tree;
  const TokenizedBuffer &Tokens = this->syntax().Tokens;
  llvm::DenseSet<uint32_t> Checked;
  for (uint32_t I = 0; I != Tree.size(); ++I) {
    uint32_t Position = Tree.getTokenIndex(NodeId(I)).getRawEncoding();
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
      if (!Checked.insert(Open).second) {
        Position = Open - 1;
        continue;
      }
      std::string Name;
      for (uint32_t J = Open + 1; J < Close; ++J) {
        TokenKind Kind = Tokens.getToken(TokenIndex(J)).Kind;
        if (Kind == TokenKind::Identifier) {
          Name = Tokens.getSpelling(TokenIndex(J)).str();
          break;
        }
      }
      if (!IsSourceAttribute(Name)) {
        SourceLocation Location = Tokens.getLocation(TokenIndex(Open));
        const char *Misplaced = MisplacedPseudoAttribute(Name);
        std::string AttributeName = Misplaced
                                        ? (Name + " (" + Misplaced + ")")
                                        : (Name.empty() ? "unknown" : Name);
        DiagnosticBuilder Builder = Diagnostics.report(
            DiagnosticID::err_invalid_attribute, Location, {AttributeName});
        Builder.addNote(Location,
                        "source attributes are cfg, target, c_header, "
                        "c_include, c_struct, c_union, c_enum, c_typedef, "
                        "c_export, c_global, test, and ignore; write LLVM "
                        "attributes on the definition instead");
      } else if (Name == "test" || Name == "ignore") {
        NodeKind Kind = Tree.getNodeKind(NodeId(I));
        if (Kind != NodeKind::FunctionDefinition &&
            Kind != NodeKind::FunctionDecl)
          error(DiagnosticID::err_invalid_attribute, TokenIndex(Open),
                {"#[" + Name + "] is only allowed on function definitions"});
      }
      Position = Open - 1;
    }
  }
}

void Sema::Impl::prepareAttributeGroups() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::AttributeGroup)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    // attributes #N = { ... }
    Cursor.advance();
    if (!Cursor.at(TokenKind::AttrGroup))
      continue;
    unsigned Group = 0;
    llvm::StringRef Number = Cursor.spelling().drop_front();
    if (Number.getAsInteger(10, Group)) {
      error(DiagnosticID::err_invalid_attribute, Cursor.getIndex(),
            {"malformed attribute group"});
      continue;
    }
    Cursor.advance();
    Cursor.consume(TokenKind::Equal);
    if (!Cursor.at(TokenKind::LBrace))
      continue;
    Cursor.advance();
    llvm::SmallVector<semir::AttributeId, 0> Attrs;
    parseAttributes(Cursor, Attrs, true);
    AttributeGroups[Group] = std::move(Attrs);
  }
}

bool Sema::Impl::isAttributeKeyword(llvm::StringRef Spelling) const {
  return isKnownAttributeName(Spelling);
}

void Sema::Impl::parseAttributes(
    TokenCursor &Cursor, llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
    bool StopAtBrace) {
  while (!Cursor.atEnd()) {
    if (StopAtBrace && Cursor.at(TokenKind::LBrace))
      break;
    if (Cursor.at(TokenKind::Comma)) {
      Cursor.advance();
      continue;
    }
    if (Cursor.at(TokenKind::AttrGroup)) {
      unsigned Group = 0;
      llvm::StringRef Number = Cursor.spelling().drop_front();
      if (!Number.getAsInteger(10, Group)) {
        auto It = AttributeGroups.find(Group);
        if (It != AttributeGroups.end())
          Attrs.append(It->second.begin(), It->second.end());
      }
      Cursor.advance();
      continue;
    }
    semir::AttributeId Attr = parseSingleAttribute(Cursor);
    if (Attr.isValid()) {
      Attrs.push_back(Attr);
      continue;
    }
    // Any token that parseSingleAttribute did not consume must be skipped.
    // Leaving a `{` in place here would spin forever when StopAtBrace is
    // false, which malformed parse trees can reach.
    if (!Cursor.atEnd())
      Cursor.advance();
  }
}

semir::AttributeId Sema::Impl::parseSingleAttribute(TokenCursor &Cursor) {
  if (Cursor.atEnd())
    return {};
  if (Cursor.at(TokenKind::String)) {
    std::string Text = unquote(Cursor.spelling());
    Cursor.advance();
    // A quoted attribute name may carry a quoted value: "name"="value".
    // Keep it as one string attribute rather than emitting both sides as
    // independent bare attributes.
    if (Cursor.consume(TokenKind::Equal) && Cursor.at(TokenKind::String)) {
      std::string Value = unquote(Cursor.spelling());
      Cursor.advance();
      Text += "=" + Value;
    }
    semir::Attribute Attr;
    Attr.Kind = semir::AttributeKind::String;
    Attr.Name = Module.Names.add(Text);
    return Module.Attributes.add(Attr);
  }
  if (!Cursor.at(TokenKind::Identifier) && !Cursor.at(TokenKind::AttrGroup))
    return {};
  TokenIndex AttributeLocation = Cursor.getIndex();
  std::string Name = Cursor.spelling().str();
  Cursor.advance();
  if (Name == "readwrite") {
    error(DiagnosticID::err_invalid_attribute, AttributeLocation,
          {"'readwrite' is not a valid LLVM 24 attribute; use memory(...)"});
    return {};
  }
  if (const DialectFeature *Feature = findDialectFeature(Name)) {
    if (!dialectFeatureAvailable(Name, ConfigData.getLLVMVersion(), channel()))
      error(DiagnosticID::err_feature_requires_llvm, AttributeLocation,
            {Name, std::to_string(Feature->RequiredMajor),
             std::to_string(ConfigData.getLLVMVersion())});
  }
  semir::Attribute Attr;
  Attr.Kind = semir::AttributeKind::Enum;
  Attr.Name = Module.Names.add(Name);
  if (Name == "uwtable") {
    Attr.Kind = semir::AttributeKind::UWTable;
    // Bare "uwtable" is the async form in LLVM 24. Zero means no unwind table
    // and would silently remove the information backtrace() relies on.
    Attr.Value = 2;
  } else if (Name == "denormal_fpenv")
    Attr.Kind = semir::AttributeKind::DenormalFPEnv;
  else if (Name == "dead_on_return")
    Attr.Kind = semir::AttributeKind::DeadOnReturn;
  auto ParseUnsigned = [&]() -> uint64_t {
    uint64_t Value = 0;
    if (Cursor.at(TokenKind::Integer))
      Cursor.spelling().getAsInteger(10, Value);
    Cursor.advance();
    return Value;
  };
  auto ParseUnsignedList = [&]() {
    llvm::SmallVector<uint64_t, 0> Values;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      if (Cursor.at(TokenKind::Integer))
        Values.push_back(ParseUnsigned());
      else
        Cursor.advance();
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    return Values;
  };
  if (Cursor.at(TokenKind::LParen)) {
    Cursor.advance();
    if (Name == "memory") {
      Attr.Kind = semir::AttributeKind::Memory;
      // Two bits per location in IRMemLocation order: argmem,
      // inaccessiblemem, errnomem, other, target_mem0, target_mem1.
      constexpr unsigned LocationCount = 6;
      uint32_t Effects = 0;
      auto ParseModRef = [&](llvm::StringRef Text, uint32_t &Info) -> bool {
        Info = llvm::StringSwitch<uint32_t>(Text)
                   .Case("none", 0)
                   .Case("read", 1)
                   .Case("write", 2)
                   .Case("readwrite", 3)
                   .Default(4);
        return Info != 4;
      };
      auto SetLocation = [&](unsigned Location, uint32_t Info) {
        Effects &= ~(3u << (Location * 2));
        Effects |= Info << (Location * 2);
      };
      auto ParseLocation = [&](llvm::StringRef Text,
                               unsigned &Location) -> bool {
        if (Text == "argmem")
          Location = 0;
        else if (Text == "inaccessiblemem")
          Location = 1;
        else if (Text == "errnomem")
          Location = 2;
        else if (Text == "othermem")
          Location = 3;
        else if (Text == "target_mem0")
          Location = 4;
        else if (Text == "target_mem1")
          Location = 5;
        else
          return false;
        return true;
      };
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        std::string Key = Cursor.spelling().str();
        Cursor.advance();
        uint32_t Info = 0;
        unsigned Location = 0;
        if (ParseModRef(Key, Info)) {
          for (unsigned I = 0; I != LocationCount; ++I)
            if ((Effects & (3u << (I * 2))) == 0)
              SetLocation(I, Info);
        } else if (ParseLocation(Key, Location) &&
                   Cursor.consume(TokenKind::Colon)) {
          std::string Access = Cursor.spelling().str();
          Cursor.advance();
          if (!ParseModRef(Access, Info))
            Info = 3;
          SetLocation(Location, Info);
        }
        Cursor.consume(TokenKind::Comma);
      }
      Attr.Data0 = Effects;
    } else if (Name == "captures") {
      Attr.Kind = semir::AttributeKind::Captures;
      uint32_t Other = 0;
      uint32_t Ret = 0;
      bool InRet = false;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        std::string Component = Cursor.spelling().str();
        Cursor.advance();
        if (Component == "ret" && Cursor.consume(TokenKind::Colon)) {
          InRet = true;
          continue;
        }
        uint32_t Bits = 0;
        if (Component == "none")
          Bits = 0;
        else if (Component == "address")
          Bits = 3;
        else if (Component == "address_is_null")
          Bits = 1;
        else if (Component == "provenance")
          Bits = 12;
        else if (Component == "read_provenance")
          Bits = 4;
        else if (Component == "all")
          Bits = 15;
        if (InRet)
          Ret |= Bits;
        else
          Other |= Bits;
        Cursor.consume(TokenKind::Comma);
      }
      Attr.Data0 = (Other << 4) | Ret;
    } else if (Name == "allocsize") {
      Attr.Kind = semir::AttributeKind::AllocSize;
      llvm::SmallVector<uint64_t, 0> Values = ParseUnsignedList();
      if (!Values.empty())
        Attr.Value = Values[0];
      if (Values.size() > 1)
        Attr.Values.push_back(Values[1]);
    } else if (Name == "vscale_range") {
      Attr.Kind = semir::AttributeKind::VScaleRange;
      llvm::SmallVector<uint64_t, 0> Values = ParseUnsignedList();
      if (!Values.empty())
        Attr.Value = Values[0];
      if (Values.size() > 1)
        Attr.Values.push_back(Values[1]);
    } else if (Name == "range") {
      Attr.Kind = semir::AttributeKind::Range;
      if (isTypeStart(Cursor.peek()))
        Attr.Type = parseType(Cursor);
      std::string Payload;
      bool PendingSign = false;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        TokenKind Kind = Cursor.peek().Kind;
        if (Kind == TokenKind::Comma) {
          Cursor.advance();
          continue;
        }
        if (Kind == TokenKind::Minus || Kind == TokenKind::Plus) {
          Payload += Cursor.spelling().str();
          PendingSign = true;
          Cursor.advance();
          continue;
        }
        if (!Payload.empty() && !PendingSign)
          Payload += ' ';
        Payload += Cursor.spelling().str();
        PendingSign = false;
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "allockind") {
      Attr.Kind = semir::AttributeKind::AllocKind;
      std::string Payload;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (!Payload.empty())
          Payload += ' ';
        if (Cursor.at(TokenKind::String))
          Payload += unquote(Cursor.spelling());
        else
          Payload += Cursor.spelling().str();
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "nofpclass") {
      Attr.Kind = semir::AttributeKind::NoFPClass;
      uint32_t Mask = 0;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        llvm::StringRef Component = Cursor.spelling();
        uint32_t Bits = llvm::StringSwitch<uint32_t>(Component)
                            .Case("snan", llvm::fcSNan)
                            .Case("qnan", llvm::fcQNan)
                            .Case("nan", llvm::fcNan)
                            .Case("ninf", llvm::fcNegInf)
                            .Case("nnorm", llvm::fcNegNormal)
                            .Case("nsub", llvm::fcNegSubnormal)
                            .Case("nzero", llvm::fcNegZero)
                            .Case("pzero", llvm::fcPosZero)
                            .Case("psub", llvm::fcPosSubnormal)
                            .Case("pnorm", llvm::fcPosNormal)
                            .Case("pinf", llvm::fcPosInf)
                            .Case("inf", llvm::fcInf)
                            .Case("norm", llvm::fcNormal)
                            .Case("sub", llvm::fcSubnormal)
                            .Case("zero", llvm::fcZero)
                            .Case("all", llvm::fcAllFlags)
                            .Default(0);
        Mask |= Bits;
        Cursor.advance();
      }
      Attr.Data0 = Mask;
    } else if (Name == "align") {
      Attr.Kind = semir::AttributeKind::Alignment;
      Attr.Value = ParseUnsigned();
      if (!isValidAlignment(Attr.Value)) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"alignment must be a non-zero power of two"});
        return {};
      }
    } else if (Name == "alignstack") {
      Attr.Kind = semir::AttributeKind::StackAlignment;
      Attr.Value = ParseUnsigned();
      if (!isValidAlignment(Attr.Value)) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"stack alignment must be a non-zero power of two"});
        return {};
      }
    } else if (Name == "dereferenceable") {
      Attr.Kind = semir::AttributeKind::Dereferenceable;
      Attr.Value = ParseUnsigned();
    } else if (Name == "dereferenceable_or_null") {
      Attr.Kind = semir::AttributeKind::DereferenceableOrNull;
      Attr.Value = ParseUnsigned();
    } else if (Name == "elementtype") {
      Attr.Kind = semir::AttributeKind::ElementType;
      if (isTypeStart(Cursor.peek()))
        Attr.Type = parseType(Cursor);
      if (!Attr.Type.isValid()) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"attribute '" + Name + "' requires a type"});
        return {};
      }
    } else if (Name == "initializes") {
      Attr.Kind = semir::AttributeKind::Initializes;
      std::string Payload;
      unsigned Depth = 0;
      while (!Cursor.atEnd()) {
        if (Cursor.at(TokenKind::RParen)) {
          if (Depth == 0)
            break;
          --Depth;
          Payload += ')';
        } else if (Cursor.at(TokenKind::LParen)) {
          ++Depth;
          Payload += '(';
        } else if (Cursor.at(TokenKind::Comma)) {
          Payload += ',';
        } else if (Cursor.at(TokenKind::Integer) ||
                   Cursor.at(TokenKind::Minus) || Cursor.at(TokenKind::Plus)) {
          Payload += Cursor.spelling().str();
        }
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "uwtable") {
      Attr.Kind = semir::AttributeKind::UWTable;
      // The bare spelling is the async form in LLVM 24; explicit sync/async
      // keep their spelling. Dropping it removes unwind tables that
      // backtrace() uses.
      Attr.Value = 2;
      if (Cursor.atKeyword("sync")) {
        Attr.Value = 1;
        Cursor.advance();
      } else if (Cursor.atKeyword("async")) {
        Attr.Value = 2;
        Cursor.advance();
      } else if (Cursor.consume(TokenKind::LParen)) {
        if (Cursor.atKeyword("sync"))
          Attr.Value = 1;
        else if (Cursor.atKeyword("async"))
          Attr.Value = 2;
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen))
          Cursor.advance();
        Cursor.consume(TokenKind::RParen);
      }
      if (Cursor.at(TokenKind::RParen))
        Cursor.advance();
    } else if (Name == "denormal_fpenv") {
      Attr.Kind = semir::AttributeKind::DenormalFPEnv;
      std::string Payload;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (!Payload.empty() && Cursor.at(TokenKind::Comma))
          Payload += ',';
        else if (Cursor.at(TokenKind::Colon))
          Payload += ':';
        else if (Cursor.at(TokenKind::Pipe))
          Payload += '|';
        else if (!Cursor.at(TokenKind::Comma))
          Payload += Cursor.spelling().str();
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "dead_on_return") {
      Attr.Kind = semir::AttributeKind::DeadOnReturn;
      if (Cursor.at(TokenKind::Integer)) {
        Attr.Value = ParseUnsigned();
        Attr.Values.push_back(1);
      }
    } else if (Name == "byval" || Name == "byref" || Name == "sret" ||
               Name == "preallocated" || Name == "inalloca") {
      Attr.Kind = Name == "byval"      ? semir::AttributeKind::ByVal
                  : Name == "byref"    ? semir::AttributeKind::ByRef
                  : Name == "sret"     ? semir::AttributeKind::StructRet
                  : Name == "inalloca" ? semir::AttributeKind::InAlloca
                                       : semir::AttributeKind::Preallocated;
      if (isTypeStart(Cursor.peek())) {
        Attr.Type = parseType(Cursor);
        Attr.Types.push_back(Attr.Type);
      }
      if (!Attr.Type.isValid()) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"attribute '" + Name + "' requires a type"});
        return {};
      }
      // Optional trailing alignment operand.
      if (Cursor.consume(TokenKind::Comma))
        Attr.Value = ParseUnsigned();
    } else {
      // Preserve unknown parenthesized payloads instead of silently dropping
      // them. Known LLVM attributes use the structured kinds above.
      std::string Payload;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (!Payload.empty())
          Payload += ' ';
        Payload += Cursor.spelling().str();
        Cursor.advance();
      }
      Attr.Kind = semir::AttributeKind::String;
      Attr.Name = Module.Names.add(Name + "=" + Payload);
    }
    Cursor.consume(TokenKind::RParen);
    return Module.Attributes.add(Attr);
  }
  if (Name == "byval" || Name == "byref" || Name == "sret" ||
      Name == "preallocated" || Name == "inalloca" || Name == "elementtype") {
    error(DiagnosticID::err_invalid_attribute, AttributeLocation,
          {"attribute '" + Name + "' requires a type"});
    return {};
  }
  if (Name == "align" && Cursor.at(TokenKind::Integer)) {
    Attr.Kind = semir::AttributeKind::Alignment;
    Attr.Value = ParseUnsigned();
    if (!isValidAlignment(Attr.Value)) {
      error(DiagnosticID::err_invalid_attribute, AttributeLocation,
            {"alignment must be a non-zero power of two"});
      return {};
    }
    return Module.Attributes.add(Attr);
  }
  if (Cursor.consume(TokenKind::Equal)) {
    if (Cursor.at(TokenKind::String)) {
      std::string Value = unquote(Cursor.spelling());
      Attr.Kind = semir::AttributeKind::String;
      Attr.Name = Module.Names.add(Name + "=" + Value);
      Cursor.advance();
    } else if (Cursor.at(TokenKind::Integer)) {
      Cursor.spelling().getAsInteger(10, Attr.Value);
      Attr.Kind = semir::AttributeKind::Integer;
      Cursor.advance();
    }
  }
  return Module.Attributes.add(Attr);
}

void Sema::Impl::applyDefaultAttributes(semir::Function &Function,
                                        bool CImport) {
  auto Add = [&](llvm::StringRef Name) {
    for (semir::AttributeId Id : Function.Attributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return;
    semir::Attribute Attr;
    Attr.Kind = semir::AttributeKind::Enum;
    Attr.Name = Module.Names.add(Name);
    Function.Attributes.push_back(Module.Attributes.add(Attr));
  };
  auto Find = [&](llvm::StringRef Name) {
    for (semir::AttributeId Id : Function.Attributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return true;
    return false;
  };
  auto AddTo = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                   llvm::StringRef Name) {
    for (semir::AttributeId Id : Attrs)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return;
    semir::Attribute Attr;
    Attr.Kind = semir::AttributeKind::Enum;
    Attr.Name = Module.Names.add(Name);
    Attrs.push_back(Module.Attributes.add(Attr));
  };
  bool NoDefaults = Find("no_default_attributes");
  bool MayUnwind = Find("may_unwind");
  Function.MayUnwind = MayUnwind;
  Function.NoDefaultAttributes = NoDefaults;
  if (!Function.IsDeclaration) {
    if (Options.OptLevel == "0") {
      // alwaysinline and noinline are mutually exclusive, and clang keeps
      // alwaysinline functions optimizable at -O0 so the always inliner can
      // still process them.
      if (!Find("alwaysinline")) {
        Add("optnone");
        Add("noinline");
      }
    } else if (Options.OptLevel == "s") {
      Add("optsize");
    } else if (Options.OptLevel == "z") {
      Add("minsize");
    }
  }
  if (Find("nounwind") && MayUnwind)
    Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                       SourceLocation(), {"nounwind", "may_unwind"});
  auto HasAttributeName = [&](llvm::ArrayRef<semir::AttributeId> Attrs,
                              llvm::StringRef Name) {
    for (semir::AttributeId Id : Attrs)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return true;
    return false;
  };
  if (HasAttributeName(Function.ReturnAttributes, "noundef") &&
      HasAttributeName(Function.ReturnAttributes, "maybe_undef"))
    Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                       SourceLocation(), {"noundef", "maybe_undef"});
  for (llvm::ArrayRef<semir::AttributeId> Attrs : Function.ParamAttributes)
    if (HasAttributeName(Attrs, "noundef") &&
        HasAttributeName(Attrs, "maybe_undef"))
      Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                         SourceLocation(), {"noundef", "maybe_undef"});
  if (Options.DefaultNounwind && !NoDefaults && !MayUnwind)
    Add("nounwind");
  if (Options.DefaultNoundef && !NoDefaults &&
      (!Function.IsDeclaration || CImport)) {
    // `noundef` describes a value, so a void return has nothing to annotate
    // and LLVM rejects the attribute there.
    bool ReturnIsVoid = true;
    if (Function.Type.isValid()) {
      semir::TypeId ReturnType(Module.Types.get(Function.Type).Data0);
      ReturnIsVoid = !ReturnType.isValid() ||
                     Module.Types.get(ReturnType).Kind == semir::TypeKind::Void;
    }
    bool MaybeUndef = false;
    for (semir::AttributeId Id : Function.ReturnAttributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == "maybe_undef")
        MaybeUndef = true;
    if (!MaybeUndef && !ReturnIsVoid)
      AddTo(Function.ReturnAttributes, "noundef");
    for (size_t I = 0; I != Function.ParamAttributes.size(); ++I) {
      bool ParamMaybeUndef = false;
      for (semir::AttributeId Id : Function.ParamAttributes[I])
        if (Module.Names.get(Module.Attributes.get(Id).Name) == "maybe_undef")
          ParamMaybeUndef = true;
      if (!ParamMaybeUndef)
        AddTo(Function.ParamAttributes[I], "noundef");
    }
  }
  auto RemovePseudo = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs) {
    for (size_t I = 0; I != Attrs.size();) {
      llvm::StringRef Name =
          Module.Names.get(Module.Attributes.get(Attrs[I]).Name);
      if (Name == "may_unwind" || Name == "maybe_undef" ||
          Name == "no_default_attributes")
        Attrs.erase(Attrs.begin() + I);
      else
        ++I;
    }
  };
  RemovePseudo(Function.Attributes);
  RemovePseudo(Function.ReturnAttributes);
  for (auto &Attrs : Function.ParamAttributes)
    RemovePseudo(Attrs);
}

} // namespace pllvm
