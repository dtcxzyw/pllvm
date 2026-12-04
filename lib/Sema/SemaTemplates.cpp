// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

void Sema::Impl::preinstantiateTemplates() {
  if (Templates.empty())
    return;
  for (const FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody || !Info.ID.isValid())
      continue;
    ParsedFile *SavedFile = ActiveFile;
    if (Info.File)
      ActiveFile = Info.File;
    llvm::scope_exit RestoreFile([&] { ActiveFile = SavedFile; });
    uint32_t Begin = Info.BodyOpen.getRawEncoding() + 1;
    uint32_t End = Info.BodyEnd.getRawEncoding();
    for (uint32_t I = Begin; I < End; ++I) {
      if (this->syntax().Tokens.getToken(TokenIndex(I)).Kind !=
              TokenKind::GlobalName ||
          I + 1 >= End ||
          this->syntax().Tokens.getToken(TokenIndex(I + 1)).Kind !=
              TokenKind::Less)
        continue;
      std::string Name =
          stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(I)));
      if (!hasTemplate(Name))
        continue;
      TokenCursor Cursor(this->syntax().Tokens, TokenIndex(I),
                         TokenIndex(End - 1));
      parseTemplateReference(semir::TypeId(), Cursor, 0);
      I = Cursor.getIndex().getRawEncoding() > I
              ? Cursor.getIndex().getRawEncoding() - 1
              : I;
    }
  }
}

void Sema::Impl::parseTemplateDefinition(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  if (!Cursor.consumeKeyword("template") || !Cursor.consumeKeyword("define"))
    return;
  TokenIndex ReturnBegin = Cursor.getIndex();
  TokenIndex NameIndex;
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName))
    Cursor.advance();
  if (!Cursor.at(TokenKind::GlobalName)) {
    error(DiagnosticID::err_expected_global, Cursor.getIndex());
    return;
  }
  NameIndex = Cursor.getIndex();
  TemplateDef Definition;
  Definition.Node = Node;
  Definition.File = ActiveFile ? ActiveFile : &Parsed;
  Definition.DefiningModule = Options.ModulePath;
  if (FileFastMathSeen) {
    Definition.HasFastMathDefaults = true;
    Definition.FastMathFlags |= FileFastMathFlags;
  }
  Definition.Name = stripSigil(Cursor.spelling());
  if (llvm::StringRef(Definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, NameIndex, {Definition.Name});
  Definition.ReturnBegin = ReturnBegin;
  Definition.ReturnEnd = TokenIndex(NameIndex.getRawEncoding() - 1);
  Cursor.advance();

  if (Cursor.at(TokenKind::Less)) {
    Definition.ParamsBegin = TokenIndex(Cursor.getIndex().getRawEncoding() + 1);
    uint32_t Begin = Cursor.getIndex().getRawEncoding() + 1;
    unsigned Depth = 1;
    uint32_t Close = Begin;
    for (; Close <= this->syntax().Tree.getEndTokenIndex(Node).getRawEncoding();
         ++Close) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(Close)).Kind;
      if (Kind == TokenKind::Less)
        ++Depth;
      else if (Kind == TokenKind::Greater) {
        if (--Depth == 0)
          break;
      }
    }
    Definition.ParamsEnd = TokenIndex(Close - 1);
    Cursor.advanceTo(TokenIndex(Close + 1));
  } else {
    error(DiagnosticID::err_template_parameter, Cursor.getIndex(),
          {"a template requires a parameter list"});
    return;
  }

  // Split the template parameter list on top-level commas.
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> Spans;
  if (Cursor.getIndex().getRawEncoding() != 0 &&
      Definition.ParamsBegin.getRawEncoding() <=
          Definition.ParamsEnd.getRawEncoding()) {
    TokenIndex SpanBegin = Definition.ParamsBegin;
    unsigned Depth = 0;
    for (uint32_t I = Definition.ParamsBegin.getRawEncoding();
         I <= Definition.ParamsEnd.getRawEncoding(); ++I) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::Less || Kind == TokenKind::LBrace)
        ++Depth;
      else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::Greater || Kind == TokenKind::RBrace) {
        if (Depth != 0)
          --Depth;
      } else if (Kind == TokenKind::Comma && Depth == 0) {
        Spans.push_back({SpanBegin, TokenIndex(I - 1)});
        SpanBegin = TokenIndex(I + 1);
      }
    }
    if (SpanBegin.getRawEncoding() <= Definition.ParamsEnd.getRawEncoding())
      Spans.push_back({SpanBegin, Definition.ParamsEnd});
  }
  llvm::StringSet<> ParameterNames;
  for (auto Span : Spans) {
    TokenCursor ParamCursor(this->syntax().Tokens, Span.first, Span.second);
    if (ParamCursor.atEnd())
      continue;
    TemplateParam Param;
    TokenIndex ParamStart = ParamCursor.getIndex();
    if (ParamCursor.at(TokenKind::Identifier) &&
        isTypeKeyword(ParamCursor.spelling())) {
      // Value parameter: <type> <name>.
      Param.Type = parseType(ParamCursor);
      const semir::Type &Record = Module.Types.get(Param.Type);
      if (Record.Kind == semir::TypeKind::Integer ||
          Record.Kind == semir::TypeKind::Byte)
        Param.ParamKind = TemplateParam::Kind::Integer;
      else if (Record.Kind == semir::TypeKind::Float)
        Param.ParamKind = TemplateParam::Kind::Float;
      else if (Record.Kind == semir::TypeKind::TargetExt &&
               Module.Names.get(semir::NameId(Record.Data0)) == "str")
        Param.ParamKind = TemplateParam::Kind::String;
      else {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"value parameters must be integer, floating-point, or string"});
        continue;
      }
      if (!ParamCursor.at(TokenKind::Identifier)) {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"a value parameter requires a name"});
        continue;
      }
      Param.Name = ParamCursor.spelling().str();
      ParamCursor.advance();
      if (!ParamCursor.atEnd())
        error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
              {"unexpected token after value parameter name"});
    } else {
      if (!ParamCursor.at(TokenKind::Identifier) &&
          !ParamCursor.at(TokenKind::MetaName)) {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"a type parameter requires a name"});
        continue;
      }
      Param.Name = stripSigil(ParamCursor.spelling());
      ParamCursor.advance();
      if (Param.Name.empty()) {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"a type parameter requires a name"});
        continue;
      }
      if (ParamCursor.consume(TokenKind::Colon)) {
        if (!ParamCursor.at(TokenKind::Identifier)) {
          error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
                {"expected a constraint name"});
          continue;
        }
        TokenIndex ConstraintIndex = ParamCursor.getIndex();
        Param.Constraint = ParamCursor.spelling().str();
        ParamCursor.advance();
        if (!isKnownTemplateConstraint(Param.Constraint)) {
          error(DiagnosticID::err_template_constraint_unknown, ConstraintIndex,
                {Param.Constraint});
          Param.Constraint.clear();
        }
        if (!ParamCursor.atEnd())
          error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
                {"unexpected token after constraint"});
      } else if (!ParamCursor.atEnd()) {
        error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
              {"unexpected token after type parameter name"});
      }
      Param.ParamKind = TemplateParam::Kind::Type;
    }
    if (!ParameterNames.insert(Param.Name).second) {
      error(DiagnosticID::err_template_parameter, ParamStart,
            {"duplicate parameter name '" + Param.Name + "'"});
      continue;
    }
    Definition.Params.push_back(std::move(Param));
  }

  // Skip to the function parameter list, then find the body braces.
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::LParen))
    Cursor.advance();
  if (Cursor.at(TokenKind::LParen)) {
    unsigned Depth = 0;
    for (uint32_t I = Cursor.getIndex().getRawEncoding();
         I <= this->syntax().Tree.getEndTokenIndex(Node).getRawEncoding();
         ++I) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LParen)
        ++Depth;
      else if (Kind == TokenKind::RParen) {
        if (--Depth == 0) {
          Cursor.advanceTo(TokenIndex(I + 1));
          break;
        }
      }
    }
  }
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::LBrace)) {
    if (Cursor.atKeyword("fastmath") &&
        Cursor.peek(1).Kind == TokenKind::LParen) {
      uint16_t Flags = 0;
      parseFastMath(Cursor, Flags);
      Definition.HasFastMathDefaults = true;
      Definition.FastMathFlags = Flags;
      continue;
    }
    if (Cursor.at(TokenKind::AttrGroup) || Cursor.at(TokenKind::String) ||
        (Cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(Cursor.spelling()))) {
      parseAttributes(Cursor, Definition.Attributes, true);
      continue;
    }
    Cursor.advance();
  }
  if (hasAttribute(Node, "target")) {
    semir::Function Target;
    parseTargetAttribute(Node, Target);
    Definition.TargetCpu = Target.TargetCpu;
    Definition.TargetFeatures = Target.TargetFeatures;
    Definition.TuneCpu = Target.TuneCpu;
  }
  if (!Cursor.at(TokenKind::LBrace)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"{", Cursor.spelling().str()});
    return;
  }
  Definition.BodyOpen = Cursor.getIndex();
  Definition.BodyClose = this->syntax().Tree.getEndTokenIndex(Node);
  if (Templates.count(Definition.Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Definition.Name});
    return;
  }
  Templates[Definition.Name] = std::move(Definition);
}

void Sema::Impl::prepareTemplates() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaTemplate)
      continue;
    if (!isEnabled(Item))
      continue;
    parseTemplateDefinition(Item);
  }
}

std::string Sema::Impl::typeMangling(semir::TypeId Type) const {
  const semir::Type &Record = Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    return "v";
  case semir::TypeKind::Integer:
    return "i" + std::to_string(Record.Data0);
  case semir::TypeKind::Byte:
    return "y" + std::to_string(Record.Data0);
  case semir::TypeKind::X86AMX:
    return "z";
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(Record.Data0)) {
    case semir::FloatKind::Half:
      return "h";
    case semir::FloatKind::BFloat:
      return "b";
    case semir::FloatKind::Float:
      return "f";
    case semir::FloatKind::Double:
      return "d";
    case semir::FloatKind::X86_FP80:
      return "x";
    case semir::FloatKind::FP128:
      return "q";
    case semir::FloatKind::PPC_FP128:
      return "r";
    }
    return "f";
  case semir::TypeKind::Pointer:
    return "p" + std::to_string(Record.Data1);
  case semir::TypeKind::Array:
    return "a" + std::to_string(Record.Data1) + "_" +
           typeMangling(semir::TypeId(Record.Data0));
  case semir::TypeKind::Vector:
    return (Record.Flags & 1 ? "W" : "w") + std::to_string(Record.Data1) + "_" +
           typeMangling(semir::TypeId(Record.Data0));
  case semir::TypeKind::Struct: {
    if (semir::NameId(Record.Data2).isValid()) {
      llvm::StringRef Name = Module.Names.get(semir::NameId(Record.Data2));
      semir::NameId ModuleId = Module.Types.getStructModule(Type);
      llvm::StringRef ModuleName = ModuleId.isValid()
                                       ? Module.Names.get(ModuleId)
                                       : llvm::StringRef(Options.ModulePath);
      std::string Result = "s" + std::to_string(ModuleName.size()) + "_" +
                           ModuleName.str() + "_" +
                           std::to_string(Name.size()) + "_" + Name.str();
      if ((Record.Flags & 2) == 0) {
        Result += (Record.Flags & 1) != 0 ? "_P" : "_S";
        Result += std::to_string(Record.Data1) + "_";
        for (semir::TypeId Field :
             Module.Types.getTypeList(Record.Data0, Record.Data1)) {
          Result += typeMangling(Field);
          Result += "_";
        }
      }
      return Result;
    }
    std::string Result = "t";
    Result += (Record.Flags & 1) != 0 ? "P" : "S";
    Result += std::to_string(Record.Data1) + "_";
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1)) {
      Result += typeMangling(Field);
      Result += "_";
    }
    return Result;
  }
  case semir::TypeKind::Function: {
    std::string Result = "F";
    Result += typeMangling(semir::TypeId(Record.Data0));
    Result += "_";
    Result += std::to_string(Record.Data2);
    Result += "_";
    for (semir::TypeId Param :
         Module.Types.getTypeList(Record.Data1, Record.Data2)) {
      Result += typeMangling(Param);
      Result += "_";
    }
    Result += (Record.Flags & 1) != 0 ? "1" : "0";
    return Result;
  }
  case semir::TypeKind::Label:
    return "l";
  case semir::TypeKind::Token:
    return "k";
  case semir::TypeKind::Metadata:
    return "m";
  case semir::TypeKind::TargetExt: {
    llvm::StringRef Name = Module.Names.get(semir::NameId(Record.Data0));
    std::string Result = "e" + std::to_string(Name.size()) + "_" + Name.str();
    Result += "_" + std::to_string(Record.Data2);
    for (semir::TypeId Parameter :
         Module.Types.getTypeList(Record.Data1, Record.Data2)) {
      Result += "_";
      Result += typeMangling(Parameter);
    }
    llvm::ArrayRef<uint32_t> Integers = Module.Types.getTargetExtIntegers(Type);
    Result += "_" + std::to_string(Integers.size());
    for (uint32_t Value : Integers)
      Result += "_" + std::to_string(Value);
    return Result;
  }
  }
  return "v";
}

std::string
Sema::Impl::templateMangling(const TemplateDef &Definition,
                             llvm::ArrayRef<semir::TypeId> TypeArgs,
                             llvm::ArrayRef<semir::ConstantId> ValueArgs) {
  std::string ModuleName = Definition.DefiningModule;
  if (ModuleName.empty())
    ModuleName = "module";
  std::string Result = ManglingPrefix.str();
  Result += std::to_string(ModuleName.size());
  Result += ModuleName;
  Result += "_";
  Result += std::to_string(Definition.Name.size());
  Result += Definition.Name;
  Result += "_";
  size_t TypeIndex = 0;
  size_t ValueIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type) {
      if (TypeIndex < TypeArgs.size()) {
        Result += "T_";
        Result += typeMangling(TypeArgs[TypeIndex++]);
        Result += "_";
      }
    } else if (ValueIndex < ValueArgs.size()) {
      const semir::Constant &Constant =
          Module.Constants.get(ValueArgs[ValueIndex]);
      if (Constant.Kind == semir::ConstantKind::Integer) {
        llvm::APInt Value = Module.Constants.getInteger(ValueArgs[ValueIndex]);
        bool Negative = Value.isNegative();
        if (Negative)
          Value = -Value;
        llvm::SmallString<32> Text;
        Value.toString(Text, 10, false);
        Result += "C";
        Result += std::to_string(Module.Types.get(Constant.Type).Data0);
        Result += "_";
        if (Negative)
          Result += "n";
        Result += Text.str().str();
        Result += "_";
      } else if (Constant.Kind == semir::ConstantKind::Float) {
        const llvm::APFloat &Value =
            Module.Constants.getFloat(ValueArgs[ValueIndex]);
        unsigned Width = Value.bitcastToAPInt().getBitWidth();
        llvm::SmallString<40> Bits;
        Value.bitcastToAPInt().toString(Bits, 16, false, false, false);
        unsigned Digits = (Width + 3) / 4;
        std::string Padded(Digits > Bits.size() ? Digits - Bits.size() : 0,
                           '0');
        Padded += Bits.str().str();
        Result += "F";
        Result += std::to_string(Width);
        Result += "_";
        Result += Padded;
        Result += "_";
      } else if (Constant.Kind == semir::ConstantKind::String) {
        llvm::StringRef Bytes =
            Module.Constants.getString(ValueArgs[ValueIndex]);
        Result += "S";
        Result += std::to_string(Bytes.size());
        Result += "_";
        Result += llvm::toHex(Bytes, /*LowerCase=*/true);
        Result += "_";
      }
      ++ValueIndex;
    }
  }
  return Result;
}

semir::FunctionId Sema::Impl::instantiateTemplate(
    const TemplateDef &Definition, llvm::ArrayRef<semir::TypeId> TypeArgs,
    llvm::ArrayRef<semir::ConstantId> ValueArgs, TokenIndex UseLocation) {
  const ParsedFile &CallerFile = ActiveFile ? *ActiveFile : Parsed;
  SourceLocation UseSourceLocation;
  if (UseLocation.isValid())
    UseSourceLocation = CallerFile.Tokens.getLocation(UseLocation);
  if (InstantiationDepth >= Options.TemplateInstantiationDepth) {
    error(DiagnosticID::err_template_recursion_limit, UseLocation,
          {std::to_string(Options.TemplateInstantiationDepth)});
    return {};
  }
  size_t ExpectedTypes = 0;
  size_t ExpectedValues = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type)
      ++ExpectedTypes;
    else
      ++ExpectedValues;
  }
  if (ExpectedTypes != TypeArgs.size() || ExpectedValues != ValueArgs.size()) {
    error(DiagnosticID::err_template_arg_count, UseLocation,
          {Definition.Name, std::to_string(ExpectedTypes + ExpectedValues),
           std::to_string(TypeArgs.size() + ValueArgs.size())});
    return {};
  }

  size_t TypeCheckIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind != TemplateParam::Kind::Type)
      continue;
    semir::TypeId Argument = TypeArgs[TypeCheckIndex++];
    const semir::Type &Record = Module.Types.get(Argument);
    bool Matches = true;
    if (Param.Constraint.empty() || Param.Constraint == "any")
      Matches = true;
    else if (Param.Constraint == "integer")
      Matches = Record.Kind == semir::TypeKind::Integer ||
                Record.Kind == semir::TypeKind::Byte;
    else if (Param.Constraint == "float")
      Matches = Record.Kind == semir::TypeKind::Float;
    else if (Param.Constraint == "ptr")
      Matches = Record.Kind == semir::TypeKind::Pointer;
    else if (Param.Constraint == "numeric")
      Matches = Record.Kind == semir::TypeKind::Integer ||
                Record.Kind == semir::TypeKind::Byte ||
                Record.Kind == semir::TypeKind::Float;
    else if (Param.Constraint == "scalar")
      Matches = Record.Kind == semir::TypeKind::Integer ||
                Record.Kind == semir::TypeKind::Byte ||
                Record.Kind == semir::TypeKind::Float ||
                Record.Kind == semir::TypeKind::Pointer;
    else if (Param.Constraint == "vector") {
      if (Record.Kind == semir::TypeKind::Vector) {
        semir::TypeKind Element =
            Module.Types.get(semir::TypeId(Record.Data0)).Kind;
        Matches = Element == semir::TypeKind::Integer ||
                  Element == semir::TypeKind::Byte ||
                  Element == semir::TypeKind::Float ||
                  Element == semir::TypeKind::Pointer;
      } else {
        Matches = false;
      }
    } else if (Param.Constraint == "aggregate")
      Matches = Record.Kind == semir::TypeKind::Array ||
                Record.Kind == semir::TypeKind::Struct;
    else if (Param.Constraint == "sized")
      Matches =
          Record.Kind != semir::TypeKind::Void &&
          Record.Kind != semir::TypeKind::Label &&
          Record.Kind != semir::TypeKind::Token &&
          Record.Kind != semir::TypeKind::Metadata &&
          Record.Kind != semir::TypeKind::Function &&
          !(Record.Kind == semir::TypeKind::Struct && (Record.Flags & 2) != 0);
    else {
      error(DiagnosticID::err_template_constraint_unknown, UseLocation,
            {Param.Constraint});
      return {};
    }
    if (!Matches) {
      error(DiagnosticID::err_template_constraint, UseLocation,
            {typeMangling(Argument), Param.Constraint});
      return {};
    }
  }

  llvm::SmallVector<semir::ConstantId, 0> CanonicalValues;
  size_t ValueCheckIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type)
      continue;
    semir::ConstantId Id = ValueArgs[ValueCheckIndex++];
    const semir::Constant &Constant = Module.Constants.get(Id);
    bool TypeMatches = sameType(Constant.Type, Param.Type);
    if (!TypeMatches) {
      const semir::Type &Actual = Module.Types.get(Constant.Type);
      const semir::Type &Expected = Module.Types.get(Param.Type);
      TypeMatches = Actual.Kind == semir::TypeKind::TargetExt &&
                    Expected.Kind == semir::TypeKind::TargetExt &&
                    Module.Names.get(semir::NameId(Actual.Data0)) == "str" &&
                    Module.Names.get(semir::NameId(Expected.Data0)) == "str";
    }
    bool KindMatches = false;
    switch (Param.ParamKind) {
    case TemplateParam::Kind::Integer:
      KindMatches = Constant.Kind == semir::ConstantKind::Integer;
      break;
    case TemplateParam::Kind::Float:
      KindMatches = Constant.Kind == semir::ConstantKind::Float;
      break;
    case TemplateParam::Kind::String:
      KindMatches = Constant.Kind == semir::ConstantKind::String;
      break;
    case TemplateParam::Kind::Type:
      break;
    }
    if (!TypeMatches || !KindMatches) {
      error(DiagnosticID::err_constant_type, UseLocation, {Param.Name});
      return {};
    }
    CanonicalValues.push_back(Id);
  }

  std::string Key = templateMangling(Definition, TypeArgs, CanonicalValues);
  auto Cached = InstantiationCache.find(Key);
  if (Cached != InstantiationCache.end())
    return Cached->second;

  // Bind template parameters.
  llvm::StringMap<semir::TypeId> SavedTypes;
  SavedTypes.swap(TypeBindings);
  llvm::StringMap<semir::ConstantId> SavedConstants;
  SavedConstants.swap(ConstBindings);
  size_t TypeIndex = 0;
  size_t ValueIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type) {
      TypeBindings[Param.Name] = TypeArgs[TypeIndex++];
    } else {
      ConstBindings[Param.Name] = CanonicalValues[ValueIndex++];
    }
  }
  ++InstantiationDepth;

  ParsedFile *SavedFile = ActiveFile;
  ActiveFile = Definition.File;
  auto ParseTemplateAttributes =
      [&](TokenCursor &Cursor,
          llvm::SmallVectorImpl<semir::AttributeId> &Attributes) {
        while (!Cursor.atEnd()) {
          if (Cursor.at(TokenKind::AttrGroup)) {
            unsigned Group = 0;
            llvm::StringRef Number = Cursor.spelling().drop_front();
            if (!Number.getAsInteger(10, Group)) {
              auto Found = AttributeGroups.find(Group);
              if (Found != AttributeGroups.end())
                Attributes.append(Found->second.begin(), Found->second.end());
            }
            Cursor.advance();
            continue;
          }
          if (!Cursor.at(TokenKind::Identifier) ||
              !isAttributeKeyword(Cursor.spelling()) ||
              isTypeKeyword(Cursor.spelling()))
            break;
          semir::AttributeId Attribute = parseSingleAttribute(Cursor);
          if (!Attribute.isValid())
            break;
          Attributes.push_back(Attribute);
        }
      };

  // Parse the return type and parameter list with substitutions active.
  TokenCursor ReturnCursor(this->syntax().Tokens, Definition.ReturnBegin,
                           Definition.ReturnEnd);
  llvm::SmallVector<semir::AttributeId, 0> ReturnAttributes;
  ParseTemplateAttributes(ReturnCursor, ReturnAttributes);
  TokenIndex ReturnTypeLocation = ReturnCursor.getIndex();
  semir::TypeId ReturnType = parseType(ReturnCursor);
  llvm::SmallVector<semir::TypeId, 0> ParamTypes;
  llvm::SmallVector<std::string, 0> ParamNames;
  llvm::SmallVector<TokenIndex, 0> ParamLocations;
  llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0>
      ParamAttributes;
  bool VarArg = false;

  TokenCursor Header(this->syntax().Tokens, Definition.ReturnEnd,
                     Definition.BodyOpen);
  while (!Header.atEnd() && !Header.at(TokenKind::LParen))
    Header.advance();
  if (Header.consume(TokenKind::LParen)) {
    while (!Header.atEnd() && !Header.at(TokenKind::RParen)) {
      if (Header.at(TokenKind::Ellipsis)) {
        VarArg = true;
        Header.advance();
        break;
      }
      llvm::SmallVector<semir::AttributeId, 0> Attributes;
      ParseTemplateAttributes(Header, Attributes);
      TokenIndex ParamTypeLocation = Header.getIndex();
      semir::TypeId ParamType = parseType(Header);
      ParseTemplateAttributes(Header, Attributes);
      std::string ParamName;
      if (Header.at(TokenKind::LocalName)) {
        ParamName = stripSigil(Header.spelling());
        Header.advance();
      }
      ParseTemplateAttributes(Header, Attributes);
      ParamTypes.push_back(ParamType);
      ParamNames.push_back(std::move(ParamName));
      ParamLocations.push_back(ParamTypeLocation);
      ParamAttributes.push_back(std::move(Attributes));
      if (!Header.consume(TokenKind::Comma))
        break;
    }
  }

  semir::NameId NameId = Module.Names.add(Key);
  semir::TypeId FunctionType =
      Module.Types.addFunction(ReturnType, ParamTypes, VarArg);
  validateTypePosition(ReturnType, TypePosition::Return, ReturnTypeLocation);
  for (size_t I = 0; I != ParamTypes.size(); ++I)
    validateTypePosition(ParamTypes[I], TypePosition::Parameter,
                         ParamLocations[I]);
  semir::Function Function;
  Function.Name = NameId;
  Function.Type = FunctionType;
  Function.Link = semir::Linkage::LinkOnceODR;
  Function.IsDeclaration = false;
  semir::FunctionId FunctionId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(Function);
  // Reserve the slot before parsing the body so recursive references reuse it.
  InstantiationCache[Key] = FunctionId;

  semir::Function &Stored = Module.Functions[FunctionId.getRawEncoding()];
  Stored.Attributes.append(Definition.Attributes.begin(),
                           Definition.Attributes.end());
  Stored.ReturnAttributes = std::move(ReturnAttributes);
  Stored.HasFastMathDefaults = Definition.HasFastMathDefaults;
  Stored.FastMathFlags = Definition.FastMathFlags;
  Stored.TargetCpu = Definition.TargetCpu;
  Stored.TargetFeatures = Definition.TargetFeatures;
  Stored.TuneCpu = Definition.TuneCpu;
  for (size_t I = 0; I != ParamTypes.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, ParamTypes[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add(ParamNames[I]));
    Stored.ParamAttributes.push_back(std::move(ParamAttributes[I]));
  }
  TokenIndex DefinitionToken =
      this->syntax().Tree.getTokenIndex(Definition.Node);
  validateTargetAttributeTargets(Stored.ReturnAttributes, DefinitionToken);
  validateTargetAttributeTargets(Stored.Attributes, DefinitionToken);
  for (const auto &Attributes : Stored.ParamAttributes)
    validateTargetAttributeTargets(Attributes, DefinitionToken);
  applyDefaultAttributes(Stored);
  getCImporter().addTargetExtensionAttributes(Stored);
  validateTargetSettings(Definition.Node, Stored);

  llvm::StringMap<semir::ValueId> SavedValues;
  SavedValues.swap(NamedValues);
  // Block labels are views into the per-function label storage, which the
  // template body replaces. Move the caller's storage out so its labels stay
  // valid while the template body is parsed, then restore both together.
  std::vector<std::string> SavedBlockLabels = std::move(NamedBlockLabels);
  llvm::DenseMap<llvm::StringRef, semir::BlockId> SavedBlocks;
  SavedBlocks.swap(NamedBlocks);
  llvm::StringMap<ConstValue> SavedConsts = ConstValues;
  const semir::Module *SavedTemplateModule = ActiveTemplateModule;
  TokenIndex SavedInstantiationLocation = ActiveInstantiationLocation;
  std::string SavedInstantiationArguments =
      std::move(ActiveInstantiationArguments);
  llvm::StringMap<semir::MetadataId> SavedMetadataDefs;
  bool UseTemplateMetadata = !Definition.MetadataDefs.empty();
  if (UseTemplateMetadata) {
    SavedMetadataDefs.swap(MetadataDefs);
    MetadataDefs = Definition.MetadataDefs;
  }
  ActiveTemplateModule = Definition.SourceModule;
  ActiveInstantiationLocation = UseLocation;
  {
    std::string Arguments;
    for (semir::TypeId Argument : TypeArgs) {
      if (!Arguments.empty())
        Arguments += ", ";
      Arguments += typeMangling(Argument);
    }
    for (semir::ConstantId Argument : ValueArgs) {
      if (!Arguments.empty())
        Arguments += ", ";
      const semir::Constant &Constant = Module.Constants.get(Argument);
      if (Constant.Kind == semir::ConstantKind::Integer) {
        llvm::SmallString<32> Text;
        Module.Constants.getInteger(Argument).toString(Text, 10, true);
        Arguments += Text.str();
      } else if (Constant.Kind == semir::ConstantKind::Float) {
        llvm::SmallString<32> Text;
        Module.Constants.getFloat(Argument).bitcastToAPInt().toString(Text, 16,
                                                                      false);
        Arguments += Text.str();
      } else if (Constant.Kind == semir::ConstantKind::String) {
        Arguments += Module.Constants.getString(Argument).str();
      }
    }
    ActiveInstantiationArguments = std::move(Arguments);
    InstantiationStack.push_back(
        {UseSourceLocation, ActiveInstantiationArguments});
  }
  parseTemplateBody(Definition, FunctionId, ParamNames);
  ActiveTemplateModule = SavedTemplateModule;
  if (UseTemplateMetadata)
    MetadataDefs.swap(SavedMetadataDefs);
  if (!InstantiationStack.empty())
    InstantiationStack.pop_back();
  ActiveInstantiationLocation = SavedInstantiationLocation;
  ActiveInstantiationArguments = std::move(SavedInstantiationArguments);
  ConstValues = std::move(SavedConsts);
  NamedValues.swap(SavedValues);
  NamedBlocks.swap(SavedBlocks);
  NamedBlockLabels = std::move(SavedBlockLabels);

  ActiveFile = SavedFile;
  --InstantiationDepth;
  TypeBindings.swap(SavedTypes);
  ConstBindings.swap(SavedConstants);
  return FunctionId;
}

void Sema::Impl::parseTemplateBody(const TemplateDef &Definition,
                                   semir::FunctionId FunctionId,
                                   llvm::ArrayRef<std::string> ParamNames) {
  const ParsedFile &File = Definition.File ? *Definition.File : Parsed;
  ParsedFile *SavedFile = ActiveFile;
  ActiveFile = Definition.File ? Definition.File : &Parsed;

  TokenIndex BodyBegin(Definition.BodyOpen.getRawEncoding() + 1);
  uint32_t Begin = BodyBegin.getRawEncoding();
  uint32_t End = Definition.BodyClose.getRawEncoding();

  // Compile-time statements are evaluated in source order and removed from
  // the instruction stream. Everything else is parsed by the normal function
  // body parser.
  llvm::SmallVector<Token, 0> BodyTokens;
  llvm::DenseMap<uint32_t, std::string> BodySpellings;
  llvm::DenseMap<uint32_t, uint32_t> BodyLines;
  // Line of the last token visited.  Tokens are scanned in order, so keeping
  // it here avoids a second line lookup when testing whether a token starts a
  // new line.
  uint32_t PreviousLine = 0;
  auto AppendBodyToken = [&](uint32_t Index) {
    uint32_t Position = static_cast<uint32_t>(BodyTokens.size());
    BodyTokens.push_back(File.Tokens.getToken(TokenIndex(Index)));
    BodySpellings[Position] = File.Tokens.getSpelling(TokenIndex(Index)).str();
    uint32_t Line = File.Tokens.getLine(TokenIndex(Index));
    BodyLines[Position] = Line;
    PreviousLine = Line;
  };

  uint32_t Index = Begin;
  while (Index < End) {
    llvm::StringRef Word = File.Tokens.getSpelling(TokenIndex(Index));
    if (Word != "static_assert" && Word != "const") {
      AppendBodyToken(Index);
      ++Index;
      continue;
    }
    bool LineStart =
        Index == Begin || File.Tokens.getLine(TokenIndex(Index)) > PreviousLine;
    if (LineStart) {
      uint32_t Last = Index;
      uint32_t Line = File.Tokens.getLine(TokenIndex(Index));
      unsigned Depth = 0;
      for (uint32_t J = Index; J < End; ++J) {
        TokenKind Kind = File.Tokens.getToken(TokenIndex(J)).Kind;
        if (Depth == 0 && J != Index &&
            File.Tokens.getLine(TokenIndex(J)) > Line)
          break;
        if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
            Kind == TokenKind::LBrace || Kind == TokenKind::Less)
          ++Depth;
        else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
                 Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
          if (Depth != 0)
            --Depth;
        }
        Last = J;
      }
      NodeKind MetaKind = Word == "static_assert" ? NodeKind::MetaStaticAssert
                                                  : NodeKind::MetaConst;
      NodeId Node = this->syntax().Tree.addNode(
          MetaKind, TokenIndex(Index), TokenIndex(Last),
          static_cast<uint32_t>(this->syntax().Tree.size()));
      if (Word == "static_assert")
        parseStaticAssert(Node);
      else
        parseConst(Node);
      PreviousLine = File.Tokens.getLine(TokenIndex(Last));
      Index = Last + 1;
      continue;
    }
    AppendBodyToken(Index);
    ++Index;
  }

  // Detect whether the body already begins with a label. Attributes before a
  // label are skipped.
  bool StartsWithLabel = false;
  size_t Probe = 0;
  while (Probe < BodyTokens.size()) {
    if (BodyTokens[Probe].Kind == TokenKind::Hash) {
      unsigned Depth = 0;
      ++Probe;
      while (Probe < BodyTokens.size()) {
        TokenKind Kind = BodyTokens[Probe].Kind;
        if (Kind == TokenKind::LBracket)
          ++Depth;
        else if (Kind == TokenKind::RBracket) {
          --Depth;
          if (Depth == 0) {
            ++Probe;
            break;
          }
        }
        ++Probe;
      }
      continue;
    }
    if ((BodyTokens[Probe].Kind == TokenKind::Identifier ||
         BodyTokens[Probe].Kind == TokenKind::String ||
         BodyTokens[Probe].Kind == TokenKind::Integer) &&
        Probe + 1 < BodyTokens.size() &&
        BodyTokens[Probe + 1].Kind == TokenKind::Colon)
      StartsWithLabel = true;
    break;
  }

  llvm::SmallVector<Token, 0> WrapperTokens;
  llvm::DenseMap<uint32_t, std::string> WrapperSpellings;
  llvm::DenseMap<uint32_t, uint32_t> WrapperLines;
  uint32_t SyntheticOffset = BodyTokens.empty() ? 0 : BodyTokens.front().Offset;
  uint32_t SyntheticLine = BodyTokens.empty()
                               ? File.Tokens.getLine(TokenIndex(Begin))
                               : BodyLines.lookup(0);
  auto AddSynthetic = [&](llvm::StringRef Text, TokenKind Kind) {
    uint32_t Position = static_cast<uint32_t>(WrapperTokens.size());
    WrapperTokens.push_back(
        Token{Kind, SyntheticOffset, static_cast<uint32_t>(Text.size())});
    WrapperSpellings[Position] = Text.str();
    WrapperLines[Position] = SyntheticLine;
  };
  AddSynthetic("define", TokenKind::Identifier);
  AddSynthetic("void", TokenKind::Identifier);
  AddSynthetic("@__pllvm_template_body", TokenKind::GlobalName);
  AddSynthetic("(", TokenKind::LParen);
  AddSynthetic(")", TokenKind::RParen);
  AddSynthetic("{", TokenKind::LBrace);
  if (!StartsWithLabel) {
    AddSynthetic("entry", TokenKind::Identifier);
    AddSynthetic(":", TokenKind::Colon);
  }
  for (size_t I = 0; I != BodyTokens.size(); ++I) {
    uint32_t Position = static_cast<uint32_t>(WrapperTokens.size());
    WrapperTokens.push_back(BodyTokens[I]);
    WrapperSpellings[Position] = BodySpellings.lookup(I);
    WrapperLines[Position] = BodyLines.lookup(I);
  }
  AddSynthetic("}", TokenKind::RBrace);
  WrapperTokens.push_back(
      Token{TokenKind::Eof,
            static_cast<uint32_t>(
                SourceManagerRef.getBuffer(File.getFileID()).size()),
            0});
  WrapperSpellings[static_cast<uint32_t>(WrapperTokens.size() - 1)] = "";

  TokenizedBuffer Wrapper(SourceManagerRef, File.getFileID(),
                          std::move(WrapperTokens), std::move(WrapperSpellings),
                          std::move(WrapperLines));
  ParsedFile Parsed =
      Parser::parseTokens(SourceManagerRef, std::move(Wrapper), Diagnostics);
  if (Diagnostics.hasErrors()) {
    ActiveFile = SavedFile;
    return;
  }
  NodeId FunctionNode;
  for (NodeId Item : Parsed.Items)
    if (Parsed.Tree.getNodeKind(Item) == NodeKind::FunctionDefinition) {
      FunctionNode = Item;
      break;
    }
  if (!FunctionNode.isValid()) {
    error(DiagnosticID::err_expected_token, Definition.Node,
          {"function body", "template body"});
    ActiveFile = SavedFile;
    return;
  }

  auto WrapperFile = std::make_unique<ParsedFile>(std::move(Parsed));
  ActiveFile = WrapperFile.get();
  FunctionInfo Info;
  Info.ID = FunctionId;
  Info.Node = FunctionNode;
  Info.BodyOpen = WrapperFile->Tree.getTokenIndex(FunctionNode);
  Info.BodyEnd = WrapperFile->Tree.getEndTokenIndex(FunctionNode);
  Info.HasBody = true;
  Info.ParamNames.append(ParamNames.begin(), ParamNames.end());
  parseFunctionBody(Info);
  ActiveFile = SavedFile;
}

semir::ConstantId Sema::Impl::parseTemplateReference(semir::TypeId Expected,
                                                     TokenCursor &Cursor,
                                                     unsigned Depth) {
  TokenIndex NameIndex = Cursor.getIndex();
  std::string Name = stripSigil(Cursor.spelling());
  Cursor.advance();
  llvm::SmallVector<semir::TypeId, 0> TypeArgs;
  llvm::SmallVector<semir::ConstantId, 0> ValueArgs;
  if (!Cursor.consume(TokenKind::Less)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(), {"<", Name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Expected);
  }
  const TemplateDef *Definition = findTemplateDefinition(Name);
  size_t ParameterIndex = 0;
  while (Definition && ParameterIndex < Definition->Params.size()) {
    const TemplateParam &Param = Definition->Params[ParameterIndex];
    if (Param.ParamKind != TemplateParam::Kind::Type && !Param.Type.isValid())
      break;
    if (Param.ParamKind == TemplateParam::Kind::Type) {
      TypeArgs.push_back(parseType(Cursor, Depth));
    } else {
      semir::TypeId ValueType = Param.Type;
      if (Module.Types.get(ValueType).Kind == semir::TypeKind::Integer) {
        TokenIndex Next;
        ValueArgs.push_back(parseTemplateIntExpression(
            ValueType, Cursor.getIndex(), Cursor.getEnd(), Next));
        Cursor.advanceTo(Next);
      } else {
        ValueArgs.push_back(parseConstant(ValueType, Cursor, Depth));
      }
    }
    ++ParameterIndex;
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  if (!Cursor.consume(TokenKind::Greater)) {
    error(DiagnosticID::err_template_too_many_args, NameIndex, {Name});
    unsigned Nesting = 0;
    while (!Cursor.atEnd()) {
      if (Cursor.at(TokenKind::Less))
        ++Nesting;
      else if (Cursor.at(TokenKind::Greater)) {
        if (Nesting == 0) {
          Cursor.advance();
          break;
        }
        --Nesting;
      }
      Cursor.advance();
    }
  }
  semir::FunctionId Function =
      instantiateTemplate(Name, TypeArgs, ValueArgs, NameIndex);
  if (!Function.isValid())
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Expected);
  semir::Function &Instantiated = Module.Functions[Function.getRawEncoding()];
  semir::TypeId ConstantType =
      Expected.isValid() ? Expected : Instantiated.Type;
  return Module.Constants.addFunction(ConstantType, Function);
}

const Sema::Impl::TemplateDef *
Sema::Impl::findTemplateDefinition(llvm::StringRef Name) {
  auto Found = Templates.find(Name);
  if (Found != Templates.end())
    return &Found->second;
  std::string Key = dependencyTemplateKey(Name);
  auto Dependency = Templates.find(Key);
  if (Dependency != Templates.end())
    return &Dependency->second;
  if (!importTemplateDependencyTemplate(Name))
    return nullptr;
  Dependency = Templates.find(Key);
  return Dependency == Templates.end() ? nullptr : &Dependency->second;
}

} // namespace pllvm
