// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

bool Sema::Impl::parseMetaArgument(TokenCursor &Cursor, meta::Value &Value,
                                   bool AllowBuilder) {
  if (Cursor.atEnd())
    return false;
  semir::TypeId DeclaredType;
  llvm::StringRef DeclaredName;
  if (Cursor.at(TokenKind::Identifier) && Cursor.spelling() == "type") {
    Cursor.advance();
    semir::TypeId Type = parseType(Cursor);
    Value = meta::Value::handle(meta::ValueKind::Type, Type.getRawEncoding());
    return true;
  }
  if (Cursor.at(TokenKind::Identifier) && Cursor.spelling() == "symbol") {
    Cursor.advance();
    if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName)) {
      Value = meta::Value::text(meta::ValueKind::Symbol,
                                stripSigil(Cursor.spelling()));
      Cursor.advance();
      return true;
    }
    return false;
  }
  if (Cursor.at(TokenKind::Identifier) &&
      (isTypeKeyword(Cursor.spelling()) ||
       isIntegerTypeName(Cursor.spelling()) ||
       isFloatTypeName(Cursor.spelling()) || Cursor.spelling() == "str" ||
       Cursor.spelling() == "string")) {
    DeclaredName = Cursor.spelling();
    DeclaredType = parseType(Cursor);
    if (Cursor.at(TokenKind::Comma) || Cursor.at(TokenKind::RParen) ||
        Cursor.at(TokenKind::RBracket) || Cursor.atEnd()) {
      Value = meta::Value::handle(meta::ValueKind::Type,
                                  DeclaredType.getRawEncoding());
      return true;
    }
  }
  if (Cursor.at(TokenKind::Integer)) {
    llvm::StringRef Text = Cursor.spelling();
    bool Negative = false;
    unsigned Radix = 10;
    if (Text.starts_with("0x") || Text.starts_with("0X")) {
      Text = Text.drop_front(2);
      Radix = 16;
    }
    unsigned Bits = 64;
    if (DeclaredType.isValid()) {
      const semir::Type &Type = Module.Types.get(DeclaredType);
      if (Type.Kind == semir::TypeKind::Integer ||
          Type.Kind == semir::TypeKind::Byte)
        Bits = Type.Data0;
    }
    llvm::APInt Integer(Bits, Text, Radix);
    if (Negative)
      Integer = -Integer;
    Cursor.advance();
    Value = meta::Value::integer(std::move(Integer));
    return true;
  }
  if (Cursor.at(TokenKind::Float) || Cursor.at(TokenKind::Integer)) {
    const llvm::fltSemantics *Semantics = &llvm::APFloat::IEEEdouble();
    llvm::StringRef Name = DeclaredName;
    if (Name == "float")
      Semantics = &llvm::APFloat::IEEEsingle();
    else if (Name == "half")
      Semantics = &llvm::APFloat::IEEEhalf();
    else if (Name == "bfloat")
      Semantics = &llvm::APFloat::BFloat();
    else if (Name == "x86_fp80")
      Semantics = &llvm::APFloat::x87DoubleExtended();
    else if (Name == "fp128")
      Semantics = &llvm::APFloat::IEEEquad();
    else if (Name == "ppc_fp128")
      Semantics = &llvm::APFloat::PPCDoubleDouble();
    llvm::APFloat Floating(*Semantics);
    llvm::StringRef Text = Cursor.spelling();
    Cursor.advance();
    auto Status =
        Floating.convertFromString(Text, llvm::APFloat::rmNearestTiesToEven);
    if (!Status) {
      llvm::consumeError(Status.takeError());
      return false;
    }
    Value = meta::Value::floating(std::move(Floating));
    return true;
  }
  if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
    Value =
        meta::Value::text(meta::ValueKind::String, unquote(Cursor.spelling()));
    Cursor.advance();
    return true;
  }
  if ((Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::GlobalName)) &&
      Cursor.peek(1).Kind != TokenKind::LParen) {
    // A named type used as a meta type argument: %Pair, %dep.Pair, or a
    // template type binding. Only treat the token as a type when the name is
    // already known, so a stray SSA name does not produce a type diagnostic.
    std::string Name = stripSigil(Cursor.spelling());
    if (TypeBindings.contains(Name) || NamedTypes.contains(Name)) {
      semir::TypeId Type = lookupTypeBinding(Name);
      if (!Type.isValid())
        Type = lookupNamedType(Name, Cursor.getIndex());
      Cursor.advance();
      Value = meta::Value::handle(meta::ValueKind::Type, Type.getRawEncoding());
      return true;
    }
  }
  if (Cursor.at(TokenKind::MetaName)) {
    std::string Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    auto Constant = findMetaConstantValue(Name);
    if (!Constant)
      return false;
    Value = *Constant;
    return true;
  }
  if (Cursor.at(TokenKind::GlobalName) &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    std::string FunctionName = stripSigil(Cursor.spelling());
    TokenIndex CallLocation = Cursor.getIndex();
    Cursor.advance();
    llvm::SmallVector<meta::Value, 4> Arguments;
    if (!parseMetaArguments(Cursor, Arguments, AllowBuilder))
      return false;
    auto Result =
        callCompileTime(FunctionName, Arguments, CallLocation, AllowBuilder);
    if (!Result) {
      llvm::consumeError(Result.takeError());
      return false;
    }
    Value = *Result;
    return true;
  }
  auto StartsTypeLiteral = [&]() -> bool {
    if (Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::Less))
      return true;
    if (Cursor.at(TokenKind::LBracket)) {
      TokenKind First = Cursor.peek(1).Kind;
      bool CountStart =
          First == TokenKind::Integer || First == TokenKind::MetaName;
      return CountStart && Cursor.peek(2).Kind == TokenKind::Identifier &&
             Cursor.spelling(2) == "x";
    }
    return false;
  };
  if (StartsTypeLiteral()) {
    semir::TypeId Type = parseType(Cursor);
    Value = meta::Value::handle(meta::ValueKind::Type, Type.getRawEncoding());
    return true;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Cursor.advance();
    llvm::SmallVector<meta::Value, 4> Elements;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
      meta::Value Element;
      if (!parseMetaArgument(Cursor, Element, AllowBuilder))
        return false;
      Elements.push_back(std::move(Element));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    if (!Cursor.consume(TokenKind::RBracket))
      return false;
    std::vector<meta::Value> List;
    List.reserve(Elements.size());
    for (meta::Value &Element : Elements)
      List.push_back(std::move(Element));
    Value = meta::Value::list(std::move(List));
    return true;
  }
  return false;
}

bool Sema::Impl::parseMetaArguments(
    TokenCursor &Cursor, llvm::SmallVectorImpl<meta::Value> &Arguments,
    bool AllowBuilder) {
  if (!Cursor.consume(TokenKind::LParen))
    return false;
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
    meta::Value Argument;
    if (!parseMetaArgument(Cursor, Argument, AllowBuilder))
      return false;
    Arguments.push_back(std::move(Argument));
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  return Cursor.consume(TokenKind::RParen);
}

llvm::Expected<meta::Value>
Sema::Impl::evaluateInlineMetaBlock(TokenIndex Open, TokenIndex Close,
                                    semir::TypeId ResultType) {
  meta::FunctionDefinition Function;
  Function.Name = "<inline meta block>";
  Function.Tokens = &this->syntax().Tokens;
  Function.BodyOpen = Open;
  Function.BodyClose = Close;
  const semir::Type &Type = Module.Types.get(ResultType);
  if (Type.Kind == semir::TypeKind::Integer) {
    Function.ReturnKind = meta::ValueKind::Integer;
    Function.ReturnBits = Type.Data0;
  } else if (Type.Kind == semir::TypeKind::Float) {
    Function.ReturnKind = meta::ValueKind::Float;
  } else if (Type.Kind == semir::TypeKind::TargetExt &&
             Module.Names.get(semir::NameId(Type.Data0)) == "str") {
    Function.ReturnKind = meta::ValueKind::String;
  }
  ExecutionScope Scope(*this, Function.Tokens, Open);
  CompileTimeRuntime Runtime(*this, false);
  meta::Engine Engine(Runtime, Diagnostics);
  return Engine.execute(Function, {});
}

bool Sema::Impl::evaluateMetaPredicate(llvm::StringRef Function,
                                       TokenCursor &Cursor, bool &Condition) {
  const meta::MetaFunction *Helper = meta::findMetaFunction(Function);
  if (!Helper)
    return false;
  if (!Cursor.consume(TokenKind::LParen))
    return true;
  llvm::SmallVector<semir::TypeId, 2> Types;
  llvm::SmallVector<uint64_t, 2> Integers;
  llvm::SmallVector<std::string, 2> Strings;
  for (size_t I = 0; I != Helper->Params.size(); ++I) {
    if (I != 0)
      Cursor.consume(TokenKind::Comma);
    if (Helper->Params[I] == meta::MetaParamKind::Type) {
      Types.push_back(parseType(Cursor));
    } else if (Helper->Params[I] == meta::MetaParamKind::String) {
      if (!Cursor.at(TokenKind::String)) {
        error(DiagnosticID::err_expected_token, Cursor.getIndex(),
              {"string", Cursor.spelling().str()});
        Strings.push_back(std::string());
      } else {
        Strings.push_back(unquote(Cursor.spelling()));
        Cursor.advance();
      }
    } else {
      llvm::APInt Integer = parseMetaIntExpr(Cursor, 64);
      if (Integer.getActiveBits() > 64) {
        llvm::SmallString<40> Text;
        Integer.toString(Text, 10, true);
        error(DiagnosticID::err_integer_range, Cursor.getIndex(),
              {Text.str().str(), "64"});
        Integer = Integer.trunc(64);
      }
      Integers.push_back(Integer.getZExtValue());
    }
  }
  Cursor.consume(TokenKind::RParen);

  if (Function == "pllvm.meta.field_index_is" ||
      Function == "pllvm.meta.field_offset_is") {
    std::optional<unsigned> Index =
        semir::findStructFieldIndex(Module, Types[0], Strings[0]);
    if (!Index) {
      error(DiagnosticID::err_unknown_field, Cursor.getIndex(),
            {typeSpelling(Types[0]), Strings[0]});
      Condition = false;
    } else if (Function == "pllvm.meta.field_index_is") {
      Condition = *Index == Integers[0];
    } else {
      std::optional<uint64_t> Offset = semir::getStructFieldOffset(
          Module, Types[0], *Index, getPointerWidth());
      Condition = Offset && *Offset == Integers[0];
    }
  } else if (Function == "pllvm.meta.size_is")
    Condition = getTypeSize(Types[0]) == Integers[0];
  else if (Function == "pllvm.meta.size_le")
    Condition = getTypeSize(Types[0]) <= Integers[0];
  else if (Function == "pllvm.meta.size_ge")
    Condition = getTypeSize(Types[0]) >= Integers[0];
  else if (Function == "pllvm.meta.align_is")
    Condition = getTypeAlign(Types[0]) == Integers[0];
  else if (Function == "pllvm.meta.align_le")
    Condition = getTypeAlign(Types[0]) <= Integers[0];
  else if (Function == "pllvm.meta.align_ge")
    Condition = getTypeAlign(Types[0]) >= Integers[0];
  else if (Function == "pllvm.meta.type_is_void")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Void;
  else if (Function == "pllvm.meta.type_is_integer")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Integer;
  else if (Function == "pllvm.meta.type_is_float")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Float;
  else if (Function == "pllvm.meta.type_is_pointer")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Pointer;
  else if (Function == "pllvm.meta.type_is_array")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Array;
  else if (Function == "pllvm.meta.type_is_vector")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Vector;
  else if (Function == "pllvm.meta.type_is_struct")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Struct;
  else if (Function == "pllvm.meta.type_is_function")
    Condition = Module.Types.get(Types[0]).Kind == semir::TypeKind::Function;
  else
    Condition = false;
  return true;
}

void Sema::Impl::reportStaticAssertFailure(NodeId Node,
                                           llvm::StringRef Message) {
  SourceLocation Location =
      this->syntax().Tree.getLocation(this->syntax().Tokens, Node);
  DiagnosticBuilder Builder = Diagnostics.report(
      DiagnosticID::err_static_assert_failed, Location, {Message.str()});
  for (const auto &Entry : InstantiationStack)
    Builder.addNote(Entry.first,
                    "instantiated here with arguments (" + Entry.second + ")");
}

void Sema::Impl::parseStaticAssert(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  Cursor.consumeKeyword("static_assert");
  uint32_t Begin = Cursor.getIndex().getRawEncoding();
  uint32_t End = Cursor.getEnd().getRawEncoding();
  if (Cursor.at(TokenKind::GlobalName) &&
      Cursor.spelling().starts_with("@pllvm.meta.")) {
    std::string Function = stripSigil(Cursor.spelling());
    const meta::MetaFunction *Helper = meta::findMetaFunction(Function);
    if (!Helper) {
      error(DiagnosticID::err_unknown_symbol, Cursor.getIndex(), {Function});
      return;
    }
    if (Helper->Return != meta::MetaReturnKind::Bool) {
      error(DiagnosticID::err_meta_type, Cursor.getIndex(),
            {"boolean meta predicate", Function});
      return;
    }
    Cursor.advance();
    bool Condition = false;
    evaluateMetaPredicate(Function, Cursor, Condition);
    if (!Condition) {
      std::string Message;
      while (!Cursor.atEnd()) {
        if (Cursor.at(TokenKind::Comma)) {
          Cursor.advance();
          if (Cursor.at(TokenKind::String))
            Message = unquote(Cursor.spelling());
          break;
        }
        Cursor.advance();
      }
      reportStaticAssertFailure(Node, Message);
    }
    return;
  }
  if (Cursor.at(TokenKind::GlobalName) &&
      MetaFunctions.count(stripSigil(Cursor.spelling()))) {
    std::string Function = stripSigil(Cursor.spelling());
    TokenIndex Location = Cursor.getIndex();
    Cursor.advance();
    llvm::SmallVector<meta::Value, 4> Arguments;
    if (!parseMetaArguments(Cursor, Arguments)) {
      error(DiagnosticID::err_meta_type, Location,
            {"static assertion predicate arguments"});
      return;
    }
    auto Value = evaluateMetaFunctionValue(Function, Arguments, Location);
    if (!Value) {
      error(DiagnosticID::err_meta_diagnostic, Location,
            {llvm::toString(Value.takeError())});
      return;
    }
    if (Value->Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, Location,
            {"boolean meta predicate result", Function});
      return;
    }
    bool Condition = !Value->Integer.isZero();
    if (!Condition) {
      std::string Message;
      while (!Cursor.atEnd()) {
        if (Cursor.at(TokenKind::Comma)) {
          Cursor.advance();
          if (Cursor.at(TokenKind::String))
            Message = unquote(Cursor.spelling());
          break;
        }
        Cursor.advance();
      }
      reportStaticAssertFailure(Node, Message);
    }
    return;
  }
  bool Condition = true;
  // Configuration predicates are evaluated from their token spelling first.
  std::string ConditionText;
  unsigned ConditionDepth = 0;
  for (uint32_t I = Begin; I <= End; ++I) {
    TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::LParen)
      ++ConditionDepth;
    else if (Kind == TokenKind::RParen && ConditionDepth != 0)
      --ConditionDepth;
    else if (Kind == TokenKind::Comma && ConditionDepth == 0)
      break;
    if (!ConditionText.empty())
      ConditionText += ' ';
    ConditionText += this->syntax().Tokens.getSpelling(TokenIndex(I)).str();
  }
  if (ConditionText.find("cfg") != std::string::npos ||
      ConditionText.find("target_") != std::string::npos ||
      ConditionText.find("llvm_version") != std::string::npos ||
      ConditionText.find("@pllvm.") != std::string::npos) {
    Condition = ConfigData.evaluate(ConditionText);
  } else {
    // Integer comparison over meta constants.
    llvm::APInt Lhs = parseMetaIntExpr(Cursor, 1024);
    llvm::StringRef Op;
    if (Cursor.at(TokenKind::EqualEqual)) {
      Op = "==";
      Cursor.advance();
    } else if (Cursor.at(TokenKind::NotEqual)) {
      Op = "!=";
      Cursor.advance();
    } else if (Cursor.at(TokenKind::LessEqual)) {
      Op = "<=";
      Cursor.advance();
    } else if (Cursor.at(TokenKind::GreaterEqual)) {
      Op = ">=";
      Cursor.advance();
    } else if (Cursor.at(TokenKind::Less)) {
      Op = "<";
      Cursor.advance();
    } else if (Cursor.at(TokenKind::Greater)) {
      Op = ">";
      Cursor.advance();
    }
    if (!Op.empty()) {
      llvm::APInt Rhs = parseMetaIntExpr(Cursor, 1024);
      unsigned Width = std::max(Lhs.getBitWidth(), Rhs.getBitWidth());
      Lhs = Lhs.sext(Width);
      Rhs = Rhs.sext(Width);
      if (Op == "==")
        Condition = Lhs == Rhs;
      else if (Op == "!=")
        Condition = Lhs != Rhs;
      else if (Op == "<")
        Condition = Lhs.slt(Rhs);
      else if (Op == "<=")
        Condition = Lhs.sle(Rhs);
      else if (Op == ">")
        Condition = Lhs.sgt(Rhs);
      else
        Condition = Lhs.sge(Rhs);
    } else {
      Condition = !Lhs.isZero();
    }
  }
  if (!Condition) {
    std::string Message;
    while (!Cursor.atEnd()) {
      if (Cursor.at(TokenKind::Comma)) {
        Cursor.advance();
        if (Cursor.at(TokenKind::String))
          Message = unquote(Cursor.spelling());
        break;
      }
      Cursor.advance();
    }
    reportStaticAssertFailure(Node, Message);
  }
}

llvm::Expected<meta::Value>
Sema::Impl::resolveTypeValue(llvm::StringRef Spelling, TokenIndex Location) {
  (void)Location;
  FileID File = SourceManagerRef.addBuffer("<meta-type>", Spelling);
  TokenizedBuffer Tokens = Lexer::tokenize(SourceManagerRef, File, Diagnostics);
  if (Tokens.size() < 2)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "empty type spelling");
  TokenCursor Cursor(Tokens, TokenIndex(0), TokenIndex(Tokens.size() - 2));
  semir::TypeId Type = parseType(Cursor);
  if (!Type.isValid())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "invalid type spelling '" + Spelling.str() +
                                       "'");
  return procSpanValue(meta::ValueKind::Type, Type.getRawEncoding(),
                       TokenIndex(0), TokenIndex(Tokens.size() - 2));
}

llvm::Expected<meta::Value>
Sema::Impl::findMetaConstantValue(llvm::StringRef Name) {
  const ConstValue *Binding = findLocalConst(Name);
  if (!Binding) {
    auto Found = ConstValues.find(Name);
    if (Found != ConstValues.end())
      Binding = &Found->second;
  }
  if (!Binding)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown meta constant '$" + Name.str() +
                                       "'");
  std::function<llvm::Expected<meta::Value>(semir::ConstantId)> Convert =
      [&](semir::ConstantId Id) -> llvm::Expected<meta::Value> {
    const semir::Constant &Constant = Module.Constants.get(Id);
    switch (Constant.Kind) {
    case semir::ConstantKind::Integer:
      return meta::Value::integer(Module.Constants.getInteger(Id));
    case semir::ConstantKind::Float:
      return meta::Value::floating(Module.Constants.getFloat(Id));
    case semir::ConstantKind::String:
      return meta::Value::text(meta::ValueKind::String,
                               Module.Constants.getString(Id).str());
    case semir::ConstantKind::List: {
      std::vector<meta::Value> Elements;
      for (semir::ConstantId Element : Module.Constants.getElements(Id)) {
        auto Value = Convert(Element);
        if (!Value)
          return Value.takeError();
        Elements.push_back(std::move(*Value));
      }
      return meta::Value::list(std::move(Elements));
    }
    default:
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "constant has no compile-time value");
    }
  };
  auto Value = Convert(Binding->Value);
  if (!Value)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta constant '$" + Name.str() +
                                       "' has no compile-time value: " +
                                       llvm::toString(Value.takeError()));
  return *Value;
}

namespace {
struct MetaValueKey {
  static void append(std::string &Key, const meta::Value &Value) {
    switch (Value.Kind) {
    case meta::ValueKind::Integer: {
      llvm::SmallString<40> Text;
      Value.Integer.toString(Text, 10, true);
      Key += "i" + std::to_string(Value.Integer.getBitWidth()) + ":" +
             Text.str().str();
      break;
    }
    case meta::ValueKind::Float: {
      llvm::SmallString<40> Text;
      Value.Float.bitcastToAPInt().toString(Text, 16, false);
      Key += "f" + Text.str().str();
      break;
    }
    case meta::ValueKind::String:
    case meta::ValueKind::Symbol:
    case meta::ValueKind::Type:
      Key += "t" + Value.Text;
      break;
    case meta::ValueKind::Aggregate:
    case meta::ValueKind::List:
      Key += "a[";
      for (const meta::Value &Element : Value.Elements)
        append(Key, Element);
      Key += "]";
      break;
    case meta::ValueKind::Code:
      Key += "code";
      break;
    default:
      Key += "h" + std::to_string(Value.Handle);
      break;
    }
  }
};
} // namespace

llvm::Expected<meta::Value>
Sema::Impl::evaluateMetaFunctionValue(llvm::StringRef Name,
                                      llvm::ArrayRef<meta::Value> Args,
                                      TokenIndex Location) {
  std::string Key = Name.str();
  for (const meta::Value &Argument : Args) {
    Key += ":";
    MetaValueKey::append(Key, Argument);
  }
  auto Cached = MetaFunctionCache.find(Key);
  if (Cached != MetaFunctionCache.end())
    return Cached->second;
  if (!ActiveMetaCalls.insert(Key).second)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "recursive meta function '" + Name.str() +
                                       "'");
  auto DefinitionIt = MetaFunctions.find(Name);
  if (DefinitionIt == MetaFunctions.end()) {
    ActiveMetaCalls.erase(Key);
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown meta function '@" + Name.str() +
                                       "'");
  }
  const MetaFunctionDef &Definition = DefinitionIt->second;
  ExecutionScope Scope(*this, Definition.Tokens, Location);
  meta::FunctionDefinition Function;
  Function.Name = Name.str();
  Function.Tokens = Definition.Tokens;
  Function.ParamsBegin = Definition.ParamsBegin;
  Function.ParamsEnd = Definition.ParamsEnd;
  Function.BodyOpen = Definition.BodyOpen;
  Function.BodyClose = Definition.BodyClose;
  auto Parameters = meta::parseParameters(
      *Definition.Tokens, Definition.ParamsBegin, Definition.ParamsEnd, false);
  if (!Parameters) {
    ActiveMetaCalls.erase(Key);
    return Parameters.takeError();
  }
  Function.Parameters = std::move(*Parameters);
  // Determine the declared return category by scanning the header.
  uint32_t Begin = Definition.Begin.getRawEncoding();
  uint32_t End = Definition.BodyOpen.getRawEncoding();
  bool SawDefine = false;
  for (uint32_t I = Begin; I < End; ++I) {
    llvm::StringRef Spelling = Definition.Tokens->getSpelling(TokenIndex(I));
    if (Spelling == "define") {
      SawDefine = true;
      continue;
    }
    if (!SawDefine)
      continue;
    if (Definition.Tokens->getToken(TokenIndex(I)).Kind ==
        TokenKind::GlobalName)
      break;
    if (Definition.Tokens->getToken(TokenIndex(I)).Kind !=
        TokenKind::Identifier)
      continue;
    unsigned Bits = 0;
    if (Spelling == "void") {
      Function.ReturnKind = meta::ValueKind::Void;
    } else if (Spelling == "code") {
      Function.ReturnKind = meta::ValueKind::Code;
    } else if (Spelling == "type") {
      Function.ReturnKind = meta::ValueKind::Type;
    } else if (Spelling.starts_with("i") &&
               !Spelling.drop_front().getAsInteger(10, Bits)) {
      Function.ReturnKind = meta::ValueKind::Integer;
      Function.ReturnBits = Bits;
    } else if (Spelling == "float" || Spelling == "double" ||
               Spelling == "half" || Spelling == "bfloat" ||
               Spelling == "fp128" || Spelling == "x86_fp80" ||
               Spelling == "ppc_fp128") {
      Function.ReturnKind = meta::ValueKind::Float;
    } else if (Spelling == "str") {
      Function.ReturnKind = meta::ValueKind::String;
    }
  }
  if (Function.ReturnKind == meta::ValueKind::Integer &&
      llvm::all_of(Args, [](const meta::Value &Value) {
        return Value.Kind == meta::ValueKind::Integer ||
               Value.Kind == meta::ValueKind::String ||
               Value.Kind == meta::ValueKind::List;
      })) {
    llvm::SmallVector<llvm::APInt, 4> IntegerArgs;
    for (const meta::Value &Value : Args) {
      if (Value.Kind == meta::ValueKind::Integer)
        IntegerArgs.push_back(Value.Integer);
      else
        IntegerArgs.push_back(llvm::APInt(64, meta::boxValue(Value)));
    }
    if (auto Evaluated =
            evaluateMetaFunctionJIT(Definition, IntegerArgs,
                                    Function.ReturnKind, Function.ReturnBits)) {
      MetaFunctionCache[Key] = meta::Value::integer(*Evaluated);
      ActiveMetaCalls.erase(Key);
      return MetaFunctionCache[Key];
    }
  }
  CompileTimeRuntime Runtime(*this, false);
  meta::Engine Engine(Runtime, Diagnostics);
  auto Result = Engine.execute(Function, Args);
  ActiveMetaCalls.erase(Key);
  if (!Result)
    return Result.takeError();
  MetaFunctionCache[Key] = *Result;
  return *Result;
}

llvm::Expected<meta::Value>
Sema::Impl::callCompileTime(llvm::StringRef Callee,
                            llvm::ArrayRef<meta::Value> Args,
                            TokenIndex Location, bool AllowBuilder) {
  std::string Name = Callee.str();
  if (llvm::StringRef(Name).starts_with("@"))
    Name.erase(0, 1);
  bool ConfigBuiltin =
      llvm::StringSwitch<bool>(Name)
          .Cases({"pllvm.cfg", "pllvm.cfg_value", "pllvm.llvm_version",
                  "pllvm.llvm_version_full", "pllvm.llvm_version_at_least",
                  "pllvm.target_triple", "pllvm.target_arch", "pllvm.target_os",
                  "pllvm.target_env", "pllvm.target_pointer_width",
                  "pllvm.target_cpu", "pllvm.target_feature", "pllvm.feature",
                  "pllvm.str_eq", "pllvm.str_concat", "pllvm.int_to_str"},
                 true)
          .Default(false);
  if (ConfigBuiltin) {
    auto StringArg = [&](size_t Index) -> llvm::StringRef {
      return Index < Args.size() && Args[Index].Kind == meta::ValueKind::String
                 ? llvm::StringRef(Args[Index].Text)
                 : llvm::StringRef();
    };
    auto BoolValue = [&](bool Enabled) {
      return meta::Value::integer(llvm::APInt(1, Enabled ? 1 : 0));
    };
    if (Name == "pllvm.cfg")
      return BoolValue(ConfigData.has(StringArg(0)));
    if (Name == "pllvm.cfg_value") {
      auto Value = ConfigData.get(StringArg(0));
      return meta::Value::text(meta::ValueKind::String,
                               Value ? Value->str() : std::string());
    }
    if (Name == "pllvm.llvm_version")
      return meta::Value::integer(llvm::APInt(64, ConfigData.getLLVMVersion()));
    if (Name == "pllvm.llvm_version_full")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getLLVMVersionFull().str());
    if (Name == "pllvm.llvm_version_at_least") {
      if (Args.empty() || Args[0].Kind != meta::ValueKind::Integer)
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "llvm_version_at_least expects an integer");
      unsigned Version = static_cast<unsigned>(Args[0].Integer.getZExtValue());
      return BoolValue(ConfigData.getLLVMVersion() >= Version);
    }
    if (Name == "pllvm.target_triple")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getTargetTriple().str());
    if (Name == "pllvm.target_arch")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getArch().str());
    if (Name == "pllvm.target_os")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getOS().str());
    if (Name == "pllvm.target_env")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getEnvironment().str());
    if (Name == "pllvm.target_pointer_width")
      return meta::Value::integer(
          llvm::APInt(64, ConfigData.getPointerWidth()));
    if (Name == "pllvm.target_cpu")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getTargetCPU().str());
    if (Name == "pllvm.target_feature")
      return BoolValue(
          ConfigData.evaluate("target_feature(" + StringArg(0).str() + ")"));
    if (Name == "pllvm.feature")
      return BoolValue(
          ConfigData.evaluate("feature(" + StringArg(0).str() + ")"));
    if (Name == "pllvm.str_eq")
      return BoolValue(Args.size() >= 2 &&
                       Args[0].Kind == meta::ValueKind::String &&
                       Args[1].Kind == meta::ValueKind::String &&
                       Args[0].Text == Args[1].Text);
    if (Name == "pllvm.str_concat") {
      auto IsText = [](const meta::Value &Value) {
        return Value.Kind == meta::ValueKind::String ||
               Value.Kind == meta::ValueKind::Symbol;
      };
      if (Args.size() < 2 || !IsText(Args[0]) || !IsText(Args[1]))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "str_concat expects two strings");
      return meta::Value::text(meta::ValueKind::String,
                               Args[0].Text + Args[1].Text);
    }
    if (Name == "pllvm.int_to_str") {
      if (Args.empty() || Args[0].Kind != meta::ValueKind::Integer)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "int_to_str expects an integer");
      llvm::SmallString<32> Text;
      Args[0].Integer.toString(Text, 10, /*Signed=*/true);
      return meta::Value::text(meta::ValueKind::String, Text.str().str());
    }
  }
  if (MetaFunctions.count(Name))
    return evaluateMetaFunctionValue(Name, Args, Location);
  bool MetaReflection =
      llvm::StringRef(Name).starts_with("pllvm.meta.") || Name == "pllvm.error";
  // Type construction only interns a type in the module, so it is safe in a
  // pure meta function.
  bool TypeConstructor =
      llvm::StringSwitch<bool>(Name)
          .Cases({"pllvm.integer_type", "pllvm.float_type",
                  "pllvm.pointer_type", "pllvm.array_type", "pllvm.vector_type",
                  "pllvm.struct_type", "pllvm.function_type"},
                 true)
          .Default(false);
  if (llvm::StringRef(Name).starts_with("pllvm.")) {
    if (!AllowBuilder && !MetaReflection && !TypeConstructor)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "builder intrinsic '@" + Name +
              "' is not available in a pure meta function");
    llvm::SmallVector<ProcValue, 8> ProcArgs;
    for (const meta::Value &Argument : Args)
      ProcArgs.push_back(fromMetaValue(Argument));
    ProcValue Result = evalProcCallValues("@" + Name, ProcArgs, Location);
    return toMetaValue(Result);
  }
  return evaluateMetaFunctionValue(Name, Args, Location);
}

void Sema::Impl::parseMetaFunction(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  if (!Cursor.consumeKeyword("meta") || !Cursor.consumeKeyword("define"))
    return;
  semir::TypeId ReturnType;
  if (Cursor.at(TokenKind::Identifier) &&
      (Cursor.spelling() == "code" || Cursor.spelling() == "type" ||
       Cursor.spelling() == "symbol" || Cursor.spelling() == "module" ||
       Cursor.spelling() == "value"))
    Cursor.advance();
  else
    ReturnType = parseType(Cursor);
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName))
    Cursor.advance();
  if (!Cursor.at(TokenKind::GlobalName))
    return;
  (void)ReturnType;
  MetaFunctionDef Definition;
  Definition.Name = stripSigil(Cursor.spelling());
  Definition.Begin = this->syntax().Tree.getTokenIndex(Node);
  Definition.End = this->syntax().Tree.getEndTokenIndex(Node);
  TokenIndex NameIndex = Cursor.getIndex();
  if (llvm::StringRef(Definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, NameIndex, {Definition.Name});
  Definition.Tokens = &this->syntax().Tokens;
  Cursor.advance();
  if (Cursor.consume(TokenKind::LParen)) {
    Definition.ParamsBegin = Cursor.getIndex();
    unsigned Depth = 1;
    while (!Cursor.atEnd() && Depth != 0) {
      if (Cursor.at(TokenKind::LParen))
        ++Depth;
      else if (Cursor.at(TokenKind::RParen))
        --Depth;
      if (Depth != 0)
        Cursor.advance();
    }
    Definition.ParamsEnd = Cursor.previousIndex();
    Cursor.advance();
  }
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::LBrace))
    Cursor.advance();
  if (!Cursor.at(TokenKind::LBrace))
    return;
  Definition.BodyOpen = Cursor.getIndex();
  Definition.BodyClose = this->syntax().Tree.getEndTokenIndex(Node);
  auto Existing = MetaFunctions.find(Definition.Name);
  if (Existing != MetaFunctions.end() &&
      Existing->second.Tokens == &this->syntax().Tokens) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Definition.Name});
    return;
  }
  MetaFunctions[Definition.Name] = std::move(Definition);
}

void Sema::Impl::prepareMetaFunctions() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaDefine)
      continue;
    if (!isEnabled(Item))
      continue;
    parseMetaFunction(Item);
  }
}

void Sema::Impl::importMetaDefinitions() {
  for (ImportedModule &Import : Options.ImportedModules) {
    auto ExposedName = [&](llvm::StringRef SourceName) {
      if (Import.Selected.empty())
        return SourceName;
      for (const auto &Selected : Import.Selected)
        if (Selected.first == SourceName)
          return llvm::StringRef(Selected.second.empty() ? Selected.first
                                                         : Selected.second);
      return llvm::StringRef();
    };
    if (Import.Meta) {
      for (const auto &Entry : Import.Meta->MetaFunctions) {
        llvm::StringRef LocalName = ExposedName(Entry.getKey());
        if (LocalName.empty())
          continue;
        if (Import.Selected.empty())
          Import.ExposedNames.push_back(LocalName.str());
        MetaFunctionDef Definition = Entry.getValue();
        Definition.Name = LocalName.str();
        MetaFunctions.try_emplace(LocalName, std::move(Definition));
        if (!Import.Path.empty()) {
          std::string Qualified = Import.Path + "." + Entry.getKey().str();
          MetaFunctionDef QualifiedDefinition = Entry.getValue();
          QualifiedDefinition.Name = Qualified;
          MetaFunctions.try_emplace(Qualified, std::move(QualifiedDefinition));
        }
        if (!Import.Alias.empty()) {
          std::string Qualified = Import.Alias + "." + Entry.getKey().str();
          MetaFunctionDef QualifiedDefinition = Entry.getValue();
          QualifiedDefinition.Name = Qualified;
          MetaFunctions.try_emplace(Qualified, std::move(QualifiedDefinition));
        }
      }
      for (const auto &Entry : Import.Meta->ProcMacros) {
        llvm::StringRef LocalName = ExposedName(Entry.getKey());
        if (LocalName.empty())
          continue;
        if (Import.Selected.empty())
          Import.ExposedNames.push_back(LocalName.str());
        ProcMacroDef Definition = Entry.getValue();
        Definition.Name = LocalName.str();
        ProcMacros.try_emplace(LocalName, std::move(Definition));
        if (!Import.Path.empty()) {
          std::string Qualified = Import.Path + "." + Entry.getKey().str();
          ProcMacroDef QualifiedDefinition = Entry.getValue();
          QualifiedDefinition.Name = Qualified;
          ProcMacros.try_emplace(Qualified, std::move(QualifiedDefinition));
        }
        if (!Import.Alias.empty()) {
          std::string Qualified = Import.Alias + "." + Entry.getKey().str();
          ProcMacroDef QualifiedDefinition = Entry.getValue();
          QualifiedDefinition.Name = Qualified;
          ProcMacros.try_emplace(Qualified, std::move(QualifiedDefinition));
        }
      }
    }
    if (Import.Module) {
      for (const semir::MetaItem &Item : Import.Module->MetaItems) {
        if (Item.Kind == semir::MetaItemKind::Macro && Import.Selected.empty())
          Import.ExposedNames.push_back(
              Import.Module->Names.get(Item.Name).str());
        if (Item.Kind != semir::MetaItemKind::Template || Item.Text.empty())
          continue;
        FileID File = SourceManagerRef.addBuffer(
            ("<interface>." + Import.Module->ModulePath + "." +
             Import.Module->Names.get(Item.Name))
                .str(),
            Item.Text);
        TokenizedBuffer Tokens =
            Lexer::tokenize(SourceManagerRef, File, Diagnostics);
        auto Parsed = std::make_unique<ParsedFile>(Parser::parseTokens(
            SourceManagerRef, std::move(Tokens), Diagnostics));
        NodeId TemplateNode;
        for (NodeId Node : Parsed->Items)
          if (Parsed->Tree.getNodeKind(Node) == NodeKind::MetaTemplate) {
            TemplateNode = Node;
            break;
          }
        if (!TemplateNode.isValid())
          continue;
        llvm::StringMap<semir::MetadataId> SavedMetadataDefs;
        SavedMetadataDefs.swap(MetadataDefs);
        ParsedFile *MetadataFile = Parsed.get();
        ParsedFile *SavedMetadataFile = ActiveFile;
        ActiveFile = MetadataFile;
        prepareMetadata();
        ActiveFile = SavedMetadataFile;
        llvm::StringMap<semir::MetadataId> TemplateMetadata;
        TemplateMetadata.swap(MetadataDefs);
        MetadataDefs.swap(SavedMetadataDefs);
        llvm::StringMap<TemplateDef> SavedTemplates;
        SavedTemplates.swap(Templates);
        ParsedFile *SavedFile = ActiveFile;
        ActiveFile = Parsed.get();
        parseTemplateDefinition(TemplateNode);
        ActiveFile = SavedFile;
        if (Templates.empty()) {
          Templates.swap(SavedTemplates);
          continue;
        }
        TemplateDef Definition = std::move(Templates.begin()->second);
        llvm::StringRef SourceName = Templates.begin()->getKey();
        Templates.swap(SavedTemplates);
        if (Item.HasFastMathDefaults) {
          Definition.HasFastMathDefaults = true;
          Definition.FastMathFlags |= Item.FastMathFlags;
        }
        Definition.File = Parsed.get();
        Definition.DefiningModule = Import.Module->ModulePath;
        Definition.SourceModule = Import.Module;
        Definition.MetadataDefs = std::move(TemplateMetadata);
        Definition.Imported = true;
        ImportedFiles.push_back(std::move(Parsed));
        auto InsertTemplate = [&](llvm::StringRef Name) {
          if (Name.empty())
            return;
          auto Existing = Templates.find(Name);
          if (Existing != Templates.end()) {
            if (Existing->second.Imported &&
                Existing->second.DefiningModule == Definition.DefiningModule &&
                Existing->second.Name == Definition.Name)
              return;
            llvm::SmallVector<std::string, 1> Args{Name.str()};
            Diagnostics.report(DiagnosticID::err_import_collision,
                               Import.Location, Args);
            return;
          }
          Templates.try_emplace(Name, Definition);
        };
        InsertTemplate(ExposedName(SourceName));
        if (!Import.Path.empty())
          InsertTemplate(Import.Path + "." + SourceName.str());
        if (!Import.Alias.empty())
          InsertTemplate(Import.Alias + "." + SourceName.str());
      }
    }
  }
}

std::optional<llvm::APInt> Sema::Impl::evaluateMetaFunctionJIT(
    const MetaFunctionDef &Definition, llvm::ArrayRef<llvm::APInt> Arguments,
    meta::ValueKind ReturnKind, unsigned ReturnBits) {
  if (ReturnKind != meta::ValueKind::Integer)
    return std::nullopt;
  auto JitOrErr = meta::JIT::create();
  if (!JitOrErr) {
    llvm::consumeError(JitOrErr.takeError());
    return std::nullopt;
  }
  std::unique_ptr<meta::JIT> Jit = std::move(*JitOrErr);
  builder::Builder Builder(Jit->getContext(), "pllvm-meta");
  builder::Handle I64 = Builder.integerType(64);
  if (I64 == builder::InvalidHandle)
    return std::nullopt;

  llvm::StringMap<builder::Handle> FunctionHandles;
  llvm::StringSet<> Compiling;

  std::function<builder::Handle(const MetaFunctionDef &)> CompileFunction;
  CompileFunction = [&](const MetaFunctionDef &Def) -> builder::Handle {
    // An active compilation means the function calls itself, directly or
    // through another meta function. Refuse to compile it so the interpreter
    // reports the recursion instead of emitting a self-call that recurses
    // forever at JIT time.
    if (Compiling.contains(Def.Name))
      return builder::InvalidHandle;
    auto Existing = FunctionHandles.find(Def.Name);
    if (Existing != FunctionHandles.end())
      return Existing->second;
    if (!Compiling.insert(Def.Name).second)
      return builder::InvalidHandle;
    auto Parameters = meta::parseParameters(*Def.Tokens, Def.ParamsBegin,
                                            Def.ParamsEnd, false);
    if (!Parameters) {
      Compiling.erase(Def.Name);
      return builder::InvalidHandle;
    }
    llvm::SmallVector<builder::Handle, 4> ParameterTypes(Parameters->size(),
                                                         I64);
    builder::Handle FunctionType = Builder.functionType(I64, ParameterTypes);
    builder::Handle Function = Builder.function(FunctionType, Def.Name);
    if (FunctionType == builder::InvalidHandle ||
        Function == builder::InvalidHandle) {
      Compiling.erase(Def.Name);
      return builder::InvalidHandle;
    }
    FunctionHandles[Def.Name] = Function;
    builder::Handle Entry = Builder.block(Function, "entry");
    if (Entry == builder::InvalidHandle) {
      Compiling.erase(Def.Name);
      return builder::InvalidHandle;
    }

    llvm::StringMap<builder::Handle> Values;
    for (size_t I = 0; I != Parameters->size(); ++I) {
      builder::Handle Parameter =
          Builder.parameter(Entry, I64, (*Parameters)[I].Name);
      if (Parameter == builder::InvalidHandle) {
        Compiling.erase(Def.Name);
        return builder::InvalidHandle;
      }
      Values[(*Parameters)[I].Name] = Parameter;
    }

    llvm::StringMap<builder::Handle> Blocks;
    Blocks["entry"] = Entry;
    {
      TokenCursor Scan(*Def.Tokens,
                       TokenIndex(Def.BodyOpen.getRawEncoding() + 1),
                       Def.BodyClose);
      while (!Scan.atEnd()) {
        if (Scan.at(TokenKind::Identifier) &&
            Scan.peek(1).Kind == TokenKind::Colon) {
          std::string Label = Scan.spelling().str();
          Scan.advance(2);
          if (!Blocks.count(Label)) {
            builder::Handle LabelBlock = Builder.block(Function, Label);
            if (LabelBlock == builder::InvalidHandle) {
              Compiling.erase(Def.Name);
              return builder::InvalidHandle;
            }
            Blocks[Label] = LabelBlock;
          }
          continue;
        }
        Scan.advance();
      }
    }

    builder::Handle Current = Entry;
    std::function<builder::Handle(TokenCursor &)> ParseTypeHandle;
    ParseTypeHandle = [&](TokenCursor &Cursor) -> builder::Handle {
      if (Cursor.consume(TokenKind::LBrace)) {
        llvm::SmallVector<builder::Handle, 4> Fields;
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
          builder::Handle Field = ParseTypeHandle(Cursor);
          if (Field == builder::InvalidHandle)
            return builder::InvalidHandle;
          Fields.push_back(Field);
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        if (!Cursor.consume(TokenKind::RBrace))
          return builder::InvalidHandle;
        return Builder.structType(Fields, false);
      }
      if (Cursor.consume(TokenKind::LBracket)) {
        uint64_t Count = 0;
        if (Cursor.at(TokenKind::Integer)) {
          if (Cursor.spelling().getAsInteger(10, Count))
            return builder::InvalidHandle;
          Cursor.advance();
        }
        if (!Cursor.consumeKeyword("x"))
          return builder::InvalidHandle;
        builder::Handle Element = ParseTypeHandle(Cursor);
        if (Element == builder::InvalidHandle)
          return builder::InvalidHandle;
        if (!Cursor.consume(TokenKind::RBracket))
          return builder::InvalidHandle;
        return Builder.arrayType(Element, Count);
      }
      if (!Cursor.at(TokenKind::Identifier))
        return builder::InvalidHandle;
      llvm::StringRef Spelling = Cursor.spelling();
      Cursor.advance();
      if (Spelling == "float")
        return Builder.floatType(2);
      if (Spelling == "double")
        return Builder.floatType(3);
      if (Spelling == "half")
        return Builder.floatType(0);
      if (Spelling == "bfloat")
        return Builder.floatType(1);
      if (Spelling == "x86_fp80")
        return Builder.floatType(4);
      if (Spelling == "fp128")
        return Builder.floatType(5);
      if (Spelling == "ppc_fp128")
        return Builder.floatType(6);
      if (Spelling == "ptr")
        return Builder.pointerType();
      if (Spelling.starts_with("i") && Spelling.size() > 1) {
        unsigned Bits = 0;
        if (!Spelling.drop_front().getAsInteger(10, Bits))
          return Builder.integerType(Bits);
      }
      return builder::InvalidHandle;
    };
    auto Operand = [&](TokenCursor &Cursor) -> std::optional<builder::Handle> {
      bool Negative = Cursor.at(TokenKind::Minus);
      if (Negative)
        Cursor.advance();
      if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName)) {
        std::string Name = stripSigil(Cursor.spelling());
        Cursor.advance();
        auto It = Values.find(Name);
        if (It == Values.end())
          return builder::InvalidHandle;
        return It->second;
      }
      if (Cursor.at(TokenKind::Integer)) {
        llvm::StringRef Text = Cursor.spelling();
        Cursor.advance();
        uint64_t Value = 0;
        if (Text.getAsInteger(10, Value))
          return builder::InvalidHandle;
        llvm::APInt ConstantValue(64, Value);
        if (Negative)
          ConstantValue = -ConstantValue;
        builder::Handle Constant = Builder.constantInteger(I64, ConstantValue);
        return Constant == builder::InvalidHandle
                   ? std::nullopt
                   : std::optional<builder::Handle>(Constant);
      }
      return builder::InvalidHandle;
    };

    TokenCursor Body(*Def.Tokens, TokenIndex(Def.BodyOpen.getRawEncoding() + 1),
                     Def.BodyClose);
    bool SawReturn = false;
    while (!Body.atEnd()) {
      if (Body.at(TokenKind::LocalName) &&
          Body.peek(1).Kind == TokenKind::Equal) {
        std::string Result = stripSigil(Body.spelling());
        uint32_t Line = Def.Tokens->getLine(Body.getIndex());
        Body.advance(2);
        std::string Opcode = Body.spelling().str();
        Body.advance();
        builder::Handle Value = builder::InvalidHandle;
        if (Opcode == "alloca") {
          while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                 isTypeKeyword(Body.spelling()))
            Body.advance();
          Value = Builder.createAlloca(Current, I64);
        } else if (Opcode == "load") {
          while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                 isTypeKeyword(Body.spelling()))
            Body.advance();
          Body.consumeKeyword("ptr");
          auto Pointer = Operand(Body);
          if (!Pointer)
            return builder::InvalidHandle;
          Value = Builder.load(Current, I64, *Pointer, 0, false);
        } else if (Opcode == "icmp") {
          std::string Predicate = Body.spelling().str();
          Body.advance();
          while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                 isTypeKeyword(Body.spelling()))
            Body.advance();
          auto Lhs = Operand(Body);
          if (!Lhs || !Body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto Rhs = Operand(Body);
          if (!Rhs)
            return builder::InvalidHandle;
          unsigned PredicateValue = 0;
          if (Predicate == "eq")
            PredicateValue = llvm::CmpInst::ICMP_EQ;
          else if (Predicate == "ne")
            PredicateValue = llvm::CmpInst::ICMP_NE;
          else if (Predicate == "slt")
            PredicateValue = llvm::CmpInst::ICMP_SLT;
          else if (Predicate == "sle")
            PredicateValue = llvm::CmpInst::ICMP_SLE;
          else if (Predicate == "sgt")
            PredicateValue = llvm::CmpInst::ICMP_SGT;
          else if (Predicate == "sge")
            PredicateValue = llvm::CmpInst::ICMP_SGE;
          else if (Predicate == "ult")
            PredicateValue = llvm::CmpInst::ICMP_ULT;
          else if (Predicate == "ule")
            PredicateValue = llvm::CmpInst::ICMP_ULE;
          else if (Predicate == "ugt")
            PredicateValue = llvm::CmpInst::ICMP_UGT;
          else if (Predicate == "uge")
            PredicateValue = llvm::CmpInst::ICMP_UGE;
          else
            return builder::InvalidHandle;
          Value = Builder.icmp(PredicateValue, Current, *Lhs, *Rhs);
        } else if (Opcode == "select") {
          auto Condition = Operand(Body);
          if (!Condition || !Body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto TrueValue = Operand(Body);
          if (!TrueValue || !Body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto FalseValue = Operand(Body);
          if (!FalseValue)
            return builder::InvalidHandle;
          Value = Builder.select(Current, *Condition, *TrueValue, *FalseValue);
        } else if (Opcode == "insertvalue") {
          builder::Handle AggregateType = ParseTypeHandle(Body);
          if (AggregateType == builder::InvalidHandle)
            return builder::InvalidHandle;
          builder::Handle Aggregate;
          if (Body.atKeyword("zeroinitializer")) {
            Body.advance();
            Aggregate = Builder.constantZero(AggregateType);
          } else if (Body.atKeyword("undef")) {
            Body.advance();
            Aggregate = Builder.undef(AggregateType);
          } else {
            auto Found = Operand(Body);
            if (!Found)
              return builder::InvalidHandle;
            Aggregate = *Found;
          }
          if (!Body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          builder::Handle ElementType = ParseTypeHandle(Body);
          if (ElementType == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto Element = Operand(Body);
          if (!Element || !Body.consume(TokenKind::Comma) ||
              !Body.at(TokenKind::Integer))
            return builder::InvalidHandle;
          uint64_t Index = 0;
          if (Body.spelling().getAsInteger(10, Index))
            return builder::InvalidHandle;
          Body.advance();
          Value = Builder.insertValue(Current, Aggregate, *Element,
                                      static_cast<unsigned>(Index));
        } else if (Opcode == "extractvalue") {
          builder::Handle AggregateType = ParseTypeHandle(Body);
          if (AggregateType == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto Aggregate = Operand(Body);
          if (!Aggregate || !Body.consume(TokenKind::Comma) ||
              !Body.at(TokenKind::Integer))
            return builder::InvalidHandle;
          uint64_t Index = 0;
          if (Body.spelling().getAsInteger(10, Index))
            return builder::InvalidHandle;
          Body.advance();
          Value = Builder.extractValue(Current, *Aggregate,
                                       static_cast<unsigned>(Index));
        } else if (Opcode == "fadd" || Opcode == "fsub" || Opcode == "fmul" ||
                   Opcode == "fdiv" || Opcode == "frem") {
          builder::Handle Type = ParseTypeHandle(Body);
          if (Type == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto Lhs = Operand(Body);
          if (!Lhs || !Body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto Rhs = Operand(Body);
          if (!Rhs)
            return builder::InvalidHandle;
          unsigned InstructionOpcode = llvm::Instruction::FAdd;
          if (Opcode == "fsub")
            InstructionOpcode = llvm::Instruction::FSub;
          else if (Opcode == "fmul")
            InstructionOpcode = llvm::Instruction::FMul;
          else if (Opcode == "fdiv")
            InstructionOpcode = llvm::Instruction::FDiv;
          else if (Opcode == "frem")
            InstructionOpcode = llvm::Instruction::FRem;
          Value = Builder.instruction(InstructionOpcode, Current, {*Lhs, *Rhs},
                                      Type);
        } else if (Opcode == "fcmp") {
          std::string Predicate = Body.spelling().str();
          Body.advance();
          builder::Handle Type = ParseTypeHandle(Body);
          if (Type == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto Lhs = Operand(Body);
          if (!Lhs || !Body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto Rhs = Operand(Body);
          if (!Rhs)
            return builder::InvalidHandle;
          unsigned PredicateValue = 0;
          if (Predicate == "oeq")
            PredicateValue = llvm::CmpInst::FCMP_OEQ;
          else if (Predicate == "one")
            PredicateValue = llvm::CmpInst::FCMP_ONE;
          else if (Predicate == "olt")
            PredicateValue = llvm::CmpInst::FCMP_OLT;
          else if (Predicate == "ole")
            PredicateValue = llvm::CmpInst::FCMP_OLE;
          else if (Predicate == "ogt")
            PredicateValue = llvm::CmpInst::FCMP_OGT;
          else if (Predicate == "oge")
            PredicateValue = llvm::CmpInst::FCMP_OGE;
          else if (Predicate == "ueq")
            PredicateValue = llvm::CmpInst::FCMP_UEQ;
          else if (Predicate == "une")
            PredicateValue = llvm::CmpInst::FCMP_UNE;
          else if (Predicate == "ult")
            PredicateValue = llvm::CmpInst::FCMP_ULT;
          else if (Predicate == "ule")
            PredicateValue = llvm::CmpInst::FCMP_ULE;
          else if (Predicate == "ugt")
            PredicateValue = llvm::CmpInst::FCMP_UGT;
          else if (Predicate == "uge")
            PredicateValue = llvm::CmpInst::FCMP_UGE;
          else
            return builder::InvalidHandle;
          Value = Builder.fcmp(PredicateValue, Current, *Lhs, *Rhs);
        } else if (Opcode == "call") {
          while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                 isTypeKeyword(Body.spelling()))
            Body.advance();
          if (!Body.at(TokenKind::GlobalName))
            return builder::InvalidHandle;
          std::string Callee = stripSigil(Body.spelling());
          Body.advance();
          builder::Handle CalleeFunction = builder::InvalidHandle;
          bool AbiFunction = false;
          unsigned AbiParamCount = 0;
          if (Callee == "pllvm.meta.value_text_length" ||
              Callee == "pllvm.meta.value_text_data" ||
              Callee == "pllvm.meta.value_integer_data" ||
              Callee == "pllvm.meta.value_float_data" ||
              Callee == "pllvm.meta.value_kind" ||
              Callee == "pllvm.meta.value_element_count") {
            AbiFunction = true;
            AbiParamCount = 1;
          } else if (Callee == "pllvm.meta.value_element") {
            AbiFunction = true;
            AbiParamCount = 2;
          }
          if (AbiFunction) {
            llvm::SmallVector<builder::Handle, 4> AbiParams(AbiParamCount, I64);
            builder::Handle AbiType = Builder.functionType(I64, AbiParams);
            CalleeFunction = Builder.function(AbiType, Callee);
          } else {
            auto CalleeDef = MetaFunctions.find(Callee);
            if (CalleeDef == MetaFunctions.end())
              return builder::InvalidHandle;
            CalleeFunction = CompileFunction(CalleeDef->second);
          }
          if (CalleeFunction == builder::InvalidHandle)
            return builder::InvalidHandle;
          if (!Body.consume(TokenKind::LParen))
            return builder::InvalidHandle;
          llvm::SmallVector<builder::Handle, 4> CallArguments;
          while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
            while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                   isTypeKeyword(Body.spelling()))
              Body.advance();
            auto Argument = Operand(Body);
            if (!Argument)
              return builder::InvalidHandle;
            CallArguments.push_back(*Argument);
            if (!Body.consume(TokenKind::Comma))
              break;
          }
          if (!Body.consume(TokenKind::RParen))
            return builder::InvalidHandle;
          Value = Builder.call(Current, CalleeFunction, CallArguments);
        } else {
          unsigned InstructionOpcode = 0;
          if (Opcode == "add")
            InstructionOpcode = llvm::Instruction::Add;
          else if (Opcode == "sub")
            InstructionOpcode = llvm::Instruction::Sub;
          else if (Opcode == "mul")
            InstructionOpcode = llvm::Instruction::Mul;
          else if (Opcode == "udiv")
            InstructionOpcode = llvm::Instruction::UDiv;
          else if (Opcode == "sdiv")
            InstructionOpcode = llvm::Instruction::SDiv;
          else if (Opcode == "urem")
            InstructionOpcode = llvm::Instruction::URem;
          else if (Opcode == "srem")
            InstructionOpcode = llvm::Instruction::SRem;
          else if (Opcode == "and")
            InstructionOpcode = llvm::Instruction::And;
          else if (Opcode == "or")
            InstructionOpcode = llvm::Instruction::Or;
          else if (Opcode == "xor")
            InstructionOpcode = llvm::Instruction::Xor;
          else if (Opcode == "shl")
            InstructionOpcode = llvm::Instruction::Shl;
          else if (Opcode == "lshr")
            InstructionOpcode = llvm::Instruction::LShr;
          else if (Opcode == "ashr")
            InstructionOpcode = llvm::Instruction::AShr;
          else
            return builder::InvalidHandle;
          while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                 isTypeKeyword(Body.spelling()))
            Body.advance();
          auto Lhs = Operand(Body);
          if (!Lhs || !Body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto Rhs = Operand(Body);
          if (!Rhs)
            return builder::InvalidHandle;
          Value = Builder.instruction(InstructionOpcode, Current, {*Lhs, *Rhs},
                                      I64);
        }
        if (Value == builder::InvalidHandle)
          return builder::InvalidHandle;
        Values[Result] = Value;
        while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
      if (Body.atKeyword("ret")) {
        Body.advance();
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        auto Result = Operand(Body);
        if (!Result || Builder.ret(Current, *Result) != builder::InvalidHandle)
          return builder::InvalidHandle;
        SawReturn = true;
        uint32_t Line = Def.Tokens->getLine(Body.getIndex());
        while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
      if (Body.atKeyword("store")) {
        Body.advance();
        while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
               isTypeKeyword(Body.spelling()))
          Body.advance();
        auto Stored = Operand(Body);
        if (!Stored || !Body.consume(TokenKind::Comma) ||
            !Body.consumeKeyword("ptr"))
          return builder::InvalidHandle;
        auto Pointer = Operand(Body);
        if (!Pointer || Builder.store(Current, *Stored, *Pointer, 0, false) ==
                            builder::InvalidHandle)
          return builder::InvalidHandle;
        uint32_t Line = Def.Tokens->getLine(Body.getIndex());
        while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
      if (Body.atKeyword("br")) {
        Body.advance();
        if (Body.consumeKeyword("label")) {
          if (!Body.at(TokenKind::LocalName))
            return builder::InvalidHandle;
          std::string Target = stripSigil(Body.spelling());
          auto Found = Blocks.find(Target);
          if (Found == Blocks.end() ||
              Builder.br(Current, Found->second) != builder::InvalidHandle)
            return builder::InvalidHandle;
        } else {
          while (!Body.atEnd() && Body.at(TokenKind::Identifier) &&
                 isTypeKeyword(Body.spelling()))
            Body.advance();
          auto Condition = Operand(Body);
          if (!Condition || !Body.consume(TokenKind::Comma) ||
              !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
            return builder::InvalidHandle;
          std::string YesName = stripSigil(Body.spelling());
          Body.advance();
          if (!Body.consume(TokenKind::Comma) ||
              !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
            return builder::InvalidHandle;
          std::string NoName = stripSigil(Body.spelling());
          auto Yes = Blocks.find(YesName);
          auto No = Blocks.find(NoName);
          if (Yes == Blocks.end() || No == Blocks.end() ||
              Builder.condBr(Current, *Condition, Yes->second, No->second) ==
                  builder::InvalidHandle)
            return builder::InvalidHandle;
        }
        uint32_t Line = Def.Tokens->getLine(Body.getIndex());
        while (!Body.atEnd() && Def.Tokens->getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
      if (Body.at(TokenKind::Identifier) &&
          Body.peek(1).Kind == TokenKind::Colon) {
        std::string Label = Body.spelling().str();
        auto Found = Blocks.find(Label);
        if (Found == Blocks.end())
          return builder::InvalidHandle;
        Current = Found->second;
        Body.advance(2);
        continue;
      }
      if (Body.at(TokenKind::Identifier) || Body.at(TokenKind::GlobalName) ||
          Body.at(TokenKind::LocalName))
        return builder::InvalidHandle;
      Body.advance();
    }
    if (!SawReturn) {
      Compiling.erase(Def.Name);
      return builder::InvalidHandle;
    }
    Compiling.erase(Def.Name);
    return Function;
  };

  if (CompileFunction(Definition) == builder::InvalidHandle) {
    if (llvm::sys::Process::GetEnv("PLLVM_DEBUG_JIT"))
      llvm::errs() << "JIT compile failed: " << Builder.lastError() << "\n";
    return std::nullopt;
  }
  std::string ErrorText;
  if (!Builder.verify(ErrorText)) {
    if (llvm::sys::Process::GetEnv("PLLVM_DEBUG_JIT"))
      llvm::errs() << "JIT verify failed: " << ErrorText << "\n";
    return std::nullopt;
  }
  if (llvm::Error Error = Jit->addModule(Builder.takeModule())) {
    llvm::consumeError(std::move(Error));
    return std::nullopt;
  }
  llvm::SmallVector<int64_t, 4> CallArguments;
  for (const llvm::APInt &Argument : Arguments)
    CallArguments.push_back(static_cast<int64_t>(Argument.getSExtValue()));
  auto Value = Jit->callInt(Definition.Name, CallArguments);
  if (!Value) {
    llvm::consumeError(Value.takeError());
    return std::nullopt;
  }
  return llvm::APInt(64, static_cast<uint64_t>(*Value), true)
      .sextOrTrunc(ReturnBits ? ReturnBits : 64);
}

std::optional<llvm::APInt>
Sema::Impl::evaluateMetaFunction(llvm::StringRef Name,
                                 llvm::ArrayRef<llvm::APInt> Args,
                                 TokenIndex Location) {
  llvm::SmallVector<meta::Value, 4> Values;
  for (const llvm::APInt &Argument : Args)
    Values.push_back(meta::Value::integer(Argument));
  auto Value = evaluateMetaFunctionValue(Name, Values, Location);
  if (!Value) {
    std::string Message = llvm::toString(Value.takeError());
    error(DiagnosticID::err_meta_type, Location, {Message});
    return std::nullopt;
  }
  if (Value->Kind == meta::ValueKind::Integer)
    return Value->Integer;
  if (Value->Kind == meta::ValueKind::Float)
    return Value->Float.bitcastToAPInt();
  error(DiagnosticID::err_meta_type, Location,
        {"meta function '" + Name.str() + "' does not return a scalar"});
  return std::nullopt;
}

} // namespace pllvm
