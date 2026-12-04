// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Sema/Sema.h"

#include "pllvm/CodeGen/CImport.h"
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/IR.h"
#include "pllvm/Meta/Engine.h"
#include "pllvm/Meta/Interpreter.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Meta/Reflection.h"
#include "pllvm/Meta/ValueABI.h"
#include "pllvm/Parse/ConstantParser.h"
#include "pllvm/Parse/InstructionParser.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Parse/TypeParser.h"

#include "pllvm/Support/Config.h"
#include "pllvm/Support/Mangling.h"
#include "pllvm/Support/Version.h"
#include "pllvm/Syntax/Attributes.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"

#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/FloatingPointMode.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/TargetSelect.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>

namespace pllvm {

static bool isMetadataNodeKind(semir::MetadataKind Kind) {
  switch (Kind) {
  case semir::MetadataKind::Node:
  case semir::MetadataKind::DistinctNode:
  case semir::MetadataKind::Debug:
  case semir::MetadataKind::DIExpression:
    return true;
  default:
    return false;
  }
}

static void addRequiredFeature(llvm::SmallVectorImpl<llvm::StringRef> &Features,
                               llvm::StringRef Feature) {
  for (llvm::StringRef Existing : Features)
    if (Existing == Feature)
      return;
  Features.push_back(Feature);
}

static llvm::SmallVector<llvm::StringRef, 2>
explicitIntrinsicFeatures(llvm::StringRef Name, llvm::StringRef Arch) {
  llvm::SmallVector<llvm::StringRef, 2> Features;
  if (Arch == "x86") {
    if (Name.starts_with("llvm.x86.rdrand."))
      addRequiredFeature(Features, "rdrnd");
    else if (Name.starts_with("llvm.x86.pclmul"))
      addRequiredFeature(Features, "pclmul");
    else if (Name.starts_with("llvm.x86.sha"))
      addRequiredFeature(Features, "sha");
    else if (Name.starts_with("llvm.x86.monitorx"))
      addRequiredFeature(Features, "mwaitx");
  } else if (Arch == "aarch64") {
    if (Name.starts_with("llvm.aarch64.crc32"))
      addRequiredFeature(Features, "crc");
    else if (Name.starts_with("llvm.aarch64.crypto.sha1") ||
             Name.starts_with("llvm.aarch64.crypto.sha256"))
      addRequiredFeature(Features, "sha2");
    else if (Name.starts_with("llvm.aarch64.crypto.sha512"))
      addRequiredFeature(Features, "sha3");
    else if (Name.starts_with("llvm.aarch64.crypto.pmull"))
      addRequiredFeature(Features, "aes");
    else if (Name.starts_with("llvm.aarch64.crypto.sm3"))
      addRequiredFeature(Features, "sm4");
  } else if (Arch == "arm") {
    if (Name.starts_with("llvm.arm.crc32"))
      addRequiredFeature(Features, "crc");
    else if (Name.starts_with("llvm.arm.cmse."))
      addRequiredFeature(Features, "8msecext");
    else if (Name.starts_with("llvm.arm.vcvt"))
      addRequiredFeature(Features, "vfp3");
    else if (Name.starts_with("llvm.arm.qadd") ||
             Name.starts_with("llvm.arm.qsub") ||
             Name.starts_with("llvm.arm.qasx") ||
             Name.starts_with("llvm.arm.qsax") ||
             Name.starts_with("llvm.arm.sadd") ||
             Name.starts_with("llvm.arm.sasx") ||
             Name.starts_with("llvm.arm.ssax") ||
             Name.starts_with("llvm.arm.shadd") ||
             Name.starts_with("llvm.arm.shasx") ||
             Name.starts_with("llvm.arm.shsax") ||
             Name.starts_with("llvm.arm.shsub") ||
             Name.starts_with("llvm.arm.ssub") ||
             Name.starts_with("llvm.arm.ssat") ||
             Name.starts_with("llvm.arm.smla") ||
             Name.starts_with("llvm.arm.smls") ||
             Name.starts_with("llvm.arm.smul") ||
             Name.starts_with("llvm.arm.smu") ||
             Name.starts_with("llvm.arm.sxtab16") ||
             Name.starts_with("llvm.arm.sxtb16") ||
             Name.starts_with("llvm.arm.uadd") ||
             Name.starts_with("llvm.arm.uasx") ||
             Name.starts_with("llvm.arm.usax") ||
             Name.starts_with("llvm.arm.uhadd") ||
             Name.starts_with("llvm.arm.uhasx") ||
             Name.starts_with("llvm.arm.uhsax") ||
             Name.starts_with("llvm.arm.uhsub") ||
             Name.starts_with("llvm.arm.uqadd") ||
             Name.starts_with("llvm.arm.uqsub") ||
             Name.starts_with("llvm.arm.usad8") ||
             Name.starts_with("llvm.arm.usada8") ||
             Name.starts_with("llvm.arm.usub") ||
             Name.starts_with("llvm.arm.uxtab16") ||
             Name.starts_with("llvm.arm.uxtb16"))
      addRequiredFeature(Features, "dsp");
  } else if (Arch == "ppc") {
    if (Name.starts_with("llvm.ppc.aes."))
      addRequiredFeature(Features, "crypto");
    else if (Name.starts_with("llvm.ppc.bcd"))
      addRequiredFeature(Features, "isa-v206-instructions");
    else if (Name.starts_with("llvm.ppc.darn"))
      addRequiredFeature(Features, "isa-v30-instructions");
    else if (Name.starts_with("llvm.ppc.galois") ||
             Name.starts_with("llvm.ppc.cfuged") ||
             Name.starts_with("llvm.ppc.pdepd") ||
             Name.starts_with("llvm.ppc.pextd") ||
             Name.starts_with("llvm.ppc.setb") ||
             Name.starts_with("llvm.ppc.cntlzdm") ||
             Name.starts_with("llvm.ppc.cnttzdm"))
      addRequiredFeature(Features, "isa-v31-instructions");
    else if (Name.starts_with("llvm.ppc.tbegin") ||
             Name.starts_with("llvm.ppc.tend") ||
             Name.starts_with("llvm.ppc.tabort") ||
             Name.starts_with("llvm.ppc.tcheck") ||
             Name.starts_with("llvm.ppc.treclaim") ||
             Name.starts_with("llvm.ppc.trechkpt") ||
             Name.starts_with("llvm.ppc.tresume") ||
             Name.starts_with("llvm.ppc.tsuspend") ||
             Name.starts_with("llvm.ppc.ttest") ||
             Name.starts_with("llvm.ppc.tsr"))
      addRequiredFeature(Features, "htm");
    else if (Name.starts_with("llvm.ppc.xs") || Name.starts_with("llvm.ppc.xx"))
      addRequiredFeature(Features, "vsx");
    else if (Name.starts_with("llvm.ppc.dm"))
      addRequiredFeature(Features, "isa-future-instructions");
  } else if (Arch == "loongarch") {
    if (Name.starts_with("llvm.loongarch.lam"))
      addRequiredFeature(Features, "lam-bh");
    else if (Name.starts_with("llvm.loongarch.ld.seq.sa") ||
             Name.starts_with("llvm.loongarch.st.seq.sa"))
      addRequiredFeature(Features, "ld-seq-sa");
  } else if (Arch == "hexagon") {
    if (Name.starts_with("llvm.hexagon.V"))
      addRequiredFeature(Features, "hvx");
  } else if (Arch == "ve") {
    if (Name.starts_with("llvm.ve."))
      addRequiredFeature(Features, "vpu");
  } else if (Arch == "nvvm") {
    if (Name.starts_with("llvm.nvvm.tcgen05."))
      addRequiredFeature(Features, "sm_100a");
    else if (Name.starts_with("llvm.nvvm.wgmma."))
      addRequiredFeature(Features, "sm_90a");
    else if (Name.starts_with("llvm.nvvm.mma."))
      addRequiredFeature(Features, "sm_80");
    else if (Name.starts_with("llvm.nvvm.ldmatrix."))
      addRequiredFeature(Features, "sm_75");
    else if (Name.starts_with("llvm.nvvm.cp.async.bulk."))
      addRequiredFeature(Features, "sm_90");
    else if (Name.starts_with("llvm.nvvm.cp.async."))
      addRequiredFeature(Features, "sm_80");
    else if (Name.starts_with("llvm.nvvm.elect.sync") ||
             Name.starts_with("llvm.nvvm.cluster") ||
             Name.starts_with("llvm.nvvm.mapa") ||
             Name.starts_with("llvm.nvvm.barrier.cluster") ||
             Name.starts_with("llvm.nvvm.tensormap") ||
             Name.starts_with("llvm.nvvm.red.async") ||
             Name.starts_with("llvm.nvvm.st.async") ||
             Name.starts_with("llvm.nvvm.griddepcontrol"))
      addRequiredFeature(Features, "sm_90");
    else
      addRequiredFeature(Features, "sm_20");
  } else if (Arch == "amdgcn") {
    if (Name.starts_with("llvm.amdgcn.mfma."))
      addRequiredFeature(Features, "gfx9-insts");
    else if (Name.starts_with("llvm.amdgcn.wmma."))
      addRequiredFeature(Features, "gfx11-insts");
    else if (Name.starts_with("llvm.amdgcn.fp8"))
      addRequiredFeature(Features, "fp8-insts");
    else if (Name.starts_with("llvm.amdgcn.fp4"))
      addRequiredFeature(Features, "fp4-cvt-scale-insts");
    else if (Name.starts_with("llvm.amdgcn.image."))
      addRequiredFeature(Features, "image-insts");
  } else if (Arch == "riscv") {
    if (Name.starts_with("llvm.riscv.v"))
      addRequiredFeature(Features, "v");
    else if (Name.starts_with("llvm.riscv.aes"))
      addRequiredFeature(Features, "zkne");
    else if (Name.starts_with("llvm.riscv.sha"))
      addRequiredFeature(Features, "zknh");
    else if (Name.starts_with("llvm.riscv.sm3") ||
             Name.starts_with("llvm.riscv.sm4"))
      addRequiredFeature(Features, "zks");
    else if (Name.starts_with("llvm.riscv.clmul"))
      addRequiredFeature(Features, "zbc");
    else if (Name.starts_with("llvm.riscv.brev8") ||
             Name.starts_with("llvm.riscv.bitrev") ||
             Name.starts_with("llvm.riscv.shfl") ||
             Name.starts_with("llvm.riscv.unshfl") ||
             Name.starts_with("llvm.riscv.pack") ||
             Name.starts_with("llvm.riscv.zip") ||
             Name.starts_with("llvm.riscv.unzip") ||
             Name.starts_with("llvm.riscv.orc"))
      addRequiredFeature(Features, "zbkb");
    else if (Name.starts_with("llvm.riscv.aadd") ||
             Name.starts_with("llvm.riscv.aaddu") ||
             Name.starts_with("llvm.riscv.asub") ||
             Name.starts_with("llvm.riscv.asubu"))
      addRequiredFeature(Features, "xandesperf");
  } else if (Arch == "wasm") {
    if (Name.starts_with("llvm.wasm.relaxed.")) {
      addRequiredFeature(Features, "relaxed-simd");
    } else if (Name.starts_with("llvm.wasm.memory.atomic")) {
      addRequiredFeature(Features, "atomics");
    } else if (Name.starts_with("llvm.wasm.table.")) {
      addRequiredFeature(Features, "reference-types");
    } else if (Name.starts_with("llvm.wasm.catch") ||
               Name.starts_with("llvm.wasm.throw") ||
               Name.starts_with("llvm.wasm.rethrow") ||
               Name.starts_with("llvm.wasm.get.exception") ||
               Name.starts_with("llvm.wasm.get.ehselector") ||
               Name.starts_with("llvm.wasm.landingpad.index") ||
               Name.starts_with("llvm.wasm.lsda")) {
      addRequiredFeature(Features, "exception-handling");
    } else if (Name.starts_with("llvm.wasm.ref.") ||
               Name.starts_with("llvm.wasm.funcref") ||
               Name.starts_with("llvm.wasm.externref")) {
      addRequiredFeature(Features, "reference-types");
    } else if (Name.starts_with("llvm.wasm.memory.copy") ||
               Name.starts_with("llvm.wasm.memory.fill") ||
               Name.starts_with("llvm.wasm.memory.init") ||
               Name.starts_with("llvm.wasm.data.drop") ||
               Name.starts_with("llvm.wasm.elem.drop")) {
      addRequiredFeature(Features, "bulk-memory");
    } else if (!Name.starts_with("llvm.wasm.memory.grow") &&
               !Name.starts_with("llvm.wasm.memory.size") &&
               !Name.starts_with("llvm.wasm.tls.") &&
               !Name.starts_with("llvm.wasm.returnaddress")) {
      addRequiredFeature(Features, "simd128");
    }
  }
  return Features;
}

namespace {

enum FastMathFlag : uint16_t {
  FMFNone = 0,
  FMFReassoc = 1 << 0,
  FMFNoNaNs = 1 << 1,
  FMFNoInfs = 1 << 2,
  FMFNoSignedZeros = 1 << 3,
  FMFAllowReciprocal = 1 << 4,
  FMFAllowContract = 1 << 5,
  FMFApproxFunc = 1 << 6,
  FMFFast = FMFReassoc | FMFNoNaNs | FMFNoInfs | FMFNoSignedZeros |
            FMFAllowReciprocal | FMFAllowContract | FMFApproxFunc,
};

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
  TokenIndex peekIndex(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      Index = End.getRawEncoding();
    return TokenIndex(Index);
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
  const TokenizedBuffer &getTokens() const { return *Tokens; }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

} // namespace

static std::string unquote(llvm::StringRef Text) {
  if (Text.starts_with("c\""))
    Text = Text.drop_front(1);
  if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"') {
    std::string Result;
    for (size_t I = 1; I + 1 < Text.size(); ++I) {
      char C = Text[I];
      if (C == '\\' && I + 2 < Text.size()) {
        char First = Text[I + 1];
        char Second = Text[I + 2];
        if (First == '\\' || First == '"') {
          Result.push_back(First);
          I += 1;
          continue;
        }
        if (llvm::isHexDigit(First) && llvm::isHexDigit(Second)) {
          auto Hex = [](char H) -> unsigned {
            if (H >= '0' && H <= '9')
              return static_cast<unsigned>(H - '0');
            if (H >= 'a' && H <= 'f')
              return static_cast<unsigned>(H - 'a' + 10);
            return static_cast<unsigned>(H - 'A' + 10);
          };
          Result.push_back(static_cast<char>(Hex(First) * 16 + Hex(Second)));
          I += 2;
          continue;
        }
      }
      Result.push_back(C);
    }
    return Result;
  }
  return Text.str();
}

static bool isCIdentifier(llvm::StringRef Name) {
  if (Name.empty())
    return false;
  auto Starts = [](char C) {
    return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || C == '_';
  };
  auto Continues = [&](char C) { return Starts(C) || (C >= '0' && C <= '9'); };
  if (!Starts(Name.front()))
    return false;
  return llvm::all_of(Name.drop_front(), Continues);
}

static bool isCKeyword(llvm::StringRef Name) {
  static constexpr llvm::StringLiteral Keywords[] = {
      "auto",       "break",     "case",           "char",
      "const",      "continue",  "default",        "do",
      "double",     "else",      "enum",           "extern",
      "float",      "for",       "goto",           "if",
      "inline",     "int",       "long",           "register",
      "restrict",   "return",    "short",          "signed",
      "sizeof",     "static",    "struct",         "switch",
      "typedef",    "union",     "unsigned",       "void",
      "volatile",   "while",     "_Alignas",       "_Alignof",
      "_Atomic",    "_Bool",     "_Complex",       "_Generic",
      "_Imaginary", "_Noreturn", "_Static_assert", "_Thread_local",
      "alignas",    "alignof",   "bool",           "constexpr",
      "false",      "nullptr",   "static_assert",  "thread_local",
      "true",       "typeof",    "typeof_unqual"};
  return llvm::is_contained(Keywords, Name);
}

static bool isReservedCName(llvm::StringRef Name) {
  if (Name.starts_with("_pllvm_"))
    return true;
  if (Name.starts_with("__"))
    return true;
  return Name.size() >= 2 && Name.front() == '_' && Name[1] >= 'A' &&
         Name[1] <= 'Z';
}

static bool isValidCName(llvm::StringRef Name) {
  return isCIdentifier(Name) && !isCKeyword(Name) && !isReservedCName(Name);
}

static std::string cNameKind(llvm::StringRef Attribute) {
  if (Attribute == "c_struct")
    return "a C struct";
  if (Attribute == "c_union")
    return "a C union";
  if (Attribute == "c_enum")
    return "a C enum";
  return "a C typedef";
}

static std::string stripSigil(llvm::StringRef Text) {
  if (!Text.empty() && (Text.front() == '@' || Text.front() == '%' ||
                        Text.front() == '$' || Text.front() == '!'))
    Text = Text.drop_front();
  return unquote(Text);
}

/// Calls stripSigil but avoids materializing the name when it is unquoted,
/// which is the common case for operand names.  Quoted names are unescaped
/// into \p Storage and the returned view points at it.
static llvm::StringRef stripSigilRef(llvm::StringRef Text,
                                     std::string &Storage) {
  if (!Text.empty() && (Text.front() == '@' || Text.front() == '%' ||
                        Text.front() == '$' || Text.front() == '!'))
    Text = Text.drop_front();
  if (Text.starts_with("c\"") ||
      (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')) {
    Storage = unquote(Text);
    return Storage;
  }
  return Text;
}

static bool isIntegerTypeName(llvm::StringRef Name) {
  if (Name.size() < 2 || Name[0] != 'i')
    return false;
  return llvm::all_of(Name.drop_front(),
                      [](char C) { return llvm::isDigit(C); });
}

static bool isByteTypeName(llvm::StringRef Name) {
  if (Name.size() < 2 || Name[0] != 'b')
    return false;
  return llvm::all_of(Name.drop_front(),
                      [](char C) { return llvm::isDigit(C); });
}

static bool isFloatTypeName(llvm::StringRef Name) {
  return Name == "half" || Name == "bfloat" || Name == "float" ||
         Name == "double" || Name == "x86_fp80" || Name == "fp128" ||
         Name == "ppc_fp128";
}

static bool isKnownTemplateConstraint(llvm::StringRef Name) {
  return llvm::StringSwitch<bool>(Name)
      .Cases({"any", "integer", "float", "ptr", "numeric", "scalar", "vector",
              "aggregate", "sized"},
             true)
      .Default(false);
}

static bool isTypeStart(const Token &Token) {
  switch (Token.Kind) {
  case TokenKind::LocalName:
  case TokenKind::LBracket:
  case TokenKind::LBrace:
  case TokenKind::Less:
    return true;
  case TokenKind::Identifier:
    return true;
  default:
    return false;
  }
}

static semir::FloatKind getFloatKind(llvm::StringRef Name) {
  if (Name == "half")
    return semir::FloatKind::Half;
  if (Name == "bfloat")
    return semir::FloatKind::BFloat;
  if (Name == "float")
    return semir::FloatKind::Float;
  if (Name == "x86_fp80")
    return semir::FloatKind::X86_FP80;
  if (Name == "fp128")
    return semir::FloatKind::FP128;
  if (Name == "ppc_fp128")
    return semir::FloatKind::PPC_FP128;
  return semir::FloatKind::Double;
}

static const llvm::fltSemantics &getFloatSemantics(semir::FloatKind Kind) {
  switch (Kind) {
  case semir::FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case semir::FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case semir::FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case semir::FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case semir::FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case semir::FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  case semir::FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  }
  llvm_unreachable("unknown float kind");
}

static std::optional<unsigned> getPredicate(llvm::StringRef Name, bool IsFloat);

/// LLVM requires every explicit alignment to be a non-zero power of two.
static bool isValidAlignment(uint64_t Value) {
  return Value != 0 && llvm::isPowerOf2_64(Value);
}

/// A getelementptr index is an integer or a vector of integers.
static bool isIntegerIndexType(const semir::Module &Module,
                               semir::TypeId Type) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Integer)
    return true;
  return Record.Kind == semir::TypeKind::Vector &&
         Module.Types.get(semir::TypeId(Record.Data0)).Kind ==
             semir::TypeKind::Integer;
}

/// A named type that has not had its body parsed yet.  Its record still looks
/// like an opaque structure, so literal compatibility is checked after the
/// body is resolved.
static bool isUnresolvedNamedType(const semir::Module &Module,
                                  semir::TypeId Type) {
  if (!Type.isValid())
    return false;
  const semir::Type &Record = Module.Types.get(Type);
  return Record.Kind == semir::TypeKind::Struct && (Record.Flags & 2) != 0;
}

/// Parses an LLVM integer literal into an APInt with exactly \p Width bits.
static llvm::APInt parseMetadataInteger(llvm::StringRef Text, unsigned Width) {
  bool Negative = Text.consume_front("-");
  llvm::APInt Value;
  if (Text.getAsInteger(0, Value))
    return llvm::APInt(Width, 0);
  if (Negative)
    Value = -Value;
  return Negative ? Value.sextOrTrunc(Width) : Value.zextOrTrunc(Width);
}

/// Fills \p Children with the direct children of \p Id in source order.  The
/// caller reuses one buffer so lowering a function does not allocate a fresh
/// child list for every basic block.
static void collectChildNodes(const ParseTree &Tree, NodeId Id,
                              llvm::SmallVectorImpl<NodeId> &Children) {
  Children.clear();
  uint32_t Parent = Id.getRawEncoding();
  uint32_t ParentStart = Parent - Tree.getNode(Id).SubtreeSize + 1;
  for (uint32_t Cursor = Parent; Cursor > ParentStart;) {
    uint32_t Child = Cursor - 1;
    Children.push_back(NodeId(Child));
    Cursor = Child - Tree.getNode(NodeId(Child)).SubtreeSize + 1;
  }
  std::reverse(Children.begin(), Children.end());
}

struct Sema::Impl : codegen::CImportHooks,
                    meta::InterpreterHost,
                    InstructionParserHost,
                    TypeParserHost {
  SourceManager &SourceManagerRef;
  ParsedFile &Parsed;
  ParsedFile *ActiveFile = nullptr;

  ParsedFile &syntax() { return ActiveFile ? *ActiveFile : Parsed; }
  const ParsedFile &syntax() const { return ActiveFile ? *ActiveFile : Parsed; }
  DiagnosticEngine &Diagnostics;
  SemaOptions Options;
  /// Pointer width of the effective target, computed once because type size
  /// and alignment queries are frequent.
  unsigned PointerWidth = 32;
  semir::Module Module;
  Config ConfigData;

  codegen::CImporter &getCImporter() {
    if (!CImporterState) {
      codegen::CImportOptions ImportOptions;
      ImportOptions.TargetTriple = Options.TargetTriple;
      ImportOptions.SourceDirectory = Options.SourceDirectory;
      ImportOptions.IncludePaths.append(Options.CIncludePaths.begin(),
                                        Options.CIncludePaths.end());
      ImportOptions.SystemIncludePaths.append(
          Options.CSystemIncludePaths.begin(),
          Options.CSystemIncludePaths.end());
      ImportOptions.Defines.append(Options.CDefines.begin(),
                                   Options.CDefines.end());
      ImportOptions.Standard = Options.CStandard;
      ImportOptions.CacheDir = Options.CCacheDir;
      ImportOptions.Verbose = Options.Verbose;
      CImporterState = std::make_unique<codegen::CImporter>(
          Module, std::move(ImportOptions), *this, Diagnostics);
    }
    return *CImporterState;
  }

  struct TemplateDef;
  meta::Interpreter &getMetaInterpreter() {
    if (!MetaInterpreter)
      MetaInterpreter = std::make_unique<meta::Interpreter>(*this, Diagnostics);
    return *MetaInterpreter;
  }

  const MetaFunctionDefinition *
  findMetaFunction(llvm::StringRef Name) const override {
    auto Found = MetaFunctions.find(Name);
    return Found == MetaFunctions.end() ? nullptr : &Found->second;
  }

  std::optional<llvm::APInt>
  findMetaConstant(llvm::StringRef Name) const override {
    const ConstValue *Binding = findLocalConst(Name);
    if (!Binding) {
      auto Found = ConstValues.find(Name);
      if (Found != ConstValues.end())
        Binding = &Found->second;
    }
    if (!Binding)
      return std::nullopt;
    const semir::Constant &Constant = Module.Constants.get(Binding->Value);
    if (Constant.Kind != semir::ConstantKind::Integer)
      return std::nullopt;
    return Module.Constants.getInteger(Binding->Value);
  }

  semir::TypeId parseTypeRange(TokenIndex Begin, TokenIndex End,
                               TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    semir::TypeId Type = parseType(Cursor);
    Next = Cursor.getIndex();
    return Type;
  }
  semir::ValueId parseValueRange(semir::TypeId Type, TokenIndex Begin,
                                 TokenIndex End, TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    semir::ValueId Value = parseValue(Type, Cursor);
    Next = Cursor.getIndex();
    return Value;
  }
  semir::ConstantId parseConstantRange(semir::TypeId Type, TokenIndex Begin,
                                       TokenIndex End,
                                       TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    semir::ConstantId Constant = parseConstant(Type, Cursor);
    Next = Cursor.getIndex();
    return Constant;
  }
  semir::ConstantId parseTemplateIntExpression(semir::TypeId Type,
                                               TokenIndex Begin, TokenIndex End,
                                               TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    if (Cursor.at(TokenKind::MetaName) &&
        Cursor.peek(1).Kind != TokenKind::Plus &&
        Cursor.peek(1).Kind != TokenKind::Minus &&
        Cursor.peek(1).Kind != TokenKind::Star &&
        Cursor.peek(1).Kind != TokenKind::Slash &&
        Cursor.peek(1).Kind != TokenKind::Percent &&
        Cursor.peek(1).Kind != TokenKind::LessLess &&
        Cursor.peek(1).Kind != TokenKind::GreaterGreater &&
        Cursor.peek(1).Kind != TokenKind::Ampersand &&
        Cursor.peek(1).Kind != TokenKind::Pipe &&
        Cursor.peek(1).Kind != TokenKind::Caret) {
      std::string Name = stripSigil(Cursor.spelling());
      Cursor.advance();
      Next = Cursor.getIndex();
      if (auto Constant = getConstValue(Name))
        return *Constant;
    }
    llvm::APInt Value = parseMetaIntExpr(Cursor, 1024);
    Next = Cursor.getIndex();
    unsigned Bits = 64;
    if (Type.isValid() &&
        Module.Types.get(Type).Kind == semir::TypeKind::Integer)
      Bits = Module.Types.get(Type).Data0;
    bool InRange = Value.isNegative() ? Value.getSignificantBits() <= Bits
                                      : Value.getActiveBits() <= Bits;
    if (!InRange) {
      llvm::SmallString<40> Text;
      Value.toString(Text, 10, true);
      error(DiagnosticID::err_integer_range, Begin,
            {Text.str().str(), std::to_string(Bits)});
      Value = Value.trunc(Bits);
    }
    return Module.Constants.addInteger(Type, Value.sextOrTrunc(Bits));
  }
  void parseAttributeRange(
      TokenIndex Begin, TokenIndex End,
      llvm::SmallVectorImpl<semir::AttributeId> &Attributes) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    parseAttributes(Cursor, Attributes, false);
  }
  void reportError(DiagnosticID Id, TokenIndex Location,
                   llvm::ArrayRef<std::string> Args) override {
    error(Id, Location, Args);
  }
  semir::FunctionId findFunction(llvm::StringRef Name) override {
    auto Found = FunctionNames.find(Name);
    if (Found != FunctionNames.end())
      return Found->second;
    auto Dependency = TemplateDependencyFunctions.find(Name);
    if (Dependency != TemplateDependencyFunctions.end())
      return Dependency->second;
    if (importTemplateDependencyFunction(Name))
      return TemplateDependencyFunctions[Name];
    return semir::FunctionId();
  }
  semir::FunctionId findOrCreateDeferredFunction(llvm::StringRef Name,
                                                 semir::TypeId ReturnType,
                                                 TokenIndex Location) override {
    auto Existing = DeferredFunctions.find(Name);
    if (Existing != DeferredFunctions.end())
      return Existing->second;
    if (CImporterState && CImporterState->isSkippedMacro(Name))
      error(DiagnosticID::err_c_abi, Location,
            {"function-like C macro '" + Name.str() +
             "' cannot be imported; write a wrapper function"});
    semir::TypeId Type = Module.Types.addFunction(ReturnType, {}, true);
    semir::Function Function;
    Function.Name = Module.Names.add(Name);
    Function.Type = Type;
    Function.IsDeclaration = true;
    Function.IsExternal = true;
    Function.IsPlaceholder = true;
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    DeferredFunctions[Name] = Id;
    DeferredLocations[Id.getRawEncoding()] = Location;
    return Id;
  }
  const TemplateDef *findTemplateDefinition(llvm::StringRef Name);
  bool hasTemplate(llvm::StringRef Name) override {
    return findTemplateDefinition(Name) != nullptr;
  }
  bool templateParamIsType(llvm::StringRef Name, size_t Index) override {
    const TemplateDef *Definition = findTemplateDefinition(Name);
    if (!Definition || Index >= Definition->Params.size())
      return false;
    return Definition->Params[Index].ParamKind == TemplateParam::Kind::Type;
  }
  semir::TypeId templateParamType(llvm::StringRef Name, size_t Index) override {
    const TemplateDef *Definition = findTemplateDefinition(Name);
    if (!Definition || Index >= Definition->Params.size())
      return semir::TypeId();
    return Definition->Params[Index].Type;
  }
  semir::FunctionId
  instantiateTemplate(llvm::StringRef Name,
                      llvm::ArrayRef<semir::TypeId> TypeArgs,
                      llvm::ArrayRef<semir::ConstantId> ValueArgs,
                      TokenIndex Location) override {
    const TemplateDef *Definition = findTemplateDefinition(Name);
    if (!Definition)
      return semir::FunctionId();
    return instantiateTemplate(*Definition, TypeArgs, ValueArgs, Location);
  }
  llvm::StringRef functionTargetCPU() override {
    return ActiveFunctionInfo ? getFunctionTargetCPU(*ActiveFunctionInfo)
                              : llvm::StringRef();
  }
  llvm::StringRef functionTargetFeatures() override {
    return ActiveFunctionInfo ? getFunctionTargetFeatures(*ActiveFunctionInfo)
                              : llvm::StringRef();
  }
  semir::ValueId emitInstruction(const InstructionEmission &Emission) override {
    ParseTree &Tree = this->syntax().Tree;
    TokenIndex Location = Emission.OpcodeToken.isValid() ? Emission.OpcodeToken
                                                         : Emission.Location;
    if (!Emission.ResultName.empty() &&
        (NamedValues.count(Emission.ResultName) ||
         NamedBlocks.count(Emission.ResultName)))
      error(DiagnosticID::err_duplicate_definition, Emission.Location,
            {Emission.ResultName});
    if (Emission.Alignment != 0 && !isValidAlignment(Emission.Alignment))
      error(DiagnosticID::err_invalid_attribute, Location,
            {"alignment must be a non-zero power of two"});
    if (Emission.Kind == semir::Opcode::GetElementPtr) {
      for (size_t I = 1; I < Emission.Operands.size(); ++I) {
        semir::ValueId Operand = Emission.Operands[I];
        if (!Operand.isValid())
          continue;
        semir::TypeId OperandType = Module.Values.get(Operand).Type;
        if (!isIntegerIndexType(Module, OperandType))
          error(DiagnosticID::err_invalid_gep, Location,
                {"index must have an integer type, but got '" +
                 typeSpelling(OperandType) + "'"});
      }
    }
    uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
    TokenIndex End = Location;
    std::pair<TokenIndex, TokenIndex> TypeRange = Emission.TypeRange;
    if (!TypeRange.first.isValid())
      TypeRange = {Location, Location};
    if (Emission.Type.isValid()) {
      (void)Tree.addNode(NodeKind::Type, TypeRange.first, TypeRange.second,
                         static_cast<uint32_t>(Tree.size()));
      if (TypeRange.second.getRawEncoding() > End.getRawEncoding())
        End = TypeRange.second;
    }
    for (size_t I = 0; I != Emission.Operands.size(); ++I) {
      semir::ValueId Operand = Emission.Operands[I];
      OperandRole Role = OperandRole::Value;
      if (Operand.isValid()) {
        const semir::Value &Value = Module.Values.get(Operand);
        if (Value.Kind == semir::ValueKind::BasicBlock)
          Role = OperandRole::Block;
        else if (Value.Kind == semir::ValueKind::Function)
          Role = OperandRole::Function;
        else if (Value.Kind == semir::ValueKind::Constant)
          Role = OperandRole::Constant;
      }
      std::pair<TokenIndex, TokenIndex> Range =
          I < Emission.OperandRanges.size()
              ? Emission.OperandRanges[I]
              : std::pair<TokenIndex, TokenIndex>{Location, Location};
      if (!Range.first.isValid())
        Range = {Location, Location};
      NodeId OperandNode =
          Tree.addNode(NodeKind::Operand, Range.first, Range.second,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(OperandNode).Flags = static_cast<uint16_t>(Role);
      if (Range.second.getRawEncoding() > End.getRawEncoding())
        End = Range.second;
    }
    auto AddAttributeNode = [&](TokenIndex Begin, TokenIndex AttributeEnd) {
      NodeId AttributeNode =
          Tree.addNode(NodeKind::Attribute, Begin, AttributeEnd,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(AttributeNode).Flags =
          static_cast<uint16_t>(OperandRole::Attribute);
      if (AttributeEnd.getRawEncoding() > End.getRawEncoding())
        End = AttributeEnd;
    };
    for (size_t I = 0; I != Emission.Attributes.size(); ++I)
      AddAttributeNode(I < Emission.AttributeRanges.size()
                           ? Emission.AttributeRanges[I].first
                           : Location,
                       I < Emission.AttributeRanges.size()
                           ? Emission.AttributeRanges[I].second
                           : Location);
    for (size_t I = 0; I != Emission.ReturnAttributes.size(); ++I)
      AddAttributeNode(I < Emission.ReturnAttributeRanges.size()
                           ? Emission.ReturnAttributeRanges[I].first
                           : Location,
                       I < Emission.ReturnAttributeRanges.size()
                           ? Emission.ReturnAttributeRanges[I].second
                           : Location);
    for (size_t ArgumentIndex = 0;
         ArgumentIndex != Emission.ArgumentAttributes.size(); ++ArgumentIndex) {
      llvm::ArrayRef<semir::AttributeId> Argument =
          Emission.ArgumentAttributes[ArgumentIndex];
      for (size_t I = 0; I != Argument.size(); ++I) {
        bool HasRange =
            ArgumentIndex < Emission.ArgumentAttributeRanges.size() &&
            I < Emission.ArgumentAttributeRanges[ArgumentIndex].size();
        AddAttributeNode(
            HasRange ? Emission.ArgumentAttributeRanges[ArgumentIndex][I].first
                     : Location,
            HasRange ? Emission.ArgumentAttributeRanges[ArgumentIndex][I].second
                     : Location);
      }
    }
    for (size_t I = 0; I != Emission.Metadata.size(); ++I) {
      std::pair<TokenIndex, TokenIndex> Range =
          I < Emission.MetadataRanges.size()
              ? Emission.MetadataRanges[I]
              : std::pair<TokenIndex, TokenIndex>{Location, Location};
      NodeId MetadataNode =
          Tree.addNode(NodeKind::Metadata, Range.first, Range.second,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(MetadataNode).Flags =
          static_cast<uint16_t>(OperandRole::Metadata);
      if (Range.second.getRawEncoding() > End.getRawEncoding())
        End = Range.second;
    }
    for (size_t I = 0; I != Emission.Bundles.size(); ++I) {
      std::pair<TokenIndex, TokenIndex> Range =
          I < Emission.BundleRanges.size()
              ? Emission.BundleRanges[I]
              : std::pair<TokenIndex, TokenIndex>{Location, Location};
      NodeId BundleNode =
          Tree.addNode(NodeKind::OperandBundle, Range.first, Range.second,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(BundleNode).Flags =
          static_cast<uint16_t>(OperandRole::Bundle);
      if (Range.second.getRawEncoding() > End.getRawEncoding())
        End = Range.second;
    }
    NodeId SyntaxNode =
        Tree.addNode(NodeKind::InstructionSyntax, Location, End, FirstChild);
    Tree.getNode(SyntaxNode).Flags = static_cast<uint16_t>(Emission.Kind);

    semir::InstId Inst =
        Module.Insts.add(Emission.Kind, Emission.Type, Emission.Operands,
                         SyntaxNode, Emission.Flags);
    Module.InstNames.resize(Module.Insts.size());
    if (!Emission.ResultName.empty())
      Module.InstNames[Inst.getRawEncoding()] =
          Module.Names.add(Emission.ResultName);
    semir::InstExtra &Extra = Module.Insts.getExtra(Inst);
    Extra.FastMathFlags = Emission.FastMathFlags;
    Extra.Predicate = Emission.Predicate;
    Extra.CallingConv = Emission.CallingConv;
    Extra.TailCallKind = Emission.TailCallKind;
    Extra.Alignment = Emission.Alignment;
    Extra.CallAddressSpace = Emission.CallAddressSpace;
    Extra.Extra0 = Emission.Extra0;
    Extra.Extra1 = Emission.Extra1;
    Extra.Extra2 = Emission.Extra2;
    if (!Emission.Indices.empty())
      Module.Insts.setIndices(Inst, Emission.Indices);
    for (const InstructionBundle &Bundle : Emission.Bundles)
      Module.Insts.addOperandBundle(Inst, Bundle.Tag, Bundle.Inputs);
    for (semir::AttributeId Attribute : Emission.Attributes)
      Module.Insts.addAttribute(Inst, Attribute);
    Module.Insts.setReturnAttributes(Inst, Emission.ReturnAttributes);
    for (size_t I = 0; I != Emission.ArgumentAttributes.size(); ++I)
      Module.Insts.setArgumentAttributes(Inst, I,
                                         Emission.ArgumentAttributes[I]);
    for (const semir::MetadataAttachment &Attachment : Emission.Metadata)
      Module.Insts.addMetadataAttachment(Inst, Attachment);
    if (Emission.Location.isValid()) {
      SourceLocation SourceLocation =
          this->syntax().Tokens.getLocation(Emission.Location);
      LineCol LineCol = SourceManagerRef.getLineCol(SourceLocation);
      Module.InstDebugLocs.resize(Module.Insts.size());
      Module.InstDebugLocs[Inst.getRawEncoding()] = {
          LineCol.Line, LineCol.Column, SourceLocation};
    }
    if (Emission.InsertIndex >= Module.Blocks.get(Emission.Block).Insts.size())
      Module.Blocks.addInstruction(Emission.Block, Inst);
    else
      Module.Blocks.insertInstruction(Emission.Block, Emission.InsertIndex,
                                      Inst);
    if (Emission.Type.isValid() &&
        Module.Types.get(Emission.Type).Kind != semir::TypeKind::Void) {
      semir::ValueId Value = Module.Values.add(
          semir::ValueKind::Instruction, Emission.Type, Inst.getRawEncoding());
      if (!Emission.ResultName.empty()) {
        // The duplicate is already diagnosed. Still register the later value
        // so forward references resolve and do not produce cascading unknown
        // symbol errors.
        NamedValues[Emission.ResultName] = Value;
        resolveDeferredLocal(Module.Blocks.get(Emission.Block).Parent,
                             Emission.ResultName, Value);
      }
      return Value;
    }
    if (!Emission.ResultName.empty())
      error(DiagnosticID::err_invalid_instruction, Emission.Location,
            {"a void instruction cannot produce a value"});
    return semir::ValueId();
  }

  bool hasFunction(llvm::StringRef Name) const override {
    return FunctionNames.count(Name) != 0;
  }
  void addFunction(llvm::StringRef Name, semir::FunctionId Id) override {
    FunctionNames[Name] = Id;
    if (CurrentCImportPublic)
      Module.Functions[Id.getRawEncoding()].IsExported = true;
  }
  bool hasGlobal(llvm::StringRef Name) const override {
    return GlobalNames.count(Name) != 0;
  }
  void addGlobal(llvm::StringRef Name, semir::GlobalId Id) override {
    GlobalNames[Name] = Id;
    if (CurrentCImportPublic)
      Module.Globals[Id.getRawEncoding()].IsExported = true;
  }
  bool hasConstant(llvm::StringRef Name) const override {
    return findLocalConst(Name) || ConstValues.count(Name) != 0;
  }
  void addConstant(llvm::StringRef Name, semir::TypeId Type,
                   semir::ConstantId Value) override {
    storeConstant(Name, ConstValue{Type, Value}, TokenIndex());
  }
  void addNamedType(llvm::StringRef Name, semir::TypeId Type) override {
    NamedTypes[Name] = Type;
    if (!CurrentCImportPublic)
      return;
    for (const semir::ExportedType &Exported : Module.ExportedTypes)
      if (Exported.Type == Type)
        return;
    Module.ExportedTypes.push_back({Module.Names.add(Name), Type});
  }
  void applyFunctionDefaults(semir::Function &Function) override {
    applyDefaultAttributes(Function, true);
  }
  bool exportsDeclarations() const override { return CurrentCImportPublic; }

  struct FunctionInfo {
    semir::FunctionId ID;
    NodeId Node;
    TokenIndex BodyOpen;
    TokenIndex BodyEnd;
    bool HasBody = false;
    /// Source file for an imported inline definition; null for local code.
    ParsedFile *File = nullptr;
    /// Module that defined an imported inline function, used to resolve
    /// declarations the body references.
    const semir::Module *SourceModule = nullptr;
    llvm::StringMap<semir::MetadataId> MetadataDefs;
    llvm::SmallVector<std::string, 0> ParamNames;
  };

  llvm::SmallVector<FunctionInfo, 0> FunctionInfos;
  llvm::SmallVector<NodeId, 0> TypeDefinitionNodes;
  llvm::StringMap<NodeId> TypeDefinitionNodesByName;
  llvm::StringSet<> ParsedTypeBodies;
  llvm::StringSet<> TypeBodiesInProgress;
  llvm::StringMap<NodeId> ConstDefinitionNodes;
  llvm::StringSet<> ConstsInProgress;
  llvm::SmallVector<NodeId, 0> GlobalNodes;
  llvm::DenseMap<unsigned, llvm::SmallVector<semir::AttributeId, 0>>
      AttributeGroups;
  llvm::StringMap<semir::TypeId> NamedTypes;
  llvm::StringMap<semir::FunctionId> FunctionNames;
  llvm::StringMap<semir::GlobalId> GlobalNames;
  llvm::StringSet<> AliasNames;
  llvm::StringMap<semir::AliasId> AliasIds;
  llvm::StringSet<> ImportedSymbols;
  llvm::StringSet<> UsedImportedSymbols;
  llvm::StringMap<semir::ValueId> NamedValues;
  /// Block labels are looked up for every branch and, unlike named values,
  /// their keys are not needed after the function body is lowered.  Keep the
  /// owning label strings in a vector that is reserved up front and use a dense
  /// map from those stable views to block ids, so registering a block does not
  /// allocate a hash-map entry.
  std::vector<std::string> NamedBlockLabels;
  llvm::DenseMap<llvm::StringRef, semir::BlockId> NamedBlocks;
  struct DeferredLocalUse {
    semir::ValueId Placeholder;
    TokenIndex Location;
  };
  /// Phi operands may refer to values defined later in the textual function
  /// body, as long as the definition dominates the incoming edge.  Keep one
  /// placeholder per unresolved use, grouped by function and symbol.
  llvm::DenseMap<uint32_t,
                 llvm::StringMap<llvm::SmallVector<DeferredLocalUse, 2>>>
      DeferredLocalUses;
  semir::FunctionId CurrentFunction;
  llvm::StringMap<semir::ComdatId> Comdats;
  std::unique_ptr<codegen::CImporter> CImporterState;
  /// Set while importing the declarations of a `pub importC` statement.
  bool CurrentCImportPublic = false;
  std::unique_ptr<meta::Interpreter> MetaInterpreter;
  const FunctionInfo *ActiveFunctionInfo = nullptr;
  bool FileFastMathSeen = false;
  uint16_t FileFastMathFlags = 0;
  struct CFieldInfo {
    std::string Name;
    std::string Base;
    std::string Prefix;
    std::string Suffix;
    std::optional<unsigned> BitWidth;
  };
  struct CRecordInfo {
    NodeId Node;
    std::string Name;
    std::string Target;
    bool Union = false;
    bool Packed = false;
    llvm::SmallVector<CFieldInfo, 0> Fields;
  };
  struct CEnumMember {
    std::string Name;
    std::optional<int64_t> Value;
  };
  struct CEnumInfo {
    NodeId Node;
    std::string Name;
    std::string Target;
    llvm::SmallVector<CEnumMember, 0> Members;
  };
  struct CTypedefInfo {
    NodeId Node;
    std::string Name;
    std::string Target;
    CFieldInfo Type;
  };
  llvm::SmallVector<CRecordInfo, 0> CRecords;
  llvm::SmallVector<CEnumInfo, 0> CEnums;
  llvm::SmallVector<CTypedefInfo, 0> CTypedefs;
  llvm::StringMap<std::string> CLinkNames;
  llvm::StringMap<std::string> CIdentifierNames;
  llvm::StringMap<semir::MetadataId> MetadataDefs;
  struct ConstValue {
    semir::TypeId Type;
    semir::ConstantId Value;
  };
  struct ConstScope {
    llvm::StringMap<ConstValue> Values;
  };
  llvm::StringMap<ConstValue> ConstValues;
  llvm::SmallVector<ConstScope, 4> LocalConstScopes;

  struct TemplateParam {
    enum class Kind { Type, Integer, Float, String } ParamKind = Kind::Type;
    std::string Name;
    semir::TypeId Type;
    std::string Constraint;
  };
  struct TemplateDef {
    std::string Name;
    ParsedFile *File = nullptr;
    std::string DefiningModule;
    const semir::Module *SourceModule = nullptr;
    bool Imported = false;
    NodeId Node;
    TokenIndex ReturnBegin;
    TokenIndex ReturnEnd;
    TokenIndex ParamsBegin;
    TokenIndex ParamsEnd;
    TokenIndex BodyOpen;
    TokenIndex BodyClose;
    llvm::SmallVector<TemplateParam, 0> Params;
    llvm::SmallVector<semir::AttributeId, 0> Attributes;
    bool HasFastMathDefaults = false;
    uint16_t FastMathFlags = 0;
    semir::NameId TargetCpu;
    semir::NameId TargetFeatures;
    semir::NameId TuneCpu;
    llvm::StringMap<semir::MetadataId> MetadataDefs;
  };
  llvm::StringMap<TemplateDef> Templates;
  const semir::Module *ActiveTemplateModule = nullptr;
  llvm::StringMap<semir::TypeId> TemplateDependencyTypes;
  llvm::StringMap<semir::ConstantId> TemplateDependencyConstants;
  llvm::StringMap<semir::FunctionId> TemplateDependencyFunctions;
  llvm::StringMap<semir::GlobalId> TemplateDependencyGlobals;
  llvm::StringMap<semir::FunctionId> DeferredFunctions;
  llvm::DenseMap<uint32_t, TokenIndex> DeferredLocations;
  llvm::StringSet<> TemplateDependencyTemplates;
  llvm::DenseMap<uint32_t, semir::TypeId> TemplateTypeImportCache;
  llvm::DenseMap<uint32_t, semir::ConstantId> TemplateConstantImportCache;
  llvm::SmallVector<std::unique_ptr<ParsedFile>, 0> ImportedFiles;
  const ParseTree *TypeIndexTree = nullptr;
  size_t TypeIndexSize = 0;
  /// Type node with the widest token range that starts at each token, indexed
  /// by the token so that a lookup does not hash a dense small integer.  A
  /// slot holds the raw node encoding plus one and is zero when the token
  /// starts no type.  Nodes are appended in postorder, so a wider node
  /// sharing a start token is always indexed after the narrower ones.
  /// Narrower nodes that start at the same token are descendants of this node
  /// and are found in its subtree when a cursor ends inside it.
  llvm::SmallVector<uint32_t, 0> WidestTypeNodeAt;

  struct ProcValue {
    enum class Kind {
      Invalid,
      Module,
      Function,
      Global,
      Metadata,
      DebugMetadata,
      Block,
      Value,
      Attribute,
      Alias,
      Type,
      InsertionPoint,
      Symbol,
      String,
      Integer,
      Float,
      List,
      Code,
    } ValueKind = Kind::Invalid;
    uint64_t ID = 0;
    llvm::APInt Integer{64, 0};
    llvm::APFloat Float{llvm::APFloat::IEEEdouble()};
    std::string Text;
    llvm::SmallVector<uint64_t, 0> Elements;
    std::shared_ptr<const meta::CodeFragment> Fragment;
  };
  static uint64_t procInt(const ProcValue &Value) {
    return Value.Integer.getZExtValue();
  }
  struct ProcMacroParam {
    std::string MetaType;
    std::string Name;
  };
  using ProcMacroDef = ProcMacroDefinition;
  using MetaFunctionDef = MetaFunctionDefinition;
  llvm::StringMap<ProcMacroDef> ProcMacros;
  llvm::StringMap<MetaFunctionDef> MetaFunctions;
  llvm::StringMap<meta::Value> MetaFunctionCache;
  llvm::StringMap<ProcValue> ProcValueHandles;
  semir::BlockId ActiveProcBlock;
  uint32_t ActiveProcInsertionPoint = ~0u;
  TokenIndex ActiveProcInvocation;
  struct InsertionPoint {
    semir::BlockId Block;
    size_t Index = 0;
  };
  llvm::SmallVector<InsertionPoint, 8> InsertionPoints;
  semir::BlockId ActiveSplitContinuation;
  uint32_t CurrentInsertionPoint = ~0u;
  bool RanProcMacro = false;
  TokenIndex LastProcMacroLocation;

  // Token buffers of the compile-time functions currently being executed.
  // A function defined in another module carries token indices from that
  // module, so diagnostics must fall back to the invocation site.
  struct ExecutionScopeState {
    const TokenizedBuffer *Tokens = nullptr;
    TokenIndex Invocation;
  };
  llvm::SmallVector<ExecutionScopeState, 4> ExecutionScopes;

  TokenIndex normalizeExecutionLocation(TokenIndex Location) const {
    if (ExecutionScopes.empty())
      return Location;
    const ExecutionScopeState &Scope = ExecutionScopes.back();
    if (Scope.Tokens != &this->syntax().Tokens)
      return Scope.Invocation;
    return Location;
  }

  struct ExecutionScope {
    Impl &Self;
    ExecutionScope(Impl &Self, const TokenizedBuffer *Tokens,
                   TokenIndex Invocation)
        : Self(Self) {
      ExecutionScopeState State;
      State.Tokens = Tokens;
      State.Invocation = Self.normalizeExecutionLocation(Invocation);
      Self.ExecutionScopes.push_back(State);
    }
    ~ExecutionScope() { Self.ExecutionScopes.pop_back(); }
  };

  struct CompileTimeRuntime : meta::Runtime {
    Impl &Self;
    bool AllowBuilder;
    CompileTimeRuntime(Impl &Self, bool AllowBuilder)
        : Self(Self), AllowBuilder(AllowBuilder) {}
    llvm::Expected<meta::Value> findConstant(llvm::StringRef Name) override {
      return Self.findMetaConstantValue(Name);
    }
    llvm::Expected<meta::Value> call(llvm::StringRef Callee,
                                     llvm::ArrayRef<meta::Value> Arguments,
                                     TokenIndex Location) override {
      return Self.callCompileTime(Callee, Arguments, Location, AllowBuilder);
    }
    llvm::Expected<meta::Value> resolveType(llvm::StringRef Spelling,
                                            TokenIndex Location) override {
      return Self.resolveTypeValue(Spelling, Location);
    }
    llvm::StringRef dataLayout() const override {
      return Self.Options.DataLayout;
    }
    llvm::Expected<meta::Value>
    evaluatePredicate(llvm::StringRef Expression,
                      TokenIndex Location) override {
      (void)Location;
      return meta::Value::integer(
          llvm::APInt(1, Self.ConfigData.evaluate(Expression) ? 1 : 0));
    }
    bool allowsBuilderCalls() const override { return AllowBuilder; }
  };
  llvm::StringSet<> ActiveMetaCalls;

  llvm::StringMap<semir::TypeId> TypeBindings;
  llvm::StringMap<semir::ConstantId> ConstBindings;
  llvm::StringMap<semir::FunctionId> InstantiationCache;
  unsigned InstantiationDepth = 0;
  TokenIndex ActiveInstantiationLocation;
  std::string ActiveInstantiationArguments;
  llvm::SmallVector<std::pair<SourceLocation, std::string>, 0>
      InstantiationStack;
  TokenIndex DiagnosticToken;
  /// Message stored by the last failed procedural-macro builder operation and
  /// read back through `@pllvm.last_error`.
  std::string ProcLastError;

  Impl(SourceManager &SourceManager, ParsedFile &Parsed,
       DiagnosticEngine &Diagnostics, SemaOptions SemaConfig)
      : SourceManagerRef(SourceManager), Parsed(Parsed),
        Diagnostics(Diagnostics), Options(std::move(SemaConfig)) {
    llvm::StringRef Triple = Options.TargetTriple;
    std::string DefaultTriple;
    if (Triple.empty()) {
      DefaultTriple = llvm::sys::getDefaultTargetTriple();
      Triple = DefaultTriple;
    }
    PointerWidth = llvm::Triple(Triple).isArch64Bit() ? 64 : 32;
    ConfigData.setTarget(Options.TargetTriple);
    ConfigData.setTargetFeatures(Options.TargetFeatures);
    ConfigData.setTargetCPU(Options.TargetCPU);
    for (const std::string &Definition : Options.Config) {
      size_t Equals = Definition.find('=');
      if (Equals == std::string::npos) {
        ConfigData.define(Definition);
        continue;
      }
      llvm::StringRef Name = llvm::StringRef(Definition).take_front(Equals);
      llvm::StringRef Value =
          llvm::StringRef(Definition).drop_front(Equals + 1);
      if (Name == "feature")
        ConfigData.defineFeature(Value);
      else
        ConfigData.define(Name, Value);
    }
    Module.VoidType = Module.Types.addVoid();
    Module.LabelType = makeSimpleType(semir::TypeKind::Label);
    Module.TokenType = makeSimpleType(semir::TypeKind::Token);
    Module.MetadataType = makeSimpleType(semir::TypeKind::Metadata);
    Module.SourceFilename = Options.SourceFilename;
  }

  semir::TypeId makeSimpleType(semir::TypeKind Kind) {
    semir::Type Type;
    Type.Kind = Kind;
    return Module.Types.add(Type);
  }

  SourceLocation location(TokenIndex Index) const {
    return this->syntax().Tokens.getLocation(Index);
  }
  SourceRange range(NodeId Node) const {
    return this->syntax().Tree.getSourceRange(this->syntax().Tokens, Node);
  }
  llvm::StringRef spelling(TokenIndex Index) const {
    return this->syntax().Tokens.getSpelling(Index);
  }

  void error(DiagnosticID Id, TokenIndex Index,
             llvm::ArrayRef<std::string> Args = {}) {
    Diagnostics.report(Id, location(Index), Args);
  }
  void error(DiagnosticID Id, NodeId Node,
             llvm::ArrayRef<std::string> Args = {}) {
    Diagnostics.report(
        Id, this->syntax().Tree.getLocation(this->syntax().Tokens, Node), Args);
  }

  bool expect(TokenCursor &Cursor, TokenKind Kind, llvm::StringRef What) {
    if (Cursor.consume(Kind))
      return true;
    Diagnostics.report(DiagnosticID::err_expected_token,
                       this->syntax().Tokens.getLocation(Cursor.getIndex()),
                       {What.str(), Cursor.spelling().str()});
    return false;
  }

  void run();
  void prepareTypes();
  enum class AttributePosition { Return, Parameter, Function };
  bool validateAttributePlacement(llvm::ArrayRef<semir::AttributeId> Attributes,
                                  AttributePosition Position,
                                  TokenIndex Location);
  void validateSourceAttributes();
  void prepareFunctionNames();
  void prepareGlobalNames();
  void prepareAttributeGroups();
  void collectCDeclarations();
  void validateCApi();
  llvm::Type *getCDataLLVMType(semir::TypeId Type, llvm::LLVMContext &Context,
                               llvm::DenseMap<uint32_t, llvm::Type *> &Cache,
                               llvm::DenseSet<uint32_t> &Active,
                               std::string &Error);
  llvm::Error validateCGlobalType(semir::TypeId Type, NodeId Node);
  void prepareGlobals();
  void prepareBuiltinGlobals();
  void prepareFunctions();
  void preinstantiateTemplates();
  void resolveDeferredFunctions();
  void prepareTemplates();
  void parseTemplateDefinition(NodeId Node);
  void prepareProcMacros();
  void prepareMetaFunctions();
  void importMetaDefinitions();
  void importInlineDefinitions();
  void parseMetaFunction(NodeId Node);
  std::optional<llvm::APInt>
  evaluateMetaFunction(llvm::StringRef Name, llvm::ArrayRef<llvm::APInt> Args,
                       TokenIndex Location);
  llvm::Expected<meta::Value>
  evaluateMetaFunctionValue(llvm::StringRef Name,
                            llvm::ArrayRef<meta::Value> Args,
                            TokenIndex Location);
  std::optional<llvm::APInt>
  evaluateMetaFunctionJIT(const MetaFunctionDef &Definition,
                          llvm::ArrayRef<llvm::APInt> Arguments,
                          meta::ValueKind ReturnKind, unsigned ReturnBits);
  void parseProcMacroDefinition(NodeId Node);
  bool parseProcMacroArguments(llvm::StringRef Name, TokenCursor &Invocation,
                               TokenIndex Location,
                               llvm::SmallVectorImpl<meta::Value> &Arguments);
  void executeProcMacroWithArguments(llvm::StringRef Name,
                                     llvm::ArrayRef<meta::Value> Arguments,
                                     semir::BlockId CurrentBlock,
                                     size_t InsertIndex, TokenIndex Location);
  void executeProcMacro(llvm::StringRef Name, TokenCursor &Invocation,
                        semir::BlockId CurrentBlock, TokenIndex Location);
  ProcValue evalProcArg(TokenCursor &Cursor);
  ProcValue evalProcCallValues(llvm::StringRef Name,
                               llvm::ArrayRef<ProcValue> Args,
                               TokenIndex Location);
  /// Records a failed builder operation for `@pllvm.last_error` and reports
  /// the failure.
  void reportBuilderError(TokenIndex Location,
                          llvm::ArrayRef<std::string> Args);
  ProcValue emitProcInstruction(uint32_t InsertionPointId, semir::Opcode Kind,
                                semir::TypeId Type,
                                llvm::ArrayRef<semir::ValueId> Operands,
                                TokenIndex Location, uint16_t Flags = 0,
                                uint32_t Alignment = 0, uint16_t Predicate = 0,
                                uint32_t Extra0 = 0, uint32_t Extra1 = 0,
                                uint32_t Extra2 = 0, uint8_t Tail = 0,
                                uint16_t CallingConv = 0, uint16_t FastMath = 0,
                                llvm::StringRef Name = {});
  ProcValue toHandle(semir::TypeId Type);
  meta::Value toMetaValue(const ProcValue &Value) const;
  ProcValue fromMetaValue(const meta::Value &Value) const;
  meta::Value procSpanValue(meta::ValueKind Kind, uint64_t Handle,
                            TokenIndex Begin, TokenIndex End);
  llvm::Expected<meta::Value> findMetaConstantValue(llvm::StringRef Name);
  llvm::Expected<meta::Value> resolveTypeValue(llvm::StringRef Spelling,
                                               TokenIndex Location);
  llvm::Expected<meta::Value> callCompileTime(llvm::StringRef Callee,
                                              llvm::ArrayRef<meta::Value> Args,
                                              TokenIndex Location,
                                              bool AllowBuilder);

  semir::FunctionId instantiateTemplate(
      const TemplateDef &Definition, llvm::ArrayRef<semir::TypeId> TypeArgs,
      llvm::ArrayRef<semir::ConstantId> ValueArgs, TokenIndex UseLocation);
  void parseTemplateBody(const TemplateDef &Definition,
                         semir::FunctionId FunctionId,
                         llvm::ArrayRef<std::string> ParamNames);
  std::string typeMangling(semir::TypeId Type) const;
  std::string templateMangling(const TemplateDef &Definition,
                               llvm::ArrayRef<semir::TypeId> TypeArgs,
                               llvm::ArrayRef<semir::ConstantId> ValueArgs);

  void parseTypeBody(NodeId Node);
  void ensureTypeBody(llvm::StringRef Name);
  void parseGlobal(NodeId Node);
  void parseFunctionBody(FunctionInfo &Info);
  void parseFunctionHeader(NodeId Node, FunctionInfo &Info);
  void parseInstruction(NodeId Node, const FunctionInfo &Info,
                        semir::BlockId Block);

  semir::TypeId parseType(TokenCursor &Cursor, unsigned Depth = 0);
  void refreshTypeIndex();
  semir::TypeId lookupNamedType(llvm::StringRef Name,
                                TokenIndex Location) override;
  semir::TypeId lookupTypeBinding(llvm::StringRef Name) override;
  bool lookupMetaInteger(llvm::StringRef Name, uint64_t &Value) override;
  semir::TypeId evaluateMetaTypeCall(llvm::StringRef Name,
                                     TokenIndex NameLocation, TokenIndex Open,
                                     TokenIndex Close) override;
  void reportTypeError(DiagnosticID Id, TokenIndex Location,
                       llvm::ArrayRef<std::string> Args) override;
  semir::ConstantId parseConstant(semir::TypeId Type, TokenCursor &Cursor,
                                  unsigned Depth = 0);
  semir::ConstantId parseTemplateReference(semir::TypeId Expected,
                                           TokenCursor &Cursor, unsigned Depth);
  semir::ConstantId lowerConstant(NodeId Node, semir::TypeId Type,
                                  unsigned Depth);
  semir::TypeId parseNodeType(NodeId Node, unsigned Depth = 0);
  std::pair<semir::TypeId, semir::ConstantId>
  parseTypedConstant(TokenCursor &Cursor, unsigned Depth = 0);
  semir::ValueId parseValue(semir::TypeId Type, TokenCursor &Cursor,
                            unsigned Depth = 0);
  semir::MetadataId parseMetadataOperand(TokenCursor &Cursor,
                                         unsigned Depth = 0);
  bool parseMetadataAttachment(
      TokenCursor &Cursor,
      llvm::SmallVectorImpl<semir::MetadataAttachment> &Attachments);
  semir::ValueId makeConstantValue(semir::TypeId Type,
                                   semir::ConstantId Constant) override;
  semir::ValueId makeBlockValue(semir::BlockId Block);
  semir::ValueId lookupValue(llvm::StringRef Name, TokenIndex Index,
                             semir::TypeId Expected) override;
  void resolveDeferredLocal(semir::FunctionId Function, llvm::StringRef Name,
                            semir::ValueId Definition);
  void reportUnresolvedDeferredLocals();
  std::string typeSpelling(semir::TypeId Type) const;
  semir::ValueId lookupGlobal(llvm::StringRef Name, TokenIndex Index,
                              semir::TypeId Expected);
  semir::FunctionId getOrCreateFunction(llvm::StringRef Name);
  semir::GlobalId getOrCreateGlobal(llvm::StringRef Name);
  void parseAttributes(TokenCursor &Cursor,
                       llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                       bool StopAtBrace);
  semir::AttributeId parseSingleAttribute(TokenCursor &Cursor);
  void parseLinkageAndVisibility(TokenCursor &Cursor, semir::Linkage &Linkage,
                                 semir::Visibility &Visibility,
                                 semir::DLLStorageClass &DllStorage,
                                 bool &DsoLocal);
  bool parseFastMath(TokenCursor &Cursor, uint16_t &Flags);
  bool parseFastMathFlags(TokenCursor &Cursor, uint16_t &Flags);
  void prepareFastMathDefault();
  std::string parseString(TokenCursor &Cursor);
  std::string sourceText(const TokenizedBuffer &Tokens, TokenIndex Begin,
                         TokenIndex End);
  std::string definitionSourceText(const ParsedFile &File, NodeId Node);
  std::string templateSourceText(const TemplateDef &Definition);
  bool isCompileTimeOnlyType(semir::TypeId Type) const;
  bool isCompileTimeOnlyType(semir::TypeId Type,
                             llvm::SmallDenseSet<uint32_t, 8> &Visited) const;
  /// A position in LLVM's type system. LLVM accepts different types in
  /// different positions; FunctionType and the aggregate type constructors
  /// reject the rest.
  enum class TypePosition {
    Value,
    Return,
    Parameter,
    ArrayElement,
    StructField,
    VectorElement,
  };
  bool isValidTypePosition(semir::TypeId Type, TypePosition Position,
                           llvm::SmallDenseSet<uint32_t, 8> &Active) const;
  bool isValidTypePosition(semir::TypeId Type, TypePosition Position) const;
  bool validateTypePosition(semir::TypeId Type, TypePosition Position,
                            TokenIndex Location);
  bool typeContainsX86AMX(semir::TypeId Type) const;
  bool typeReferences(semir::TypeId Type, semir::TypeId Target,
                      llvm::SmallDenseSet<uint32_t, 8> &Visited) const;
  llvm::Expected<meta::Value> evaluateInlineMetaBlock(TokenIndex Open,
                                                      TokenIndex Close,
                                                      semir::TypeId ResultType);
  semir::ConstantId materializeMetaConstant(semir::TypeId Type,
                                            const meta::Value &Value,
                                            TokenIndex Location);
  void validateRuntimeType(semir::TypeId Type, TokenIndex Location);
  semir::ConstantId parseIntegerConstant(semir::TypeId Type,
                                         llvm::StringRef Spelling);
  semir::ConstantId parseFloatConstant(semir::TypeId Type,
                                       llvm::StringRef Spelling);
  semir::Opcode parseOpcode(llvm::StringRef Spelling) const;
  void prepareConstants();
  void prepareMetadata();
  void importDeclarations();
  void importCHeaders();
  void createCExportWrappers();
  semir::TypeId importType(const semir::Module &Source, semir::TypeId Type,
                           llvm::DenseMap<uint32_t, semir::TypeId> &Cache);
  semir::AttributeId
  importAttribute(const semir::Module &Source, semir::AttributeId Id,
                  llvm::DenseMap<uint32_t, semir::TypeId> &TypeCache);
  semir::ConstantId
  importConstant(const semir::Module &Source, semir::ConstantId Constant,
                 llvm::DenseMap<uint32_t, semir::ConstantId> &Cache,
                 llvm::DenseMap<uint32_t, semir::TypeId> &TypeCache);
  const ConstValue *findLocalConst(llvm::StringRef Name) const;
  void storeConstant(llvm::StringRef Name, ConstValue Value,
                     TokenIndex Location);
  void evaluateFunctionConstants(const FunctionInfo &Info);
  void parseConst(NodeId Node);
  bool ensureConstParsed(llvm::StringRef Name);
  void parseStaticAssert(NodeId Node);
  void reportStaticAssertFailure(NodeId Node, llvm::StringRef Message);
  bool parseMetaArgument(TokenCursor &Cursor, meta::Value &Value,
                         bool AllowBuilder = false);
  bool parseMetaArguments(TokenCursor &Cursor,
                          llvm::SmallVectorImpl<meta::Value> &Arguments,
                          bool AllowBuilder = false);
  unsigned getPointerWidth() const;
  uint64_t getTypeSize(semir::TypeId Type) const;
  uint64_t getTypeAlign(semir::TypeId Type) const;
  bool evaluateMetaPredicate(llvm::StringRef Function, TokenCursor &Cursor,
                             bool &Condition);
  llvm::APInt parseMetaIntExpr(TokenCursor &Cursor, unsigned Width,
                               unsigned MinPrecedence = 0, unsigned Depth = 0);
  std::optional<semir::ConstantId> getConstValue(llvm::StringRef Name);
  bool sameType(semir::TypeId Lhs, semir::TypeId Rhs) const;
  bool importTemplateDependencyType(llvm::StringRef Name);
  bool importTemplateDependencyConstant(llvm::StringRef Name);
  bool importTemplateDependencyFunction(llvm::StringRef Name);
  bool importTemplateDependencyTemplate(llvm::StringRef Name);
  std::string dependencyTemplateKey(llvm::StringRef Name);
  bool isTerminatorNode(NodeId Node) const {
    return this->syntax().Tree.getNodeKind(Node) == NodeKind::Terminator;
  }
  void reportUnknownType(TokenIndex Index, llvm::StringRef Name) {
    error(DiagnosticID::err_unknown_type, Index, {Name.str()});
  }
  bool isAttributeKeyword(llvm::StringRef Spelling) const;
  bool isEnabled(NodeId Item) const;
  bool isInstructionEnabled(NodeId Item) const;
  bool hasAttribute(NodeId Item, llvm::StringRef Name) const;
  std::string getAttributeString(NodeId Item, llvm::StringRef Name) const;
  llvm::SmallVector<std::string, 0>
  getAttributeStrings(NodeId Item, llvm::StringRef Name) const;
  void parseTargetAttribute(NodeId Item, semir::Function &Function);
  void applyLLVMTargetAttributes(semir::Function &Function);
  void validateTargetSettings(NodeId Item, const semir::Function &Function);
  void
  validateTargetAttributeTargets(llvm::ArrayRef<semir::AttributeId> Attributes,
                                 TokenIndex Location);
  bool validateInlineAsm(semir::TypeId FunctionType,
                         llvm::StringRef Constraints,
                         TokenIndex Location) override;
  bool validateInlineAsmTarget(llvm::StringRef Constraints,
                               TokenIndex Location);
  void validateIntrinsicSignature(semir::TypeId FunctionType,
                                  llvm::StringRef Name, TokenIndex Location);
  void validateIntrinsicTarget(llvm::StringRef Name, llvm::StringRef TargetCpu,
                               llvm::StringRef TargetFeatures,
                               TokenIndex Location) override;
  std::string getEffectiveTriple() const;
  llvm::StringRef getFunctionTargetFeatures(const FunctionInfo &Info) const;
  llvm::StringRef getFunctionTargetCPU(const FunctionInfo &Info) const;
  bool evaluateAttributeRange(TokenIndex Begin, TokenIndex End) const;
  bool isTypeKeyword(llvm::StringRef Spelling) const;
  size_t getFixedParamCount(semir::TypeId FunctionType) const;
  void applyDefaultAttributes(semir::Function &Function, bool CImport = false);
};

bool Sema::Impl::evaluateAttributeRange(TokenIndex Begin,
                                        TokenIndex End) const {
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(I))
             .is(TokenKind::Identifier) ||
        this->syntax().Tokens.getSpelling(TokenIndex(I)) != "cfg")
      continue;
    uint32_t Open = I + 1;
    if (Open > End.getRawEncoding() ||
        !this->syntax().Tokens.getToken(TokenIndex(Open)).is(TokenKind::LParen))
      continue;
    unsigned Depth = 1;
    std::string Predicate;
    for (uint32_t J = Open + 1; J <= End.getRawEncoding(); ++J) {
      const Token &Token = this->syntax().Tokens.getToken(TokenIndex(J));
      if (Token.is(TokenKind::LParen))
        ++Depth;
      else if (Token.is(TokenKind::RParen)) {
        if (--Depth == 0)
          break;
      } else if (!Predicate.empty()) {
        Predicate += ' ';
      }
      if (!Token.is(TokenKind::LParen) && !Token.is(TokenKind::RParen))
        Predicate += this->syntax().Tokens.getSpelling(TokenIndex(J)).str();
    }
    if (!ConfigData.evaluate(Predicate))
      return false;
  }
  return true;
}

bool Sema::Impl::hasAttribute(NodeId Item, llvm::StringRef Name) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t I = Open + 1; I < Close; ++I)
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) == Name)
        return true;
    Position = Open - 1;
  }
  return false;
}

void Sema::Impl::applyLLVMTargetAttributes(semir::Function &Function) {
  for (semir::AttributeId Id : Function.Attributes) {
    const semir::Attribute &Attribute = Module.Attributes.get(Id);
    if (Attribute.Kind != semir::AttributeKind::String)
      continue;
    llvm::StringRef Text = Module.Names.get(Attribute.Name);
    auto [Key, Value] = Text.split('=');
    if (Value.empty())
      continue;
    if (Key == "target-features")
      Function.TargetFeatures = Module.Names.add(Value);
    else if (Key == "target-cpu")
      Function.TargetCpu = Module.Names.add(Value);
    else if (Key == "tune-cpu")
      Function.TuneCpu = Module.Names.add(Value);
  }
}

void Sema::Impl::parseTargetAttribute(NodeId Item, semir::Function &Function) {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    uint32_t Target = 0;
    for (uint32_t I = Open + 1; I < Close; ++I)
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) == "target") {
        Target = I;
        break;
      }
    if (Target != 0) {
      TokenCursor Cursor(this->syntax().Tokens, TokenIndex(Target + 1),
                         TokenIndex(Close - 1));
      if (Cursor.consume(TokenKind::LParen)) {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
          std::string Key = Cursor.spelling().str();
          Cursor.advance();
          if (!Cursor.consume(TokenKind::Equal))
            break;
          if (Key == "features") {
            std::string Features;
            if (Cursor.consume(TokenKind::LBracket)) {
              while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
                if (Cursor.at(TokenKind::String)) {
                  if (!Features.empty())
                    Features += ',';
                  Features += unquote(Cursor.spelling());
                }
                Cursor.advance();
              }
              Cursor.consume(TokenKind::RBracket);
            }
            Function.TargetFeatures = Module.Names.add(Features);
          } else {
            std::string Value;
            if (Cursor.at(TokenKind::String))
              Value = unquote(Cursor.spelling());
            else
              Value = Cursor.spelling().str();
            Cursor.advance();
            if (Key == "cpu")
              Function.TargetCpu = Module.Names.add(Value);
            else if (Key == "tune")
              Function.TuneCpu = Module.Names.add(Value);
            else
              error(DiagnosticID::err_target_attribute, Item,
                    {"unknown target attribute key '" + Key + "'"});
          }
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
      }
    }
    Position = Open - 1;
  }
}

void Sema::Impl::validateTargetAttributeTargets(
    llvm::ArrayRef<semir::AttributeId> Attributes, TokenIndex Location) {
  llvm::Triple Triple(getEffectiveTriple());
  for (semir::AttributeId Id : Attributes) {
    const semir::Attribute &Attribute = Module.Attributes.get(Id);
    if (Attribute.Kind != semir::AttributeKind::String &&
        Attribute.Kind != semir::AttributeKind::Enum)
      continue;
    llvm::StringRef Name = Module.Names.get(Attribute.Name);
    size_t Dash = Name.find('-');
    if (Dash == llvm::StringRef::npos)
      continue;
    llvm::StringRef Prefix = Name.take_front(Dash);
    llvm::StringRef Arch;
    if (Prefix == "x86")
      Arch = "x86";
    else if (Prefix == "aarch64")
      Arch = "aarch64";
    else if (Prefix == "arm")
      Arch = "arm";
    else if (Prefix == "riscv")
      Arch = "riscv";
    else if (Prefix == "amdgpu")
      Arch = "amdgcn";
    else if (Prefix == "nvptx")
      Arch = "nvptx";
    else if (Prefix == "wasm")
      Arch = "wasm";
    else if (Prefix == "sparc")
      Arch = "sparc";
    else if (Prefix == "mips")
      Arch = "mips";
    else if (Prefix == "ppc" || Prefix == "powerpc")
      Arch = "ppc";
    else if (Prefix == "s390x")
      Arch = "systemz";
    else if (Prefix == "hexagon")
      Arch = "hexagon";
    else if (Prefix == "bpf")
      Arch = "bpf";
    else if (Prefix == "loongarch")
      Arch = "loongarch";
    if (Arch.empty())
      continue;
    if (!Triple.getArchName().starts_with(Arch))
      error(
          DiagnosticID::err_unsupported_construct, Location,
          {"attribute '" + Name.str() + "' for target " + Triple.getTriple()});
  }
}

void Sema::Impl::validateTargetSettings(NodeId Item,
                                        const semir::Function &Function) {
  if (!Function.TargetCpu.isValid() && !Function.TargetFeatures.isValid() &&
      !Function.TuneCpu.isValid())
    return;
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargetMCs();
  std::string Triple = Options.TargetTriple;
  if (Triple.empty())
    Triple = llvm::sys::getDefaultTargetTriple();
  std::string LookupError;
  llvm::Triple TripleValue(Triple);
  const llvm::Target *Target =
      llvm::TargetRegistry::lookupTarget(TripleValue, LookupError);
  if (!Target) {
    error(DiagnosticID::err_target_attribute, Item,
          {"unknown target '" + Triple + "'"});
    return;
  }
  std::string Cpu = Function.TargetCpu.isValid()
                        ? Module.Names.get(Function.TargetCpu).str()
                        : "";
  std::string Features = Function.TargetFeatures.isValid()
                             ? Module.Names.get(Function.TargetFeatures).str()
                             : "";
  std::string Tune = Function.TuneCpu.isValid()
                         ? Module.Names.get(Function.TuneCpu).str()
                         : "";
  std::unique_ptr<llvm::MCSubtargetInfo> Subtarget(
      Target->createMCSubtargetInfo(TripleValue, "", ""));
  if (!Subtarget) {
    error(DiagnosticID::err_target_attribute, Item,
          {"cannot validate target settings"});
    return;
  }
  if (!Cpu.empty() && !Subtarget->isCPUStringValid(Cpu))
    error(DiagnosticID::err_target_attribute, Item,
          {"unknown target CPU '" + Cpu + "'"});
  if (!Tune.empty() && !Subtarget->isCPUStringValid(Tune))
    error(DiagnosticID::err_target_attribute, Item,
          {"unknown tune CPU '" + Tune + "'"});
  llvm::ArrayRef<llvm::SubtargetFeatureKV> Available =
      Subtarget->getAllProcessorFeatures();
  llvm::SmallVector<llvm::StringRef, 8> FeatureList;
  llvm::StringRef(Features).split(FeatureList, ',');
  for (llvm::StringRef Feature : FeatureList) {
    Feature = Feature.trim();
    if (Feature.empty())
      continue;
    if (Feature[0] == '+' || Feature[0] == '-')
      Feature = Feature.drop_front();
    bool Known = false;
    for (const llvm::SubtargetFeatureKV &Entry : Available)
      if (llvm::StringRef(Entry.key()) == Feature) {
        Known = true;
        break;
      }
    if (!Known) {
      error(DiagnosticID::err_target_attribute, Item,
            {"unknown target feature '" + Feature.str() + "'"});
      break;
    }
  }
}

std::string Sema::Impl::getAttributeString(NodeId Item,
                                           llvm::StringRef Name) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t I = Open + 1; I < Close; ++I) {
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) != Name)
        continue;
      uint32_t Value = I + 1;
      if (Value < Close && this->syntax()
                               .Tokens.getToken(TokenIndex(Value))
                               .is(TokenKind::LParen)) {
        ++Value;
        if (Value < Close && this->syntax()
                                 .Tokens.getToken(TokenIndex(Value))
                                 .is(TokenKind::String))
          return unquote(this->syntax().Tokens.getSpelling(TokenIndex(Value)));
      }
      return Name.str();
    }
    Position = Open - 1;
  }
  return {};
}

llvm::SmallVector<std::string, 0>
Sema::Impl::getAttributeStrings(NodeId Item, llvm::StringRef Name) const {
  llvm::SmallVector<std::string, 0> Values;
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(Open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t I = Open + 1; I < Close; ++I) {
      if (this->syntax().Tokens.getSpelling(TokenIndex(I)) != Name)
        continue;
      uint32_t Value = I + 1;
      if (Value < Close && this->syntax()
                               .Tokens.getToken(TokenIndex(Value))
                               .is(TokenKind::LParen)) {
        ++Value;
        if (Value < Close && this->syntax()
                                 .Tokens.getToken(TokenIndex(Value))
                                 .is(TokenKind::String)) {
          Values.push_back(
              unquote(this->syntax().Tokens.getSpelling(TokenIndex(Value))));
          continue;
        }
      }
      Values.push_back(Name.str());
    }
    Position = Open - 1;
  }
  return Values;
}

bool Sema::Impl::isInstructionEnabled(NodeId Item) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  uint32_t End = this->syntax().Tree.getEndTokenIndex(Item).getRawEncoding();
  while (Position <= End &&
         this->syntax()
             .Tokens.getToken(TokenIndex(Position))
             .is(TokenKind::Hash) &&
         Position + 1 <= End &&
         this->syntax()
             .Tokens.getToken(TokenIndex(Position + 1))
             .is(TokenKind::LBracket)) {
    unsigned Depth = 0;
    uint32_t Close = Position + 1;
    for (; Close <= End; ++Close) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Close))
              .is(TokenKind::LBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Close))
                   .is(TokenKind::RBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Close > End)
      break;
    if (!evaluateAttributeRange(TokenIndex(Position + 2),
                                TokenIndex(Close - 1)))
      return false;
    Position = Close + 1;
  }
  return true;
}

bool Sema::Impl::isEnabled(NodeId Item) const {
  uint32_t Position = this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
  llvm::SmallVector<std::pair<uint32_t, uint32_t>, 2> Ranges;
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0)
      break;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Open - 1))
             .is(TokenKind::Hash))
      break;
    Ranges.push_back({Open + 1, Close - 1});
    Position = Open - 1;
  }
  for (auto Range : Ranges) {
    if (!evaluateAttributeRange(TokenIndex(Range.first),
                                TokenIndex(Range.second)))
      return false;
  }
  return true;
}

bool Sema::Impl::validateAttributePlacement(
    llvm::ArrayRef<semir::AttributeId> Attributes, AttributePosition Position,
    TokenIndex Location) {
  bool Valid = true;
  for (semir::AttributeId Id : Attributes) {
    llvm::StringRef Name = Module.Names.get(Module.Attributes.get(Id).Name);
    llvm::Attribute::AttrKind Kind = llvm::Attribute::getAttrKindFromName(Name);
    if (Kind == llvm::Attribute::None)
      continue;
    bool Allowed = false;
    llvm::StringRef PositionName;
    switch (Position) {
    case AttributePosition::Return:
      Allowed = llvm::Attribute::canUseAsRetAttr(Kind);
      PositionName = "return values";
      break;
    case AttributePosition::Parameter:
      Allowed = llvm::Attribute::canUseAsParamAttr(Kind);
      PositionName = "parameters";
      break;
    case AttributePosition::Function:
      Allowed = llvm::Attribute::canUseAsFnAttr(Kind);
      PositionName = "functions";
      break;
    }
    if (Allowed)
      continue;
    error(DiagnosticID::err_invalid_attribute, Location,
          {("attribute '" + Name + "' does not apply to " + PositionName.str())
               .str()});
    Valid = false;
  }
  return Valid;
}

void Sema::Impl::validateSourceAttributes() {
  auto IsSourceAttribute = [](llvm::StringRef Name) {
    return llvm::StringSwitch<bool>(Name)
        .Cases({"cfg", "target", "c_header", "c_include", "c_struct", "c_union",
                "c_enum", "c_typedef", "c_export", "c_global"},
               true)
        .Default(false);
  };
  auto MisplacedPseudoAttribute = [](llvm::StringRef Name) -> const char * {
    if (Name == "may_unwind")
      return "may_unwind is written after the function signature";
    if (Name == "maybe_undef")
      return "maybe_undef is written on a parameter or return";
    if (Name == "no_default_attributes")
      return "no_default_attributes is written after the function signature";
    if (Name == "fastmath_default")
      return "fastmath_default is a file directive, not a #[...] attribute";
    return nullptr;
  };
  const ParseTree &Tree = this->syntax().Tree;
  const TokenizedBuffer &Tokens = this->syntax().Tokens;
  llvm::DenseSet<uint32_t> Checked;
  for (uint32_t I = 0; I != Tree.size(); ++I) {
    uint32_t Position = Tree.getTokenIndex(NodeId(I)).getRawEncoding();
    while (Position >= 2) {
      uint32_t Close = Position - 1;
      if (Tokens.getToken(TokenIndex(Close)).Kind != TokenKind::RBracket)
        break;
      unsigned Depth = 0;
      uint32_t Open = Close;
      for (; Open > 0; --Open) {
        TokenKind Kind = Tokens.getToken(TokenIndex(Open)).Kind;
        if (Kind == TokenKind::RBracket)
          ++Depth;
        else if (Kind == TokenKind::LBracket) {
          if (--Depth == 0)
            break;
        }
      }
      if (Open == 0 ||
          Tokens.getToken(TokenIndex(Open - 1)).Kind != TokenKind::Hash)
        break;
      if (!Checked.insert(Open).second) {
        Position = Open - 1;
        continue;
      }
      std::string Name;
      for (uint32_t J = Open + 1; J < Close; ++J) {
        TokenKind Kind = Tokens.getToken(TokenIndex(J)).Kind;
        if (Kind == TokenKind::Identifier) {
          Name = Tokens.getSpelling(TokenIndex(J)).str();
          break;
        }
      }
      if (!IsSourceAttribute(Name)) {
        SourceLocation Location = Tokens.getLocation(TokenIndex(Open));
        const char *Misplaced = MisplacedPseudoAttribute(Name);
        std::string AttributeName = Misplaced
                                        ? (Name + " (" + Misplaced + ")")
                                        : (Name.empty() ? "unknown" : Name);
        DiagnosticBuilder Builder = Diagnostics.report(
            DiagnosticID::err_invalid_attribute, Location, {AttributeName});
        Builder.addNote(Location,
                        "source attributes are cfg, target, c_header, "
                        "c_include, c_struct, c_union, c_enum, c_typedef, "
                        "c_export, and c_global; write LLVM attributes on the "
                        "definition instead");
      }
      Position = Open - 1;
    }
  }
}

void Sema::Impl::run() {
  validateSourceAttributes();
  prepareTypes();
  bool HasCHeader = false;
  llvm::StringSet<> CIncludes;
  for (NodeId Item : Parsed.Items) {
    if (!isEnabled(Item))
      continue;
    llvm::SmallVector<std::string, 0> Headers =
        getAttributeStrings(Item, "c_header");
    if (Headers.size() > 1 || (Headers.size() == 1 && HasCHeader)) {
      error(DiagnosticID::err_duplicate_attribute, Item, {"c_header"});
    } else if (!Headers.empty()) {
      std::string Header = Headers.front();
      bool Invalid = Header.empty() || Header == "c_header" ||
                     Header.find('/') != std::string::npos ||
                     Header.find('\\') != std::string::npos || Header == "." ||
                     Header == "..";
      if (Invalid) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {"#[c_header] requires a file name without directory "
               "components"});
      } else {
        Module.CHeaderName = Header;
        HasCHeader = true;
      }
    }
    for (const std::string &Include : getAttributeStrings(Item, "c_include")) {
      bool Quoted = Include.size() >= 2 &&
                    ((Include.front() == '<' && Include.back() == '>') ||
                     (Include.front() == '"' && Include.back() == '"'));
      if (Include.empty() || Include == "c_include" || !Quoted) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {"#[c_include] requires a quoted or angled include name"});
      } else if (CIncludes.insert(Include).second) {
        Module.CIncludes.push_back(Module.Names.add(Include));
      }
    }
  }
  prepareAttributeGroups();
  collectCDeclarations();
  importCHeaders();
  importDeclarations();
  importInlineDefinitions();
  prepareFastMathDefault();
  prepareTemplates();
  prepareProcMacros();
  prepareMetaFunctions();
  importMetaDefinitions();
  prepareConstants();
  // Type bodies can use constants as array bounds, while constants can use
  // sizeof/offsetof of named types. Both directions resolve lazily.
  for (NodeId Node : TypeDefinitionNodes) {
    TokenIndex NameIndex = this->syntax().Tree.getTokenIndex(Node);
    ensureTypeBody(stripSigil(spelling(NameIndex)));
  }
  prepareMetadata();
  prepareFunctionNames();
  prepareGlobalNames();
  prepareFunctions();
  prepareGlobals();
  prepareBuiltinGlobals();
  for (const auto &Entry : Templates) {
    const TemplateDef &Definition = Entry.getValue();
    llvm::StringRef Name = Entry.getKey();
    if (!FunctionNames.count(Name) && !GlobalNames.count(Name) &&
        !AliasIds.count(Name))
      continue;
    const ParsedFile &File = Definition.File ? *Definition.File : Parsed;
    SourceLocation Location =
        File.Tokens.getLocation(File.Tree.getTokenIndex(Definition.Node));
    llvm::SmallVector<std::string, 1> Args{Name.str()};
    Diagnostics.report(DiagnosticID::err_template_name_collision, Location,
                       Args);
  }
  for (const ImportedModule &Import : Options.ImportedModules)
    if (!Import.Path.empty())
      Module.ImportPaths.push_back(Import.Path);

  preinstantiateTemplates();
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) == NodeKind::MetaStaticAssert &&
        isEnabled(Item))
      parseStaticAssert(Item);
  }
  validateCApi();
  for (FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody)
      continue;
    ParsedFile *SavedFile = ActiveFile;
    if (Info.File)
      ActiveFile = Info.File;
    const semir::Module *SavedModule = ActiveTemplateModule;
    if (Info.SourceModule)
      ActiveTemplateModule = Info.SourceModule;
    bool HasMetadata = !Info.MetadataDefs.empty();
    llvm::StringMap<semir::MetadataId> SavedMetadataDefs;
    if (HasMetadata) {
      SavedMetadataDefs.swap(MetadataDefs);
      MetadataDefs = Info.MetadataDefs;
    }
    parseFunctionBody(Info);
    if (HasMetadata)
      MetadataDefs.swap(SavedMetadataDefs);
    ActiveTemplateModule = SavedModule;
    ActiveFile = SavedFile;
  }
  if (Options.DefaultNounwind) {
    for (const FunctionInfo &Info : FunctionInfos) {
      if (!Info.HasBody || !Info.ID.isValid())
        continue;
      ParsedFile *SavedFile = ActiveFile;
      if (Info.File)
        ActiveFile = Info.File;
      llvm::scope_exit RestoreFile([&] { ActiveFile = SavedFile; });
      const semir::Function &Function =
          Module.Functions[Info.ID.getRawEncoding()];
      if (Function.MayUnwind)
        continue;
      bool MayUnwind = false;
      for (semir::BlockId BlockId : Function.Blocks) {
        const semir::Block &Block = Module.Blocks.get(BlockId);
        for (semir::InstId InstId : Block.Insts) {
          const semir::Inst &Inst = Module.Insts.get(InstId);
          if (Inst.Kind == semir::Opcode::Invoke) {
            MayUnwind = true;
            break;
          }
          for (semir::AttributeId Attribute :
               Module.Insts.getAttributes(InstId))
            if (Module.Names.get(Module.Attributes.get(Attribute).Name) ==
                "may_unwind") {
              MayUnwind = true;
              break;
            }
          if (MayUnwind)
            break;
          if (Inst.Kind != semir::Opcode::Call)
            continue;
          llvm::ArrayRef<semir::ValueId> Operands =
              Module.Insts.getOperands(InstId);
          if (Operands.empty())
            continue;
          if (!Operands[0].isValid())
            continue;
          const semir::Value &Callee = Module.Values.get(Operands[0]);
          if (Callee.Kind != semir::ValueKind::Constant)
            continue;
          const semir::Constant &Constant =
              Module.Constants.get(semir::ConstantId(Callee.Data));
          if (Constant.Kind == semir::ConstantKind::Function &&
              Module.Functions[Constant.Data0].MayUnwind)
            MayUnwind = true;
        }
        if (MayUnwind)
          break;
      }
      if (MayUnwind)
        Diagnostics.report(
            DiagnosticID::warn_may_unwind,
            this->syntax().Tree.getLocation(this->syntax().Tokens, Info.Node),
            {Module.Names.get(Function.Name).str()});
    }
  }

  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) == NodeKind::MetaTemplate &&
        isEnabled(Item) && hasAttribute(Item, "c_export")) {
      error(DiagnosticID::err_c_abi, Item,
            {"templates cannot be exported directly; provide a concrete "
             "wrapper function"});
    }
  }

  {
    llvm::StringMap<semir::ValueId> SavedValues;
    SavedValues.swap(NamedValues);
    std::vector<std::string> SavedBlockLabels = std::move(NamedBlockLabels);
    llvm::DenseMap<llvm::StringRef, semir::BlockId> SavedBlocks;
    SavedBlocks.swap(NamedBlocks);
    for (NodeId Item : Parsed.Items) {
      if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaItem)
        continue;
      if (!isEnabled(Item))
        continue;
      TokenCursor Cursor(this->syntax().Tokens,
                         this->syntax().Tree.getTokenIndex(Item),
                         this->syntax().Tree.getEndTokenIndex(Item));
      if (Cursor.at(TokenKind::GlobalName) &&
          Cursor.peek(1).Kind == TokenKind::Exclaim) {
        std::string Name = stripSigil(Cursor.spelling());
        Cursor.advance(2);
        executeProcMacro(Name, Cursor, semir::BlockId(), Cursor.getIndex());
      }
    }
    NamedValues.swap(SavedValues);
    NamedBlocks.swap(SavedBlocks);
    NamedBlockLabels = std::move(SavedBlockLabels);
  }

  reportUnresolvedDeferredLocals();
  createCExportWrappers();
  resolveDeferredFunctions();
  if (RanProcMacro && !Diagnostics.hasErrors())
    (void)evalProcCallValues("@pllvm.verify_module", {}, LastProcMacroLocation);

  // Named module asm items are kept as source-order strings for lowering.
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::ModuleAsm)
      continue;
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    (void)Kind;
    TokenIndex Start = this->syntax().Tree.getTokenIndex(Item);
    TokenIndex End = this->syntax().Tree.getEndTokenIndex(Item);
    for (TokenIndex I = Start; I.getRawEncoding() <= End.getRawEncoding();
         I = TokenIndex(I.getRawEncoding() + 1)) {
      if (this->syntax().Tokens.getToken(I).Kind == TokenKind::String) {
        Module.ModuleAsm.push_back(
            Module.Names.add(unquote(this->syntax().Tokens.getSpelling(I))));
        break;
      }
    }
  }

  if (!Diagnostics.hasErrors()) {
    for (const ImportedModule &Import : Options.ImportedModules) {
      if (llvm::StringRef(Import.Path).starts_with("pllvm."))
        continue;
      // Collect every name this import asks us to check, then scan the file
      // at most once for all of them.  Scanning per name made an unused glob
      // import quadratic in the number of exposed names.
      llvm::SmallVector<llvm::StringRef, 0> Keys;
      if (Import.Selected.empty()) {
        Keys.append(Import.ExposedNames.begin(), Import.ExposedNames.end());
      } else {
        for (const auto &Selected : Import.Selected)
          Keys.push_back(Selected.second.empty() ? Selected.first
                                                 : Selected.second);
      }
      llvm::SmallVector<bool, 0> Used(Keys.size(), false);
      size_t Remaining = 0;
      for (size_t I = 0; I != Keys.size(); ++I) {
        if (UsedImportedSymbols.contains(Keys[I]))
          Used[I] = true;
        else
          ++Remaining;
      }
      if (Remaining != 0) {
        llvm::StringMap<llvm::SmallVector<unsigned, 1>> Pending;
        for (size_t I = 0; I != Keys.size(); ++I)
          if (!Used[I])
            Pending[Keys[I]].push_back(static_cast<unsigned>(I));
        LineCol ImportLine = SourceManagerRef.getLineCol(Import.Location);
        auto Mark = [&](llvm::StringRef Candidate) {
          auto Found = Pending.find(Candidate);
          if (Found == Pending.end())
            return;
          for (unsigned Index : Found->second) {
            if (Used[Index])
              continue;
            Used[Index] = true;
            --Remaining;
          }
        };
        for (uint32_t I = 0; I != Parsed.Tokens.size() && Remaining != 0; ++I) {
          TokenIndex Index(I);
          if (Parsed.Tokens.getLine(Index) == ImportLine.Line)
            continue;
          llvm::StringRef Spelling = Parsed.Tokens.getSpelling(Index);
          if (!Spelling.empty() &&
              (Spelling.front() == '@' || Spelling.front() == '%' ||
               Spelling.front() == '$'))
            Spelling = Spelling.drop_front();
          Mark(Spelling);
          for (size_t Dot = Spelling.find('.'); Dot != llvm::StringRef::npos;
               Dot = Spelling.find('.', Dot + 1))
            Mark(Spelling.substr(Dot + 1));
        }
      }
      bool AnyUsed = false;
      for (bool IsUsed : Used)
        AnyUsed |= IsUsed;
      if (Import.Selected.empty() && !AnyUsed && Import.ExposedNames.empty())
        AnyUsed = true;
      if (!AnyUsed) {
        DiagnosticBuilder Builder = Diagnostics.report(
            DiagnosticID::warn_import_unused, Import.Location, {Import.Path});
        if (Import.Range.isValid())
          Builder.addFixIt(Import.Range, "");
        continue;
      }
      for (size_t I = 0; I != Import.Selected.size(); ++I) {
        if (Used[I])
          continue;
        SourceLocation Location = I < Import.SelectedRanges.size()
                                      ? Import.SelectedRanges[I].getBegin()
                                      : Import.Location;
        DiagnosticBuilder Builder = Diagnostics.report(
            DiagnosticID::warn_import_unused, Location, {Keys[I].str()});
        if (I < Import.SelectedRanges.size())
          Builder.addFixIt(Import.SelectedRanges[I], "");
      }
    }
  }
  llvm::SmallVector<llvm::StringRef, 0> MetaNames;
  for (const auto &Entry : Templates)
    MetaNames.push_back(Entry.getKey());
  llvm::sort(MetaNames);
  for (llvm::StringRef Name : MetaNames) {
    const TemplateDef &Definition = Templates.find(Name)->second;
    if (Definition.Imported)
      continue;
    semir::MetaItem Item;
    Item.Name = Module.Names.add(Name);
    Item.Kind = semir::MetaItemKind::Template;
    Item.FastMathFlags = Definition.FastMathFlags;
    Item.HasFastMathDefaults = Definition.HasFastMathDefaults;
    Item.Text = templateSourceText(Definition);
    Module.MetaItems.push_back(std::move(Item));
  }
  MetaNames.clear();
  for (const auto &Entry : MetaFunctions)
    if (Entry.getValue().Tokens == &this->syntax().Tokens)
      MetaNames.push_back(Entry.getKey());
  llvm::sort(MetaNames);
  for (llvm::StringRef Name : MetaNames) {
    const MetaFunctionDef &Definition = MetaFunctions.find(Name)->second;
    semir::MetaItem Item;
    Item.Name = Module.Names.add(Name);
    Item.Kind = semir::MetaItemKind::MetaFunction;
    Item.Text =
        sourceText(*Definition.Tokens, Definition.Begin, Definition.End);
    Module.MetaItems.push_back(std::move(Item));
  }
  MetaNames.clear();
  for (const auto &Entry : ProcMacros)
    if (Entry.getValue().Tokens == &this->syntax().Tokens)
      MetaNames.push_back(Entry.getKey());
  llvm::sort(MetaNames);
  for (llvm::StringRef Name : MetaNames) {
    const ProcMacroDef &Definition = ProcMacros.find(Name)->second;
    semir::MetaItem Item;
    Item.Name = Module.Names.add(Name);
    Item.Kind = semir::MetaItemKind::ProcMacro;
    Item.Text =
        sourceText(*Definition.Tokens, Definition.Begin, Definition.End);
    Module.MetaItems.push_back(std::move(Item));
  }
  auto IsInternalSymbol = [&](llvm::StringRef Name) {
    auto Fit = FunctionNames.find(Name);
    if (Fit != FunctionNames.end()) {
      semir::Linkage Link = Module.Functions[Fit->second.getRawEncoding()].Link;
      return Link == semir::Linkage::Internal ||
             Link == semir::Linkage::Private;
    }
    auto Git = GlobalNames.find(Name);
    if (Git != GlobalNames.end()) {
      semir::Linkage Link = Module.Globals[Git->second.getRawEncoding()].Link;
      return Link == semir::Linkage::Internal ||
             Link == semir::Linkage::Private;
    }
    auto Ait = AliasIds.find(Name);
    if (Ait != AliasIds.end()) {
      semir::Linkage Link = Module.Aliases[Ait->second.getRawEncoding()].Link;
      return Link == semir::Linkage::Internal ||
             Link == semir::Linkage::Private;
    }
    return false;
  };
  // An inline body is copied into importers, so declarations it references are
  // part of the body's interface even without an explicit `pub declare`.
  auto ExportReferencedDeclaration = [&](llvm::StringRef Name) {
    auto Fit = FunctionNames.find(Name);
    if (Fit != FunctionNames.end()) {
      semir::Function &Referenced =
          Module.Functions[Fit->second.getRawEncoding()];
      if (Referenced.IsDeclaration)
        Referenced.IsExported = true;
      return;
    }
    auto Git = GlobalNames.find(Name);
    if (Git != GlobalNames.end()) {
      semir::Global &Referenced = Module.Globals[Git->second.getRawEncoding()];
      if (Referenced.IsDeclaration)
        Referenced.IsExported = true;
    }
  };
  for (const FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody || !Info.Node.isValid() || !Info.ID.isValid())
      continue;
    const semir::Function &Function =
        Module.Functions[Info.ID.getRawEncoding()];
    if (Function.IsImported || Function.IsDeclaration ||
        Function.Link != semir::Linkage::LinkOnceODR)
      continue;
    bool AlwaysInline = false;
    for (semir::AttributeId Id : Function.Attributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == "alwaysinline") {
        AlwaysInline = true;
        break;
      }
    if (!AlwaysInline)
      continue;
    const ParsedFile &File = Info.File ? *Info.File : Parsed;
    llvm::StringRef FunctionName = Module.Names.get(Function.Name);
    // The interface carries only this function's source. Internal functions,
    // globals, and aliases referenced by the body stay in the defining object,
    // so an importer would parse the body with unresolved symbols.
    for (TokenIndex I = File.Tree.getTokenIndex(Info.Node);
         I.getRawEncoding() <=
         File.Tree.getEndTokenIndex(Info.Node).getRawEncoding();
         I = TokenIndex(I.getRawEncoding() + 1)) {
      if (File.Tokens.getToken(I).Kind != TokenKind::GlobalName)
        continue;
      std::string Reference = stripSigil(File.Tokens.getSpelling(I));
      if (IsInternalSymbol(Reference)) {
        Diagnostics.report(DiagnosticID::err_inline_local_reference,
                           File.Tokens.getLocation(I),
                           {FunctionName.str(), Reference});
        break;
      }
      ExportReferencedDeclaration(Reference);
    }
    semir::Module::InlineFunction Inline;
    Inline.Name = Function.Name;
    Inline.Text = definitionSourceText(File, Info.Node);
    Module.InlineFunctions.push_back(std::move(Inline));
  }
  llvm::sort(
      Module.InlineFunctions, [&](const semir::Module::InlineFunction &Left,
                                  const semir::Module::InlineFunction &Right) {
        return Module.Names.get(Left.Name) < Module.Names.get(Right.Name);
      });
}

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

void Sema::Impl::prepareAttributeGroups() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::AttributeGroup)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    // attributes #N = { ... }
    Cursor.advance();
    if (!Cursor.at(TokenKind::AttrGroup))
      continue;
    unsigned Group = 0;
    llvm::StringRef Number = Cursor.spelling().drop_front();
    if (Number.getAsInteger(10, Group)) {
      error(DiagnosticID::err_invalid_attribute, Cursor.getIndex(),
            {"malformed attribute group"});
      continue;
    }
    Cursor.advance();
    Cursor.consume(TokenKind::Equal);
    if (!Cursor.at(TokenKind::LBrace))
      continue;
    Cursor.advance();
    llvm::SmallVector<semir::AttributeId, 0> Attrs;
    parseAttributes(Cursor, Attrs, true);
    AttributeGroups[Group] = std::move(Attrs);
  }
}

void Sema::Impl::collectCDeclarations() {
  CRecords.clear();
  CEnums.clear();
  CTypedefs.clear();
  llvm::StringMap<std::string> TypeNames;

  auto Primitive = [](llvm::StringRef Spelling, std::string &Base) {
    if (Spelling == "i8")
      Base = "int8_t";
    else if (Spelling == "i16")
      Base = "int16_t";
    else if (Spelling == "i32")
      Base = "int32_t";
    else if (Spelling == "i64")
      Base = "int64_t";
    else if (Spelling == "u8")
      Base = "uint8_t";
    else if (Spelling == "u16")
      Base = "uint16_t";
    else if (Spelling == "u32")
      Base = "uint32_t";
    else if (Spelling == "u64")
      Base = "uint64_t";
    else if (Spelling == "f32")
      Base = "float";
    else if (Spelling == "f64")
      Base = "double";
    else if (Spelling == "bool")
      Base = "_Bool";
    else if (Spelling == "char")
      Base = "char";
    else if (Spelling == "uchar")
      Base = "unsigned char";
    else if (Spelling == "void")
      Base = "void";
    else if (Spelling == "usize")
      Base = "uintptr_t";
    else if (Spelling == "isize")
      Base = "intptr_t";
    else
      return false;
    return true;
  };

  auto Declaration = [](const CFieldInfo &Type, llvm::StringRef Name) {
    std::string Result = Type.Base;
    Result += ' ';
    Result += Type.Prefix;
    Result += Name;
    Result += Type.Suffix;
    return Result;
  };

  std::function<bool(uint32_t &, uint32_t, CFieldInfo &)> ParseCType;
  ParseCType = [&](uint32_t &Cursor, uint32_t Limit,
                   CFieldInfo &Result) -> bool {
    if (Cursor >= Limit)
      return false;
    llvm::StringRef Spelling =
        this->syntax().Tokens.getSpelling(TokenIndex(Cursor));
    if (Spelling == "ptr") {
      ++Cursor;
      if (Cursor < Limit && this->syntax()
                                .Tokens.getToken(TokenIndex(Cursor))
                                .is(TokenKind::Less)) {
        ++Cursor;
        CFieldInfo Inner;
        if (!ParseCType(Cursor, Limit, Inner) || Cursor >= Limit ||
            !this->syntax()
                 .Tokens.getToken(TokenIndex(Cursor))
                 .is(TokenKind::Greater))
          return false;
        ++Cursor;
        Result.Base = Inner.Base;
        Result.Prefix = Inner.Prefix + "*";
        Result.Suffix = Inner.Suffix;
      } else {
        Result.Base = "void";
        Result.Prefix = "*";
      }
      return true;
    }
    if (Spelling == "[") {
      ++Cursor;
      if (Cursor >= Limit || !this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::Integer))
        return false;
      llvm::StringRef Count =
          this->syntax().Tokens.getSpelling(TokenIndex(Cursor++));
      if (Cursor >= Limit ||
          this->syntax().Tokens.getSpelling(TokenIndex(Cursor)) != "x")
        return false;
      ++Cursor;
      CFieldInfo Inner;
      if (!ParseCType(Cursor, Limit, Inner) || Cursor >= Limit ||
          !this->syntax()
               .Tokens.getToken(TokenIndex(Cursor))
               .is(TokenKind::RBracket))
        return false;
      ++Cursor;
      Result.Base = Inner.Base;
      Result.Prefix = Inner.Prefix;
      Result.Suffix = ("[" + Count + "]" + llvm::StringRef(Inner.Suffix)).str();
      return true;
    }
    if (Spelling == "struct" || Spelling == "union" || Spelling == "enum") {
      if (Cursor + 1 >= Limit || !this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor + 1))
                                      .is(TokenKind::Identifier))
        return false;
      Result.Base = (Spelling + " " +
                     this->syntax().Tokens.getSpelling(TokenIndex(Cursor + 1)))
                        .str();
      Cursor += 2;
      return true;
    }
    if (Primitive(Spelling, Result.Base)) {
      ++Cursor;
      return true;
    }
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Cursor))
             .is(TokenKind::Identifier))
      return false;
    Result.Base = Spelling.starts_with("%") ? Spelling.drop_front().str()
                                            : Spelling.str();
    ++Cursor;
    return true;
  };

  auto ParseTypeName = [&](uint32_t Cursor, uint32_t Limit,
                           llvm::StringRef Attribute, NodeId Item,
                           std::string &Name) -> bool {
    if (Cursor >= Limit || !this->syntax()
                                .Tokens.getToken(TokenIndex(Cursor))
                                .is(TokenKind::LParen))
      return false;
    ++Cursor;
    if (Cursor >= Limit || !this->syntax()
                                .Tokens.getToken(TokenIndex(Cursor))
                                .is(TokenKind::String)) {
      error(DiagnosticID::err_invalid_attribute, Item,
            {("#" + Attribute + " requires a string C name").str()});
      return false;
    }
    Name = unquote(this->syntax().Tokens.getSpelling(TokenIndex(Cursor)));
    return true;
  };

  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::TypeDefinition)
      continue;
    if (!isEnabled(Item))
      continue;
    uint32_t Position =
        this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
    if (Position == 0)
      continue;
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      continue;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || Close <= Open)
      continue;
    uint32_t Limit = Close;
    std::string TargetName =
        stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(Position)));

    for (const char *AttributeName :
         {"c_struct", "c_union", "c_enum", "c_typedef"}) {
      if (!hasAttribute(Item, AttributeName))
        continue;
      uint32_t Cursor = Open + 1;
      while (Cursor < Limit && this->syntax().Tokens.getSpelling(
                                   TokenIndex(Cursor)) != AttributeName)
        ++Cursor;
      if (Cursor + 2 >= Limit)
        continue;
      std::string Name;
      if (!ParseTypeName(Cursor + 1, Limit, AttributeName, Item, Name))
        continue;
      Cursor += 3;
      if (!isValidCName(Name)) {
        error(DiagnosticID::err_c_abi, Item, {"invalid C name '" + Name + "'"});
        continue;
      }
      auto Existing = TypeNames.find(Name);
      if (Existing != TypeNames.end()) {
        error(DiagnosticID::err_duplicate_definition, Item, {Name});
        continue;
      }
      TypeNames[Name] = TargetName;
      std::string CTypeName =
          llvm::StringRef(AttributeName) == "c_enum" ? "enum " + Name : Name;
      Module.CTypeNames[TargetName] = CTypeName;
      if (auto Target = NamedTypes.find(TargetName); Target != NamedTypes.end())
        Module.CTypeNamesByType[Target->second.getRawEncoding()] = CTypeName;
      if (llvm::StringRef(AttributeName) != "c_enum")
        CIdentifierNames[Name] = cNameKind(AttributeName);

      if (llvm::StringRef(AttributeName) == "c_typedef") {
        if (Cursor < Limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::Comma))
          ++Cursor;
        CFieldInfo Type;
        if (!ParseCType(Cursor, Limit, Type)) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"invalid c_typedef type"});
          continue;
        }
        Module.CDeclarations.push_back("typedef " + Declaration(Type, Name) +
                                       ";");
        CTypedefs.push_back({Item, Name, TargetName, std::move(Type)});
        continue;
      }

      while (Cursor < Limit && !this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::LBrace))
        ++Cursor;
      if (Cursor >= Limit) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {("#" + llvm::Twine(AttributeName) + " requires a field list")
                   .str()});
        continue;
      }
      ++Cursor;

      if (llvm::StringRef(AttributeName) == "c_enum") {
        CEnumInfo Info;
        Info.Node = Item;
        Info.Name = Name;
        Info.Target = TargetName;
        std::string Output = "enum " + Name + " {";
        bool First = true;
        llvm::StringSet<> MemberNames;
        while (Cursor < Limit && !this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor))
                                      .is(TokenKind::RBrace)) {
          if (!this->syntax()
                   .Tokens.getToken(TokenIndex(Cursor))
                   .is(TokenKind::Identifier)) {
            ++Cursor;
            continue;
          }
          CEnumMember Member;
          Member.Name =
              this->syntax().Tokens.getSpelling(TokenIndex(Cursor)).str();
          ++Cursor;
          if (!isValidCName(Member.Name)) {
            error(DiagnosticID::err_c_abi, Item,
                  {"invalid C enumerator name '" + Member.Name + "'"});
          } else if (!MemberNames.insert(Member.Name).second) {
            error(DiagnosticID::err_duplicate_definition, Item, {Member.Name});
          } else if (auto Clash = CIdentifierNames.find(Member.Name);
                     Clash != CIdentifierNames.end()) {
            error(DiagnosticID::err_c_abi, Item,
                  {"C name '" + Member.Name + "' is already used by " +
                   Clash->second});
          } else {
            CIdentifierNames[Member.Name] = "a C enumerator";
          }
          std::string ValueText;
          if (Cursor < Limit && this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::Equal)) {
            ++Cursor;
            bool Negative = false;
            if (Cursor < Limit && this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor))
                                      .is(TokenKind::Minus)) {
              Negative = true;
              ++Cursor;
            }
            if (Cursor < Limit && this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor))
                                      .is(TokenKind::Integer)) {
              llvm::StringRef Digits =
                  this->syntax().Tokens.getSpelling(TokenIndex(Cursor));
              uint64_t Magnitude = 0;
              if (Digits.getAsInteger(0, Magnitude)) {
                error(DiagnosticID::err_c_abi, Item,
                      {"invalid C enum value '" + Digits.str() + "'"});
              } else {
                int64_t Value = static_cast<int64_t>(Magnitude);
                if (Negative)
                  Value = -Value;
                Member.Value = Value;
                ValueText = (Negative ? "-" : "") + Digits.str();
              }
              ++Cursor;
            } else {
              error(DiagnosticID::err_c_abi, Item,
                    {"C enum values must be integer literals"});
            }
          }
          if (!First)
            Output += ", ";
          Output += Member.Name;
          if (!ValueText.empty())
            Output += " = " + ValueText;
          First = false;
          Info.Members.push_back(std::move(Member));
          if (Cursor < Limit && this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::Comma))
            ++Cursor;
        }
        if (Cursor >= Limit) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"unterminated c_enum field list"});
          continue;
        }
        Output += "};";
        Module.CDeclarations.push_back(std::move(Output));
        CEnums.push_back(std::move(Info));
        continue;
      }

      CRecordInfo Info;
      Info.Node = Item;
      Info.Name = Name;
      Info.Target = TargetName;
      Info.Union = llvm::StringRef(AttributeName) == "c_union";
      for (uint32_t I = Open + 1; I < Limit; ++I) {
        TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
        if (Kind == TokenKind::LBrace)
          break;
        if (this->syntax().Tokens.getSpelling(TokenIndex(I)) == "packed")
          Info.Packed = true;
      }
      std::string Output = "typedef ";
      Output += Info.Union ? "union " : "struct ";
      if (Info.Packed)
        Output += "__attribute__((packed)) ";
      Output += Name + " {";
      llvm::StringSet<> FieldNames;
      while (Cursor < Limit && !this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::RBrace)) {
        if (!this->syntax()
                 .Tokens.getToken(TokenIndex(Cursor))
                 .is(TokenKind::Identifier)) {
          ++Cursor;
          continue;
        }
        CFieldInfo Field;
        Field.Name =
            this->syntax().Tokens.getSpelling(TokenIndex(Cursor)).str();
        ++Cursor;
        if (!isValidCName(Field.Name)) {
          error(DiagnosticID::err_c_abi, Item,
                {"invalid C field name '" + Field.Name + "'"});
        } else if (!FieldNames.insert(Field.Name).second) {
          error(DiagnosticID::err_duplicate_definition, Item, {Field.Name});
        }
        if (Cursor >= Limit || !this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::Colon)) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"expected ':' after C field name '" + Field.Name + "'"});
          continue;
        }
        ++Cursor;
        if (!ParseCType(Cursor, Limit, Field)) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"invalid C type for field '" + Field.Name + "'"});
          break;
        }
        if (Cursor < Limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::At)) {
          ++Cursor;
          unsigned Bits = 0;
          if (Cursor >= Limit ||
              !this->syntax()
                   .Tokens.getToken(TokenIndex(Cursor))
                   .is(TokenKind::Integer) ||
              this->syntax()
                  .Tokens.getSpelling(TokenIndex(Cursor))
                  .getAsInteger(10, Bits) ||
              Bits == 0) {
            error(DiagnosticID::err_c_abi, Item,
                  {"invalid bitfield width for field '" + Field.Name + "'"});
          } else {
            Field.BitWidth = Bits;
          }
          ++Cursor;
        }
        Output += " " + Declaration(Field, Field.Name);
        if (Field.BitWidth)
          Output += " : " + llvm::Twine(*Field.BitWidth).str();
        Output += ";";
        Info.Fields.push_back(std::move(Field));
        if (Cursor < Limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::Comma))
          ++Cursor;
      }
      if (Cursor >= Limit) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {"unterminated C record field list"});
        continue;
      }
      Output += "} " + Name + ";";
      Module.CDeclarations.push_back(std::move(Output));
      if (llvm::StringRef(AttributeName) == "c_union") {
        // Unions and structs share validation, but the C tag differs.
      }
      CRecords.push_back(std::move(Info));
    }
  }
}

void Sema::Impl::validateIntrinsicSignature(semir::TypeId FunctionType,
                                            llvm::StringRef Name,
                                            TokenIndex Location) {
  llvm::Intrinsic::ID Id = llvm::Intrinsic::lookupIntrinsicID(Name);
  if (Id == llvm::Intrinsic::not_intrinsic)
    return;
  const semir::Type &Record = Module.Types.get(FunctionType);
  if (Record.Kind != semir::TypeKind::Function)
    return;
  llvm::LLVMContext Context;
  llvm::DenseMap<uint32_t, llvm::Type *> Cache;
  llvm::DenseSet<uint32_t> Active;
  std::string TypeError;
  llvm::Type *Result = getCDataLLVMType(semir::TypeId(Record.Data0), Context,
                                        Cache, Active, TypeError);
  if (!Result)
    return;
  llvm::SmallVector<llvm::Type *, 8> Parameters;
  for (semir::TypeId Parameter :
       Module.Types.getTypeList(Record.Data1, Record.Data2)) {
    llvm::Type *Type =
        getCDataLLVMType(Parameter, Context, Cache, Active, TypeError);
    if (!Type)
      return;
    Parameters.push_back(Type);
  }
  auto *Signature =
      llvm::FunctionType::get(Result, Parameters, (Record.Flags & 1) != 0);
  llvm::SmallVector<llvm::Type *, 4> OverloadTypes;
  std::string SignatureError;
  llvm::raw_string_ostream Stream(SignatureError);
  if (!llvm::Intrinsic::isSignatureValid(Id, Signature, OverloadTypes,
                                         Stream)) {
    Stream.flush();
    error(DiagnosticID::err_invalid_intrinsic, Location,
          {Name.str() + ": " + SignatureError});
  }
}

std::string Sema::Impl::getEffectiveTriple() const {
  if (!Options.TargetTriple.empty())
    return Options.TargetTriple;
  return llvm::sys::getDefaultTargetTriple();
}

llvm::StringRef
Sema::Impl::getFunctionTargetFeatures(const FunctionInfo &Info) const {
  if (Info.ID.isValid()) {
    const semir::Function &Function =
        Module.Functions[Info.ID.getRawEncoding()];
    if (Function.TargetFeatures.isValid())
      return Module.Names.get(Function.TargetFeatures);
  }
  return Options.TargetFeatures;
}

llvm::StringRef
Sema::Impl::getFunctionTargetCPU(const FunctionInfo &Info) const {
  if (Info.ID.isValid()) {
    const semir::Function &Function =
        Module.Functions[Info.ID.getRawEncoding()];
    if (Function.TargetCpu.isValid())
      return Module.Names.get(Function.TargetCpu);
  }
  return Options.TargetCPU;
}

void Sema::Impl::validateIntrinsicTarget(llvm::StringRef Name,
                                         llvm::StringRef TargetCpu,
                                         llvm::StringRef TargetFeatures,
                                         TokenIndex Location) {
  llvm::Intrinsic::ID Id = llvm::Intrinsic::lookupIntrinsicID(Name);
  if (Id == llvm::Intrinsic::not_intrinsic ||
      !llvm::Intrinsic::isTargetIntrinsic(Id))
    return;

  std::string TripleText = getEffectiveTriple();
  llvm::Triple Triple(TripleText);
  bool KnownTarget = false;
  bool Available = false;
  size_t FeatureOffset = 0;
  llvm::StringRef Arch;
  auto Select = [&](llvm::StringRef Prefix, llvm::StringRef ArchName,
                    bool ArchMatches) {
    if (!Name.starts_with(Prefix))
      return false;
    KnownTarget = true;
    Available = ArchMatches;
    FeatureOffset = Prefix.size();
    Arch = ArchName;
    return true;
  };
  if (!Select("llvm.x86.", "x86", Triple.isX86()) &&
      !Select("llvm.aarch64.", "aarch64", Triple.isAArch64()) &&
      !Select("llvm.arm.", "arm", Triple.isARM()) &&
      !Select("llvm.riscv.", "riscv", Triple.isRISCV()) &&
      !Select("llvm.amdgcn.", "amdgcn", Triple.isAMDGCN()) &&
      !Select("llvm.nvvm.", "nvvm", Triple.isNVPTX()) &&
      !Select("llvm.ppc.", "ppc", Triple.isPPC()) &&
      !Select("llvm.s390.", "s390", Triple.isSystemZ()) &&
      !Select("llvm.mips.", "mips", Triple.isMIPS()) &&
      !Select("llvm.wasm.", "wasm", Triple.isWasm()) &&
      !Select("llvm.loongarch.", "loongarch", Triple.isLoongArch()) &&
      !Select("llvm.hexagon.", "hexagon",
              Triple.getArch() == llvm::Triple::hexagon) &&
      !Select("llvm.ve.", "ve", Triple.isVE()) &&
      !Select("llvm.spirv.", "spirv", Triple.isSPIRV()) &&
      !Select("llvm.spv.", "spirv", Triple.isSPIRV())) {
    KnownTarget = true;
  }
  if (!KnownTarget)
    return;
  if (!Available) {
    error(DiagnosticID::err_invalid_intrinsic, Location,
          {Name.str() + " is not available for target " + TripleText});
    return;
  }

  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargetMCs();
  std::string LookupError;
  const llvm::Target *Target =
      llvm::TargetRegistry::lookupTarget(Triple, LookupError);
  if (!Target)
    return;
  std::unique_ptr<llvm::MCSubtargetInfo> Subtarget(
      Target->createMCSubtargetInfo(Triple, TargetCpu, TargetFeatures));
  if (!Subtarget)
    return;

  llvm::StringSet<> Features;
  for (const llvm::SubtargetFeatureKV &Feature :
       Subtarget->getAllProcessorFeatures())
    Features.insert(Feature.key());

  bool CheckedFeature = false;
  llvm::StringRef Components = Name.drop_front(FeatureOffset);
  while (!Components.empty()) {
    auto [Component, Rest] = Components.split('.');
    Components = Rest;
    llvm::StringRef Feature = Component;
    if (Component == "avx512")
      Feature = "avx512f";
    else if (Component == "avx10")
      Feature = "avx10.1";
    else if (Component == "sse41")
      Feature = "sse4.1";
    else if (Component == "sse42")
      Feature = "sse4.2";
    if (!Features.contains(Feature))
      continue;
    CheckedFeature = true;
    if (!Subtarget->checkFeatures(("+" + Feature).str())) {
      error(DiagnosticID::err_invalid_intrinsic, Location,
            {Name.str() + " requires target feature '" + Feature.str() +
             "' in function target features"});
      return;
    }
  }

  for (llvm::StringRef Feature : explicitIntrinsicFeatures(Name, Arch)) {
    if (!Features.contains(Feature))
      continue;
    CheckedFeature = true;
    if (!Subtarget->checkFeatures(("+" + Feature).str())) {
      error(DiagnosticID::err_invalid_intrinsic, Location,
            {Name.str() + " requires target feature '" + Feature.str() +
             "' in function target features"});
      return;
    }
  }

  if (Arch == "mips") {
    // MIPS target intrinsics are DSP or MSA operations. Their names use
    // instruction mnemonics rather than extension names, so accept them when
    // either extension (or a later DSP revision) is enabled.
    CheckedFeature = true;
    if (!Subtarget->checkFeatures("+msa") &&
        !Subtarget->checkFeatures("+dsp") &&
        !Subtarget->checkFeatures("+dspr2") &&
        !Subtarget->checkFeatures("+dspr3")) {
      error(DiagnosticID::err_invalid_intrinsic, Location,
            {Name.str() + " requires a MIPS MSA or DSP target feature"});
      return;
    }
  }

  if (Arch == "amdgcn") {
    // AMDGPU intrinsics are selected by the GPU ISA rather than a single
    // feature. Require at least one enabled gfx feature so a function that
    // declares no target settings cannot use target intrinsics unchecked.
    CheckedFeature = true;
    bool AnyIsa = false;
    for (const auto &Entry : Features) {
      llvm::StringRef Feature = Entry.getKey();
      if (!Feature.starts_with("gfx"))
        continue;
      if (Subtarget->checkFeatures(("+" + Feature).str())) {
        AnyIsa = true;
        break;
      }
    }
    if (!AnyIsa) {
      error(DiagnosticID::err_invalid_intrinsic, Location,
            {Name.str() + " requires an AMDGPU ISA target feature"});
      return;
    }
  }

  // RISC-V target intrinsics are extension-specific, and most names do not
  // contain the extension token. Reject ones without a known requirement
  // instead of silently accepting unverifiable feature use.
  if (Arch == "riscv" && !CheckedFeature) {
    error(DiagnosticID::err_invalid_intrinsic, Location,
          {Name.str() + " has no known RISC-V target feature requirement"});
    return;
  }

  // SPIR-V intrinsics encode SPIR-V capabilities, which are not represented
  // as LLVM function target features. Rejecting them is the only conservative
  // choice until the dialect models those capabilities explicitly.
  if (Arch == "spirv") {
    error(DiagnosticID::err_invalid_intrinsic, Location,
          {Name.str() + " cannot be verified against function target "
                        "features"});
  }
}

bool Sema::Impl::validateInlineAsmTarget(llvm::StringRef Constraints,
                                         TokenIndex Location) {
  if (Constraints.empty())
    return true;
  auto Parsed = llvm::InlineAsm::ParseConstraints(Constraints);
  if (Parsed.empty())
    return true;

  std::string TripleText = getEffectiveTriple();
  llvm::Triple Triple(TripleText);
  clang::DiagnosticOptions DiagnosticOptions;
  llvm::IntrusiveRefCntPtr<clang::DiagnosticIDs> DiagnosticIDs(
      new clang::DiagnosticIDs());
  clang::DiagnosticsEngine Diagnostics(DiagnosticIDs, DiagnosticOptions,
                                       nullptr, false);
  clang::TargetOptions TargetOptions;
  TargetOptions.Triple = TripleText;
  std::unique_ptr<clang::TargetInfo> Target(
      clang::targets::AllocateTarget(Triple, TargetOptions));
  if (!Target)
    return true;

  auto ValidRegister = [&](llvm::StringRef Code) {
    if (!Code.starts_with("{") || !Code.ends_with("}"))
      return true;
    llvm::StringRef Name = Code.drop_front().drop_back();
    if (Name == "memory" || Name == "dirflag" || Name == "fpsr" ||
        Name == "flags" || Name == "cc")
      return true;
    return Target->isValidGCCRegisterName(Name);
  };

  llvm::SmallVector<clang::TargetInfo::ConstraintInfo, 4> Outputs;
  for (const llvm::InlineAsm::ConstraintInfo &Info : Parsed) {
    if (Info.Type == llvm::InlineAsm::isLabel)
      continue;
    if (Info.Type == llvm::InlineAsm::isClobber) {
      for (const std::string &CodeText : Info.Codes) {
        if (!ValidRegister(CodeText)) {
          error(DiagnosticID::err_inline_asm, Location,
                {"unknown target register in constraint '" + CodeText + "'"});
          return false;
        }
      }
      continue;
    }
    bool IsOutput = Info.Type == llvm::InlineAsm::isOutput;
    clang::TargetInfo::ConstraintInfo ClangInfo("", "");
    for (const std::string &CodeText : Info.Codes) {
      llvm::StringRef Code(CodeText);
      if (!ValidRegister(Code)) {
        error(DiagnosticID::err_inline_asm, Location,
              {"unknown target register in constraint '" + CodeText + "'"});
        return false;
      }
      if (Code.starts_with("{") || Code.empty())
        continue;
      // Matching input operands are checked against the output list by
      // InlineAsm::verify; their target register is validated above.
      if (!IsOutput) {
        bool Matching = !Code.empty();
        for (char Character : Code)
          Matching &= Character >= '0' && Character <= '9';
        if (Matching)
          continue;
      }
      std::string ClangConstraint;
      if (IsOutput) {
        ClangConstraint = "=";
        if (Info.isEarlyClobber)
          ClangConstraint += "&";
      } else if (Info.isIndirect) {
        ClangConstraint += "*";
      }
      ClangConstraint += CodeText;
      clang::TargetInfo::ConstraintInfo Candidate(ClangConstraint, "");
      bool Valid = IsOutput
                       ? Target->validateOutputConstraint(Candidate)
                       : Target->validateInputConstraint(Outputs, Candidate);
      if (!Valid) {
        error(DiagnosticID::err_inline_asm, Location,
              {"invalid target constraint '" + CodeText + "'"});
        return false;
      }
      ClangInfo = std::move(Candidate);
    }
    if (IsOutput)
      Outputs.push_back(std::move(ClangInfo));
  }
  return true;
}

bool Sema::Impl::validateInlineAsm(semir::TypeId FunctionType,
                                   llvm::StringRef Constraints,
                                   TokenIndex Location) {
  if (!validateInlineAsmTarget(Constraints, Location))
    return false;
  // Label constraints are lowered through blockaddress operands and are not
  // covered by InlineAsm::verify.
  if (Constraints.contains("!"))
    return true;
  const semir::Type &Record = Module.Types.get(FunctionType);
  if (Record.Kind != semir::TypeKind::Function)
    return true;
  llvm::LLVMContext Context;
  llvm::DenseMap<uint32_t, llvm::Type *> Cache;
  llvm::DenseSet<uint32_t> Active;
  std::string TypeError;
  llvm::Type *Result = getCDataLLVMType(semir::TypeId(Record.Data0), Context,
                                        Cache, Active, TypeError);
  if (!Result)
    return true;
  llvm::SmallVector<llvm::Type *, 8> Parameters;
  for (semir::TypeId Parameter :
       Module.Types.getTypeList(Record.Data1, Record.Data2)) {
    llvm::Type *Type =
        getCDataLLVMType(Parameter, Context, Cache, Active, TypeError);
    if (!Type)
      return true;
    Parameters.push_back(Type);
  }
  auto *Function =
      llvm::FunctionType::get(Result, Parameters, (Record.Flags & 1) != 0);
  if (llvm::Error VerifyError =
          llvm::InlineAsm::verify(Function, Constraints)) {
    error(DiagnosticID::err_inline_asm, Location,
          {llvm::toString(std::move(VerifyError))});
    return false;
  }
  return true;
}

llvm::Type *
Sema::Impl::getCDataLLVMType(semir::TypeId Type, llvm::LLVMContext &Context,
                             llvm::DenseMap<uint32_t, llvm::Type *> &Cache,
                             llvm::DenseSet<uint32_t> &Active,
                             std::string &Error) {
  auto Cached = Cache.find(Type.getRawEncoding());
  if (Cached != Cache.end())
    return Cached->second;
  const semir::Type &Record = Module.Types.get(Type);
  llvm::Type *Result = nullptr;
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    Result = llvm::Type::getVoidTy(Context);
    break;
  case semir::TypeKind::Integer:
    Result = llvm::Type::getIntNTy(Context, Record.Data0);
    break;
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(Record.Data0)) {
    case semir::FloatKind::Half:
      Result = llvm::Type::getHalfTy(Context);
      break;
    case semir::FloatKind::BFloat:
      Result = llvm::Type::getBFloatTy(Context);
      break;
    case semir::FloatKind::Float:
      Result = llvm::Type::getFloatTy(Context);
      break;
    case semir::FloatKind::Double:
      Result = llvm::Type::getDoubleTy(Context);
      break;
    case semir::FloatKind::X86_FP80:
      Result = llvm::Type::getX86_FP80Ty(Context);
      break;
    case semir::FloatKind::FP128:
      Result = llvm::Type::getFP128Ty(Context);
      break;
    case semir::FloatKind::PPC_FP128:
      Result = llvm::Type::getPPC_FP128Ty(Context);
      break;
    }
    break;
  case semir::TypeKind::Pointer:
    Result = llvm::PointerType::get(Context, Record.Data1);
    break;
  case semir::TypeKind::Array: {
    llvm::Type *Element = getCDataLLVMType(semir::TypeId(Record.Data0), Context,
                                           Cache, Active, Error);
    if (!Element)
      return nullptr;
    Result = llvm::ArrayType::get(Element, Record.Data1);
    break;
  }
  case semir::TypeKind::Vector: {
    llvm::Type *Element = getCDataLLVMType(semir::TypeId(Record.Data0), Context,
                                           Cache, Active, Error);
    if (!Element)
      return nullptr;
    if ((Record.Flags & 1) != 0)
      Result = llvm::ScalableVectorType::get(Element, Record.Data1);
    else
      Result = llvm::FixedVectorType::get(Element, Record.Data1);
    break;
  }
  case semir::TypeKind::Struct: {
    if ((Record.Flags & 2) != 0) {
      Error = "C API types cannot be opaque";
      return nullptr;
    }
    if (!Active.insert(Type.getRawEncoding()).second) {
      Error = "C API types cannot be recursive by value";
      return nullptr;
    }
    llvm::SmallVector<llvm::Type *, 8> Fields;
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1)) {
      llvm::Type *Element =
          getCDataLLVMType(Field, Context, Cache, Active, Error);
      if (!Element) {
        Active.erase(Type.getRawEncoding());
        return nullptr;
      }
      Fields.push_back(Element);
    }
    Result = llvm::StructType::get(Context, Fields, (Record.Flags & 1) != 0);
    Active.erase(Type.getRawEncoding());
    break;
  }
  default:
    Error = "type is not a C data type";
    return nullptr;
  }
  Cache[Type.getRawEncoding()] = Result;
  return Result;
}

llvm::Error Sema::Impl::validateCGlobalType(semir::TypeId Type, NodeId Node) {
  (void)Node;
  llvm::LLVMContext Context;
  llvm::DenseMap<uint32_t, llvm::Type *> Cache;
  llvm::DenseSet<uint32_t> Active;
  std::string TypeError;
  llvm::Type *LlvmType =
      getCDataLLVMType(Type, Context, Cache, Active, TypeError);
  if (!LlvmType)
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        TypeError.empty() ? "C global type is not representable in C"
                          : TypeError);
  if (LlvmType->isVoidTy() || LlvmType->isFunctionTy() ||
      LlvmType->isLabelTy() || LlvmType->isTokenTy() ||
      LlvmType->isMetadataTy() || LlvmType->isVectorTy())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "C global type is not representable in C");
  if (auto *Record = llvm::dyn_cast<llvm::StructType>(LlvmType))
    if (Record->getNumElements() == 0)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "C global type cannot be an empty struct");
  return llvm::Error::success();
}

void Sema::Impl::validateCApi() {
  if (CRecords.empty() && CEnums.empty() && CTypedefs.empty())
    return;

  std::string Source = "typedef __INT8_TYPE__ int8_t;\n"
                       "typedef __UINT8_TYPE__ uint8_t;\n"
                       "typedef __INT16_TYPE__ int16_t;\n"
                       "typedef __UINT16_TYPE__ uint16_t;\n"
                       "typedef __INT32_TYPE__ int32_t;\n"
                       "typedef __UINT32_TYPE__ uint32_t;\n"
                       "typedef __INT64_TYPE__ int64_t;\n"
                       "typedef __UINT64_TYPE__ uint64_t;\n"
                       "typedef __INTPTR_TYPE__ intptr_t;\n"
                       "typedef __UINTPTR_TYPE__ uintptr_t;\n";
  for (semir::NameId Include : Module.CIncludes)
    Source += "#include " + Module.Names.get(Include).str() + "\n";
  for (const std::string &Declaration : Module.CDeclarations)
    Source += Declaration + "\n";

  codegen::CImportLayouts Layouts;
  if (!getCImporter().queryLayouts(Source, Layouts))
    return;

  llvm::StringMap<const codegen::CImportLayoutRecord *> Records;
  llvm::StringMap<const codegen::CImportLayoutRecord *> Unions;
  llvm::StringMap<const codegen::CImportLayoutEnum *> Enums;
  llvm::StringMap<const codegen::CImportLayoutTypedef *> Typedefs;
  for (const codegen::CImportLayoutRecord &Info : Layouts.Records) {
    llvm::StringMap<const codegen::CImportLayoutRecord *> &Table =
        Info.Union ? Unions : Records;
    Table.try_emplace(Info.Name, &Info);
  }
  for (const codegen::CImportLayoutEnum &Info : Layouts.Enums)
    Enums.try_emplace(Info.Name, &Info);
  for (const codegen::CImportLayoutTypedef &Info : Layouts.Typedefs)
    Typedefs.try_emplace(Info.Name, &Info);

  llvm::LLVMContext Context;
  llvm::DataLayout DataLayout(Options.DataLayout);
  llvm::DenseMap<uint32_t, llvm::Type *> TypeCache;
  llvm::DenseSet<uint32_t> ActiveTypes;

  auto LayoutOf = [&](semir::TypeId Type, uint64_t &Size, uint64_t &Align,
                      const llvm::StructLayout *&StructLayout,
                      std::string &Message) -> bool {
    Message.clear();
    llvm::Type *LlvmType =
        getCDataLLVMType(Type, Context, TypeCache, ActiveTypes, Message);
    if (!LlvmType)
      return false;
    StructLayout = nullptr;
    if (auto *Record = llvm::dyn_cast<llvm::StructType>(LlvmType)) {
      StructLayout = DataLayout.getStructLayout(Record);
      Size = StructLayout->getSizeInBytes();
      Align = StructLayout->getAlignment().value();
    } else {
      Size = DataLayout.getTypeAllocSize(LlvmType);
      Align = DataLayout.getABITypeAlign(LlvmType).value();
    }
    return true;
  };

  auto TargetType = [&](llvm::StringRef Name) -> semir::TypeId {
    auto Found = NamedTypes.find(Name);
    return Found == NamedTypes.end() ? semir::TypeId() : Found->second;
  };

  for (const CRecordInfo &Info : CRecords) {
    const auto &Table = Info.Union ? Unions : Records;
    auto Found = Table.find(Info.Name);
    if (Found == Table.end()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot find C declaration for '" + Info.Name + "'"});
      continue;
    }
    const codegen::CImportLayoutRecord &CLayout = *Found->second;
    semir::TypeId Type = TargetType(Info.Target);
    if (!Type.isValid()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"unknown pllvm type for C declaration '" + Info.Name + "'"});
      continue;
    }
    uint64_t Size = 0;
    uint64_t Align = 0;
    const llvm::StructLayout *StructLayout = nullptr;
    std::string Message;
    if (!LayoutOf(Type, Size, Align, StructLayout, Message)) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("cannot validate C declaration '") + Info.Name +
             "': " + Message});
      continue;
    }
    uint64_t Csize = CLayout.Size;
    uint64_t Calign = CLayout.Align;
    if (Csize != Size || Calign != Align) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C declaration '") + Info.Name + "' has size " +
             llvm::Twine(Csize).str() + " and alignment " +
             llvm::Twine(Calign).str() + ", but the pllvm type has size " +
             llvm::Twine(Size).str() + " and alignment " +
             llvm::Twine(Align).str()});
      continue;
    }
    if (CLayout.Fields.size() != Info.Fields.size()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C declaration '") + Info.Name + "' has " +
             llvm::Twine(CLayout.Fields.size()).str() + " fields, but " +
             llvm::Twine(Info.Fields.size()).str() + " were declared"});
      continue;
    }
    if (Info.Union) {
      bool Mismatch = false;
      for (const codegen::CImportLayoutField &Field : CLayout.Fields)
        Mismatch |= Field.OffsetBits != 0;
      if (Mismatch)
        error(DiagnosticID::err_c_abi, Info.Node,
              {std::string("C union field offset mismatch in '") + Info.Name +
               "'"});
      continue;
    }
    bool HasBitField = false;
    for (const codegen::CImportLayoutField &Field : CLayout.Fields)
      HasBitField |= Field.BitWidth >= 0;
    if (HasBitField) {
      bool Mismatch = false;
      for (size_t I = 0; I != Info.Fields.size(); ++I) {
        if (!Info.Fields[I].BitWidth)
          continue;
        const codegen::CImportLayoutField &Field = CLayout.Fields[I];
        if (Field.BitWidth < 0 ||
            *Info.Fields[I].BitWidth != static_cast<unsigned>(Field.BitWidth))
          Mismatch = true;
        if (Field.OffsetBits + static_cast<uint64_t>(Field.BitWidth) >
            Csize * 8)
          Mismatch = true;
      }
      if (Mismatch)
        error(
            DiagnosticID::err_c_abi, Info.Node,
            {std::string("C bitfield layout mismatch in '") + Info.Name + "'"});
      continue;
    }
    if (StructLayout) {
      bool Mismatch = false;
      for (size_t I = 0; I != Info.Fields.size(); ++I) {
        uint64_t Expected = StructLayout->getElementOffset(I) * 8;
        if (CLayout.Fields[I].OffsetBits != Expected) {
          Mismatch = true;
          break;
        }
      }
      if (Mismatch) {
        error(DiagnosticID::err_c_abi, Info.Node,
              {std::string("C declaration '") + Info.Name +
               "' field offsets do not match the pllvm type"});
      }
    }
  }

  for (const CEnumInfo &Info : CEnums) {
    auto Found = Enums.find(Info.Name);
    if (Found == Enums.end()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot find C enum declaration for '" + Info.Name + "'"});
      continue;
    }
    semir::TypeId Type = TargetType(Info.Target);
    uint64_t Size = 0;
    uint64_t Align = 0;
    const llvm::StructLayout *StructLayout = nullptr;
    std::string Message;
    if (!Type.isValid() ||
        !LayoutOf(Type, Size, Align, StructLayout, Message)) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot validate C enum '" + Info.Name + "'"});
      continue;
    }
    const codegen::CImportLayoutEnum &CLayout = *Found->second;
    if (CLayout.Size != Size || CLayout.Align != Align) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C enum '") + Info.Name +
             "' layout does not match the pllvm type"});
      continue;
    }
    bool Mismatch = CLayout.Members.size() != Info.Members.size();
    for (size_t I = 0; !Mismatch && I != Info.Members.size(); ++I) {
      const codegen::CImportLayoutEnumMember &Member = CLayout.Members[I];
      if (Member.Name != Info.Members[I].Name)
        Mismatch = true;
      if (Info.Members[I].Value && *Info.Members[I].Value != Member.Value)
        Mismatch = true;
    }
    if (Mismatch)
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C enum '") + Info.Name +
             "' values do not match the annotation"});
  }

  for (const CTypedefInfo &Info : CTypedefs) {
    auto Found = Typedefs.find(Info.Name);
    if (Found == Typedefs.end()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot find C typedef '" + Info.Name + "'"});
      continue;
    }
    semir::TypeId Type = TargetType(Info.Target);
    uint64_t Size = 0;
    uint64_t Align = 0;
    const llvm::StructLayout *StructLayout = nullptr;
    std::string Message;
    if (!Type.isValid() ||
        !LayoutOf(Type, Size, Align, StructLayout, Message)) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot validate C typedef '" + Info.Name + "'"});
      continue;
    }
    const codegen::CImportLayoutTypedef &CLayout = *Found->second;
    if (CLayout.Size != Size || CLayout.Align != Align) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C typedef '") + Info.Name +
             "' layout does not match the pllvm type"});
    }
  }
}

void Sema::Impl::resolveDeferredFunctions() {
  for (const auto &Entry : DeferredFunctions) {
    llvm::StringRef Name = Entry.getKey();
    semir::FunctionId Placeholder = Entry.getValue();
    auto Real = FunctionNames.find(Name);
    if (Real == FunctionNames.end()) {
      // A skipped C macro was already diagnosed at the call site.
      if (CImporterState && CImporterState->isSkippedMacro(Name))
        continue;
      auto Location = DeferredLocations.find(Placeholder.getRawEncoding());
      error(DiagnosticID::err_unknown_symbol,
            Location == DeferredLocations.end() ? TokenIndex()
                                                : Location->second,
            {Name.str()});
      continue;
    }
    semir::Function &Target = Module.Functions[Real->second.getRawEncoding()];
    semir::TypeId TargetType = Target.Type;
    semir::ConstantId Replacement =
        Module.Constants.addFunction(TargetType, Real->second);
    for (semir::Function &Function : Module.Functions)
      for (semir::BlockId Block : Function.Blocks)
        for (semir::InstId Instance : Module.Blocks.get(Block).Insts) {
          auto ReferencesPlaceholder = [&](semir::ValueId Operand) {
            if (!Operand.isValid())
              return false;
            const semir::Value &Value = Module.Values.get(Operand);
            if (Value.Kind != semir::ValueKind::Constant)
              return false;
            const semir::Constant &Constant =
                Module.Constants.get(semir::ConstantId(Value.Data));
            return Constant.Kind == semir::ConstantKind::Function &&
                   Constant.Data0 == Placeholder.getRawEncoding();
          };
          if (llvm::none_of(Module.Insts.getOperands(Instance),
                            ReferencesPlaceholder))
            continue;
          llvm::SmallVector<semir::ValueId, 4> Operands(
              Module.Insts.getOperands(Instance));
          for (semir::ValueId &Operand : Operands)
            if (ReferencesPlaceholder(Operand))
              Operand =
                  Module.Values.add(semir::ValueKind::Constant, TargetType,
                                    Replacement.getRawEncoding());
          Module.Insts.setOperands(Instance, Operands);
          semir::Inst &Inst = Module.Insts.get(Instance);
          if (Inst.Kind == semir::Opcode::Call ||
              Inst.Kind == semir::Opcode::Invoke ||
              Inst.Kind == semir::Opcode::CallBr) {
            semir::InstExtra &Extra = Module.Insts.getExtra(Instance);
            Extra.Extra1 = static_cast<uint32_t>(Operands.size() - 1);
          }
        }
    Module.Functions[Placeholder.getRawEncoding()].IsPlaceholder = true;
  }

  llvm::SmallVector<uint32_t, 0> Remap(Module.Functions.size(), ~0u);
  llvm::SmallVector<semir::Function, 0> Compacted;
  for (size_t I = 0; I != Module.Functions.size(); ++I) {
    if (Module.Functions[I].IsPlaceholder)
      continue;
    Remap[I] = static_cast<uint32_t>(Compacted.size());
    Compacted.push_back(std::move(Module.Functions[I]));
  }
  Module.Functions = std::move(Compacted);
  Module.Constants.remapFunctions(Remap);
  for (size_t I = 0; I != Module.Blocks.size(); ++I) {
    semir::BlockId Block(I);
    semir::FunctionId Parent = Module.Blocks.get(Block).Parent;
    if (Parent.isValid() && Parent.getRawEncoding() < Remap.size() &&
        Remap[Parent.getRawEncoding()] != ~0u)
      Module.Blocks.get(Block).Parent =
          semir::FunctionId(Remap[Parent.getRawEncoding()]);
  }
  auto RemapFunctionMap = [&](auto &Map) {
    for (auto &Entry : Map) {
      uint32_t Index = Entry.getValue().getRawEncoding();
      if (Index < Remap.size() && Remap[Index] != ~0u)
        Entry.setValue(semir::FunctionId(Remap[Index]));
    }
  };
  RemapFunctionMap(FunctionNames);
  RemapFunctionMap(TemplateDependencyFunctions);
}

void Sema::Impl::preinstantiateTemplates() {
  if (Templates.empty())
    return;
  for (const FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody || !Info.ID.isValid())
      continue;
    ParsedFile *SavedFile = ActiveFile;
    if (Info.File)
      ActiveFile = Info.File;
    llvm::scope_exit RestoreFile([&] { ActiveFile = SavedFile; });
    uint32_t Begin = Info.BodyOpen.getRawEncoding() + 1;
    uint32_t End = Info.BodyEnd.getRawEncoding();
    for (uint32_t I = Begin; I < End; ++I) {
      if (this->syntax().Tokens.getToken(TokenIndex(I)).Kind !=
              TokenKind::GlobalName ||
          I + 1 >= End ||
          this->syntax().Tokens.getToken(TokenIndex(I + 1)).Kind !=
              TokenKind::Less)
        continue;
      std::string Name =
          stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(I)));
      if (!hasTemplate(Name))
        continue;
      TokenCursor Cursor(this->syntax().Tokens, TokenIndex(I),
                         TokenIndex(End - 1));
      parseTemplateReference(semir::TypeId(), Cursor, 0);
      I = Cursor.getIndex().getRawEncoding() > I
              ? Cursor.getIndex().getRawEncoding() - 1
              : I;
    }
  }
}

void Sema::Impl::prepareGlobalNames() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::Global)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    std::string Name = stripSigil(Cursor.spelling());
    if (Name.empty() || GlobalNames.count(Name))
      continue;
    if (ImportedSymbols.contains(Name)) {
      error(DiagnosticID::err_duplicate_definition, Item, {Name});
      continue;
    }
    Cursor.advance();
    Cursor.consume(TokenKind::Equal);
    semir::Linkage Linkage = semir::Linkage::External;
    semir::Visibility Visibility = semir::Visibility::Default;
    semir::DLLStorageClass DllStorage = semir::DLLStorageClass::Default;
    bool DsoLocal = false;
    parseLinkageAndVisibility(Cursor, Linkage, Visibility, DllStorage,
                              DsoLocal);
    while (!Cursor.atEnd() && !Cursor.atKeyword("global") &&
           !Cursor.atKeyword("constant"))
      Cursor.advance();
    Cursor.consumeKeyword("global");
    Cursor.consumeKeyword("constant");
    semir::TypeId Type = parseType(Cursor);
    semir::Global Placeholder;
    Placeholder.Name = Module.Names.add(Name);
    Placeholder.Type = Type;
    Placeholder.Init =
        Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
    Placeholder.IsDeclaration = true;
    semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
    Module.Globals.push_back(Placeholder);
    GlobalNames[Name] = Id;
  }
}

void Sema::Impl::prepareGlobals() {
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (!isEnabled(Item))
      continue;
    if (Kind == NodeKind::Alias || Kind == NodeKind::IFunc)
      parseGlobal(Item);
  }
  // Pre-register global names and types so initializers can refer forward.
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (!isEnabled(Item))
      continue;
    if (Kind == NodeKind::Alias || Kind == NodeKind::IFunc)
      continue;
    if (Kind == NodeKind::Global || Kind == NodeKind::Comdat) {
      if (Kind == NodeKind::Comdat) {
        TokenCursor Cursor(this->syntax().Tokens,
                           this->syntax().Tree.getTokenIndex(Item),
                           this->syntax().Tree.getEndTokenIndex(Item));
        std::string Name = stripSigil(Cursor.spelling());
        Cursor.advance();
        Cursor.consume(TokenKind::Equal);
        std::string ComdatKind;
        if (Cursor.atKeyword("comdat")) {
          Cursor.advance();
          ComdatKind = Cursor.spelling().str();
        }
        semir::Comdat Comdat;
        Comdat.Name = Module.Names.add(Name);
        Comdat.Kind = Module.Names.add(ComdatKind);
        semir::ComdatId Id(static_cast<uint32_t>(Module.Comdats.size()));
        Module.Comdats.push_back(Comdat);
        Comdats[Name] = Id;
        continue;
      }
      parseGlobal(Item);
      GlobalNodes.push_back(Item);
    }
  }
}

void Sema::Impl::parseGlobal(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  semir::NameId NameId;
  bool IsPublic = Cursor.consumeKeyword("pub");
  std::string Name = stripSigil(Cursor.spelling());
  TokenIndex NameIndex = Cursor.getIndex();
  if (llvm::StringRef(Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, NameIndex, {Name});
  if (llvm::StringRef(Name).starts_with("llvm.")) {
    llvm::Intrinsic::ID Intrinsic = llvm::Intrinsic::lookupIntrinsicID(Name);
    if (Intrinsic == llvm::Intrinsic::not_intrinsic) {
      // clang emits these as special globals, not as functions.
      bool SpecialGlobal =
          Name == "llvm.used" || Name == "llvm.compiler.used" ||
          Name == "llvm.global_ctors" || Name == "llvm.global_dtors" ||
          Name == "llvm.global.annotations" || Name == "llvm.linker.options" ||
          Name == "llvm.embedded.module" || Name == "llvm.commandline";
      if (!SpecialGlobal)
        error(DiagnosticID::err_invalid_intrinsic, NameIndex, {Name});
    } else {
      llvm::StringRef Triple = Options.TargetTriple;
      auto CheckTarget = [&](llvm::StringRef Prefix, llvm::StringRef Arch) {
        if (llvm::StringRef(Name).starts_with(Prefix) &&
            !Triple.starts_with(Arch))
          error(DiagnosticID::err_invalid_intrinsic, NameIndex,
                {Name + " is not available for target " + Triple.str()});
      };
      CheckTarget("llvm.x86.", "x86_64");
      CheckTarget("llvm.aarch64.", "aarch64");
      CheckTarget("llvm.riscv.", "riscv");
    }
  }
  if (FunctionNames.count(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  NameId = Module.Names.add(Name);
  Cursor.advance();
  if (!expect(Cursor, TokenKind::Equal, "="))
    return;

  semir::Linkage Linkage = semir::Linkage::External;
  semir::Visibility Visibility = semir::Visibility::Default;
  semir::DLLStorageClass DllStorage = semir::DLLStorageClass::Default;
  bool DsoLocal = false;
  bool IsThreadLocal = false;
  semir::TLSModel TlsModel = semir::TLSModel::GeneralDynamic;
  uint8_t UnnamedAddr = 0;
  bool ExternallyInitialized = false;
  unsigned AddressSpace = 0;
  bool IsDeclaration = false;
  auto ParseTlsModel = [&]() {
    IsThreadLocal = true;
    Cursor.advance();
    if (!Cursor.at(TokenKind::LParen))
      return;
    Cursor.advance();
    if (Cursor.atKeyword("localdynamic"))
      TlsModel = semir::TLSModel::LocalDynamic;
    else if (Cursor.atKeyword("initialexec"))
      TlsModel = semir::TLSModel::InitialExec;
    else if (Cursor.atKeyword("localexec"))
      TlsModel = semir::TLSModel::LocalExec;
    else
      TlsModel = semir::TLSModel::GeneralDynamic;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen))
      Cursor.advance();
    Cursor.consume(TokenKind::RParen);
  };
  while (!Cursor.atEnd()) {
    TokenIndex Before = Cursor.getIndex();
    if (Cursor.atKeyword("external")) {
      IsDeclaration = true;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("alias") || Cursor.atKeyword("ifunc"))
      break;
    parseLinkageAndVisibility(Cursor, Linkage, Visibility, DllStorage,
                              DsoLocal);
    if (Cursor.getIndex() != Before)
      continue;
    if (Cursor.atKeyword("thread_local")) {
      ParseTlsModel();
      continue;
    }
    if (Cursor.atKeyword("unnamed_addr")) {
      UnnamedAddr = 1;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("local_unnamed_addr")) {
      UnnamedAddr = 2;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("externally_initialized")) {
      ExternallyInitialized = true;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("addrspace")) {
      Cursor.advance();
      expect(Cursor, TokenKind::LParen, "(");
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        AddressSpace = static_cast<unsigned>(Value);
      }
      Cursor.advance();
      expect(Cursor, TokenKind::RParen, ")");
      continue;
    }
    break;
  }

  if (Cursor.atKeyword("alias") || Cursor.atKeyword("ifunc")) {
    if (GlobalNames.count(Name) || AliasNames.contains(Name)) {
      error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
      return;
    }
    AliasNames.insert(Name);
    bool IsIFunc = Cursor.atKeyword("ifunc");
    if (IsIFunc && IsThreadLocal)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"ifunc cannot be thread_local"});
    Cursor.advance();
    semir::TypeId Type = parseType(Cursor);
    Cursor.consume(TokenKind::Comma);
    semir::TypeId AliaseeType = parseType(Cursor);
    semir::ValueId Aliasee = parseValue(AliaseeType, Cursor);
    semir::Alias Alias;
    Alias.Name = NameId;
    Alias.Type = Type;
    Alias.Aliasee = Aliasee;
    Alias.Link = Linkage;
    Alias.Vis = Visibility;
    Alias.DLLStorage = DllStorage;
    Alias.IsIFunc = IsIFunc;
    Alias.IsThreadLocal = IsThreadLocal;
    Alias.TLS = TlsModel;
    Alias.DsoLocal = DsoLocal;
    Alias.UnnamedAddr = UnnamedAddr;
    if (DllStorage != semir::DLLStorageClass::Default) {
      if (Linkage == semir::Linkage::Internal ||
          Linkage == semir::Linkage::Private)
        error(DiagnosticID::err_invalid_instruction, NameIndex,
              {"local linkage cannot have a DLL storage class"});
      else if (DllStorage == semir::DLLStorageClass::Import)
        error(DiagnosticID::err_invalid_instruction, NameIndex,
              {"dllimport on an alias is not supported by LLVM 24"});
    }
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("partition")) {
        Cursor.advance();
        Alias.Partition = Module.Names.add(parseString(Cursor));
      } else if (Cursor.at(TokenKind::MetadataName)) {
        if (!IsIFunc)
          error(DiagnosticID::err_invalid_instruction, Cursor.getIndex(),
                {"metadata attachments are only valid on ifunc"});
        else
          parseMetadataAttachment(Cursor, Alias.MetadataAttachments);
      } else {
        Cursor.advance();
      }
    }
    semir::AliasId AliasId(static_cast<uint32_t>(Module.Aliases.size()));
    Module.Aliases.push_back(Alias);
    AliasIds[Name] = AliasId;
    (void)AliasId;
    return;
  }

  bool IsConstant = false;
  if (Cursor.atKeyword("global")) {
    Cursor.advance();
  } else if (Cursor.atKeyword("constant")) {
    IsConstant = true;
    Cursor.advance();
  } else {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"global", Cursor.spelling().str()});
    return;
  }

  for (NodeId Child : this->syntax().Tree.children(Node)) {
    if (this->syntax().Tree.getNodeKind(Child) != NodeKind::Type)
      continue;
    TokenCursor TypeCursor(this->syntax().Tokens,
                           this->syntax().Tree.getTokenIndex(Child),
                           this->syntax().Tree.getEndTokenIndex(Child));
    Cursor = TokenCursor(this->syntax().Tokens, TypeCursor.getIndex(),
                         this->syntax().Tree.getEndTokenIndex(Node));
    break;
  }
  semir::TypeId Type = parseType(Cursor);
  validateRuntimeType(Type, Cursor.getIndex());
  semir::ConstantId Init =
      Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
  if (!IsDeclaration && !Cursor.atEnd() && !Cursor.at(TokenKind::Comma))
    Init = parseConstant(Type, Cursor);
  else if (!Cursor.atEnd() && Cursor.at(TokenKind::Comma))
    IsDeclaration = true;
  else if (Cursor.atEnd())
    IsDeclaration = true;

  semir::Global Global;
  Global.Name = NameId;
  Global.Type = Type;
  Global.Init = Init;
  Global.Link = Linkage;
  Global.Vis = Visibility;
  Global.DLLStorage = DllStorage;
  Global.IsConstant = IsConstant;
  Global.IsDeclaration = IsDeclaration;
  Global.IsExported = IsPublic;
  Global.IsThreadLocal = IsThreadLocal;
  Global.TLS = TlsModel;
  Global.AddressSpace = AddressSpace;
  Global.DsoLocal = DsoLocal;
  Global.ExternallyInitialized = ExternallyInitialized;
  Global.UnnamedAddr = UnnamedAddr;
  if (DllStorage != semir::DLLStorageClass::Default) {
    if (Linkage == semir::Linkage::Internal ||
        Linkage == semir::Linkage::Private)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"local linkage cannot have a DLL storage class"});
    else if (DllStorage == semir::DLLStorageClass::Import && !IsDeclaration)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"dllimport requires a global declaration"});
  }

  while (!Cursor.atEnd()) {
    if (Cursor.at(TokenKind::AttrGroup) || Cursor.at(TokenKind::String) ||
        (Cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(Cursor.spelling()))) {
      llvm::SmallVector<semir::AttributeId, 0> Attributes;
      parseAttributes(Cursor, Attributes, false);
      Global.Attributes.append(Attributes.begin(), Attributes.end());
      continue;
    }
    if (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        TokenIndex AlignmentIndex = Cursor.getIndex();
        uint64_t Alignment = 0;
        if (!Cursor.spelling().getAsInteger(10, Alignment) &&
            isValidAlignment(Alignment))
          Global.Alignment = static_cast<uint32_t>(Alignment);
        else
          error(DiagnosticID::err_invalid_attribute, AlignmentIndex,
                {"alignment must be a non-zero power of two"});
        Cursor.advance();
      } else if (Cursor.atKeyword("section")) {
        Cursor.advance();
        Global.Section = Module.Names.add(parseString(Cursor));
      } else if (Cursor.atKeyword("partition")) {
        Cursor.advance();
        Global.Partition = Module.Names.add(parseString(Cursor));
      } else if (Cursor.atKeyword("comdat")) {
        Cursor.advance();
        if (Cursor.at(TokenKind::LParen)) {
          Cursor.advance();
          std::string ComdatName = stripSigil(Cursor.spelling());
          Cursor.advance();
          Cursor.consume(TokenKind::RParen);
          Global.Comdat = Module.Names.add(ComdatName);
        } else {
          Global.Comdat = Module.Names.add(stripSigil(Cursor.spelling()));
          Cursor.advance();
        }
      } else if (Cursor.at(TokenKind::MetadataName)) {
        parseMetadataAttachment(Cursor, Global.MetadataAttachments);
      } else if (Cursor.atKeyword("no_sanitize_address") ||
                 Cursor.atKeyword("no_sanitize_hwaddress") ||
                 Cursor.atKeyword("sanitize_memtag") ||
                 Cursor.atKeyword("sanitize_address_dyninit") ||
                 Cursor.atKeyword("code_model") ||
                 Cursor.atKeyword("toc-data")) {
        // These are global properties in LLVM 24, not attribute-set entries.
        llvm::StringRef Property = Cursor.spelling();
        TokenIndex PropertyLocation = Cursor.getIndex();
        Cursor.advance();
        if (Property == "no_sanitize_address")
          Global.SanitizerMetadata |= 1;
        else if (Property == "no_sanitize_hwaddress")
          Global.SanitizerMetadata |= 2;
        else if (Property == "sanitize_memtag")
          Global.SanitizerMetadata |= 4;
        else if (Property == "sanitize_address_dyninit")
          Global.SanitizerMetadata |= 8;
        else if (Property == "code_model") {
          llvm::StringRef Model;
          if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString))
            Model = Cursor.spelling();
          if (Model.size() >= 2 && Model.front() == '"' && Model.back() == '"')
            Model = Model.slice(1, Model.size() - 1);
          // llvm::CodeModel::Model order.
          std::optional<int> CodeModel =
              llvm::StringSwitch<std::optional<int>>(Model)
                  .Case("tiny", 0)
                  .Case("small", 1)
                  .Case("kernel", 2)
                  .Case("medium", 3)
                  .Case("large", 4)
                  .Default(std::nullopt);
          if (!CodeModel) {
            error(DiagnosticID::err_invalid_attribute, PropertyLocation,
                  {"unknown code model '" + Model.str() + "'"});
          } else {
            Global.CodeModel = static_cast<int8_t>(*CodeModel);
          }
          if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString))
            Cursor.advance();
        } else {
          // LLVM 24 has no textual representation for toc-data.
          error(DiagnosticID::err_invalid_attribute, PropertyLocation,
                {"global property 'toc-data' is not supported in LLVM 24"});
          if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString))
            Cursor.advance();
        }
        Cursor.consume(TokenKind::RParen);
      } else {
        Cursor.advance();
      }
    } else {
      break;
    }
  }

  validateTargetAttributeTargets(Global.Attributes, NameIndex);

  if (hasAttribute(Node, "c_global")) {
    std::string Cname = getAttributeString(Node, "c_global");
    if (Cname.empty() || Cname == "c_global")
      Cname = Name;
    if (Linkage == semir::Linkage::Internal ||
        Linkage == semir::Linkage::Private) {
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_global] requires external linkage"});
    } else if (IsDeclaration) {
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_global] requires a global definition"});
    } else if (!isValidCName(Cname)) {
      error(DiagnosticID::err_c_abi, Node,
            {"invalid C global name '" + Cname + "'"});
    } else if (CLinkNames.count(Cname)) {
      error(DiagnosticID::err_c_abi, Node,
            {"C name '" + Cname + "' is already used by " + CLinkNames[Cname]});
    } else if (auto Clash = CIdentifierNames.find(Cname);
               Clash != CIdentifierNames.end()) {
      error(DiagnosticID::err_c_abi, Node,
            {"C name '" + Cname + "' is already used by " + Clash->second});
    } else if (llvm::Error TypeError = validateCGlobalType(Global.Type, Node)) {
      error(DiagnosticID::err_c_abi, Node,
            {llvm::toString(std::move(TypeError))});
    } else {
      auto Self = GlobalNames.find(Name);
      auto Occupying = GlobalNames.find(Cname);
      if (FunctionNames.count(Cname) ||
          (Occupying != GlobalNames.end() &&
           (Self == GlobalNames.end() || Occupying->second != Self->second))) {
        error(DiagnosticID::err_c_abi, Node,
              {"C name '" + Cname + "' conflicts with an existing symbol"});
      } else {
        CLinkNames[Cname] = "another exported symbol";
        Global.HasCExport = true;
        if (Cname != Name) {
          Global.Name = Module.Names.add(Cname);
          Global.CExportName = Global.Name;
        }
      }
    }
  }
  if (AliasNames.contains(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  auto Existing = GlobalNames.find(Name);
  if (Existing != GlobalNames.end()) {
    semir::Global &Stored = Module.Globals[Existing->second.getRawEncoding()];
    if (!Stored.IsDeclaration) {
      error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
      return;
    }
    Stored = Global;
    return;
  }
  semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(Global);
  GlobalNames[Name] = Id;
}

void Sema::Impl::prepareBuiltinGlobals() {
  if (GlobalNames.count("__FILE__") || FunctionNames.count("__FILE__"))
    return;
  bool Referenced = false;
  for (uint32_t Index = 0; Index < Parsed.Tokens.size(); ++Index) {
    TokenIndex CurrentTokenIndex(Index);
    if (Parsed.Tokens.getToken(CurrentTokenIndex).Kind ==
            TokenKind::GlobalName &&
        Parsed.Tokens.getSpelling(CurrentTokenIndex) == "@__FILE__") {
      Referenced = true;
      break;
    }
  }
  if (!Referenced)
    return;
  std::string Value = Options.SourceFilename;
  if (Value.empty())
    Value = Options.ModulePath;
  semir::TypeId I8 = Module.Types.addInteger(8);
  semir::TypeId Type = Module.Types.addArray(I8, Value.size() + 1);
  semir::Global Global;
  Global.Name = Module.Names.add("__FILE__");
  Global.Type = Type;
  Global.Init = Module.Constants.addString(Type, Value);
  Global.Link = semir::Linkage::Private;
  Global.IsConstant = true;
  Global.UnnamedAddr = 2;
  Global.Alignment = 1;
  semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(Global);
  GlobalNames["__FILE__"] = Id;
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

std::string Sema::Impl::dependencyTemplateKey(llvm::StringRef Name) {
  return ("\x01" + Name).str();
}

bool Sema::Impl::importTemplateDependencyType(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyTypes.count(Name))
    return true;
  for (const semir::ExportedType &Exported :
       ActiveTemplateModule->ExportedTypes) {
    if (ActiveTemplateModule->Names.get(Exported.Name) != Name)
      continue;
    TemplateDependencyTypes[Name] = importType(
        *ActiveTemplateModule, Exported.Type, TemplateTypeImportCache);
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyConstant(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyConstants.count(Name))
    return true;
  for (const semir::ExportedConstant &Exported :
       ActiveTemplateModule->ExportedConstants) {
    if (ActiveTemplateModule->Names.get(Exported.Name) != Name)
      continue;
    TemplateDependencyConstants[Name] =
        importConstant(*ActiveTemplateModule, Exported.Value,
                       TemplateConstantImportCache, TemplateTypeImportCache);
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyFunction(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyFunctions.count(Name))
    return true;
  for (const semir::Function &Function : ActiveTemplateModule->Functions) {
    if (ActiveTemplateModule->Names.get(Function.Name) != Name)
      continue;
    if (Function.Link == semir::Linkage::Internal ||
        Function.Link == semir::Linkage::Private)
      continue;
    const semir::Module &Source = *ActiveTemplateModule;
    semir::Function Declaration;
    Declaration.Name = Module.Names.add(Name);
    Declaration.Type =
        importType(Source, Function.Type, TemplateTypeImportCache);
    Declaration.Link = Function.Link;
    Declaration.Vis = Function.Vis;
    Declaration.DLLStorage = Function.DLLStorage;
    Declaration.CC = Function.CC;
    Declaration.DsoLocal = Function.DsoLocal;
    Declaration.UnnamedAddr = Function.UnnamedAddr;
    Declaration.AddressSpace = Function.AddressSpace;
    Declaration.HasFastMathDefaults = Function.HasFastMathDefaults;
    Declaration.FastMathFlags = Function.FastMathFlags;
    Declaration.MayUnwind = Function.MayUnwind;
    Declaration.NoDefaultAttributes = Function.NoDefaultAttributes;
    Declaration.IsDeclaration = true;
    Declaration.IsExternal = true;
    auto ImportName = [&](semir::NameId Imported) {
      return Imported.isValid() ? Module.Names.add(Source.Names.get(Imported))
                                : semir::NameId();
    };
    Declaration.Partition = ImportName(Function.Partition);
    Declaration.Section = ImportName(Function.Section);
    Declaration.Comdat = ImportName(Function.Comdat);
    Declaration.GC = ImportName(Function.GC);
    Declaration.Personality = ImportName(Function.Personality);
    if (Function.TargetCpu.isValid())
      Declaration.TargetCpu = ImportName(Function.TargetCpu);
    if (Function.TargetFeatures.isValid())
      Declaration.TargetFeatures = ImportName(Function.TargetFeatures);
    if (Function.TuneCpu.isValid())
      Declaration.TuneCpu = ImportName(Function.TuneCpu);
    llvm::DenseMap<uint32_t, semir::TypeId> AttributeTypeCache;
    for (semir::AttributeId Attribute : Function.Attributes)
      Declaration.Attributes.push_back(
          importAttribute(Source, Attribute, AttributeTypeCache));
    for (semir::AttributeId Attribute : Function.ReturnAttributes)
      Declaration.ReturnAttributes.push_back(
          importAttribute(Source, Attribute, AttributeTypeCache));
    const semir::Type &Type = Module.Types.get(Declaration.Type);
    llvm::ArrayRef<semir::TypeId> Parameters =
        Module.Types.getTypeList(Type.Data1, Type.Data2);
    for (size_t Index = 0; Index != Parameters.size(); ++Index) {
      semir::ValueId Value =
          Module.Values.add(semir::ValueKind::Argument, Parameters[Index],
                            static_cast<uint32_t>(Index));
      Declaration.Params.push_back(Value);
      Declaration.ParamNames.push_back(
          Module.Names.add(Index < Function.ParamNames.size()
                               ? Source.Names.get(Function.ParamNames[Index])
                               : llvm::StringRef()));
      llvm::SmallVector<semir::AttributeId, 0> ParamAttributes;
      if (Index < Function.ParamAttributes.size())
        for (semir::AttributeId Attribute : Function.ParamAttributes[Index])
          ParamAttributes.push_back(
              importAttribute(Source, Attribute, AttributeTypeCache));
      Declaration.ParamAttributes.push_back(std::move(ParamAttributes));
    }
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Declaration);
    TemplateDependencyFunctions[Name] = Id;
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyTemplate(llvm::StringRef Name) {
  if (!ActiveTemplateModule)
    return false;
  std::string Key = dependencyTemplateKey(Name);
  if (TemplateDependencyTemplates.count(Key))
    return true;
  for (const semir::MetaItem &Item : ActiveTemplateModule->MetaItems) {
    if (Item.Kind != semir::MetaItemKind::Template ||
        ActiveTemplateModule->Names.get(Item.Name) != Name || Item.Text.empty())
      continue;
    FileID File = SourceManagerRef.addBuffer(
        ("<template>." + ActiveTemplateModule->ModulePath + "." + Name).str(),
        Item.Text);
    TokenizedBuffer Tokens =
        Lexer::tokenize(SourceManagerRef, File, Diagnostics);
    auto Parsed = std::make_unique<ParsedFile>(
        Parser::parseTokens(SourceManagerRef, std::move(Tokens), Diagnostics));
    NodeId TemplateNode;
    for (NodeId Node : Parsed->Items)
      if (Parsed->Tree.getNodeKind(Node) == NodeKind::MetaTemplate) {
        TemplateNode = Node;
        break;
      }
    if (!TemplateNode.isValid())
      return false;
    llvm::StringMap<semir::MetadataId> SavedMetadataDefs;
    SavedMetadataDefs.swap(MetadataDefs);
    ParsedFile *SavedMetadataFile = ActiveFile;
    ActiveFile = Parsed.get();
    prepareMetadata();
    ActiveFile = SavedMetadataFile;
    llvm::StringMap<semir::MetadataId> TemplateMetadata;
    TemplateMetadata.swap(MetadataDefs);
    MetadataDefs.swap(SavedMetadataDefs);
    llvm::StringMap<TemplateDef> SavedTemplates;
    SavedTemplates.swap(Templates);
    ParsedFile *SavedFile = ActiveFile;
    const semir::Module *SavedModule = ActiveTemplateModule;
    ActiveFile = Parsed.get();
    parseTemplateDefinition(TemplateNode);
    ActiveFile = SavedFile;
    ActiveTemplateModule = SavedModule;
    if (Templates.empty()) {
      Templates.swap(SavedTemplates);
      return false;
    }
    TemplateDef Definition = std::move(Templates.begin()->second);
    Templates.swap(SavedTemplates);
    Definition.File = Parsed.get();
    Definition.DefiningModule = ActiveTemplateModule->ModulePath;
    Definition.SourceModule = ActiveTemplateModule;
    Definition.MetadataDefs = std::move(TemplateMetadata);
    Definition.Imported = true;
    ImportedFiles.push_back(std::move(Parsed));
    Templates.try_emplace(Key, std::move(Definition));
    TemplateDependencyTemplates.insert(Key);
    return true;
  }
  return false;
}

std::optional<semir::ConstantId>
Sema::Impl::getConstValue(llvm::StringRef Name) {
  if (ImportedSymbols.contains(Name))
    UsedImportedSymbols.insert(Name);
  if (const ConstValue *Local = findLocalConst(Name))
    return Local->Value;
  auto Binding = ConstBindings.find(Name);
  if (Binding != ConstBindings.end())
    return Binding->second;
  auto It = ConstValues.find(Name);
  if (It != ConstValues.end())
    return It->second.Value;
  if (ensureConstParsed(Name))
    return ConstValues[Name].Value;
  auto Dependency = TemplateDependencyConstants.find(Name);
  if (Dependency != TemplateDependencyConstants.end())
    return Dependency->second;
  if (importTemplateDependencyConstant(Name))
    return TemplateDependencyConstants[Name];
  return std::nullopt;
}

void Sema::Impl::prepareConstants() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaConst)
      continue;
    if (!isEnabled(Item))
      continue;
    uint32_t Position =
        this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
    if (Position + 1 >= this->syntax().Tokens.size())
      continue;
    ConstDefinitionNodes[stripSigil(
        this->syntax().Tokens.getSpelling(TokenIndex(Position + 1)))] = Item;
  }
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaConst)
      continue;
    if (!isEnabled(Item))
      continue;
    uint32_t Position =
        this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
    if (Position + 1 >= this->syntax().Tokens.size())
      continue;
    ensureConstParsed(stripSigil(
        this->syntax().Tokens.getSpelling(TokenIndex(Position + 1))));
  }
}

semir::AttributeId Sema::Impl::importAttribute(
    const semir::Module &Source, semir::AttributeId Id,
    llvm::DenseMap<uint32_t, semir::TypeId> &TypeCache) {
  const semir::Attribute &Attribute = Source.Attributes.get(Id);
  semir::Attribute Copy;
  Copy.Kind = Attribute.Kind;
  Copy.Name = Module.Names.add(Source.Names.get(Attribute.Name));
  Copy.Value = Attribute.Value;
  if (Attribute.Type.isValid())
    Copy.Type = importType(Source, Attribute.Type, TypeCache);
  Copy.Values = Attribute.Values;
  for (semir::TypeId Type : Attribute.Types)
    Copy.Types.push_back(importType(Source, Type, TypeCache));
  Copy.Data0 = Attribute.Data0;
  Copy.Data1 = Attribute.Data1;
  if (Attribute.Text.isValid())
    Copy.Text = Module.Names.add(Source.Names.get(Attribute.Text));
  return Module.Attributes.add(Copy);
}

semir::TypeId
Sema::Impl::importType(const semir::Module &Source, semir::TypeId Type,
                       llvm::DenseMap<uint32_t, semir::TypeId> &Cache) {
  auto Cached = Cache.find(Type.getRawEncoding());
  if (Cached != Cache.end())
    return Cached->second;
  const semir::Type &Record = Source.Types.get(Type);
  semir::TypeId Result;
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    Result = Module.VoidType;
    break;
  case semir::TypeKind::Integer:
    Result = Module.Types.addInteger(Record.Data0);
    break;
  case semir::TypeKind::Byte:
    Result = Module.Types.addByte(Record.Data0);
    break;
  case semir::TypeKind::X86AMX:
    Result = Module.Types.addX86AMX();
    break;
  case semir::TypeKind::Float:
    Result = Module.Types.addFloat(static_cast<semir::FloatKind>(Record.Data0));
    break;
  case semir::TypeKind::Pointer:
    Result = Module.Types.addPointer(Record.Data1);
    break;
  case semir::TypeKind::Array:
    Result = Module.Types.addArray(
        importType(Source, semir::TypeId(Record.Data0), Cache), Record.Data1);
    break;
  case semir::TypeKind::Vector:
    Result = Module.Types.addVector(
        importType(Source, semir::TypeId(Record.Data0), Cache), Record.Data1,
        (Record.Flags & 1) != 0);
    break;
  case semir::TypeKind::Struct: {
    llvm::StringRef Name = Source.Names.get(semir::NameId(Record.Data2));
    if (!Name.empty()) {
      auto Existing = NamedTypes.find(Name);
      if (Existing != NamedTypes.end()) {
        Result = Existing->second;
        break;
      }
      Result = Module.Types.addNamedStruct(Module.Names.add(Name));
      semir::NameId SourceModule = Source.Types.getStructModule(Type);
      llvm::StringRef ModuleName = SourceModule.isValid()
                                       ? Source.Names.get(SourceModule)
                                       : llvm::StringRef(Source.ModulePath);
      if (!ModuleName.empty())
        Module.Types.setStructModule(Result, Module.Names.add(ModuleName));
      Cache[Type.getRawEncoding()] = Result;
      llvm::SmallVector<semir::TypeId, 0> Fields;
      for (semir::TypeId Field :
           Source.Types.getTypeList(Record.Data0, Record.Data1))
        Fields.push_back(importType(Source, Field, Cache));
      llvm::SmallVector<semir::NameId, 0> FieldNames;
      for (semir::NameId Field : Source.Types.getStructFieldNames(Type))
        FieldNames.push_back(Field.isValid()
                                 ? Module.Names.add(Source.Names.get(Field))
                                 : semir::NameId());
      Module.Types.setStructBody(Result, Fields, (Record.Flags & 1) != 0,
                                 FieldNames);
      Module.Types.setStructOpaque(Result, (Record.Flags & 2) != 0);
      return Result;
    }
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (semir::TypeId Field :
         Source.Types.getTypeList(Record.Data0, Record.Data1))
      Fields.push_back(importType(Source, Field, Cache));
    Result = Module.Types.addStruct(Fields, (Record.Flags & 1) != 0,
                                    semir::NameId());
    break;
  }
  case semir::TypeKind::Function: {
    llvm::SmallVector<semir::TypeId, 0> Params;
    for (semir::TypeId Param :
         Source.Types.getTypeList(Record.Data1, Record.Data2))
      Params.push_back(importType(Source, Param, Cache));
    Result = Module.Types.addFunction(
        importType(Source, semir::TypeId(Record.Data0), Cache), Params,
        (Record.Flags & 1) != 0);
    break;
  }
  case semir::TypeKind::Label:
    Result = Module.LabelType;
    break;
  case semir::TypeKind::Token:
    Result = Module.TokenType;
    break;
  case semir::TypeKind::Metadata:
    Result = Module.MetadataType;
    break;
  case semir::TypeKind::TargetExt: {
    llvm::SmallVector<semir::TypeId, 0> Parameters;
    for (semir::TypeId Parameter :
         Source.Types.getTypeList(Record.Data1, Record.Data2))
      Parameters.push_back(importType(Source, Parameter, Cache));
    llvm::SmallVector<uint32_t, 0> Integers;
    for (uint32_t Value : Source.Types.getTargetExtIntegers(Type))
      Integers.push_back(Value);
    Result = Module.Types.addTargetExt(
        Module.Names.add(Source.Names.get(semir::NameId(Record.Data0))),
        Parameters, Integers);
    break;
  }
  }
  Cache[Type.getRawEncoding()] = Result;
  return Result;
}

semir::ConstantId
Sema::Impl::importConstant(const semir::Module &Source,
                           semir::ConstantId Constant,
                           llvm::DenseMap<uint32_t, semir::ConstantId> &Cache,
                           llvm::DenseMap<uint32_t, semir::TypeId> &TypeCache) {
  if (!Constant.isValid())
    return {};
  auto Cached = Cache.find(Constant.getRawEncoding());
  if (Cached != Cache.end())
    return Cached->second;
  const semir::Constant &Record = Source.Constants.get(Constant);
  semir::TypeId Type = importType(Source, Record.Type, TypeCache);
  semir::ConstantId Result;
  switch (Record.Kind) {
  case semir::ConstantKind::Integer:
    Result = Module.Constants.addInteger(Type,
                                         Source.Constants.getInteger(Constant));
    break;
  case semir::ConstantKind::Float:
    Result =
        Module.Constants.addFloat(Type, Source.Constants.getFloat(Constant));
    break;
  case semir::ConstantKind::Null:
  case semir::ConstantKind::Zero:
  case semir::ConstantKind::Undef:
  case semir::ConstantKind::Poison:
  case semir::ConstantKind::TokenNone:
    Result = Module.Constants.addSimple(Record.Kind, Type);
    break;
  case semir::ConstantKind::String:
    Result =
        Module.Constants.addString(Type, Source.Constants.getString(Constant));
    break;
  case semir::ConstantKind::List:
  case semir::ConstantKind::Splat:
  case semir::ConstantKind::Array:
  case semir::ConstantKind::Struct:
  case semir::ConstantKind::Vector: {
    llvm::SmallVector<semir::ConstantId, 0> Elements;
    for (semir::ConstantId Element : Source.Constants.getElements(Constant))
      Elements.push_back(importConstant(Source, Element, Cache, TypeCache));
    Result = Module.Constants.addAggregate(Record.Kind, Type, Elements);
    break;
  }
  case semir::ConstantKind::Global: {
    const semir::Global &Global = Source.Globals[Record.Data0];
    auto Found = GlobalNames.find(Source.Names.get(Global.Name));
    if (Found == GlobalNames.end()) {
      Result = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      break;
    }
    Result = Module.Constants.addGlobal(Type, Found->second);
    break;
  }
  case semir::ConstantKind::Function: {
    const semir::Function &Function = Source.Functions[Record.Data0];
    auto Found = FunctionNames.find(Source.Names.get(Function.Name));
    if (Found == FunctionNames.end()) {
      Result = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      break;
    }
    Result = Module.Constants.addFunction(Type, Found->second);
    break;
  }
  case semir::ConstantKind::Alias:
  case semir::ConstantKind::BlockAddress:
    Result = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    break;
  case semir::ConstantKind::InlineAsm:
    Result = Module.Constants.addInlineAsm(
        Type, Source.Constants.getString(Constant),
        Source.Constants.getInlineAsmConstraints(Constant), Record.Data2);
    break;
  case semir::ConstantKind::Expr: {
    llvm::SmallVector<semir::ConstantId, 0> Operands;
    for (semir::ConstantId Operand : Source.Constants.getElements(Constant))
      Operands.push_back(importConstant(Source, Operand, Cache, TypeCache));
    Result = Module.Constants.addExpr(Type, Record.Data0, Operands);
    Module.Constants.get(Result).Data3 = Record.Data3;
    Module.Constants.get(Result).Data4 = Record.Data4;
    Module.Constants.get(Result).HasRange = Record.HasRange;
    Module.Constants.get(Result).RangeStart = Record.RangeStart;
    Module.Constants.get(Result).RangeEnd = Record.RangeEnd;
    break;
  }
  }
  Cache[Constant.getRawEncoding()] = Result;
  return Result;
}

void Sema::Impl::importDeclarations() {
  llvm::StringMap<std::pair<semir::FunctionId, std::string>> ImportedFunctions;
  llvm::StringMap<std::pair<semir::GlobalId, std::string>> ImportedGlobals;
  for (ImportedModule &Import : Options.ImportedModules) {
    if (!Import.Module)
      continue;
    bool IsLibcPackage =
        llvm::StringRef(Import.Path).starts_with("pllvm.libc.");
    llvm::DenseMap<uint32_t, semir::TypeId> TypeCache;
    llvm::DenseMap<uint32_t, semir::ConstantId> ConstantCache;
    const semir::Module &Source = *Import.Module;
    llvm::StringSet<> InlineNames;
    for (const semir::Module::InlineFunction &Inline : Source.InlineFunctions)
      InlineNames.insert(Source.Names.get(Inline.Name));
    auto ImportAttribute = [&](semir::AttributeId Id) {
      return importAttribute(Source, Id, TypeCache);
    };
    llvm::StringSet<> SelectedNames;
    auto ReportCollision = [&](llvm::StringRef Name) {
      Diagnostics.report(DiagnosticID::err_import_collision, Import.Location,
                         {Name.str()});
    };

    auto ExposeName = [&](llvm::StringRef SourceName) -> std::string {
      for (const auto &Selected : Import.Selected)
        if (Selected.first == SourceName)
          return Selected.second.empty() ? Selected.first : Selected.second;
      return Import.Selected.empty() ? SourceName.str() : std::string();
    };
    auto RegisterType = [&](llvm::StringRef Key, semir::TypeId Type) {
      if (Key.empty())
        return;
      if (NamedTypes.count(Key)) {
        if (NamedTypes.lookup(Key) != Type)
          ReportCollision(Key);
        return;
      }
      NamedTypes.try_emplace(Key, Type);
    };
    auto RegisterConstant = [&](llvm::StringRef Key, ConstValue Value) {
      if (Key.empty())
        return;
      auto Existing = ConstValues.find(Key);
      if (Existing != ConstValues.end()) {
        if (Existing->second.Value != Value.Value)
          ReportCollision(Key);
        return;
      }
      ConstValues.try_emplace(Key, Value);
    };
    for (const semir::ExportedType &Exported : Source.ExportedTypes) {
      llvm::StringRef SourceName = Source.Names.get(Exported.Name);
      std::string Name = ExposeName(SourceName);
      if (Name.empty())
        continue;
      if (!Import.Selected.empty()) {
        SelectedNames.insert(SourceName);
        ImportedSymbols.insert(Name);
      }
      semir::TypeId Imported = importType(Source, Exported.Type, TypeCache);
      RegisterType(Name, Imported);
      if (Import.Selected.empty())
        Import.ExposedNames.push_back(Name);
      if (!Import.Path.empty())
        RegisterType(Import.Path + "." + SourceName.str(), Imported);
      if (!Import.Alias.empty())
        RegisterType(Import.Alias + "." + SourceName.str(), Imported);
    }
    for (const semir::ExportedConstant &Exported : Source.ExportedConstants) {
      llvm::StringRef SourceName = Source.Names.get(Exported.Name);
      std::string Name = ExposeName(SourceName);
      if (Name.empty())
        continue;
      if (!Import.Selected.empty()) {
        SelectedNames.insert(SourceName);
        ImportedSymbols.insert(Name);
      }
      ConstValue Value{
          importType(Source, Exported.Type, TypeCache),
          importConstant(Source, Exported.Value, ConstantCache, TypeCache)};
      RegisterConstant(Name, Value);
      if (Import.Selected.empty())
        Import.ExposedNames.push_back(Name);
      if (!Import.Path.empty())
        RegisterConstant(Import.Path + "." + SourceName.str(), Value);
      if (!Import.Alias.empty())
        RegisterConstant(Import.Alias + "." + SourceName.str(), Value);
    }

    auto RegisterFunction = [&](llvm::StringRef SourceName,
                                llvm::StringRef LocalName,
                                semir::FunctionId Id) {
      auto Add = [&](llvm::StringRef Key) {
        if (Key.empty())
          return;
        auto Existing = FunctionNames.find(Key);
        if (Existing != FunctionNames.end()) {
          if (Existing->second != Id)
            ReportCollision(Key);
          return;
        }
        FunctionNames.try_emplace(Key, Id);
        ImportedSymbols.insert(Key);
        if (Import.Selected.empty() && Key == LocalName)
          Import.ExposedNames.push_back(Key.str());
      };
      Add(LocalName);
      if (!Import.Path.empty())
        Add(Import.Path + "." + SourceName.str());
      if (!Import.Alias.empty())
        Add(Import.Alias + "." + SourceName.str());
    };
    auto RegisterGlobal = [&](llvm::StringRef SourceName,
                              llvm::StringRef LocalName, semir::GlobalId Id) {
      auto Add = [&](llvm::StringRef Key) {
        if (Key.empty())
          return;
        auto Existing = GlobalNames.find(Key);
        if (Existing != GlobalNames.end()) {
          if (Existing->second != Id)
            ReportCollision(Key);
          return;
        }
        GlobalNames.try_emplace(Key, Id);
        ImportedSymbols.insert(Key);
        if (Import.Selected.empty() && Key == LocalName)
          Import.ExposedNames.push_back(Key.str());
      };
      Add(LocalName);
      if (!Import.Path.empty())
        Add(Import.Path + "." + SourceName.str());
      if (!Import.Alias.empty())
        Add(Import.Alias + "." + SourceName.str());
    };
    for (const semir::Function &Function : Source.Functions) {
      if (Function.IsImported || Function.Link == semir::Linkage::Internal ||
          Function.Link == semir::Linkage::Private)
        continue;
      if (Function.IsDeclaration && !Function.IsExported &&
          !Import.FromInterface && !IsLibcPackage)
        continue;
      llvm::StringRef Name = Source.Names.get(Function.Name);
      if (Name.empty())
        continue;
      if (InlineNames.contains(Name)) {
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name)
            SelectedNames.insert(Name);
        continue;
      }
      llvm::StringRef LocalName = Name;
      if (!Import.Selected.empty()) {
        LocalName = {};
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name) {
            LocalName = Selected.second.empty() ? Name : Selected.second;
            SelectedNames.insert(Name);
          }
        if (LocalName.empty())
          continue;
      }
      semir::FunctionId Id;
      auto Existing = ImportedFunctions.find(Name);
      if (Existing != ImportedFunctions.end()) {
        if (Existing->second.second != Import.Path) {
          ReportCollision(Name);
          continue;
        }
        Id = Existing->second.first;
      } else {
        semir::Function Declaration;
        Declaration.Name = Module.Names.add(Name);
        Declaration.Type = importType(Source, Function.Type, TypeCache);
        const semir::Type &ImportedType = Module.Types.get(Declaration.Type);
        llvm::ArrayRef<semir::TypeId> ImportedParams =
            Module.Types.getTypeList(ImportedType.Data1, ImportedType.Data2);
        for (size_t Param = 0; Param != ImportedParams.size(); ++Param) {
          semir::ValueId Value = Module.Values.add(
              semir::ValueKind::Argument, ImportedParams[Param],
              static_cast<uint32_t>(Param));
          Declaration.Params.push_back(Value);
          Declaration.ParamNames.push_back(Module.Names.add(
              Param < Function.ParamNames.size()
                  ? Source.Names.get(Function.ParamNames[Param])
                  : llvm::StringRef()));
        }
        // A definition carried in an interface stays in the defining object.
        // The importing module only needs an external declaration for it.
        Declaration.Link =
            Function.IsDeclaration ? Function.Link : semir::Linkage::External;
        Declaration.Vis = Function.Vis;
        Declaration.DLLStorage = Function.DLLStorage;
        Declaration.CC = Function.CC;
        Declaration.DsoLocal = Function.DsoLocal;
        Declaration.UnnamedAddr = Function.UnnamedAddr;
        Declaration.IsDeclaration = true;
        Declaration.IsExternal = Function.IsDeclaration;
        Declaration.IsImported = true;
        Declaration.AddressSpace = Function.AddressSpace;
        auto ImportName = [&](semir::NameId Name) {
          return Name.isValid() ? Module.Names.add(Source.Names.get(Name))
                                : semir::NameId();
        };
        Declaration.Partition = ImportName(Function.Partition);
        Declaration.Section = ImportName(Function.Section);
        Declaration.Comdat = ImportName(Function.Comdat);
        Declaration.GC = ImportName(Function.GC);
        Declaration.Personality = ImportName(Function.Personality);
        if (Function.TargetCpu.isValid())
          Declaration.TargetCpu =
              Module.Names.add(Source.Names.get(Function.TargetCpu));
        if (Function.TargetFeatures.isValid())
          Declaration.TargetFeatures =
              Module.Names.add(Source.Names.get(Function.TargetFeatures));
        if (Function.TuneCpu.isValid())
          Declaration.TuneCpu =
              Module.Names.add(Source.Names.get(Function.TuneCpu));
        for (semir::AttributeId Attribute : Function.Attributes)
          Declaration.Attributes.push_back(ImportAttribute(Attribute));
        for (semir::AttributeId Attribute : Function.ReturnAttributes)
          Declaration.ReturnAttributes.push_back(ImportAttribute(Attribute));
        Declaration.ParamAttributes.resize(Function.ParamAttributes.size());
        for (size_t Param = 0; Param != Function.ParamAttributes.size();
             ++Param)
          for (semir::AttributeId Attribute : Function.ParamAttributes[Param])
            Declaration.ParamAttributes[Param].push_back(
                ImportAttribute(Attribute));
        Id = semir::FunctionId(static_cast<uint32_t>(Module.Functions.size()));
        Module.Functions.push_back(Declaration);
        ImportedFunctions[Name] = {Id, Import.Path};
      }
      RegisterFunction(Name, LocalName, Id);
    }
    for (const semir::Global &Global : Source.Globals) {
      if (Global.IsImported || Global.Link == semir::Linkage::Internal ||
          Global.Link == semir::Linkage::Private)
        continue;
      if (Global.IsDeclaration && !Global.IsExported && !Import.FromInterface &&
          !IsLibcPackage)
        continue;
      llvm::StringRef Name = Source.Names.get(Global.Name);
      if (Name.empty())
        continue;
      llvm::StringRef LocalName = Name;
      if (!Import.Selected.empty()) {
        LocalName = {};
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name) {
            LocalName = Selected.second.empty() ? Name : Selected.second;
            SelectedNames.insert(Name);
          }
        if (LocalName.empty())
          continue;
      }
      semir::GlobalId Id;
      auto Existing = ImportedGlobals.find(Name);
      if (Existing != ImportedGlobals.end()) {
        if (Existing->second.second != Import.Path) {
          ReportCollision(Name);
          continue;
        }
        Id = Existing->second.first;
      } else {
        semir::Global Declaration;
        Declaration.Name = Module.Names.add(Name);
        Declaration.Type = importType(Source, Global.Type, TypeCache);
        Declaration.Link = semir::Linkage::External;
        Declaration.Vis = Global.Vis;
        Declaration.IsConstant = Global.IsConstant;
        Declaration.IsThreadLocal = Global.IsThreadLocal;
        Declaration.TLS = Global.TLS;
        Declaration.DsoLocal = Global.DsoLocal;
        Declaration.UnnamedAddr = Global.UnnamedAddr;
        Declaration.ExternallyInitialized = Global.ExternallyInitialized;
        Declaration.Alignment = Global.Alignment;
        Declaration.AddressSpace = Global.AddressSpace;
        if (Global.Section.isValid())
          Declaration.Section =
              Module.Names.add(Source.Names.get(Global.Section));
        if (Global.Partition.isValid())
          Declaration.Partition =
              Module.Names.add(Source.Names.get(Global.Partition));
        if (Global.Comdat.isValid())
          Declaration.Comdat =
              Module.Names.add(Source.Names.get(Global.Comdat));
        Declaration.IsDeclaration = true;
        Declaration.IsImported = true;
        Id = semir::GlobalId(static_cast<uint32_t>(Module.Globals.size()));
        Module.Globals.push_back(Declaration);
        ImportedGlobals[Name] = {Id, Import.Path};
      }
      RegisterGlobal(Name, LocalName, Id);
    }
    for (const semir::Comdat &Comdat : Source.Comdats) {
      llvm::StringRef Name = Source.Names.get(Comdat.Name);
      bool Exists = false;
      for (const semir::Comdat &Existing : Module.Comdats)
        if (Module.Names.get(Existing.Name) == Name) {
          Exists = true;
          break;
        }
      if (Exists)
        continue;
      Module.Comdats.push_back(
          {Module.Names.add(Name),
           Module.Names.add(Source.Names.get(Comdat.Kind))});
    }
    for (const semir::Alias &Alias : Source.Aliases) {
      if (Alias.IsImported || Alias.Link == semir::Linkage::Internal ||
          Alias.Link == semir::Linkage::Private)
        continue;
      llvm::StringRef Name = Source.Names.get(Alias.Name);
      if (Name.empty())
        continue;
      std::string LocalName = ExposeName(Name);
      if (LocalName.empty())
        continue;
      if (!Import.Selected.empty())
        SelectedNames.insert(Name);
      semir::TypeId Type = importType(Source, Alias.Type, TypeCache);
      auto ImportName = [&](semir::NameId SourceName) {
        return SourceName.isValid()
                   ? Module.Names.add(Source.Names.get(SourceName))
                   : semir::NameId();
      };
      // LLVM aliases must point to a definition, so an imported alias is
      // represented as an external declaration of the aliased symbol. The
      // definition, including the alias, comes from the dependency object.
      if (Module.Types.get(Type).Kind == semir::TypeKind::Function) {
        auto Existing = ImportedFunctions.find(Name);
        if (Existing != ImportedFunctions.end()) {
          if (Existing->second.second != Import.Path)
            ReportCollision(Name);
          else
            RegisterFunction(Name, LocalName, Existing->second.first);
          continue;
        }
        semir::Function Declaration;
        Declaration.Name = Module.Names.add(LocalName);
        Declaration.Type = Type;
        Declaration.Link = semir::Linkage::External;
        Declaration.Vis = Alias.Vis;
        Declaration.DLLStorage = Alias.DLLStorage;
        Declaration.IsDeclaration = true;
        Declaration.IsExternal = true;
        Declaration.IsImported = true;
        Declaration.DsoLocal = Alias.DsoLocal;
        Declaration.UnnamedAddr = Alias.UnnamedAddr;
        Declaration.Partition = ImportName(Alias.Partition);
        semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
        Module.Functions.push_back(std::move(Declaration));
        ImportedFunctions[Name] = {Id, Import.Path};
        RegisterFunction(Name, LocalName, Id);
      } else {
        auto Existing = ImportedGlobals.find(Name);
        if (Existing != ImportedGlobals.end()) {
          if (Existing->second.second != Import.Path)
            ReportCollision(Name);
          else
            RegisterGlobal(Name, LocalName, Existing->second.first);
          continue;
        }
        semir::Global Declaration;
        Declaration.Name = Module.Names.add(LocalName);
        Declaration.Type = Type;
        Declaration.Init =
            Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
        Declaration.Link = semir::Linkage::External;
        Declaration.Vis = Alias.Vis;
        Declaration.DLLStorage = Alias.DLLStorage;
        Declaration.IsDeclaration = true;
        Declaration.IsImported = true;
        Declaration.IsThreadLocal = Alias.IsThreadLocal;
        Declaration.TLS = Alias.TLS;
        Declaration.DsoLocal = Alias.DsoLocal;
        Declaration.UnnamedAddr = Alias.UnnamedAddr;
        Declaration.Partition = ImportName(Alias.Partition);
        semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
        Module.Globals.push_back(std::move(Declaration));
        ImportedGlobals[Name] = {Id, Import.Path};
        RegisterGlobal(Name, LocalName, Id);
      }
    }

    for (const auto &Selected : Import.Selected) {
      if (SelectedNames.contains(Selected.first))
        continue;
      bool IsMeta = false;
      if (Import.Meta) {
        IsMeta = Import.Meta->MetaFunctions.contains(Selected.first) ||
                 Import.Meta->ProcMacros.contains(Selected.first);
      }
      if (!IsMeta && Import.Module) {
        for (const semir::MetaItem &Item : Import.Module->MetaItems) {
          if (Import.Module->Names.get(Item.Name) != Selected.first)
            continue;
          if (Item.Kind == semir::MetaItemKind::Macro ||
              Item.Kind == semir::MetaItemKind::Template ||
              Item.Kind == semir::MetaItemKind::MetaFunction ||
              Item.Kind == semir::MetaItemKind::ProcMacro) {
            IsMeta = true;
            break;
          }
        }
      }
      if (!IsMeta)
        Diagnostics.report(DiagnosticID::err_import_name_not_found,
                           Import.Location, {Import.Path, Selected.first});
    }
  }
}

void Sema::Impl::importCHeaders() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaImportC)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    bool IsPublic = Cursor.consumeKeyword("pub");
    if (!Cursor.consumeKeyword("importC"))
      continue;
    llvm::SmallVector<std::string, 0> Headers;
    if (Cursor.at(TokenKind::LBracket)) {
      Cursor.advance();
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (Cursor.at(TokenKind::String)) {
          Headers.push_back(unquote(Cursor.spelling()));
          Cursor.advance();
        }
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    } else if (Cursor.at(TokenKind::String)) {
      Headers.push_back(unquote(Cursor.spelling()));
      Cursor.advance();
    } else {
      error(DiagnosticID::err_expected_token, Cursor.getIndex(),
            {"header string", Cursor.spelling().str()});
      continue;
    }
    std::string NameSpace;
    if (Cursor.consumeKeyword("as") && Cursor.at(TokenKind::Identifier)) {
      NameSpace = Cursor.spelling().str();
      Cursor.advance();
    }
    if (NameSpace.empty()) {
      error(DiagnosticID::err_c_abi, Cursor.getIndex(),
            {"importC requires an 'as' namespace"});
      continue;
    }
    CurrentCImportPublic = IsPublic;
    getCImporter().importHeaders(Headers, NameSpace);
    CurrentCImportPublic = false;
  }
}

void Sema::Impl::createCExportWrappers() {
  for (FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody || !Info.ID.isValid())
      continue;
    semir::Function &Function = Module.Functions[Info.ID.getRawEncoding()];
    if (!Function.HasCExport || Function.IsDeclaration)
      continue;
    std::string SourceName = Module.Names.get(Function.Name).str();
    std::string ExportName = Function.CExportName.isValid()
                                 ? Module.Names.get(Function.CExportName).str()
                                 : SourceName;
    if (llvm::StringRef(ExportName).starts_with("_pllvm_")) {
      Diagnostics.report(DiagnosticID::err_reserved_symbol, SourceLocation(),
                         {ExportName});
      continue;
    }
    auto Existing = FunctionNames.find(ExportName);
    if ((Existing != FunctionNames.end() && Existing->second != Info.ID) ||
        GlobalNames.count(ExportName) || AliasNames.contains(ExportName) ||
        Comdats.count(ExportName)) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"C export name '" + ExportName +
                          "' conflicts with an existing symbol"});
      continue;
    }
    if (!Function.CExportName.isValid())
      Function.CExportName = Module.Names.add(ExportName);
    const semir::Type &FunctionType = Module.Types.get(Function.Type);
    semir::TypeId ReturnType(FunctionType.Data0);
    llvm::ArrayRef<semir::TypeId> Params =
        Module.Types.getTypeList(FunctionType.Data1, FunctionType.Data2);
    auto HasTargetExt = [&](semir::TypeId Type) {
      return Module.Types.get(Type).Kind == semir::TypeKind::TargetExt;
    };
    bool TargetExt = HasTargetExt(ReturnType);
    for (semir::TypeId Param : Params)
      TargetExt |= HasTargetExt(Param);
    if (TargetExt) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"C export does not support target extension types"});
      continue;
    }
    codegen::CImporter &Importer = getCImporter();
    bool Aggregate = Importer.isCAbiAggregate(ReturnType);
    for (semir::TypeId Param : Params)
      Aggregate |= Importer.isCAbiAggregate(Param);
    if ((FunctionType.Flags & 1) != 0 && Aggregate) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"cannot export variadic C function '" + ExportName +
                          "' with aggregate parameters or return"});
      continue;
    }
    codegen::CAbiInfo ReturnAbi;
    llvm::SmallVector<codegen::CAbiInfo, 0> ParameterAbi;
    if (!Importer.classifyCAbiSignature(ReturnType, Params, ReturnAbi,
                                        ParameterAbi))
      continue;
    if (!Aggregate) {
      if (ExportName != SourceName)
        Function.Name = Module.Names.add(ExportName);
      Importer.addCAbiAttributes(Function, ReturnAbi, ParameterAbi);
      continue;
    }
    Importer.createCExportWrapper(Info.ID, ParameterAbi, ReturnAbi);
  }
}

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

semir::ConstantId Sema::Impl::materializeMetaConstant(semir::TypeId Type,
                                                      const meta::Value &Value,
                                                      TokenIndex Location) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Integer) {
    if (Value.Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, Location, {"integer meta value"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    return Module.Constants.addInteger(Type,
                                       Value.Integer.sextOrTrunc(Record.Data0));
  }
  if (Record.Kind == semir::TypeKind::Byte) {
    if (Value.Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, Location, {"byte meta value"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    return Module.Constants.addInteger(Type,
                                       Value.Integer.sextOrTrunc(Record.Data0));
  }
  if (Record.Kind == semir::TypeKind::Float) {
    if (Value.Kind == meta::ValueKind::Float)
      return Module.Constants.addFloat(Type, Value.Float);
    if (Value.Kind == meta::ValueKind::Integer) {
      llvm::APFloat Floating(
          getFloatSemantics(static_cast<semir::FloatKind>(Record.Data0)));
      Floating.convertFromAPInt(Value.Integer, false,
                                llvm::APFloat::rmNearestTiesToEven);
      return Module.Constants.addFloat(Type, Floating);
    }
    error(DiagnosticID::err_meta_type, Location, {"floating-point meta value"});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  if (Record.Kind == semir::TypeKind::TargetExt) {
    llvm::StringRef Name = Module.Names.get(semir::NameId(Record.Data0));
    if (Name == "str" && Value.Kind == meta::ValueKind::String)
      return Module.Constants.addString(Type, Value.Text);
    if (Name == "list" && (Value.Kind == meta::ValueKind::List ||
                           Value.Kind == meta::ValueKind::Aggregate)) {
      llvm::ArrayRef<semir::TypeId> Parameters =
          Module.Types.getTypeList(Record.Data1, Record.Data2);
      semir::TypeId ElementType =
          Parameters.empty() ? Module.VoidType : Parameters.front();
      llvm::SmallVector<semir::ConstantId, 0> Elements;
      for (const meta::Value &Element : Value.Elements)
        Elements.push_back(
            materializeMetaConstant(ElementType, Element, Location));
      return Module.Constants.addAggregate(semir::ConstantKind::List, Type,
                                           Elements);
    }
  }
  error(DiagnosticID::err_meta_type, Location, {"scalar meta value"});
  return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
}

const Sema::Impl::ConstValue *
Sema::Impl::findLocalConst(llvm::StringRef Name) const {
  for (auto It = LocalConstScopes.rbegin(); It != LocalConstScopes.rend();
       ++It) {
    auto Found = It->Values.find(Name);
    if (Found != It->Values.end())
      return &Found->second;
  }
  return nullptr;
}

void Sema::Impl::storeConstant(llvm::StringRef Name, ConstValue Value,
                               TokenIndex Location) {
  if (!LocalConstScopes.empty()) {
    auto &Scope = LocalConstScopes.back().Values;
    if (Scope.count(Name)) {
      error(DiagnosticID::err_duplicate_definition, Location, {Name.str()});
      return;
    }
    Scope[Name] = std::move(Value);
    return;
  }
  if (ConstValues.count(Name)) {
    error(DiagnosticID::err_duplicate_definition, Location, {Name.str()});
    return;
  }
  ConstValues[Name] = std::move(Value);
  if (InstantiationDepth == 0)
    Module.ExportedConstants.push_back({Module.Names.add(Name),
                                        ConstValues[Name].Type,
                                        ConstValues[Name].Value});
}

bool Sema::Impl::ensureConstParsed(llvm::StringRef Name) {
  if (findLocalConst(Name) || ConstBindings.count(Name) ||
      ConstValues.count(Name))
    return true;
  auto It = ConstDefinitionNodes.find(Name);
  if (It == ConstDefinitionNodes.end())
    return false;
  if (!ConstsInProgress.insert(Name).second) {
    error(DiagnosticID::err_constant_cycle,
          this->syntax().Tree.getTokenIndex(It->second), {Name.str()});
    return false;
  }
  parseConst(It->second);
  ConstsInProgress.erase(Name);
  return ConstValues.count(Name) != 0;
}

void Sema::Impl::parseConst(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  if (!Cursor.consumeKeyword("const"))
    return;
  if (!Cursor.at(TokenKind::MetaName)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"meta name", Cursor.spelling().str()});
    return;
  }
  std::string Name = stripSigil(Cursor.spelling());
  TokenIndex NameIndex = Cursor.getIndex();
  Cursor.advance();
  if (!expect(Cursor, TokenKind::Equal, "="))
    return;
  semir::TypeId Type = parseType(Cursor);
  if (Cursor.atEnd()) {
    error(DiagnosticID::err_expected_constant, Cursor.getIndex());
    return;
  }

  semir::ConstantId Value;
  const semir::Type &TypeRecord = Module.Types.get(Type);
  semir::TypeKind TypeKind = TypeRecord.Kind;
  unsigned TypeData0 = TypeRecord.Data0;
  if (Cursor.atKeyword("meta") && Cursor.peek(1).Kind == TokenKind::LBrace) {
    TokenIndex Open = Cursor.peekIndex(1);
    unsigned Depth = 0;
    TokenIndex Close = Open;
    for (uint32_t I = Open.getRawEncoding(); I < this->syntax().Tokens.size();
         ++I) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LBrace)
        ++Depth;
      else if (Kind == TokenKind::RBrace) {
        if (--Depth == 0) {
          Close = TokenIndex(I);
          break;
        }
      }
    }
    auto Evaluated = evaluateInlineMetaBlock(Open, Close, Type);
    if (!Evaluated) {
      std::string Message = llvm::toString(Evaluated.takeError());
      error(DiagnosticID::err_meta_diagnostic, NameIndex, {Message});
      Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    } else {
      Value = materializeMetaConstant(Type, *Evaluated, NameIndex);
    }
    storeConstant(Name, ConstValue{Type, Value}, NameIndex);
    return;
  }
  if (TypeKind == semir::TypeKind::TargetExt &&
      Module.Names.get(semir::NameId(TypeData0)) == "list") {
    llvm::ArrayRef<semir::TypeId> Parameters =
        Module.Types.getTypeList(TypeRecord.Data1, TypeRecord.Data2);
    semir::TypeId ElementType =
        Parameters.empty() ? Module.VoidType : Parameters.front();
    if (!Parameters.empty()) {
      if (!Cursor.consume(TokenKind::LBracket)) {
        error(DiagnosticID::err_expected_token, Cursor.getIndex(),
              {"[", Cursor.spelling().str()});
      } else {
        llvm::SmallVector<semir::ConstantId, 0> Elements;
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
          Elements.push_back(parseConstant(ElementType, Cursor));
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        Cursor.consume(TokenKind::RBracket);
        Value = Module.Constants.addAggregate(semir::ConstantKind::List, Type,
                                              Elements);
        storeConstant(Name, ConstValue{Type, Value}, NameIndex);
        return;
      }
    }
  }
  if (Cursor.at(TokenKind::GlobalName) &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    std::string FunctionName = stripSigil(Cursor.spelling());
    TokenIndex CallLocation = Cursor.getIndex();
    Cursor.advance();
    llvm::SmallVector<meta::Value, 4> Arguments;
    bool Parsed = parseMetaArguments(Cursor, Arguments);
    auto Evaluated =
        Parsed ? callCompileTime(FunctionName, Arguments, CallLocation, false)
               : llvm::Expected<meta::Value>(
                     llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed meta call arguments"));
    if (!Evaluated) {
      std::string Message = llvm::toString(Evaluated.takeError());
      error(DiagnosticID::err_meta_diagnostic, CallLocation, {Message});
      Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    } else if (TypeKind == semir::TypeKind::Integer) {
      if (Evaluated->Kind != meta::ValueKind::Integer) {
        error(DiagnosticID::err_meta_type, CallLocation,
              {"integer meta function result", FunctionName});
        Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      } else {
        Value = Module.Constants.addInteger(
            Type, Evaluated->Integer.sextOrTrunc(TypeData0));
      }
    } else if (TypeKind == semir::TypeKind::Float) {
      if (Evaluated->Kind == meta::ValueKind::Float) {
        Value = Module.Constants.addFloat(Type, Evaluated->Float);
      } else if (Evaluated->Kind == meta::ValueKind::Integer) {
        llvm::APFloat Floating(getFloatSemantics(
            static_cast<semir::FloatKind>(Module.Types.get(Type).Data0)));
        Floating.convertFromAPInt(Evaluated->Integer, false,
                                  llvm::APFloat::rmNearestTiesToEven);
        Value = Module.Constants.addFloat(Type, Floating);
      } else {
        error(DiagnosticID::err_meta_type, CallLocation,
              {"floating-point meta function result", FunctionName});
        Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      }
    } else if (TypeKind == semir::TypeKind::TargetExt &&
               Module.Names.get(semir::NameId(TypeData0)) == "str") {
      if (Evaluated->Kind == meta::ValueKind::String) {
        Value = Module.Constants.addString(Type, Evaluated->Text);
      } else {
        error(DiagnosticID::err_meta_type, CallLocation,
              {"string meta function result", FunctionName});
        Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
      }
    } else {
      error(DiagnosticID::err_meta_type, CallLocation,
            {"scalar meta function result", FunctionName});
      Value = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    }
    storeConstant(Name, ConstValue{Type, Value}, NameIndex);
    return;
  }
  if (TypeKind == semir::TypeKind::Integer) {
    llvm::APInt Result = parseMetaIntExpr(Cursor, 1024);
    unsigned Bits = TypeData0;
    if (!Result.isSignedIntN(Bits) && !Result.isIntN(Bits)) {
      llvm::SmallString<32> Text;
      Result.toString(Text, 10, true);
      error(DiagnosticID::err_integer_range, NameIndex,
            {Text.str().str(), std::to_string(Bits)});
    }
    Value = Module.Constants.addInteger(Type, Result.sextOrTrunc(Bits));
  } else if (TypeKind == semir::TypeKind::Float) {
    Value = parseConstant(Type, Cursor);
  } else if (TypeKind == semir::TypeKind::TargetExt &&
             Module.Names.get(semir::NameId(TypeData0)) == "str") {
    Value = parseConstant(Type, Cursor);
  } else {
    Value = parseConstant(Type, Cursor);
  }

  storeConstant(Name, ConstValue{Type, Value}, NameIndex);
}

void Sema::Impl::evaluateFunctionConstants(const FunctionInfo &Info) {
  if (!Info.BodyOpen.isValid() || !Info.BodyEnd.isValid())
    return;
  uint32_t Begin = Info.BodyOpen.getRawEncoding() + 1;
  uint32_t End = Info.BodyEnd.getRawEncoding();
  for (uint32_t Index = Begin; Index < End; ++Index) {
    TokenIndex CurrentTokenIndex(Index);
    TokenKind Kind = this->syntax().Tokens.getToken(CurrentTokenIndex).Kind;
    if (Kind == TokenKind::LBrace) {
      LocalConstScopes.push_back(ConstScope{});
      continue;
    }
    if (Kind == TokenKind::RBrace) {
      if (LocalConstScopes.size() > 1)
        LocalConstScopes.pop_back();
      continue;
    }
    // Only declarations at the start of a line are hoisted.  Check the
    // token kind and spelling first because computing a token's line requires
    // a binary search over the file's line table, and these words are rare.
    if (Kind != TokenKind::Identifier)
      continue;
    llvm::StringRef Word = this->syntax().Tokens.getSpelling(CurrentTokenIndex);
    if (Word != "const" && Word != "static_assert")
      continue;
    bool LineStart = Index == Begin ||
                     this->syntax().Tokens.getLine(CurrentTokenIndex) >
                         this->syntax().Tokens.getLine(TokenIndex(Index - 1));
    if (!LineStart)
      continue;
    uint32_t Last = Index;
    uint32_t Line = this->syntax().Tokens.getLine(CurrentTokenIndex);
    unsigned Depth = 0;
    for (uint32_t J = Index; J < End; ++J) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(J)).Kind;
      if (Depth == 0 && J != Index &&
          this->syntax().Tokens.getLine(TokenIndex(J)) > Line)
        break;
      bool TrackAngles = Word == "const";
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || (TrackAngles && Kind == TokenKind::Less))
        ++Depth;
      else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::RBrace ||
               (TrackAngles && Kind == TokenKind::Greater)) {
        if (Depth != 0)
          --Depth;
      }
      Last = J;
    }
    NodeKind MetaKind = Word == "static_assert" ? NodeKind::MetaStaticAssert
                                                : NodeKind::MetaConst;
    NodeId Node = this->syntax().Tree.addNode(
        MetaKind, CurrentTokenIndex, TokenIndex(Last),
        static_cast<uint32_t>(this->syntax().Tree.size()));
    if (Word == "static_assert")
      parseStaticAssert(Node);
    else
      parseConst(Node);
    Index = Last;
  }
}

llvm::APInt Sema::Impl::parseMetaIntExpr(TokenCursor &Cursor, unsigned Width,
                                         unsigned MinPrecedence,
                                         unsigned Depth) {
  // Values carry their own width: Width is only the minimum evaluation width.
  // Literals and operations widen as needed so evaluation is arbitrary
  // precision and never wraps, matching the documented language semantics.
  if (Depth > 256) {
    error(DiagnosticID::err_constant_limit, Cursor.getIndex());
    return llvm::APInt(Width, 0);
  }
  auto ParsePrimary = [&]() -> llvm::APInt {
    if (Cursor.at(TokenKind::LParen)) {
      Cursor.advance();
      // Bound nesting here so the balanced group is consumed even when the
      // limit is hit; otherwise the caller would see the inner '(' where it
      // expects ')'.
      if (Depth + 1 > 256) {
        error(DiagnosticID::err_constant_limit, Cursor.getIndex());
        unsigned Nesting = 1;
        while (!Cursor.atEnd() && Nesting != 0) {
          if (Cursor.at(TokenKind::LParen))
            ++Nesting;
          else if (Cursor.at(TokenKind::RParen))
            --Nesting;
          Cursor.advance();
        }
        return llvm::APInt(Width, 0);
      }
      llvm::APInt Value = parseMetaIntExpr(Cursor, Width, 0, Depth + 1);
      expect(Cursor, TokenKind::RParen, ")");
      return Value;
    }
    if (Cursor.at(TokenKind::Minus) || Cursor.at(TokenKind::Plus) ||
        Cursor.at(TokenKind::Tilde)) {
      bool Negative = Cursor.at(TokenKind::Minus);
      bool Complement = Cursor.at(TokenKind::Tilde);
      Cursor.advance();
      llvm::APInt Value = parseMetaIntExpr(Cursor, Width, 12, Depth + 1);
      if (Negative)
        return -Value.sext(Value.getBitWidth() + 1);
      if (Complement)
        return ~Value;
      return Value;
    }
    if (Cursor.at(TokenKind::Identifier)) {
      llvm::StringRef Keyword = Cursor.spelling();
      if (Keyword == "sizeof" || Keyword == "alignof" ||
          Keyword == "offsetof") {
        TokenIndex Location = Cursor.getIndex();
        Cursor.advance();
        if (!Cursor.consume(TokenKind::LParen)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {"(", Cursor.spelling().str()});
          return llvm::APInt(Width, 0);
        }
        semir::TypeId Type = parseType(Cursor);
        if (Keyword == "sizeof" || Keyword == "alignof") {
          expect(Cursor, TokenKind::RParen, ")");
          uint64_t Size =
              Keyword == "sizeof" ? getTypeSize(Type) : getTypeAlign(Type);
          return llvm::APInt(Width, Size);
        }
        if (!Cursor.consume(TokenKind::Comma)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {",", Cursor.spelling().str()});
        }
        if (!Cursor.consume(TokenKind::Dot)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {".", Cursor.spelling().str()});
          expect(Cursor, TokenKind::RParen, ")");
          return llvm::APInt(Width, 0);
        }
        if (!Cursor.at(TokenKind::Identifier)) {
          error(DiagnosticID::err_expected_token, Cursor.getIndex(),
                {"field name", Cursor.spelling().str()});
          expect(Cursor, TokenKind::RParen, ")");
          return llvm::APInt(Width, 0);
        }
        std::string FieldName = Cursor.spelling().str();
        Cursor.advance();
        expect(Cursor, TokenKind::RParen, ")");
        std::optional<unsigned> Field =
            semir::findStructFieldIndex(Module, Type, FieldName);
        if (!Field) {
          std::string TypeName = typeSpelling(Type);
          if (Type.isValid() &&
              Module.Types.get(Type).Kind == semir::TypeKind::Struct) {
            semir::NameId Name(Module.Types.get(Type).Data2);
            if (Name.isValid())
              TypeName = ("%" + Module.Names.get(Name)).str();
          }
          error(DiagnosticID::err_unknown_field, Location,
                {TypeName, FieldName});
          return llvm::APInt(Width, 0);
        }
        std::optional<uint64_t> Offset = semir::getStructFieldOffset(
            Module, Type, *Field, getPointerWidth());
        if (!Offset) {
          error(DiagnosticID::err_invalid_constant, Location,
                {"cannot compute the offset of field '" + FieldName + "'"});
          return llvm::APInt(Width, 0);
        }
        return llvm::APInt(Width, *Offset);
      }
    }
    if (Cursor.at(TokenKind::MetaName)) {
      std::string Name = stripSigil(Cursor.spelling());
      TokenIndex Location = Cursor.getIndex();
      Cursor.advance();
      auto Constant = getConstValue(Name);
      if (!Constant) {
        error(DiagnosticID::err_unknown_symbol, Location, {Name});
        return llvm::APInt(Width, 0);
      }
      if (!Constant->isValid()) {
        error(DiagnosticID::err_unknown_symbol, Location, {Name});
        return llvm::APInt(Width, 0);
      }
      if (Module.Constants.get(*Constant).Kind !=
          semir::ConstantKind::Integer) {
        error(DiagnosticID::err_constant, Location,
              {"constant is not an integer"});
        return llvm::APInt(Width, 0);
      }
      llvm::APInt Value = Module.Constants.getInteger(*Constant);
      if (Value.getBitWidth() < Width)
        Value = Value.sext(Width);
      return Value;
    }
    if (Cursor.at(TokenKind::Integer)) {
      llvm::StringRef Text = Cursor.spelling();
      Cursor.advance();
      bool Negative = false;
      if (Text.starts_with("-")) {
        Negative = true;
        Text = Text.drop_front();
      }
      unsigned Radix = 10;
      if (Text.starts_with("0x") || Text.starts_with("0X")) {
        Text = Text.drop_front(2);
        Radix = 16;
      }
      // Four bits per digit is an upper bound for base 2, 10, and 16, so the
      // literal is never truncated. The extra bit keeps it a signed value.
      unsigned Bits =
          std::max(Width, static_cast<unsigned>(Text.size()) * 4 + 1);
      llvm::APInt Value(Bits, Text, Radix);
      if (Negative)
        Value = -Value.sext(Bits + 1);
      return Value;
    }
    error(DiagnosticID::err_expected_constant, Cursor.getIndex());
    Cursor.advance();
    return llvm::APInt(Width, 0);
  };

  llvm::APInt Lhs = ParsePrimary();
  while (true) {
    llvm::StringRef Op;
    unsigned Precedence = 0;
    if (Cursor.at(TokenKind::Pipe)) {
      Op = "|";
      Precedence = 1;
    } else if (Cursor.at(TokenKind::Caret)) {
      Op = "^";
      Precedence = 2;
    } else if (Cursor.at(TokenKind::Ampersand)) {
      Op = "&";
      Precedence = 3;
    } else if (Cursor.at(TokenKind::LessLess) ||
               Cursor.at(TokenKind::GreaterGreater)) {
      Op = Cursor.spelling();
      Precedence = 4;
    } else if (Cursor.at(TokenKind::Plus) || Cursor.at(TokenKind::Minus)) {
      Op = Cursor.spelling();
      Precedence = 5;
    } else if (Cursor.at(TokenKind::Star) || Cursor.at(TokenKind::Slash) ||
               Cursor.at(TokenKind::Percent)) {
      Op = Cursor.spelling();
      Precedence = 6;
    } else {
      break;
    }
    if (Precedence < MinPrecedence)
      break;
    Cursor.advance();
    llvm::APInt Rhs =
        parseMetaIntExpr(Cursor, Width, Precedence + 1, Depth + 1);
    if (Op == "|" || Op == "^" || Op == "&") {
      unsigned Bits = std::max(Lhs.getBitWidth(), Rhs.getBitWidth());
      Lhs = Lhs.sext(Bits);
      Rhs = Rhs.sext(Bits);
      if (Op == "|")
        Lhs |= Rhs;
      else if (Op == "^")
        Lhs ^= Rhs;
      else
        Lhs &= Rhs;
    } else if (Op == "<<" || Op == ">>") {
      if (Rhs.isNegative()) {
        error(DiagnosticID::err_negative_shift, Cursor.getIndex());
        Lhs = llvm::APInt(Width, 0);
      } else if (Rhs.getActiveBits() > 64 ||
                 Rhs.getLimitedValue() > (1u << 20)) {
        error(DiagnosticID::err_constant_limit, Cursor.getIndex());
        Lhs = llvm::APInt(Width, 0);
      } else {
        unsigned Count = static_cast<unsigned>(Rhs.getLimitedValue());
        if (Op == "<<") {
          unsigned Bits = Lhs.getBitWidth() + Count + 1;
          Lhs = Lhs.sext(Bits) << Count;
        } else if (Count >= Lhs.getBitWidth()) {
          Lhs = Lhs.isNegative() ? llvm::APInt::getAllOnes(Lhs.getBitWidth())
                                 : llvm::APInt(Width, 0);
        } else {
          Lhs = Lhs.ashr(Count);
        }
      }
    } else if (Op == "+" || Op == "-") {
      unsigned Bits = std::max(Lhs.getBitWidth(), Rhs.getBitWidth()) + 1;
      Lhs = Lhs.sext(Bits);
      Rhs = Rhs.sext(Bits);
      Lhs = Op == "+" ? Lhs + Rhs : Lhs - Rhs;
    } else if (Op == "*") {
      unsigned Bits = Lhs.getBitWidth() + Rhs.getBitWidth();
      Lhs = Lhs.sext(Bits);
      Rhs = Rhs.sext(Bits);
      Lhs *= Rhs;
    } else if (Op == "/" || Op == "%") {
      if (Rhs.isZero()) {
        error(DiagnosticID::err_division_by_zero, Cursor.getIndex());
        Lhs = llvm::APInt(Width, 0);
      } else {
        unsigned Bits = std::max(Lhs.getBitWidth(), Rhs.getBitWidth()) + 1;
        Lhs = Lhs.sext(Bits);
        Rhs = Rhs.sext(Bits);
        Lhs = Op == "/" ? Lhs.sdiv(Rhs) : Lhs.srem(Rhs);
      }
    }
  }
  return Lhs;
}

unsigned Sema::Impl::getPointerWidth() const { return PointerWidth; }

uint64_t Sema::Impl::getTypeAlign(semir::TypeId Type) const {
  return semir::getTypeAlign(Module, Type, getPointerWidth());
}

uint64_t Sema::Impl::getTypeSize(semir::TypeId Type) const {
  return semir::getTypeSize(Module, Type, getPointerWidth());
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

void Sema::Impl::parseTemplateDefinition(NodeId Node) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  if (!Cursor.consumeKeyword("template") || !Cursor.consumeKeyword("define"))
    return;
  TokenIndex ReturnBegin = Cursor.getIndex();
  TokenIndex NameIndex;
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName))
    Cursor.advance();
  if (!Cursor.at(TokenKind::GlobalName)) {
    error(DiagnosticID::err_expected_global, Cursor.getIndex());
    return;
  }
  NameIndex = Cursor.getIndex();
  TemplateDef Definition;
  Definition.Node = Node;
  Definition.File = ActiveFile ? ActiveFile : &Parsed;
  Definition.DefiningModule = Options.ModulePath;
  if (FileFastMathSeen) {
    Definition.HasFastMathDefaults = true;
    Definition.FastMathFlags |= FileFastMathFlags;
  }
  Definition.Name = stripSigil(Cursor.spelling());
  if (llvm::StringRef(Definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, NameIndex, {Definition.Name});
  Definition.ReturnBegin = ReturnBegin;
  Definition.ReturnEnd = TokenIndex(NameIndex.getRawEncoding() - 1);
  Cursor.advance();

  if (Cursor.at(TokenKind::Less)) {
    Definition.ParamsBegin = TokenIndex(Cursor.getIndex().getRawEncoding() + 1);
    uint32_t Begin = Cursor.getIndex().getRawEncoding() + 1;
    unsigned Depth = 1;
    uint32_t Close = Begin;
    for (; Close <= this->syntax().Tree.getEndTokenIndex(Node).getRawEncoding();
         ++Close) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(Close)).Kind;
      if (Kind == TokenKind::Less)
        ++Depth;
      else if (Kind == TokenKind::Greater) {
        if (--Depth == 0)
          break;
      }
    }
    Definition.ParamsEnd = TokenIndex(Close - 1);
    Cursor.advanceTo(TokenIndex(Close + 1));
  } else {
    error(DiagnosticID::err_template_parameter, Cursor.getIndex(),
          {"a template requires a parameter list"});
    return;
  }

  // Split the template parameter list on top-level commas.
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> Spans;
  if (Cursor.getIndex().getRawEncoding() != 0 &&
      Definition.ParamsBegin.getRawEncoding() <=
          Definition.ParamsEnd.getRawEncoding()) {
    TokenIndex SpanBegin = Definition.ParamsBegin;
    unsigned Depth = 0;
    for (uint32_t I = Definition.ParamsBegin.getRawEncoding();
         I <= Definition.ParamsEnd.getRawEncoding(); ++I) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::Less || Kind == TokenKind::LBrace)
        ++Depth;
      else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::Greater || Kind == TokenKind::RBrace) {
        if (Depth != 0)
          --Depth;
      } else if (Kind == TokenKind::Comma && Depth == 0) {
        Spans.push_back({SpanBegin, TokenIndex(I - 1)});
        SpanBegin = TokenIndex(I + 1);
      }
    }
    if (SpanBegin.getRawEncoding() <= Definition.ParamsEnd.getRawEncoding())
      Spans.push_back({SpanBegin, Definition.ParamsEnd});
  }
  llvm::StringSet<> ParameterNames;
  for (auto Span : Spans) {
    TokenCursor ParamCursor(this->syntax().Tokens, Span.first, Span.second);
    if (ParamCursor.atEnd())
      continue;
    TemplateParam Param;
    TokenIndex ParamStart = ParamCursor.getIndex();
    if (ParamCursor.at(TokenKind::Identifier) &&
        isTypeKeyword(ParamCursor.spelling())) {
      // Value parameter: <type> <name>.
      Param.Type = parseType(ParamCursor);
      const semir::Type &Record = Module.Types.get(Param.Type);
      if (Record.Kind == semir::TypeKind::Integer ||
          Record.Kind == semir::TypeKind::Byte)
        Param.ParamKind = TemplateParam::Kind::Integer;
      else if (Record.Kind == semir::TypeKind::Float)
        Param.ParamKind = TemplateParam::Kind::Float;
      else if (Record.Kind == semir::TypeKind::TargetExt &&
               Module.Names.get(semir::NameId(Record.Data0)) == "str")
        Param.ParamKind = TemplateParam::Kind::String;
      else {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"value parameters must be integer, floating-point, or string"});
        continue;
      }
      if (!ParamCursor.at(TokenKind::Identifier)) {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"a value parameter requires a name"});
        continue;
      }
      Param.Name = ParamCursor.spelling().str();
      ParamCursor.advance();
      if (!ParamCursor.atEnd())
        error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
              {"unexpected token after value parameter name"});
    } else {
      if (!ParamCursor.at(TokenKind::Identifier) &&
          !ParamCursor.at(TokenKind::MetaName)) {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"a type parameter requires a name"});
        continue;
      }
      Param.Name = stripSigil(ParamCursor.spelling());
      ParamCursor.advance();
      if (Param.Name.empty()) {
        error(DiagnosticID::err_template_parameter, ParamStart,
              {"a type parameter requires a name"});
        continue;
      }
      if (ParamCursor.consume(TokenKind::Colon)) {
        if (!ParamCursor.at(TokenKind::Identifier)) {
          error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
                {"expected a constraint name"});
          continue;
        }
        TokenIndex ConstraintIndex = ParamCursor.getIndex();
        Param.Constraint = ParamCursor.spelling().str();
        ParamCursor.advance();
        if (!isKnownTemplateConstraint(Param.Constraint)) {
          error(DiagnosticID::err_template_constraint_unknown, ConstraintIndex,
                {Param.Constraint});
          Param.Constraint.clear();
        }
        if (!ParamCursor.atEnd())
          error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
                {"unexpected token after constraint"});
      } else if (!ParamCursor.atEnd()) {
        error(DiagnosticID::err_template_parameter, ParamCursor.getIndex(),
              {"unexpected token after type parameter name"});
      }
      Param.ParamKind = TemplateParam::Kind::Type;
    }
    if (!ParameterNames.insert(Param.Name).second) {
      error(DiagnosticID::err_template_parameter, ParamStart,
            {"duplicate parameter name '" + Param.Name + "'"});
      continue;
    }
    Definition.Params.push_back(std::move(Param));
  }

  // Skip to the function parameter list, then find the body braces.
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::LParen))
    Cursor.advance();
  if (Cursor.at(TokenKind::LParen)) {
    unsigned Depth = 0;
    for (uint32_t I = Cursor.getIndex().getRawEncoding();
         I <= this->syntax().Tree.getEndTokenIndex(Node).getRawEncoding();
         ++I) {
      TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LParen)
        ++Depth;
      else if (Kind == TokenKind::RParen) {
        if (--Depth == 0) {
          Cursor.advanceTo(TokenIndex(I + 1));
          break;
        }
      }
    }
  }
  while (!Cursor.atEnd() && !Cursor.at(TokenKind::LBrace)) {
    if (Cursor.atKeyword("fastmath") &&
        Cursor.peek(1).Kind == TokenKind::LParen) {
      uint16_t Flags = 0;
      parseFastMath(Cursor, Flags);
      Definition.HasFastMathDefaults = true;
      Definition.FastMathFlags = Flags;
      continue;
    }
    if (Cursor.at(TokenKind::AttrGroup) || Cursor.at(TokenKind::String) ||
        (Cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(Cursor.spelling()))) {
      parseAttributes(Cursor, Definition.Attributes, true);
      continue;
    }
    Cursor.advance();
  }
  if (hasAttribute(Node, "target")) {
    semir::Function Target;
    parseTargetAttribute(Node, Target);
    Definition.TargetCpu = Target.TargetCpu;
    Definition.TargetFeatures = Target.TargetFeatures;
    Definition.TuneCpu = Target.TuneCpu;
  }
  if (!Cursor.at(TokenKind::LBrace)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"{", Cursor.spelling().str()});
    return;
  }
  Definition.BodyOpen = Cursor.getIndex();
  Definition.BodyClose = this->syntax().Tree.getEndTokenIndex(Node);
  if (Templates.count(Definition.Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Definition.Name});
    return;
  }
  Templates[Definition.Name] = std::move(Definition);
}

void Sema::Impl::prepareTemplates() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaTemplate)
      continue;
    if (!isEnabled(Item))
      continue;
    parseTemplateDefinition(Item);
  }
}

std::string Sema::Impl::typeMangling(semir::TypeId Type) const {
  const semir::Type &Record = Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    return "v";
  case semir::TypeKind::Integer:
    return "i" + std::to_string(Record.Data0);
  case semir::TypeKind::Byte:
    return "y" + std::to_string(Record.Data0);
  case semir::TypeKind::X86AMX:
    return "z";
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(Record.Data0)) {
    case semir::FloatKind::Half:
      return "h";
    case semir::FloatKind::BFloat:
      return "b";
    case semir::FloatKind::Float:
      return "f";
    case semir::FloatKind::Double:
      return "d";
    case semir::FloatKind::X86_FP80:
      return "x";
    case semir::FloatKind::FP128:
      return "q";
    case semir::FloatKind::PPC_FP128:
      return "r";
    }
    return "f";
  case semir::TypeKind::Pointer:
    return "p" + std::to_string(Record.Data1);
  case semir::TypeKind::Array:
    return "a" + std::to_string(Record.Data1) + "_" +
           typeMangling(semir::TypeId(Record.Data0));
  case semir::TypeKind::Vector:
    return (Record.Flags & 1 ? "W" : "w") + std::to_string(Record.Data1) + "_" +
           typeMangling(semir::TypeId(Record.Data0));
  case semir::TypeKind::Struct: {
    if (semir::NameId(Record.Data2).isValid()) {
      llvm::StringRef Name = Module.Names.get(semir::NameId(Record.Data2));
      semir::NameId ModuleId = Module.Types.getStructModule(Type);
      llvm::StringRef ModuleName = ModuleId.isValid()
                                       ? Module.Names.get(ModuleId)
                                       : llvm::StringRef(Options.ModulePath);
      std::string Result = "s" + std::to_string(ModuleName.size()) + "_" +
                           ModuleName.str() + "_" +
                           std::to_string(Name.size()) + "_" + Name.str();
      if ((Record.Flags & 2) == 0) {
        Result += (Record.Flags & 1) != 0 ? "_P" : "_S";
        Result += std::to_string(Record.Data1) + "_";
        for (semir::TypeId Field :
             Module.Types.getTypeList(Record.Data0, Record.Data1)) {
          Result += typeMangling(Field);
          Result += "_";
        }
      }
      return Result;
    }
    std::string Result = "t";
    Result += (Record.Flags & 1) != 0 ? "P" : "S";
    Result += std::to_string(Record.Data1) + "_";
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1)) {
      Result += typeMangling(Field);
      Result += "_";
    }
    return Result;
  }
  case semir::TypeKind::Function: {
    std::string Result = "F";
    Result += typeMangling(semir::TypeId(Record.Data0));
    Result += "_";
    Result += std::to_string(Record.Data2);
    Result += "_";
    for (semir::TypeId Param :
         Module.Types.getTypeList(Record.Data1, Record.Data2)) {
      Result += typeMangling(Param);
      Result += "_";
    }
    Result += (Record.Flags & 1) != 0 ? "1" : "0";
    return Result;
  }
  case semir::TypeKind::Label:
    return "l";
  case semir::TypeKind::Token:
    return "k";
  case semir::TypeKind::Metadata:
    return "m";
  case semir::TypeKind::TargetExt: {
    llvm::StringRef Name = Module.Names.get(semir::NameId(Record.Data0));
    std::string Result = "e" + std::to_string(Name.size()) + "_" + Name.str();
    Result += "_" + std::to_string(Record.Data2);
    for (semir::TypeId Parameter :
         Module.Types.getTypeList(Record.Data1, Record.Data2)) {
      Result += "_";
      Result += typeMangling(Parameter);
    }
    llvm::ArrayRef<uint32_t> Integers = Module.Types.getTargetExtIntegers(Type);
    Result += "_" + std::to_string(Integers.size());
    for (uint32_t Value : Integers)
      Result += "_" + std::to_string(Value);
    return Result;
  }
  }
  return "v";
}

static std::string hexBytes(llvm::StringRef Bytes) {
  static const char Digits[] = "0123456789abcdef";
  std::string Result;
  Result.reserve(Bytes.size() * 2);
  for (unsigned char Byte : Bytes) {
    Result.push_back(Digits[Byte >> 4]);
    Result.push_back(Digits[Byte & 0xf]);
  }
  return Result;
}

std::string
Sema::Impl::templateMangling(const TemplateDef &Definition,
                             llvm::ArrayRef<semir::TypeId> TypeArgs,
                             llvm::ArrayRef<semir::ConstantId> ValueArgs) {
  std::string ModuleName = Definition.DefiningModule;
  if (ModuleName.empty())
    ModuleName = "module";
  std::string Result = ManglingPrefix.str();
  Result += std::to_string(ModuleName.size());
  Result += ModuleName;
  Result += "_";
  Result += std::to_string(Definition.Name.size());
  Result += Definition.Name;
  Result += "_";
  size_t TypeIndex = 0;
  size_t ValueIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type) {
      if (TypeIndex < TypeArgs.size()) {
        Result += "T_";
        Result += typeMangling(TypeArgs[TypeIndex++]);
        Result += "_";
      }
    } else if (ValueIndex < ValueArgs.size()) {
      const semir::Constant &Constant =
          Module.Constants.get(ValueArgs[ValueIndex]);
      if (Constant.Kind == semir::ConstantKind::Integer) {
        llvm::APInt Value = Module.Constants.getInteger(ValueArgs[ValueIndex]);
        bool Negative = Value.isNegative();
        if (Negative)
          Value = -Value;
        llvm::SmallString<32> Text;
        Value.toString(Text, 10, false);
        Result += "C";
        Result += std::to_string(Module.Types.get(Constant.Type).Data0);
        Result += "_";
        if (Negative)
          Result += "n";
        Result += Text.str().str();
        Result += "_";
      } else if (Constant.Kind == semir::ConstantKind::Float) {
        const llvm::APFloat &Value =
            Module.Constants.getFloat(ValueArgs[ValueIndex]);
        unsigned Width = Value.bitcastToAPInt().getBitWidth();
        llvm::SmallString<40> Bits;
        Value.bitcastToAPInt().toString(Bits, 16, false, false, false);
        unsigned Digits = (Width + 3) / 4;
        std::string Padded(Digits > Bits.size() ? Digits - Bits.size() : 0,
                           '0');
        Padded += Bits.str().str();
        Result += "F";
        Result += std::to_string(Width);
        Result += "_";
        Result += Padded;
        Result += "_";
      } else if (Constant.Kind == semir::ConstantKind::String) {
        llvm::StringRef Bytes =
            Module.Constants.getString(ValueArgs[ValueIndex]);
        Result += "S";
        Result += std::to_string(Bytes.size());
        Result += "_";
        Result += hexBytes(Bytes);
        Result += "_";
      }
      ++ValueIndex;
    }
  }
  return Result;
}

semir::FunctionId Sema::Impl::instantiateTemplate(
    const TemplateDef &Definition, llvm::ArrayRef<semir::TypeId> TypeArgs,
    llvm::ArrayRef<semir::ConstantId> ValueArgs, TokenIndex UseLocation) {
  const ParsedFile &CallerFile = ActiveFile ? *ActiveFile : Parsed;
  SourceLocation UseSourceLocation;
  if (UseLocation.isValid())
    UseSourceLocation = CallerFile.Tokens.getLocation(UseLocation);
  if (InstantiationDepth >= Options.TemplateInstantiationDepth) {
    error(DiagnosticID::err_template_recursion_limit, UseLocation,
          {std::to_string(Options.TemplateInstantiationDepth)});
    return {};
  }
  size_t ExpectedTypes = 0;
  size_t ExpectedValues = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type)
      ++ExpectedTypes;
    else
      ++ExpectedValues;
  }
  if (ExpectedTypes != TypeArgs.size() || ExpectedValues != ValueArgs.size()) {
    error(DiagnosticID::err_template_arg_count, UseLocation,
          {Definition.Name, std::to_string(ExpectedTypes + ExpectedValues),
           std::to_string(TypeArgs.size() + ValueArgs.size())});
    return {};
  }

  size_t TypeCheckIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind != TemplateParam::Kind::Type)
      continue;
    semir::TypeId Argument = TypeArgs[TypeCheckIndex++];
    const semir::Type &Record = Module.Types.get(Argument);
    bool Matches = true;
    if (Param.Constraint.empty() || Param.Constraint == "any")
      Matches = true;
    else if (Param.Constraint == "integer")
      Matches = Record.Kind == semir::TypeKind::Integer ||
                Record.Kind == semir::TypeKind::Byte;
    else if (Param.Constraint == "float")
      Matches = Record.Kind == semir::TypeKind::Float;
    else if (Param.Constraint == "ptr")
      Matches = Record.Kind == semir::TypeKind::Pointer;
    else if (Param.Constraint == "numeric")
      Matches = Record.Kind == semir::TypeKind::Integer ||
                Record.Kind == semir::TypeKind::Byte ||
                Record.Kind == semir::TypeKind::Float;
    else if (Param.Constraint == "scalar")
      Matches = Record.Kind == semir::TypeKind::Integer ||
                Record.Kind == semir::TypeKind::Byte ||
                Record.Kind == semir::TypeKind::Float ||
                Record.Kind == semir::TypeKind::Pointer;
    else if (Param.Constraint == "vector") {
      if (Record.Kind == semir::TypeKind::Vector) {
        semir::TypeKind Element =
            Module.Types.get(semir::TypeId(Record.Data0)).Kind;
        Matches = Element == semir::TypeKind::Integer ||
                  Element == semir::TypeKind::Byte ||
                  Element == semir::TypeKind::Float ||
                  Element == semir::TypeKind::Pointer;
      } else {
        Matches = false;
      }
    } else if (Param.Constraint == "aggregate")
      Matches = Record.Kind == semir::TypeKind::Array ||
                Record.Kind == semir::TypeKind::Struct;
    else if (Param.Constraint == "sized")
      Matches =
          Record.Kind != semir::TypeKind::Void &&
          Record.Kind != semir::TypeKind::Label &&
          Record.Kind != semir::TypeKind::Token &&
          Record.Kind != semir::TypeKind::Metadata &&
          Record.Kind != semir::TypeKind::Function &&
          !(Record.Kind == semir::TypeKind::Struct && (Record.Flags & 2) != 0);
    else {
      error(DiagnosticID::err_template_constraint_unknown, UseLocation,
            {Param.Constraint});
      return {};
    }
    if (!Matches) {
      error(DiagnosticID::err_template_constraint, UseLocation,
            {typeMangling(Argument), Param.Constraint});
      return {};
    }
  }

  llvm::SmallVector<semir::ConstantId, 0> CanonicalValues;
  size_t ValueCheckIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type)
      continue;
    semir::ConstantId Id = ValueArgs[ValueCheckIndex++];
    const semir::Constant &Constant = Module.Constants.get(Id);
    bool TypeMatches = sameType(Constant.Type, Param.Type);
    if (!TypeMatches) {
      const semir::Type &Actual = Module.Types.get(Constant.Type);
      const semir::Type &Expected = Module.Types.get(Param.Type);
      TypeMatches = Actual.Kind == semir::TypeKind::TargetExt &&
                    Expected.Kind == semir::TypeKind::TargetExt &&
                    Module.Names.get(semir::NameId(Actual.Data0)) == "str" &&
                    Module.Names.get(semir::NameId(Expected.Data0)) == "str";
    }
    bool KindMatches = false;
    switch (Param.ParamKind) {
    case TemplateParam::Kind::Integer:
      KindMatches = Constant.Kind == semir::ConstantKind::Integer;
      break;
    case TemplateParam::Kind::Float:
      KindMatches = Constant.Kind == semir::ConstantKind::Float;
      break;
    case TemplateParam::Kind::String:
      KindMatches = Constant.Kind == semir::ConstantKind::String;
      break;
    case TemplateParam::Kind::Type:
      break;
    }
    if (!TypeMatches || !KindMatches) {
      error(DiagnosticID::err_constant_type, UseLocation, {Param.Name});
      return {};
    }
    CanonicalValues.push_back(Id);
  }

  std::string Key = templateMangling(Definition, TypeArgs, CanonicalValues);
  auto Cached = InstantiationCache.find(Key);
  if (Cached != InstantiationCache.end())
    return Cached->second;

  // Bind template parameters.
  llvm::StringMap<semir::TypeId> SavedTypes;
  SavedTypes.swap(TypeBindings);
  llvm::StringMap<semir::ConstantId> SavedConstants;
  SavedConstants.swap(ConstBindings);
  size_t TypeIndex = 0;
  size_t ValueIndex = 0;
  for (const TemplateParam &Param : Definition.Params) {
    if (Param.ParamKind == TemplateParam::Kind::Type) {
      TypeBindings[Param.Name] = TypeArgs[TypeIndex++];
    } else {
      ConstBindings[Param.Name] = CanonicalValues[ValueIndex++];
    }
  }
  ++InstantiationDepth;

  ParsedFile *SavedFile = ActiveFile;
  ActiveFile = Definition.File;
  auto ParseTemplateAttributes =
      [&](TokenCursor &Cursor,
          llvm::SmallVectorImpl<semir::AttributeId> &Attributes) {
        while (!Cursor.atEnd()) {
          if (Cursor.at(TokenKind::AttrGroup)) {
            unsigned Group = 0;
            llvm::StringRef Number = Cursor.spelling().drop_front();
            if (!Number.getAsInteger(10, Group)) {
              auto Found = AttributeGroups.find(Group);
              if (Found != AttributeGroups.end())
                Attributes.append(Found->second.begin(), Found->second.end());
            }
            Cursor.advance();
            continue;
          }
          if (!Cursor.at(TokenKind::Identifier) ||
              !isAttributeKeyword(Cursor.spelling()) ||
              isTypeKeyword(Cursor.spelling()))
            break;
          semir::AttributeId Attribute = parseSingleAttribute(Cursor);
          if (!Attribute.isValid())
            break;
          Attributes.push_back(Attribute);
        }
      };

  // Parse the return type and parameter list with substitutions active.
  TokenCursor ReturnCursor(this->syntax().Tokens, Definition.ReturnBegin,
                           Definition.ReturnEnd);
  llvm::SmallVector<semir::AttributeId, 0> ReturnAttributes;
  ParseTemplateAttributes(ReturnCursor, ReturnAttributes);
  TokenIndex ReturnTypeLocation = ReturnCursor.getIndex();
  semir::TypeId ReturnType = parseType(ReturnCursor);
  llvm::SmallVector<semir::TypeId, 0> ParamTypes;
  llvm::SmallVector<std::string, 0> ParamNames;
  llvm::SmallVector<TokenIndex, 0> ParamLocations;
  llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0>
      ParamAttributes;
  bool VarArg = false;

  TokenCursor Header(this->syntax().Tokens, Definition.ReturnEnd,
                     Definition.BodyOpen);
  while (!Header.atEnd() && !Header.at(TokenKind::LParen))
    Header.advance();
  if (Header.consume(TokenKind::LParen)) {
    while (!Header.atEnd() && !Header.at(TokenKind::RParen)) {
      if (Header.at(TokenKind::Ellipsis)) {
        VarArg = true;
        Header.advance();
        break;
      }
      llvm::SmallVector<semir::AttributeId, 0> Attributes;
      ParseTemplateAttributes(Header, Attributes);
      TokenIndex ParamTypeLocation = Header.getIndex();
      semir::TypeId ParamType = parseType(Header);
      ParseTemplateAttributes(Header, Attributes);
      std::string ParamName;
      if (Header.at(TokenKind::LocalName)) {
        ParamName = stripSigil(Header.spelling());
        Header.advance();
      }
      ParseTemplateAttributes(Header, Attributes);
      ParamTypes.push_back(ParamType);
      ParamNames.push_back(std::move(ParamName));
      ParamLocations.push_back(ParamTypeLocation);
      ParamAttributes.push_back(std::move(Attributes));
      if (!Header.consume(TokenKind::Comma))
        break;
    }
  }

  semir::NameId NameId = Module.Names.add(Key);
  semir::TypeId FunctionType =
      Module.Types.addFunction(ReturnType, ParamTypes, VarArg);
  validateTypePosition(ReturnType, TypePosition::Return, ReturnTypeLocation);
  for (size_t I = 0; I != ParamTypes.size(); ++I)
    validateTypePosition(ParamTypes[I], TypePosition::Parameter,
                         ParamLocations[I]);
  semir::Function Function;
  Function.Name = NameId;
  Function.Type = FunctionType;
  Function.Link = semir::Linkage::LinkOnceODR;
  Function.IsDeclaration = false;
  semir::FunctionId FunctionId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(Function);
  // Reserve the slot before parsing the body so recursive references reuse it.
  InstantiationCache[Key] = FunctionId;

  semir::Function &Stored = Module.Functions[FunctionId.getRawEncoding()];
  Stored.Attributes.append(Definition.Attributes.begin(),
                           Definition.Attributes.end());
  Stored.ReturnAttributes = std::move(ReturnAttributes);
  Stored.HasFastMathDefaults = Definition.HasFastMathDefaults;
  Stored.FastMathFlags = Definition.FastMathFlags;
  Stored.TargetCpu = Definition.TargetCpu;
  Stored.TargetFeatures = Definition.TargetFeatures;
  Stored.TuneCpu = Definition.TuneCpu;
  for (size_t I = 0; I != ParamTypes.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, ParamTypes[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add(ParamNames[I]));
    Stored.ParamAttributes.push_back(std::move(ParamAttributes[I]));
  }
  TokenIndex DefinitionToken =
      this->syntax().Tree.getTokenIndex(Definition.Node);
  validateTargetAttributeTargets(Stored.ReturnAttributes, DefinitionToken);
  validateTargetAttributeTargets(Stored.Attributes, DefinitionToken);
  for (const auto &Attributes : Stored.ParamAttributes)
    validateTargetAttributeTargets(Attributes, DefinitionToken);
  applyDefaultAttributes(Stored);
  getCImporter().addTargetExtensionAttributes(Stored);
  validateTargetSettings(Definition.Node, Stored);

  llvm::StringMap<semir::ValueId> SavedValues;
  SavedValues.swap(NamedValues);
  // Block labels are views into the per-function label storage, which the
  // template body replaces. Move the caller's storage out so its labels stay
  // valid while the template body is parsed, then restore both together.
  std::vector<std::string> SavedBlockLabels = std::move(NamedBlockLabels);
  llvm::DenseMap<llvm::StringRef, semir::BlockId> SavedBlocks;
  SavedBlocks.swap(NamedBlocks);
  llvm::StringMap<ConstValue> SavedConsts = ConstValues;
  const semir::Module *SavedTemplateModule = ActiveTemplateModule;
  TokenIndex SavedInstantiationLocation = ActiveInstantiationLocation;
  std::string SavedInstantiationArguments =
      std::move(ActiveInstantiationArguments);
  llvm::StringMap<semir::MetadataId> SavedMetadataDefs;
  bool UseTemplateMetadata = !Definition.MetadataDefs.empty();
  if (UseTemplateMetadata) {
    SavedMetadataDefs.swap(MetadataDefs);
    MetadataDefs = Definition.MetadataDefs;
  }
  ActiveTemplateModule = Definition.SourceModule;
  ActiveInstantiationLocation = UseLocation;
  {
    std::string Arguments;
    for (semir::TypeId Argument : TypeArgs) {
      if (!Arguments.empty())
        Arguments += ", ";
      Arguments += typeMangling(Argument);
    }
    for (semir::ConstantId Argument : ValueArgs) {
      if (!Arguments.empty())
        Arguments += ", ";
      const semir::Constant &Constant = Module.Constants.get(Argument);
      if (Constant.Kind == semir::ConstantKind::Integer) {
        llvm::SmallString<32> Text;
        Module.Constants.getInteger(Argument).toString(Text, 10, true);
        Arguments += Text.str();
      } else if (Constant.Kind == semir::ConstantKind::Float) {
        llvm::SmallString<32> Text;
        Module.Constants.getFloat(Argument).bitcastToAPInt().toString(Text, 16,
                                                                      false);
        Arguments += Text.str();
      } else if (Constant.Kind == semir::ConstantKind::String) {
        Arguments += Module.Constants.getString(Argument).str();
      }
    }
    ActiveInstantiationArguments = std::move(Arguments);
    InstantiationStack.push_back(
        {UseSourceLocation, ActiveInstantiationArguments});
  }
  parseTemplateBody(Definition, FunctionId, ParamNames);
  ActiveTemplateModule = SavedTemplateModule;
  if (UseTemplateMetadata)
    MetadataDefs.swap(SavedMetadataDefs);
  if (!InstantiationStack.empty())
    InstantiationStack.pop_back();
  ActiveInstantiationLocation = SavedInstantiationLocation;
  ActiveInstantiationArguments = std::move(SavedInstantiationArguments);
  ConstValues = std::move(SavedConsts);
  NamedValues.swap(SavedValues);
  NamedBlocks.swap(SavedBlocks);
  NamedBlockLabels = std::move(SavedBlockLabels);

  ActiveFile = SavedFile;
  --InstantiationDepth;
  TypeBindings.swap(SavedTypes);
  ConstBindings.swap(SavedConstants);
  return FunctionId;
}

void Sema::Impl::parseTemplateBody(const TemplateDef &Definition,
                                   semir::FunctionId FunctionId,
                                   llvm::ArrayRef<std::string> ParamNames) {
  const ParsedFile &File = Definition.File ? *Definition.File : Parsed;
  ParsedFile *SavedFile = ActiveFile;
  ActiveFile = Definition.File ? Definition.File : &Parsed;

  TokenIndex BodyBegin(Definition.BodyOpen.getRawEncoding() + 1);
  uint32_t Begin = BodyBegin.getRawEncoding();
  uint32_t End = Definition.BodyClose.getRawEncoding();

  // Compile-time statements are evaluated in source order and removed from
  // the instruction stream. Everything else is parsed by the normal function
  // body parser.
  llvm::SmallVector<Token, 0> BodyTokens;
  llvm::DenseMap<uint32_t, std::string> BodySpellings;
  llvm::DenseMap<uint32_t, uint32_t> BodyLines;
  // Line of the last token visited.  Tokens are scanned in order, so keeping
  // it here avoids a second line lookup when testing whether a token starts a
  // new line.
  uint32_t PreviousLine = 0;
  auto AppendBodyToken = [&](uint32_t Index) {
    uint32_t Position = static_cast<uint32_t>(BodyTokens.size());
    BodyTokens.push_back(File.Tokens.getToken(TokenIndex(Index)));
    BodySpellings[Position] = File.Tokens.getSpelling(TokenIndex(Index)).str();
    uint32_t Line = File.Tokens.getLine(TokenIndex(Index));
    BodyLines[Position] = Line;
    PreviousLine = Line;
  };

  uint32_t Index = Begin;
  while (Index < End) {
    llvm::StringRef Word = File.Tokens.getSpelling(TokenIndex(Index));
    if (Word != "static_assert" && Word != "const") {
      AppendBodyToken(Index);
      ++Index;
      continue;
    }
    bool LineStart =
        Index == Begin || File.Tokens.getLine(TokenIndex(Index)) > PreviousLine;
    if (LineStart) {
      uint32_t Last = Index;
      uint32_t Line = File.Tokens.getLine(TokenIndex(Index));
      unsigned Depth = 0;
      for (uint32_t J = Index; J < End; ++J) {
        TokenKind Kind = File.Tokens.getToken(TokenIndex(J)).Kind;
        if (Depth == 0 && J != Index &&
            File.Tokens.getLine(TokenIndex(J)) > Line)
          break;
        if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
            Kind == TokenKind::LBrace || Kind == TokenKind::Less)
          ++Depth;
        else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
                 Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
          if (Depth != 0)
            --Depth;
        }
        Last = J;
      }
      NodeKind MetaKind = Word == "static_assert" ? NodeKind::MetaStaticAssert
                                                  : NodeKind::MetaConst;
      NodeId Node = this->syntax().Tree.addNode(
          MetaKind, TokenIndex(Index), TokenIndex(Last),
          static_cast<uint32_t>(this->syntax().Tree.size()));
      if (Word == "static_assert")
        parseStaticAssert(Node);
      else
        parseConst(Node);
      PreviousLine = File.Tokens.getLine(TokenIndex(Last));
      Index = Last + 1;
      continue;
    }
    AppendBodyToken(Index);
    ++Index;
  }

  // Detect whether the body already begins with a label. Attributes before a
  // label are skipped.
  bool StartsWithLabel = false;
  size_t Probe = 0;
  while (Probe < BodyTokens.size()) {
    if (BodyTokens[Probe].Kind == TokenKind::Hash) {
      unsigned Depth = 0;
      ++Probe;
      while (Probe < BodyTokens.size()) {
        TokenKind Kind = BodyTokens[Probe].Kind;
        if (Kind == TokenKind::LBracket)
          ++Depth;
        else if (Kind == TokenKind::RBracket) {
          --Depth;
          if (Depth == 0) {
            ++Probe;
            break;
          }
        }
        ++Probe;
      }
      continue;
    }
    if ((BodyTokens[Probe].Kind == TokenKind::Identifier ||
         BodyTokens[Probe].Kind == TokenKind::String ||
         BodyTokens[Probe].Kind == TokenKind::Integer) &&
        Probe + 1 < BodyTokens.size() &&
        BodyTokens[Probe + 1].Kind == TokenKind::Colon)
      StartsWithLabel = true;
    break;
  }

  llvm::SmallVector<Token, 0> WrapperTokens;
  llvm::DenseMap<uint32_t, std::string> WrapperSpellings;
  llvm::DenseMap<uint32_t, uint32_t> WrapperLines;
  uint32_t SyntheticOffset = BodyTokens.empty() ? 0 : BodyTokens.front().Offset;
  uint32_t SyntheticLine = BodyTokens.empty()
                               ? File.Tokens.getLine(TokenIndex(Begin))
                               : BodyLines.lookup(0);
  auto AddSynthetic = [&](llvm::StringRef Text, TokenKind Kind) {
    uint32_t Position = static_cast<uint32_t>(WrapperTokens.size());
    WrapperTokens.push_back(
        Token{Kind, SyntheticOffset, static_cast<uint32_t>(Text.size())});
    WrapperSpellings[Position] = Text.str();
    WrapperLines[Position] = SyntheticLine;
  };
  AddSynthetic("define", TokenKind::Identifier);
  AddSynthetic("void", TokenKind::Identifier);
  AddSynthetic("@__pllvm_template_body", TokenKind::GlobalName);
  AddSynthetic("(", TokenKind::LParen);
  AddSynthetic(")", TokenKind::RParen);
  AddSynthetic("{", TokenKind::LBrace);
  if (!StartsWithLabel) {
    AddSynthetic("entry", TokenKind::Identifier);
    AddSynthetic(":", TokenKind::Colon);
  }
  for (size_t I = 0; I != BodyTokens.size(); ++I) {
    uint32_t Position = static_cast<uint32_t>(WrapperTokens.size());
    WrapperTokens.push_back(BodyTokens[I]);
    WrapperSpellings[Position] = BodySpellings.lookup(I);
    WrapperLines[Position] = BodyLines.lookup(I);
  }
  AddSynthetic("}", TokenKind::RBrace);
  WrapperTokens.push_back(
      Token{TokenKind::Eof,
            static_cast<uint32_t>(
                SourceManagerRef.getBuffer(File.getFileID()).size()),
            0});
  WrapperSpellings[static_cast<uint32_t>(WrapperTokens.size() - 1)] = "";

  TokenizedBuffer Wrapper(SourceManagerRef, File.getFileID(),
                          std::move(WrapperTokens), std::move(WrapperSpellings),
                          std::move(WrapperLines));
  ParsedFile Parsed =
      Parser::parseTokens(SourceManagerRef, std::move(Wrapper), Diagnostics);
  if (Diagnostics.hasErrors()) {
    ActiveFile = SavedFile;
    return;
  }
  NodeId FunctionNode;
  for (NodeId Item : Parsed.Items)
    if (Parsed.Tree.getNodeKind(Item) == NodeKind::FunctionDefinition) {
      FunctionNode = Item;
      break;
    }
  if (!FunctionNode.isValid()) {
    error(DiagnosticID::err_expected_token, Definition.Node,
          {"function body", "template body"});
    ActiveFile = SavedFile;
    return;
  }

  auto WrapperFile = std::make_unique<ParsedFile>(std::move(Parsed));
  ActiveFile = WrapperFile.get();
  FunctionInfo Info;
  Info.ID = FunctionId;
  Info.Node = FunctionNode;
  Info.BodyOpen = WrapperFile->Tree.getTokenIndex(FunctionNode);
  Info.BodyEnd = WrapperFile->Tree.getEndTokenIndex(FunctionNode);
  Info.HasBody = true;
  Info.ParamNames.append(ParamNames.begin(), ParamNames.end());
  parseFunctionBody(Info);
  ActiveFile = SavedFile;
}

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
    llvm::ArrayRef<semir::ValueId> Operands, TokenIndex Location,
    uint16_t Flags, uint32_t Alignment, uint16_t Predicate, uint32_t Extra0,
    uint32_t Extra1, uint32_t Extra2, uint8_t Tail, uint16_t CallingConv,
    uint16_t FastMath, llvm::StringRef Name) {
  if (InsertionPointId >= InsertionPoints.size()) {
    error(DiagnosticID::err_builder, Location,
          {"instruction creation requires an insertion point"});
    return {};
  }
  InsertionPoint &Point = InsertionPoints[InsertionPointId];
  // An operand that is itself an instruction in the target block must already
  // precede the insertion point. A later definition would make lowering use a
  // value that does not exist yet.
  const semir::Block &TargetBlock = Module.Blocks.get(Point.Block);
  for (semir::ValueId Operand : Operands) {
    if (!Operand.isValid())
      continue;
    const semir::Value &Record = Module.Values.get(Operand);
    if (Record.Kind != semir::ValueKind::Instruction)
      continue;
    semir::InstId Definition(Record.Data);
    const auto *Position = llvm::find(TargetBlock.Insts, Definition);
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
    for (uint64_t Id : Value.Elements)
      Elements.push_back(meta::Value::handle(meta::ValueKind::Type, Id));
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
      if (Element.isHandle() || Element.Kind == meta::ValueKind::Type)
        Result.Elements.push_back(Element.Handle);
      else if (Element.Kind == meta::ValueKind::Integer)
        Result.Elements.push_back(Element.Integer.getZExtValue());
      else
        Result.Elements.push_back(0);
    }
    break;
  case meta::ValueKind::Null:
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, 0);
    break;
  }
  return Result;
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

Sema::Impl::ProcValue Sema::Impl::evalProcArg(TokenCursor &Cursor) {
  ProcValue Value;
  if (Cursor.atEnd())
    return Value;
  if (Cursor.at(TokenKind::MetaName) || Cursor.at(TokenKind::LocalName)) {
    std::string Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    auto Handle = ProcValueHandles.find(Name);
    if (Handle != ProcValueHandles.end())
      return Handle->second;
    auto It = NamedValues.find(Name);
    if (It != NamedValues.end()) {
      Value.ValueKind = ProcValue::Kind::Value;
      Value.ID = It->second.getRawEncoding();
      return Value;
    }
    return Value;
  }
  if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
    Value.ValueKind = ProcValue::Kind::String;
    Value.Text = unquote(Cursor.spelling());
    Cursor.advance();
    return Value;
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
    Value.ValueKind = ProcValue::Kind::Type;
    Value.ID = parseType(Cursor).getRawEncoding();
    return Value;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Value.ValueKind = ProcValue::Kind::List;
    Cursor.advance();
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
      ProcValue Element = evalProcArg(Cursor);
      Value.Elements.push_back(Element.ID);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBracket);
    return Value;
  }
  if (Cursor.atKeyword("type")) {
    Cursor.advance();
    return toHandle(parseType(Cursor));
  }
  if (Cursor.atKeyword("symbol")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Symbol;
    if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName))
      Value.Text = stripSigil(Cursor.spelling());
    Cursor.advance();
    return Value;
  }
  if (Cursor.atKeyword("module")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Module;
    return Value;
  }
  if (Cursor.atKeyword("function")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Function;
    if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName)) {
      std::string Name = stripSigil(Cursor.spelling());
      auto It = FunctionNames.find(Name);
      if (It != FunctionNames.end())
        Value.ID = It->second.getRawEncoding();
      Cursor.advance();
    }
    return Value;
  }
  if (Cursor.atKeyword("block")) {
    Cursor.advance();
    Value.ValueKind = ProcValue::Kind::Block;
    if (Cursor.at(TokenKind::LocalName)) {
      auto It = NamedBlocks.find(stripSigil(Cursor.spelling()));
      if (It != NamedBlocks.end())
        Value.ID = It->second.getRawEncoding();
      Cursor.advance();
    }
    return Value;
  }
  if (Cursor.at(TokenKind::GlobalName)) {
    Value.ValueKind = ProcValue::Kind::Symbol;
    Value.Text = stripSigil(Cursor.spelling());
    Cursor.advance();
    return Value;
  }
  if (Cursor.at(TokenKind::Identifier)) {
    if (isTypeKeyword(Cursor.spelling())) {
      semir::TypeId Type = parseType(Cursor);
      if (Cursor.at(TokenKind::Integer)) {
        Value.ValueKind = ProcValue::Kind::Integer;
        uint64_t Number = 0;
        Cursor.spelling().getAsInteger(10, Number);
        Value.ID = static_cast<uint32_t>(Number);
        Cursor.advance();
        (void)Type;
        return Value;
      }
      return toHandle(Type);
    }
    Value.ValueKind = ProcValue::Kind::String;
    Value.Text = Cursor.spelling().str();
    Cursor.advance();
    return Value;
  }
  Cursor.advance();
  return Value;
}

void Sema::Impl::reportBuilderError(TokenIndex Location,
                                    llvm::ArrayRef<std::string> Args) {
  if (!Args.empty())
    ProcLastError = Args[0];
  error(DiagnosticID::err_builder, Location, Args);
}

Sema::Impl::ProcValue
Sema::Impl::evalProcCallValues(llvm::StringRef Callee,
                               llvm::ArrayRef<ProcValue> Arguments,
                               TokenIndex Location) {
  ProcValue Result;
  llvm::SmallVector<ProcValue, 8> Args(Arguments.begin(), Arguments.end());
  Location = normalizeExecutionLocation(Location);
  auto IsValidValue = [&](const ProcValue &Value) {
    switch (Value.ValueKind) {
    case ProcValue::Kind::Type:
      return Value.ID < Module.Types.size();
    case ProcValue::Kind::Function:
      return Value.ID < Module.Functions.size();
    case ProcValue::Kind::Global:
      return Value.ID < Module.Globals.size();
    case ProcValue::Kind::Block:
      return Value.ID < Module.Blocks.size();
    case ProcValue::Kind::Value:
      return Value.ID < Module.Values.size();
    case ProcValue::Kind::Attribute:
      return Value.ID < Module.Attributes.size();
    case ProcValue::Kind::Metadata:
      return Value.ID < Module.Metadata.size();
    case ProcValue::Kind::DebugMetadata:
      return Value.ID < Module.DebugMetadata.size();
    case ProcValue::Kind::Alias:
      return Value.ID < Module.Aliases.size();
    case ProcValue::Kind::Invalid:
      return false;
    default:
      return true;
    }
  };
  for (const ProcValue &Argument : Args) {
    // `is_valid` is the probe builders use to test a failed handle.
    if (Callee == "@pllvm.is_valid")
      break;
    if (!IsValidValue(Argument)) {
      reportBuilderError(Location, {"invalid compile-time handle"});
      return Result;
    }
  }

  std::string RewrittenCallee;
  if (Callee.starts_with("@pllvm.meta.")) {
    llvm::StringRef Suffix =
        Callee.drop_front(llvm::StringRef("@pllvm.meta.").size());
    auto TypeArgument = [&](size_t Index) -> std::optional<semir::TypeId> {
      if (Args.size() <= Index ||
          Args[Index].ValueKind != ProcValue::Kind::Type)
        return std::nullopt;
      return semir::TypeId(Args[Index].ID);
    };
    if (Suffix == "type_size" || Suffix == "type_align" ||
        Suffix.starts_with("type_is_")) {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type) {
        reportBuilderError(Location, {"meta reflection expects a type handle"});
        return Result;
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      if (Suffix == "type_size")
        Result.Integer = llvm::APInt(64, getTypeSize(*Type));
      else if (Suffix == "type_align")
        Result.Integer = llvm::APInt(64, getTypeAlign(*Type));
      else {
        semir::TypeKind Kind = Module.Types.get(*Type).Kind;
        bool Matches = false;
        if (Suffix == "type_is_void")
          Matches = Kind == semir::TypeKind::Void;
        else if (Suffix == "type_is_integer")
          Matches = Kind == semir::TypeKind::Integer;
        else if (Suffix == "type_is_float")
          Matches = Kind == semir::TypeKind::Float;
        else if (Suffix == "type_is_pointer")
          Matches = Kind == semir::TypeKind::Pointer;
        else if (Suffix == "type_is_array")
          Matches = Kind == semir::TypeKind::Array;
        else if (Suffix == "type_is_vector")
          Matches = Kind == semir::TypeKind::Vector;
        else if (Suffix == "type_is_struct")
          Matches = Kind == semir::TypeKind::Struct;
        else if (Suffix == "type_is_function")
          Matches = Kind == semir::TypeKind::Function;
        Result.Integer = llvm::APInt(64, Matches ? 1 : 0);
      }
      return Result;
    }
    if (Suffix == "size_is" || Suffix == "size_le" || Suffix == "size_ge" ||
        Suffix == "align_is" || Suffix == "align_le" || Suffix == "align_ge") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(Location,
                           {"meta reflection expects a type and an integer"});
        return Result;
      }
      uint64_t Actual =
          Suffix.starts_with("size") ? getTypeSize(*Type) : getTypeAlign(*Type);
      llvm::APInt ExpectedValue = Args[1].Integer;
      bool Matches;
      if (Suffix.ends_with("_is"))
        Matches = ExpectedValue == llvm::APInt(64, Actual);
      else if (Suffix.ends_with("_le"))
        Matches = llvm::APInt(64, Actual).ule(ExpectedValue);
      else
        Matches = llvm::APInt(64, Actual).uge(ExpectedValue);
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, Matches ? 1 : 0);
      return Result;
    }
    if (Suffix == "field_index_is" || Suffix == "field_offset_is") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 3 ||
          Args[1].ValueKind != ProcValue::Kind::String ||
          Args[2].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(
            Location,
            {"field reflection expects a type, a field name, and an integer"});
        return Result;
      }
      std::optional<unsigned> Index =
          semir::findStructFieldIndex(Module, *Type, Args[1].Text);
      if (!Index) {
        error(DiagnosticID::err_unknown_field, Location,
              {typeSpelling(*Type), Args[1].Text});
        return Result;
      }
      bool Matches = false;
      if (Suffix == "field_index_is") {
        Matches = Args[2].Integer == llvm::APInt(64, *Index);
      } else {
        std::optional<uint64_t> Offset = semir::getStructFieldOffset(
            Module, *Type, *Index, ConfigData.getPointerWidth());
        Matches = Offset && Args[2].Integer == llvm::APInt(64, *Offset);
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, Matches ? 1 : 0);
      return Result;
    }
    if (Suffix == "struct_field_count" || Suffix == "array_length" ||
        Suffix == "function_param_count") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type) {
        reportBuilderError(Location, {"meta reflection expects a type handle"});
        return Result;
      }
      const semir::Type &Record = Module.Types.get(*Type);
      Result.ValueKind = ProcValue::Kind::Integer;
      if (Suffix == "struct_field_count")
        Result.Integer = llvm::APInt(
            64, Record.Kind == semir::TypeKind::Struct ? Record.Data1 : 0);
      else if (Suffix == "array_length")
        Result.Integer = llvm::APInt(
            64, Record.Kind == semir::TypeKind::Array ? Record.Data1 : 0);
      else
        Result.Integer = llvm::APInt(
            64, Record.Kind == semir::TypeKind::Function ? Record.Data2 : 0);
      return Result;
    }
    if (Suffix == "field_index" || Suffix == "field_offset") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::String) {
        reportBuilderError(
            Location, {"field reflection expects a type and a field name"});
        return Result;
      }
      std::optional<unsigned> Index =
          semir::findStructFieldIndex(Module, *Type, Args[1].Text);
      if (!Index) {
        error(DiagnosticID::err_unknown_field, Location,
              {typeSpelling(*Type), Args[1].Text});
        return Result;
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      if (Suffix == "field_index") {
        Result.Integer = llvm::APInt(64, *Index);
      } else {
        std::optional<uint64_t> Offset = semir::getStructFieldOffset(
            Module, *Type, *Index, ConfigData.getPointerWidth());
        if (!Offset) {
          reportBuilderError(
              Location, {"cannot compute the offset of this struct field"});
          return Result;
        }
        Result.Integer = llvm::APInt(64, *Offset);
      }
      return Result;
    }
    if (Suffix == "struct_field_type") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      const semir::Type &Record =
          Type ? Module.Types.get(*Type) : semir::Type();
      if (!Type || Args.size() < 2 || Record.Kind != semir::TypeKind::Struct ||
          procInt(Args[1]) >= Record.Data1) {
        reportBuilderError(
            Location, {"struct_field_type expects a struct and a valid index"});
        return Result;
      }
      return toHandle(Module.Types.getTypeList(Record.Data0,
                                               Record.Data1)[procInt(Args[1])]);
    }
    if (Suffix == "function_return_type" || Suffix == "function_param_type") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      const semir::Type &Record =
          Type ? Module.Types.get(*Type) : semir::Type();
      if (!Type || Record.Kind != semir::TypeKind::Function) {
        reportBuilderError(Location,
                           {"meta reflection expects a function type"});
        return Result;
      }
      if (Suffix == "function_return_type")
        return toHandle(semir::TypeId(Record.Data0));
      if (Args.size() < 2 || procInt(Args[1]) >= Record.Data2) {
        reportBuilderError(
            Location, {"function_param_type expects a valid parameter index"});
        return Result;
      }
      return toHandle(Module.Types.getTypeList(Record.Data1,
                                               Record.Data2)[procInt(Args[1])]);
    }
    if (Suffix == "type_kind") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type) {
        reportBuilderError(Location, {"meta reflection expects a type handle"});
        return Result;
      }
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer =
          llvm::APInt(64, static_cast<uint32_t>(Module.Types.get(*Type).Kind));
      return Result;
    }
    if (Suffix == "require_true" || Suffix == "require_false") {
      if (Args.empty() || Args[0].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(Location,
                           {"meta require expects an integer condition"});
        return Result;
      }
      bool Expected = Suffix == "require_true";
      if ((procInt(Args[0]) != 0) != Expected)
        reportBuilderError(Location, {"meta requirement failed"});
      return Result;
    }
    if (Suffix == "require_field_count" || Suffix == "require_array_length" ||
        Suffix == "require_param_count") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(
            Location, {"meta reflection check expects a type and an integer"});
        return Result;
      }
      const semir::Type &Record = Module.Types.get(*Type);
      uint64_t Actual = 0;
      if (Suffix == "require_field_count")
        Actual = Record.Kind == semir::TypeKind::Struct ? Record.Data1 : 0;
      else if (Suffix == "require_array_length")
        Actual = Record.Kind == semir::TypeKind::Array ? Record.Data1 : 0;
      else
        Actual = Record.Kind == semir::TypeKind::Function ? Record.Data2 : 0;
      if (Actual != procInt(Args[1]))
        reportBuilderError(Location,
                           {"meta reflection check failed: expected " +
                            std::to_string(procInt(Args[1])) + ", got " +
                            std::to_string(Actual)});
      return Result;
    }
    if (Suffix == "require_type_size" || Suffix == "require_type_align") {
      std::optional<semir::TypeId> Type = TypeArgument(0);
      if (!Type || Args.size() < 2 ||
          Args[1].ValueKind != ProcValue::Kind::Integer) {
        reportBuilderError(
            Location, {"meta reflection check expects a type and an integer"});
        return Result;
      }
      uint64_t Actual = Suffix == "require_type_size" ? getTypeSize(*Type)
                                                      : getTypeAlign(*Type);
      if (Actual != procInt(Args[1])) {
        reportBuilderError(Location,
                           {"meta reflection check failed: expected " +
                            std::to_string(procInt(Args[1])) + ", got " +
                            std::to_string(Actual)});
      }
      return Result;
    }
    if (Suffix == "error" || Suffix == "warning") {
      std::string Message =
          Args.empty() ? "compile-time diagnostic" : Args[0].Text;
      if (Suffix == "error")
        error(DiagnosticID::err_meta_diagnostic, Location, {Message});
      else
        Diagnostics.report(DiagnosticID::warn_meta_diagnostic,
                           this->syntax().Tokens.getLocation(Location),
                           {Message});
      return Result;
    }
    RewrittenCallee = ("@pllvm." + Suffix).str();
    Callee = RewrittenCallee;
  }

  auto Require = [&](size_t Count) { return Args.size() >= Count; };
  if (Callee == "@pllvm.current_module") {
    Result.ValueKind = ProcValue::Kind::Module;
    return Result;
  }
  if (Callee == "@pllvm.error") {
    std::string Message = Args.empty() ? "compile-time error" : Args[0].Text;
    error(DiagnosticID::err_meta_diagnostic, Location, {Message});
    return Result;
  }
  if (Callee == "@pllvm.last_error") {
    Result.ValueKind = ProcValue::Kind::String;
    Result.Text = ProcLastError;
    return Result;
  }
  if (Callee == "@pllvm.clear_error") {
    ProcLastError.clear();
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, 1);
    return Result;
  }
  if (Callee == "@pllvm.is_valid") {
    bool Valid = !Args.empty() && IsValidValue(Args[0]);
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Valid ? 1 : 0);
    return Result;
  }
  if (Callee == "@pllvm.verify_module") {
    llvm::LLVMContext Context;
    LoweringOptions LoweringOpts;
    LoweringOpts.TargetTriple = Options.TargetTriple;
    if (LoweringOpts.TargetTriple.empty())
      LoweringOpts.TargetTriple = llvm::sys::getDefaultTargetTriple();
    LoweringOpts.DataLayout = Options.DataLayout;
    LoweringOpts.ModuleName = Module.ModulePath;
    auto Lowered = lowerToLLVM(Module, Context, LoweringOpts);
    Result.ValueKind = ProcValue::Kind::Integer;
    if (!Lowered) {
      std::string Message = llvm::toString(Lowered.takeError());
      reportBuilderError(Location, {"verify_module: " + Message});
      Result.Integer = llvm::APInt(64, 0);
    } else {
      Result.Integer = llvm::APInt(64, 1);
    }
    return Result;
  }
  if (Callee == "@pllvm.current_block") {
    if (!ActiveProcBlock.isValid()) {
      reportBuilderError(
          Location, {"current_block is only available inside a function body"});
      return Result;
    }
    Result.ValueKind = ProcValue::Kind::Block;
    Result.ID = ActiveProcBlock.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.current_function") {
    if (!ActiveProcBlock.isValid()) {
      reportBuilderError(
          Location,
          {"current_function is only available inside a function body"});
      return Result;
    }
    Result.ValueKind = ProcValue::Kind::Function;
    Result.ID = Module.Blocks.get(ActiveProcBlock).Parent.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.function_type") {
    if (!Require(2)) {
      reportBuilderError(
          Location, {"function_type expects a result type and parameter list"});
      return Result;
    }
    semir::TypeId ReturnType(Args[0].ID);
    llvm::SmallVector<semir::TypeId, 0> Params;
    if (Args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[1].Elements)
        Params.push_back(semir::TypeId(static_cast<uint32_t>(Id)));
    bool VarArg = Args.size() > 2 && procInt(Args[2]) != 0;
    semir::TypeId FunctionType =
        Module.Types.addFunction(ReturnType, Params, VarArg);
    validateTypePosition(ReturnType, TypePosition::Return, Location);
    for (semir::TypeId Param : Params)
      validateTypePosition(Param, TypePosition::Parameter, Location);
    return toHandle(FunctionType);
  }
  if (Callee == "@pllvm.function") {
    if (!Require(3)) {
      reportBuilderError(
          Location, {"function expects a module, symbol, and function type"});
      return Result;
    }
    semir::TypeId FunctionType(Args[2].ID);
    std::string Name = Args[1].Text;
    if (FunctionNames.count(Name)) {
      reportBuilderError(Location, {"redefinition of '" + Name + "'"});
      return Result;
    }
    semir::Function Function;
    Function.Name = Module.Names.add(Name);
    Function.Type = FunctionType;
    Function.IsExternal = false;
    if (Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Integer)
      Function.Link = static_cast<semir::Linkage>(procInt(Args[3]));
    if (Args.size() > 4 && Args[4].ValueKind == ProcValue::Kind::Integer)
      Function.AddressSpace = static_cast<uint32_t>(procInt(Args[4]));
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    FunctionNames[Name] = Id;
    Result.ValueKind = ProcValue::Kind::Function;
    Result.ID = Id.getRawEncoding();
    return Result;
  }
  auto DebugArg = [&](size_t Index) -> semir::DebugMetadataId {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::DebugMetadata)
      return {};
    return semir::DebugMetadataId(Args[Index].ID);
  };
  auto DebugString = [&](size_t Index) -> llvm::StringRef {
    return Args.size() > Index ? llvm::StringRef(Args[Index].Text)
                               : llvm::StringRef();
  };
  auto DebugInteger = [&](size_t Index) -> uint32_t {
    return Args.size() > Index ? static_cast<uint32_t>(procInt(Args[Index]))
                               : 0;
  };
  if (Callee == "@pllvm.di_file") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::File;
    Node.Name = Module.Names.add(DebugString(0));
    Node.Directory = Module.Names.add(DebugString(1));
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_compile_unit") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::CompileUnit;
    Node.File = DebugArg(0);
    Node.Producer = Module.Names.add(DebugString(1));
    Node.Language = DebugInteger(2);
    Node.IsOptimized = DebugInteger(3) != 0;
    Node.Flags = Module.Names.add(DebugString(4));
    Node.RuntimeVersion = DebugInteger(5);
    Node.EmissionKind = DebugInteger(6);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_basic_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::BasicType;
    Node.Name = Module.Names.add(DebugString(0));
    Node.SizeInBits = DebugInteger(1);
    Node.Encoding = DebugInteger(2);
    Node.FlagsBits = DebugInteger(3);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_subroutine_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::SubroutineType;
    Node.FlagsBits = DebugInteger(1);
    if (!Args.empty())
      for (uint64_t Element : Args[0].Elements)
        Node.Elements.push_back(
            semir::DebugMetadataId(static_cast<uint32_t>(Element)));
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_composite_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::CompositeType;
    Node.Tag = DebugInteger(0);
    Node.Scope = DebugArg(1);
    Node.Name = Module.Names.add(DebugString(2));
    Node.File = DebugArg(3);
    Node.Line = DebugInteger(4);
    Node.SizeInBits = DebugInteger(5);
    Node.AlignInBits = DebugInteger(6);
    Node.FlagsBits = DebugInteger(7);
    if (Args.size() > 8)
      for (uint64_t Element : Args[8].Elements)
        Node.Elements.push_back(
            semir::DebugMetadataId(static_cast<uint32_t>(Element)));
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_member_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::MemberType;
    Node.Scope = DebugArg(0);
    Node.Name = Module.Names.add(DebugString(1));
    Node.File = DebugArg(2);
    Node.Line = DebugInteger(3);
    Node.SizeInBits = DebugInteger(4);
    Node.AlignInBits = DebugInteger(5);
    Node.OffsetInBits = DebugInteger(6);
    Node.FlagsBits = DebugInteger(7);
    Node.Type = DebugArg(8);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_derived_type") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::DerivedType;
    Node.Tag = DebugInteger(0);
    Node.Base = DebugArg(1);
    Node.Name = Module.Names.add(DebugString(2));
    Node.File = DebugArg(3);
    Node.Line = DebugInteger(4);
    Node.SizeInBits = DebugInteger(5);
    Node.AlignInBits = DebugInteger(6);
    Node.FlagsBits = DebugInteger(7);
    Node.Scope = DebugArg(8);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_subprogram") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::Subprogram;
    Node.Scope = DebugArg(0);
    Node.Name = Module.Names.add(DebugString(1));
    Node.LinkageName = Module.Names.add(DebugString(2));
    Node.File = DebugArg(3);
    Node.Line = DebugInteger(4);
    Node.Type = DebugArg(5);
    Node.FlagsBits = DebugInteger(7);
    Node.SubprogramFlags = DebugInteger(8);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_location") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::Location;
    Node.Line = DebugInteger(0);
    Node.Column = DebugInteger(1);
    Node.Scope = DebugArg(2);
    Node.InlinedAt = DebugArg(3);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_lexical_block") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::LexicalBlock;
    Node.Scope = DebugArg(0);
    Node.File = DebugArg(1);
    Node.Line = DebugInteger(2);
    Node.Column = DebugInteger(3);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.di_local_variable") {
    semir::DebugMetadata Node;
    Node.Kind = semir::DebugMetadataKind::LocalVariable;
    Node.Scope = DebugArg(0);
    Node.Name = Module.Names.add(DebugString(1));
    Node.File = DebugArg(2);
    Node.Line = DebugInteger(3);
    Node.Type = DebugArg(4);
    Node.ArgNumber = DebugInteger(5);
    Node.FlagsBits = DebugInteger(6);
    Result.ValueKind = ProcValue::Kind::DebugMetadata;
    Result.ID = Module.DebugMetadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.attach_subprogram") {
    if (Args.size() < 2 || Args[0].ValueKind != ProcValue::Kind::Function)
      return Result;
    Module.Functions[Args[0].ID].DebugSubprogram = DebugArg(1);
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.attach_debug_location") {
    if (Args.size() < 2 || Args[1].ValueKind != ProcValue::Kind::DebugMetadata)
      return Result;
    if (Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction)
        Module.Insts.getExtra(semir::InstId(Value.Data)).DebugLocation =
            Args[1].ID;
    }
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.finalize_debug_info") {
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.alias" || Callee == "@pllvm.ifunc") {
    size_t Base = Args.size() >= 4 ? 1 : 0;
    if (Args.size() < Base + 3 ||
        Args[Base].ValueKind != ProcValue::Kind::Symbol ||
        Args[Base + 1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(Location, {"alias expects a name, type, and target"});
      return Result;
    }
    std::string Name = Args[Base].Text;
    semir::TypeId Type =
        semir::TypeId(static_cast<uint32_t>(Args[Base + 1].ID));
    semir::ConstantId Aliasee;
    const ProcValue &Target = Args[Base + 2];
    if (Target.ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(Target.ID)));
      if (Value.Kind == semir::ValueKind::Constant)
        Aliasee = semir::ConstantId(Value.Data);
    } else if (Target.ValueKind == ProcValue::Kind::Global &&
               Target.ID < Module.Globals.size()) {
      Aliasee = Module.Constants.addGlobal(Type, semir::GlobalId(Target.ID));
    } else if (Target.ValueKind == ProcValue::Kind::Function &&
               Target.ID < Module.Functions.size()) {
      Aliasee =
          Module.Constants.addFunction(Type, semir::FunctionId(Target.ID));
    } else {
      auto Function = FunctionNames.find(Target.Text);
      auto Global = GlobalNames.find(Target.Text);
      if (Function != FunctionNames.end())
        Aliasee = Module.Constants.addFunction(Type, Function->second);
      else if (Global != GlobalNames.end())
        Aliasee = Module.Constants.addGlobal(Type, Global->second);
    }
    if (!Aliasee.isValid()) {
      error(DiagnosticID::err_unknown_symbol, Location, {Target.Text});
      return Result;
    }
    semir::Alias Alias;
    Alias.Name = Module.Names.add(Name);
    Alias.Type = Type;
    Alias.Aliasee = Module.Values.add(semir::ValueKind::Constant, Type,
                                      Aliasee.getRawEncoding());
    Alias.IsIFunc = Callee == "@pllvm.ifunc";
    Module.Aliases.push_back(Alias);
    Result.ValueKind = ProcValue::Kind::Alias;
    Result.ID = Module.Aliases.size() - 1;
    return Result;
  }
  if (Callee == "@pllvm.metadata_string" || Callee == "@pllvm.metadata_int" ||
      Callee == "@pllvm.metadata_node") {
    semir::Metadata Node;
    if (Callee == "@pllvm.metadata_string") {
      Node.Kind = semir::MetadataKind::String;
      Node.Name = Module.Names.add(Args.empty() ? "" : Args[0].Text);
    } else if (Callee == "@pllvm.metadata_int") {
      Node.Kind = semir::MetadataKind::Integer;
      Node.Data0 = 32;
      uint64_t Value = Args.empty() ? 0 : procInt(Args[0]);
      Node.IntValue = llvm::APInt(64, Value).zextOrTrunc(32);
    } else {
      Node.Kind = semir::MetadataKind::Node;
      if (!Args.empty())
        for (uint64_t Id : Args[0].Elements)
          Node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(Id)));
    }
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.attach_metadata") {
    if (!Require(3) || Args[1].ValueKind != ProcValue::Kind::String ||
        Args[2].ValueKind != ProcValue::Kind::Metadata)
      return Result;
    semir::MetadataId Metadata(Args[2].ID);
    if (!isMetadataNodeKind(Module.Metadata.get(Metadata).Kind)) {
      reportBuilderError(Location,
                         {"metadata attachment expects a metadata node"});
      return Result;
    }
    std::string Kind = Args[1].Text;
    if (!Kind.empty() && Kind.front() == '!')
      Kind.erase(0, 1);
    if (Kind.empty()) {
      reportBuilderError(Location,
                         {"metadata attachment kind must not be empty"});
      return Result;
    }
    if (Args[0].ValueKind == ProcValue::Kind::Function) {
      Module.Functions[Args[0].ID].MetadataAttachments.push_back(
          {Metadata, Module.Names.add(Kind)});
    } else if (Args[0].ValueKind == ProcValue::Kind::Global) {
      Module.Globals[Args[0].ID].MetadataAttachments.push_back(
          {Metadata, Module.Names.add(Kind)});
    } else if (Args[0].ValueKind == ProcValue::Kind::Alias) {
      if (Args[0].ID < Module.Aliases.size())
        Module.Aliases[Args[0].ID].MetadataAttachments.push_back(
            {Metadata, Module.Names.add(Kind)});
    } else if (Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind != semir::ValueKind::Instruction) {
        reportBuilderError(Location,
                           {"metadata attachment expects an instruction"});
        return Result;
      }
      Module.Insts.addMetadataAttachment(semir::InstId(Value.Data),
                                         {Metadata, Module.Names.add(Kind)});
    }
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.integer_type") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Integer)
      return Result;
    return toHandle(
        Module.Types.addInteger(static_cast<unsigned>(procInt(Args[0]))));
  }
  if (Callee == "@pllvm.float_type") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Integer)
      return Result;
    return toHandle(
        Module.Types.addFloat(static_cast<semir::FloatKind>(procInt(Args[0]))));
  }
  if (Callee == "@pllvm.pointer_type") {
    unsigned AddressSpace = Args.empty() ? 0 : procInt(Args[0]);
    return toHandle(Module.Types.addPointer(AddressSpace));
  }
  if (Callee == "@pllvm.array_type") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Type ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    semir::TypeId Element(Args[0].ID);
    validateTypePosition(Element, TypePosition::ArrayElement, Location);
    return toHandle(Module.Types.addArray(Element, procInt(Args[1])));
  }
  if (Callee == "@pllvm.vector_type") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Type ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    bool Scalable = Args.size() > 2 && procInt(Args[2]) != 0;
    semir::TypeId Element(Args[0].ID);
    validateTypePosition(Element, TypePosition::VectorElement, Location);
    return toHandle(
        Module.Types.addVector(Element, procInt(Args[1]), Scalable));
  }
  if (Callee == "@pllvm.struct_type") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::List ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      validateTypePosition(Field, TypePosition::StructField, Location);
      Fields.push_back(Field);
    }
    return toHandle(
        Module.Types.addStruct(Fields, procInt(Args[1]) != 0, semir::NameId()));
  }
  if (Callee == "@pllvm.global") {
    if (!Require(3) || Args[1].ValueKind != ProcValue::Kind::Symbol ||
        Args[2].ValueKind != ProcValue::Kind::Type)
      return Result;
    std::string Name = Args[1].Text;
    if (GlobalNames.count(Name)) {
      reportBuilderError(Location, {"redefinition of '" + Name + "'"});
      return Result;
    }
    semir::Global Global;
    Global.Name = Module.Names.add(Name);
    Global.Type = semir::TypeId(Args[2].ID);
    Global.Link = semir::Linkage::External;
    if (Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Integer)
      Global.Link = static_cast<semir::Linkage>(procInt(Args[3]));
    if (Args.size() > 4 && Args[4].ValueKind == ProcValue::Kind::Integer)
      Global.AddressSpace = static_cast<uint32_t>(procInt(Args[4]));
    Global.IsConstant = Args.size() > 5 && procInt(Args[5]) != 0;
    if (Args.size() > 6 && Args[6].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Initializer =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(Args[6].ID)));
      if (Initializer.Kind == semir::ValueKind::Constant)
        Global.Init = semir::ConstantId(Initializer.Data);
    }
    if (Args.size() > 7 && procInt(Args[7]) != 0) {
      Global.IsDeclaration = true;
      Global.Init = semir::ConstantId();
    }
    if (!Global.Init.isValid())
      Global.Init =
          Module.Constants.addSimple(semir::ConstantKind::Zero, Global.Type);
    semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
    Module.Globals.push_back(Global);
    GlobalNames[Name] = Id;
    Result.ValueKind = ProcValue::Kind::Global;
    Result.ID = Id.getRawEncoding();
    return Result;
  }
  auto PropertyHandle = [&](size_t Index, ProcValue::Kind Kind) -> bool {
    return Args.size() > Index && Args[Index].ValueKind == Kind;
  };
  if (Callee == "@pllvm.set_function_linkage" ||
      Callee == "@pllvm.set_function_visibility" ||
      Callee == "@pllvm.set_function_calling_conv" ||
      Callee == "@pllvm.set_function_dso_local" ||
      Callee == "@pllvm.set_function_unnamed_addr") {
    if (!PropertyHandle(0, ProcValue::Kind::Function) ||
        !PropertyHandle(1, ProcValue::Kind::Integer)) {
      reportBuilderError(Location, {});
      return Result;
    }
    semir::Function &Function = Module.Functions[Args[0].ID];
    uint32_t Value = static_cast<uint32_t>(procInt(Args[1]));
    auto InvalidEnum = [&](uint32_t Limit) {
      if (Value <= Limit)
        return false;
      reportBuilderError(Location, {"enum value out of range"});
      return true;
    };
    if (Callee == "@pllvm.set_function_linkage" && InvalidEnum(10))
      return Result;
    if (Callee == "@pllvm.set_function_visibility" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_function_dso_local" && InvalidEnum(1))
      return Result;
    if (Callee == "@pllvm.set_function_unnamed_addr" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_function_linkage")
      Function.Link = static_cast<semir::Linkage>(Value);
    else if (Callee == "@pllvm.set_function_visibility")
      Function.Vis = static_cast<semir::Visibility>(Value);
    else if (Callee == "@pllvm.set_function_calling_conv")
      Function.CC = static_cast<semir::CallingConv>(Value);
    else if (Callee == "@pllvm.set_function_dso_local")
      Function.DsoLocal = Value != 0;
    else
      Function.UnnamedAddr = static_cast<uint8_t>(Value);
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  if (Callee == "@pllvm.set_global_linkage" ||
      Callee == "@pllvm.set_global_visibility" ||
      Callee == "@pllvm.set_global_thread_local" ||
      Callee == "@pllvm.set_global_dso_local" ||
      Callee == "@pllvm.set_global_unnamed_addr" ||
      Callee == "@pllvm.set_global_alignment") {
    if (!PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {});
      return Result;
    }
    semir::Global &Global = Module.Globals[Args[0].ID];
    uint32_t Value =
        Args.size() > 1 ? static_cast<uint32_t>(procInt(Args[1])) : 0;
    auto InvalidEnum = [&](uint32_t Limit) {
      if (Value <= Limit)
        return false;
      reportBuilderError(Location, {"enum value out of range"});
      return true;
    };
    if (Callee == "@pllvm.set_global_linkage" && InvalidEnum(10))
      return Result;
    if (Callee == "@pllvm.set_global_visibility" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_global_dso_local" && InvalidEnum(1))
      return Result;
    if (Callee == "@pllvm.set_global_unnamed_addr" && InvalidEnum(2))
      return Result;
    if (Callee == "@pllvm.set_global_linkage")
      Global.Link = static_cast<semir::Linkage>(Value);
    else if (Callee == "@pllvm.set_global_visibility")
      Global.Vis = static_cast<semir::Visibility>(Value);
    else if (Callee == "@pllvm.set_global_thread_local") {
      Global.IsThreadLocal = Value != 0;
      Global.TLS =
          static_cast<semir::TLSModel>(Args.size() > 2 ? procInt(Args[2]) : 0);
    } else if (Callee == "@pllvm.set_global_dso_local")
      Global.DsoLocal = Value != 0;
    else if (Callee == "@pllvm.set_global_unnamed_addr")
      Global.UnnamedAddr = static_cast<uint8_t>(Value);
    else if (isValidAlignment(Value))
      Global.Alignment = Value;
    else
      error(DiagnosticID::err_invalid_attribute, Location,
            {"alignment must be a non-zero power of two"});
    Result.ValueKind = ProcValue::Kind::Invalid;
    return Result;
  }
  auto SymbolText = [&](size_t Index) -> llvm::StringRef {
    if (Args.size() <= Index)
      return llvm::StringRef();
    return Args[Index].Text;
  };
  auto ConstantValue = [&](size_t Index) -> semir::ConstantId {
    if (Args.size() <= Index || Args[Index].ValueKind != ProcValue::Kind::Value)
      return {};
    const semir::Value &Value = Module.Values.get(
        semir::ValueId(static_cast<uint32_t>(Args[Index].ID)));
    if (Value.Kind != semir::ValueKind::Constant)
      return {};
    return semir::ConstantId(Value.Data);
  };
  if (Callee == "@pllvm.set_function_partition") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      Module.Functions[Args[0].ID].Partition = Module.Names.add(SymbolText(1));
    }
    return Result;
  }
  if (Callee == "@pllvm.set_function_dll_storage") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].DLLStorage =
          static_cast<semir::DLLStorageClass>(procInt(Args[1]));
    return Result;
  }
  if (Callee == "@pllvm.set_function_personality") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].Personality =
          Module.Names.add(SymbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_function_gc") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[Args[0].ID].GC = Module.Names.add(SymbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_function_prefix_data" ||
      Callee == "@pllvm.set_function_prologue_data") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      semir::ConstantId Constant = ConstantValue(1);
      if (Constant.isValid()) {
        if (Callee == "@pllvm.set_function_prefix_data")
          Module.Functions[Args[0].ID].PrefixData = Constant;
        else
          Module.Functions[Args[0].ID].PrologueData = Constant;
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.set_function_alignment" ||
      Callee == "@pllvm.set_function_preferred_alignment") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function))
      (void)procInt(Args[1]);
    return Result;
  }
  if (Callee == "@pllvm.set_function_target_cpu" ||
      Callee == "@pllvm.set_function_target_features" ||
      Callee == "@pllvm.set_function_tune_cpu") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Function)) {
      semir::Function &Function = Module.Functions[Args[0].ID];
      semir::NameId Name = Module.Names.add(SymbolText(1));
      if (Callee == "@pllvm.set_function_target_cpu")
        Function.TargetCpu = Name;
      else if (Callee == "@pllvm.set_function_target_features")
        Function.TargetFeatures = Name;
      else
        Function.TuneCpu = Name;
    }
    return Result;
  }
  if (Callee == "@pllvm.set_global_partition") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Global))
      Module.Globals[Args[0].ID].Partition = Module.Names.add(SymbolText(1));
    return Result;
  }
  if (Callee == "@pllvm.set_global_dll_storage") {
    if (Require(2) && PropertyHandle(0, ProcValue::Kind::Global))
      Module.Globals[Args[0].ID].DLLStorage =
          static_cast<semir::DLLStorageClass>(procInt(Args[1]));
    return Result;
  }
  if (Callee == "@pllvm.set_function_section" ||
      Callee == "@pllvm.set_function_comdat") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Function)) {
      reportBuilderError(Location,
                         {"function property expects a function handle"});
      return Result;
    }
    semir::NameId Value = Module.Names.add(SymbolText(1));
    if (Callee == "@pllvm.set_function_section")
      Module.Functions[Args[0].ID].Section = Value;
    else
      Module.Functions[Args[0].ID].Comdat = Value;
    return Result;
  }
  if (Callee == "@pllvm.set_global_section" ||
      Callee == "@pllvm.set_global_comdat") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    semir::NameId Value = Module.Names.add(SymbolText(1));
    if (Callee == "@pllvm.set_global_section")
      Module.Globals[Args[0].ID].Section = Value;
    else
      Module.Globals[Args[0].ID].Comdat = Value;
    return Result;
  }
  if (Callee == "@pllvm.set_global_externally_initialized") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    Module.Globals[Args[0].ID].ExternallyInitialized = procInt(Args[1]) != 0;
    return Result;
  }
  if (Callee == "@pllvm.set_global_initializer") {
    if (!Require(2) || !PropertyHandle(0, ProcValue::Kind::Global)) {
      reportBuilderError(Location, {"global property expects a global handle"});
      return Result;
    }
    semir::ConstantId Initializer = ConstantValue(1);
    if (!Initializer.isValid()) {
      reportBuilderError(Location,
                         {"global initializer expects a constant operand"});
      return Result;
    }
    Module.Globals[Args[0].ID].Init = Initializer;
    return Result;
  }
  if (Callee == "@pllvm.set_alias_linkage" ||
      Callee == "@pllvm.set_alias_visibility" ||
      Callee == "@pllvm.set_alias_dso_local" ||
      Callee == "@pllvm.set_alias_unnamed_addr" ||
      Callee == "@pllvm.set_alias_partition" ||
      Callee == "@pllvm.set_alias_thread_local") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Alias ||
        Args[0].ID >= Module.Aliases.size()) {
      reportBuilderError(Location, {"alias property expects an alias handle"});
      return Result;
    }
    semir::Alias &Alias = Module.Aliases[Args[0].ID];
    if (Callee == "@pllvm.set_alias_linkage")
      Alias.Link = static_cast<semir::Linkage>(procInt(Args[1]));
    else if (Callee == "@pllvm.set_alias_visibility")
      Alias.Vis = static_cast<semir::Visibility>(procInt(Args[1]));
    else if (Callee == "@pllvm.set_alias_dso_local")
      Alias.DsoLocal = procInt(Args[1]) != 0;
    else if (Callee == "@pllvm.set_alias_unnamed_addr")
      Alias.UnnamedAddr = static_cast<uint8_t>(procInt(Args[1]));
    else if (Callee == "@pllvm.set_alias_partition")
      Alias.Partition = Module.Names.add(SymbolText(1));
    else if (Callee == "@pllvm.set_alias_thread_local") {
      Alias.IsThreadLocal = procInt(Args[1]) != 0;
      if (Alias.IsThreadLocal && Args.size() > 2)
        Alias.TLS = static_cast<semir::TLSModel>(procInt(Args[2]));
    }
    return Result;
  }
  auto AddAttribute = [&](semir::Attribute Attribute) -> ProcValue {
    Module.Attributes.add(Attribute);
    ProcValue Value;
    Value.ValueKind = ProcValue::Kind::Attribute;
    Value.ID = Module.Attributes.size() - 1;
    return Value;
  };
  if (Callee.starts_with("@pllvm.attribute_")) {
    semir::Attribute Attribute;
    if (Callee == "@pllvm.attribute_enum") {
      Attribute.Kind = semir::AttributeKind::Enum;
      Attribute.Name = Module.Names.add(SymbolText(0));
    } else if (Callee == "@pllvm.attribute_string") {
      Attribute.Kind = semir::AttributeKind::String;
      Attribute.Name = Module.Names.add(SymbolText(0));
      Attribute.Text = Module.Names.add(SymbolText(1));
    } else if (Callee == "@pllvm.attribute_int") {
      Attribute.Name = Module.Names.add(SymbolText(0));
      uint64_t Number = Args.size() > 1 ? procInt(Args[1]) : 0;
      llvm::StringRef Name = SymbolText(0);
      if (Name == "align" || Name == "stackalign") {
        if (!isValidAlignment(Number)) {
          error(DiagnosticID::err_invalid_attribute, Location,
                {"alignment must be a non-zero power of two"});
          return Result;
        }
        Attribute.Kind = Name == "align" ? semir::AttributeKind::Alignment
                                         : semir::AttributeKind::StackAlignment;
        Attribute.Value = Number;
      } else if (Name == "dereferenceable") {
        Attribute.Kind = semir::AttributeKind::Dereferenceable;
        Attribute.Value = Number;
      } else if (Name == "dereferenceable_or_null") {
        Attribute.Kind = semir::AttributeKind::DereferenceableOrNull;
        Attribute.Value = Number;
      } else if (Name == "allocsize") {
        Attribute.Kind = semir::AttributeKind::AllocSize;
        Attribute.Value = Number;
      } else if (Name == "nofpclass") {
        Attribute.Kind = semir::AttributeKind::NoFPClass;
        Attribute.Data0 = static_cast<uint32_t>(Number);
      } else if (Name == "uwtable") {
        Attribute.Kind = semir::AttributeKind::UWTable;
        // Bare "uwtable" is the async form in LLVM 24; sync carries an
        // explicit value.
        Attribute.Value = Args.size() > 1 ? Number : 2;
      } else if (Name == "memory") {
        Attribute.Kind = semir::AttributeKind::Memory;
        Attribute.Data0 = static_cast<uint32_t>(Number);
      } else {
        Attribute.Kind = semir::AttributeKind::Integer;
        Attribute.Value = Number;
      }
    } else if (Callee == "@pllvm.attribute_type") {
      Attribute.Kind = semir::AttributeKind::Type;
      Attribute.Name = Module.Names.add(SymbolText(0));
      if (Args.size() > 1 && Args[1].ValueKind == ProcValue::Kind::Type)
        Attribute.Type = semir::TypeId(static_cast<uint32_t>(Args[1].ID));
      llvm::StringRef Name = SymbolText(0);
      if (Name == "byval")
        Attribute.Kind = semir::AttributeKind::ByVal;
      else if (Name == "byref")
        Attribute.Kind = semir::AttributeKind::ByRef;
      else if (Name == "sret")
        Attribute.Kind = semir::AttributeKind::StructRet;
      else if (Name == "preallocated")
        Attribute.Kind = semir::AttributeKind::Preallocated;
      else if (Name == "inalloca")
        Attribute.Kind = semir::AttributeKind::InAlloca;
      else if (Name == "elementtype")
        Attribute.Kind = semir::AttributeKind::ElementType;
      else if (Name == "initializes")
        Attribute.Kind = semir::AttributeKind::Initializes;
    } else {
      reportBuilderError(Location, {"unknown attribute constructor"});
      return Result;
    }
    Result = AddAttribute(std::move(Attribute));
    return Result;
  }
  if (Callee == "@pllvm.attribute_memory") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Memory;
    Attribute.Data0 =
        static_cast<uint32_t>(Args.empty() ? 0 : procInt(Args[0]));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_captures") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Captures;
    uint32_t Other = Args.empty() ? 0 : static_cast<uint32_t>(procInt(Args[0]));
    uint32_t Ret =
        Args.size() > 1 ? static_cast<uint32_t>(procInt(Args[1])) : 0;
    Attribute.Data0 = (Other << 4) | Ret;
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_allocsize") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::AllocSize;
    if (!Args.empty()) {
      Attribute.Value = procInt(Args[0]);
      if (Args.size() > 1)
        Attribute.Values.push_back(procInt(Args[1]));
    }
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_vscale_range") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::VScaleRange;
    Attribute.Value = Args.empty() ? 0 : procInt(Args[0]);
    if (Args.size() > 1)
      Attribute.Values.push_back(procInt(Args[1]));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_range") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Range;
    Attribute.Type = Module.Types.addInteger(64);
    Attribute.Text = Module.Names.add(
        std::to_string(Args.empty() ? 0 : procInt(Args[0])) + " " +
        std::to_string(Args.size() > 1 ? procInt(Args[1]) : 0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_dead_on_return") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::DeadOnReturn;
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_allockind") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::AllocKind;
    Attribute.Text = Module.Names.add(SymbolText(0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_initializes") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Initializes;
    Attribute.Text = Module.Names.add(SymbolText(0));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.attribute_denormal") {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::DenormalFPEnv;
    Attribute.Name = Module.Names.add(SymbolText(0));
    Attribute.Text = Module.Names.add(SymbolText(1));
    return AddAttribute(std::move(Attribute));
  }
  if (Callee == "@pllvm.add_function_attr" ||
      Callee == "@pllvm.add_return_attr" || Callee == "@pllvm.add_param_attr" ||
      Callee == "@pllvm.add_global_attr") {
    if (!Require(2) ||
        (Args[0].ValueKind != ProcValue::Kind::Function &&
         Args[0].ValueKind != ProcValue::Kind::Global) ||
        Args[1].ValueKind != ProcValue::Kind::Attribute) {
      reportBuilderError(
          Location, {"attribute attachment expects a function or global and an "
                     "attribute"});
      return Result;
    }
    semir::AttributeId Attribute(static_cast<uint32_t>(Args[1].ID));
    if (Callee == "@pllvm.add_function_attr")
      Module.Functions[Args[0].ID].Attributes.push_back(Attribute);
    else if (Callee == "@pllvm.add_return_attr")
      Module.Functions[Args[0].ID].ReturnAttributes.push_back(Attribute);
    else if (Callee == "@pllvm.add_param_attr") {
      if (Args.size() > 2) {
        size_t Parameter = procInt(Args[2]);
        semir::Function &Function = Module.Functions[Args[0].ID];
        if (Parameter >= Function.ParamAttributes.size())
          Function.ParamAttributes.resize(Parameter + 1);
        Function.ParamAttributes[Parameter].push_back(Attribute);
      }
    } else {
      Module.Globals[Args[0].ID].Attributes.push_back(Attribute);
    }
    return Result;
  }
  if (Callee == "@pllvm.add_call_site_attr") {
    if (Require(2) && Args[0].ValueKind == ProcValue::Kind::Value &&
        Args[1].ValueKind == ProcValue::Kind::Attribute) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction)
        Module.Insts.addAttribute(
            semir::InstId(Value.Data),
            semir::AttributeId(static_cast<uint32_t>(Args[1].ID)));
    }
    return Result;
  }
  if (Callee == "@pllvm.add_operand_bundle") {
    if (Require(3) && Args[0].ValueKind == ProcValue::Kind::Value &&
        Args[2].ValueKind == ProcValue::Kind::List) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction) {
        llvm::SmallVector<semir::ValueId, 4> Inputs;
        for (uint64_t Id : Args[2].Elements)
          Inputs.push_back(semir::ValueId(static_cast<uint32_t>(Id)));
        Module.Insts.addOperandBundle(semir::InstId(Value.Data),
                                      Module.Names.add(SymbolText(1)), Inputs);
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.function_attr_count" ||
      Callee == "@pllvm.return_attr_count" ||
      Callee == "@pllvm.param_attr_count" ||
      Callee == "@pllvm.global_attr_count") {
    if (!Require(1))
      return Result;
    llvm::ArrayRef<semir::AttributeId> Attributes;
    if (Callee == "@pllvm.global_attr_count") {
      Attributes = Module.Globals[Args[0].ID].Attributes;
    } else {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Callee == "@pllvm.function_attr_count")
        Attributes = Function.Attributes;
      else if (Callee == "@pllvm.return_attr_count")
        Attributes = Function.ReturnAttributes;
      else if (Args.size() > 1) {
        size_t Parameter = procInt(Args[1]);
        if (Parameter < Function.ParamAttributes.size())
          Attributes = Function.ParamAttributes[Parameter];
      }
    }
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Attributes.size());
    return Result;
  }
  if (Callee == "@pllvm.function_attr" || Callee == "@pllvm.return_attr" ||
      Callee == "@pllvm.param_attr" || Callee == "@pllvm.global_attr") {
    if (!Require(2))
      return Result;
    llvm::ArrayRef<semir::AttributeId> Attributes;
    if (Callee == "@pllvm.global_attr") {
      Attributes = Module.Globals[Args[0].ID].Attributes;
    } else {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Callee == "@pllvm.function_attr")
        Attributes = Function.Attributes;
      else if (Callee == "@pllvm.return_attr")
        Attributes = Function.ReturnAttributes;
      else {
        size_t Parameter = Args.size() > 2 ? procInt(Args[1]) : 0;
        size_t Index = Args.size() > 2 ? procInt(Args[2]) : procInt(Args[1]);
        if (Parameter < Function.ParamAttributes.size() &&
            Index < Function.ParamAttributes[Parameter].size())
          Attributes = Function.ParamAttributes[Parameter];
        if (Index >= Attributes.size())
          return Result;
        Result.ValueKind = ProcValue::Kind::Attribute;
        Result.ID = Attributes[Index].getRawEncoding();
        return Result;
      }
    }
    size_t Index = Args.size() > 1 ? procInt(Args[1]) : 0;
    if (Index < Attributes.size()) {
      Result.ValueKind = ProcValue::Kind::Attribute;
      Result.ID = Attributes[Index].getRawEncoding();
    }
    return Result;
  }
  if (Callee == "@pllvm.constant_apint" ||
      Callee == "@pllvm.constant_float_bits") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Type)
      return Result;
    semir::TypeId Type(static_cast<uint32_t>(Args[0].ID));
    semir::ConstantId Constant;
    if (Callee == "@pllvm.constant_apint") {
      unsigned Bits = 64;
      if (Module.Types.get(Type).Kind == semir::TypeKind::Integer ||
          Module.Types.get(Type).Kind == semir::TypeKind::Byte)
        Bits = Module.Types.get(Type).Data0;
      llvm::StringRef Text = SymbolText(1);
      if (Text.starts_with("0x") || Text.starts_with("0X"))
        Text = Text.drop_front(2);
      Constant = Module.Constants.addInteger(Type, llvm::APInt(Bits, Text, 16));
    } else {
      unsigned Width =
          Args.size() > 2 ? static_cast<unsigned>(procInt(Args[2])) : 64;
      llvm::APInt Bits(Width ? Width : 64, procInt(Args[1]));
      const semir::Type &TypeRecord = Module.Types.get(Type);
      if (TypeRecord.Kind != semir::TypeKind::Float) {
        reportBuilderError(
            Location, {"constant_float_bits requires a floating-point type"});
        return Result;
      }
      llvm::APFloat Value(
          getFloatSemantics(static_cast<semir::FloatKind>(TypeRecord.Data0)),
          Bits);
      Constant = Module.Constants.addFloat(Type, Value);
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Constant, Type,
                                             Constant.getRawEncoding());
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.constant_int" || Callee == "@pllvm.constant_zero" ||
      Callee == "@pllvm.undef" || Callee == "@pllvm.poison") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Type)
      return Result;
    semir::TypeId Type(Args[0].ID);
    semir::ConstantId Constant;
    if (Callee == "@pllvm.constant_int") {
      uint64_t Value = Args.size() > 1 ? procInt(Args[1]) : 0;
      unsigned Bits = Module.Types.get(Type).Kind == semir::TypeKind::Integer
                          ? Module.Types.get(Type).Data0
                          : 64;
      Constant = Module.Constants.addInteger(Type, llvm::APInt(Bits, Value));
    } else if (Callee == "@pllvm.constant_zero") {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
    } else if (Callee == "@pllvm.undef") {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    } else {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Poison, Type);
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Constant, Type,
                                             Constant.getRawEncoding());
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.block") {
    if (!Require(2)) {
      reportBuilderError(Location, {"block expects a function and a name"});
      return Result;
    }
    semir::FunctionId FunctionId(Args[0].ID);
    semir::Function &Function = Module.Functions[FunctionId.getRawEncoding()];
    std::string Name = Args[1].Text;
    semir::BlockId Block =
        Module.Blocks.add(Module.Names.add(Name), FunctionId);
    Function.Blocks.push_back(Block);
    Result.ValueKind = ProcValue::Kind::Block;
    Result.ID = Block.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.param") {
    if (!Require(2)) {
      reportBuilderError(Location, {"param expects a block and a type"});
      return Result;
    }
    semir::BlockId Block(Args[0].ID);
    semir::TypeId Type(Args[1].ID);
    semir::FunctionId FunctionId = Module.Blocks.get(Block).Parent;
    semir::Function &Function = Module.Functions[FunctionId.getRawEncoding()];
    std::string Name = Args.size() > 2 ? Args[2].Text : "";
    semir::ValueId Value =
        Module.Values.add(semir::ValueKind::Argument, Type,
                          static_cast<uint32_t>(Function.Params.size()));
    Function.Params.push_back(Value);
    Function.ParamNames.push_back(Module.Names.add(Name));
    Function.ParamAttributes.emplace_back();
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    NamedValues[Name] = Value;
    resolveDeferredLocal(FunctionId, Name, Value);
    return Result;
  }
  auto BlockArg = [&](size_t Index) -> semir::BlockId {
    return semir::BlockId(static_cast<uint32_t>(Args[Index].ID));
  };
  auto ValueArg = [&](size_t Index) -> semir::ValueId {
    if (Args[Index].ValueKind == ProcValue::Kind::Block)
      return Module.Values.add(semir::ValueKind::BasicBlock, Module.LabelType,
                               static_cast<uint32_t>(Args[Index].ID));
    return semir::ValueId(static_cast<uint32_t>(Args[Index].ID));
  };
  auto MakeInsertionPoint = [&](semir::BlockId Block,
                                size_t Index) -> uint32_t {
    uint32_t Id = static_cast<uint32_t>(InsertionPoints.size());
    InsertionPoints.push_back({Block, Index});
    return Id;
  };
  auto IsInsertPointArg = [&](size_t Index) {
    return Args.size() > Index &&
           Args[Index].ValueKind == ProcValue::Kind::InsertionPoint;
  };
  auto InsertPointArg = [&](size_t Index) -> uint32_t {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::InsertionPoint)
      return ~0u;
    return static_cast<uint32_t>(Args[Index].ID);
  };
  if (Callee == "@pllvm.current_insertion_point") {
    if (CurrentInsertionPoint == ~0u) {
      reportBuilderError(Location, {"current_insertion_point is not set"});
      return Result;
    }
    Result.ValueKind = ProcValue::Kind::InsertionPoint;
    Result.ID = CurrentInsertionPoint;
    return Result;
  }
  if (Callee == "@pllvm.insertion_point_at_end") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(Location, {"insertion_point_at_end expects a block"});
      return Result;
    }
    semir::BlockId Block = BlockArg(0);
    Result.ValueKind = ProcValue::Kind::InsertionPoint;
    Result.ID =
        MakeInsertionPoint(Block, Module.Blocks.get(Block).Insts.size());
    return Result;
  }
  if (Callee == "@pllvm.insertion_point_before") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location, {"insertion_point_before expects an instruction result"});
      return Result;
    }
    semir::ValueId Value = ValueArg(0);
    const semir::Value &Record = Module.Values.get(Value);
    if (Record.Kind != semir::ValueKind::Instruction) {
      reportBuilderError(
          Location, {"insertion_point_before expects an instruction result"});
      return Result;
    }
    semir::InstId Inst(Record.Data);
    for (size_t I = 0; I != Module.Blocks.size(); ++I) {
      semir::BlockId Block(static_cast<uint32_t>(I));
      const semir::Block &Record = Module.Blocks.get(Block);
      for (size_t J = 0; J != Record.Insts.size(); ++J) {
        if (Record.Insts[J] != Inst)
          continue;
        Result.ValueKind = ProcValue::Kind::InsertionPoint;
        Result.ID = MakeInsertionPoint(Block, J);
        return Result;
      }
    }
    reportBuilderError(
        Location,
        {"insertion_point_before requires an instruction in a block"});
    return Result;
  }
  if (Callee == "@pllvm.set_insertion_point") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::InsertionPoint) {
      reportBuilderError(Location,
                         {"set_insertion_point expects an insertion point"});
      return Result;
    }
    CurrentInsertionPoint = static_cast<uint32_t>(Args[0].ID);
    return Result;
  }
  if (Callee == "@pllvm.split_block") {
    if (CurrentInsertionPoint == ~0u) {
      reportBuilderError(Location,
                         {"split_block requires a current insertion point"});
      return Result;
    }
    InsertionPoint &Point =
        InsertionPoints[static_cast<size_t>(CurrentInsertionPoint)];
    semir::FunctionId Parent = Module.Blocks.get(Point.Block).Parent;
    std::string Name = "macro.split." + std::to_string(Module.Blocks.size());
    semir::BlockId Continuation =
        Module.Blocks.add(Module.Names.add(Name), Parent);
    Module.Functions[Parent.getRawEncoding()].Blocks.push_back(Continuation);
    size_t Index =
        std::min(Point.Index, Module.Blocks.get(Point.Block).Insts.size());
    auto &Original = Module.Blocks.get(Point.Block);
    auto &Moved = Module.Blocks.get(Continuation);
    Moved.Insts.append(Original.Insts.begin() + Index, Original.Insts.end());
    Original.Insts.resize(Index);
    if (CurrentInsertionPoint == ActiveProcInsertionPoint)
      ActiveSplitContinuation = Continuation;
    Result.ValueKind = ProcValue::Kind::Block;
    Result.ID = Continuation.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.set_name") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Value ||
        (Args[1].ValueKind != ProcValue::Kind::String &&
         Args[1].ValueKind != ProcValue::Kind::Symbol)) {
      reportBuilderError(Location,
                         {"set_name expects an instruction result and a name"});
      return Result;
    }
    semir::ValueId Value = ValueArg(0);
    const semir::Value &Record = Module.Values.get(Value);
    if (Record.Kind != semir::ValueKind::Instruction) {
      reportBuilderError(Location, {"set_name expects an instruction result"});
      return Result;
    }
    std::string Name = Args[1].Text;
    if (!Name.empty() && Name.front() == '@')
      Name.erase(Name.begin());
    semir::InstId Inst(Record.Data);
    Module.InstNames.resize(Module.Insts.size());
    Module.InstNames[Inst.getRawEncoding()] = Module.Names.add(Name);
    NamedValues[Name] = Value;
    for (size_t I = 0; I != Module.Blocks.size(); ++I) {
      semir::BlockId Block(static_cast<uint32_t>(I));
      const semir::Block &BlockRecord = Module.Blocks.get(Block);
      if (llvm::find(BlockRecord.Insts, Inst) == BlockRecord.Insts.end())
        continue;
      resolveDeferredLocal(BlockRecord.Parent, Name, Value);
      break;
    }
    return Result;
  }
  auto TypeArg = [&](size_t Index) -> semir::TypeId {
    return semir::TypeId(static_cast<uint32_t>(Args[Index].ID));
  };
  auto CoerceValue = [&](size_t Index, semir::TypeId Type) -> semir::ValueId {
    if (Args[Index].ValueKind == ProcValue::Kind::Value)
      return ValueArg(Index);
    if (Args[Index].ValueKind == ProcValue::Kind::Block)
      return ValueArg(Index);
    if (Args[Index].ValueKind == ProcValue::Kind::Integer) {
      unsigned Bits = 64;
      if (Type.isValid() &&
          Module.Types.get(Type).Kind == semir::TypeKind::Integer)
        Bits = Module.Types.get(Type).Data0;
      semir::ConstantId Constant = Module.Constants.addInteger(
          Type, Args[Index].Integer.sextOrTrunc(Bits));
      return Module.Values.add(semir::ValueKind::Constant, Type,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Float) {
      semir::ConstantId Constant =
          Module.Constants.addFloat(Type, Args[Index].Float);
      return Module.Values.add(semir::ValueKind::Constant, Type,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Global) {
      uint32_t Id = static_cast<uint32_t>(Args[Index].ID);
      if (Id >= Module.Globals.size())
        return {};
      semir::TypeId PointerType =
          Type.isValid() ? Type : Module.Types.addPointer(0);
      semir::ConstantId Constant =
          Module.Constants.addGlobal(PointerType, semir::GlobalId(Id));
      return Module.Values.add(semir::ValueKind::Constant, PointerType,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Function) {
      uint32_t Id = static_cast<uint32_t>(Args[Index].ID);
      if (Id >= Module.Functions.size())
        return {};
      semir::TypeId PointerType =
          Type.isValid() ? Type : Module.Types.addPointer(0);
      semir::ConstantId Constant =
          Module.Constants.addFunction(PointerType, semir::FunctionId(Id));
      return Module.Values.add(semir::ValueKind::Constant, PointerType,
                               Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Symbol) {
      llvm::StringRef Name = Args[Index].Text;
      auto Global = GlobalNames.find(Name);
      if (Global != GlobalNames.end()) {
        uint32_t Id = Global->second.getRawEncoding();
        semir::TypeId PointerType =
            Type.isValid() ? Type : Module.Types.addPointer(0);
        semir::ConstantId Constant =
            Module.Constants.addGlobal(PointerType, semir::GlobalId(Id));
        return Module.Values.add(semir::ValueKind::Constant, PointerType,
                                 Constant.getRawEncoding());
      }
      auto Function = FunctionNames.find(Name);
      if (Function != FunctionNames.end()) {
        uint32_t Id = Function->second.getRawEncoding();
        semir::TypeId PointerType =
            Type.isValid() ? Type : Module.Types.addPointer(0);
        semir::ConstantId Constant =
            Module.Constants.addFunction(PointerType, semir::FunctionId(Id));
        return Module.Values.add(semir::ValueKind::Constant, PointerType,
                                 Constant.getRawEncoding());
      }
      error(DiagnosticID::err_unknown_symbol, Location, {Name.str()});
    }
    return {};
  };
  auto TrailingFlags = [&](size_t Index) -> uint16_t {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::Integer)
      return 0;
    return static_cast<uint16_t>(procInt(Args[Index]));
  };

  bool InstructionIntrinsic = llvm::StringSwitch<bool>(Callee)
                                  .Cases({"@pllvm.add",
                                          "@pllvm.sub",
                                          "@pllvm.mul",
                                          "@pllvm.udiv",
                                          "@pllvm.sdiv",
                                          "@pllvm.urem",
                                          "@pllvm.srem",
                                          "@pllvm.shl",
                                          "@pllvm.lshr",
                                          "@pllvm.ashr",
                                          "@pllvm.and",
                                          "@pllvm.or",
                                          "@pllvm.xor",
                                          "@pllvm.fadd",
                                          "@pllvm.fsub",
                                          "@pllvm.fmul",
                                          "@pllvm.fdiv",
                                          "@pllvm.frem",
                                          "@pllvm.fneg",
                                          "@pllvm.icmp",
                                          "@pllvm.fcmp",
                                          "@pllvm.select",
                                          "@pllvm.phi",
                                          "@pllvm.ret",
                                          "@pllvm.br",
                                          "@pllvm.cond_br",
                                          "@pllvm.switch",
                                          "@pllvm.indirectbr",
                                          "@pllvm.unreachable",
                                          "@pllvm.alloca",
                                          "@pllvm.load",
                                          "@pllvm.store",
                                          "@pllvm.getelementptr",
                                          "@pllvm.gep",
                                          "@pllvm.zext",
                                          "@pllvm.sext",
                                          "@pllvm.trunc",
                                          "@pllvm.bitcast",
                                          "@pllvm.fptrunc",
                                          "@pllvm.fpext",
                                          "@pllvm.ptrtoint",
                                          "@pllvm.ptrtoaddr",
                                          "@pllvm.inttoptr",
                                          "@pllvm.addrspacecast",
                                          "@pllvm.fptosi",
                                          "@pllvm.fptoui",
                                          "@pllvm.sitofp",
                                          "@pllvm.uitofp",
                                          "@pllvm.call",
                                          "@pllvm.invoke",
                                          "@pllvm.callbr",
                                          "@pllvm.freeze",
                                          "@pllvm.extractvalue",
                                          "@pllvm.insertvalue",
                                          "@pllvm.extractelement",
                                          "@pllvm.insertelement",
                                          "@pllvm.shufflevector",
                                          "@pllvm.va_arg",
                                          "@pllvm.resume",
                                          "@pllvm.instruction"},
                                         true)
                                  .Default(false);
  if (InstructionIntrinsic) {
    if (CurrentInsertionPoint == ~0u) {
      reportBuilderError(
          Location, {"no insertion point; call set_insertion_point first"});
      return Result;
    }
    ProcValue Position;
    Position.ValueKind = ProcValue::Kind::InsertionPoint;
    Position.ID = CurrentInsertionPoint;
    Args.insert(Args.begin(), Position);
  }

  // Integer and floating-point binary operations share the
  // (block, lhs, rhs, [flags], [name]) calling convention.
  {
    struct BinaryOperation {
      llvm::StringRef Name;
      semir::Opcode Op;
    };
    static const BinaryOperation Operations[] = {
        {"add", semir::Opcode::Add},   {"sub", semir::Opcode::Sub},
        {"mul", semir::Opcode::Mul},   {"udiv", semir::Opcode::UDiv},
        {"sdiv", semir::Opcode::SDiv}, {"urem", semir::Opcode::URem},
        {"srem", semir::Opcode::SRem}, {"shl", semir::Opcode::Shl},
        {"lshr", semir::Opcode::LShr}, {"ashr", semir::Opcode::AShr},
        {"and", semir::Opcode::And},   {"or", semir::Opcode::Or},
        {"xor", semir::Opcode::Xor},   {"fadd", semir::Opcode::FAdd},
        {"fsub", semir::Opcode::FSub}, {"fmul", semir::Opcode::FMul},
        {"fdiv", semir::Opcode::FDiv}, {"frem", semir::Opcode::FRem},
        {"fneg", semir::Opcode::FNeg},
    };
    for (const BinaryOperation &Operation : Operations) {
      if (Callee != ("@pllvm." + Operation.Name).str())
        continue;
      bool Unary = Operation.Op == semir::Opcode::FNeg;
      if (!Require(Unary ? 2 : 3) || !IsInsertPointArg(0)) {
        reportBuilderError(Location,
                           {("'" + Operation.Name +
                             "' expects an insertion point and operands")
                                .str()});
        return Result;
      }
      uint32_t Point = InsertPointArg(0);
      semir::ValueId Lhs = ValueArg(1);
      llvm::SmallVector<semir::ValueId, 2> Operands{Lhs};
      size_t Next = 2;
      if (!Unary) {
        Operands.push_back(ValueArg(2));
        Next = 3;
      }
      uint16_t Flags = TrailingFlags(Next);
      semir::TypeId Type = Module.Values.get(Lhs).Type;
      return emitProcInstruction(Point, Operation.Op, Type, Operands, Location,
                                 Flags, 0, 0, 0, 0, 0, 0, 0, 0);
    }
  }

  if (Callee == "@pllvm.icmp" || Callee == "@pllvm.fcmp") {
    if (!Require(3) || !IsInsertPointArg(0)) {
      reportBuilderError(
          Location,
          {"comparison expects an insertion point, predicate, and operands"});
      return Result;
    }
    bool FloatPredicate = Callee == "@pllvm.fcmp";
    std::optional<unsigned> ResolvedPredicate;
    if (Args[1].ValueKind == ProcValue::Kind::Integer) {
      uint64_t Raw = procInt(Args[1]);
      if ((FloatPredicate && (Raw < 10 || Raw > 25)) ||
          (!FloatPredicate && Raw > 9)) {
        reportBuilderError(Location, {"invalid comparison predicate encoding"});
        return Result;
      }
      ResolvedPredicate = static_cast<unsigned>(Raw);
    } else {
      ResolvedPredicate = getPredicate(Args[1].Text, FloatPredicate);
    }
    if (!ResolvedPredicate) {
      error(DiagnosticID::err_invalid_instruction, Location,
            {"invalid comparison predicate '" + Args[1].Text + "'"});
      return Result;
    }
    uint16_t Predicate = static_cast<uint16_t>(*ResolvedPredicate);
    semir::TypeId OperandType = Module.Types.addInteger(64);
    if (Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Value)
      OperandType = Module.Values.get(ValueArg(3)).Type;
    else if (Args[2].ValueKind == ProcValue::Kind::Value)
      OperandType = Module.Values.get(ValueArg(2)).Type;
    semir::ValueId Lhs = Args[2].ValueKind == ProcValue::Kind::Value
                             ? ValueArg(2)
                             : CoerceValue(2, OperandType);
    semir::ValueId Rhs =
        Args.size() > 3
            ? (Args[3].ValueKind == ProcValue::Kind::Value
                   ? ValueArg(3)
                   : CoerceValue(3, Lhs.isValid() ? Module.Values.get(Lhs).Type
                                                  : OperandType))
            : semir::ValueId();
    llvm::SmallVector<semir::ValueId, 2> Operands{Lhs};
    if (Rhs.isValid())
      Operands.push_back(Rhs);
    uint16_t Flags = Args.size() > 4 ? TrailingFlags(4) : 0;
    semir::TypeId ResultType = Module.Types.addInteger(1);
    return emitProcInstruction(
        InsertPointArg(0),
        Callee == "@pllvm.icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
        ResultType, Operands, Location, Flags, 0, Predicate, 0, 0, 0, 0, 0, 0);
  }

  if (Callee == "@pllvm.select") {
    if (!Require(4) || !IsInsertPointArg(0)) {
      reportBuilderError(
          Location,
          {"select expects an insertion point, condition, and two values"});
      return Result;
    }
    semir::ValueId Condition = ValueArg(1);
    semir::ValueId TrueValue = ValueArg(2);
    semir::ValueId FalseValue =
        Args.size() > 3 ? ValueArg(3) : semir::ValueId();
    llvm::SmallVector<semir::ValueId, 3> Operands{Condition, TrueValue};
    if (FalseValue.isValid())
      Operands.push_back(FalseValue);
    uint16_t Flags = TrailingFlags(4);
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Select,
                               Module.Values.get(TrueValue).Type, Operands,
                               Location, Flags);
  }

  if (Callee == "@pllvm.phi") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"phi expects an insertion point, type, and incoming pairs"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    for (size_t Index = 2; Index + 1 < Args.size(); Index += 2) {
      Operands.push_back(ValueArg(Index));
      Operands.push_back(ValueArg(Index + 1));
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Phi,
                               TypeArg(1), Operands, Location);
  }

  if (Callee == "@pllvm.ret") {
    if (!Require(1) || !IsInsertPointArg(0)) {
      reportBuilderError(Location, {"ret expects an insertion point"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 1> Operands;
    if (Args.size() > 1) {
      semir::TypeId ReturnType;
      semir::FunctionId Parent = Module.Blocks.get(BlockArg(0)).Parent;
      if (Parent.isValid()) {
        semir::TypeId FunctionType =
            Module.Functions[Parent.getRawEncoding()].Type;
        if (FunctionType.isValid() &&
            Module.Types.get(FunctionType).Kind == semir::TypeKind::Function)
          ReturnType = semir::TypeId(Module.Types.get(FunctionType).Data0);
      }
      semir::ValueId Operand = CoerceValue(1, ReturnType);
      if (Operand.isValid())
        Operands.push_back(Operand);
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Ret,
                               Module.VoidType, Operands, Location);
  }

  if (Callee == "@pllvm.br") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(Location,
                         {"br expects an insertion point and a target block"});
      return Result;
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Br,
                               Module.VoidType, {ValueArg(1)}, Location);
  }

  if (Callee == "@pllvm.cond_br") {
    if (!Require(4) || !IsInsertPointArg(0) ||
        Args[2].ValueKind != ProcValue::Kind::Block ||
        Args[3].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(
          Location,
          {"cond_br expects an insertion point, condition, and two target "
           "blocks"});
      return Result;
    }
    semir::TypeId ConditionType = Module.Types.addInteger(1);
    semir::ValueId Condition = CoerceValue(1, ConditionType);
    if (!Condition.isValid()) {
      reportBuilderError(Location, {"cond_br condition is not a value"});
      return Result;
    }
    return emitProcInstruction(
        InsertPointArg(0), semir::Opcode::Br, Module.VoidType,
        {Condition, ValueArg(2), ValueArg(3)}, Location, 0, 0, 0, 1);
  }

  if (Callee == "@pllvm.switch") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value ||
        Args[2].ValueKind != ProcValue::Kind::Block) {
      reportBuilderError(
          Location,
          {"switch expects an insertion point, condition, default block, and "
           "cases"});
      return Result;
    }
    semir::ValueId Condition =
        Args[1].ValueKind == ProcValue::Kind::Value
            ? ValueArg(1)
            : CoerceValue(
                  1, Module.Types.addInteger(Args[1].Integer.getBitWidth()));
    llvm::SmallVector<semir::ValueId, 6> Operands{Condition, ValueArg(2)};
    uint32_t CaseCount = 0;
    for (size_t Index = 3; Index + 1 < Args.size(); Index += 2) {
      Operands.push_back(ValueArg(Index));
      Operands.push_back(ValueArg(Index + 1));
      ++CaseCount;
    }
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Switch,
                               Module.VoidType, Operands, Location, 0, 0, 0,
                               CaseCount);
  }

  if (Callee == "@pllvm.indirectbr") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location,
          {"indirectbr expects an insertion point, address, and targets"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands{ValueArg(1)};
    for (size_t Index = 2; Index < Args.size(); ++Index)
      Operands.push_back(ValueArg(Index));
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::IndirectBr,
                               Module.VoidType, Operands, Location);
  }

  if (Callee == "@pllvm.unreachable") {
    if (!Require(1) || !IsInsertPointArg(0))
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Unreachable,
                               Module.VoidType, {}, Location);
  }

  if (Callee == "@pllvm.alloca") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"alloca expects an insertion point and an allocated type"});
      return Result;
    }
    semir::TypeId Allocated = TypeArg(1);
    unsigned AddressSpace =
        Args.size() > 3 && Args[3].ValueKind == ProcValue::Kind::Integer
            ? static_cast<unsigned>(procInt(Args[3]))
            : 0;
    semir::TypeId PointerType = Module.Types.addPointer(AddressSpace);
    llvm::SmallVector<semir::ValueId, 1> Operands;
    if (Args.size() > 2 && Args[2].ValueKind == ProcValue::Kind::Value)
      Operands.push_back(ValueArg(2));
    uint16_t Flags = Args.size() > 4 ? TrailingFlags(4) : 0;
    uint32_t Alignment =
        Args.size() > 5 ? static_cast<uint32_t>(procInt(Args[5])) : 0;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Alloca,
                               PointerType, Operands, Location, Flags,
                               Alignment, 0, Allocated.getRawEncoding());
  }

  if (Callee == "@pllvm.load") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"load expects an insertion point, loaded type, and pointer"});
      return Result;
    }
    uint16_t Flags = Args.size() > 3 ? TrailingFlags(3) : 0;
    uint32_t Alignment =
        Args.size() > 4 ? static_cast<uint32_t>(procInt(Args[4])) : 0;
    uint16_t Ordering =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 7;
    uint32_t Scope = Args.size() > 6 ? static_cast<uint32_t>(procInt(Args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId Pointer = Args[2].ValueKind == ProcValue::Kind::Value
                                 ? ValueArg(2)
                                 : CoerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Load,
                               TypeArg(1), {Pointer}, Location, Flags,
                               Alignment, Ordering, 0, Scope);
  }

  if (Callee == "@pllvm.store") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location, {"store expects an insertion point, value, and pointer"});
      return Result;
    }
    uint16_t Flags = Args.size() > 3 ? TrailingFlags(3) : 0;
    uint32_t Alignment =
        Args.size() > 4 ? static_cast<uint32_t>(procInt(Args[4])) : 0;
    uint16_t Ordering =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 7;
    uint32_t Scope = Args.size() > 6 ? static_cast<uint32_t>(procInt(Args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId Pointer = Args[2].ValueKind == ProcValue::Kind::Value
                                 ? ValueArg(2)
                                 : CoerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Store,
                               Module.VoidType, {ValueArg(1), Pointer},
                               Location, Flags, Alignment, Ordering, 0, Scope);
  }

  if (Callee == "@pllvm.getelementptr" || Callee == "@pllvm.gep") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Type ||
        Args[2].ValueKind != ProcValue::Kind::Value) {
      reportBuilderError(
          Location,
          {"gep expects an insertion point, source type, pointer, and "
           "indices"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands{ValueArg(2)};
    size_t Index = 3;
    for (; Index < Args.size(); ++Index) {
      if (Args[Index].ValueKind != ProcValue::Kind::Value)
        break;
      Operands.push_back(ValueArg(Index));
    }
    uint16_t Flags = TrailingFlags(Index);
    semir::TypeId Source = TypeArg(1);
    semir::TypeId ResultType = Module.Types.addPointer(0);
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::GetElementPtr,
                               ResultType, Operands, Location, Flags, 0, 0,
                               Source.getRawEncoding(), 0, 0, 0, 0, 0);
  }

  {
    struct CastOperation {
      llvm::StringRef Name;
      semir::Opcode Op;
    };
    static const CastOperation Casts[] = {
        {"zext", semir::Opcode::ZExt},
        {"sext", semir::Opcode::SExt},
        {"trunc", semir::Opcode::Trunc},
        {"bitcast", semir::Opcode::BitCast},
        {"fptrunc", semir::Opcode::FPTrunc},
        {"fpext", semir::Opcode::FPExt},
        {"ptrtoint", semir::Opcode::PtrToInt},
        {"ptrtoaddr", semir::Opcode::PtrToAddr},
        {"inttoptr", semir::Opcode::IntToPtr},
        {"addrspacecast", semir::Opcode::AddrSpaceCast},
        {"fptosi", semir::Opcode::FPToSI},
        {"fptoui", semir::Opcode::FPToUI},
        {"sitofp", semir::Opcode::SIToFP},
        {"uitofp", semir::Opcode::UIToFP},
    };
    for (const CastOperation &Cast : Casts) {
      if (Callee != ("@pllvm." + Cast.Name).str())
        continue;
      if (!Require(3) || !IsInsertPointArg(0) ||
          Args[1].ValueKind != ProcValue::Kind::Value ||
          Args[2].ValueKind != ProcValue::Kind::Type) {
        reportBuilderError(
            Location, {("'" + Cast.Name +
                        "' expects an insertion point, value, and target type")
                           .str()});
        return Result;
      }
      return emitProcInstruction(InsertPointArg(0), Cast.Op, TypeArg(2),
                                 {ValueArg(1)}, Location);
    }
  }

  if (Callee == "@pllvm.call" || Callee == "@pllvm.invoke" ||
      Callee == "@pllvm.callbr") {
    if (!Require(3) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value ||
        Args[2].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"call expects an insertion point, callee, and return type"});
      return Result;
    }
    semir::ValueId CalleeValue = ValueArg(1);
    semir::TypeId ReturnType = TypeArg(2);
    llvm::SmallVector<semir::ValueId, 4> Operands{CalleeValue};
    size_t Index = 3;
    for (; Index < Args.size(); ++Index) {
      if (Args[Index].ValueKind != ProcValue::Kind::Value)
        break;
      Operands.push_back(ValueArg(Index));
    }
    uint32_t ArgumentCount = static_cast<uint32_t>(Operands.size() - 1);
    llvm::SmallVector<semir::TypeId, 0> ParameterTypes;
    for (size_t I = 1; I < Operands.size(); ++I)
      ParameterTypes.push_back(Module.Values.get(Operands[I]).Type);
    semir::TypeId FunctionType =
        Module.Types.addFunction(ReturnType, ParameterTypes, false);
    validateTypePosition(ReturnType, TypePosition::Return, Location);
    for (semir::TypeId Parameter : ParameterTypes)
      validateTypePosition(Parameter, TypePosition::Parameter, Location);
    uint16_t Flags = Args.size() > Index ? TrailingFlags(Index) : 0;
    if (Flags)
      ++Index;
    uint16_t CallingConv =
        Args.size() > Index ? static_cast<uint16_t>(procInt(Args[Index])) : 0;
    if (Args.size() > Index &&
        Args[Index].ValueKind == ProcValue::Kind::Integer)
      ++Index;
    semir::Opcode Opcode =
        Callee == "@pllvm.call"
            ? semir::Opcode::Call
            : (Callee == "@pllvm.invoke" ? semir::Opcode::Invoke
                                         : semir::Opcode::CallBr);
    if (Opcode != semir::Opcode::Call) {
      // Invoke and callbr append destination blocks.
      while (Index < Args.size()) {
        if (Args[Index].ValueKind == ProcValue::Kind::Block)
          Operands.push_back(ValueArg(Index));
        ++Index;
      }
    }
    return emitProcInstruction(
        InsertPointArg(0), Opcode, ReturnType, Operands, Location, Flags, 0, 0,
        FunctionType.getRawEncoding(), ArgumentCount, 0, 0, CallingConv, 0);
  }

  if (Callee == "@pllvm.freeze") {
    if (!Require(2) || !IsInsertPointArg(0) ||
        Args[1].ValueKind != ProcValue::Kind::Value)
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Freeze,
                               Module.Values.get(ValueArg(1)).Type,
                               {ValueArg(1)}, Location);
  }

  if (Callee == "@pllvm.extractvalue" || Callee == "@pllvm.insertvalue" ||
      Callee == "@pllvm.extractelement" || Callee == "@pllvm.insertelement" ||
      Callee == "@pllvm.shufflevector") {
    bool Insert =
        Callee == "@pllvm.insertvalue" || Callee == "@pllvm.insertelement";
    bool Shuffle = Callee == "@pllvm.shufflevector";
    size_t Needed = Shuffle ? 4 : (Insert ? 3 : 2);
    if (!Require(Needed) || !IsInsertPointArg(0))
      return Result;
    llvm::SmallVector<semir::ValueId, 4> Operands;
    size_t Index = 1;
    if (Callee == "@pllvm.extractvalue" || Callee == "@pllvm.insertvalue") {
      Operands.push_back(ValueArg(Index++));
      if (Insert)
        Operands.push_back(ValueArg(Index++));
      llvm::SmallVector<unsigned, 0> Indices;
      while (Index < Args.size() &&
             Args[Index].ValueKind == ProcValue::Kind::Integer) {
        Indices.push_back(static_cast<unsigned>(procInt(Args[Index])));
        ++Index;
      }
      semir::TypeId ResultType = Module.Values.get(Operands[0]).Type;
      if (Callee == "@pllvm.extractvalue") {
        for (unsigned Position : Indices) {
          const semir::Type &Type = Module.Types.get(ResultType);
          if (Type.Kind == semir::TypeKind::Struct) {
            llvm::ArrayRef<semir::TypeId> Fields =
                Module.Types.getTypeList(Type.Data0, Type.Data1);
            if (Position < Fields.size())
              ResultType = Fields[Position];
          } else if (Type.Kind == semir::TypeKind::Array ||
                     Type.Kind == semir::TypeKind::Vector) {
            ResultType = semir::TypeId(Type.Data0);
          }
        }
      } else {
        ResultType = Module.Values.get(Operands[0]).Type;
      }
      ProcValue Emitted = emitProcInstruction(InsertPointArg(0),
                                              Callee == "@pllvm.extractvalue"
                                                  ? semir::Opcode::ExtractValue
                                                  : semir::Opcode::InsertValue,
                                              ResultType, Operands, Location);
      if (Emitted.ValueKind == ProcValue::Kind::Value && !Indices.empty()) {
        semir::Value &Value = Module.Values.get(
            semir::ValueId(static_cast<uint32_t>(Emitted.ID)));
        if (Value.Kind == semir::ValueKind::Instruction) {
          semir::InstId Inst(Value.Data);
          Module.Insts.setIndices(Inst, Indices);
          Module.Insts.getExtra(Inst).Extra0 = Indices[0];
        }
      }
      return Emitted;
    }
    Operands.push_back(ValueArg(Index++));
    if (Shuffle) {
      Operands.push_back(ValueArg(Index++));
      Operands.push_back(ValueArg(Index++));
      semir::TypeId First = Module.Values.get(Operands[0]).Type;
      semir::TypeId Mask = Module.Values.get(Operands[2]).Type;
      semir::TypeId Element(Module.Types.get(First).Data0);
      semir::TypeId ResultType =
          Module.Types.addVector(Element, Module.Types.get(Mask).Data1, false);
      return emitProcInstruction(InsertPointArg(0),
                                 semir::Opcode::ShuffleVector, ResultType,
                                 Operands, Location);
    }
    Operands.push_back(ValueArg(Index++));
    if (Insert)
      Operands.push_back(ValueArg(Index++));
    semir::TypeId VectorType = Module.Values.get(Operands[0]).Type;
    semir::TypeId ResultType =
        Insert ? VectorType
        : Module.Types.get(VectorType).Kind == semir::TypeKind::Vector
            ? semir::TypeId(Module.Types.get(VectorType).Data0)
            : VectorType;
    return emitProcInstruction(InsertPointArg(0),
                               Insert ? semir::Opcode::InsertElement
                                      : semir::Opcode::ExtractElement,
                               ResultType, Operands, Location);
  }

  if (Callee == "@pllvm.va_arg") {
    if (!Require(2) || !IsInsertPointArg(0))
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::VAArg,
                               TypeArg(2), {ValueArg(1)}, Location);
  }

  if (Callee == "@pllvm.resume") {
    if (!Require(2) || !IsInsertPointArg(0))
      return Result;
    return emitProcInstruction(InsertPointArg(0), semir::Opcode::Resume,
                               Module.VoidType, {ValueArg(1)}, Location);
  }
  if (InstructionIntrinsic)
    Args.erase(Args.begin());

  auto InstructionValue = [&](semir::InstId Instance) -> ProcValue {
    for (size_t I = 0; I != Module.Values.size(); ++I) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(I));
      if (Value.Kind == semir::ValueKind::Instruction &&
          Value.Data == Instance.getRawEncoding()) {
        ProcValue Result;
        Result.ValueKind = ProcValue::Kind::Value;
        Result.ID = I;
        return Result;
      }
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Instruction,
                                             Module.Insts.get(Instance).Type,
                                             Instance.getRawEncoding());
    ProcValue Result;
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  };
  if (Callee == "@pllvm.function_count" || Callee == "@pllvm.global_count") {
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Callee == "@pllvm.function_count"
                                         ? Module.Functions.size()
                                         : Module.Globals.size());
    return Result;
  }
  if (Callee == "@pllvm.module_function" || Callee == "@pllvm.module_global") {
    if (!Require(1))
      return Result;
    uint64_t Index = procInt(Args[0]);
    if (Callee == "@pllvm.module_function" && Index < Module.Functions.size()) {
      Result.ValueKind = ProcValue::Kind::Function;
      Result.ID = Index;
    } else if (Callee == "@pllvm.module_global" &&
               Index < Module.Globals.size()) {
      Result.ValueKind = ProcValue::Kind::Global;
      Result.ID = Index;
    }
    return Result;
  }
  if (Callee == "@pllvm.function_name" || Callee == "@pllvm.global_name") {
    if (!Require(1))
      return Result;
    if (Callee == "@pllvm.function_name" &&
        Args[0].ValueKind == ProcValue::Kind::Function) {
      Result.ValueKind = ProcValue::Kind::String;
      Result.Text = Module.Names.get(Module.Functions[Args[0].ID].Name).str();
    } else if (Callee == "@pllvm.global_name" &&
               Args[0].ValueKind == ProcValue::Kind::Global) {
      Result.ValueKind = ProcValue::Kind::String;
      Result.Text = Module.Names.get(Module.Globals[Args[0].ID].Name).str();
    }
    return Result;
  }
  if (Callee == "@pllvm.lookup_function" || Callee == "@pllvm.lookup_global") {
    if (!Require(1))
      return Result;
    llvm::StringRef Name = SymbolText(0);
    if (Callee == "@pllvm.lookup_function") {
      auto Found = FunctionNames.find(Name);
      if (Found != FunctionNames.end()) {
        Result.ValueKind = ProcValue::Kind::Function;
        Result.ID = Found->second.getRawEncoding();
      }
    } else {
      auto Found = GlobalNames.find(Name);
      if (Found != GlobalNames.end()) {
        Result.ValueKind = ProcValue::Kind::Global;
        Result.ID = Found->second.getRawEncoding();
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.function_param_count" ||
      Callee == "@pllvm.function_block_count" ||
      Callee == "@pllvm.block_instruction_count" ||
      Callee == "@pllvm.instruction_operand_count" ||
      Callee == "@pllvm.value_use_count") {
    if (!Require(1))
      return Result;
    uint64_t Count = 0;
    if (Callee == "@pllvm.function_param_count" &&
        Args[0].ValueKind == ProcValue::Kind::Function)
      Count = Module.Functions[Args[0].ID].Params.size();
    else if (Callee == "@pllvm.function_block_count" &&
             Args[0].ValueKind == ProcValue::Kind::Function)
      Count = Module.Functions[Args[0].ID].Blocks.size();
    else if (Callee == "@pllvm.block_instruction_count" &&
             Args[0].ValueKind == ProcValue::Kind::Block)
      Count = Module.Blocks.get(semir::BlockId(Args[0].ID)).Insts.size();
    else if (Callee == "@pllvm.instruction_operand_count" &&
             Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction)
        Count = Module.Insts.getOperandCount(semir::InstId(Value.Data));
    } else if (Callee == "@pllvm.value_use_count" &&
               Args[0].ValueKind == ProcValue::Kind::Value) {
      semir::ValueId Wanted(Args[0].ID);
      for (size_t F = 0; F != Module.Functions.size(); ++F)
        for (semir::BlockId Block : Module.Functions[F].Blocks)
          for (semir::InstId Instance : Module.Blocks.get(Block).Insts)
            for (semir::ValueId Operand : Module.Insts.getOperands(Instance))
              if (Operand == Wanted)
                ++Count;
    }
    Result.ValueKind = ProcValue::Kind::Integer;
    Result.Integer = llvm::APInt(64, Count);
    return Result;
  }
  if (Callee == "@pllvm.function_param" || Callee == "@pllvm.function_block" ||
      Callee == "@pllvm.block_instruction" ||
      Callee == "@pllvm.instruction_operand" || Callee == "@pllvm.value_use") {
    if (!Require(2))
      return Result;
    uint64_t Index = procInt(Args[1]);
    if (Callee == "@pllvm.function_param" &&
        Args[0].ValueKind == ProcValue::Kind::Function) {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Index < Function.Params.size()) {
        Result.ValueKind = ProcValue::Kind::Value;
        Result.ID = Function.Params[Index].getRawEncoding();
      }
    } else if (Callee == "@pllvm.function_block" &&
               Args[0].ValueKind == ProcValue::Kind::Function) {
      semir::Function &Function = Module.Functions[Args[0].ID];
      if (Index < Function.Blocks.size()) {
        Result.ValueKind = ProcValue::Kind::Block;
        Result.ID = Function.Blocks[Index].getRawEncoding();
      }
    } else if (Callee == "@pllvm.block_instruction" &&
               Args[0].ValueKind == ProcValue::Kind::Block) {
      const semir::Block &Block = Module.Blocks.get(semir::BlockId(Args[0].ID));
      if (Index < Block.Insts.size())
        Result = InstructionValue(Block.Insts[Index]);
    } else if (Callee == "@pllvm.instruction_operand" &&
               Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction) {
        auto Operands = Module.Insts.getOperands(semir::InstId(Value.Data));
        if (Index < Operands.size()) {
          Result.ValueKind = ProcValue::Kind::Value;
          Result.ID = Operands[Index].getRawEncoding();
        }
      }
    } else if (Callee == "@pllvm.value_use" &&
               Args[0].ValueKind == ProcValue::Kind::Value) {
      semir::ValueId Wanted(Args[0].ID);
      uint64_t Seen = 0;
      bool Found = false;
      for (size_t F = 0; F != Module.Functions.size() && !Found; ++F)
        for (semir::BlockId Block : Module.Functions[F].Blocks) {
          for (semir::InstId Instance : Module.Blocks.get(Block).Insts)
            for (semir::ValueId Operand : Module.Insts.getOperands(Instance)) {
              if (Operand != Wanted)
                continue;
              if (Seen++ == Index) {
                Result = InstructionValue(Instance);
                Found = true;
                break;
              }
            }
          if (Found)
            break;
        }
    }
    return Result;
  }
  if (Callee == "@pllvm.instruction_opcode" ||
      Callee == "@pllvm.instruction_flags") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Value)
      return Result;
    const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
    if (Value.Kind != semir::ValueKind::Instruction)
      return Result;
    if (Callee == "@pllvm.instruction_opcode") {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(
          64, static_cast<uint32_t>(
                  Module.Insts.get(semir::InstId(Value.Data)).Kind));
    } else {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer =
          llvm::APInt(64, Module.Insts.get(semir::InstId(Value.Data)).Flags);
    }
    return Result;
  }
  if (Callee == "@pllvm.instruction_result_type") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Value)
      return Result;
    const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
    if (Value.Kind == semir::ValueKind::Instruction) {
      semir::TypeId Type = Module.Insts.get(semir::InstId(Value.Data)).Type;
      if (Type.isValid())
        Result = toHandle(Type);
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_instruction") {
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &Value = Module.Values.get(semir::ValueId(Args[0].ID));
      if (Value.Kind == semir::ValueKind::Instruction) {
        semir::InstId Instance(Value.Data);
        for (semir::Function &Function : Module.Functions)
          for (semir::BlockId Block : Function.Blocks) {
            auto &Instructions = Module.Blocks.get(Block).Insts;
            llvm::erase_if(Instructions, [&](semir::InstId Candidate) {
              return Candidate == Instance;
            });
          }
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_block") {
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Block) {
      semir::BlockId Block(Args[0].ID);
      semir::FunctionId Parent = Module.Blocks.get(Block).Parent;
      if (Parent.isValid()) {
        auto &Blocks = Module.Functions[Parent.getRawEncoding()].Blocks;
        llvm::erase_if(Blocks, [&](semir::BlockId Candidate) {
          return Candidate == Block;
        });
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_global") {
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Global) {
      uint32_t Index = Args[0].ID;
      if (Index < Module.Globals.size()) {
        std::string Name = Module.Names.get(Module.Globals[Index].Name).str();
        GlobalNames.erase(Name);
        Module.Globals[Index].Name = semir::NameId();
        Module.Globals[Index].IsDeclaration = true;
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.erase_function") {
    if (Require(1) && Args[0].ValueKind == ProcValue::Kind::Function) {
      uint32_t Index = Args[0].ID;
      if (Index < Module.Functions.size()) {
        std::string Name = Module.Names.get(Module.Functions[Index].Name).str();
        FunctionNames.erase(Name);
        Module.Functions[Index].Name = semir::NameId();
        Module.Functions[Index].IsDeclaration = true;
      }
    }
    return Result;
  }
  if (Callee == "@pllvm.replace_all_uses") {
    if (!Require(2) || Args[0].ValueKind != ProcValue::Kind::Value ||
        Args[1].ValueKind != ProcValue::Kind::Value)
      return Result;
    semir::ValueId From(Args[0].ID);
    semir::ValueId To(Args[1].ID);
    for (size_t F = 0; F != Module.Functions.size(); ++F)
      for (semir::BlockId Block : Module.Functions[F].Blocks)
        for (semir::InstId Instance : Module.Blocks.get(Block).Insts) {
          llvm::SmallVector<semir::ValueId, 4> Operands(
              Module.Insts.getOperands(Instance));
          bool Changed = false;
          for (semir::ValueId &Operand : Operands)
            if (Operand == From) {
              Operand = To;
              Changed = true;
            }
          if (Changed)
            Module.Insts.setOperands(Instance, Operands);
        }
    return Result;
  }
  if (Callee == "@pllvm.void_type" || Callee == "@pllvm.label_type" ||
      Callee == "@pllvm.token_type" || Callee == "@pllvm.metadata_type" ||
      Callee == "@pllvm.x86_amx_type") {
    if (Callee == "@pllvm.void_type")
      return toHandle(Module.VoidType);
    if (Callee == "@pllvm.label_type")
      return toHandle(Module.LabelType);
    if (Callee == "@pllvm.token_type")
      return toHandle(Module.TokenType);
    if (Callee == "@pllvm.metadata_type")
      return toHandle(Module.MetadataType);
    return toHandle(Module.Types.addX86AMX());
  }
  if (Callee == "@pllvm.byte_type") {
    if (!Require(1))
      return Result;
    return toHandle(
        Module.Types.addByte(static_cast<unsigned>(procInt(Args[0]))));
  }
  if (Callee == "@pllvm.target_ext_type") {
    if (!Require(1))
      return Result;
    llvm::SmallVector<semir::TypeId, 0> Types;
    llvm::SmallVector<uint32_t, 0> Integers;
    if (Args.size() > 1 && Args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[1].Elements)
        Types.push_back(semir::TypeId(static_cast<uint32_t>(Id)));
    if (Args.size() > 2 && Args[2].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[2].Elements)
        Integers.push_back(static_cast<uint32_t>(Id));
    return toHandle(Module.Types.addTargetExt(Module.Names.add(SymbolText(0)),
                                              Types, Integers));
  }
  if (Callee == "@pllvm.struct_type_named") {
    if (!Require(3) || Args[0].ValueKind != ProcValue::Kind::List ||
        Args[1].ValueKind != ProcValue::Kind::Integer ||
        Args[2].ValueKind != ProcValue::Kind::String || Args[2].Text.empty())
      return Result;
    semir::NameId Name = Module.Names.add(Args[2].Text);
    semir::TypeId Type = Module.Types.addNamedStruct(Name);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(Type, Module.Names.add(Options.ModulePath));
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      validateTypePosition(Field, TypePosition::StructField, Location);
      Fields.push_back(Field);
    }
    Module.Types.setStructBody(Type, Fields, procInt(Args[1]) != 0);
    if (!NamedTypes.count(Args[2].Text)) {
      NamedTypes[Args[2].Text] = Type;
      Module.ExportedTypes.push_back({Name, Type});
    }
    return toHandle(Type);
  }
  if (Callee == "@pllvm.struct_type" && Args.size() > 2 &&
      Args[2].ValueKind == ProcValue::Kind::String && !Args[2].Text.empty()) {
    if (!Require(3) || Args[0].ValueKind != ProcValue::Kind::List ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    semir::NameId Name = Module.Names.add(Args[2].Text);
    semir::TypeId Type = Module.Types.addNamedStruct(Name);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(Type, Module.Names.add(Options.ModulePath));
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      validateTypePosition(Field, TypePosition::StructField, Location);
      Fields.push_back(Field);
    }
    Module.Types.setStructBody(Type, Fields, procInt(Args[1]) != 0);
    return toHandle(Type);
  }
  if (Callee == "@pllvm.add_module_flag") {
    if (Require(3) && Args[0].ValueKind == ProcValue::Kind::Metadata &&
        Args[2].ValueKind == ProcValue::Kind::Integer) {
      semir::Module::ModuleFlag Flag;
      Flag.Name = Module.Names.add(SymbolText(1));
      Flag.Behavior = static_cast<uint32_t>(procInt(Args[2]));
      Flag.Metadata = semir::MetadataId(static_cast<uint32_t>(Args[0].ID));
      Module.ModuleFlags.push_back(Flag);
    }
    return Result;
  }
  if (Callee == "@pllvm.metadata_kind" ||
      Callee == "@pllvm.metadata_operand_count" ||
      Callee == "@pllvm.metadata_operand" ||
      Callee == "@pllvm.metadata_string_value" ||
      Callee == "@pllvm.metadata_int_value") {
    if (!Require(1) || Args[0].ValueKind != ProcValue::Kind::Metadata)
      return Result;
    const semir::Metadata &Node = Module.Metadata.get(
        semir::MetadataId(static_cast<uint32_t>(Args[0].ID)));
    if (Callee == "@pllvm.metadata_kind") {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, static_cast<uint32_t>(Node.Kind));
    } else if (Callee == "@pllvm.metadata_operand_count") {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = llvm::APInt(64, Node.Operands.size());
    } else if (Callee == "@pllvm.metadata_operand") {
      if (Require(2) && procInt(Args[1]) < Node.Operands.size()) {
        Result.ValueKind = ProcValue::Kind::Metadata;
        Result.ID = Node.Operands[procInt(Args[1])].getRawEncoding();
      }
    } else if (Callee == "@pllvm.metadata_string_value") {
      Result.ValueKind = ProcValue::Kind::String;
      Result.Text = Module.Names.get(Node.Name).str();
    } else {
      Result.ValueKind = ProcValue::Kind::Integer;
      Result.Integer = Node.IntValue.zextOrTrunc(64);
    }
    return Result;
  }
  if (Callee == "@pllvm.metadata_int_width") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Integer;
    unsigned Width =
        Args.empty() ? 32 : static_cast<unsigned>(procInt(Args[0]));
    Node.Data0 = Width;
    uint64_t Value = Args.size() > 1 ? procInt(Args[1]) : 0;
    Node.IntValue = llvm::APInt(64, Value).zextOrTrunc(Width);
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_distinct_node") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::DistinctNode;
    if (!Args.empty() && Args[0].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[0].Elements)
        Node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(Id)));
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_float") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Float;
    Node.Data0 = static_cast<uint32_t>(semir::FloatKind::Double);
    if (!Args.empty() && Args[0].ValueKind == ProcValue::Kind::Float)
      Node.IntValue = Args[0].Float.bitcastToAPInt();
    else
      Node.IntValue = llvm::APInt(64, 0);
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_null") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Null;
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.metadata_global") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Global;
    Node.Name = Module.Names.add(SymbolText(0));
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.named_metadata") {
    semir::Metadata Node;
    Node.Kind = semir::MetadataKind::Named;
    Node.Name = Module.Names.add(SymbolText(0));
    if (Args.size() > 1 && Args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[1].Elements) {
        semir::MetadataId Operand(static_cast<uint32_t>(Id));
        if (!isMetadataNodeKind(Module.Metadata.get(Operand).Kind)) {
          reportBuilderError(
              Location, {"named metadata operand must be a metadata node"});
          return Result;
        }
        Node.Operands.push_back(Operand);
      }
    Result.ValueKind = ProcValue::Kind::Metadata;
    Result.ID = Module.Metadata.add(std::move(Node)).getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.instruction") {
    if (!Require(4) || !IsInsertPointArg(0) ||
        Args[3].ValueKind != ProcValue::Kind::Type) {
      reportBuilderError(
          Location,
          {"instruction expects an opcode, operands, and result type"});
      return Result;
    }
    semir::Opcode Opcode = parseOpcode(Args[1].Text);
    if (Opcode == semir::Opcode::Unreachable && Args[1].Text != "unreachable") {
      reportBuilderError(Location, {"unknown opcode '" + Args[1].Text + "'"});
      return Result;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (Args[2].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[2].Elements)
        Operands.push_back(semir::ValueId(static_cast<uint32_t>(Id)));
    llvm::SmallVector<unsigned, 0> Indices;
    if (Args.size() > 4 && Args[4].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[4].Elements)
        Indices.push_back(static_cast<unsigned>(Id));
    uint16_t Flags =
        Args.size() > 5 ? static_cast<uint16_t>(procInt(Args[5])) : 0;
    uint16_t Predicate =
        Args.size() > 6 ? static_cast<uint16_t>(procInt(Args[6])) : 0;
    uint32_t Alignment =
        Args.size() > 7 ? static_cast<uint32_t>(procInt(Args[7])) : 0;
    uint32_t Extra0 =
        Args.size() > 8 ? static_cast<uint32_t>(procInt(Args[8])) : 0;
    uint32_t Extra1 =
        Args.size() > 9 ? static_cast<uint32_t>(procInt(Args[9])) : 0;
    uint32_t Extra2 =
        Args.size() > 10 ? static_cast<uint32_t>(procInt(Args[10])) : 0;
    uint16_t FastMath =
        Args.size() > 11 ? static_cast<uint16_t>(procInt(Args[11])) : 0;
    ProcValue Emitted = emitProcInstruction(
        InsertPointArg(0), Opcode, TypeArg(3), Operands, Location, Flags,
        Alignment, Predicate, Extra0, Extra1, Extra2, 0, 0, FastMath);
    if (Emitted.ValueKind == ProcValue::Kind::Value && !Indices.empty()) {
      semir::Value &Value =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(Emitted.ID)));
      if (Value.Kind == semir::ValueKind::Instruction) {
        semir::InstId Inst(Value.Data);
        Module.Insts.setIndices(Inst, Indices);
        Module.Insts.getExtra(Inst).Extra0 = Indices.empty() ? 0 : Indices[0];
      }
    }
    return Emitted;
  }

  reportBuilderError(Location,
                     {"unknown builder intrinsic '" + Callee.str() + "'"});
  return Result;
}

bool Sema::Impl::parseProcMacroArguments(
    llvm::StringRef Name, TokenCursor &Invocation, TokenIndex Location,
    llvm::SmallVectorImpl<meta::Value> &Arguments) {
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
          {llvm::toString(ParsedParameters.takeError())});
    return false;
  }
  const llvm::SmallVector<meta::Parameter, 0> &Parameters = *ParsedParameters;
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
      llvm::StringRef Text = Invocation.spelling();
      unsigned Radix = 10;
      if (Text.starts_with("0x") || Text.starts_with("0X")) {
        Text = Text.drop_front(2);
        Radix = 16;
      }
      unsigned Bits = Parameter.Bits ? Parameter.Bits : 64;
      llvm::APInt Value(Bits, Text, Radix);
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
      llvm::APFloat Value(llvm::APFloat::IEEEdouble());
      auto Status = Value.convertFromString(Invocation.spelling(),
                                            llvm::APFloat::rmNearestTiesToEven);
      if (!Status) {
        llvm::consumeError(Status.takeError());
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

void Sema::Impl::executeProcMacro(llvm::StringRef Name, TokenCursor &Invocation,
                                  semir::BlockId CurrentBlock,
                                  TokenIndex Location) {
  llvm::SmallVector<meta::Value, 4> Arguments;
  if (!parseProcMacroArguments(Name, Invocation, Location, Arguments))
    return;
  executeProcMacroWithArguments(Name, Arguments, CurrentBlock, 0, Location);
}

void Sema::Impl::executeProcMacroWithArguments(
    llvm::StringRef Name, llvm::ArrayRef<meta::Value> Arguments,
    semir::BlockId CurrentBlock, size_t InsertIndex, TokenIndex Location) {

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
          {llvm::toString(ParsedParameters.takeError())});
    return;
  }
  const llvm::SmallVector<meta::Parameter, 0> &Parameters = *ParsedParameters;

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
          {llvm::toString(Result.takeError())});
    return;
  }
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

void Sema::Impl::importInlineDefinitions() {
  for (ImportedModule &Import : Options.ImportedModules) {
    if (!Import.Module || Import.Module->InlineFunctions.empty())
      continue;
    const semir::Module &Source = *Import.Module;
    for (const semir::Module::InlineFunction &Inline : Source.InlineFunctions) {
      llvm::StringRef Name = Source.Names.get(Inline.Name);
      if (Name.empty() || Inline.Text.empty())
        continue;
      std::string LocalName;
      if (Import.Selected.empty()) {
        LocalName = Name.str();
      } else {
        for (const auto &Selected : Import.Selected)
          if (Selected.first == Name)
            LocalName =
                Selected.second.empty() ? Selected.first : Selected.second;
        if (LocalName.empty())
          continue;
      }

      FileID File = SourceManagerRef.addBuffer(
          ("<inline>." + Source.ModulePath + "." + Name).str(), Inline.Text);
      TokenizedBuffer Tokens =
          Lexer::tokenize(SourceManagerRef, File, Diagnostics);
      auto ParsedInline = std::make_unique<ParsedFile>(Parser::parseTokens(
          SourceManagerRef, std::move(Tokens), Diagnostics));
      NodeId FunctionNode;
      for (NodeId Node : ParsedInline->Items)
        if (ParsedInline->Tree.getNodeKind(Node) ==
            NodeKind::FunctionDefinition) {
          FunctionNode = Node;
          break;
        }
      if (!FunctionNode.isValid()) {
        Diagnostics.report(DiagnosticID::err_invalid_interface, Import.Location,
                           {Name.str(), "malformed inline function"});
        continue;
      }

      ParsedFile *SavedFile = ActiveFile;
      const semir::Module *SavedModule = ActiveTemplateModule;
      llvm::StringMap<semir::MetadataId> SavedMetadataDefs;

      ActiveFile = ParsedInline.get();
      SavedMetadataDefs.swap(MetadataDefs);
      prepareMetadata();

      ActiveTemplateModule = Import.Module;
      FunctionInfo Info;
      Info.Node = FunctionNode;
      Info.HasBody = true;
      Info.File = ParsedInline.get();
      Info.SourceModule = Import.Module;
      parseFunctionHeader(FunctionNode, Info);
      Info.MetadataDefs = std::move(MetadataDefs);
      MetadataDefs.swap(SavedMetadataDefs);
      ActiveTemplateModule = SavedModule;
      ActiveFile = SavedFile;
      if (!Info.ID.isValid())
        continue;

      // Imported copies live in every module that calls the helper.  The
      // linkonce_odr linkage keeps a single copy after linking, and the body
      // is available in this module for the always inliner.
      semir::Function &Function = Module.Functions[Info.ID.getRawEncoding()];
      Function.Link = semir::Linkage::LinkOnceODR;
      Function.IsDeclaration = false;
      Function.IsExternal = false;
      Function.IsImported = true;
      ImportedSymbols.insert(Name);

      auto RegisterName = [&](llvm::StringRef Key) {
        if (Key.empty())
          return;
        auto Existing = FunctionNames.find(Key);
        if (Existing != FunctionNames.end()) {
          if (Existing->second != Info.ID)
            Diagnostics.report(DiagnosticID::err_import_collision,
                               Import.Location, {Key.str()});
          return;
        }
        FunctionNames.try_emplace(Key, Info.ID);
      };
      RegisterName(LocalName);
      if (!Import.Path.empty())
        RegisterName(Import.Path + "." + Name.str());
      if (!Import.Alias.empty())
        RegisterName(Import.Alias + "." + Name.str());
      if (Import.Selected.empty())
        Import.ExposedNames.push_back(Name.str());

      ImportedFiles.push_back(std::move(ParsedInline));
      FunctionInfos.push_back(std::move(Info));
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
    if (::getenv("PLLVM_DEBUG_JIT"))
      llvm::errs() << "JIT compile failed: " << Builder.lastError() << "\n";
    return std::nullopt;
  }
  std::string ErrorText;
  if (!Builder.verify(ErrorText)) {
    if (::getenv("PLLVM_DEBUG_JIT"))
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

void Sema::Impl::prepareFunctionNames() {
  // Register every function name before parsing headers so a prefix or
  // prologue constant can reference a function defined later in the module.
  // parseFunctionHeader replaces these placeholders with the definition.
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (Kind != NodeKind::FunctionDecl && Kind != NodeKind::FunctionDefinition)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::GlobalName) &&
           !Cursor.at(TokenKind::LBrace))
      Cursor.advance();
    if (!Cursor.at(TokenKind::GlobalName))
      continue;
    std::string Name = stripSigil(Cursor.spelling());
    if (Name.empty() || FunctionNames.count(Name) ||
        ImportedSymbols.contains(Name) || GlobalNames.count(Name) ||
        AliasNames.contains(Name))
      continue;
    semir::TypeId Type = Module.Types.addFunction(Module.VoidType, {}, false);
    semir::Function Function;
    Function.Name = Module.Names.add(Name);
    Function.Type = Type;
    Function.IsDeclaration = true;
    Function.IsExternal = true;
    Function.IsPlaceholder = true;
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    FunctionNames[Name] = Id;
  }
}

void Sema::Impl::prepareFunctions() {
  for (NodeId Item : Parsed.Items) {
    NodeKind Kind = this->syntax().Tree.getNodeKind(Item);
    if (Kind != NodeKind::FunctionDecl && Kind != NodeKind::FunctionDefinition)
      continue;
    if (!isEnabled(Item))
      continue;
    FunctionInfo Info;
    Info.Node = Item;
    Info.HasBody = Kind == NodeKind::FunctionDefinition;
    parseFunctionHeader(Item, Info);
    if (Info.ID.isValid())
      FunctionInfos.push_back(std::move(Info));
  }
}

void Sema::Impl::parseLinkageAndVisibility(TokenCursor &Cursor,
                                           semir::Linkage &Linkage,
                                           semir::Visibility &Visibility,
                                           semir::DLLStorageClass &DllStorage,
                                           bool &DsoLocal) {
  while (!Cursor.atEnd()) {
    llvm::StringRef Word = Cursor.spelling();
    if (Word == "private") {
      Linkage = semir::Linkage::Private;
      Cursor.advance();
    } else if (Word == "internal") {
      Linkage = semir::Linkage::Internal;
      Cursor.advance();
    } else if (Word == "available_externally") {
      Linkage = semir::Linkage::AvailableExternally;
      Cursor.advance();
    } else if (Word == "linkonce") {
      Linkage = semir::Linkage::LinkOnceAny;
      Cursor.advance();
      if (Cursor.atKeyword("odr")) {
        Linkage = semir::Linkage::LinkOnceODR;
        Cursor.advance();
      }
    } else if (Word == "linkonce_odr") {
      Linkage = semir::Linkage::LinkOnceODR;
      Cursor.advance();
    } else if (Word == "weak") {
      Linkage = semir::Linkage::WeakAny;
      Cursor.advance();
      if (Cursor.atKeyword("odr")) {
        Linkage = semir::Linkage::WeakODR;
        Cursor.advance();
      }
    } else if (Word == "weak_odr") {
      Linkage = semir::Linkage::WeakODR;
      Cursor.advance();
    } else if (Word == "common") {
      Linkage = semir::Linkage::Common;
      Cursor.advance();
    } else if (Word == "appending") {
      Linkage = semir::Linkage::Appending;
      Cursor.advance();
    } else if (Word == "extern_weak") {
      Linkage = semir::Linkage::ExternalWeak;
      Cursor.advance();
    } else if (Word == "hidden") {
      Visibility = semir::Visibility::Hidden;
      Cursor.advance();
    } else if (Word == "protected") {
      Visibility = semir::Visibility::Protected;
      Cursor.advance();
    } else if (Word == "default") {
      Visibility = semir::Visibility::Default;
      Cursor.advance();
    } else if (Word == "dso_local") {
      DsoLocal = true;
      Cursor.advance();
    } else if (Word == "dso_preemptable") {
      DsoLocal = false;
      Cursor.advance();
    } else if (Word == "dllimport") {
      DllStorage = semir::DLLStorageClass::Import;
      Cursor.advance();
    } else if (Word == "dllexport") {
      DllStorage = semir::DLLStorageClass::Export;
      Cursor.advance();
    } else {
      break;
    }
  }
}

bool Sema::Impl::isAttributeKeyword(llvm::StringRef Spelling) const {
  return isKnownAttributeName(Spelling);
}

bool Sema::Impl::isTypeKeyword(llvm::StringRef Spelling) const {
  return Spelling == "void" || Spelling == "ptr" || Spelling == "label" ||
         Spelling == "token" || Spelling == "metadata" || Spelling == "str" ||
         Spelling == "list" || Spelling == "target" || Spelling == "vscale" ||
         isIntegerTypeName(Spelling) || isByteTypeName(Spelling) ||
         isFloatTypeName(Spelling);
}

void Sema::Impl::parseAttributes(
    TokenCursor &Cursor, llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
    bool StopAtBrace) {
  while (!Cursor.atEnd()) {
    if (StopAtBrace && Cursor.at(TokenKind::LBrace))
      break;
    if (Cursor.at(TokenKind::Comma)) {
      Cursor.advance();
      continue;
    }
    if (Cursor.at(TokenKind::AttrGroup)) {
      unsigned Group = 0;
      llvm::StringRef Number = Cursor.spelling().drop_front();
      if (!Number.getAsInteger(10, Group)) {
        auto It = AttributeGroups.find(Group);
        if (It != AttributeGroups.end())
          Attrs.append(It->second.begin(), It->second.end());
      }
      Cursor.advance();
      continue;
    }
    semir::AttributeId Attr = parseSingleAttribute(Cursor);
    if (Attr.isValid()) {
      Attrs.push_back(Attr);
      continue;
    }
    // Any token that parseSingleAttribute did not consume must be skipped.
    // Leaving a `{` in place here would spin forever when StopAtBrace is
    // false, which malformed parse trees can reach.
    if (!Cursor.atEnd())
      Cursor.advance();
  }
}

semir::AttributeId Sema::Impl::parseSingleAttribute(TokenCursor &Cursor) {
  if (Cursor.atEnd())
    return {};
  if (Cursor.at(TokenKind::String)) {
    std::string Text = unquote(Cursor.spelling());
    Cursor.advance();
    // A quoted attribute name may carry a quoted value: "name"="value".
    // Keep it as one string attribute rather than emitting both sides as
    // independent bare attributes.
    if (Cursor.consume(TokenKind::Equal) && Cursor.at(TokenKind::String)) {
      std::string Value = unquote(Cursor.spelling());
      Cursor.advance();
      Text += "=" + Value;
    }
    semir::Attribute Attr;
    Attr.Kind = semir::AttributeKind::String;
    Attr.Name = Module.Names.add(Text);
    return Module.Attributes.add(Attr);
  }
  if (!Cursor.at(TokenKind::Identifier) && !Cursor.at(TokenKind::AttrGroup))
    return {};
  TokenIndex AttributeLocation = Cursor.getIndex();
  std::string Name = Cursor.spelling().str();
  Cursor.advance();
  if (Name == "readwrite") {
    error(DiagnosticID::err_invalid_attribute, AttributeLocation,
          {"'readwrite' is not a valid LLVM 24 attribute; use memory(...)"});
    return {};
  }
  if (const DialectFeature *Feature = findDialectFeature(Name)) {
    if (!dialectFeatureAvailable(Name, ConfigData.getLLVMVersion(), channel()))
      error(DiagnosticID::err_feature_requires_llvm, AttributeLocation,
            {Name, std::to_string(Feature->RequiredMajor),
             std::to_string(ConfigData.getLLVMVersion())});
  }
  semir::Attribute Attr;
  Attr.Kind = semir::AttributeKind::Enum;
  Attr.Name = Module.Names.add(Name);
  if (Name == "uwtable") {
    Attr.Kind = semir::AttributeKind::UWTable;
    // Bare "uwtable" is the async form in LLVM 24. Zero means no unwind table
    // and would silently remove the information backtrace() relies on.
    Attr.Value = 2;
  } else if (Name == "denormal_fpenv")
    Attr.Kind = semir::AttributeKind::DenormalFPEnv;
  else if (Name == "dead_on_return")
    Attr.Kind = semir::AttributeKind::DeadOnReturn;
  auto ParseUnsigned = [&]() -> uint64_t {
    uint64_t Value = 0;
    if (Cursor.at(TokenKind::Integer))
      Cursor.spelling().getAsInteger(10, Value);
    Cursor.advance();
    return Value;
  };
  auto ParseUnsignedList = [&]() {
    llvm::SmallVector<uint64_t, 0> Values;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      if (Cursor.at(TokenKind::Integer))
        Values.push_back(ParseUnsigned());
      else
        Cursor.advance();
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    return Values;
  };
  if (Cursor.at(TokenKind::LParen)) {
    Cursor.advance();
    if (Name == "memory") {
      Attr.Kind = semir::AttributeKind::Memory;
      // Two bits per location in IRMemLocation order: argmem,
      // inaccessiblemem, errnomem, other, target_mem0, target_mem1.
      constexpr unsigned LocationCount = 6;
      uint32_t Effects = 0;
      auto ParseModRef = [&](llvm::StringRef Text, uint32_t &Info) -> bool {
        Info = llvm::StringSwitch<uint32_t>(Text)
                   .Case("none", 0)
                   .Case("read", 1)
                   .Case("write", 2)
                   .Case("readwrite", 3)
                   .Default(4);
        return Info != 4;
      };
      auto SetLocation = [&](unsigned Location, uint32_t Info) {
        Effects &= ~(3u << (Location * 2));
        Effects |= Info << (Location * 2);
      };
      auto ParseLocation = [&](llvm::StringRef Text,
                               unsigned &Location) -> bool {
        if (Text == "argmem")
          Location = 0;
        else if (Text == "inaccessiblemem")
          Location = 1;
        else if (Text == "errnomem")
          Location = 2;
        else if (Text == "othermem")
          Location = 3;
        else if (Text == "target_mem0")
          Location = 4;
        else if (Text == "target_mem1")
          Location = 5;
        else
          return false;
        return true;
      };
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        std::string Key = Cursor.spelling().str();
        Cursor.advance();
        uint32_t Info = 0;
        unsigned Location = 0;
        if (ParseModRef(Key, Info)) {
          for (unsigned I = 0; I != LocationCount; ++I)
            if ((Effects & (3u << (I * 2))) == 0)
              SetLocation(I, Info);
        } else if (ParseLocation(Key, Location) &&
                   Cursor.consume(TokenKind::Colon)) {
          std::string Access = Cursor.spelling().str();
          Cursor.advance();
          if (!ParseModRef(Access, Info))
            Info = 3;
          SetLocation(Location, Info);
        }
        Cursor.consume(TokenKind::Comma);
      }
      Attr.Data0 = Effects;
    } else if (Name == "captures") {
      Attr.Kind = semir::AttributeKind::Captures;
      uint32_t Other = 0;
      uint32_t Ret = 0;
      bool InRet = false;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        std::string Component = Cursor.spelling().str();
        Cursor.advance();
        if (Component == "ret" && Cursor.consume(TokenKind::Colon)) {
          InRet = true;
          continue;
        }
        uint32_t Bits = 0;
        if (Component == "none")
          Bits = 0;
        else if (Component == "address")
          Bits = 3;
        else if (Component == "address_is_null")
          Bits = 1;
        else if (Component == "provenance")
          Bits = 12;
        else if (Component == "read_provenance")
          Bits = 4;
        else if (Component == "all")
          Bits = 15;
        if (InRet)
          Ret |= Bits;
        else
          Other |= Bits;
        Cursor.consume(TokenKind::Comma);
      }
      Attr.Data0 = (Other << 4) | Ret;
    } else if (Name == "allocsize") {
      Attr.Kind = semir::AttributeKind::AllocSize;
      llvm::SmallVector<uint64_t, 0> Values = ParseUnsignedList();
      if (!Values.empty())
        Attr.Value = Values[0];
      if (Values.size() > 1)
        Attr.Values.push_back(Values[1]);
    } else if (Name == "vscale_range") {
      Attr.Kind = semir::AttributeKind::VScaleRange;
      llvm::SmallVector<uint64_t, 0> Values = ParseUnsignedList();
      if (!Values.empty())
        Attr.Value = Values[0];
      if (Values.size() > 1)
        Attr.Values.push_back(Values[1]);
    } else if (Name == "range") {
      Attr.Kind = semir::AttributeKind::Range;
      if (isTypeStart(Cursor.peek()))
        Attr.Type = parseType(Cursor);
      std::string Payload;
      bool PendingSign = false;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        TokenKind Kind = Cursor.peek().Kind;
        if (Kind == TokenKind::Comma) {
          Cursor.advance();
          continue;
        }
        if (Kind == TokenKind::Minus || Kind == TokenKind::Plus) {
          Payload += Cursor.spelling().str();
          PendingSign = true;
          Cursor.advance();
          continue;
        }
        if (!Payload.empty() && !PendingSign)
          Payload += ' ';
        Payload += Cursor.spelling().str();
        PendingSign = false;
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "allockind") {
      Attr.Kind = semir::AttributeKind::AllocKind;
      std::string Payload;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (!Payload.empty())
          Payload += ' ';
        if (Cursor.at(TokenKind::String))
          Payload += unquote(Cursor.spelling());
        else
          Payload += Cursor.spelling().str();
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "nofpclass") {
      Attr.Kind = semir::AttributeKind::NoFPClass;
      uint32_t Mask = 0;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        llvm::StringRef Component = Cursor.spelling();
        uint32_t Bits = llvm::StringSwitch<uint32_t>(Component)
                            .Case("snan", llvm::fcSNan)
                            .Case("qnan", llvm::fcQNan)
                            .Case("nan", llvm::fcNan)
                            .Case("ninf", llvm::fcNegInf)
                            .Case("nnorm", llvm::fcNegNormal)
                            .Case("nsub", llvm::fcNegSubnormal)
                            .Case("nzero", llvm::fcNegZero)
                            .Case("pzero", llvm::fcPosZero)
                            .Case("psub", llvm::fcPosSubnormal)
                            .Case("pnorm", llvm::fcPosNormal)
                            .Case("pinf", llvm::fcPosInf)
                            .Case("inf", llvm::fcInf)
                            .Case("norm", llvm::fcNormal)
                            .Case("sub", llvm::fcSubnormal)
                            .Case("zero", llvm::fcZero)
                            .Case("all", llvm::fcAllFlags)
                            .Default(0);
        Mask |= Bits;
        Cursor.advance();
      }
      Attr.Data0 = Mask;
    } else if (Name == "align") {
      Attr.Kind = semir::AttributeKind::Alignment;
      Attr.Value = ParseUnsigned();
      if (!isValidAlignment(Attr.Value)) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"alignment must be a non-zero power of two"});
        return {};
      }
    } else if (Name == "alignstack") {
      Attr.Kind = semir::AttributeKind::StackAlignment;
      Attr.Value = ParseUnsigned();
      if (!isValidAlignment(Attr.Value)) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"stack alignment must be a non-zero power of two"});
        return {};
      }
    } else if (Name == "dereferenceable") {
      Attr.Kind = semir::AttributeKind::Dereferenceable;
      Attr.Value = ParseUnsigned();
    } else if (Name == "dereferenceable_or_null") {
      Attr.Kind = semir::AttributeKind::DereferenceableOrNull;
      Attr.Value = ParseUnsigned();
    } else if (Name == "elementtype") {
      Attr.Kind = semir::AttributeKind::ElementType;
      if (isTypeStart(Cursor.peek()))
        Attr.Type = parseType(Cursor);
      if (!Attr.Type.isValid()) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"attribute '" + Name + "' requires a type"});
        return {};
      }
    } else if (Name == "initializes") {
      Attr.Kind = semir::AttributeKind::Initializes;
      std::string Payload;
      unsigned Depth = 0;
      while (!Cursor.atEnd()) {
        if (Cursor.at(TokenKind::RParen)) {
          if (Depth == 0)
            break;
          --Depth;
          Payload += ')';
        } else if (Cursor.at(TokenKind::LParen)) {
          ++Depth;
          Payload += '(';
        } else if (Cursor.at(TokenKind::Comma)) {
          Payload += ',';
        } else if (Cursor.at(TokenKind::Integer) ||
                   Cursor.at(TokenKind::Minus) || Cursor.at(TokenKind::Plus)) {
          Payload += Cursor.spelling().str();
        }
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "uwtable") {
      Attr.Kind = semir::AttributeKind::UWTable;
      // The bare spelling is the async form in LLVM 24; explicit sync/async
      // keep their spelling. Dropping it removes unwind tables that
      // backtrace() uses.
      Attr.Value = 2;
      if (Cursor.atKeyword("sync")) {
        Attr.Value = 1;
        Cursor.advance();
      } else if (Cursor.atKeyword("async")) {
        Attr.Value = 2;
        Cursor.advance();
      } else if (Cursor.consume(TokenKind::LParen)) {
        if (Cursor.atKeyword("sync"))
          Attr.Value = 1;
        else if (Cursor.atKeyword("async"))
          Attr.Value = 2;
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen))
          Cursor.advance();
        Cursor.consume(TokenKind::RParen);
      }
      if (Cursor.at(TokenKind::RParen))
        Cursor.advance();
    } else if (Name == "denormal_fpenv") {
      Attr.Kind = semir::AttributeKind::DenormalFPEnv;
      std::string Payload;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (!Payload.empty() && Cursor.at(TokenKind::Comma))
          Payload += ',';
        else if (Cursor.at(TokenKind::Colon))
          Payload += ':';
        else if (Cursor.at(TokenKind::Pipe))
          Payload += '|';
        else if (!Cursor.at(TokenKind::Comma))
          Payload += Cursor.spelling().str();
        Cursor.advance();
      }
      Attr.Text = Module.Names.add(Payload);
    } else if (Name == "dead_on_return") {
      Attr.Kind = semir::AttributeKind::DeadOnReturn;
      if (Cursor.at(TokenKind::Integer)) {
        Attr.Value = ParseUnsigned();
        Attr.Values.push_back(1);
      }
    } else if (Name == "byval" || Name == "byref" || Name == "sret" ||
               Name == "preallocated" || Name == "inalloca") {
      Attr.Kind = Name == "byval"      ? semir::AttributeKind::ByVal
                  : Name == "byref"    ? semir::AttributeKind::ByRef
                  : Name == "sret"     ? semir::AttributeKind::StructRet
                  : Name == "inalloca" ? semir::AttributeKind::InAlloca
                                       : semir::AttributeKind::Preallocated;
      if (isTypeStart(Cursor.peek())) {
        Attr.Type = parseType(Cursor);
        Attr.Types.push_back(Attr.Type);
      }
      if (!Attr.Type.isValid()) {
        error(DiagnosticID::err_invalid_attribute, AttributeLocation,
              {"attribute '" + Name + "' requires a type"});
        return {};
      }
      // Optional trailing alignment operand.
      if (Cursor.consume(TokenKind::Comma))
        Attr.Value = ParseUnsigned();
    } else {
      // Preserve unknown parenthesized payloads instead of silently dropping
      // them. Known LLVM attributes use the structured kinds above.
      std::string Payload;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (!Payload.empty())
          Payload += ' ';
        Payload += Cursor.spelling().str();
        Cursor.advance();
      }
      Attr.Kind = semir::AttributeKind::String;
      Attr.Name = Module.Names.add(Name + "=" + Payload);
    }
    Cursor.consume(TokenKind::RParen);
    return Module.Attributes.add(Attr);
  }
  if (Name == "byval" || Name == "byref" || Name == "sret" ||
      Name == "preallocated" || Name == "inalloca" || Name == "elementtype") {
    error(DiagnosticID::err_invalid_attribute, AttributeLocation,
          {"attribute '" + Name + "' requires a type"});
    return {};
  }
  if (Name == "align" && Cursor.at(TokenKind::Integer)) {
    Attr.Kind = semir::AttributeKind::Alignment;
    Attr.Value = ParseUnsigned();
    if (!isValidAlignment(Attr.Value)) {
      error(DiagnosticID::err_invalid_attribute, AttributeLocation,
            {"alignment must be a non-zero power of two"});
      return {};
    }
    return Module.Attributes.add(Attr);
  }
  if (Cursor.consume(TokenKind::Equal)) {
    if (Cursor.at(TokenKind::String)) {
      std::string Value = unquote(Cursor.spelling());
      Attr.Kind = semir::AttributeKind::String;
      Attr.Name = Module.Names.add(Name + "=" + Value);
      Cursor.advance();
    } else if (Cursor.at(TokenKind::Integer)) {
      Cursor.spelling().getAsInteger(10, Attr.Value);
      Attr.Kind = semir::AttributeKind::Integer;
      Cursor.advance();
    }
  }
  return Module.Attributes.add(Attr);
}

void Sema::Impl::parseFunctionHeader(NodeId Node, FunctionInfo &Info) {
  TokenCursor Cursor(this->syntax().Tokens,
                     this->syntax().Tree.getTokenIndex(Node),
                     this->syntax().Tree.getEndTokenIndex(Node));
  bool IsDefinition =
      this->syntax().Tree.getNodeKind(Node) == NodeKind::FunctionDefinition;
  bool IsPublic = Cursor.consumeKeyword("pub");
  if (!Cursor.consumeKeyword(IsDefinition ? "define" : "declare")) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {IsDefinition ? "define" : "declare", Cursor.spelling().str()});
    return;
  }

  semir::Linkage Linkage = semir::Linkage::External;
  semir::Visibility Visibility = semir::Visibility::Default;
  semir::DLLStorageClass DllStorage = semir::DLLStorageClass::Default;
  bool DsoLocal = false;
  parseLinkageAndVisibility(Cursor, Linkage, Visibility, DllStorage, DsoLocal);

  semir::CallingConv Cc = semir::CallingConv::C;
  while (!Cursor.atEnd()) {
    llvm::StringRef Convention = Cursor.spelling();
    if (Convention == "cc") {
      Cursor.advance();
      uint64_t Value = 0;
      Cursor.spelling().getAsInteger(10, Value);
      Cc = static_cast<semir::CallingConv>(Value);
      Cursor.advance();
      continue;
    }
    auto Named = llvm::StringSwitch<std::optional<unsigned>>(Convention)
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
    if (!Named) {
      // An identifier between the linkage and the return type that looks like
      // a calling convention is a misspelling. Do not silently fall back to
      // ccc, but do not treat type spellings such as x86_amx as conventions.
      bool LooksLikeCallingConv =
          Convention.ends_with("cc") || Convention.ends_with("ccx");
      if (Cursor.at(TokenKind::Identifier) && LooksLikeCallingConv &&
          !isAttributeKeyword(Convention) && !isTypeKeyword(Convention) &&
          isTypeStart(Cursor.peek()))
        error(DiagnosticID::err_invalid_instruction, Cursor.getIndex(),
              {"unknown calling convention '" + Convention.str() + "'"});
      break;
    }
    Cc = static_cast<semir::CallingConv>(*Named);
    Cursor.advance();
  }

  auto ConsumeAttributeNodes =
      [&](llvm::SmallVectorImpl<semir::AttributeId> &Attributes,
          bool StopAtBrace) -> bool {
    for (NodeId Child : this->syntax().Tree.children(Node)) {
      if (this->syntax().Tree.getNodeKind(Child) != NodeKind::AttributeList)
        continue;
      if (Cursor.getIndex().getRawEncoding() <
              this->syntax().Tree.getTokenIndex(Child).getRawEncoding() ||
          Cursor.getIndex().getRawEncoding() >
              this->syntax().Tree.getEndTokenIndex(Child).getRawEncoding())
        continue;
      TokenCursor AttributeCursor(this->syntax().Tokens,
                                  this->syntax().Tree.getTokenIndex(Child),
                                  this->syntax().Tree.getEndTokenIndex(Child));
      parseAttributes(AttributeCursor, Attributes, StopAtBrace);
      Cursor.advanceTo(TokenIndex(
          this->syntax().Tree.getEndTokenIndex(Child).getRawEncoding() + 1));
      return true;
    }
    return false;
  };

  uint8_t HeaderUnnamedAddr = 0;
  while (!Cursor.atEnd()) {
    if (Cursor.atKeyword("unnamed_addr")) {
      HeaderUnnamedAddr = 1;
      Cursor.advance();
    } else if (Cursor.atKeyword("local_unnamed_addr")) {
      HeaderUnnamedAddr = 2;
      Cursor.advance();
    } else {
      break;
    }
  }

  llvm::SmallVector<semir::AttributeId, 0> ReturnAttrs;
  if (!ConsumeAttributeNodes(ReturnAttrs, false)) {
    while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
           !isTypeStart(Cursor.peek())) {
      semir::AttributeId Attr = parseSingleAttribute(Cursor);
      if (Attr.isValid())
        ReturnAttrs.push_back(Attr);
    }
    // Attribute keywords can also precede the type; parse them conservatively.
    while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
           !isIntegerTypeName(Cursor.spelling()) &&
           !isFloatTypeName(Cursor.spelling()) && Cursor.spelling() != "void" &&
           Cursor.spelling() != "ptr" && Cursor.spelling() != "label" &&
           Cursor.spelling() != "token" && Cursor.spelling() != "metadata") {
      semir::AttributeId Attr = parseSingleAttribute(Cursor);
      if (Attr.isValid())
        ReturnAttrs.push_back(Attr);
      else
        break;
    }
  }

  if (Cursor.atEnd()) {
    error(DiagnosticID::err_unexpected_eof, Cursor.getIndex());
    return;
  }
  NodeId ReturnTypeNode;
  for (NodeId Child : this->syntax().Tree.children(Node)) {
    if (this->syntax().Tree.getNodeKind(Child) != NodeKind::Type)
      continue;
    ReturnTypeNode = Child;
  }
  if (ReturnTypeNode.isValid())
    Cursor = TokenCursor(this->syntax().Tokens,
                         this->syntax().Tree.getTokenIndex(ReturnTypeNode),
                         this->syntax().Tree.getEndTokenIndex(Node));
  TokenIndex ReturnTypeLocation = Cursor.getIndex();
  semir::TypeId ReturnType = parseType(Cursor);
  validateRuntimeType(ReturnType, Cursor.getIndex());
  if (!Cursor.at(TokenKind::GlobalName)) {
    error(DiagnosticID::err_expected_global, Cursor.getIndex());
    return;
  }
  std::string Name = stripSigil(Cursor.spelling());
  TokenIndex NameIndex = Cursor.getIndex();
  if (llvm::StringRef(Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, NameIndex, {Name});
  if (llvm::StringRef(Name).starts_with("llvm.")) {
    llvm::Intrinsic::ID Intrinsic = llvm::Intrinsic::lookupIntrinsicID(Name);
    if (Intrinsic == llvm::Intrinsic::not_intrinsic) {
      error(DiagnosticID::err_invalid_intrinsic, NameIndex, {Name});
    } else {
      llvm::StringRef Triple = Options.TargetTriple;
      auto CheckTarget = [&](llvm::StringRef Prefix, llvm::StringRef Arch) {
        if (llvm::StringRef(Name).starts_with(Prefix) &&
            !Triple.starts_with(Arch))
          error(DiagnosticID::err_invalid_intrinsic, NameIndex,
                {Name + " is not available for target " + Triple.str()});
      };
      CheckTarget("llvm.x86.", "x86_64");
      CheckTarget("llvm.aarch64.", "aarch64");
      CheckTarget("llvm.riscv.", "riscv");
    }
  }
  if (GlobalNames.count(Name) || AliasNames.contains(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  Cursor.advance();
  // Template arguments on a definition are not part of ordinary function
  // syntax; skip them and diagnose later in the template path.
  if (Cursor.at(TokenKind::Less)) {
    unsigned Depth = 0;
    do {
      if (Cursor.at(TokenKind::Less))
        ++Depth;
      else if (Cursor.at(TokenKind::Greater))
        --Depth;
      Cursor.advance();
    } while (!Cursor.atEnd() && Depth != 0);
  }

  llvm::SmallVector<semir::TypeId, 0> ParamTypes;
  llvm::SmallVector<std::string, 0> ParamNames;
  llvm::SmallVector<TokenIndex, 0> ParamLocations;
  llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0> ParamAttrs;
  bool VarArg = false;
  NodeId ParameterListNode;
  for (NodeId Child : this->syntax().Tree.children(Node))
    if (this->syntax().Tree.getNodeKind(Child) == NodeKind::ParameterList)
      ParameterListNode = Child;
  if (ParameterListNode.isValid()) {
    if (!expect(Cursor, TokenKind::LParen, "("))
      return;
    for (uint32_t I = this->syntax()
                          .Tree.getTokenIndex(ParameterListNode)
                          .getRawEncoding();
         I <= this->syntax()
                  .Tree.getEndTokenIndex(ParameterListNode)
                  .getRawEncoding();
         ++I)
      if (this->syntax().Tokens.getToken(TokenIndex(I)).Kind ==
          TokenKind::Ellipsis)
        VarArg = true;
    for (NodeId Parameter : this->syntax().Tree.children(ParameterListNode)) {
      if (this->syntax().Tree.getNodeKind(Parameter) != NodeKind::Parameter)
        continue;
      llvm::SmallVector<semir::AttributeId, 0> Attrs;
      NodeId TypeNode;
      for (NodeId Child : this->syntax().Tree.children(Parameter)) {
        NodeKind Kind = this->syntax().Tree.getNodeKind(Child);
        if (Kind == NodeKind::AttributeList) {
          TokenCursor AttributeCursor(
              this->syntax().Tokens, this->syntax().Tree.getTokenIndex(Child),
              this->syntax().Tree.getEndTokenIndex(Child));
          parseAttributes(AttributeCursor, Attrs, false);
        } else if (Kind == NodeKind::Type) {
          if (this->syntax().Tree.getTokenIndex(Child) ==
              this->syntax().Tree.getTokenIndex(Parameter))
            TypeNode = Child;
        }
      }
      semir::TypeId ParamType = Module.VoidType;
      if (TypeNode.isValid()) {
        TokenCursor TypeCursor(this->syntax().Tokens,
                               this->syntax().Tree.getTokenIndex(TypeNode),
                               this->syntax().Tree.getEndTokenIndex(TypeNode));
        ParamType = parseType(TypeCursor);
      }
      std::string ParamName;
      // The parameter name follows the type and any attributes. Type names
      // and typed attribute payloads are also LocalName tokens, so only
      // accept a LocalName at the top level after the type.
      uint32_t NameStart =
          this->syntax().Tree.getTokenIndex(Parameter).getRawEncoding();
      if (TypeNode.isValid())
        NameStart =
            this->syntax().Tree.getEndTokenIndex(TypeNode).getRawEncoding() + 1;
      unsigned NameDepth = 0;
      for (uint32_t I = NameStart;
           I <=
           this->syntax().Tree.getEndTokenIndex(Parameter).getRawEncoding();
           ++I) {
        TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
        if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket) {
          ++NameDepth;
          continue;
        }
        if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket) {
          if (NameDepth != 0)
            --NameDepth;
          continue;
        }
        if (Kind == TokenKind::LocalName && NameDepth == 0)
          ParamName =
              stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(I)));
      }
      validateRuntimeType(ParamType, Cursor.getIndex());
      ParamTypes.push_back(ParamType);
      ParamNames.push_back(ParamName);
      ParamLocations.push_back(
          TypeNode.isValid() ? this->syntax().Tree.getTokenIndex(TypeNode)
                             : this->syntax().Tree.getTokenIndex(Parameter));
      ParamAttrs.push_back(std::move(Attrs));
    }
    Cursor.advanceTo(TokenIndex(this->syntax()
                                    .Tree.getEndTokenIndex(ParameterListNode)
                                    .getRawEncoding() +
                                1));
  } else if (expect(Cursor, TokenKind::LParen, "(")) {
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      if (Cursor.at(TokenKind::Ellipsis)) {
        VarArg = true;
        Cursor.advance();
        break;
      }
      llvm::SmallVector<semir::AttributeId, 0> Attrs;
      while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
             !isTypeKeyword(Cursor.spelling()))
        if (semir::AttributeId Attr = parseSingleAttribute(Cursor);
            Attr.isValid())
          Attrs.push_back(Attr);
      TokenIndex ParamTypeLocation = Cursor.getIndex();
      semir::TypeId ParamType = parseType(Cursor);
      while (!Cursor.atEnd() && isAttributeKeyword(Cursor.spelling()) &&
             !Cursor.at(TokenKind::LocalName) &&
             !isTypeKeyword(Cursor.spelling())) {
        if (semir::AttributeId Attr = parseSingleAttribute(Cursor);
            Attr.isValid())
          Attrs.push_back(Attr);
        else
          break;
      }
      std::string ParamName;
      if (Cursor.at(TokenKind::LocalName)) {
        ParamName = stripSigil(Cursor.spelling());
        Cursor.advance();
      }
      validateRuntimeType(ParamType, Cursor.getIndex());
      ParamTypes.push_back(ParamType);
      ParamNames.push_back(ParamName);
      ParamLocations.push_back(ParamTypeLocation);
      ParamAttrs.push_back(std::move(Attrs));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    expect(Cursor, TokenKind::RParen, ")");
  }

  // Parameters, instruction results, and block labels share LLVM's single
  // local value namespace. Reject duplicates at the signature instead of
  // letting the later definition silently shadow the earlier one.
  llvm::StringSet<> SeenParamNames;
  for (size_t I = 0; I != ParamNames.size(); ++I) {
    if (ParamNames[I].empty() || SeenParamNames.insert(ParamNames[I]).second)
      continue;
    TokenIndex Location =
        I < ParamLocations.size() ? ParamLocations[I] : NameIndex;
    error(DiagnosticID::err_duplicate_definition, Location, {ParamNames[I]});
  }

  semir::TypeId FunctionType =
      Module.Types.addFunction(ReturnType, ParamTypes, VarArg);
  // LLVM rejects label and metadata returns and void, label, and function
  // parameters. Diagnose them at the signature instead of letting the type
  // builder or lowering assert.
  validateTypePosition(ReturnType, TypePosition::Return, ReturnTypeLocation);
  for (size_t I = 0; I != ParamTypes.size(); ++I)
    if (I < ParamLocations.size())
      validateTypePosition(ParamTypes[I], TypePosition::Parameter,
                           ParamLocations[I]);
  if (llvm::StringRef(Name).starts_with("llvm."))
    validateIntrinsicSignature(FunctionType, Name, NameIndex);
  semir::Function Function;
  Function.Name = Module.Names.add(Name);
  Function.Type = FunctionType;
  Function.Link = Linkage;
  Function.Vis = Visibility;
  Function.DLLStorage = DllStorage;
  Function.CC = Cc;
  Function.IsDeclaration = !IsDefinition;
  Function.IsExternal = !IsDefinition;
  Function.IsExported = IsPublic;
  Function.DsoLocal = DsoLocal;
  Function.UnnamedAddr = HeaderUnnamedAddr;
  Function.ReturnAttributes = std::move(ReturnAttrs);
  {
    SourceLocation SourceLocation = this->syntax().Tokens.getLocation(
        this->syntax().Tree.getTokenIndex(Node));
    LineCol LineCol = SourceManagerRef.getLineCol(SourceLocation);
    Function.DebugLine = LineCol.Line;
    Function.DebugColumn = LineCol.Column;
    Function.DebugSource = SourceLocation;
  }

  if (ImportedSymbols.contains(Name)) {
    error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    return;
  }
  if (!FunctionNames.count(Name)) {
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    FunctionNames[Name] = Id;
    Info.ID = Id;
  } else {
    Info.ID = FunctionNames[Name];
    semir::Function &Existing = Module.Functions[Info.ID.getRawEncoding()];
    if (Existing.IsDeclaration && Existing.IsExternal) {
      // The definition supersedes the forward declaration. Replace the whole
      // record so attributes, metadata attachments, linkage properties, and
      // the signature all come from the definition instead of leaking from
      // the declaration.
      Existing = Function;
    } else {
      error(DiagnosticID::err_duplicate_definition, NameIndex, {Name});
    }
  }

  semir::Function &Stored = Module.Functions[Info.ID.getRawEncoding()];
  for (size_t I = 0; I != ParamTypes.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, ParamTypes[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add(ParamNames[I]));
    Stored.ParamAttributes.push_back(std::move(ParamAttrs[I]));
    Info.ParamNames.push_back(std::move(ParamNames[I]));
  }

  // Function-level attributes and trailing syntax.
  while (!Cursor.atEnd() && !(IsDefinition && Cursor.at(TokenKind::LBrace))) {
    if (ConsumeAttributeNodes(Stored.Attributes, IsDefinition))
      continue;
    if (Cursor.atKeyword("fastmath") &&
        Cursor.peek(1).Kind == TokenKind::LParen) {
      uint16_t Flags = 0;
      parseFastMath(Cursor, Flags);
      Stored.HasFastMathDefaults = true;
      Stored.FastMathFlags = Flags;
      continue;
    }
    if (Cursor.atKeyword("align") &&
        (Cursor.peek(1).Kind == TokenKind::Integer ||
         Cursor.peek(1).Kind == TokenKind::LParen)) {
      // Function alignment is a function property in LLVM, not an attribute.
      semir::AttributeId Attr = parseSingleAttribute(Cursor);
      if (Attr.isValid())
        Stored.Alignment = Module.Attributes.get(Attr).Value;
      continue;
    }
    if (Cursor.atKeyword("prefalign") &&
        Cursor.peek(1).Kind == TokenKind::LParen) {
      // Preferred alignment is a function property in LLVM, not an attribute.
      TokenIndex Location = Cursor.getIndex();
      Cursor.advance(2);
      uint64_t Value = 0;
      bool Parsed = Cursor.at(TokenKind::Integer) &&
                    !Cursor.spelling().getAsInteger(10, Value);
      if (Cursor.at(TokenKind::Integer))
        Cursor.advance();
      Cursor.consume(TokenKind::RParen);
      if (!Parsed || !isValidAlignment(Value))
        error(DiagnosticID::err_invalid_attribute, Location,
              {"preferred alignment must be a non-zero power of two"});
      else
        Stored.PreferredAlignment = Value;
      continue;
    }
    if (Cursor.at(TokenKind::AttrGroup) || Cursor.at(TokenKind::String) ||
        (Cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(Cursor.spelling()))) {
      llvm::SmallVector<semir::AttributeId, 0> Parsed;
      parseAttributes(Cursor, Parsed, IsDefinition);
      Stored.Attributes.append(Parsed.begin(), Parsed.end());
      continue;
    }
    if (Cursor.atKeyword("addrspace")) {
      Cursor.advance();
      expect(Cursor, TokenKind::LParen, "(");
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        Stored.AddressSpace = static_cast<uint32_t>(Value);
        Cursor.advance();
      }
      expect(Cursor, TokenKind::RParen, ")");
      continue;
    }
    if (Cursor.atKeyword("section")) {
      Cursor.advance();
      Stored.Section = Module.Names.add(parseString(Cursor));
      continue;
    }
    if (Cursor.atKeyword("partition")) {
      Cursor.advance();
      Stored.Partition = Module.Names.add(parseString(Cursor));
      continue;
    }
    if (Cursor.atKeyword("comdat")) {
      Cursor.advance();
      if (Cursor.at(TokenKind::LParen)) {
        Cursor.advance();
        std::string Comdat = stripSigil(Cursor.spelling());
        Cursor.advance();
        Cursor.consume(TokenKind::RParen);
        Stored.Comdat = Module.Names.add(Comdat);
      } else {
        Stored.Comdat = Module.Names.add(stripSigil(Cursor.spelling()));
        Cursor.advance();
      }
      continue;
    }
    if (Cursor.atKeyword("unnamed_addr")) {
      Stored.UnnamedAddr = 1;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("local_unnamed_addr")) {
      Stored.UnnamedAddr = 2;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("dso_local")) {
      Stored.DsoLocal = true;
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("dso_preemptable")) {
      Stored.DsoLocal = false;
      Cursor.advance();
      continue;
    }
    if (Cursor.at(TokenKind::MetadataName)) {
      parseMetadataAttachment(Cursor, Stored.MetadataAttachments);
      continue;
    }
    if (Cursor.atKeyword("gc")) {
      Cursor.advance();
      if (Cursor.at(TokenKind::String))
        Stored.GC = Module.Names.add(unquote(Cursor.spelling()));
      Cursor.advance();
      continue;
    }
    if (Cursor.atKeyword("prefix") || Cursor.atKeyword("prologue")) {
      bool Prefix = Cursor.atKeyword("prefix");
      Cursor.advance();
      auto Constant = parseTypedConstant(Cursor);
      if (Prefix)
        Stored.PrefixData = Constant.second;
      else
        Stored.PrologueData = Constant.second;
      continue;
    }
    if (Cursor.atKeyword("personality")) {
      Cursor.advance();
      // The personality is a full typed constant, not a name. Parsing only up
      // to the next global name used to swallow `ptr null` and bind whatever
      // symbol followed it, such as the first callee in the body.
      TokenIndex PersonalityLocation = Cursor.getIndex();
      auto Personality = parseTypedConstant(Cursor);
      if (!Personality.first.isValid()) {
        error(DiagnosticID::err_invalid_constant, PersonalityLocation,
              {"personality expects a typed constant"});
      } else if (Module.Types.get(Personality.first).Kind !=
                 semir::TypeKind::Pointer) {
        error(DiagnosticID::err_invalid_constant, PersonalityLocation,
              {"personality must have pointer type"});
      } else if (Personality.second.isValid()) {
        const semir::Constant &Record =
            Module.Constants.get(Personality.second);
        if (Record.Kind == semir::ConstantKind::Null) {
          Stored.PersonalityIsNull = true;
        } else if (Record.Kind == semir::ConstantKind::Function) {
          Stored.Personality = Module.Functions[Record.Data0].Name;
        } else {
          error(DiagnosticID::err_invalid_constant, PersonalityLocation,
                {"personality must be a function or null"});
        }
      }
      continue;
    }
    if (Cursor.atKeyword("readwrite")) {
      error(DiagnosticID::err_invalid_attribute, Cursor.getIndex(),
            {"'readwrite' is not a valid LLVM 24 attribute; use memory(...)"});
      Cursor.advance();
      continue;
    }
    Cursor.advance();
  }

  // Function alignment is a function property in LLVM, not an attribute, so
  // move it out of the attribute list before lowering.
  for (size_t I = 0; I != Stored.Attributes.size();) {
    const semir::Attribute &Attr = Module.Attributes.get(Stored.Attributes[I]);
    if (Attr.Kind != semir::AttributeKind::Alignment) {
      ++I;
      continue;
    }
    Stored.Alignment = Attr.Value;
    Stored.Attributes.erase(Stored.Attributes.begin() + I);
  }

  if (Stored.DLLStorage != semir::DLLStorageClass::Default) {
    if (Linkage == semir::Linkage::Internal ||
        Linkage == semir::Linkage::Private)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"local linkage cannot have a DLL storage class"});
    else if (Stored.DLLStorage == semir::DLLStorageClass::Import &&
             IsDefinition)
      error(DiagnosticID::err_invalid_instruction, NameIndex,
            {"dllimport requires a function declaration"});
  }
  validateAttributePlacement(Stored.ReturnAttributes, AttributePosition::Return,
                             NameIndex);
  for (const auto &ParameterAttributes : Stored.ParamAttributes)
    validateAttributePlacement(ParameterAttributes,
                               AttributePosition::Parameter, NameIndex);
  validateAttributePlacement(Stored.Attributes, AttributePosition::Function,
                             NameIndex);
  validateTargetAttributeTargets(Stored.ReturnAttributes, NameIndex);
  validateTargetAttributeTargets(Stored.Attributes, NameIndex);
  for (const auto &ParameterAttributes : Stored.ParamAttributes)
    validateTargetAttributeTargets(ParameterAttributes, NameIndex);
  applyLLVMTargetAttributes(Stored);

  bool StrictFp = false;
  for (semir::AttributeId Id : Stored.Attributes)
    if (Module.Names.get(Module.Attributes.get(Id).Name) == "strictfp")
      StrictFp = true;
  if (StrictFp && Stored.HasFastMathDefaults) {
    error(DiagnosticID::err_conflicting_attributes, Node,
          {"strictfp", "fastmath"});
    Stored.HasFastMathDefaults = false;
    Stored.FastMathFlags = 0;
  }

  if (IsDefinition) {
    if (!Cursor.at(TokenKind::LBrace)) {
      error(DiagnosticID::err_expected_token, Cursor.getIndex(),
            {"{", Cursor.spelling().str()});
      Info.HasBody = false;
    } else {
      Info.BodyOpen = Cursor.getIndex();
      Info.BodyEnd = this->syntax().Tree.getEndTokenIndex(Node);
      Info.HasBody = true;
    }
  }

  if (hasAttribute(Node, "c_export")) {
    if (!IsDefinition)
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_export] requires a function definition"});
    else if (Linkage == semir::Linkage::Internal ||
             Linkage == semir::Linkage::Private)
      error(DiagnosticID::err_c_abi, Node,
            {"#[c_export] requires external linkage"});
    else {
      std::string Cname = getAttributeString(Node, "c_export");
      if (Cname.empty() || Cname == "c_export")
        Cname = Module.Names.get(Stored.Name).str();
      if (!isValidCName(Cname)) {
        error(DiagnosticID::err_c_abi, Node,
              {"invalid C export name '" + Cname + "'"});
      } else if (CLinkNames.count(Cname)) {
        error(
            DiagnosticID::err_c_abi, Node,
            {"C name '" + Cname + "' is already used by " + CLinkNames[Cname]});
      } else if (auto Clash = CIdentifierNames.find(Cname);
                 Clash != CIdentifierNames.end()) {
        error(DiagnosticID::err_c_abi, Node,
              {"C name '" + Cname + "' is already used by " + Clash->second});
      } else {
        CLinkNames[Cname] = "another exported symbol";
        Stored.HasCExport = true;
        Module.HasCExports = true;
        if (Cname != Module.Names.get(Stored.Name))
          Stored.CExportName = Module.Names.add(Cname);
      }
    }
  }
  if (hasAttribute(Node, "target")) {
    if (!IsDefinition)
      error(DiagnosticID::err_target_attribute, Node,
            {"#[target] is only allowed on function definitions"});
    else if (Stored.HasCExport)
      error(DiagnosticID::err_target_attribute, Node,
            {"#[target] cannot be combined with #[c_export]"});
    else {
      parseTargetAttribute(Node, Stored);
      validateTargetSettings(Node, Stored);
    }
  }
  llvm::StringRef TargetTriple = Options.TargetTriple;
  for (semir::AttributeId Attribute : Stored.Attributes) {
    llvm::StringRef Name =
        Module.Names.get(Module.Attributes.get(Attribute).Name);
    auto CheckTarget = [&](llvm::StringRef Prefix, llvm::StringRef Expected) {
      if (Name.starts_with(Prefix) && !TargetTriple.starts_with(Expected))
        error(DiagnosticID::err_target_attribute, Node,
              {"attribute '" + Name.str() + "' is not valid for target '" +
               TargetTriple.str() + "'"});
    };
    CheckTarget("aarch64_", "aarch64");
    CheckTarget("x86_", "x86_64");
    CheckTarget("riscv_", "riscv");
    CheckTarget("amdgpu_", "amdgcn");
  }
  applyDefaultAttributes(Stored);
  getCImporter().addTargetExtensionAttributes(Stored);
}

void Sema::Impl::applyDefaultAttributes(semir::Function &Function,
                                        bool CImport) {
  auto Add = [&](llvm::StringRef Name) {
    for (semir::AttributeId Id : Function.Attributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return;
    semir::Attribute Attr;
    Attr.Kind = semir::AttributeKind::Enum;
    Attr.Name = Module.Names.add(Name);
    Function.Attributes.push_back(Module.Attributes.add(Attr));
  };
  auto Find = [&](llvm::StringRef Name) {
    for (semir::AttributeId Id : Function.Attributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return true;
    return false;
  };
  auto AddTo = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                   llvm::StringRef Name) {
    for (semir::AttributeId Id : Attrs)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return;
    semir::Attribute Attr;
    Attr.Kind = semir::AttributeKind::Enum;
    Attr.Name = Module.Names.add(Name);
    Attrs.push_back(Module.Attributes.add(Attr));
  };
  bool NoDefaults = Find("no_default_attributes");
  bool MayUnwind = Find("may_unwind");
  Function.MayUnwind = MayUnwind;
  Function.NoDefaultAttributes = NoDefaults;
  if (!Function.IsDeclaration) {
    if (Options.OptLevel == "0") {
      // alwaysinline and noinline are mutually exclusive, and clang keeps
      // alwaysinline functions optimizable at -O0 so the always inliner can
      // still process them.
      if (!Find("alwaysinline")) {
        Add("optnone");
        Add("noinline");
      }
    } else if (Options.OptLevel == "s") {
      Add("optsize");
    } else if (Options.OptLevel == "z") {
      Add("minsize");
    }
  }
  if (Find("nounwind") && MayUnwind)
    Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                       SourceLocation(), {"nounwind", "may_unwind"});
  auto HasAttributeName = [&](llvm::ArrayRef<semir::AttributeId> Attrs,
                              llvm::StringRef Name) {
    for (semir::AttributeId Id : Attrs)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == Name)
        return true;
    return false;
  };
  if (HasAttributeName(Function.ReturnAttributes, "noundef") &&
      HasAttributeName(Function.ReturnAttributes, "maybe_undef"))
    Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                       SourceLocation(), {"noundef", "maybe_undef"});
  for (llvm::ArrayRef<semir::AttributeId> Attrs : Function.ParamAttributes)
    if (HasAttributeName(Attrs, "noundef") &&
        HasAttributeName(Attrs, "maybe_undef"))
      Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                         SourceLocation(), {"noundef", "maybe_undef"});
  if (Options.DefaultNounwind && !NoDefaults && !MayUnwind)
    Add("nounwind");
  if (Options.DefaultNoundef && !NoDefaults &&
      (!Function.IsDeclaration || CImport)) {
    // `noundef` describes a value, so a void return has nothing to annotate
    // and LLVM rejects the attribute there.
    bool ReturnIsVoid = true;
    if (Function.Type.isValid()) {
      semir::TypeId ReturnType(Module.Types.get(Function.Type).Data0);
      ReturnIsVoid = !ReturnType.isValid() ||
                     Module.Types.get(ReturnType).Kind == semir::TypeKind::Void;
    }
    bool MaybeUndef = false;
    for (semir::AttributeId Id : Function.ReturnAttributes)
      if (Module.Names.get(Module.Attributes.get(Id).Name) == "maybe_undef")
        MaybeUndef = true;
    if (!MaybeUndef && !ReturnIsVoid)
      AddTo(Function.ReturnAttributes, "noundef");
    for (size_t I = 0; I != Function.ParamAttributes.size(); ++I) {
      bool ParamMaybeUndef = false;
      for (semir::AttributeId Id : Function.ParamAttributes[I])
        if (Module.Names.get(Module.Attributes.get(Id).Name) == "maybe_undef")
          ParamMaybeUndef = true;
      if (!ParamMaybeUndef)
        AddTo(Function.ParamAttributes[I], "noundef");
    }
  }
  auto RemovePseudo = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs) {
    for (size_t I = 0; I != Attrs.size();) {
      llvm::StringRef Name =
          Module.Names.get(Module.Attributes.get(Attrs[I]).Name);
      if (Name == "may_unwind" || Name == "maybe_undef" ||
          Name == "no_default_attributes")
        Attrs.erase(Attrs.begin() + I);
      else
        ++I;
    }
  };
  RemovePseudo(Function.Attributes);
  RemovePseudo(Function.ReturnAttributes);
  for (auto &Attrs : Function.ParamAttributes)
    RemovePseudo(Attrs);
}

void Sema::Impl::parseFunctionBody(FunctionInfo &Info) {
  semir::Function &Function = Module.Functions[Info.ID.getRawEncoding()];
  NodeId Item = Info.Node;
  NamedValues.clear();
  NamedBlocks.clear();
  NamedBlockLabels.clear();
  semir::FunctionId SavedFunction = CurrentFunction;
  CurrentFunction = Info.ID;
  llvm::scope_exit RestoreFunction([&] { CurrentFunction = SavedFunction; });
  size_t SavedConstScopes = LocalConstScopes.size();
  LocalConstScopes.push_back(ConstScope{});
  llvm::scope_exit RestoreConstScopes(
      [&] { LocalConstScopes.resize(SavedConstScopes); });
  evaluateFunctionConstants(Info);

  // Add argument names before instructions.
  for (size_t I = 0; I != Info.ParamNames.size(); ++I) {
    if (!Info.ParamNames[I].empty() && I < Function.Params.size())
      NamedValues[Info.ParamNames[I]] = Function.Params[I];
  }

  // Pre-register blocks so forward branches and phi nodes resolve.
  const ParseTree &Tree = this->syntax().Tree;
  const TokenizedBuffer &Tokens = this->syntax().Tokens;
  auto BlockLabelName = [&](NodeId Block) -> std::string {
    TokenIndex LabelIndex = Tree.getTokenIndex(Block);
    bool HasLabel =
        LabelIndex.getRawEncoding() + 1 < Tokens.size() &&
        Tokens.getToken(TokenIndex(LabelIndex.getRawEncoding() + 1)).Kind ==
            TokenKind::Colon;
    if (!HasLabel)
      return {};
    return stripSigil(Tokens.getSpelling(LabelIndex));
  };
  struct BlockEntry {
    NodeId Child;
    semir::BlockId Block;
  };
  llvm::SmallVector<BlockEntry, 0> Blocks;
  NamedBlockLabels.reserve(Tree.getChildCount(Item));
  for (NodeId Child : Tree.children(Item)) {
    if (Tree.getNodeKind(Child) != NodeKind::BasicBlock)
      continue;
    TokenIndex LabelIndex = Tree.getTokenIndex(Child);
    std::string Label = BlockLabelName(Child);
    // Reserve above keeps these owning views stable. NamedBlocks is cleared
    // above, so it also detects duplicate labels.
    NamedBlockLabels.push_back(std::move(Label));
    llvm::StringRef StoredLabel = NamedBlockLabels.back();
    if (!StoredLabel.empty() && NamedValues.count(StoredLabel))
      error(DiagnosticID::err_duplicate_definition, LabelIndex,
            {StoredLabel.str()});
    auto Inserted = NamedBlocks.try_emplace(StoredLabel, semir::BlockId());
    if (!Inserted.second) {
      error(DiagnosticID::err_duplicate_definition, LabelIndex,
            {StoredLabel.str()});
      NamedBlockLabels.pop_back();
      continue;
    }
    semir::NameId Name = Module.Names.add(StoredLabel);
    semir::BlockId Block = Module.Blocks.add(Name, Info.ID);
    Function.Blocks.push_back(Block);
    Inserted.first->second = Block;
    Blocks.push_back({Child, Block});
  }

  if (Function.Blocks.empty()) {
    error(DiagnosticID::err_expected_token, Item,
          {"basic block", "function body"});
    return;
  }

  llvm::SmallVector<NodeId, 32> BlockInstructions;
  for (const BlockEntry &Entry : Blocks) {
    NodeId Child = Entry.Child;
    semir::BlockId Block = Entry.Block;
    llvm::SmallVector<semir::BlockId, 2> CheckBlocks{Block};
    bool SawTerminator = false;
    collectChildNodes(Tree, Child, BlockInstructions);
    for (NodeId Instruction : BlockInstructions) {
      if (!isInstructionEnabled(Instruction))
        continue;
      if (SawTerminator) {
        error(DiagnosticID::err_terminator_not_last, Instruction);
        continue;
      }
      TokenIndex InstructionStart = Tree.getTokenIndex(Instruction);
      TokenKind StartKind = Tokens.getToken(InstructionStart).Kind;
      if (StartKind == TokenKind::Identifier) {
        llvm::StringRef InstructionWord = Tokens.getSpelling(InstructionStart);
        if (InstructionWord == "const" || InstructionWord == "static_assert")
          continue;
      }
      if (StartKind == TokenKind::GlobalName &&
          InstructionStart.getRawEncoding() + 1 < Tokens.size() &&
          Tokens.getToken(TokenIndex(InstructionStart.getRawEncoding() + 1))
                  .Kind == TokenKind::Exclaim) {
        TokenCursor Invocation(Tokens, InstructionStart,
                               Tree.getEndTokenIndex(Instruction));
        std::string MacroName = stripSigil(Invocation.spelling());
        Invocation.advance(2);
        llvm::SmallVector<meta::Value, 4> Arguments;
        if (!parseProcMacroArguments(MacroName, Invocation, InstructionStart,
                                     Arguments))
          continue;
        size_t InsertIndex = Module.Blocks.get(Block).Insts.size();
        executeProcMacroWithArguments(MacroName, Arguments, Block, InsertIndex,
                                      InstructionStart);
        if (ActiveSplitContinuation.isValid()) {
          Block = ActiveSplitContinuation;
          ActiveSplitContinuation = semir::BlockId();
          CheckBlocks.push_back(Block);
        }
        const semir::Block &Current = Module.Blocks.get(Block);
        if (!Current.Insts.empty() &&
            semir::isTerminator(Module.Insts.get(Current.Insts.back()).Kind))
          SawTerminator = true;
        continue;
      }
      parseInstruction(Instruction, Info, Block);
      if (isTerminatorNode(Instruction))
        SawTerminator = true;
    }
    for (semir::BlockId Check : CheckBlocks) {
      const semir::Block &Record = Module.Blocks.get(Check);
      if (!Record.Insts.empty() &&
          semir::isTerminator(Module.Insts.get(Record.Insts.back()).Kind))
        continue;
      std::string Label = BlockLabelName(Child);
      error(DiagnosticID::err_expected_terminator, Child,
            {Label.empty() ? "entry" : Label});
    }
  }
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

semir::ConstantId Sema::Impl::parseIntegerConstant(semir::TypeId Type,
                                                   llvm::StringRef Spelling) {
  const semir::Type &TypeRecord = Module.Types.get(Type);
  unsigned Bits = TypeRecord.Kind == semir::TypeKind::Integer ||
                          TypeRecord.Kind == semir::TypeKind::Byte
                      ? TypeRecord.Data0
                      : 64;
  bool Negative = false;
  llvm::StringRef Original = Spelling;
  if (Spelling.starts_with("-")) {
    Negative = true;
    Spelling = Spelling.drop_front();
  } else if (Spelling.starts_with("+")) {
    error(DiagnosticID::err_invalid_integer, DiagnosticToken, {Original.str()});
    Spelling = Spelling.drop_front();
  }
  unsigned Radix = 10;
  if (Spelling.starts_with("u0x") || Spelling.starts_with("s0x")) {
    Spelling = Spelling.drop_front(3);
    Radix = 16;
  } else if (Spelling.starts_with("0x") || Spelling.starts_with("0X")) {
    // LLVM integer literals are decimal; hexadecimal bit patterns are only
    // valid as floating-point constants.
    error(DiagnosticID::err_invalid_integer, DiagnosticToken, {Original.str()});
    Spelling = Spelling.drop_front(2);
    Radix = 16;
  }
  unsigned ParseBits =
      std::max(Bits + 1, static_cast<unsigned>(Spelling.size() * 4 + 1));
  llvm::APInt Magnitude(ParseBits, Spelling, Radix);
  llvm::APInt SignedLimit = llvm::APInt::getOneBitSet(ParseBits, Bits - 1);
  bool InRange =
      Negative ? Magnitude.ule(SignedLimit) : Magnitude.getActiveBits() <= Bits;
  if (!InRange) {
    llvm::SmallString<32> ValueText;
    Magnitude.toString(ValueText, 10, false);
    llvm::SmallVector<std::string, 2> RangeArgs;
    RangeArgs.push_back(ValueText.str().str());
    RangeArgs.push_back(std::to_string(Bits));
    error(DiagnosticID::err_integer_range, DiagnosticToken, RangeArgs);
  }
  llvm::APInt Value =
      Negative ? (-Magnitude).trunc(Bits) : Magnitude.trunc(Bits);
  return Module.Constants.addInteger(Type, Value);
}

semir::ConstantId Sema::Impl::parseFloatConstant(semir::TypeId Type,
                                                 llvm::StringRef Spelling) {
  const semir::Type &TypeRecord = Module.Types.get(Type);
  semir::FloatKind Kind = semir::FloatKind::Double;
  if (TypeRecord.Kind == semir::TypeKind::Float)
    Kind = static_cast<semir::FloatKind>(TypeRecord.Data0);
  const llvm::fltSemantics &Semantics = getFloatSemantics(Kind);
  llvm::APFloat Value(Semantics);
  const unsigned Bits = llvm::APFloat::semanticsSizeInBits(Semantics);

  llvm::StringRef Text = Spelling;
  bool Negative = Text.starts_with("-");
  if (Negative || Text.starts_with("+"))
    Text = Text.drop_front();
  // A hexadecimal floating literal contains a radix point or a binary
  // exponent (for example 0x1.8p3). Other 0x spellings are deprecated raw
  // bit patterns with a leading K/L/M/H/R prefix or a plain 64-bit pattern.
  bool HexFloat = Text.starts_with("0x") &&
                  Text.find_first_of(".pP") != llvm::StringRef::npos;
  auto Invalid = [&](llvm::StringRef Detail) {
    error(DiagnosticID::err_invalid_float, DiagnosticToken,
          {Spelling.str() + " (" + Detail.str() + ")"});
    return Module.Constants.addFloat(Type, llvm::APFloat::getZero(Semantics));
  };
  auto PayloadValue = [&](llvm::StringRef Payload,
                          bool Signaling) -> std::optional<llvm::APFloat> {
    if (!Payload.consume_front("0x") || Payload.empty() ||
        !llvm::all_of(Payload, [](char Character) {
          return llvm::isHexDigit(Character);
        }))
      return std::nullopt;
    unsigned Width = std::max<unsigned>(1, Payload.size() * 4);
    llvm::APInt Pattern(Width, Payload, 16);
    Pattern = Pattern.zextOrTrunc(llvm::APFloat::semanticsPrecision(Semantics));
    return Signaling ? llvm::APFloat::getSNaN(Semantics, Negative, &Pattern)
                     : llvm::APFloat::getQNaN(Semantics, Negative, &Pattern);
  };

  if (Text == "inf") {
    Value = llvm::APFloat::getInf(Semantics, Negative);
  } else if (Text == "qnan") {
    Value = llvm::APFloat::getQNaN(Semantics, Negative);
  } else if (Text.starts_with("nan(") || Text.starts_with("snan(")) {
    bool Signaling = Text.starts_with("snan(");
    size_t Open = Text.find('(');
    size_t Close = Text.rfind(')');
    if (Close == llvm::StringRef::npos || Close != Text.size() - 1 ||
        Close <= Open + 1)
      return Invalid("malformed NaN payload");
    auto Payload = PayloadValue(Text.slice(Open + 1, Close), Signaling);
    if (!Payload)
      return Invalid("malformed NaN payload");
    Value = *Payload;
  } else if (Text.starts_with("f0x")) {
    llvm::StringRef PatternText = Text.drop_front(3);
    if (PatternText.empty() || PatternText.size() * 4 != Bits ||
        !llvm::all_of(PatternText, [](char Character) {
          return llvm::isHexDigit(Character);
        }))
      return Invalid("incorrect bit width");
    Value = llvm::APFloat(Semantics, llvm::APInt(Bits, PatternText, 16));
  } else if (Text.starts_with("0x") && !HexFloat) {
    llvm::StringRef PatternText = Text.drop_front(2);
    char Prefix = PatternText.empty() ? '\0' : PatternText.front();
    if (Prefix == 'K' || Prefix == 'L' || Prefix == 'M' || Prefix == 'H' ||
        Prefix == 'R') {
      PatternText = PatternText.drop_front();
      const llvm::fltSemantics *Expected = &llvm::APFloat::IEEEdouble();
      switch (Prefix) {
      case 'K':
        Expected = &llvm::APFloat::x87DoubleExtended();
        break;
      case 'L':
        Expected = &llvm::APFloat::IEEEquad();
        break;
      case 'M':
        Expected = &llvm::APFloat::PPCDoubleDouble();
        break;
      case 'H':
        Expected = &llvm::APFloat::IEEEhalf();
        break;
      case 'R':
        Expected = &llvm::APFloat::BFloat();
        break;
      default:
        llvm_unreachable("unhandled floating-point prefix");
      }
      if (&Semantics != Expected ||
          PatternText.size() * 4 !=
              llvm::APFloat::semanticsSizeInBits(*Expected) ||
          !llvm::all_of(PatternText, [](char Character) {
            return llvm::isHexDigit(Character);
          }))
        return Invalid("incorrect bit width");
      Value = llvm::APFloat(
          *Expected, llvm::APInt(llvm::APFloat::semanticsSizeInBits(*Expected),
                                 PatternText, 16));
    } else {
      if (PatternText.empty() || PatternText.size() > 16 ||
          !llvm::all_of(PatternText, [](char Character) {
            return llvm::isHexDigit(Character);
          }))
        return Invalid("malformed hexadecimal constant");
      llvm::APFloat Parsed(llvm::APFloat::IEEEdouble(),
                           llvm::APInt(64, PatternText, 16));
      if (&Semantics != &llvm::APFloat::IEEEdouble()) {
        bool Ignored = false;
        Parsed.convert(Semantics, llvm::APFloat::rmNearestTiesToEven, &Ignored);
      }
      Value = Parsed;
    }
  } else {
    llvm::Expected<llvm::APFloat::opStatus> Status =
        Value.convertFromString(Spelling, llvm::APFloat::rmNearestTiesToEven);
    if (!Status) {
      error(DiagnosticID::err_invalid_float, DiagnosticToken, {Spelling.str()});
      llvm::consumeError(Status.takeError());
      Value = llvm::APFloat::getZero(Semantics);
    } else if (*Status & llvm::APFloat::opOverflow) {
      return Invalid("overflow");
    } else if ((*Status & llvm::APFloat::opUnderflow) && Value.isZero()) {
      return Invalid("underflow");
    }
  }
  return Module.Constants.addFloat(Type, Value);
}

std::pair<semir::TypeId, semir::ConstantId>
Sema::Impl::parseTypedConstant(TokenCursor &Cursor, unsigned Depth) {
  semir::TypeId Type = parseType(Cursor, Depth);
  semir::ConstantId Constant = parseConstant(Type, Cursor, Depth);
  return {Type, Constant};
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
    llvm::SmallVector<semir::TypeId, 0> ElementTypes;
    if (Module.Types.get(Type).Kind == semir::TypeKind::Array ||
        Module.Types.get(Type).Kind == semir::TypeKind::Vector) {
      semir::TypeId Element(Module.Types.get(Type).Data0);
      uint64_t Count = Module.Types.get(Type).Data1;
      for (uint64_t I = 0; I != Count; ++I)
        ElementTypes.push_back(Element);
    } else if (Module.Types.get(Type).Kind == semir::TypeKind::Struct) {
      const semir::Type &Record = Module.Types.get(Type);
      llvm::ArrayRef<semir::TypeId> Fields =
          Module.Types.getTypeList(Record.Data0, Record.Data1);
      ElementTypes.append(Fields.begin(), Fields.end());
    }
    llvm::SmallVector<semir::ConstantId, 0> Elements;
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
    llvm::SmallVector<semir::ConstantId, 0> NamedElements;
    llvm::SmallVector<bool, 0> SeenFields;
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
        llvm::ArrayRef<semir::TypeId> Fields = Module.Types.getTypeList(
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
        llvm::SmallVector<semir::TypeId, 0> Fields;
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
    llvm::StringRef OpcodeName = llvm::StringRef(OpcodeText).split(' ').first;
    semir::Opcode Opcode = parseOpcode(OpcodeName);
    bool Supported =
        llvm::StringSwitch<bool>(OpcodeName)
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
    llvm::SmallVector<semir::ConstantId, 0> Operands;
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
      llvm::StringRef Rest =
          llvm::StringRef(OpcodeText).drop_front(OpcodeName.size()).trim();
      while (!Rest.empty()) {
        llvm::StringRef Word = Rest.split(' ').first;
        Rest = Rest.drop_front(Word.size()).trim();
        if (Word == "inbounds")
          Predicate |= 1;
        else if (Word == "nuw")
          Predicate |= 2;
        else if (Word == "nusw")
          Predicate |= 4;
      }
    } else if (Opcode == semir::Opcode::Add || Opcode == semir::Opcode::Sub) {
      llvm::StringRef Rest =
          llvm::StringRef(OpcodeText).drop_front(OpcodeName.size()).trim();
      while (!Rest.empty()) {
        llvm::StringRef Word = Rest.split(' ').first;
        Rest = Rest.drop_front(Word.size()).trim();
        if (Word == "nuw")
          Predicate |= 1;
        else if (Word == "nsw")
          Predicate |= 2;
      }
    } else if (Opcode == semir::Opcode::ICmp || Opcode == semir::Opcode::FCmp) {
      llvm::StringRef Rest =
          llvm::StringRef(OpcodeText).drop_front(OpcodeName.size()).trim();
      if (!Rest.empty()) {
        llvm::StringRef Word = Rest.split(' ').first;
        Predicate =
            Opcode == semir::Opcode::ICmp
                ? static_cast<unsigned>(llvm::StringSwitch<unsigned>(Word)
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
                : static_cast<unsigned>(llvm::StringSwitch<unsigned>(Word)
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
        llvm::StringRef FieldName;
        if (FieldStart.getRawEncoding() + 1 <= FieldEnd.getRawEncoding())
          FieldName =
              Tokens.getSpelling(TokenIndex(FieldStart.getRawEncoding() + 1));
        std::optional<unsigned> Field =
            semir::findStructFieldIndex(Module, FieldType, FieldName);
        if (!Field) {
          error(DiagnosticID::err_unknown_field, FieldStart,
                {typeSpelling(FieldType), FieldName.str()});
          Operands.push_back(Module.Constants.addInteger(
              Module.Types.addInteger(32), llvm::APInt(32, 0)));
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
          Operands.push_back(Module.Constants.addInteger(
              IndexType, llvm::APInt(Bits, *Field)));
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
      llvm::StringRef Digits = Spelling;
      if (Digits.starts_with("-") || Digits.starts_with("+"))
        Digits = Digits.drop_front();
      if (Digits.starts_with("0x") || Digits.starts_with("0X"))
        return parseFloatConstant(Type, Spelling);
      llvm::StringRef NamedType;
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
  llvm::StringRef Spelling = Tokens.getSpelling(Start);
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
    llvm::APInt Value(Module.Types.get(Type).Kind == semir::TypeKind::Integer ||
                              Module.Types.get(Type).Kind ==
                                  semir::TypeKind::Byte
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
        Module.Constants.addExpr(Type, 0, llvm::ArrayRef<semir::ConstantId>());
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

semir::ValueId Sema::Impl::makeConstantValue(semir::TypeId Type,
                                             semir::ConstantId Constant) {
  return Module.Values.add(semir::ValueKind::Constant, Type,
                           Constant.getRawEncoding());
}

semir::ValueId Sema::Impl::makeBlockValue(semir::BlockId Block) {
  return Module.Values.add(semir::ValueKind::BasicBlock, Module.LabelType,
                           Block.getRawEncoding());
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

void Sema::Impl::resolveDeferredLocal(semir::FunctionId Function,
                                      llvm::StringRef Name,
                                      semir::ValueId Definition) {
  auto FunctionIt = DeferredLocalUses.find(Function.getRawEncoding());
  if (FunctionIt == DeferredLocalUses.end())
    return;
  auto UseIt = FunctionIt->second.find(Name);
  if (UseIt == FunctionIt->second.end())
    return;
  const semir::Value &Defined = Module.Values.get(Definition);
  for (const DeferredLocalUse &Use : UseIt->second) {
    semir::Value &Placeholder = Module.Values.get(Use.Placeholder);
    if (!sameType(Placeholder.Type, Defined.Type)) {
      error(DiagnosticID::err_type_mismatch, Use.Location,
            {typeSpelling(Placeholder.Type), typeSpelling(Defined.Type)});
      continue;
    }
    Placeholder.Kind = Defined.Kind;
    Placeholder.Data = Defined.Data;
  }
  FunctionIt->second.erase(UseIt);
  if (FunctionIt->second.empty())
    DeferredLocalUses.erase(FunctionIt);
}

void Sema::Impl::reportUnresolvedDeferredLocals() {
  for (auto &Function : DeferredLocalUses)
    for (auto &Entry : Function.second)
      for (const DeferredLocalUse &Use : Entry.second)
        error(DiagnosticID::err_unknown_symbol, Use.Location,
              {Entry.getKey().str()});
  DeferredLocalUses.clear();
}

semir::ValueId Sema::Impl::lookupValue(llvm::StringRef Name, TokenIndex Index,
                                       semir::TypeId Expected) {
  auto It = NamedValues.find(Name);
  if (It != NamedValues.end())
    return It->second;
  // Block labels are values in branch and block-list positions only. A phi
  // incoming value or another ordinary operand that names a block must stay a
  // forward value reference; returning the block here would make lowering
  // produce a label where the operand type expects a scalar.
  if (Expected.isValid() &&
      Module.Types.get(Expected).Kind == semir::TypeKind::Label) {
    auto BlockIt = NamedBlocks.find(Name);
    if (BlockIt != NamedBlocks.end())
      return makeBlockValue(BlockIt->second);
  }
  if (CurrentFunction.isValid() && Expected.isValid()) {
    // A phi value may be defined by a later block in the same function.
    // Record the use and patch the placeholder when the definition appears.
    semir::ValueId Placeholder = makeConstantValue(
        Expected,
        Module.Constants.addSimple(semir::ConstantKind::Undef, Expected));
    DeferredLocalUses[CurrentFunction.getRawEncoding()][Name].push_back(
        DeferredLocalUse{Placeholder, Index});
    return Placeholder;
  }
  if (CImporterState && CImporterState->isSkippedMacro(Name))
    error(DiagnosticID::err_c_abi, Index,
          {"function-like C macro '" + Name.str() +
           "' cannot be imported; write a wrapper function"});
  else
    error(DiagnosticID::err_unknown_symbol, Index, {Name.str()});
  return makeConstantValue(Expected, Module.Constants.addSimple(
                                         semir::ConstantKind::Undef, Expected));
}

semir::ValueId Sema::Impl::lookupGlobal(llvm::StringRef Name, TokenIndex Index,
                                        semir::TypeId Expected) {
  auto MarkUsed = [&] {
    if (ImportedSymbols.contains(Name))
      UsedImportedSymbols.insert(Name);
  };
  auto Fit = FunctionNames.find(Name);
  if (Fit != FunctionNames.end()) {
    MarkUsed();
    semir::Function &Function = Module.Functions[Fit->second.getRawEncoding()];
    return makeConstantValue(Function.Type, Module.Constants.addFunction(
                                                Function.Type, Fit->second));
  }
  auto Git = GlobalNames.find(Name);
  if (Git != GlobalNames.end()) {
    MarkUsed();
    semir::Global &Global = Module.Globals[Git->second.getRawEncoding()];
    return makeConstantValue(
        Global.Type, Module.Constants.addGlobal(Global.Type, Git->second));
  }
  auto Ait = AliasIds.find(Name);
  if (Ait != AliasIds.end()) {
    MarkUsed();
    semir::Alias &Alias = Module.Aliases[Ait->second.getRawEncoding()];
    semir::ConstantId Constant =
        Module.Constants.addSimple(semir::ConstantKind::Alias, Alias.Type);
    Module.Constants.get(Constant).Data0 = Ait->second.getRawEncoding();
    return makeConstantValue(Alias.Type, Constant);
  }
  if (CImporterState && CImporterState->isSkippedMacro(Name))
    error(DiagnosticID::err_c_abi, Index,
          {"function-like C macro '" + Name.str() +
           "' cannot be imported; write a wrapper function"});
  else
    error(DiagnosticID::err_unknown_symbol, Index, {Name.str()});
  return makeConstantValue(Expected, Module.Constants.addSimple(
                                         semir::ConstantKind::Undef, Expected));
}

semir::ConstantId Sema::Impl::parseTemplateReference(semir::TypeId Expected,
                                                     TokenCursor &Cursor,
                                                     unsigned Depth) {
  TokenIndex NameIndex = Cursor.getIndex();
  std::string Name = stripSigil(Cursor.spelling());
  Cursor.advance();
  llvm::SmallVector<semir::TypeId, 0> TypeArgs;
  llvm::SmallVector<semir::ConstantId, 0> ValueArgs;
  if (!Cursor.consume(TokenKind::Less)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(), {"<", Name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Expected);
  }
  const TemplateDef *Definition = findTemplateDefinition(Name);
  size_t ParameterIndex = 0;
  while (Definition && ParameterIndex < Definition->Params.size()) {
    const TemplateParam &Param = Definition->Params[ParameterIndex];
    if (Param.ParamKind != TemplateParam::Kind::Type && !Param.Type.isValid())
      break;
    if (Param.ParamKind == TemplateParam::Kind::Type) {
      TypeArgs.push_back(parseType(Cursor, Depth));
    } else {
      semir::TypeId ValueType = Param.Type;
      if (Module.Types.get(ValueType).Kind == semir::TypeKind::Integer) {
        TokenIndex Next;
        ValueArgs.push_back(parseTemplateIntExpression(
            ValueType, Cursor.getIndex(), Cursor.getEnd(), Next));
        Cursor.advanceTo(Next);
      } else {
        ValueArgs.push_back(parseConstant(ValueType, Cursor, Depth));
      }
    }
    ++ParameterIndex;
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  if (!Cursor.consume(TokenKind::Greater)) {
    error(DiagnosticID::err_template_too_many_args, NameIndex, {Name});
    unsigned Nesting = 0;
    while (!Cursor.atEnd()) {
      if (Cursor.at(TokenKind::Less))
        ++Nesting;
      else if (Cursor.at(TokenKind::Greater)) {
        if (Nesting == 0) {
          Cursor.advance();
          break;
        }
        --Nesting;
      }
      Cursor.advance();
    }
  }
  semir::FunctionId Function =
      instantiateTemplate(Name, TypeArgs, ValueArgs, NameIndex);
  if (!Function.isValid())
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Expected);
  semir::Function &Instantiated = Module.Functions[Function.getRawEncoding()];
  semir::TypeId ConstantType =
      Expected.isValid() ? Expected : Instantiated.Type;
  return Module.Constants.addFunction(ConstantType, Function);
}

semir::ConstantId Sema::Impl::parseConstant(semir::TypeId Type,
                                            TokenCursor &Cursor,
                                            unsigned Depth) {
  if (Cursor.at(TokenKind::GlobalName) &&
      Cursor.peek(1).Kind == TokenKind::Less &&
      hasTemplate(stripSigil(Cursor.spelling())))
    return parseTemplateReference(Type, Cursor, Depth);
  TokenIndex Next;
  NodeId Node = parseConstantNode(this->syntax().Tree, this->syntax().Tokens,
                                  Cursor.getIndex(), Cursor.getEnd(), Next);
  if (!Node.isValid()) {
    error(DiagnosticID::err_unexpected_eof, Cursor.getIndex());
    return Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
  }
  Cursor.advanceTo(Next);
  return lowerConstant(Node, Type, Depth);
}

semir::ValueId Sema::Impl::parseValue(semir::TypeId Type, TokenCursor &Cursor,
                                      unsigned Depth) {
  if (Module.Types.get(Type).Kind == semir::TypeKind::Metadata) {
    semir::MetadataId Metadata = parseMetadataOperand(Cursor, Depth);
    semir::Value Value;
    Value.Kind = semir::ValueKind::Metadata;
    Value.Type = Type;
    Value.Data = Metadata.getRawEncoding();
    return Module.Values.add(Value.Kind, Value.Type, Value.Data);
  }
  TokenIndex Next;
  NodeId Node = parseValueNode(this->syntax().Tree, this->syntax().Tokens,
                               Cursor.getIndex(), Cursor.getEnd(), Next);
  if (!Node.isValid()) {
    error(DiagnosticID::err_unexpected_eof, Cursor.getIndex());
    return makeConstantValue(
        Type, Module.Constants.addSimple(semir::ConstantKind::Undef, Type));
  }
  TokenIndex Start = this->syntax().Tree.getTokenIndex(Node);
  TokenKind Kind = this->syntax().Tokens.getToken(Start).Kind;
  bool Leaf = this->syntax().Tree.getNode(Node).Flags ==
              static_cast<uint16_t>(ConstantNodeKind::Leaf);
  std::string NameStorage;
  llvm::StringRef Name;
  if (Leaf && (Kind == TokenKind::LocalName || Kind == TokenKind::GlobalName ||
               Kind == TokenKind::MetaName))
    Name = stripSigilRef(this->syntax().Tokens.getSpelling(Start), NameStorage);
  if (Leaf && Kind == TokenKind::GlobalName &&
      Start.getRawEncoding() + 1 < this->syntax().Tokens.size() &&
      this->syntax()
              .Tokens.getToken(TokenIndex(Start.getRawEncoding() + 1))
              .Kind == TokenKind::Less &&
      hasTemplate(Name)) {
    TokenCursor ReferenceCursor(this->syntax().Tokens, Start, Cursor.getEnd());
    semir::ConstantId Constant =
        parseTemplateReference(Type, ReferenceCursor, Depth);
    Cursor.advanceTo(ReferenceCursor.getIndex());
    return makeConstantValue(Module.Constants.get(Constant).Type, Constant);
  }
  semir::ValueId Result;
  if (Leaf && Kind == TokenKind::LocalName) {
    Result = lookupValue(Name, Start, Type);
  } else if (Leaf && Kind == TokenKind::GlobalName) {
    Result = lookupGlobal(Name, Start, Type);
  } else if (Leaf && Kind == TokenKind::MetaName) {
    if (auto Value = getConstValue(Name))
      Result = makeConstantValue(Type, *Value);
    else {
      error(DiagnosticID::err_unknown_symbol, Start, {Name.str()});
      Result = makeConstantValue(
          Type, Module.Constants.addSimple(semir::ConstantKind::Undef, Type));
    }
  } else {
    semir::ConstantId Constant = lowerConstant(Node, Type, Depth);
    Result = makeConstantValue(Module.Constants.get(Constant).Type, Constant);
  }
  Cursor.advanceTo(Next);
  return Result;
}

semir::Opcode Sema::Impl::parseOpcode(llvm::StringRef Spelling) const {
  return llvm::StringSwitch<semir::Opcode>(Spelling)
      .Case("ret", semir::Opcode::Ret)
      .Cases({"br"}, semir::Opcode::Br)
      .Case("switch", semir::Opcode::Switch)
      .Case("indirectbr", semir::Opcode::IndirectBr)
      .Case("invoke", semir::Opcode::Invoke)
      .Case("callbr", semir::Opcode::CallBr)
      .Case("resume", semir::Opcode::Resume)
      .Case("unreachable", semir::Opcode::Unreachable)
      .Case("fneg", semir::Opcode::FNeg)
      .Case("add", semir::Opcode::Add)
      .Case("fadd", semir::Opcode::FAdd)
      .Case("sub", semir::Opcode::Sub)
      .Case("fsub", semir::Opcode::FSub)
      .Case("mul", semir::Opcode::Mul)
      .Case("fmul", semir::Opcode::FMul)
      .Case("udiv", semir::Opcode::UDiv)
      .Case("sdiv", semir::Opcode::SDiv)
      .Case("fdiv", semir::Opcode::FDiv)
      .Case("urem", semir::Opcode::URem)
      .Case("srem", semir::Opcode::SRem)
      .Case("frem", semir::Opcode::FRem)
      .Case("shl", semir::Opcode::Shl)
      .Case("lshr", semir::Opcode::LShr)
      .Case("ashr", semir::Opcode::AShr)
      .Case("and", semir::Opcode::And)
      .Case("or", semir::Opcode::Or)
      .Case("xor", semir::Opcode::Xor)
      .Case("extractelement", semir::Opcode::ExtractElement)
      .Case("insertelement", semir::Opcode::InsertElement)
      .Case("shufflevector", semir::Opcode::ShuffleVector)
      .Case("extractvalue", semir::Opcode::ExtractValue)
      .Case("insertvalue", semir::Opcode::InsertValue)
      .Case("alloca", semir::Opcode::Alloca)
      .Case("load", semir::Opcode::Load)
      .Case("store", semir::Opcode::Store)
      .Case("fence", semir::Opcode::Fence)
      .Case("cmpxchg", semir::Opcode::CmpXchg)
      .Case("atomicrmw", semir::Opcode::AtomicRMW)
      .Case("getelementptr", semir::Opcode::GetElementPtr)
      .Case("trunc", semir::Opcode::Trunc)
      .Case("zext", semir::Opcode::ZExt)
      .Case("sext", semir::Opcode::SExt)
      .Case("fptrunc", semir::Opcode::FPTrunc)
      .Case("fpext", semir::Opcode::FPExt)
      .Case("fptoui", semir::Opcode::FPToUI)
      .Case("fptosi", semir::Opcode::FPToSI)
      .Case("uitofp", semir::Opcode::UIToFP)
      .Case("sitofp", semir::Opcode::SIToFP)
      .Case("ptrtoint", semir::Opcode::PtrToInt)
      .Case("ptrtoaddr", semir::Opcode::PtrToAddr)
      .Case("inttoptr", semir::Opcode::IntToPtr)
      .Case("bitcast", semir::Opcode::BitCast)
      .Case("addrspacecast", semir::Opcode::AddrSpaceCast)
      .Case("icmp", semir::Opcode::ICmp)
      .Case("fcmp", semir::Opcode::FCmp)
      .Case("phi", semir::Opcode::Phi)
      .Case("select", semir::Opcode::Select)
      .Case("call", semir::Opcode::Call)
      .Case("va_arg", semir::Opcode::VAArg)
      .Case("landingpad", semir::Opcode::LandingPad)
      .Case("catchpad", semir::Opcode::CatchPad)
      .Case("cleanuppad", semir::Opcode::CleanupPad)
      .Case("cleanupret", semir::Opcode::CleanupRet)
      .Case("catchret", semir::Opcode::CatchRet)
      .Case("catchswitch", semir::Opcode::CatchSwitch)
      .Case("freeze", semir::Opcode::Freeze)
      .Case("dso_local_equivalent", semir::Opcode::DsoLocalEquivalent)
      .Case("no_cfi", semir::Opcode::NoCFI)
      .Case("ptrauth", semir::Opcode::PtrAuth)
      .Default(semir::Opcode::Unreachable);
}

bool Sema::Impl::parseFastMathFlags(TokenCursor &Cursor, uint16_t &Flags) {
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

bool Sema::Impl::parseFastMath(TokenCursor &Cursor, uint16_t &Flags) {
  if (Cursor.atKeyword("fastmath") &&
      Cursor.peek(1).Kind == TokenKind::LParen) {
    Cursor.advance(2);
    bool Parsed = parseFastMathFlags(Cursor, Flags);
    Cursor.consume(TokenKind::RParen);
    return Parsed;
  }
  bool Any = false;
  while (true) {
    uint16_t Previous = Flags;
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
    if (Flags != Previous)
      Any = true;
    Cursor.advance();
  }
  return Any;
}

void Sema::Impl::prepareFastMathDefault() {
  bool Seen = false;
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::ModuleItem)
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    if (!Cursor.consumeKeyword("fastmath_default"))
      continue;
    if (Seen) {
      error(DiagnosticID::err_duplicate_attribute, Item, {"fastmath_default"});
      continue;
    }
    Seen = true;
    if (Item != Parsed.Items.front())
      error(DiagnosticID::err_invalid_attribute, Item,
            {"fastmath_default must appear before other items"});
    if (!Cursor.consume(TokenKind::LParen)) {
      error(DiagnosticID::err_expected_token, Cursor.getIndex(),
            {"(", Cursor.spelling().str()});
      continue;
    }
    uint16_t Flags = 0;
    bool Any = parseFastMathFlags(Cursor, Flags);
    if (!Any)
      error(DiagnosticID::err_invalid_attribute, Item,
            {"fastmath_default requires at least one flag or 'none'"});
    Cursor.consume(TokenKind::RParen);
    FileFastMathSeen = true;
    FileFastMathFlags = Flags;
  }
}

std::string Sema::Impl::sourceText(const TokenizedBuffer &Tokens,
                                   TokenIndex Begin, TokenIndex End) {
  std::string Text;
  uint32_t PreviousLine = 0;
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    TokenIndex Index(I);
    uint32_t Line = Tokens.getLine(Index);
    if (!Text.empty())
      Text += Line != PreviousLine ? '\n' : ' ';
    Text += Tokens.getSpelling(Index).str();
    PreviousLine = Line;
  }
  return Text;
}

std::string Sema::Impl::templateSourceText(const TemplateDef &Definition) {
  return definitionSourceText(Definition.File ? *Definition.File : Parsed,
                              Definition.Node);
}

std::string Sema::Impl::definitionSourceText(const ParsedFile &File,
                                             NodeId Node) {
  const TokenizedBuffer &Tokens = File.Tokens;
  TokenIndex Begin = File.Tree.getTokenIndex(Node);
  uint32_t Position = Begin.getRawEncoding();
  while (Position >= 2) {
    uint32_t Close = Position - 1;
    if (Tokens.getToken(TokenIndex(Close)).Kind != TokenKind::RBracket)
      break;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      TokenKind Kind = Tokens.getToken(TokenIndex(Open)).Kind;
      if (Kind == TokenKind::RBracket)
        ++Depth;
      else if (Kind == TokenKind::LBracket) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 ||
        Tokens.getToken(TokenIndex(Open - 1)).Kind != TokenKind::Hash)
      break;
    Begin = TokenIndex(Open - 1);
    Position = Open - 1;
  }
  TokenIndex End = File.Tree.getEndTokenIndex(Node);
  std::string Text;
  for (NodeId Item : File.Items) {
    NodeKind Kind = File.Tree.getNodeKind(Item);
    if (Kind != NodeKind::MetadataDefinition && Kind != NodeKind::NamedMetadata)
      continue;
    Text += sourceText(Tokens, File.Tree.getTokenIndex(Item),
                       File.Tree.getEndTokenIndex(Item));
    Text += "\n";
  }
  uint32_t PreviousLine = 0;
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    TokenIndex Index(I);
    const Token &Token = Tokens.getToken(Index);
    uint32_t Line = Tokens.getLine(Index);
    if (!Text.empty())
      Text += Line != PreviousLine ? '\n' : ' ';
    if (Token.Kind == TokenKind::AttrGroup) {
      unsigned Group = 0;
      llvm::StringRef Number = Tokens.getSpelling(Index).drop_front();
      Number.getAsInteger(10, Group);
      auto Found = AttributeGroups.find(Group);
      bool First = true;
      if (Found != AttributeGroups.end()) {
        for (semir::AttributeId Id : Found->second) {
          const semir::Attribute &Attribute = Module.Attributes.get(Id);
          if (!First)
            Text += ' ';
          First = false;
          llvm::StringRef Name = Module.Names.get(Attribute.Name);
          if (Attribute.Kind == semir::AttributeKind::String) {
            Text += Name.empty()
                        ? ("\"" + Module.Names.get(Attribute.Text).str() + "\"")
                        : Name.str();
          } else {
            Text += Name.str();
            if (Attribute.Value)
              Text += "(" + std::to_string(Attribute.Value) + ")";
          }
        }
      }
      if (First)
        Text += Tokens.getSpelling(Index).str();
    } else {
      Text += Tokens.getSpelling(Index).str();
    }
    PreviousLine = Line;
  }
  return Text;
}

std::string Sema::Impl::parseString(TokenCursor &Cursor) {
  if (!Cursor.at(TokenKind::String) && !Cursor.at(TokenKind::CString)) {
    error(DiagnosticID::err_expected_token, Cursor.getIndex(),
          {"string", Cursor.spelling().str()});
    return {};
  }
  std::string Value = unquote(Cursor.spelling());
  Cursor.advance();
  return Value;
}

void Sema::Impl::parseInstruction(NodeId Node, const FunctionInfo &Info,
                                  semir::BlockId Block) {
  ActiveFunctionInfo = &Info;
  InstructionParserContext Context{Module,
                                   Module.Functions[Info.ID.getRawEncoding()],
                                   this->syntax().Tokens,
                                   this->syntax().Tree,
                                   SourceManagerRef,
                                   *this,
                                   NamedValues,
                                   MetadataDefs,
                                   FileFastMathSeen,
                                   FileFastMathFlags};
  InstructionParser Parser(Context);
  Parser.parse(Node, Block);
  ActiveFunctionInfo = nullptr;
}

// The predicate names are used by lowering; keep them in one place.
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
  switch (Name.size()) {
  default:
    break;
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

const Sema::Impl::TemplateDef *
Sema::Impl::findTemplateDefinition(llvm::StringRef Name) {
  auto Found = Templates.find(Name);
  if (Found != Templates.end())
    return &Found->second;
  std::string Key = dependencyTemplateKey(Name);
  auto Dependency = Templates.find(Key);
  if (Dependency != Templates.end())
    return &Dependency->second;
  if (!importTemplateDependencyTemplate(Name))
    return nullptr;
  Dependency = Templates.find(Key);
  return Dependency == Templates.end() ? nullptr : &Dependency->second;
}

Sema::Sema(SourceManager &SourceManager, ParsedFile &Parsed,
           DiagnosticEngine &Diagnostics, SemaOptions Options)
    : P(std::make_unique<Impl>(SourceManager, Parsed, Diagnostics,
                               std::move(Options))) {}

Sema::~Sema() = default;

llvm::Expected<semir::Module> Sema::run() {
  P->run();
  if (P->Diagnostics.hasErrors())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "semantic analysis failed");
  return std::move(P->Module);
}

std::unique_ptr<MetaExports> Sema::takeMetaExports() {
  auto Exports = std::make_unique<MetaExports>();
  for (auto &Entry : P->MetaFunctions)
    if (Entry.getValue().Tokens == &P->syntax().Tokens)
      Exports->MetaFunctions.try_emplace(Entry.getKey(),
                                         std::move(Entry.getValue()));
  for (auto &Entry : P->ProcMacros)
    if (Entry.getValue().Tokens == &P->syntax().Tokens)
      Exports->ProcMacros.try_emplace(Entry.getKey(),
                                      std::move(Entry.getValue()));
  return Exports;
}

} // namespace pllvm
