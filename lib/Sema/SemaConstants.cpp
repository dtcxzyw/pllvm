// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

std::optional<semir::ConstantId>
Sema::Impl::getConstValue(llvm::StringRef Name) {
  if (ImportedSymbols.contains(Name))
    UsedImportedSymbols.insert(Name);
  if (const ConstValue *Local = findLocalConst(Name))
    return Local->Value;
  auto Binding = ConstBindings.find(Name);
  if (Binding != ConstBindings.end())
    return Binding->second;
  auto It = ConstValues.find(Name);
  if (It != ConstValues.end())
    return It->second.Value;
  if (ensureConstParsed(Name))
    return ConstValues[Name].Value;
  auto Dependency = TemplateDependencyConstants.find(Name);
  if (Dependency != TemplateDependencyConstants.end())
    return Dependency->second;
  if (importTemplateDependencyConstant(Name))
    return TemplateDependencyConstants[Name];
  return std::nullopt;
}

void Sema::Impl::prepareConstants() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaConst)
      continue;
    if (!isEnabled(Item))
      continue;
    uint32_t Position =
        this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
    if (Position + 1 >= this->syntax().Tokens.size())
      continue;
    ConstDefinitionNodes[stripSigil(
        this->syntax().Tokens.getSpelling(TokenIndex(Position + 1)))] = Item;
  }
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaConst)
      continue;
    if (!isEnabled(Item))
      continue;
    uint32_t Position =
        this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
    if (Position + 1 >= this->syntax().Tokens.size())
      continue;
    ensureConstParsed(stripSigil(
        this->syntax().Tokens.getSpelling(TokenIndex(Position + 1))));
  }
}

semir::ConstantId Sema::Impl::materializeMetaConstant(semir::TypeId Type,
                                                      const meta::Value &Value,
                                                      TokenIndex Location) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Integer) {
    if (Value.Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, Location, {"integer meta value"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    return Module.Constants.addInteger(Type,
                                       Value.Integer.sextOrTrunc(Record.Data0));
  }
  if (Record.Kind == semir::TypeKind::Byte) {
    if (Value.Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, Location, {"byte meta value"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    return Module.Constants.addInteger(Type,
                                       Value.Integer.sextOrTrunc(Record.Data0));
  }
  if (Record.Kind == semir::TypeKind::Float) {
    if (Value.Kind == meta::ValueKind::Float)
      return Module.Constants.addFloat(Type, Value.Float);
    if (Value.Kind == meta::ValueKind::Integer) {
      llvm::APFloat Floating(
          getFloatSemantics(static_cast<semir::FloatKind>(Record.Data0)));
      Floating.convertFromAPInt(Value.Integer, false,
                                llvm::APFloat::rmNearestTiesToEven);
      return Module.Constants.addFloat(Type, Floating);
    }
    error(DiagnosticID::err_meta_type, Location, {"floating-point meta value"});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  if (Record.Kind == semir::TypeKind::TargetExt) {
    llvm::StringRef Name = Module.Names.get(semir::NameId(Record.Data0));
    if (Name == "str" && Value.Kind == meta::ValueKind::String)
      return Module.Constants.addString(Type, Value.Text);
    if (Name == "list" && (Value.Kind == meta::ValueKind::List ||
                           Value.Kind == meta::ValueKind::Aggregate)) {
      llvm::ArrayRef<semir::TypeId> Parameters =
          Module.Types.getTypeList(Record.Data1, Record.Data2);
      semir::TypeId ElementType =
          Parameters.empty() ? Module.VoidType : Parameters.front();
      llvm::SmallVector<semir::ConstantId, 0> Elements;
      for (const meta::Value &Element : Value.Elements)
        Elements.push_back(
            materializeMetaConstant(ElementType, Element, Location));
      return Module.Constants.addAggregate(semir::ConstantKind::List, Type,
                                           Elements);
    }
  }
  error(DiagnosticID::err_meta_type, Location, {"scalar meta value"});
  return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
}

const Sema::Impl::ConstValue *
Sema::Impl::findLocalConst(llvm::StringRef Name) const {
  for (auto It = LocalConstScopes.rbegin(); It != LocalConstScopes.rend();
       ++It) {
    auto Found = It->Values.find(Name);
    if (Found != It->Values.end())
      return &Found->second;
  }
  return nullptr;
}

void Sema::Impl::storeConstant(llvm::StringRef Name, ConstValue Value,
                               TokenIndex Location) {
  if (!LocalConstScopes.empty()) {
    auto &Scope = LocalConstScopes.back().Values;
    if (Scope.count(Name)) {
      error(DiagnosticID::err_duplicate_definition, Location, {Name.str()});
      return;
    }
    Scope[Name] = std::move(Value);
    return;
  }
  if (ConstValues.count(Name)) {
    error(DiagnosticID::err_duplicate_definition, Location, {Name.str()});
    return;
  }
  ConstValues[Name] = std::move(Value);
  if (InstantiationDepth == 0)
    Module.ExportedConstants.push_back({Module.Names.add(Name),
                                        ConstValues[Name].Type,
                                        ConstValues[Name].Value});
}

bool Sema::Impl::ensureConstParsed(llvm::StringRef Name) {
  if (findLocalConst(Name) || ConstBindings.count(Name) ||
      ConstValues.count(Name))
    return true;
  auto It = ConstDefinitionNodes.find(Name);
  if (It == ConstDefinitionNodes.end())
    return false;
  if (!ConstsInProgress.insert(Name).second) {
    error(DiagnosticID::err_constant_cycle,
          this->syntax().Tree.getTokenIndex(It->second), {Name.str()});
    return false;
  }
  parseConst(It->second);
  ConstsInProgress.erase(Name);
  return ConstValues.count(Name) != 0;
}

void Sema::Impl::parseConst(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  if (!Cursor.consumeKeyword("const"))
    return;
  if (!Cursor.at(TokenKind::MetaName)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"meta name", Cursor.spelling().str()});
    return;
  }
  std::string Name = stripSigil(Cursor.spelling());
  TokenIndex NameIndex = Cursor.getIndex();
  Cursor.advance();
  if (!expect(Cursor, TokenKind::Equal, "="))
    return;
  semir::TypeId Type = parseType(Cursor);
  if (Cursor.atEnd()) {
    error(DiagnosticID::err_expected_constant, Cursor.getIndex());
    return;
  }

  semir::ConstantId Value;
  const semir::Type &TypeRecord = Module.Types.get(Type);
  semir::TypeKind TypeKind = TypeRecord.Kind;
  unsigned TypeData0 = TypeRecord.Data0;
  if (Cursor.atKeyword("meta") && Cursor.peek(1).Kind == TokenKind::LBrace) {
    TokenIndex Open = Cursor.peekIndex(1);
    unsigned Depth = 0;
    TokenIndex Close = Open;
    for (uint32_t I = Open.getRawEncoding(); I < this->syntax().Tokens.size();
         ++I) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LBrace)
        ++Depth;
      else if (Kind == TokenKind::RBrace) {
        if (--Depth == 0) {
          Close = TokenIndex(I);
          break;
        }
      }
    }
    auto Evaluated = evaluateInlineMetaBlock(Open, Close, Type);
    if (!Evaluated) {
      std::string Message = llvm::toString(Evaluated.takeError());
      error(DiagnosticID::err_meta_diagnostic, NameIndex, {Message});
      Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    } else {
      Value = materializeMetaConstant(Type, *Evaluated, NameIndex);
    }
    storeConstant(Name, ConstValue{Type, Value}, NameIndex);
    return;
  }
  if (TypeKind == semir::TypeKind::TargetExt &&
      Module.Names.get(semir::NameId(TypeData0)) == "list") {
    llvm::ArrayRef<semir::TypeId> Parameters =
        Module.Types.getTypeList(TypeRecord.Data1, TypeRecord.Data2);
    semir::TypeId ElementType =
        Parameters.empty() ? Module.VoidType : Parameters.front();
    if (!Parameters.empty()) {
      if (!Cursor.consume(TokenKind::LBracket)) {
        error(DiagnosticID::err_expected_token, Cursor.getIndex(),
              {"[", Cursor.spelling().str()});
      } else {
        llvm::SmallVector<semir::ConstantId, 0> Elements;
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
          Elements.push_back(parseConstant(ElementType, Cursor));
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        Cursor.consume(TokenKind::RBracket);
        Value = Module.Constants.addAggregate(semir::ConstantKind::List, Type,
                                              Elements);
        storeConstant(Name, ConstValue{Type, Value}, NameIndex);
        return;
      }
    }
  }
  if (Cursor.at(TokenKind::GlobalName) &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    std::string FunctionName = stripSigil(Cursor.spelling());
    TokenIndex CallLocation = Cursor.getIndex();
    Cursor.advance();
    llvm::SmallVector<meta::Value, 4> Arguments;
    bool Parsed = parseMetaArguments(Cursor, Arguments);
    auto Evaluated =
        Parsed ? callCompileTime(FunctionName, Arguments, CallLocation, false)
               : llvm::Expected<meta::Value>(
                     llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed meta call arguments"));
    if (!Evaluated) {
      std::string Message = llvm::toString(Evaluated.takeError());
      error(DiagnosticID::err_meta_diagnostic, CallLocation, {Message});
      Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    } else if (TypeKind == semir::TypeKind::Integer) {
      if (Evaluated->Kind != meta::ValueKind::Integer) {
        error(DiagnosticID::err_meta_type, CallLocation,
              {"integer meta function result", FunctionName});
        Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      } else {
        Value = Module.Constants.addInteger(
            Type, Evaluated->Integer.sextOrTrunc(TypeData0));
      }
    } else if (TypeKind == semir::TypeKind::Float) {
      if (Evaluated->Kind == meta::ValueKind::Float) {
        Value = Module.Constants.addFloat(Type, Evaluated->Float);
      } else if (Evaluated->Kind == meta::ValueKind::Integer) {
        llvm::APFloat Floating(getFloatSemantics(
            static_cast<semir::FloatKind>(Module.Types.get(Type).Data0)));
        Floating.convertFromAPInt(Evaluated->Integer, false,
                                  llvm::APFloat::rmNearestTiesToEven);
        Value = Module.Constants.addFloat(Type, Floating);
      } else {
        error(DiagnosticID::err_meta_type, CallLocation,
              {"floating-point meta function result", FunctionName});
        Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      }
    } else if (TypeKind == semir::TypeKind::TargetExt &&
               Module.Names.get(semir::NameId(TypeData0)) == "str") {
      if (Evaluated->Kind == meta::ValueKind::String) {
        Value = Module.Constants.addString(Type, Evaluated->Text);
      } else {
        error(DiagnosticID::err_meta_type, CallLocation,
              {"string meta function result", FunctionName});
        Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      }
    } else {
      error(DiagnosticID::err_meta_type, CallLocation,
            {"scalar meta function result", FunctionName});
      Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    storeConstant(Name, ConstValue{Type, Value}, NameIndex);
    return;
  }
  if (TypeKind == semir::TypeKind::Integer) {
    llvm::APInt Result = parseMetaIntExpr(Cursor, 1024);
    unsigned Bits = TypeData0;
    if (!Result.isSignedIntN(Bits) && !Result.isIntN(Bits)) {
      llvm::SmallString<32> Text;
      Result.toString(Text, 10, true);
      error(DiagnosticID::err_integer_range, NameIndex,
            {Text.str().str(), std::to_string(Bits)});
    }
    Value = Module.Constants.addInteger(Type, Result.sextOrTrunc(Bits));
  } else if (TypeKind == semir::TypeKind::Float) {
    Value = parseConstant(Type, Cursor);
  } else if (TypeKind == semir::TypeKind::TargetExt &&
             Module.Names.get(semir::NameId(TypeData0)) == "str") {
    Value = parseConstant(Type, Cursor);
  } else {
    Value = parseConstant(Type, Cursor);
  }

  storeConstant(Name, ConstValue{Type, Value}, NameIndex);
}

void Sema::Impl::evaluateFunctionConstants(const FunctionInfo &Info) {
  if (!Info.BodyOpen.isValid() || !Info.BodyEnd.isValid())
    return;
  uint32_t Begin = Info.BodyOpen.getRawEncoding() + 1;
  uint32_t End = Info.BodyEnd.getRawEncoding();
  for (uint32_t Index = Begin; Index < End; ++Index) {
    TokenIndex CurrentTokenIndex(Index);
    TokenKind Kind = this->syntax().Tokens.getToken(CurrentTokenIndex).Kind;
    if (Kind == TokenKind::LBrace) {
      LocalConstScopes.push_back(ConstScope{});
      continue;
    }
    if (Kind == TokenKind::RBrace) {
      if (LocalConstScopes.size() > 1)
        LocalConstScopes.pop_back();
      continue;
    }
    // Only declarations at the start of a line are hoisted.  Check the
    // token kind and spelling first because computing a token's line requires
    // a binary search over the file's line table, and these words are rare.
    if (Kind != TokenKind::Identifier)
      continue;
    llvm::StringRef Word = this->syntax().Tokens.getSpelling(CurrentTokenIndex);
    if (Word != "const" && Word != "static_assert")
      continue;
    bool LineStart = Index == Begin ||
                     this->syntax().Tokens.getLine(CurrentTokenIndex) >
                         this->syntax().Tokens.getLine(TokenIndex(Index - 1));
    if (!LineStart)
      continue;
    uint32_t Last = Index;
    uint32_t Line = this->syntax().Tokens.getLine(CurrentTokenIndex);
    unsigned Depth = 0;
    for (uint32_t J = Index; J < End; ++J) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(J)).Kind;
      if (Depth == 0 && J != Index &&
          this->syntax().Tokens.getLine(TokenIndex(J)) > Line)
        break;
      bool TrackAngles = Word == "const";
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || (TrackAngles && Kind == TokenKind::Less))
        ++Depth;
      else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::RBrace ||
               (TrackAngles && Kind == TokenKind::Greater)) {
        if (Depth != 0)
          --Depth;
      }
      Last = J;
    }
    NodeKind MetaKind = Word == "static_assert" ? NodeKind::MetaStaticAssert
                                                : NodeKind::MetaConst;
    NodeId Node = this->syntax().Tree.addNode(
        MetaKind, CurrentTokenIndex, TokenIndex(Last),
        static_cast<uint32_t>(this->syntax().Tree.size()));
    if (Word == "static_assert")
      parseStaticAssert(Node);
    else
      parseConst(Node);
    Index = Last;
  }
}

llvm::APInt Sema::Impl::parseMetaIntExpr(TokenCursor &Cursor, unsigned Width,
                                         unsigned MinPrecedence,
                                         unsigned Depth) {
  // Values carry their own width: Width is only the minimum evaluation width.
  // Literals and operations widen as needed so evaluation is arbitrary
  // precision and never wraps, matching the documented language semantics.
  if (Depth > 256) {
    error(DiagnosticID::err_constant_limit, Cursor.getIndex());
    return llvm::APInt(Width, 0);
  }
  auto ParsePrimary = [&]() -> llvm::APInt {
    if (Cursor.at(TokenKind::LParen)) {
      Cursor.advance();
      // Bound nesting here so the balanced group is consumed even when the
      // limit is hit; otherwise the caller would see the inner '(' where it
      // expects ')'.
      if (Depth + 1 > 256) {
        error(DiagnosticID::err_constant_limit, Cursor.getIndex());
        unsigned Nesting = 1;
        while (!Cursor.atEnd() && Nesting != 0) {
          if (Cursor.at(TokenKind::LParen))
            ++Nesting;
          else if (Cursor.at(TokenKind::RParen))
            --Nesting;
          Cursor.advance();
        }
        return llvm::APInt(Width, 0);
      }
      llvm::APInt Value = parseMetaIntExpr(Cursor, Width, 0, Depth + 1);
      expect(Cursor, TokenKind::RParen, ")");
      return Value;
    }
    if (Cursor.at(TokenKind::Minus) || Cursor.at(TokenKind::Plus) ||
        Cursor.at(TokenKind::Tilde)) {
      bool Negative = Cursor.at(TokenKind::Minus);
      bool Complement = Cursor.at(TokenKind::Tilde);
      Cursor.advance();
      llvm::APInt Value = parseMetaIntExpr(Cursor, Width, 12, Depth + 1);
      if (Negative)
        return -Value.sext(Value.getBitWidth() + 1);
      if (Complement)
        return ~Value;
      return Value;
    }
    if (Cursor.at(TokenKind::Identifier)) {
      llvm::StringRef Keyword = Cursor.spelling();
      if (Keyword == "sizeof" || Keyword == "alignof" ||
          Keyword == "offsetof") {
        TokenIndex Location = Cursor.getIndex();
        Cursor.advance();
        if (!Cursor.consume(TokenKind::LParen)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {"(", Cursor.spelling().str()});
          return llvm::APInt(Width, 0);
        }
        semir::TypeId Type = parseType(Cursor);
        if (Keyword == "sizeof" || Keyword == "alignof") {
          expect(Cursor, TokenKind::RParen, ")");
          uint64_t Size =
              Keyword == "sizeof" ? getTypeSize(Type) : getTypeAlign(Type);
          return llvm::APInt(Width, Size);
        }
        if (!Cursor.consume(TokenKind::Comma)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {",", Cursor.spelling().str()});
        }
        if (!Cursor.consume(TokenKind::Dot)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {".", Cursor.spelling().str()});
          expect(Cursor, TokenKind::RParen, ")");
          return llvm::APInt(Width, 0);
        }
        if (!Cursor.at(TokenKind::Identifier)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {"field name", Cursor.spelling().str()});
          expect(Cursor, TokenKind::RParen, ")");
          return llvm::APInt(Width, 0);
        }
        std::string FieldName = Cursor.spelling().str();
        Cursor.advance();
        expect(Cursor, TokenKind::RParen, ")");
        std::optional<unsigned> Field =
            semir::findStructFieldIndex(Module, Type, FieldName);
        if (!Field) {
          std::string TypeName = typeSpelling(Type);
          if (Type.isValid() &&
              Module.Types.get(Type).Kind == semir::TypeKind::Struct) {
            semir::NameId Name(Module.Types.get(Type).Data2);
            if (Name.isValid())
              TypeName = ("%" + Module.Names.get(Name)).str();
          }
          error(DiagnosticID::err_unknown_field, Location,
                {TypeName, FieldName});
          return llvm::APInt(Width, 0);
        }
        std::optional<uint64_t> Offset = semir::getStructFieldOffset(
            Module, Type, *Field, getPointerWidth());
        if (!Offset) {
          error(DiagnosticID::err_invalid_constant, Location,
                {"cannot compute the offset of field '" + FieldName + "'"});
          return llvm::APInt(Width, 0);
        }
        return llvm::APInt(Width, *Offset);
      }
    }
    if (Cursor.at(TokenKind::MetaName)) {
      std::string Name = stripSigil(Cursor.spelling());
      TokenIndex Location = Cursor.getIndex();
      Cursor.advance();
      auto Constant = getConstValue(Name);
      if (!Constant) {
        error(DiagnosticID::err_unknown_symbol, Location, {Name});
        return llvm::APInt(Width, 0);
      }
      if (!Constant->isValid()) {
        error(DiagnosticID::err_unknown_symbol, Location, {Name});
        return llvm::APInt(Width, 0);
      }
      if (Module.Constants.get(*Constant).Kind !=
          semir::ConstantKind::Integer) {
        error(DiagnosticID::err_constant, Location,
              {"constant is not an integer"});
        return llvm::APInt(Width, 0);
      }
      llvm::APInt Value = Module.Constants.getInteger(*Constant);
      if (Value.getBitWidth() < Width)
        Value = Value.sext(Width);
      return Value;
    }
    if (Cursor.at(TokenKind::Integer)) {
      llvm::StringRef Text = Cursor.spelling();
      Cursor.advance();
      bool Negative = false;
      if (Text.starts_with("-")) {
        Negative = true;
        Text = Text.drop_front();
      }
      unsigned Radix = 10;
      if (Text.starts_with("0x") || Text.starts_with("0X")) {
        Text = Text.drop_front(2);
        Radix = 16;
      }
      // Four bits per digit is an upper bound for base 2, 10, and 16, so the
      // literal is never truncated. The extra bit keeps it a signed value.
      unsigned Bits =
          std::max(Width, static_cast<unsigned>(Text.size()) * 4 + 1);
      llvm::APInt Value(Bits, Text, Radix);
      if (Negative)
        Value = -Value.sext(Bits + 1);
      return Value;
    }
    error(DiagnosticID::err_expected_constant, Cursor.getIndex());
    Cursor.advance();
    return llvm::APInt(Width, 0);
  };

  llvm::APInt Lhs = ParsePrimary();
  while (true) {
    llvm::StringRef Op;
    unsigned Precedence = 0;
    if (Cursor.at(TokenKind::Pipe)) {
      Op = "|";
      Precedence = 1;
    } else if (Cursor.at(TokenKind::Caret)) {
      Op = "^";
      Precedence = 2;
    } else if (Cursor.at(TokenKind::Ampersand)) {
      Op = "&";
      Precedence = 3;
    } else if (Cursor.at(TokenKind::LessLess) ||
               Cursor.at(TokenKind::GreaterGreater)) {
      Op = Cursor.spelling();
      Precedence = 4;
    } else if (Cursor.at(TokenKind::Plus) || Cursor.at(TokenKind::Minus)) {
      Op = Cursor.spelling();
      Precedence = 5;
    } else if (Cursor.at(TokenKind::Star) || Cursor.at(TokenKind::Slash) ||
               Cursor.at(TokenKind::Percent)) {
      Op = Cursor.spelling();
      Precedence = 6;
    } else {
      break;
    }
    if (Precedence < MinPrecedence)
      break;
    Cursor.advance();
    llvm::APInt Rhs =
        parseMetaIntExpr(Cursor, Width, Precedence + 1, Depth + 1);
    if (Op == "|" || Op == "^" || Op == "&") {
      unsigned Bits = std::max(Lhs.getBitWidth(), Rhs.getBitWidth());
      Lhs = Lhs.sext(Bits);
      Rhs = Rhs.sext(Bits);
      if (Op == "|")
        Lhs |= Rhs;
      else if (Op == "^")
        Lhs ^= Rhs;
      else
        Lhs &= Rhs;
    } else if (Op == "<<" || Op == ">>") {
      if (Rhs.isNegative()) {
        error(DiagnosticID::err_negative_shift, Cursor.getIndex());
        Lhs = llvm::APInt(Width, 0);
      } else if (Rhs.getActiveBits() > 64 ||
                 Rhs.getLimitedValue() > (1u << 20)) {
        error(DiagnosticID::err_constant_limit, Cursor.getIndex());
        Lhs = llvm::APInt(Width, 0);
      } else {
        unsigned Count = static_cast<unsigned>(Rhs.getLimitedValue());
        if (Op == "<<") {
          unsigned Bits = Lhs.getBitWidth() + Count + 1;
          Lhs = Lhs.sext(Bits) << Count;
        } else if (Count >= Lhs.getBitWidth()) {
          Lhs = Lhs.isNegative() ? llvm::APInt::getAllOnes(Lhs.getBitWidth())
                                 : llvm::APInt(Width, 0);
        } else {
          Lhs = Lhs.ashr(Count);
        }
      }
    } else if (Op == "+" || Op == "-") {
      unsigned Bits = std::max(Lhs.getBitWidth(), Rhs.getBitWidth()) + 1;
      Lhs = Lhs.sext(Bits);
      Rhs = Rhs.sext(Bits);
      Lhs = Op == "+" ? Lhs + Rhs : Lhs - Rhs;
    } else if (Op == "*") {
      unsigned Bits = Lhs.getBitWidth() + Rhs.getBitWidth();
      Lhs = Lhs.sext(Bits);
      Rhs = Rhs.sext(Bits);
      Lhs *= Rhs;
    } else if (Op == "/" || Op == "%") {
      if (Rhs.isZero()) {
        error(DiagnosticID::err_division_by_zero, Cursor.getIndex());
        Lhs = llvm::APInt(Width, 0);
      } else {
        unsigned Bits = std::max(Lhs.getBitWidth(), Rhs.getBitWidth()) + 1;
        Lhs = Lhs.sext(Bits);
        Rhs = Rhs.sext(Bits);
        Lhs = Op == "/" ? Lhs.sdiv(Rhs) : Lhs.srem(Rhs);
      }
    }
  }
  return Lhs;
}

semir::ConstantId Sema::Impl::parseIntegerConstant(semir::TypeId Type,
                                                   llvm::StringRef Spelling) {
  const semir::Type &TypeRecord = Module.Types.get(Type);
  unsigned Bits = TypeRecord.Kind == semir::TypeKind::Integer ||
                          TypeRecord.Kind == semir::TypeKind::Byte
                      ? TypeRecord.Data0
                      : 64;
  bool Negative = false;
  llvm::StringRef Original = Spelling;
  if (Spelling.starts_with("-")) {
    Negative = true;
    Spelling = Spelling.drop_front();
  } else if (Spelling.starts_with("+")) {
    error(DiagnosticID::err_invalid_integer, DiagnosticToken, {Original.str()});
    Spelling = Spelling.drop_front();
  }
  unsigned Radix = 10;
  if (Spelling.starts_with("u0x") || Spelling.starts_with("s0x")) {
    Spelling = Spelling.drop_front(3);
    Radix = 16;
  } else if (Spelling.starts_with("0x") || Spelling.starts_with("0X")) {
    // LLVM integer literals are decimal; hexadecimal bit patterns are only
    // valid as floating-point constants.
    error(DiagnosticID::err_invalid_integer, DiagnosticToken, {Original.str()});
    Spelling = Spelling.drop_front(2);
    Radix = 16;
  }
  unsigned ParseBits =
      std::max(Bits + 1, static_cast<unsigned>(Spelling.size() * 4 + 1));
  llvm::APInt Magnitude(ParseBits, Spelling, Radix);
  llvm::APInt SignedLimit = llvm::APInt::getOneBitSet(ParseBits, Bits - 1);
  bool InRange =
      Negative ? Magnitude.ule(SignedLimit) : Magnitude.getActiveBits() <= Bits;
  if (!InRange) {
    llvm::SmallString<32> ValueText;
    Magnitude.toString(ValueText, 10, false);
    llvm::SmallVector<std::string, 2> RangeArgs;
    RangeArgs.push_back(ValueText.str().str());
    RangeArgs.push_back(std::to_string(Bits));
    error(DiagnosticID::err_integer_range, DiagnosticToken, RangeArgs);
  }
  llvm::APInt Value =
      Negative ? (-Magnitude).trunc(Bits) : Magnitude.trunc(Bits);
  return Module.Constants.addInteger(Type, Value);
}

semir::ConstantId Sema::Impl::parseFloatConstant(semir::TypeId Type,
                                                 llvm::StringRef Spelling) {
  const semir::Type &TypeRecord = Module.Types.get(Type);
  semir::FloatKind Kind = semir::FloatKind::Double;
  if (TypeRecord.Kind == semir::TypeKind::Float)
    Kind = static_cast<semir::FloatKind>(TypeRecord.Data0);
  const llvm::fltSemantics &Semantics = getFloatSemantics(Kind);
  llvm::APFloat Value(Semantics);
  const unsigned Bits = llvm::APFloat::semanticsSizeInBits(Semantics);

  llvm::StringRef Text = Spelling;
  bool Negative = Text.starts_with("-");
  if (Negative || Text.starts_with("+"))
    Text = Text.drop_front();
  // A hexadecimal floating literal contains a radix point or a binary
  // exponent (for example 0x1.8p3). Other 0x spellings are deprecated raw
  // bit patterns with a leading K/L/M/H/R prefix or a plain 64-bit pattern.
  bool HexFloat = Text.starts_with("0x") &&
                  Text.find_first_of(".pP") != llvm::StringRef::npos;
  auto Invalid = [&](llvm::StringRef Detail) {
    error(DiagnosticID::err_invalid_float, DiagnosticToken,
          {Spelling.str() + " (" + Detail.str() + ")"});
    return Module.Constants.addFloat(Type, llvm::APFloat::getZero(Semantics));
  };
  auto PayloadValue = [&](llvm::StringRef Payload,
                          bool Signaling) -> std::optional<llvm::APFloat> {
    if (!Payload.consume_front("0x") || Payload.empty() ||
        !llvm::all_of(Payload, [](char Character) {
          return llvm::isHexDigit(Character);
        }))
      return std::nullopt;
    unsigned Width = std::max<unsigned>(1, Payload.size() * 4);
    llvm::APInt Pattern(Width, Payload, 16);
    Pattern = Pattern.zextOrTrunc(llvm::APFloat::semanticsPrecision(Semantics));
    return Signaling ? llvm::APFloat::getSNaN(Semantics, Negative, &Pattern)
                     : llvm::APFloat::getQNaN(Semantics, Negative, &Pattern);
  };

  if (Text == "inf") {
    Value = llvm::APFloat::getInf(Semantics, Negative);
  } else if (Text == "qnan") {
    Value = llvm::APFloat::getQNaN(Semantics, Negative);
  } else if (Text.starts_with("nan(") || Text.starts_with("snan(")) {
    bool Signaling = Text.starts_with("snan(");
    size_t Open = Text.find('(');
    size_t Close = Text.rfind(')');
    if (Close == llvm::StringRef::npos || Close != Text.size() - 1 ||
        Close <= Open + 1)
      return Invalid("malformed NaN payload");
    auto Payload = PayloadValue(Text.slice(Open + 1, Close), Signaling);
    if (!Payload)
      return Invalid("malformed NaN payload");
    Value = *Payload;
  } else if (Text.starts_with("f0x")) {
    llvm::StringRef PatternText = Text.drop_front(3);
    if (PatternText.empty() || PatternText.size() * 4 != Bits ||
        !llvm::all_of(PatternText, [](char Character) {
          return llvm::isHexDigit(Character);
        }))
      return Invalid("incorrect bit width");
    Value = llvm::APFloat(Semantics, llvm::APInt(Bits, PatternText, 16));
  } else if (Text.starts_with("0x") && !HexFloat) {
    llvm::StringRef PatternText = Text.drop_front(2);
    char Prefix = PatternText.empty() ? '\0' : PatternText.front();
    if (Prefix == 'K' || Prefix == 'L' || Prefix == 'M' || Prefix == 'H' ||
        Prefix == 'R') {
      PatternText = PatternText.drop_front();
      const llvm::fltSemantics *Expected = &llvm::APFloat::IEEEdouble();
      switch (Prefix) {
      case 'K':
        Expected = &llvm::APFloat::x87DoubleExtended();
        break;
      case 'L':
        Expected = &llvm::APFloat::IEEEquad();
        break;
      case 'M':
        Expected = &llvm::APFloat::PPCDoubleDouble();
        break;
      case 'H':
        Expected = &llvm::APFloat::IEEEhalf();
        break;
      case 'R':
        Expected = &llvm::APFloat::BFloat();
        break;
      default:
        llvm_unreachable("unhandled floating-point prefix");
      }
      if (&Semantics != Expected ||
          PatternText.size() * 4 !=
              llvm::APFloat::semanticsSizeInBits(*Expected) ||
          !llvm::all_of(PatternText, [](char Character) {
            return llvm::isHexDigit(Character);
          }))
        return Invalid("incorrect bit width");
      Value = llvm::APFloat(
          *Expected, llvm::APInt(llvm::APFloat::semanticsSizeInBits(*Expected),
                                 PatternText, 16));
    } else {
      if (PatternText.empty() || PatternText.size() > 16 ||
          !llvm::all_of(PatternText, [](char Character) {
            return llvm::isHexDigit(Character);
          }))
        return Invalid("malformed hexadecimal constant");
      llvm::APFloat Parsed(llvm::APFloat::IEEEdouble(),
                           llvm::APInt(64, PatternText, 16));
      if (&Semantics != &llvm::APFloat::IEEEdouble()) {
        bool Ignored = false;
        Parsed.convert(Semantics, llvm::APFloat::rmNearestTiesToEven, &Ignored);
      }
      Value = Parsed;
    }
  } else {
    llvm::Expected<llvm::APFloat::opStatus> Status =
        Value.convertFromString(Spelling, llvm::APFloat::rmNearestTiesToEven);
    if (!Status) {
      error(DiagnosticID::err_invalid_float, DiagnosticToken, {Spelling.str()});
      llvm::consumeError(Status.takeError());
      Value = llvm::APFloat::getZero(Semantics);
    } else if (*Status & llvm::APFloat::opOverflow) {
      return Invalid("overflow");
    } else if ((*Status & llvm::APFloat::opUnderflow) && Value.isZero()) {
      return Invalid("underflow");
    }
  }
  return Module.Constants.addFloat(Type, Value);
}

} // namespace pllvm
