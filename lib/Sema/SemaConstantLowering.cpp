// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

using namespace llvm;

namespace pllvm {

std::pair<semir::TypeId, semir::ConstantId>
Sema::Impl::parseTypedConstant(TokenCursor &Cursor, unsigned Depth) {
  semir::TypeId Type = parseType(Cursor, Depth);
  semir::ConstantId Constant = parseConstant(Type, Cursor, Depth);
  return {Type, Constant};
}

semir::ConstantId Sema::Impl::lowerConstant(NodeId Node, semir::TypeId Type,
                                            unsigned Depth) {
  if (!Node.isValid())
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  if (Depth > 256) {
    error(DiagnosticID::err_unsupported,
          this->syntax().Tree.getTokenIndex(Node),
          {"constant nesting is too deep"});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  const ParseTree &Tree = this->syntax().Tree;
  const TokenizedBuffer &Tokens = this->syntax().Tokens;
  TokenIndex Start = Tree.getTokenIndex(Node);
  TokenIndex End = Tree.getEndTokenIndex(Node);
  // LLVM cannot represent any constant of x86_amx type; constructing one
  // asserts. Only intrinsic calls may produce x86_amx values.
  if (typeContainsX86AMX(Type)) {
    error(DiagnosticID::err_invalid_constant, Start,
          {"x86_amx constants are not supported"});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  uint16_t Flags = Tree.getNode(Node).Flags;
  DiagnosticToken = Start;
  if (Flags == static_cast<uint16_t>(ConstantNodeKind::Aggregate)) {
    TokenKind Opener = Tokens.getToken(Start).Kind;
    bool Packed = false;
    if (Opener == TokenKind::Less &&
        Start.getRawEncoding() + 1 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Start.getRawEncoding() + 1)).Kind ==
            TokenKind::LBrace) {
      Packed = true;
      Opener = TokenKind::LBrace;
    }
    SmallVector<semir::TypeId, 0> ElementTypes;
    if (Module.Types.get(Type).Kind == semir::TypeKind::Array ||
        Module.Types.get(Type).Kind == semir::TypeKind::Vector) {
      semir::TypeId Element(Module.Types.get(Type).Data0);
      uint64_t Count = Module.Types.get(Type).Data1;
      for (uint64_t I = 0; I != Count; ++I)
        ElementTypes.push_back(Element);
    } else if (Module.Types.get(Type).Kind == semir::TypeKind::Struct) {
      const semir::Type &Record = Module.Types.get(Type);
      ArrayRef<semir::TypeId> Fields =
          Module.Types.getTypeList(Record.Data0, Record.Data1);
      ElementTypes.append(Fields.begin(), Fields.end());
    }
    SmallVector<semir::ConstantId, 0> Elements;
    semir::TypeId LastType;
    size_t Index = 0;
    auto DisplayType = [&](semir::TypeId Id) -> std::string {
      if (Id.isValid() &&
          Module.Types.get(Id).Kind == semir::TypeKind::Struct) {
        semir::NameId Name(Module.Types.get(Id).Data2);
        if (Name.isValid())
          return ("%" + Module.Names.get(Name)).str();
      }
      return typeSpelling(Id);
    };
    std::optional<std::string> PendingField;
    bool Named = false;
    bool Positional = false;
    bool Mixed = false;
    SmallVector<semir::ConstantId, 0> NamedElements;
    SmallVector<bool, 0> SeenFields;
    if (Module.Types.get(Type).Kind == semir::TypeKind::Struct) {
      const semir::Type &Record = Module.Types.get(Type);
      NamedElements.resize(Record.Data1);
      SeenFields.assign(Record.Data1, false);
    }
    for (NodeId Child : Tree.children(Node)) {
      if (Tree.getNodeKind(Child) == NodeKind::Type) {
        LastType = parseNodeType(Child);
        continue;
      }
      if (Tree.getNode(Child).Flags ==
          static_cast<uint16_t>(ConstantNodeKind::NamedField)) {
        TokenIndex FieldStart = Tree.getTokenIndex(Child);
        TokenIndex FieldEnd = Tree.getEndTokenIndex(Child);
        // A positional element before the first named element is a mix. Report
        // it here instead of silently discarding the positional values when
        // the named list replaces them.
        if (Positional && !Mixed) {
          error(DiagnosticID::err_mixed_initializer, FieldStart, {});
          Mixed = true;
        }
        if (FieldStart.getRawEncoding() + 1 <= FieldEnd.getRawEncoding())
          PendingField =
              Tokens.getSpelling(TokenIndex(FieldStart.getRawEncoding() + 1))
                  .str();
        else
          PendingField = std::string();
        Named = true;
        LastType = semir::TypeId();
        continue;
      }
      if (PendingField) {
        if (Module.Types.get(Type).Kind != semir::TypeKind::Struct) {
          error(DiagnosticID::err_invalid_field, Tree.getTokenIndex(Child),
                {*PendingField, DisplayType(Type)});
          PendingField.reset();
          LastType = semir::TypeId();
          continue;
        }
        std::optional<unsigned> Field =
            semir::findStructFieldIndex(Module, Type, *PendingField);
        if (!Field) {
          error(DiagnosticID::err_unknown_field, Tree.getTokenIndex(Child),
                {DisplayType(Type), *PendingField});
          PendingField.reset();
          LastType = semir::TypeId();
          continue;
        }
        if (SeenFields[*Field])
          error(DiagnosticID::err_duplicate_initializer_field,
                Tree.getTokenIndex(Child), {*PendingField});
        SeenFields[*Field] = true;
        semir::TypeId FieldType = Module.Types.getTypeList(
            Module.Types.get(Type).Data0, Module.Types.get(Type).Data1)[*Field];
        semir::ConstantId Value = lowerConstant(
            Child, LastType.isValid() ? LastType : FieldType, Depth + 1);
        if (Value.isValid() && Module.Constants.get(Value).Type != FieldType)
          error(DiagnosticID::err_invalid_constant, Tree.getTokenIndex(Child),
                {"field '" + *PendingField + "' has type '" +
                 DisplayType(FieldType) + "' but initializer has type '" +
                 DisplayType(Module.Constants.get(Value).Type) + "'"});
        NamedElements[*Field] = Value;
        PendingField.reset();
      } else {
        if (Named) {
          if (!Mixed) {
            error(DiagnosticID::err_mixed_initializer,
                  Tree.getTokenIndex(Child), {});
            Mixed = true;
          }
        } else {
          Positional = true;
        }
        semir::TypeId ElementType = LastType;
        if (!ElementType.isValid())
          ElementType = Index < ElementTypes.size() ? ElementTypes[Index]
                                                    : Module.VoidType;
        Elements.push_back(lowerConstant(Child, ElementType, Depth + 1));
        ++Index;
      }
      LastType = semir::TypeId();
    }
    if (PendingField) {
      error(DiagnosticID::err_invalid_constant, Tree.getTokenIndex(Node),
            {"named field has no initializer"});
    }
    if (Named) {
      if (Module.Types.get(Type).Kind != semir::TypeKind::Struct) {
        error(DiagnosticID::err_invalid_field, Tree.getTokenIndex(Node),
              {"", DisplayType(Type)});
      } else {
        ArrayRef<semir::TypeId> Fields = Module.Types.getTypeList(
            Module.Types.get(Type).Data0, Module.Types.get(Type).Data1);
        for (unsigned I = 0; I != Fields.size(); ++I) {
          if (!SeenFields[I] && !Mixed)
            error(DiagnosticID::err_missing_initializer_field,
                  Tree.getTokenIndex(Node),
                  {DisplayType(Type),
                   Module.Types.getStructFieldNames(Type)[I].isValid()
                       ? Module.Names
                             .get(Module.Types.getStructFieldNames(Type)[I])
                             .str()
                       : std::to_string(I)});
          if (!NamedElements[I].isValid())
            NamedElements[I] = Module.Constants.addSimple(
                semir::ConstantKind::Undef, Fields[I]);
        }
        Elements = std::move(NamedElements);
      }
    }
    semir::TypeId ResultType = Type;
    if (Module.Types.get(Type).Kind != semir::TypeKind::Array &&
        Module.Types.get(Type).Kind != semir::TypeKind::Vector &&
        Module.Types.get(Type).Kind != semir::TypeKind::Struct) {
      if (Opener == TokenKind::LBracket) {
        semir::TypeId Element = Elements.empty()
                                    ? Module.Types.addInteger(32)
                                    : Module.Constants.get(Elements[0]).Type;
        ResultType = Module.Types.addArray(Element, Elements.size());
      } else if (Opener == TokenKind::LBrace) {
        SmallVector<semir::TypeId, 0> Fields;
        for (semir::ConstantId Element : Elements)
          Fields.push_back(Module.Constants.get(Element).Type);
        ResultType = Module.Types.addStruct(Fields, Packed, semir::NameId());
      } else {
        semir::TypeId Element = Elements.empty()
                                    ? Module.Types.addInteger(32)
                                    : Module.Constants.get(Elements[0]).Type;
        ResultType = Module.Types.addVector(Element, Elements.size(), false);
      }
    }
    semir::ConstantKind Kind =
        Opener == TokenKind::LBrace ? semir::ConstantKind::Struct
        : Opener == TokenKind::Less ? semir::ConstantKind::Vector
                                    : semir::ConstantKind::Array;
    if (Module.Types.get(ResultType).Kind == semir::TypeKind::Vector)
      Kind = semir::ConstantKind::Vector;
    return Module.Constants.addAggregate(Kind, ResultType, Elements);
  }
  if (Flags == static_cast<uint16_t>(ConstantNodeKind::Expression) ||
      Flags == static_cast<uint16_t>(ConstantNodeKind::ExpressionInRange)) {
    bool HasRange =
        Flags == static_cast<uint16_t>(ConstantNodeKind::ExpressionInRange);
    std::string OpcodeText = Tokens.getSpelling(Start).str();
    for (uint32_t I = Start.getRawEncoding() + 1; I <= End.getRawEncoding();
         ++I) {
      TokenIndex Index(I);
      TokenKind Kind = Tokens.getToken(Index).Kind;
      if (Kind == TokenKind::LParen)
        break;
      OpcodeText += " ";
      OpcodeText += Tokens.getSpelling(Index).str();
    }
    StringRef OpcodeName = StringRef(OpcodeText).split(' ').first;
    semir::Opcode Opcode = parseOpcode(OpcodeName);
    bool Supported =
        StringSwitch<bool>(OpcodeName)
            .Cases({"add", "sub", "xor"}, true)
            .Cases({"trunc"}, true)
            .Cases({"ptrtoint", "ptrtoaddr", "inttoptr", "bitcast",
                    "addrspacecast"},
                   true)
            .Cases({"getelementptr", "shufflevector"}, true)
            .Cases({"insertelement", "extractelement", "splat"}, true)
            .Cases({"ptrtoaddr"}, true)
            .Cases({"dso_local_equivalent", "no_cfi", "ptrauth"}, true)
            .Default(false);
    if (!Supported) {
      error(DiagnosticID::err_unsupported_construct, Start,
            {"constant expression '" + OpcodeName.str() + "'"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    SmallVector<semir::ConstantId, 0> Operands;
    semir::TypeId LastType;
    semir::TypeId SourceType;
    unsigned Predicate = 0;
    uint64_t RangeStart = 0;
    uint64_t RangeEnd = 0;
    if (HasRange) {
      bool First = true;
      for (NodeId Child : Tree.children(Node)) {
        if (Tree.getNodeKind(Child) == NodeKind::Type)
          continue;
        if (!First)
          break;
        semir::TypeId I64 = Module.Types.addInteger(64);
        semir::ConstantId StartValue = lowerConstant(Child, I64, Depth + 1);
        RangeStart = Module.Constants.getInteger(StartValue).getZExtValue();
        First = false;
      }
      // The end constant is the second non-type child.
      size_t Seen = 0;
      for (NodeId Child : Tree.children(Node)) {
        if (Tree.getNodeKind(Child) == NodeKind::Type)
          continue;
        ++Seen;
        if (Seen != 2)
          continue;
        semir::TypeId I64 = Module.Types.addInteger(64);
        semir::ConstantId EndValue = lowerConstant(Child, I64, Depth + 1);
        RangeEnd = Module.Constants.getInteger(EndValue).getZExtValue();
        break;
      }
    }
    if (Opcode == semir::Opcode::GetElementPtr) {
      StringRef Rest =
          StringRef(OpcodeText).drop_front(OpcodeName.size()).trim();
      while (!Rest.empty()) {
        StringRef Word = Rest.split(' ').first;
        Rest = Rest.drop_front(Word.size()).trim();
        if (Word == "inbounds")
          Predicate |= 1;
        else if (Word == "nuw")
          Predicate |= 2;
        else if (Word == "nusw")
          Predicate |= 4;
      }
    } else if (Opcode == semir::Opcode::Add || Opcode == semir::Opcode::Sub) {
      StringRef Rest =
          StringRef(OpcodeText).drop_front(OpcodeName.size()).trim();
      while (!Rest.empty()) {
        StringRef Word = Rest.split(' ').first;
        Rest = Rest.drop_front(Word.size()).trim();
        if (Word == "nuw")
          Predicate |= 1;
        else if (Word == "nsw")
          Predicate |= 2;
      }
    } else if (Opcode == semir::Opcode::ICmp || Opcode == semir::Opcode::FCmp) {
      StringRef Rest =
          StringRef(OpcodeText).drop_front(OpcodeName.size()).trim();
      if (!Rest.empty()) {
        StringRef Word = Rest.split(' ').first;
        Predicate = Opcode == semir::Opcode::ICmp
                        ? static_cast<unsigned>(StringSwitch<unsigned>(Word)
                                                    .Case("eq", 0)
                                                    .Case("ne", 1)
                                                    .Case("ugt", 2)
                                                    .Case("uge", 3)
                                                    .Case("ult", 4)
                                                    .Case("ule", 5)
                                                    .Case("sgt", 6)
                                                    .Case("sge", 7)
                                                    .Case("slt", 8)
                                                    .Case("sle", 9)
                                                    .Default(0))
                        : static_cast<unsigned>(StringSwitch<unsigned>(Word)
                                                    .Case("false", 0)
                                                    .Case("oeq", 1)
                                                    .Case("ogt", 2)
                                                    .Case("oge", 3)
                                                    .Case("olt", 4)
                                                    .Case("ole", 5)
                                                    .Case("one", 6)
                                                    .Case("ord", 7)
                                                    .Case("uno", 8)
                                                    .Case("ueq", 9)
                                                    .Case("ugt", 10)
                                                    .Case("uge", 11)
                                                    .Case("ult", 12)
                                                    .Case("ule", 13)
                                                    .Case("une", 14)
                                                    .Case("true", 15)
                                                    .Default(0));
      }
    }
    auto IsFieldNode = [&](NodeId Child) {
      return Tokens.getToken(Tree.getTokenIndex(Child)).Kind == TokenKind::Dot;
    };
    auto IndexedType = [&](semir::TypeId Current,
                           uint64_t Index) -> semir::TypeId {
      if (!Current.isValid())
        return semir::TypeId();
      const semir::Type &Record = Module.Types.get(Current);
      if (Record.Kind == semir::TypeKind::Struct) {
        if (Index >= Record.Data1)
          return semir::TypeId();
        return Module.Types.getTypeList(Record.Data0, Record.Data1)[Index];
      }
      if (Record.Kind == semir::TypeKind::Array ||
          Record.Kind == semir::TypeKind::Vector)
        return semir::TypeId(Record.Data0);
      return semir::TypeId();
    };
    size_t SkippedRangeConstants = HasRange ? 2 : 0;
    semir::TypeId FieldType = SourceType;
    size_t GEPOperandIndex = 0;
    for (NodeId Child : Tree.children(Node)) {
      if (Tree.getNodeKind(Child) == NodeKind::Type) {
        LastType = parseNodeType(Child);
        if (!SourceType.isValid())
          SourceType = LastType;
        continue;
      }
      if (SkippedRangeConstants != 0) {
        --SkippedRangeConstants;
        continue;
      }
      semir::TypeId OperandType =
          LastType.isValid() ? LastType : Module.VoidType;
      if (Opcode == semir::Opcode::GetElementPtr && IsFieldNode(Child)) {
        TokenIndex FieldStart = Tree.getTokenIndex(Child);
        TokenIndex FieldEnd = Tree.getEndTokenIndex(Child);
        StringRef FieldName;
        if (FieldStart.getRawEncoding() + 1 <= FieldEnd.getRawEncoding())
          FieldName =
              Tokens.getSpelling(TokenIndex(FieldStart.getRawEncoding() + 1));
        std::optional<unsigned> Field =
            semir::findStructFieldIndex(Module, FieldType, FieldName);
        if (!Field) {
          error(DiagnosticID::err_unknown_field, FieldStart,
                {typeSpelling(FieldType), FieldName.str()});
          Operands.push_back(Module.Constants.addInteger(
              Module.Types.addInteger(32), APInt(32, 0)));
        } else {
          unsigned Bits = 32;
          semir::TypeId IndexType = OperandType;
          if (IndexType.isValid()) {
            const semir::Type &Record = Module.Types.get(IndexType);
            if (Record.Kind == semir::TypeKind::Integer ||
                Record.Kind == semir::TypeKind::Byte)
              Bits = Record.Data0;
            else
              IndexType = Module.Types.addInteger(32);
          } else {
            IndexType = Module.Types.addInteger(32);
          }
          Operands.push_back(
              Module.Constants.addInteger(IndexType, APInt(Bits, *Field)));
          FieldType = IndexedType(FieldType, *Field);
        }
      } else {
        semir::ConstantId Operand =
            lowerConstant(Child, OperandType, Depth + 1);
        Operands.push_back(Operand);
        if (Opcode == semir::Opcode::GetElementPtr) {
          if (GEPOperandIndex == 0) {
            FieldType = SourceType;
          } else if (GEPOperandIndex > 1) {
            const semir::Constant &Constant = Module.Constants.get(Operand);
            if (Constant.Kind == semir::ConstantKind::Integer)
              FieldType = IndexedType(
                  FieldType,
                  Module.Constants.getInteger(Operand).getZExtValue());
            else
              FieldType = semir::TypeId();
          }
        }
      }
      if (Opcode == semir::Opcode::GetElementPtr)
        ++GEPOperandIndex;
      LastType = semir::TypeId();
    }
    if (Opcode == semir::Opcode::GetElementPtr) {
      for (size_t I = 1; I < Operands.size(); ++I) {
        semir::TypeId OperandType = Module.Constants.get(Operands[I]).Type;
        if (!isIntegerIndexType(Module, OperandType)) {
          error(DiagnosticID::err_invalid_gep, Start,
                {"index must have an integer type, but got '" +
                 typeSpelling(OperandType) + "'"});
          return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
        }
      }
    }
    if (OpcodeName == "splat") {
      if (Operands.size() != 1)
        return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      return Module.Constants.addAggregate(semir::ConstantKind::Splat, Type,
                                           Operands);
    }
    semir::ConstantId Result =
        Module.Constants.addExpr(Type, static_cast<unsigned>(Opcode), Operands);
    Module.Constants.get(Result).Data3 = SourceType.getRawEncoding();
    Module.Constants.get(Result).Data4 = Predicate;
    if (HasRange) {
      Module.Constants.get(Result).HasRange = true;
      Module.Constants.get(Result).RangeStart = RangeStart;
      Module.Constants.get(Result).RangeEnd = RangeEnd;
    }
    return Result;
  }

  TokenKind Kind = Tokens.getToken(Start).Kind;
  if (Kind == TokenKind::MetaName) {
    std::string Name = stripSigil(Tokens.getSpelling(Start));
    if (auto Value = getConstValue(Name))
      return *Value;
    error(DiagnosticID::err_unknown_symbol, Start, {Name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  if (Kind == TokenKind::Minus || Kind == TokenKind::Plus ||
      Kind == TokenKind::Integer) {
    std::string Spelling;
    for (uint32_t I = Start.getRawEncoding(); I <= End.getRawEncoding(); ++I)
      Spelling += Tokens.getSpelling(TokenIndex(I)).str();
    if (Module.Types.get(Type).Kind == semir::TypeKind::Float) {
      StringRef Digits = Spelling;
      if (Digits.starts_with("-") || Digits.starts_with("+"))
        Digits = Digits.drop_front();
      if (Digits.starts_with("0x") || Digits.starts_with("0X"))
        return parseFloatConstant(Type, Spelling);
      StringRef NamedType;
      for (const auto &Entry : NamedTypes) {
        if (Entry.second == Type) {
          NamedType = Entry.getKey();
          break;
        }
      }
      if (!NamedType.empty()) {
        error(DiagnosticID::err_invalid_constant, Start,
              {"integer literal is not valid for type '" + NamedType.str() +
               "'"});
        return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      }
      return parseFloatConstant(Type, Spelling);
    }
    if (Module.Types.get(Type).Kind != semir::TypeKind::Integer &&
        Module.Types.get(Type).Kind != semir::TypeKind::Byte &&
        !isUnresolvedNamedType(Module, Type)) {
      error(DiagnosticID::err_invalid_constant, Start,
            {"integer literal is not valid for type '" + typeSpelling(Type) +
             "'"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    return parseIntegerConstant(Type, Spelling);
  }
  if (Kind == TokenKind::Float) {
    if (Module.Types.get(Type).Kind != semir::TypeKind::Float &&
        !isUnresolvedNamedType(Module, Type)) {
      error(DiagnosticID::err_invalid_constant, Start,
            {"floating-point literal is not valid for type '" +
             typeSpelling(Type) + "'"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    return parseFloatConstant(Type, Tokens.getSpelling(Start));
  }
  if (Kind == TokenKind::CString || Kind == TokenKind::String) {
    std::string Value = unquote(Tokens.getSpelling(Start));
    semir::TypeId StringType = Type;
    const semir::Type &Expected = Module.Types.get(Type);
    bool StringMetaType =
        Expected.Kind == semir::TypeKind::TargetExt &&
        Module.Names.get(semir::NameId(Expected.Data0)) == "str";
    if (!StringMetaType && Expected.Kind != semir::TypeKind::Array) {
      semir::TypeId I8 = Module.Types.addInteger(8);
      StringType = Module.Types.addArray(I8, Value.size() + 1);
    } else if (Expected.Kind == semir::TypeKind::Array) {
      // LLVM requires a C-string constant for [N x i8] to have exactly N
      // decoded bytes; it never adds implicit padding.
      const semir::Type &Element =
          Module.Types.get(semir::TypeId(Expected.Data0));
      bool I8Element = (Element.Kind == semir::TypeKind::Integer ||
                        Element.Kind == semir::TypeKind::Byte) &&
                       Element.Data0 == 8;
      if (I8Element) {
        if (Value.size() > Expected.Data1) {
          error(DiagnosticID::err_invalid_constant, Start,
                {"string literal has " + std::to_string(Value.size()) +
                 " bytes but the array type has " +
                 std::to_string(Expected.Data1) + " elements"});
          return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
        }
        // LLVM's textual c"..." literal carries exactly the bytes it spells.
        // Pad shorter initializers explicitly so the emitted IR is valid.
        Value.append(Expected.Data1 - Value.size(), '\0');
      }
    }
    return Module.Constants.addString(StringType, Value);
  }
  if (Kind == TokenKind::GlobalName) {
    std::string Name = stripSigil(Tokens.getSpelling(Start));
    if (ImportedSymbols.contains(Name))
      UsedImportedSymbols.insert(Name);
    auto Fit = FunctionNames.find(Name);
    if (Fit != FunctionNames.end())
      return Module.Constants.addFunction(Type, Fit->second);
    auto Git = GlobalNames.find(Name);
    if (Git != GlobalNames.end())
      return Module.Constants.addGlobal(Type, Git->second);
    auto Ait = AliasIds.find(Name);
    if (Ait != AliasIds.end()) {
      semir::ConstantId Constant =
          Module.Constants.addSimple(semir::ConstantKind::Alias, Type);
      Module.Constants.get(Constant).Data0 = Ait->second.getRawEncoding();
      return Constant;
    }
    if (CImporterState && CImporterState->isSkippedMacro(Name))
      error(DiagnosticID::err_c_abi, Start,
            {"function-like C macro '" + Name +
             "' cannot be imported; write a wrapper function"});
    else
      error(DiagnosticID::err_unknown_symbol, Start, {Name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  StringRef Spelling = Tokens.getSpelling(Start);
  if (Spelling == "zeroinitializer")
    return Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
  if (Spelling == "undef")
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  if (Spelling == "poison")
    return Module.Constants.addSimple(semir::ConstantKind::Poison, Type);
  if (Spelling == "none" &&
      Module.Types.get(Type).Kind == semir::TypeKind::Token)
    return Module.Constants.addSimple(semir::ConstantKind::TokenNone, Type);
  if (Spelling == "null")
    return Module.Constants.addSimple(semir::ConstantKind::Null, Type);
  if (Spelling == "true" || Spelling == "false") {
    APInt Value(Module.Types.get(Type).Kind == semir::TypeKind::Integer ||
                        Module.Types.get(Type).Kind == semir::TypeKind::Byte
                    ? Module.Types.get(Type).Data0
                    : 1,
                Spelling == "true" ? 1 : 0);
    return Module.Constants.addInteger(Type, Value);
  }
  if (Spelling == "blockaddress") {
    TokenCursor Cursor(Tokens, Start, End);
    Cursor.advance();
    Cursor.consume(TokenKind::LParen);
    std::string FunctionName;
    if (Cursor.at(TokenKind::GlobalName)) {
      FunctionName = stripSigil(Cursor.spelling());
      Cursor.advance();
    }
    Cursor.consume(TokenKind::Comma);
    std::string BlockName;
    if (Cursor.at(TokenKind::LocalName)) {
      BlockName = stripSigil(Cursor.spelling());
      Cursor.advance();
    }
    semir::ConstantId Result =
        Module.Constants.addExpr(Type, 0, ArrayRef<semir::ConstantId>());
    semir::Constant &Stored = Module.Constants.get(Result);
    Stored.Kind = semir::ConstantKind::BlockAddress;
    Stored.Data0 = Module.Names.add(FunctionName).getRawEncoding();
    Stored.Data1 = Module.Names.add(BlockName).getRawEncoding();
    return Result;
  }
  error(DiagnosticID::err_invalid_constant, Start,
        {"unexpected token '" + Spelling.str() + "'"});
  return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
}

} // namespace pllvm
