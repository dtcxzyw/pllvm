// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/InstructionParser.h"

#include "pllvm/Syntax/Attributes.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>
#include <functional>
#include <string>

namespace pllvm {

namespace {

llvm::StringRef stripSigil(llvm::StringRef name) {
  if (!name.empty() && (name.front() == '%' || name.front() == '@' ||
                        name.front() == '$' || name.front() == '!'))
    return name.drop_front();
  return name;
}

constexpr uint16_t FMFFast = 0x7f;
constexpr uint16_t FMFNoNaNs = 1 << 1;
constexpr uint16_t FMFNoInfs = 1 << 2;
constexpr uint16_t FMFNoSignedZeros = 1 << 3;
constexpr uint16_t FMFAllowReciprocal = 1 << 4;
constexpr uint16_t FMFAllowContract = 1 << 5;
constexpr uint16_t FMFApproxFunc = 1 << 6;
constexpr uint16_t FMFReassoc = 1;

constexpr uint16_t FlagNUW = 1u << 0;
constexpr uint16_t FlagNSW = 1u << 1;
constexpr uint16_t FlagExact = 1u << 2;
constexpr uint16_t FlagInBounds = 1u << 3;
constexpr uint16_t FlagVolatile = 1u << 4;
constexpr uint16_t FlagAtomic = 1u << 5;
constexpr uint16_t FlagInAlloca = 1u << 6;
constexpr uint16_t FlagExplicitFastMath = 1u << 7;
constexpr uint16_t FlagNUSW = 1u << 9;
constexpr uint16_t FlagNNeg = 1u << 10;
constexpr uint16_t FlagDisjoint = 1u << 11;
constexpr uint16_t FlagSameSign = 1u << 12;

class Cursor {
public:
  Cursor(const TokenizedBuffer &tokens, TokenIndex begin, TokenIndex end)
      : Tokens(&tokens), Current(begin), End(end) {}
  bool atEnd() const {
    return Current.getRawEncoding() > End.getRawEncoding() ||
           Tokens->getToken(Current).Kind == TokenKind::Eof;
  }
  const Token &peek(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return Tokens->getToken(TokenIndex(index));
  }
  TokenIndex peekIndex(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return TokenIndex(index);
  }
  llvm::StringRef spelling(size_t offset = 0) const {
    return Tokens->getSpelling(peekIndex(offset));
  }
  bool at(TokenKind kind) const { return peek().Kind == kind; }
  bool atKeyword(llvm::StringRef text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == text;
  }
  bool atKeyword(size_t offset, llvm::StringRef text) const {
    return peek(offset).Kind == TokenKind::Identifier &&
           spelling(offset) == text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t count) {
    for (size_t i = 0; i != count; ++i)
      advance();
  }
  void advanceTo(TokenIndex target) {
    while (!atEnd() && getIndex() < target)
      advance();
  }
  TokenIndex previousIndex() const {
    uint32_t index = getIndex().getRawEncoding();
    return TokenIndex(index == 0 ? 0 : index - 1);
  }
  bool consume(TokenKind kind) {
    if (!at(kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef text) {
    if (!atKeyword(text))
      return false;
    advance();
    return true;
  }
  TokenIndex getIndex() const { return Current; }
  TokenIndex getEnd() const { return End; }
  const TokenizedBuffer &getTokens() const { return *Tokens; }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

bool parseFastMathFlags(Cursor &cursor, uint16_t &flags);
bool parseFastMath(Cursor &cursor, uint16_t &flags);

bool parseFastMathFlags(Cursor &cursor, uint16_t &flags) {
  bool any = false;
  if (cursor.atKeyword("none")) {
    flags = 0;
    cursor.advance();
    return true;
  }
  while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
    if (cursor.atKeyword("fast"))
      flags |= FMFFast;
    else if (cursor.atKeyword("nnan"))
      flags |= FMFNoNaNs;
    else if (cursor.atKeyword("ninf"))
      flags |= FMFNoInfs;
    else if (cursor.atKeyword("nsz"))
      flags |= FMFNoSignedZeros;
    else if (cursor.atKeyword("arcp"))
      flags |= FMFAllowReciprocal;
    else if (cursor.atKeyword("contract"))
      flags |= FMFAllowContract;
    else if (cursor.atKeyword("afn"))
      flags |= FMFApproxFunc;
    else if (cursor.atKeyword("reassoc"))
      flags |= FMFReassoc;
    else {
      cursor.advance();
      continue;
    }
    any = true;
    cursor.advance();
  }
  return any;
}

bool parseFastMath(Cursor &cursor, uint16_t &flags) {
  if (cursor.atKeyword("fastmath") &&
      cursor.peek(1).Kind == TokenKind::LParen) {
    cursor.advance(2);
    bool parsed = parseFastMathFlags(cursor, flags);
    cursor.consume(TokenKind::RParen);
    return parsed;
  }
  bool any = false;
  while (true) {
    uint16_t previous = flags;
    if (cursor.atKeyword("fast"))
      flags |= FMFFast;
    else if (cursor.atKeyword("nnan"))
      flags |= FMFNoNaNs;
    else if (cursor.atKeyword("ninf"))
      flags |= FMFNoInfs;
    else if (cursor.atKeyword("nsz"))
      flags |= FMFNoSignedZeros;
    else if (cursor.atKeyword("arcp"))
      flags |= FMFAllowReciprocal;
    else if (cursor.atKeyword("contract"))
      flags |= FMFAllowContract;
    else if (cursor.atKeyword("afn"))
      flags |= FMFApproxFunc;
    else if (cursor.atKeyword("reassoc"))
      flags |= FMFReassoc;
    else
      break;
    if (previous == flags)
      break;
    any = true;
    cursor.advance();
  }
  return any;
}

uint16_t parseInstructionFlags(Cursor &cursor) {
  uint16_t flags = 0;
  while (true) {
    if (cursor.atKeyword("nuw")) {
      flags |= FlagNUW;
      cursor.advance();
    } else if (cursor.atKeyword("nsw")) {
      flags |= FlagNSW;
      cursor.advance();
    } else if (cursor.atKeyword("exact")) {
      flags |= FlagExact;
      cursor.advance();
    } else if (cursor.atKeyword("inbounds")) {
      flags |= FlagInBounds;
      cursor.advance();
    } else if (cursor.atKeyword("volatile")) {
      flags |= FlagVolatile;
      cursor.advance();
    } else if (cursor.atKeyword("inalloca")) {
      flags |= FlagInAlloca;
      cursor.advance();
    } else if (cursor.atKeyword("atomic")) {
      flags |= FlagAtomic;
      cursor.advance();
    } else if (cursor.atKeyword("nusw")) {
      flags |= FlagNUSW;
      cursor.advance();
    } else if (cursor.atKeyword("nneg")) {
      flags |= FlagNNeg;
      cursor.advance();
    } else if (cursor.atKeyword("disjoint")) {
      flags |= FlagDisjoint;
      cursor.advance();
    } else if (cursor.atKeyword("samesign")) {
      flags |= FlagSameSign;
      cursor.advance();
    } else {
      break;
    }
  }
  return flags;
}

uint16_t parseAtomicOrdering(Cursor &cursor) {
  uint16_t ordering = 7;
  if (cursor.atKeyword("unordered"))
    ordering = 1;
  else if (cursor.atKeyword("monotonic"))
    ordering = 2;
  else if (cursor.atKeyword("acquire"))
    ordering = 4;
  else if (cursor.atKeyword("release"))
    ordering = 5;
  else if (cursor.atKeyword("acq_rel"))
    ordering = 6;
  else if (cursor.atKeyword("seq_cst"))
    ordering = 7;
  else
    return 7;
  cursor.advance();
  return ordering;
}

uint32_t atomicOperation(llvm::StringRef name) {
  return llvm::StringSwitch<uint32_t>(name)
      .Case("xchg", 0)
      .Case("add", 1)
      .Case("sub", 2)
      .Case("and", 3)
      .Case("nand", 4)
      .Case("or", 5)
      .Case("xor", 6)
      .Case("max", 7)
      .Case("min", 8)
      .Case("umax", 9)
      .Case("umin", 10)
      .Case("fadd", 11)
      .Case("fsub", 12)
      .Case("fmax", 13)
      .Case("fmin", 14)
      .Case("fmaximum", 15)
      .Case("fminimum", 16)
      .Case("fmaxnum", 19)
      .Case("fminnum", 20)
      .Case("uinc_wrap", 21)
      .Case("udec_wrap", 22)
      .Default(0);
}

} // namespace

static bool expect(Cursor &cursor, TokenKind kind, llvm::StringRef what) {
  (void)what;
  if (cursor.consume(kind))
    return true;
  return false;
}

static std::string parseString(Cursor &cursor) {
  if (!cursor.at(TokenKind::String) && !cursor.at(TokenKind::CString))
    return {};
  llvm::StringRef spelling = cursor.spelling();
  cursor.advance();
  if (spelling.size() >= 2 &&
      ((spelling.front() == '"' && spelling.back() == '"') ||
       (spelling.front() == '\'' && spelling.back() == '\'')))
    spelling = spelling.slice(1, spelling.size() - 1);
  std::string result;
  for (size_t i = 0; i != spelling.size(); ++i) {
    char c = spelling[i];
    if (c != '\\' || i + 1 == spelling.size()) {
      result.push_back(c);
      continue;
    }
    char escape = spelling[++i];
    switch (escape) {
    case 'n':
      result.push_back('\n');
      break;
    case 'r':
      result.push_back('\r');
      break;
    case 't':
      result.push_back('\t');
      break;
    case '0':
      result.push_back('\0');
      break;
    default:
      result.push_back(escape);
      break;
    }
  }
  return result;
}

static semir::ValueId makeConstantValue(semir::Module &module,
                                        semir::TypeId type,
                                        semir::ConstantId constant) {
  return module.Values.add(semir::ValueKind::Constant, type,
                           constant.getRawEncoding());
}

static unsigned getPredicate(llvm::StringRef name) {
  if (name == "eq")
    return 0;
  if (name == "ne")
    return 1;
  if (name == "ugt")
    return 2;
  if (name == "uge")
    return 3;
  if (name == "ult")
    return 4;
  if (name == "ule")
    return 5;
  if (name == "sgt")
    return 6;
  if (name == "sge")
    return 7;
  if (name == "slt")
    return 8;
  if (name == "sle")
    return 9;
  if (name == "false")
    return 10;
  if (name == "oeq")
    return 11;
  if (name == "ogt")
    return 12;
  if (name == "oge")
    return 13;
  if (name == "olt")
    return 14;
  if (name == "ole")
    return 15;
  if (name == "one")
    return 16;
  if (name == "ord")
    return 17;
  if (name == "ueq")
    return 18;
  if (name == "une")
    return 23;
  if (name == "uno")
    return 24;
  if (name == "true")
    return 25;
  return 0;
}

void InstructionParser::parse(NodeId node, semir::BlockId block) {
  Cursor cursor(Context.Tokens, Context.Tree.getTokenIndex(node),
                Context.Tree.getEndTokenIndex(node));
  auto parseSyncScope = [&](Cursor &cursor) -> uint32_t {
    if (!cursor.atKeyword("syncscope"))
      return semir::NameId::Invalid;
    cursor.advance();
    if (!cursor.consume(TokenKind::LParen))
      return semir::NameId::Invalid;
    std::string name;
    if (cursor.at(TokenKind::String))
      name = parseString(cursor);
    else
      cursor.advance();
    cursor.consume(TokenKind::RParen);
    if (name.empty())
      return semir::NameId::Invalid;
    return Context.Module.Names.add(name).getRawEncoding();
  };

  llvm::SmallVector<NodeId, 0> typeNodes;
  for (NodeId child : Context.Tree.children(node))
    if (Context.Tree.getNodeKind(child) == NodeKind::Type)
      typeNodes.push_back(child);
  size_t typeNodeIndex = 0;
  auto parseInstructionType = [&](Cursor &cursor) -> semir::TypeId {
    while (typeNodeIndex < typeNodes.size() &&
           Context.Tree.getEndTokenIndex(typeNodes[typeNodeIndex])
                   .getRawEncoding() < cursor.getIndex().getRawEncoding())
      ++typeNodeIndex;
    if (typeNodeIndex < typeNodes.size() &&
        Context.Tree.getTokenIndex(typeNodes[typeNodeIndex]) ==
            cursor.getIndex()) {
      NodeId typeNode = typeNodes[typeNodeIndex++];
      Cursor typeCursor(Context.Tokens, Context.Tree.getTokenIndex(typeNode),
                        Context.Tree.getEndTokenIndex(typeNode));
      TokenIndex next;
      semir::TypeId type = Context.Host.parseTypeRange(
          typeCursor.getIndex(), typeCursor.getEnd(), next);
      cursor.advanceTo(next);
      return type;
    }
    TokenIndex next;
    semir::TypeId type =
        Context.Host.parseTypeRange(cursor.getIndex(), cursor.getEnd(), next);
    cursor.advanceTo(next);
    return type;
  };
  llvm::SmallVector<NodeId, 0> operandNodes;
  for (NodeId child : Context.Tree.children(node)) {
    if (Context.Tree.getNodeKind(child) != NodeKind::OperandList)
      continue;
    for (NodeId operand : Context.Tree.children(child))
      operandNodes.push_back(operand);
  }
  llvm::DenseSet<uint32_t> usedOperands;
  auto findOperand = [&](TokenIndex index) -> NodeId {
    for (NodeId operand : operandNodes) {
      if (usedOperands.contains(operand.getRawEncoding()))
        continue;
      TokenIndex begin = Context.Tree.getTokenIndex(operand);
      TokenIndex finish = Context.Tree.getEndTokenIndex(operand);
      if (index.getRawEncoding() < begin.getRawEncoding() ||
          index.getRawEncoding() > finish.getRawEncoding())
        continue;
      usedOperands.insert(operand.getRawEncoding());
      return operand;
    }
    return NodeId();
  };
  auto parseInstructionValue = [&](semir::TypeId type,
                                   Cursor &cursor) -> semir::ValueId {
    NodeId operand = findOperand(cursor.getIndex());
    if (operand.isValid()) {
      Cursor valueCursor(Context.Tokens, Context.Tree.getTokenIndex(operand),
                         Context.Tree.getEndTokenIndex(operand));
      if (valueCursor.atKeyword("label"))
        valueCursor.advance();
      TokenIndex next;
      semir::ValueId value = Context.Host.parseValueRange(
          type, valueCursor.getIndex(), valueCursor.getEnd(), next);
      cursor.advanceTo(TokenIndex(
          Context.Tree.getEndTokenIndex(operand).getRawEncoding() + 1));
      return value;
    }
    TokenIndex next;
    semir::ValueId value = Context.Host.parseValueRange(type, cursor.getIndex(),
                                                        cursor.getEnd(), next);
    cursor.advanceTo(next);
    return value;
  };
  auto parseInstructionTypedValue =
      [&](Cursor &cursor) -> std::pair<semir::TypeId, semir::ValueId> {
    semir::TypeId type = parseInstructionType(cursor);
    semir::ValueId value = parseInstructionValue(type, cursor);
    return {type, value};
  };
  auto parseInstructionConstant = [&](semir::TypeId type,
                                      Cursor &cursor) -> semir::ConstantId {
    NodeId operand = findOperand(cursor.getIndex());
    if (operand.isValid()) {
      for (NodeId child : Context.Tree.children(operand)) {
        if (Context.Tree.getNodeKind(child) != NodeKind::Constant)
          continue;
        Cursor constantCursor(Context.Tokens, Context.Tree.getTokenIndex(child),
                              Context.Tree.getEndTokenIndex(child));
        TokenIndex next;
        semir::ConstantId constant = Context.Host.parseConstantRange(
            type, constantCursor.getIndex(), constantCursor.getEnd(), next);
        cursor.advanceTo(TokenIndex(
            Context.Tree.getEndTokenIndex(operand).getRawEncoding() + 1));
        return constant;
      }
    }
    TokenIndex next;
    semir::ConstantId constant = Context.Host.parseConstantRange(
        type, cursor.getIndex(), cursor.getEnd(), next);
    cursor.advanceTo(next);
    return constant;
  };
  NodeId attributeListNode;
  for (NodeId child : Context.Tree.children(node))
    if (Context.Tree.getNodeKind(child) == NodeKind::AttributeList)
      attributeListNode = child;
  auto parseInstructionAttributes =
      [&](Cursor &cursor, llvm::SmallVectorImpl<semir::AttributeId> &attributes,
          bool stopAtBrace) {
        (void)stopAtBrace;
        if (attributeListNode.isValid()) {
          Cursor attributeCursor(
              Context.Tokens, Context.Tree.getTokenIndex(attributeListNode),
              Context.Tree.getEndTokenIndex(attributeListNode));
          Context.Host.parseAttributeRange(
              attributeCursor.getIndex(), attributeCursor.getEnd(), attributes);
          cursor.advanceTo(
              TokenIndex(Context.Tree.getEndTokenIndex(attributeListNode)
                             .getRawEncoding() +
                         1));
          return;
        }
        Context.Host.parseAttributeRange(cursor.getIndex(), cursor.getEnd(),
                                         attributes);
      };

  // Attributes before an instruction are conditional-compilation or metadata
  // annotations; they are handled by the meta layer, not by Sema.
  while (cursor.at(TokenKind::Hash) &&
         cursor.peek(1).Kind == TokenKind::LBracket) {
    cursor.advance(2);
    unsigned depth = 1;
    while (!cursor.atEnd() && depth != 0) {
      if (cursor.at(TokenKind::LBracket))
        ++depth;
      else if (cursor.at(TokenKind::RBracket))
        --depth;
      cursor.advance();
    }
  }

  std::string resultName;
  if (cursor.at(TokenKind::LocalName) &&
      cursor.peek(1).Kind == TokenKind::Equal) {
    resultName = stripSigil(cursor.spelling());
    cursor.advance(2);
  }

  if (cursor.atKeyword("tail") || cursor.atKeyword("musttail") ||
      cursor.atKeyword("notail"))
    cursor.advance();

  uint16_t fastMath = 0;
  bool hasFastMath = parseFastMath(cursor, fastMath);
  bool strictFP = false;
  for (semir::AttributeId id : Context.Function.Attributes)
    if (Context.Module.Names.get(Context.Module.Attributes.get(id).Name) ==
        "strictfp")
      strictFP = true;
  bool inheritFastMath = Context.Function.HasFastMathDefaults ||
                         Context.FileFastMathSeen || strictFP;
  uint16_t inheritedFastMath = strictFP ? 0
                               : Context.Function.HasFastMathDefaults
                                   ? Context.Function.FastMathFlags
                                   : Context.FileFastMathFlags;

  if (cursor.atEnd()) {
    Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                             Context.Tree.getTokenIndex(node),
                             {"missing opcode"});
    return;
  }
  std::string opcodeName = cursor.spelling().str();
  cursor.advance();

  std::function<semir::MetadataId(Cursor &)> parseMetadataValue;
  parseMetadataValue = [&](Cursor &metadataCursor) -> semir::MetadataId {
    semir::Module &module = Context.Module;
    auto simple = [&](semir::MetadataKind kind) {
      semir::Metadata node;
      node.Kind = kind;
      return module.Metadata.add(node);
    };
    if (metadataCursor.at(TokenKind::MetadataName)) {
      std::string name = metadataCursor.spelling().str();
      metadataCursor.advance();
      auto found = Context.MetadataDefs.find(name);
      if (found != Context.MetadataDefs.end())
        return found->second;
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Node;
      return module.Metadata.add(node);
    }
    if (metadataCursor.at(TokenKind::Exclaim) &&
        metadataCursor.peek(1).Kind == TokenKind::LBrace) {
      metadataCursor.advance(2);
      llvm::SmallVector<semir::MetadataId, 0> operands;
      while (!metadataCursor.atEnd() && !metadataCursor.at(TokenKind::RBrace)) {
        operands.push_back(parseMetadataValue(metadataCursor));
        if (!metadataCursor.consume(TokenKind::Comma))
          break;
      }
      metadataCursor.consume(TokenKind::RBrace);
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Node;
      node.Operands.append(operands.begin(), operands.end());
      return module.Metadata.add(node);
    }
    if (metadataCursor.at(TokenKind::String)) {
      semir::Metadata node;
      node.Kind = semir::MetadataKind::String;
      llvm::StringRef text = metadataCursor.spelling();
      if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
        text = text.drop_front().drop_back();
      node.Name = module.Names.add(text);
      metadataCursor.advance();
      return module.Metadata.add(node);
    }
    if (metadataCursor.at(TokenKind::GlobalName)) {
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Global;
      llvm::StringRef name = metadataCursor.spelling();
      if (name.starts_with("@"))
        name = name.drop_front();
      node.Name = module.Names.add(name);
      metadataCursor.advance();
      return module.Metadata.add(node);
    }
    if (metadataCursor.atKeyword("null")) {
      metadataCursor.advance();
      return simple(semir::MetadataKind::Null);
    }
    if (metadataCursor.at(TokenKind::Identifier) &&
        metadataCursor.spelling().starts_with("i")) {
      unsigned width = 32;
      metadataCursor.spelling().drop_front().getAsInteger(10, width);
      metadataCursor.advance();
      if (metadataCursor.at(TokenKind::LocalName)) {
        TokenIndex location = metadataCursor.getIndex();
        std::string name = stripSigil(metadataCursor.spelling()).str();
        metadataCursor.advance();
        semir::ValueId value =
            Context.Host.lookupValue(name, location, semir::TypeId());
        semir::Metadata node;
        node.Kind = semir::MetadataKind::Value;
        node.Data0 = value.getRawEncoding();
        return module.Metadata.add(node);
      }
      if (metadataCursor.at(TokenKind::GlobalName)) {
        semir::Metadata node;
        node.Kind = semir::MetadataKind::Global;
        llvm::StringRef name = metadataCursor.spelling();
        if (name.starts_with("@"))
          name = name.drop_front();
        node.Name = module.Names.add(name);
        metadataCursor.advance();
        return module.Metadata.add(node);
      }
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Integer;
      node.Data0 = width;
      if (metadataCursor.at(TokenKind::Integer)) {
        metadataCursor.spelling().getAsInteger(0, node.IntValue);
        metadataCursor.advance();
      }
      return module.Metadata.add(node);
    }
    metadataCursor.advance();
    return simple(semir::MetadataKind::Null);
  };

  std::function<bool(semir::MetadataId, unsigned)> metadataHasLocalValue;
  metadataHasLocalValue = [&](semir::MetadataId id, unsigned depth) -> bool {
    if (!id.isValid() || depth > 64)
      return false;
    const semir::Metadata &node = Context.Module.Metadata.get(id);
    if (node.Kind == semir::MetadataKind::Value)
      return true;
    for (semir::MetadataId operand : node.Operands)
      if (metadataHasLocalValue(operand, depth + 1))
        return true;
    return false;
  };

  auto add = [&](semir::Opcode kind, semir::TypeId type,
                 llvm::ArrayRef<semir::ValueId> operands, uint16_t flags = 0,
                 uint16_t extraFlags = 0) {
    uint16_t effectiveFastMath = fastMath;
    bool explicitFastMath = hasFastMath;
    if (!explicitFastMath && inheritFastMath) {
      effectiveFastMath = inheritedFastMath;
      explicitFastMath = true;
    }
    if (strictFP && hasFastMath) {
      Context.Host.reportError(DiagnosticID::err_conflicting_attributes,
                               Context.Tree.getTokenIndex(node),
                               {"strictfp", "fastmath"});
      effectiveFastMath = 0;
      explicitFastMath = true;
    }
    if (explicitFastMath)
      flags |= FlagExplicitFastMath;
    semir::InstId inst =
        Context.Module.Insts.add(kind, type, operands, node, flags);
    Context.Module.Insts.getExtra(inst).FastMathFlags =
        effectiveFastMath | extraFlags;
    if (node.isValid()) {
      uint32_t endToken = Context.Tree.getEndTokenIndex(node).getRawEncoding();
      for (uint32_t i = cursor.getIndex().getRawEncoding(); i + 1 <= endToken;
           ++i) {
        if (!Context.Tokens.getToken(TokenIndex(i)).is(TokenKind::Comma) ||
            !Context.Tokens.getToken(TokenIndex(i + 1))
                 .is(TokenKind::MetadataName))
          continue;
        llvm::StringRef kindName =
            Context.Tokens.getSpelling(TokenIndex(i + 1)).drop_front();
        TokenIndex valueStart(i + 2);
        if (valueStart.getRawEncoding() > endToken)
          break;
        Cursor metadataCursor(Context.Tokens, valueStart, TokenIndex(endToken));
        semir::MetadataId metadata = parseMetadataValue(metadataCursor);
        if (metadataHasLocalValue(metadata, 0)) {
          Context.Host.reportError(
              DiagnosticID::err_unsupported_construct, valueStart,
              {"function-local value in metadata attachment"});
          break;
        }
        Context.Module.Insts.addMetadataAttachment(
            inst, {metadata, Context.Module.Names.add(kindName)});
        uint32_t consumed = metadataCursor.getIndex().getRawEncoding();
        i = consumed == 0 ? i : consumed - 1;
      }
    }
    if (node.isValid()) {
      SourceLocation sourceLocation =
          Context.Tokens.getLocation(Context.Tree.getTokenIndex(node));
      LineCol lineCol = Context.SourceManagerRef.getLineCol(sourceLocation);
      Context.Module.InstDebugLocs.resize(Context.Module.Insts.size());
      Context.Module.InstDebugLocs[inst.getRawEncoding()] = {lineCol.line,
                                                             lineCol.column};
    }
    Context.Module.Blocks.addInstruction(block, inst);
    if (type.isValid() &&
        Context.Module.Types.get(type).Kind != semir::TypeKind::Void) {
      semir::ValueId value = Context.Module.Values.add(
          semir::ValueKind::Instruction, type, inst.getRawEncoding());
      if (!resultName.empty())
        Context.NamedValues[resultName] = value;
      return std::make_pair(inst, value);
    }
    if (!resultName.empty() &&
        Context.Module.Types.get(type).Kind == semir::TypeKind::Void)
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               Context.Tree.getTokenIndex(node),
                               {"a void instruction cannot produce a value"});
    return std::make_pair(inst, semir::ValueId());
  };

  if (opcodeName == "ret") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    if (!cursor.atKeyword("void")) {
      operands.push_back(parseInstructionTypedValue(cursor).second);
    } else {
      cursor.advance();
    }
    add(semir::Opcode::Ret, Context.Module.VoidType, operands);
    return;
  }
  if (opcodeName == "br") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    bool conditional = false;
    if (cursor.atKeyword("label")) {
      cursor.advance();
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
    } else {
      conditional = true;
      semir::TypeId conditionType = parseInstructionType(cursor);
      operands.push_back(parseInstructionValue(conditionType, cursor));
      cursor.consume(TokenKind::Comma);
      cursor.consumeKeyword("label");
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
      cursor.consume(TokenKind::Comma);
      cursor.consumeKeyword("label");
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
    }
    auto [inst, value] =
        add(semir::Opcode::Br, Context.Module.VoidType, operands);
    Context.Module.Insts.getExtra(inst).Extra0 = conditional ? 1 : 0;
    (void)value;
    return;
  }
  if (opcodeName == "switch") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    semir::TypeId conditionType = parseInstructionType(cursor);
    operands.push_back(parseInstructionValue(conditionType, cursor));
    cursor.consume(TokenKind::Comma);
    cursor.consumeKeyword("label");
    operands.push_back(parseInstructionValue(Context.Module.LabelType, cursor));
    uint32_t caseCount = 0;
    if (cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        semir::TypeId caseType = parseInstructionType(cursor);
        operands.push_back(parseInstructionValue(caseType, cursor));
        cursor.consume(TokenKind::Comma);
        cursor.consumeKeyword("label");
        operands.push_back(
            parseInstructionValue(Context.Module.LabelType, cursor));
        ++caseCount;
      }
      cursor.consume(TokenKind::RBracket);
    }
    auto [inst, value] =
        add(semir::Opcode::Switch, Context.Module.VoidType, operands);
    Context.Module.Insts.getExtra(inst).Extra0 = caseCount;
    (void)value;
    return;
  }
  if (opcodeName == "unreachable") {
    add(semir::Opcode::Unreachable, Context.Module.VoidType, {});
    return;
  }
  if (opcodeName == "indirectbr") {
    semir::TypeId pointerType = parseInstructionType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    operands.push_back(parseInstructionValue(pointerType, cursor));
    if (cursor.consume(TokenKind::Comma) &&
        cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        if (cursor.atKeyword("label"))
          cursor.advance();
        operands.push_back(
            parseInstructionValue(Context.Module.LabelType, cursor));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
    }
    add(semir::Opcode::IndirectBr, Context.Module.VoidType, operands);
    return;
  }
  if (opcodeName == "va_arg") {
    semir::TypeId pointerType = parseInstructionType(cursor);
    semir::ValueId pointer = parseInstructionValue(pointerType, cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId resultType = parseInstructionType(cursor);
    add(semir::Opcode::VAArg, resultType, {pointer});
    return;
  }
  if (opcodeName == "catchswitch") {
    cursor.consumeKeyword("within");
    bool hasParent = !cursor.atKeyword("none");
    semir::ValueId parent;
    if (hasParent)
      parent = parseInstructionValue(Context.Module.TokenType, cursor);
    else
      cursor.advance();
    llvm::SmallVector<semir::ValueId, 0> operands;
    if (hasParent)
      operands.push_back(parent);
    unsigned handlers = 0;
    if (cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        if (cursor.atKeyword("label"))
          cursor.advance();
        operands.push_back(
            parseInstructionValue(Context.Module.LabelType, cursor));
        ++handlers;
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
    }
    cursor.consumeKeyword("unwind");
    bool hasUnwind = cursor.consumeKeyword("label");
    if (!hasUnwind) {
      cursor.consumeKeyword("to");
      cursor.consumeKeyword("caller");
    }
    if (hasUnwind)
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
    auto added =
        add(semir::Opcode::CatchSwitch, Context.Module.TokenType, operands);
    semir::InstExtra &extra = Context.Module.Insts.getExtra(added.first);
    extra.Extra0 = hasParent ? 1 : 0;
    extra.Extra1 = handlers;
    extra.Extra2 = hasUnwind ? 1 : 0;
    return;
  }
  if (opcodeName == "catchpad" || opcodeName == "cleanuppad") {
    cursor.consumeKeyword("within");
    bool hasParent = !cursor.atKeyword("none");
    semir::ValueId parent;
    if (hasParent)
      parent = parseInstructionValue(Context.Module.TokenType, cursor);
    else
      cursor.advance();
    llvm::SmallVector<semir::ValueId, 0> operands;
    if (hasParent)
      operands.push_back(parent);
    if (cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        auto argument = parseInstructionTypedValue(cursor);
        operands.push_back(argument.second);
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
    }
    auto added = add(opcodeName == "catchpad" ? semir::Opcode::CatchPad
                                              : semir::Opcode::CleanupPad,
                     Context.Module.TokenType, operands);
    Context.Module.Insts.getExtra(added.first).Extra0 = hasParent ? 1 : 0;
    return;
  }
  if (opcodeName == "catchret") {
    cursor.consumeKeyword("from");
    semir::ValueId pad =
        parseInstructionValue(Context.Module.TokenType, cursor);
    cursor.consumeKeyword("to");
    cursor.consumeKeyword("label");
    semir::ValueId destination =
        parseInstructionValue(Context.Module.LabelType, cursor);
    add(semir::Opcode::CatchRet, Context.Module.VoidType, {pad, destination});
    return;
  }
  if (opcodeName == "cleanupret") {
    cursor.consumeKeyword("from");
    semir::ValueId pad =
        parseInstructionValue(Context.Module.TokenType, cursor);
    cursor.consumeKeyword("unwind");
    bool hasUnwind = cursor.consumeKeyword("label");
    if (!hasUnwind) {
      if (cursor.consumeKeyword("to"))
        cursor.consumeKeyword("caller");
    }
    llvm::SmallVector<semir::ValueId, 0> operands = {pad};
    if (hasUnwind)
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
    auto added =
        add(semir::Opcode::CleanupRet, Context.Module.VoidType, operands);
    Context.Module.Insts.getExtra(added.first).Extra0 = hasUnwind ? 1 : 0;
    return;
  }

  if (opcodeName == "resume") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    operands.push_back(parseInstructionTypedValue(cursor).second);
    add(semir::Opcode::Resume, Context.Module.VoidType, operands);
    return;
  }
  if (opcodeName == "landingpad") {
    semir::TypeId type = parseInstructionType(cursor);
    bool cleanup = false;
    if (cursor.atKeyword("cleanup")) {
      cleanup = true;
      cursor.advance();
    }
    auto added = add(semir::Opcode::LandingPad, type, {});
    Context.Module.Insts.getExtra(added.first).Extra0 = cleanup ? 1 : 0;
    return;
  }
  if (opcodeName == "icmp" || opcodeName == "fcmp") {
    uint16_t flags = parseInstructionFlags(cursor);
    std::string predicateName = cursor.spelling().str();
    cursor.advance();
    if (opcodeName == "fcmp") {
      uint16_t inlineFlags = 0;
      if (parseFastMath(cursor, inlineFlags)) {
        fastMath |= inlineFlags;
        hasFastMath = true;
      }
    }
    semir::TypeId operandType = parseInstructionType(cursor);
    semir::ValueId lhs = parseInstructionValue(operandType, cursor);
    cursor.consume(TokenKind::Comma);
    semir::ValueId rhs = parseInstructionValue(operandType, cursor);
    semir::TypeId resultType = Context.Module.Types.addInteger(1);
    auto [inst, value] =
        add(opcodeName == "icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
            resultType, {lhs, rhs}, flags);
    Context.Module.Insts.getExtra(inst).Predicate =
        static_cast<uint16_t>(getPredicate(predicateName));
    (void)value;
    return;
  }

  if (opcodeName == "alloca") {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId allocatedType = parseInstructionType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    uint32_t extraAlignment = 0;
    if (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("align")) {
        cursor.advance();
        uint64_t alignment = 0;
        cursor.spelling().getAsInteger(10, alignment);
        extraAlignment = static_cast<uint32_t>(alignment);
        cursor.advance();
      } else if (cursor.atKeyword("addrspace")) {
        cursor.advance();
        expect(cursor, TokenKind::LParen, "(");
        cursor.advance();
        expect(cursor, TokenKind::RParen, ")");
      } else {
        auto typed = parseInstructionTypedValue(cursor);
        operands.push_back(typed.second);
      }
    }
    semir::TypeId pointer = Context.Module.Types.addPointer(allocatedType, 0);
    auto [inst, value] = add(semir::Opcode::Alloca, pointer, operands, flags);
    Context.Module.Insts.getExtra(inst).Extra0 = allocatedType.getRawEncoding();
    Context.Module.Insts.getExtra(inst).Alignment = extraAlignment;
    (void)value;
    return;
  }
  if (opcodeName == "fence") {
    uint32_t scope = parseSyncScope(cursor);
    uint16_t ordering = parseAtomicOrdering(cursor);
    auto added = add(semir::Opcode::Fence, Context.Module.VoidType, {});
    Context.Module.Insts.getExtra(added.first).Predicate = ordering;
    Context.Module.Insts.getExtra(added.first).Extra1 = scope;
    return;
  }
  if (opcodeName == "atomicrmw") {
    uint16_t flags = parseInstructionFlags(cursor);
    uint32_t operation = atomicOperation(cursor.spelling());
    cursor.advance();
    semir::TypeId pointerType = parseInstructionType(cursor);
    semir::ValueId pointer = parseInstructionValue(pointerType, cursor);
    cursor.consume(TokenKind::Comma);
    auto value = parseInstructionTypedValue(cursor);
    uint32_t scope = parseSyncScope(cursor);
    uint16_t ordering = parseAtomicOrdering(cursor);
    uint32_t alignment = 0;
    if (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("align")) {
        cursor.advance();
        uint64_t parsed = 0;
        cursor.spelling().getAsInteger(10, parsed);
        alignment = static_cast<uint32_t>(parsed);
        cursor.advance();
      }
    }
    auto added = add(semir::Opcode::AtomicRMW, value.first,
                     {pointer, value.second}, flags);
    semir::InstExtra &extra = Context.Module.Insts.getExtra(added.first);
    extra.Extra0 = operation;
    extra.Predicate = ordering;
    extra.Extra1 = scope;
    extra.Alignment = alignment;
    return;
  }
  if (opcodeName == "cmpxchg") {
    uint16_t flags = parseInstructionFlags(cursor);
    bool weak = false;
    if (cursor.atKeyword("weak")) {
      weak = true;
      cursor.advance();
    }
    semir::TypeId pointerType = parseInstructionType(cursor);
    semir::ValueId pointer = parseInstructionValue(pointerType, cursor);
    cursor.consume(TokenKind::Comma);
    auto compare = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto replacement = parseInstructionTypedValue(cursor);
    uint32_t scope = parseSyncScope(cursor);
    uint16_t success = parseAtomicOrdering(cursor);
    uint16_t failure = success;
    if (cursor.atKeyword("acquire") || cursor.atKeyword("monotonic") ||
        cursor.atKeyword("seq_cst") || cursor.atKeyword("unordered") ||
        cursor.atKeyword("release") || cursor.atKeyword("acq_rel"))
      failure = parseAtomicOrdering(cursor);
    uint32_t alignment = 0;
    if (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("align")) {
        cursor.advance();
        uint64_t parsed = 0;
        cursor.spelling().getAsInteger(10, parsed);
        alignment = static_cast<uint32_t>(parsed);
        cursor.advance();
      }
    }
    semir::TypeId resultType = Context.Module.Types.addStruct(
        {compare.first, Context.Module.Types.addInteger(1)}, false,
        semir::NameId());
    if (weak)
      flags |= 1 << 9;
    auto added = add(semir::Opcode::CmpXchg, resultType,
                     {pointer, compare.second, replacement.second}, flags);
    semir::InstExtra &extra = Context.Module.Insts.getExtra(added.first);
    extra.Predicate = success;
    extra.Extra0 = failure;
    extra.Extra1 = weak ? 1 : 0;
    extra.Extra2 = scope;
    extra.Alignment = alignment;
    return;
  }

  if (opcodeName == "load") {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId resultType = parseInstructionType(cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId pointerType = parseInstructionType(cursor);
    semir::ValueId pointer = parseInstructionValue(pointerType, cursor);
    uint32_t scope = semir::NameId::Invalid;
    uint16_t ordering = 7;
    if (flags & FlagAtomic) {
      scope = parseSyncScope(cursor);
      ordering = parseAtomicOrdering(cursor);
    }
    uint32_t alignment = 0;
    while (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("align")) {
        cursor.advance();
        uint64_t value = 0;
        cursor.spelling().getAsInteger(10, value);
        alignment = static_cast<uint32_t>(value);
        cursor.advance();
      } else if (cursor.atKeyword("!dbg")) {
        cursor.advance(2);
      } else {
        break;
      }
    }
    auto [inst, value] = add(semir::Opcode::Load, resultType, {pointer}, flags);
    Context.Module.Insts.getExtra(inst).Alignment = alignment;
    Context.Module.Insts.getExtra(inst).Predicate = ordering;
    Context.Module.Insts.getExtra(inst).Extra1 = scope;
    (void)value;
    return;
  }
  if (opcodeName == "store") {
    uint16_t flags = parseInstructionFlags(cursor);
    auto typed = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId pointerType = parseInstructionType(cursor);
    semir::ValueId pointer = parseInstructionValue(pointerType, cursor);
    uint32_t scope = semir::NameId::Invalid;
    uint16_t ordering = 7;
    if (flags & FlagAtomic) {
      scope = parseSyncScope(cursor);
      ordering = parseAtomicOrdering(cursor);
    }
    uint32_t alignment = 0;
    while (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("align")) {
        cursor.advance();
        uint64_t value = 0;
        cursor.spelling().getAsInteger(10, value);
        alignment = static_cast<uint32_t>(value);
        cursor.advance();
      } else if (cursor.atKeyword("!dbg")) {
        cursor.advance(2);
      } else {
        break;
      }
    }
    auto [inst, value] = add(semir::Opcode::Store, Context.Module.VoidType,
                             {typed.second, pointer}, flags);
    Context.Module.Insts.getExtra(inst).Alignment = alignment;
    Context.Module.Insts.getExtra(inst).Predicate = ordering;
    Context.Module.Insts.getExtra(inst).Extra1 = scope;
    (void)value;
    return;
  }
  if (opcodeName == "getelementptr") {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId sourceType = parseInstructionType(cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId pointerType = parseInstructionType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    operands.push_back(parseInstructionValue(pointerType, cursor));
    while (cursor.consume(TokenKind::Comma)) {
      semir::TypeId indexType = parseInstructionType(cursor);
      operands.push_back(parseInstructionValue(indexType, cursor));
    }
    semir::TypeId resultType = Context.Module.Types.addPointer(sourceType, 0);
    auto [inst, value] =
        add(semir::Opcode::GetElementPtr, resultType, operands, flags);
    Context.Module.Insts.getExtra(inst).Extra0 = sourceType.getRawEncoding();
    (void)value;
    return;
  }

  if (opcodeName == "phi") {
    semir::TypeId type = parseInstructionType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    while (cursor.consume(TokenKind::LBracket)) {
      semir::ValueId incoming = parseInstructionValue(type, cursor);
      cursor.consume(TokenKind::Comma);
      semir::ValueId blockValue =
          parseInstructionValue(Context.Module.LabelType, cursor);
      expect(cursor, TokenKind::RBracket, "]");
      operands.push_back(incoming);
      operands.push_back(blockValue);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    add(semir::Opcode::Phi, type, operands);
    return;
  }
  if (opcodeName == "select") {
    semir::TypeId conditionType = parseInstructionType(cursor);
    semir::ValueId condition = parseInstructionValue(conditionType, cursor);
    cursor.consume(TokenKind::Comma);
    auto trueValue = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto falseValue = parseInstructionTypedValue(cursor);
    add(semir::Opcode::Select, trueValue.first,
        {condition, trueValue.second, falseValue.second});
    return;
  }
  if (opcodeName == "call" || opcodeName == "invoke" ||
      opcodeName == "callbr") {
    uint16_t callingConv = 0;
    while (!cursor.atEnd()) {
      llvm::StringRef convention = cursor.spelling();
      if (convention == "cc") {
        cursor.advance();
        uint64_t value = 0;
        cursor.spelling().getAsInteger(10, value);
        callingConv = static_cast<uint16_t>(value);
        cursor.advance();
        continue;
      }
      auto named = llvm::StringSwitch<std::optional<unsigned>>(convention)
                       .Case("ccc", 0)
                       .Case("fastcc", 8)
                       .Case("coldcc", 9)
                       .Case("ghccc", 10)
                       .Case("anyregcc", 13)
                       .Case("preserve_mostcc", 14)
                       .Case("preserve_allcc", 15)
                       .Case("swiftcc", 16)
                       .Case("cxx_fast_tlscc", 17)
                       .Case("tailcc", 18)
                       .Case("cfguard_checkcc", 19)
                       .Case("swifttailcc", 20)
                       .Case("preserve_nonecc", 21)
                       .Case("x86_stdcallcc", 64)
                       .Case("x86_fastcallcc", 65)
                       .Case("arm_apcscc", 66)
                       .Case("arm_aapcscc", 67)
                       .Case("arm_aapcs_vfpcc", 68)
                       .Case("msp430_intrcc", 69)
                       .Case("x86_thiscallcc", 70)
                       .Case("ptx_kernelcc", 71)
                       .Case("ptx_devicecc", 72)
                       .Case("spir_funccc", 75)
                       .Case("spir_kernelcc", 76)
                       .Case("intel_ocl_bicc", 77)
                       .Case("x86_64_sysvcc", 78)
                       .Case("win64cc", 79)
                       .Case("x86_vectorcallcc", 80)
                       .Case("x86_regcallcc", 92)
                       .Default(std::nullopt);
      if (!named)
        break;
      callingConv = static_cast<uint16_t>(*named);
      cursor.advance();
    }
    semir::TypeId returnType = parseInstructionType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    semir::TypeId calleeType;
    bool argumentsParsed = false;
    if (cursor.atKeyword("asm")) {
      TokenIndex asmLocation = cursor.getIndex();
      cursor.advance();
      bool sideEffects = false;
      while (!cursor.atEnd()) {
        if (cursor.atKeyword("sideeffect")) {
          sideEffects = true;
          cursor.advance();
        } else if (cursor.atKeyword("alignstack") ||
                   cursor.atKeyword("inteldialect") ||
                   cursor.atKeyword("unwind")) {
          cursor.advance();
        } else {
          break;
        }
      }
      std::string asmString = parseString(cursor);
      cursor.consume(TokenKind::Comma);
      std::string constraints = parseString(cursor);
      llvm::SmallVector<semir::TypeId, 0> argumentTypes;
      if (cursor.consume(TokenKind::LParen)) {
        while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
          auto argument = parseInstructionTypedValue(cursor);
          argumentTypes.push_back(argument.first);
          operands.push_back(argument.second);
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        expect(cursor, TokenKind::RParen, ")");
      }
      calleeType =
          Context.Module.Types.addFunction(returnType, argumentTypes, false);
      Context.Host.validateInlineAsm(calleeType, constraints, asmLocation);
      operands.insert(operands.begin(),
                      makeConstantValue(Context.Module, calleeType,
                                        Context.Module.Constants.addInlineAsm(
                                            calleeType, asmString, constraints,
                                            sideEffects)));
      argumentsParsed = true;
    } else if (cursor.at(TokenKind::GlobalName) ||
               cursor.at(TokenKind::LocalName)) {
      TokenIndex calleeIndex = cursor.getIndex();
      std::string calleeName = stripSigil(cursor.spelling()).str();
      TokenIndex calleeNameIndex = cursor.getIndex();
      Context.Host.validateIntrinsicTarget(
          calleeName, Context.Host.functionTargetCPU(),
          Context.Host.functionTargetFeatures(), calleeNameIndex);
      cursor.advance();
      llvm::SmallVector<semir::TypeId, 0> templateTypeArgs;
      llvm::SmallVector<semir::ConstantId, 0> templateValueArgs;
      bool isTemplateCall = false;
      if (cursor.at(TokenKind::Less) && Context.Host.hasTemplate(calleeName)) {
        isTemplateCall = true;
        cursor.advance();
        size_t paramIndex = 0;
        while (
            Context.Host.templateParamIsType(calleeName, paramIndex) ||
            Context.Host.templateParamType(calleeName, paramIndex).isValid()) {
          if (Context.Host.templateParamIsType(calleeName, paramIndex)) {
            templateTypeArgs.push_back(parseInstructionType(cursor));
          } else {
            semir::TypeId valueType =
                Context.Host.templateParamType(calleeName, paramIndex);
            if (!valueType.isValid())
              valueType = Context.Module.Types.addInteger(64);
            templateValueArgs.push_back(
                parseInstructionConstant(valueType, cursor));
          }
          ++paramIndex;
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        expect(cursor, TokenKind::Greater, ">");
      } else if (cursor.at(TokenKind::Less)) {
        unsigned depth = 0;
        do {
          if (cursor.at(TokenKind::Less))
            ++depth;
          else if (cursor.at(TokenKind::Greater))
            --depth;
          cursor.advance();
        } while (!cursor.atEnd() && depth != 0);
      }
      if (cursor.at(TokenKind::LParen)) {
        semir::FunctionId resolvedFunction;
        if (isTemplateCall) {
          resolvedFunction = Context.Host.instantiateTemplate(
              calleeName, templateTypeArgs, templateValueArgs, calleeNameIndex);
        }
        semir::FunctionId fit = resolvedFunction.isValid()
                                    ? semir::FunctionId()
                                    : Context.Host.findFunction(calleeName);
        if (isTemplateCall && resolvedFunction.isValid()) {
          semir::Function &callee =
              Context.Module.Functions[resolvedFunction.getRawEncoding()];
          calleeType = callee.Type;
          operands.push_back(
              makeConstantValue(Context.Module, callee.Type,
                                Context.Module.Constants.addFunction(
                                    callee.Type, resolvedFunction)));
        } else if (!fit.isValid()) {
          Context.Host.reportError(DiagnosticID::err_unknown_symbol,
                                   calleeIndex, {calleeName});
          calleeType = Context.Module.Types.addFunction(returnType, {}, true);
          operands.push_back(
              makeConstantValue(Context.Module, calleeType,
                                Context.Module.Constants.addSimple(
                                    semir::ConstantKind::Undef, calleeType)));
        } else {
          semir::Function &callee =
              Context.Module.Functions[fit.getRawEncoding()];
          calleeType = callee.Type;
          operands.push_back(makeConstantValue(
              Context.Module, calleeType,
              Context.Module.Constants.addFunction(callee.Type, fit)));
        }
      } else {
        semir::ValueId value =
            Context.Host.lookupValue(calleeName, calleeIndex, returnType);
        operands.push_back(value);
        calleeType = Context.Module.Values.get(value).Type;
      }
    } else {
      Context.Host.reportError(DiagnosticID::err_expected_global,
                               cursor.getIndex(), {});
      return;
    }
    if (!argumentsParsed && cursor.consume(TokenKind::LParen)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        auto argument = parseInstructionTypedValue(cursor);
        operands.push_back(argument.second);
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      expect(cursor, TokenKind::RParen, ")");
    }
    uint32_t argumentCount = static_cast<uint32_t>(operands.size() - 1);
    llvm::SmallVector<
        std::pair<semir::NameId, llvm::SmallVector<semir::ValueId, 0>>, 0>
        bundles;
    while (cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        if (!cursor.at(TokenKind::String))
          break;
        std::string tag = parseString(cursor);
        llvm::SmallVector<semir::ValueId, 0> inputs;
        if (cursor.consume(TokenKind::LParen)) {
          while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
            inputs.push_back(parseInstructionTypedValue(cursor).second);
            if (!cursor.consume(TokenKind::Comma))
              break;
          }
          expect(cursor, TokenKind::RParen, ")");
        }
        bundles.push_back({Context.Module.Names.add(tag), std::move(inputs)});
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    semir::InstId inst;
    semir::ValueId value;
    if (opcodeName == "call") {
      auto added = add(semir::Opcode::Call, returnType, operands);
      inst = added.first;
      value = added.second;
    } else if (opcodeName == "invoke") {
      cursor.consumeKeyword("to");
      cursor.consumeKeyword("label");
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
      cursor.consumeKeyword("unwind");
      cursor.consumeKeyword("label");
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
      auto added = add(semir::Opcode::Invoke, returnType, operands);
      inst = added.first;
      value = added.second;
    } else {
      cursor.consumeKeyword("to");
      if (cursor.atKeyword("label"))
        cursor.advance();
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
      if (cursor.consume(TokenKind::LBracket)) {
        while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
          if (cursor.atKeyword("label"))
            cursor.advance();
          operands.push_back(
              parseInstructionValue(Context.Module.LabelType, cursor));
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        cursor.consume(TokenKind::RBracket);
      }
      auto added = add(semir::Opcode::CallBr, returnType, operands);
      inst = added.first;
      value = added.second;
    }
    for (auto &bundle : bundles)
      Context.Module.Insts.addOperandBundle(inst, bundle.first, bundle.second);
    Context.Module.Insts.getExtra(inst).Extra0 = calleeType.getRawEncoding();
    Context.Module.Insts.getExtra(inst).Extra1 = argumentCount;
    Context.Module.Insts.getExtra(inst).CallingConv = callingConv;
    // Call-site attributes.
    while (!cursor.atEnd()) {
      if (cursor.at(TokenKind::Hash) || cursor.at(TokenKind::String) ||
          (cursor.at(TokenKind::Identifier) &&
           isKnownAttributeName(cursor.spelling()))) {
        llvm::SmallVector<semir::AttributeId, 0> callAttributes;
        parseInstructionAttributes(cursor, callAttributes, false);
        for (semir::AttributeId attribute : callAttributes)
          Context.Module.Insts.addAttribute(inst, attribute);
        break;
      }
      if (cursor.atKeyword("!dbg")) {
        cursor.advance(2);
        continue;
      }
      cursor.advance();
    }
    (void)value;
    return;
  }

  static const llvm::StringMap<semir::Opcode> binaryOps = {
      {"add", semir::Opcode::Add},   {"fadd", semir::Opcode::FAdd},
      {"sub", semir::Opcode::Sub},   {"fsub", semir::Opcode::FSub},
      {"mul", semir::Opcode::Mul},   {"fmul", semir::Opcode::FMul},
      {"udiv", semir::Opcode::UDiv}, {"sdiv", semir::Opcode::SDiv},
      {"fdiv", semir::Opcode::FDiv}, {"urem", semir::Opcode::URem},
      {"srem", semir::Opcode::SRem}, {"frem", semir::Opcode::FRem},
      {"shl", semir::Opcode::Shl},   {"lshr", semir::Opcode::LShr},
      {"ashr", semir::Opcode::AShr}, {"and", semir::Opcode::And},
      {"or", semir::Opcode::Or},     {"xor", semir::Opcode::Xor},
  };
  auto binaryIt = binaryOps.find(opcodeName);
  if (binaryIt != binaryOps.end()) {
    uint16_t flags = parseInstructionFlags(cursor);
    uint16_t inlineFastMath = 0;
    if (parseFastMath(cursor, inlineFastMath)) {
      fastMath |= inlineFastMath;
      hasFastMath = true;
    }
    semir::TypeId type = parseInstructionType(cursor);
    semir::ValueId lhs = parseInstructionValue(type, cursor);
    cursor.consume(TokenKind::Comma);
    semir::ValueId rhs = parseInstructionValue(type, cursor);
    add(binaryIt->second, type, {lhs, rhs}, flags);
    return;
  }
  if (opcodeName == "fneg") {
    uint16_t flags = parseInstructionFlags(cursor);
    uint16_t inlineFastMath = 0;
    if (parseFastMath(cursor, inlineFastMath)) {
      fastMath |= inlineFastMath;
      hasFastMath = true;
    }
    semir::TypeId type = parseInstructionType(cursor);
    semir::ValueId operand = parseInstructionValue(type, cursor);
    add(semir::Opcode::FNeg, type, {operand}, flags);
    return;
  }

  static const llvm::StringMap<semir::Opcode> castOps = {
      {"trunc", semir::Opcode::Trunc},
      {"zext", semir::Opcode::ZExt},
      {"sext", semir::Opcode::SExt},
      {"fptrunc", semir::Opcode::FPTrunc},
      {"fpext", semir::Opcode::FPExt},
      {"fptoui", semir::Opcode::FPToUI},
      {"fptosi", semir::Opcode::FPToSI},
      {"uitofp", semir::Opcode::UIToFP},
      {"sitofp", semir::Opcode::SIToFP},
      {"ptrtoint", semir::Opcode::PtrToInt},
      {"inttoptr", semir::Opcode::IntToPtr},
      {"bitcast", semir::Opcode::BitCast},
      {"addrspacecast", semir::Opcode::AddrSpaceCast},
  };
  auto castIt = castOps.find(opcodeName);
  if (castIt != castOps.end()) {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId sourceType = parseInstructionType(cursor);
    semir::ValueId operand = parseInstructionValue(sourceType, cursor);
    cursor.consumeKeyword("to");
    semir::TypeId targetType = parseInstructionType(cursor);
    add(castIt->second, targetType, {operand}, flags);
    return;
  }

  if (opcodeName == "extractelement") {
    auto vector = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto index = parseInstructionTypedValue(cursor);
    const semir::Type &vectorType = Context.Module.Types.get(vector.first);
    semir::TypeId element(vectorType.Data0);
    add(semir::Opcode::ExtractElement, element, {vector.second, index.second});
    return;
  }
  if (opcodeName == "insertelement") {
    auto vector = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto value = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto index = parseInstructionTypedValue(cursor);
    add(semir::Opcode::InsertElement, vector.first,
        {vector.second, value.second, index.second});
    return;
  }
  if (opcodeName == "shufflevector") {
    auto first = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto second = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto mask = parseInstructionTypedValue(cursor);
    const semir::Type &maskType = Context.Module.Types.get(mask.first);
    semir::TypeId element(Context.Module.Types.get(first.first).Data0);
    semir::TypeId result =
        Context.Module.Types.addVector(element, maskType.Data1, false);
    add(semir::Opcode::ShuffleVector, result,
        {first.second, second.second, mask.second});
    return;
  }
  if (opcodeName == "extractvalue") {
    auto aggregate = parseInstructionTypedValue(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands = {aggregate.second};
    llvm::SmallVector<unsigned, 0> indices;
    while (cursor.consume(TokenKind::Comma)) {
      uint64_t index = 0;
      cursor.spelling().getAsInteger(10, index);
      indices.push_back(static_cast<unsigned>(index));
      cursor.advance();
    }
    semir::TypeId resultType = aggregate.first;
    for (unsigned index : indices) {
      const semir::Type &type = Context.Module.Types.get(resultType);
      if (type.Kind == semir::TypeKind::Struct) {
        llvm::ArrayRef<semir::TypeId> fields =
            Context.Module.Types.getTypeList(type.Data0, type.Data1);
        if (index < fields.size())
          resultType = fields[index];
      } else if (type.Kind == semir::TypeKind::Array ||
                 type.Kind == semir::TypeKind::Vector) {
        resultType = semir::TypeId(type.Data0);
      }
    }
    auto [inst, value] = add(semir::Opcode::ExtractValue, resultType, operands);
    Context.Module.Insts.setIndices(inst, indices);
    Context.Module.Insts.getExtra(inst).Extra0 =
        indices.empty() ? 0 : indices[0];
    (void)value;
    return;
  }
  if (opcodeName == "insertvalue") {
    auto aggregate = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto element = parseInstructionTypedValue(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands = {aggregate.second,
                                                     element.second};
    llvm::SmallVector<unsigned, 0> indices;
    while (cursor.consume(TokenKind::Comma)) {
      uint64_t index = 0;
      cursor.spelling().getAsInteger(10, index);
      indices.push_back(static_cast<unsigned>(index));
      cursor.advance();
    }
    auto [inst, value] =
        add(semir::Opcode::InsertValue, aggregate.first, operands);
    Context.Module.Insts.setIndices(inst, indices);
    Context.Module.Insts.getExtra(inst).Extra0 =
        indices.empty() ? 0 : indices[0];
    (void)value;
    return;
  }

  if (opcodeName == "freeze") {
    auto operand = parseInstructionTypedValue(cursor);
    add(semir::Opcode::Freeze, operand.first, {operand.second});
    return;
  }

  Context.Host.reportError(DiagnosticID::err_unsupported,
                           Context.Tree.getTokenIndex(node),
                           {"instruction '" + opcodeName + "'"});
}

} // namespace pllvm
