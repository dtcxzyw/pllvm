// SPDX-License-Identifier: Apache-2.0
#include "InstructionParserInternal.h"

#include "pllvm/Syntax/Attributes.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/MathExtras.h"

#include <optional>
#include <string>

namespace pllvm::detail {

llvm::StringRef stripSigil(llvm::StringRef Name) {
  if (!Name.empty() && (Name.front() == '%' || Name.front() == '@' ||
                        Name.front() == '$' || Name.front() == '!'))
    return Name.drop_front();
  return Name;
}

static uint16_t fastMathFlagForName(llvm::StringRef Name) {
  return llvm::StringSwitch<uint16_t>(Name)
      .Case("fast", FMFFast)
      .Case("nnan", FMFNoNaNs)
      .Case("ninf", FMFNoInfs)
      .Case("nsz", FMFNoSignedZeros)
      .Case("arcp", FMFAllowReciprocal)
      .Case("contract", FMFAllowContract)
      .Case("afn", FMFApproxFunc)
      .Case("reassoc", FMFReassoc)
      .Default(0);
}

static bool parseFastMathFlags(TokenCursor &Cursor, uint16_t &Flags) {
  bool Any = false;
  if (Cursor.atKeyword("none")) {
    Flags = 0;
    Cursor.advance();
    return true;
  }
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
    uint16_t Flag = Cursor.at(TokenKind::Identifier)
                        ? fastMathFlagForName(Cursor.spelling())
                        : 0;
    if (!Flag) {
      Cursor.advance();
      continue;
    }
    Flags |= Flag;
    Any = true;
    Cursor.advance();
  }
  return Any;
}

bool parseFastMath(TokenCursor &Cursor, uint16_t &Flags) {
  if (Cursor.atKeyword("fastmath") &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    Cursor.advance(2);
    bool Parsed = parseFastMathFlags(Cursor, Flags);
    Cursor.consume(TokenKind::RParen);
    return Parsed;
  }
  bool Any = false;
  while (Cursor.at(TokenKind::Identifier)) {
    uint16_t Flag = fastMathFlagForName(Cursor.spelling());
    if (!Flag)
      break;
    Flags |= Flag;
    Any = true;
    Cursor.advance();
  }
  return Any;
}

/// LLVM 24's textual calling convention names. Keep this table in sync with
/// the function-definition table in Sema.
std::optional<uint16_t> parseCallingConvName(llvm::StringRef Name) {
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

static uint16_t instructionFlagForName(llvm::StringRef Name) {
  return llvm::StringSwitch<uint16_t>(Name)
      .Case("nuw", FlagNUW)
      .Case("nsw", FlagNSW)
      .Case("exact", FlagExact)
      .Case("inbounds", FlagInBounds)
      .Case("volatile", FlagVolatile)
      .Case("inalloca", FlagInAlloca)
      .Case("swifterror", FlagSwiftError)
      .Case("atomic", FlagAtomic)
      .Case("nusw", FlagNUSW)
      .Case("nneg", FlagNNeg)
      .Case("disjoint", FlagDisjoint)
      .Case("samesign", FlagSameSign)
      .Case("elementwise", FlagElementwise)
      .Default(0);
}

uint16_t parseInstructionFlags(TokenCursor &Cursor) {
  uint16_t Flags = 0;
  while (Cursor.at(TokenKind::Identifier)) {
    uint16_t Flag = instructionFlagForName(Cursor.spelling());
    if (!Flag)
      break;
    Flags |= Flag;
    Cursor.advance();
  }
  return Flags;
}

/// Instruction flags that LLVM IR accepts for each opcode.
uint16_t allowedInstructionFlags(llvm::StringRef Opcode) {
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

llvm::StringRef firstInstructionFlagName(uint16_t Flags) {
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
bool allowsFastMath(semir::Opcode Kind) {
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

bool isFloatingPointType(semir::Module &Module, semir::TypeId Type) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Float)
    return true;
  if (Record.Kind != semir::TypeKind::Vector)
    return false;
  return Module.Types.get(semir::TypeId(Record.Data0)).Kind ==
         semir::TypeKind::Float;
}

uint16_t parseAtomicOrdering(TokenCursor &Cursor, TokenIndex &InvalidAt) {
  InvalidAt = TokenIndex();
  uint16_t Ordering = Cursor.at(TokenKind::Identifier)
                          ? llvm::StringSwitch<uint16_t>(Cursor.spelling())
                                .Case("unordered", 1)
                                .Case("monotonic", 2)
                                .Case("acquire", 4)
                                .Case("release", 5)
                                .Case("acq_rel", 6)
                                .Case("seq_cst", 7)
                                .Default(0)
                          : 0;
  if (Ordering == 0) {
    InvalidAt = Cursor.getIndex();
    return 7;
  }
  Cursor.advance();
  return Ordering;
}

std::optional<uint32_t> atomicOperation(llvm::StringRef Name) {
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

bool expect(TokenCursor &Cursor, TokenKind Kind, llvm::StringRef What) {
  (void)What;
  if (Cursor.consume(Kind))
    return true;
  return false;
}

std::string parseString(TokenCursor &Cursor) {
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

semir::ValueId makeConstantValue(semir::Module &Module, semir::TypeId Type,
                                 semir::ConstantId Constant) {
  return Module.Values.add(semir::ValueKind::Constant, Type,
                           Constant.getRawEncoding());
}

std::optional<unsigned> getPredicate(llvm::StringRef Name, bool IsFloat) {
  if (IsFloat)
    return llvm::StringSwitch<std::optional<unsigned>>(Name)
        .Case("false", 10)
        .Case("oeq", 11)
        .Case("ogt", 12)
        .Case("oge", 13)
        .Case("olt", 14)
        .Case("ole", 15)
        .Case("one", 16)
        .Case("ord", 17)
        .Case("ueq", 18)
        .Case("ugt", 19)
        .Case("uge", 20)
        .Case("ult", 21)
        .Case("ule", 22)
        .Case("une", 23)
        .Case("uno", 24)
        .Case("true", 25)
        .Default(std::nullopt);
  return llvm::StringSwitch<std::optional<unsigned>>(Name)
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
      .Default(std::nullopt);
}

} // namespace pllvm::detail
