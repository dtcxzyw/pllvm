// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

void Sema::Impl::prepareTypes() {
  // Register named types first so recursive definitions can refer to

  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::TypeDefinition)
      continue;
    if (!isEnabled(Item))
      continue;
    TypeDefinitionNodes.push_back(Item);
    TokenIndex NameIndex = this->syntax().Tree.getTokenIndex(Item);
    std::string Name = stripSigil(spelling(NameIndex));
    if (NamedTypes.count(Name)) {
      error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
      continue;
    }
    semir::NameId NameId = Module.Names.add(Name);
    semir::TypeId TypeId = Module.Types.addNamedStruct(NameId);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(TypeId,
                                   Module.Names.add(Options.ModulePath));
    NamedTypes[Name] = TypeId;
    TypeDefinitionNodesByName[Name] = Item;
    Module.ExportedTypes.push_back({NameId, TypeId});
  }
}

void Sema::Impl::ensureTypeBody(llvm::StringRef Name) {
  if (ParsedTypeBodies.contains(Name) || TypeBodiesInProgress.contains(Name))
    return;
  auto It = TypeDefinitionNodesByName.find(Name);
  if (It == TypeDefinitionNodesByName.end())
    return;
  TypeBodiesInProgress.insert(Name);
  parseTypeBody(It->second);
  TypeBodiesInProgress.erase(Name);
  ParsedTypeBodies.insert(Name);
}

void Sema::Impl::parseTypeBody(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  std::string Name = stripSigil(Cursor.spelling());
  Cursor.advance();
  Cursor.consume(TokenKind::Equal);
  if (!Cursor.consumeKeyword("type")) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"type", Cursor.spelling().str()});
    return;
  }
  for (NodeId Child : this->syntax().Tree.children(Node)) {
    if (this->syntax().Tree.getNodeKind(Child) != NodeKind::Type)
      continue;
    Cursor = TokenCursor(this->syntax().Tokens,
                         this->syntax().Tree.getTokenIndex(Child),
                         this->syntax().Tree.getEndTokenIndex(Child));
    break;
  }
  auto It = NamedTypes.find(Name);
  if (It == NamedTypes.end())
    return;
  semir::TypeId TypeId = It->second;
  // Global initializers are parsed before type bodies, so a named type can
  // carry an integer or floating literal while it still looks opaque.  Once
  // the body is known, reject literals that the resolved type cannot hold.
  auto CheckLiteralUses = [&]() {
    semir::TypeKind Resolved = Module.Types.get(TypeId).Kind;
    bool IntegerLike = Resolved == semir::TypeKind::Integer ||
                       Resolved == semir::TypeKind::Byte;
    bool FloatLike = Resolved == semir::TypeKind::Float;
    for (uint32_t I = 0; I != Module.Constants.size(); ++I) {
      const semir::Constant &Constant =
          Module.Constants.get(semir::ConstantId(I));
      if (Constant.Type != TypeId)
        continue;
      if (Constant.Kind == semir::ConstantKind::Integer && !IntegerLike)
        error(DiagnosticID::err_invalid_constant,
              this->syntax().Tree.getTokenIndex(Node),
              {"integer literal is not valid for type '" + Name + "'"});
      else if (Constant.Kind == semir::ConstantKind::Float && !FloatLike)
        error(DiagnosticID::err_invalid_constant,
              this->syntax().Tree.getTokenIndex(Node),
              {"floating-point literal is not valid for type '" + Name + "'"});
    }
  };
  if (Cursor.atKeyword("opaque")) {
    Module.Types.setStructOpaque(TypeId, true);
    CheckLiteralUses();
    return;
  }

  bool Packed = false;
  llvm::SmallVector<semir::TypeId, 0> Fields;
  llvm::SmallVector<semir::NameId, 0> FieldNames;
  llvm::StringSet<> SeenFields;
  auto ParseField = [&]() {
    TokenIndex FieldTypeLocation = Cursor.getIndex();
    semir::TypeId FieldType = parseType(Cursor);
    validateTypePosition(FieldType, TypePosition::StructField,
                         FieldTypeLocation);
    Fields.push_back(FieldType);
    semir::NameId FieldName;
    if (Cursor.at(TokenKind::Identifier)) {
      TokenIndex FieldLocation = Cursor.getIndex();
      std::string FieldText = Cursor.spelling().str();
      Cursor.advance();
      if (!SeenFields.insert(FieldText).second) {
        error(DiagnosticID::err_duplicate_field, FieldLocation,
              {FieldText, Name});
      } else {
        FieldName = Module.Names.add(FieldText);
      }
    }
    FieldNames.push_back(FieldName);
  };
  if (Cursor.at(TokenKind::LBrace)) {
    Cursor.advance();
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      ParseField();
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    expect(Cursor, TokenKind::RBrace, "}");
  } else if (Cursor.at(TokenKind::Less) &&
             Cursor.peek(1).Kind == TokenKind::LBrace) {
    Packed = true;
    Cursor.advance(2);
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      ParseField();
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    expect(Cursor, TokenKind::RBrace, "}");
    expect(Cursor, TokenKind::Greater, ">");
  } else {
    // A type alias to an existing type. Copy the resolved record so every
    // reference through the alias has the aliased type's kind and layout. Only
    // struct records store a name in Data2; other kinds use it for structural
    // data such as a function type's parameter count, which must be preserved.
    semir::TypeId Alias = parseType(Cursor);
    if (Alias.isValid()) {
      semir::Type AliasRecord = Module.Types.get(Alias);
      if (AliasRecord.Kind == semir::TypeKind::Struct)
        AliasRecord.Data2 = Module.Types.get(TypeId).Data2;
      Module.Types.get(TypeId) = AliasRecord;
      Module.Types.copyStructFieldNames(Alias, TypeId);
    }
    CheckLiteralUses();
    return;
  }
  // LLVM rejects identified structs that contain themselves without an
  // intervening pointer, and SemIR pointers have no pointee. Report the
  // recursion instead of leaving a cyclic body that lowering cannot build.
  bool Recursive = false;
  for (semir::TypeId Field : Fields) {
    llvm::SmallDenseSet<uint32_t, 8> Visited;
    if (typeReferences(Field, TypeId, Visited)) {
      Recursive = true;
      break;
    }
  }
  if (Recursive) {
    error(DiagnosticID::err_invalid_type,
          this->syntax().Tree.getTokenIndex(Node),
          {"%" + Name + " (recursive)"});
    return;
  }
  Module.Types.setStructBody(TypeId, Fields, Packed, FieldNames);
  CheckLiteralUses();
}

bool Sema::Impl::sameType(semir::TypeId Lhs, semir::TypeId Rhs) const {
  if (Lhs == Rhs)
    return true;
  if (!Lhs.isValid() || !Rhs.isValid())
    return false;
  const semir::Type &Left = Module.Types.get(Lhs);
  const semir::Type &Right = Module.Types.get(Rhs);
  if (Left.Kind != Right.Kind)
    return false;
  switch (Left.Kind) {
  case semir::TypeKind::Void:
  case semir::TypeKind::Label:
  case semir::TypeKind::Token:
  case semir::TypeKind::Metadata:
  case semir::TypeKind::X86AMX:
    return true;
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
  case semir::TypeKind::Float:
    return Left.Data0 == Right.Data0;
  case semir::TypeKind::Pointer:
    // Pointer types record only the address space.
    return Left.Data1 == Right.Data1;
  case semir::TypeKind::Array:
  case semir::TypeKind::Vector:
    return Left.Data1 == Right.Data1 && Left.Flags == Right.Flags &&
           sameType(semir::TypeId(Left.Data0), semir::TypeId(Right.Data0));
  case semir::TypeKind::Struct: {
    if (Left.Data1 != Right.Data1 || Left.Flags != Right.Flags)
      return false;
    llvm::ArrayRef<semir::TypeId> LeftFields =
        Module.Types.getTypeList(Left.Data0, Left.Data1);
    llvm::ArrayRef<semir::TypeId> RightFields =
        Module.Types.getTypeList(Right.Data0, Right.Data1);
    for (size_t I = 0; I != LeftFields.size(); ++I)
      if (!sameType(LeftFields[I], RightFields[I]))
        return false;
    return true;
  }
  case semir::TypeKind::Function: {
    if (Left.Data2 != Right.Data2 || Left.Flags != Right.Flags)
      return false;
    if (!sameType(semir::TypeId(Left.Data0), semir::TypeId(Right.Data0)))
      return false;
    llvm::ArrayRef<semir::TypeId> LeftParams =
        Module.Types.getTypeList(Left.Data1, Left.Data2);
    llvm::ArrayRef<semir::TypeId> RightParams =
        Module.Types.getTypeList(Right.Data1, Right.Data2);
    for (size_t I = 0; I != LeftParams.size(); ++I)
      if (!sameType(LeftParams[I], RightParams[I]))
        return false;
    return true;
  }
  case semir::TypeKind::TargetExt: {
    if (Module.Names.get(semir::NameId(Left.Data0)) !=
        Module.Names.get(semir::NameId(Right.Data0)))
      return false;
    return Left.Data1 == Right.Data1 && Left.Data2 == Right.Data2;
  }
  }
  return false;
}

bool Sema::Impl::isCompileTimeOnlyType(semir::TypeId Type) const {
  llvm::SmallDenseSet<uint32_t, 8> Visited;
  return isCompileTimeOnlyType(Type, Visited);
}

bool Sema::Impl::isCompileTimeOnlyType(
    semir::TypeId Type, llvm::SmallDenseSet<uint32_t, 8> &Visited) const {
  if (!Type.isValid())
    return false;
  // Named structs can be recursive; a repeated type adds no new compile-time
  // leaves, and revisiting it would recurse forever.
  if (!Visited.insert(Type.getRawEncoding()).second)
    return false;
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::TargetExt) {
    llvm::StringRef Name = Module.Names.get(semir::NameId(Record.Data0));
    if (Name == "str" || Name == "list")
      return true;
  }
  if (Record.Kind == semir::TypeKind::Struct)
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1))
      if (isCompileTimeOnlyType(Field, Visited))
        return true;
  if (Record.Kind == semir::TypeKind::Array ||
      Record.Kind == semir::TypeKind::Vector)
    return isCompileTimeOnlyType(semir::TypeId(Record.Data0), Visited);
  if (Record.Kind == semir::TypeKind::Function) {
    if (isCompileTimeOnlyType(semir::TypeId(Record.Data0), Visited))
      return true;
    for (semir::TypeId Parameter :
         Module.Types.getTypeList(Record.Data1, Record.Data2))
      if (isCompileTimeOnlyType(Parameter, Visited))
        return true;
  }
  return false;
}

bool Sema::Impl::isValidTypePosition(semir::TypeId Type,
                                     TypePosition Position) const {
  llvm::SmallDenseSet<uint32_t, 8> Active;
  return isValidTypePosition(Type, Position, Active);
}

bool Sema::Impl::isValidTypePosition(
    semir::TypeId Type, TypePosition Position,
    llvm::SmallDenseSet<uint32_t, 8> &Active) const {
  if (!Type.isValid())
    return false;
  // A repeated type on the current path is a recursive type. Recursive value
  // types are rejected when their body is formed; stop here instead of
  // recursing forever.
  if (!Active.insert(Type.getRawEncoding()).second)
    return true;
  auto Valid = [&](semir::TypeId Nested, TypePosition NestedPosition) {
    return isValidTypePosition(Nested, NestedPosition, Active);
  };
  const semir::Type &Record = Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    return Position == TypePosition::Value || Position == TypePosition::Return;
  case semir::TypeKind::Label:
    return Position == TypePosition::Value;
  case semir::TypeKind::Metadata:
    return Position == TypePosition::Value ||
           Position == TypePosition::Parameter;
  case semir::TypeKind::Token:
    return Position == TypePosition::Value ||
           Position == TypePosition::Return ||
           Position == TypePosition::Parameter;
  case semir::TypeKind::X86AMX:
    return Position != TypePosition::ArrayElement &&
           Position != TypePosition::VectorElement;
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
  case semir::TypeKind::Float:
  case semir::TypeKind::Pointer:
  case semir::TypeKind::TargetExt:
    return true;
  case semir::TypeKind::Array:
    return Position != TypePosition::VectorElement &&
           Valid(semir::TypeId(Record.Data0), TypePosition::ArrayElement);
  case semir::TypeKind::Vector:
    return Position != TypePosition::VectorElement &&
           Valid(semir::TypeId(Record.Data0), TypePosition::VectorElement);
  case semir::TypeKind::Struct:
    if (Position == TypePosition::VectorElement)
      return false;
    // Opaque structs are not first-class values and cannot be passed.
    if (Position == TypePosition::Parameter && (Record.Flags & 2) != 0)
      return false;
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1))
      if (!Valid(Field, TypePosition::StructField))
        return false;
    return true;
  case semir::TypeKind::Function:
    return Position == TypePosition::Value;
  }
  llvm_unreachable("unhandled type kind");
}

bool Sema::Impl::validateTypePosition(semir::TypeId Type, TypePosition Position,
                                      TokenIndex Location) {
  if (isValidTypePosition(Type, Position))
    return true;
  error(DiagnosticID::err_invalid_type, Location, {typeSpelling(Type)});
  return false;
}

bool Sema::Impl::typeContainsX86AMX(semir::TypeId Type) const {
  if (!Type.isValid())
    return false;
  const semir::Type &Record = Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::X86AMX:
    return true;
  case semir::TypeKind::Array:
  case semir::TypeKind::Vector:
    return typeContainsX86AMX(semir::TypeId(Record.Data0));
  case semir::TypeKind::Struct:
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1))
      if (typeContainsX86AMX(Field))
        return true;
    return false;
  case semir::TypeKind::Void:
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
  case semir::TypeKind::Float:
  case semir::TypeKind::Pointer:
  case semir::TypeKind::Label:
  case semir::TypeKind::Token:
  case semir::TypeKind::Metadata:
  case semir::TypeKind::TargetExt:
  case semir::TypeKind::Function:
    return false;
  }
  llvm_unreachable("unhandled type kind");
}

bool Sema::Impl::typeReferences(
    semir::TypeId Type, semir::TypeId Target,
    llvm::SmallDenseSet<uint32_t, 8> &Visited) const {
  if (!Type.isValid())
    return false;
  if (Type == Target)
    return true;
  if (!Visited.insert(Type.getRawEncoding()).second)
    return false;
  const semir::Type &Record = Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::Array:
  case semir::TypeKind::Vector:
    return typeReferences(semir::TypeId(Record.Data0), Target, Visited);
  case semir::TypeKind::Struct:
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1))
      if (typeReferences(Field, Target, Visited))
        return true;
    return false;
  case semir::TypeKind::Function: {
    if (typeReferences(semir::TypeId(Record.Data0), Target, Visited))
      return true;
    for (semir::TypeId Parameter :
         Module.Types.getTypeList(Record.Data1, Record.Data2))
      if (typeReferences(Parameter, Target, Visited))
        return true;
    return false;
  }
  case semir::TypeKind::Void:
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
  case semir::TypeKind::Float:
  case semir::TypeKind::Pointer:
  case semir::TypeKind::Label:
  case semir::TypeKind::Token:
  case semir::TypeKind::Metadata:
  case semir::TypeKind::X86AMX:
  case semir::TypeKind::TargetExt:
    return false;
  }
  llvm_unreachable("unhandled type kind");
}

void Sema::Impl::validateRuntimeType(semir::TypeId Type, TokenIndex Location) {
  if (!isCompileTimeOnlyType(Type))
    return;
  llvm::StringRef Name = "str/list";
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::TargetExt)
    Name = Module.Names.get(semir::NameId(Record.Data0));
  error(DiagnosticID::err_compile_time_type, Location, {Name.str()});
}

unsigned Sema::Impl::getPointerWidth() const { return PointerWidth; }

uint64_t Sema::Impl::getTypeAlign(semir::TypeId Type) const {
  return semir::getTypeAlign(Module, Type, getPointerWidth());
}

uint64_t Sema::Impl::getTypeSize(semir::TypeId Type) const {
  return semir::getTypeSize(Module, Type, getPointerWidth());
}

bool Sema::Impl::isTypeKeyword(llvm::StringRef Spelling) const {
  return Spelling == "void" || Spelling == "ptr" || Spelling == "label" ||
         Spelling == "token" || Spelling == "metadata" || Spelling == "str" ||
         Spelling == "list" || Spelling == "target" || Spelling == "vscale" ||
         isIntegerTypeName(Spelling) || isByteTypeName(Spelling) ||
         isFloatTypeName(Spelling);
}

void Sema::Impl::refreshTypeIndex() {
  const ParseTree &Tree = this->syntax().Tree;
  if (TypeIndexTree != &Tree) {
    TypeIndexTree = &Tree;
    TypeIndexSize = 0;
    WidestTypeNodeAt.assign(this->syntax().Tokens.size() + 1, 0);
  }
  for (size_t I = TypeIndexSize; I != Tree.size(); ++I) {
    NodeId Node(static_cast<uint32_t>(I));
    if (Tree.getNodeKind(Node) != NodeKind::Type)
      continue;
    uint32_t Start = Tree.getTokenIndex(Node).getRawEncoding();
    if (Start >= WidestTypeNodeAt.size())
      continue;
    uint32_t &Slot = WidestTypeNodeAt[Start];
    if (Slot == 0) {
      Slot = Node.getRawEncoding() + 1;
      continue;
    }
    NodeId Widest(Slot - 1);
    if (Tree.getEndTokenIndex(Node).getRawEncoding() >
        Tree.getEndTokenIndex(Widest).getRawEncoding())
      Slot = Node.getRawEncoding() + 1;
  }
  TypeIndexSize = Tree.size();
}

semir::TypeId Sema::Impl::parseType(TokenCursor &Cursor, unsigned Depth) {
  if (&Cursor.getTokens() != &this->syntax().Tokens) {
    TypeParser Parser(Cursor.getTokens(), Module, *this);
    TokenIndex Next;
    TokenIndex Begin = Cursor.getIndex();
    semir::TypeId Type =
        Parser.parse(Cursor.getIndex(), Cursor.getEnd(), Next, Depth);
    // The parse-tree path validates element positions while it builds the
    // type. Types read from a foreign token buffer are built by TypeParser, so
    // validate the aggregate structure here.
    validateTypePosition(Type, TypePosition::Value, Begin);
    Cursor.advanceTo(Next);
    return Type;
  }
  refreshTypeIndex();
  TokenIndex Begin = Cursor.getIndex();
  TokenIndex End = Cursor.getEnd();
  uint32_t Found = Begin.getRawEncoding() < WidestTypeNodeAt.size()
                       ? WidestTypeNodeAt[Begin.getRawEncoding()]
                       : 0;
  if (Found != 0) {
    NodeId Best = NodeId(Found - 1);
    uint32_t BestEnd =
        this->syntax().Tree.getEndTokenIndex(Best).getRawEncoding();
    if (BestEnd > End.getRawEncoding()) {
      // The cursor ends inside the widest type node, so the type it selects
      // must be a nested type node that starts at the same token.  Those
      // nodes are descendants of the widest node; nodes that start at the
      // same token but are not descendants end at the widest node's end and
      // cannot fit inside the cursor.
      const ParseTree &Tree = this->syntax().Tree;
      uint32_t WidestIndex = Best.getRawEncoding();
      uint32_t First = WidestIndex - Tree.getNode(Best).SubtreeSize + 1;
      Best = NodeId();
      BestEnd = 0;
      for (uint32_t I = First; I != WidestIndex; ++I) {
        NodeId Candidate(I);
        if (Tree.getNodeKind(Candidate) != NodeKind::Type ||
            Tree.getTokenIndex(Candidate) != Begin)
          continue;
        uint32_t CandidateEnd =
            Tree.getEndTokenIndex(Candidate).getRawEncoding();
        if (CandidateEnd > End.getRawEncoding())
          continue;
        if (!Best.isValid() || CandidateEnd > BestEnd) {
          Best = Candidate;
          BestEnd = CandidateEnd;
        }
      }
    }
    if (Best.isValid()) {
      semir::TypeId Type = parseNodeType(Best);
      Cursor.advanceTo(TokenIndex(BestEnd + 1));
      return Type;
    }
  }
  TypeParser Parser(Cursor.getTokens(), Module, *this);
  TokenIndex Next;
  TokenIndex TypeBegin = Cursor.getIndex();
  semir::TypeId Type =
      Parser.parse(Cursor.getIndex(), Cursor.getEnd(), Next, Depth);
  validateTypePosition(Type, TypePosition::Value, TypeBegin);
  Cursor.advanceTo(Next);
  return Type;
}

semir::TypeId Sema::Impl::lookupNamedType(llvm::StringRef Name,
                                          TokenIndex Location) {
  if (ImportedSymbols.contains(Name))
    UsedImportedSymbols.insert(Name);
  auto It = NamedTypes.find(Name);
  if (It != NamedTypes.end()) {
    ensureTypeBody(Name);
    return It->second;
  }
  auto Dependency = TemplateDependencyTypes.find(Name);
  if (Dependency != TemplateDependencyTypes.end())
    return Dependency->second;
  if (importTemplateDependencyType(Name))
    return TemplateDependencyTypes[Name];
  reportUnknownType(Location, Name);
  return semir::TypeId();
}

semir::TypeId Sema::Impl::lookupTypeBinding(llvm::StringRef Name) {
  auto It = TypeBindings.find(Name);
  return It == TypeBindings.end() ? semir::TypeId() : It->second;
}

bool Sema::Impl::lookupMetaInteger(llvm::StringRef Name, uint64_t &Value) {
  auto Constant = getConstValue(Name);
  if (!Constant)
    return false;
  const semir::Constant &Record = Module.Constants.get(*Constant);
  if (Record.Kind != semir::ConstantKind::Integer)
    return false;
  Value = Module.Constants.getInteger(*Constant).getZExtValue();
  return true;
}

semir::TypeId Sema::Impl::evaluateMetaTypeCall(llvm::StringRef Name,
                                               TokenIndex NameLocation,
                                               TokenIndex Open,
                                               TokenIndex Close) {
  TokenCursor Cursor(this->syntax().Tokens, Open, Close);
  llvm::SmallVector<meta::Value, 4> Arguments;
  if (!parseMetaArguments(Cursor, Arguments, true)) {
    error(DiagnosticID::err_meta_diagnostic, NameLocation,
          {"malformed meta type arguments"});
    return {};
  }
  auto Result = callCompileTime(Name, Arguments, NameLocation, true);
  if (!Result) {
    error(DiagnosticID::err_meta_diagnostic, NameLocation,
          {llvm::toString(Result.takeError())});
    return {};
  }
  if (Result->Kind != meta::ValueKind::Type) {
    error(DiagnosticID::err_meta_type, NameLocation,
          {"a type", "a meta value of another kind"});
    return {};
  }
  return semir::TypeId(static_cast<uint32_t>(Result->Handle));
}

void Sema::Impl::reportTypeError(DiagnosticID Id, TokenIndex Location,
                                 llvm::ArrayRef<std::string> Args) {
  error(Id, Location, Args);
}

semir::TypeId Sema::Impl::parseNodeType(NodeId Node, unsigned Depth) {
  if (!Node.isValid())
    return Module.VoidType;
  if (Depth > 256) {
    error(DiagnosticID::err_unsupported,
          this->syntax().Tree.getTokenIndex(Node),
          {"type nesting is too deep"});
    return Module.VoidType;
  }
  const ParseTree &Tree = this->syntax().Tree;
  const TokenizedBuffer &Tokens = this->syntax().Tokens;
  uint16_t Flags = Tree.getNode(Node).Flags;
  TypeNodeKind Kind = static_cast<TypeNodeKind>(Flags & 0xff);
  auto TokenCount = [&](NodeId CountNode, uint64_t &Count) -> bool {
    if (!CountNode.isValid())
      return false;
    TokenIndex Begin = Tree.getTokenIndex(CountNode);
    TokenIndex End = Tree.getEndTokenIndex(CountNode);
    if (Tokens.getToken(Begin).Kind == TokenKind::MetaName) {
      std::string Name = stripSigil(Tokens.getSpelling(Begin));
      auto Constant = getConstValue(Name);
      if (!Constant)
        return false;
      const semir::Constant &Record = Module.Constants.get(*Constant);
      if (Record.Kind != semir::ConstantKind::Integer)
        return false;
      Count = Module.Constants.getInteger(*Constant).getZExtValue();
      return true;
    }
    std::string Text;
    for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I)
      Text += Tokens.getSpelling(TokenIndex(I)).str();
    return !llvm::StringRef(Text).getAsInteger(10, Count);
  };
  if (Kind == TypeNodeKind::Array) {
    NodeId CountNode;
    NodeId ElementNode;
    for (NodeId Child : Tree.children(Node)) {
      if (Tree.getNodeKind(Child) != NodeKind::Type) {
        if (Tree.getNodeKind(Child) == NodeKind::Constant &&
            !CountNode.isValid())
          CountNode = Child;
        continue;
      }
      ElementNode = Child;
    }
    uint64_t Count = 0;
    (void)TokenCount(CountNode, Count);
    semir::TypeId Element = parseNodeType(ElementNode, Depth + 1);
    if (ElementNode.isValid())
      validateTypePosition(Element, TypePosition::ArrayElement,
                           Tree.getTokenIndex(ElementNode));
    return Module.Types.addArray(Element, Count);
  }
  if (Kind == TypeNodeKind::Vector) {
    NodeId ElementNode;
    NodeId CountNode;
    for (NodeId Child : Tree.children(Node)) {
      if (Tree.getNodeKind(Child) == NodeKind::Type) {
        ElementNode = Child;
      } else if (Tree.getNodeKind(Child) == NodeKind::Constant &&
                 !CountNode.isValid()) {
        CountNode = Child;
      }
    }
    TokenIndex Begin = Tree.getTokenIndex(Node);
    TokenIndex End = Tree.getEndTokenIndex(Node);
    uint64_t Count = 0;
    bool HasCount = CountNode.isValid() && TokenCount(CountNode, Count);
    bool Scalable = (Flags & 0x100) != 0;
    if (!HasCount) {
      for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding();
           ++I) {
        TokenIndex Index(I);
        TokenKind TokenKindOfCount = Tokens.getToken(Index).Kind;
        if (TokenKindOfCount == TokenKind::Integer) {
          HasCount = !Tokens.getSpelling(Index).getAsInteger(10, Count);
          break;
        }
        if (TokenKindOfCount == TokenKind::MetaName) {
          std::string Name = stripSigil(Tokens.getSpelling(Index));
          if (auto Constant = getConstValue(Name);
              Constant && Module.Constants.get(*Constant).Kind ==
                              semir::ConstantKind::Integer) {
            Count = Module.Constants.getInteger(*Constant).getZExtValue();
            HasCount = true;
          }
          break;
        }
        if (TokenKindOfCount == TokenKind::Greater)
          break;
      }
    }
    if (!HasCount || Count == 0) {
      std::string Spelling;
      for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding();
           ++I) {
        if (!Spelling.empty())
          Spelling += ' ';
        Spelling += Tokens.getSpelling(TokenIndex(I)).str();
      }
      error(DiagnosticID::err_invalid_type, Begin, {Spelling});
      Count = 1;
    }
    semir::TypeId Element = parseNodeType(ElementNode, Depth + 1);
    if (ElementNode.isValid())
      validateTypePosition(Element, TypePosition::VectorElement,
                           Tree.getTokenIndex(ElementNode));
    return Module.Types.addVector(Element, Count, Scalable);
  }
  if (Kind == TypeNodeKind::Struct) {
    llvm::SmallVector<semir::TypeId, 0> Fields;
    auto AddField = [&](NodeId FieldNode) {
      semir::TypeId Field = parseNodeType(FieldNode, Depth + 1);
      validateTypePosition(Field, TypePosition::StructField,
                           Tree.getTokenIndex(FieldNode));
      Fields.push_back(Field);
    };
    for (NodeId Child : Tree.children(Node)) {
      if (Tree.getNodeKind(Child) == NodeKind::Type)
        AddField(Child);
      else if (Tree.getNodeKind(Child) == NodeKind::TypeList)
        for (NodeId Field : Tree.children(Child))
          if (Tree.getNodeKind(Field) == NodeKind::Type)
            AddField(Field);
    }
    bool Packed =
        (Flags & 0x100) != 0 ||
        (Tokens.getToken(Tree.getTokenIndex(Node)).Kind == TokenKind::Less);
    return Module.Types.addStruct(Fields, Packed, semir::NameId());
  }
  if (Kind == TypeNodeKind::Function) {
    semir::TypeId Result = Module.VoidType;
    llvm::SmallVector<semir::TypeId, 0> Params;
    bool SawResult = false;
    auto AddParameter = [&](NodeId Child) {
      semir::TypeId Type = parseNodeType(Child, Depth + 1);
      if (!SawResult) {
        Result = Type;
        SawResult = true;
        validateTypePosition(Result, TypePosition::Return,
                             Tree.getTokenIndex(Child));
      } else {
        Params.push_back(Type);
        validateTypePosition(Type, TypePosition::Parameter,
                             Tree.getTokenIndex(Child));
      }
    };
    for (NodeId Child : Tree.children(Node)) {
      if (Tree.getNodeKind(Child) == NodeKind::Type)
        AddParameter(Child);
      else if (Tree.getNodeKind(Child) == NodeKind::TypeList)
        for (NodeId Parameter : Tree.children(Child))
          if (Tree.getNodeKind(Parameter) == NodeKind::Type)
            AddParameter(Parameter);
    }
    bool VarArg = false;
    for (uint32_t I = Tree.getTokenIndex(Node).getRawEncoding();
         I <= Tree.getEndTokenIndex(Node).getRawEncoding(); ++I)
      if (Tokens.getToken(TokenIndex(I)).Kind == TokenKind::Ellipsis)
        VarArg = true;
    return Module.Types.addFunction(Result, Params, VarArg);
  }
  // Scalar types are a single token and account for most type nodes.  Lower
  // them without entering the general type grammar, which re-reads the same
  // spelling and dispatches over every type form.
  TokenIndex Begin = Tree.getTokenIndex(Node);
  TokenIndex End = Tree.getEndTokenIndex(Node);
  if (Begin == End) {
    llvm::StringRef Word = Tokens.getSpelling(Begin);
    switch (Kind) {
    case TypeNodeKind::Void:
      return Module.VoidType;
    case TypeNodeKind::Integer: {
      uint64_t Bits = 0;
      Word.drop_front().getAsInteger(10, Bits);
      // A zero width is not an integer type spelling to TypeParser, which
      // reports it as an unknown type instead of an invalid width.
      if (Bits == 0)
        break;
      if (Bits > (1u << 23)) {
        reportTypeError(DiagnosticID::err_invalid_type, Begin, {Word.str()});
        Bits = 32;
      }
      return Module.Types.addInteger(static_cast<unsigned>(Bits));
    }
    case TypeNodeKind::Float:
      return Module.Types.addFloat(getFloatKind(Word));
    case TypeNodeKind::Pointer:
      return Module.Types.addPointer(0);
    case TypeNodeKind::Named:
      if (Tokens.getToken(Begin).Kind == TokenKind::LocalName) {
        if (Word.starts_with("%"))
          Word = Word.drop_front();
        semir::TypeId Type = lookupNamedType(Word, Begin);
        return Type.isValid() ? Type : Module.VoidType;
      }
      break;
    default:
      break;
    }
  }
  TypeParser Parser(Tokens, Module, *this);
  TokenIndex Next;
  return Parser.parse(Begin, End, Next);
}

std::string Sema::Impl::typeSpelling(semir::TypeId Type) const {
  if (!Type.isValid())
    return "<invalid>";
  const semir::Type &Record = Module.Types.get(Type);
  auto Element = [&](uint32_t Raw) { return typeSpelling(semir::TypeId(Raw)); };
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    return "void";
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
    return "i" + std::to_string(Record.Data0);
  case semir::TypeKind::Float: {
    static constexpr const char *Names[] = {
        "half", "bfloat", "float", "double", "x86_fp80", "fp128", "ppc_fp128"};
    unsigned Kind = Record.Data0;
    return Kind < 7 ? Names[Kind] : "float";
  }
  case semir::TypeKind::Pointer:
    return "ptr";
  case semir::TypeKind::Array:
    return "[" + std::to_string(Record.Data1) + " x " + Element(Record.Data0) +
           "]";
  case semir::TypeKind::Vector:
    return "<" + std::to_string(Record.Data1) + " x " + Element(Record.Data0) +
           ">";
  case semir::TypeKind::Struct: {
    if ((Record.Flags & 2) != 0)
      return "opaque";
    std::string Text = (Record.Flags & 1) != 0 ? "<{" : "{";
    llvm::ArrayRef<semir::TypeId> Fields =
        Module.Types.getTypeList(Record.Data0, Record.Data1);
    for (size_t I = 0; I != Fields.size(); ++I) {
      if (I != 0)
        Text += ", ";
      Text += typeSpelling(Fields[I]);
    }
    Text += (Record.Flags & 1) != 0 ? "}>" : "}";
    return Text;
  }
  case semir::TypeKind::Function: {
    std::string Text = typeSpelling(semir::TypeId(Record.Data0)) + " (";
    llvm::ArrayRef<semir::TypeId> Params =
        Module.Types.getTypeList(Record.Data1, Record.Data2);
    for (size_t I = 0; I != Params.size(); ++I) {
      if (I != 0)
        Text += ", ";
      Text += typeSpelling(Params[I]);
    }
    if ((Record.Flags & 1) != 0) {
      if (!Params.empty())
        Text += ", ";
      Text += "...";
    }
    Text += ")";
    return Text;
  }
  case semir::TypeKind::Label:
    return "label";
  case semir::TypeKind::Token:
    return "token";
  case semir::TypeKind::Metadata:
    return "metadata";
  case semir::TypeKind::TargetExt:
    return Module.Names.get(semir::NameId(Record.Data0)).str();
  case semir::TypeKind::X86AMX:
    return "x86_amx";
  }
  return "<type>";
}

} // namespace pllvm
