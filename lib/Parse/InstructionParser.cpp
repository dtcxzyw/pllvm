// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/InstructionParser.h"

#include "pllvm/Syntax/Attributes.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/Dwarf.h"

#include <algorithm>
#include <functional>
#include <optional>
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
constexpr uint16_t FlagSwiftError = 1u << 8;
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
    } else if (cursor.atKeyword("swifterror")) {
      flags |= FlagSwiftError;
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

static std::optional<unsigned> getPredicate(llvm::StringRef name,
                                            bool isFloat) {
  if (isFloat) {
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
    if (name == "ugt")
      return 19;
    if (name == "uge")
      return 20;
    if (name == "ult")
      return 21;
    if (name == "ule")
      return 22;
    if (name == "une")
      return 23;
    if (name == "uno")
      return 24;
    if (name == "true")
      return 25;
    return std::nullopt;
  }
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
  return std::nullopt;
}

void InstructionParser::parse(NodeId node, semir::BlockId block) {
  Emission = InstructionEmission();
  HasEmission = false;
  parseBody(node, block);
  flush();
}

void InstructionParser::flush() {
  if (!HasEmission)
    return;
  HasEmission = false;
  InstructionEmission emission = std::move(Emission);
  Emission = InstructionEmission();
  Context.Host.emitInstruction(emission);
}

void InstructionParser::parseBody(NodeId node, semir::BlockId block) {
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

  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> pendingRanges;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> pendingTypeRanges;
  auto parseInstructionType = [&](Cursor &cursor) -> semir::TypeId {
    TokenIndex begin = cursor.getIndex();
    TokenIndex next;
    semir::TypeId type =
        Context.Host.parseTypeRange(cursor.getIndex(), cursor.getEnd(), next);
    cursor.advanceTo(next);
    pendingTypeRanges.push_back({begin, cursor.previousIndex()});
    return type;
  };
  auto parseInstructionValue = [&](semir::TypeId type,
                                   Cursor &cursor) -> semir::ValueId {
    TokenIndex begin = cursor.getIndex();
    TokenIndex next;
    semir::ValueId value = Context.Host.parseValueRange(type, cursor.getIndex(),
                                                        cursor.getEnd(), next);
    cursor.advanceTo(next);
    pendingRanges.push_back({begin, cursor.previousIndex()});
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
    TokenIndex begin = cursor.getIndex();
    TokenIndex next;
    semir::ConstantId constant = Context.Host.parseConstantRange(
        type, cursor.getIndex(), cursor.getEnd(), next);
    cursor.advanceTo(next);
    pendingRanges.push_back({begin, cursor.previousIndex()});
    return constant;
  };
  auto isTypeKeyword = [&]() {
    if (cursor.at(TokenKind::LocalName) || cursor.at(TokenKind::LBracket) ||
        cursor.at(TokenKind::LBrace) || cursor.at(TokenKind::Less))
      return true;
    if (!cursor.at(TokenKind::Identifier))
      return false;
    llvm::StringRef word = cursor.spelling();
    if (word == "void" || word == "ptr" || word == "label" || word == "token" ||
        word == "metadata" || word == "half" || word == "bfloat" ||
        word == "float" || word == "double" || word == "x86_fp80" ||
        word == "fp128" || word == "ppc_fp128" || word == "str" ||
        word == "list" || word == "target")
      return true;
    if (word.size() > 1 && (word.front() == 'i' || word.front() == 'b'))
      return llvm::all_of(word.drop_front(),
                          [](char c) { return c >= '0' && c <= '9'; });
    return false;
  };
  auto isValueKeyword = [](llvm::StringRef word) {
    return llvm::StringSwitch<bool>(word)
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
  };
  auto atCallAttribute = [&]() {
    if (cursor.at(TokenKind::String) || cursor.at(TokenKind::AttrGroup))
      return true;
    if (!cursor.at(TokenKind::Identifier))
      return false;
    if (cursor.atKeyword("addrspace") || cursor.atKeyword("to") ||
        cursor.atKeyword("unwind") || cursor.atKeyword("catch") ||
        cursor.atKeyword("cleanup"))
      return false;
    return !isValueKeyword(cursor.spelling()) && !isTypeKeyword();
  };
  auto skipBalancedParen = [&]() {
    if (!cursor.at(TokenKind::LParen))
      return;
    unsigned depth = 0;
    do {
      if (cursor.at(TokenKind::LParen))
        ++depth;
      else if (cursor.at(TokenKind::RParen))
        --depth;
      cursor.advance();
    } while (!cursor.atEnd() && depth != 0);
  };
  auto parseCallAttributes =
      [&](llvm::SmallVectorImpl<semir::AttributeId> &attributes,
          llvm::SmallVectorImpl<std::pair<TokenIndex, TokenIndex>> *ranges =
              nullptr) {
        while (!cursor.atEnd() && atCallAttribute()) {
          TokenIndex begin = cursor.getIndex();
          if (cursor.at(TokenKind::String)) {
            cursor.advance();
            if (cursor.consume(TokenKind::Equal) &&
                cursor.at(TokenKind::String))
              cursor.advance();
          } else if (cursor.at(TokenKind::AttrGroup)) {
            cursor.advance();
          } else {
            llvm::StringRef name = cursor.spelling();
            cursor.advance();
            if (name == "align" && cursor.at(TokenKind::Integer))
              cursor.advance();
            skipBalancedParen();
          }
          Context.Host.parseAttributeRange(begin, cursor.previousIndex(),
                                           attributes);
          if (ranges)
            ranges->push_back({begin, cursor.previousIndex()});
        }
      };
  NodeId attributeListNode;
  for (NodeId child : Context.Tree.children(node))
    if (Context.Tree.getNodeKind(child) == NodeKind::AttributeList)
      attributeListNode = child;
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

  uint8_t tailCallKind = 0;
  if (cursor.atKeyword("tail")) {
    tailCallKind = 1;
    cursor.advance();
  } else if (cursor.atKeyword("musttail")) {
    tailCallKind = 2;
    cursor.advance();
  } else if (cursor.atKeyword("notail")) {
    tailCallKind = 3;
    cursor.advance();
  }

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
  TokenIndex opcodeToken = cursor.getIndex();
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
      if (name == "!DIExpression") {
        metadataCursor.advance();
        semir::Metadata node;
        node.Kind = semir::MetadataKind::DIExpression;
        if (metadataCursor.consume(TokenKind::LParen)) {
          while (!metadataCursor.atEnd() &&
                 !metadataCursor.at(TokenKind::RParen)) {
            if (metadataCursor.at(TokenKind::Identifier)) {
              unsigned operation =
                  llvm::dwarf::getOperationEncoding(metadataCursor.spelling());
              if (operation != 0) {
                node.IntOperands.push_back(operation);
              } else {
                Context.Host.reportError(
                    DiagnosticID::err_unsupported_construct,
                    metadataCursor.getIndex(),
                    {"DIExpression operand '" +
                     metadataCursor.spelling().str() + "'"});
              }
              metadataCursor.advance();
            } else if (metadataCursor.at(TokenKind::Integer)) {
              uint64_t value = 0;
              metadataCursor.spelling().getAsInteger(0, value);
              node.IntOperands.push_back(value);
              metadataCursor.advance();
            } else {
              metadataCursor.advance();
            }
            if (!metadataCursor.consume(TokenKind::Comma))
              break;
          }
          metadataCursor.consume(TokenKind::RParen);
        }
        return module.Metadata.add(node);
      }
      metadataCursor.advance();
      auto found = Context.MetadataDefs.find(name);
      if (found != Context.MetadataDefs.end())
        return found->second;
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Node;
      return module.Metadata.add(node);
    }
    if (metadataCursor.at(TokenKind::Exclaim) &&
        metadataCursor.peek(1).Kind == TokenKind::String) {
      metadataCursor.advance();
      semir::Metadata node;
      node.Kind = semir::MetadataKind::String;
      llvm::StringRef text = metadataCursor.spelling();
      if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
        text = text.drop_front().drop_back();
      node.Name = module.Names.add(text);
      metadataCursor.advance();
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
                 uint16_t extraFlags = 0,
                 std::pair<TokenIndex, TokenIndex> typeRange = {})
      -> InstructionEmission & {
    uint16_t effectiveFastMath = fastMath;
    bool explicitFastMath = hasFastMath;
    bool fastMathDefaultsApply =
        kind == semir::Opcode::FAdd || kind == semir::Opcode::FSub ||
        kind == semir::Opcode::FMul || kind == semir::Opcode::FDiv ||
        kind == semir::Opcode::FRem || kind == semir::Opcode::FNeg ||
        kind == semir::Opcode::FCmp;
    if (!explicitFastMath && inheritFastMath && fastMathDefaultsApply) {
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
    Emission = InstructionEmission();
    Emission.Kind = kind;
    Emission.Type = type;
    Emission.Block = block;
    Emission.ParseNode = node;
    Emission.Location = Context.Tree.getTokenIndex(node);
    Emission.OpcodeToken = opcodeToken;
    Emission.ResultName = resultName;
    Emission.Flags = flags;
    Emission.FastMathFlags = effectiveFastMath | extraFlags;
    Emission.Operands.append(operands.begin(), operands.end());
    Emission.OperandRanges.clear();
    if (pendingRanges.size() >= operands.size())
      Emission.OperandRanges.append(pendingRanges.begin(),
                                    pendingRanges.begin() + operands.size());
    else
      Emission.OperandRanges.assign(
          operands.size(),
          {Context.Tree.getTokenIndex(node), Context.Tree.getTokenIndex(node)});
    if (typeRange.first.isValid())
      Emission.TypeRange = typeRange;
    else if (!pendingTypeRanges.empty())
      Emission.TypeRange = pendingTypeRanges.front();
    else
      Emission.TypeRange = {Context.Tree.getTokenIndex(node),
                            Context.Tree.getTokenIndex(node)};
    pendingRanges.clear();
    pendingTypeRanges.clear();
    HasEmission = true;
    if (node.isValid()) {
      uint32_t endToken = Context.Tree.getEndTokenIndex(node).getRawEncoding();
      uint32_t startToken = Context.Tree.getTokenIndex(node).getRawEncoding();
      for (uint32_t i = startToken; i + 1 <= endToken; ++i) {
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
        Emission.Metadata.push_back(
            {metadata, Context.Module.Names.add(kindName)});
        Emission.MetadataRanges.push_back(
            {TokenIndex(i + 1), metadataCursor.previousIndex()});
        uint32_t consumed = metadataCursor.getIndex().getRawEncoding();
        i = consumed == 0 ? i : consumed - 1;
      }
    }
    return Emission;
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
    InstructionEmission &inst =
        add(semir::Opcode::Br, Context.Module.VoidType, operands);
    inst.Extra0 = conditional ? 1 : 0;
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
    InstructionEmission &inst =
        add(semir::Opcode::Switch, Context.Module.VoidType, operands);
    inst.Extra0 = caseCount;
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
    InstructionEmission &added =
        add(semir::Opcode::CatchSwitch, Context.Module.TokenType, operands);
    added.Extra0 = hasParent ? 1 : 0;
    added.Extra1 = handlers;
    added.Extra2 = hasUnwind ? 1 : 0;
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
    InstructionEmission &added =
        add(opcodeName == "catchpad" ? semir::Opcode::CatchPad
                                     : semir::Opcode::CleanupPad,
            Context.Module.TokenType, operands);
    added.Extra0 = hasParent ? 1 : 0;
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
    added.Extra0 = hasUnwind ? 1 : 0;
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
    llvm::SmallVector<semir::ValueId, 0> operands;
    llvm::SmallVector<unsigned, 0> clauseKinds;
    while (cursor.atKeyword("catch") || cursor.atKeyword("filter")) {
      bool filter = cursor.atKeyword("filter");
      cursor.advance();
      operands.push_back(parseInstructionTypedValue(cursor).second);
      clauseKinds.push_back(filter ? 1 : 0);
    }
    InstructionEmission &added = add(semir::Opcode::LandingPad, type, operands);
    added.Extra0 = cleanup ? 1 : 0;
    added.Indices.append(clauseKinds.begin(), clauseKinds.end());
    return;
  }
  if (opcodeName == "icmp" || opcodeName == "fcmp") {
    uint16_t flags = parseInstructionFlags(cursor);
    uint16_t inlineFlags = 0;
    if (opcodeName == "fcmp" && parseFastMath(cursor, inlineFlags)) {
      fastMath |= inlineFlags;
      hasFastMath = true;
    }
    TokenIndex predicateToken = cursor.getIndex();
    std::string predicateName = cursor.spelling().str();
    cursor.advance();
    semir::TypeId operandType = parseInstructionType(cursor);
    semir::ValueId lhs = parseInstructionValue(operandType, cursor);
    cursor.consume(TokenKind::Comma);
    semir::ValueId rhs = parseInstructionValue(operandType, cursor);
    semir::TypeId resultType = Context.Module.Types.addInteger(1);
    auto predicate = getPredicate(predicateName, opcodeName == "fcmp");
    if (!predicate) {
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, predicateToken,
          {std::string(opcodeName) + " predicate '" + predicateName + "'"});
      return;
    }
    InstructionEmission &inst =
        add(opcodeName == "icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
            resultType, {lhs, rhs}, flags);
    inst.Predicate = static_cast<uint16_t>(*predicate);
    return;
  }

  if (opcodeName == "alloca") {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId allocatedType = parseInstructionType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    uint32_t extraAlignment = 0;
    unsigned addressSpace = 0;
    bool firstOperand = true;
    while (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("align")) {
        cursor.advance();
        uint64_t alignment = 0;
        cursor.spelling().getAsInteger(10, alignment);
        extraAlignment = static_cast<uint32_t>(alignment);
        cursor.advance();
      } else if (cursor.atKeyword("addrspace")) {
        cursor.advance();
        expect(cursor, TokenKind::LParen, "(");
        if (cursor.at(TokenKind::Integer)) {
          uint64_t value = 0;
          cursor.spelling().getAsInteger(10, value);
          addressSpace = static_cast<unsigned>(value);
        }
        cursor.advance();
        expect(cursor, TokenKind::RParen, ")");
      } else if (firstOperand) {
        auto typed = parseInstructionTypedValue(cursor);
        operands.push_back(typed.second);
        firstOperand = false;
      } else {
        break;
      }
    }
    semir::TypeId pointer = Context.Module.Types.addPointer(addressSpace);
    InstructionEmission &inst =
        add(semir::Opcode::Alloca, pointer, operands, flags);
    inst.Extra0 = allocatedType.getRawEncoding();
    inst.Alignment = extraAlignment;
    return;
  }
  if (opcodeName == "fence") {
    uint32_t scope = parseSyncScope(cursor);
    uint16_t ordering = parseAtomicOrdering(cursor);
    InstructionEmission &added =
        add(semir::Opcode::Fence, Context.Module.VoidType, {});
    added.Predicate = ordering;
    added.Extra1 = scope;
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
    InstructionEmission &added = add(semir::Opcode::AtomicRMW, value.first,
                                     {pointer, value.second}, flags);
    added.Extra0 = operation;
    added.Predicate = ordering;
    added.Extra1 = scope;
    added.Alignment = alignment;
    return;
  }
  if (opcodeName == "cmpxchg") {
    uint16_t flags = parseInstructionFlags(cursor);
    bool weak = false;
    if (cursor.atKeyword("weak")) {
      weak = true;
      cursor.advance();
    }
    uint16_t extraFlags = parseInstructionFlags(cursor);
    flags |= extraFlags;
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
    InstructionEmission &added =
        add(semir::Opcode::CmpXchg, resultType,
            {pointer, compare.second, replacement.second}, flags);
    added.Predicate = success;
    added.Extra0 = failure;
    added.Extra1 = weak ? 1 : 0;
    added.Extra2 = scope;
    added.Alignment = alignment;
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
    InstructionEmission &inst =
        add(semir::Opcode::Load, resultType, {pointer}, flags);
    inst.Alignment = alignment;
    inst.Predicate = ordering;
    inst.Extra1 = scope;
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
    InstructionEmission &inst =
        add(semir::Opcode::Store, Context.Module.VoidType,
            {typed.second, pointer}, flags);
    inst.Alignment = alignment;
    inst.Predicate = ordering;
    inst.Extra1 = scope;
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
    semir::TypeId resultType = Context.Module.Types.addPointer(0);
    InstructionEmission &inst =
        add(semir::Opcode::GetElementPtr, resultType, operands, flags);
    inst.Extra0 = sourceType.getRawEncoding();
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
    uint16_t inlineFlags = 0;
    if (parseFastMath(cursor, inlineFlags)) {
      fastMath |= inlineFlags;
      hasFastMath = true;
    }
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
    if (tailCallKind != 0 && opcodeName != "call") {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               opcodeToken,
                               {"tail call kind is only valid on 'call'"});
      tailCallKind = 0;
    }
    uint16_t inlineFastMath = 0;
    if (parseFastMath(cursor, inlineFastMath)) {
      fastMath |= inlineFastMath;
      hasFastMath = true;
    }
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
    llvm::SmallVector<semir::AttributeId, 0> returnAttributes;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0>
        returnAttributeRanges;
    parseCallAttributes(returnAttributes, &returnAttributeRanges);
    uint32_t callAddressSpace = ~0u;
    TokenIndex addressSpaceIndex = cursor.getIndex();
    if (cursor.atKeyword("addrspace")) {
      cursor.advance();
      expect(cursor, TokenKind::LParen, "(");
      if (cursor.at(TokenKind::Integer)) {
        uint64_t value = 0;
        cursor.spelling().getAsInteger(10, value);
        callAddressSpace = static_cast<uint32_t>(value);
        cursor.advance();
      }
      expect(cursor, TokenKind::RParen, ")");
      if (opcodeName == "callbr") {
        Context.Host.reportError(
            DiagnosticID::err_unsupported_construct, addressSpaceIndex,
            {"addrspace on callbr (LLVM 24 does not support it)"});
        callAddressSpace = ~0u;
      }
    }
    semir::TypeId returnType = parseInstructionType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    llvm::SmallVector<semir::TypeId, 0> argumentTypes;
    llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0>
        argumentAttributes;
    llvm::SmallVector<llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0>,
                      0>
        argumentAttributeRanges;
    llvm::SmallVector<semir::TypeId, 0> explicitParamTypes;
    bool explicitVarArg = false;
    bool hasExplicitType = false;
    if (Context.Module.Types.get(returnType).Kind ==
        semir::TypeKind::Function) {
      const semir::Type &functionType = Context.Module.Types.get(returnType);
      hasExplicitType = true;
      returnType = semir::TypeId(functionType.Data0);
      if (cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::LocalName) ||
          cursor.atKeyword("asm")) {
        explicitVarArg = (functionType.Flags & 1) != 0;
        explicitParamTypes.append(
            Context.Module.Types
                .getTypeList(functionType.Data1, functionType.Data2)
                .begin(),
            Context.Module.Types
                .getTypeList(functionType.Data1, functionType.Data2)
                .end());
      } else {
        while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
          if (cursor.at(TokenKind::Ellipsis)) {
            explicitVarArg = true;
            cursor.advance();
            continue;
          }
          explicitParamTypes.push_back(parseInstructionType(cursor));
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        cursor.consume(TokenKind::RParen);
      }
    }
    auto isFloatingPointType = [&](semir::TypeId type) {
      const semir::Type &record = Context.Module.Types.get(type);
      if (record.Kind == semir::TypeKind::Float)
        return true;
      if (record.Kind != semir::TypeKind::Vector)
        return false;
      return Context.Module.Types.get(semir::TypeId(record.Data0)).Kind ==
             semir::TypeKind::Float;
    };
    if (hasFastMath && !isFloatingPointType(returnType)) {
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, opcodeToken,
          {"fast-math flags require a floating-point return type"});
      fastMath = 0;
      hasFastMath = false;
    }
    if (!hasExplicitType && cursor.consume(TokenKind::LParen)) {
      hasExplicitType = true;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        if (cursor.at(TokenKind::Ellipsis)) {
          explicitVarArg = true;
          cursor.advance();
          continue;
        }
        explicitParamTypes.push_back(parseInstructionType(cursor));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      expect(cursor, TokenKind::RParen, ")");
    }
    semir::TypeId calleeType;
    bool argumentsParsed = false;
    bool indirectCallee = false;
    if (cursor.atKeyword("asm")) {
      TokenIndex asmLocation = cursor.getIndex();
      pendingRanges.push_back({asmLocation, asmLocation});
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
          semir::TypeId argumentType = parseInstructionType(cursor);
          llvm::SmallVector<semir::AttributeId, 0> attributes;
          llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0>
              attributeRanges;
          parseCallAttributes(attributes, &attributeRanges);
          semir::ValueId argumentValue =
              parseInstructionValue(argumentType, cursor);
          argumentTypes.push_back(argumentType);
          operands.push_back(argumentValue);
          argumentAttributes.push_back(std::move(attributes));
          argumentAttributeRanges.push_back(std::move(attributeRanges));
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
      bool calleeIsLocal = cursor.at(TokenKind::LocalName);
      std::string calleeName = stripSigil(cursor.spelling()).str();
      TokenIndex calleeNameIndex = cursor.getIndex();
      Context.Host.validateIntrinsicTarget(
          calleeName, Context.Host.functionTargetCPU(),
          Context.Host.functionTargetFeatures(), calleeNameIndex);
      pendingRanges.insert(pendingRanges.begin(),
                           {calleeNameIndex, calleeNameIndex});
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
            if (Context.Module.Types.get(valueType).Kind ==
                semir::TypeKind::Integer) {
              TokenIndex begin = cursor.getIndex();
              TokenIndex next;
              semir::ConstantId constant =
                  Context.Host.parseTemplateIntExpression(
                      valueType, cursor.getIndex(), cursor.getEnd(), next);
              cursor.advanceTo(next);
              pendingRanges.push_back({begin, cursor.previousIndex()});
              templateValueArgs.push_back(constant);
            } else {
              templateValueArgs.push_back(
                  parseInstructionConstant(valueType, cursor));
            }
          }
          ++paramIndex;
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        if (!cursor.at(TokenKind::Greater)) {
          Context.Host.reportError(DiagnosticID::err_template_too_many_args,
                                   calleeNameIndex, {calleeName});
          unsigned depth = 0;
          while (!cursor.atEnd()) {
            if (cursor.at(TokenKind::Less))
              ++depth;
            else if (cursor.at(TokenKind::Greater)) {
              if (depth == 0) {
                cursor.advance();
                break;
              }
              --depth;
            }
            cursor.advance();
          }
        } else {
          cursor.advance();
        }
      } else if (cursor.at(TokenKind::Less)) {
        Context.Host.reportError(DiagnosticID::err_template_not_template,
                                 calleeNameIndex, {calleeName});
        unsigned depth = 0;
        do {
          if (cursor.at(TokenKind::Less))
            ++depth;
          else if (cursor.at(TokenKind::Greater))
            --depth;
          cursor.advance();
        } while (!cursor.atEnd() && depth != 0);
      }
      if (calleeIsLocal) {
        semir::ValueId value =
            Context.Host.lookupValue(calleeName, calleeIndex, returnType);
        operands.push_back(value);
        calleeType = Context.Module.Values.get(value).Type;
        indirectCallee = true;
      } else if (cursor.at(TokenKind::LParen)) {
        semir::FunctionId resolvedFunction;
        if (isTemplateCall) {
          resolvedFunction = Context.Host.instantiateTemplate(
              calleeName, templateTypeArgs, templateValueArgs, calleeNameIndex);
        }
        semir::FunctionId fit = isTemplateCall
                                    ? semir::FunctionId()
                                    : Context.Host.findFunction(calleeName);
        if (isTemplateCall) {
          if (resolvedFunction.isValid()) {
            semir::Function &callee =
                Context.Module.Functions[resolvedFunction.getRawEncoding()];
            calleeType = callee.Type;
            operands.push_back(
                makeConstantValue(Context.Module, callee.Type,
                                  Context.Module.Constants.addFunction(
                                      callee.Type, resolvedFunction)));
          } else {
            calleeType = Context.Module.Types.addFunction(returnType, {}, true);
            operands.push_back(
                makeConstantValue(Context.Module, calleeType,
                                  Context.Module.Constants.addSimple(
                                      semir::ConstantKind::Undef, calleeType)));
          }
        } else if (!fit.isValid()) {
          semir::FunctionId deferred =
              Context.Host.findOrCreateDeferredFunction(calleeName, returnType,
                                                        calleeIndex);
          if (deferred.isValid()) {
            semir::Function &callee =
                Context.Module.Functions[deferred.getRawEncoding()];
            calleeType = callee.Type;
            operands.push_back(makeConstantValue(
                Context.Module, callee.Type,
                Context.Module.Constants.addFunction(callee.Type, deferred)));
          } else {
            Context.Host.reportError(DiagnosticID::err_unknown_symbol,
                                     calleeIndex, {calleeName});
            calleeType = Context.Module.Types.addFunction(returnType, {}, true);
            operands.push_back(
                makeConstantValue(Context.Module, calleeType,
                                  Context.Module.Constants.addSimple(
                                      semir::ConstantKind::Undef, calleeType)));
          }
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
        indirectCallee = true;
      }
    } else {
      Context.Host.reportError(DiagnosticID::err_expected_global,
                               cursor.getIndex(), {});
      return;
    }
    if (!argumentsParsed && cursor.consume(TokenKind::LParen)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        semir::TypeId argumentType = parseInstructionType(cursor);
        llvm::SmallVector<semir::AttributeId, 0> attributes;
        llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> attributeRanges;
        parseCallAttributes(attributes, &attributeRanges);
        argumentTypes.push_back(argumentType);
        operands.push_back(parseInstructionValue(argumentType, cursor));
        argumentAttributes.push_back(std::move(attributes));
        argumentAttributeRanges.push_back(std::move(attributeRanges));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      expect(cursor, TokenKind::RParen, ")");
    }
    if (indirectCallee) {
      llvm::SmallVector<semir::TypeId, 0> parameterTypes;
      if (hasExplicitType) {
        parameterTypes.append(explicitParamTypes.begin(),
                              explicitParamTypes.end());
      } else {
        // The callee is an indirect value, so its function type comes from
        // the argument types written in the instruction.  Do not derive them
        // from the values: a global object operand has pointer type in LLVM
        // IR even when its definition is an array or struct.
        parameterTypes.append(argumentTypes.begin(), argumentTypes.end());
      }
      calleeType = Context.Module.Types.addFunction(returnType, parameterTypes,
                                                    explicitVarArg);
    }
    uint32_t argumentCount = static_cast<uint32_t>(operands.size() - 1);
    // invoke and callbr place call-site attributes before the destination
    // labels; call allows attributes after operand bundles and handles them
    // below.
    llvm::SmallVector<semir::AttributeId, 0> earlyCallAttributes;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0>
        earlyCallAttributeRanges;
    if (opcodeName != "call")
      parseCallAttributes(earlyCallAttributes, &earlyCallAttributeRanges);
    llvm::SmallVector<
        std::pair<semir::NameId, llvm::SmallVector<semir::ValueId, 0>>, 0>
        bundles;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> bundleRanges;
    while (cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        if (!cursor.at(TokenKind::String))
          break;
        TokenIndex bundleStart = cursor.getIndex();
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
        bundleRanges.push_back({bundleStart, cursor.previousIndex()});
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    InstructionEmission *inst = nullptr;
    if (opcodeName == "call") {
      inst = &add(semir::Opcode::Call, returnType, operands);
    } else if (opcodeName == "invoke") {
      cursor.consumeKeyword("to");
      cursor.consumeKeyword("label");
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
      cursor.consumeKeyword("unwind");
      cursor.consumeKeyword("label");
      operands.push_back(
          parseInstructionValue(Context.Module.LabelType, cursor));
      inst = &add(semir::Opcode::Invoke, returnType, operands);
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
      inst = &add(semir::Opcode::CallBr, returnType, operands);
    }
    if (inst) {
      inst->ReturnAttributes = returnAttributes;
      inst->ReturnAttributeRanges = std::move(returnAttributeRanges);
      inst->ArgumentAttributes = std::move(argumentAttributes);
      inst->ArgumentAttributeRanges = std::move(argumentAttributeRanges);
      for (semir::AttributeId attribute : earlyCallAttributes)
        inst->Attributes.push_back(attribute);
      inst->AttributeRanges.append(earlyCallAttributeRanges.begin(),
                                   earlyCallAttributeRanges.end());
    }
    for (auto &bundle : bundles)
      inst->Bundles.push_back({bundle.first, std::move(bundle.second)});
    inst->BundleRanges = std::move(bundleRanges);
    inst->Extra0 = calleeType.getRawEncoding();
    inst->Extra1 = argumentCount;
    inst->CallingConv = callingConv;
    inst->TailCallKind = tailCallKind;
    inst->CallAddressSpace = callAddressSpace;
    // Call-site attributes.
    while (!cursor.atEnd()) {
      if (cursor.at(TokenKind::Hash) || cursor.at(TokenKind::AttrGroup) ||
          cursor.at(TokenKind::String) ||
          (cursor.at(TokenKind::Identifier) &&
           isKnownAttributeName(cursor.spelling()))) {
        llvm::SmallVector<semir::AttributeId, 0> callAttributes;
        llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0>
            callAttributeRanges;
        parseCallAttributes(callAttributes, &callAttributeRanges);
        for (semir::AttributeId attribute : callAttributes)
          inst->Attributes.push_back(attribute);
        inst->AttributeRanges.append(callAttributeRanges.begin(),
                                     callAttributeRanges.end());
        break;
      }
      if (cursor.atKeyword("!dbg")) {
        cursor.advance(2);
        continue;
      }
      cursor.advance();
    }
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
      {"ptrtoaddr", semir::Opcode::PtrToAddr},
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
    TokenIndex targetBegin = cursor.getIndex();
    semir::TypeId targetType = parseInstructionType(cursor);
    add(castIt->second, targetType, {operand}, flags, 0,
        {targetBegin, cursor.previousIndex()});
    return;
  }

  if (opcodeName == "bitextract") {
    semir::TypeId resultType = parseInstructionType(cursor);
    cursor.consume(TokenKind::Comma);
    auto source = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto offset = parseInstructionTypedValue(cursor);
    add(semir::Opcode::BitExtract, resultType, {source.second, offset.second});
    return;
  }
  if (opcodeName == "bitinsert") {
    auto base = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto value = parseInstructionTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto offset = parseInstructionTypedValue(cursor);
    add(semir::Opcode::BitInsert, base.first,
        {base.second, value.second, offset.second});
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
    InstructionEmission &inst =
        add(semir::Opcode::ExtractValue, resultType, operands);
    inst.Indices.append(indices.begin(), indices.end());
    inst.Extra0 = indices.empty() ? 0 : indices[0];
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
    InstructionEmission &inst =
        add(semir::Opcode::InsertValue, aggregate.first, operands);
    inst.Indices.append(indices.begin(), indices.end());
    inst.Extra0 = indices.empty() ? 0 : indices[0];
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
