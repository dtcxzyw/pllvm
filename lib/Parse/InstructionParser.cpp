// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/InstructionParser.h"

#include "pllvm/Syntax/Attributes.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <string>

namespace pllvm {

static llvm::StringRef stripSigil(llvm::StringRef Name) {
  if (!Name.empty() && (Name.front() == '%' || Name.front() == '@' ||
                        Name.front() == '$' || Name.front() == '!'))
    return Name.drop_front();
  return Name;
}

namespace {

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

constexpr uint16_t FlagElementwise = semir::InstFlagElementwise;

class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}
  bool atEnd() const {
    return Current.getRawEncoding() > End.getRawEncoding() ||
           Tokens->getToken(Current).Kind == TokenKind::Eof;
  }
  const Token &peek(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return eofToken();
    return Tokens->getToken(TokenIndex(Index));
  }
  llvm::StringRef spelling(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return {};
    return Tokens->getSpelling(TokenIndex(Index));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(llvm::StringRef Text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == Text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t Count) {
    for (size_t I = 0; I != Count; ++I)
      advance();
  }
  void advanceTo(TokenIndex Target) {
    while (!atEnd() && getIndex() < Target)
      advance();
  }
  TokenIndex previousIndex() const {
    uint32_t Index = getIndex().getRawEncoding();
    return TokenIndex(Index == 0 ? 0 : Index - 1);
  }
  bool consume(TokenKind Kind) {
    if (!at(Kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef Text) {
    if (!atKeyword(Text))
      return false;
    advance();
    return true;
  }
  TokenIndex getIndex() const { return Current; }
  TokenIndex getEnd() const { return End; }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

} // namespace

static bool parseFastMathFlags(TokenCursor &Cursor, uint16_t &Flags);

static bool parseFastMath(TokenCursor &Cursor, uint16_t &Flags);

static bool parseFastMathFlags(TokenCursor &Cursor, uint16_t &Flags) {
  bool Any = false;
  if (Cursor.atKeyword("none")) {
    Flags = 0;
    Cursor.advance();
    return true;
  }
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
    if (Cursor.atKeyword("fast"))
      Flags |= FMFFast;
    else if (Cursor.atKeyword("nnan"))
      Flags |= FMFNoNaNs;
    else if (Cursor.atKeyword("ninf"))
      Flags |= FMFNoInfs;
    else if (Cursor.atKeyword("nsz"))
      Flags |= FMFNoSignedZeros;
    else if (Cursor.atKeyword("arcp"))
      Flags |= FMFAllowReciprocal;
    else if (Cursor.atKeyword("contract"))
      Flags |= FMFAllowContract;
    else if (Cursor.atKeyword("afn"))
      Flags |= FMFApproxFunc;
    else if (Cursor.atKeyword("reassoc"))
      Flags |= FMFReassoc;
    else {
      Cursor.advance();
      continue;
    }
    Any = true;
    Cursor.advance();
  }
  return Any;
}

static bool parseFastMath(TokenCursor &Cursor, uint16_t &Flags) {
  if (Cursor.atKeyword("fastmath") &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    Cursor.advance(2);
    bool Parsed = parseFastMathFlags(Cursor, Flags);
    Cursor.consume(TokenKind::RParen);
    return Parsed;
  }
  bool Any = false;
  while (true) {
    if (Cursor.atKeyword("fast"))
      Flags |= FMFFast;
    else if (Cursor.atKeyword("nnan"))
      Flags |= FMFNoNaNs;
    else if (Cursor.atKeyword("ninf"))
      Flags |= FMFNoInfs;
    else if (Cursor.atKeyword("nsz"))
      Flags |= FMFNoSignedZeros;
    else if (Cursor.atKeyword("arcp"))
      Flags |= FMFAllowReciprocal;
    else if (Cursor.atKeyword("contract"))
      Flags |= FMFAllowContract;
    else if (Cursor.atKeyword("afn"))
      Flags |= FMFApproxFunc;
    else if (Cursor.atKeyword("reassoc"))
      Flags |= FMFReassoc;
    else
      break;
    Any = true;
    Cursor.advance();
  }
  return Any;
}

/// LLVM 24's textual calling convention names. Keep this table in sync with
/// the function-definition table in Sema.
static std::optional<uint16_t> parseCallingConvName(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<uint16_t>>(Name)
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
      .Case("ptx_kernel", 71)
      .Case("ptx_device", 72)
      .Case("spir_func", 75)
      .Case("spir_kernel", 76)
      .Case("intel_ocl_bicc", 77)
      .Case("x86_64_sysvcc", 78)
      .Case("win64cc", 79)
      .Case("x86_vectorcallcc", 80)
      .Case("x86_intrcc", 83)
      .Case("avr_intrcc", 84)
      .Case("avr_signalcc", 85)
      .Case("amdgpu_vs", 87)
      .Case("amdgpu_gs", 88)
      .Case("amdgpu_ps", 89)
      .Case("amdgpu_cs", 90)
      .Case("amdgpu_kernel", 91)
      .Case("x86_regcallcc", 92)
      .Case("amdgpu_hs", 93)
      .Case("amdgpu_ls", 95)
      .Case("amdgpu_es", 96)
      .Case("aarch64_vector_pcs", 97)
      .Case("aarch64_sve_vector_pcs", 98)
      .Case("wasm_emscripten_invokecc", 99)
      .Case("amdgpu_gfx", 100)
      .Case("m68k_rtdcc", 106)
      .Case("graalcc", 107)
      .Default(std::nullopt);
}

static uint16_t parseInstructionFlags(TokenCursor &Cursor) {
  uint16_t Flags = 0;
  while (true) {
    if (Cursor.atKeyword("nuw")) {
      Flags |= FlagNUW;
      Cursor.advance();
    } else if (Cursor.atKeyword("nsw")) {
      Flags |= FlagNSW;
      Cursor.advance();
    } else if (Cursor.atKeyword("exact")) {
      Flags |= FlagExact;
      Cursor.advance();
    } else if (Cursor.atKeyword("inbounds")) {
      Flags |= FlagInBounds;
      Cursor.advance();
    } else if (Cursor.atKeyword("volatile")) {
      Flags |= FlagVolatile;
      Cursor.advance();
    } else if (Cursor.atKeyword("inalloca")) {
      Flags |= FlagInAlloca;
      Cursor.advance();
    } else if (Cursor.atKeyword("swifterror")) {
      Flags |= FlagSwiftError;
      Cursor.advance();
    } else if (Cursor.atKeyword("atomic")) {
      Flags |= FlagAtomic;
      Cursor.advance();
    } else if (Cursor.atKeyword("nusw")) {
      Flags |= FlagNUSW;
      Cursor.advance();
    } else if (Cursor.atKeyword("nneg")) {
      Flags |= FlagNNeg;
      Cursor.advance();
    } else if (Cursor.atKeyword("disjoint")) {
      Flags |= FlagDisjoint;
      Cursor.advance();
    } else if (Cursor.atKeyword("samesign")) {
      Flags |= FlagSameSign;
      Cursor.advance();
    } else if (Cursor.atKeyword("elementwise")) {
      Flags |= FlagElementwise;
      Cursor.advance();
    } else {
      break;
    }
  }
  return Flags;
}

/// Instruction flags that LLVM IR accepts for each opcode.
static uint16_t allowedInstructionFlags(llvm::StringRef Opcode) {
  return llvm::StringSwitch<uint16_t>(Opcode)
      .Cases({"add", "sub", "mul", "shl"}, FlagNUW | FlagNSW)
      .Cases({"udiv", "sdiv", "lshr", "ashr"}, FlagExact)
      .Case("or", FlagDisjoint)
      .Case("trunc", FlagNUW | FlagNSW)
      .Cases({"zext", "uitofp"}, FlagNNeg)
      .Case("getelementptr", FlagNUW | FlagNUSW | FlagInBounds)
      .Case("alloca", FlagInAlloca | FlagSwiftError)
      .Cases({"load", "store"}, FlagVolatile | FlagAtomic | FlagElementwise)
      .Case("cmpxchg", FlagVolatile)
      .Case("atomicrmw", FlagVolatile | FlagElementwise)
      .Case("icmp", FlagSameSign)
      .Default(0);
}

static llvm::StringRef instructionFlagName(uint16_t Flag) {
  switch (Flag) {
  case FlagNUW:
    return "nuw";
  case FlagNSW:
    return "nsw";
  case FlagExact:
    return "exact";
  case FlagInBounds:
    return "inbounds";
  case FlagVolatile:
    return "volatile";
  case FlagAtomic:
    return "atomic";
  case FlagInAlloca:
    return "inalloca";
  case FlagSwiftError:
    return "swifterror";
  case FlagNUSW:
    return "nusw";
  case FlagNNeg:
    return "nneg";
  case FlagDisjoint:
    return "disjoint";
  case FlagSameSign:
    return "samesign";
  case FlagElementwise:
    return "elementwise";
  default:
    return "unknown";
  }
}

static llvm::StringRef firstInstructionFlagName(uint16_t Flags) {
  static constexpr uint16_t Bits[] = {
      FlagNUW,      FlagNSW,      FlagExact,      FlagInBounds, FlagVolatile,
      FlagAtomic,   FlagInAlloca, FlagSwiftError, FlagNUSW,     FlagNNeg,
      FlagDisjoint, FlagSameSign, FlagElementwise};
  for (uint16_t Bit : Bits)
    if (Flags & Bit)
      return instructionFlagName(Bit);
  return "unknown";
}

/// Opcodes that accept fast-math flags.
static bool allowsFastMath(semir::Opcode Kind) {
  switch (Kind) {
  case semir::Opcode::FAdd:
  case semir::Opcode::FSub:
  case semir::Opcode::FMul:
  case semir::Opcode::FDiv:
  case semir::Opcode::FRem:
  case semir::Opcode::FNeg:
  case semir::Opcode::FCmp:
  case semir::Opcode::FPTrunc:
  case semir::Opcode::FPExt:
  case semir::Opcode::UIToFP:
  case semir::Opcode::SIToFP:
  case semir::Opcode::Phi:
  case semir::Opcode::Select:
  case semir::Opcode::Call:
  case semir::Opcode::Invoke:
  case semir::Opcode::CallBr:
    return true;
  default:
    return false;
  }
}

static bool isFloatingPointType(semir::Module &Module, semir::TypeId Type) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Float)
    return true;
  if (Record.Kind != semir::TypeKind::Vector)
    return false;
  return Module.Types.get(semir::TypeId(Record.Data0)).Kind ==
         semir::TypeKind::Float;
}

static uint16_t parseAtomicOrdering(TokenCursor &Cursor,
                                    TokenIndex &InvalidAt) {
  InvalidAt = TokenIndex();
  uint16_t Ordering = 7;
  if (Cursor.atKeyword("unordered"))
    Ordering = 1;
  else if (Cursor.atKeyword("monotonic"))
    Ordering = 2;
  else if (Cursor.atKeyword("acquire"))
    Ordering = 4;
  else if (Cursor.atKeyword("release"))
    Ordering = 5;
  else if (Cursor.atKeyword("acq_rel"))
    Ordering = 6;
  else if (Cursor.atKeyword("seq_cst"))
    Ordering = 7;
  else {
    InvalidAt = Cursor.getIndex();
    return 7;
  }
  Cursor.advance();
  return Ordering;
}

static std::optional<uint32_t> atomicOperation(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<uint32_t>>(Name)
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
      .Case("fmaximumnum", 17)
      .Case("fminimumnum", 18)
      .Case("uinc_wrap", 19)
      .Case("udec_wrap", 20)
      .Case("usub_cond", 21)
      .Case("usub_sat", 22)
      .Default(std::nullopt);
}

static bool expect(TokenCursor &Cursor, TokenKind Kind, llvm::StringRef What) {
  (void)What;
  if (Cursor.consume(Kind))
    return true;
  return false;
}

static std::string parseString(TokenCursor &Cursor) {
  if (!Cursor.at(TokenKind::String) && !Cursor.at(TokenKind::CString))
    return {};
  llvm::StringRef Spelling = Cursor.spelling();
  Cursor.advance();
  if (Spelling.starts_with("c\""))
    Spelling = Spelling.drop_front();
  if (Spelling.size() >= 2 && Spelling.front() == '"' && Spelling.back() == '"')
    Spelling = Spelling.slice(1, Spelling.size() - 1);
  // LLVM string escapes are `\\` and `\XX` with two hexadecimal digits; any
  // other backslash is an ordinary character.
  std::string Result;
  for (size_t I = 0; I != Spelling.size(); ++I) {
    char C = Spelling[I];
    if (C != '\\' || I + 1 == Spelling.size()) {
      Result.push_back(C);
      continue;
    }
    char Next = Spelling[I + 1];
    if (Next == '\\') {
      Result.push_back('\\');
      ++I;
      continue;
    }
    if (I + 2 < Spelling.size() &&
        llvm::isHexDigit(static_cast<unsigned char>(Next)) &&
        llvm::isHexDigit(static_cast<unsigned char>(Spelling[I + 2]))) {
      Result.push_back(static_cast<char>(llvm::hexDigitValue(Next) * 16 +
                                         llvm::hexDigitValue(Spelling[I + 2])));
      I += 2;
      continue;
    }
    Result.push_back(C);
  }
  return Result;
}

static semir::ValueId makeConstantValue(semir::Module &Module,
                                        semir::TypeId Type,
                                        semir::ConstantId Constant) {
  return Module.Values.add(semir::ValueKind::Constant, Type,
                           Constant.getRawEncoding());
}

static std::optional<unsigned> getPredicate(llvm::StringRef Name,
                                            bool IsFloat) {
  if (IsFloat) {
    if (Name == "false")
      return 10;
    if (Name == "oeq")
      return 11;
    if (Name == "ogt")
      return 12;
    if (Name == "oge")
      return 13;
    if (Name == "olt")
      return 14;
    if (Name == "ole")
      return 15;
    if (Name == "one")
      return 16;
    if (Name == "ord")
      return 17;
    if (Name == "ueq")
      return 18;
    if (Name == "ugt")
      return 19;
    if (Name == "uge")
      return 20;
    if (Name == "ult")
      return 21;
    if (Name == "ule")
      return 22;
    if (Name == "une")
      return 23;
    if (Name == "uno")
      return 24;
    if (Name == "true")
      return 25;
    return std::nullopt;
  }
  if (Name == "eq")
    return 0;
  if (Name == "ne")
    return 1;
  if (Name == "ugt")
    return 2;
  if (Name == "uge")
    return 3;
  if (Name == "ult")
    return 4;
  if (Name == "ule")
    return 5;
  if (Name == "sgt")
    return 6;
  if (Name == "sge")
    return 7;
  if (Name == "slt")
    return 8;
  if (Name == "sle")
    return 9;
  return std::nullopt;
}

void InstructionParser::parse(NodeId Node, semir::BlockId Block) {
  Emission = InstructionEmission();
  HasEmission = false;
  parseBody(Node, Block);
  flush();
}

void InstructionParser::flush() {
  if (!HasEmission)
    return;
  HasEmission = false;
  Context.Host.emitInstruction(Emission);
  Emission = InstructionEmission();
}

void InstructionParser::parseBody(NodeId Node, semir::BlockId Block) {
  TokenIndex Begin = Context.Tree.getTokenIndex(Node);
  TokenIndex End = Context.Tree.getEndTokenIndex(Node);
  // Stop the operand grammar before trailing metadata attachments such as
  // ", !dbg !5". The attachment scan in Add still sees the full instruction.
  unsigned Depth = 0;
  for (uint32_t I = Begin.getRawEncoding(); I + 1 <= End.getRawEncoding();
       ++I) {
    TokenKind Kind = Context.Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::LBrace || Kind == TokenKind::Less) {
      ++Depth;
    } else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
      if (Depth != 0)
        --Depth;
    } else if (Depth == 0 && Kind == TokenKind::Comma &&
               Context.Tokens.getToken(TokenIndex(I + 1))
                   .is(TokenKind::MetadataName)) {
      End = TokenIndex(I == Begin.getRawEncoding() ? I : I - 1);
      break;
    }
  }
  TokenCursor Cursor(Context.Tokens, Begin, End);
  auto ParseSyncScope = [&](TokenCursor &Cursor) -> uint32_t {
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
  };

  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> PendingRanges;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> PendingTypeRanges;
  auto ParseAlignment = [&](uint32_t &Alignment, bool &HasAlignment) {
    TokenIndex Location = Cursor.getIndex();
    uint64_t Value = 0;
    Cursor.spelling().getAsInteger(10, Value);
    Cursor.advance();
    HasAlignment = true;
    if (Value == 0 || !llvm::isPowerOf2_64(Value)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction, Location,
                               {"alignment must be a positive power of two"});
      return;
    }
    Alignment = static_cast<uint32_t>(Value);
  };
  auto ParseOrdering = [&]() {
    TokenIndex Invalid;
    uint16_t Ordering = parseAtomicOrdering(Cursor, Invalid);
    if (Invalid.isValid())
      Context.Host.reportError(DiagnosticID::err_invalid_instruction, Invalid,
                               {"expected an atomic ordering"});
    return Ordering;
  };
  auto ParseInstructionType = [&](TokenCursor &Cursor) -> semir::TypeId {
    TokenIndex Begin = Cursor.getIndex();
    TokenIndex Next;
    semir::TypeId Type =
        Context.Host.parseTypeRange(Cursor.getIndex(), Cursor.getEnd(), Next);
    Cursor.advanceTo(Next);
    PendingTypeRanges.push_back({Begin, Cursor.previousIndex()});
    return Type;
  };
  auto ParseInstructionValue = [&](semir::TypeId Type,
                                   TokenCursor &Cursor) -> semir::ValueId {
    TokenIndex Begin = Cursor.getIndex();
    TokenIndex Next;
    semir::ValueId Value = Context.Host.parseValueRange(Type, Cursor.getIndex(),
                                                        Cursor.getEnd(), Next);
    Cursor.advanceTo(Next);
    PendingRanges.push_back({Begin, Cursor.previousIndex()});
    return Value;
  };
  auto ParseInstructionTypedValue =
      [&](TokenCursor &Cursor) -> std::pair<semir::TypeId, semir::ValueId> {
    semir::TypeId Type = ParseInstructionType(Cursor);
    semir::ValueId Value = ParseInstructionValue(Type, Cursor);
    return {Type, Value};
  };
  auto ParseInstructionConstant =
      [&](semir::TypeId Type, TokenCursor &Cursor) -> semir::ConstantId {
    TokenIndex Begin = Cursor.getIndex();
    TokenIndex Next;
    semir::ConstantId Constant = Context.Host.parseConstantRange(
        Type, Cursor.getIndex(), Cursor.getEnd(), Next);
    Cursor.advanceTo(Next);
    PendingRanges.push_back({Begin, Cursor.previousIndex()});
    return Constant;
  };
  std::function<std::string(semir::TypeId)> TypeDisplay =
      [&](semir::TypeId Type) -> std::string {
    if (!Type.isValid())
      return "<invalid>";
    const semir::Type &Record = Context.Module.Types.get(Type);
    switch (Record.Kind) {
    case semir::TypeKind::Integer:
    case semir::TypeKind::Byte:
      return "i" + std::to_string(Record.Data0);
    case semir::TypeKind::Pointer:
      return "ptr";
    case semir::TypeKind::Array:
      return "[" + std::to_string(Record.Data1) + " x " +
             TypeDisplay(semir::TypeId(Record.Data0)) + "]";
    case semir::TypeKind::Vector:
      return "<" + std::to_string(Record.Data1) + " x " +
             TypeDisplay(semir::TypeId(Record.Data0)) + ">";
    case semir::TypeKind::Struct: {
      semir::NameId Name(Record.Data2);
      if (Name.isValid())
        return ("%" + Context.Module.Names.get(Name)).str();
      return "<anonymous struct>";
    }
    default:
      return "non-struct type";
    }
  };
  auto ParseFieldName = [&](TokenCursor &Cursor, std::string &Name) -> bool {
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
  };
  auto MakeIndexValue = [&](semir::TypeId IndexType,
                            uint64_t Index) -> semir::ValueId {
    unsigned Bits = 32;
    if (IndexType.isValid()) {
      const semir::Type &Record = Context.Module.Types.get(IndexType);
      if (Record.Kind == semir::TypeKind::Integer ||
          Record.Kind == semir::TypeKind::Byte)
        Bits = Record.Data0;
      else {
        Context.Host.reportError(DiagnosticID::err_invalid_gep,
                                 Cursor.getIndex(),
                                 {"index must have an integer type, but got '" +
                                  TypeDisplay(IndexType) + "'"});
        IndexType = Context.Module.Types.addInteger(32);
      }
    } else {
      IndexType = Context.Module.Types.addInteger(32);
    }
    semir::ConstantId Constant = Context.Module.Constants.addInteger(
        IndexType, llvm::APInt(Bits, Index));
    return Context.Host.makeConstantValue(IndexType, Constant);
  };
  auto IndexedType = [&](semir::TypeId Type, uint64_t Index) -> semir::TypeId {
    if (!Type.isValid())
      return semir::TypeId();
    const semir::Type &Record = Context.Module.Types.get(Type);
    if (Record.Kind == semir::TypeKind::Struct) {
      if (Index >= Record.Data1)
        return semir::TypeId();
      return Context.Module.Types.getTypeList(Record.Data0,
                                              Record.Data1)[Index];
    }
    if (Record.Kind == semir::TypeKind::Array ||
        Record.Kind == semir::TypeKind::Vector)
      return semir::TypeId(Record.Data0);
    return semir::TypeId();
  };
  // `alloca` of an unsized type would assert inside LLVM when the allocation
  // is built. Reject it here so malformed input produces a diagnostic.
  std::function<bool(semir::TypeId)> IsSizedType = [&](semir::TypeId Id) {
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
      return IsSizedType(semir::TypeId(Record.Data0));
    case semir::TypeKind::Struct:
      if ((Record.Flags & 2) != 0)
        return false;
      for (semir::TypeId Field :
           Context.Module.Types.getTypeList(Record.Data0, Record.Data1))
        if (!IsSizedType(Field))
          return false;
      return true;
    default:
      return true;
    }
  };
  auto ResolveField = [&](semir::TypeId Type, llvm::StringRef Name,
                          TokenIndex Location) -> std::optional<unsigned> {
    if (!Type.isValid() ||
        Context.Module.Types.get(Type).Kind != semir::TypeKind::Struct) {
      Context.Host.reportError(DiagnosticID::err_invalid_field, Location,
                               {Name.str(), TypeDisplay(Type)});
      return std::nullopt;
    }
    std::optional<unsigned> Index =
        semir::findStructFieldIndex(Context.Module, Type, Name);
    if (!Index)
      Context.Host.reportError(DiagnosticID::err_unknown_field, Location,
                               {TypeDisplay(Type), Name.str()});
    return Index;
  };
  auto ParseAggregateIndices = [&](semir::TypeId &Current,
                                   llvm::SmallVectorImpl<unsigned> &Indices) {
    while (Cursor.consume(TokenKind::Comma)) {
      std::string FieldText;
      if (ParseFieldName(Cursor, FieldText)) {
        std::optional<unsigned> Field =
            ResolveField(Current, FieldText, Cursor.previousIndex());
        if (Field) {
          Indices.push_back(*Field);
          Current = IndexedType(Current, *Field);
        } else {
          Indices.push_back(0);
        }
        continue;
      }
      uint64_t Index = 0;
      Cursor.spelling().getAsInteger(10, Index);
      Cursor.advance();
      Indices.push_back(static_cast<unsigned>(Index));
      Current = IndexedType(Current, Index);
    }
  };
  auto IsTypeKeyword = [&]() {
    if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::LBracket) ||
        Cursor.at(TokenKind::LBrace) || Cursor.at(TokenKind::Less))
      return true;
    if (!Cursor.at(TokenKind::Identifier))
      return false;
    llvm::StringRef Word = Cursor.spelling();
    if (Word == "void" || Word == "ptr" || Word == "label" || Word == "token" ||
        Word == "metadata" || Word == "half" || Word == "bfloat" ||
        Word == "float" || Word == "double" || Word == "x86_fp80" ||
        Word == "fp128" || Word == "ppc_fp128" || Word == "str" ||
        Word == "list" || Word == "target")
      return true;
    if (Word.size() > 1 && (Word.front() == 'i' || Word.front() == 'b'))
      return llvm::all_of(Word.drop_front(),
                          [](char C) { return C >= '0' && C <= '9'; });
    return false;
  };
  auto IsValueKeyword = [](llvm::StringRef Word) {
    return llvm::StringSwitch<bool>(Word)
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
  auto AtCallAttribute = [&]() {
    if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::AttrGroup))
      return true;
    if (!Cursor.at(TokenKind::Identifier))
      return false;
    if (Cursor.atKeyword("addrspace") || Cursor.atKeyword("to") ||
        Cursor.atKeyword("unwind") || Cursor.atKeyword("catch") ||
        Cursor.atKeyword("cleanup"))
      return false;
    return !IsValueKeyword(Cursor.spelling()) && !IsTypeKeyword();
  };
  auto SkipBalancedParen = [&]() {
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
  };
  auto ParseCallAttributes =
      [&](llvm::SmallVectorImpl<semir::AttributeId> &Attributes,
          llvm::SmallVectorImpl<std::pair<TokenIndex, TokenIndex>> *Ranges =
              nullptr) {
        while (!Cursor.atEnd() && AtCallAttribute()) {
          TokenIndex Begin = Cursor.getIndex();
          if (Cursor.at(TokenKind::String)) {
            Cursor.advance();
            if (Cursor.consume(TokenKind::Equal) &&
                Cursor.at(TokenKind::String))
              Cursor.advance();
          } else if (Cursor.at(TokenKind::AttrGroup)) {
            Cursor.advance();
          } else {
            llvm::StringRef Name = Cursor.spelling();
            Cursor.advance();
            if (Name == "align" && Cursor.at(TokenKind::Integer))
              Cursor.advance();
            SkipBalancedParen();
          }
          Context.Host.parseAttributeRange(Begin, Cursor.previousIndex(),
                                           Attributes);
          if (Ranges)
            Ranges->push_back({Begin, Cursor.previousIndex()});
        }
      };
  NodeId AttributeListNode;
  for (NodeId Child : Context.Tree.children(Node))
    if (Context.Tree.getNodeKind(Child) == NodeKind::AttributeList)
      AttributeListNode = Child;
  // Attributes before an instruction are conditional-compilation or metadata
  // annotations; they are handled by the meta layer, not by Sema.
  while (Cursor.at(TokenKind::Hash) &&
         Cursor.peek(1).Kind == TokenKind::LBracket) {
    Cursor.advance(2);
    unsigned Depth = 1;
    while (!Cursor.atEnd() && Depth != 0) {
      if (Cursor.at(TokenKind::LBracket))
        ++Depth;
      else if (Cursor.at(TokenKind::RBracket))
        --Depth;
      Cursor.advance();
    }
  }

  std::string ResultName;
  if (Cursor.at(TokenKind::LocalName) &&
      Cursor.peek(1).Kind == TokenKind::Equal) {
    ResultName = stripSigil(Cursor.spelling());
    Cursor.advance(2);
  }

  uint8_t TailCallKind = 0;
  if (Cursor.atKeyword("tail")) {
    TailCallKind = 1;
    Cursor.advance();
  } else if (Cursor.atKeyword("musttail")) {
    TailCallKind = 2;
    Cursor.advance();
  } else if (Cursor.atKeyword("notail")) {
    TailCallKind = 3;
    Cursor.advance();
  }

  uint16_t FastMath = 0;
  bool HasFastMath = parseFastMath(Cursor, FastMath);
  bool StrictFp = false;
  for (semir::AttributeId Id : Context.Function.Attributes)
    if (Context.Module.Names.get(Context.Module.Attributes.get(Id).Name) ==
        "strictfp")
      StrictFp = true;
  bool InheritFastMath = Context.Function.HasFastMathDefaults ||
                         Context.FileFastMathSeen || StrictFp;
  uint16_t InheritedFastMath = StrictFp ? 0
                               : Context.Function.HasFastMathDefaults
                                   ? Context.Function.FastMathFlags
                                   : Context.FileFastMathFlags;

  if (Cursor.atEnd()) {
    Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                             Context.Tree.getTokenIndex(Node),
                             {"missing opcode"});
    return;
  }
  TokenIndex OpcodeToken = Cursor.getIndex();
  llvm::StringRef OpcodeName = Cursor.spelling();
  Cursor.advance();

  auto ReportInvalidInstructionFlags = [&](uint16_t Flags) {
    uint16_t Invalid = Flags & ~allowedInstructionFlags(OpcodeName);
    if (!Invalid)
      return;
    Context.Host.reportError(
        DiagnosticID::err_invalid_instruction, OpcodeToken,
        {("instruction flag '" + firstInstructionFlagName(Invalid) +
          "' is not valid on '" + OpcodeName + "'")
             .str()});
  };

  std::function<semir::MetadataId(TokenCursor &)> ParseMetadataValue;
  ParseMetadataValue = [&](TokenCursor &MetadataCursor) -> semir::MetadataId {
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
                  llvm::dwarf::getOperationEncoding(MetadataCursor.spelling());
              if (Operation != 0) {
                Node.IntOperands.push_back(Operation);
              } else {
                Context.Host.reportError(
                    DiagnosticID::err_unsupported_construct,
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
      llvm::StringRef Text = MetadataCursor.spelling();
      if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
        Text = Text.drop_front().drop_back();
      Node.Name = Module.Names.add(Text);
      MetadataCursor.advance();
      return Module.Metadata.add(Node);
    }
    if (MetadataCursor.at(TokenKind::Exclaim) &&
        MetadataCursor.peek(1).Kind == TokenKind::LBrace) {
      MetadataCursor.advance(2);
      llvm::SmallVector<semir::MetadataId, 4> Operands;
      while (!MetadataCursor.atEnd() && !MetadataCursor.at(TokenKind::RBrace)) {
        Operands.push_back(ParseMetadataValue(MetadataCursor));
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
      llvm::StringRef Text = MetadataCursor.spelling();
      if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
        Text = Text.drop_front().drop_back();
      Node.Name = Module.Names.add(Text);
      MetadataCursor.advance();
      return Module.Metadata.add(Node);
    }
    if (MetadataCursor.at(TokenKind::GlobalName)) {
      semir::Metadata Node;
      Node.Kind = semir::MetadataKind::Global;
      llvm::StringRef Name = MetadataCursor.spelling();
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
        llvm::StringRef Name = MetadataCursor.spelling();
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
  };

  std::function<bool(semir::MetadataId, unsigned)> MetadataHasLocalValue;
  MetadataHasLocalValue = [&](semir::MetadataId Id, unsigned Depth) -> bool {
    if (!Id.isValid() || Depth > 64)
      return false;
    const semir::Metadata &Node = Context.Module.Metadata.get(Id);
    if (Node.Kind == semir::MetadataKind::Value)
      return true;
    for (semir::MetadataId Operand : Node.Operands)
      if (MetadataHasLocalValue(Operand, Depth + 1))
        return true;
    return false;
  };

  auto Add = [&](semir::Opcode Kind, semir::TypeId Type,
                 llvm::ArrayRef<semir::ValueId> Operands, uint16_t Flags = 0,
                 uint16_t ExtraFlags = 0,
                 std::pair<TokenIndex, TokenIndex> TypeRange = {})
      -> InstructionEmission & {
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
        llvm::StringRef KindName =
            Context.Tokens.getSpelling(TokenIndex(I + 1)).drop_front();
        TokenIndex ValueStart(I + 2);
        if (ValueStart.getRawEncoding() > EndToken)
          break;
        TokenCursor MetadataCursor(Context.Tokens, ValueStart,
                                   TokenIndex(EndToken));
        semir::MetadataId Metadata = ParseMetadataValue(MetadataCursor);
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
        if (MetadataHasLocalValue(Metadata, 0)) {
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
  };

  if (OpcodeName == "#") {
    TokenIndex KindToken = Cursor.getIndex();
    if (!Cursor.at(TokenKind::Identifier)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction, KindToken,
                               {"expected a debug record kind after '#'"});
      return;
    }
    llvm::StringRef Kind = Cursor.spelling();
    Cursor.advance();
    if (!Cursor.consume(TokenKind::LParen)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction, KindToken,
                               {"expected '(' after the debug record kind"});
      return;
    }
    semir::Opcode RecordKind;
    if (Kind == "dbg_value")
      RecordKind = semir::Opcode::DbgValue;
    else if (Kind == "dbg_declare")
      RecordKind = semir::Opcode::DbgDeclare;
    else if (Kind == "dbg_label")
      RecordKind = semir::Opcode::DbgLabel;
    else {
      Context.Host.reportError(DiagnosticID::err_unsupported_construct,
                               KindToken,
                               {"debug record '#" + Kind.str() + "'"});
      return;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (RecordKind == semir::Opcode::DbgLabel) {
      Operands.push_back(
          ParseInstructionValue(Context.Module.MetadataType, Cursor));
    } else {
      Operands.push_back(ParseInstructionTypedValue(Cursor).second);
      if (!Cursor.consume(TokenKind::Comma)) {
        Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                                 Cursor.getIndex(),
                                 {"expected ',' in a debug record"});
        return;
      }
      Operands.push_back(
          ParseInstructionValue(Context.Module.MetadataType, Cursor));
      if (!Cursor.consume(TokenKind::Comma)) {
        Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                                 Cursor.getIndex(),
                                 {"expected ',' in a debug record"});
        return;
      }
      Operands.push_back(
          ParseInstructionValue(Context.Module.MetadataType, Cursor));
    }
    if (!Cursor.consume(TokenKind::Comma)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               Cursor.getIndex(),
                               {"expected the debug record location"});
      return;
    }
    Operands.push_back(
        ParseInstructionValue(Context.Module.MetadataType, Cursor));
    if (!Cursor.consume(TokenKind::RParen)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               Cursor.getIndex(),
                               {"expected ')' after a debug record"});
      return;
    }
    InstructionEmission &Inst =
        Add(RecordKind, Context.Module.VoidType, Operands);
    if (!Inst.Metadata.empty())
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, KindToken,
          {"debug records do not accept metadata attachments"});
    // The record arguments are operands, not instruction attachments.
    Inst.Metadata.clear();
    Inst.MetadataRanges.clear();
    return;
  }

  if (OpcodeName == "ret") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (!Cursor.atKeyword("void")) {
      Operands.push_back(ParseInstructionTypedValue(Cursor).second);
    } else {
      Cursor.advance();
    }
    Add(semir::Opcode::Ret, Context.Module.VoidType, Operands);
    return;
  }
  if (OpcodeName == "br") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    bool Conditional = false;
    if (Cursor.atKeyword("label")) {
      Cursor.advance();
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
    } else {
      Conditional = true;
      semir::TypeId ConditionType = ParseInstructionType(Cursor);
      Operands.push_back(ParseInstructionValue(ConditionType, Cursor));
      Cursor.consume(TokenKind::Comma);
      Cursor.consumeKeyword("label");
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
      Cursor.consume(TokenKind::Comma);
      Cursor.consumeKeyword("label");
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
    }
    InstructionEmission &Inst =
        Add(semir::Opcode::Br, Context.Module.VoidType, Operands);
    Inst.Extra0 = Conditional ? 1 : 0;
    return;
  }
  if (OpcodeName == "switch") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    semir::TypeId ConditionType = ParseInstructionType(Cursor);
    Operands.push_back(ParseInstructionValue(ConditionType, Cursor));
    Cursor.consume(TokenKind::Comma);
    Cursor.consumeKeyword("label");
    Operands.push_back(ParseInstructionValue(Context.Module.LabelType, Cursor));
    uint32_t CaseCount = 0;
    if (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        semir::TypeId CaseType = ParseInstructionType(Cursor);
        Operands.push_back(ParseInstructionValue(CaseType, Cursor));
        Cursor.consume(TokenKind::Comma);
        Cursor.consumeKeyword("label");
        Operands.push_back(
            ParseInstructionValue(Context.Module.LabelType, Cursor));
        ++CaseCount;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    InstructionEmission &Inst =
        Add(semir::Opcode::Switch, Context.Module.VoidType, Operands);
    Inst.Extra0 = CaseCount;
    return;
  }
  if (OpcodeName == "unreachable") {
    Add(semir::Opcode::Unreachable, Context.Module.VoidType, {});
    return;
  }
  if (OpcodeName == "indirectbr") {
    semir::TypeId PointerType = ParseInstructionType(Cursor);
    llvm::SmallVector<semir::ValueId, 4> Operands;
    Operands.push_back(ParseInstructionValue(PointerType, Cursor));
    if (Cursor.consume(TokenKind::Comma) &&
        Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (Cursor.atKeyword("label"))
          Cursor.advance();
        Operands.push_back(
            ParseInstructionValue(Context.Module.LabelType, Cursor));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    Add(semir::Opcode::IndirectBr, Context.Module.VoidType, Operands);
    return;
  }
  if (OpcodeName == "va_arg") {
    semir::TypeId PointerType = ParseInstructionType(Cursor);
    semir::ValueId Pointer = ParseInstructionValue(PointerType, Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::TypeId ResultType = ParseInstructionType(Cursor);
    Add(semir::Opcode::VAArg, ResultType, {Pointer});
    return;
  }
  if (OpcodeName == "catchswitch") {
    Cursor.consumeKeyword("within");
    bool HasParent = !Cursor.atKeyword("none");
    semir::ValueId Parent;
    if (HasParent)
      Parent = ParseInstructionValue(Context.Module.TokenType, Cursor);
    else
      Cursor.advance();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (HasParent)
      Operands.push_back(Parent);
    unsigned Handlers = 0;
    if (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (Cursor.atKeyword("label"))
          Cursor.advance();
        Operands.push_back(
            ParseInstructionValue(Context.Module.LabelType, Cursor));
        ++Handlers;
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    Cursor.consumeKeyword("unwind");
    bool HasUnwind = Cursor.consumeKeyword("label");
    if (!HasUnwind) {
      Cursor.consumeKeyword("to");
      Cursor.consumeKeyword("caller");
    }
    if (HasUnwind)
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
    InstructionEmission &Added =
        Add(semir::Opcode::CatchSwitch, Context.Module.TokenType, Operands);
    Added.Extra0 = HasParent ? 1 : 0;
    Added.Extra1 = Handlers;
    Added.Extra2 = HasUnwind ? 1 : 0;
    return;
  }
  if (OpcodeName == "catchpad" || OpcodeName == "cleanuppad") {
    Cursor.consumeKeyword("within");
    bool HasParent = !Cursor.atKeyword("none");
    semir::ValueId Parent;
    if (HasParent)
      Parent = ParseInstructionValue(Context.Module.TokenType, Cursor);
    else
      Cursor.advance();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (HasParent)
      Operands.push_back(Parent);
    if (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        auto Argument = ParseInstructionTypedValue(Cursor);
        Operands.push_back(Argument.second);
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    InstructionEmission &Added =
        Add(OpcodeName == "catchpad" ? semir::Opcode::CatchPad
                                     : semir::Opcode::CleanupPad,
            Context.Module.TokenType, Operands);
    Added.Extra0 = HasParent ? 1 : 0;
    return;
  }
  if (OpcodeName == "catchret") {
    Cursor.consumeKeyword("from");
    semir::ValueId Pad =
        ParseInstructionValue(Context.Module.TokenType, Cursor);
    Cursor.consumeKeyword("to");
    Cursor.consumeKeyword("label");
    semir::ValueId Destination =
        ParseInstructionValue(Context.Module.LabelType, Cursor);
    Add(semir::Opcode::CatchRet, Context.Module.VoidType, {Pad, Destination});
    return;
  }
  if (OpcodeName == "cleanupret") {
    Cursor.consumeKeyword("from");
    semir::ValueId Pad =
        ParseInstructionValue(Context.Module.TokenType, Cursor);
    Cursor.consumeKeyword("unwind");
    bool HasUnwind = Cursor.consumeKeyword("label");
    if (!HasUnwind) {
      if (Cursor.consumeKeyword("to"))
        Cursor.consumeKeyword("caller");
    }
    llvm::SmallVector<semir::ValueId, 4> Operands = {Pad};
    if (HasUnwind)
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
    auto Added =
        Add(semir::Opcode::CleanupRet, Context.Module.VoidType, Operands);
    Added.Extra0 = HasUnwind ? 1 : 0;
    return;
  }

  if (OpcodeName == "resume") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    Operands.push_back(ParseInstructionTypedValue(Cursor).second);
    Add(semir::Opcode::Resume, Context.Module.VoidType, Operands);
    return;
  }
  if (OpcodeName == "landingpad") {
    semir::TypeId Type = ParseInstructionType(Cursor);
    bool Cleanup = false;
    if (Cursor.atKeyword("cleanup")) {
      Cleanup = true;
      Cursor.advance();
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    llvm::SmallVector<unsigned, 4> ClauseKinds;
    while (Cursor.atKeyword("catch") || Cursor.atKeyword("filter")) {
      bool Filter = Cursor.atKeyword("filter");
      Cursor.advance();
      Operands.push_back(ParseInstructionTypedValue(Cursor).second);
      ClauseKinds.push_back(Filter ? 1 : 0);
    }
    InstructionEmission &Added = Add(semir::Opcode::LandingPad, Type, Operands);
    Added.Extra0 = Cleanup ? 1 : 0;
    Added.Indices.append(ClauseKinds.begin(), ClauseKinds.end());
    return;
  }
  if (OpcodeName == "icmp" || OpcodeName == "fcmp") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    uint16_t InlineFlags = 0;
    if (OpcodeName == "fcmp" && parseFastMath(Cursor, InlineFlags)) {
      FastMath |= InlineFlags;
      HasFastMath = true;
    }
    TokenIndex PredicateToken = Cursor.getIndex();
    llvm::StringRef PredicateName = Cursor.spelling();
    Cursor.advance();
    semir::TypeId OperandType = ParseInstructionType(Cursor);
    semir::ValueId Lhs = ParseInstructionValue(OperandType, Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::ValueId Rhs = ParseInstructionValue(OperandType, Cursor);
    semir::TypeId ResultType = Context.Module.Types.addInteger(1);
    auto Predicate = getPredicate(PredicateName, OpcodeName == "fcmp");
    if (!Predicate) {
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, PredicateToken,
          {(OpcodeName + " predicate '" + PredicateName + "'").str()});
      return;
    }
    InstructionEmission &Inst =
        Add(OpcodeName == "icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
            ResultType, {Lhs, Rhs}, Flags);
    Inst.Predicate = static_cast<uint16_t>(*Predicate);
    return;
  }

  if (OpcodeName == "alloca") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    TokenIndex AllocatedTypeLocation = Cursor.getIndex();
    semir::TypeId AllocatedType = ParseInstructionType(Cursor);
    if (!IsSizedType(AllocatedType)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               AllocatedTypeLocation,
                               {"alloca requires a sized type"});
      return;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    uint32_t ExtraAlignment = 0;
    bool HasAlignment = false;
    unsigned AddressSpace = 0;
    bool FirstOperand = true;
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        ParseAlignment(ExtraAlignment, HasAlignment);
      } else if (Cursor.atKeyword("addrspace")) {
        Cursor.advance();
        expect(Cursor, TokenKind::LParen, "(");
        if (Cursor.at(TokenKind::Integer)) {
          uint64_t Value = 0;
          Cursor.spelling().getAsInteger(10, Value);
          AddressSpace = static_cast<unsigned>(Value);
        }
        Cursor.advance();
        expect(Cursor, TokenKind::RParen, ")");
      } else if (FirstOperand) {
        auto Typed = ParseInstructionTypedValue(Cursor);
        Operands.push_back(Typed.second);
        FirstOperand = false;
      } else {
        break;
      }
    }
    semir::TypeId Pointer = Context.Module.Types.addPointer(AddressSpace);
    InstructionEmission &Inst =
        Add(semir::Opcode::Alloca, Pointer, Operands, Flags);
    Inst.Extra0 = AllocatedType.getRawEncoding();
    Inst.Alignment = ExtraAlignment;
    Inst.HasAlignment = HasAlignment;
    return;
  }
  if (OpcodeName == "fence") {
    uint32_t Scope = ParseSyncScope(Cursor);
    uint16_t Ordering = ParseOrdering();
    InstructionEmission &Added =
        Add(semir::Opcode::Fence, Context.Module.VoidType, {});
    Added.Predicate = Ordering;
    Added.Extra1 = Scope;
    return;
  }
  if (OpcodeName == "atomicrmw") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    uint32_t Operation = 0;
    if (std::optional<uint32_t> ParsedOperation =
            atomicOperation(Cursor.spelling())) {
      Operation = *ParsedOperation;
    } else {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               Cursor.getIndex(),
                               {"expected a binary operation in atomicrmw"});
      return;
    }
    Cursor.advance();
    semir::TypeId PointerType = ParseInstructionType(Cursor);
    semir::ValueId Pointer = ParseInstructionValue(PointerType, Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Value = ParseInstructionTypedValue(Cursor);
    uint32_t Scope = ParseSyncScope(Cursor);
    uint16_t Ordering = ParseOrdering();
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    if (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        ParseAlignment(Alignment, HasAlignment);
      }
    }
    InstructionEmission &Added = Add(semir::Opcode::AtomicRMW, Value.first,
                                     {Pointer, Value.second}, Flags);
    Added.Extra0 = Operation;
    Added.Predicate = Ordering;
    Added.Extra1 = Scope;
    Added.Alignment = Alignment;
    Added.HasAlignment = HasAlignment;
    return;
  }
  if (OpcodeName == "cmpxchg") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    bool Weak = false;
    if (Cursor.atKeyword("weak")) {
      Weak = true;
      Cursor.advance();
    }
    uint16_t ExtraFlags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(ExtraFlags);
    Flags |= ExtraFlags;
    semir::TypeId PointerType = ParseInstructionType(Cursor);
    semir::ValueId Pointer = ParseInstructionValue(PointerType, Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Compare = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Replacement = ParseInstructionTypedValue(Cursor);
    uint32_t Scope = ParseSyncScope(Cursor);
    uint16_t Success = ParseOrdering();
    uint16_t Failure = Success;
    if (Cursor.at(TokenKind::Identifier))
      Failure = ParseOrdering();
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    if (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        ParseAlignment(Alignment, HasAlignment);
      }
    }
    semir::TypeId ResultType = Context.Module.Types.addStruct(
        {Compare.first, Context.Module.Types.addInteger(1)}, false,
        semir::NameId());
    InstructionEmission &Added =
        Add(semir::Opcode::CmpXchg, ResultType,
            {Pointer, Compare.second, Replacement.second}, Flags);
    Added.Predicate = Success;
    Added.Extra0 = Failure;
    Added.Extra1 = Weak ? 1 : 0;
    Added.Extra2 = Scope;
    Added.Alignment = Alignment;
    Added.HasAlignment = HasAlignment;
    return;
  }

  if (OpcodeName == "load") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    semir::TypeId ResultType = ParseInstructionType(Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::TypeId PointerType = ParseInstructionType(Cursor);
    semir::ValueId Pointer = ParseInstructionValue(PointerType, Cursor);
    uint32_t Scope = semir::NameId::Invalid;
    uint16_t Ordering = 7;
    if (Flags & FlagAtomic) {
      Scope = ParseSyncScope(Cursor);
      Ordering = ParseOrdering();
    }
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        ParseAlignment(Alignment, HasAlignment);
      } else if (Cursor.atKeyword("!dbg")) {
        Cursor.advance(2);
      } else {
        break;
      }
    }
    InstructionEmission &Inst =
        Add(semir::Opcode::Load, ResultType, {Pointer}, Flags);
    Inst.Alignment = Alignment;
    Inst.HasAlignment = HasAlignment;
    Inst.Predicate = Ordering;
    Inst.Extra1 = Scope;
    return;
  }
  if (OpcodeName == "store") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    auto Typed = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::TypeId PointerType = ParseInstructionType(Cursor);
    semir::ValueId Pointer = ParseInstructionValue(PointerType, Cursor);
    uint32_t Scope = semir::NameId::Invalid;
    uint16_t Ordering = 7;
    if (Flags & FlagAtomic) {
      Scope = ParseSyncScope(Cursor);
      Ordering = ParseOrdering();
    }
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        ParseAlignment(Alignment, HasAlignment);
      } else if (Cursor.atKeyword("!dbg")) {
        Cursor.advance(2);
      } else {
        break;
      }
    }
    InstructionEmission &Inst =
        Add(semir::Opcode::Store, Context.Module.VoidType,
            {Typed.second, Pointer}, Flags);
    Inst.Alignment = Alignment;
    Inst.HasAlignment = HasAlignment;
    Inst.Predicate = Ordering;
    Inst.Extra1 = Scope;
    return;
  }
  if (OpcodeName == "getelementptr") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    semir::TypeId SourceType = ParseInstructionType(Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::TypeId PointerType = ParseInstructionType(Cursor);
    llvm::SmallVector<semir::ValueId, 4> Operands;
    Operands.push_back(ParseInstructionValue(PointerType, Cursor));
    semir::TypeId CurrentType = SourceType;
    bool FirstIndex = true;
    while (Cursor.consume(TokenKind::Comma)) {
      TokenIndex FieldLocation = Cursor.getIndex();
      std::string FieldText;
      if (ParseFieldName(Cursor, FieldText)) {
        if (FirstIndex) {
          Context.Host.reportError(
              DiagnosticID::err_invalid_gep, FieldLocation,
              {"a field designator requires a preceding struct index"});
          FirstIndex = false;
          continue;
        }
        std::optional<unsigned> Field =
            ResolveField(CurrentType, FieldText, FieldLocation);
        if (Field) {
          Operands.push_back(
              MakeIndexValue(Context.Module.Types.addInteger(32), *Field));
          PendingRanges.push_back({FieldLocation, Cursor.previousIndex()});
          CurrentType = IndexedType(CurrentType, *Field);
        }
        FirstIndex = false;
        continue;
      }
      semir::TypeId IndexType = ParseInstructionType(Cursor);
      if (Cursor.at(TokenKind::Dot)) {
        FieldLocation = Cursor.getIndex();
        if (ParseFieldName(Cursor, FieldText)) {
          if (FirstIndex) {
            Context.Host.reportError(
                DiagnosticID::err_invalid_gep, FieldLocation,
                {"a field designator requires a preceding struct index"});
          } else {
            std::optional<unsigned> Field =
                ResolveField(CurrentType, FieldText, FieldLocation);
            if (Field) {
              Operands.push_back(MakeIndexValue(IndexType, *Field));
              PendingRanges.push_back({FieldLocation, Cursor.previousIndex()});
              CurrentType = IndexedType(CurrentType, *Field);
            }
          }
          FirstIndex = false;
          continue;
        }
      }
      semir::ValueId IndexValue = ParseInstructionValue(IndexType, Cursor);
      Operands.push_back(IndexValue);
      if (!FirstIndex) {
        const semir::Value &IndexRecord = Context.Module.Values.get(IndexValue);
        if (IndexRecord.Kind == semir::ValueKind::Constant) {
          const semir::Constant &Constant =
              Context.Module.Constants.get(semir::ConstantId(IndexRecord.Data));
          if (Constant.Kind == semir::ConstantKind::Integer) {
            CurrentType =
                IndexedType(CurrentType,
                            Context.Module.Constants
                                .getInteger(semir::ConstantId(IndexRecord.Data))
                                .getZExtValue());
          } else {
            CurrentType = semir::TypeId();
          }
        } else {
          CurrentType = semir::TypeId();
        }
      }
      FirstIndex = false;
    }
    semir::TypeId ResultType = Context.Module.Types.addPointer(0);
    InstructionEmission &Inst =
        Add(semir::Opcode::GetElementPtr, ResultType, Operands, Flags);
    Inst.Extra0 = SourceType.getRawEncoding();
    return;
  }

  if (OpcodeName == "phi") {
    uint16_t InlineFlags = 0;
    if (parseFastMath(Cursor, InlineFlags)) {
      FastMath |= InlineFlags;
      HasFastMath = true;
    }
    semir::TypeId Type = ParseInstructionType(Cursor);
    llvm::SmallVector<semir::ValueId, 4> Operands;
    while (Cursor.consume(TokenKind::LBracket)) {
      semir::ValueId Incoming = ParseInstructionValue(Type, Cursor);
      Cursor.consume(TokenKind::Comma);
      semir::ValueId BlockValue =
          ParseInstructionValue(Context.Module.LabelType, Cursor);
      expect(Cursor, TokenKind::RBracket, "]");
      Operands.push_back(Incoming);
      Operands.push_back(BlockValue);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Add(semir::Opcode::Phi, Type, Operands);
    return;
  }
  if (OpcodeName == "select") {
    uint16_t InlineFlags = 0;
    if (parseFastMath(Cursor, InlineFlags)) {
      FastMath |= InlineFlags;
      HasFastMath = true;
    }
    semir::TypeId ConditionType = ParseInstructionType(Cursor);
    semir::ValueId Condition = ParseInstructionValue(ConditionType, Cursor);
    Cursor.consume(TokenKind::Comma);
    auto TrueValue = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto FalseValue = ParseInstructionTypedValue(Cursor);
    Add(semir::Opcode::Select, TrueValue.first,
        {Condition, TrueValue.second, FalseValue.second});
    return;
  }
  if (OpcodeName == "call" || OpcodeName == "invoke" ||
      OpcodeName == "callbr") {
    if (TailCallKind != 0 && OpcodeName != "call") {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               OpcodeToken,
                               {"tail call kind is only valid on 'call'"});
      TailCallKind = 0;
    }
    uint16_t InlineFastMath = 0;
    if (parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    uint16_t CallingConv = 0;
    while (!Cursor.atEnd()) {
      llvm::StringRef Convention = Cursor.spelling();
      if (Convention == "cc") {
        Cursor.advance();
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        CallingConv = static_cast<uint16_t>(Value);
        Cursor.advance();
        continue;
      }
      auto Named = parseCallingConvName(Convention);
      if (Named) {
        CallingConv = *Named;
        Cursor.advance();
        continue;
      }
      // Anything else is either a return attribute or the start of the return
      // type. An identifier in neither position is a misspelled convention;
      // report it instead of treating it as a string attribute.
      if (Cursor.at(TokenKind::Identifier) &&
          !isKnownAttributeName(Convention) && !IsTypeKeyword() &&
          !IsValueKeyword(Convention) && !Cursor.atKeyword("addrspace")) {
        std::string Message = "unknown calling convention '";
        Message += Convention.str();
        Message += "'";
        Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                                 Cursor.getIndex(), {Message});
        Cursor.advance();
      }
      break;
    }
    llvm::SmallVector<semir::AttributeId, 4> ReturnAttributes;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
        ReturnAttributeRanges;
    ParseCallAttributes(ReturnAttributes, &ReturnAttributeRanges);
    uint32_t CallAddressSpace = ~0u;
    TokenIndex AddressSpaceIndex = Cursor.getIndex();
    if (Cursor.atKeyword("addrspace")) {
      Cursor.advance();
      expect(Cursor, TokenKind::LParen, "(");
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        CallAddressSpace = static_cast<uint32_t>(Value);
        Cursor.advance();
      }
      expect(Cursor, TokenKind::RParen, ")");
      if (OpcodeName == "callbr") {
        Context.Host.reportError(
            DiagnosticID::err_unsupported_construct, AddressSpaceIndex,
            {"addrspace on callbr (LLVM 24 does not support it)"});
        CallAddressSpace = ~0u;
      }
    }
    semir::TypeId ReturnType = ParseInstructionType(Cursor);
    llvm::SmallVector<semir::ValueId, 4> Operands;
    llvm::SmallVector<semir::TypeId, 4> ArgumentTypes;
    llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 4>, 2>
        ArgumentAttributes;
    llvm::SmallVector<llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>,
                      0>
        ArgumentAttributeRanges;
    llvm::SmallVector<semir::TypeId, 4> ExplicitParamTypes;
    bool ExplicitVarArg = false;
    bool HasExplicitType = false;
    if (Context.Module.Types.get(ReturnType).Kind ==
        semir::TypeKind::Function) {
      const semir::Type &FunctionType = Context.Module.Types.get(ReturnType);
      HasExplicitType = true;
      ReturnType = semir::TypeId(FunctionType.Data0);
      if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName) ||
          Cursor.atKeyword("asm")) {
        ExplicitVarArg = (FunctionType.Flags & 1) != 0;
        ExplicitParamTypes.append(
            Context.Module.Types
                .getTypeList(FunctionType.Data1, FunctionType.Data2)
                .begin(),
            Context.Module.Types
                .getTypeList(FunctionType.Data1, FunctionType.Data2)
                .end());
      } else {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
          if (Cursor.at(TokenKind::Ellipsis)) {
            ExplicitVarArg = true;
            Cursor.advance();
            continue;
          }
          ExplicitParamTypes.push_back(ParseInstructionType(Cursor));
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        Cursor.consume(TokenKind::RParen);
      }
    }
    auto IsFloatingPointType = [&](semir::TypeId Type) {
      const semir::Type &Record = Context.Module.Types.get(Type);
      if (Record.Kind == semir::TypeKind::Float)
        return true;
      if (Record.Kind != semir::TypeKind::Vector)
        return false;
      return Context.Module.Types.get(semir::TypeId(Record.Data0)).Kind ==
             semir::TypeKind::Float;
    };
    if (HasFastMath && !IsFloatingPointType(ReturnType)) {
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, OpcodeToken,
          {"fast-math flags require a floating-point return type"});
      FastMath = 0;
      HasFastMath = false;
    }
    if (!HasExplicitType && Cursor.consume(TokenKind::LParen)) {
      HasExplicitType = true;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (Cursor.at(TokenKind::Ellipsis)) {
          ExplicitVarArg = true;
          Cursor.advance();
          continue;
        }
        ExplicitParamTypes.push_back(ParseInstructionType(Cursor));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      expect(Cursor, TokenKind::RParen, ")");
    }
    semir::TypeId CalleeType;
    semir::FunctionId DirectCallee;
    bool ArgumentsParsed = false;
    bool IndirectCallee = false;
    if (Cursor.atKeyword("asm")) {
      TokenIndex AsmLocation = Cursor.getIndex();
      PendingRanges.push_back({AsmLocation, AsmLocation});
      Cursor.advance();
      bool SideEffects = false;
      while (!Cursor.atEnd()) {
        if (Cursor.atKeyword("sideeffect")) {
          SideEffects = true;
          Cursor.advance();
        } else if (Cursor.atKeyword("alignstack") ||
                   Cursor.atKeyword("inteldialect") ||
                   Cursor.atKeyword("unwind")) {
          // SemIR stores only the side-effect bit of an inline asm constant,
          // and lowering passes no align-stack, dialect, or can-throw flag.
          // Reject the modifier until the constant carries all four bits.
          std::string Message = "inline assembly modifier '";
          Message += Cursor.spelling().str();
          Message += "'";
          Context.Host.reportError(DiagnosticID::err_unsupported,
                                   Cursor.getIndex(), {Message});
          Cursor.advance();
        } else {
          break;
        }
      }
      std::string AsmString = parseString(Cursor);
      Cursor.consume(TokenKind::Comma);
      std::string Constraints = parseString(Cursor);
      llvm::SmallVector<semir::TypeId, 4> ArgumentTypes;
      if (Cursor.consume(TokenKind::LParen)) {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
          semir::TypeId ArgumentType = ParseInstructionType(Cursor);
          llvm::SmallVector<semir::AttributeId, 4> Attributes;
          llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
              AttributeRanges;
          ParseCallAttributes(Attributes, &AttributeRanges);
          semir::ValueId ArgumentValue =
              ParseInstructionValue(ArgumentType, Cursor);
          ArgumentTypes.push_back(ArgumentType);
          Operands.push_back(ArgumentValue);
          ArgumentAttributes.push_back(std::move(Attributes));
          ArgumentAttributeRanges.push_back(std::move(AttributeRanges));
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        expect(Cursor, TokenKind::RParen, ")");
      }
      CalleeType =
          Context.Module.Types.addFunction(ReturnType, ArgumentTypes, false);
      Context.Host.validateInlineAsm(CalleeType, Constraints, AsmLocation);
      Operands.insert(Operands.begin(),
                      makeConstantValue(Context.Module, CalleeType,
                                        Context.Module.Constants.addInlineAsm(
                                            CalleeType, AsmString, Constraints,
                                            SideEffects)));
      ArgumentsParsed = true;
    } else if (Cursor.at(TokenKind::GlobalName) ||
               Cursor.at(TokenKind::LocalName)) {
      TokenIndex CalleeIndex = Cursor.getIndex();
      bool CalleeIsLocal = Cursor.at(TokenKind::LocalName);
      std::string CalleeName = stripSigil(Cursor.spelling()).str();
      TokenIndex CalleeNameIndex = Cursor.getIndex();
      Context.Host.validateIntrinsicTarget(
          CalleeName, Context.Host.functionTargetCPU(),
          Context.Host.functionTargetFeatures(), CalleeNameIndex);
      PendingRanges.insert(PendingRanges.begin(),
                           {CalleeNameIndex, CalleeNameIndex});
      Cursor.advance();
      llvm::SmallVector<semir::TypeId, 4> TemplateTypeArgs;
      llvm::SmallVector<semir::ConstantId, 4> TemplateValueArgs;
      bool IsTemplateCall = false;
      if (Cursor.at(TokenKind::Less) && Context.Host.hasTemplate(CalleeName)) {
        IsTemplateCall = true;
        Cursor.advance();
        size_t ParamIndex = 0;
        while (
            Context.Host.templateParamIsType(CalleeName, ParamIndex) ||
            Context.Host.templateParamType(CalleeName, ParamIndex).isValid()) {
          if (Context.Host.templateParamIsType(CalleeName, ParamIndex)) {
            TemplateTypeArgs.push_back(ParseInstructionType(Cursor));
          } else {
            semir::TypeId ValueType =
                Context.Host.templateParamType(CalleeName, ParamIndex);
            if (!ValueType.isValid())
              ValueType = Context.Module.Types.addInteger(64);
            if (Context.Module.Types.get(ValueType).Kind ==
                semir::TypeKind::Integer) {
              TokenIndex Begin = Cursor.getIndex();
              TokenIndex Next;
              semir::ConstantId Constant =
                  Context.Host.parseTemplateIntExpression(
                      ValueType, Cursor.getIndex(), Cursor.getEnd(), Next);
              Cursor.advanceTo(Next);
              PendingRanges.push_back({Begin, Cursor.previousIndex()});
              TemplateValueArgs.push_back(Constant);
            } else {
              TemplateValueArgs.push_back(
                  ParseInstructionConstant(ValueType, Cursor));
            }
          }
          ++ParamIndex;
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        if (!Cursor.at(TokenKind::Greater)) {
          Context.Host.reportError(DiagnosticID::err_template_too_many_args,
                                   CalleeNameIndex, {CalleeName});
          unsigned Depth = 0;
          while (!Cursor.atEnd()) {
            if (Cursor.at(TokenKind::Less))
              ++Depth;
            else if (Cursor.at(TokenKind::Greater)) {
              if (Depth == 0) {
                Cursor.advance();
                break;
              }
              --Depth;
            }
            Cursor.advance();
          }
        } else {
          Cursor.advance();
        }
      } else if (Cursor.at(TokenKind::Less)) {
        Context.Host.reportError(DiagnosticID::err_template_not_template,
                                 CalleeNameIndex, {CalleeName});
        unsigned Depth = 0;
        do {
          if (Cursor.at(TokenKind::Less))
            ++Depth;
          else if (Cursor.at(TokenKind::Greater))
            --Depth;
          Cursor.advance();
        } while (!Cursor.atEnd() && Depth != 0);
      }
      if (CalleeIsLocal) {
        semir::ValueId Value =
            Context.Host.lookupValue(CalleeName, CalleeIndex, ReturnType);
        Operands.push_back(Value);
        CalleeType = Context.Module.Values.get(Value).Type;
        IndirectCallee = true;
      } else if (Cursor.at(TokenKind::LParen)) {
        semir::FunctionId ResolvedFunction;
        if (IsTemplateCall) {
          ResolvedFunction = Context.Host.instantiateTemplate(
              CalleeName, TemplateTypeArgs, TemplateValueArgs, CalleeNameIndex);
        }
        semir::FunctionId Fit = IsTemplateCall
                                    ? semir::FunctionId()
                                    : Context.Host.findFunction(CalleeName);
        if (IsTemplateCall) {
          if (ResolvedFunction.isValid()) {
            DirectCallee = ResolvedFunction;
            semir::Function &Callee =
                Context.Module.Functions[ResolvedFunction.getRawEncoding()];
            CalleeType = Callee.Type;
            Operands.push_back(
                makeConstantValue(Context.Module, Callee.Type,
                                  Context.Module.Constants.addFunction(
                                      Callee.Type, ResolvedFunction)));
          } else {
            CalleeType = Context.Module.Types.addFunction(ReturnType, {}, true);
            Operands.push_back(
                makeConstantValue(Context.Module, CalleeType,
                                  Context.Module.Constants.addSimple(
                                      semir::ConstantKind::Undef, CalleeType)));
          }
        } else if (!Fit.isValid()) {
          semir::FunctionId Deferred =
              Context.Host.findOrCreateDeferredFunction(CalleeName, ReturnType,
                                                        CalleeIndex);
          if (Deferred.isValid()) {
            DirectCallee = Deferred;
            semir::Function &Callee =
                Context.Module.Functions[Deferred.getRawEncoding()];
            CalleeType = Callee.Type;
            Operands.push_back(makeConstantValue(
                Context.Module, Callee.Type,
                Context.Module.Constants.addFunction(Callee.Type, Deferred)));
          } else {
            Context.Host.reportError(DiagnosticID::err_unknown_symbol,
                                     CalleeIndex, {CalleeName});
            CalleeType = Context.Module.Types.addFunction(ReturnType, {}, true);
            Operands.push_back(
                makeConstantValue(Context.Module, CalleeType,
                                  Context.Module.Constants.addSimple(
                                      semir::ConstantKind::Undef, CalleeType)));
          }
        } else {
          DirectCallee = Fit;
          semir::Function &Callee =
              Context.Module.Functions[Fit.getRawEncoding()];
          CalleeType = Callee.Type;
          Operands.push_back(makeConstantValue(
              Context.Module, CalleeType,
              Context.Module.Constants.addFunction(Callee.Type, Fit)));
        }
      } else {
        semir::ValueId Value =
            Context.Host.lookupValue(CalleeName, CalleeIndex, ReturnType);
        Operands.push_back(Value);
        CalleeType = Context.Module.Values.get(Value).Type;
        IndirectCallee = true;
      }
    } else {
      Context.Host.reportError(DiagnosticID::err_expected_global,
                               Cursor.getIndex(), {});
      return;
    }
    if (!ArgumentsParsed && Cursor.consume(TokenKind::LParen)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        semir::TypeId ArgumentType = ParseInstructionType(Cursor);
        llvm::SmallVector<semir::AttributeId, 4> Attributes;
        llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> AttributeRanges;
        ParseCallAttributes(Attributes, &AttributeRanges);
        ArgumentTypes.push_back(ArgumentType);
        Operands.push_back(ParseInstructionValue(ArgumentType, Cursor));
        ArgumentAttributes.push_back(std::move(Attributes));
        ArgumentAttributeRanges.push_back(std::move(AttributeRanges));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      expect(Cursor, TokenKind::RParen, ")");
    }
    // Store the call-site function type written in the instruction.  LLVM
    // permits a call whose written signature differs from the callee's
    // declaration, treating the callee as a pointer with that signature.
    // Variadic declarations are the exception: the callee's `...` is part of
    // the call type, so keep the declaration signature when no explicit type
    // was written.
    bool UseDeclaredSignature = false;
    if (DirectCallee.isValid() && !IndirectCallee && !HasExplicitType) {
      const semir::Function &Callee =
          Context.Module.Functions[DirectCallee.getRawEncoding()];
      const semir::Type &Signature = Context.Module.Types.get(Callee.Type);
      UseDeclaredSignature = !Callee.IsPlaceholder &&
                             Signature.Kind == semir::TypeKind::Function &&
                             (Signature.Flags & 1) != 0;
    }
    if (!UseDeclaredSignature && (IndirectCallee || DirectCallee.isValid())) {
      llvm::SmallVector<semir::TypeId, 4> ParameterTypes;
      if (HasExplicitType) {
        ParameterTypes.append(ExplicitParamTypes.begin(),
                              ExplicitParamTypes.end());
      } else {
        // Do not derive parameter types from the operand values: a global
        // object operand has pointer type in LLVM IR even when its definition
        // is an array or struct.
        ParameterTypes.append(ArgumentTypes.begin(), ArgumentTypes.end());
      }
      CalleeType = Context.Module.Types.addFunction(ReturnType, ParameterTypes,
                                                    ExplicitVarArg);
    }
    uint32_t ArgumentCount = static_cast<uint32_t>(Operands.size() - 1);
    // invoke and callbr place call-site attributes before the destination
    // labels; call allows attributes after operand bundles and handles them
    // below.
    llvm::SmallVector<semir::AttributeId, 4> EarlyCallAttributes;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
        EarlyCallAttributeRanges;
    if (OpcodeName != "call")
      ParseCallAttributes(EarlyCallAttributes, &EarlyCallAttributeRanges);
    llvm::SmallVector<
        std::pair<semir::NameId, llvm::SmallVector<semir::ValueId, 4>>, 0>
        Bundles;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> BundleRanges;
    while (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (!Cursor.at(TokenKind::String))
          break;
        TokenIndex BundleStart = Cursor.getIndex();
        std::string Tag = parseString(Cursor);
        llvm::SmallVector<semir::ValueId, 4> Inputs;
        if (Cursor.consume(TokenKind::LParen)) {
          while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
            Inputs.push_back(ParseInstructionTypedValue(Cursor).second);
            if (!Cursor.consume(TokenKind::Comma))
              break;
          }
          expect(Cursor, TokenKind::RParen, ")");
        }
        Bundles.push_back({Context.Module.Names.add(Tag), std::move(Inputs)});
        BundleRanges.push_back({BundleStart, Cursor.previousIndex()});
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    InstructionEmission *Inst = nullptr;
    if (OpcodeName == "call") {
      Inst = &Add(semir::Opcode::Call, ReturnType, Operands);
    } else if (OpcodeName == "invoke") {
      Cursor.consumeKeyword("to");
      Cursor.consumeKeyword("label");
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
      Cursor.consumeKeyword("unwind");
      Cursor.consumeKeyword("label");
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
      Inst = &Add(semir::Opcode::Invoke, ReturnType, Operands);
    } else {
      Cursor.consumeKeyword("to");
      if (Cursor.atKeyword("label"))
        Cursor.advance();
      Operands.push_back(
          ParseInstructionValue(Context.Module.LabelType, Cursor));
      if (Cursor.consume(TokenKind::LBracket)) {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
          if (Cursor.atKeyword("label"))
            Cursor.advance();
          Operands.push_back(
              ParseInstructionValue(Context.Module.LabelType, Cursor));
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        Cursor.consume(TokenKind::RBracket);
      }
      Inst = &Add(semir::Opcode::CallBr, ReturnType, Operands);
    }
    if (Inst) {
      Inst->ReturnAttributes = ReturnAttributes;
      Inst->ReturnAttributeRanges = std::move(ReturnAttributeRanges);
      Inst->ArgumentAttributes = std::move(ArgumentAttributes);
      Inst->ArgumentAttributeRanges = std::move(ArgumentAttributeRanges);
      for (semir::AttributeId Attribute : EarlyCallAttributes)
        Inst->Attributes.push_back(Attribute);
      Inst->AttributeRanges.append(EarlyCallAttributeRanges.begin(),
                                   EarlyCallAttributeRanges.end());
    }
    for (auto &Bundle : Bundles)
      Inst->Bundles.push_back({Bundle.first, std::move(Bundle.second)});
    Inst->BundleRanges = std::move(BundleRanges);
    Inst->Extra0 = CalleeType.getRawEncoding();
    Inst->Extra1 = ArgumentCount;
    Inst->CallingConv = CallingConv;
    Inst->TailCallKind = TailCallKind;
    Inst->CallAddressSpace = CallAddressSpace;
    // Call-site attributes.
    while (!Cursor.atEnd()) {
      if (Cursor.at(TokenKind::Hash) || Cursor.at(TokenKind::AttrGroup) ||
          Cursor.at(TokenKind::String) ||
          (Cursor.at(TokenKind::Identifier) &&
           isKnownAttributeName(Cursor.spelling()))) {
        llvm::SmallVector<semir::AttributeId, 4> CallAttributes;
        llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
            CallAttributeRanges;
        ParseCallAttributes(CallAttributes, &CallAttributeRanges);
        for (semir::AttributeId Attribute : CallAttributes)
          Inst->Attributes.push_back(Attribute);
        Inst->AttributeRanges.append(CallAttributeRanges.begin(),
                                     CallAttributeRanges.end());
        break;
      }
      if (Cursor.atKeyword("!dbg")) {
        Cursor.advance(2);
        continue;
      }
      Cursor.advance();
    }
    return;
  }

  static const llvm::StringMap<semir::Opcode> BinaryOps = {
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
  auto BinaryIt = BinaryOps.find(OpcodeName);
  if (BinaryIt != BinaryOps.end()) {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    uint16_t InlineFastMath = 0;
    if (parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    semir::TypeId Type = ParseInstructionType(Cursor);
    semir::ValueId Lhs = ParseInstructionValue(Type, Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::ValueId Rhs = ParseInstructionValue(Type, Cursor);
    Add(BinaryIt->second, Type, {Lhs, Rhs}, Flags);
    return;
  }
  if (OpcodeName == "fneg") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    uint16_t InlineFastMath = 0;
    if (parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    semir::TypeId Type = ParseInstructionType(Cursor);
    semir::ValueId Operand = ParseInstructionValue(Type, Cursor);
    Add(semir::Opcode::FNeg, Type, {Operand}, Flags);
    return;
  }

  static const llvm::StringMap<semir::Opcode> CastOps = {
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
  auto CastIt = CastOps.find(OpcodeName);
  if (CastIt != CastOps.end()) {
    // Conversions to floating point accept fast-math flags before their
    // instruction flags, as in `uitofp nsz nneg i32 %x to float`.
    uint16_t InlineFastMath = 0;
    if ((OpcodeName == "fptrunc" || OpcodeName == "fpext" ||
         OpcodeName == "uitofp" || OpcodeName == "sitofp") &&
        parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    uint16_t Flags = parseInstructionFlags(Cursor);
    ReportInvalidInstructionFlags(Flags);
    semir::TypeId SourceType = ParseInstructionType(Cursor);
    semir::ValueId Operand = ParseInstructionValue(SourceType, Cursor);
    Cursor.consumeKeyword("to");
    TokenIndex TargetBegin = Cursor.getIndex();
    semir::TypeId TargetType = ParseInstructionType(Cursor);
    Add(CastIt->second, TargetType, {Operand}, Flags, 0,
        {TargetBegin, Cursor.previousIndex()});
    return;
  }

  if (OpcodeName == "bitextract") {
    semir::TypeId ResultType = ParseInstructionType(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Source = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Offset = ParseInstructionTypedValue(Cursor);
    Add(semir::Opcode::BitExtract, ResultType, {Source.second, Offset.second});
    return;
  }
  if (OpcodeName == "bitinsert") {
    auto Base = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Value = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Offset = ParseInstructionTypedValue(Cursor);
    Add(semir::Opcode::BitInsert, Base.first,
        {Base.second, Value.second, Offset.second});
    return;
  }
  if (OpcodeName == "extractelement") {
    auto Vector = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Index = ParseInstructionTypedValue(Cursor);
    const semir::Type &VectorType = Context.Module.Types.get(Vector.first);
    semir::TypeId Element(VectorType.Data0);
    Add(semir::Opcode::ExtractElement, Element, {Vector.second, Index.second});
    return;
  }
  if (OpcodeName == "insertelement") {
    auto Vector = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Value = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Index = ParseInstructionTypedValue(Cursor);
    Add(semir::Opcode::InsertElement, Vector.first,
        {Vector.second, Value.second, Index.second});
    return;
  }
  if (OpcodeName == "shufflevector") {
    auto First = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Second = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Mask = ParseInstructionTypedValue(Cursor);
    const semir::Type &MaskType = Context.Module.Types.get(Mask.first);
    semir::TypeId Element(Context.Module.Types.get(First.first).Data0);
    semir::TypeId Result =
        Context.Module.Types.addVector(Element, MaskType.Data1, false);
    Add(semir::Opcode::ShuffleVector, Result,
        {First.second, Second.second, Mask.second});
    return;
  }
  if (OpcodeName == "extractvalue") {
    auto Aggregate = ParseInstructionTypedValue(Cursor);
    llvm::SmallVector<semir::ValueId, 4> Operands = {Aggregate.second};
    llvm::SmallVector<unsigned, 4> Indices;
    semir::TypeId CurrentType = Aggregate.first;
    ParseAggregateIndices(CurrentType, Indices);
    InstructionEmission &Inst =
        Add(semir::Opcode::ExtractValue, CurrentType, Operands);
    Inst.Indices.append(Indices.begin(), Indices.end());
    Inst.Extra0 = Indices.empty() ? 0 : Indices[0];
    return;
  }
  if (OpcodeName == "insertvalue") {
    auto Aggregate = ParseInstructionTypedValue(Cursor);
    Cursor.consume(TokenKind::Comma);
    auto Element = ParseInstructionTypedValue(Cursor);
    llvm::SmallVector<semir::ValueId, 4> Operands = {Aggregate.second,
                                                     Element.second};
    llvm::SmallVector<unsigned, 4> Indices;
    semir::TypeId CurrentType = Aggregate.first;
    ParseAggregateIndices(CurrentType, Indices);
    InstructionEmission &Inst =
        Add(semir::Opcode::InsertValue, Aggregate.first, Operands);
    Inst.Indices.append(Indices.begin(), Indices.end());
    Inst.Extra0 = Indices.empty() ? 0 : Indices[0];
    return;
  }

  if (OpcodeName == "freeze") {
    auto Operand = ParseInstructionTypedValue(Cursor);
    Add(semir::Opcode::Freeze, Operand.first, {Operand.second});
    return;
  }

  Context.Host.reportError(DiagnosticID::err_unsupported,
                           Context.Tree.getTokenIndex(Node),
                           {("instruction '" + OpcodeName + "'").str()});
}

} // namespace pllvm
