// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

using namespace llvm;

namespace pllvm {

void Sema::Impl::parseProcMacroDefinition(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  if (!Cursor.consumeKeyword("proc_macro") || !Cursor.consumeKeyword("define"))
    return;
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName))
    Cursor.advance();
  if (!Cursor.at(TokenKind::GlobalName))
    return;
  ProcMacroDef Definition;
  Definition.Name = stripSigil(Cursor.spelling());
  Definition.Begin = this->syntax().Tree.getTokenIndex(Node);
  Definition.End = this->syntax().Tree.getEndTokenIndex(Node);
  TokenIndex NameIndex = Cursor.getIndex();
  if (StringRef(Definition.Name).starts_with("_pllvm_"))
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
  TokenIndex Last = this->syntax().Tree.getEndTokenIndex(Node);
  if (this->syntax().Tokens.getToken(Last).Kind != TokenKind::RBrace) {
    std::string Actual =
        this->syntax().Tokens.getToken(Last).Kind == TokenKind::Eof
            ? "end of file"
            : this->syntax().Tokens.getSpelling(Last).str();
    error(DiagnosticID::err_expected_token, Last, {"}", Actual});
    return;
  }
  Definition.BodyOpen = Cursor.getIndex();
  Definition.BodyClose = Last;
  auto Existing = ProcMacros.find(Definition.Name);
  if (Existing != ProcMacros.end() &&
      Existing->second.Tokens == &this->syntax().Tokens) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Definition.Name});
    return;
  }
  ProcMacros[Definition.Name] = std::move(Definition);
}

void Sema::Impl::prepareProcMacros() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaProcMacro)
      continue;
    if (!isEnabled(Item))
      continue;
    parseProcMacroDefinition(Item);
  }
}

Sema::Impl::ProcValue Sema::Impl::emitProcInstruction(
    uint32_t InsertionPointId, semir::Opcode Kind, semir::TypeId Type,
    ArrayRef<semir::ValueId> Operands, TokenIndex Location, uint16_t Flags,
    uint32_t Alignment, uint16_t Predicate, uint32_t Extra0, uint32_t Extra1,
    uint32_t Extra2, uint8_t Tail, uint16_t CallingConv, uint16_t FastMath,
    StringRef Name) {
  if (InsertionPointId >= InsertionPoints.size()) {
    error(DiagnosticID::err_builder, Location,
          {"instruction creation requires an insertion point"});
    return {};
  }
  InsertionPoint &Point = InsertionPoints[InsertionPointId];
  if (!Point.Block.isValid() ||
      Point.Block.getRawEncoding() >= Module.Blocks.size()) {
    error(DiagnosticID::err_builder, Location,
          {"instruction creation requires a valid block"});
    return {};
  }
  if (Type.isValid() && Type.getRawEncoding() >= Module.Types.size()) {
    error(DiagnosticID::err_builder, Location,
          {"instruction creation requires a valid result type"});
    return {};
  }
  // An operand that is itself an instruction in the target block must already
  // precede the insertion point. A later definition would make lowering use a
  // value that does not exist yet.
  const semir::Block &TargetBlock = Module.Blocks.get(Point.Block);
  for (semir::ValueId Operand : Operands) {
    if (!Operand.isValid())
      continue;
    if (Operand.getRawEncoding() >= Module.Values.size()) {
      error(DiagnosticID::err_builder, Location,
            {"instruction creation requires a valid operand"});
      return {};
    }
    const semir::Value &Record = Module.Values.get(Operand);
    if (Record.Kind != semir::ValueKind::Instruction)
      continue;
    semir::InstId Definition(Record.Data);
    const auto *Position = find(TargetBlock.Insts, Definition);
    if (Position == TargetBlock.Insts.end())
      continue;
    size_t DefinitionIndex =
        static_cast<size_t>(Position - TargetBlock.Insts.begin());
    if (DefinitionIndex >= Point.Index) {
      error(DiagnosticID::err_builder, Location,
            {"operand is not defined before the insertion point"});
      return {};
    }
  }
  InstructionEmission Emission;
  Emission.Kind = Kind;
  Emission.Type = Type;
  Emission.Block = Point.Block;
  Emission.InsertIndex = Point.Index;
  Emission.Location =
      ActiveProcInvocation.isValid() ? ActiveProcInvocation : Location;
  Emission.OpcodeToken = Location;
  Emission.ResultName = Name.str();
  Emission.Operands.append(Operands.begin(), Operands.end());
  Emission.Flags = Flags;
  Emission.Alignment = Alignment;
  Emission.Predicate = Predicate;
  Emission.Extra0 = Extra0;
  Emission.Extra1 = Extra1;
  Emission.Extra2 = Extra2;
  Emission.TailCallKind = Tail;
  Emission.CallingConv = CallingConv;
  Emission.FastMathFlags = FastMath;
  semir::ValueId Value = emitInstruction(Emission);
  ++Point.Index;
  if (!Value.isValid()) {
    ProcValue Result;
    return Result;
  }
  ProcValue Result;
  Result.ValueKind = ProcValue::Kind::Value;
  Result.ID = Value.getRawEncoding();
  return Result;
}

Sema::Impl::ProcValue Sema::Impl::toHandle(semir::TypeId Type) {
  ProcValue Value;
  Value.ValueKind = ProcValue::Kind::Type;
  Value.ID = Type.getRawEncoding();
  return Value;
}

meta::Value Sema::Impl::procSpanValue(meta::ValueKind Kind, uint64_t Handle,
                                      TokenIndex Begin, TokenIndex End) {
  meta::Value Value = meta::Value::handle(Kind, Handle);
  auto Fragment = std::make_shared<meta::CodeFragment>();
  std::string Text;
  if (Begin.isValid() && End.isValid() &&
      Begin.getRawEncoding() <= End.getRawEncoding()) {
    for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
      meta::CodeFragment::Piece Piece;
      Piece.Tok = this->syntax().Tokens.getToken(TokenIndex(I));
      Piece.Spelling = this->syntax().Tokens.getSpelling(TokenIndex(I)).str();
      Piece.Line = this->syntax().Tokens.getLine(TokenIndex(I));
      if (!Text.empty())
        Text += " ";
      Text += Piece.Spelling;
      Fragment->Pieces.push_back(std::move(Piece));
    }
  }
  Value.Text = std::move(Text);
  Value.Fragment = std::move(Fragment);
  return Value;
}

meta::Value Sema::Impl::toMetaValue(const ProcValue &Value) const {
  switch (Value.ValueKind) {
  case ProcValue::Kind::Invalid:
    return meta::Value();
  case ProcValue::Kind::Module:
    return meta::Value::handle(meta::ValueKind::Module, Value.ID);
  case ProcValue::Kind::Function:
    return meta::Value::handle(meta::ValueKind::Function, Value.ID);
  case ProcValue::Kind::Global:
    return meta::Value::handle(meta::ValueKind::Global, Value.ID);
  case ProcValue::Kind::Metadata:
    return meta::Value::handle(meta::ValueKind::Metadata, Value.ID);
  case ProcValue::Kind::DebugMetadata:
    return meta::Value::handle(meta::ValueKind::DebugMetadata, Value.ID);
  case ProcValue::Kind::Block:
    return meta::Value::handle(meta::ValueKind::Block, Value.ID);
  case ProcValue::Kind::Value:
    return meta::Value::handle(meta::ValueKind::Value, Value.ID);
  case ProcValue::Kind::Attribute:
    return meta::Value::handle(meta::ValueKind::Attribute, Value.ID);
  case ProcValue::Kind::Alias:
    return meta::Value::handle(meta::ValueKind::Alias, Value.ID);
  case ProcValue::Kind::Type: {
    meta::Value Result = meta::Value::handle(meta::ValueKind::Type, Value.ID);
    Result.Text = Value.Text;
    return Result;
  }
  case ProcValue::Kind::Symbol:
    return meta::Value::text(meta::ValueKind::Symbol, Value.Text);
  case ProcValue::Kind::String:
    return meta::Value::text(meta::ValueKind::String, Value.Text);
  case ProcValue::Kind::Integer:
    return meta::Value::integer(Value.Integer);
  case ProcValue::Kind::Float:
    return meta::Value::floating(Value.Float);
  case ProcValue::Kind::Code:
    return meta::Value::code(Value.Fragment);
  case ProcValue::Kind::InsertionPoint:
    return meta::Value::handle(meta::ValueKind::InsertionPoint, Value.ID);
  case ProcValue::Kind::List: {
    std::vector<meta::Value> Elements;
    for (size_t I = 0; I != Value.Elements.size(); ++I) {
      ProcValue::Kind Kind = I < Value.ElementKinds.size()
                                 ? Value.ElementKinds[I]
                                 : ProcValue::Kind::Invalid;
      uint64_t Id = Value.Elements[I];
      switch (Kind) {
      case ProcValue::Kind::Type:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Type, Id));
        break;
      case ProcValue::Kind::Function:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Function, Id));
        break;
      case ProcValue::Kind::Global:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Global, Id));
        break;
      case ProcValue::Kind::Block:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Block, Id));
        break;
      case ProcValue::Kind::Value:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Value, Id));
        break;
      case ProcValue::Kind::Attribute:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Attribute, Id));
        break;
      case ProcValue::Kind::Metadata:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Metadata, Id));
        break;
      case ProcValue::Kind::DebugMetadata:
        Elements.push_back(
            meta::Value::handle(meta::ValueKind::DebugMetadata, Id));
        break;
      case ProcValue::Kind::Alias:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Alias, Id));
        break;
      case ProcValue::Kind::Module:
        Elements.push_back(meta::Value::handle(meta::ValueKind::Module, Id));
        break;
      case ProcValue::Kind::InsertionPoint:
        Elements.push_back(
            meta::Value::handle(meta::ValueKind::InsertionPoint, Id));
        break;
      case ProcValue::Kind::Integer:
        Elements.push_back(meta::Value::integer(APInt(64, Id)));
        break;
      case ProcValue::Kind::String:
        Elements.push_back(
            meta::Value::text(meta::ValueKind::String, std::string()));
        break;
      case ProcValue::Kind::Symbol:
        Elements.push_back(
            meta::Value::text(meta::ValueKind::Symbol, std::string()));
        break;
      case ProcValue::Kind::Float:
        Elements.push_back(meta::Value::floating(APFloat(0.0)));
        break;
      case ProcValue::Kind::List:
      case ProcValue::Kind::Code:
      case ProcValue::Kind::Invalid:
        Elements.push_back(meta::Value());
        break;
      }
    }
    return meta::Value::list(std::move(Elements));
  }
  }
  return meta::Value();
}

Sema::Impl::ProcValue
Sema::Impl::fromMetaValue(const meta::Value &Value) const {
  ProcValue Result;
  switch (Value.Kind) {
  case meta::ValueKind::Void:
    break;
  case meta::ValueKind::Integer:
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = Value.Integer;
    break;
  case meta::ValueKind::Float:
    Result.ValueKind = ProcValue::Kind::Float;
    Result.Float = Value.Float;
    break;
  case meta::ValueKind::String:
    Result.ValueKind = ProcValue::Kind::String;
    Result.Text = unquote(Value.Text);
    break;
  case meta::ValueKind::Symbol:
    Result.ValueKind = ProcValue::Kind::Symbol;
    Result.Text = Value.Text;
    if (!Result.Text.empty() && Result.Text.front() == '@')
      Result.Text.erase(Result.Text.begin());
    break;
  case meta::ValueKind::Type:
    Result.ValueKind = ProcValue::Kind::Type;
    Result.ID = Value.Handle;
    Result.Text = Value.Text;
    break;
  case meta::ValueKind::Module:
    Result.ValueKind = ProcValue::Kind::Module;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Function:
    Result.ValueKind = ProcValue::Kind::Function;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Global:
    Result.ValueKind = ProcValue::Kind::Global;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Block:
    Result.ValueKind = ProcValue::Kind::Block;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Value:
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Attribute:
    Result.ValueKind = ProcValue::Kind::Attribute;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Alias:
    Result.ValueKind = ProcValue::Kind::Alias;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Metadata:
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::DebugMetadata:
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Code:
    Result.ValueKind = ProcValue::Kind::Code;
    Result.Fragment = Value.Fragment;
    break;
  case meta::ValueKind::InsertionPoint:
    Result.ValueKind = ProcValue::Kind::InsertionPoint;
    Result.ID = Value.Handle;
    break;
  case meta::ValueKind::Aggregate:
  case meta::ValueKind::List:
    Result.ValueKind = ProcValue::Kind::List;
    for (const meta::Value &Element : Value.Elements) {
      ProcValue::Kind Kind = ProcValue::Kind::Invalid;
      uint64_t Id = 0;
      switch (Element.Kind) {
      case meta::ValueKind::Void:
        break;
      case meta::ValueKind::Integer:
        Id = Element.Integer.getZExtValue();
        Kind = ProcValue::Kind::Integer;
        break;
      case meta::ValueKind::Float:
        Kind = ProcValue::Kind::Float;
        break;
      case meta::ValueKind::String:
        Kind = ProcValue::Kind::String;
        break;
      case meta::ValueKind::Symbol:
        Kind = ProcValue::Kind::Symbol;
        break;
      case meta::ValueKind::Type:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Type;
        break;
      case meta::ValueKind::InsertionPoint:
        Id = Element.Handle;
        Kind = ProcValue::Kind::InsertionPoint;
        break;
      case meta::ValueKind::Module:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Module;
        break;
      case meta::ValueKind::Function:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Function;
        break;
      case meta::ValueKind::Global:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Global;
        break;
      case meta::ValueKind::Block:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Block;
        break;
      case meta::ValueKind::Value:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Value;
        break;
      case meta::ValueKind::Attribute:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Attribute;
        break;
      case meta::ValueKind::Metadata:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Metadata;
        break;
      case meta::ValueKind::DebugMetadata:
        Id = Element.Handle;
        Kind = ProcValue::Kind::DebugMetadata;
        break;
      case meta::ValueKind::Alias:
        Id = Element.Handle;
        Kind = ProcValue::Kind::Alias;
        break;
      case meta::ValueKind::Code:
        Kind = ProcValue::Kind::Code;
        break;
      case meta::ValueKind::Aggregate:
      case meta::ValueKind::List:
        Kind = ProcValue::Kind::List;
        break;
      case meta::ValueKind::Null:
        Kind = ProcValue::Kind::Integer;
        break;
      }
      Result.Elements.push_back(Id);
      Result.ElementKinds.push_back(Kind);
    }
    break;
  case meta::ValueKind::Null:
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = APInt(64, 0);
    break;
  }
  return Result;
}

bool Sema::Impl::parseProcMacroArguments(
    StringRef Name, TokenCursor &Invocation, TokenIndex Location,
    SmallVectorImpl<meta::Value> &Arguments) {
  auto MacroIt = ProcMacros.find(Name);
  if (MacroIt == ProcMacros.end()) {
    error(DiagnosticID::err_macro_invalid, Location, {"unknown proc macro"});
    return false;
  }
  const ProcMacroDef &Definition = MacroIt->second;
  auto ParsedParameters = meta::parseParameters(
      *Definition.Tokens, Definition.ParamsBegin, Definition.ParamsEnd, false);
  if (!ParsedParameters) {
    error(DiagnosticID::err_macro_invalid, Location,
          {toString(ParsedParameters.takeError())});
    return false;
  }
  const SmallVector<meta::Parameter, 0> &Parameters = *ParsedParameters;
  if (!Invocation.consume(TokenKind::LParen)) {
    error(DiagnosticID::err_macro_invalid, Location,
          {"expected '(' after proc macro name"});
    return false;
  }
  size_t ParameterIndex = 0;
  while (!Invocation.atEnd() && !Invocation.at(TokenKind::RParen)) {
    if (ParameterIndex >= Parameters.size()) {
      error(DiagnosticID::err_macro_invalid, Location,
            {"proc macro argument count mismatch"});
      return false;
    }
    const meta::Parameter &Parameter = Parameters[ParameterIndex++];
    switch (Parameter.ParamKind) {
    case meta::Parameter::Kind::Type: {
      Invocation.consumeKeyword("type");
      TokenIndex Begin = Invocation.getIndex();
      semir::TypeId Type = parseType(Invocation);
      TokenIndex End = Invocation.previousIndex();
      Arguments.push_back(procSpanValue(meta::ValueKind::Type,
                                        Type.getRawEncoding(), Begin, End));
      break;
    }
    case meta::Parameter::Kind::Symbol: {
      Invocation.consumeKeyword("symbol");
      meta::Value Value;
      Value.Kind = meta::ValueKind::Symbol;
      if (Invocation.at(TokenKind::GlobalName) ||
          Invocation.at(TokenKind::LocalName)) {
        Value.Text = stripSigil(Invocation.spelling());
        Invocation.advance();
      } else {
        error(DiagnosticID::err_macro_invalid, Invocation.getIndex(),
              {"proc macro argument expects a symbol"});
      }
      Arguments.push_back(std::move(Value));
      break;
    }
    case meta::Parameter::Kind::Integer: {
      Invocation.consumeKeyword("value");
      if (Invocation.at(TokenKind::Identifier) &&
          isTypeKeyword(Invocation.spelling()))
        (void)parseType(Invocation);
      bool Negative = false;
      if (Invocation.at(TokenKind::Minus)) {
        Negative = true;
        Invocation.advance();
      }
      if (!Invocation.at(TokenKind::Integer)) {
        error(DiagnosticID::err_macro_invalid, Invocation.getIndex(),
              {"proc macro argument expects an integer"});
        break;
      }
      StringRef Text = Invocation.spelling();
      unsigned Radix = 10;
      if (Text.starts_with("0x") || Text.starts_with("0X")) {
        Text = Text.drop_front(2);
        Radix = 16;
      }
      unsigned Bits = Parameter.Bits ? Parameter.Bits : 64;
      APInt Value(Bits, Text, Radix);
      if (Negative)
        Value = -Value;
      Invocation.advance();
      Arguments.push_back(meta::Value::integer(std::move(Value)));
      break;
    }
    case meta::Parameter::Kind::Float: {
      Invocation.consumeKeyword("value");
      if (Invocation.at(TokenKind::Identifier) &&
          isTypeKeyword(Invocation.spelling()))
        (void)parseType(Invocation);
      bool Negative = false;
      if (Invocation.at(TokenKind::Minus)) {
        Negative = true;
        Invocation.advance();
      }
      if (!Invocation.at(TokenKind::Float) &&
          !Invocation.at(TokenKind::Integer)) {
        error(DiagnosticID::err_macro_invalid, Invocation.getIndex(),
              {"proc macro argument expects a floating-point value"});
        break;
      }
      APFloat Value(APFloat::IEEEdouble());
      auto Status = Value.convertFromString(Invocation.spelling(),
                                            APFloat::rmNearestTiesToEven);
      if (!Status) {
        consumeError(Status.takeError());
        error(DiagnosticID::err_macro_invalid, Invocation.getIndex(),
              {"invalid floating-point proc macro argument"});
        break;
      }
      if (Negative)
        Value.changeSign();
      Invocation.advance();
      Arguments.push_back(meta::Value::floating(std::move(Value)));
      break;
    }
    case meta::Parameter::Kind::Code: {
      Invocation.consumeKeyword("code");
      if (!Invocation.at(TokenKind::LBrace)) {
        error(DiagnosticID::err_macro_invalid, Invocation.getIndex(),
              {"proc macro argument expects a code block"});
        break;
      }
      uint32_t Open = Invocation.getIndex().getRawEncoding();
      unsigned Depth = 0;
      uint32_t Close = Open;
      for (; Close < Definition.Tokens->size(); ++Close) {
        TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(Close)).Kind;
        if (Kind == TokenKind::LBrace)
          ++Depth;
        else if (Kind == TokenKind::RBrace && --Depth == 0)
          break;
      }
      TokenIndex Begin(Open + 1);
      TokenIndex End(Close == Open ? Open : Close - 1);
      auto Fragment = std::make_shared<meta::CodeFragment>();
      for (uint32_t I = Begin.getRawEncoding();
           I <= End.getRawEncoding() && I < this->syntax().Tokens.size(); ++I) {
        meta::CodeFragment::Piece Piece;
        Piece.Tok = this->syntax().Tokens.getToken(TokenIndex(I));
        Piece.Spelling = this->syntax().Tokens.getSpelling(TokenIndex(I)).str();
        Piece.Line = this->syntax().Tokens.getLine(TokenIndex(I));
        Fragment->Pieces.push_back(std::move(Piece));
      }
      while (!Invocation.atEnd() &&
             Invocation.getIndex().getRawEncoding() <= Close)
        Invocation.advance();
      Arguments.push_back(meta::Value::code(std::move(Fragment)));
      break;
    }
    case meta::Parameter::Kind::String: {
      Invocation.consumeKeyword("value");
      if (Invocation.at(TokenKind::String) ||
          Invocation.at(TokenKind::CString)) {
        Arguments.push_back(meta::Value::text(meta::ValueKind::String,
                                              unquote(Invocation.spelling())));
        Invocation.advance();
      } else {
        error(DiagnosticID::err_macro_invalid, Invocation.getIndex(),
              {"proc macro argument expects a string"});
      }
      break;
    }
    case meta::Parameter::Kind::Value:
    case meta::Parameter::Kind::Handle:
    case meta::Parameter::Kind::List:
    case meta::Parameter::Kind::SSAContainer: {
      Invocation.consumeKeyword("value");
      Arguments.push_back(toMetaValue(evalProcArg(Invocation)));
      break;
    }
    }
    if (!Invocation.consume(TokenKind::Comma))
      break;
  }
  Invocation.consume(TokenKind::RParen);
  if (ParameterIndex != Parameters.size()) {
    error(DiagnosticID::err_macro_invalid, Location,
          {"proc macro argument count mismatch"});
    return false;
  }

  return true;
}

void Sema::Impl::executeProcMacro(StringRef Name, TokenCursor &Invocation,
                                  semir::BlockId CurrentBlock,
                                  TokenIndex Location) {
  SmallVector<meta::Value, 4> Arguments;
  if (!parseProcMacroArguments(Name, Invocation, Location, Arguments))
    return;
  executeProcMacroWithArguments(Name, Arguments, CurrentBlock, 0, Location);
}

void Sema::Impl::executeProcMacroWithArguments(StringRef Name,
                                               ArrayRef<meta::Value> Arguments,
                                               semir::BlockId CurrentBlock,
                                               size_t InsertIndex,
                                               TokenIndex Location) {

  auto MacroIt = ProcMacros.find(Name);
  if (MacroIt == ProcMacros.end()) {
    error(DiagnosticID::err_macro_invalid, Location, {"unknown proc macro"});
    return;
  }
  const ProcMacroDef &Definition = MacroIt->second;
  ExecutionScope Scope(*this, Definition.Tokens, Location);
  auto ParsedParameters = meta::parseParameters(
      *Definition.Tokens, Definition.ParamsBegin, Definition.ParamsEnd, false);
  if (!ParsedParameters) {
    error(DiagnosticID::err_macro_invalid, Location,
          {toString(ParsedParameters.takeError())});
    return;
  }
  const SmallVector<meta::Parameter, 0> &Parameters = *ParsedParameters;

  meta::FunctionDefinition Function;
  Function.Name = Name.str();
  Function.Tokens = Definition.Tokens;
  Function.Parameters = Parameters;
  Function.BodyOpen = Definition.BodyOpen;
  Function.BodyClose = Definition.BodyClose;
  Function.ReturnKind = meta::ValueKind::Void;

  RanProcMacro = true;
  LastProcMacroLocation = Location;
  ActiveSplitContinuation = semir::BlockId();
  semir::BlockId SavedBlock = ActiveProcBlock;
  uint32_t SavedInsertionPoint = ActiveProcInsertionPoint;
  TokenIndex SavedInvocation = ActiveProcInvocation;
  ActiveProcBlock = CurrentBlock;
  if (CurrentBlock.isValid()) {
    ActiveProcInsertionPoint = static_cast<uint32_t>(InsertionPoints.size());
    InsertionPoints.push_back({CurrentBlock, InsertIndex});
  } else {
    ActiveProcInsertionPoint = ~0u;
  }
  uint32_t SavedCurrentInsertionPoint = CurrentInsertionPoint;
  CurrentInsertionPoint = ActiveProcInsertionPoint;
  ActiveProcInvocation = Location;
  CompileTimeRuntime Runtime(*this, true);
  meta::Engine Engine(Runtime, Diagnostics);
  auto Result = Engine.execute(Function, Arguments);
  ActiveProcBlock = SavedBlock;
  ActiveProcInsertionPoint = SavedInsertionPoint;
  CurrentInsertionPoint = SavedCurrentInsertionPoint;
  ActiveProcInvocation = SavedInvocation;
  if (!Result) {
    error(DiagnosticID::err_macro_invalid, Location,
          {toString(Result.takeError())});
    return;
  }
}

} // namespace pllvm
