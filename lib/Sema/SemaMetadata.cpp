// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

void Sema::Impl::prepareMetadata() {
  struct Pending {
    NodeId Item;
    std::string Name;
    std::string Tag;
    bool Named = false;
    semir::DebugMetadataId DebugID;
  };
  auto TagOf = [&](NodeId Item) -> std::string {
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    if (!Cursor.consume(TokenKind::MetadataName))
      return {};
    Cursor.consume(TokenKind::Equal);
    while (Cursor.atKeyword("distinct"))
      Cursor.advance();
    if (!Cursor.at(TokenKind::MetadataName))
      return {};
    llvm::StringRef Spelling = Cursor.spelling();
    if (!Spelling.starts_with("!DI"))
      return {};
    return Spelling.drop_front().str();
  };
  auto DebugKindForTag =
      [](llvm::StringRef Tag) -> std::optional<semir::DebugMetadataKind> {
    return llvm::StringSwitch<std::optional<semir::DebugMetadataKind>>(Tag)
        .Case("DIFile", semir::DebugMetadataKind::File)
        .Case("DICompileUnit", semir::DebugMetadataKind::CompileUnit)
        .Case("DIBasicType", semir::DebugMetadataKind::BasicType)
        .Case("DISubroutineType", semir::DebugMetadataKind::SubroutineType)
        .Case("DICompositeType", semir::DebugMetadataKind::CompositeType)
        .Case("DIDerivedType", semir::DebugMetadataKind::DerivedType)
        .Case("DISubprogram", semir::DebugMetadataKind::Subprogram)
        .Case("DILocation", semir::DebugMetadataKind::Location)
        .Case("DILexicalBlock", semir::DebugMetadataKind::LexicalBlock)
        .Case("DILexicalBlockFile", semir::DebugMetadataKind::LexicalBlock)
        .Case("DILocalVariable", semir::DebugMetadataKind::LocalVariable)
        .Case("DINamespace", semir::DebugMetadataKind::Namespace)
        .Case("DIGlobalVariable", semir::DebugMetadataKind::GlobalVariable)
        .Case("DIGlobalVariableExpression",
              semir::DebugMetadataKind::GlobalVariableExpression)
        .Case("DILabel", semir::DebugMetadataKind::Label)
        .Default(std::nullopt);
  };

  llvm::SmallVector<Pending, 0> PendingEntries;
  for (NodeId Item : this->syntax().Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (Kind != NodeKind::MetadataDefinition && Kind != NodeKind::NamedMetadata)
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    if (!Cursor.at(TokenKind::MetadataName))
      continue;
    std::string Name = Cursor.spelling().str();
    if (MetadataDefs.count(Name)) {
      if (Kind == NodeKind::NamedMetadata) {
        // LLVM allows a named metadata node to be introduced by several
        // blocks and concatenates their operands.
        Pending Entry;
        Entry.Item = Item;
        Entry.Name = Name;
        Entry.Named = true;
        PendingEntries.push_back(std::move(Entry));
        continue;
      }
      error(DiagnosticID::err_duplicate_definition, Cursor.getIndex(), {Name});
      continue;
    }
    semir::MetadataId Id(static_cast<uint32_t>(Module.Metadata.size()));
    semir::Metadata Placeholder;
    Placeholder.Kind = semir::MetadataKind::Node;
    Module.Metadata.add(Placeholder);
    MetadataDefs[Name] = Id;
    Pending Entry;
    Entry.Item = Item;
    Entry.Name = Name;
    Entry.Named = Kind == NodeKind::NamedMetadata;
    Entry.Tag = TagOf(Item);
    if (!Entry.Named && !Entry.Tag.empty() && Entry.Tag != "DIExpression") {
      if (auto Kind = DebugKindForTag(Entry.Tag)) {
        semir::DebugMetadata Node;
        Node.Kind = *Kind;
        Node.FromSource = true;
        Entry.DebugID = Module.DebugMetadata.add(std::move(Node));
        semir::Metadata Wrapper;
        Wrapper.Kind = semir::MetadataKind::Debug;
        Wrapper.Data0 = Entry.DebugID.getRawEncoding();
        Module.Metadata.get(Id) = Wrapper;
      }
    }
    PendingEntries.push_back(std::move(Entry));
  }

  std::function<void(TokenCursor &, semir::Metadata &)> ParseDiExpressionBody;
  ParseDiExpressionBody = [&](TokenCursor &Cursor, semir::Metadata &Node) {
    Node.Kind = semir::MetadataKind::DIExpression;
    if (!Cursor.consume(TokenKind::LParen))
      return;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      if (Cursor.at(TokenKind::Identifier)) {
        unsigned Operation =
            llvm::dwarf::getOperationEncoding(Cursor.spelling());
        if (Operation == 0) {
          error(DiagnosticID::err_unsupported_construct, Cursor.getIndex(),
                {"DIExpression operand '" + Cursor.spelling().str() + "'"});
        } else {
          Node.IntOperands.push_back(Operation);
        }
        Cursor.advance();
      } else if (Cursor.at(TokenKind::Integer)) {
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(0, Value);
        Node.IntOperands.push_back(Value);
        Cursor.advance();
      } else {
        Cursor.advance();
      }
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RParen);
  };

  std::function<semir::MetadataId(TokenCursor &)> ParseMetadataValue;
  ParseMetadataValue = [&](TokenCursor &Cursor) -> semir::MetadataId {
    if (Cursor.at(TokenKind::MetadataName) &&
        Cursor.spelling().starts_with("!DI")) {
      std::string Tag = Cursor.spelling().drop_front().str();
      if (Tag != "DIExpression") {
        error(DiagnosticID::err_unsupported_construct, Cursor.getIndex(),
              {"inline metadata node !" + Tag});
        Cursor.advance();
        semir::Metadata Node;
        Node.Kind = semir::MetadataKind::Node;
        return Module.Metadata.add(Node);
      }
      Cursor.advance();
      semir::Metadata Node;
      ParseDiExpressionBody(Cursor, Node);
      return Module.Metadata.add(Node);
    }
    if (Cursor.at(TokenKind::MetadataName)) {
      std::string Name = Cursor.spelling().str();
      TokenIndex Location = Cursor.getIndex();
      Cursor.advance();
      auto Found = MetadataDefs.find(Name);
      if (Found != MetadataDefs.end())
        return Found->second;
      error(DiagnosticID::err_invalid_reference, Location,
            {"undefined metadata '" + Name + "'"});
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Node;
      return Module.Metadata.add(Node);
    }
    if (Cursor.at(TokenKind::Exclaim) &&
        Cursor.peek(1).Kind == TokenKind::String) {
      Cursor.advance();
    }
    if (Cursor.at(TokenKind::Identifier) &&
        Cursor.peek(1).Kind == TokenKind::GlobalName) {
      Cursor.advance();
    }
    if (Cursor.at(TokenKind::GlobalName)) {
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Global;
      llvm::StringRef ValueName = Cursor.spelling();
      if (ValueName.starts_with("@"))
        ValueName = ValueName.drop_front();
      Node.Name = Module.Names.add(ValueName);
      Cursor.advance();
      return Module.Metadata.add(Node);
    }
    if (Cursor.at(TokenKind::String)) {
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::String;
      Node.Name = Module.Names.add(unquote(Cursor.spelling()));
      Cursor.advance();
      return Module.Metadata.add(Node);
    }
    if (Cursor.at(TokenKind::Identifier) &&
        isIntegerTypeName(Cursor.spelling())) {
      unsigned Width = 32;
      Cursor.spelling().drop_front().getAsInteger(10, Width);
      Cursor.advance();
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Integer;
      Node.Data0 = Width;
      if (Cursor.at(TokenKind::Integer)) {
        Node.IntValue = parseMetadataInteger(Cursor.spelling(), Width);
        Cursor.advance();
      } else {
        Node.IntValue = llvm::APInt(Width, 0);
      }
      return Module.Metadata.add(Node);
    }
    if (Cursor.atKeyword("null")) {
      Cursor.advance();
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Null;
      return Module.Metadata.add(Node);
    }
    if (Cursor.at(TokenKind::Identifier) &&
        isFloatTypeName(Cursor.spelling())) {
      semir::FloatKind Kind = getFloatKind(Cursor.spelling());
      Cursor.advance();
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Float;
      Node.Data0 = static_cast<uint32_t>(Kind);
      if (Cursor.at(TokenKind::Float)) {
        const llvm::fltSemantics &Semantics = getFloatSemantics(Kind);
        llvm::APFloat Value(Semantics);
        llvm::Expected<llvm::APFloat::opStatus> Status =
            Value.convertFromString(Cursor.spelling(),
                                    llvm::APFloat::rmNearestTiesToEven);
        if (Status) {
          Node.IntValue = Value.bitcastToAPInt();
        } else {
          llvm::consumeError(Status.takeError());
        }
        Cursor.advance();
      }
      return Module.Metadata.add(Node);
    }
    if (Cursor.atKeyword("distinct")) {
      Cursor.advance();
      semir::MetadataId Id = ParseMetadataValue(Cursor);
      semir::Metadata &Node = Module.Metadata.get(Id);
      if (Node.Kind == semir::MetadataKind::Node)
        Node.Kind = semir::MetadataKind::DistinctNode;
      return Id;
    }
    if (Cursor.at(TokenKind::Exclaim) &&
        Cursor.peek(1).Kind == TokenKind::LBrace) {
      Cursor.advance(2);
      llvm::SmallVector<semir::MetadataId, 0> Operands;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
        Operands.push_back(ParseMetadataValue(Cursor));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBrace);
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Node;
      Node.Operands.append(Operands.begin(), Operands.end());
      return Module.Metadata.add(Node);
    }
    Cursor.advance();
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Node;
    return Module.Metadata.add(Node);
  };

  auto DebugIdForMetadata =
      [&](semir::MetadataId Id) -> semir::DebugMetadataId {
    if (!Id.isValid())
      return {};
    const semir::Metadata &Node = Module.Metadata.get(Id);
    if (Node.Kind == semir::MetadataKind::Debug)
      return semir::DebugMetadataId(Node.Data0);
    return {};
  };

  struct DiValue {
    enum class Kind { Invalid, Metadata, Integer, String, Identifier, Boolean };
    Kind ValueKind = Kind::Invalid;
    semir::MetadataId Metadata;
    uint64_t Integer = 0;
    std::string Text;
    bool Boolean = false;
    bool IsNull = false;
  };
  auto ParseDiValue = [&](TokenCursor &Cursor) -> DiValue {
    DiValue Value;
    if (Cursor.at(TokenKind::MetadataName) &&
        Cursor.spelling().starts_with("!DI")) {
      std::string Tag = Cursor.spelling().drop_front().str();
      if (Tag != "DIExpression") {
        error(DiagnosticID::err_unsupported_construct, Cursor.getIndex(),
              {"inline metadata node !" + Tag});
        Cursor.advance();
        Value.ValueKind = DiValue::Kind::Metadata;
        semir::Metadata Node;
        Node.Kind = semir::MetadataKind::Node;
        Value.Metadata = Module.Metadata.add(Node);
        return Value;
      }
      Cursor.advance();
      semir::Metadata Node;
      ParseDiExpressionBody(Cursor, Node);
      Value.ValueKind = DiValue::Kind::Metadata;
      Value.Metadata = Module.Metadata.add(Node);
      return Value;
    }
    if (Cursor.at(TokenKind::MetadataName) || Cursor.at(TokenKind::Exclaim)) {
      Value.ValueKind = DiValue::Kind::Metadata;
      Value.Metadata = ParseMetadataValue(Cursor);
      if (Value.Metadata.isValid() &&
          Module.Metadata.get(Value.Metadata).Kind == semir::MetadataKind::Null)
        Value.IsNull = true;
      return Value;
    }
    if (Cursor.at(TokenKind::String)) {
      Value.ValueKind = DiValue::Kind::String;
      Value.Text = unquote(Cursor.spelling());
      Cursor.advance();
      return Value;
    }
    if (Cursor.atKeyword("true") || Cursor.atKeyword("false")) {
      Value.ValueKind = DiValue::Kind::Boolean;
      Value.Boolean = Cursor.atKeyword("true");
      Cursor.advance();
      return Value;
    }
    if (Cursor.at(TokenKind::Minus) || Cursor.at(TokenKind::Integer)) {
      Value.ValueKind = DiValue::Kind::Integer;
      bool Negative = Cursor.consume(TokenKind::Minus);
      if (Cursor.at(TokenKind::Integer)) {
        Cursor.spelling().getAsInteger(0, Value.Integer);
        Cursor.advance();
      }
      if (Negative)
        Value.Integer =
            static_cast<uint64_t>(-static_cast<int64_t>(Value.Integer));
      return Value;
    }
    if (Cursor.at(TokenKind::Identifier)) {
      Value.ValueKind = DiValue::Kind::Identifier;
      Value.Text = Cursor.spelling().str();
      Cursor.advance();
      return Value;
    }
    return Value;
  };
  auto FieldError = [&](TokenIndex Location, llvm::StringRef Tag,
                        llvm::StringRef Field) {
    error(DiagnosticID::err_unsupported_construct, Location,
          {"!" + Tag.str() + " field " + Field.str()});
  };
  auto TakeString = [&](DiValue &Value, semir::NameId &Slot, TokenIndex Loc,
                        llvm::StringRef Tag, llvm::StringRef Field) {
    if (Value.ValueKind != DiValue::Kind::String)
      return FieldError(Loc, Tag, Field);
    Slot = Module.Names.add(Value.Text);
  };
  auto TakeDebug = [&](DiValue &Value, semir::DebugMetadataId &Slot,
                       TokenIndex Loc, llvm::StringRef Tag,
                       llvm::StringRef Field) {
    if (Value.IsNull) {
      Slot = semir::DebugMetadataId();
      return;
    }
    semir::DebugMetadataId Id = DebugIdForMetadata(Value.Metadata);
    if (!Id.isValid())
      return FieldError(Loc, Tag, Field);
    Slot = Id;
  };
  auto TakeUInt = [&](DiValue &Value, uint32_t &Slot, TokenIndex Loc,
                      llvm::StringRef Tag, llvm::StringRef Field) {
    if (Value.ValueKind != DiValue::Kind::Integer)
      return FieldError(Loc, Tag, Field);
    Slot = static_cast<uint32_t>(Value.Integer);
  };
  auto TakeBool = [&](DiValue &Value, bool &Slot, TokenIndex Loc,
                      llvm::StringRef Tag, llvm::StringRef Field) {
    if (Value.ValueKind != DiValue::Kind::Boolean)
      return FieldError(Loc, Tag, Field);
    Slot = Value.Boolean;
  };
  auto TakeElements = [&](DiValue &Value, semir::DebugMetadata &Node,
                          TokenIndex Loc, llvm::StringRef Tag,
                          llvm::StringRef Field) {
    if (Value.ValueKind != DiValue::Kind::Metadata || Value.IsNull)
      return FieldError(Loc, Tag, Field);
    Node.ElementsMetadata = Value.Metadata;
  };
  auto ParseFlags = [&](TokenCursor &Cursor, bool Subprogram) -> uint32_t {
    uint32_t Bits = 0;
    do {
      if (!Cursor.at(TokenKind::Identifier))
        break;
      llvm::StringRef Name = Cursor.spelling();
      Bits |= Subprogram
                  ? static_cast<uint32_t>(llvm::DISubprogram::getFlag(Name))
                  : static_cast<uint32_t>(llvm::DINode::getFlag(Name));
      Cursor.advance();
    } while (Cursor.consume(TokenKind::Pipe));
    return Bits;
  };
  auto EmissionKind = [](llvm::StringRef Name) -> uint32_t {
    return llvm::StringSwitch<uint32_t>(Name)
        .Case("NoDebug", 0)
        .Case("FullDebug", 1)
        .Case("LineTablesOnly", 2)
        .Case("DebugDirectivesOnly", 3)
        .Default(1);
  };

  auto ParseDebugFields = [&](llvm::StringRef Tag, TokenCursor &Cursor,
                              semir::DebugMetadata &Node) {
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      if (!Cursor.at(TokenKind::Identifier)) {
        Cursor.advance();
        continue;
      }
      TokenIndex FieldIndex = Cursor.getIndex();
      std::string Field = Cursor.spelling().str();
      Cursor.advance();
      if (!Cursor.consume(TokenKind::Colon)) {
        FieldError(FieldIndex, Tag, Field);
        break;
      }
      if (Field == "flags") {
        Node.FlagsBits = ParseFlags(Cursor, false);
      } else if (Field == "spFlags") {
        Node.SubprogramFlags = ParseFlags(Cursor, true);
      } else if (Field == "cc") {
        if (Cursor.at(TokenKind::Identifier)) {
          Node.CallingConv =
              llvm::dwarf::getCallingConvention(Cursor.spelling());
          Cursor.advance();
        } else {
          DiValue Value = ParseDiValue(Cursor);
          TakeUInt(Value, Node.CallingConv, FieldIndex, Tag, Field);
        }
      } else if (Field == "tag") {
        if (Cursor.at(TokenKind::Identifier)) {
          Node.Tag = llvm::dwarf::getTag(Cursor.spelling());
          Cursor.advance();
        } else {
          DiValue Value = ParseDiValue(Cursor);
          TakeUInt(Value, Node.Tag, FieldIndex, Tag, Field);
        }
      } else if (Field == "language") {
        if (Cursor.at(TokenKind::Identifier)) {
          Node.Language = llvm::dwarf::getLanguage(Cursor.spelling());
          Cursor.advance();
        } else {
          DiValue Value = ParseDiValue(Cursor);
          TakeUInt(Value, Node.Language, FieldIndex, Tag, Field);
        }
      } else if (Field == "encoding") {
        if (Cursor.at(TokenKind::Identifier)) {
          Node.Encoding = llvm::dwarf::getAttributeEncoding(Cursor.spelling());
          Cursor.advance();
        } else {
          DiValue Value = ParseDiValue(Cursor);
          TakeUInt(Value, Node.Encoding, FieldIndex, Tag, Field);
        }
      } else if (Field == "retainedNodes") {
        // LLVM derives retained nodes from tracked variables; accept the
        // field so compiler-generated debug info can be read back.
        (void)ParseDiValue(Cursor);
      } else if (Field == "emissionKind") {
        if (Cursor.at(TokenKind::Identifier)) {
          Node.EmissionKind = EmissionKind(Cursor.spelling());
          Cursor.advance();
        } else {
          DiValue Value = ParseDiValue(Cursor);
          TakeUInt(Value, Node.EmissionKind, FieldIndex, Tag, Field);
        }
      } else {
        DiValue Value = ParseDiValue(Cursor);
        if (Field == "name")
          TakeString(Value, Node.Name, FieldIndex, Tag, Field);
        else if (Field == "linkageName")
          TakeString(Value, Node.LinkageName, FieldIndex, Tag, Field);
        else if (Field == "filename" || Field == "directory") {
          semir::NameId &Slot =
              Field == "filename" ? Node.Name : Node.Directory;
          TakeString(Value, Slot, FieldIndex, Tag, Field);
        } else if (Field == "producer")
          TakeString(Value, Node.Producer, FieldIndex, Tag, Field);
        else if (Field == "identifier")
          TakeString(Value, Node.Identifier, FieldIndex, Tag, Field);
        else if (Field == "checksumkind")
          TakeString(Value, Node.ChecksumKind, FieldIndex, Tag, Field);
        else if (Field == "checksum")
          TakeString(Value, Node.Checksum, FieldIndex, Tag, Field);
        else if (Field == "source")
          TakeString(Value, Node.SourceFile, FieldIndex, Tag, Field);
        else if (Field == "file")
          TakeDebug(Value, Node.File, FieldIndex, Tag, Field);
        else if (Field == "scope")
          TakeDebug(Value, Node.Scope, FieldIndex, Tag, Field);
        else if (Field == "type")
          TakeDebug(Value, Node.Type, FieldIndex, Tag, Field);
        else if (Field == "baseType")
          TakeDebug(Value, Node.Base, FieldIndex, Tag, Field);
        else if (Field == "inlinedAt")
          TakeDebug(Value, Node.InlinedAt, FieldIndex, Tag, Field);
        else if (Field == "unit")
          TakeDebug(Value, Node.Unit, FieldIndex, Tag, Field);
        else if (Field == "var")
          TakeDebug(Value, Node.Var, FieldIndex, Tag, Field);
        else if (Field == "expr") {
          if (Value.ValueKind != DiValue::Kind::Metadata || Value.IsNull)
            FieldError(FieldIndex, Tag, Field);
          else
            Node.Expr = Value.Metadata;
        } else if (Field == "isOptimized")
          TakeBool(Value, Node.IsOptimized, FieldIndex, Tag, Field);
        else if (Field == "isLocal")
          TakeBool(Value, Node.IsLocal, FieldIndex, Tag, Field);
        else if (Field == "isDefinition")
          TakeBool(Value, Node.IsDefinition, FieldIndex, Tag, Field);
        else if (Field == "isImplicitCode")
          TakeBool(Value, Node.IsImplicitCode, FieldIndex, Tag, Field);
        else if (Field == "exportSymbols")
          Node.FlagsBits = Value.Boolean ? 1 : 0;
        else if (Field == "line")
          TakeUInt(Value, Node.Line, FieldIndex, Tag, Field);
        else if (Field == "column")
          TakeUInt(Value, Node.Column, FieldIndex, Tag, Field);
        else if (Field == "size")
          TakeUInt(Value, Node.SizeInBits, FieldIndex, Tag, Field);
        else if (Field == "align")
          TakeUInt(Value, Node.AlignInBits, FieldIndex, Tag, Field);
        else if (Field == "offset")
          TakeUInt(Value, Node.OffsetInBits, FieldIndex, Tag, Field);
        else if (Field == "runtimeVersion")
          TakeUInt(Value, Node.RuntimeVersion, FieldIndex, Tag, Field);
        else if (Field == "runtimeLang")
          TakeUInt(Value, Node.Language, FieldIndex, Tag, Field);
        else if (Field == "arg")
          TakeUInt(Value, Node.ArgNumber, FieldIndex, Tag, Field);
        else if (Field == "scopeLine")
          TakeUInt(Value, Node.ScopeLine, FieldIndex, Tag, Field);
        else if (Field == "discriminator")
          TakeUInt(Value, Node.Discriminator, FieldIndex, Tag, Field);
        else if (Field == "dwarfAddressSpace")
          TakeUInt(Value, Node.DwarfAddressSpace, FieldIndex, Tag, Field);
        else if (Field == "types" || Field == "elements")
          TakeElements(Value, Node, FieldIndex, Tag, Field);
        else
          FieldError(FieldIndex, Tag, Field);
      }
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
  };

  auto ParseGenericEntry = [&](const Pending &Entry) {
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Entry.Item),
                       this->syntax().Tree.getEndTokenIndex(Entry.Item));
    Cursor.advance();
    Cursor.consume(TokenKind::Equal);
    bool Distinct = false;
    while (Cursor.atKeyword("distinct")) {
      Distinct = true;
      Cursor.advance();
    }
    semir::MetadataId Id = MetadataDefs[Entry.Name];
    if (Entry.Named) {
      Cursor.consume(TokenKind::Exclaim);
      if (!Cursor.consume(TokenKind::LBrace))
        return;
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Named;
      Node.Name = Module.Names.add(Entry.Name.substr(1));
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
        semir::MetadataId Operand = ParseMetadataValue(Cursor);
        if (!isMetadataNodeKind(Module.Metadata.get(Operand).Kind)) {
          error(DiagnosticID::err_invalid_reference, Cursor.getIndex(),
                {"named metadata operand must be a metadata node"});
          break;
        }
        Node.Operands.push_back(Operand);
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBrace);
      semir::Metadata &Existing = Module.Metadata.get(Id);
      if (Existing.Kind == semir::MetadataKind::Named)
        Existing.Operands.append(Node.Operands.begin(), Node.Operands.end());
      else
        Existing = std::move(Node);
      return;
    }
    // Constructor-like metadata nodes are parsed in the second pass so that
    // field tuples are available before debug nodes reference them.
    if (Cursor.at(TokenKind::MetadataName) && !Entry.Tag.empty())
      return;
    if (!Cursor.consume(TokenKind::Exclaim))
      return;
    if (!Cursor.consume(TokenKind::LBrace))
      return;
    semir::Metadata Node;
    Node.Kind = Distinct ? semir::MetadataKind::DistinctNode
                         : semir::MetadataKind::Node;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      Node.Operands.push_back(ParseMetadataValue(Cursor));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBrace);
    Module.Metadata.get(Id) = std::move(Node);
  };
  auto ParseDebugEntry = [&](const Pending &Entry) {
    if (Entry.Named || Entry.Tag.empty())
      return;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Entry.Item),
                       this->syntax().Tree.getEndTokenIndex(Entry.Item));
    Cursor.advance();
    Cursor.consume(TokenKind::Equal);
    while (Cursor.atKeyword("distinct"))
      Cursor.advance();
    semir::MetadataId Id = MetadataDefs[Entry.Name];
    std::string Tag = Entry.Tag;
    TokenIndex TagIndex = Cursor.getIndex();
    Cursor.advance();
    if (Tag == "DIExpression") {
      semir::Metadata Node;
      ParseDiExpressionBody(Cursor, Node);
      Module.Metadata.get(Id) = std::move(Node);
      return;
    }
    if (!Entry.DebugID.isValid()) {
      error(DiagnosticID::err_unsupported_construct, TagIndex, {"!" + Tag});
      return;
    }
    if (!Cursor.consume(TokenKind::LParen)) {
      error(DiagnosticID::err_expected_token, Cursor.getIndex(),
            {"(", Cursor.spelling().str()});
      return;
    }
    semir::DebugMetadata &Node = Module.DebugMetadata.get(Entry.DebugID);
    ParseDebugFields(Tag, Cursor, Node);
    Cursor.consume(TokenKind::RParen);
  };
  for (const Pending &Entry : PendingEntries)
    ParseGenericEntry(Entry);
  for (const Pending &Entry : PendingEntries)
    ParseDebugEntry(Entry);
}

bool Sema::Impl::parseMetadataAttachment(
    TokenCursor &Cursor,
    llvm::SmallVectorImpl<semir::MetadataAttachment> &Attachments) {
  if (!Cursor.at(TokenKind::MetadataName))
    return false;
  std::string Kind = Cursor.spelling().str();
  if (Kind.empty() || Kind.front() != '!')
    return false;
  Cursor.advance();
  if (Cursor.atEnd())
    return false;
  semir::MetadataId Metadata = parseMetadataOperand(Cursor);
  Attachments.push_back(
      {Metadata, Module.Names.add(llvm::StringRef(Kind).drop_front())});
  return true;
}

semir::MetadataId Sema::Impl::parseMetadataOperand(TokenCursor &Cursor,
                                                   unsigned Depth) {
  if (Depth > 256) {
    error(DiagnosticID::err_unsupported, Cursor.getIndex(),
          {"metadata nesting is too deep"});
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Null;
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::MetadataName)) {
    std::string Name = Cursor.spelling().str();
    TokenIndex Location = Cursor.getIndex();
    Cursor.advance();
    bool InlinePayload = Cursor.at(TokenKind::LParen);
    if (InlinePayload) {
      llvm::StringRef Base = llvm::StringRef(Name).drop_front();
      if (Base == "DIExpression") {
        semir::Metadata Node;
        Node.Kind = semir::MetadataKind::DIExpression;
        Cursor.advance();
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
          if (Cursor.at(TokenKind::Identifier)) {
            unsigned Operation =
                llvm::dwarf::getOperationEncoding(Cursor.spelling());
            if (Operation == 0)
              error(DiagnosticID::err_unsupported_construct, Cursor.getIndex(),
                    {"DIExpression operand '" + Cursor.spelling().str() + "'"});
            else
              Node.IntOperands.push_back(Operation);
            Cursor.advance();
          } else if (Cursor.at(TokenKind::Integer)) {
            uint64_t Value = 0;
            Cursor.spelling().getAsInteger(0, Value);
            Node.IntOperands.push_back(Value);
            Cursor.advance();
          } else {
            Cursor.advance();
          }
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        Cursor.consume(TokenKind::RParen);
        return Module.Metadata.add(Node);
      }
      unsigned Nesting = 0;
      do {
        if (Cursor.at(TokenKind::LParen))
          ++Nesting;
        else if (Cursor.at(TokenKind::RParen))
          --Nesting;
        Cursor.advance();
      } while (!Cursor.atEnd() && Nesting != 0);
    }
    auto Found = MetadataDefs.find(Name);
    if (Found != MetadataDefs.end())
      return Found->second;
    if (InlinePayload)
      error(DiagnosticID::err_unsupported_construct, Location,
            {"inline metadata node " + Name});
    else
      error(DiagnosticID::err_invalid_reference, Location,
            {"undefined metadata '" + Name + "'"});
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Node;
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::Exclaim) &&
      Cursor.peek(1).Kind == TokenKind::String) {
    Cursor.advance();
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::String;
    Node.Name = Module.Names.add(unquote(Cursor.spelling()));
    Cursor.advance();
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::Exclaim) &&
      Cursor.peek(1).Kind == TokenKind::LBrace) {
    Cursor.advance(2);
    llvm::SmallVector<semir::MetadataId, 0> Operands;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      Operands.push_back(parseMetadataOperand(Cursor, Depth + 1));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBrace);
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Node;
    Node.Operands.append(Operands.begin(), Operands.end());
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::LocalName)) {
    TokenIndex Location = Cursor.getIndex();
    std::string Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    semir::ValueId Value = lookupValue(Name, Location, semir::TypeId());
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Value;
    Node.Data0 = Value.getRawEncoding();
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::GlobalName)) {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Global;
    llvm::StringRef Name = Cursor.spelling();
    if (Name.starts_with("@"))
      Name = Name.drop_front();
    Node.Name = Module.Names.add(Name);
    Cursor.advance();
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::String)) {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::String;
    Node.Name = Module.Names.add(unquote(Cursor.spelling()));
    Cursor.advance();
    return Module.Metadata.add(Node);
  }
  if (Cursor.atKeyword("null") || Cursor.atKeyword("none")) {
    Cursor.advance();
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Null;
    return Module.Metadata.add(Node);
  }
  if (Cursor.atKeyword("true") || Cursor.atKeyword("false")) {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Integer;
    Node.Data0 = 1;
    Node.IntValue = llvm::APInt(1, Cursor.atKeyword("true") ? 1 : 0);
    Cursor.advance();
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::Identifier) && isTypeKeyword(Cursor.spelling()) &&
      !isIntegerTypeName(Cursor.spelling())) {
    semir::TypeId Type = parseType(Cursor, Depth + 1);
    if (Cursor.at(TokenKind::LocalName)) {
      TokenIndex Location = Cursor.getIndex();
      std::string Name = stripSigil(Cursor.spelling());
      Cursor.advance();
      semir::ValueId Value = lookupValue(Name, Location, Type);
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Value;
      Node.Data0 = Value.getRawEncoding();
      return Module.Metadata.add(Node);
    }
    if (Cursor.at(TokenKind::GlobalName)) {
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Global;
      llvm::StringRef Name = Cursor.spelling();
      if (Name.starts_with("@"))
        Name = Name.drop_front();
      Node.Name = Module.Names.add(Name);
      Cursor.advance();
      return Module.Metadata.add(Node);
    }
  }
  if (Cursor.at(TokenKind::Identifier) &&
      isIntegerTypeName(Cursor.spelling())) {
    unsigned Width = 32;
    Cursor.spelling().drop_front().getAsInteger(10, Width);
    Cursor.advance();
    if (Cursor.at(TokenKind::LocalName)) {
      TokenIndex Location = Cursor.getIndex();
      std::string Name = stripSigil(Cursor.spelling());
      Cursor.advance();
      semir::ValueId Value = lookupValue(Name, Location, semir::TypeId());
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Value;
      Node.Data0 = Value.getRawEncoding();
      return Module.Metadata.add(Node);
    }
    if (Cursor.at(TokenKind::GlobalName)) {
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Global;
      llvm::StringRef Name = Cursor.spelling();
      if (Name.starts_with("@"))
        Name = Name.drop_front();
      Node.Name = Module.Names.add(Name);
      Cursor.advance();
      return Module.Metadata.add(Node);
    }
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Integer;
    Node.Data0 = Width;
    if (Cursor.at(TokenKind::Integer)) {
      Node.IntValue = parseMetadataInteger(Cursor.spelling(), Width);
      Cursor.advance();
    } else {
      Node.IntValue = llvm::APInt(Width, 0);
    }
    return Module.Metadata.add(Node);
  }
  if (Cursor.at(TokenKind::Identifier) && isFloatTypeName(Cursor.spelling())) {
    semir::FloatKind Kind = getFloatKind(Cursor.spelling());
    Cursor.advance();
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Float;
    Node.Data0 = static_cast<uint32_t>(Kind);
    if (Cursor.at(TokenKind::Float)) {
      const llvm::fltSemantics &Semantics = getFloatSemantics(Kind);
      llvm::APFloat Value(Semantics);
      llvm::Expected<llvm::APFloat::opStatus> Status = Value.convertFromString(
          Cursor.spelling(), llvm::APFloat::rmNearestTiesToEven);
      if (Status)
        Node.IntValue = Value.bitcastToAPInt();
      else
        llvm::consumeError(Status.takeError());
      Cursor.advance();
    }
    return Module.Metadata.add(Node);
  }
  Cursor.advance();
  semir::Metadata Node;
  Node.Kind = semir::MetadataKind::Null;
  return Module.Metadata.add(Node);
}

} // namespace pllvm
