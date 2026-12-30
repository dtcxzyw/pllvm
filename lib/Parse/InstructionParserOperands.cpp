// SPDX-License-Identifier: Apache-2.0
#include "InstructionParserInternal.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MathExtras.h"

#include <optional>
#include <string>
#include <utility>

using namespace llvm;

namespace pllvm::detail {

uint32_t InstructionParserImpl::parseSyncScope() {
  if (!Cursor.atKeyword("syncscope"))
    return semir::NameId::Invalid;
  Cursor.advance();
  if (!Cursor.consume(TokenKind::LParen))
    return semir::NameId::Invalid;
  std::string Name;
  if (Cursor.at(TokenKind::String))
    Name = parseString(Cursor);
  else
    Cursor.advance();
  Cursor.consume(TokenKind::RParen);
  if (Name.empty())
    return semir::NameId::Invalid;
  return Context.Module.Names.add(Name).getRawEncoding();
}

void InstructionParserImpl::parseAlignment(uint32_t &Alignment,
                                           bool &HasAlignment) {
  TokenIndex Location = Cursor.getIndex();
  uint64_t Value = 0;
  Cursor.spelling().getAsInteger(10, Value);
  Cursor.advance();
  HasAlignment = true;
  if (Value == 0 || !isPowerOf2_64(Value)) {
    Context.Host.reportError(DiagnosticID::err_invalid_instruction, Location,
                             {"alignment must be a positive power of two"});
    return;
  }
  Alignment = static_cast<uint32_t>(Value);
}

uint16_t InstructionParserImpl::parseOrdering() {
  TokenIndex Invalid;
  uint16_t Ordering = parseAtomicOrdering(Cursor, Invalid);
  if (Invalid.isValid())
    Context.Host.reportError(DiagnosticID::err_invalid_instruction, Invalid,
                             {"expected an atomic ordering"});
  return Ordering;
}

semir::TypeId InstructionParserImpl::parseInstructionType() {
  TokenIndex Begin = Cursor.getIndex();
  TokenIndex Next;
  semir::TypeId Type =
      Context.Host.parseTypeRange(Cursor.getIndex(), Cursor.getEnd(), Next);
  Cursor.advanceTo(Next);
  PendingTypeRanges.push_back({Begin, Cursor.previousIndex()});
  return Type;
}

semir::ValueId
InstructionParserImpl::parseInstructionValue(semir::TypeId Type) {
  TokenIndex Begin = Cursor.getIndex();
  TokenIndex Next;
  semir::ValueId Value = Context.Host.parseValueRange(Type, Cursor.getIndex(),
                                                      Cursor.getEnd(), Next);
  Cursor.advanceTo(Next);
  PendingRanges.push_back({Begin, Cursor.previousIndex()});
  return Value;
}

std::pair<semir::TypeId, semir::ValueId>
InstructionParserImpl::parseInstructionTypedValue() {
  semir::TypeId Type = parseInstructionType();
  semir::ValueId Value = parseInstructionValue(Type);
  return {Type, Value};
}

semir::ConstantId
InstructionParserImpl::parseInstructionConstant(semir::TypeId Type) {
  TokenIndex Begin = Cursor.getIndex();
  TokenIndex Next;
  semir::ConstantId Constant = Context.Host.parseConstantRange(
      Type, Cursor.getIndex(), Cursor.getEnd(), Next);
  Cursor.advanceTo(Next);
  PendingRanges.push_back({Begin, Cursor.previousIndex()});
  return Constant;
}

std::string InstructionParserImpl::typeDisplay(semir::TypeId Type) {
  if (!Type.isValid())
    return "<invalid>";
  const semir::Type &Record = Context.Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
    return formatv("i{0}", Record.Data0).str();
  case semir::TypeKind::Pointer:
    return "ptr";
  case semir::TypeKind::Array:
    return formatv("[{0} x {1}]", Record.Data1,
                   typeDisplay(semir::TypeId(Record.Data0)))
        .str();
  case semir::TypeKind::Vector:
    return formatv("<{0} x {1}>", Record.Data1,
                   typeDisplay(semir::TypeId(Record.Data0)))
        .str();
  case semir::TypeKind::Struct: {
    semir::NameId Name(Record.Data2);
    if (Name.isValid())
      return formatv("%{0}", Context.Module.Names.get(Name)).str();
    return "<anonymous struct>";
  }
  default:
    return "non-struct type";
  }
}

bool InstructionParserImpl::parseFieldName(std::string &Name) {
  if (!Cursor.consume(TokenKind::Dot))
    return false;
  if (!Cursor.at(TokenKind::Identifier)) {
    Context.Host.reportError(DiagnosticID::err_expected_token,
                             Cursor.getIndex(),
                             {"field name", Cursor.spelling().str()});
    return true;
  }
  Name = Cursor.spelling().str();
  Cursor.advance();
  return true;
}

semir::ValueId InstructionParserImpl::makeIndexValue(semir::TypeId IndexType,
                                                     uint64_t Index) {
  unsigned Bits = 32;
  if (IndexType.isValid()) {
    const semir::Type &Record = Context.Module.Types.get(IndexType);
    if (Record.Kind == semir::TypeKind::Integer ||
        Record.Kind == semir::TypeKind::Byte)
      Bits = Record.Data0;
    else {
      Context.Host.reportError(DiagnosticID::err_invalid_gep, Cursor.getIndex(),
                               {"index must have an integer type, but got '" +
                                typeDisplay(IndexType) + "'"});
      IndexType = Context.Module.Types.addInteger(32);
    }
  } else {
    IndexType = Context.Module.Types.addInteger(32);
  }
  semir::ConstantId Constant =
      Context.Module.Constants.addInteger(IndexType, APInt(Bits, Index));
  return Context.Host.makeConstantValue(IndexType, Constant);
}

semir::TypeId InstructionParserImpl::indexedType(semir::TypeId Type,
                                                 uint64_t Index) {
  if (!Type.isValid())
    return semir::TypeId();
  const semir::Type &Record = Context.Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Struct) {
    if (Index >= Record.Data1)
      return semir::TypeId();
    return Context.Module.Types.getTypeList(Record.Data0, Record.Data1)[Index];
  }
  if (Record.Kind == semir::TypeKind::Array ||
      Record.Kind == semir::TypeKind::Vector)
    return semir::TypeId(Record.Data0);
  return semir::TypeId();
}

bool InstructionParserImpl::isSizedType(semir::TypeId Id) {
  const semir::Type &Record = Context.Module.Types.get(Id);
  switch (Record.Kind) {
  case semir::TypeKind::Void:
  case semir::TypeKind::Label:
  case semir::TypeKind::Token:
  case semir::TypeKind::Metadata:
  case semir::TypeKind::Function:
    return false;
  case semir::TypeKind::Array:
  case semir::TypeKind::Vector:
    return isSizedType(semir::TypeId(Record.Data0));
  case semir::TypeKind::Struct:
    if ((Record.Flags & 2) != 0)
      return false;
    for (semir::TypeId Field :
         Context.Module.Types.getTypeList(Record.Data0, Record.Data1))
      if (!isSizedType(Field))
        return false;
    return true;
  default:
    return true;
  }
}

std::optional<unsigned>
InstructionParserImpl::resolveField(semir::TypeId Type, StringRef Name,
                                    TokenIndex Location) {
  if (!Type.isValid() ||
      Context.Module.Types.get(Type).Kind != semir::TypeKind::Struct) {
    Context.Host.reportError(DiagnosticID::err_invalid_field, Location,
                             {Name.str(), typeDisplay(Type)});
    return std::nullopt;
  }
  std::optional<unsigned> Index =
      semir::findStructFieldIndex(Context.Module, Type, Name);
  if (!Index)
    Context.Host.reportError(DiagnosticID::err_unknown_field, Location,
                             {typeDisplay(Type), Name.str()});
  return Index;
}

void InstructionParserImpl::parseAggregateIndices(
    semir::TypeId &Current, SmallVectorImpl<unsigned> &Indices) {
  while (Cursor.consume(TokenKind::Comma)) {
    std::string FieldText;
    if (parseFieldName(FieldText)) {
      std::optional<unsigned> Field =
          resolveField(Current, FieldText, Cursor.previousIndex());
      if (Field) {
        Indices.push_back(*Field);
        Current = indexedType(Current, *Field);
      } else {
        Indices.push_back(0);
      }
      continue;
    }
    uint64_t Index = 0;
    TokenIndex IndexToken = Cursor.getIndex();
    if (!Cursor.at(TokenKind::Integer) ||
        Cursor.spelling().getAsInteger(10, Index)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               IndexToken,
                               {"aggregate index must be an integer literal"});
      Cursor.advance();
      Indices.push_back(0);
      continue;
    }
    Cursor.advance();
    Indices.push_back(static_cast<unsigned>(Index));
    Current = indexedType(Current, Index);
  }
}

bool InstructionParserImpl::isTypeKeyword() {
  if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::LBracket) ||
      Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::Less))
    return true;
  if (!Cursor.at(TokenKind::Identifier))
    return false;
  StringRef Word = Cursor.spelling();
  if (StringSwitch<bool>(Word)
          .Cases({"void", "ptr", "label", "token", "metadata", "half", "bfloat",
                  "float", "double", "x86_fp80", "fp128", "ppc_fp128", "str",
                  "list", "target"},
                 true)
          .Default(false))
    return true;
  if (Word.size() > 1 && (Word.front() == 'i' || Word.front() == 'b'))
    return all_of(Word.drop_front(), [](char C) { return isDigit(C); });
  return false;
}

void InstructionParserImpl::reportInvalidInstructionFlags(uint16_t Flags) {
  uint16_t Invalid = Flags & ~allowedInstructionFlags(OpcodeName);
  if (!Invalid)
    return;
  Context.Host.reportError(
      DiagnosticID::err_invalid_instruction, OpcodeToken,
      {("instruction flag '" + firstInstructionFlagName(Invalid) +
        "' is not valid on '" + OpcodeName + "'")
           .str()});
}

bool InstructionParserImpl::isValueKeyword(StringRef Word) {
  return StringSwitch<bool>(Word)
      .Cases({"null",
              "undef",
              "poison",
              "zeroinitializer",
              "true",
              "false",
              "none",
              "blockaddress",
              "asm",
              "splat",
              "add",
              "sub",
              "xor",
              "trunc",
              "zext",
              "sext",
              "fptrunc",
              "fpext",
              "fptoui",
              "fptosi",
              "uitofp",
              "sitofp",
              "ptrtoint",
              "ptrtoaddr",
              "inttoptr",
              "bitcast",
              "addrspacecast",
              "getelementptr",
              "shufflevector",
              "insertelement",
              "extractelement",
              "dso_local_equivalent",
              "no_cfi",
              "ptrauth"},
             true)
      .Default(false);
}

bool InstructionParserImpl::atCallAttribute() {
  if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::AttrGroup))
    return true;
  if (!Cursor.at(TokenKind::Identifier))
    return false;
  if (Cursor.atKeyword("addrspace") || Cursor.atKeyword("to") ||
      Cursor.atKeyword("unwind") || Cursor.atKeyword("catch") ||
      Cursor.atKeyword("cleanup"))
    return false;
  return !isValueKeyword(Cursor.spelling()) && !isTypeKeyword();
}

void InstructionParserImpl::skipBalancedParen() {
  if (!Cursor.at(TokenKind::LParen))
    return;
  unsigned Depth = 0;
  do {
    if (Cursor.at(TokenKind::LParen))
      ++Depth;
    else if (Cursor.at(TokenKind::RParen))
      --Depth;
    Cursor.advance();
  } while (!Cursor.atEnd() && Depth != 0);
}

void InstructionParserImpl::parseCallAttributes(
    SmallVectorImpl<semir::AttributeId> &Attributes,
    SmallVectorImpl<std::pair<TokenIndex, TokenIndex>> *Ranges) {
  while (!Cursor.atEnd() && atCallAttribute()) {
    TokenIndex Begin = Cursor.getIndex();
    if (Cursor.at(TokenKind::String)) {
      Cursor.advance();
      if (Cursor.consume(TokenKind::Equal) && Cursor.at(TokenKind::String))
        Cursor.advance();
    } else if (Cursor.at(TokenKind::AttrGroup)) {
      Cursor.advance();
    } else {
      StringRef Name = Cursor.spelling();
      Cursor.advance();
      if (Name == "align" && Cursor.at(TokenKind::Integer))
        Cursor.advance();
      skipBalancedParen();
    }
    Context.Host.parseAttributeRange(Begin, Cursor.previousIndex(), Attributes);
    if (Ranges)
      Ranges->push_back({Begin, Cursor.previousIndex()});
  }
}

semir::MetadataId
InstructionParserImpl::parseMetadataValue(TokenCursor &MetadataCursor) {
  semir::Module &Module = Context.Module;
  auto Simple = [&](semir::MetadataKind Kind) {
    semir::Metadata Node;
    Node.Kind = Kind;
    return Module.Metadata.add(Node);
  };
  if (MetadataCursor.at(TokenKind::MetadataName)) {
    std::string Name = MetadataCursor.spelling().str();
    if (Name == "!DIExpression") {
      MetadataCursor.advance();
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::DIExpression;
      if (MetadataCursor.consume(TokenKind::LParen)) {
        while (!MetadataCursor.atEnd() &&
               !MetadataCursor.at(TokenKind::RParen)) {
          if (MetadataCursor.at(TokenKind::Identifier)) {
            unsigned Operation =
                dwarf::getOperationEncoding(MetadataCursor.spelling());
            if (Operation != 0) {
              Node.IntOperands.push_back(Operation);
            } else {
              Context.Host.reportError(DiagnosticID::err_unsupported_construct,
                                       MetadataCursor.getIndex(),
                                       {"DIExpression operand '" +
                                        MetadataCursor.spelling().str() + "'"});
            }
            MetadataCursor.advance();
          } else if (MetadataCursor.at(TokenKind::Integer)) {
            uint64_t Value = 0;
            MetadataCursor.spelling().getAsInteger(0, Value);
            Node.IntOperands.push_back(Value);
            MetadataCursor.advance();
          } else {
            MetadataCursor.advance();
          }
          if (!MetadataCursor.consume(TokenKind::Comma))
            break;
        }
        MetadataCursor.consume(TokenKind::RParen);
      }
      return Module.Metadata.add(Node);
    }
    TokenIndex NameToken = MetadataCursor.getIndex();
    MetadataCursor.advance();
    auto Found = Context.MetadataDefs.find(Name);
    if (Found != Context.MetadataDefs.end())
      return Found->second;
    Context.Host.reportError(DiagnosticID::err_invalid_reference, NameToken,
                             {"undefined metadata '" + Name + "'"});
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Node;
    return Module.Metadata.add(Node);
  }
  if (MetadataCursor.at(TokenKind::Exclaim) &&
      MetadataCursor.peek(1).Kind == TokenKind::String) {
    MetadataCursor.advance();
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::String;
    StringRef Text = MetadataCursor.spelling();
    if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
      Text = Text.drop_front().drop_back();
    Node.Name = Module.Names.add(Text);
    MetadataCursor.advance();
    return Module.Metadata.add(Node);
  }
  if (MetadataCursor.at(TokenKind::Exclaim) &&
      MetadataCursor.peek(1).Kind == TokenKind::LBrace) {
    MetadataCursor.advance(2);
    SmallVector<semir::MetadataId, 4> Operands;
    while (!MetadataCursor.atEnd() && !MetadataCursor.at(TokenKind::RBrace)) {
      Operands.push_back(parseMetadataValue(MetadataCursor));
      if (!MetadataCursor.consume(TokenKind::Comma))
        break;
    }
    MetadataCursor.consume(TokenKind::RBrace);
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Node;
    Node.Operands.append(Operands.begin(), Operands.end());
    return Module.Metadata.add(Node);
  }
  if (MetadataCursor.at(TokenKind::String)) {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::String;
    StringRef Text = MetadataCursor.spelling();
    if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
      Text = Text.drop_front().drop_back();
    Node.Name = Module.Names.add(Text);
    MetadataCursor.advance();
    return Module.Metadata.add(Node);
  }
  if (MetadataCursor.at(TokenKind::GlobalName)) {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Global;
    StringRef Name = MetadataCursor.spelling();
    if (Name.starts_with("@"))
      Name = Name.drop_front();
    Node.Name = Module.Names.add(Name);
    MetadataCursor.advance();
    return Module.Metadata.add(Node);
  }
  if (MetadataCursor.atKeyword("null")) {
    MetadataCursor.advance();
    return Simple(semir::MetadataKind::Null);
  }
  if (MetadataCursor.at(TokenKind::Identifier) &&
      MetadataCursor.spelling().starts_with("i")) {
    unsigned Width = 32;
    MetadataCursor.spelling().drop_front().getAsInteger(10, Width);
    MetadataCursor.advance();
    if (MetadataCursor.at(TokenKind::LocalName)) {
      TokenIndex Location = MetadataCursor.getIndex();
      std::string Name = stripSigil(MetadataCursor.spelling()).str();
      MetadataCursor.advance();
      semir::ValueId Value =
          Context.Host.lookupValue(Name, Location, semir::TypeId());
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Value;
      Node.Data0 = Value.getRawEncoding();
      return Module.Metadata.add(Node);
    }
    if (MetadataCursor.at(TokenKind::GlobalName)) {
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Global;
      StringRef Name = MetadataCursor.spelling();
      if (Name.starts_with("@"))
        Name = Name.drop_front();
      Node.Name = Module.Names.add(Name);
      MetadataCursor.advance();
      return Module.Metadata.add(Node);
    }
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Integer;
    Node.Data0 = Width;
    if (MetadataCursor.at(TokenKind::Integer)) {
      MetadataCursor.spelling().getAsInteger(0, Node.IntValue);
      MetadataCursor.advance();
    }
    return Module.Metadata.add(Node);
  }
  MetadataCursor.advance();
  return Simple(semir::MetadataKind::Null);
}

bool InstructionParserImpl::metadataHasLocalValue(semir::MetadataId Id,
                                                  unsigned Depth) {
  if (!Id.isValid() || Depth > 64)
    return false;
  const semir::Metadata &Node = Context.Module.Metadata.get(Id);
  if (Node.Kind == semir::MetadataKind::Value)
    return true;
  for (semir::MetadataId Operand : Node.Operands)
    if (metadataHasLocalValue(Operand, Depth + 1))
      return true;
  return false;
}

InstructionEmission &
InstructionParserImpl::add(semir::Opcode Kind, semir::TypeId Type,
                           ArrayRef<semir::ValueId> Operands, uint16_t Flags,
                           uint16_t ExtraFlags,
                           std::pair<TokenIndex, TokenIndex> TypeRange) {
  uint16_t EffectiveFastMath = FastMath;
  bool ExplicitFastMath = HasFastMath;
  bool FastMathDefaultsApply =
      Kind == semir::Opcode::FAdd || Kind == semir::Opcode::FSub ||
      Kind == semir::Opcode::FMul || Kind == semir::Opcode::FDiv ||
      Kind == semir::Opcode::FRem || Kind == semir::Opcode::FNeg ||
      Kind == semir::Opcode::FCmp;
  if (!ExplicitFastMath && InheritFastMath && FastMathDefaultsApply) {
    EffectiveFastMath = InheritedFastMath;
    ExplicitFastMath = true;
  }
  if (StrictFp && HasFastMath) {
    Context.Host.reportError(DiagnosticID::err_conflicting_attributes,
                             Context.Tree.getTokenIndex(Node),
                             {"strictfp", "fastmath"});
    EffectiveFastMath = 0;
    ExplicitFastMath = true;
  }
  bool FastMathApplicable =
      allowsFastMath(Kind) &&
      ((Kind != semir::Opcode::Select && Kind != semir::Opcode::Phi) ||
       isFloatingPointType(Context.Module, Type));
  if (HasFastMath && !FastMathApplicable) {
    Context.Host.reportError(
        DiagnosticID::err_invalid_instruction, OpcodeToken,
        {("fast-math flags are not valid on '" + OpcodeName + "'").str()});
    EffectiveFastMath = 0;
    ExplicitFastMath = false;
  }
  if (ExplicitFastMath)
    Flags |= FlagExplicitFastMath;
  Emission = InstructionEmission();
  Emission.Kind = Kind;
  Emission.Type = Type;
  Emission.Block = Block;
  Emission.ParseNode = Node;
  Emission.Location = Context.Tree.getTokenIndex(Node);
  Emission.OpcodeToken = OpcodeToken;
  Emission.ResultName = ResultName;
  Emission.Flags = Flags;
  Emission.FastMathFlags = EffectiveFastMath | ExtraFlags;
  Emission.Operands.append(Operands.begin(), Operands.end());
  Emission.OperandRanges.clear();
  if (PendingRanges.size() >= Operands.size())
    Emission.OperandRanges.append(PendingRanges.begin(),
                                  PendingRanges.begin() + Operands.size());
  else
    Emission.OperandRanges.assign(
        Operands.size(),
        {Context.Tree.getTokenIndex(Node), Context.Tree.getTokenIndex(Node)});
  if (TypeRange.first.isValid())
    Emission.TypeRange = TypeRange;
  else if (!PendingTypeRanges.empty())
    Emission.TypeRange = PendingTypeRanges.front();
  else
    Emission.TypeRange = {Context.Tree.getTokenIndex(Node),
                          Context.Tree.getTokenIndex(Node)};
  PendingRanges.clear();
  PendingTypeRanges.clear();
  HasEmission = true;
  if (Node.isValid()) {
    uint32_t EndToken = Context.Tree.getEndTokenIndex(Node).getRawEncoding();
    uint32_t StartToken = Context.Tree.getTokenIndex(Node).getRawEncoding();
    unsigned GroupDepth = 0;
    for (uint32_t I = StartToken; I + 1 <= EndToken; ++I) {
      TokenKind Kind = Context.Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket) {
        ++GroupDepth;
        continue;
      }
      if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket) {
        if (GroupDepth != 0)
          --GroupDepth;
        continue;
      }
      // Metadata inside an argument list or operand bundle is an operand,
      // not an attachment. Attachments follow the last group.
      if (GroupDepth != 0)
        continue;
      if (!Context.Tokens.getToken(TokenIndex(I)).is(TokenKind::Comma) ||
          !Context.Tokens.getToken(TokenIndex(I + 1))
               .is(TokenKind::MetadataName))
        continue;
      StringRef KindName =
          Context.Tokens.getSpelling(TokenIndex(I + 1)).drop_front();
      TokenIndex ValueStart(I + 2);
      if (ValueStart.getRawEncoding() > EndToken)
        break;
      TokenCursor MetadataCursor(Context.Tokens, ValueStart,
                                 TokenIndex(EndToken));
      semir::MetadataId Metadata = parseMetadataValue(MetadataCursor);
      bool IsNode = false;
      switch (Context.Module.Metadata.get(Metadata).Kind) {
      case semir::MetadataKind::Node:
      case semir::MetadataKind::DistinctNode:
      case semir::MetadataKind::Debug:
      case semir::MetadataKind::DIExpression:
        IsNode = true;
        break;
      default:
        break;
      }
      if (!IsNode) {
        Context.Host.reportError(
            DiagnosticID::err_invalid_instruction, ValueStart,
            {"metadata attachment expects a metadata node"});
        break;
      }
      if (metadataHasLocalValue(Metadata, 0)) {
        Context.Host.reportError(
            DiagnosticID::err_unsupported_construct, ValueStart,
            {"function-local value in metadata attachment"});
        break;
      }
      Emission.Metadata.push_back(
          {Metadata, Context.Module.Names.add(KindName)});
      Emission.MetadataRanges.push_back(
          {TokenIndex(I + 1), MetadataCursor.previousIndex()});
      uint32_t Consumed = MetadataCursor.getIndex().getRawEncoding();
      I = Consumed == 0 ? I : Consumed - 1;
    }
  }
  return Emission;
}

} // namespace pllvm::detail
